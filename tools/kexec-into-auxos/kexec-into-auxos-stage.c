// SPDX-License-Identifier: GPL-2.0
/*
 * kexec-into-auxos: the staged pages. A plan declares every destination
 * first; each segment's bytes are then copied into pages the trampoline can
 * read after the MMU is off, listed page by page in the copy list, and
 * arming adds the trampoline and its identity table.
 */
#include <linux/file.h>
#include <linux/fs.h>
#include <linux/gfp.h>
#include <linux/slab.h>
#include <linux/vmalloc.h>
#include <asm/memory.h>
#include <asm/pgtable-hwdef.h>
#include <linux/pgtable.h>
#include "kexec-into-auxos-internal.h"

static bool phys_in_ranges(phys_addr_t pa)
{
	for (unsigned int i = 0; i < range_count; i++)
		if (pa + PAGE_SIZE > ranges[i].start && pa < ranges[i].end)
			return true;
	return false;
}

/*
 * A page the trampoline reads must survive the copy: none may lie inside a
 * destination. Rejected pages are held until allocation ends, so the
 * allocator does not hand them back at once.
 */
static struct page *alloc_safe_page(void)
{
	LIST_HEAD(rejected);
	struct page *page, *bad, *next;

	for (;;) {
		page = alloc_page(GFP_KERNEL | __GFP_ZERO);
		if (!page)
			break;
		if (!phys_in_ranges(page_to_phys(page)) &&
		    page_to_phys(page) < BIT_ULL(39))
			break;
		list_add(&page->lru, &rejected);
	}
	list_for_each_entry_safe(bad, next, &rejected, lru) {
		list_del(&bad->lru);
		__free_page(bad);
	}
	if (page)
		list_add(&page->lru, &owned_pages);
	return page;
}

void free_all(void)
{
	struct page *page, *tmp;

	remotes_release();
	release_claims();
	list_for_each_entry_safe(page, tmp, &owned_pages, lru) {
		list_del(&page->lru);
		__free_page(page);
	}
	list_head_page = list_cur_page = tramp_page = pgd_page = empty_pgd_page = NULL;
	zero_page_src = NULL;
	list_cur_index = 0;
	range_count = 0;
	entry_addr = dtb_addr = 0;
	armed = false;
	if (plan_owner)
		sock_put(plan_owner);
	plan_owner = NULL;
	WRITE_ONCE(plan_owner_portid, 0);
	kvfree(full_mem_bitmap);
	full_mem_bitmap = NULL;
	kvfree(full_mem_vm_bits);
	full_mem_vm_bits = NULL;
	kvfree(full_mem_own_bits);
	full_mem_own_bits = NULL;
	kvfree(full_mem_smmu_bits);
	full_mem_smmu_bits = NULL;
	full_mem_smmu_unmap();
	full_mem_vm_npfn = 0;
	full_mem = false;
	full_mem_bitmap_reg = 0;
	full_mem_bitmap_len = 0;
	shared_wanted = false;
	remotes_wanted = false;
	full_mem_avoid_n = 0;
	late = false;
	late_initrd_start = 0;
	late_initrd_end = 0;
}

static struct kexec_into_auxos_entry *list_slot(void)
{
	struct kexec_into_auxos_entry *slots;
	struct page *next;

	if (!list_cur_page) {
		list_head_page = list_cur_page = alloc_safe_page();
		if (!list_cur_page)
			return NULL;
		list_cur_index = 0;
	}
	slots = page_address(list_cur_page);
	if (list_cur_index == ENTRIES_PER_PAGE - 1) {
		/* the last slot chains to a new list page */
		next = alloc_safe_page();
		if (!next)
			return NULL;
		slots[list_cur_index] = (struct kexec_into_auxos_entry){
			.dst = ENTRY_NEXT, .src = page_to_phys(next),
		};
		list_cur_page = next;
		list_cur_index = 0;
		slots = page_address(next);
	}
	return &slots[list_cur_index++];
}

/*
 * Every destination is declared before any page is allocated; those given
 * as KEXEC_INTO_AUXOS_DEST_AUTO are placed and claimed here, and their
 * addresses returned in the plan.
 */
