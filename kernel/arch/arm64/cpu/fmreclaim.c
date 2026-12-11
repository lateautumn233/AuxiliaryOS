/* SPDX-License-Identifier: LGPL-3.0-or-later */
/*
 * fmreclaim: take back the pages a kexec hand-over kept out of /memory.
 *
 * kexec-lkm (probe_list=1) lists every page the previous Android could not
 * prove was its own (dma-buf, plain kernel allocations, DMA-pinned, ...) as
 * runs of one kind, in a buffer at /chosen "kexec-lkm,probe-list" with
 * "kexec-lkm,probe-count" entries.  With fmreclaim=1, in one go at boot:
 *
 *  1. mm_fmreclaim_early(), at the end of mm_phy_init() (before any allocator
 *     is built from the map), reads and writes back the first word of every
 *     listed page through a Device alias with the exception fixup: a page
 *     lent to another VM is gone from our stage-2 and aborts recoverably
 *     (ESR 0x96000010), a read-only share aborts the write.  Accessible runs
 *     get an address pattern through a Normal non-cacheable alias that covers
 *     them only (no speculative access can reach a lent neighbour), and are
 *     added to the map as ordinary "memory", where they fold into the /memory
 *     ranges around them.  Lent and read-only pages never enter the map.
 *  2. mm_fmreclaim_hold(), right after mm_mem_init(), claims the runs so
 *     nothing uses them yet.
 *  3. At PROBE_INIT (the boot so far is the window) the pattern is checked
 *     through the linear map: every clean run is released to the allocator, a
 *     run a device still wrote to across the jump stays claimed for good.
 *
 * Inert unless fmreclaim=1 is on the command line and the list is present.
 */
#define TAG "fmreclaim"
#include<defines.h>
#include<errno.h>
#include<stdint.h>
#include<stddef.h>
#include<stdbool.h>
#include<stdlib.h>
#include<string.h>
#include<libfdt.h>
#include<kernel/core/log.h>
#include<kernel/core/kernel.h>
#include<kernel/core/cmdline.h>
#include<kernel/core/initdata.h>
#include<kernel/core/sections.h>
#include<kernel/mm/memory.h>
#include<kernel/mm/fault.h>
#include<kernel/mm/cache.h>
#include<kernel/mm/tlb.h>
#include<kernel/mm/page-range.h>
#include<probe-access.h>

#define FMP_PAGE      UINT64_C(4096)
#define FMP_KINDS     10
#define FMP_SEED      UINT64_C(0x9e3779b97f4a7c15)
#define FMP_MAX_LINES 32
#define FMP_MAP_MAX   (UINT64_C(64)<<20)
/* Runs live in the 2 MiB early pool until PROBE_INIT: 384 KiB at most. */
#define FMP_MAX_RUNS  16384

static const char*const fmp_kind_name[FMP_KINDS]={
	"invalid","reserved","ref0","typed","compound","file","anon","kernel","pinned","safe",
};

struct fmp_ent{
	uint64_t addr;
	uint32_t pages;
	uint32_t kind;
};

struct fmp_run{
	uint64_t addr;
	uint32_t pages;
	uint32_t kind;
	mm_page_range*held;	/* claimed until checked */
};

enum{FMP_TOTAL,FMP_SKIP,FMP_LENT,FMP_RO,FMP_DIRTY,FMP_CLEAN,FMP_STATS};
static const char*const fmp_stat_name[FMP_STATS]={"total","skipped","lent","read-only","device-written","clean"};

static uint32_t fmreclaim_on;

REGISTER_CMDLINE(fmreclaim){
	.key="fmreclaim=",.type=cmd_cb_unsigned,
	.target.uint32=&fmreclaim_on,.val_len=sizeof(fmreclaim_on),
	.min.uint32=0,.max.uint32=1,
};

/*
 * Before mm_mem_init() there is no vmalloc: scratch windows at the top of the
 * vmalloc range, mapped and unmapped around each use (vmalloc hands out from
 * the bottom and finds them unmapped later).  Three, used LIFO: the list,
 * the probe alias, and the pattern alias inside it.
 */
#define FMP_SLOTS 3
#define FMP_SCRATCH(slot) (VIRT_VMALLOC_END-(uintn_t)((slot)+1)*FMP_MAP_MAX)
static unsigned fmp_slots_used;

