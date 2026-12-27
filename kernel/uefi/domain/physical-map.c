/* SPDX-License-Identifier: LGPL-3.0-or-later */

#include"domain-private.h"
#include"physical-map-private.h"
#include<efi/efi_spec.h>
#include<kernel/core/kernel.h>
#include<kernel/core/log.h>
#include<kernel/mm/memory.h>
#include<kernel/mm/unusable.h>
#include<kernel/core/kexec.h>
#include<kernel/firmware/efi-rt.h>

/* Host RAM the host is not using, kept as a run of its own until it is cut into blocks. */
#define EFI_MAP_HOST_FREE efi_max_memory_type
/*
 * Free host RAM is offered a whole aligned block at a time; what is left of a
 * free run goes as BootServicesData with the host pages around it. The host's
 * pages are scattered through RAM: page by page the map runs to thousands of
 * descriptors, where a boot library keeps room for a few hundred.
 */
#define EFI_MAP_HOST_BLOCK (UINT64_C(2)*0x100000)

/*
 * A kexec bitmap can split RAM into thousands of runs. Keep room for
 * loader allocations in the loader's bootstrap map (EFI_MAP_LOADER_LIMIT).
 * Scratch is protected by efi_map_snapshot_lock. The private types never
 * reach the cache.
 */
/* Leave most descriptors for reservations, images and host data. */
#define EFI_MAP_FREE_RUNS 24U
#define EFI_MAP_HOST_DATA ((efi_memory_type)(efi_max_memory_type+1))
static efi_memory_descriptor compact_map[EFI_MAP_TARGET+1];

typedef struct map_builder{
	bool compact;
	size_t buffered;
	uint64_t withheld;
	uint64_t conventional,largest_free;
	/*
	 * In pages an image can write meanwhile: no count or address in it is
	 * read back, only the sizes, which decide which runs a full one keeps.
	 */
	axrm_table*deferred;
	size_t deferred_count;
	/* Runs a full table had no place for: reserved, and lost to the next OS. */
	size_t lost_runs;
	uint64_t lost;
	efi_memory_map_emit emit;
	void*data;
	/* The run being collected, and the descriptor output grows. */
	efi_memory_descriptor pending;
	efi_memory_descriptor merged;
	size_t count;
	int error;
	/* The map is kept for later calls under its key; NULL once that fails. */
	efi_memory_descriptor*kept;
	size_t kept_capacity;
}map_builder;

static void keep(map_builder*builder,const efi_memory_descriptor*descriptor){
	if(!builder->kept)return;
	if(builder->count==builder->kept_capacity){
		size_t capacity=builder->kept_capacity*2;
		efi_memory_descriptor*grown=realloc(builder->kept,capacity*sizeof(*grown));
		if(!grown){
			free(builder->kept);
			builder->kept=NULL;
			return;
		}
		builder->kept=grown;
		builder->kept_capacity=capacity;
	}
	builder->kept[builder->count]=*descriptor;
}

static bool extends(const efi_memory_descriptor*run,const efi_memory_descriptor*descriptor){
	return run->pages&&run->type==descriptor->type&&run->attribute==descriptor->attribute&&
		run->physical_start.uintn+run->pages*PAGE_SIZE==descriptor->physical_start.uintn;
}

static void flush_merged(map_builder*builder){
	if(builder->emit)builder->error=builder->emit(&builder->merged,builder->count,builder->data);
	keep(builder,&builder->merged);
	builder->count++;
}

static void merge(map_builder*builder,const efi_memory_descriptor*descriptor){
	if(builder->error)return;
	if(extends(&builder->merged,descriptor)){
		builder->merged.pages+=descriptor->pages;
		return;
	}
	if(builder->merged.pages)flush_merged(builder);
	builder->merged=*descriptor;
}

static void publish(map_builder*builder,efi_memory_descriptor entry){
	if(entry.type==EFI_MAP_HOST_DATA)entry.type=efi_bs_data;
	if(entry.type==EFI_MAP_HOST_FREE){
		builder->conventional+=entry.pages;
		builder->largest_free=MAX(builder->largest_free,entry.pages);
		entry.type=efi_conventional_memory;
	}
	merge(builder,&entry);
}

