/* SPDX-License-Identifier: LGPL-3.0-or-later */

#include"emulated-input-private.h"
#include<gui/i18n.h>
#include<gui/lvgl-app-host.h>
#include<gui/lvgl-material.h>
#include<gui/lvgl-window.h>
#include<linux/input-event-codes.h>
#include<stdio.h>
#include<string.h>

struct key_spec{
	const char*label;
	uint16_t code;
};

struct modifier_spec{
	const char*label;
	uint32_t modifier;
};

static const struct modifier_spec modifier_specs[]={
	{N_("Ctrl"),EMULATED_INPUT_CTRL},
	{N_("Shift"),EMULATED_INPUT_SHIFT},
	{N_("Alt"),EMULATED_INPUT_ALT},
	{N_("Super"),EMULATED_INPUT_SUPER},
};

static const struct key_spec key_specs[]={
	{N_("F1"),KEY_F1},{N_("F2"),KEY_F2},{N_("F3"),KEY_F3},
	{N_("F4"),KEY_F4},{N_("F5"),KEY_F5},{N_("F6"),KEY_F6},
	{N_("F7"),KEY_F7},{N_("F8"),KEY_F8},{N_("F9"),KEY_F9},
	{N_("F10"),KEY_F10},{N_("F11"),KEY_F11},{N_("F12"),KEY_F12},
	{N_("Esc"),KEY_ESC},{N_("Tab"),KEY_TAB},{N_("Enter"),KEY_ENTER},
	{N_("Backspace"),KEY_BACKSPACE},{N_("Delete"),KEY_DELETE},
	{N_("Insert"),KEY_INSERT},{N_("Home"),KEY_HOME},{N_("End"),KEY_END},
	{N_("PgUp"),KEY_PAGEUP},{N_("PgDn"),KEY_PAGEDOWN},
	{N_("Left"),KEY_LEFT},{N_("Up"),KEY_UP},{N_("Down"),KEY_DOWN},
	{N_("Right"),KEY_RIGHT},{N_("Space"),KEY_SPACE},
	{"1",KEY_1},{"2",KEY_2},{"3",KEY_3},{"4",KEY_4},{"5",KEY_5},
	{"6",KEY_6},{"7",KEY_7},{"8",KEY_8},{"9",KEY_9},{"0",KEY_0},
	{"A",KEY_A},{"B",KEY_B},{"C",KEY_C},{"D",KEY_D},{"E",KEY_E},
	{"F",KEY_F},{"G",KEY_G},{"H",KEY_H},{"I",KEY_I},{"J",KEY_J},
	{"K",KEY_K},{"L",KEY_L},{"M",KEY_M},{"N",KEY_N},{"O",KEY_O},
	{"P",KEY_P},{"Q",KEY_Q},{"R",KEY_R},{"S",KEY_S},{"T",KEY_T},
	{"U",KEY_U},{"V",KEY_V},{"W",KEY_W},{"X",KEY_X},{"Y",KEY_Y},
	{"Z",KEY_Z},
};

static void report_status(emulated_input_ui*ui,const char*text,bool error){
	const aux_m3_scheme*scheme=aux_m3_scheme_current();
	if(!ui->status)return;
	lv_label_set_text(ui->status,text?text:"");
	lv_obj_set_style_text_color(ui->status,
		error?scheme->error:scheme->on_surface_variant,0);
}

static void report_error(emulated_input_ui*ui,const char*what){
	char text[160];
	snprintf(text,sizeof(text),"%s: %s",what,strerror(errno));
	report_status(ui,text,true);
}

static void modifier_value_changed(lv_event_t*event){
	emulated_input_ui_button*button=lv_event_get_user_data(event);
	if(!button||!button->ui)return;
	(void)emulated_input_ui_activate_modifier(button->ui,button->modifier,
		lv_obj_has_state(button->object,LV_STATE_CHECKED));
}

static void key_clicked(lv_event_t*event){
	emulated_input_ui_button*button=lv_event_get_user_data(event);
	if(!button||!button->ui)return;
	(void)emulated_input_ui_activate_key(button->ui,button->code);
}

static void release_clicked(lv_event_t*event){
	emulated_input_ui*ui=lv_event_get_user_data(event);
	if(ui)(void)emulated_input_ui_release_modifiers(ui);
}

static void exit_clicked(lv_event_t*event){
	emulated_input_ui*ui=lv_event_get_user_data(event);
	if(ui)ui->exit_requested=true;
	aux_lv_app_request_quit();
}