int set_plan(struct kexec_into_auxos_plan *plan)
{
	if (armed || range_count || !list_empty(&owned_pages))
		return -EBUSY;
	if (!plan->count || plan->count > KEXEC_INTO_AUXOS_MAX_SEGMENTS ||
	    plan->avoid_count > KEXEC_INTO_AUXOS_MAX_AVOID)
		return -EINVAL;
	/* the full map is found at the jump; claims would only shrink it */
	if (plan->flags & ~(KEXEC_INTO_AUXOS_PLAN_FULL_MEM | KEXEC_INTO_AUXOS_PLAN_LATE) ||
	    (plan->flags & KEXEC_INTO_AUXOS_PLAN_FULL_MEM && plan->ram_want))
		return -EINVAL;
	/* the jump places only what it also maps around */
	if (plan->flags & KEXEC_INTO_AUXOS_PLAN_LATE &&
	    !(plan->flags & KEXEC_INTO_AUXOS_PLAN_FULL_MEM))
		return -EINVAL;
	if (plan->flags & KEXEC_INTO_AUXOS_PLAN_LATE && plan->ram_want)
		return -EINVAL;
	for (unsigned int i = 0; i < plan->count; i++)
		if (plan->range[i].dest == KEXEC_INTO_AUXOS_DEST_AUTO &&
		    !plan->ram_want && !(plan->flags & KEXEC_INTO_AUXOS_PLAN_FULL_MEM))
			return -EINVAL;
	full_mem = plan->flags & KEXEC_INTO_AUXOS_PLAN_FULL_MEM;
	late = plan->flags & KEXEC_INTO_AUXOS_PLAN_LATE;
	full_mem_avoid_n = full_mem ? plan->avoid_count : 0;
	for (unsigned int i = 0; i < full_mem_avoid_n; i++)
		full_mem_avoid[i] = (struct kexec_into_auxos_run){ plan->avoid[i].start, plan->avoid[i].end };
	if (full_mem)
		full_mem_collect_live();
	if (late) {
		for (unsigned int i = 0; i < plan->count; i++) {
			u64 len = plan->range[i].len;

			if (plan->range[i].dest != KEXEC_INTO_AUXOS_DEST_AUTO ||
			    !len || PAGE_ALIGN(len) < len || PAGE_ALIGN(len) > LATE_STRIDE)
				return -EINVAL;
			late_start[i] = LATE_BASE + i * LATE_STRIDE;
			ranges[i] = (struct kexec_into_auxos_range){
				.start = late_start[i], .end = late_start[i] + PAGE_ALIGN(len),
			};
			plan->range[i].dest = late_start[i];
			range_count = i + 1;
		}
		return 0;
	}
	for (unsigned int i = 0; i < plan->count; i++) {
		u64 dest = plan->range[i].dest, len = plan->range[i].len;

		if (dest == KEXEC_INTO_AUXOS_DEST_AUTO) {
			if (!len || PAGE_ALIGN(len) < len)
				return -EINVAL;
			ranges[i] = (struct kexec_into_auxos_range){ 0, 0 };	/* placed below */
			range_count = i + 1;
			continue;
		}
		if (!len || PAGE_ALIGN(len) < len || !PAGE_ALIGNED(dest) ||
		    dest + PAGE_ALIGN(len) < dest)
			return -EINVAL;
		if (!memblock_is_region_memory(dest, PAGE_ALIGN(len)))
			return -ERANGE;
		for (unsigned int j = 0; j < i; j++)
			if (overlaps(dest, dest + PAGE_ALIGN(len), ranges[j].start, ranges[j].end))
				return -EINVAL;
		ranges[i] = (struct kexec_into_auxos_range){
			.start = dest, .end = dest + PAGE_ALIGN(len),
		};
		range_count = i + 1;
	}
	for (unsigned int i = 0; i < plan->count; i++) {
		u64 len = PAGE_ALIGN(plan->range[i].len), dest;
		int r;

		if (plan->range[i].dest != KEXEC_INTO_AUXOS_DEST_AUTO)
			continue;
		r = place_auto(plan, len, &dest);
		if (r) {
			pr_err("kexec-into-auxos: no free run of %#llx bytes to place a destination in\n", len);
			return r;
		}
		plan->range[i].dest = dest;
		ranges[i] = (struct kexec_into_auxos_range){ .start = dest, .end = dest + len };
	}
	if (plan->ram_want)
		return claim_ram(plan);
	return 0;
}

/*
 * Read len bytes of src from *pos into buf; a file shorter than that is
 * refused.
 */
static int read_exact(struct file *src, loff_t *pos, void *buf, size_t len)
{
	while (len) {
		ssize_t n = kernel_read(src, buf, len, pos);

		if (n < 0)
			return n;
		if (!n)
			return -EINVAL;
		buf += n;
		len -= n;
	}
	return 0;
}

/*
 * Copy one declared destination's bytes, read from src at offset 0, into
 * safe pages, once. The rest of the destination (an Image's BSS and other
 * tail past the file) is copied from a zero page: nothing of Android's is
 * left in it.
 */
