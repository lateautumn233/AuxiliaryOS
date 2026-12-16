// SPDX-License-Identifier: LGPL-3.0-or-later
/* A Berlin-D chip that refuses the coordinate report never becomes a touchscreen. */
#define TAG "goodix-berlin-test"
#include <defines.h>
#include <errno.h>
#include <libfdt.h>
#include <stdlib.h>
#include <string.h>
#include <kernel/core/driver.h>
#include <kernel/core/fdt.h>
#include <kernel/core/irq.h>
#include <kernel/core/log.h>
#include <kernel/core/of.h>
#include <kernel/connections/gpio.h>
#include <kernel/connections/spi.h>
#include <kernel/interaction/input/input.h>
#include <kernel/power/regulator.h>
#include <kernel/tests/selftest.h>
#include "../../drivers/interaction/input/touchscreen/goodix-berlin-wire.h"

#define BRL_NAME        "Goodix Berlin Touchscreen"
#define BRL_CMD         0x10174U
#define BRL_TOUCH       0x10308U
#define BRL_IC_LENGTH   91U

enum { PH_GPIO = 1, PH_AVDD, PH_VDD };

/* What the controller answers: a chip that acknowledges or refuses commands. */
struct brl_chip {
	uint8_t boot[8];
	uint8_t version[28];
	uint8_t info[BRL_IC_LENGTH];
	uint8_t cmd[16];
	/* refuse this many coordinate commands before acknowledging */
	unsigned int refuse_coord;
	unsigned int raw, coord, coord_acked;
};

struct brl_fixture {
	uint64_t storage[256];
	fdt tree;
	struct brl_chip chip;
	device controller_dev, gpio_dev, supply_dev;
	spi_controller controller;
	spi_device ts;
	gpio_chip gpio;
	irq_chip irqchip;
	irq_domain *domain;
	bool lines[2], outputs[2];
	regulator_desc avdd_desc, vdd_desc;
	regulator_dev *avdd, *vdd;
	of_node avdd_node, vdd_node;
	int enabled;
};

static struct brl_fixture *retained;
static unsigned int passed, failed;

static int info_diagnostic_record(const log_record_info *record, void *data)
{
	bool *found = data;

	if (record->level < LOG_DEBUG &&
	    (strstr(record->message, "touch data at") ||
	     strstr(record->message, "firmware requested a reset") ||
	     strstr(record->message, "first interrupt on IRQ")))
		*found = true;
	return 0;
}

static void check(bool good, const char *message)
{
	if (good)
		passed++;
	else {
		failed++;
		log_error("FAIL: %s", message);
	}
}

static void put_le16(uint8_t *p, uint16_t value)
{
	p[0] = (uint8_t)value;
	p[1] = (uint8_t)(value >> 8);
}

static void put_le32(uint8_t *p, uint32_t value)
{
	for (unsigned int i = 0; i < 4; i++)
		p[i] = (uint8_t)(value >> (i * 8U));
}

static void seal(uint8_t *data, size_t size)
{
	uint16_t sum = 0;

	for (size_t i = 0; i < size - 2U; i++)
		sum = (uint16_t)(sum + data[i]);
	put_le16(data + size - 2U, sum);
}

static void chip_reset(struct brl_chip *chip, unsigned int refuse)
{
	memset(chip, 0, sizeof(*chip));
	memcpy(chip->version + 10, "9916\0\0\0\0", 8);
	chip->version[23] = 1;
	seal(chip->version, sizeof(chip->version));
	/* length, version, features and counts, five empty frequency tables, misc */
	put_le16(chip->info, BRL_IC_LENGTH);
	chip->info[2] = 0x42;
	put_le32(chip->info + 37, BRL_CMD);
	put_le32(chip->info + 37 + 44, BRL_TOUCH);
	put_le16(chip->info + 37 + 48, BRL_HEADER_SIZE);
	put_le16(chip->info + 37 + 50, BRL_TOUCH_SIZE);
	seal(chip->info, sizeof(chip->info));
	chip->refuse_coord = refuse;
}

static uint8_t *chip_window(struct brl_chip *chip, uint32_t addr, size_t *size)
{
	if (addr == BRL_BOOTOPTION_ADDR) {
		*size = sizeof(chip->boot);
		return chip->boot;
	}
	if (addr == BRL_FW_VERSION_ADDR) {
		*size = sizeof(chip->version);
		return chip->version;
	}
	if (addr == BRL_IC_INFO_ADDR) {
		*size = sizeof(chip->info);
		return chip->info;
	}
	if (addr == BRL_CMD) {
		*size = sizeof(chip->cmd);
		return chip->cmd;
	}
	return NULL;
}

