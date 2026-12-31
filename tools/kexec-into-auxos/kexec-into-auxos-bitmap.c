// SPDX-License-Identifier: GPL-2.0
/*
 * kexec-into-auxos: the unusable-memory bitmap (kexec-into-auxos.h). The
 * scan sets a bit for every page AuxOS may have, System RAM range by range;
 * at the jump the bits are inverted, packed with their ranges under a
 * checksummed header and written over the placeholder in the staged tree.
 */
#include <linux/bitmap.h>
#include <linux/crc32.h>
#include <linux/libfdt.h>
#include <linux/mm.h>
#include <linux/of.h>
#include <linux/of_fdt.h>
#include <linux/of_address.h>
#include <linux/of_reserved_mem.h>
#include <linux/pgtable.h>
#include <linux/vmalloc.h>
#include "kexec-into-auxos-internal.h"

static struct {
	unsigned long start_pfn, end_pfn;
	u64 first_bit;
} bitmap_range[KEXEC_INTO_AUXOS_BITMAP_RANGES];
static unsigned int bitmap_ranges;
static u64 bitmap_bits;		/* bits the ranges take */
static u64 bitmap_lost;		/* usable bytes past the room */
static bool bitmap_overflow;	/* a System RAM range did not fit */

/* The bitmap's bit for pfn, or -1 past its ranges. */
static s64 bitmap_bit(unsigned long pfn)
{
	for (unsigned int i = bitmap_ranges; i-- > 0;)
		if (pfn >= bitmap_range[i].start_pfn && pfn < bitmap_range[i].end_pfn)
			return bitmap_range[i].first_bit + (pfn - bitmap_range[i].start_pfn);
	return -1;
}

/* A System RAM range the walk enters: the bitmap gives it bits if it has room. */
void bitmap_add_range(unsigned long start_pfn, unsigned long end_pfn)
{
	u64 room, count;

	if (!full_mem_bitmap || survey_running)
		return;
	if (full_mem_bitmap_len < KEXEC_INTO_AUXOS_BITMAP_HEADER || end_pfn <= start_pfn) {
		bitmap_overflow = true;
		return;
	}
	room = ((u64)full_mem_bitmap_len - KEXEC_INTO_AUXOS_BITMAP_HEADER) * 8;
	count = end_pfn - start_pfn;
	if (bitmap_ranges && bitmap_range[bitmap_ranges - 1].end_pfn == start_pfn &&
	    count <= room - bitmap_bits) {
		bitmap_range[bitmap_ranges - 1].end_pfn = end_pfn;
		bitmap_bits += count;
		return;
	}
	if (bitmap_ranges == KEXEC_INTO_AUXOS_BITMAP_RANGES || count > room - bitmap_bits) {
		bitmap_overflow = true;
		return;
	}
	bitmap_range[bitmap_ranges].start_pfn = start_pfn;
	bitmap_range[bitmap_ranges].end_pfn = end_pfn;
	bitmap_range[bitmap_ranges].first_bit = bitmap_bits;
	bitmap_ranges++;
	bitmap_bits += count;
}

/* One more usable page for the bitmap. */
void full_mem_fine_add(struct full_mem_scan *sc, unsigned long pfn)
{
	u8 *bits = full_mem_bitmap + KEXEC_INTO_AUXOS_BITMAP_HEADER;
	s64 bit;

	if (!full_mem_bitmap || survey_running)
		return;
	bit = bitmap_bit(pfn);
	if (bit < 0) {
		bitmap_lost += PAGE_SIZE;
		return;
	}
	bits[bit / 8] |= 1U << (bit % 8);
}

static void bitmap_mark(u64 start, u64 end, bool usable)
{
	u8 *bits = full_mem_bitmap + KEXEC_INTO_AUXOS_BITMAP_HEADER;

	for (unsigned long pfn = PHYS_PFN(start); pfn < PHYS_PFN(PAGE_ALIGN(end)); pfn++) {
		s64 bit = bitmap_bit(pfn);

		if (bit < 0)
			continue;
		if (usable)
			bits[bit / 8] |= 1U << (bit % 8);
		else
			bits[bit / 8] &= ~(1U << (bit % 8));
	}
}

static void bitmap_set_usable(u64 start, u64 end)
{
	bitmap_mark(start, end, true);
}

