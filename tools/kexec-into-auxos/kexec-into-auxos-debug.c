// SPDX-License-Identifier: GPL-2.0
/*
 * kexec-into-auxos: debug parameters. Each runs the jump's own code on the
 * live system and keeps its result for reading back, since GKI drops
 * pr_debug: survey (the full-memory scan), vm_selftest (the vmalloc rule)
 * and late_survey (the late placement's search).
 */
#include <linux/memblock.h>
#include <linux/page-isolation.h>
#include <linux/slab.h>
#include <linux/vmalloc.h>
#include "kexec-into-auxos-internal.h"

bool survey_running;

/* the last survey, read back from the parameter: GKI drops pr_debug */
static char survey_result[512] = "not run";

static void survey_record(const struct full_mem_scan *sc)
{
	int r;

	r = scnprintf(survey_result, sizeof(survey_result),
		  "MiB RAM %llu; usable 64K %llu, 4K %llu, CMA %llu; free %llu, file %llu, anon %llu, shmem %llu, slab %llu",
		  sc->ram >> 20, sc->usable >> 20,
		  (sc->fine_pages << PAGE_SHIFT) >> 20, (sc->cma_pages << PAGE_SHIFT) >> 20,
		  (sc->pages[FM_FREE] << PAGE_SHIFT) >> 20, (sc->pages[FM_FILE] << PAGE_SHIFT) >> 20,
		  (sc->pages[FM_ANON] << PAGE_SHIFT) >> 20,
		  (sc->pages[FM_SHMEM] << PAGE_SHIFT) >> 20,
		  (sc->pages[FM_SLAB] << PAGE_SHIFT) >> 20);
	scnprintf(survey_result + r, sizeof(survey_result) - r,
		  "; page tables %llu, reserved %llu, vmalloc %llu, isolated %llu; "
		  "other no-page %llu reserved %llu shmem %llu LRU %llu kernel %llu; "
		  "compound %llu mapped %llu mapping %llu movable %llu ref1 %llu refN %llu",
		  (sc->pages[FM_TABLE] << PAGE_SHIFT) >> 20,
		  (sc->pages[FM_KERNEL] << PAGE_SHIFT) >> 20,
		  (sc->pages[FM_VMALLOC] << PAGE_SHIFT) >> 20,
		  (sc->pages[FM_FENCED] << PAGE_SHIFT) >> 20,
		  (sc->other[FM_OTHER_INVALID] << PAGE_SHIFT) >> 20,
		  (sc->other[FM_OTHER_RESERVED] << PAGE_SHIFT) >> 20,
		  (sc->other[FM_OTHER_SHMEM] << PAGE_SHIFT) >> 20,
		  (sc->other[FM_OTHER_LRU] << PAGE_SHIFT) >> 20,
		  (sc->other[FM_OTHER_KERNEL] << PAGE_SHIFT) >> 20,
		  (sc->kern[0] << PAGE_SHIFT) >> 20, (sc->kern[1] << PAGE_SHIFT) >> 20,
		  (sc->kern[2] << PAGE_SHIFT) >> 20, (sc->kern[3] << PAGE_SHIFT) >> 20,
		  (sc->kern[4] << PAGE_SHIFT) >> 20, (sc->kern[5] << PAGE_SHIFT) >> 20);
}

/*
 * debug: writing 1 runs the jump's scan on the live system and prints what
 * it finds, so the memory AuxOS would miss can be looked at without a jump.
 * Pages change state meanwhile, so the counts are an estimate.
 */
static int survey_set(const char *val, const struct kernel_param *kp)
{
	struct full_mem_scan *sc;
	unsigned long *bits;

	if (!sysfs_streq(val, "1"))
		return -EINVAL;
	sc = kzalloc(sizeof(*sc), GFP_KERNEL);
	if (!sc)
		return -ENOMEM;
	sc->vm_bits = bits = full_mem_vm_alloc(&sc->vm_npfn);
	if (bits) {
		spin_lock(&vmap_area_lock);
		full_mem_vm_mark(bits, sc->vm_npfn);
		spin_unlock(&vmap_area_lock);
	}
	mutex_lock(&kexec_into_auxos_lock);
	/* an armed plan's runs are the jump's; the survey only counts */
	survey_running = true;
	walk_system_ram_range(0, PHYS_PFN(1ULL << 40), sc, full_mem_walk);
	survey_running = false;
	mutex_unlock(&kexec_into_auxos_lock);
	kvfree(bits);
	pr_debug("kexec-into-auxos: survey: RAM %llu MiB, %llu MiB in 64 KiB blocks\n",
		 sc->ram >> 20, sc->usable >> 20);
	full_mem_print_kinds(sc);
	survey_record(sc);
	kfree(sc);
	return 0;
}

