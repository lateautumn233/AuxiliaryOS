/*
 *
 * Copyright (C) 2023 BigfootACA <bigfoot@classfun.cn>
 *
 * SPDX-License-Identifier: LGPL-3.0-or-later
 *
 * Generate physical memory map and initialize
 *
 * The map is a flat array kept sorted by base address and, after every
 * mutation, free of overlaps. Ranges arrive from the device tree, from UEFI,
 * from the kernel image layout and from every device that claims an MMIO
 * window, in no particular order and freely overlapping one another, so the
 * interesting part is not storing them but deciding who wins.
 *
 * That decision is made in one place, by mem_type_priority(). It used to be
 * an emergent property of the order the mem_type enum happened to be
 * declared in, which meant that reordering the enum would silently have made
 * the kernel image allocatable.
 *
 * Normalization is a sweep line: every range contributes a start and an end
 * event, the events are sorted once, and one left to right pass emits the
 * winning type for each gap between consecutive boundaries. Partial overlaps,
 * containment, exact duplicates and three way pileups all fall out of the
 * same pass, and the pass cannot loop because it is a single walk over a
 * fixed event list.
 *
 */

#define TAG "mm"
#include<defines.h>
#include<assert.h>
#include<stdint.h>
#include<limits.h>
#include<errno.h>
#include<stdbool.h>
#include<stdlib.h>
#include<stddef.h>
#include<string.h>
#include<libfdt.h>
#include<list.h>
#include<kernel/core/kernel.h>
#include<kernel/core/fdt.h>
#include<kernel/core/sections.h>
#include<kernel/core/spinlock.h>
#include<kernel/core/driver.h>
#include<kernel/mm/memory.h>
#include<kernel/core/log.h>
#include<kernel/mm/inventory.h>
#include<kernel/mm/inventory-capture.h>
#include<kernel/task/sync.h>

/*
 * The live map, and a scratch array the sweep writes into. Static rather
 * than allocated: a physical memory map has a natural size of a couple of
 * dozen entries, and keeping it out of the heap means the map does not
 * depend on the allocator that is itself built from it.
 */
static memory_map phy_map[MEM_MAP_MAX];
static size_t phy_map_count=0;
/*
 * Raw entries are appended and normalized once instead of after every
 * single append. A firmware device tree easily contributes a hundred
 * reservations before the first reader asks, and normalizing after each one
 * made building the early map quadratic: on an SDM845 tree it was most of
 * the time between the arch timer line and the memory size line.
 */
static bool phy_map_dirty=false;
/* Bumped by every change to what the map describes (not by normalizing):
 * a cached view, such as a firmware device window, revalidates on change. */
static uint64_t phy_map_generation=0;
bool mem_map_initialized=false;
static spinlock map_lock=spinlock_initiator;
/* Self tests only: runs under map_lock between an insertion and its bump. */
static void(*publish_hook)(void);
REGISTER_MM_INVENTORY_LOCK(physical_map,&map_lock);
static mutex ram_registration_lock=mutex_initiator("mm-ram-registration");
static uint64_t phy_reservation_generation=1;

static bool is_phy_reservation_type(mem_type type){
	return type==MEM_RESERVED||type==MEM_FIRMWARE;
}

/*
 * Who wins where two ranges overlap. Higher wins.
 *
 * This is the whole policy of the memory map and the only place it is
 * written down. The values are deliberately not the mem_type enum values:
 * the enum is an identifier list and reordering it must not change what the
 * kernel considers usable memory.
 */
static unsigned mem_type_priority(mem_type type){
	switch(type){
		// the weakest claim there is: anything else carves it up
		case MEM_AVAILABLE: return 0;
		// available memory that has already been given to the allocator
		case MEM_HEAP:      return 1;
		case MEM_FIRMWARE:  return 2;
		// a device window overrides ordinary memory
		case MEM_MMIO:      return 3;
		// nothing may take the kernel image away, least of all a device
		case MEM_KERNEL:    return 4;
		// the strongest: reserved means reserved
		case MEM_RESERVED:  return 5;
		default:            return 0;
	}
}

/*
 * Two ranges are the same kind of thing, and so may be coalesced, when
 * everything a caller can observe about them matches.
 */
static bool same_kind(const memory_map*a,const memory_map*b){
	if(a->type!=b->type)return false;
	if(a->flags.num!=b->flags.num)return false;
	return strncmp(a->name,b->name,sizeof(a->name))==0;
}