/* A buffer of this module's, kmalloc'd or vmalloc'd, page by page. */
static void bitmap_buffer_usable(const void *buf, size_t len)
{
	if (!buf)
		return;
	for (size_t off = 0; off < len; off += PAGE_SIZE) {
		const void *at = buf + off;
		struct page *page = is_vmalloc_addr(at) ? vmalloc_to_page(at) : virt_to_page(at);
		u64 pa;

		if (!page)
			continue;
		pa = page_to_phys(page);
		bitmap_set_usable(pa, pa + PAGE_SIZE);
	}
}

/*
 * A table the kernel allocated from memblock at boot, in the linear map and
 * aligned only to a cache line: the pages it alone covers. A table vmalloc'd
 * (hashdist on NUMA) is left out.
 */
static void bitmap_table_usable(const void *table, size_t len)
{
	u64 start;
	u64 end;

	if (!table || !virt_addr_valid(table))
		return;
	start = PAGE_ALIGN(__pa(table));
	end = (__pa(table) + len) & PAGE_MASK;
	if (start < end)
		bitmap_set_usable(start, end);
}

/*
 * The dentry and inode hash tables: the old kernel's VFS lookups are all
 * that read them, and none runs after the jump.
 */
static void bitmap_hashes_usable(void)
{
	bitmap_table_usable(dentry_hashtable, sizeof(*dentry_hashtable) << (32 - d_hash_shift));
	bitmap_table_usable(inode_hashtable, sizeof(*inode_hashtable) << i_hash_shift);
}

/* A table of the printk buffers, if memblock gave it (the static ones lie in the image). */
static void bitmap_printk_table_usable(const void *table, size_t len)
{
	if (!table || !virt_addr_valid(table) || !PageReserved(virt_to_page(table)))
		return;
	bitmap_table_usable(table, len);
}

/*
 * The printk ring log_buf_len= sized at boot: text, descriptors and info
 * records. The last message went out before the scan, and nothing prints
 * after it. The descriptor ring is used only while its order matches the
 * text's, which tells that its header is laid out as declared.
 */
static void bitmap_log_buf_usable(void)
{
	struct kia_prb_desc_ring *ring = &printk_rb_dynamic;
	unsigned long count;

	if (prb != ring)
		return;
	bitmap_printk_table_usable(log_buf, log_buf_len);
	if (!log_buf_len || ring->count_bits + KIA_PRB_AVGBITS != ilog2(log_buf_len))
		return;
	count = 1UL << ring->count_bits;
	bitmap_printk_table_usable(ring->descs, count * KIA_PRB_DESC_SIZE);
	bitmap_printk_table_usable(ring->infos, count * KIA_PRB_INFO_SIZE);
}

/* the boot device tree's whole pages, found before the scan: unflattened, then flattened */
static u64 boot_tree_start;
static u64 boot_tree_end;
static u64 boot_fdt_start;
static u64 boot_fdt_end;

/* An object of the unflattened tree, if it lies in the memblock block of_root opens. */
static void boot_tree_extend(const void *obj, size_t len, unsigned long *end)
{
	unsigned long at = (unsigned long)obj;

	/* a node added at run time is slab memory */
	if (!virt_addr_valid(obj) || !PageReserved(virt_to_page(obj)))
		return;
	if (at < (unsigned long)of_root)
		return;
	if (at + len > *end)
		*end = at + len;
}

/*
 * unflatten_device_tree() allocates the whole tree from memblock at once,
 * root first, and ends it with 0xdeadbeef; the properties' names and values
 * point into the flattened tree. Neither is read after the jump: the loader
 * built AuxOS's tree from a copy when it armed.
 */
void bitmap_find_boot_tree(void)
{
	struct device_node *np;
	unsigned long end;
	phys_addr_t pa;
	unsigned long len;

	if (of_root && virt_addr_valid(of_root) && PageReserved(virt_to_page(of_root))) {
		end = (unsigned long)of_root;
		for (np = of_find_all_nodes(NULL); np; np = of_find_all_nodes(np)) {
			boot_tree_extend(np, sizeof(*np) + strlen(np->full_name) + 1, &end);
			for (struct property *pp = np->properties; pp; pp = pp->next)
				boot_tree_extend(pp, sizeof(*pp), &end);
		}
		/* the marker follows the last object, at its alignment */
		for (unsigned long at = ALIGN(end, 4); at < end + 64; at += 4) {
			if (*(const __be32 *)at != cpu_to_be32(0xdeadbeef))
				continue;
			boot_tree_start = PAGE_ALIGN(__pa(of_root));
			boot_tree_end = __pa(at) & PAGE_MASK;
			break;
		}
	}
	if (initial_boot_params &&
	    full_mem_kva_phys((unsigned long)initial_boot_params, &pa, &len) &&
	    pfn_valid(PHYS_PFN(pa)) && PageReserved(pfn_to_page(PHYS_PFN(pa)))) {
		boot_fdt_start = PAGE_ALIGN(pa);
		boot_fdt_end = (pa + fdt_totalsize(initial_boot_params)) & PAGE_MASK;
	}
}