static int survey_get(char *buffer, const struct kernel_param *kp)
{
	return scnprintf(buffer, PAGE_SIZE, "%s\n", survey_result);
}

/*
 * Check the vmalloc rule on the running kernel: this module's own buffer
 * (a module caller) must stay out, and core-kernel VM_ALLOC pages held only
 * by vmalloc must qualify. Prints one result line at debug level.
 */
/* the last result, read back from the parameter: GKI drops pr_debug */
static char vm_selftest_result[240] = "not run";

static int vm_selftest_get(char *buffer, const struct kernel_param *kp)
{
	return scnprintf(buffer, PAGE_SIZE, "%s\n", vm_selftest_result);
}

static int vm_selftest_set(const char *val, const struct kernel_param *kp)
{
	static const struct { const char *sym; bool listed; } names[] = {
		{ "disksize_store [zram]", true }, { "disksize_store.cfi [zram]", true },
		{ "load_module", true }, { "f2fs_build_segment_manager.lto_priv.0", true },
		{ "sde_evtlog_init [msm_drm]", true }, { "sde_evtlog_init", false },
		{ "sde_evtlog_init [vendor]", false },
		{ "vcalloc", false }, { "__vmalloc_array", false },
		{ "my_disksize_store", false }, { "disksize_storex [zram]", false },
		/* the right name from the wrong module */
		{ "disksize_store [vendor]", false }, { "disksize_store", false },
		{ "load_module [vendor]", false }, { "f2fs_build_segment_manager [vendor]", false },
		{ "disksize_store [zram", false }, { "disksize_store [zramx]", false },
	};
	unsigned long npfn, own_marked = 0, listed_pages = 0, handed = 0, other_marked = 0;
	unsigned int name_errors = 0;
	unsigned long *bits;
	struct full_mem_scan *sc;
	struct vmap_area *va;
	void *own, *own_array;

	if (!sysfs_streq(val, "1"))
		return -EINVAL;
	bits = full_mem_vm_alloc(&npfn);
	sc = kzalloc(sizeof(*sc), GFP_KERNEL);
	/* a module's area, directly and through the vcalloc() wrapper */
	own = vmalloc(4 * PAGE_SIZE);
	own_array = vcalloc(4, PAGE_SIZE);
	if (!bits || !sc || !own || !own_array) {
		vfree(own_array);
		vfree(own);
		kfree(sc);
		kvfree(bits);
		return -ENOMEM;
	}
	sc->vm_bits = bits;
	sc->vm_npfn = npfn;
	spin_lock(&vmap_area_lock);
	full_mem_vm_mark(bits, npfn);
	list_for_each_entry(va, &vmap_area_list, list) {
		struct vm_struct *vm = va->vm;
		bool listed;

		if (!vm || !(vm->flags & VM_ALLOC) || (vm->flags & VM_UNINITIALIZED) || !vm->pages)
			continue;
		listed = full_mem_vm_core((unsigned long)vm->caller);
		for (unsigned int i = 0; i < vm->nr_pages; i++) {
			unsigned long pfn = vm->pages[i] ? page_to_pfn(vm->pages[i]) : npfn;

			if (pfn >= npfn)
				continue;
			/* no page of an unlisted area may be marked */
			if (!listed) {
				if (test_bit(pfn, bits))
					other_marked++;
				continue;
			}
			listed_pages++;
			sc->buddy_left = 0;
			if (full_mem_classify(sc, pfn) == FM_VMALLOC)
				handed++;
		}
	}
	spin_unlock(&vmap_area_lock);
	for (unsigned int i = 0; i < 4; i++) {
		unsigned long pfn = vmalloc_to_pfn(own + i * PAGE_SIZE);
		unsigned long array_pfn = vmalloc_to_pfn(own_array + i * PAGE_SIZE);

		if (pfn < npfn && test_bit(pfn, bits))
			own_marked++;
		if (array_pfn < npfn && test_bit(array_pfn, bits))
			own_marked++;
	}
	/* the name matcher: module and compiler suffixes, but no prefix or longer name */
	for (unsigned int i = 0; i < ARRAY_SIZE(names); i++)
		if (full_mem_vm_listed(names[i].sym) != names[i].listed)
			name_errors++;
	snprintf(vm_selftest_result, sizeof(vm_selftest_result),
		 "%s: own pages marked %lu of 8, unlisted pages marked %lu, name errors %u (want 0, 0, 0); listed pages %lu, handed %lu (want >0)",
		 !own_marked && !other_marked && !name_errors && handed ? "PASS" : "FAIL",
		 own_marked, other_marked, name_errors, listed_pages, handed);
	pr_debug("kexec-into-auxos: vm selftest %s\n", vm_selftest_result);
	vfree(own_array);
	vfree(own);
	kfree(sc);
	kvfree(bits);
	return 0;
}