/*
 * MEM_HEAP entries are never coalesced. Each one names a range that was
 * handed to mm_page_add_range() separately, and keeping them apart keeps the
 * printed map matching what the page allocator was actually given.
 */
static bool may_coalesce(const memory_map*a,const memory_map*b){
	if(a->type==MEM_HEAP||b->type==MEM_HEAP)return false;
	return same_kind(a,b);
}

// ---------------------------------------------------------------- the sweep

struct sweep_event{
	uint64_t addr;
	// which entry this boundary belongs to, and whether it opens or closes it
	size_t index;
	bool open;
};

// insertion sort over the events: N is small and this keeps ties stable
static void sort_events(struct sweep_event*ev,size_t n){
	size_t i,j;
	struct sweep_event tmp;
	for(i=1;i<n;i++){
		tmp=ev[i];
		for(j=i;j>0&&ev[j-1].addr>tmp.addr;j--)ev[j]=ev[j-1];
		ev[j]=tmp;
	}
}

/*
 * Append one segment to the output, coalescing it into the previous one when
 * they describe the same thing and touch. The caller only ever moves
 * forwards, so the previous entry is the only candidate.
 */
static int sweep_error;
static int phy_map_error;
static bool phy_map_strict;

static bool emit(memory_map*out,size_t*count,size_t cap,
	const memory_map*src,uint64_t start,uint64_t end){
	memory_map*prev;
	if(unlikely(end<=start))return true;
	if(*count>0){
		prev=&out[*count-1];
		if(prev->base+prev->size==start&&may_coalesce(prev,src)){
			prev->size=end-prev->base;
			return true;
		}
	}
	if(unlikely(*count>=cap)){
		sweep_error=ENOSPC;
		return false;
	}
	memcpy(&out[*count],src,sizeof(memory_map));
	out[*count].base=start;
	out[*count].size=end-start;
	(*count)++;
	return true;
}

/*
 * The sweep itself. map_lock must be held: the scratch arrays below are
 * static, because a 12 KiB frame is far past what the build allows on the
 * stack, and that makes this shared state rather than local.
 */
static size_t sweep_locked(memory_map*ents,size_t n,size_t cap,bool checked){
	static struct sweep_event events[MEM_MAP_MAX*2];
	static memory_map out[MEM_MAP_MAX];
	static bool active[MEM_MAP_MAX];
	/* The open entries, so a segment looks at those only: almost never more
	 * than two overlap, which keeps the sweep linear in a large map. */
	static size_t open_list[MEM_MAP_MAX];
	size_t i,e=0,count=0,open_count=0;
	uint64_t prev_addr=0;
	sweep_error=0;
	if(unlikely(!ents||n==0))return 0;
	if(unlikely(n>MEM_MAP_MAX)){
		sweep_error=ENOSPC;
		if(checked)return 0;
		return SIZE_MAX;
	}
	cap=MIN(cap,MEM_MAP_MAX);
	if(unlikely(n>cap)){
		sweep_error=ENOSPC;
		if(checked)return 0;
		return SIZE_MAX;
	}
	for(i=0;i<n;i++){
		active[i]=false;
		// a zero sized range describes nothing and takes part in nothing
		if(ents[i].size==0)continue;
		events[e++]=(struct sweep_event){.addr=ents[i].base,.index=i,.open=true};
		if(unlikely(ents[i].base>UINT64_MAX-ents[i].size)){
			sweep_error=ERANGE;
			if(checked)return 0;
		}
		events[e++]=(struct sweep_event){
			.addr=ents[i].base+ents[i].size,
			.index=i,
			.open=false,
		};
	}
	if(e==0)return 0;
	sort_events(events,e);
	prev_addr=events[0].addr;
	for(i=0;i<e;){
		uint64_t addr=events[i].addr;
		/*
		 * Emit the segment that ends here *before* applying this
		 * address's events. That is what makes [0,4K) and [4K,8K)
		 * adjacent rather than overlapping: the first is closed and
		 * the second opened only once its own span has been recorded.
		 */
		if(addr>prev_addr){
			size_t k,best=MEM_MAP_MAX;
			unsigned best_pri=0;
			for(size_t o=0;o<open_count;o++){
				unsigned pri;
				k=open_list[o];
				pri=mem_type_priority(ents[k].type);
				/* Ordinary reservations cannot restore a no-map alias. */
				if(ents[k].flags.bits.nomap)pri=mem_type_priority(MEM_RESERVED)+1U;
				/*
				 * Ties go to the later entry: a range added
				 * after another one that claims the same
				 * ground overrides it.
				 */
				if(best==MEM_MAP_MAX||pri>best_pri||(pri==best_pri&&k>best))
					best=k,best_pri=pri;
			}
			if(best!=MEM_MAP_MAX&&!emit(out,&count,cap,&ents[best],prev_addr,addr)){
				if(checked)return 0;
				return SIZE_MAX;
			}
		}
		// every event at this address, then move on
		while(i<e&&events[i].addr==addr){
			size_t k=events[i].index;
			if(events[i].open&&!active[k]){
				active[k]=true;
				open_list[open_count++]=k;
			}else if(!events[i].open&&active[k]){
				active[k]=false;
				for(size_t o=0;o<open_count;o++)if(open_list[o]==k){
					open_list[o]=open_list[--open_count];
					break;
				}
			}
			i++;
		}
		prev_addr=addr;
	}
	memcpy(ents,out,count*sizeof(memory_map));
	return count;
}

