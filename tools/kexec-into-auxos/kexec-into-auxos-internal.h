/* SPDX-License-Identifier: GPL-2.0 */
/*
 * kexec-into-auxos: what the module's files share. The module's own state
 * lives in kexec-into-auxos-core.c; each other file holds one part of the
 * work:
 *   stage    the staged pages, the copy list, the plan, segments and arming
 *   place    where destinations and claimed RAM go, and checking them
 *   netlink  the kexec-auxos generic netlink family
 *   jump     shutting Android down and entering the trampoline
 *   scan     the full-memory scan: what each page is, and who may have it
 *   bitmap   the unusable-memory bitmap AuxOS gets in its tree
 *   late     placing the ranges at the jump (KEXEC_INTO_AUXOS_PLAN_LATE)
 *   debug    the survey parameters, which run the same code on a live system
 */
#ifndef KEXEC_INTO_AUXOS_INTERNAL_H
#define KEXEC_INTO_AUXOS_INTERNAL_H

#include <linux/dev_printk.h>
#include <linux/list.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/notifier.h>
#include <linux/types.h>
#include <net/genetlink.h>
#include <net/sock.h>
#include "kexec-into-auxos.h"
#include "kexec-into-auxos-classify.h"

/* Not exported by GKI; ksud resolves them through kallsyms. */
extern void migrate_to_reboot_cpu(void);
extern void device_shutdown(void);
extern void dcache_clean_inval_poc(unsigned long start, unsigned long end);
extern bool memblock_is_region_memory(phys_addr_t base, phys_addr_t size);
extern void emergency_restart(void);
extern void drain_local_pages(struct zone *zone);

/* The trampoline, position independent, from kexec-into-auxos-tramp.S. */
extern const char kexec_into_auxos_tramp[], kexec_into_auxos_tramp_end[];

/* One copy: a 4K page from src to dst. dst 0 ends the list, dst 1 chains to src. */
struct kexec_into_auxos_entry {
	u64 dst;
	u64 src;
};
#define ENTRIES_PER_PAGE (PAGE_SIZE / sizeof(struct kexec_into_auxos_entry))
#define ENTRY_END 0
#define ENTRY_NEXT 1

struct kexec_into_auxos_range {
	u64 start, end;		/* destination, [start, end) */
	bool filled;
};

extern struct mutex kexec_into_auxos_lock;
extern struct kexec_into_auxos_range ranges[KEXEC_INTO_AUXOS_MAX_SEGMENTS];
extern unsigned int range_count;
extern struct list_head owned_pages;	/* every page this module holds */
extern struct page *list_head_page, *list_cur_page;
extern unsigned int list_cur_index;
extern struct page *tramp_page, *pgd_page, *empty_pgd_page, *zero_page_src;
extern u64 entry_addr, dtb_addr;
extern bool armed;
/*
 * KEXEC_INTO_AUXOS_PLAN_LATE: each range's stand-in start until the jump
 * places it, and the stand-in addresses of the staged tree's initramfs
 * property values (0: no initramfs). Stand-ins lie above every physical
 * address, one range per stride.
 */
#define LATE_BASE (1ULL << 56)
#define LATE_STRIDE (1ULL << 44)
extern bool late;
extern u64 late_start[KEXEC_INTO_AUXOS_MAX_SEGMENTS];
extern u64 late_initrd_start, late_initrd_end;
/*
 * The socket a plan was declared through, held so the pointer cannot name
 * another socket while it owns the plan, and its netlink port, which the
 * release notifier gives; NULL and 0: none.
 */
extern struct sock *plan_owner;
extern u32 plan_owner_portid;

/*
 * KEXEC_INTO_AUXOS_PLAN_FULL_MEM: where the tree's /memory reg lands, and
 * its runs.
 */
struct kexec_into_auxos_run {
	u64 start, end;
};
extern bool full_mem;
/* the new tree's reservations, from the plan: what AuxOS keeps reserved */
extern struct kexec_into_auxos_run full_mem_avoid[KEXEC_INTO_AUXOS_MAX_AVOID];
extern unsigned int full_mem_avoid_n;
/*
 * What the running kernel keeps under /reserved-memory, static or dynamic:
 * a carve-out the new tree leaves out (a dump region, say) is still not
 * the kernel's own. Taken when the plan is set, since the jump cannot walk
 * the tree; past the table no reserved page is handed over at all.
 */
