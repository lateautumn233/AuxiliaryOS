/*
 * Copyright (C) 2026 BigfootACA <bigfoot@classfun.cn>
 * SPDX-License-Identifier: LGPL-3.0-or-later
 * Qualcomm MDSS parent and interrupt controller, based on Linux msm_mdss.c.
 */

#ifdef ACPI_DT_HOST
#include<kernel/firmware/acpi-dt.h>
#else
#include<defines.h>
#include<assert.h>
#include<errno.h>
#include<limits.h>
#include<stdint.h>
#include<stddef.h>
#include<stdbool.h>
#include<stdlib.h>
#include<string.h>
#include<libfdt.h>
#include<kernel/core/fdt.h>
#include<kernel/core/of.h>
#include<kernel/core/log.h>
#include <kernel/core/cmdline.h>
#include<kernel/mm/mmio.h>
#include<kernel/core/kernel.h>
#include<kernel/core/sections.h>
#include<kernel/core/initdata.h>
#include<kernel/core/driver.h>
#include <kernel/soc/iommu.h>
#include<kernel/soc/clock.h>
#include<kernel/interaction/display/display.h>
#include<kernel/soc/interconnect.h>
#include<kernel/core/irq.h>
#include<kernel/task/workqueue.h>
#include<kernel/core/spinlock.h>
#include<kernel/soc/reset.h>
#include<kernel/power/regulator.h>
#include<kernel/power/power_domain.h>
#include<kernel/connections/gpio.h>
#include<kernel/connections/pinctrl.h>
#include"qcom-display.h"
#include "mdss-perf.h"
#ifdef CONFIG_FULL_SELFTEST
#include "dpu/internal.h"
#include "dpu/catalog/catalog.h"
#include "qcom-dsi/qcom-dsi-host.h"
#endif

#define MDSS_HW_VERSION       0x000U
#define MDSS_HW_INTR_STATUS   0x010U
#define MDSS_UBWC_HW_VERSION  0x058U
#define MDSS_UBWC_STATIC      0x144U
#define MDSS_UBWC_CTRL_2      0x150U
#define MDSS_UBWC_PREDICTION  0x154U
#define MDSS_IRQ_LINES        32U
#define MDSS_MIN_MDP_BW       400000U

static uint32_t irq_trace_limit;

REGISTER_CMDLINE(qcom_display_irq_debug) {
	.key = "qcom_display_irq_debug=",
	.type = cmd_cb_unsigned,
	.target.uint32 = &irq_trace_limit,
	.val_len = sizeof(irq_trace_limit),
	.max.uint32 = 32,
};

unsigned int qcom_display_irq_trace_begin(unsigned int *count)
{
	unsigned int previous;

	if (!irq_trace_limit)
		return 0;
	previous = __atomic_load_n(count, __ATOMIC_RELAXED);
	do {
		if (previous >= irq_trace_limit)
			return 0;
	} while (!__atomic_compare_exchange_n(count, &previous, previous + 1, false,
					      __ATOMIC_RELAXED, __ATOMIC_RELAXED));
	return previous + 1;
}

typedef struct qcom_mdss_variant{
	uint32_t reg_bus_bw;
	const char*name;
	bool embedded_dpu;
	bool dynamic_perf;
}qcom_mdss_variant;

struct qcom_mdss{
	device*dev;
	uint8_t*base;
	const qcom_mdss_variant*variant;
	display_pipeline pipeline;
	mutex firmware_lock;
	workqueue*firmware_wq;
	delayed_work firmware_retire_work;
	spinlock firmware_retire_lock;
	int (*firmware_retire_test)(qcom_mdss*,clk*const*,unsigned);
	unsigned int firmware_retire_test_attempts;
	uint32_t firmware_retire_mask;
	bool firmware_retire_pending;
	bool firmware_retire_stopping;
	clk*clocks[QCOM_DISPLAY_MAX_CLOCKS];
	struct qcom_mdss_bus *bus;
	bool clock_enabled[QCOM_DISPLAY_MAX_CLOCKS];
	reset_control*reset;
	regulator*core_supply;
	/* Downstream SDE: the MDSS GDSC hangs off the CESTA node, not sde-kms. */
	power_domain_handle*gdsc;
	irq_chip irqchip;
	irq_domain*domain;
	power_domain pm_domain;
	power_domain*pm_domains[1];
	power_domain_provider pd_provider;
	qcom_dpu*dpu;
	uint32_t enabled_irqs;
	unsigned clock_count;
	unsigned parent_irq;
	unsigned int irq_trace_count;
	bool clocks_on;
	bool firmware_quiesced;
	/* Interfaces the firmware left scanning out, until the native output takes them over. */
	uint32_t firmware_scanout;
	/* Release leaves the power a kept firmware scanout runs on. */
	bool keep_firmware_power;
	/* A failed probe left bus vote, clocks, GDSC and supply held for the next. */
	bool power_held;
	bool bus_voted;
	bool parent_registered;
	bool pd_registered;
	bool embedded_dpu;
	bool core_supply_enabled;
	bool gdsc_on;
};

static inline uint32_t mdss_read(qcom_mdss*mdss,unsigned reg){
	return mmio_read32(mdss->base+reg);
}

/*
 * What MDSS decided for each display DMA context: ready, its firmware
 * scanout no longer reading through the IOMMU tables an attach replaces
 * (stopped, reset, or never translated); or refused, a scanout it could
 * neither stop nor reset still reading through them. Kept across probe
 * retries, as the hardware state recorded outlives a probe.
 */
#define MDSS_READY_CONTEXTS 8U
static spinlock ready_contexts_lock = spinlock_initiator;
static struct {
	const void *fdt;
	int node;
	bool refused;
} ready_contexts[MDSS_READY_CONTEXTS];

static bool mdss_is_display_context(fdt tree, int node)
{
	return !fdt_node_check_compatible(tree, node, "qcom,smmu_sde_unsec");
}

/* The single enabled downstream SDE DMA context anywhere in the tree. */
static int mdss_sde_context_node(fdt tree)
{
	int node, selected = -1;

	for (node = fdt_node_offset_by_compatible(tree, -1, "qcom,smmu_sde_unsec"); node >= 0;
	     node = fdt_node_offset_by_compatible(tree, node, "qcom,smmu_sde_unsec")) {
		if (!fdt_is_enabled(tree, node))
			continue;
		if (selected >= 0)
			return -FDT_ERR_NOTFOUND;
		selected = node;
	}
	return selected;
}

/*
 * The display DMA context of an MDSS: for downstream SDE the one enabled
 * qcom,smmu_sde_unsec node of the tree, as the DPU itself picks it; else
 * the first one anywhere below the MDSS node, the subtree
 * mdss_of_context() maps back to this MDSS.
 */
static device *mdss_display_context(device *mdss_dev)
{
	fdt tree = of_node_get_fdt(&mdss_dev->of);
	int node, depth = 0;

	if (!tree)
		return NULL;
	if (of_is_compatible(&mdss_dev->of, "qcom,sde-kms"))
		return (node = mdss_sde_context_node(tree)) >= 0 ? device_find_by_node(tree, node) : NULL;
	for (node = fdt_next_node(tree, mdss_dev->of.node, &depth); node >= 0 && depth > 0;
	     node = fdt_next_node(tree, node, &depth))
		if (mdss_is_display_context(tree, node))
			return device_find_by_node(tree, node);
	return NULL;
}

/* The MDSS that decides on a display context's firmware scanout, if any. */
static device *mdss_of_context(device *context)
{
	fdt tree = of_node_get_fdt(&context->of);
	int node;

	for (device *parent = context->parent; parent; parent = parent->parent)
		if (parent->driver && !strcmp(parent->driver->id, "qcom-mdss"))
			return parent;
	/* Any downstream SDE context belongs to the tree's SDE MDSS, one or not. */
	if (!tree || fdt_node_check_compatible(tree, context->of.node, "qcom,smmu_sde_unsec"))
		return NULL;
	for (node = fdt_node_offset_by_compatible(tree, -1, "qcom,sde-kms"); node >= 0;
	     node = fdt_node_offset_by_compatible(tree, node, "qcom,sde-kms")) {
		device *mdss = fdt_is_enabled(tree, node) ? device_find_by_node(tree, node) : NULL;

		if (mdss)
			return mdss;
	}
	return NULL;
}

static void mdss_record_context(device *context, bool refused)
{
	uintn_t flags;
	unsigned int i;

	if (!context)
		return;
	flags = spinlock_lock_irqsave(&ready_contexts_lock);
	for (i = 0; i < MDSS_READY_CONTEXTS; i++)
		if (!ready_contexts[i].fdt ||
		    (ready_contexts[i].fdt == context->of.fdt && ready_contexts[i].node == context->of.node))
			break;
	if (i < MDSS_READY_CONTEXTS) {
		ready_contexts[i].fdt = context->of.fdt;
		ready_contexts[i].node = context->of.node;
		ready_contexts[i].refused = refused;
	}
	spinlock_unlock_irqrestore(&ready_contexts_lock, flags);
	if (i == MDSS_READY_CONTEXTS)
		log_warn("no room to record display context %s; it waits for its MDSS to start or fail",
			 context->id);
}

/*
 * 0: the context may attach. EPROBE_DEFER: its MDSS has not decided yet.
 * ENODEV: never, as a scanout may still read through the firmware's tables
 * (refused, or its MDSS started or failed without deciding for it); the
 * context is left as the firmware set it up. No MDSS for it at all: 0,
 * nothing will drive it.
 */
int qcom_mdss_display_context_state(device *context)
{
	uintn_t flags;
	int state = EPROBE_DEFER;
	device *mdss;

	if (!context)
		return 0;
	flags = spinlock_lock_irqsave(&ready_contexts_lock);
	for (unsigned int i = 0; i < MDSS_READY_CONTEXTS; i++)
		if (ready_contexts[i].fdt == context->of.fdt && ready_contexts[i].node == context->of.node)
			state = ready_contexts[i].refused ? ENODEV : 0;
	spinlock_unlock_irqrestore(&ready_contexts_lock, flags);
	if (state != EPROBE_DEFER)
		return state;
	mdss = mdss_of_context(context);
	if (!mdss || !mdss->driver || strcmp(mdss->driver->id, "qcom-mdss"))
		return 0;
	/* Done without a decision for this context (not found, or no room to record it). */
	if (mdss->status == DEVICE_STARTED || mdss->status == DEVICE_FAILED)
		return ENODEV;
	return EPROBE_DEFER;
}