int add_segment(const struct kexec_into_auxos_segment *seg, struct file *src)
{
	u64 len = seg->len, done = 0;
	loff_t pos = 0;
	struct kexec_into_auxos_range *range = NULL;

	if (armed)
		return -EBUSY;
	for (unsigned int i = 0; i < range_count; i++)
		if (ranges[i].start == seg->dest)
			range = &ranges[i];
	if (!range || range->filled || !len || PAGE_ALIGN(len) < len ||
	    PAGE_ALIGN(len) > range->end - range->start)
		return -EINVAL;
	if (seg->bitmap_len && (!full_mem || full_mem_bitmap_len ||
	    seg->bitmap_len > KEXEC_INTO_AUXOS_BITMAP_BYTES ||
	    seg->bitmap_len < KEXEC_INTO_AUXOS_BITMAP_HEADER ||
	    seg->bitmap_reg & 3 || seg->bitmap_reg > len || len - seg->bitmap_reg < seg->bitmap_len))
		return -EINVAL;
	if (seg->shared_reg && (!seg->bitmap_len || seg->shared_reg & 3 || seg->shared_reg > len ||
	    len - seg->shared_reg < KEXEC_INTO_AUXOS_SHARED_BYTES ||
	    overlaps(seg->shared_reg, (u64)seg->shared_reg + KEXEC_INTO_AUXOS_SHARED_BYTES,
		     seg->bitmap_reg, seg->bitmap_reg + seg->bitmap_len)))
		return -EINVAL;
	/* the list of remotes is of no use without that of shared memory */
	if (seg->remotes_reg && (!seg->shared_reg || seg->remotes_reg & 3 || seg->remotes_reg > len ||
	    len - seg->remotes_reg < KEXEC_INTO_AUXOS_REMOTES_BYTES ||
	    overlaps(seg->remotes_reg, (u64)seg->remotes_reg + KEXEC_INTO_AUXOS_REMOTES_BYTES,
		     seg->shared_reg, (u64)seg->shared_reg + KEXEC_INTO_AUXOS_SHARED_BYTES) ||
	    overlaps(seg->remotes_reg, (u64)seg->remotes_reg + KEXEC_INTO_AUXOS_REMOTES_BYTES,
		     seg->bitmap_reg, seg->bitmap_reg + seg->bitmap_len)))
		return -EINVAL;
	if ((seg->initrd_start || seg->initrd_end) &&
	    (!late || late_initrd_start || !seg->initrd_start || !seg->initrd_end ||
	     seg->initrd_start > len || len - seg->initrd_start < 8 ||
	     seg->initrd_end > len || len - seg->initrd_end < 8))
		return -EINVAL;
	if (seg->initrd_start) {
		late_initrd_start = seg->dest + seg->initrd_start;
		late_initrd_end = seg->dest + seg->initrd_end;
	}
	if (seg->bitmap_len) {
		full_mem_bitmap_reg = seg->dest + seg->bitmap_reg;
		full_mem_bitmap_len = seg->bitmap_len;
		shared_wanted = seg->shared_reg != 0;
		shared_offset = (s64)seg->shared_reg - (s64)seg->bitmap_reg;
		remotes_wanted = seg->remotes_reg != 0;
		remotes_offset = (s64)seg->remotes_reg - (s64)seg->bitmap_reg;
	}
	range->filled = true;
	while (done < len) {
		struct kexec_into_auxos_entry *slot;
		struct page *page = alloc_safe_page();
		size_t chunk = min_t(u64, PAGE_SIZE, len - done);
		int r;

		if (!page)
			return -ENOMEM;
		r = read_exact(src, &pos, page_address(page), chunk);
		if (r)
			return r;
		slot = list_slot();
		if (!slot)
			return -ENOMEM;
		*slot = (struct kexec_into_auxos_entry){
			.dst = seg->dest + done, .src = page_to_phys(page),
		};
		done += chunk;
	}
	for (u64 pa = seg->dest + PAGE_ALIGN(len); pa < range->end; pa += PAGE_SIZE) {
		struct kexec_into_auxos_entry *slot;

		if (!zero_page_src && !(zero_page_src = alloc_safe_page()))
			return -ENOMEM;
		slot = list_slot();
		if (!slot)
			return -ENOMEM;
		*slot = (struct kexec_into_auxos_entry){ .dst = pa, .src = page_to_phys(zero_page_src) };
	}
	return 0;
}

static bool addr_in_ranges(u64 addr)
{
	for (unsigned int i = 0; i < range_count; i++)
		if (addr >= ranges[i].start && addr < ranges[i].end)
			return true;
	return false;
}

/*
 * The trampoline page, a level-1 identity table for its 1 GB block, and an
 * empty table that holds TTBR0 while TCR changes.
 */