#define FULL_MEM_MAX_LIVE 256
extern struct kexec_into_auxos_run full_mem_live[FULL_MEM_MAX_LIVE];
extern unsigned int full_mem_live_n;
extern bool full_mem_live_full;
/* one bit per pfn below max_pfn: a page behind a vmalloc area (full_mem_vm_mark()) */
extern unsigned long *full_mem_vm_bits;
extern unsigned long full_mem_vm_npfn;
/* the same, for the pages behind the struct page array (full_mem_own_mark()) */
extern unsigned long *full_mem_own_bits;
/*
 * The same again, for the pages a live apps-smmu context can reach and the
 * tables that map them (full_mem_smmu_mark()): never handed over.
 */
extern unsigned long *full_mem_smmu_bits;
extern int full_mem_smmu_map(void);
extern void full_mem_smmu_unmap(void);
struct full_mem_smmu_stats;
extern void full_mem_smmu_mark(struct full_mem_smmu_stats *st);
/*
 * The hotplug bitmap: a bit for every usable page, by System RAM range; the
 * pages the /memory reg keeps are cleared before it is written over its
 * staged data (kexec-into-auxos.h).
 */
extern u8 *full_mem_bitmap;
extern u64 full_mem_bitmap_reg;	/* destination address of its data */
extern u32 full_mem_bitmap_len;

/* Destination pages that were not reserved, taken from the allocator. */
struct kexec_into_auxos_claim {
	unsigned long pfn, nr;
};
/* the running kernel's Image, then its initramfs, if the bootloader gave one */
extern struct kexec_into_auxos_claim boot_blocks[2];

static inline bool overlaps(u64 a0, u64 a1, u64 b0, u64 b1)
{
	return a0 < b1 && b0 < a1;
}

/* kexec-into-auxos-stage.c */
extern void free_all(void);
extern int set_plan(struct kexec_into_auxos_plan *plan);
extern int add_segment(const struct kexec_into_auxos_segment *seg, struct file *src);
extern int do_arm(const struct kexec_into_auxos_arm *req);
extern void *staged_page(u64 dst);
extern bool staged_write(u64 dst, const void *buf, size_t len);
extern bool staged_read(u64 dst, void *buf, size_t len);

/* kexec-into-auxos-place.c */
extern bool in_reserved_memory(u64 start, u64 end);
extern void full_mem_collect_live(void);
extern int buddy_head_order(struct page *page);
extern int place_auto(const struct kexec_into_auxos_plan *plan, u64 len, u64 *dest);
extern int claim_ram(struct kexec_into_auxos_plan *plan);
extern void release_claims(void);
extern void find_boot_blocks(void);
extern int check_destinations(void);
extern int claim_destinations(void);
extern int lookup_reserved(struct kexec_into_auxos_reserved *req);

/* kexec-into-auxos-netlink.c */
extern struct genl_family kexec_into_auxos_genl;
extern struct notifier_block kexec_into_auxos_netlink_nb;

/* kexec-into-auxos-jump.c */
extern char *skip_shutdown;
extern struct notifier_block kexec_into_auxos_nb;

/* kexec-into-auxos-scan.c */
#define FULL_MEM_BLOCK_PAGES (SZ_64K >> PAGE_SHIFT)

enum full_mem_kind {
	FM_FREE, FM_FILE, FM_ANON, FM_SLAB, FM_TABLE, FM_KERNEL, FM_VMALLOC, FM_SHMEM, FM_FENCED, FM_OTHER,
	FM_KINDS
};

struct full_mem_smmu_stats {
	unsigned int cbs, tables, unreadable, bypass;
	unsigned long reach;		/* pages marked */
};

struct full_mem_scan {
	unsigned long buddy_left;	/* tail pages of the free block just seen */
	unsigned long next_pfn;
	u64 ram, usable;
	const unsigned long *vm_bits;	/* full_mem_vm_mark()'s, or NULL */
	unsigned long vm_npfn;
	const unsigned long *own_bits;	/* full_mem_own_mark()'s, or NULL */
	const unsigned long *smmu_bits;	/* full_mem_smmu_mark()'s, or NULL */
	u64 smmu_kept;		/* pages that would qualify but a device can reach */
	u64 pages[FM_KINDS];
	u64 cma_pages;		/* pages that qualify inside CMA pageblocks */
	u64 fine_pages;		/* pages that qualify, page by page */
	/* what the pages left out are: no struct page, reserved, shmem, other LRU, kernel */
	u64 other[5];
	/* the kernel ones by shape: compound, user-mapped, with a mapping, movable, one ref, more refs */
	u64 kern[6];
};