/*
 * A kept firmware scanout that reads through translated IOMMU tables (an
 * operating system's own, unlike a UEFI scanout through bypass or identity
 * tables) has its fetch stopped before the display context's attach
 * replaces those tables. Non-zero, except EPROBE_DEFER: not confirmed.
 */
static int mdss_stop_translated_fetch(qcom_mdss *mdss, device *context, device_mem *mdp,
				      uint32_t dpu_offset)
{
	bool translates = false;
	int r;

	if (!context)
		return 0;
	if ((r = iommu_firmware_translates(context, &translates)) != 0)
		return r;
	if (!translates)
		return 0;
	if (mdss->variant->embedded_dpu)
		r = qcom_dpu_embedded_stop_firmware_fetch(mdss->dev, (uintptr_t)mdp->base + dpu_offset,
							  (size_t)mdp->length - dpu_offset,
							  mdss_read(mdss, MDSS_HW_VERSION),
							  mdss->firmware_scanout);
	else
		r = qcom_dpu_stop_firmware_fetch(mdss->dev, mdss->firmware_scanout);
	if (!r)
		dev_info(mdss->dev, "stopped the fetch of the firmware's scanout before its IOMMU tables are replaced");
	return r;
}

/*
 * After mdss_stop_translated_fetch(): 0 keeps the scanout. Unconfirmed, it
 * is reset for a cold start instead, which takes the MDSS reset; without
 * one nothing stops the fetch, so the context is refused and the probe
 * fails (EIO). EPROBE_DEFER is passed on.
 */
static int mdss_settle_firmware_fetch(qcom_mdss *mdss, device *context, int stopped)
{
	if (!stopped || stopped == EPROBE_DEFER)
		return stopped;
	if (!mdss->reset) {
		dev_err(mdss->dev, "firmware scanout fetch not confirmed stopped (%s) and no MDSS reset; "
			"its display context keeps the firmware's IOMMU tables", strerror(stopped));
		mdss_record_context(context, true);
		return EIO;
	}
	dev_warn(mdss->dev, "firmware scanout fetch not confirmed stopped (%s); resetting the display instead",
		 strerror(stopped));
	mdss->firmware_scanout = 0;
	return 0;
}

qcom_mdss*qcom_mdss_from_child(device*dev){
	device*parent=dev?dev->parent:NULL;
	of_node interrupt_parent;
	qcom_mdss*mdss;
	if(!dev)return NULL;
	if(!parent||!parent->driver||strcmp(parent->driver->id,"qcom-mdss")!=0){
		if(of_irq_get_parent(&dev->of,&interrupt_parent)!=0)return NULL;
		parent=device_find_by_node(of_node_get_fdt(&interrupt_parent),interrupt_parent.node);
	}
	if(!parent||!parent->driver||strcmp(parent->driver->id,"qcom-mdss")!=0||parent->status!=DEVICE_STARTED)return NULL;
	mdss=parent->data;
	return mdss&&mdss->dev==parent?mdss:NULL;
}

display_pipeline*qcom_mdss_pipeline(qcom_mdss*mdss){
	return mdss?&mdss->pipeline:NULL;
}

device *qcom_mdss_device(qcom_mdss *mdss)
{
	return mdss ? mdss->dev : NULL;
}

qcom_dpu*qcom_dpu_from_mdss(qcom_mdss*mdss){
	return mdss?mdss->dpu:NULL;
}

int qcom_mdss_register_dpu(qcom_mdss*mdss,qcom_dpu*dpu){
	if(unlikely(!mdss||!dpu))return EINVAL;
	if(mdss->dpu&&mdss->dpu!=dpu)return EBUSY;
	mdss->dpu=dpu;
	return 0;
}

void qcom_mdss_unregister_dpu(qcom_mdss*mdss,qcom_dpu*dpu){
	if(mdss&&mdss->dpu==dpu)mdss->dpu=NULL;
}

static int mdss_enable_clocks(qcom_mdss*mdss){
	unsigned done=0;
	int r;
	if(mdss->clocks_on)return 0;
	for (; done < mdss->clock_count; done++) {
		if((r=clk_prepare_enable(mdss->clocks[done]))!=0)goto fail;
		mdss->clock_enabled[done] = true;
	}
	mdss->clocks_on=true;
	return 0;
fail:
	while (done) {
		done--;
		clk_disable_unprepare(mdss->clocks[done]);
		mdss->clock_enabled[done] = false;
	}
	return r;
}

static void mdss_disable_clocks(qcom_mdss*mdss){
	if(!mdss||!mdss->clocks_on)return;
	for(unsigned i=mdss->clock_count;i;i--)
		if (mdss->clock_enabled[i - 1]) {
			clk_disable_unprepare(mdss->clocks[i-1]);
			mdss->clock_enabled[i - 1] = false;
		}
	mdss->clocks_on=false;
}

int qcom_mdss_set_bus_vote(qcom_mdss*mdss,bool active){
	int r;
	if(unlikely(!mdss))return EINVAL;
	if (!mdss->bus)
		return active ? ENODEV : 0;
	r = qcom_mdss_bus_register_vote(mdss->bus, active);
	if (!r)
		mdss->bus_voted = active;
	return r;
}

struct qcom_mdss_bus *qcom_mdss_get_bus(qcom_mdss *mdss)
{
	return mdss ? mdss->bus : NULL;
}

bool qcom_mdss_uses_dynamic_perf(qcom_mdss *mdss)
{
	return mdss && mdss->variant->dynamic_perf;
}

int qcom_mdss_handoff_core_clock(qcom_mdss *mdss, clk *claim, bool *attempted)
{
	bool idle = false;
	int r;

	if (attempted)
		*attempted = false;
	if (!mdss || !claim || mdss->dpu)
		return EBUSY;
	if (!mdss->variant->dynamic_perf)
		return ENOTSUP;
	{
		bool quiesced = __atomic_load_n(&mdss->firmware_quiesced, __ATOMIC_ACQUIRE);

		r = qcom_mdss_handoff_clock(claim, mdss->clocks, mdss->clock_enabled,
					    mdss->clock_count, quiesced, attempted);
	}
	(void)clk_is_quiesced(claim, &idle);
	dev_dbg(mdss->dev, "performance clock %s handoff %d: boot owners %u, enabled %d idle %u",
		 claim->hw->name, r,
		 __atomic_load_n(&claim->hw->boot_handoff_count, __ATOMIC_ACQUIRE),
		 clk_is_enabled(claim), idle);
	return r;
}

uint32_t qcom_mdss_firmware_scanout(qcom_mdss *mdss)
{
	if (mdss && (display_firmware_framebuffers_retired() ||
		     __atomic_load_n(&mdss->firmware_quiesced, __ATOMIC_ACQUIRE)))
		return 0;
	return mdss ? __atomic_load_n(&mdss->firmware_scanout, __ATOMIC_ACQUIRE) : 0;
}

bool qcom_mdss_firmware_owned(qcom_mdss*mdss){
	return mdss && !__atomic_load_n(&mdss->firmware_quiesced, __ATOMIC_ACQUIRE) &&
		__atomic_load_n(&mdss->firmware_scanout, __ATOMIC_ACQUIRE);
}

static int mdss_reset_firmware(qcom_mdss*mdss){
	int r;
	if(!mdss)return EINVAL;
	if(!mdss->firmware_scanout)return 0;
	if (mdss->reset) {
		r = reset_control_assert(mdss->reset);
		if (r)
			goto fail;
		usleep(20000);
		r = reset_control_deassert(mdss->reset);
		if (r)
			goto fail;
	} else {
		r = qcom_dpu_reset_firmware(mdss->dpu);
		if (r)
			goto fail;
	}
	__atomic_store_n(&mdss->firmware_quiesced, true, __ATOMIC_RELEASE);
	dev_dbg(mdss->dev,"reset firmware scanout for a cold start");
	return 0;
fail:
	/* A failed reset cannot preserve a reliable scanout owner. */
	{
		int cleanup = display_remove_firmware_framebuffers(mdss->dev);

		return cleanup ?: r;
	}
}

static int mdss_reset_test_assert(reset_controller *controller, uint32_t id)
{
	(void)controller;
	(void)id;
	return EIO;
}

static int mdss_firmware_reset_failure_selftest(void)
{
	static const reset_controller_ops reset_ops = {
		.assert_reset = mdss_reset_test_assert,
	};
	device dev = { 0 };
	reset_controller controller = {
		.ops = &reset_ops,
		.count = 1,
		.registered = true,
	};
	reset_control control = { .controller = &controller };
	qcom_mdss mdss = {
		.dev = &dev,
		.reset = &control,
		.firmware_scanout = BIT(0),
	};

	return mdss_reset_firmware(&mdss) == EIO && !mdss.firmware_quiesced &&
		display_firmware_framebuffers_retired() ? 0 : EIO;
}

int qcom_mdss_reset_firmware(qcom_mdss*mdss){
	int r;
	if(!mdss)return EINVAL;
	if((r=mutex_trylock(&mdss->firmware_lock))!=0)return r;
	r=mdss_reset_firmware(mdss);
	mutex_unlock(&mdss->firmware_lock);
	return r;
}

/*
 * The native output now holds the firmware's scanout: drop the boot
 * framebuffer, and the MDSS's own hold on the clocks the performance code
 * took over, as the quiesced handoff does for a cold start.
 */
static int mdss_retire_firmware(qcom_mdss *mdss, clk *const *owned, unsigned int count)
{
	int r;

	if (!mdss)
		return EINVAL;
	if (!mdss->firmware_scanout)
		return 0;
	r = display_remove_firmware_framebuffers(mdss->dev);
	if (r)
		return r;
	for (unsigned int i = 0; i < mdss->clock_count; i++)
		for (unsigned int j = 0; j < count; j++)
			if (owned[j] && mdss->clock_enabled[i] && mdss->clocks[i]->hw == owned[j]->hw) {
				clk_disable_unprepare(mdss->clocks[i]);
				mdss->clock_enabled[i] = false;
			}
	__atomic_store_n(&mdss->firmware_scanout, 0, __ATOMIC_RELEASE);
	display_notify(mdss->dev, DISPLAY_NOTIFY_FIRMWARE_RETIRED);
	dev_dbg(mdss->dev, "took over the firmware's scanout");
	return 0;
}