static void*fmp_map(uint64_t addr,uint64_t len,mem_type type){
	memory_map_flags f={.num=MEM_FLAG_RW};
	uintn_t va;
	if(len>FMP_MAP_MAX||fmp_slots_used==FMP_SLOTS)return NULL;
	va=FMP_SCRATCH(fmp_slots_used);
	if(mm_map_virt_to_phy(va,addr,len,type,f)!=0){
		(void)mm_unmap_virt(va,len);
		arch_flush_tlb_all();
		return NULL;
	}
	fmp_slots_used++;
	return (void*)va;
}

static void fmp_unmap(void*va,uint64_t len){
	(void)mm_unmap_virt((uintn_t)va,len);
	arch_flush_tlb_all();
	fmp_slots_used--;
}

static uint64_t fmp_stat[FMP_STATS][FMP_KINDS];
static struct fmp_run*fmp_runs;
static size_t fmp_nruns,fmp_capruns;

static inline uint64_t fmp_word(uint64_t phys){
	return phys*FMP_SEED^UINT64_C(0x3c3c3c3cc3c3c3c3);
}

static unsigned long long fmp_mib(uint64_t pages){
	return (unsigned long long)(pages*FMP_PAGE>>20);
}

/* A run of pages with one outcome: log it (bounded) for the record. */
static void fmp_log_run(const char*what,unsigned*lines,uint64_t addr,uint64_t pages,uint32_t kind){
	if(!pages||*lines>=FMP_MAX_LINES)return;
	(*lines)++;
	log_info("%s: %#llx +%llu pages (%s)",what,
		(unsigned long long)addr,(unsigned long long)pages,fmp_kind_name[kind]);
}

/* Normal non-cacheable alias: device writes are seen, nothing is speculated past it. */
static void fmp_fill(uint64_t addr,uint32_t pages){
	for(uint64_t off=0;off<(uint64_t)pages*FMP_PAGE;off+=FMP_MAP_MAX){
		uint64_t len=MIN(FMP_MAP_MAX,(uint64_t)pages*FMP_PAGE-off);
		volatile uint64_t*w=fmp_map(addr+off,len,MEM_FIRMWARE);
		if(!w){
			log_error("cannot map %#llx for the pattern",(unsigned long long)(addr+off));
			continue;
		}
		for(uint64_t i=0;i<len/8;i++)w[i]=fmp_word(addr+off+i*8);
		fmp_unmap((void*)w,len);
	}
}

/*
 * Record an accessible run and give it the pattern.  Runs stay as small as
 * the list made them: one that boot metadata touches cannot be held, so it
 * goes unchecked, and merging would make that bigger.  Once the array is
 * full the rest stays out, which is only memory not taken back.
 */
static void fmp_add_run(uint64_t addr,uint32_t pages,uint32_t kind){
	if(fmp_nruns==fmp_capruns){
		fmp_stat[FMP_SKIP][kind]+=pages;
		return;
	}
	fmp_runs[fmp_nruns++]=(struct fmp_run){addr,pages,kind,NULL};
	fmp_fill(addr,pages);
}

/* Probe every page of one list entry. */
static void fmp_probe_ent(const struct fmp_ent*e,unsigned*lent_lines){
	uint64_t len=(uint64_t)e->pages*FMP_PAGE;
	uint64_t lent_start=0,lent_pages=0,run_start=0;
	uint32_t run_pages=0,kind=e->kind<FMP_KINDS?e->kind:0;
	fmp_stat[FMP_TOTAL][kind]+=e->pages;
	if(mm_phy_range_conflicts(e->addr,len)){
		fmp_stat[FMP_SKIP][kind]+=e->pages;
		return;
	}
	for(uint64_t off=0;off<len;off+=FMP_MAP_MAX){
		uint64_t mlen=MIN(FMP_MAP_MAX,len-off);
		uint8_t*va=fmp_map(e->addr+off,mlen,MEM_MMIO);
		if(!va){
			fmp_stat[FMP_SKIP][kind]+=mlen/FMP_PAGE;
			continue;
		}
		for(uint64_t pg=0;pg<mlen/FMP_PAGE;pg++){
			uint64_t phys=e->addr+off+pg*FMP_PAGE,v=0;
			volatile uint64_t*p=(volatile uint64_t*)(va+pg*FMP_PAGE);
			int st=arm64_probe_read64(p,&v)?FMP_LENT:arm64_probe_write64(p,v)?FMP_RO:-1;
			if(st>=0){
				fmp_stat[st][kind]++;
				if(st==FMP_LENT){
					if(!lent_pages)lent_start=phys;
					lent_pages++;
				}
				if(run_pages)fmp_add_run(run_start,run_pages,kind);
				run_pages=0;
				continue;
			}
			fmp_log_run("lent",lent_lines,lent_start,lent_pages,kind);
			lent_pages=0;
			if(!run_pages)run_start=phys;
			run_pages++;
		}
		fmp_unmap(va,mlen);
	}
	fmp_log_run("lent",lent_lines,lent_start,lent_pages,kind);
	if(run_pages)fmp_add_run(run_start,run_pages,kind);
}