size_t mm_phy_map_normalize(memory_map*ents,size_t n,size_t cap){
	size_t r;
	spinlock_lock(&map_lock);
	r=sweep_locked(ents,n,cap,false);
	spinlock_unlock(&map_lock);
	return r;
}

static int insert_phy_mem_locked(memory_map*entries,size_t*count,size_t cap,
	const memory_map*item,bool initialized,bool*normalized){
	if(cap>MEM_MAP_MAX)cap=MEM_MAP_MAX;
	if(*count>=cap)return ENOSPC;
	size_t old_count=*count;
	memcpy(&entries[old_count],item,sizeof(*item));
	bool normalize=initialized||old_count+1>(cap+1)/2;
	if(normalize){
		size_t result=sweep_locked(entries,old_count+1,cap,false);
		if(result==SIZE_MAX)return ENOSPC;
		*count=result;
	}else *count=old_count+1;
	if(normalized)*normalized=normalize;
	return 0;
}

int mm_test_phy_map_insert(memory_map*entries,size_t*count,size_t cap,
	const memory_map*item,bool initialized){
	spinlock_lock(&map_lock);
	int result=insert_phy_mem_locked(entries,count,cap,item,initialized,NULL);
	spinlock_unlock(&map_lock);
	return result;
}

// ---------------------------------------------------------------- the map

// map_lock must be held
static void normalize_locked(void){
	size_t count=sweep_locked(phy_map,phy_map_count,MEM_MAP_MAX,phy_map_strict);
	if(sweep_error)phy_map_error=sweep_error;
	PANIC_IF(count==SIZE_MAX&&!phy_map_strict,
		"physical memory map normalization overflow");
	PANIC_IF(phy_map_strict&&sweep_error,
		"PCI DMA not stopped: physical memory map normalization failed (%d)",sweep_error);
	phy_map_count=count;
	phy_map_dirty=false;
}

void mm_phy_map_require_complete(void){
	spinlock_lock(&map_lock);
	phy_map_strict=true;
	PANIC_IF(phy_map_error,"PCI DMA not stopped: earlier physical memory reservation failed (%d)",phy_map_error);
	normalize_locked();
	spinlock_unlock(&map_lock);
}

// map_lock must be held
static void normalize_if_dirty_locked(void){
	if(phy_map_dirty)normalize_locked();
}

void mm_phy_map_sort(void){
	spinlock_lock(&map_lock);
	mm_inventory_write_begin();
	normalize_locked();
	mm_inventory_write_end();
	spinlock_unlock(&map_lock);
}

void mm_phy_map_reset(void){
	spinlock_lock(&map_lock);
	mm_inventory_write_begin();
	phy_map_count=0;
	phy_map_dirty=false;
	__atomic_add_fetch(&phy_map_generation,1,__ATOMIC_RELEASE);
	phy_map_error=0;
	phy_map_strict=false;
	mem_map_initialized=false;
	__atomic_add_fetch(&phy_reservation_generation,1,__ATOMIC_SEQ_CST);
	mm_inventory_write_end();
	spinlock_unlock(&map_lock);
}