int qcom_mdss_retire_firmware(qcom_mdss *mdss, clk *const *owned, unsigned int count)
{
	int r;

	if (!mdss)
		return EINVAL;
	r = mutex_trylock(&mdss->firmware_lock);
	if (r)
		return r;
	r = mdss_retire_firmware(mdss, owned, count);
	mutex_unlock(&mdss->firmware_lock);
	return r;
}

static void mdss_firmware_retire_work(work_struct*work){
	qcom_mdss*mdss=container_of(to_delayed_work(work),qcom_mdss,firmware_retire_work);
	clk*owned[QCOM_DISPLAY_MAX_CLOCKS]={0};
	uint32_t mask;
	uintn_t flags;
	int r;
	flags=spinlock_lock_irqsave(&mdss->firmware_retire_lock);
	mask=mdss->firmware_retire_mask;
	if(mdss->firmware_retire_stopping||!mdss->firmware_retire_pending){
		spinlock_unlock_irqrestore(&mdss->firmware_retire_lock,flags);
		return;
	}
	spinlock_unlock_irqrestore(&mdss->firmware_retire_lock,flags);
	for(unsigned i=0;i<mdss->clock_count;i++)
		if(mask&BIT(i))owned[i]=mdss->clocks[i];
	r=mdss->firmware_retire_test ?
		mdss->firmware_retire_test(mdss,owned,mdss->clock_count) :
		qcom_mdss_retire_firmware(mdss,owned,mdss->clock_count);
	flags=spinlock_lock_irqsave(&mdss->firmware_retire_lock);
	if(!r)
		mdss->firmware_retire_mask&=~mask;
	if(r||mdss->firmware_retire_mask){
		__atomic_store_n(&mdss->firmware_retire_pending,true,__ATOMIC_RELEASE);
		if(!mdss->firmware_retire_stopping)
			(void)queue_delayed_work(mdss->firmware_wq,&mdss->firmware_retire_work,r?100:0);
	}else{
		__atomic_store_n(&mdss->firmware_retire_pending,false,__ATOMIC_RELEASE);
	}
	spinlock_unlock_irqrestore(&mdss->firmware_retire_lock,flags);
	if(r&&!mdss->firmware_retire_test){
		if(mdss->dev)dev_warn(mdss->dev,"firmware owners retained: %s",strerror(r));
		else log_warn("firmware owners retained for retry: %s",strerror(r));
	}
}

#ifdef CONFIG_FULL_SELFTEST
struct mdss_dsi_fallback_test {
	qcom_mdss mdss;
	qcom_dpu dpu;
	qcom_dsi dsi;
	device dev;
	device phy_dev;
	phy lane;
	phy *lanes[1];
	phy_provider provider;
	reset_controller reset;
	reset_control reset_control;
	uint32_t dsi_registers[0x300 / 4];
	unsigned int phy_power_ons;
	bool retired_before_failure;
};

static int mdss_dsi_test_phy_init(phy *lane)
{
	(void)lane;
	return 0;
}

static int mdss_dsi_test_phy_exit(phy *lane)
{
	(void)lane;
	return 0;
}

static int mdss_dsi_test_phy_power_on(phy *lane)
{
	struct mdss_dsi_fallback_test *test = lane->private;

	if (++test->phy_power_ons == 1) {
		test->retired_before_failure = display_firmware_framebuffers_retired();
		return EIO;
	}
	return 0;
}

static int mdss_dsi_test_phy_power_off(phy *lane)
{
	(void)lane;
	return 0;
}

static int mdss_dsi_test_phy_set_mode(phy *lane, phy_mode mode, unsigned int submode)
{
	(void)lane;
	(void)mode;
	(void)submode;
	return 0;
}

static int mdss_dsi_test_phy_configure(phy *lane, const void *options)
{
	(void)lane;
	(void)options;
	return 0;
}

static int mdss_dsi_test_reset(reset_controller *controller, uint32_t id)
{
	(void)controller;
	(void)id;
	return 0;
}

static const reset_controller_ops mdss_dsi_test_reset_ops = {
	.assert_reset = mdss_dsi_test_reset,
	.deassert_reset = mdss_dsi_test_reset,
};

static const phy_ops mdss_dsi_test_phy_ops = {
	.init = mdss_dsi_test_phy_init,
	.exit_checked = mdss_dsi_test_phy_exit,
	.power_on = mdss_dsi_test_phy_power_on,
	.power_off_checked = mdss_dsi_test_phy_power_off,
	.set_mode = mdss_dsi_test_phy_set_mode,
	.configure = mdss_dsi_test_phy_configure,
};

int qcom_dsi_firmware_fallback_failure_selftest(void)
{
	static const display_timing mode = {
		.clock_khz = 10000,
		.hdisplay = 100, .hsync_start = 110, .hsync_end = 120, .htotal = 130,
		.vdisplay = 200, .vsync_start = 210, .vsync_end = 220, .vtotal = 230,
	};
	struct mdss_dsi_fallback_test *test = zalloc(sizeof(*test));
	qcom_dpu_pipe *pipe;
	int first, second, r;

	if (!test)
		return ENOMEM;

	display_firmware_framebuffers_test_reset();
	test->mdss.dev = &test->dev;
	test->mdss.firmware_scanout = BIT(1);
	test->reset = (reset_controller) {
		.ops = &mdss_dsi_test_reset_ops, .count = 1, .registered = true,
	};
	test->reset_control = (reset_control) { .controller = &test->reset };
	test->mdss.reset = &test->reset_control;
	mutex_init(&test->mdss.firmware_lock, "dsi-fallback-test");
	spinlock_init(&test->mdss.firmware_retire_lock);
	INIT_DELAYED_WORK(&test->mdss.firmware_retire_work, mdss_firmware_retire_work);
	test->mdss.firmware_wq = alloc_ordered_workqueue("dsi-fallback-test", 0);
	if (!test->mdss.firmware_wq) {
		r = ENOMEM;
		goto out;
	}
	test->dpu.variant = &dpu_v4_0_sdm845;
	test->dpu.mdss = &test->mdss;
	test->dpu.dev = &test->dev;
	test->dpu.base = zalloc(test->dpu.variant->maximum_offset + 4U);
	if (!test->dpu.base) {
		r = ENOMEM;
		goto out;
	}
	test->mdss.dpu = &test->dpu;
	pipe = &test->dpu.pipes[0];
	for (unsigned int i = 0; i < test->dpu.variant->pipe_count; i++)
		test->dpu.pipes[i].dpu = &test->dpu;
	pipe->bound = true;
	pipe->intf_type = QCOM_DPU_INTF_DSI;
	pipe->intf_id = 1;
	pipe->crtc.private = pipe;
	pipe->crtc.ops = &dpu_crtc_ops;

	test->phy_dev.status = DEVICE_STARTED;
	strlcpy(test->phy_dev.id, "dsi-fallback-phy", sizeof(test->phy_dev.id));
	test->lane = (phy) { .ops = &mdss_dsi_test_phy_ops, .private = test };
	test->lanes[0] = &test->lane;
	test->provider = (phy_provider) {
		.dev = &test->phy_dev, .phys = test->lanes, .count = 1,
	};
	r = phy_provider_register(&test->provider);
	if (r)
		goto out;
	test->dsi.dev = &test->dev;
	test->dsi.mdss = &test->mdss;
	test->dsi.dpu = &test->dpu;
	test->dsi.crtc = &pipe->crtc;
	test->dsi.dpu_bound = true;
	test->dsi.dsi_phy = &test->lane;
	test->dsi.base = (uint8_t *)test->dsi_registers;
	test->dsi.length = sizeof(test->dsi_registers);
	test->dsi.lanes = test->dsi.max_data_lanes = 4;
	test->dsi.format = MIPI_DSI_FMT_RGB888;
	first = dsi_power_on(&test->dsi, &mode);
	(void)flush_delayed_work(&test->mdss.firmware_retire_work);
	second = dsi_power_on(&test->dsi, &mode);
	r = first == EIO && !test->retired_before_failure &&
		!pipe->firmware_fallback && !test->mdss.firmware_scanout &&
		display_firmware_framebuffers_retired() && !second && test->dsi.powered ? 0 : EIO;
	if (!dsi_power_off(&test->dsi) && !test->lane.power_count && !test->lane.init_count)
		;
	else
		r = EIO;
	out:
	if (test->provider.registered)
		(void)phy_provider_unregister(&test->provider);
	if (test->mdss.firmware_wq) {
		(void)cancel_delayed_work_sync(&test->mdss.firmware_retire_work);
		destroy_workqueue(test->mdss.firmware_wq);
	}
	free(test->dpu.base);
	free(test);
	return r;
}
#endif

static int mdss_firmware_retire_test_attempt(qcom_mdss*mdss,clk*const*owned,unsigned count){
	(void)owned;
	(void)count;
	return ++mdss->firmware_retire_test_attempts==1 ? EIO : 0;
}

static int mdss_drain_firmware_retire(qcom_mdss*mdss){
	uintn_t flags;
	bool pending;
	if(mdss->firmware_wq)(void)flush_delayed_work(&mdss->firmware_retire_work);
	flags=spinlock_lock_irqsave(&mdss->firmware_retire_lock);
	pending=mdss->firmware_retire_mask||
		__atomic_load_n(&mdss->firmware_retire_pending,__ATOMIC_ACQUIRE);
	spinlock_unlock_irqrestore(&mdss->firmware_retire_lock,flags);
	if(pending)return EBUSY;
	return 0;
}