static void drain(map_builder*builder){
	for(size_t i=0;i<builder->buffered;i++)publish(builder,compact_map[i]);
	builder->buffered=0;
}

/*
 * On fragmented boots even the largest free run may be below 256 MiB.
 * Folding every such run into BootServicesData leaves the loader with
 * very little conventional memory before ExitBootServices. Keep a
 * bounded set of the largest runs while we can defer small host islands.
 * Never reclassify an EFI allocation or span an address hole.
 */
static bool neighbours(const efi_memory_descriptor*left,const efi_memory_descriptor*right){
	return left->attribute==right->attribute&&
		left->physical_start.uintn+left->pages*PAGE_SIZE==right->physical_start.uintn;
}

static void sift(axrm_run*runs,size_t at){
	axrm_run run=runs[at];
	for(size_t child;(child=at*2+1)<AXRM_RUNS;at=child){
		if(child+1<AXRM_RUNS&&runs[child+1].pages<runs[child].pages)child++;
		if(runs[child].pages>=run.pages)break;
		runs[at]=runs[child];
	}
	runs[at]=run;
}

/* Only RAM this kernel owns whole may be named in the table. */
static bool deferrable(const map_builder*builder,const efi_memory_descriptor*entry){
	uintn_t base=entry->physical_start.uintn;
	size_t bytes=entry->pages*PAGE_SIZE;
	return builder->deferred&&!mm_range_has_unusable(base,bytes)&&!kexec_physical_reserved_range(base,bytes);
}

/*
 * A full table becomes a heap with its smallest run first, and keeps the
 * largest runs. The next OS goes without the others, and without every run
 * the table may not name, which costs little; a map with a descriptor for
 * each of them is one its loader cannot take.
 */
static void withhold(map_builder*builder,const efi_memory_descriptor*entry){
	axrm_table*table=builder->deferred;
	axrm_run run={entry->physical_start.uintn,entry->pages};
	if(!deferrable(builder,entry)){
		builder->lost_runs++;
		builder->lost+=run.pages;
		return;
	}
	if(builder->deferred_count<AXRM_RUNS){
		builder->withheld+=run.pages;
		table->runs[builder->deferred_count++]=run;
		if(builder->deferred_count==AXRM_RUNS)for(size_t i=AXRM_RUNS/2;i--;)sift(table->runs,i);
		return;
	}
	builder->lost_runs++;
	if(run.pages<=table->runs[0].pages){
		builder->lost+=run.pages;
		return;
	}
	builder->lost+=table->runs[0].pages;
	builder->withheld+=run.pages-table->runs[0].pages;
	table->runs[0]=run;
	sift(table->runs,0);
}

/* An entry that can join its neighbours, the descriptors this saves, and the pages it costs for two of them. */
typedef struct map_candidate{
	size_t at,saved;
	uint64_t cost;
	bool fold;
}map_candidate;

/* A candidate that saves nothing is none. */
static bool cheaper(const map_candidate*candidate,const map_candidate*best){
	return candidate->saved&&(!best->saved||candidate->cost<best->cost);
}

static size_t adjoining(const map_builder*builder,size_t at,efi_memory_type type){
	const efi_memory_descriptor*entry=compact_map+at;
	return (at&&entry[-1].type==type&&neighbours(entry-1,entry))+
		(at+1<builder->buffered&&entry[1].type==type&&neighbours(entry,entry+1));
}

static bool host_run(const efi_memory_descriptor*entry){
	return entry->type==EFI_MAP_HOST_FREE||entry->type==EFI_MAP_HOST_DATA;
}

/*
 * Fold a free run into the host data beside it, which costs the loader memory
 * but the next OS none, or withhold a run beside reserved memory. An island
 * between two reservations goes first. A spare is any other host data to
 * withhold. A free run between reservations goes only when it is cheaper and
 * many are left, or when nothing else can. Folding a run of 256 MiB or more
 * comes after that, and the first and last run, which may yet gain a
 * neighbour, come last.
 */
