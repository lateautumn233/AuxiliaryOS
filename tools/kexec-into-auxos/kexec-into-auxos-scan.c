// SPDX-License-Identifier: GPL-2.0
/*
 * kexec-into-auxos: the full-memory scan (KEXEC_INTO_AUXOS_PLAN_FULL_MEM).
 *
 * On Gunyah, pages Android assigned to TZ or
 * lent to another VM (secure heaps, mem-buf, guest memory pinned by a VMM)
 * leave its stage 2, and AuxOS's first clear of one is a fatal SEA. Nothing
 * marks all of them, so take a page only when its state shows this CPU used
 * it as ordinary memory and no device can still reach it: free in the buddy
 * allocator, slab, a page table, or a file page-cache folio held by nothing
 * but its cache, mappings and private data, or a process's private folio held
 * only by its mappings. Shmem and dma-buf folios are left out: a display
 * Android leaves running may still fetch from them; so is a pinned folio, by
 * its extra references, and any isolated pageblock, which an allocation is
 * taking apart. CMA pageblocks are judged page by page like the rest: what a
 * CMA heap lent away is allocated, and its free pages are this CPU's. A 64 KiB block
 * goes to AuxOS only when every page in it qualifies: finer blocks give
 * more, but in runs too many for the reg's slots. Run with IRQs off and
 * only CPU 0 left, right before the jump.
 */
#include <linux/bitmap.h>
#include <linux/kallsyms.h>
#include <linux/memblock.h>
#include <linux/page-isolation.h>
#include <linux/pagemap.h>
#include <linux/pgtable.h>
#include <linux/slab.h>
#include <linux/vmalloc.h>
#include <linux/of.h>
#include <linux/of_address.h>
#include <linux/io.h>
#include "kexec-into-auxos-internal.h"

/*
 * The pages behind every vmalloc area (VM_ALLOC) the running kernel holds:
 * its own memory, which no device reads once it shut down, as its slab is.
 * One bit per pfn below max_pfn, marked right before a scan.
 */
unsigned long *full_mem_vm_alloc(unsigned long *npfn)
{
	*npfn = max_pfn;
	return kvcalloc(BITS_TO_LONGS(*npfn), sizeof(unsigned long), GFP_KERNEL);
}

/*
 * The vmalloc users whose memory is CPU-only by construction: no device is
 * given it. Anything else (a driver's or a wrapper's area) stays out, as an
 * area mapped for DMA looks the same from its pages.
 */
static const struct {
	const char *name;
	const char *module;	/* NULL: built into the kernel, no " [..]" */
} full_mem_vm_users[] = {
	{ "f2fs_build_segment_manager" },	/* in-memory SIT and free bitmaps */
	{ "kernel_clone" }, { "fork_idle" },	/* task stacks (VMAP_STACK) */
	{ "disksize_store", "zram" },		/* zram's slot table; data is zsmalloc pages */
	{ "load_module" },			/* module text, data and bss */
	{ "__arm64_sys_swapon" },		/* swap_map and cluster info */
	{ "pcpu_create_chunk" },		/* per-CPU areas */
	{ "bpf_jit_alloc_exec" }, { "bpf_prog_alloc_no_stats" }, { "htab_map_alloc" },
	{ "prealloc_init" },			/* a BPF hash map's preallocated elements */
	{ "array_map_alloc" },			/* a BPF array map */
	/*
	 * msm_drm's event log: one vzalloc() ring the CPU writes and reads (for
	 * debugfs and dumps), never given to a device. Its pages lie scattered
	 * through RAM: some 600 holes for 3 MiB.
	 */
	{ "sde_evtlog_init", "msm_drm" },
};

/*
 * CPU-only users whose areas carry no page array: a per-CPU chunk maps the
 * pages it populates one by one, a BPF ring buffer vmaps its pages (twice).
 * Their pages are found through the kernel's tables instead.
 */
static const char *const full_mem_vm_walked[] = {
	"pcpu_get_vm_areas",
	"bpf_ringbuf_alloc",
};