static int mdss_stop_firmware_retire(qcom_mdss*mdss){
	uintn_t flags;
	bool pending;
	(void)mdss_drain_firmware_retire(mdss);
	flags=spinlock_lock_irqsave(&mdss->firmware_retire_lock);
	mdss->firmware_retire_stopping=true;
	spinlock_unlock_irqrestore(&mdss->firmware_retire_lock,flags);
	(void)cancel_delayed_work_sync(&mdss->firmware_retire_work);
	flags=spinlock_lock_irqsave(&mdss->firmware_retire_lock);
	pending=mdss->firmware_retire_mask||mdss->firmware_retire_pending;
	spinlock_unlock_irqrestore(&mdss->firmware_retire_lock,flags);
	return pending?EBUSY:0;
}

static void mdss_resume_firmware_retire(qcom_mdss*mdss){
	uintn_t flags=spinlock_lock_irqsave(&mdss->firmware_retire_lock);
	mdss->firmware_retire_stopping=false;
	if(mdss->firmware_wq&&mdss->firmware_retire_pending)
		(void)queue_delayed_work(mdss->firmware_wq,&mdss->firmware_retire_work,100);
	spinlock_unlock_irqrestore(&mdss->firmware_retire_lock,flags);
}

int qcom_mdss_firmware_retire_selftest(void){
	qcom_mdss mdss={0};
	int r,first;
	if (mdss_firmware_reset_failure_selftest())
		return EIO;
	mdss.firmware_wq=alloc_ordered_workqueue("mdss-retire-test",0);
	if(!mdss.firmware_wq)return errno?:ENOMEM;
	INIT_DELAYED_WORK(&mdss.firmware_retire_work,mdss_firmware_retire_work);
	spinlock_init(&mdss.firmware_retire_lock);
	mdss.firmware_retire_test=mdss_firmware_retire_test_attempt;
	mdss.firmware_retire_mask=BIT(0);
	mdss.firmware_retire_pending=true;
	first=mdss_drain_firmware_retire(&mdss);
	if(first!=EBUSY||mdss.firmware_retire_mask!=BIT(0)){
		(void)cancel_delayed_work_sync(&mdss.firmware_retire_work);
		destroy_workqueue(mdss.firmware_wq);
		return EIO;
	}
	(void)queue_delayed_work(mdss.firmware_wq,&mdss.firmware_retire_work,0);
	r=mdss_drain_firmware_retire(&mdss);
	if(r!=EBUSY||mdss.firmware_retire_test_attempts!=1||
	   mdss.firmware_retire_mask!=BIT(0)||
	   !__atomic_load_n(&mdss.firmware_retire_pending,__ATOMIC_ACQUIRE)){
		(void)cancel_delayed_work_sync(&mdss.firmware_retire_work);
		destroy_workqueue(mdss.firmware_wq);
		return EIO;
	}
	r=mdss_drain_firmware_retire(&mdss);
	r=first==EBUSY&&mdss.firmware_retire_test_attempts==2&&
		!__atomic_load_n(&mdss.firmware_retire_pending,__ATOMIC_ACQUIRE)&&
		!mdss.firmware_retire_mask&&mdss.firmware_wq&&!r?0:EIO;
	if(mdss.firmware_wq){
		(void)cancel_delayed_work_sync(&mdss.firmware_retire_work);
		destroy_workqueue(mdss.firmware_wq);
	}
	return r;
}

/* Client removal may re-enter a native display's flush path. */
int qcom_mdss_queue_firmware_retire(qcom_mdss*mdss,clk*const*owned,unsigned count){
	uint32_t mask=0;
	uintn_t flags;
	if(!mdss)return EINVAL;
	if (!__atomic_load_n(&mdss->firmware_scanout, __ATOMIC_ACQUIRE))
		return 0;
	flags=spinlock_lock_irqsave(&mdss->firmware_retire_lock);
	if(mdss->firmware_retire_stopping||!mdss->firmware_wq){
		int r=mdss->firmware_retire_stopping?EBUSY:ENODEV;
		spinlock_unlock_irqrestore(&mdss->firmware_retire_lock,flags);
		return r;
	}
	for(unsigned i=0;i<mdss->clock_count;i++)
		for(unsigned j=0;j<count;j++)
			if(owned[j]&&mdss->clocks[i]->hw==owned[j]->hw)mask|=BIT(i);
	mdss->firmware_retire_mask|=mask;
	__atomic_store_n(&mdss->firmware_retire_pending,true,__ATOMIC_RELEASE);
	(void)queue_delayed_work(mdss->firmware_wq,&mdss->firmware_retire_work,0);
	spinlock_unlock_irqrestore(&mdss->firmware_retire_lock,flags);
	return 0;
}

static void mdss_irq_enable(irq_data*data){
	qcom_mdss*mdss=data?data->chip_data:NULL;
	uint32_t previous;
	if(!mdss||data->hwirq>=MDSS_IRQ_LINES)return;
	previous=__atomic_fetch_or(&mdss->enabled_irqs,BIT(data->hwirq),__ATOMIC_ACQ_REL);
	/*
	 * A status left by firmware cannot be dispatched before the first child
	 * handler exists; hold the cascade masked until one is enabled.
	 */
	if(!previous&&mdss->parent_registered)irq_enable(mdss->parent_irq);
}

static void mdss_irq_disable(irq_data*data){
	qcom_mdss*mdss=data?data->chip_data:NULL;
	if(!mdss||data->hwirq>=MDSS_IRQ_LINES)return;
	__atomic_and_fetch(&mdss->enabled_irqs,~BIT(data->hwirq),__ATOMIC_RELEASE);
}

static int mdss_irq_translate(
	irq_domain*domain,const irq_fwspec*spec,uint64_t*hwirq,irq_type*type
){
	(void)domain;
	if(unlikely(!spec||!hwirq||!type||spec->param_count!=1||spec->param[0]>=MDSS_IRQ_LINES))return EINVAL;
	*hwirq=spec->param[0],*type=IRQ_TYPE_LEVEL_HIGH;
	return 0;
}

static int mdss_irq_map(irq_domain*domain,irq_data*data){
	qcom_mdss*mdss=domain?domain->host_data:NULL;
	if(unlikely(!mdss||!data||data->hwirq>=MDSS_IRQ_LINES))return EINVAL;
	data->chip=&mdss->irqchip,data->chip_data=mdss;
	return 0;
}

static const irq_domain_ops mdss_irq_domain_ops={
	.translate=mdss_irq_translate,
	.map=mdss_irq_map,
};

static bool mdss_irq_cascade(unsigned irq,void*arg){
	qcom_mdss*mdss=arg;
	uint32_t pending, masked;
	unsigned int trace;
	bool handled = false;
	if(unlikely(!mdss||!mdss->domain))return false;
	trace = qcom_display_irq_trace_begin(&mdss->irq_trace_count);
	if (trace)
		dev_dbg(mdss->dev, "mdss-irq %u irq=%u read parent status clocks=%u",
			 trace, irq, mdss->clocks_on);
	pending=mdss_read(mdss,MDSS_HW_INTR_STATUS);
	if (trace)
		dev_dbg(mdss->dev, "mdss-irq %u parent=%#x enabled=%#x", trace, pending,
			 __atomic_load_n(&mdss->enabled_irqs, __ATOMIC_ACQUIRE));
	/* MDSS cannot mask children in hardware; honour the software child mask. */
	masked = pending & ~__atomic_load_n(&mdss->enabled_irqs, __ATOMIC_ACQUIRE);
	pending &= ~masked;
	while(pending){
		unsigned bit=(unsigned)__builtin_ctz(pending);
		pending&=pending-1U;
		if (trace)
			dev_dbg(mdss->dev, "mdss-irq %u child=%u begin", trace, bit);
		handled |= irq_dispatch_domain(mdss->domain, bit, bit);
		if (trace)
			dev_dbg(mdss->dev, "mdss-irq %u child=%u end", trace, bit);
	}
	/*
	 * Claim the dedicated parent when child status has already cleared, but
	 * let the parent's storm accounting see sources only masked children hold.
	 */
	handled |= !masked;
	if (trace)
		dev_dbg(mdss->dev, "mdss-irq %u return handled=%u masked=%#x", trace,
			 handled, masked);
	return handled;
}

static int mdss_get_clocks(qcom_mdss*mdss){
	int count = of_count_phandle_with_args(
		&mdss->dev->of, "clocks", "#clock-cells"
	);
	if (count < 0)
		return count == -ENOENT ? 0 : -count;
	if((unsigned)count>ARRAY_SIZE(mdss->clocks))return E2BIG;
	for(int i=0;i<count;i++){
		mdss->clocks[i]=clk_get_index(mdss->dev,(unsigned)i);
		if(!mdss->clocks[i])return errno?:EPROBE_DEFER;
		mdss->clock_count++;
	}
	return 0;
}

static int mdss_get_paths(qcom_mdss*mdss){
	/*
	 * Keep a memory floor while MDSS is powered, as Linux dpu_runtime_resume()
	 * votes MIN_IB_BW on every path: DSI command DMA fetches through the MDP
	 * AXI port before any frame commit has voted bandwidth, and with nothing
	 * on mnoc_hf that fetch never completes (seen after a warm kexec on SM8750).
	 */
	return qcom_mdss_bus_create(mdss->dev, mdss->variant->reg_bus_bw,
				    MDSS_MIN_MDP_BW, &mdss->bus);
}

static int mdss_quiesce_firmware_panel(qcom_mdss*mdss){
	of_node display;
	gpio_desc*reset;
	fdt tree=of_node_get_fdt(&mdss->dev->of);
	int node,parent,r;
	if(unlikely(!tree))return ENODEV;
	parent=fdt_parent_offset(tree,mdss->dev->of.node);
	if(parent<0)return EINVAL;
	fdt_for_each_subnode(node,tree,parent){
		if(fdt_node_check_compatible(tree,node,"qcom,dsi-display"))continue;
		if(!fdt_getprop(tree,node,"qcom,dsi-display-active",NULL))continue;
		display=(of_node){.fdt=mdss->dev->of.fdt,.node=node};
		r=pinctrl_select_state_from_node(mdss->dev,&display,"panel_active");
		if(r&&r!=ENOENT)return r;
		errno=0,reset=gpiod_get_optional_from_node(mdss->dev,&display,"qcom,platform-reset",GPIO_ACTIVE_HIGH);
		if(!reset)return errno==ENOENT||errno==ENODEV?0:errno?:EPROBE_DEFER;
		r=gpiod_request(reset,"qcom-mdss-firmware-panel");
		if(!r)r=gpiod_direction_output(reset,false);
		gpiod_put(reset);
		if(r)return r;
		dev_dbg(mdss->dev,"held active firmware DSI panel in reset before MDSS reset");
		return 0;
	}
	return 0;
}