static void chip_command(struct brl_chip *chip, const uint8_t *data, size_t length)
{
	size_t size;
	uint8_t *window = chip_window(chip, BRL_CMD, &size);

	memcpy(window, data, MIN(length, size));
	if (chip->cmd[3] == BRL_CMD_RAW_DATA) {
		chip->raw++;
		chip->cmd[1] = 0x80;
	} else if (chip->cmd[3] == BRL_CMD_COORD) {
		chip->coord++;
		if (chip->refuse_coord) {
			chip->refuse_coord--;
			/* an error status: the driver sends the command again */
			chip->cmd[1] = 0x01;
		} else {
			chip->coord_acked++;
			chip->cmd[1] = 0x80;
		}
	}
}

static int transfer_one(spi_controller *ctlr, spi_device *spi, spi_transfer *transfer)
{
	struct brl_fixture *f = ctlr->data;
	const uint8_t *tx = transfer->tx_buf;
	uint8_t *rx = transfer->rx_buf;
	uint32_t addr;
	size_t size = 0;
	uint8_t *window;

	(void)spi;
	if (!tx || transfer->len < 5)
		return EINVAL;
	addr = (uint32_t)tx[1] << 24 | (uint32_t)tx[2] << 16 | (uint32_t)tx[3] << 8 | tx[4];
	window = chip_window(&f->chip, addr, &size);
	if (tx[0] == 0xf0) {
		if (addr == BRL_CMD)
			chip_command(&f->chip, tx + 5, transfer->len - 5);
		else if (window)
			memcpy(window, tx + 5, MIN(transfer->len - 5, size));
		return 0;
	}
	if (tx[0] != 0xf1 || !rx || transfer->len < 8)
		return EINVAL;
	memset(rx + 8, 0, transfer->len - 8);
	if (window)
		memcpy(rx + 8, window, MIN(transfer->len - 8, size));
	return 0;
}

static const spi_controller_ops controller_ops = { .transfer_one = transfer_one };

static int line_get(gpio_chip *chip, unsigned int offset)
{
	struct brl_fixture *f = gpiochip_get_data(chip);

	return offset < 2 ? f->lines[offset] : 0;
}

static int line_set(gpio_chip *chip, unsigned int offset, bool value)
{
	struct brl_fixture *f = gpiochip_get_data(chip);

	if (offset >= 2)
		return EINVAL;
	f->lines[offset] = value;
	f->outputs[offset] = true;
	return 0;
}

static int line_input(gpio_chip *chip, unsigned int offset)
{
	struct brl_fixture *f = gpiochip_get_data(chip);

	if (offset < 2)
		f->outputs[offset] = false;
	return 0;
}

static int line_direction(gpio_chip *chip, unsigned int offset)
{
	struct brl_fixture *f = gpiochip_get_data(chip);

	return offset < 2 && f->outputs[offset] ? GPIO_DIRECTION_OUTPUT : GPIO_DIRECTION_INPUT;
}

static const gpio_ops line_ops = {
	.get_direction = line_direction, .direction_input = line_input,
	.direction_output = line_set, .get = line_get, .set = line_set,
};

static int supply_enable(regulator_dev *rdev)
{
	struct brl_fixture *f = regulator_get_drvdata(rdev);

	f->enabled++;
	return 0;
}

static int supply_disable(regulator_dev *rdev)
{
	struct brl_fixture *f = regulator_get_drvdata(rdev);

	f->enabled--;
	return 0;
}

static const regulator_ops supply_ops = { .enable = supply_enable, .disable = supply_disable };