bool mm_get_phy_map_item(memory_map*item,mem_type type,size_t id){
	size_t i,n=0;
	if(unlikely(!item))return false;
	spinlock_lock(&map_lock);
	normalize_if_dirty_locked();
	for(i=0;i<phy_map_count;i++){
		if(type!=MEM_UNKNOWN&&phy_map[i].type!=type)continue;
		if(n++!=id)continue;
		memcpy(item,&phy_map[i],sizeof(memory_map));
		spinlock_unlock(&map_lock);
		return true;
	}
	spinlock_unlock(&map_lock);
	return false;
}

/*
 * The map is sorted and free of overlaps, so the entry containing an address
 * can be found by halving the range rather than walking it.
 */
bool mm_lookup_phy_map_item(memory_map*item,uintn_t base){
	size_t lo=0,hi;
	spinlock_lock(&map_lock);
	normalize_if_dirty_locked();
	hi=phy_map_count;
	while(lo<hi){
		size_t mid=lo+(hi-lo)/2;
		if(base<phy_map[mid].base)hi=mid;
		else if(base>=phy_map[mid].base+phy_map[mid].size)lo=mid+1;
		else{
			if(item)memcpy(item,&phy_map[mid],sizeof(memory_map));
			spinlock_unlock(&map_lock);
			return true;
		}
	}
	spinlock_unlock(&map_lock);
	return false;
}

bool mm_phy_range_conflicts(uintn_t base,size_t len){
	uint64_t end;
	bool conflict=false;
	if(unlikely(!len||base>PHY_ADDR_MAX||len-1U>PHY_ADDR_MAX-base))return true;
	end=(uint64_t)base+len;
	spinlock_lock(&map_lock);
	normalize_if_dirty_locked();
	for(size_t i=0;i<phy_map_count;i++)if(
		base<phy_map[i].base+phy_map[i].size&&end>phy_map[i].base
	){
		conflict=true;
		break;
	}
	spinlock_unlock(&map_lock);
	return conflict;
}

bool mm_phy_range_nomap(uintn_t base,size_t len){
	bool nomap=false;
	if(!len||len>UINTN_MAX-base)return false;
	spinlock_lock(&map_lock);
	normalize_if_dirty_locked();
	for(size_t i=0;i<phy_map_count;i++){
		if(phy_map[i].base>=base+len)break;
		if(phy_map[i].base+phy_map[i].size>base&&phy_map[i].flags.bits.nomap){
			nomap=true;
			break;
		}
	}
	spinlock_unlock(&map_lock);
	return nomap;
}

size_t mm_get_phy_map_count(void){
	size_t n;
	spinlock_lock(&map_lock);
	normalize_if_dirty_locked();
	n=phy_map_count;
	spinlock_unlock(&map_lock);
	return n;
}

int mm_inventory_copy_map_locked(memory_map*map,size_t capacity,size_t*count){
	int r=0;
	if(!count)return EINVAL;
	normalize_if_dirty_locked();
	*count=phy_map_count;
	if(!map||capacity<phy_map_count)r=ENOSPC;
	else memcpy(map,phy_map,phy_map_count*sizeof(*map));
	return r;
}

int mm_inventory_copy_map(memory_map*map,size_t capacity,size_t*count){
	spinlock_lock(&map_lock);
	int r=mm_inventory_copy_map_locked(map,capacity,count);
	spinlock_unlock(&map_lock);
	return r;
}

int mm_phy_reservation_snapshot(memory_map*map,size_t capacity,size_t*count,uint64_t*generation){
	int r=0;
	if(!count||!generation)return EINVAL;
	spinlock_lock(&map_lock);
	normalize_if_dirty_locked();
	*count=phy_map_count;
	*generation=__atomic_load_n(&phy_reservation_generation,__ATOMIC_SEQ_CST);
	if(phy_map_count>capacity)r=ENOSPC;
	else if(!map&&phy_map_count)r=EINVAL;
	else if(phy_map_count)memcpy(map,phy_map,phy_map_count*sizeof(*map));
	spinlock_unlock(&map_lock);
	return r;
}

uint64_t mm_phy_reservation_generation(void){
	return __atomic_load_n(&phy_reservation_generation,__ATOMIC_ACQUIRE);
}