/* where the old kernel's pstore kept its log, found before the scan */
static struct kexec_into_auxos_run crash_log;

/*
 * Whether memory that NODE has under /reserved-memory lies in LOG; also if
 * that cannot be told. A place of no length, as some trees have for what is
 * not in use, has none. One without an address of its own is looked up.
 */
static bool crash_log_overlaps(struct device_node *node, const struct resource *log)
{
	struct reserved_mem *rmem;
	struct resource res;
	u64 size;
	int i;

	for (i = 0; of_get_address(node, i, &size, NULL); i++)
		if (size && (of_address_to_resource(node, i, &res) ||
			     (res.start <= log->end && log->start <= res.end)))
			return true;
	if (i)
		return false;
	rmem = of_reserved_mem_lookup(node);
	return rmem && rmem->size && rmem->base <= log->end && log->start <= rmem->base + rmem->size - 1;
}

/*
 * Whether the driver of OWNER is the only one that LOG, all there is of
 * REGION, is for: no other node, switched on or not, is given it or memory
 * that overlaps it.
 */
static bool crash_log_alone(struct device_node *region, struct device_node *owner,
			    const struct resource *log)
{
	struct device_node *np, *at, *parent = of_get_parent(region), *reserved = of_find_node_by_path("/reserved-memory");
	bool alone = parent && parent == reserved &&
		     of_device_is_available(owner) && of_device_is_available(region) &&
		     !of_property_read_bool(region, "reusable") &&
		     !of_device_is_compatible(region, "shared-dma-pool");

	for (np = of_find_all_nodes(NULL); np; np = of_find_all_nodes(np)) {
		/* a list may have empty places in it */
		int count = np == owner ? 0 : of_count_phandle_with_args(np, "memory-region", NULL);

		for (int i = 0; alone && i < count; i++) {
			at = of_parse_phandle(np, "memory-region", i);
			alone = !at || (at != region && !crash_log_overlaps(at, log));
			of_node_put(at);
		}
	}
	if (parent)
		for_each_child_of_node(parent, np)
			if (np != region && crash_log_overlaps(np, log))
				alone = false;
	of_node_put(parent);
	of_node_put(reserved);
	return alone;
}

/*
 * The log of ramoops lies in plain RAM that a tree reserves, so it counts as
 * another owner's below. But only the old kernel wrote there, and it has
 * stopped: AuxOS's own ramoops may have it. The tree goes over as it is, so
 * AuxOS does not take it for free memory. In doubt it stays another owner's.
 */
void bitmap_find_crash_log(void)
{
	struct device_node *np, *region;
	struct reserved_mem *rmem;
	struct resource res;
	u64 size;

	crash_log = (struct kexec_into_auxos_run){};
	/* one is the region itself, the other a device that is given one */
	np = of_find_compatible_node(NULL, NULL, "ramoops");
	if (np) {
		region = of_node_get(np);
	} else {
		np = of_find_compatible_node(NULL, NULL, "qcom,ramoops");
		region = of_parse_phandle(np, "memory-region", 0);
	}
	rmem = region ? of_reserved_mem_lookup(region) : NULL;
	/* the lookup goes by name and has only the first range */
	if (rmem && of_get_address(region, 0, &size, NULL) && size && !of_get_address(region, 1, NULL, NULL) &&
	    !of_address_to_resource(region, 0, &res) &&
	    res.start == rmem->base && resource_size(&res) == rmem->size &&
	    PAGE_ALIGNED(res.start | rmem->size) && crash_log_alone(region, np, &res))
		for (unsigned int i = 0; i < full_mem_avoid_n; i++)
			if (full_mem_avoid[i].start <= res.start && full_mem_avoid[i].end > res.end)
				crash_log = (struct kexec_into_auxos_run){ res.start, res.end + 1 };
	of_node_put(region);
	of_node_put(np);
}

static void bitmap_boot_tree_usable(void)
{
	if (boot_tree_start < boot_tree_end)
		bitmap_set_usable(boot_tree_start, boot_tree_end);
	if (boot_fdt_start < boot_fdt_end)
		bitmap_set_usable(boot_fdt_start, boot_fdt_end);
}