static bool compact_one(map_builder*builder){
	map_candidate block={0},large={0},island={0},spare={0},given={0},outer={0};
	size_t free_runs=0;
	for(size_t i=0;i<builder->buffered;i++){
		efi_memory_descriptor*entry=compact_map+i;
		bool free_run=entry->type==EFI_MAP_HOST_FREE;
		if(!host_run(entry))continue;
		if(free_run)free_runs++;
		map_candidate candidate={.at=i,.saved=free_run?adjoining(builder,i,EFI_MAP_HOST_DATA):0};
		candidate.fold=candidate.saved;
		if(!candidate.fold)candidate.saved=adjoining(builder,i,efi_reserved_memory_type);
		candidate.cost=candidate.saved==2?entry->pages:entry->pages*2;
		map_candidate*kind=&spare;
		if(!i||i+1==builder->buffered)kind=&outer;
		else if(candidate.fold)kind=entry->pages<128*(EFI_MAP_HOST_BLOCK/PAGE_SIZE)?&block:&large;
		else if(free_run)kind=&given;
		else if(candidate.saved==2&&cheaper(&candidate,&island)&&(!builder->deferred||deferrable(builder,entry)))kind=&island;
		if(cheaper(&candidate,kind))*kind=candidate;
	}
	bool many=free_runs>EFI_MAP_FREE_RUNS;
	/* What the table names is not lost, so a deferrable island beats a smaller spare. */
	map_candidate best=island;
	if(!best.saved||(!builder->deferred&&cheaper(&spare,&best)))best=spare;
	if(best.saved?!builder->deferred&&many&&cheaper(&given,&best):!block.saved)best=given;
	if(block.saved&&(!best.saved||many))best=block;
	if(!best.saved)best=large;
	if(!best.saved)best=outer;
	if(!best.saved)return false;
	size_t remove=best.saved;
	efi_memory_descriptor*entry=compact_map+best.at;
	if(!best.fold)withhold(builder,entry);
	entry->type=best.fold?EFI_MAP_HOST_DATA:efi_reserved_memory_type;
	if(best.at&&extends(entry-1,entry))entry--;
	for(size_t i=1;i<=remove;i++)entry->pages+=entry[i].pages;
	builder->buffered-=remove;
	memmove(entry+1,entry+1+remove,(builder->buffered-(entry-compact_map)-1)*sizeof(*entry));
	return true;
}

static void offer(map_builder*builder,const efi_memory_descriptor*entry){
	if(!builder->compact){
		publish(builder,*entry);
		return;
	}
	if(builder->buffered&&extends(compact_map+builder->buffered-1,entry)){
		compact_map[builder->buffered-1].pages+=entry->pages;
		return;
	}
	compact_map[builder->buffered++]=*entry;
	if(builder->buffered>EFI_MAP_TARGET&&!compact_one(builder)){
		/*
		 * Nothing here may be left out. Let the oldest go and shorten what
		 * follows. It can never save a descriptor later: a host run could join
		 * any reservation or host run beside it, and would be a candidate now.
		 */
		publish(builder,compact_map[0]);
		builder->buffered--;
		memmove(compact_map,compact_map+1,builder->buffered*sizeof(*compact_map));
	}
}

static void flush_pending(map_builder*builder){
	const efi_memory_descriptor*run=&builder->pending;
	if(run->type!=EFI_MAP_HOST_FREE){
		offer(builder,run);
		return;
	}
	uint64_t start=run->physical_start.uintn,end=start+run->pages*PAGE_SIZE;
	uint64_t first=round_up(start,EFI_MAP_HOST_BLOCK),last=end&~(EFI_MAP_HOST_BLOCK-1);
	if(first>=last)first=last=end;
	const efi_memory_descriptor parts[]={
		{.type=EFI_MAP_HOST_DATA,.physical_start.uintn=start,.pages=(first-start)/PAGE_SIZE,.attribute=run->attribute},
		{.type=EFI_MAP_HOST_FREE,.physical_start.uintn=first,.pages=(last-first)/PAGE_SIZE,.attribute=run->attribute},
		{.type=EFI_MAP_HOST_DATA,.physical_start.uintn=last,.pages=(end-last)/PAGE_SIZE,.attribute=run->attribute},
	};
	for(size_t i=0;i<ARRAY_SIZE(parts);i++)if(parts[i].pages)offer(builder,&parts[i]);
}