static int mdss_release_resources(qcom_mdss*mdss){
	int r;
	if(!mdss)return EINVAL;
	if (mdss->dpu) {
		r = qcom_dpu_queue_firmware_fallback_retire(mdss->dpu);
		if (r)
			return r;
	}
	if(mdss->pd_registered){
		if((r=power_domain_provider_unregister(&mdss->pd_provider))!=0)return r;
		mdss->pd_registered=false;
	}
	if((r=mdss_stop_firmware_retire(mdss))!=0)goto resume;
	if (mdss->firmware_scanout && mdss->dev) {
		r = qcom_mdss_retire_firmware(mdss, NULL, 0);
		if (r)
			goto resume;
	} else if (!mdss->dev) {
		__atomic_store_n(&mdss->firmware_scanout, 0, __ATOMIC_RELEASE);
	}
	if(mdss->embedded_dpu&&mdss->dpu){
		if((r=qcom_dpu_destroy_embedded(mdss->dpu))!=0)goto resume;
		mdss->dpu=NULL;
		mdss->embedded_dpu=false;
	}
	if(mdss->firmware_wq){
		destroy_workqueue(mdss->firmware_wq);
		mdss->firmware_wq=NULL;
	}
	if(mdss->parent_registered){
		r=irq_unregister_handler(
			mdss->parent_irq,mdss_irq_cascade,mdss
		);
		if(r)return r;
		mdss->parent_registered=false;
	}
	if(mdss->domain){
		if((r=irq_domain_dispose_mappings(mdss->domain))!=0)return r;
		r=irq_domain_remove(mdss->domain);
		if(r!=0&&r!=ENOENT)return r;
		mdss->domain=NULL;
	}
	/*
	 * A failed probe that kept a firmware scanout: the scanout runs on the
	 * bus vote, clocks, GDSC and core supply. Releasing any of them, even a
	 * bare put, can power it off or move a voltage, so they stay held here,
	 * untouched, for the next probe to continue with.
	 */
	if(mdss->keep_firmware_power){
		mdss->power_held=true;
		if(mdss->reset)reset_control_put(mdss->reset),mdss->reset=NULL;
		return 0;
	}
	if((r=qcom_mdss_set_bus_vote(mdss,false))!=0)return r;
	mdss_disable_clocks(mdss);
	if(mdss->gdsc){
		if(mdss->gdsc_on&&(r=power_domain_power_off(mdss->gdsc))!=0)return r;
		mdss->gdsc_on=false;
		power_domain_put(mdss->gdsc);
		mdss->gdsc=NULL;
	}
	if(mdss->core_supply){
		if(mdss->core_supply_enabled&&(r=regulator_disable(mdss->core_supply))!=0)return r;
		mdss->core_supply_enabled=false;
		regulator_put(mdss->core_supply);
		mdss->core_supply=NULL;
	}
	r = qcom_mdss_bus_destroy(&mdss->bus);
	if (r)
		return r;
	for(unsigned i=0;i<mdss->clock_count;i++)clk_put(mdss->clocks[i]);
	mdss->clock_count=0;
	if(mdss->reset)reset_control_put(mdss->reset),mdss->reset=NULL;
	return 0;
resume:
	mdss_resume_firmware_retire(mdss);
	return r;
}

/*
 * What a failed probe gives back. Once a firmware scanout was kept, now
 * or by an earlier attempt, the power it runs on stays held (see
 * mdss_release_resources()) and the next probe continues with it.
 */
static int mdss_release_failed_probe(qcom_mdss*mdss){
	int r;
	mdss->keep_firmware_power=mdss->firmware_scanout!=0||mdss->power_held;
	r=mdss_release_resources(mdss);
	mdss->keep_firmware_power=false;
	return r;
}

/*
 * Selftest: a failed probe's release with a core supply and a GDSC handle
 * the caller got and switched on, the firmware scanout kept or not; then
 * check(arg, held) runs, and what was held is released as a later remove
 * would. The handles are taken.
 */
static int mdss_acquire_power(qcom_mdss*mdss);

int qcom_mdss_failed_probe_selftest(regulator*supply,power_domain_handle*gdsc,bool kept_scanout,
	int(*check)(void*arg,bool held),void*arg){
	qcom_mdss*mdss=zalloc(sizeof(*mdss));
	int r,cleanup=0;
	if(!mdss)return ENOMEM;
	spinlock_init(&mdss->firmware_retire_lock);
	mdss->core_supply=supply;
	mdss->core_supply_enabled=supply!=NULL;
	mdss->gdsc=gdsc;
	mdss->gdsc_on=gdsc!=NULL;
	mdss->firmware_scanout=kept_scanout?BIT(1):0;
	r=mdss_release_failed_probe(mdss);
	/* the next probe continues with what is held, as qcom_mdss_probe() does */
	if(!r&&mdss->power_held)r=mdss_acquire_power(mdss);
	if(!r&&check)r=check(arg,mdss->power_held);
	if(mdss->power_held){
		/* that probe succeeds; its remove releases everything once */
		mdss->power_held=false;
		cleanup=mdss_release_resources(mdss);
	}
	free(mdss);
	return r?:cleanup;
}

static int mdss_firmware_retire_test_fail(qcom_mdss*mdss,clk*const*owned,unsigned count){
	(void)owned;
	(void)count;
	mdss->firmware_retire_test_attempts++;
	return EIO;
}

static int mdss_firmware_retire_test_shutdown(qcom_mdss*mdss,clk*const*owned,unsigned count){
	uintn_t flags;
	(void)owned;
	(void)count;
	mdss->firmware_retire_test_attempts++;
	flags=spinlock_lock_irqsave(&mdss->firmware_retire_lock);
	mdss->firmware_retire_stopping=true;
	spinlock_unlock_irqrestore(&mdss->firmware_retire_lock,flags);
	return EIO;
}

#ifdef CONFIG_FULL_SELFTEST
typedef struct mdss_firmware_fb_test {
	uint64_t tree_storage[512];
	fdt tree;
	uint8_t pixels[PAGE_SIZE];
	device *fb;
	qcom_mdss mdss;
	device mdss_dev;
	reset_controller reset;
	reset_control reset_control;
	qcom_dpu *dpu;
	uint8_t *dpu_base;
} mdss_firmware_fb_test;

static int mdss_firmware_test_reset(reset_controller *controller, uint32_t id)
{
	(void)controller;
	(void)id;
	return 0;
}

static const reset_controller_ops mdss_firmware_test_reset_ops = {
	.assert_reset = mdss_firmware_test_reset,
	.deassert_reset = mdss_firmware_test_reset,
};

static int mdss_firmware_test_fb_register(mdss_firmware_fb_test *test)
{
	const driver *driver = driver_find_by_id("simplefb");
	device_mem *memory;
	int node, r;

	if (!driver || fdt_create_empty_tree(test->tree_storage, sizeof(test->tree_storage)))
		return EIO;
	test->tree = test->tree_storage;
	node = fdt_add_subnode(test->tree, 0, "framebuffer@0");
	if (node < 0 || fdt_setprop_string(test->tree, node, "compatible", "simple-framebuffer") ||
	    fdt_setprop_u32(test->tree, node, "width", 4) ||
	    fdt_setprop_u32(test->tree, node, "height", 4) ||
	    fdt_setprop_u32(test->tree, node, "stride", 16) ||
	    fdt_setprop_string(test->tree, node, "format", "a8r8g8b8"))
		return EIO;
	test->fb = device_create_by_driver(driver);
	if (!test->fb)
		return errno ?: ENOMEM;
	strlcpy(test->fb->id, "simplefb-fallback-selftest", sizeof(test->fb->id));
	test->fb->of = (of_node) { .fdt = &test->tree, .node = node };
	memory = zalloc(sizeof(*memory));
	if (!memory)
		return ENOMEM;
	memory->base = (uintptr_t)test->pixels;
	memory->real = 0x90000000;
	memory->length = sizeof(test->pixels);
	test->fb->res = memory;
	r = device_register(drv_system, test->fb);
	if (!r)
		r = driver_call_probe(test->fb);
	return r;
}

static void mdss_firmware_test_fb_dispose(mdss_firmware_fb_test *test)
{
	device *fb = test->fb;

	if (!fb)
		return;
	if (fb->parent || fb->unregistering)
		(void)device_unregister(fb);
	if (fb->parent || fb->unregistering)
		return;
	device_mem_free_all(fb);
	free(fb->data);
	free(fb);
	test->fb = NULL;
}