static bool full_mem_vm_walk_user(unsigned long caller)
{
	char name[KSYM_SYMBOL_LEN];
	size_t len;

	sprint_symbol_no_offset(name, caller);
	/* built into the kernel: no " [module]" part */
	if (strstr(name, " ["))
		return false;
	len = strcspn(name, " .");
	for (unsigned int i = 0; i < ARRAY_SIZE(full_mem_vm_walked); i++)
		if (strlen(full_mem_vm_walked[i]) == len && !strncmp(name, full_mem_vm_walked[i], len))
			return true;
	return false;
}

/*
 * Whether a kallsyms name is one of the users. The function name is what
 * comes before a compiler suffix (".cfi", ".lto_priv.0") or the module part
 * (" [zram]"), and the module must be the user's own: none for a built-in
 * user, so a same-named function in another module never qualifies.
 */
bool full_mem_vm_listed(const char *sym)
{
	size_t len = strcspn(sym, " .");
	const char *module = strstr(sym, " [");
	size_t module_len = 0;

	/* the module part is exactly " [name]" at the end */
	if (module) {
		module += 2;
		module_len = strlen(module);
		if (!module_len || module[module_len - 1] != ']')
			return false;
		module_len--;
	}
	for (unsigned int i = 0; i < ARRAY_SIZE(full_mem_vm_users); i++) {
		const char *want = full_mem_vm_users[i].module;

		if (strlen(full_mem_vm_users[i].name) != len ||
		    strncmp(sym, full_mem_vm_users[i].name, len))
			continue;
		/* a built-in user from a module, or a module user from elsewhere, is not it */
		if (!want != !module)
			continue;
		if (want && (strlen(want) != module_len || strncmp(module, want, module_len)))
			continue;
		return true;
	}
	return false;
}

bool full_mem_vm_core(unsigned long caller)
{
	char name[KSYM_SYMBOL_LEN];

	sprint_symbol_no_offset(name, caller);
	return full_mem_vm_listed(name);
}

/*
 * The physical page behind a kernel virtual address, by walking the kernel's
 * tables: the struct page array lives in vmemmap, which no __pa() covers.
 * *len is how far the leaf goes on from va.
 */
bool full_mem_kva_phys(unsigned long va, phys_addr_t *pa, unsigned long *len)
{
	pgd_t *pgd = pgd_offset_k(va);
	p4d_t *p4d;
	pud_t *pud;
	pmd_t *pmd;
	pte_t *pte;

	if (pgd_none(READ_ONCE(*pgd)))
		return false;
	p4d = p4d_offset(pgd, va);
	if (p4d_none(READ_ONCE(*p4d)))
		return false;
	pud = pud_offset(p4d, va);
	if (pud_none(READ_ONCE(*pud)))
		return false;
	if (pud_leaf(READ_ONCE(*pud))) {
		*pa = __pud_to_phys(READ_ONCE(*pud)) + (va & ~PUD_MASK);
		*len = PUD_SIZE - (va & ~PUD_MASK);
		return true;
	}
	pmd = pmd_offset(pud, va);
	if (pmd_none(READ_ONCE(*pmd)))
		return false;
	if (pmd_leaf(READ_ONCE(*pmd))) {
		*pa = __pmd_to_phys(READ_ONCE(*pmd)) + (va & ~PMD_MASK);
		*len = PMD_SIZE - (va & ~PMD_MASK);
		return true;
	}
	pte = pte_offset_kernel(pmd, va);
	if (!pte_present(READ_ONCE(*pte)))
		return false;
	*pa = __pte_to_phys(READ_ONCE(*pte)) + (va & ~PAGE_MASK);
	*len = PAGE_SIZE - (va & ~PAGE_MASK);
	return true;
}

/*
 * Mark the pages behind the struct pages of every System RAM pfn: memblock
 * gave them to the running kernel, which keeps nothing else there.
 */