static void append(map_builder*builder,const efi_memory_descriptor*descriptor){
	efi_memory_descriptor*pending=&builder->pending;
	if(builder->error)return;
	if(extends(pending,descriptor)){
		pending->pages+=descriptor->pages;
		return;
	}
	if(pending->pages)flush_pending(builder);
	*pending=*descriptor;
}

static void finish(map_builder*builder){
	if(!builder->error&&builder->pending.pages)flush_pending(builder);
	/*
	 * The limit is kept here, whatever was let go on the way: that part has
	 * nothing left to save, so the map ends above it only when none of it has.
	 */
	while(builder->compact&&builder->count+(builder->merged.pages!=0)+builder->buffered>EFI_MAP_LOADER_LIMIT&&
		compact_one(builder));
	if(!builder->error)drain(builder);
	if(!builder->error&&builder->merged.pages)flush_merged(builder);
}

size_t efi_map_compact_runs(const axrm_run*runs,size_t count,size_t fixed,axrm_table*table,uint64_t*lost){
	static const efi_memory_type around[]={efi_reserved_memory_type,EFI_MAP_HOST_DATA,efi_loader_data,EFI_MAP_HOST_DATA};
	map_builder builder={.compact=true,.deferred=table};
	mutex_lock_uninterruptible(&efi_map_snapshot_lock);
	for(size_t i=0;i<fixed*ARRAY_SIZE(around);i++){
		efi_memory_descriptor page={.type=around[i%ARRAY_SIZE(around)],.pages=1,.attribute=EFI_RAM_CACHE_CAPABILITIES,
			.physical_start.uintn=runs[0].base-(fixed*ARRAY_SIZE(around)-i)*PAGE_SIZE};
		append(&builder,&page);
	}
	for(size_t i=0;i<count;i++){
		uint64_t end=runs[i].base+runs[i].pages*PAGE_SIZE;
		efi_memory_descriptor run={.type=EFI_MAP_HOST_FREE,.physical_start.uintn=runs[i].base,
			.pages=runs[i].pages,.attribute=EFI_RAM_CACHE_CAPABILITIES};
		append(&builder,&run);
		if(i+1==count)break;
		run.type=efi_reserved_memory_type;
		run.physical_start.uintn=end;
		run.pages=(runs[i+1].base-end)/PAGE_SIZE;
		append(&builder,&run);
	}
	finish(&builder);
	mutex_unlock(&efi_map_snapshot_lock);
	if(table)table->count=builder.deferred_count;
	*lost=builder.lost;
	return builder.count;
}

static efi_status replay(efi_domain*domain,efi_memory_map_emit emit,void*data,size_t*count){
	for(size_t i=0;emit&&i<domain->map_cache_count;i++)
		if(emit(&domain->map_cache[i],i,data))return EFI_INVALID_PARAMETER;
	*count=domain->map_cache_count;
	return EFI_SUCCESS;
}

static uint64_t firmware_description(uint64_t address,uint64_t end,efi_memory_descriptor*descriptor){
	efi_memory_descriptor*entry;
	if(!efi_rt.map.map||efi_rt.map.desc_size<sizeof(*entry))return end;
	FOREACH_MAP(entry,&efi_rt.map){
		uint64_t start=entry->physical_start.uintn,length;
		if(!entry->pages||entry->pages>UINT64_MAX/PAGE_SIZE)continue;
		length=entry->pages*PAGE_SIZE;
		if(start>UINT64_MAX-length)continue;
		if(start>address){
			end=MIN(end,start);
			continue;
		}
		if(address-start>=length)continue;
		switch(entry->type){
			case efi_rs_code:case efi_rs_data:
			case efi_acpi_reclaim_memory:case efi_acpi_memory_nvs:
			case efi_unusable_memory:case efi_pal_code:case efi_persistent_memory:
				descriptor->type=entry->type;
				descriptor->attribute=entry->attribute;
				break;
			default:break;
		}
		return MIN(end,start+length);
	}
	return end;
}