size_t mm_get_phy_type_size(mem_type type){
	size_t i,cnt=0;
	spinlock_lock(&map_lock);
	normalize_if_dirty_locked();
	for(i=0;i<phy_map_count;i++)
		if(type==MEM_UNKNOWN||phy_map[i].type==type)
			cnt+=phy_map[i].size;
	spinlock_unlock(&map_lock);
	return cnt;
}

bool mm_phy_map_boot_failure_fatal(bool initialized,const memory_map*item){
	return !initialized&&(item->type!=MEM_AVAILABLE||item->flags.bits.nomap);
}

static int phy_mem_failure(const memory_map*item,int error,const char*reason,bool fatal){
	PANIC_IF(fatal,
		"cannot record physical memory %.40s at 0x%"FMT_H64" size 0x%"FMT_H64": %s",
		item->name,item->base,item->size,reason);
	if(!mem_map_initialized)
		log_warn("skipping RAM %.40s at 0x%"FMT_H64" size 0x%"FMT_H64": %s",
			item->name,item->base,item->size,reason);
	else log_error("rejecting physical memory %.40s at 0x%"FMT_H64" size 0x%"FMT_H64": %s",
		item->name,item->base,item->size,reason);
	RET(error);
}

static int phy_mem_capacity_failure(const memory_map*item){
	return phy_mem_failure(item,ENOSPC,"physical memory map full",
		mm_phy_map_boot_failure_fatal(mem_map_initialized,item));
}

static int register_phy_mem(memory_map*item,bool update_mmu){
	spinlock_lock(&map_lock);
	/*
	 * Appending a raw entry can need room a sweep would have made. Fold
	 * before refusing, so a batch of overlapping ranges still fits.
	 */
	if(unlikely(phy_map_count>=MEM_MAP_MAX)&&phy_map_dirty)normalize_locked();
	if(unlikely(phy_map_count>=MEM_MAP_MAX)){
		phy_map_error=ENOSPC;
		PANIC_IF(phy_map_strict,"PCI DMA not stopped: physical memory reservation table full");
		spinlock_unlock(&map_lock);
		return phy_mem_capacity_failure(item);
	}
	/*
	 * Insert and normalize under one lock hold. Doing them separately
	 * used to leave a window in which another cpu could observe the raw,
	 * overlapping entry, which is reachable in practice because devices
	 * claim their MMIO windows during probe, after the secondaries are
	 * already running. While the early map is still being built there are
	 * no concurrent readers yet, so it is appended raw and folded on the
	 * first query instead while the worst-case segment count fits. A live
	 * map must stay normalized for its readers.
	 */
	mm_inventory_write_begin();
	bool normalized=false;
	int result=insert_phy_mem_locked(
		phy_map,&phy_map_count,MEM_MAP_MAX,item,mem_map_initialized,&normalized
	);
	if(!result){
		phy_map_dirty=!normalized;
		void(*hook)(void)=__atomic_load_n(&publish_hook,__ATOMIC_ACQUIRE);
		if(unlikely(hook))hook();
		__atomic_add_fetch(&phy_map_generation,1,__ATOMIC_RELEASE);
		if(is_phy_reservation_type(item->type))
			__atomic_add_fetch(&phy_reservation_generation,1,__ATOMIC_SEQ_CST);
	}
	mm_inventory_write_end();
	spinlock_unlock(&map_lock);
	if(result)return phy_mem_capacity_failure(item);
	if(mem_map_initialized&&update_mmu){
		memory_map mapped;
		uint64_t end=item->base+item->size;
		for(size_t i=0;mm_get_phy_map_item(&mapped,MEM_UNKNOWN,i);i++){
			if(mapped.base>=end)break;
			uint64_t start=MAX(mapped.base,item->base);
			uint64_t limit=MIN(mapped.base+mapped.size,end);
			if(start>=limit)continue;
			mapped.base=start,mapped.size=limit-start;
			mm_mmu_update(&mapped);
		}
	}
	return 0;
}

/*
 * Take [base,base+len) out of MEM_RESERVED again, so the caller can hand it
 * to the allocator: a reusable reserved-memory pool no device uses. Every
 * map entry the range touches has to be a reservation named name that is
 * not no-map, with no hole: another subsystem's reservation is never
 * released, nor RAM given already;
 * nothing is changed otherwise.
 */