static int full_mem_own_range(unsigned long start_pfn, unsigned long nr, void *arg)
{
	unsigned long *bits = arg;
	unsigned long va = (unsigned long)pfn_to_page(start_pfn) & PAGE_MASK;
	unsigned long end = PAGE_ALIGN((unsigned long)pfn_to_page(start_pfn + nr - 1) + sizeof(struct page));

	while (va < end) {
		phys_addr_t pa;
		unsigned long len, pfn;

		if (!full_mem_kva_phys(va, &pa, &len)) {
			va += PAGE_SIZE;
			continue;
		}
		len = min(len, end - va);
		for (pfn = PHYS_PFN(pa); pfn < PHYS_PFN(pa + len); pfn++)
			if (pfn < full_mem_vm_npfn)
				__set_bit(pfn, bits);
		va += len;
	}
	return 0;
}

void full_mem_own_mark(unsigned long *bits)
{
	bitmap_zero(bits, full_mem_vm_npfn);
	walk_system_ram_range(0, PHYS_PFN(1ULL << 40), bits, full_mem_own_range);
}

/* Mark the pages an area maps, read from the kernel's tables. */
static void full_mem_vm_walk(const struct vm_struct *vm, unsigned long *bits, unsigned long npfn)
{
	unsigned long va = (unsigned long)vm->addr;
	unsigned long end = va + get_vm_area_size(vm);

	while (va < end) {
		phys_addr_t pa;
		unsigned long len;

		if (!full_mem_kva_phys(va, &pa, &len)) {
			va += PAGE_SIZE;
			continue;
		}
		len = min(len, end - va);
		for (unsigned long pfn = PHYS_PFN(pa); pfn < PHYS_PFN(pa + len); pfn++)
			if (pfn < npfn)
				__set_bit(pfn, bits);
		va += len;
	}
}

void full_mem_vm_mark(unsigned long *bits, unsigned long npfn)
{
	struct vmap_area *va;

	bitmap_zero(bits, npfn);
	list_for_each_entry(va, &vmap_area_list, list) {
		struct vm_struct *vm = va->vm;

		/* vm_map_ram areas have no vm; an area being set up is not whole yet */
		if (!vm || (vm->flags & VM_UNINITIALIZED))
			continue;
		if (!vm->pages) {
			if (full_mem_vm_walk_user((unsigned long)vm->caller))
				full_mem_vm_walk(vm, bits, npfn);
			continue;
		}
		if (!(vm->flags & VM_ALLOC))
			continue;
		/*
		 * Only the CPU-only users above: any other area may be a buffer
		 * a device reaches through an IOMMU, which nothing here could see.
		 */
		if (!full_mem_vm_core((unsigned long)vm->caller))
			continue;
		for (unsigned int i = 0; i < vm->nr_pages; i++) {
			unsigned long pfn = vm->pages[i] ? page_to_pfn(vm->pages[i]) : npfn;

			if (pfn < npfn)
				__set_bit(pfn, bits);
		}
	}
}

/*
 * A reserved page is handed over only when it is the running kernel's own
 * (kexec-into-auxos-classify.h): its image or the memory behind its struct pages,
 * which full_mem_own_mark() found, and neither tree reserves it.
 */
static bool full_mem_reserved_ours(const struct full_mem_scan *sc, unsigned long pfn)
{
	u64 start = PFN_PHYS(pfn);
	bool named = full_mem_live_full;

	if (!full_mem_avoid_n || !sc->own_bits || pfn >= sc->vm_npfn)
		return false;
	for (unsigned int i = 0; !named && i < full_mem_avoid_n; i++)
		named = overlaps(start, start + PAGE_SIZE, full_mem_avoid[i].start, full_mem_avoid[i].end);
	for (unsigned int i = 0; !named && i < full_mem_live_n; i++)
		named = overlaps(start, start + PAGE_SIZE, full_mem_live[i].start, full_mem_live[i].end);
	return fm_reserved_usable(named, pfn - boot_blocks[0].pfn < boot_blocks[0].nr,
				  test_bit(pfn, sc->own_bits));
}

