// SPDX-License-Identifier: GPL-2.0
/*
 * kexec-into-auxos: the jump. On `reboot,kexec-into-auxos` the reboot
 * notifier shuts Android down as kexec does, powers the other CPUs off
 * through PSCI, has the memory scan and the late placement run, and enters
 * the trampoline that turns the MMU off, copies the pages to their
 * destinations and starts the Image.
 */
#include <linux/cpu.h>
#include <linux/cpufreq.h>
#include <linux/delay.h>
#include <linux/device.h>
#include <linux/fs.h>
#include <linux/i2c.h>
#include <linux/io.h>
#include <linux/ioport.h>
#include <linux/irqchip/arm-gic-v3.h>
#include <linux/of.h>
#include <linux/of_address.h>
#include <linux/pci.h>
#include <linux/platform_device.h>
#include <linux/reboot.h>
#include <linux/slab.h>
#include <linux/syscore_ops.h>
#include <linux/umh.h>
#include <asm/cacheflush.h>
#include <asm/cputype.h>
#include <asm/daifflags.h>
#include <linux/pgtable.h>
#include <asm/sysreg.h>
#include <asm/tlbflush.h>
#include "kexec-into-auxos-internal.h"

static char *trigger = "kexec-into-auxos";
module_param(trigger, charp, 0400);
MODULE_PARM_DESC(trigger,
		 "debug: the reboot command that jumps; \"bootloader\" has Android record a fastboot boot first, so a reset out of a hung AuxOS stops in fastboot");

static bool keep_watchdog;
module_param(keep_watchdog, bool, 0400);
MODULE_PARM_DESC(keep_watchdog,
		 "debug: leave the Gunyah watchdog running across the jump, so a hang in AuxOS ends in a warm reset that keeps ramoops");

char *skip_shutdown;
module_param(skip_shutdown, charp, 0400);
MODULE_PARM_DESC(skip_shutdown,
		 "debug: comma-separated platform drivers whose shutdown hook is dropped before "
		 "device_shutdown(); qcom_scm's sets download mode NODUMP and halts the SPMI PMIC arbiter");

static bool fail_after_shutdown;
module_param(fail_after_shutdown, bool, 0400);
MODULE_PARM_DESC(fail_after_shutdown,
		 "test: take the failure path once Android is shut down (an emergency restart)");

static void clean_page(struct page *page)
{
	unsigned long va = (unsigned long)page_address(page);

	dcache_clean_inval_poc(va, va + PAGE_SIZE);
}

static void __noreturn jump(void)
{
	u64 tcr, tramp = page_to_phys(tramp_page);
	u64 list = page_to_phys(list_head_page);
	struct page *page;

	list_for_each_entry(page, &owned_pages, lru)
		clean_page(page);
	icache_inval_pou((unsigned long)page_address(tramp_page),
			 (unsigned long)page_address(tramp_page) + PAGE_SIZE);
	/*
	 * Identity-map the trampoline in TTBR0, 39-bit, then go there. As
	 * Linux's cpu_install_idmap(): an empty table in TTBR0 first (with
	 * hardware PAN it holds the last task's tables), TLB flushed, then TCR
	 * changed, the idmap installed and the TLB flushed again.
	 */
	write_sysreg(phys_to_ttbr(page_to_phys(empty_pgd_page)), ttbr0_el1);
	isb();
	local_flush_tlb_all();
	tcr = read_sysreg(tcr_el1);
	tcr &= ~(TCR_EPD0_MASK | TCR_T0SZ_MASK);
	tcr |= TCR_T0SZ(39);
	write_sysreg(tcr, tcr_el1);
	isb();
	write_sysreg(phys_to_ttbr(page_to_phys(pgd_page)), ttbr0_el1);
	isb();
	local_flush_tlb_all();
	asm volatile(
		"mov	x0, %0\n"
		"mov	x1, %1\n"
		"mov	x2, %2\n"
		"mov	x3, %4\n"
		"br	%3\n"
		: : "r"(list), "r"(entry_addr), "r"(dtb_addr), "r"(tramp),
		    "r"((u64)keep_watchdog)
		: "x0", "x1", "x2", "x3", "memory");
	unreachable();
}