static int mdss_firmware_fallback_test(bool fail_enable, bool fail_flush,
				       bool dpu_unbind, bool mdss_unbind)
{
	static const display_timing mode = {
		.clock_khz = 10000,
		.hdisplay = 100, .hsync_start = 110, .hsync_end = 120, .htotal = 130,
		.vdisplay = 200, .vsync_start = 210, .vsync_end = 220, .vtotal = 230,
	};
	mdss_firmware_fb_test *test = zalloc(sizeof(*test));
	qcom_dpu_pipe *pipe;
	int r = EIO;

	if (!test)
		return ENOMEM;
	display_firmware_framebuffers_test_reset();
	strlcpy(test->mdss_dev.id, "mdss-fallback-selftest", sizeof(test->mdss_dev.id));
	spinlock_init(&test->mdss_dev.lock);
	r = mdss_firmware_test_fb_register(test);
	if (r)
		goto out;
	test->mdss.dev = &test->mdss_dev;
	test->mdss.firmware_scanout = BIT(0);
	mutex_init(&test->mdss.firmware_lock, "mdss-fallback-test");
	INIT_DELAYED_WORK(&test->mdss.firmware_retire_work, mdss_firmware_retire_work);
	spinlock_init(&test->mdss.firmware_retire_lock);
	test->mdss.firmware_wq = alloc_ordered_workqueue("mdss-fallback-test", 0);
	if (!test->mdss.firmware_wq) {
		r = errno ?: ENOMEM;
		goto out;
	}
	test->reset = (reset_controller) {
		.ops = &mdss_firmware_test_reset_ops,
		.count = 1,
		.registered = true,
	};
	test->reset_control = (reset_control) { .controller = &test->reset };
	test->mdss.reset = &test->reset_control;
	test->dpu = zalloc(sizeof(*test->dpu));
	if (!test->dpu) {
		r = ENOMEM;
		goto out;
	}
	test->dpu->variant = &dpu_v4_0_sdm845;
	test->dpu->mdss = &test->mdss;
	test->dpu->dev = &test->mdss_dev;
	test->dpu_base = zalloc(test->dpu->variant->maximum_offset + 4U);
	if (!test->dpu_base) {
		r = ENOMEM;
		goto out;
	}
	test->dpu->base = test->dpu_base;
	spinlock_init(&test->dpu->irq_lock);
	for (unsigned int i = 0; i < test->dpu->variant->pipe_count; i++)
		test->dpu->pipes[i].dpu = test->dpu;
	pipe = &test->dpu->pipes[0];
	pipe->bound = true;
	pipe->video_mode = true;
	pipe->intf_type = QCOM_DPU_INTF_DSI;
	pipe->intf_id = 1;
	pipe->crtc.private = pipe;
	pipe->crtc.ops = &dpu_crtc_ops;
	completion_init(&pipe->frame_done, "mdss-fallback-frame");
	r = qcom_mdss_register_dpu(&test->mdss, test->dpu);
	if (r)
		goto out;
	r = qcom_dpu_prepare_firmware(&pipe->crtc, &mode, false);
	if (r)
		goto out;
	if (!pipe->firmware_fallback || !test->mdss.firmware_quiesced) {
		r = EIO;
		goto out;
	}
	test->mdss.reset = NULL;
	if (fail_enable) {
		test->dpu->fetch_required = true;
		r = pipe->crtc.ops->atomic_enable(&pipe->crtc, &mode);
		if (r != ENODEV || pipe->firmware_fallback) {
			r = EIO;
			goto out;
		}
	} else if (fail_flush) {
		r = pipe->crtc.ops->atomic_enable(&pipe->crtc, &mode);
		if (r) {
			r = EIO;
			goto out;
		}
		pipe->staged_valid = true;
		pipe->staged_slot = 1;
		pipe->staged_size = sizeof(test->pixels);
		r = pipe->crtc.ops->atomic_flush(&pipe->crtc);
		if (r != ETIMEDOUT || pipe->firmware_fallback) {
			r = EIO;
			goto out;
		}
		pipe->mode_on = false;
		pipe->frame_pending = false;
		pipe->staged_valid = false;
	} else if (dpu_unbind) {
		r = qcom_dpu_destroy_embedded(test->dpu);
		if (r)
			goto out;
		test->dpu = NULL;
	} else if (mdss_unbind) {
		r = mdss_release_resources(&test->mdss);
		if (r || pipe->firmware_fallback || test->mdss.firmware_scanout) {
			r = EIO;
			goto out;
		}
	}
	if (test->mdss.firmware_wq) {
		r = mdss_drain_firmware_retire(&test->mdss);
		if (r)
			goto out;
	}
	if (device_find_by_driver_id("simplefb") || !display_firmware_framebuffers_retired() ||
	    test->mdss.firmware_scanout) {
		r = EIO;
		goto out;
	}
	r = 0;
out:
	if (test->dpu) {
		for (unsigned int i = 0; i < test->dpu->variant->pipe_count; i++) {
			test->dpu->pipes[i].mode_on = false;
			test->dpu->pipes[i].frame_pending = false;
			test->dpu->pipes[i].staged_valid = false;
		}
		(void)qcom_dpu_destroy_embedded(test->dpu);
	}
	if (test->mdss.firmware_wq)
		(void)mdss_release_resources(&test->mdss);
	if (test->fb && test->fb->parent)
		(void)display_remove_firmware_framebuffers(&test->mdss_dev);
	mdss_firmware_test_fb_dispose(test);
	free(test->dpu_base);
	free(test);
	return r;
}

int qcom_mdss_firmware_fallback_enable_selftest(void)
{
	return mdss_firmware_fallback_test(true, false, false, false);
}

int qcom_mdss_firmware_fallback_flush_selftest(void)
{
	return mdss_firmware_fallback_test(false, true, false, false);
}

int qcom_mdss_firmware_fallback_unbind_selftest(void)
{
	return mdss_firmware_fallback_test(false, false, true, false);
}

int qcom_mdss_firmware_fallback_mdss_unbind_selftest(void)
{
	return mdss_firmware_fallback_test(false, false, false, true);
}
#endif

int qcom_mdss_firmware_retire_teardown_selftest(void){
	qcom_mdss mdss={0};
	int r=EIO;
	mdss.firmware_wq=alloc_ordered_workqueue("mdss-stop-test",0);
	if(!mdss.firmware_wq)return errno?:ENOMEM;
	INIT_DELAYED_WORK(&mdss.firmware_retire_work,mdss_firmware_retire_work);
	spinlock_init(&mdss.firmware_retire_lock);
	mdss.firmware_retire_test=mdss_firmware_retire_test_fail;
	mdss.firmware_retire_mask=BIT(0);
	mdss.firmware_scanout=BIT(0);
	mdss.firmware_retire_pending=true;
	(void)queue_delayed_work(mdss.firmware_wq,&mdss.firmware_retire_work,0);
	if(mdss_stop_firmware_retire(&mdss)!=EBUSY||
	   !mdss.firmware_retire_stopping||!mdss.firmware_retire_pending||
	   mdss.firmware_retire_mask!=BIT(0)||
	   delayed_work_pending(&mdss.firmware_retire_work))goto out;
	if(qcom_mdss_queue_firmware_retire(&mdss,NULL,0)!=EBUSY||
	   delayed_work_pending(&mdss.firmware_retire_work))goto out;
	mdss.firmware_retire_test=mdss_firmware_retire_test_shutdown;
	mdss_resume_firmware_retire(&mdss);
	if(mdss_drain_firmware_retire(&mdss)!=EBUSY||
	   !mdss.firmware_retire_stopping||
	   delayed_work_pending(&mdss.firmware_retire_work))goto out;
	mdss.firmware_retire_test=mdss_firmware_retire_test_fail;
	if(mdss_release_resources(&mdss)!=EBUSY||!mdss.firmware_wq||
	   mdss.firmware_retire_stopping||!mdss.firmware_retire_pending||
	   mdss.firmware_retire_mask!=BIT(0))goto out;
	if(mdss_stop_firmware_retire(&mdss)!=EBUSY)goto out;
	mdss.firmware_retire_test=mdss_firmware_retire_test_attempt;
	mdss_resume_firmware_retire(&mdss);
	if(mdss_release_resources(&mdss)||mdss.firmware_wq||
	   !mdss.firmware_retire_stopping||mdss.firmware_retire_pending||
	   mdss.firmware_retire_mask||
	   delayed_work_pending(&mdss.firmware_retire_work))goto out;
	r=0;
out:
	if(mdss.firmware_wq){
		(void)mdss_stop_firmware_retire(&mdss);
		destroy_workqueue(mdss.firmware_wq);
	}
	return r;
}

/* Downstream SDE names its core supply in the first platform supply entry. */
static const char*mdss_downstream_supply_name(device*dev){
	fdt tree=of_node_get_fdt(&dev->of);
	const char*name;
	int entries,node,length;
	if(!tree||(entries=fdt_subnode_offset(tree,dev->of.node,"qcom,platform-supply-entries"))<0)return NULL;
	fdt_for_each_subnode(node,tree,entries)
		if((name=fdt_getprop(tree,node,"qcom,supply-name",&length))&&length>1&&!name[length-1])return name;
	return NULL;
}

/*
 * Downstream SDE without UEFI scanout (kexec): sde-kms lists neither the MDSS
 * GDSC nor the MDP core clock, both sit on the qcom,sde-cesta node that the
 * CRM driver owns on Android. Power the GDSC and run the MDP core clock at the
 * CESTA rate so the MDSS and DSI registers answer from a cold start.
 */
static int mdss_get_downstream_core(qcom_mdss*mdss){
	device*dev=mdss->dev;
	fdt tree=of_node_get_fdt(&dev->of);
	of_node cesta;
	uint32_t rate=0;
	clk*core;
	int node,index,r;
	if(!tree)return 0;
	node=fdt_node_offset_by_compatible(tree,-1,"qcom,sde-cesta");
	if(node<0)return 0;
	cesta=(of_node){.fdt=dev->of.fdt,.node=node};
	if(!fdt_getprop(tree,dev->of.node,"power-domains",NULL)&&
	   fdt_getprop(tree,node,"power-domains",NULL)){
		mdss->gdsc=power_domain_get_index_from_node(dev,&cesta,0);
		if(!mdss->gdsc)return errno?:EPROBE_DEFER;
		if((r=power_domain_power_on(mdss->gdsc))!=0)return r;
		mdss->gdsc_on=true;
	}
	index=fdt_stringlist_search(tree,node,"clock-names","branch_clk");
	if(index<0)return 0;
	if(mdss->clock_count>=ARRAY_SIZE(mdss->clocks))return E2BIG;
	core=clk_get_index_from_node(dev,&cesta,(unsigned)index);
	if(!core)return errno?:EPROBE_DEFER;
	mdss->clocks[mdss->clock_count++]=core;
	if(!of_read_u32_index(&cesta,"clock-rate",index,&rate)&&rate&&
	   (r=clk_set_rate(core,rate))!=0)
		dev_warn(dev,"MDP core clock %u Hz: %s",rate,strerror(r));
	dev_dbg(dev,"MDSS GDSC %s, MDP core clock %llu Hz",
		 mdss->gdsc_on?"on":"not listed",(unsigned long long)clk_get_rate(core));
	return 0;
}

/*
 * Whether the IOMMUs a node names are up. One that has a driver but has
 * not probed yet makes the caller wait; a disabled one, one without a
 * driver, and one that failed do not, as nothing would bring them up.
 */