/* A page a Runtime or the kernel image owns keeps its own type and protection. */
static void owned_page(efi_memory_descriptor*descriptor,efi_memory_type type,uint32_t prot){
	descriptor->type=type;
	if(!(prot&VM_EXEC))descriptor->attribute|=EFI_MEMORY_XP;
	if(!(prot&VM_WRITE))descriptor->attribute|=EFI_MEMORY_RO;
	if(!(prot&VM_READ))descriptor->attribute|=EFI_MEMORY_RP;
	if(type==efi_rs_code||type==efi_rs_data)descriptor->attribute|=EFI_MEMORY_RUNTIME;
}

static efi_memory_type host_page(const memory_map*range,mm_physical_use use,bool reserved){
	if(reserved)return efi_reserved_memory_type;
	if(range->type==MEM_HEAP&&use==MM_PHYSICAL_FREE)return EFI_MAP_HOST_FREE;
	if(use==MM_PHYSICAL_UNMANAGED)return efi_reserved_memory_type;
	/* Host pages are all reclaimed at ExitBootServices. One type keeps the
	 * map short: a boot library may hold only a few hundred descriptors. */
	return EFI_MAP_HOST_DATA;
}

static void scan_range(map_builder*builder,const memory_map*range,efi_map_capture_cursor*cursor){
	uint64_t end=range->base+range->size;
	if(range->type!=MEM_HEAP&&range->type!=MEM_KERNEL){
		for(uint64_t address=range->base;address<end;){
			efi_memory_descriptor descriptor={0};
			descriptor.physical_start.uintn=address;
			descriptor.type=range->type==MEM_MMIO?efi_mmio:efi_reserved_memory_type;
			/* An OS only maps MMIO it was told the firmware still needs:
			 * without EFI_MEMORY_RUNTIME the console and the interrupt
			 * controller are gone the moment the loader switches to its
			 * own page tables. */
			descriptor.attribute=range->type==MEM_MMIO
				?EFI_MEMORY_UC|EFI_MEMORY_XP|EFI_MEMORY_RUNTIME
				:EFI_RAM_CACHE_CAPABILITIES;
			uint64_t next=end;
			if(range->type==MEM_FIRMWARE)next=firmware_description(address,end,&descriptor);
			if(next<=address||next%PAGE_SIZE){
				builder->error=EINVAL;
				return;
			}
			descriptor.pages=(next-address)/PAGE_SIZE;
			append(builder,&descriptor);
			address=next;
		}
		return;
	}
	bool image_range=efi_kernel_image_intersects(range->base,range->size);
	for(uintn_t address=range->base;address<end;){
		size_t count=0;
		const efi_map_page_snapshot*pages=efi_map_capture_next(cursor,(end-address)/PAGE_SIZE,&count);
		if(!pages){
			builder->error=EINVAL;
			return;
		}
		/* Pages go a run at a time: equal neighbours merge into one descriptor
		 * anyway, and a loader rebuilds this map after nearly every allocation. */
		for(size_t i=0;i<count;){
			efi_memory_descriptor descriptor={0};
			uintn_t physical=address+i*PAGE_SIZE;
			const efi_map_page_snapshot*page=&pages[i];
			size_t run=1;
			descriptor.physical_start.uintn=physical;
			descriptor.attribute=EFI_RAM_CACHE_CAPABILITIES;
			if(!image_range&&range->type==MEM_HEAP&&page->use==MM_PHYSICAL_FREE&&!page->overlaid){
				/* a free page is reserved when it is not fit for the next system */
				bool reserved=false;
				size_t span=kexec_physical_reserved_extent(physical,(uint64_t)(count-i)*PAGE_SIZE,&reserved)/PAGE_SIZE;
				while(run<span&&pages[i+run].use==MM_PHYSICAL_FREE&&!pages[i+run].overlaid)run++;
				descriptor.type=host_page(range,page->use,reserved);
			}else if(image_range){
				uint32_t prot=page->prot;
				efi_memory_type type=page->type;
				if(efi_kernel_image_page(physical,&type,&prot)||page->overlaid)owned_page(&descriptor,type,prot);
				else descriptor.type=host_page(range,page->use,kexec_physical_reserved(physical));
			}else if(page->overlaid){
				while(i+run<count&&pages[i+run].overlaid&&pages[i+run].type==page->type&&pages[i+run].prot==page->prot)run++;
				owned_page(&descriptor,page->type,page->prot);
			}else{
				bool reserved=false;
				size_t span=kexec_physical_reserved_extent(physical,(uint64_t)(count-i)*PAGE_SIZE,&reserved)/PAGE_SIZE;
				descriptor.type=host_page(range,page->use,reserved);
				while(run<span&&!pages[i+run].overlaid&&!(range->type==MEM_HEAP&&pages[i+run].use==MM_PHYSICAL_FREE)&&
					host_page(range,pages[i+run].use,reserved)==descriptor.type)run++;
			}
			descriptor.pages=run;
			append(builder,&descriptor);
			if(builder->error)return;
			i+=run;
		}
		address+=count*PAGE_SIZE;
	}
}

