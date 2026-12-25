/* SPDX-License-Identifier: LGPL-3.0-or-later */
/* Included into sources whose aux_lv_window_create is renamed to the preview's. */
#ifndef AUXILIARYOS_UI_PREVIEW_REDIRECT_H
#define AUXILIARYOS_UI_PREVIEW_REDIRECT_H
struct aux_lv_window;
struct aux_lv_window_create;
extern struct aux_lv_window*preview_window_create(const struct aux_lv_window_create*options);
#endif