int mm_phy_release_reserved(uintn_t base,size_t len,const char*name){
	uint64_t end;
	uint64_t covered=0;
	size_t splits=0;
	int r=0;
	if(unlikely(!name||!len||base%PAGE_SIZE||len%PAGE_SIZE||base>PHY_ADDR_MAX||len-1U>PHY_ADDR_MAX-base))RET(EINVAL);
	end=(uint64_t)base+len;
	spinlock_lock(&map_lock);
	mm_inventory_write_begin();
	normalize_if_dirty_locked();
	for(size_t i=0;i<phy_map_count;i++){
		memory_map*item=&phy_map[i];
		if(item->base+item->size<=base||item->base>=end)continue;
		/* another subsystem's reservation in the range is not ours to release */
		if(item->type!=MEM_RESERVED||item->flags.bits.nomap||
			strncmp(item->name,name,sizeof(item->name))){
			r=EBUSY;
			break;
		}
		if(item->base<base&&item->base+item->size>end)splits++;
		covered+=MIN(item->base+item->size,end)-MAX(item->base,(uint64_t)base);
	}
	/* a hole in the range is not a reservation: it may be RAM given already */
	if(!r&&covered!=len)r=EBUSY;
	if(!r&&phy_map_count+splits>MEM_MAP_MAX)r=ENOSPC;
	for(size_t i=0,n=phy_map_count;!r&&i<n;i++){
		memory_map*item=&phy_map[i];
		uint64_t start=item->base;
		uint64_t stop=item->base+item->size;
		if(stop<=base||start>=end)continue;
		if(stop>end&&start<base){
			phy_map[phy_map_count]=*item;
			phy_map[phy_map_count].base=end;
			phy_map[phy_map_count].size=stop-end;
			phy_map_count++;
		}
		/* what lies before the range stays; a zero size leaves the map at the sweep */
		if(start<base)item->size=base-start;
		else if(stop>end){
			item->base=end;
			item->size=stop-end;
		}else item->size=0;
	}
	if(!r){
		normalize_locked();
		__atomic_add_fetch(&phy_map_generation,1,__ATOMIC_RELEASE);
		__atomic_add_fetch(&phy_reservation_generation,1,__ATOMIC_SEQ_CST);
	}
	mm_inventory_write_end();
	spinlock_unlock(&map_lock);
	RET(r);
}

bool mm_phy_range_mmio(uint64_t base,uint64_t size,uint64_t*generation){
	bool mmio=true;
	spinlock_lock(&map_lock);
	normalize_if_dirty_locked();
	for(size_t i=0;mmio&&i<phy_map_count;i++){
		const memory_map*item=&phy_map[i];
		if(item->type==MEM_MMIO||!item->size)continue;
		if(base<item->base+item->size&&item->base<base+size)mmio=false;
	}
	/* Every change inserts and bumps in one map_lock hold, so this is the
	 * generation of exactly the map just read. */
	if(generation)*generation=phy_map_generation;
	spinlock_unlock(&map_lock);
	return mmio;
}

size_t mm_phy_map_room(void){
	spinlock_lock(&map_lock);
	normalize_if_dirty_locked();
	size_t room=MEM_MAP_MAX-phy_map_count;
	spinlock_unlock(&map_lock);
	return room;
}

uint64_t mm_phy_map_generation(void){
	/* Under map_lock: a change still in progress (its entry already in the
	 * map, its generation not yet bumped) is waited for, never missed. */
	spinlock_lock(&map_lock);
	uint64_t generation=phy_map_generation;
	spinlock_unlock(&map_lock);
	return generation;
}

void mm_test_phy_map_publish_hook(void(*hook)(void)){
	__atomic_store_n(&publish_hook,hook,__ATOMIC_RELEASE);
}

int mm_map_reservation_prepare(mm_map_reserver reserver){
	if(!reserver)RET(EINVAL);
	mutex_lock_uninterruptible(&ram_registration_lock);
	int r=reserver(NULL);
	mutex_unlock(&ram_registration_lock);
	RET(r);
}

int mm_phy_reservation_error(int error){
	spinlock_lock(&map_lock);
	if(!mem_map_initialized){
		phy_map_error=error;
		PANIC_IF(phy_map_strict,"PCI DMA not stopped: physical memory reservation failed (%d)",error);
	}
	spinlock_unlock(&map_lock);
	RET(error);
}