/* Probe every listed page; accessible runs are recorded and get the pattern. */
static bool fmp_probe_all(void){
	const void*prop;
	uint64_t list_phys,done=0,mark=0;
	uint32_t count;
	size_t list_len;
	volatile struct fmp_ent*list;
	unsigned lent_lines=0;
	int chosen,len;
	if(!fdt_address)return false;
	if((chosen=fdt_path_offset(fdt_address,"/chosen"))<0)return false;
	if(!(prop=fdt_getprop(fdt_address,chosen,"kexec-lkm,probe-list",&len))||len!=8)return false;
	list_phys=fdt64_to_cpu(*(const fdt64_t*)prop);
	if(!(prop=fdt_getprop(fdt_address,chosen,"kexec-lkm,probe-count",&len))||len!=4)return false;
	count=fdt32_to_cpu(*(const fdt32_t*)prop);
	list_len=round_up((size_t)count*sizeof(*list),FMP_PAGE);
	log_warn("list %u entries at %#llx",count,(unsigned long long)list_phys);
	if(!count||list_len>FMP_MAP_MAX)return false;
	/* The early pool is small and NUMA setup still needs it: a fixed cap. */
	fmp_capruns=MIN((size_t)count,(size_t)FMP_MAX_RUNS);
	if(!(fmp_runs=malloc(fmp_capruns*sizeof(*fmp_runs)))){
		log_error("no room for %zu runs",fmp_capruns);
		fmp_capruns=0;
		return false;
	}
	/* The list sits outside our memory map: read it in place through Device memory. */
	if(!(list=fmp_map(list_phys,list_len,MEM_MMIO))){
		log_error("cannot map the list");
		free(fmp_runs);
		fmp_runs=NULL;
		fmp_capruns=0;
		return false;
	}
	for(uint32_t i=0;i<count;i++){
		struct fmp_ent e={list[i].addr,list[i].pages,list[i].kind};
		if(done>=mark){
			log_info("probe: %llu MiB, now %#llx +%u pages (%s)",
				(unsigned long long)(done>>20),(unsigned long long)e.addr,
				e.pages,fmp_kind_name[e.kind<FMP_KINDS?e.kind:0]);
			mark+=UINT64_C(1)<<30;
		}
		fmp_probe_ent(&e,&lent_lines);
		done+=(uint64_t)e.pages*FMP_PAGE;
	}
	fmp_unmap((void*)list,list_len);
	__asm__ volatile("dsb sy":::"memory");
	log_warn("probed %llu MiB, %zu accessible runs patterned%s",
		(unsigned long long)(done>>20),fmp_nruns,
		fmp_nruns==fmp_capruns?" (run table full, the rest stays out)":"");
	return true;
}

static void fmp_report(void){
	uint64_t sum[FMP_STATS]={0};
	for(unsigned k=0;k<FMP_KINDS;k++){
		if(!fmp_stat[FMP_TOTAL][k])continue;
		log_info("%-8s total %llu MiB: skipped %llu, lent %llu, read-only %llu, device-written %llu, clean %llu MiB",
			fmp_kind_name[k],fmp_mib(fmp_stat[FMP_TOTAL][k]),
			fmp_mib(fmp_stat[FMP_SKIP][k]),fmp_mib(fmp_stat[FMP_LENT][k]),
			fmp_mib(fmp_stat[FMP_RO][k]),fmp_mib(fmp_stat[FMP_DIRTY][k]),
			fmp_mib(fmp_stat[FMP_CLEAN][k]));
	}
	for(unsigned s=0;s<FMP_STATS;s++)for(unsigned k=0;k<FMP_KINDS;k++)sum[s]+=fmp_stat[s][k];
	log_warn("total %llu MiB: %s %llu, %s %llu, %s %llu, %s %llu, %s %llu MiB",
		fmp_mib(sum[FMP_TOTAL]),
		fmp_stat_name[FMP_SKIP],fmp_mib(sum[FMP_SKIP]),fmp_stat_name[FMP_LENT],fmp_mib(sum[FMP_LENT]),
		fmp_stat_name[FMP_RO],fmp_mib(sum[FMP_RO]),fmp_stat_name[FMP_DIRTY],fmp_mib(sum[FMP_DIRTY]),
		fmp_stat_name[FMP_CLEAN],fmp_mib(sum[FMP_CLEAN]));
}

