/* SPDX-License-Identifier: LGPL-3.0-or-later */
/*
 * Windows kernel errata for this platform, applied through winload.
 *
 * What Qualcomm's KernelErrataPatcherLib does from an ExitBootServices
 * hook: the caller of ExitBootServices is winload's
 * OslFwpKernelSetupPhase1. Winload's own ACTLR_EL1 accesses are removed,
 * and its call into OslArm64TransferToKernel is redirected to a copy of
 * efi_nt_errata_blob placed in executable section slack; a return branch
 * reaches the original function after patching every loaded kernel module.
 * See nt-errata.S.
 */

#define TAG "efi-errata"
#include"../execution-private.h"
#include"../../domain/domain-private.h"
#include"../../domain/memory-arena.h"
#include<kernel/mm/cache.h>

#define PE_DOS_SIGNATURE 0x5A4DU
#define PE_NT_SIGNATURE 0x00004550U
#define PE_NT_OFFSET 0x3CU
#define PE_SIZE_OF_IMAGE 0x50U
/* Words holding NumberOfSections and SizeOfOptionalHeader in their high halves. */
#define PE_FILE_SECTIONS 0x04U
#define PE_FILE_OPTIONAL 0x12U
#define PE_OPTIONAL_HEADER 0x18U
#define PE_SECTION_SIZE 40U
#define PE_SECTION_VIRTUAL_SIZE 8U
#define PE_SECTION_VIRTUAL_ADDRESS 12U
#define PE_SECTION_FLAGS 36U
#define PE_SECTION_EXECUTE UINT32_C(0x20000000)
/* How far below the caller an image header may be. */
#define WINLOAD_SEARCH (16U*1024U*1024U)
/* How far beyond the function the call into it may be. */
#define CALL_SEARCH 0x300000U
#define BRANCH_RANGE (128LL*1024*1024)
#define INSN_MRS_ACTLR UINT32_C(0xD5381020)
#define INSN_MSR_ACTLR UINT32_C(0xD5181020)
#define INSN_MOVZ_ZERO UINT32_C(0xD2800000)
#define INSN_NOP UINT32_C(0xD503201F)
#define INSN_MRS_AMCNTENSET0 UINT32_C(0xD53BD2A0)
#define INSN_MRS_AA64PFR0 UINT32_C(0xD5380400)
/* How many instructions before the AMCNTENSET0_EL0 read the ID check may be. */
#define AMU_CHECK_WINDOW 4U

extern const uint8_t efi_nt_errata_blob[];
extern const uint8_t efi_nt_errata_blob_end[];

/* OslArm64TransferToKernel's offset from winload's .text by release, and the
 * instruction after the one call to it. */
static const struct{
	const char*release;
	uint32_t offset;
	uint32_t next;
}transfers[]={
	{"bromine",0x4D0,0x52800014},
	{"selenium",0x450,0xD2800002},
	{"germanium",0x080,0xD2800002},
	{"earlier",0x000,0xD2800002},
};

/* The whole function as of 10.0.28000.2269, which has it at 0x790: it moves to the kernel's stack and jumps. */
static const struct{
	uint32_t mask;
	uint32_t value;
}transfer_code[]={
	{0x9F00001F,0x90000002},	/* adrp x2, stack */
	{0xFFC003FF,0xF9400042},	/* ldr x2, [x2, #stack] */
	{0xFFFFFFFF,0x9100005F},	/* mov sp, x2 */
	{0xFFFFFFFF,0xAA0003F3},	/* mov x19, x0 */
	{0xFFFFFFFF,0xAA0103F4},	/* mov x20, x1 */
	{0xFC000000,0x94000000},	/* bl */
	{0xFFFFFFFF,0xAA1303E0},	/* mov x0, x19 */
	{0xFFFFFFFF,0xD61F0280},	/* br x20 */
};

typedef struct winload{
	efi_domain*domain;
	uint64_t base;
	uint64_t size;
	uint32_t nt;
}winload;

