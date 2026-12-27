/* SPDX-License-Identifier: LGPL-3.0-or-later */

#ifndef QCOM_PANEL_DSC_H
#define QCOM_PANEL_DSC_H

#include<stdbool.h>
#include<stddef.h>
#include<stdint.h>

typedef struct qcom_panel_dsc_rc{
	uint8_t first_line_bpg_offset;
	uint8_t range_max_qp0;
}qcom_panel_dsc_rc;

typedef struct qcom_panel_chromaticity{
	bool valid;
	bool wide_gamut;
	uint8_t bytes[10];
}qcom_panel_chromaticity;

typedef struct panel_description_pack{
	const void*data;
	size_t size;
}panel_description_pack;

extern void panel_description_set_pack(const panel_description_pack*pack);
extern const void*panel_description_select(const void*pack,size_t size,const void*fdt,int panel);
extern qcom_panel_dsc_rc qcom_panel_dsc_rc_of(const void*description);
extern qcom_panel_dsc_rc qcom_panel_dsc_overrides(const void*fdt,int panel);
extern qcom_panel_chromaticity qcom_panel_chromaticity_of(const void*description);
extern qcom_panel_chromaticity qcom_panel_chromaticity_get(const void*fdt,int panel);
extern const uint8_t*qcom_panel_pbrt_of(const void*description,size_t*length);
extern const uint8_t*qcom_panel_pbrt(const void*fdt,int panel,size_t*length);

#endif