static const struct kernel_param_ops vm_selftest_ops = {
	.set = vm_selftest_set,
	.get = vm_selftest_get,
};
module_param_cb(vm_selftest, &vm_selftest_ops, NULL, 0600);
MODULE_PARM_DESC(vm_selftest, "debug: write 1 to check which vmalloc pages the scan would hand over, read the result");

/*
 * debug: smmu_survey. Writing 1 walks the live apps-smmu contexts as the
 * jump does and runs the full-memory scan with what they reach kept out:
 * how much they reach, and how much of it the scan would have handed over.
 */
static char smmu_survey_result[256] = "not run";

static int smmu_survey_get(char *buffer, const struct kernel_param *kp)
{
	return scnprintf(buffer, PAGE_SIZE, "%s\n", smmu_survey_result);
}

static int smmu_survey_set(const char *val, const struct kernel_param *kp)
{
	struct full_mem_smmu_stats st;
	struct full_mem_scan *sc;
	int r;

	if (!sysfs_streq(val, "1"))
		return -EINVAL;
	sc = kzalloc(sizeof(*sc), GFP_KERNEL);
	if (!sc)
		return -ENOMEM;
	mutex_lock(&kexec_into_auxos_lock);
	r = full_mem_smmu_bits ? -EBUSY : 0;	/* a plan holds them */
	if (!r && !(full_mem_smmu_bits = full_mem_vm_alloc(&full_mem_vm_npfn)))
		r = -ENOMEM;
	if (!r)
		r = full_mem_smmu_map();
	if (!r) {
		full_mem_smmu_mark(&st);
		sc->smmu_bits = full_mem_smmu_bits;
		sc->vm_npfn = full_mem_vm_npfn;
		survey_running = true;
		walk_system_ram_range(0, PHYS_PFN(1ULL << 40), sc, full_mem_walk);
		survey_running = false;
		scnprintf(smmu_survey_result, sizeof(smmu_survey_result),
			  "contexts %u, tables %u (unreadable %u), bypass streams %u; reach %lu MiB, "
			  "of it otherwise handed over %llu MiB; usable 64K %llu MiB",
			  st.cbs, st.tables, st.unreadable, st.bypass, st.reach >> (20 - PAGE_SHIFT),
			  (sc->smmu_kept << PAGE_SHIFT) >> 20, sc->usable >> 20);
	}
	if (r != -EBUSY) {
		full_mem_smmu_unmap();
		kvfree(full_mem_smmu_bits);
		full_mem_smmu_bits = NULL;
	}
	mutex_unlock(&kexec_into_auxos_lock);
	kfree(sc);
	return r;
}

static const struct kernel_param_ops smmu_survey_ops = {
	.set = smmu_survey_set,
	.get = smmu_survey_get,
};
module_param_cb(smmu_survey, &smmu_survey_ops, NULL, 0600);
MODULE_PARM_DESC(smmu_survey, "debug: write 1 to see what live apps-smmu contexts reach, read the result");

static const struct kernel_param_ops survey_ops = {
	.set = survey_set,
	.get = survey_get,
};
module_param_cb(survey, &survey_ops, NULL, 0600);
MODULE_PARM_DESC(survey, "debug: write 1 to print what the full-memory scan finds now");

/*
 * debug: writing lengths, comma separated and largest first, runs
 * late_place()'s search for them on the live system; reading gives where the
 * last one fits, or which does not, and the longest run of pages the jump
 * could take. Pages change state meanwhile, so this is an estimate.
 */
static char late_survey_result[400] = "not run";

enum late_block {
	LB_INVALID, LB_CMA, LB_RESERVED, LB_LRU, LB_MOVABLE, LB_VMALLOC, LB_KERNEL, LB_UNREF,
	LB_COMPOUND, LB_KINDS
};

/* Why late_page_fit() refused a page, for the survey. */
static enum late_block late_block_kind(unsigned long pfn, const unsigned long *vm_bits,
				       unsigned long vm_npfn)
{
	struct page *page;
	int mt;

	if (!pfn_valid(pfn))
		return LB_INVALID;
	page = pfn_to_page(pfn);
	mt = get_pageblock_migratetype(page);
	if (is_migrate_cma(mt) || is_migrate_isolate(mt))
		return LB_CMA;
	if (PageReserved(page))
		return LB_RESERVED;
	if (PageCompound(page) && !folio_test_lru(page_folio(page)))
		return LB_COMPOUND;
	if (PageLRU(page))
		return LB_LRU;
	if (__PageMovable(page))
		return LB_MOVABLE;
	if (vm_bits && pfn < vm_npfn && test_bit(pfn, vm_bits))
		return LB_VMALLOC;
	if (!page_ref_count(page))
		return LB_UNREF;
	return LB_KERNEL;
}

