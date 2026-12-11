/* SPDX-License-Identifier: LGPL-3.0-or-later */
#ifndef _DISPLAY_BRIDGE_NOVATEK_VIS_H
#define _DISPLAY_BRIDGE_NOVATEK_VIS_H

#include <stdbool.h>
#include <kernel/core/fdt.h>

#ifdef CONFIG_DISPLAY_BRIDGE_NOVATEK_VIS
extern bool novatek_vis_display_ready(fdt tree);
#else
static inline bool novatek_vis_display_ready(fdt tree)
{
	(void)tree;
	return true;
}
#endif

#endif
