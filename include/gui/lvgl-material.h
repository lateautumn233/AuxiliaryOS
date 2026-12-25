/* SPDX-License-Identifier: LGPL-3.0-or-later
 *
 * A Material 3 look for LVGL applications. The colour roles come from tonal
 * palettes grown out of the shell accent for the saved light, dark or high
 * contrast preference, and the theme styles every stock widget with them.
 * Plain containers stay invisible, so a layout box never looks like a card;
 * the helpers below build the components that Material names, on top of the
 * stock widgets, so an application describes what a control is and the theme
 * decides how it looks.
 */

#ifndef AUXILIARYOS_GUI_LVGL_MATERIAL_H
#define AUXILIARYOS_GUI_LVGL_MATERIAL_H

#include<gui/shell-prefs.h>
#include<lvgl.h>
#include<stdbool.h>
#include<stddef.h>
#include<stdint.h>

#ifdef __cplusplus
extern "C"{
#endif

typedef struct aux_m3_scheme aux_m3_scheme;
struct aux_theme_pack;

struct aux_m3_scheme{
	lv_color_t primary;
	lv_color_t on_primary;
	lv_color_t primary_container;
	lv_color_t on_primary_container;
	lv_color_t secondary;
	lv_color_t secondary_container;
	lv_color_t on_secondary_container;
	lv_color_t tertiary_container;
	lv_color_t on_tertiary_container;
	lv_color_t error;
	lv_color_t on_error;
	lv_color_t error_container;
	lv_color_t on_error_container;
	lv_color_t surface;
	lv_color_t on_surface;
	lv_color_t on_surface_variant;
	lv_color_t surface_container_lowest;
	lv_color_t surface_container_low;
	lv_color_t surface_container;
	lv_color_t surface_container_high;
	lv_color_t surface_container_highest;
	lv_color_t inverse_surface;
	lv_color_t inverse_on_surface;
	lv_color_t outline;
	lv_color_t outline_variant;
	lv_color_t scrim;
	bool dark;
};

/* The scheme for a saved preference, grown from that palette's accent. */
extern void aux_m3_scheme_for(aux_m3_scheme*scheme,shell_prefs_theme kind);
/* The same tonal scheme grown from an explicit accent seed. */
extern void aux_m3_scheme_from(
	aux_m3_scheme*scheme,shell_prefs_theme kind,lv_color_t seed
);
/* One tone (0 black .. 100 white) of the hue and chroma of a seed colour. */
extern lv_color_t aux_m3_tone(lv_color_t seed,uint8_t tone,uint8_t chroma_percent);

/* Builds and applies the theme to a display; the scheme stays current for the helpers. */
extern lv_theme_t*aux_m3_theme_init(lv_display_t*display,shell_prefs_theme kind);
extern lv_theme_t*aux_m3_theme_init_pack(
	lv_display_t*display,const struct aux_theme_pack*pack
);
extern const aux_m3_scheme*aux_m3_scheme_current(void);
/* A length given at SHELL_PREFS_DPI_DEFAULT, as the theme scales it. */
extern int32_t aux_m3_dp(int32_t dp);

typedef enum aux_m3_button_kind{
	AUX_M3_BUTTON_FILLED,
	AUX_M3_BUTTON_TONAL,
	AUX_M3_BUTTON_OUTLINED,
	AUX_M3_BUTTON_TEXT,
	AUX_M3_BUTTON_ELEVATED,
	/* A round icon-only button, as on an app bar. */
	AUX_M3_BUTTON_ICON,
	AUX_M3_BUTTON_ERROR,
}aux_m3_button_kind;

typedef enum aux_m3_text_role{
	AUX_M3_TEXT_HEADLINE,
	AUX_M3_TEXT_TITLE,
	AUX_M3_TEXT_TITLE_MEDIUM,
	AUX_M3_TEXT_BODY,
	AUX_M3_TEXT_BODY_SMALL,
	AUX_M3_TEXT_LABEL,
}aux_m3_text_role;

typedef enum aux_m3_card_kind{
	AUX_M3_CARD_FILLED,
	AUX_M3_CARD_OUTLINED,
	AUX_M3_CARD_ELEVATED,
}aux_m3_card_kind;

/* Text in one typographic role, coloured for the surface it sits on. */
extern lv_obj_t*aux_m3_text(lv_obj_t*parent,aux_m3_text_role role,const char*text);
extern void aux_m3_text_set_role(lv_obj_t*label,aux_m3_text_role role);
/* Muted text, for supporting lines and captions. */
extern void aux_m3_text_set_variant(lv_obj_t*label);

/* A button of one kind; icon is an LV_SYMBOL_* string or NULL, label may be NULL. */
extern lv_obj_t*aux_m3_button(
	lv_obj_t*parent,aux_m3_button_kind kind,const char*icon,const char*label
);
extern void aux_m3_button_set_kind(lv_obj_t*button,aux_m3_button_kind kind);
/* The label of a button aux_m3_button made, to change its text. */
extern lv_obj_t*aux_m3_button_label(lv_obj_t*button);

extern lv_obj_t*aux_m3_card(lv_obj_t*parent,aux_m3_card_kind kind);

/*
 * A top app bar: an optional navigation icon, the title, and a row on the
 * right that aux_m3_app_bar_action fills. The bar is a flex row child of the
 * parent, which should be a flex column.
 */
extern lv_obj_t*aux_m3_app_bar(lv_obj_t*parent,const char*navigation_icon,const char*title);
/* The output changed, as with a dock: each bar is that of a phone or of a desktop anew. */
extern void aux_m3_app_bar_follow_output(void);
extern lv_obj_t*aux_m3_app_bar_navigation(lv_obj_t*bar);
extern lv_obj_t*aux_m3_app_bar_title(lv_obj_t*bar);
extern lv_obj_t*aux_m3_app_bar_action(lv_obj_t*bar,const char*icon,const char*label);
/* An action that keeps the looks of another kind of button. */
extern lv_obj_t*aux_m3_app_bar_action_kind(
	lv_obj_t*bar,aux_m3_button_kind kind,const char*icon,const char*label
);
/* Delete the actions and what else was put on the bar, not its title and navigation. */
extern void aux_m3_app_bar_clear(lv_obj_t*bar);
extern void aux_m3_app_bar_remove_focus(lv_obj_t*object);

/* A scrolling column that fills the rest of a flex column parent. */
extern lv_obj_t*aux_m3_page(lv_obj_t*parent);

/*
 * Keep a full-output surface's content off the panel's cutouts and rounded
 * corners: adds the output's safe-area insets to obj's padding. Does nothing
 * when the output reports no safe area or the window does not cover it.
 * Call it once per build, after obj's own padding is set.
 */
extern void aux_m3_safe_area_pad(lv_obj_t*obj);

/*
 * A list item: leading icon (or NULL), headline, supporting text (or NULL),
 * and a trailing slot aux_m3_list_item_trailing returns for a switch, value
 * or chevron. The item is clickable; one-line and two-line heights follow
 * Material. A list is any flex column; aux_m3_list gives one on a surface.
 */
extern lv_obj_t*aux_m3_list(lv_obj_t*parent);
extern lv_obj_t*aux_m3_list_item(
	lv_obj_t*parent,const char*icon,const char*headline,const char*supporting
);

/*
 * Rows for a long flex column: only the rows around the viewport exist, and
 * spacers keep the scroll range and positions of the rest. The caller keeps
 * the column's size, style and scrolling; height returns one row's height.
 */
typedef struct aux_m3_vlist aux_m3_vlist;
typedef int32_t(*aux_m3_vlist_height_fn)(size_t index,void*opaque);
typedef lv_obj_t*(*aux_m3_vlist_row_fn)(lv_obj_t*parent,size_t index,void*opaque);
extern aux_m3_vlist*aux_m3_vlist_create(
	lv_obj_t*list,size_t count,aux_m3_vlist_height_fn height,
	aux_m3_vlist_row_fn row,void*opaque
);
extern int aux_m3_vlist_set_count(aux_m3_vlist*list,size_t count);
extern int aux_m3_vlist_refresh(aux_m3_vlist*list);
extern int aux_m3_vlist_invalidate(aux_m3_vlist*list);
extern int aux_m3_vlist_update(aux_m3_vlist*list,size_t index);
extern void aux_m3_vlist_destroy(aux_m3_vlist*list);

/*
 * A bounded, ID-addressed list. Holders are created once and rebound as the
 * viewport moves. The adapter owns model data; callbacks must not retain a
 * holder or ticket after unbind.
 */
typedef struct aux_m3_recycler aux_m3_recycler;
typedef uint64_t(*aux_m3_recycler_key_fn)(size_t index,void*opaque);
typedef int(*aux_m3_recycler_find_fn)(uint64_t key,size_t*index,void*opaque);
typedef int32_t(*aux_m3_recycler_measure_fn)(
	size_t index,uint64_t key,void*opaque
);
typedef lv_obj_t*(*aux_m3_recycler_create_fn)(lv_obj_t*parent,void*opaque);
typedef int(*aux_m3_recycler_bind_fn)(
	lv_obj_t*holder,size_t index,uint64_t key,uint64_t ticket,void*opaque
);
typedef void(*aux_m3_recycler_unbind_fn)(
	lv_obj_t*holder,size_t index,uint64_t key,uint64_t ticket,void*opaque
);
typedef void(*aux_m3_recycler_destroy_fn)(lv_obj_t*holder,void*opaque);

typedef struct aux_m3_recycler_model{
	size_t count;
	uint64_t epoch;
	uint64_t revision;
	int32_t min_height;
	int32_t estimate_height;
	int32_t max_height;
	int32_t gap;
	uint64_t layout_revision;
	aux_m3_recycler_key_fn key_at;
	aux_m3_recycler_find_fn find;
	aux_m3_recycler_measure_fn measure;
	aux_m3_recycler_create_fn create;
	aux_m3_recycler_bind_fn bind;
	aux_m3_recycler_unbind_fn unbind;
	aux_m3_recycler_destroy_fn destroy;
	void*opaque;
}aux_m3_recycler_model;

extern aux_m3_recycler*aux_m3_recycler_create(
	lv_obj_t*list,const aux_m3_recycler_model*model
);
extern int aux_m3_recycler_set_model(
	aux_m3_recycler*list,const aux_m3_recycler_model*model
);
extern int aux_m3_recycler_refresh(aux_m3_recycler*list);
/* Binds one row again if it is shown; a scroll from inside bind waits until that is done. */
extern int aux_m3_recycler_update(aux_m3_recycler*list,size_t index);
extern int aux_m3_recycler_invalidate(aux_m3_recycler*list);
extern int aux_m3_recycler_scroll_to_key(
	aux_m3_recycler*list,uint64_t key,int32_t intra_px
);
extern int aux_m3_recycler_ensure_key_visible(aux_m3_recycler*list,uint64_t key);
extern int aux_m3_recycler_item(
	lv_obj_t*holder,size_t*index,uint64_t*key,uint64_t*ticket
);
extern int aux_m3_recycler_ticket_valid(lv_obj_t*holder,uint64_t ticket);
extern size_t aux_m3_recycler_holder_count(const aux_m3_recycler*list);
extern size_t aux_m3_recycler_bound_count(const aux_m3_recycler*list);
extern size_t aux_m3_recycler_active_count(void);
extern void aux_m3_recycler_destroy(aux_m3_recycler*list);

/* Gives a widget a list item's looks when pressed, selected and focused, and the focus. */
extern void aux_m3_list_row(lv_obj_t*row);
extern lv_obj_t*aux_m3_list_item_trailing(lv_obj_t*item);
extern void aux_m3_list_item_set_supporting(lv_obj_t*item,const char*supporting);
extern void aux_m3_list_item_set_headline(lv_obj_t*item,const char*headline);
/* Trailing text, such as the current value of a setting. */
extern lv_obj_t*aux_m3_list_item_value(lv_obj_t*item,const char*value);
/* A trailing switch that the whole item toggles. */
extern lv_obj_t*aux_m3_list_item_switch(lv_obj_t*item,bool checked);
/* A chevron, for an item that opens another page. */
extern lv_obj_t*aux_m3_list_item_chevron(lv_obj_t*item);
/* Marks the item as the chosen one of a group, as a selected radio row is. */
extern void aux_m3_list_item_set_selected(lv_obj_t*item,bool selected);

/*
 * A square tile for a grid of items: a large icon (child 0) over a two-line
 * label (child 1). It is clickable, and aux_m3_list_item_set_selected marks it.
 */
extern lv_obj_t*aux_m3_tile(lv_obj_t*parent,const char*icon,const char*label);

/* A section heading above a group of items. */
extern lv_obj_t*aux_m3_section(lv_obj_t*parent,const char*title);
extern lv_obj_t*aux_m3_divider(lv_obj_t*parent);

/* A filter or assist chip; checkable when it filters. */
extern lv_obj_t*aux_m3_chip(lv_obj_t*parent,const char*icon,const char*label,bool checkable);

/* An outlined single-line text field with a floating label above it. */
extern lv_obj_t*aux_m3_text_field(lv_obj_t*parent,const char*label,const char*placeholder);
extern lv_obj_t*aux_m3_text_field_input(lv_obj_t*field);

/*
 * A standard navigation drawer for wide windows: a column of destinations,
 * each an icon beside a label, with the active one on a pill. The drawer sits
 * as a row child next to the content.
 */
extern lv_obj_t*aux_m3_nav_drawer(lv_obj_t*parent);
extern lv_obj_t*aux_m3_nav_drawer_item(lv_obj_t*drawer,const char*icon,const char*label);
extern void aux_m3_nav_drawer_select(lv_obj_t*drawer,lv_obj_t*item);

/* A tab row of the primary kind; returns the tab view. */
extern lv_obj_t*aux_m3_tabs(lv_obj_t*parent);

/* A modal dialog over a scrim; one with a parent is deleted along with the parent's children. */
extern lv_obj_t*aux_m3_dialog(lv_obj_t*parent,const char*title,const char*text);
/* A text button at the end of the dialog's action row. */
extern lv_obj_t*aux_m3_dialog_action(lv_obj_t*dialog,const char*label);
extern void aux_m3_dialog_close(lv_obj_t*dialog);
/*
 * Keeps object in *slot until it is deleted, which clears the slot: a click
 * beside a dialog, a rebuild of the screen and the window's end all delete
 * objects the application did not. The slot must live as long as the object.
 */
extern lv_obj_t *aux_m3_hold(lv_obj_t **slot, lv_obj_t *object);
/* Dismisses the topmost open overflow menu, dropdown, modal sheet, or dialog. */
extern bool aux_m3_handle_back(lv_display_t *display);
extern bool aux_m3_overlay_open(lv_display_t *display);

/* Floating action button (standard icon FAB or extended icon + label FAB). */
extern lv_obj_t *aux_m3_fab(
	lv_obj_t *parent, const char *icon, const char *label
);

/* Determinate (max_value > 0) or indeterminate (max_value <= 0) progress bar. */
extern lv_obj_t *aux_m3_progress_linear(
	lv_obj_t *parent, int32_t value, int32_t max_value
);
/* Indeterminate circular spinner; size_dp <= 0 uses the 36dp default. */
extern lv_obj_t *aux_m3_progress_circular(lv_obj_t *parent, int32_t size_dp);

/* Transient bottom feedback banner on layer_top with optional action button. */
typedef void (*aux_m3_snackbar_action_fn)(void *opaque);
extern lv_obj_t *aux_m3_snackbar_show(
	lv_display_t *display, const char *message, const char *action_label,
	aux_m3_snackbar_action_fn action_cb, void *opaque, uint32_t duration_ms
);
extern void aux_m3_snackbar_dismiss(lv_display_t *display);

/* Modal bottom sheet on layer_top with scrim, drag handle, and Back support. */
typedef void (*aux_m3_sheet_close_fn)(void *opaque);
extern lv_obj_t *aux_m3_sheet_create(
	lv_obj_t *parent, const char *title,
	aux_m3_sheet_close_fn on_close, void *opaque
);
extern lv_obj_t *aux_m3_sheet_content(lv_obj_t *sheet);
extern void aux_m3_sheet_close(lv_obj_t *sheet);

/* Pull-to-refresh overscroll gesture attached to any vertical scrollable box. */
typedef void (*aux_m3_pull_refresh_fn)(lv_obj_t *scrollable, void *opaque);
extern int aux_m3_pull_refresh_attach(
	lv_obj_t *scrollable, aux_m3_pull_refresh_fn on_refresh, void *opaque
);
extern void aux_m3_pull_refresh_finish(lv_obj_t *scrollable);

/* Attaches a long-press Copy/Cut/Paste/Clear bottom sheet to a textarea. */
extern void aux_m3_text_context_attach(lv_obj_t *textarea);

#ifdef __cplusplus
}
#endif

#endif