static bool page_access(const winload*image,uint64_t address,void**data,size_t*size){
	efi_arena_view view;
	if(!efi_arena_find_locked(image->domain,address,&view))return false;
	uint64_t base=mm_pinned_phys(view.memory);
	size_t offset=address-base;
	efi_page_record*record=efi_arena_record(&view,offset/PAGE_SIZE);
	if(!record||record->source==EFI_ALLOCATION_FREE)return false;
	if(data)*data=(uint8_t*)mm_pinned_data(view.memory)+offset;
	if(size)*size=MIN(PAGE_SIZE-offset%PAGE_SIZE,view.pages*PAGE_SIZE-offset);
	return true;
}

static bool transfer(const winload*image,uint64_t address,void*buffer,size_t size,bool write){
	if(!size)return true;
	if(image->size&&(
		address<image->base||address-image->base>image->size||size>image->size-(address-image->base)
	))return false;
	uint8_t*bytes=buffer;
	while(size){
		void*data;
		size_t chunk;
		if(!page_access(image,address,&data,&chunk))return false;
		chunk=MIN(chunk,size);
		if(write)memcpy(data,bytes,chunk);
		else memcpy(bytes,data,chunk);
		address+=chunk;
		bytes+=chunk;
		size-=chunk;
	}
	return true;
}

static bool read32(const winload*image,uint64_t address,uint32_t*value){
	return transfer(image,address,value,sizeof(*value),false);
}

static bool span(const winload*image,uint64_t address,uint64_t size){
	if(!size||address>UINT64_MAX-size)return false;
	uint64_t end=address+size;
	for(uint64_t page=address&~(uint64_t)(PAGE_SIZE-1);page<end;page+=PAGE_SIZE){
		efi_arena_view view;
		if(!efi_arena_find_locked(image->domain,page,&view))return false;
		efi_page_record*record=efi_arena_record(&view,(page-mm_pinned_phys(view.memory))/PAGE_SIZE);
		if(!record||record->source==EFI_ALLOCATION_FREE)return false;
		if(page>UINT64_MAX-PAGE_SIZE)return false;
	}
	return true;
}

static bool write32(const winload*image,uint64_t address,uint32_t value){
	if(!transfer(image,address,&value,sizeof(value),true))return false;
	size_t remaining=sizeof(value);
	while(remaining){
		void*data;
		size_t size;
		if(!page_access(image,address,&data,&size))return false;
		size=MIN(size,remaining);
		cache_inv_ins(data,size);
		address+=size;
		remaining-=size;
	}
	return true;
}

static bool locate(winload*image,uint64_t caller){
	uint32_t value,nt;
	uint64_t first=caller&~(uint64_t)(PAGE_SIZE-1);
	for(uint64_t distance=0;distance<WINLOAD_SEARCH&&first>=distance;distance+=PAGE_SIZE){
		uint64_t page=first-distance;
		if(!page_access(image,page,NULL,NULL))break;
		if(!read32(image,page,&value)||(value&0xffffU)!=PE_DOS_SIGNATURE)continue;
		if(!read32(image,page+PE_NT_OFFSET,&nt)||nt>PAGE_SIZE||!read32(image,page+nt,&value)||value!=PE_NT_SIGNATURE)continue;
		if(!read32(image,page+nt+PE_SIZE_OF_IMAGE,&value)||!value||value>UINT64_MAX-page||page+value<=caller)continue;
		image->base=page,image->size=value,image->nt=nt;
		if(!span(image,page,value)){
			image->base=image->size=0;
			continue;
		}
		return true;
	}
	return false;
}

static unsigned patch_actlr_range(const winload*image,uint64_t start,uint64_t end){
	unsigned count=0;
	for(uint64_t address=start;address+sizeof(uint32_t)<=end;address+=sizeof(uint32_t)){
		uint32_t insn;
		if(!read32(image,address,&insn))break;
		if((insn&~UINT32_C(0x1f))==INSN_MRS_ACTLR){
			if(!write32(image,address,INSN_MOVZ_ZERO|(insn&0x1f)))break;
		}else if((insn&~UINT32_C(0x1f))==INSN_MSR_ACTLR){
			if(!write32(image,address,INSN_NOP))break;
		}else continue;
		count++;
	}
	return count;
}