/* A table page the walk reached; one in the kernel image went with the image. */
static void bitmap_table_page_usable(const void *entry)
{
	u64 pa;

	if (!virt_addr_valid(entry))
		return;
	pa = __pa(entry) & PAGE_MASK;
	bitmap_set_usable(pa, pa + PAGE_SIZE);
}

/*
 * The kernel's own page tables. The linear map is mapped with pages
 * (rodata=full), so its PTE tables alone take 2 MiB per GiB, allocated from
 * memblock before the page allocator ran. Nothing walks them after the jump:
 * the trampoline runs on this module's tables and copies with the MMU off,
 * and AuxOS builds its own. Only the tables are marked, never what they map.
 */
static void bitmap_kernel_tables_usable(void)
{
	unsigned long next;

	for (unsigned long addr = PAGE_OFFSET; addr; addr = next) {
		pgd_t *pgd = pgd_offset_k(addr);
		p4d_t *p4d;
		pud_t *pud;

		next = pgd_addr_end(addr, 0);
		if (pgd_none(READ_ONCE(*pgd)))
			continue;
		p4d = p4d_offset(pgd, addr);
		if (p4d_none(READ_ONCE(*p4d)))
			continue;
		pud = pud_offset(p4d, addr);
		bitmap_table_page_usable(pud);
		for (unsigned long pud_addr = addr, pud_next; pud_addr != next; pud_addr = pud_next, pud++) {
			pmd_t *pmd;

			pud_next = pud_addr_end(pud_addr, next);
			if (pud_none(READ_ONCE(*pud)) || pud_leaf(READ_ONCE(*pud)))
				continue;
			pmd = pmd_offset(pud, pud_addr);
			bitmap_table_page_usable(pmd);
			for (unsigned long pmd_addr = pud_addr, pmd_next; pmd_addr != pud_next; pmd_addr = pmd_next, pmd++) {
				pmd_next = pmd_addr_end(pmd_addr, pud_next);
				if (pmd_none(READ_ONCE(*pmd)) || pmd_leaf(READ_ONCE(*pmd)))
					continue;
				bitmap_table_page_usable(pte_offset_kernel(pmd, pmd_addr));
			}
		}
	}
}

/*
 * What this module holds serves only until AuxOS starts: the staged pages,
 * the copy list, the trampoline and its tables are done with once the copy
 * is, and the scan's buffers once the bitmap is staged. AuxOS reads the
 * bitmap after all of that: hand them over.
 */
static void bitmap_own_usable(void)
{
	size_t vm_len = BITS_TO_LONGS(full_mem_vm_npfn) * sizeof(unsigned long);
	struct page *page;

	list_for_each_entry(page, &owned_pages, lru) {
		u64 pa = page_to_phys(page);

		bitmap_set_usable(pa, pa + PAGE_SIZE);
	}
	bitmap_buffer_usable(full_mem_bitmap, full_mem_bitmap_len);
	bitmap_buffer_usable(full_mem_vm_bits, vm_len);
	bitmap_buffer_usable(full_mem_own_bits, vm_len);
	bitmap_buffer_usable(full_mem_smmu_bits, vm_len);
}

/*
 * The unusable-memory bitmap: the scan set a bit for every usable page; the
 * destinations are usable too. Invert, pack the header, the ranges and their
 * bits at the front of its room (its rest stays zero) and write it over the
 * staged data. A page outside the ranges is unusable to AuxOS as well. Gives
 * the bytes it marks unusable.
 */