static lv_obj_t *key_row(lv_obj_t *parent)
{
	lv_obj_t *row = lv_obj_create(parent);

	lv_obj_remove_style_all(row);
	lv_obj_set_width(row, LV_PCT(100));
	lv_obj_set_height(row, LV_SIZE_CONTENT);
	lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
	lv_obj_set_flex_align(row, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER,
			      LV_FLEX_ALIGN_CENTER);
	lv_obj_set_style_pad_column(row, aux_m3_dp(6), 0);
	lv_obj_remove_flag(row, LV_OBJ_FLAG_SCROLLABLE);
	return row;
}

static lv_obj_t *add_section(lv_obj_t *parent, const char *title)
{
	lv_obj_t *label = aux_m3_section(parent, title);

	lv_obj_set_style_pad_left(label, 0, 0);
	return label;
}

static int add_key(emulated_input_ui *ui, lv_obj_t *parent,
		   const struct key_spec *spec)
{
	emulated_input_ui_button *button;
	lv_obj_t *object;

	if (ui->key_count >= EMULATED_INPUT_UI_KEY_MAX) {
		errno = ENOSPC;
		return -1;
	}
	button = &ui->keys[ui->key_count++];
	*button = (emulated_input_ui_button){
		.ui = ui,
		.label = _(spec->label),
		.code = spec->code,
	};
	object = button->object = aux_m3_button(parent, AUX_M3_BUTTON_TONAL, NULL,
						button->label);
	lv_obj_set_height(object, aux_m3_dp(42));
	lv_obj_set_flex_grow(object, 1);
	lv_obj_set_style_radius(object, aux_m3_dp(10), 0);
	lv_obj_set_style_pad_hor(object, aux_m3_dp(4), 0);
	lv_obj_set_style_pad_ver(object, aux_m3_dp(4), 0);
	(void)aux_lv_set_accessible_name(object, button->label);
	lv_obj_add_event_cb(object, key_clicked, LV_EVENT_CLICKED, button);
	if (!ui->ready)
		lv_obj_add_state(object, LV_STATE_DISABLED);
	return 0;
}

static void add_key_rows(emulated_input_ui *ui, lv_obj_t *parent,
			 size_t start, size_t count, size_t per_row)
{
	for (size_t offset = 0; offset < count; offset += per_row) {
		lv_obj_t *row = key_row(parent);
		size_t chunk = count - offset;

		if (chunk > per_row)
			chunk = per_row;
		for (size_t i = 0; i < chunk; i++) {
			if (add_key(ui, row, &key_specs[start + offset + i]) < 0)
				return;
		}
	}
}

static int add_modifier(emulated_input_ui *ui, lv_obj_t *parent,
			const struct modifier_spec *spec)
{
	emulated_input_ui_button *button;
	lv_obj_t *object;

	if (ui->modifier_count >= EMULATED_INPUT_UI_MODIFIER_MAX) {
		errno = ENOSPC;
		return -1;
	}
	button = &ui->modifiers[ui->modifier_count++];
	*button = (emulated_input_ui_button){
		.ui = ui,
		.label = _(spec->label),
		.modifier = spec->modifier,
		.is_modifier = true,
	};
	object = button->object = aux_m3_chip(parent, NULL, button->label, true);
	if (ui->model->modifiers & spec->modifier)
		lv_obj_add_state(object, LV_STATE_CHECKED);
	lv_obj_set_flex_grow(object, 1);
	(void)aux_lv_set_accessible_name(object, button->label);
	lv_obj_add_event_cb(object, modifier_value_changed, LV_EVENT_VALUE_CHANGED,
			    button);
	if (!ui->ready)
		lv_obj_add_state(object, LV_STATE_DISABLED);
	return 0;
}

void emulated_input_ui_init(emulated_input_ui*ui,
	emulated_input_model*model,bool ready,const char*device,int error){
	if(!ui)return;
	memset(ui,0,sizeof(*ui));
	ui->model=model;
	ui->ready=ready&&model;
	ui->error=error?:ENODEV;
	if(device)snprintf(ui->device_name,sizeof(ui->device_name),"%s",device);
}