enum { FM_OTHER_INVALID, FM_OTHER_RESERVED, FM_OTHER_SHMEM, FM_OTHER_LRU, FM_OTHER_KERNEL };

extern struct list_head vmap_area_list;
extern spinlock_t vmap_area_lock;
/* static in fs/dcache.c and fs/inode.c; their kallsyms names are unique */
extern struct hlist_bl_head *dentry_hashtable;
extern unsigned int d_hash_shift;
extern struct hlist_head *inode_hashtable;
extern unsigned int i_hash_shift;
/*
 * printk's buffers, static in kernel/printk/printk.c. The ring header is
 * private (printk_ringbuffer.h); its descriptor ring starts with these
 * fields, a descriptor is a state word and two positions, and an info
 * record is seq, timestamp, length, facility, flags, caller and device info.
 */
struct kia_prb_desc_ring {
	unsigned int count_bits;
	void *descs;
	void *infos;
};
#define KIA_PRB_AVGBITS 5
#define KIA_PRB_DESC_SIZE (3 * sizeof(long))
#define KIA_PRB_INFO_SIZE (2 * sizeof(u64) + sizeof(u16) + 2 * sizeof(u8) + sizeof(u32) + sizeof(struct dev_printk_info))
extern char *log_buf;
extern u32 log_buf_len;
extern void *prb;
extern struct kia_prb_desc_ring printk_rb_dynamic;

extern unsigned long *full_mem_vm_alloc(unsigned long *npfn);
extern bool full_mem_vm_listed(const char *sym);
extern bool full_mem_vm_core(unsigned long caller);
extern void full_mem_own_mark(unsigned long *bits);
extern bool full_mem_kva_phys(unsigned long va, phys_addr_t *pa, unsigned long *len);
extern void full_mem_vm_mark(unsigned long *bits, unsigned long npfn);
extern void full_mem_folio_state(struct folio *folio, struct fm_folio_state *st);
extern enum full_mem_kind full_mem_classify(struct full_mem_scan *sc, unsigned long pfn);
extern int full_mem_walk(unsigned long start_pfn, unsigned long nr, void *arg);
extern void full_mem_print_kinds(const struct full_mem_scan *sc);

/* kexec-into-auxos-jump.c: the LPI tables AuxOS keeps using, found before the scan */
#define LPI_TABLES_MAX 64
extern struct kexec_into_auxos_run lpi_tables[LPI_TABLES_MAX];
extern unsigned int lpi_table_count;

/* kexec-into-auxos-bitmap.c */
extern void bitmap_add_range(unsigned long start_pfn, unsigned long end_pfn);
extern void full_mem_fine_add(struct full_mem_scan *sc, unsigned long pfn);
extern int full_mem_rewrite(void);
extern void bitmap_find_boot_tree(void);
extern void bitmap_find_crash_log(void);

/* kexec-into-auxos-shared.c */
extern bool shared_wanted;	/* the tree has room for the list ... */
extern s64 shared_offset;	/* ... this far from the bitmap's data */
extern void shared_find(void);
extern bool shared_write(void);
/* list a whole region as well, until the next shared_find() */
extern bool shared_region_add(u64 base, u64 size);
extern bool shared_region_get(unsigned int i, struct kexec_into_auxos_run *region);
extern void list_seal(void *list, size_t size);

/* kexec-into-auxos-remotes.c: the remote processors, as the shared memory */
extern bool remotes_wanted;
extern s64 remotes_offset;
extern void remotes_find(void);
extern void remotes_recheck(void);
extern void remotes_release(void);
extern bool remotes_write(void);

/* kexec-into-auxos-holders.c */
struct device_node;
struct remote_heaps {
	char name[16][32];
	unsigned int count;
	bool full;
};
extern const char *remote_driver(struct device_node *np, unsigned long *state, void **held);
extern void remote_put(void *held);
extern unsigned int remote_total(void);
extern bool remote_state(unsigned long at, u32 *state);
extern bool remote_heaps_held(struct remote_heaps *heaps);

/* kexec-into-auxos-late.c */
extern char late_why[96];
extern bool late_page_fit(unsigned long pfn, unsigned long *skip);
extern bool late_find(u64 len, const struct kexec_into_auxos_run *busy, unsigned int n, u64 *out);
extern int late_place(void);

/* kexec-into-auxos-debug.c */
/* A survey only counts: the runs arrays belong to the jump. */
extern bool survey_running;

#endif
