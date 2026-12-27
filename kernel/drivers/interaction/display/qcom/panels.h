/* SPDX-License-Identifier: LGPL-3.0-or-later */
/* Panel configurations the graphics device hands out through _ROM and ROM2. */

#ifndef QCOM_ACPI_PANELS_H
#define QCOM_ACPI_PANELS_H

#include<stdbool.h>
#include<stdint.h>
#include<stddef.h>

typedef struct acpi_panel_config{
	const char*compatible;
	const uint8_t*config;
	size_t length;
}acpi_panel_config;

extern const acpi_panel_config acpi_panels[];
extern const size_t acpi_panel_count;

struct acpi_namespace;
struct aml_bytes;

typedef struct acpi_panel_reset{
	const char*path;
	char name[24];
	uint16_t pin;
}acpi_panel_reset;

typedef enum acpi_panel_display{
	ACPI_PANEL_PRIMARY,
	ACPI_PANEL_SECONDARY,
	ACPI_PANEL_DISPLAYS,
}acpi_panel_display;

extern char*acpi_panel_rom(const void*fdt,acpi_panel_display index,size_t*length,const struct acpi_namespace*ns,acpi_panel_reset*line);
extern char*acpi_panel_xml(const void*fdt,size_t*length);
extern const uint8_t*acpi_panel_pbrt(const void*fdt,acpi_panel_display index,size_t*length);

#define ACPI_PANEL_MAX_RAILS 8

/* An LDO a panel runs from, the way its RPMh vote names it. */
typedef struct acpi_panel_rail{
	char name[16];
	uint32_t microvolt;
	uint32_t mode;
}acpi_panel_rail;

/* Adds the rails of the panel on one display to the count there are, each once. */
extern size_t acpi_panel_rails(const void*fdt,acpi_panel_display index,acpi_panel_rail rails[ACPI_PANEL_MAX_RAILS],size_t count);

/* Adds the property that lists the rails; false when there are none and nothing was added. */
extern bool acpi_panel_add_supplies(struct aml_bytes*properties,const acpi_panel_rail*rails,size_t count);

#endif