static int validate_phy_mem(const memory_map*item,bool initialized,bool*fatal,const char**reason){
	const char*why=NULL;
	if(!item)why="missing memory entry";
	else if(!item->size)why="empty memory range";
	else if(item->base%PAGE_SIZE||item->size%PAGE_SIZE)why="range is not page-aligned";
	else if(!item->name[0])why="missing memory name";
	else if(item->type<=MEM_UNKNOWN||item->type>=MEM_LAST)why="invalid memory type";
	else if(WARN_ON(item->base>PHY_ADDR_MAX))why="base exceeds physical address space";
	else if(WARN_ON(item->size>PHY_ADDR_MAX-item->base))
		why="range exceeds physical address space";
	int error=why?EINVAL:0;
	if(fatal)*fatal=error&&item&&mm_phy_map_boot_failure_fatal(initialized,item);
	if(reason)*reason=why;
	return error;
}

int mm_test_phy_mem_validation(const memory_map*item,bool initialized,bool*fatal){
	return validate_phy_mem(item,initialized,fatal,NULL);
}

int mm_add_phy_mem(memory_map*item){
	bool fatal=false;
	const char*reason=NULL;
	int error=validate_phy_mem(item,mem_map_initialized,&fatal,&reason);
	if(error){
		if(item)error=phy_mem_failure(item,error,reason,fatal);
		return mm_phy_reservation_error(error);
	}
	if(item->type!=MEM_HEAP&&item->type!=MEM_KERNEL)
		return register_phy_mem(item,true);
	/* RAM preparation can allocate; never retain map_lock or an inventory writer here. */
	mutex_lock_uninterruptible(&ram_registration_lock);
	int r=0;
	FOREACH_INITDATA(INITDATA_MM_MAP_RESERVER,entry){
		mm_map_reserver reserve=entry.data->value;
		int prepared=EINVAL;
		if(reserve)prepared=reserve(item);
		if(prepared&&!r)r=prepared;
	}
	bool prepare_failed=r!=0;
	if(!r)r=register_phy_mem(item,false);
	mutex_unlock(&ram_registration_lock);
	if(prepare_failed)r=phy_mem_failure(item,r,"RAM metadata preparation failed",
		mm_phy_map_boot_failure_fatal(mem_map_initialized,item));
	if(r)return mm_phy_reservation_error(r);
	RET(r);
}

int mm_add_device_mem_locked(device*dev,device_mem*mem){
	int r;
	memory_map item;
	mem_type type=MEM_MMIO;
	uint32_t flags=MEM_FLAG_RW;
	if(dev->driver->features.write_combine){
		/* A framebuffer is reserved Normal-NC memory, not a device window. */
		type=MEM_RESERVED;
		flags|=MEM_FLAG_UNCACHED;
	}
	/*
	 * The physical map is keyed by physical addresses, so look it up with
	 * mem->real. mem->base is the virtual alias device_add_mem() installed.
	 */
	if(
		mm_lookup_phy_map_item(&item,mem->real)&&
		(item.type==type)&&
		(mem->real+mem->length<=item.base+item.size)
	)RET(EEXIST);
	r=mm_add_phy_mem_simple(
		dev->id,type,
		mem->real,mem->length,
		flags
	);
	log_verbose(
		"reserve mmio device %s "
		"memory 0x%"FMT_H64" - 0x%"FMT_H64,
		dev->id,mem->real,mem->real+mem->length
	);
	if(unlikely(r!=0))log_verbose("reserve failed: %s",strerror(r));
	return r;
}
spinlock_lock_func(
	mm_add_device_mem,int,(device*dev,device_mem*mem),
	(dev,mem),&dev->lock,dev&&dev->driver,SETERR(EINVAL)
)

int mm_add_device_locked(device*dev){
	int r,e=0;
	device_mem*mem;
	if(unlikely(!dev||!dev->driver))RET(EINVAL);
	if(likely((mem=dev->res)))do{
		if((r=mm_add_device_mem_locked(dev,mem))!=0)e=r;
	}while((mem=mem->next));
	RET(e);
}
spinlock_lock_func(
	mm_add_device,int,(device*dev),
	(dev),&dev->lock,dev&&dev->driver,SETERR(EINVAL)
)

static void mm_add_devices(void){
	list_ext*l;
	if(unlikely((l=list_first_ext(drv_devices))))do{
		LIST_DATA_DECLARE(dev,l,device*);
		mm_add_device(dev);
	}while((l=list_next_ext(l)));
}