#define GITS_CTLR_ENABLED	BIT(0)

/*
 * An ITS keeps reading its device and collection tables from Android's
 * memory. AuxOS's ITS driver disables it only when it probes, after AuxOS
 * has started reusing that memory. Disable each now and wait for it to go
 * quiescent, as Linux's its_force_quiescent().
 */
static bool retire_its(void)
{
	struct device_node *np;
	bool ok = true;

	for_each_compatible_node(np, NULL, "arm,gic-v3-its") {
		void __iomem *base = of_iomap(np, 0);
		u32 ctlr;

		if (!base) {
			ok = false;
			continue;
		}
		ctlr = readl_relaxed(base + GITS_CTLR);
		if (ctlr & GITS_CTLR_ENABLED)
			writel_relaxed(ctlr & ~GITS_CTLR_ENABLED, base + GITS_CTLR);
		for (unsigned int us = 0; !(readl_relaxed(base + GITS_CTLR) & GITS_CTLR_QUIESCENT); us++) {
			if (us == USEC_PER_SEC) {
				ok = false;
				break;
			}
			udelay(1);
		}
		iounmap(base);
	}
	return ok;
}

struct kexec_into_auxos_run lpi_tables[LPI_TABLES_MAX];
unsigned int lpi_table_count;

/* A table a GICR register points to; 0 or anything outside System RAM is not handed over. */
static void lpi_table_add(const char *reg, u64 start, u64 len)
{
	if (!start || region_intersects(start, len, IORESOURCE_SYSTEM_RAM, IORES_DESC_NONE) != REGION_INTERSECTS) {
		pr_warn("kexec-into-auxos: %s points to %#llx, not System RAM: not handed over\n", reg, start);
		return;
	}
	for (unsigned int i = 0; i < lpi_table_count; i++)
		if (lpi_tables[i].start == start)
			return;	/* the property table is shared by every redistributor */
	if (lpi_table_count == LPI_TABLES_MAX)
		return;
	lpi_tables[lpi_table_count].start = start;
	lpi_tables[lpi_table_count].end = start + len;
	lpi_table_count++;
}

/*
 * A redistributor with LPIs on cannot be pointed at new tables, so AuxOS
 * reserves the property and pending tables Android gave it, 64K each, as
 * Linux's own kexec does (gic_v3_preserve_boot_tables()). Those are pages
 * Android allocated: the bitmap must hand them over, or AuxOS cannot map
 * them and its ITS fails. Read them as AuxOS will, walking each
 * redistributor region.
 */
static void find_lpi_tables(void)
{
	struct device_node *np;

	lpi_table_count = 0;
	for_each_compatible_node(np, NULL, "arm,gic-v3") {
		u32 regions = 1;
		u64 stride = 0;

		of_property_read_u32(np, "#redistributor-regions", &regions);
		of_property_read_u64(np, "redistributor-stride", &stride);
		for (u32 region = 0; region < regions; region++) {
			struct resource res;
			void __iomem *base;
			resource_size_t len;

			if (of_address_to_resource(np, region + 1, &res))
				break;
			len = resource_size(&res);
			base = ioremap(res.start, len);
			if (!base)
				continue;
			for (resource_size_t off = 0; off + SZ_64K <= len;) {
				void __iomem *rd = base + off;
				u64 typer = readq_relaxed(rd + GICR_TYPER);
				u64 step = stride ? stride : (typer & GICR_TYPER_VLPIS ? SZ_256K : SZ_128K);

				if (readl_relaxed(rd + GICR_CTLR) & GICR_CTLR_ENABLE_LPIS) {
					u64 prop = readq_relaxed(rd + GICR_PROPBASER);
					u64 pend = readq_relaxed(rd + GICR_PENDBASER);
					/* the sizes Linux gives them: LPI_PROPBASE_SZ, LPI_PENDBASE_SZ */
					unsigned int bits = (prop & GICR_PROPBASER_IDBITS_MASK) + 1;
					u64 prop_len = ALIGN(BIT_ULL(bits), SZ_64K);
					u64 pend_len = ALIGN(BIT_ULL(bits) / 8, SZ_64K);

					lpi_table_add("GICR_PROPBASER", prop & GENMASK_ULL(51, 12), prop_len);
					lpi_table_add("GICR_PENDBASER", pend & GENMASK_ULL(51, 16), pend_len);
				}
				if ((typer & GICR_TYPER_LAST) || step > len - off)
					break;
				off += step;
			}
			iounmap(base);
		}
	}
}