/* A folio's state, for the decisions in kexec-into-auxos-classify.h. */
void full_mem_folio_state(struct folio *folio, struct fm_folio_state *st)
{
	*st = (struct fm_folio_state){
		.lru = folio_test_lru(folio),
		.swapbacked = folio_test_swapbacked(folio),
		.anon = folio_test_anon(folio),
		.swapcache = folio_test_swapcache(folio),
		.unevictable = folio_test_unevictable(folio),
		.mlocked = folio_test_mlocked(folio),
		.has_mapping = folio_mapping(folio) != NULL,
		.has_private = folio_test_private(folio),
		.dirty = folio_test_dirty(folio),
		.writeback = folio_test_writeback(folio),
		.nr_pages = folio_nr_pages(folio),
		.mapcount = folio_mapcount(folio),
		.refcount = folio_ref_count(folio),
	};
}

/* debug counts for survey: what the kernel pages left out look like */
static void full_mem_kern_shape(struct full_mem_scan *sc, struct page *page)
{
	if (PageCompound(page))
		sc->kern[0]++;
	if (page_mapped(page))
		sc->kern[1]++;
	if (page->mapping)
		sc->kern[2]++;
	if (__PageMovable(page))
		sc->kern[3]++;
	if (page_ref_count(page) == 1)
		sc->kern[4]++;
	if (page_ref_count(page) > 1)
		sc->kern[5]++;
}

enum full_mem_kind full_mem_classify(struct full_mem_scan *sc, unsigned long pfn)
{
	struct fm_folio_state st;
	struct folio *folio;
	struct page *page;

	if (sc->buddy_left && sc->next_pfn == pfn) {
		sc->buddy_left--;
		return FM_FREE;
	}
	sc->buddy_left = 0;
	if (!pfn_valid(pfn)) {
		sc->other[FM_OTHER_INVALID]++;
		return FM_OTHER;
	}
	page = pfn_to_page(pfn);
	if (PageBuddy(page)) {
		int order = buddy_head_order(page);

		if (order >= 0)
			sc->buddy_left = (1UL << order) - 1;
		return FM_FREE;
	}
	if (PageReserved(page)) {
		if (full_mem_reserved_ours(sc, pfn))
			return FM_KERNEL;
		sc->other[FM_OTHER_RESERVED]++;
		return FM_OTHER;
	}
	folio = page_folio(page);
	if (folio_test_slab(folio))
		return FM_SLAB;
	if (PageTable(page))
		return FM_TABLE;
	/*
	 * vmalloc holds a page with its one reference and maps it only in the
	 * kernel: another reference (a pin) or a user mapping (vmalloc_user,
	 * vm_insert_page) means someone else may still use it.
	 */
	if (sc->vm_bits && pfn < sc->vm_npfn && test_bit(pfn, sc->vm_bits) &&
	    !folio_test_lru(folio) && page_ref_count(page) == 1 && !page_mapped(page))
		return FM_VMALLOC;
	full_mem_folio_state(folio, &st);
	if (fm_file_quiet(&st))
		return FM_FILE;
	if (fm_anon_quiet(&st))
		return FM_ANON;
	if (fm_shmem_quiet(&st))
		return FM_SHMEM;
	if (!folio_test_lru(folio)) {
		sc->other[FM_OTHER_KERNEL]++;
		full_mem_kern_shape(sc, page);
	} else if (folio_test_swapbacked(folio) && !folio_test_anon(folio))
		sc->other[FM_OTHER_SHMEM]++;
	else
		sc->other[FM_OTHER_LRU]++;
	return FM_OTHER;
}

/* An isolated pageblock is in the middle of a contiguous allocation. */
static bool full_mem_block_fenced(unsigned long blk)
{
	for (unsigned long pfn = blk; pfn < blk + FULL_MEM_BLOCK_PAGES; pfn += pageblock_nr_pages) {
		if (!pfn_valid(pfn))
			return true;
		if (is_migrate_isolate(get_pageblock_migratetype(pfn_to_page(pfn))))
			return true;
	}
	return false;
}

static bool full_mem_block_cma(unsigned long blk)
{
	return is_migrate_cma(get_pageblock_migratetype(pfn_to_page(blk)));
}