static int prepare_jump(void)
{
	size_t len = kexec_into_auxos_tramp_end - kexec_into_auxos_tramp;
	struct kexec_into_auxos_entry *end;
	u64 *pgd, pa;

	if (len > PAGE_SIZE)
		return -E2BIG;
	tramp_page = alloc_safe_page();
	pgd_page = alloc_safe_page();
	empty_pgd_page = alloc_safe_page();
	end = list_slot();
	if (!tramp_page || !pgd_page || !empty_pgd_page || !end)
		return -ENOMEM;
	*end = (struct kexec_into_auxos_entry){ .dst = ENTRY_END };
	memcpy(page_address(tramp_page), kexec_into_auxos_tramp, len);
	pa = page_to_phys(tramp_page);
	pgd = page_address(pgd_page);
	pgd[(pa >> 30) & 0x1ff] = (pa & ~(SZ_1G - 1)) | PMD_TYPE_SECT | PMD_SECT_AF |
		PMD_SECT_S | PMD_ATTRINDX(MT_NORMAL) | PMD_SECT_UXN;
	return 0;
}

int do_arm(const struct kexec_into_auxos_arm *req)
{
	int r = 0;

	if (armed || !list_head_page || !addr_in_ranges(req->entry) ||
	    !addr_in_ranges(req->dtb) || req->dtb & 7)
		return -EINVAL;
	for (unsigned int i = 0; i < range_count; i++)
		if (!ranges[i].filled)
			r = -ENODATA;
	if (!r && full_mem) {
		/* the unusable-memory bitmap must lie in the tree the jump hands over */
		bool bitmap_in_tree = false;

		for (unsigned int i = 0; i < range_count; i++) {
			if (req->dtb < ranges[i].start || req->dtb >= ranges[i].end)
				continue;
			if (full_mem_bitmap_reg >= req->dtb &&
			    full_mem_bitmap_reg + full_mem_bitmap_len <= ranges[i].end)
				bitmap_in_tree = true;
		}
		if (!full_mem_bitmap_len || !bitmap_in_tree)
			r = -EINVAL;
		else if (!(full_mem_bitmap = kvzalloc(full_mem_bitmap_len, GFP_KERNEL)))
			r = -ENOMEM;
		/* without them vmalloc and memmap pages only stay out of the map */
		else if ((full_mem_vm_bits = full_mem_vm_alloc(&full_mem_vm_npfn)))
			full_mem_own_bits = full_mem_vm_alloc(&full_mem_vm_npfn);
		/* without this one nothing a device may still write is known: no plan */
		if (!r && !(full_mem_smmu_bits = full_mem_vm_alloc(&full_mem_vm_npfn)))
			r = -ENOMEM;
		if (!r)
			r = full_mem_smmu_map();
		shared_find();
		remotes_find();
	}
	if (!r) {
		find_boot_blocks();
		r = claim_destinations();
	}
	if (!r)
		r = check_destinations();
	if (r)
		return r;
	r = prepare_jump();
	if (r)
		return r;
	entry_addr = req->entry;
	dtb_addr = req->dtb;
	armed = true;
	pr_info("kexec-into-auxos: armed: %u segments, entry %#llx, tree %#llx, trampoline %pa\n",
		range_count, entry_addr, dtb_addr, &(phys_addr_t){page_to_phys(tramp_page)});
	for (unsigned int i = 0; i < range_count; i++)
		pr_debug("kexec-into-auxos:   [%#llx, %#llx)\n", ranges[i].start, ranges[i].end);
	return 0;
}

/* The staged copy of destination page dst: the page the trampoline copies it from. */
void *staged_page(u64 dst)
{
	struct kexec_into_auxos_entry *slots = page_address(list_head_page);

	for (unsigned int i = 0;; i++) {
		if (slots[i].dst == ENTRY_END)
			return NULL;
		if (slots[i].dst == ENTRY_NEXT) {
			slots = phys_to_virt(slots[i].src);
			i = -1U;
			continue;
		}
		if (slots[i].dst == dst)
			return phys_to_virt(slots[i].src);
	}
}

bool staged_write(u64 dst, const void *buf, size_t len)
{
	while (len) {
		size_t off = dst & ~PAGE_MASK, chunk = min_t(size_t, len, PAGE_SIZE - off);
		void *page = staged_page(dst - off);

		if (!page)
			return false;
		memcpy(page + off, buf, chunk);
		dst += chunk;
		buf += chunk;
		len -= chunk;
	}
	return true;
}

bool staged_read(u64 dst, void *buf, size_t len)
{
	while (len) {
		size_t off = dst & ~PAGE_MASK, chunk = min_t(size_t, len, PAGE_SIZE - off);
		void *page = staged_page(dst - off);

		if (!page)
			return false;
		memcpy(buf, page + off, chunk);
		dst += chunk;
		buf += chunk;
		len -= chunk;
	}
	return true;
}
