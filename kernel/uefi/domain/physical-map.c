/* SPDX-License-Identifier: LGPL-3.0-or-later */

#include"domain-private.h"
#include"physical-map-private.h"
#include<efi/efi_spec.h>
#include<kernel/core/kernel.h>
#include<kernel/mm/memory.h>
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

typedef struct map_builder{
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

static void flush_pending(map_builder*builder){
	const efi_memory_descriptor*run=&builder->pending;
	if(run->type!=EFI_MAP_HOST_FREE){
		merge(builder,run);
		return;
	}
	uint64_t start=run->physical_start.uintn,end=start+run->pages*PAGE_SIZE;
	uint64_t first=round_up(start,EFI_MAP_HOST_BLOCK),last=end&~(EFI_MAP_HOST_BLOCK-1);
	if(first>=last)first=last=end;
	const efi_memory_descriptor parts[]={
		{.type=efi_bs_data,.physical_start.uintn=start,.pages=(first-start)/PAGE_SIZE,.attribute=run->attribute},
		{.type=efi_conventional_memory,.physical_start.uintn=first,.pages=(last-first)/PAGE_SIZE,.attribute=run->attribute},
		{.type=efi_bs_data,.physical_start.uintn=last,.pages=(end-last)/PAGE_SIZE,.attribute=run->attribute},
	};
	for(size_t i=0;i<ARRAY_SIZE(parts);i++)if(parts[i].pages)merge(builder,&parts[i]);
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
	if(!builder->error&&builder->merged.pages)flush_merged(builder);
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
	if(range->type==MEM_HEAP&&use==MM_PHYSICAL_UNMANAGED)return efi_reserved_memory_type;
	/* Host pages are all reclaimed at ExitBootServices. One type keeps the
	 * map short: a boot library may hold only a few hundred descriptors. */
	return efi_bs_data;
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
				while(i+run<count&&pages[i+run].use==MM_PHYSICAL_FREE&&!pages[i+run].overlaid)run++;
				descriptor.type=EFI_MAP_HOST_FREE;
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
		map_builder builder={.emit=emit,.data=data};
		if((builder.kept=malloc(64*sizeof(*builder.kept))))builder.kept_capacity=64;
		efi_map_capture_cursor cursor={.chunk=efi_map_snapshot_chunks};
		for(size_t i=0;i<ranges&&!builder.error;i++)scan_range(&builder,&efi_map_snapshot_ranges[i],&cursor);
		finish(&builder);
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