static int mdss_iommus_ready(device*dev,fdt tree,int node){
	of_node owner={.fdt=dev->of.fdt,.node=node};
	of_phandle_args args;
	int count;
	if(node<0||!fdt_is_enabled(tree,node))return 0;
	if(!fdt_getprop(tree,node,"iommus",NULL))return 0;
	/* a present list must parse whole: a bad or dangling entry fails before any hardware change */
	count=of_count_phandle_with_args(&owner,"iommus","#iommu-cells");
	/* an empty list is malformed too, as the IOMMU core treats it */
	if(count<=0)return count?-count:EINVAL;
	for(int i=0;i<count;i++){
		of_match*match=NULL;
		device*provider;
		int r=of_parse_phandle_with_args(&owner,"iommus","#iommu-cells",i,&args);
		if(r)return r;
		if(!fdt_is_enabled(tree,args.node.node))continue;
		if(!driver_find_by_node(tree,args.node.node,&match))continue;
		provider=device_find_by_node(tree,args.node.node);
		if(provider&&(provider->status==DEVICE_STARTED||provider->status==DEVICE_FAILED))continue;
		device_defer_supplier(dev,&args.node,"iommu");
		return EPROBE_DEFER;
	}
	return 0;
}

/*
 * As Linux's driver core holds back a device whose IOMMU has not probed:
 * the DPU's DMA goes through the IOMMU named by the MDSS node, one of its
 * children or, downstream, the SDE DMA context it borrows. Wait for each
 * before the first hardware change, since undoing that change on a later
 * defer would cut a firmware scanout off its clocks, votes and power.
 */
static int mdss_iommu_suppliers_ready(device*dev){
	fdt tree=of_node_get_fdt(&dev->of);
	int node,r;
	if(!tree)return 0;
	if((r=mdss_iommus_ready(dev,tree,dev->of.node))!=0)return r;
	fdt_for_each_subnode(node,tree,dev->of.node)
		if((r=mdss_iommus_ready(dev,tree,node))!=0)return r;
	if(!of_is_compatible(&dev->of,"qcom,sde-kms"))return 0;
	for(node=fdt_node_offset_by_compatible(tree,-1,"qcom,smmu_sde_unsec");node>=0;
	    node=fdt_node_offset_by_compatible(tree,node,"qcom,smmu_sde_unsec"))
		if((r=mdss_iommus_ready(dev,tree,node))!=0)return r;
	return 0;
}

/*
 * The power a probe needs: clocks, interconnect paths and, for an embedded
 * DPU, the core supply with its GDSC and core clock. An earlier attempt that
 * kept a firmware scanout still holds them, and this one continues with them.
 */
static int mdss_acquire_power(qcom_mdss*mdss){
	device*dev=mdss->dev;
	int r;
	if(mdss->power_held)return 0;
	if((r=mdss_get_clocks(mdss))!=0)return r;
	if((r=mdss_get_paths(mdss))!=0)return r;
	if(mdss->variant->embedded_dpu){
		const char*name=mdss_downstream_supply_name(dev);

		mdss->core_supply=name?regulator_get(dev,name):regulator_get_optional(dev,"sde-vdd");
		if(!mdss->core_supply&&(name||errno!=ENODEV)){
			r=errno?:EPROBE_DEFER;
			return r;
		}
	}
	if(mdss->core_supply){
		/* Only supplies with voltage selectors support level voting. */
		if(regulator_count_voltages(mdss->core_supply)>0){
			int voltage=regulator_get_voltage(mdss->core_supply);

			if(voltage<=0){r=voltage?:EINVAL;return r;}
			r=regulator_set_voltage(mdss->core_supply,voltage,INT_MAX);
			if(r)return r;
		}
		if((r=regulator_enable(mdss->core_supply))!=0)return r;
		mdss->core_supply_enabled=true;
		if((r=mdss_get_downstream_core(mdss))!=0)return r;
	}
	return 0;
}

static int qcom_mdss_probe(device*dev){
	qcom_mdss*mdss;
	device_mem*mdp;
	irq_data*parent_data;
	irq_domain*parent_domain;
	device*context;
	uint32_t dpu_offset=0x1000U;
	uint32_t domain_cells;
	irq_type type;
	unsigned irq,parent_irq;
	int r;
	if(unlikely(!dev||!(mdss=dev->data)||!dev->of.match))return ENODEV;
	mdss->variant=dev->of.match->data;
	if(unlikely(!mdss->variant||!dev->res||dev->res->length<MDSS_UBWC_PREDICTION+sizeof(uint32_t)))return ENODEV;
	if((r=mdss_iommu_suppliers_ready(dev))!=0)return r;
	mdss->dev=dev,mdss->base=(uint8_t*)(uintptr_t)dev->res->base;
	mutex_init(&mdss->firmware_lock,"mdss-firmware");
	INIT_DELAYED_WORK(&mdss->firmware_retire_work,mdss_firmware_retire_work);
	spinlock_init(&mdss->firmware_retire_lock);
	mdss->firmware_retire_mask=0;
	mdss->firmware_retire_pending=false;
	mdss->firmware_retire_stopping=false;
	__atomic_store_n(&mdss->firmware_quiesced, false, __ATOMIC_RELEASE);
	mdss->firmware_scanout = 0;
	if((r=display_pipeline_init(&mdss->pipeline,dev,"qcom-mdss"))!=0)return r;
	if((r=mdss_acquire_power(mdss))!=0)goto fail;
	mdss->reset=reset_control_get_optional(dev,NULL);
	if(!mdss->reset&&errno){
		r=errno;
		goto fail;
	}
	mdp=dev->res;
	if(mdss->variant->embedded_dpu){
		if(of_read_u32(&dev->of,"qcom,sde-off",&dpu_offset))dpu_offset=0x1000U;
		if(mdp->length>SIZE_MAX||dpu_offset>=mdp->length){
			r=ERANGE;
			goto fail;
		}
	}
	/* The DPU registers answer only with the MDSS clocks on. */
	if((r=qcom_mdss_set_bus_vote(mdss,true))!=0)goto fail;
	if((r=mdss_enable_clocks(mdss))!=0)goto fail;
	if(!mdss->variant->embedded_dpu)
		mdss->firmware_scanout=qcom_dpu_firmware_scanout(dev);
	else
		mdss->firmware_scanout=qcom_dpu_embedded_firmware_scanout(
			dev,(uintptr_t)mdp->base+dpu_offset,(size_t)mdp->length-dpu_offset,mdss_read(mdss,MDSS_HW_VERSION)
		);
	context = mdss_display_context(dev);
	if (mdss->firmware_scanout &&
	    (r = mdss_settle_firmware_fetch(mdss, context,
					    mdss_stop_translated_fetch(mdss, context, mdp, dpu_offset))) != 0)
		goto fail;
	/*
	 * As qcdxkm keeps the display UEFI left running: no panel reset and no
	 * MDSS reset, the native output takes over the scanout as it is.
	 */
	if(mdss->firmware_scanout){
		mdss->firmware_wq=alloc_ordered_workqueue("mdss-firmware-retire",0);
		if(!mdss->firmware_wq){r=errno?:ENOMEM;goto fail;}
		dev_dbg(dev,"keeping the firmware's scanout on interfaces %#x",mdss->firmware_scanout);
	}else if((r=mdss_quiesce_firmware_panel(mdss))!=0)goto fail;
	/*
	 * Sun's downstream SDE has no core reset in DT. The previous OS can
	 * leave a retained command pipeline even with no active scanout.
	 * Drop the boot hold only after quiescing the panel, then let the
	 * domain provider discard that state before the first CTL flush.
	 */
	if(!mdss->reset&&!mdss->firmware_scanout&&mdss->gdsc_on){
		power_domain*domain=mdss->gdsc->domain;
		device*provider=domain->provider->dev;

		if(provider&&domain->id==0&&of_is_compatible(&provider->of,"qcom,sun-dispcc")){
			mdss_disable_clocks(mdss);
			power_domain_boot_handoff_complete(dev);
			if((r=power_domain_power_off(mdss->gdsc))!=0)goto fail;
			mdss->gdsc_on=false;
			if((r=power_domain_power_on(mdss->gdsc))!=0)goto fail;
			mdss->gdsc_on=true;
			dev_dbg(dev,"cycled MDSS core domain for cold SDE takeover");
		}
	}
	if(mdss->reset&&!mdss->firmware_scanout){
		/* The reset stops any firmware scanout; drop the boot framebuffer that relies on it. */
		if((r=display_remove_firmware_framebuffers(dev))!=0)goto fail;
		if((r=reset_control_assert(mdss->reset))!=0)goto fail;
		usleep(20000);
		if((r=reset_control_deassert(mdss->reset))!=0)goto fail;
		__atomic_store_n(&mdss->firmware_quiesced, true, __ATOMIC_RELEASE);
	}
	/* Stopped, reset or never translated: the display context may attach. */
	mdss_record_context(context, false);
	if((r=qcom_mdss_set_bus_vote(mdss,true))!=0)goto fail;
	if((r=mdss_enable_clocks(mdss))!=0)goto fail;
	if((r=of_irq_get(&dev->of,0,&irq,&type))!=0)goto fail;
	if(!(parent_data=irq_get_data(irq))||!(parent_domain=parent_data->domain)){
		r=EPROBE_DEFER;goto fail;
	}
	mdss->irqchip=(irq_chip){
		.name="qcom-mdss",
		.data=mdss,
		.enable=mdss_irq_enable,
		.disable=mdss_irq_disable,
	};
	mdss->domain=irq_domain_create(
		"qcom-mdss",of_node_get_fdt(&dev->of),dev->of.node,
		MDSS_IRQ_LINES,&mdss->irqchip,&mdss_irq_domain_ops,mdss,
		parent_domain,0
	);
	if(!mdss->domain){
		r=errno?:ENOMEM;
		goto fail;
	}
	if((r=irq_domain_create_mappings(mdss->domain,0,MDSS_IRQ_LINES))!=0)
		goto fail;
	if((r=irq_register(irq,mdss_irq_cascade,mdss,"qcom-mdss"))!=0)
		goto fail;
	mdss->parent_irq=irq,mdss->parent_registered=true;
	parent_irq=irq;
	if(type!=IRQ_TYPE_NONE)(void)irq_set_type(parent_irq,type);
	/*
	 * The cascade stays masked here: mdss_irq_enable() unmasks it with the
	 * first child handler that can claim the interrupt.
	 */
	if(mdss->variant->embedded_dpu){
		irq=irq_find_mapping(mdss->domain,0);
		if(!irq){
			r=ENOENT;
			goto fail;
		}
		r=qcom_dpu_create_embedded(
			mdss,dev,(uintptr_t)mdp->base+dpu_offset,(size_t)mdp->length-dpu_offset,irq,mdss_read(mdss,MDSS_HW_VERSION),
			&mdss->dpu
		);
		if(r)goto fail;
		mdss->embedded_dpu=true;
	}
	if(!of_read_u32(&dev->of,"#power-domain-cells",&domain_cells)){
		mdss->pm_domain=(power_domain){
			.name="mdss",.id=0,.flags=POWER_DOMAIN_ALWAYS_ON,
		};
		mdss->pm_domains[0]=&mdss->pm_domain;
		mdss->pd_provider=(power_domain_provider){
			.dev=dev,.domains=mdss->pm_domains,.num_domains=1,
			.power_domain_cells=(unsigned)domain_cells,
			.of_fdt=of_node_get_fdt(&dev->of),.of_node=dev->of.node,
			.of_node_valid=true,
		};
		if((r=power_domain_provider_register(&mdss->pd_provider))!=0)goto fail;
		mdss->pd_registered=true;
	}
	dev_info(
		dev,"%s MDSS v%u.%u on IRQ %u",mdss->variant->name,
		mdss_read(mdss,MDSS_HW_VERSION)>>28,(mdss_read(mdss,MDSS_HW_VERSION)>>16)&0xfffU,irq
	);
	mdss->power_held=false;
	return 0;
fail:
	{
		int cleanup=mdss_release_failed_probe(mdss);
		if(cleanup){
			dev->remove_pending=true;
			return cleanup;
		}
	}
	return r;
}