/* Winload's own ACTLR_EL1 accesses, in its executable sections only. */
static unsigned patch_actlr(const winload*image){
	uint32_t header,optional;
	unsigned count=0;
	if(!read32(image,image->base+image->nt+PE_FILE_SECTIONS,&header)||!read32(image,image->base+image->nt+PE_FILE_OPTIONAL,&optional))return 0;
	uint64_t table=image->base+image->nt+PE_OPTIONAL_HEADER+(optional>>16);
	for(unsigned i=0;i<(header>>16);i++){
		uint32_t size,address,flags;
		uint64_t section=table+i*PE_SECTION_SIZE;
		if(!read32(image,section+PE_SECTION_VIRTUAL_SIZE,&size)||!read32(image,section+PE_SECTION_VIRTUAL_ADDRESS,&address)||
			!read32(image,section+PE_SECTION_FLAGS,&flags))break;
		if(!(flags&PE_SECTION_EXECUTE)||address>=image->size)continue;
		count+=patch_actlr_range(image,image->base+address,image->base+MIN((uint64_t)address+size,image->size));
	}
	return count;
}

static uint32_t branch_link(uint64_t from,uint64_t to){
	return UINT32_C(0x94000000)|((uint32_t)((int64_t)(to-from)/4)&UINT32_C(0x3FFFFFF));
}

static uint32_t branch(uint64_t from,uint64_t to){
	return UINT32_C(0x14000000)|((uint32_t)((int64_t)(to-from)/4)&UINT32_C(0x3FFFFFF));
}

static bool branch_reachable(uint64_t from,uint64_t to){
	int64_t delta=(int64_t)to-(int64_t)from;
	return !(delta&3)&&delta>=-BRANCH_RANGE&&delta<BRANCH_RANGE;
}

static bool section_table(const winload*image,uint64_t*table,uint32_t*count){
	uint32_t header,optional;
	if(!read32(image,image->base+image->nt+PE_FILE_SECTIONS,&header)||
		!read32(image,image->base+image->nt+PE_FILE_OPTIONAL,&optional))return false;
	*count=header>>16;
	*table=image->base+image->nt+PE_OPTIONAL_HEADER+(optional>>16);
	return *count&&*count<256;
}

static bool loader_text_start(const winload*image,uint64_t*start){
	uint64_t table;
	uint32_t count;
	if(!section_table(image,&table,&count))return false;
	uint64_t lowest=UINT64_MAX;
	for(uint32_t i=0;i<count;i++){
		uint32_t size,address,flags;
		uint64_t section=table+(uint64_t)i*PE_SECTION_SIZE;
		if(!read32(image,section+PE_SECTION_VIRTUAL_SIZE,&size)||
			!read32(image,section+PE_SECTION_VIRTUAL_ADDRESS,&address)||
			!read32(image,section+PE_SECTION_FLAGS,&flags))return false;
		if((flags&PE_SECTION_EXECUTE)&&size&&address<lowest)lowest=address;
	}
	if(lowest==UINT64_MAX||lowest>=image->size)return false;
	*start=image->base+lowest;
	return true;
}

static bool zero_span(const winload*image,uint64_t start,uint64_t end){
	while(start<end){
		uint32_t value;
		size_t size=MIN((uint64_t)sizeof(value),end-start);
		if(!transfer(image,start,&value,size,false))return false;
		if((size==4&&value)||((size<4)&&(*(uint8_t*)&value)))return false;
		if(size<4){
			uint8_t*bytes=(uint8_t*)&value;
			for(size_t i=0;i<size;i++)if(bytes[i])return false;
		}
		start+=size;
	}
	return true;
}

/* The transfer function of a release without a known offset, 0 unless exactly one place has its instructions. */
static uint64_t find_transfer(const winload*image,uint64_t text){
	uint64_t found=0,end=MIN(text+CALL_SEARCH,image->base+image->size-ARRAY_SIZE(transfer_code)*sizeof(uint32_t));
	for(uint64_t address=text;address<end;address+=sizeof(uint32_t)){
		size_t i;
		for(i=0;i<ARRAY_SIZE(transfer_code);i++){
			uint32_t insn;
			if(!read32(image,address+i*sizeof(insn),&insn)||(insn&transfer_code[i].mask)!=transfer_code[i].value)break;
		}
		if(i<ARRAY_SIZE(transfer_code))continue;
		if(found)return 0;
		found=address;
	}
	return found;
}