static int fixture_tree(struct brl_fixture *f)
{
	fdt tree = f->storage;
	const fdt32_t irq_gpio[] = { cpu_to_fdt32(PH_GPIO), cpu_to_fdt32(0), cpu_to_fdt32(0) };
	const fdt32_t reset_gpio[] = { cpu_to_fdt32(PH_GPIO), cpu_to_fdt32(1), cpu_to_fdt32(0) };
	int node, spi;

	f->tree = tree;
	if (fdt_create_empty_tree(tree, sizeof(f->storage)))
		return EIO;
	node = fdt_add_subnode(tree, 0, "tlmm");
	if (node < 0 || fdt_setprop(tree, node, "gpio-controller", NULL, 0) ||
	    fdt_setprop_u32(tree, node, "#gpio-cells", 2) || fdt_setprop(tree, node, "interrupt-controller", NULL, 0) ||
	    fdt_setprop_u32(tree, node, "#interrupt-cells", 2) || fdt_setprop_u32(tree, node, "phandle", PH_GPIO))
		return EIO;
	node = fdt_add_subnode(tree, 0, "avdd");
	if (node < 0 || fdt_setprop_u32(tree, node, "phandle", PH_AVDD))
		return EIO;
	node = fdt_add_subnode(tree, 0, "vdd");
	if (node < 0 || fdt_setprop_u32(tree, node, "phandle", PH_VDD))
		return EIO;
	spi = fdt_add_subnode(tree, 0, "spi");
	if (spi < 0)
		return EIO;
	node = fdt_add_subnode(tree, spi, "touch@0");
	if (node < 0 || fdt_setprop_string(tree, node, "compatible", "xiaomi,touch-spi") ||
	    fdt_setprop_u32(tree, node, "reg", 0) || fdt_setprop_u32(tree, node, "avdd-supply", PH_AVDD) ||
	    fdt_setprop_u32(tree, node, "vdd-supply", PH_VDD) ||
	    fdt_setprop(tree, node, "goodix,irq-gpios", irq_gpio, sizeof(irq_gpio)) ||
	    fdt_setprop(tree, node, "goodix,reset-gpios", reset_gpio, sizeof(reset_gpio)) ||
	    fdt_setprop_u32(tree, node, "goodix,panel-max-x", 1599) ||
	    fdt_setprop_u32(tree, node, "goodix,panel-max-y", 2559))
		return EIO;
	node = fdt_add_subnode(tree, spi, "touch-no-reset@0");
	if (node < 0 || fdt_setprop_string(tree, node, "compatible", "xiaomi,touch-spi") ||
	    fdt_setprop_u32(tree, node, "reg", 0) || fdt_setprop_u32(tree, node, "avdd-supply", PH_AVDD) ||
	    fdt_setprop_u32(tree, node, "vdd-supply", PH_VDD) ||
	    fdt_setprop(tree, node, "goodix,irq-gpios", irq_gpio, sizeof(irq_gpio)) ||
	    fdt_setprop_u32(tree, node, "goodix,panel-max-x", 1599) ||
	    fdt_setprop_u32(tree, node, "goodix,panel-max-y", 2559))
		return EIO;
	f->avdd_node = (of_node) { .fdt = &f->tree, .node = fdt_path_offset(tree, "/avdd") };
	f->vdd_node = (of_node) { .fdt = &f->tree, .node = fdt_path_offset(tree, "/vdd") };
	return 0;
}

static int fixture_init(struct brl_fixture *f)
{
	regulator_config config = { .dev = &f->supply_dev, .driver_data = f };
	int node, r;

	if ((r = fixture_tree(f)) != 0)
		return r;
	node = fdt_path_offset(f->tree, "/tlmm");
	strlcpy(f->gpio_dev.id, "brl-test-tlmm", sizeof(f->gpio_dev.id));
	f->gpio_dev.status = DEVICE_STARTED;
	f->gpio_dev.of = (of_node) { .fdt = &f->tree, .node = node };
	f->gpio = (gpio_chip) {
		.label = "brl-test-tlmm", .dev = &f->gpio_dev, .of_fdt = f->tree, .of_node = node,
		.of_node_valid = true, .ops = &line_ops, .driver_data = f, .ngpio = 2, .base = -1,
	};
	if ((r = gpiochip_add(&f->gpio)) != 0)
		return r;
	f->irqchip = (irq_chip) { .name = "brl-test-tlmm" };
	f->domain = irq_domain_create("brl-test-tlmm", f->tree, node, 2, &f->irqchip, NULL, f, NULL, 0);
	if (!f->domain)
		return errno ?: ENOMEM;
	strlcpy(f->supply_dev.id, "brl-test-supply", sizeof(f->supply_dev.id));
	f->supply_dev.status = DEVICE_STARTED;
	f->avdd_desc = (regulator_desc) { .name = "brl-test-avdd", .ops = &supply_ops, .fixed_uV = 3300000 };
	f->vdd_desc = (regulator_desc) { .name = "brl-test-vdd", .ops = &supply_ops, .fixed_uV = 1800000 };
	config.of_node = &f->avdd_node;
	if (!(f->avdd = regulator_register(&f->avdd_desc, &config)))
		return errno ?: EIO;
	config.of_node = &f->vdd_node;
	if (!(f->vdd = regulator_register(&f->vdd_desc, &config)))
		return errno ?: EIO;
	strlcpy(f->controller_dev.id, "brl-test-spi", sizeof(f->controller_dev.id));
	f->controller_dev.status = DEVICE_STARTED;
	f->controller = (spi_controller) {
		.bus_num = -1, .num_chipselect = 1, .ops = &controller_ops, .data = f,
		.dev = &f->controller_dev, .mode_bits = SPI_MODE_MASK,
	};
	strlcpy(f->controller.name, "brl-test-spi", sizeof(f->controller.name));
	return spi_register_controller(&f->controller);
}