int full_mem_walk(unsigned long start_pfn, unsigned long nr, void *arg)
{
	struct full_mem_scan *sc = arg;
	unsigned long end_pfn = start_pfn + nr;

	sc->ram += (u64)nr << PAGE_SHIFT;
	bitmap_add_range(start_pfn, end_pfn);
	for (unsigned long blk = ALIGN(start_pfn, FULL_MEM_BLOCK_PAGES);
	     blk + FULL_MEM_BLOCK_PAGES <= end_pfn; blk += FULL_MEM_BLOCK_PAGES) {
		u64 count[FM_KINDS] = {};
		bool ok;

		if (full_mem_block_fenced(blk)) {
			sc->buddy_left = 0;
			sc->pages[FM_FENCED] += FULL_MEM_BLOCK_PAGES;
			continue;
		}
		/* every page, so a free block's tail is followed across blocks */
		for (unsigned long pfn = blk; pfn < blk + FULL_MEM_BLOCK_PAGES; pfn++) {
			enum full_mem_kind kind = full_mem_classify(sc, pfn);

			if (kind != FM_OTHER && sc->smmu_bits && pfn < sc->vm_npfn &&
			    test_bit(pfn, sc->smmu_bits)) {
				sc->smmu_kept++;
				kind = FM_OTHER;
			}
			count[kind]++;
			if (kind != FM_OTHER) {
				sc->fine_pages++;
				full_mem_fine_add(sc, pfn);
			}
			sc->next_pfn = pfn + 1;
		}
		ok = !count[FM_OTHER];
		if (full_mem_block_cma(blk))
			sc->cma_pages += FULL_MEM_BLOCK_PAGES - count[FM_OTHER];
		for (int k = 0; k < FM_KINDS; k++)
			sc->pages[k] += ok || k == FM_OTHER ? count[k] : 0;
		if (ok)
			sc->usable += SZ_64K;
	}
	return 0;
}

/* What a scan found, by kind, and what the pages it left out are. */
void full_mem_print_kinds(const struct full_mem_scan *sc)
{
	pr_debug("kexec-into-auxos: full memory by kind (MiB): "
		 "free %llu file %llu anon %llu shmem %llu slab %llu pgtable %llu "
		 "kernel-reserved %llu vmalloc %llu; left out: isolated %llu, other %llu\n",
		 (sc->pages[FM_FREE] << PAGE_SHIFT) >> 20, (sc->pages[FM_FILE] << PAGE_SHIFT) >> 20,
		 (sc->pages[FM_ANON] << PAGE_SHIFT) >> 20, (sc->pages[FM_SHMEM] << PAGE_SHIFT) >> 20,
		 (sc->pages[FM_SLAB] << PAGE_SHIFT) >> 20, (sc->pages[FM_TABLE] << PAGE_SHIFT) >> 20,
		 (sc->pages[FM_KERNEL] << PAGE_SHIFT) >> 20, (sc->pages[FM_VMALLOC] << PAGE_SHIFT) >> 20,
		 (sc->pages[FM_FENCED] << PAGE_SHIFT) >> 20, (sc->pages[FM_OTHER] << PAGE_SHIFT) >> 20);
	pr_debug("kexec-into-auxos: other pages (MiB): no struct page %llu, reserved %llu, "
		 "held shmem %llu, held LRU %llu, kernel %llu; page by page %llu qualify, "
		 "%llu of them in CMA\n",
		 (sc->other[FM_OTHER_INVALID] << PAGE_SHIFT) >> 20,
		 (sc->other[FM_OTHER_RESERVED] << PAGE_SHIFT) >> 20,
		 (sc->other[FM_OTHER_SHMEM] << PAGE_SHIFT) >> 20,
		 (sc->other[FM_OTHER_LRU] << PAGE_SHIFT) >> 20,
		 (sc->other[FM_OTHER_KERNEL] << PAGE_SHIFT) >> 20,
		 (sc->fine_pages << PAGE_SHIFT) >> 20,
		 (sc->cma_pages << PAGE_SHIFT) >> 20);
	pr_debug("kexec-into-auxos: kept out as a device can reach them: %llu MiB\n",
		 (sc->smmu_kept << PAGE_SHIFT) >> 20);
}