/*
 * A ramoops region a bootloader left in System RAM, as a reserved-memory node
 * without no-map, is PageReserved, so the scan would keep it back and AuxOS
 * could not map its own console there. Only the CPUs write it, and AuxOS
 * reserves the node itself: hand it over.
 */
static void find_ramoops(void)
{
	struct device_node *np;

	for_each_compatible_node(np, NULL, "ramoops") {
		struct resource res;

		if (!of_address_to_resource(np, 0, &res) &&
		    region_intersects(res.start, resource_size(&res), IORESOURCE_SYSTEM_RAM,
				      IORES_DESC_NONE) == REGION_INTERSECTS)
			lpi_table_add("ramoops", res.start, resource_size(&res));
	}
}

static void __noreturn restart_now(const char *why)
{
	pr_emerg("kexec-into-auxos: %s; emergency restart\n", why);
	emergency_restart();
	for (;;)
		cpu_relax();
}

/*
 * Drop the shutdown hooks named in skip_shutdown, so device_shutdown() leaves
 * those drivers' hardware as Android runs it. The platform bus calls a
 * driver's shutdown only when the hook is set.
 */
static void drop_shutdown_hooks(void)
{
	char *list;
	char *rest;
	char *name;

	if (!skip_shutdown || !*skip_shutdown)
		return;
	list = kstrdup(skip_shutdown, GFP_KERNEL);
	if (!list)
		return;
	rest = list;
	while ((name = strsep(&rest, ",")) != NULL) {
		struct device_driver *drv;

		if (!*name)
			continue;
		drv = driver_find(name, &platform_bus_type);
		if (drv) {
			to_platform_driver(drv)->shutdown = NULL;
			pr_emerg("kexec-into-auxos: %s platform shutdown hook dropped\n", name);
			continue;
		}
#if IS_ENABLED(CONFIG_I2C)
		drv = driver_find(name, &i2c_bus_type);
		if (drv) {
			to_i2c_driver(drv)->shutdown = NULL;
			pr_emerg("kexec-into-auxos: %s i2c shutdown hook dropped\n", name);
			continue;
		}
#endif
		pr_emerg("kexec-into-auxos: no platform/i2c driver %s\n", name);
	}
	kfree(list);
}

#ifdef CONFIG_PCI
static void (*pci_shutdown_orig)(struct device *dev);

/*
 * pci_device_shutdown() stops a device's DMA only when kexec_in_progress,
 * which a kernel without kexec never sets: a PCIe WLAN card kept writing
 * received packets into freed pages after the jump. Do what it does on a
 * kexec, after each driver's own shutdown and before its bridge's.
 */
static void kexec_into_auxos_pci_shutdown(struct device *dev)
{
	struct pci_dev *pdev = to_pci_dev(dev);

	pci_shutdown_orig(dev);
	if (pdev->current_state <= PCI_D3hot)
		pci_clear_master(pdev);
}

static void stop_pci_dma_at_shutdown(void)
{
	pci_shutdown_orig = pci_bus_type.shutdown;
	if (pci_shutdown_orig)
		pci_bus_type.shutdown = kexec_into_auxos_pci_shutdown;
}
#else
static void stop_pci_dma_at_shutdown(void)
{
}
#endif

/*
 * AuxOS starts on CPU 0 and runs at the level Android left there until its
 * own cpufreq driver comes up: hold CPU 0's policy at its top level from
 * here on. Every other policy keeps what Android chose.
 */