/* Registers the touch node, which probes the real driver through the SPI core. */
static int probe_touch(struct brl_fixture *f, unsigned int refuse, bool no_reset)
{
	chip_reset(&f->chip, refuse);
	f->ts = (spi_device) {
		.controller = &f->controller, .chip_select = 0, .max_speed_hz = 1000000,
		.of_node = { .fdt = &f->tree, .node = fdt_path_offset(f->tree,
			no_reset ? "/spi/touch-no-reset@0" : "/spi/touch@0") },
	};
	strlcpy(f->ts.name, "xiaomi,touch-spi", sizeof(f->ts.name));
	return spi_register_device(&f->ts);
}

static void touch_cases(struct brl_fixture *f)
{
	int r;

	r = probe_touch(f, 0, true);
	check(!r && f->ts.driver && input_find_device(BRL_NAME),
	      "a touch node without its optional reset GPIO probes");
	r = spi_unregister_device(&f->ts);
	check(!r && !input_find_device(BRL_NAME), "retire the touchscreen that has no reset GPIO");
	r = probe_touch(f, UINT_MAX, false);
	check(!r && !f->ts.driver && !f->ts.data && !input_find_device(BRL_NAME),
	      "a chip that never acknowledges the coordinate report publishes no touchscreen");
	check(f->chip.raw == 3 && f->chip.coord == 3U * 6U && !f->chip.coord_acked,
	      "the coordinate switch is retried a bounded number of times");
	check(!f->enabled && !f->lines[1], "the failed probe powers the chip off and holds it in reset");
	r = spi_unregister_device(&f->ts);
	check(!r, "unregister the refused touch node");

	r = probe_touch(f, 6, false);
	check(!r && f->ts.driver && f->chip.coord_acked == 1 && f->chip.raw == 2 &&
	      input_find_device(BRL_NAME),
	      "a coordinate report acknowledged on a later attempt publishes the touchscreen");
	r = spi_unregister_device(&f->ts);
	check(!r && !input_find_device(BRL_NAME) && !f->enabled,
	      "removing the touchscreen withdraws it and powers the chip off");

	r = probe_touch(f, 0, false);
	check(!r && f->ts.driver && f->chip.raw == 1 && f->chip.coord_acked == 1 && f->enabled == 2 &&
	      input_find_device(BRL_NAME),
	      "an acknowledged coordinate report publishes the touchscreen");
	r = spi_unregister_device(&f->ts);
	check(!r && !input_find_device(BRL_NAME), "retire the published touchscreen");
}

static int fixture_cleanup(struct brl_fixture *f)
{
	int r = 0;

	if (f->ts.registered && (r = spi_unregister_device(&f->ts)) != 0)
		return r;
	if (f->controller.registered && (r = spi_unregister_controller(&f->controller)) != 0)
		return r;
	if (f->vdd && (r = regulator_unregister(f->vdd)) != 0)
		return r;
	f->vdd = NULL;
	if (f->avdd && (r = regulator_unregister(f->avdd)) != 0)
		return r;
	f->avdd = NULL;
	if (f->domain) {
		if ((r = irq_domain_dispose_mappings(f->domain)) != 0 || (r = irq_domain_remove(f->domain)) != 0)
			return r;
		f->domain = NULL;
	}
	if (f->gpio.registered && (r = gpiochip_remove(&f->gpio)) != 0)
		return r;
	return 0;
}

static int goodix_berlin_selftest(void)
{
	struct brl_fixture *f;
	log_state state;
	size_t count, lost;
	bool info_diagnostics = false;
	int r, cleanup, log_r;

	if (retained)
		return EBUSY;
	if (input_find_device(BRL_NAME)) {
		log_info("Goodix Berlin self test skipped: a real touchscreen is registered");
		return 0;
	}
	f = zalloc(sizeof(*f));
	if (!f)
		return ENOMEM;
	passed = failed = 0;
	log_state_get(&state);
	r = fixture_init(f);
	if (!r)
		touch_cases(f);
	log_r = log_records_after(state.next_sequence - 1, true, 256,
				  info_diagnostic_record, &info_diagnostics, &count, &lost, NULL);
	check(!log_r && !lost && !info_diagnostics,
	      "register addresses and per-event diagnostics stay below INFO");
	cleanup = fixture_cleanup(f);
	check(!cleanup, "retire the Goodix Berlin fixture");
	if (cleanup)
		retained = f;
	else
		free(f);
	log_info("Goodix Berlin coordinate mode self test done: %u passed, %u failed", passed, failed);
	return r ? r : cleanup ? cleanup : (failed ? EIO : 0);
}

REGISTER_DRIVER_SELFTEST(goodix_berlin, "goodix-berlin", "Goodix Berlin coordinate report switch",
			 goodix_berlin_selftest, SELFTEST_DEFAULT);
