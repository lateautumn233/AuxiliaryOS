#ifndef _KERNEL_MEMORY_H
#define _KERNEL_MEMORY_H
#ifdef __cplusplus
extern "C"{
#endif
#ifndef _ASM_FILE
typedef enum mem_type mem_type;
typedef struct memory_map memory_map;
typedef struct memory_map_bits memory_map_bits;
typedef union memory_map_flags memory_map_flags;
#endif

#define MIN_MEMORY SIZE_2MB

/*
 * How many ranges the physical memory map can hold. A real machine produces
 * a couple of dozen on small boards, while large firmware device trees can
 * expose well over 64 reserved and MMIO windows before the allocator exists.
 * The live map and normalization scratch remain static so map construction
 * never depends on the allocator that is built from it. 4096 entries: a
 * kexec from a running Android hands over its free RAM at page precision,
 * about 1500 ranges on a 16 GiB phone (under 1 MiB of static storage).
 */
#define MEM_MAP_MAX 4096
/*
 * Entries a bulk RAM import leaves free for what registers after it: device
 * windows probed later, reservations and the kernel. Measured on an SM8750
 * tablet started by Android's kexec, whose 14k+ free-RAM fragments come as
 * hotplug memory: 143 entries at the end of boot were not RAM (116 MMIO,
 * 22 reserved, 5 kernel); a quarter of the map keeps that with room to spare.
 */
#define MM_PHY_MAP_POST_UEFI_FREE_SLOTS (MEM_MAP_MAX/4)

#if defined(UINT32_MAX)&&!defined(_ASM_FILE)
enum mem_type{
	MEM_UNKNOWN = 0,
	MEM_AVAILABLE,
	MEM_HEAP,
	MEM_RESERVED,
	MEM_FIRMWARE,
	MEM_MMIO,
	MEM_KERNEL,
	// user data and user text, only ever used as a mapping template
	MEM_USER,
	MEM_USER_CODE,
	MEM_LAST,
	MEM_MAX = UINT32_MAX
};
#define HAVE_mem_type
#endif

#define MEM_FLAG_READABLE      0x00000001
#define MEM_FLAG_WRITABLE      0x00000002
#define MEM_FLAG_EXECUTABLE    0x00000004
#define MEM_FLAG_RO            (MEM_FLAG_READABLE)
#define MEM_FLAG_WO            (MEM_FLAG_WRITABLE)
#define MEM_FLAG_RW            (MEM_FLAG_READABLE|MEM_FLAG_WRITABLE)
#define MEM_FLAG_ROX           (MEM_FLAG_READABLE|MEM_FLAG_EXECUTABLE)
#define MEM_FLAG_RWX           (MEM_FLAG_RW|MEM_FLAG_EXECUTABLE)
#define MEM_FLAG_UNCACHED      0x00000008
#define MEM_FLAG_UNBUFFERED    0x00000010
#define MEM_FLAG_NONSECURE     0x00000020
#define MEM_FLAG_NONSHARE      0x00000040
#define MEM_FLAG_WRITE_THROUGH 0x00000080
#define MEM_FLAG_NOMAP         0x00000800

#if defined(HAVE_bool) && !defined(_ASM_FILE)
/* Whether execute permission also grants user read access on this CPU. */
extern bool mm_arch_exec_implies_read(void);
#endif

#if defined(HAVE_bool)&&!defined(_ASM_FILE)
struct memory_map_bits{
	bool readable:1;
	bool writable:1;
	bool executable:1;
	bool uncached:1;
	bool unbuffered:1;
	bool nonsecure:1;
	bool nonshare:1;
	bool write_through:1;
	bool exported:1;
	bool persistable:1;
	bool combinable:1;
	bool nomap:1;
};
#define HAVE_memory_map_bits
#endif

#if defined(HAVE_uint32_t)&&!defined(_ASM_FILE)
union memory_map_flags{
	uint32_t num;
	#if defined(HAVE_memory_map_bits)
	memory_map_bits bits;
	#endif
};
#if defined(static_assert)
static_assert(sizeof(memory_map_flags)==sizeof(uint32_t),"memory_map_flags size mismatch");
#endif
#define HAVE_memory_map_flags
#endif

#if defined(HAVE_uint64_t)&&defined(HAVE_memory_map_flags)&&defined(HAVE_mem_type)&&!defined(_ASM_FILE)
struct memory_map{
	char name[40];
	uint64_t base;
	uint64_t size;
	mem_type type;
	memory_map_flags flags;
};
#if defined(static_assert)
static_assert(sizeof(memory_map)==64,"memory_map size mismatch");
#endif
#define HAVE_memory_map
#endif

#if !defined(_ASM_FILE)
#if defined(HAVE_bool)
#if defined(HAVE_mem_type)&&defined(HAVE_size_t)
extern bool mm_get_phy_map_item(memory_map*item,mem_type type,size_t id);
/*
 * kernel/mm/physical.c: resolve overlaps and coalesce neighbours in a caller
 * supplied array of up to MEM_MAP_MAX entries, in place. Returns the new
 * count, or SIZE_MAX on capacity overflow without changing the input. The
 * result is sorted by base address, free of overlaps, and covers
 * exactly the addresses the input covered.
 *
 * Exposed rather than kept private because it is a pure function of its
 * argument, which is what lets the self test drive it over overlaps that
 * would be impossible to try against the live map. It serializes internally
 * on the map lock, because the scratch it sweeps into is shared.
 */
extern size_t mm_phy_map_normalize(memory_map*ents,size_t n,size_t cap);
extern void mm_phy_map_require_complete(void);
extern int mm_test_phy_map_insert(memory_map*entries,size_t*count,size_t cap,const memory_map*item,bool initialized);
extern bool mm_phy_map_boot_failure_fatal(bool initialized,const memory_map*item);
extern int mm_test_phy_mem_validation(const memory_map*item,bool initialized,bool*fatal);
/* Self tests only: hook runs under the map lock after a registration's
 * entry is inserted and before its generation is bumped. Never sleeps. */
extern void mm_test_phy_map_publish_hook(void(*hook)(void));
#endif
#if defined(HAVE_uintn_t)
extern bool mm_lookup_phy_map_item(memory_map*item,uintn_t base);
#if defined(HAVE_size_t)
// true when any live physical-map entry overlaps [base,base+len)
extern bool mm_phy_range_conflicts(uintn_t base,size_t len);
/* Changes with every addition, release or reset of the physical map. Read
 * under the map lock: it never predates an entry already in the map. */
extern uint64_t mm_phy_map_generation(void);
/* Entries the physical map can still take. */
extern size_t mm_phy_map_room(void);
/* True when only MMIO (or nothing) overlaps [base,base+size). The map and
 * *generation are read in one hold: the answer is exact for that generation. */
extern bool mm_phy_range_mmio(uint64_t base,uint64_t size,uint64_t*generation);
// take a reservation back out of the map, for the caller to add as RAM
extern int mm_phy_release_reserved(uintn_t base,size_t len,const char*name);
extern int mm_check_boot_initrd(uintn_t base,size_t len);
extern bool mm_phy_range_nomap(uintn_t base,size_t len);
extern bool mm_fdt_range_nomap(uintn_t base,size_t len);
extern int mm_unmap_virt(uintn_t virt,size_t len);
/* kexec hand-over reclaim: end of mm_phy_init(), right after mm_mem_init() */
extern void mm_fmreclaim_early(void);
extern void mm_fmreclaim_hold(void);
#if defined(HAVE_mem_type)&&defined(HAVE_memory_map_flags)
extern int mm_map_virt_to_phy(uintn_t virt,uintn_t phys,size_t len,mem_type type,memory_map_flags flags);
extern uintn_t mm_map_kernel_phy_block(uintn_t phys,size_t len,mem_type type,memory_map_flags flags);
/* No-map RAM gets a vmalloc alias; its aligned base is released with vfree(). */
extern uintn_t mm_map_kernel_phy_mem(uintn_t phys,size_t len,mem_type type,memory_map_flags flags);
/* Map an aligned externally owned physical range into the vmalloc window.
 * vfree() removes only the alias and never releases the backing pages. */
extern void*vmap_phys(uintn_t phys,size_t len,mem_type type,memory_map_flags flags);
/* n externally owned pages, one after another in the vmalloc window, as
 * normal kernel memory; vfree() removes only the alias. */
struct page;
extern void*vmap_pages(struct page*const*pages,size_t n,memory_map_flags flags);
// physical-zero aliases are reference counted and released by vfree
extern void*vmap_phys_zero(size_t len,mem_type type,memory_map_flags flags);
#endif
#endif
extern uintn_t mm_phys_to_virt(uintn_t phys);
extern uintn_t mm_virt_to_phys(uintn_t virt);
/* True when a range is mapped as Normal memory, so SIMD and memcpy are safe. */
extern bool mm_virt_is_normal(const void*address,size_t size);
#define HAVE_mm_phys_to_virt
#define HAVE_mm_virt_to_phys
#endif
#endif
extern void mm_mem_free(void*buffer);
#if defined(HAVE_size_t)
extern void*mm_mem_alloc(size_t size);
extern void*mm_mem_alloc_align(size_t align,size_t size);
extern void*mm_mem_alloc_align_below(size_t align,size_t size,uintn_t max_phys);
extern void*mm_mem_realloc(void*buffer,size_t size);
extern void*mm_mem_alloc_pages(size_t pages);
extern bool mm_physical_managed(uint64_t address,size_t size);
extern size_t mm_get_phy_map_count(void);
extern size_t mm_get_heap_size(void);
extern size_t mm_get_heap_usage(void);
#if defined(HAVE_mem_type)
extern size_t mm_get_phy_type_size(mem_type type);
/* Copy the live physical map and its reservation-only generation. */
extern int mm_phy_reservation_snapshot(memory_map*map,size_t capacity,size_t*count,uint64_t*generation);
extern uint64_t mm_phy_reservation_generation(void);
#endif
#endif
extern int mm_add_phy_mem(memory_map*item);
#if defined(HAVE_mem_type)
extern const char*mm_phy_mem_type_to_str(mem_type type,const char*def);
#endif
extern void mm_scan_memory_fdt(void);
/* Add the tree's /chosen auxiliaryos,hotplug-memory once the slab runs. */
extern void mm_fdt_add_hotplug_memory(void);
#if defined(HAVE_fdt)&&defined(HAVE_uintn_t)&&defined(HAVE_size_t)
extern int mm_fdt_check_initrd_range(fdt tree,uintn_t base,size_t len);
#endif
#if defined(HAVE_fdt)&&defined(HAVE_memory_map)
extern int mm_fdt_reserved_map(fdt tree,int node,int index,memory_map*item);
#endif
extern void mm_fdt_alloc_reserved_memory(void);
/* kernel/drivers/serial/ramoops-params.c: reserve a cmdline ramoops region
 * after the live physical map is built. */
extern void ramoops_reserve_live(void);
extern void mm_scan_memory_uefi(void);
extern bool mm_uefi_loader_data_range(uintn_t base,size_t size);
extern void mm_heap_init(void);
extern void mm_mem_init(void);
extern void mm_init(void);
extern void mm_phy_init(void);
extern void mm_phy_map_sort(void);
// kernel/mm/physical.c: throw the whole map away, for the uefi loader
extern void mm_phy_map_reset(void);
extern int mm_phy_reservation_error(int error);
extern void mm_print_phy_map(void);
extern void mm_mmu_init(void);
extern int mm_mmu_prepare_boot(size_t ram_size);
#if defined(HAVE_device)
extern int mm_add_device(device*dev);
extern int mm_add_device_locked(device*dev);
#if defined(HAVE_device_mem)
extern int mm_add_device_mem(device*dev,device_mem*mem);
extern int mm_add_device_mem_locked(device*dev,device_mem*mem);
#endif
#endif
#if defined(HAVE_bool)
#if defined(HAVE_memory_map)
extern void mm_mmu_update(memory_map*item);
#endif
extern bool mm_phy_is_initialized(void);
extern bool mm_heap_is_initialized(void);
#endif

#if \
	defined(HAVE_mem_type)&&\
	defined(HAVE_uint64_t)&&\
	defined(HAVE_uint32_t)&&\
	defined(round_up)&&\
	defined(round_down)&&\
	defined(header_func)&&\
	defined(_STRING_H)
header_func int mm_add_phy_mem_simple(
	const char*name,
	mem_type type,
	uint64_t base,
	uint64_t size,
	uint32_t flags
){
	memory_map item;
	uint64_t end;
	/*
	 * mm_add_phy_mem() validates every field and raw_add() copies the whole
	 * struct, so nothing may be left indeterminate. strncpy() also never
	 * terminates a name that is exactly as long as the field, which made
	 * mm_print_phy_map() read past it.
	 */
	memzero(&item,sizeof(item));
	if(name)strlcpy(item.name,name,sizeof(item.name));
	item.type=type,item.flags.num=flags;
	item.base=round_down(base,PAGE_SIZE);
	/*
	 * Cover the page holding the last byte. Rounding the size alone loses it
	 * when base is not page aligned, as with an initrd a bootloader placed
	 * at 0x...800. A wrapping end becomes empty so mm_add_phy_mem() reports
	 * it through the normal reservation path.
	 */
	if (size > UINT64_MAX - base) {
		item.size = 0;
	} else {
		end = base + size;
		if (size && end > UINT64_MAX - (PAGE_SIZE - 1U)) {
			item.size = 0;
		} else {
			item.size = !size ? 0 :
				round_up(end, PAGE_SIZE) - item.base;
		}
	}
	return mm_add_phy_mem(&item);
}

header_func int mm_add_phy_mem_ptr_simple(
	const char*name,
	mem_type type,
	void*base,
	uint64_t size,
	uint32_t flags
){
	return mm_add_phy_mem_simple(
		name,type,
		(uint64_t)(uintptr_t)base,
		size,flags
	);
}

#if defined(RET)&&defined(EINVAL)
header_func int mm_add_phy_mem_range_simple(
	const char*name,
	mem_type type,
	uint64_t base,
	uint64_t end,
	uint32_t flags
){
	return mm_add_phy_mem_simple(
		name,type,base,base>=end?0:end-base,flags
	);
}

header_func int mm_add_phy_mem_range_ptr_simple(
	const char*name,
	mem_type type,
	void*base,
	void*end,
	uint32_t flags
){
	return mm_add_phy_mem_range_simple(
		name,type,
		(uint64_t)(uintptr_t)base,
		(uint64_t)(uintptr_t)end,
		flags
	);
}
#endif
#endif
#endif
#ifdef __cplusplus
}
#endif
#endif