/*
 * The key follows the Runtimes' page ownership and new handoff reservations
 * only. What the host does with its own pages leaves it alone: they all go to
 * the OS at ExitBootServices, and a page offered as free that the host takes
 * in between is moved out of the way when a loader asks for it by address.
 */
static uint64_t map_key(void){
	return efi_inventory_generation()^(kexec_reserved_generation()<<48);
}

bool efi_domain_map_key_current(efi_domain*domain,uintn_t key){
	if(domain&&domain->handoff==EFI_HANDOFF_VM)return key==__atomic_load_n(&domain->memory_generation,__ATOMIC_ACQUIRE);
	return domain&&key==map_key();
}

static efi_status guest_map(efi_domain*domain,efi_memory_map_emit emit,void*data,size_t*count,uintn_t*key){
	mutex_lock_uninterruptible(&domain->lock);
	size_t capacity=0;
	efi_status status=efi_domain_guest_map_locked(domain,NULL,&capacity,NULL);
	if(status!=EFI_BUFFER_TOO_SMALL)goto done;
	efi_memory_descriptor*map=calloc(capacity,sizeof(*map));
	if(!map){status=EFI_OUT_OF_RESOURCES;goto done;}
	*count=capacity;
	uint64_t generation;
	status=efi_domain_guest_map_locked(domain,map,count,&generation);
	if(status==EFI_SUCCESS){
		*key=generation;
		for(size_t i=0;emit&&i<*count;i++)if(emit(map+i,i,data)){
			status=EFI_INVALID_PARAMETER;
			break;
		}
	}
	free(map);
done:
	mutex_unlock(&domain->lock);
	return status;
}

