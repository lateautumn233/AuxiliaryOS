/* SPDX-License-Identifier: LGPL-3.0-or-later */
/* Novatek VIS display co-processor Analog Bypass bridge support. */

#define TAG "novatek-vis"
#include "novatek-vis.h"
#include <defines.h>
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <libfdt.h>
#include <kernel/core/driver.h>
#include <kernel/core/fdt.h>
#include <kernel/core/initdata.h>
#include <kernel/core/kernel.h>
#include <kernel/core/log.h>
#include <kernel/core/of.h>
#include <kernel/core/of-match.h>
#include <kernel/connections/gpio.h>
#include <kernel/connections/pinctrl.h>
#include <kernel/connections/spi.h>
#include <kernel/soc/clock.h>

enum novatek_vis_state {
	NOVATEK_VIS_PENDING = 0,
	NOVATEK_VIS_READY = 1,
	NOVATEK_VIS_FAILED = 2,
};

enum novatek_vis_gpio {
	VIS_GPIO_VSEL,
	VIS_GPIO_ALWAYS08,
	VIS_GPIO_ALWAYS18,
	VIS_GPIO_RESET_N,
	VIS_GPIO_XTAL_EN,
	VIS_GPIO_COUNT,
};

struct vis_gpio_spec {
	const char *prop;
	const char *label;
};

static const struct vis_gpio_spec vis_gpio_specs[VIS_GPIO_COUNT] = {
	[VIS_GPIO_VSEL]     = { "nvt,vsel",     "novatek-vis-vsel" },
	[VIS_GPIO_ALWAYS08] = { "nvt,always08", "novatek-vis-0p8" },
	[VIS_GPIO_ALWAYS18] = { "nvt,always18", "novatek-vis-1p8" },
	[VIS_GPIO_RESET_N]  = { "nvt,resetN",   "novatek-vis-reset" },
	[VIS_GPIO_XTAL_EN]  = { "nvt,xtalEN",   "novatek-vis-xtal" },
};

typedef struct novatek_vis {
	spi_device *spi;
	device *dev;
	clk *mclk;
	gpio_desc *gpios[VIS_GPIO_COUNT];
} novatek_vis;

static int novatek_vis_state = NOVATEK_VIS_PENDING;

bool novatek_vis_display_ready(fdt tree)
{
	bool has_vis = false;

	if (!tree)
		return true;
	for (int node = fdt_node_offset_by_compatible(tree, -1, "novatek,vis-display");
	     node >= 0;
	     node = fdt_node_offset_by_compatible(tree, node, "novatek,vis-display")) {
		int parent;

		if (!fdt_is_enabled(tree, node))
			continue;
		/* Ignore VIS nodes whose parent SPI controller is disabled. */
		parent = fdt_parent_offset(tree, node);
		if (parent >= 0 && !fdt_is_enabled(tree, parent))
			continue;
		has_vis = true;
		break;
	}
	if (!has_vis)
		return true;
	return __atomic_load_n(&novatek_vis_state, __ATOMIC_ACQUIRE) != NOVATEK_VIS_PENDING;
}

static int vis_get_gpio(device *dev, of_node *node, const char *prop,
			const char *label, gpio_desc **out)
{
	gpio_desc *desc;
	int r;

	*out = NULL;
	errno = 0;
	desc = gpiod_get_optional_from_node(dev, node, prop, GPIO_ACTIVE_HIGH);
	if (!desc)
		return (errno == ENOENT || errno == ENODEV) ? 0 : (errno ?: EPROBE_DEFER);
	r = gpiod_request(desc, label);
	if (r) {
		gpiod_put(desc);
		return r;
	}
	*out = desc;
	return 0;
}

static int vis_get_val(gpio_desc *desc)
{
	return desc ? gpiod_get_value(desc) : -1;
}

static int vis_set_gpio(gpio_desc *desc, bool high)
{
	return desc ? gpiod_direction_output(desc, high) : 0;
}

static void vis_cleanup(novatek_vis *vis)
{
	if (!vis)
		return;
	for (unsigned i = 0; i < VIS_GPIO_COUNT; i++) {
		if (vis->gpios[i]) {
			gpiod_put(vis->gpios[i]);
			vis->gpios[i] = NULL;
		}
	}
	if (vis->mclk) {
		clk_put(vis->mclk);
		vis->mclk = NULL;
	}
	free(vis);
}

/**
 * novatek_vis_probe - Power the Novatek VIS co-processor for Analog Bypass.
 *
 * Reads the initial rail and control GPIO levels first: if Analog Bypass is
 * already active (all three rails high, resetN/xtalEN low) nothing is disturbed;
 * if any rail/control is up in active mode, runs vis_gpio_power_off() first
 * before executing the cold Analog Bypass power-on sequence.
 */