static uintn_t boot_initrd_base;
static size_t boot_initrd_size;
static bool boot_initrd_retained;

static void mm_reserve_boot_initrd(void){
	void*address;
	size_t size;
	uintn_t base;
	uint64_t end,at;
	memory_map item;
	int r;
	boot_initrd_base=0,boot_initrd_size=0,boot_initrd_retained=false;
	if(!fdt_get_initrd(fdt_address,&address,&size))return;
	base=(uintn_t)address;
	if((r=mm_fdt_check_initrd_range(fdt_address,base,size)))goto reject;
	end=round_up((uint64_t)base+size,PAGE_SIZE);
	bool retained=mm_uefi_loader_data_range(round_down(base,PAGE_SIZE),end-round_down(base,PAGE_SIZE));
	for(at=round_down(base,PAGE_SIZE);at<end;at=item.base+item.size){
		if(!mm_lookup_phy_map_item(&item,at)){r=ERANGE;goto reject;}
		/* The map already contains kernel, FDT, firmware and device ranges. */
		bool allowed=retained?item.type==MEM_RESERVED&&!strcmp(item.name,"uefi-dma"):
			item.type==MEM_AVAILABLE;
		if(!allowed||!item.flags.bits.readable||item.flags.bits.nomap){r=EACCES;goto reject;}
	}
	r=mm_add_phy_mem_simple("initramfs",retained?MEM_RESERVED:MEM_KERNEL,base,size,MEM_FLAG_READABLE);
	if(r)goto reject;
	boot_initrd_base=base,boot_initrd_size=size;
	boot_initrd_retained=retained;
	return;
reject:
	log_error("reject linux,initrd physical range at 0x%"FMT_HN", %zu bytes: %s",
		base,size,strerror(r));
}

int mm_check_boot_initrd(uintn_t base,size_t size){
	memory_map item;
	if(!base||!size)return EINVAL;
	if(size>UINTN_MAX-base||base>PHY_ADDR_MAX||size-1>PHY_ADDR_MAX-base)return ERANGE;
	if(base!=boot_initrd_base||size!=boot_initrd_size)return EACCES;
	if(!mm_lookup_phy_map_item(&item,base)||item.type!=(boot_initrd_retained?MEM_RESERVED:MEM_KERNEL)||
	   strcmp(item.name,"initramfs")||!item.flags.bits.readable||
	   item.flags.bits.nomap||
	   (uint64_t)base+size>item.base+item.size)return EACCES;
	return 0;
}

void mm_phy_init(void){
	if(mem_map_initialized)return;
	int r;
	mm_scan_memory_fdt();
	mm_scan_memory_uefi();
	r=mm_add_phy_mem_ptr_simple(
		"kernel",MEM_KERNEL,image_phy_start,
		(uintn_t)&kernel_end-(uintn_t)&kernel_start,
		MEM_FLAG_RWX
	);
	if(r)log_error("cannot reserve kernel memory (%d)",r);
	if(fdt_phy_address){
		r=mm_add_phy_mem_ptr_simple(
			"fdt",MEM_KERNEL,fdt_phy_address,
			fdt_totalsize(fdt_address),MEM_FLAG_READABLE
		);
		if(r)log_error("cannot reserve FDT memory (%d)",r);
	}
	mm_add_devices();
	mm_add_phy_mem_range_simple("nullptr",MEM_RESERVED,0,PAGE_SIZE,0);
	mm_reserve_boot_initrd();
	mm_fdt_alloc_reserved_memory();
	ramoops_reserve_live();
	/* kexec hand-over: probe the pages the previous OS kept out (every reservation is in by now) */
	mm_fmreclaim_early();
	mm_print_phy_map();
	PANIC_IF(
		mm_get_phy_type_size(MEM_AVAILABLE)<MIN_MEMORY,
		"Physical memory too small to run kernel"
	);
	mem_map_initialized=true;
}

bool mm_phy_is_initialized(void){
	return mem_map_initialized;
}

const char*mm_phy_mem_type_to_str(mem_type type,const char*def){
	switch(type){
		case MEM_MMIO:      return "mmio";
		case MEM_HEAP:      return "heap";
		case MEM_RESERVED:  return "resv";
		case MEM_AVAILABLE: return "avail";
		case MEM_KERNEL:    return "kern";
		case MEM_FIRMWARE:  return "firm";
		default:return def;
	}
}