static const char*redirect_transfer(const winload*image,const char**reason){
	size_t blob=(size_t)(efi_nt_errata_blob_end-efi_nt_errata_blob);
	uint64_t text;
	if(!loader_text_start(image,&text))return NULL;
	uint64_t table;
	uint32_t count;
	if(!section_table(image,&table,&count))return NULL;
	for(size_t i=0;i<=ARRAY_SIZE(transfers);i++){
		bool known=i<ARRAY_SIZE(transfers);
		uint64_t function=known?text+transfers[i].offset:find_transfer(image,text);
		if(!function)return NULL;
		uint64_t end=MIN(function+CALL_SEARCH,image->base+image->size-sizeof(uint32_t));
		for(uint64_t call=function;call<end;call+=sizeof(uint32_t)){
			uint32_t insn,next;
			if(!read32(image,call,&insn)||insn!=branch_link(call,function))continue;
			if(known&&(!read32(image,call+sizeof(insn),&next)||next!=transfers[i].next))continue;
			*reason="no executable section slack";
			for(uint32_t section_index=0;section_index<count;section_index++){
				uint32_t size,address,flags;
				uint64_t section=table+(uint64_t)section_index*PE_SECTION_SIZE;
				if(!read32(image,section+PE_SECTION_VIRTUAL_SIZE,&size)||
					!read32(image,section+PE_SECTION_VIRTUAL_ADDRESS,&address)||
					!read32(image,section+PE_SECTION_FLAGS,&flags))return NULL;
				if(!(flags&PE_SECTION_EXECUTE)||!size||address>=image->size)continue;
				if((uint64_t)address+size>image->size)continue;
				uint64_t slack=image->base+(uint64_t)address+size;
				uint64_t rounded=round_up((uint64_t)address+size,PAGE_SIZE);
				if(rounded>image->size)rounded=image->size;
				uint64_t slack_end=image->base+rounded;
				if(slack_end<slack||slack_end-slack<blob+sizeof(uint32_t)||
					!branch_reachable(call,slack)||!branch_reachable(slack+blob,function)||
					!zero_span(image,slack,slack_end))continue;
				if(!transfer(image,slack,(void*)efi_nt_errata_blob,blob,true)||
					!write32(image,slack+blob,branch(slack+blob,function)))return NULL;
				for(uint64_t address=slack;address<slack+blob+sizeof(uint32_t);){
					void*target;
					size_t size;
					if(!page_access(image,address,&target,&size))return NULL;
					size=MIN(size,slack+blob+sizeof(uint32_t)-address);
					cache_inv_ins(target,size);
					address+=size;
				}
				if(!write32(image,call,branch_link(call,slack)))return NULL;
				return known?transfers[i].release:"newer";
			}
		}
	}
	/* The bytes before the function are other loader code: never place the blob there. */
	return NULL;
}

static bool amu_scanned(const efi_arena_view*view,size_t page){
	const efi_page_record*record=efi_arena_record(view,page);
	return record->source!=EFI_ALLOCATION_FREE&&(record->type==efi_loader_code||record->type==efi_loader_data);
}

static unsigned patch_amu_view_locked(efi_domain*domain,const efi_arena_view*view){
	uint8_t*data=mm_pinned_data(view->memory);
	uintn_t base=mm_pinned_phys(view->memory);
	unsigned count=0;
	for(size_t page=0;page<view->pages;page++){
		if(!amu_scanned(view,page))continue;
		bool patched=false;
		for(size_t offset=page*PAGE_SIZE;offset<(page+1)*PAGE_SIZE;offset+=sizeof(uint32_t)){
			uint32_t insn,check;
			memcpy(&insn,data+offset,sizeof(insn));
			if((insn&~UINT32_C(0x1f))!=INSN_MRS_AMCNTENSET0)continue;
			bool guarded=false;
			for(size_t back=1;back<=AMU_CHECK_WINDOW&&!guarded;back++){
				if(offset<back*sizeof(uint32_t))break;
				size_t at=offset-back*sizeof(uint32_t);
				if(!amu_scanned(view,at/PAGE_SIZE))break;
				memcpy(&check,data+at,sizeof(check));
				guarded=(check&~UINT32_C(0x1f))==INSN_MRS_AA64PFR0;
			}
			if(!guarded)continue;
			insn=INSN_MOVZ_ZERO|(insn&0x1f);
			memcpy(data+offset,&insn,sizeof(insn));
			cache_inv_ins(data+offset,sizeof(insn));
			patched=true;
			count++;
		}
		if(patched)efi_domain_memory_reused_locked(domain,base+page*PAGE_SIZE,1);
	}
	return count;
}