static int qcom_mdss_remove(device*dev){
	qcom_mdss*mdss=dev?dev->data:NULL;
	if(!mdss)return EINVAL;
	if(mdss->pipeline.output_count||mdss->pipeline.encoder_count||(!mdss->embedded_dpu&&mdss->dpu))
		return EBUSY;
	return mdss_release_resources(mdss);
}

static const qcom_mdss_variant mdss_57k={.reg_bus_bw=57000,.name="57k"};
static const qcom_mdss_variant mdss_sm8750 = {
	.reg_bus_bw = 57000, .name = "SM8750", .dynamic_perf = true,
};
static const qcom_mdss_variant mdss_74k={.reg_bus_bw=74000,.name="74k"};
static const qcom_mdss_variant mdss_76k8={.reg_bus_bw=76800,.name="76.8k"};
static const qcom_mdss_variant mdss_153k6={.reg_bus_bw=153600,.name="153.6k"};
static const qcom_mdss_variant mdss_downstream={.reg_bus_bw=76800,.name="Downstream SDE",.embedded_dpu=true};

/* Keep this table in lock-step with Linux drivers/gpu/drm/msm/msm_mdss.c. */
#endif
static const of_match qcom_mdss_of_match[]={
	OF_MATCH("qcom,sde-kms",&mdss_downstream),
	OF_MATCH("qcom,mdss",&mdss_153k6),
	OF_MATCH("qcom,eliza-mdss",&mdss_57k),
	OF_MATCH("qcom,glymur-mdss",&mdss_57k),
	OF_MATCH("qcom,kaanapali-mdss",&mdss_57k),
	OF_MATCH("qcom,msm8998-mdss",&mdss_76k8),
	OF_MATCH("qcom,qcm2290-mdss",&mdss_76k8),
	OF_MATCH("qcom,qcs8300-mdss",&mdss_74k),
	OF_MATCH("qcom,sa8775p-mdss",&mdss_74k),
	OF_MATCH("qcom,sar2130p-mdss",&mdss_74k),
	OF_MATCH("qcom,sdm670-mdss",&mdss_76k8),
	OF_MATCH("qcom,sdm845-mdss",&mdss_76k8),
	OF_MATCH("qcom,sc7180-mdss",&mdss_76k8),
	OF_MATCH("qcom,sc7280-mdss",&mdss_74k),
	OF_MATCH("qcom,sc8180x-mdss",&mdss_76k8),
	OF_MATCH("qcom,sc8280xp-mdss",&mdss_76k8),
	OF_MATCH("qcom,sm6115-mdss",&mdss_76k8),
	OF_MATCH("qcom,sm6125-mdss",&mdss_76k8),
	OF_MATCH("qcom,sm6150-mdss",&mdss_76k8),
	OF_MATCH("qcom,sm6350-mdss",&mdss_76k8),
	OF_MATCH("qcom,sm6375-mdss",&mdss_76k8),
	OF_MATCH("qcom,sm7150-mdss",&mdss_76k8),
	OF_MATCH("qcom,sm8150-mdss",&mdss_76k8),
	OF_MATCH("qcom,sm8250-mdss",&mdss_76k8),
	OF_MATCH("qcom,sm8350-mdss",&mdss_74k),
	OF_MATCH("qcom,sm8450-mdss",&mdss_74k),
	OF_MATCH("qcom,sm8550-mdss",&mdss_57k),
	OF_MATCH("qcom,sm8650-mdss",&mdss_57k),
	OF_MATCH("qcom,sm8750-mdss",&mdss_sm8750),
	OF_MATCH("qcom,x1e80100-mdss",&mdss_153k6),
	{NULL,NULL},
};

#ifdef ACPI_DT_HOST
ACPI_DRIVER_HOST(qcom_mdss_acpi,qcom_mdss_of_match,false);
#else
extern const struct driver_acpi_ops qcom_mdss_acpi;

static driver qcom_mdss_driver={
	.acpi=&qcom_mdss_acpi,
	.id="qcom-mdss",
	.name="Qualcomm Mobile Display Subsystem",
	.type=DRIVER_INTC,
	.data_size=sizeof(qcom_mdss),
	.probe=qcom_mdss_probe,
	.remove=qcom_mdss_remove,
	.of=(of_match*)qcom_mdss_of_match,
	.features={
		.mmio=true,
		.translatable=true,
		.irq=true,
	},
};

#ifdef CONFIG_FULL_SELFTEST
/*
 * The takeover of a firmware scanout and the display context's attach: the
 * context waits for its MDSS, never attaches while a scanout may read
 * through the firmware's tables, and a scanout through untranslated tables
 * (UEFI) is left alone without touching a register.
 */
int qcom_mdss_fetch_takeover_selftest(void)
{
	static uint64_t storage[64];
	fdt tree = storage;
	device mdss_dev = { 0 }, context = { 0 };
	reset_control reset = { 0 };
	qcom_mdss mdss = { 0 };
	int node, r = EIO;

	if (fdt_create_empty_tree(tree, sizeof(storage)) || (node = fdt_add_subnode(tree, 0, "mdss")) < 0 ||
	    fdt_setprop_string(tree, node, "compatible", "qcom,mdss") ||
	    (node = fdt_add_subnode(tree, node, "context")) < 0 ||
	    fdt_setprop_string(tree, node, "compatible", "qcom,smmu_sde_unsec"))
		return EIO;
	mdss_dev.of = (of_node){ .fdt = &tree, .node = fdt_path_offset(tree, "/mdss") };
	mdss_dev.driver = &qcom_mdss_driver;
	context.of = (of_node){ .fdt = &tree, .node = node };
	context.parent = &mdss_dev;
	strlcpy(context.id, "mdss-test-context", sizeof(context.id));
	mdss.dev = &mdss_dev;
	mdss_dev.status = DEVICE_PROBING;
	if (qcom_mdss_display_context_state(&context) != EPROBE_DEFER)
		goto out;
	/* started without a decision for this context: it never attaches */
	mdss_dev.status = DEVICE_STARTED;
	if (qcom_mdss_display_context_state(&context) != ENODEV)
		goto out;
	/* failed before deciding: never attaches, and never waits forever */
	mdss_dev.status = DEVICE_FAILED;
	if (qcom_mdss_display_context_state(&context) != ENODEV)
		goto out;
	/* no iommus: nothing translated, no register touched (mdp is NULL) */
	mdss.firmware_scanout = BIT(1);
	if (mdss_stop_translated_fetch(&mdss, &context, NULL, 0) || mdss.firmware_scanout != BIT(1))
		goto out;
	if (mdss_settle_firmware_fetch(&mdss, &context, 0) || mdss.firmware_scanout != BIT(1))
		goto out;
	if (mdss_settle_firmware_fetch(&mdss, &context, EPROBE_DEFER) != EPROBE_DEFER)
		goto out;
	/* unconfirmed with an MDSS reset: a cold start instead */
	mdss.reset = &reset;
	if (mdss_settle_firmware_fetch(&mdss, &context, ETIMEDOUT) || mdss.firmware_scanout)
		goto out;
	mdss_record_context(&context, false);
	if (qcom_mdss_display_context_state(&context))
		goto out;
	/* unconfirmed without one: the probe fails and the context is refused */
	mdss.reset = NULL;
	mdss.firmware_scanout = BIT(1);
	mdss_dev.status = DEVICE_STARTED;
	if (mdss_settle_firmware_fetch(&mdss, &context, ETIMEDOUT) != EIO ||
	    qcom_mdss_display_context_state(&context) != ENODEV)
		goto out;
	/* no MDSS for it: nothing will drive it */
	context.parent = NULL;
	{
		device lone = context;

		lone.of.node = fdt_path_offset(tree, "/mdss");
		if (qcom_mdss_display_context_state(&lone))
			goto out;
	}
	r = 0;
out:
	{
		uintn_t flags = spinlock_lock_irqsave(&ready_contexts_lock);

		for (unsigned int i = 0; i < MDSS_READY_CONTEXTS; i++)
			if (ready_contexts[i].fdt == context.of.fdt)
				ready_contexts[i] = (typeof(ready_contexts[i])){ 0 };
		spinlock_unlock_irqrestore(&ready_contexts_lock, flags);
	}
	return r;
}
#endif

REGISTER_DRIVER(qcom_mdss_driver);
#endif