efi_status efi_domain_walk_memory_map(efi_domain*domain,efi_memory_map_emit emit,void*data,size_t*count,uintn_t*key){
	efi_status status=EFI_OUT_OF_RESOURCES;
	if(!domain||!count||!key)return EFI_INVALID_PARAMETER;
	if(domain->handoff==EFI_HANDOFF_VM)return guest_map(domain,emit,data,count,key);
	mutex_lock_uninterruptible(&efi_map_snapshot_lock);
	for(;;){
		mm_inventory_capture_guard guard;
		size_t ranges=0;
		mutex_lock_uninterruptible(&domain->lock);
		bool live=domain->state==EFI_DOMAIN_LIVE;
		mutex_unlock(&domain->lock);
		if(!live){
			status=EFI_ABORTED;
			break;
		}
		uint64_t stable=map_key();
		if(domain->map_cache&&domain->map_cache_key==stable&&
			mm_inventory_snapshot_valid(domain->map_cache_inventory_version)){
			/* Scanning every RAM page takes a loader's GetMemoryMap ~100ms. */
			status=replay(domain,emit,data,count);
			if(status==EFI_SUCCESS)*key=stable;
			break;
		}
		if(!mm_inventory_capture_begin(&guard)){
			task_yield();
			continue;
		}
		int captured=efi_map_capture(domain,&ranges);
		uint64_t inventory_version=guard.version;
		mm_inventory_capture_end(&guard);
		/* The key must name exactly the Runtime state this capture saw. */
		if(!captured&&map_key()!=stable){
			task_yield();
			continue;
		}
		if(captured){
			status=captured==EINVAL?EFI_INVALID_PARAMETER:EFI_OUT_OF_RESOURCES;
			break;
		}
		/* Formatting and output may change memory. This map and key describe the locked capture. */
		axrm_table*table=domain->deferred_ram;
		map_builder builder={.emit=emit,.data=data,.compact=mm_unusable_active(),.deferred=table};
		if(table){
			table->count=0;
			memset(table->runs,0,sizeof(table->runs));
		}
		if((builder.kept=malloc(64*sizeof(*builder.kept))))builder.kept_capacity=64;
		efi_map_capture_cursor cursor={.chunk=efi_map_snapshot_chunks};
		for(size_t i=0;i<ranges&&!builder.error;i++)scan_range(&builder,&efi_map_snapshot_ranges[i],&cursor);
		finish(&builder);
		if(table){
			table->count=builder.error?0:builder.deferred_count;
			uint8_t sum=0;
			for(size_t k=0;k<sizeof(*table);k++)sum+=((uint8_t*)table)[k];
			table->header[9]-=sum;
		}
		if(!builder.error&&!domain->map_cache&&builder.compact)
			log_info("EFI handover map: %zu descriptors, %llu KiB withheld for fragmentation, %llu KiB host free, largest %llu KiB",
				builder.count,(unsigned long long)(builder.withheld*(PAGE_SIZE/1024)),
				(unsigned long long)(builder.conventional*(PAGE_SIZE/1024)),
				(unsigned long long)(builder.largest_free*(PAGE_SIZE/1024)));
		if(!builder.error){
			bool too_long=builder.compact&&builder.count>EFI_MAP_LOADER_LIMIT;
			if(too_long&&!domain->map_too_long)
				log_error("EFI handover map: %zu descriptors, more than the %u a Windows loader takes: too many EFI allocations",
					builder.count,EFI_MAP_LOADER_LIMIT);
			domain->map_too_long=too_long;
		}
		if(!builder.error&&!domain->map_cache&&builder.lost_runs)
			log_warn("EFI handover map: RAM is in too many pieces, the next OS goes without %zu small ones, %llu KiB",
				builder.lost_runs,(unsigned long long)(builder.lost*(PAGE_SIZE/1024)));
		if(builder.error){
			free(builder.kept);
			status=EFI_INVALID_PARAMETER;
			break;
		}
		if(builder.kept){
			free(domain->map_cache);
			domain->map_cache=builder.kept;
			domain->map_cache_count=builder.count;
			domain->map_cache_key=stable;
			domain->map_cache_inventory_version=inventory_version;
		}
		*count=builder.count;
		*key=stable;
		status=EFI_SUCCESS;
		break;
	}
	mutex_unlock(&efi_map_snapshot_lock);
	return status;
}

void efi_memory_descriptor_loader_view(efi_memory_descriptor*descriptor){
	descriptor->attribute&=~(uint64_t)EFI_MEMORY_ACCESS_MASK;
}

typedef struct kernel_map_output{
	efi_memory_descriptor*map;
	size_t capacity;
}kernel_map_output;

static int kernel_emit(const efi_memory_descriptor*descriptor,size_t index,void*data){
	kernel_map_output*output=data;
	if(output->map&&index<output->capacity)output->map[index]=*descriptor;
	return 0;
}

efi_status efi_domain_get_memory_map(efi_domain*domain,efi_memory_descriptor*map,size_t*count,uintn_t*key){
	if(!count)return EFI_INVALID_PARAMETER;
	kernel_map_output output={.map=map,.capacity=*count};
	efi_status status=efi_domain_walk_memory_map(domain,kernel_emit,&output,count,key);
	if(status==EFI_SUCCESS&&(!map||*count>output.capacity))return EFI_BUFFER_TOO_SMALL;
	return status;
}