/*
 * The HAL (HalpProcGetFeatureBits) reads AMCNTENSET0_EL0 whenever
 * ID_AA64PFR0_EL1 reports an AMU. Gunyah traps every AMU register and
 * emulates only some for the HLOS VM; AMCNTENSET0_EL0 is not among them, so
 * the read comes back as an undefined instruction and the kernel stops with
 * 0x1E. The blob covers it, but only once winload's transfer is recognized
 * and redirected. By ExitBootServices winload has loaded the kernel into
 * loader memory, so the read is also patched there directly, whatever
 * winload's layout: an AMCNTENSET0_EL0 read with an ID_AA64PFR0_EL1 read
 * among the four instructions before it becomes movz xN, #0 (no AMU).
 */
static unsigned patch_amu_locked(efi_domain*domain){
	efi_arena_view view;
	efi_arena_primary(domain,&view);
	unsigned count=patch_amu_view_locked(domain,&view);
	for(list*l=list_first(domain->arenas);l;l=list_next(l)){
		container_val(arena,l,efi_memory_arena,node);
		efi_arena_extra(domain,arena,&view);
		count+=patch_amu_view_locked(domain,&view);
	}
	return count;
}

unsigned efi_nt_errata_patch(efi_execution*image,uint64_t caller){
	efi_domain*domain=image->domain;
	if(image->nt_errata)return 0;
	image->nt_errata=true;
	efi_arena_view view;
	mutex_lock_uninterruptible(&domain->lock);
	unsigned amu=patch_amu_locked(domain);
	log_info("Runtime %llu: %u AMCNTENSET0_EL0 reads patched in loaded images",(unsigned long long)domain->id,amu);
	if(!efi_arena_find_locked(domain,caller,&view)){
		mutex_unlock(&domain->lock);
		log_warn("Runtime %llu: ExitBootServices caller %#llx is outside Runtime memory",
			(unsigned long long)domain->id,(unsigned long long)caller);
		return 0;
	}
	winload loader={
		.domain=domain,
	};
	if(!locate(&loader,caller)){
		mutex_unlock(&domain->lock);
		log_warn("Runtime %llu: no loader image below ExitBootServices caller %#llx",
			(unsigned long long)domain->id,(unsigned long long)caller);
		return 0;
	}
	/* Only a loader with the Windows transfer is touched at all. */
	const char*reason="unknown loader transfer layout";
	const char*release=redirect_transfer(&loader,&reason);
	unsigned actlr=release?patch_actlr(&loader):0;
	/* Derived views of these pages, such as patched shadows, are stale. */
	efi_domain_memory_reused_locked(domain,loader.base,loader.size/PAGE_SIZE);
	mutex_unlock(&domain->lock);
	if(release)log_info("Runtime %llu: kernel errata patched (%s loader)",(unsigned long long)domain->id,release);
	else log_warn("Runtime %llu: kernel errata not patched: %s",(unsigned long long)domain->id,reason);
	log_verb("Runtime %llu: loader at %#llx, %u ACTLR_EL1 accesses patched",
		(unsigned long long)domain->id,(unsigned long long)loader.base,actlr);
	return actlr;
}

#if defined(CONFIG_SELFTEST)
bool efi_nt_errata_test_locate(efi_domain*domain,uint64_t caller,uint64_t*base,uint64_t*size){
	if(!domain||!base||!size)return false;
	winload image={.domain=domain};
	mutex_lock_uninterruptible(&domain->lock);
	bool found=locate(&image,caller);
	mutex_unlock(&domain->lock);
	if(!found)return false;
	*base=image.base;
	*size=image.size;
	return true;
}
#endif