/*
 * The apps-smmu contexts Android leaves live. AuxOS keeps them
 * (arm_smmu.handoff) so the DSPs and the modem go on DMAing through
 * Android's tables, and so do buffers a driver freed before the IOVA flush
 * that would unmap them: a page they reach can be free, slab or on an LRU
 * and still be written under the next system. Every page a translating
 * context maps, and every table page, stays out. kgsl-smmu sits behind the
 * GPU's power domain and is left to AuxOS's own GPU handoff.
 */
#define FULL_MEM_SMMU_MAX 4
static struct { void __iomem *base; resource_size_t size; } fm_smmus[FULL_MEM_SMMU_MAX];
static unsigned int fm_nsmmu;

int full_mem_smmu_map(void)
{
	static const char *const compatible[] = { "qcom,qsmmu-v500", "qcom,smmu-v2", "arm,mmu-500" };
	struct device_node *np;
	struct resource res;

	full_mem_smmu_unmap();
	for (unsigned int c = 0; c < ARRAY_SIZE(compatible); c++) {
		for_each_compatible_node(np, NULL, compatible[c]) {
			if (!of_device_is_available(np) || of_address_to_resource(np, 0, &res) ||
			    strstr(np->name, "kgsl"))
				continue;
			if (fm_nsmmu == FULL_MEM_SMMU_MAX) {
				of_node_put(np);
				return -E2BIG;
			}
			fm_smmus[fm_nsmmu].base = ioremap(res.start, resource_size(&res));
			if (!fm_smmus[fm_nsmmu].base) {
				of_node_put(np);
				full_mem_smmu_unmap();
				return -ENOMEM;
			}
			fm_smmus[fm_nsmmu++].size = resource_size(&res);
		}
		if (fm_nsmmu)
			break;		/* one compatible describes them all */
	}
	return 0;
}

void full_mem_smmu_unmap(void)
{
	while (fm_nsmmu) {
		fm_nsmmu--;
		iounmap(fm_smmus[fm_nsmmu].base);
		fm_smmus[fm_nsmmu].base = NULL;
	}
}

static void fm_smmu_set(unsigned long pfn, unsigned long n)
{
	if (pfn >= full_mem_vm_npfn)
		return;
	n = min(n, full_mem_vm_npfn - pfn);
	bitmap_set(full_mem_smmu_bits, pfn, n);
}

#define FM_LPAE_OA GENMASK_ULL(47, 12)

/* One LPAE table (4K granule) at @level with @entries entries: the table page and every output. */
static void fm_smmu_walk(struct full_mem_smmu_stats *st, u64 table, int level, unsigned int entries)
{
	unsigned long pfn = PHYS_PFN(table);
	const u64 *t;

	fm_smmu_set(pfn, 1);
	st->tables++;
	if (!pfn_valid(pfn) || !pfn_is_map_memory(pfn)) {
		st->unreadable++;	/* outside the linear map: what it maps stays unknown */
		return;
	}
	t = (const u64 *)phys_to_virt(table & PAGE_MASK) + (table & ~PAGE_MASK) / 8;
	for (unsigned int i = 0; i < entries; i++) {
		u64 d = READ_ONCE(t[i]);
		unsigned int shift = 39 - 9 * level;

		if (!(d & 1))
			continue;
		if (level < 3 && (d & 2)) {
			fm_smmu_walk(st, d & FM_LPAE_OA, level + 1, 512);
			continue;
		}
		if ((level == 3 && !(d & 2)) || level == 0)
			continue;	/* reserved encodings */
		fm_smmu_set(PHYS_PFN(d & FM_LPAE_OA & ~((1ULL << shift) - 1)), 1UL << (shift - PAGE_SHIFT));
	}
}

static void fm_smmu_ttbr(struct full_mem_smmu_stats *st, u64 ttbr, unsigned int va_bits)
{
	int level = va_bits > 39 ? 0 : va_bits > 30 ? 1 : va_bits > 21 ? 2 : 3;
	unsigned int shift = 39 - 9 * level;

	if (!(ttbr & GENMASK_ULL(47, 4)))
		return;
	fm_smmu_walk(st, ttbr & GENMASK_ULL(47, 4), level, 1U << min(9U, va_bits - shift));
}