static void raise_boot_cpu(void)
{
	static struct freq_qos_request req;
	struct cpufreq_policy *policy;

	policy = cpufreq_cpu_get(0);
	if (!policy)
		return;
	if (freq_qos_add_request(&policy->constraints, &req, FREQ_QOS_MIN,
				 policy->cpuinfo.max_freq) >= 0)
		flush_work(&policy->update);
	cpufreq_driver_target(policy, policy->cpuinfo.max_freq, CPUFREQ_RELATION_H);
	cpufreq_cpu_put(policy);
}

/*
 * Every process is gone by now, and what they held went back to the clean
 * page cache and to the shrinkable pools (dma-buf heaps, the GPU's): pages
 * there are allocated, so the scan could not hand them over. Drop them while
 * the filesystems are still up, as writing 3 to drop_caches does; the
 * kernel exports no call for it.
 */
static void drop_caches(void)
{
	struct file *knob;
	loff_t pos = 0;

	knob = filp_open("/proc/sys/vm/drop_caches", O_WRONLY, 0);
	if (IS_ERR(knob))
		return;
	kernel_write(knob, "3", 1, &pos);
	filp_close(knob, NULL);
}

static int kexec_into_auxos_reboot(struct notifier_block *nb, unsigned long action, void *data)
{
	unsigned int self;

	if (action != SYS_RESTART || !data || !trigger || strcmp(data, trigger))
		return NOTIFY_DONE;
	mutex_lock(&kexec_into_auxos_lock);
	if (!armed) {
		mutex_unlock(&kexec_into_auxos_lock);
		pr_emerg("kexec-into-auxos: reboot,kexec-into-auxos without a loaded image; restarting\n");
		return NOTIFY_DONE;
	}
	pr_emerg("kexec-into-auxos: shutting Android down\n");
	raise_boot_cpu();
	drop_shutdown_hooks();
	stop_pci_dma_at_shutdown();
	/*
	 * kernel_kexec()'s order. Reboot notifiers run first thing in
	 * kernel_restart_prepare(), the last of them being this one: do the
	 * rest of it here, then what kernel_kexec() does after it.
	 */
	system_state = SYSTEM_RESTART;
	usermodehelper_disable();
	if (full_mem) {
		remotes_recheck();
		drop_caches();
	}
	device_shutdown();
	migrate_to_reboot_cpu();
	syscore_shutdown();
	/*
	 * Android is shut down past this point: returning would run
	 * device_shutdown() and syscore_shutdown() a second time. Any failure
	 * from here restarts at once instead.
	 */
	if (fail_after_shutdown)
		restart_now("fail_after_shutdown set");
	/*
	 * migrate_to_reboot_cpu() disabled CPU hotplug; as kernel_kexec(),
	 * enable it, then take the other CPUs down under the CPU maps lock as
	 * machine_shutdown() does. That leaves hotplug disabled again, so none
	 * comes back up.
	 */
	cpu_hotplug_enable();
	self = raw_smp_processor_id();
	smp_shutdown_nonboot_cpus(self);
	/* AuxOS starts only on a CPU whose MPIDR Aff0 is 0 */
	if (num_online_cpus() != 1 || !cpu_online(self) || self != 0 ||
	    MPIDR_AFFINITY_LEVEL(read_cpuid_mpidr(), 0) != 0)
		restart_now("not left alone on CPU 0");
	if (check_destinations())
		restart_now("a destination is no longer ours");
	if (!retire_its())
		restart_now("an ITS did not go quiescent");
	if (full_mem) {
		find_lpi_tables();
		find_ramoops();
		bitmap_find_boot_tree();
		bitmap_find_crash_log();
	}
	/* the last message: from the scan on nothing may log or allocate */
	pr_emerg("kexec-into-auxos: entering AuxOS at %#llx, tree %#llx\n", entry_addr, dtb_addr);
	local_irq_disable();
	local_daif_mask();
	/* nothing on this CPU can change a page's state while it is classified */
	if (late && late_place())
		restart_now(late_why);
	if (full_mem && full_mem_rewrite())
		restart_now("the full memory map could not be written");
	jump();
}

struct notifier_block kexec_into_auxos_nb = {
	.notifier_call = kexec_into_auxos_reboot,
	.priority = INT_MIN,	/* after every other reboot notifier */
};