static int novatek_vis_probe(spi_device *spi, const spi_device_id *id)
{
	novatek_vis *vis;
	device *dev;
	int v_vsel, v_0p8, v_1p8, v_rst, v_xtal;
	bool rails_on, ctrl_idle, any_on;
	int r;

	(void)id;
	if (!spi || !spi->controller || !spi->controller->dev ||
	    !of_node_get_fdt(&spi->of_node) || spi->of_node.node < 0)
		return EINVAL;
	dev = spi->controller->dev;
	vis = calloc(1, sizeof(*vis));
	if (!vis)
		return ENOMEM;
	vis->spi = spi;
	vis->dev = dev;

	/* mclk (RPMH_DIV_CLK1 on SM8750) is optional and unneeded for Analog Bypass. */
	errno = 0;
	vis->mclk = clk_get_optional_from_node(dev, &spi->of_node, "mclk");
	if (!vis->mclk && errno == EPROBE_DEFER) {
		r = EPROBE_DEFER;
		goto fail;
	}

	for (unsigned i = 0; i < VIS_GPIO_COUNT; i++) {
		r = vis_get_gpio(dev, &spi->of_node, vis_gpio_specs[i].prop,
				 vis_gpio_specs[i].label, &vis->gpios[i]);
		if (r)
			goto fail;
	}

	v_vsel = vis_get_val(vis->gpios[VIS_GPIO_VSEL]);
	v_0p8  = vis_get_val(vis->gpios[VIS_GPIO_ALWAYS08]);
	v_1p8  = vis_get_val(vis->gpios[VIS_GPIO_ALWAYS18]);
	v_rst  = vis_get_val(vis->gpios[VIS_GPIO_RESET_N]);
	v_xtal = vis_get_val(vis->gpios[VIS_GPIO_XTAL_EN]);
	rails_on  = (v_vsel == 1 && v_0p8 == 1 && v_1p8 == 1);
	ctrl_idle = (v_rst <= 0 && v_xtal <= 0);
	any_on    = (v_vsel > 0 || v_0p8 > 0 || v_1p8 > 0 || v_rst > 0 || v_xtal > 0);

	if (rails_on && ctrl_idle) {
		dev_info(dev, "novatek,vis-display: analog bypass already active (vsel=%d 0p8=%d 1p8=%d rst=%d xtal=%d)",
			 v_vsel, v_0p8, v_1p8, v_rst, v_xtal);
	} else {
		if (any_on) {
			if ((r = vis_set_gpio(vis->gpios[VIS_GPIO_RESET_N], false)) != 0)
				goto fail;
			msleep(10);
			r = pinctrl_select_state_from_node(dev, &spi->of_node, "sleep");
			if (r && r != ENOENT && r != ENODEV)
				goto fail;
			if ((r = vis_set_gpio(vis->gpios[VIS_GPIO_XTAL_EN], false)) != 0 ||
			    (r = vis_set_gpio(vis->gpios[VIS_GPIO_ALWAYS18], false)) != 0)
				goto fail;
			msleep(10);
			if ((r = vis_set_gpio(vis->gpios[VIS_GPIO_VSEL], false)) != 0 ||
			    (r = vis_set_gpio(vis->gpios[VIS_GPIO_ALWAYS08], false)) != 0)
				goto fail;
			msleep(10);
		} else {
			r = pinctrl_select_state_from_node(dev, &spi->of_node, "sleep");
			if (r && r != ENOENT && r != ENODEV)
				goto fail;
			if ((r = vis_set_gpio(vis->gpios[VIS_GPIO_RESET_N], false)) != 0 ||
			    (r = vis_set_gpio(vis->gpios[VIS_GPIO_XTAL_EN], false)) != 0)
				goto fail;
		}

		if ((r = vis_set_gpio(vis->gpios[VIS_GPIO_VSEL], true)) != 0 ||
		    (r = vis_set_gpio(vis->gpios[VIS_GPIO_ALWAYS08], true)) != 0)
			goto fail;
		msleep(5);
		if ((r = vis_set_gpio(vis->gpios[VIS_GPIO_ALWAYS18], true)) != 0)
			goto fail;
		msleep(11);

		dev_info(dev, "novatek,vis-display: %s analog bypass rails (init vsel=%d 0p8=%d 1p8=%d rst=%d xtal=%d)",
			 any_on ? "power-cycled" : "enabled",
			 v_vsel, v_0p8, v_1p8, v_rst, v_xtal);
	}

	spi->data = vis;
	__atomic_store_n(&novatek_vis_state, NOVATEK_VIS_READY, __ATOMIC_RELEASE);
	return 0;

fail:
	if (r != EPROBE_DEFER) {
		__atomic_store_n(&novatek_vis_state, NOVATEK_VIS_FAILED, __ATOMIC_RELEASE);
		dev_err(dev, "novatek,vis-display: bypass power-on failed: %s", strerror(r));
	}
	vis_cleanup(vis);
	return r;
}

static int novatek_vis_remove(spi_device *spi)
{
	novatek_vis *vis = spi ? spi->data : NULL;

	if (spi)
		spi->data = NULL;
	__atomic_store_n(&novatek_vis_state, NOVATEK_VIS_PENDING, __ATOMIC_RELEASE);
	vis_cleanup(vis);
	return 0;
}

static const of_match novatek_vis_of_matches[] = {
	{ .compatible = "novatek,vis-display" },
	{}
};

static spi_driver novatek_vis_driver = {
	.name = "novatek-vis",
	.of_match_table = novatek_vis_of_matches,
	.probe = novatek_vis_probe,
	.remove = novatek_vis_remove,
};

static void novatek_vis_init(void)
{
	int r = spi_register_driver(&novatek_vis_driver);
	if (r && r != EEXIST)
		log_warn("failed to register novatek-vis SPI driver: %s", strerror(r));
}

KERNEL_CONSTRUCTOR(novatek_vis_init);