static int late_survey_get(char *buffer, const struct kernel_param *kp)
{
	return scnprintf(buffer, PAGE_SIZE, "%s\n", late_survey_result);
}

static int late_survey_set(const char *val, const struct kernel_param *kp)
{
	struct kexec_into_auxos_run busy[KEXEC_INTO_AUXOS_MAX_SEGMENTS];
	unsigned long spfn, epfn, best = 0, best_pfn = 0;
	unsigned long kinds[LB_KINDS] = { 0 }, blocks = 0, clean = 0;
	unsigned long *vm_bits, vm_npfn = 0;
	char *list, *cur, *tok;
	unsigned int n = 0;
	u64 len = 0, at = 0;
	bool found = true;
	int r = 0, i;

	list = kstrdup(val, GFP_KERNEL);
	if (!list)
		return -ENOMEM;
	cur = strim(list);
	vm_bits = full_mem_vm_alloc(&vm_npfn);
	if (vm_bits) {
		spin_lock(&vmap_area_lock);
		full_mem_vm_mark(vm_bits, vm_npfn);
		spin_unlock(&vmap_area_lock);
	}
	mutex_lock(&kexec_into_auxos_lock);
	while (found && (tok = strsep(&cur, ","))) {
		r = kstrtou64(tok, 0, &len);
		if (!r && (!len || PAGE_ALIGN(len) < len || n == ARRAY_SIZE(busy)))
			r = -EINVAL;
		if (r)
			break;
		len = PAGE_ALIGN(len);
		found = late_find(len, busy, n, &at);
		if (found)
			busy[n++] = (struct kexec_into_auxos_run){ at, at + len };
	}
	kfree(list);
	if (r) {
		mutex_unlock(&kexec_into_auxos_lock);
		kvfree(vm_bits);
		return r;
	}
	for_each_mem_pfn_range(i, MAX_NUMNODES, &spfn, &epfn, NULL) {
		unsigned long run = 0, pfn = spfn, skip, blk = -1UL;
		bool blk_clean = false;

		while (pfn < epfn) {
			if ((pfn >> (21 - PAGE_SHIFT)) != blk) {
				if (blk != -1UL && blk_clean)
					clean++;
				blk = pfn >> (21 - PAGE_SHIFT);
				blk_clean = true;
				blocks++;
			}
			if (late_page_fit(pfn, &skip)) {
				/* stop at the 2 MB block's end so each block is counted */
				skip = min3(skip, epfn - pfn, ((blk + 1) << (21 - PAGE_SHIFT)) - pfn);
				run += skip;
				if (run > best) {
					best = run;
					best_pfn = pfn + skip - run;
				}
			} else {
				kinds[late_block_kind(pfn, vm_bits, vm_npfn)]++;
				blk_clean = false;
				run = 0;
			}
			pfn += skip;
		}
		if (blk != -1UL && blk_clean)
			clean++;
		cond_resched();
	}
	mutex_unlock(&kexec_into_auxos_lock);
	kvfree(vm_bits);
	if (found)
		r = scnprintf(late_survey_result, sizeof(late_survey_result),
			      "fits: %u, last %#llx bytes at %#llx", n, len, at);
	else
		r = scnprintf(late_survey_result, sizeof(late_survey_result),
			      "no window of %#llx bytes after %u", len, n);
	scnprintf(late_survey_result + r, sizeof(late_survey_result) - r,
		  "; longest run %lu MiB at %#llx; 2 MB blocks %lu, clean %lu; refused pages:"
		  " invalid %lu cma %lu reserved %lu lru %lu movable %lu vmalloc %lu kernel %lu unref %lu"
		  " compound %lu",
		  best >> (20 - PAGE_SHIFT), (u64)PFN_PHYS(best_pfn), blocks, clean,
		  kinds[LB_INVALID], kinds[LB_CMA], kinds[LB_RESERVED], kinds[LB_LRU],
		  kinds[LB_MOVABLE], kinds[LB_VMALLOC], kinds[LB_KERNEL], kinds[LB_UNREF],
		  kinds[LB_COMPOUND]);
	return 0;
}

static const struct kernel_param_ops late_survey_ops = {
	.set = late_survey_set,
	.get = late_survey_get,
};
module_param_cb(late_survey, &late_survey_ops, NULL, 0600);
MODULE_PARM_DESC(late_survey, "debug: write a length to look for a window the jump could place it in, read the result");