void emulated_input_ui_build(lv_obj_t *screen, void *opaque)
{
	emulated_input_ui *ui = opaque;
	const aux_m3_scheme *scheme = aux_m3_scheme_current();
	lv_obj_t *page, *card, *row, *footer;
	char text[EMULATED_INPUT_NAME_MAX + 64];

	if (!ui || !screen || !ui->model)
		return;
	ui->screen = screen;
	/* The host builds again into a cleaned screen after a theme or language change. */
	ui->key_count = 0;
	ui->modifier_count = 0;
	lv_obj_remove_flag(screen, LV_OBJ_FLAG_SCROLLABLE);
	lv_obj_set_flex_flow(screen, LV_FLEX_FLOW_COLUMN);
	lv_obj_set_style_pad_all(screen, 0, 0);
	lv_obj_set_style_pad_row(screen, 0, 0);
	/* The keyboard fills the panel; keep it off the cutouts and rounded corners. */
	aux_m3_safe_area_pad(screen);
	lv_obj_set_style_bg_color(screen, scheme->surface_container_lowest, 0);
	lv_obj_set_style_bg_opa(screen, LV_OPA_COVER, 0);
	(void)aux_m3_app_bar(screen, NULL, _("Emulated Input"));
	page = aux_m3_page(screen);
	lv_obj_set_style_pad_hor(page, aux_m3_dp(14), 0);
	lv_obj_set_style_pad_ver(page, aux_m3_dp(12), 0);
	lv_obj_set_style_pad_row(page, aux_m3_dp(8), 0);

	card = aux_m3_card(page, AUX_M3_CARD_FILLED);
	lv_obj_set_width(card, LV_PCT(100));
	lv_obj_set_height(card, LV_SIZE_CONTENT);
	lv_obj_set_flex_flow(card, LV_FLEX_FLOW_COLUMN);
	lv_obj_set_style_pad_row(card, aux_m3_dp(4), 0);
	ui->device = aux_m3_text(card, AUX_M3_TEXT_TITLE, ui->ready ?
		_("Keyboard input is ready") : _("No keyboard input device"));
	lv_obj_set_width(ui->device, LV_PCT(100));
	if (ui->ready) {
		snprintf(text, sizeof(text), _("Device: %s"), ui->device_name);
		ui->hint = aux_m3_text(card, AUX_M3_TEXT_BODY,
			_("Keys go through the input service; no device node is opened."));
	} else {
		snprintf(text, sizeof(text), "%s", strerror(ui->error));
		ui->hint = aux_m3_text(card, AUX_M3_TEXT_BODY,
			_("Start the input service and allow this user to open a keyboard."));
	}
	lv_obj_set_width(ui->hint, LV_PCT(100));
	ui->status = aux_m3_text(card, AUX_M3_TEXT_BODY_SMALL, text);
	lv_obj_set_width(ui->status, LV_PCT(100));
	aux_m3_text_set_variant(ui->hint);
	if (!ui->ready)
		lv_obj_set_style_text_color(ui->status, scheme->error, 0);

	add_section(page, _("Modifiers"));
	row = key_row(page);
	for (size_t index = 0; index < sizeof(modifier_specs) / sizeof(modifier_specs[0]); index++)
		if (add_modifier(ui, row, &modifier_specs[index]) < 0)
			break;

	add_section(page, _("Function keys"));
	add_key_rows(ui, page, 0, 12, 6);

	add_section(page, _("Control & navigation"));
	add_key_rows(ui, page, 12, 4, 4);
	add_key_rows(ui, page, 16, 4, 4);
	add_key_rows(ui, page, 20, 6, 6);
	add_key_rows(ui, page, 26, 1, 1);

	add_section(page, _("Digits"));
	add_key_rows(ui, page, 27, 10, 5);

	add_section(page, _("Letters"));
	add_key_rows(ui, page, 37, 26, 7);

	footer = lv_obj_create(screen);
	lv_obj_remove_style_all(footer);
	lv_obj_set_width(footer, LV_PCT(100));
	lv_obj_set_height(footer, LV_SIZE_CONTENT);
	lv_obj_set_flex_flow(footer, LV_FLEX_FLOW_ROW);
	lv_obj_set_flex_align(footer, LV_FLEX_ALIGN_END, LV_FLEX_ALIGN_CENTER,
			      LV_FLEX_ALIGN_CENTER);
	lv_obj_set_style_bg_color(footer, scheme->surface_container_low, 0);
	lv_obj_set_style_bg_opa(footer, LV_OPA_COVER, 0);
	lv_obj_set_style_border_color(footer, scheme->outline_variant, 0);
	lv_obj_set_style_border_width(footer, aux_m3_dp(1), 0);
	lv_obj_set_style_border_side(footer, LV_BORDER_SIDE_TOP, 0);
	lv_obj_set_style_pad_hor(footer, aux_m3_dp(14), 0);
	lv_obj_set_style_pad_ver(footer, aux_m3_dp(8), 0);
	lv_obj_set_style_pad_column(footer, aux_m3_dp(8), 0);
	lv_obj_remove_flag(footer, LV_OBJ_FLAG_SCROLLABLE);
	ui->release = aux_m3_button(footer, AUX_M3_BUTTON_TEXT, LV_SYMBOL_REFRESH,
				    _("Release modifiers"));
	lv_obj_add_event_cb(ui->release, release_clicked, LV_EVENT_CLICKED, ui);
	if (!ui->ready)
		lv_obj_add_state(ui->release, LV_STATE_DISABLED);
	ui->exit = aux_m3_button(footer, AUX_M3_BUTTON_OUTLINED, LV_SYMBOL_CLOSE, _("Exit"));
	(void)aux_lv_set_accessible_name(ui->exit, _("Exit"));
	lv_obj_add_event_cb(ui->exit, exit_clicked, LV_EVENT_CLICKED, ui);
}