#define SMMU_GR0_IDR0		0x20
#define SMMU_GR0_IDR1		0x24
#define SMMU_GR0_SMR(n)		(0x800 + 4 * (n))
#define SMMU_GR0_S2CR(n)	(0xc00 + 4 * (n))
#define SMMU_GR1_CBA2R(n)	(0x800 + 4 * (n))
#define SMMU_CB_SCTLR		0x0
#define SMMU_CB_TTBR0		0x20
#define SMMU_CB_TTBR1		0x28
#define SMMU_CB_TCR		0x30

static void fm_smmu_scan_one(struct full_mem_smmu_stats *st, void __iomem *base, resource_size_t size)
{
	u32 idr0 = readl_relaxed(base + SMMU_GR0_IDR0);
	u32 idr1 = readl_relaxed(base + SMMU_GR0_IDR1);
	unsigned long pgsz = idr1 & BIT(31) ? SZ_64K : SZ_4K;
	unsigned int npage = 1U << (((idr1 >> 28) & 7) + 1);
	unsigned int ncb = idr1 & 0xff, nsmr = idr0 & 0xff;

	/* a stream in bypass reaches every page through HLOS stage 2: counted, nothing to mark */
	for (unsigned int n = 0; n < nsmr; n++)
		if ((readl_relaxed(base + SMMU_GR0_SMR(n)) & BIT(31)) &&
		    ((readl_relaxed(base + SMMU_GR0_S2CR(n)) >> 16) & 3) == 1)
			st->bypass++;
	for (unsigned int n = 0; n < ncb; n++) {
		void __iomem *cb = base + (unsigned long)(npage + n) * pgsz;
		u32 tcr;

		if ((unsigned long)(npage + n + 1) * pgsz > size)
			break;
		if (!(readl_relaxed(cb + SMMU_CB_SCTLR) & 1))
			continue;	/* not translating */
		st->cbs++;
		tcr = readl_relaxed(cb + SMMU_CB_TCR);
		if (readl_relaxed(base + pgsz + SMMU_GR1_CBA2R(n)) & 1) {
			/* AArch64 format: TG0 0 and TG1 2 are 4K */
			if (!(tcr & BIT(7))) {
				if (((tcr >> 14) & 3) == 0)
					fm_smmu_ttbr(st, readq_relaxed(cb + SMMU_CB_TTBR0), 64 - (tcr & 0x3f));
				else
					st->unreadable++;
			}
			if (!(tcr & BIT(23))) {
				if (((tcr >> 30) & 3) == 2)
					fm_smmu_ttbr(st, readq_relaxed(cb + SMMU_CB_TTBR1), 64 - ((tcr >> 16) & 0x3f));
				else
					st->unreadable++;
			}
		} else {
			/* AArch32 LPAE: 4K, T0SZ and T1SZ three bits */
			if (!(tcr & BIT(7)))
				fm_smmu_ttbr(st, readq_relaxed(cb + SMMU_CB_TTBR0), 32 - (tcr & 7));
			if (!(tcr & BIT(23)))
				fm_smmu_ttbr(st, readq_relaxed(cb + SMMU_CB_TTBR1), 32 - ((tcr >> 16) & 7));
		}
	}
}

/* Mark what the live contexts reach, right before a scan; nothing allocates. */
void full_mem_smmu_mark(struct full_mem_smmu_stats *st)
{
	*st = (struct full_mem_smmu_stats){};
	if (!full_mem_smmu_bits)
		return;
	bitmap_zero(full_mem_smmu_bits, full_mem_vm_npfn);
	for (unsigned int i = 0; i < fm_nsmmu; i++)
		fm_smmu_scan_one(st, fm_smmus[i].base, fm_smmus[i].size);
	st->reach = bitmap_weight(full_mem_smmu_bits, full_mem_vm_npfn);
}