/* Called at the end of mm_phy_init(): the map has every reservation, nothing is built from it yet. */
void mm_fmreclaim_early(void){
	uint64_t added=0;
	if(!fmreclaim_on||!fmp_probe_all())return;
	for(size_t i=0;i<fmp_nruns;i++){
		struct fmp_run*r=&fmp_runs[i];
		if(mm_add_phy_mem_simple("memory",MEM_AVAILABLE,r->addr,(uint64_t)r->pages*FMP_PAGE,MEM_FLAG_RWX)){
			r->pages=0;	/* not in the map: nothing to hold or release */
			continue;
		}
		added+=r->pages;
	}
	log_warn("%llu MiB in %zu runs added to the memory map",fmp_mib(added),fmp_nruns);
}

/* Called right after mm_mem_init(): keep the reclaimed runs out of use until checked. */
void mm_fmreclaim_hold(void){
	uint64_t held=0,missed=0;
	if(!fmreclaim_on)return;
	for(size_t i=0;i<fmp_nruns;i++){
		struct fmp_run*r=&fmp_runs[i];
		mm_page_range_request req={
			.pages=r->pages,.minimum=r->addr,
			.maximum=r->addr+(uint64_t)r->pages*FMP_PAGE-1,
			.alignment_pages=1,.policy=MM_PAGE_RANGE_EXACT,
		};
		if(!r->pages)continue;
		if((r->held=mm_page_range_alloc(&req)))held+=r->pages;
		else missed+=r->pages;	/* already taken by boot-time metadata: unchecked */
	}
	log_info("holding %llu MiB until checked, %llu MiB already in use",
		fmp_mib(held),fmp_mib(missed));
}

/* The boot so far was the window: release every run whose pattern held. */
static int fmp_reclaim_check(void){
	uint64_t freed=0,kept=0;
	unsigned lines=0;
	if(!fmreclaim_on||!fmp_nruns)return 0;
	for(size_t i=0;i<fmp_nruns;i++){
		struct fmp_run*r=&fmp_runs[i];
		uint64_t len=(uint64_t)r->pages*FMP_PAGE,bad=0;
		volatile uint64_t*w;
		if(!r->held)continue;
		w=(volatile uint64_t*)(uintn_t)(r->addr+VIRT_MEMORY_START);
		/* clean lines only (nothing wrote them through the cache): see DRAM */
		cache_inv_data((void*)w,len);
		for(uint64_t pg=0;pg<r->pages;pg++){
			uint64_t phys=r->addr+pg*FMP_PAGE;
			for(uint64_t j=0;j<FMP_PAGE/8;j++)if(w[pg*FMP_PAGE/8+j]!=fmp_word(phys+j*8)){
				if(!bad&&lines<FMP_MAX_LINES){
					lines++;
					log_warn("%#llx +%u pages (%s) changed at %#llx, kept out",
						(unsigned long long)r->addr,r->pages,fmp_kind_name[r->kind],
						(unsigned long long)(phys+j*8));
				}
				bad++;
				break;
			}
		}
		fmp_stat[bad?FMP_DIRTY:FMP_CLEAN][r->kind]+=r->pages;
		if(bad){
			kept+=r->pages;
			continue;	/* stays claimed for good */
		}
		mm_page_range_unref(r->held);
		r->held=NULL;
		freed+=r->pages;
	}
	log_warn("released %llu MiB, kept out %llu MiB with changed pages",
		fmp_mib(freed),fmp_mib(kept));
	fmp_report();
	return 0;
}

REGISTER_PROBE_INIT(fmp_reclaim_check);
