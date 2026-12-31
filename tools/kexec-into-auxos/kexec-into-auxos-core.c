// SPDX-License-Identifier: GPL-2.0
/*
 * kexec-into-auxos: boot AuxOS from a running Android, RAM only.
 *
 * Built out of tree against the running GKI branch and loaded with KernelSU's
 * `ksud insmod`, which resolves every symbol through kallsyms; the module
 * calls several functions GKI does not export. See
 * docs/design/kexec-into-auxos.md.
 *
 * The loader hands the AuxOS Image, its initramfs and the device tree over
 * the kexec-auxos generic netlink family, then arms it. On
 * `reboot,kexec-into-auxos` the reboot notifier shuts Android down as kexec
 * does, powers the other CPUs off through PSCI and jumps to a trampoline
 * that turns the MMU off, copies the pages to their destinations and enters
 * the Image.
 *
 * This file holds the module's state and registers it; the parts of the
 * work are listed in kexec-into-auxos-internal.h.
 */
#include <linux/netlink.h>
#include <linux/reboot.h>
#include "kexec-into-auxos-internal.h"
#include "kexec-into-auxos-version.h"

DEFINE_MUTEX(kexec_into_auxos_lock);
struct kexec_into_auxos_range ranges[KEXEC_INTO_AUXOS_MAX_SEGMENTS];
unsigned int range_count;
LIST_HEAD(owned_pages);
struct page *list_head_page, *list_cur_page;
unsigned int list_cur_index;
struct page *tramp_page, *pgd_page, *empty_pgd_page, *zero_page_src;
u64 entry_addr, dtb_addr;
bool armed;
bool late;
u64 late_start[KEXEC_INTO_AUXOS_MAX_SEGMENTS];
u64 late_initrd_start, late_initrd_end;
struct sock *plan_owner;
u32 plan_owner_portid;
bool full_mem;
struct kexec_into_auxos_run full_mem_avoid[KEXEC_INTO_AUXOS_MAX_AVOID];
unsigned int full_mem_avoid_n;
struct kexec_into_auxos_run full_mem_live[FULL_MEM_MAX_LIVE];
unsigned int full_mem_live_n;
bool full_mem_live_full;
unsigned long *full_mem_vm_bits;
unsigned long full_mem_vm_npfn;
unsigned long *full_mem_own_bits;
unsigned long *full_mem_smmu_bits;
u8 *full_mem_bitmap;
u64 full_mem_bitmap_reg;
u32 full_mem_bitmap_len;

static int __init kexec_into_auxos_init(void)
{
	int r = netlink_register_notifier(&kexec_into_auxos_netlink_nb);

	if (r)
		return r;
	r = genl_register_family(&kexec_into_auxos_genl);
	if (r) {
		netlink_unregister_notifier(&kexec_into_auxos_netlink_nb);
		return r;
	}
	r = register_reboot_notifier(&kexec_into_auxos_nb);
	if (r) {
		genl_unregister_family(&kexec_into_auxos_genl);
		netlink_unregister_notifier(&kexec_into_auxos_netlink_nb);
		return r;
	}
	pr_info("kexec-into-auxos: ready, trampoline %zu bytes\n",
		(size_t)(kexec_into_auxos_tramp_end - kexec_into_auxos_tramp));
	if (skip_shutdown && *skip_shutdown)
		pr_warn("kexec-into-auxos: debug: the jump skips the shutdown hooks of %s\n",
			skip_shutdown);
	return 0;
}

static void __exit kexec_into_auxos_exit(void)
{
	unregister_reboot_notifier(&kexec_into_auxos_nb);
	genl_unregister_family(&kexec_into_auxos_genl);
	netlink_unregister_notifier(&kexec_into_auxos_netlink_nb);
	mutex_lock(&kexec_into_auxos_lock);
	free_all();
	mutex_unlock(&kexec_into_auxos_lock);
}

module_init(kexec_into_auxos_init);
module_exit(kexec_into_auxos_exit);
MODULE_LICENSE("GPL");
MODULE_VERSION(KEXEC_INTO_AUXOS_VERSION);
MODULE_DESCRIPTION("Boot AuxOS from a running Android");
/* kernel_read(), for the segment files */
MODULE_IMPORT_NS(ANDROID_GKI_VFS_EXPORT_ONLY);