static int full_mem_write_unusable(u64 *unusable)
{
	u8 *bits = full_mem_bitmap + KEXEC_INTO_AUXOS_BITMAP_HEADER;
	size_t table = 24 + (size_t)bitmap_ranges * 16, bytes = (bitmap_bits + 7) / 8;
	__be32 *head = (__be32 *)full_mem_bitmap;
	struct kexec_into_auxos_run region;
	u64 count = 0;

	bitmap_set_usable(crash_log.start, crash_log.end);
	/* another owner's as a whole, though the scan found free pages in it */
	for (unsigned int i = 0; shared_region_get(i, &region); i++)
		bitmap_mark(region.start, region.end, false);
	for (unsigned int i = 0; i < range_count; i++)
		bitmap_set_usable(ranges[i].start, ranges[i].end);
	/* AuxOS reserves these itself before anything can reuse them */
	for (unsigned int i = 0; i < lpi_table_count; i++)
		bitmap_set_usable(lpi_tables[i].start, lpi_tables[i].end);
	bitmap_own_usable();
	bitmap_hashes_usable();
	bitmap_kernel_tables_usable();
	bitmap_boot_tree_usable();
	bitmap_log_buf_usable();
	for (size_t i = 0; i < bytes; i++) {
		bits[i] = ~bits[i];
		/* bits past the last range stay clear */
		if (i == bytes - 1 && bitmap_bits % 8)
			bits[i] &= (1U << (bitmap_bits % 8)) - 1;
		count += hweight8(bits[i]);
	}
	/* the bits move down over the unused range table */
	memmove(full_mem_bitmap + table, bits, bytes);
	memset(full_mem_bitmap + table + bytes, 0, full_mem_bitmap_len - table - bytes);
	head[0] = cpu_to_be32(KEXEC_INTO_AUXOS_UNUSABLE_MAGIC);
	head[1] = cpu_to_be32(KEXEC_INTO_AUXOS_UNUSABLE_VERSION);
	head[2] = cpu_to_be32(PAGE_SIZE);
	head[3] = cpu_to_be32(bitmap_ranges);
	head[4] = 0;
	head[5] = 0;
	for (unsigned int i = 0; i < bitmap_ranges; i++) {
		__be64 *cell = (__be64 *)(full_mem_bitmap + 24 + i * 16);

		cell[0] = cpu_to_be64(PFN_PHYS(bitmap_range[i].start_pfn));
		cell[1] = cpu_to_be64(bitmap_range[i].end_pfn - bitmap_range[i].start_pfn);
	}
	/* AuxOS refuses a bitmap whose checksum does not match */
	head[4] = cpu_to_be32(crc32_le(~0U, full_mem_bitmap, table + bytes) ^ ~0U);
	*unusable = count << PAGE_SHIFT;
	return staged_write(full_mem_bitmap_reg, full_mem_bitmap, full_mem_bitmap_len) ? 0 : -EFAULT;
}

/*
 * Scan every System RAM page and write the unusable-memory bitmap; /memory
 * goes to AuxOS as it is. AuxOS must find its Image, initramfs and tree inside
 * the bitmap's ranges, or it would take them for the old system's.
 */
int full_mem_rewrite(void)
{
	struct full_mem_scan sc = {};
	u64 unusable;

	drain_local_pages(NULL);
	bitmap_ranges = 0;
	bitmap_bits = 0;
	bitmap_lost = 0;
	bitmap_overflow = false;
	memset(full_mem_bitmap, 0, full_mem_bitmap_len);
	/* only this CPU is left and IRQs are off: the vmap list holds still */
	if (full_mem_vm_bits) {
		full_mem_vm_mark(full_mem_vm_bits, full_mem_vm_npfn);
		sc.vm_bits = full_mem_vm_bits;
		sc.vm_npfn = full_mem_vm_npfn;
	}
	if (full_mem_own_bits) {
		full_mem_own_mark(full_mem_own_bits);
		sc.own_bits = full_mem_own_bits;
	}
	if (full_mem_smmu_bits) {
		struct full_mem_smmu_stats st;

		full_mem_smmu_mark(&st);
		sc.smmu_bits = full_mem_smmu_bits;
	}
	walk_system_ram_range(0, PHYS_PFN(1ULL << 40), &sc, full_mem_walk);
	for (unsigned int i = 0; i < range_count; i++)
		for (unsigned long pfn = PHYS_PFN(ranges[i].start); pfn < PHYS_PFN(PAGE_ALIGN(ranges[i].end)); pfn++)
			if (bitmap_bit(pfn) < 0)
				return -ENOSPC;
	if (bitmap_overflow || bitmap_lost) {
		pr_err("kexec-into-auxos: unusable-memory bitmap: range or room overflow in RAM %llu MiB\n",
		       sc.ram >> 20);
		return -ENOSPC;
	}
	if (full_mem_write_unusable(&unusable) || !shared_write() || !remotes_write())
		return -EFAULT;
	if (unusable < sc.ram) {
		u64 represented = bitmap_bits << PAGE_SHIFT;
		u64 outside = sc.ram > represented ? sc.ram - represented : 0;

		if (sc.ram - unusable > outside)
			return 0;
	}
	/*
	 * Only a failed scan reports: once the bitmap is final nothing may log
	 * (dynamic debug can allocate, a console can start I/O), and a failure
	 * restarts instead of jumping.
	 */
	pr_err("kexec-into-auxos: unusable-memory bitmap: RAM %llu MiB, all %llu MiB unusable in %u ranges\n",
	       sc.ram >> 20, unusable >> 20, bitmap_ranges);
	full_mem_print_kinds(&sc);
	return -ENOSPC;
}