void emulated_input_ui_destroy(emulated_input_ui*ui){
	if(!ui)return;
	(void)emulated_input_model_release_modifiers(ui->model);
	ui->screen=NULL;
	ui->device=NULL;
	ui->hint=NULL;
	ui->status=NULL;
	ui->release=NULL;
	ui->exit=NULL;
	ui->exit_requested=false;
	ui->key_count=0;
	ui->modifier_count=0;
}

int emulated_input_ui_event(const struct window_event*event,void*opaque){
	emulated_input_ui*ui=opaque;
	(void)event;
	return ui&&ui->exit_requested?AUX_LV_APP_EVENT_QUIT:AUX_LV_APP_EVENT_NONE;
}

int emulated_input_ui_activate_key(emulated_input_ui*ui,uint16_t code){
	char text[96];
	const char*label=NULL;
	if(!ui||!ui->model){
		errno=EINVAL;
		return -1;
	}
	for(size_t index=0;index<ui->key_count;index++)
		if(ui->keys[index].code==code){label=ui->keys[index].label;break;}
	if(emulated_input_model_press_key(ui->model,code)<0){
		report_error(ui,_("Cannot inject key"));
		return -1;
	}
	snprintf(text,sizeof(text),_("Sent %s"),label?:_("key"));
	report_status(ui,text,false);
	return 0;
}

int emulated_input_ui_activate_modifier(emulated_input_ui*ui,
	uint32_t modifier,bool pressed){
	const char*label=NULL;
	char text[96];
	if(!ui||!ui->model){
		errno=EINVAL;
		return -1;
	}
	for(size_t index=0;index<ui->modifier_count;index++)
		if(ui->modifiers[index].modifier==modifier){
			label=ui->modifiers[index].label;
			lv_obj_t*object=ui->modifiers[index].object;
			if(emulated_input_model_set_modifier(ui->model,modifier,pressed)<0){
				if(pressed)lv_obj_remove_state(object,LV_STATE_CHECKED);
				else lv_obj_add_state(object,LV_STATE_CHECKED);
				report_error(ui,_("Cannot inject modifier"));
				return -1;
			}
			if(pressed)lv_obj_add_state(object,LV_STATE_CHECKED);
			else lv_obj_remove_state(object,LV_STATE_CHECKED);
			snprintf(text,sizeof(text),pressed?_("Pressed %s"):_("Released %s"),
				label?:_("modifier"));
			report_status(ui,text,false);
			return 0;
		}
	errno=EINVAL;
	return -1;
}

int emulated_input_ui_release_modifiers(emulated_input_ui*ui){
	if(!ui||!ui->model){
		errno=EINVAL;
		return -1;
	}
	if(emulated_input_model_release_modifiers(ui->model)<0){
		report_error(ui,_("Cannot release modifiers"));
		return -1;
	}
	for(size_t index=0;index<ui->modifier_count;index++)
		lv_obj_remove_state(ui->modifiers[index].object,LV_STATE_CHECKED);
	report_status(ui,_("Modifiers released"),false);
	return 0;
}

bool emulated_input_ui_has_exit(const emulated_input_ui*ui){
	return ui&&ui->exit;
}
