/* SPDX-License-Identifier: LGPL-3.0-or-later */

#include"lvgl-material-private.h"
#include<gui/bus.h>
#include<gui/form-factor.h>
#include<gui/i18n.h>
#include<gui/lvgl-fonts.h>
#include<gui/lvgl-window.h>
#include<errno.h>
#include<stdbool.h>
#include<stdint.h>
#include<stdlib.h>
#include<string.h>

typedef struct aux_m3_app_bar_state{
	lv_obj_t*bar;
	lv_obj_t*navigation;
	lv_obj_t*title;
	lv_obj_t*actions;
	lv_obj_t*header;
	lv_obj_t *backdrop;
	lv_obj_t*panel;
	lv_obj_t*overflow;
	lv_display_t*display;
	lv_obj_t*layer;
	lv_group_t *group;
	lv_obj_t **hidden_focus;
	size_t hidden_focus_count;
	size_t hidden_focus_capacity;
	int32_t saved_pad_top;
	bool pad_applied;
	bool handheld;
	int prefs_watch;
	struct aux_m3_app_bar_state*next;
}aux_m3_app_bar_state;

static aux_m3_app_bar_state*aux_m3_app_bar_states;

static aux_m3_app_bar_state*aux_m3_app_bar_find(lv_obj_t*bar){
	aux_m3_app_bar_state*state;
	for(state=aux_m3_app_bar_states;state;state=state->next)
		if(state->bar==bar)return state;
	return NULL;
}

static void aux_m3_app_bar_link(aux_m3_app_bar_state*state){
	if(!state)return;
	state->next=aux_m3_app_bar_states;
	aux_m3_app_bar_states=state;
}

static void aux_m3_app_bar_unlink(aux_m3_app_bar_state*state){
	aux_m3_app_bar_state**at;
	if(!state)return;
	for(at=&aux_m3_app_bar_states;*at;at=&(*at)->next)
		if(*at==state){
			*at=state->next;
			state->next=NULL;
			return;
		}
}

void aux_m3_app_bar_refresh_theme(void)
{
	const aux_m3_scheme *scheme = aux_m3_scheme_current();

	aux_m3_app_bar_state *state;

	if (!scheme)
		return;
	for (state = aux_m3_app_bar_states; state; state = state->next) {
		if (state->header) {
			lv_obj_set_style_bg_color(state->header, scheme->surface, 0);
			lv_obj_set_style_border_color(state->header,
						      scheme->outline_variant, 0);
		}
		if (state->panel)
			lv_obj_set_style_border_color(state->panel,
						      scheme->outline_variant, 0);
	}
}

/* Whether the bar is one of a phone's, by what the output says now; it stays as it is while that says nothing. */
static bool aux_m3_app_bar_handheld(const aux_m3_app_bar_state*state,lv_obj_t*parent){
	lv_display_t*display=parent?lv_obj_get_display(parent):NULL;
	aux_lv_window*window=display?aux_lv_window_for_display(display):NULL;
	gui_window_client*client=window?aux_lv_window_client(window):NULL;
	gui_window_caps caps;
	shell_prefs prefs;
	if(!client)return false;
	if(gui_window_client_get_caps(client,&caps)<0)return state->handheld;
	shell_prefs_init(&prefs);
	(void)shell_prefs_load(&prefs,NULL);
	return gui_form_factor_caps_mobile(prefs.mode,&caps);
}

static void aux_m3_overflow_focus(aux_m3_app_bar_state*state,bool enabled){
	if(!state||!state->overflow)return;
	if(enabled){
		if(state->group&&lv_obj_get_group(state->overflow)!=state->group)
			lv_group_add_obj(state->group,state->overflow);
	}else if(lv_obj_get_group(state->overflow))
		lv_group_remove_obj(state->overflow);
}

static void aux_m3_app_bar_hidden_focus(aux_m3_app_bar_state*state,lv_obj_t*object){
	lv_obj_t**objects;
	size_t capacity;

	if(!state||!object||!state->group)return;
	if(lv_obj_get_group(object)==state->group){
		if(state->hidden_focus_count==state->hidden_focus_capacity){
			capacity=state->hidden_focus_capacity?
				state->hidden_focus_capacity*2U:16U;
			if(capacity<state->hidden_focus_capacity||
				capacity>SIZE_MAX/sizeof(*objects))return;
			objects=realloc(state->hidden_focus,capacity*sizeof(*objects));
			if(!objects)return;
			state->hidden_focus = objects;
			state->hidden_focus_capacity = capacity;
		}
		state->hidden_focus[state->hidden_focus_count++]=object;
		lv_group_remove_obj(object);
	}
	for(uint32_t index=0;index<lv_obj_get_child_count(object);index++)
		aux_m3_app_bar_hidden_focus(state,
			lv_obj_get_child(object,(int32_t)index));
}

static void aux_m3_app_bar_restore_hidden_focus(aux_m3_app_bar_state*state){
	if(!state||!state->group)return;
	for(size_t index=0;index<state->hidden_focus_count;index++)
		if(lv_obj_is_valid(state->hidden_focus[index])&&
			lv_obj_get_group(state->hidden_focus[index])!=state->group)
			lv_group_add_obj(state->group, state->hidden_focus[index]);
	free(state->hidden_focus);
	state->hidden_focus = NULL;
	state->hidden_focus_count = 0;
	state->hidden_focus_capacity = 0;
}

void aux_m3_app_bar_remove_focus(lv_obj_t*object){
	aux_m3_app_bar_state*state;
	size_t last;

	if(!object)return;
	for(state=aux_m3_app_bar_states;state;state=state->next)
		for(size_t index=0;index<state->hidden_focus_count;index++)
			if(state->hidden_focus[index]==object){
				last = --state->hidden_focus_count;
				state->hidden_focus[index] = state->hidden_focus[last];
				break;
			}
	if(lv_obj_get_group(object))lv_group_remove_obj(object);
}

static void aux_m3_app_bar_apply_pad(aux_m3_app_bar_state*state,bool enable){
	lv_obj_t*parent=state&&state->bar?lv_obj_get_parent(state->bar):NULL;
	if(!parent)return;
	if(enable&&!state->pad_applied){
		state->saved_pad_top=lv_obj_get_style_pad_top(parent,0);
		lv_obj_set_style_pad_top(parent,state->saved_pad_top+aux_m3_dp(56),0);
		state->pad_applied=true;
	}else if(!enable&&state->pad_applied){
		lv_obj_set_style_pad_top(parent,state->saved_pad_top,0);
		state->pad_applied=false;
	}
}

static void aux_m3_overflow_title_marker(lv_event_t *event)
{
	(void)event;
}

static bool aux_m3_is_overflow_title(lv_obj_t *obj)
{
	uint32_t count;

	if (!obj)
		return false;
	count = lv_obj_get_event_count(obj);
	for (uint32_t i = 0; i < count; i++) {
		lv_event_dsc_t *dsc = lv_obj_get_event_dsc(obj, i);

		if (dsc && lv_event_dsc_get_cb(dsc) == aux_m3_overflow_title_marker)
			return true;
	}
	return false;
}

static lv_obj_t *aux_m3_find_overflow_title(lv_obj_t *button)
{
	uint32_t count = button ? lv_obj_get_child_count(button) : 0;

	for (uint32_t i = 0; i < count; i++) {
		lv_obj_t *child = lv_obj_get_child(button, (int32_t)i);

		if (aux_m3_is_overflow_title(child))
			return child;
	}
	return NULL;
}

static const char *aux_m3_symbol_fallback_title(const char *icon)
{
	if (!icon || !icon[0])
		return NULL;
	if (!strcmp(icon, LV_SYMBOL_REFRESH))
		return _("Refresh");
	if (!strcmp(icon, LV_SYMBOL_PAUSE))
		return _("Pause");
	if (!strcmp(icon, LV_SYMBOL_PLAY))
		return _("Play");
	if (!strcmp(icon, LV_SYMBOL_PLUS))
		return _("Add");
	if (!strcmp(icon, LV_SYMBOL_LIST))
		return _("More");
	if (!strcmp(icon, LV_SYMBOL_SETTINGS))
		return _("Settings");
	if (!strcmp(icon, LV_SYMBOL_DIRECTORY))
		return _("Open");
	if (!strcmp(icon, LV_SYMBOL_HOME))
		return _("Home");
	if (!strcmp(icon, LV_SYMBOL_DRIVE))
		return _("Device");
	if (!strcmp(icon, LV_SYMBOL_DOWN))
		return _("Bottom");
	if (!strcmp(icon, LV_SYMBOL_UP))
		return _("Up");
	if (!strcmp(icon, LV_SYMBOL_EDIT))
		return _("Edit");
	if (!strcmp(icon, LV_SYMBOL_TRASH))
		return _("Delete");
	if (!strcmp(icon, LV_SYMBOL_SAVE))
		return _("Save");
	if (!strcmp(icon, LV_SYMBOL_COPY))
		return _("Copy");
	return NULL;
}

static const char *aux_m3_overflow_action_title(lv_obj_t *obj)
{
	const char *name = aux_lv_get_accessible_name(obj);
	lv_obj_t *first;

	if (name && name[0])
		return name;
	first = lv_obj_get_child(obj, 0);
	if (first && lv_obj_check_type(first, &lv_label_class))
		return aux_m3_symbol_fallback_title(lv_label_get_text(first));
	return NULL;
}

static void aux_m3_app_bar_style_item(lv_obj_t *obj, bool menu)
{
	uint32_t count;
	lv_obj_t *title_label;

	if (!obj || !lv_obj_check_type(obj, &lv_button_class))
		return;
	title_label = aux_m3_find_overflow_title(obj);
	if (!menu) {
		if (title_label)
			lv_obj_delete(title_label);
		lv_obj_set_size(obj, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
		lv_obj_set_flex_align(obj, LV_FLEX_ALIGN_CENTER,
				      LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
		lv_obj_remove_local_style_prop(obj, LV_STYLE_PAD_LEFT, 0);
		lv_obj_remove_local_style_prop(obj, LV_STYLE_PAD_RIGHT, 0);
		lv_obj_remove_local_style_prop(obj, LV_STYLE_PAD_COLUMN, 0);
		lv_obj_remove_local_style_prop(obj, LV_STYLE_RADIUS, 0);
		lv_obj_remove_local_style_prop(obj, LV_STYLE_MIN_WIDTH, 0);
		return;
	}
	lv_obj_set_width(obj, LV_PCT(100));
	lv_obj_set_height(obj, aux_m3_dp(48));
	lv_obj_set_flex_align(obj, LV_FLEX_ALIGN_START,
			      LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
	lv_obj_set_style_pad_hor(obj, aux_m3_dp(12), 0);
	lv_obj_set_style_pad_column(obj, aux_m3_dp(12), 0);
	lv_obj_set_style_radius(obj, aux_m3_dp(8), 0);
	count = lv_obj_get_child_count(obj);
	if (title_label) {
		const char *name = aux_m3_overflow_action_title(obj);

		if (name && name[0])
			lv_label_set_text(title_label, name);
		return;
	}
	/* Add a visible action title for icon-only buttons. */
	if (count == 1U) {
		const char *name = aux_m3_overflow_action_title(obj);

		if (name && name[0]) {
			lv_obj_t *lbl = lv_label_create(obj);

			if (lbl) {
				lv_label_set_text(lbl, name);
				lv_obj_set_style_text_font(lbl, aux_lv_font_px(15), 0);
				lv_label_set_long_mode(lbl, LV_LABEL_LONG_DOT);
				lv_obj_set_flex_grow(lbl, 1);
				lv_obj_remove_flag(lbl, LV_OBJ_FLAG_CLICKABLE);
				lv_obj_add_event_cb(lbl, aux_m3_overflow_title_marker,
						    LV_EVENT_DELETE, NULL);
			}
		}
	}
}

static void aux_m3_app_bar_style_panel_items(aux_m3_app_bar_state *state, bool menu)
{
	uint32_t count;

	if (!state || !state->panel)
		return;
	if (state->actions) {
		if (menu) {
			lv_obj_set_width(state->actions, LV_PCT(100));
			lv_obj_set_flex_flow(state->actions, LV_FLEX_FLOW_COLUMN);
			lv_obj_set_flex_align(state->actions, LV_FLEX_ALIGN_START,
					      LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START);
			lv_obj_set_style_pad_row(state->actions, aux_m3_dp(2), 0);
		} else {
			lv_obj_set_size(state->actions, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
			lv_obj_set_flex_flow(state->actions, LV_FLEX_FLOW_ROW);
			lv_obj_set_flex_align(state->actions, LV_FLEX_ALIGN_START,
					      LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
			lv_obj_set_style_pad_column(state->actions, aux_m3_dp(4), 0);
		}
		count = lv_obj_get_child_count(state->actions);
		for (uint32_t i = 0; i < count; i++)
			aux_m3_app_bar_style_item(lv_obj_get_child(state->actions, (int32_t)i), menu);
	}
	count = lv_obj_get_child_count(state->panel);
	for (uint32_t i = 0; i < count; i++) {
		lv_obj_t *child = lv_obj_get_child(state->panel, (int32_t)i);

		if (child != state->actions)
			aux_m3_app_bar_style_item(child, menu);
	}
}

static void aux_m3_app_bar_deleted(lv_event_t*event){
	aux_m3_app_bar_state*state=lv_event_get_user_data(event);
	if(!state)return;
	aux_m3_app_bar_apply_pad(state,false);
	aux_m3_app_bar_unlink(state);
	if(state->prefs_watch>=0){
		(void)ipcbus_close(state->prefs_watch);
		state->prefs_watch=-1;
	}
	/* The display deletes its top layer before its screen. */
	if(state->display&&state->layer&&
		lv_display_get_layer_top(state->display)==state->layer){
		if(state->header)lv_obj_delete(state->header);
		if (state->backdrop)
			lv_obj_delete(state->backdrop);
		if(state->panel)lv_obj_delete(state->panel);
		if(state->overflow)lv_obj_delete(state->overflow);
	}
	free(state->hidden_focus);
	free(state);
}

static void aux_m3_app_bar_panel_close(aux_m3_app_bar_state *state);

static void aux_m3_app_bar_backdrop_clicked(lv_event_t *event)
{
	aux_m3_app_bar_state *state = lv_event_get_user_data(event);

	aux_m3_app_bar_panel_close(state);
}

static void aux_m3_app_bar_overflow(lv_event_t*event){
	aux_m3_app_bar_state*state=lv_event_get_user_data(event);
	if(!state||!state->panel)return;
	if (lv_obj_has_flag(state->panel, LV_OBJ_FLAG_HIDDEN)) {
		aux_m3_app_bar_style_panel_items(state, true);
		if (state->backdrop) {
			lv_obj_clear_flag(state->backdrop, LV_OBJ_FLAG_HIDDEN);
			lv_obj_move_foreground(state->backdrop);
		}
		lv_obj_clear_flag(state->panel, LV_OBJ_FLAG_HIDDEN);
		lv_obj_move_foreground(state->panel);
		if (state->overflow)
			lv_obj_move_foreground(state->overflow);
		lv_obj_update_layout(state->panel);
		aux_m3_app_bar_restore_hidden_focus(state);
	} else {
		aux_m3_app_bar_panel_close(state);
	}
}

static void aux_m3_app_bar_panel_close(aux_m3_app_bar_state*state){
	if(!state||!state->panel||lv_obj_has_flag(state->panel,LV_OBJ_FLAG_HIDDEN))return;
	lv_obj_add_flag(state->panel,LV_OBJ_FLAG_HIDDEN);
	if (state->backdrop)
		lv_obj_add_flag(state->backdrop, LV_OBJ_FLAG_HIDDEN);
	aux_m3_app_bar_hidden_focus(state,state->panel);
	if (state->display) {
		lv_obj_t *scr = lv_display_get_screen_active(state->display);

		if (scr)
			lv_obj_invalidate(scr);
	}
}

static void aux_m3_app_bar_item_clicked(lv_event_t*event){
	aux_m3_app_bar_state*state=lv_event_get_user_data(event);
	if(state&&state->handheld)aux_m3_app_bar_panel_close(state);
}

static bool aux_m3_app_bar_portrait_nav(aux_m3_app_bar_state *state)
{
	aux_lv_window *window;
	gui_window_client *client;

	if (!state || !state->navigation || !state->display)
		return false;
	window = aux_lv_window_for_display(state->display);
	client = window ? aux_lv_window_client(window) : NULL;
	if (!client)
		return false;
	return client->caps.height > client->caps.width;
}

static void aux_m3_app_bar_sync_handheld(aux_m3_app_bar_state*state){
	lv_obj_t*child;
	int32_t index;
	bool controls=false,has_title=false;
	bool nav_in_header;
	const char*title_text;
	if(!state||!state->bar||!state->panel)return;
	nav_in_header = aux_m3_app_bar_portrait_nav(state);
	/* Applications may add controls directly to the bar, so collect them too. */
	for(index=0;index<(int32_t)lv_obj_get_child_count(state->bar);){
		child=lv_obj_get_child(state->bar,index);
		if (child == state->title || child == state->actions ||
		    (nav_in_header && child == state->navigation)) {
			index++;
			continue;
		}
		lv_obj_set_parent(child,state->panel);
	}
	if(state->actions&&lv_obj_get_child_count(state->actions)){
		if(lv_obj_get_parent(state->actions)!=state->panel)
			lv_obj_set_parent(state->actions,state->panel);
		controls=true;
	}
	for(index=0;index<(int32_t)lv_obj_get_child_count(state->panel);index++){
		child=lv_obj_get_child(state->panel,index);
		if(child!=state->actions)controls=true;
	}
	title_text=state->title?lv_label_get_text(state->title):NULL;
	has_title=title_text&&title_text[0];
	if (controls || has_title || nav_in_header) {
		if(state->header){
			if (nav_in_header) {
				aux_m3_app_bar_style_item(state->navigation, false);
				if (lv_obj_get_parent(state->navigation) != state->header)
					lv_obj_set_parent(state->navigation, state->header);
				lv_obj_move_to_index(state->navigation, 0);
				lv_obj_set_size(state->navigation, aux_m3_dp(48), aux_m3_dp(48));
				lv_obj_set_style_pad_all(state->navigation, 0, 0);
				lv_obj_set_style_pad_left(state->header, aux_m3_dp(4), 0);
				lv_obj_set_style_pad_column(state->header, aux_m3_dp(4), 0);
			} else {
				lv_obj_set_style_pad_left(state->header, aux_m3_dp(16), 0);
				lv_obj_set_style_pad_column(state->header, 0, 0);
			}
			if(state->title&&lv_obj_get_parent(state->title)!=state->header){
				lv_obj_set_parent(state->title,state->header);
				lv_obj_set_style_pad_left(state->title,0,0);
			}
			if (nav_in_header && state->title)
				lv_obj_move_to_index(state->title, 1);
			lv_obj_set_style_pad_right(
				state->header,aux_m3_dp(controls?60:16),0
			);
			lv_obj_clear_flag(state->header,LV_OBJ_FLAG_HIDDEN);
		}
		aux_m3_app_bar_apply_pad(state,true);
	}else{
		if(state->header){
			if(state->title&&lv_obj_get_parent(state->title)==state->header){
				lv_obj_set_parent(state->title,state->bar);
				if(!state->navigation)
					lv_obj_set_style_pad_left(state->title,aux_m3_dp(8),0);
			}
			lv_obj_add_flag(state->header,LV_OBJ_FLAG_HIDDEN);
		}
		aux_m3_app_bar_apply_pad(state,false);
	}
	if(controls){
		aux_m3_app_bar_style_panel_items(state, true);
		lv_obj_clear_flag(state->overflow,LV_OBJ_FLAG_HIDDEN);
		aux_m3_overflow_focus(state, true);
		if (state->backdrop)
			lv_obj_add_flag(state->backdrop, LV_OBJ_FLAG_HIDDEN);
		lv_obj_clear_flag(state->panel,LV_OBJ_FLAG_HIDDEN);
		lv_obj_add_flag(state->panel,LV_OBJ_FLAG_HIDDEN);
		aux_m3_app_bar_hidden_focus(state, state->panel);
	}else{
		if (state->backdrop)
			lv_obj_add_flag(state->backdrop, LV_OBJ_FLAG_HIDDEN);
		if (state->panel)
			lv_obj_add_flag(state->panel, LV_OBJ_FLAG_HIDDEN);
		lv_obj_add_flag(state->overflow, LV_OBJ_FLAG_HIDDEN);
		aux_m3_overflow_focus(state, false);
	}
}

static void aux_m3_app_bar_restore_desktop(aux_m3_app_bar_state*state){
	lv_obj_t*child;
	int32_t target;
	if(!state||!state->bar||!state->panel)return;
	aux_m3_app_bar_style_panel_items(state, false);
	if (state->backdrop)
		lv_obj_add_flag(state->backdrop, LV_OBJ_FLAG_HIDDEN);
	if(state->header){
		if (state->navigation &&
		    lv_obj_get_parent(state->navigation) == state->header) {
			lv_obj_set_parent(state->navigation, state->bar);
			lv_obj_move_to_index(state->navigation, 0);
		}
		if(state->title&&lv_obj_get_parent(state->title)==state->header){
			lv_obj_set_parent(state->title,state->bar);
			if(!state->navigation)
				lv_obj_set_style_pad_left(state->title,aux_m3_dp(8),0);
		}
		lv_obj_add_flag(state->header,LV_OBJ_FLAG_HIDDEN);
	}
	aux_m3_app_bar_apply_pad(state,false);
	target=state->navigation?1:0;
	while(lv_obj_get_child_count(state->panel)){
		child=lv_obj_get_child(state->panel,0);
		if(child==state->actions){
			lv_obj_set_parent(child,state->bar);
			break;
		}
		lv_obj_set_parent(child,state->bar);
		if(child==state->navigation)lv_obj_move_to_index(child,0);
		else lv_obj_move_to_index(child,target++);
	}
	if(state->title)lv_obj_move_to_index(state->title,target++);
	if(state->actions)lv_obj_move_to_index(state->actions,target);
	lv_obj_clear_flag(state->bar,LV_OBJ_FLAG_HIDDEN);
	lv_obj_set_height(state->bar,aux_m3_dp(64));
	lv_obj_set_style_pad_hor(state->bar,aux_m3_dp(8),0);
	lv_obj_set_style_pad_column(state->bar,aux_m3_dp(4),0);
	lv_obj_add_flag(state->panel,LV_OBJ_FLAG_HIDDEN);
	lv_obj_add_flag(state->overflow,LV_OBJ_FLAG_HIDDEN);
	aux_m3_overflow_focus(state, false);
	aux_m3_app_bar_restore_hidden_focus(state);
	state->handheld=false;
}

static void aux_m3_app_bar_sync_mode(aux_m3_app_bar_state*state){
	bool handheld;
	if(!state||!state->bar)return;
	handheld=aux_m3_app_bar_handheld(state,lv_obj_get_parent(state->bar));
	if(handheld){
		if(!state->handheld){
			state->handheld=true;
			lv_obj_add_flag(state->bar,LV_OBJ_FLAG_HIDDEN);
			lv_obj_set_height(state->bar,0);
			lv_obj_set_style_pad_all(state->bar,0,0);
		}
		aux_m3_app_bar_sync_handheld(state);
	}else if(state->handheld)aux_m3_app_bar_restore_desktop(state);
	else{
		lv_obj_add_flag(state->panel,LV_OBJ_FLAG_HIDDEN);
		lv_obj_add_flag(state->overflow,LV_OBJ_FLAG_HIDDEN);
		aux_m3_overflow_focus(state, false);
	}
}

void aux_m3_app_bar_follow_output(void){
	for(aux_m3_app_bar_state*state=aux_m3_app_bar_states;state;state=state->next)
		aux_m3_app_bar_sync_mode(state);
}

static void aux_m3_app_bar_prefs_saved(
	int bus,int watch,const ipcbus_message*message,void*userdata
){
	aux_m3_app_bar_state*state=userdata;
	(void)bus,(void)watch;
	if(state&&shell_prefs_changed(message))aux_m3_app_bar_sync_mode(state);
}

static void aux_m3_app_bar_watch_prefs(aux_m3_app_bar_state*state){
	int bus;
	if(!state)return;
	state->prefs_watch=-1;
	if((bus=gui_bus())>=0)
		state->prefs_watch=shell_prefs_watch(bus,aux_m3_app_bar_prefs_saved,state);
}

/* A layout box inside a component: invisible, and taps reach the component. */
static lv_obj_t*aux_m3_box(lv_obj_t*parent,lv_flex_flow_t flow){
	lv_obj_t*box=lv_obj_create(parent);
	lv_obj_remove_flag(box,LV_OBJ_FLAG_CLICKABLE);
	lv_obj_remove_flag(box,LV_OBJ_FLAG_SCROLLABLE);
	lv_obj_add_flag(box,LV_OBJ_FLAG_EVENT_BUBBLE);
	lv_obj_set_size(box,LV_SIZE_CONTENT,LV_SIZE_CONTENT);
	lv_obj_set_flex_flow(box,flow);
	lv_obj_set_flex_align(box,LV_FLEX_ALIGN_START,LV_FLEX_ALIGN_CENTER,LV_FLEX_ALIGN_CENTER);
	return box;
}

/* Plain objects stay out of the keyboard's way; a component row joins it. */
static void aux_m3_focusable(lv_obj_t*obj){
	lv_group_t*group=lv_group_get_default();
	if(group){
		lv_obj_add_flag(obj,LV_OBJ_FLAG_SCROLL_ON_FOCUS);
		lv_group_add_obj(group,obj);
	}
}

static const lv_font_t*aux_m3_role_font(aux_m3_text_role role){
	switch(role){
		case AUX_M3_TEXT_HEADLINE:return aux_lv_font_px(28);
		case AUX_M3_TEXT_TITLE:return aux_lv_font_px(22);
		case AUX_M3_TEXT_TITLE_MEDIUM:return aux_lv_font_px(16);
		case AUX_M3_TEXT_BODY:return aux_lv_font_px(16);
		case AUX_M3_TEXT_BODY_SMALL:return aux_lv_font_px(14);
		case AUX_M3_TEXT_LABEL:return aux_lv_font_px(14);
	}
	return aux_lv_font_normal();
}

void aux_m3_text_set_role(lv_obj_t*label,aux_m3_text_role role){
	if(label)lv_obj_set_style_text_font(label,aux_m3_role_font(role),0);
}

void aux_m3_text_set_variant(lv_obj_t*label){
	if(label)lv_obj_add_style(label,&aux_m3_styles_get()->text_variant,0);
}

lv_obj_t*aux_m3_text(lv_obj_t*parent,aux_m3_text_role role,const char*text){
	lv_obj_t*label=lv_label_create(parent);
	lv_label_set_text(label,text?text:"");
	aux_m3_text_set_role(label,role);
	return label;
}

static const lv_style_t*aux_m3_kind_style(const aux_m3_styles*s,aux_m3_button_kind kind){
	switch(kind){
		case AUX_M3_BUTTON_FILLED:return NULL;
		case AUX_M3_BUTTON_TONAL:return &s->button_tonal;
		case AUX_M3_BUTTON_OUTLINED:return &s->button_outlined;
		case AUX_M3_BUTTON_TEXT:return &s->button_text;
		case AUX_M3_BUTTON_ELEVATED:return &s->button_elevated;
		case AUX_M3_BUTTON_ICON:return &s->button_icon;
		case AUX_M3_BUTTON_ERROR:return &s->button_error;
	}
	return NULL;
}

/* Transparent kinds show the press as a tinted layer, not by darkening a fill. */
static const lv_style_t*aux_m3_kind_layer(const aux_m3_styles*s,aux_m3_button_kind kind){
	switch(kind){
		case AUX_M3_BUTTON_OUTLINED:
		case AUX_M3_BUTTON_TEXT:return &s->state_layer_primary;
		case AUX_M3_BUTTON_ICON:return &s->state_layer;
		default:return NULL;
	}
}

void aux_m3_button_set_kind(lv_obj_t*button,aux_m3_button_kind kind){
	const aux_m3_styles*s=aux_m3_styles_get();
	const lv_style_t*style,*layer;
	if(!button)return;
	for(int other=AUX_M3_BUTTON_FILLED;other<=AUX_M3_BUTTON_ERROR;other++){
		if((style=aux_m3_kind_style(s,(aux_m3_button_kind)other)))
			lv_obj_remove_style(button,style,LV_PART_ANY|LV_STATE_ANY);
		if((layer=aux_m3_kind_layer(s,(aux_m3_button_kind)other)))
			lv_obj_remove_style(button,layer,LV_PART_ANY|LV_STATE_ANY);
	}
	lv_obj_remove_style(button,&s->button_disabled_clear,LV_PART_ANY|LV_STATE_ANY);
	if((style=aux_m3_kind_style(s,kind)))lv_obj_add_style(button,style,0);
	if((layer=aux_m3_kind_layer(s,kind))){
		lv_obj_add_style(button,layer,LV_STATE_PRESSED);
		lv_obj_add_style(button,&s->button_disabled_clear,LV_STATE_DISABLED);
	}
}

lv_obj_t*aux_m3_button(
	lv_obj_t*parent,aux_m3_button_kind kind,const char*icon,const char*label
){
	lv_obj_t*button=lv_button_create(parent);
	lv_obj_set_flex_flow(button,LV_FLEX_FLOW_ROW);
	lv_obj_set_flex_align(button,LV_FLEX_ALIGN_CENTER,LV_FLEX_ALIGN_CENTER,LV_FLEX_ALIGN_CENTER);
	if(icon)lv_label_set_text(lv_label_create(button),icon);
	if(label&&kind!=AUX_M3_BUTTON_ICON)lv_label_set_text(lv_label_create(button),label);
	aux_m3_button_set_kind(button,kind);
	return button;
}

lv_obj_t*aux_m3_button_label(lv_obj_t*button){
	int32_t count=button?(int32_t)lv_obj_get_child_count(button):0;

	for (int32_t i = count - 1; i >= 0; i--) {
		lv_obj_t *child = lv_obj_get_child(button, i);

		if (child && lv_obj_check_type(child, &lv_label_class) &&
		    !aux_m3_is_overflow_title(child))
			return child;
	}
	return NULL;
}

lv_obj_t*aux_m3_card(lv_obj_t*parent,aux_m3_card_kind kind){
	const aux_m3_styles*s=aux_m3_styles_get();
	lv_obj_t*card=lv_obj_create(parent);
	const lv_style_t*style=&s->card_filled;
	if(kind==AUX_M3_CARD_OUTLINED)style=&s->card_outlined;
	else if(kind==AUX_M3_CARD_ELEVATED)style=&s->card_elevated;
	lv_obj_add_style(card,style,0);
	lv_obj_remove_flag(card,LV_OBJ_FLAG_SCROLLABLE);
	lv_obj_add_flag(card, LV_OBJ_FLAG_SCROLL_CHAIN_VER);
	lv_obj_set_size(card,LV_PCT(100),LV_SIZE_CONTENT);
	lv_obj_set_flex_flow(card,LV_FLEX_FLOW_COLUMN);
	lv_obj_set_style_pad_row(card,aux_m3_dp(8),0);
	return card;
}

lv_obj_t*aux_m3_app_bar(lv_obj_t*parent,const char*navigation_icon,const char*title){
	lv_obj_t*bar=aux_m3_box(parent,LV_FLEX_FLOW_ROW);
	lv_obj_t*label,*actions;
	aux_m3_app_bar_state*state;
	lv_obj_add_style(bar,&aux_m3_styles_get()->app_bar,0);
	lv_obj_set_size(bar,LV_PCT(100),aux_m3_dp(64));
	if (navigation_icon) {
		lv_obj_t *nav_btn = aux_m3_button(bar, AUX_M3_BUTTON_ICON,
						  navigation_icon, NULL);

		if (nav_btn && !strcmp(navigation_icon, LV_SYMBOL_LEFT))
			(void)aux_lv_set_accessible_name(nav_btn, _("Back"));
	}
	label=aux_m3_text(bar,AUX_M3_TEXT_TITLE,title);
	lv_label_set_long_mode(label,LV_LABEL_LONG_DOT);
	lv_obj_set_flex_grow(label,1);
	if(!navigation_icon)lv_obj_set_style_pad_left(label,aux_m3_dp(8),0);
	actions=aux_m3_box(bar,LV_FLEX_FLOW_ROW);
	lv_obj_set_style_pad_column(actions,aux_m3_dp(4),0);
	if(!(state=calloc(1,sizeof(*state))))return bar;
	state->prefs_watch=-1;
	state->bar=bar,state->navigation=navigation_icon?lv_obj_get_child(bar,0):NULL,
		state->title=label,state->actions=actions;
	state->display=lv_obj_get_display(parent);
	state->group = lv_group_get_default();
	state->layer=state->display?lv_display_get_layer_top(state->display):NULL;
	if(!state->layer){
		free(state);
		return bar;
	}
	state->header=lv_obj_create(state->layer);
	if(!state->header){
		free(state);
		return bar;
	}
	lv_obj_set_size(state->header,LV_PCT(100),aux_m3_dp(56));
	lv_obj_set_style_bg_color(state->header,aux_m3_scheme_current()->surface,0);
	lv_obj_set_style_bg_opa(state->header,LV_OPA_COVER,0);
	lv_obj_set_style_border_side(state->header,LV_BORDER_SIDE_BOTTOM,0);
	lv_obj_set_style_border_width(state->header,1,0);
	lv_obj_set_style_border_color(state->header,aux_m3_scheme_current()->outline_variant,0);
	lv_obj_set_style_pad_left(state->header,aux_m3_dp(16),0);
	lv_obj_set_style_pad_right(state->header,aux_m3_dp(60),0);
	lv_obj_set_style_pad_ver(state->header,0,0);
	lv_obj_set_flex_flow(state->header,LV_FLEX_FLOW_ROW);
	lv_obj_set_flex_align(state->header,LV_FLEX_ALIGN_START,LV_FLEX_ALIGN_CENTER,LV_FLEX_ALIGN_CENTER);
	lv_obj_remove_flag(state->header,LV_OBJ_FLAG_CLICKABLE|LV_OBJ_FLAG_SCROLLABLE);
	lv_obj_add_flag(state->header,LV_OBJ_FLAG_IGNORE_LAYOUT|LV_OBJ_FLAG_HIDDEN);
	lv_obj_align(state->header,LV_ALIGN_TOP_MID,0,0);
	state->backdrop = lv_obj_create(state->layer);
	if (state->backdrop) {
		lv_obj_remove_style_all(state->backdrop);
		lv_obj_set_size(state->backdrop, LV_PCT(100), LV_PCT(100));
		lv_obj_set_style_bg_color(state->backdrop, lv_color_black(), 0);
		lv_obj_set_style_bg_opa(state->backdrop, LV_OPA_20, 0);
		lv_obj_remove_flag(state->backdrop, LV_OBJ_FLAG_SCROLLABLE);
		lv_obj_add_flag(state->backdrop,
				LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_IGNORE_LAYOUT |
				LV_OBJ_FLAG_HIDDEN);
		lv_obj_add_event_cb(state->backdrop, aux_m3_app_bar_backdrop_clicked,
				    LV_EVENT_CLICKED, state);
	}
	state->panel = lv_obj_create(state->layer);
	if (!state->panel) {
		if (state->backdrop)
			lv_obj_delete(state->backdrop);
		lv_obj_delete(state->header);
		free(state);
		return bar;
	}
	lv_obj_add_style(state->panel, &aux_m3_styles_get()->menu_surface, 0);
	{
		int32_t disp_w = state->display ?
			lv_display_get_horizontal_resolution(state->display) : 0;
		int32_t panel_w = aux_m3_dp(240);

		if (disp_w > aux_m3_dp(16) && panel_w > disp_w - aux_m3_dp(16))
			panel_w = disp_w - aux_m3_dp(16);
		lv_obj_set_width(state->panel, panel_w);
	}
	lv_obj_set_height(state->panel, LV_SIZE_CONTENT);
	lv_obj_set_style_max_height(state->panel, LV_PCT(75), 0);
	lv_obj_set_flex_flow(state->panel, LV_FLEX_FLOW_COLUMN);
	lv_obj_set_flex_align(
		state->panel, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START
	);
	lv_obj_set_style_pad_all(state->panel, aux_m3_dp(6), 0);
	lv_obj_set_style_pad_row(state->panel, aux_m3_dp(2), 0);
	lv_obj_set_style_radius(state->panel, aux_m3_dp(12), 0);
	lv_obj_set_style_border_width(state->panel, aux_m3_dp(1), 0);
	lv_obj_set_style_border_color(state->panel, aux_m3_scheme_current()->outline_variant, 0);
	lv_obj_set_scroll_dir(state->panel, LV_DIR_VER);
	lv_obj_set_scrollbar_mode(state->panel, LV_SCROLLBAR_MODE_AUTO);
	lv_obj_add_flag(state->panel, LV_OBJ_FLAG_IGNORE_LAYOUT | LV_OBJ_FLAG_HIDDEN);
	lv_obj_align(state->panel, LV_ALIGN_TOP_RIGHT, -aux_m3_dp(8), aux_m3_dp(56));
	state->overflow=aux_m3_button(state->layer,AUX_M3_BUTTON_ICON,LV_SYMBOL_BARS,NULL);
	if(!state->overflow){
		if (state->backdrop)
			lv_obj_delete(state->backdrop);
		lv_obj_delete(state->header);
		lv_obj_delete(state->panel);
		free(state);
		return bar;
	}
	lv_obj_set_size(state->overflow,aux_m3_dp(48),aux_m3_dp(48));
	lv_obj_add_flag(state->overflow,LV_OBJ_FLAG_IGNORE_LAYOUT);
	lv_obj_add_flag(state->overflow,LV_OBJ_FLAG_HIDDEN);
	lv_obj_align(state->overflow,LV_ALIGN_TOP_RIGHT,-aux_m3_dp(4),aux_m3_dp(4));
	(void)aux_lv_set_accessible_name(state->overflow,_("More actions"));
	lv_obj_add_event_cb(state->overflow,aux_m3_app_bar_overflow,LV_EVENT_CLICKED,state);
	if(state->navigation)
		lv_obj_add_event_cb(state->navigation,aux_m3_app_bar_item_clicked,LV_EVENT_CLICKED,state);
	lv_obj_add_event_cb(bar,aux_m3_app_bar_deleted,LV_EVENT_DELETE,state);
	state->handheld=false;
	aux_m3_app_bar_link(state);
	aux_m3_app_bar_watch_prefs(state);
	aux_m3_app_bar_sync_mode(state);
	return bar;
}

lv_obj_t*aux_m3_app_bar_navigation(lv_obj_t*bar){
	aux_m3_app_bar_state*state=aux_m3_app_bar_find(bar);
	if(state){
		aux_m3_app_bar_sync_mode(state);
		return state->navigation;
	}
	return bar&&lv_obj_get_child_count(bar)==3U?lv_obj_get_child(bar,0):NULL;
}

lv_obj_t*aux_m3_app_bar_title(lv_obj_t*bar){
	aux_m3_app_bar_state*state=aux_m3_app_bar_find(bar);
	return state?state->title:(bar?lv_obj_get_child(bar,-2):NULL);
}

lv_obj_t*aux_m3_app_bar_action_kind(
	lv_obj_t*bar,aux_m3_button_kind kind,const char*icon,const char*label
){
	aux_m3_app_bar_state*state=aux_m3_app_bar_find(bar);
	lv_obj_t*actions=state?state->actions:(bar?lv_obj_get_child(bar,-1):NULL);
	lv_obj_t*button;
	if(!actions)return NULL;
	button=aux_m3_button(actions,kind,icon,label);
	if(state){
		lv_obj_add_event_cb(button,aux_m3_app_bar_item_clicked,LV_EVENT_CLICKED,state);
		aux_m3_app_bar_sync_mode(state);
	}
	return button;
}

lv_obj_t*aux_m3_app_bar_action(lv_obj_t*bar,const char*icon,const char*label){
	return aux_m3_app_bar_action_kind(bar,label?AUX_M3_BUTTON_TEXT:AUX_M3_BUTTON_ICON,icon,label);
}

static void aux_m3_app_bar_drop_controls(aux_m3_app_bar_state*state,lv_obj_t*parent){
	for(int32_t index=(int32_t)lv_obj_get_child_count(parent)-1;index>=0;index--){
		lv_obj_t*child=lv_obj_get_child(parent,index);
		if(child!=state->navigation&&child!=state->title&&child!=state->actions)
			lv_obj_delete(child);
	}
}

void aux_m3_app_bar_clear(lv_obj_t*bar){
	aux_m3_app_bar_state*state=aux_m3_app_bar_find(bar);
	if(!state)return;
	lv_obj_clean(state->actions);
	aux_m3_app_bar_drop_controls(state,bar);
	aux_m3_app_bar_drop_controls(state,state->panel);
	aux_m3_app_bar_sync_mode(state);
}

lv_obj_t*aux_m3_page(lv_obj_t*parent){
	lv_obj_t*page=lv_obj_create(parent);
	lv_obj_set_width(page,LV_PCT(100));
	lv_obj_set_flex_grow(page,1);
	lv_obj_set_flex_flow(page,LV_FLEX_FLOW_COLUMN);
	lv_obj_set_style_pad_hor(page,aux_m3_dp(16),0);
	lv_obj_set_style_pad_top(page, aux_m3_dp(12), 0);
	lv_obj_set_style_pad_bottom(page,aux_m3_dp(16),0);
	lv_obj_set_style_pad_row(page,aux_m3_dp(8),0);
	lv_obj_set_scroll_dir(page,LV_DIR_VER);
	lv_obj_set_scrollbar_mode(page,LV_SCROLLBAR_MODE_ACTIVE);
	return page;
}

void aux_m3_safe_area_pad(lv_obj_t*obj){
	lv_display_t*display=obj?lv_obj_get_display(obj):NULL;
	aux_lv_window*window=display?aux_lv_window_for_display(display):NULL;
	gui_window_client*client=window?aux_lv_window_client(window):NULL;
	gui_window_info info;
	gui_safe_area area;
	gui_safe_insets insets;
	if(!client||gui_window_caps_safe_area(&client->caps,&area)<0||gui_safe_area_empty(&area))return;
	if(gui_window_client_get_info(client,&info)<0||info.x||info.y||
		info.width!=client->caps.width||info.height!=client->caps.height)return;
	if(gui_safe_area_insets(&area,0,info.width,info.height,&insets)<0)return;
	lv_obj_set_style_pad_left(obj,lv_obj_get_style_pad_left(obj,0)+(int32_t)insets.left,0);
	lv_obj_set_style_pad_top(obj,lv_obj_get_style_pad_top(obj,0)+(int32_t)insets.top,0);
	lv_obj_set_style_pad_right(obj,lv_obj_get_style_pad_right(obj,0)+(int32_t)insets.right,0);
	lv_obj_set_style_pad_bottom(obj,lv_obj_get_style_pad_bottom(obj,0)+(int32_t)insets.bottom,0);
}

lv_obj_t*aux_m3_list(lv_obj_t*parent){
	lv_obj_t*list=lv_obj_create(parent);
	lv_obj_add_style(list,&aux_m3_styles_get()->group,0);
	lv_obj_set_size(list,LV_PCT(100),LV_SIZE_CONTENT);
	lv_obj_set_flex_flow(list,LV_FLEX_FLOW_COLUMN);
	lv_obj_remove_flag(list,LV_OBJ_FLAG_SCROLLABLE);
	lv_obj_remove_flag(list,LV_OBJ_FLAG_CLICKABLE);
	return list;
}

#define AUX_M3_VLIST_BUFFER 2U

struct aux_m3_vlist{
	lv_obj_t*list;
	lv_obj_t*tail;
	lv_obj_t**rows;
	int32_t*offsets;
	size_t count;
	size_t first,last;
	aux_m3_vlist_height_fn height;
	aux_m3_vlist_row_fn row;
	void*opaque;
	bool updating;
};

static int32_t aux_m3_vlist_row_height(aux_m3_vlist*list,size_t index){
	int32_t height=list->height?list->height(index,list->opaque):0;
	return height>0?height:1;
}

static int aux_m3_vlist_measure(aux_m3_vlist*list,size_t count,int32_t*offsets){
	int32_t pad=lv_obj_get_style_pad_row(list->list,0);
	int64_t offset=0;
	for(size_t index=0;index<count;index++){
		offsets[index]=(int32_t)offset;
		offset+=aux_m3_vlist_row_height(list,index);
		if(index+1<count)offset+=pad;
		if(offset>INT32_MAX)return -(errno=EOVERFLOW);
	}
	offsets[count]=(int32_t)offset;
	return 0;
}

static size_t aux_m3_vlist_index(const aux_m3_vlist*list,int32_t y){
	size_t low=0,high=list->count;
	if(!high)return 0;
	while(low+1<high){
		size_t middle=(low+high)/2;
		if(list->offsets[middle]<=y)low=middle;
		else high=middle;
	}
	return low;
}

static void aux_m3_vlist_drop(aux_m3_vlist*list){
	bool updating=list->updating;
	if(!list->rows)return;
	list->updating=true;
	for(size_t index=list->first;index<list->last;index++)if(list->rows[index]){
		lv_obj_delete(list->rows[index]);
		list->rows[index]=NULL;
	}
	list->first=list->last=0;
	list->updating=updating;
}

static lv_obj_t*aux_m3_vlist_sentinel(lv_obj_t*parent){
	lv_obj_t*sentinel=lv_obj_create(parent);
	lv_obj_remove_flag(sentinel,LV_OBJ_FLAG_SCROLLABLE);
	lv_obj_remove_flag(sentinel,LV_OBJ_FLAG_CLICKABLE);
	lv_obj_set_style_bg_opa(sentinel,LV_OPA_TRANSP,0);
	lv_obj_set_style_border_width(sentinel,0,0);
	lv_obj_set_style_pad_all(sentinel,0,0);
	return sentinel;
}

static int aux_m3_vlist_sync(aux_m3_vlist*list,bool force){
	int32_t scroll,view;
	size_t first,last,index;
	if(!list->list)return -(errno=EINVAL);
	if(!list->count){
		list->updating=true;
		aux_m3_vlist_drop(list);
		if(list->tail)lv_obj_delete(list->tail),list->tail=NULL;
		list->updating=false;
		return 0;
	}
	scroll=lv_obj_get_scroll_y(list->list);
	if(scroll<0)scroll=0;
	view=lv_obj_get_content_height(list->list);
	if(view<=0)view=lv_obj_get_height(list->list);
	if(view<=0)view=aux_m3_dp(512);
	first=aux_m3_vlist_index(list,scroll);
	if(first>AUX_M3_VLIST_BUFFER)first-=AUX_M3_VLIST_BUFFER;
	else first=0;
	last=aux_m3_vlist_index(list,scroll+view)+1U+AUX_M3_VLIST_BUFFER;
	if(last>list->count)last=list->count;
	if(last<=first)last=(first+1U)<list->count?first+1U:list->count;
	if(!force&&first==list->first&&last==list->last)return 0;
	list->updating=true;
	for(index=list->first;index<list->last;index++)
		if((index<first||index>=last)&&list->rows[index]){
			lv_obj_delete(list->rows[index]);
			list->rows[index]=NULL;
		}
	for(index=first;index<last;index++)if(!list->rows[index]){
		lv_obj_t*row=list->row?list->row(list->list,index,list->opaque):NULL;
		if(!row){
			row=lv_obj_create(list->list);
			if(!row){
				list->updating=false;
				return -1;
			}
		}
		lv_obj_set_size(row,LV_PCT(100),aux_m3_vlist_row_height(list,index));
		lv_obj_set_pos(row,0,list->offsets[index]);
		lv_obj_remove_flag(row,LV_OBJ_FLAG_SCROLLABLE);
		list->rows[index]=row;
	}
	if(!list->tail&&!(list->tail=aux_m3_vlist_sentinel(list->list))){
		list->updating=false;
		return -1;
	}
	lv_obj_set_size(list->tail,LV_PCT(100),1);
	lv_obj_set_pos(list->tail,0,list->offsets[list->count]-1);
	{
		int32_t position=0;
		for(index=first;index<last;index++)
			lv_obj_move_to_index(list->rows[index],position++);
		lv_obj_move_to_index(list->tail,position);
	}
	list->first=first,list->last=last;
	list->updating=false;
	return 0;
}

static void aux_m3_vlist_scroll(lv_event_t*event){
	aux_m3_vlist*list=lv_event_get_user_data(event);
	if(list&&!list->updating)aux_m3_vlist_sync(list,false);
}

static void aux_m3_vlist_deleted(lv_event_t*event){
	aux_m3_vlist*list=lv_event_get_user_data(event);
	if(!list)return;
	free(list->rows),free(list->offsets);
	list->list=NULL,list->tail=NULL;
	list->rows=NULL,list->offsets=NULL;
	list->count=list->first=list->last=0;
}

static int aux_m3_vlist_arrays(size_t count,lv_obj_t***rows,int32_t**offsets){
	if(!count){
		*rows=NULL,*offsets=NULL;
		return 0;
	}
	if(count>SIZE_MAX/sizeof(**rows)-1U||count>SIZE_MAX/sizeof(**offsets)-1U)
		return -(errno=EOVERFLOW);
	if(!(*rows=calloc(count,sizeof(**rows))))return -1;
	if(!(*offsets=malloc((count+1U)*sizeof(**offsets)))){
		free(*rows),*rows=NULL;
		return -1;
	}
	return 0;
}

aux_m3_vlist*aux_m3_vlist_create(
	lv_obj_t*object,size_t count,aux_m3_vlist_height_fn height,
	aux_m3_vlist_row_fn row,void*opaque
){
	aux_m3_vlist*list;
	if(!object)return NULL;
	if(!(list=calloc(1,sizeof(*list))))return NULL;
	lv_obj_set_layout(object,LV_LAYOUT_NONE);
	if(aux_m3_vlist_arrays(count,&list->rows,&list->offsets)<0){
		free(list);
		return NULL;
	}
	list->list=object,list->count=count,list->height=height,list->row=row,list->opaque=opaque;
	if(count&&aux_m3_vlist_measure(list,count,list->offsets)<0){
		free(list->rows),free(list->offsets),free(list);
		return NULL;
	}
	lv_obj_add_flag(object,LV_OBJ_FLAG_SCROLLABLE);
	lv_obj_set_scroll_dir(object,LV_DIR_VER);
	lv_obj_set_scrollbar_mode(object,LV_SCROLLBAR_MODE_ACTIVE);
	if(aux_m3_vlist_sync(list,true)<0){
		free(list->rows),free(list->offsets),free(list);
		return NULL;
	}
	lv_obj_add_event_cb(object,aux_m3_vlist_scroll,LV_EVENT_SCROLL,list);
	lv_obj_add_event_cb(object,aux_m3_vlist_scroll,LV_EVENT_SIZE_CHANGED,list);
	lv_obj_add_event_cb(object,aux_m3_vlist_deleted,LV_EVENT_DELETE,list);
	return list;
}

int aux_m3_vlist_set_count(aux_m3_vlist*list,size_t count){
	lv_obj_t**rows;
	int32_t*offsets;
	int result;
	if(!list||!list->list)return -(errno=EINVAL);
	if(aux_m3_vlist_arrays(count,&rows,&offsets)<0)return -1;
	if(count&&aux_m3_vlist_measure(list,count,offsets)<0){
		free(rows),free(offsets);
		return -1;
	}
	aux_m3_vlist_drop(list);
	free(list->offsets),free(list->rows);
	list->count=count,list->rows=rows,list->offsets=offsets;
	if((result=aux_m3_vlist_sync(list,true))<0)return result;
	list->updating=true;
	lv_obj_readjust_scroll(list->list,LV_ANIM_OFF);
	list->updating=false;
	return aux_m3_vlist_sync(list,true);
}

int aux_m3_vlist_refresh(aux_m3_vlist*list){
	int32_t*offsets;
	if(!list||!list->list)return -(errno=EINVAL);
	if(!list->count){
		aux_m3_vlist_drop(list);
		return aux_m3_vlist_sync(list,true);
	}
	if(!(offsets=malloc((list->count+1U)*sizeof(*offsets))))return -1;
	if(aux_m3_vlist_measure(list,list->count,offsets)<0){
		free(offsets);
		return -1;
	}
	aux_m3_vlist_drop(list);
	free(list->offsets),list->offsets=offsets;
	return aux_m3_vlist_sync(list,true);
}

int aux_m3_vlist_invalidate(aux_m3_vlist*list){
	if(!list||!list->list)return -(errno=EINVAL);
	aux_m3_vlist_drop(list);
	return aux_m3_vlist_sync(list,true);
}

/* Makes one row again when it is shown. */
int aux_m3_vlist_update(aux_m3_vlist*list,size_t index){
	if(!list||!list->list||index>=list->count)return -(errno=EINVAL);
	if(index<list->first||index>=list->last||!list->rows[index])return 0;
	list->updating=true;
	lv_obj_delete(list->rows[index]);
	list->rows[index]=NULL;
	list->updating=false;
	return aux_m3_vlist_sync(list,true);
}

void aux_m3_vlist_destroy(aux_m3_vlist*list){
	if(!list)return;
	if(list->list){
		lv_obj_remove_event_cb_with_user_data(list->list,aux_m3_vlist_scroll,list);
		lv_obj_remove_event_cb_with_user_data(list->list,aux_m3_vlist_deleted,list);
	}
	free(list->rows),free(list->offsets),free(list);
}

#define AUX_M3_RECYCLER_MAX_COUNT 1000000U
#define AUX_M3_RECYCLER_MAX_HEIGHT 4096
#define AUX_M3_RECYCLER_MAX_GAP 256
#define AUX_M3_RECYCLER_MAX_HOLDERS 128U
#define AUX_M3_RECYCLER_CACHE 512U

typedef struct aux_m3_recycler_slot aux_m3_recycler_slot;
typedef struct aux_m3_recycler_height_entry aux_m3_recycler_height_entry;

struct aux_m3_recycler_height_entry{
	bool valid;
	size_t index;
	uint64_t epoch,key,revision,layout_revision,stamp;
	int32_t height;
};

struct aux_m3_recycler_slot{
	aux_m3_recycler*list;
	lv_obj_t*holder;
	size_t index;
	uint64_t key,ticket;
	aux_m3_recycler_unbind_fn unbind;
	aux_m3_recycler_destroy_fn destroy;
	void*opaque;
	uint64_t last_key;
	bool bound;
	bool held;
};

struct aux_m3_recycler{
	lv_obj_t*list;
	lv_obj_t*tail;
	aux_m3_recycler*next_global;
	aux_m3_recycler_model model;
	aux_m3_recycler_slot*slots;
	size_t slot_count,first,last;
	aux_m3_recycler_height_entry heights[AUX_M3_RECYCLER_CACHE];
	uint64_t height_stamp;
	/* The view changed during an update, which holds back the sync for that. */
	bool updating,moved;
};

static aux_m3_recycler*aux_m3_recycler_all;
/* A ticket must stay invalid after a recycler or holder address is reused. */
static uint64_t aux_m3_recycler_ticket_serial;
static bool aux_m3_recycler_ticket_exhausted;

static void aux_m3_recycler_unlink(aux_m3_recycler*list){
	if(!list)return;
	if(aux_m3_recycler_all==list)aux_m3_recycler_all=list->next_global;
	else for(aux_m3_recycler*at=aux_m3_recycler_all;at;at=at->next_global)
		if(at->next_global==list){at->next_global=list->next_global;break;}
	list->next_global=NULL;
}

static void aux_m3_recycler_slot_owner(
	aux_m3_recycler_slot*slot,const aux_m3_recycler_model*model
){
	slot->unbind=model->unbind;
	slot->destroy=model->destroy;
	slot->opaque=model->opaque;
}

static int aux_m3_recycler_validate(const aux_m3_recycler_model*model){
	uint64_t step,total;
	if(!model||!model->key_at||!model->find||!model->create||!model->bind||
		!model->unbind||!model->destroy)return -(errno=EINVAL);
	if(!model->epoch||!model->revision)return -(errno=EINVAL);
	if(model->min_height<1||model->estimate_height<model->min_height||
		model->max_height<model->estimate_height||model->max_height>AUX_M3_RECYCLER_MAX_HEIGHT)
		return -(errno=EINVAL);
	if(model->gap<0||model->gap>AUX_M3_RECYCLER_MAX_GAP)return -(errno=EINVAL);
	step=(uint64_t)(uint32_t)model->estimate_height+(uint32_t)model->gap;
	if(model->count&&step>UINT64_MAX/model->count)return -(errno=EOVERFLOW);
	total=(uint64_t)model->count*step;
	if(model->count)total-=model->gap;
	if(total>(uint64_t)LV_COORD_MAX)return -(errno=EOVERFLOW);
	if(model->count>AUX_M3_RECYCLER_MAX_COUNT)return -(errno=E2BIG);
	return 0;
}

static void aux_m3_recycler_cache_clear(aux_m3_recycler*list){
	memset(list->heights,0,sizeof(list->heights));
	list->height_stamp=0;
}

static aux_m3_recycler_height_entry*aux_m3_recycler_cached(
	aux_m3_recycler*list,size_t index,uint64_t key
){
	for(size_t i=0;i<AUX_M3_RECYCLER_CACHE;i++){
		aux_m3_recycler_height_entry*height=&list->heights[i];
		if(height->valid&&height->index==index&&height->epoch==list->model.epoch&&
			height->key==key&&height->revision==list->model.revision&&
			height->layout_revision==list->model.layout_revision)return height;
	}
	return NULL;
}

static int aux_m3_recycler_key(
	const aux_m3_recycler*list,size_t index,uint64_t*key
){
	uint64_t value;
	size_t found;
	if(index>=list->model.count)return -(errno=ENOENT);
	value=list->model.key_at(index,list->model.opaque);
	if(!value)return -(errno=EINVAL);
	if(list->model.find(value,&found,list->model.opaque)<0||found!=index)
		return -(errno=EEXIST);
	if(key)*key=value;
	return 0;
}

static int aux_m3_recycler_cache_height(
	aux_m3_recycler*list,size_t index,uint64_t key,int32_t height
){
	aux_m3_recycler_height_entry*slot=aux_m3_recycler_cached(list,index,key),*old=NULL;
	if(height<list->model.min_height||height>list->model.max_height)
		return -(errno=EINVAL);
	if(!slot){
		for(size_t i=0;i<AUX_M3_RECYCLER_CACHE;i++){
			if(!list->heights[i].valid){slot=&list->heights[i];break;}
			if(!old||list->heights[i].stamp<old->stamp)old=&list->heights[i];
		}
		if(!slot)slot=old;
	}
	slot->valid=true,slot->index=index,slot->epoch=list->model.epoch;
	slot->key=key,slot->revision=list->model.revision;
	slot->layout_revision=list->model.layout_revision;
	slot->height=height,slot->stamp=++list->height_stamp;
	return 0;
}

static int aux_m3_recycler_row_height(
	const aux_m3_recycler*list,size_t index,int32_t*height
){
	uint64_t key;
	aux_m3_recycler_height_entry*cached;
	if(aux_m3_recycler_key(list,index,&key)<0)return -1;
	cached=aux_m3_recycler_cached((aux_m3_recycler*)list,index,key);
	if(height)*height=cached?cached->height:list->model.estimate_height;
	return 0;
}

static int aux_m3_recycler_prefix(
	const aux_m3_recycler*list,size_t index,int64_t*result
){
	uint64_t step,total;
	int64_t value;
	if(index>list->model.count)return -(errno=EINVAL);
	step=(uint64_t)(uint32_t)list->model.estimate_height+(uint32_t)list->model.gap;
	if((uint64_t)index>UINT64_MAX/step)return -(errno=EOVERFLOW);
	total=(uint64_t)index*step;
	for(size_t i=0;i<AUX_M3_RECYCLER_CACHE;i++)if(list->heights[i].valid&&
		list->heights[i].epoch==list->model.epoch&&
		list->heights[i].revision==list->model.revision&&
		list->heights[i].layout_revision==list->model.layout_revision&&
		list->heights[i].index<index){
		int64_t delta=(int64_t)list->heights[i].height-list->model.estimate_height;
		if(delta>0&&total>UINT64_MAX-(uint64_t)delta)return -(errno=EOVERFLOW);
		if(delta<0&&total<(uint64_t)(-delta))return -(errno=EOVERFLOW);
		total=(uint64_t)((int64_t)total+delta);
	}
	if(index==list->model.count&&index)total-=list->model.gap;
	if(total>(uint64_t)LV_COORD_MAX)return -(errno=EOVERFLOW);
	value=(int64_t)total;
	if(result)*result=value;
	return 0;
}

static int aux_m3_recycler_index(
	const aux_m3_recycler*list,int64_t y,size_t*result
){
	size_t low=0,high=list->model.count;
	if(!high){if(result)*result=0;return 0;}
	if(y<0)y=0;
	while(low<high){
		size_t middle=low+(high-low)/2;
		int64_t end;
		if(aux_m3_recycler_prefix(list,middle+1U,&end)<0)return -1;
		if(end<=y)low=middle+1U;
		else high=middle;
	}
	if(low>=list->model.count)low=list->model.count-1U;
	if(result)*result=low;
	return 0;
}

static int aux_m3_recycler_measure_range(
	aux_m3_recycler*list,size_t first,size_t last
){
	if(!list->model.measure)return 0;
	for(size_t index=first;index<last;index++){
		uint64_t key;
		int32_t height;
		if(aux_m3_recycler_key(list,index,&key)<0)return -1;
		if(aux_m3_recycler_cached(list,index,key))continue;
		height=list->model.measure(index,key,list->model.opaque);
		if(!height)height=list->model.estimate_height;
		if(aux_m3_recycler_cache_height(list,index,key,height)<0)return -1;
	}
	return 0;
}

static int aux_m3_recycler_view(
	const aux_m3_recycler*list,int32_t*scroll,int32_t*view
){
	int32_t y=lv_obj_get_scroll_y(list->list),height=lv_obj_get_height(list->list);
	if(y<0)y=0;
	if(height<=0)height=lv_obj_get_content_height(list->list);
	if(height<=0)height=aux_m3_dp(512);
	if(scroll)*scroll=y;
	if(view)*view=height;
	return 0;
}

static size_t aux_m3_recycler_wanted(const aux_m3_recycler*list,int32_t view){
	uint64_t visible;
	if(!view||!list->model.count)return 0;
	visible=((uint64_t)(uint32_t)view+(uint32_t)list->model.min_height-1U)/
		(uint32_t)list->model.min_height;
	visible+=5U;
	if(visible>list->model.count)visible=list->model.count;
	return (size_t)visible;
}

static size_t aux_m3_recycler_model_wanted(
	const aux_m3_recycler_model*model,int32_t view
){
	uint64_t visible;
	if(!view||!model->count)return 0;
	visible=((uint64_t)(uint32_t)view+(uint32_t)model->min_height-1U)/
		(uint32_t)model->min_height;
	visible+=5U;
	if(visible>model->count)visible=model->count;
	return (size_t)visible;
}

static bool aux_m3_recycler_focused(lv_obj_t*holder){
	lv_group_t*group=lv_obj_get_group(holder);
	return group&&lv_group_get_focused(group)==holder;
}

static void aux_m3_recycler_slot_retire(aux_m3_recycler_slot*slot){
	slot->held=false;
	lv_obj_remove_state(slot->holder,LV_STATE_FOCUSED|LV_STATE_FOCUS_KEY);
	lv_obj_add_flag(slot->holder,LV_OBJ_FLAG_HIDDEN);
	lv_obj_set_pos(slot->holder,0,0);
	/* A recycled row is never a keyboard focus target. */
	lv_group_remove_obj(slot->holder);
}

/* With rebind, the slot remembers its row and a focused holder waits for the next sync. */
static void aux_m3_recycler_slot_unbind(aux_m3_recycler_slot*slot,bool rebind){
	aux_m3_recycler_unbind_fn unbind;
	lv_obj_t*holder;
	size_t index;
	uint64_t key,ticket;
	void*opaque;
	if(!slot->bound){
		if(rebind)return;
		slot->last_key=0;
		if(slot->held)aux_m3_recycler_slot_retire(slot);
		return;
	}
	holder=slot->holder,index=slot->index,key=slot->key,ticket=slot->ticket;
	unbind=slot->unbind,opaque=slot->opaque;
	slot->bound=false,slot->index=0,slot->key=0,slot->ticket=0;
	slot->last_key=rebind?key:0;
	if(unbind)unbind(holder,index,key,ticket,opaque);
	lv_obj_remove_state(slot->holder,LV_STATE_CHECKED|LV_STATE_PRESSED|
		LV_STATE_HOVERED|LV_STATE_EDITED|LV_STATE_SCROLLED|LV_STATE_USER_1|
		LV_STATE_USER_2|LV_STATE_USER_3|LV_STATE_USER_4|LV_STATE_DISABLED);
	if(rebind&&aux_m3_recycler_focused(slot->holder))slot->held=true;
	else aux_m3_recycler_slot_retire(slot);
}

static void aux_m3_recycler_slot_destroy(aux_m3_recycler_slot*slot){
	if(!slot||!slot->holder)return;
	aux_m3_recycler_slot_unbind(slot,false);
	if(slot->destroy)slot->destroy(slot->holder,slot->opaque);
	lv_obj_delete(slot->holder);
	slot->holder=NULL;
}

static int aux_m3_recycler_grow(
	aux_m3_recycler*list,const aux_m3_recycler_model*model,size_t wanted
){
	aux_m3_recycler_slot*slots;
	size_t old=list->slot_count;
	if(wanted<=old)return 0;
	if(wanted>AUX_M3_RECYCLER_MAX_HOLDERS)return -(errno=E2BIG);
	if(!(slots=realloc(list->slots,wanted*sizeof(*slots))))return -1;
	list->slots=slots;
	for(size_t i=0;i<old;i++)if(list->slots[i].holder)
		lv_obj_set_user_data(list->slots[i].holder,&list->slots[i]);
	for(size_t i=old;i<wanted;i++){
		lv_obj_t*holder=model->create(list->list,model->opaque);
		if(!holder){
			for(size_t j=old;j<i;j++)aux_m3_recycler_slot_destroy(&list->slots[j]);
			if(old)list->slots=realloc(list->slots,old*sizeof(*list->slots));
			else free(list->slots),list->slots=NULL;
			errno=ENOMEM;
			return -1;
		}
		list->slots[i]=(aux_m3_recycler_slot){.list=list,.holder=holder};
		aux_m3_recycler_slot_owner(&list->slots[i],model);
		lv_obj_set_user_data(holder,&list->slots[i]);
		lv_obj_add_flag(holder,LV_OBJ_FLAG_HIDDEN);
		lv_obj_remove_flag(holder,LV_OBJ_FLAG_SCROLLABLE);
	}
	list->slot_count=wanted;
	return 0;
}

static int aux_m3_recycler_tail(aux_m3_recycler*list,int64_t content){
	if(!content){
		if(list->tail)lv_obj_delete(list->tail),list->tail=NULL;
		return 0;
	}
	if(!list->tail){
		if(!(list->tail=lv_obj_create(list->list)))return -(errno=ENOMEM);
		lv_obj_remove_flag(list->tail,LV_OBJ_FLAG_SCROLLABLE);
		lv_obj_remove_flag(list->tail,LV_OBJ_FLAG_CLICKABLE);
		lv_obj_set_style_bg_opa(list->tail,LV_OPA_TRANSP,0);
		lv_obj_set_style_border_width(list->tail,0,0);
		lv_obj_set_style_pad_all(list->tail,0,0);
	}
	lv_obj_set_size(list->tail,LV_PCT(100),1);
	lv_obj_set_pos(list->tail,0,(lv_coord_t)(content-1));
	return 0;
}

static int aux_m3_recycler_bind_slot(
	aux_m3_recycler*list,aux_m3_recycler_slot*slot,size_t index
){
	uint64_t key,ticket;
	int result;
	if(aux_m3_recycler_key(list,index,&key)<0)return -1;
	if(slot->bound)aux_m3_recycler_slot_unbind(slot,false);
	slot->held=false,slot->last_key=0;
	aux_m3_recycler_slot_owner(slot,&list->model);
	if(aux_m3_recycler_ticket_exhausted||
		!(ticket=++aux_m3_recycler_ticket_serial)){
		aux_m3_recycler_ticket_exhausted=true;
		aux_m3_recycler_slot_destroy(slot);
		return -(errno=EOVERFLOW);
	}
	slot->index=index,slot->key=key,slot->ticket=ticket,slot->bound=true;
	lv_obj_remove_flag(slot->holder,LV_OBJ_FLAG_HIDDEN);
	result=list->model.bind(
		slot->holder,index,key,ticket,list->model.opaque
	);
	if(result<0){
		aux_m3_recycler_slot_unbind(slot,false);
		return -1;
	}
	return 0;
}

static aux_m3_recycler_slot*aux_m3_recycler_slot_for(
	aux_m3_recycler*list,size_t index
){
	for(size_t i=0;i<list->slot_count;i++)if(list->slots[i].bound&&
		list->slots[i].index==index)return &list->slots[i];
	return NULL;
}

static aux_m3_recycler_slot*aux_m3_recycler_free_slot(aux_m3_recycler*list){
	for(size_t i=0;i<list->slot_count;i++)if(!list->slots[i].bound)return &list->slots[i];
	return NULL;
}

static int aux_m3_recycler_sync(aux_m3_recycler*list,bool force){
	int32_t scroll,view;
	int64_t content;
	size_t first,last,wanted;
	if(!list||!list->list)return -(errno=EINVAL);
	if(aux_m3_recycler_view(list,&scroll,&view)<0)return -1;
	if(!list->model.count){
		list->updating=true;
		for(size_t i=0;i<list->slot_count;i++)aux_m3_recycler_slot_unbind(&list->slots[i],false);
		list->first=list->last=0;
		list->updating=false;
		return aux_m3_recycler_tail(list,0);
	}
	if(aux_m3_recycler_measure_range(list,0,0)<0)return -1;
	if(aux_m3_recycler_prefix(list,list->model.count,&content)<0)return -1;
	if(aux_m3_recycler_tail(list,content)<0)return -1;
	if(!view){
		list->updating=true;
		for(size_t i=0;i<list->slot_count;i++)aux_m3_recycler_slot_unbind(&list->slots[i],false);
		list->updating=false;
		list->first=list->last=0;
		return 0;
	}
	if(aux_m3_recycler_index(list,scroll,&first)<0)return -1;
	if(first>AUX_M3_VLIST_BUFFER)first-=AUX_M3_VLIST_BUFFER;
	else first=0;
	{
		size_t end;
		int64_t bottom=(int64_t)scroll+view-1;
		if(aux_m3_recycler_index(list,bottom,&end)<0)return -1;
		last=end+1U+AUX_M3_VLIST_BUFFER;
		if(last>list->model.count)last=list->model.count;
	}
	wanted=aux_m3_recycler_wanted(list,view);
	if(wanted>AUX_M3_RECYCLER_MAX_HOLDERS)return -(errno=E2BIG);
	if(aux_m3_recycler_grow(list,&list->model,wanted)<0)return -1;
	if(aux_m3_recycler_measure_range(list,first,last)<0)return -1;
	if(aux_m3_recycler_index(list,scroll,&first)<0)return -1;
	if(first>AUX_M3_VLIST_BUFFER)first-=AUX_M3_VLIST_BUFFER;
	else first=0;
	{
		size_t end;
		int64_t bottom=(int64_t)scroll+view-1;
		if(aux_m3_recycler_index(list,bottom,&end)<0)return -1;
		last=end+1U+AUX_M3_VLIST_BUFFER;
		if(last>list->model.count)last=list->model.count;
	}
	if(aux_m3_recycler_measure_range(list,first,last)<0)return -1;
	if(aux_m3_recycler_prefix(list,list->model.count,&content)<0)return -1;
	if(aux_m3_recycler_tail(list,content)<0)return -1;
	if(!force&&first==list->first&&last==list->last){
		for(size_t i=first;i<last;i++){
			aux_m3_recycler_slot*slot=aux_m3_recycler_slot_for(list,i);
			int64_t y;
			if(!slot||aux_m3_recycler_prefix(list,i,&y)<0)return -1;
			int32_t height;
			if(aux_m3_recycler_row_height(list,i,&height)<0)return -1;
			lv_obj_set_size(slot->holder,LV_PCT(100),height);
			lv_obj_set_pos(slot->holder,0,(lv_coord_t)y);
		}
		return 0;
	}
	list->updating=true;
	for(size_t i=0;i<list->slot_count;i++)if(list->slots[i].bound&&
		(force||list->slots[i].index<first||list->slots[i].index>=last))
		aux_m3_recycler_slot_unbind(&list->slots[i],force);
	/* A row still in view takes its own holder back and keeps the focus. */
	for(size_t i=0;i<list->slot_count;i++){
		aux_m3_recycler_slot*slot=&list->slots[i];
		size_t index=SIZE_MAX;
		if(slot->bound)continue;
		if(slot->last_key&&list->model.find(slot->last_key,&index,list->model.opaque)==0&&
			index>=first&&index<last&&!aux_m3_recycler_slot_for(list,index)){
			if(aux_m3_recycler_bind_slot(list,slot,index)<0){list->updating=false;return -1;}
		}else aux_m3_recycler_slot_unbind(slot,false);
	}
	for(size_t i=first;i<last;i++){
		aux_m3_recycler_slot*slot=aux_m3_recycler_slot_for(list,i);
		int64_t y;
		int32_t height;
		if(!slot){
			slot=aux_m3_recycler_free_slot(list);
			if(!slot){list->updating=false;return -(errno=E2BIG);}
			if(aux_m3_recycler_bind_slot(list,slot,i)<0){list->updating=false;return -1;}
		}
		if(aux_m3_recycler_row_height(list,i,&height)<0||aux_m3_recycler_prefix(list,i,&y)<0){
			list->updating=false;return -1;
		}
		lv_obj_set_size(slot->holder,LV_PCT(100),height);
		lv_obj_set_pos(slot->holder,0,(lv_coord_t)y);
	}
	{
		int32_t position=0;
		for(size_t i=first;i<last;i++){
			aux_m3_recycler_slot*slot=aux_m3_recycler_slot_for(list,i);
			lv_obj_move_to_index(slot->holder,position++);
		}
		if(list->tail)lv_obj_move_to_index(list->tail,position);
	}
	list->first=first,list->last=last;
	list->updating=false;
	return 0;
}

static void aux_m3_recycler_changed(lv_event_t*event){
	aux_m3_recycler*list=lv_event_get_user_data(event);
	if(!list)return;
	if(list->updating)list->moved=true;
	else (void)aux_m3_recycler_sync(list,false);
}

static void aux_m3_recycler_deleted(lv_event_t*event){
	aux_m3_recycler*list=lv_event_get_user_data(event);
	if(!list)return;
	for(size_t i=0;i<list->slot_count;i++){
		aux_m3_recycler_slot_unbind(&list->slots[i],false);
		if(list->slots[i].holder&&list->slots[i].destroy)
			list->slots[i].destroy(list->slots[i].holder,list->slots[i].opaque);
		list->slots[i].bound=false;
		list->slots[i].holder=NULL;
	}
	aux_m3_recycler_unlink(list);
	free(list->slots),list->slots=NULL,list->slot_count=0;
	list->list=NULL,list->tail=NULL,list->first=list->last=0;
}

aux_m3_recycler*aux_m3_recycler_create(
	lv_obj_t*object,const aux_m3_recycler_model*model
){
	aux_m3_recycler*list;
	if(!object||aux_m3_recycler_validate(model)<0)return NULL;
	if(!(list=calloc(1,sizeof(*list))))return NULL;
	list->list=object,list->model=*model;
	list->next_global=aux_m3_recycler_all,aux_m3_recycler_all=list;
	lv_obj_set_layout(object,LV_LAYOUT_NONE);
	lv_obj_add_flag(object,LV_OBJ_FLAG_SCROLLABLE);
	lv_obj_set_scroll_dir(object,LV_DIR_VER);
	lv_obj_set_scrollbar_mode(object,LV_SCROLLBAR_MODE_ACTIVE);
	if(aux_m3_recycler_sync(list,true)<0){
		aux_m3_recycler_unlink(list);
		for(size_t i=0;i<list->slot_count;i++)aux_m3_recycler_slot_destroy(&list->slots[i]);
		if(list->tail&&list->list)lv_obj_delete(list->tail);
		list->tail=NULL;
		free(list->slots),free(list);
		return NULL;
	}
	lv_obj_add_event_cb(object,aux_m3_recycler_changed,LV_EVENT_SCROLL,list);
	lv_obj_add_event_cb(object,aux_m3_recycler_changed,LV_EVENT_SIZE_CHANGED,list);
	lv_obj_add_event_cb(object,aux_m3_recycler_deleted,LV_EVENT_DELETE,list);
	return list;
}

int aux_m3_recycler_set_model(
	aux_m3_recycler*list,const aux_m3_recycler_model*model
){
	aux_m3_recycler_model old;
	uint64_t anchor=0;
	size_t old_index=0,new_index=0;
	int32_t scroll=0,view=0,intra=0;
	int64_t offset=0;
	if(!list||!list->list||aux_m3_recycler_validate(model)<0)return -1;
	old=list->model;
	(void)aux_m3_recycler_view(list,&scroll,&view);
	if(old.count&&old.epoch==model->epoch){
		if(aux_m3_recycler_index(list,scroll,&old_index)==0&&
			aux_m3_recycler_prefix(list,old_index,&offset)==0){
			aux_m3_recycler_slot*slot=aux_m3_recycler_slot_for(list,old_index);
			if(slot)anchor=slot->key;
			intra=scroll-(int32_t)offset;
		}
	}
	list->updating=true;
	for(size_t i=0;i<list->slot_count;i++)
		aux_m3_recycler_slot_unbind(&list->slots[i],old.epoch==model->epoch);
	list->updating=false;
	list->model=*model;
	aux_m3_recycler_cache_clear(list);
	list->first=list->last=0;
	size_t old_slot_count=list->slot_count;
	size_t wanted=aux_m3_recycler_model_wanted(model,view);
	if(aux_m3_recycler_grow(list,model,wanted)<0){
		list->model=old;
		list->first=list->last=0;
		lv_obj_scroll_to_y(list->list,scroll,LV_ANIM_OFF);
		(void)aux_m3_recycler_sync(list,true);
		return -1;
	}
	if(aux_m3_recycler_sync(list,true)<0){
		list->updating=true;
		for(size_t i=0;i<list->slot_count;i++){
			aux_m3_recycler_slot_unbind(&list->slots[i],false);
			if(i>=old_slot_count)aux_m3_recycler_slot_destroy(&list->slots[i]);
		}
		if(list->slot_count>old_slot_count){
			list->slot_count=old_slot_count;
			if(old_slot_count)list->slots=realloc(list->slots,
				old_slot_count*sizeof(*list->slots));
			else free(list->slots),list->slots=NULL;
		}
		for(size_t i=0;i<list->slot_count;i++)
			aux_m3_recycler_slot_owner(&list->slots[i],&old);
		list->updating=false;
		list->model=old;
		aux_m3_recycler_cache_clear(list);
		list->first=list->last=0;
		lv_obj_scroll_to_y(list->list,scroll,LV_ANIM_OFF);
		(void)aux_m3_recycler_sync(list,true);
		return -1;
	}
	if(anchor&&old.epoch==model->epoch&&model->find(anchor,&new_index,model->opaque)==0&&
		new_index<model->count)scroll=0;
	else if(model->count)new_index=old.epoch==model->epoch&&old_index<model->count?
		old_index:0;
	else new_index=0;
	if(model->count&&aux_m3_recycler_prefix(list,new_index,&offset)==0){
		int64_t target=offset+((anchor&&old.epoch==model->epoch)?intra:0);
		if(target<0)target=0;
		if(target>LV_COORD_MAX)target=LV_COORD_MAX;
		lv_obj_scroll_to_y(list->list,(lv_coord_t)target,LV_ANIM_OFF);
		(void)aux_m3_recycler_sync(list,true);
	}
	return 0;
}

int aux_m3_recycler_refresh(aux_m3_recycler*list){
	if(!list||!list->list)return -(errno=EINVAL);
	aux_m3_recycler_cache_clear(list);
	list->first=list->last=0;
	return aux_m3_recycler_sync(list,true);
}

int aux_m3_recycler_update(aux_m3_recycler*list,size_t index){
	aux_m3_recycler_slot*slot;
	int result;
	if(!list||!list->list)return -(errno=EINVAL);
	if(list->updating)return -(errno=EBUSY);
	if(!(slot=aux_m3_recycler_slot_for(list,index)))return 0;
	list->updating=true,list->moved=false;
	result=list->model.bind(
		slot->holder,index,slot->key,slot->ticket,list->model.opaque
	);
	if(result<0)aux_m3_recycler_slot_unbind(slot,false);
	list->updating=false;
	if(result<0)return -1;
	return list->moved?aux_m3_recycler_sync(list,false):0;
}

int aux_m3_recycler_invalidate(aux_m3_recycler*list){
	if(!list||!list->list)return -(errno=EINVAL);
	list->first=list->last=0;
	return aux_m3_recycler_sync(list,true);
}

int aux_m3_recycler_scroll_to_key(
	aux_m3_recycler*list,uint64_t key,int32_t intra_px
){
	size_t index;
	int64_t offset,target;
	if(!list||!list->list||!key)return -(errno=EINVAL);
	if(list->model.find(key,&index,list->model.opaque)<0||index>=list->model.count)
		return -(errno=ENOENT);
	if(aux_m3_recycler_key(list,index,&key)<0||aux_m3_recycler_prefix(list,index,&offset)<0)return -1;
	if(intra_px<0)intra_px=0;
	target=offset+intra_px;
	if(target>LV_COORD_MAX)target=LV_COORD_MAX;
	lv_obj_scroll_to_y(list->list,(lv_coord_t)target,LV_ANIM_OFF);
	return aux_m3_recycler_sync(list,true);
}

int aux_m3_recycler_ensure_key_visible(aux_m3_recycler*list,uint64_t key){
	size_t index;
	int32_t scroll,view,height;
	int64_t offset,bottom,target;
	if(!list||!list->list||!key)return -(errno=EINVAL);
	if(list->model.find(key,&index,list->model.opaque)<0||index>=list->model.count)
		return -(errno=ENOENT);
	if(aux_m3_recycler_view(list,&scroll,&view)<0||
		aux_m3_recycler_prefix(list,index,&offset)<0||
		aux_m3_recycler_row_height(list,index,&height)<0)return -1;
	/* Scroll no further than it takes to show the row; a row in view stays put. */
	target=scroll;
	if(offset<scroll)target=offset;
	else if((bottom=offset+height)>(int64_t)scroll+view)
		target=height>=view?offset:bottom-view;
	if(target<0)target=0;
	if(target>LV_COORD_MAX)target=LV_COORD_MAX;
	if(target==scroll)return 0;
	lv_obj_scroll_to_y(list->list,(lv_coord_t)target,LV_ANIM_OFF);
	return aux_m3_recycler_sync(list,false);
}

int aux_m3_recycler_item(
	lv_obj_t*holder,size_t*index,uint64_t*key,uint64_t*ticket
){
	aux_m3_recycler_slot*slot=NULL;
	if(holder)for(aux_m3_recycler*list=aux_m3_recycler_all;list&&!slot;list=list->next_global)
		for(size_t i=0;i<list->slot_count;i++)if(list->slots[i].holder==holder){
			slot=&list->slots[i];
			break;
		}
	if(!slot||!slot->bound)return -(errno=ENOENT);
	if(index)*index=slot->index;
	if(key)*key=slot->key;
	if(ticket)*ticket=slot->ticket;
	return 0;
}

int aux_m3_recycler_ticket_valid(lv_obj_t*holder,uint64_t ticket){
	aux_m3_recycler_slot*slot=NULL;
	if(holder)for(aux_m3_recycler*list=aux_m3_recycler_all;list&&!slot;list=list->next_global)
		for(size_t i=0;i<list->slot_count;i++)if(list->slots[i].holder==holder){
			slot=&list->slots[i];
			break;
		}
	if(!slot||!slot->bound||!ticket)return 0;
	return slot->ticket==ticket;
}

size_t aux_m3_recycler_holder_count(const aux_m3_recycler*list){
	return list?list->slot_count:0;
}

size_t aux_m3_recycler_bound_count(const aux_m3_recycler*list){
	size_t count=0;
	if(!list)return 0;
	for(size_t i=0;i<list->slot_count;i++)if(list->slots[i].bound)count++;
	return count;
}

size_t aux_m3_recycler_active_count(void){
	size_t count=0;
	for(aux_m3_recycler*list=aux_m3_recycler_all;list;list=list->next_global)count++;
	return count;
}

void aux_m3_recycler_destroy(aux_m3_recycler*list){
	if(!list)return;
	if(aux_m3_recycler_all==list)aux_m3_recycler_all=list->next_global;
	else for(aux_m3_recycler*at=aux_m3_recycler_all;at;at=at->next_global)
		if(at->next_global==list){at->next_global=list->next_global;break;}
	if(list->list){
		lv_obj_remove_event_cb_with_user_data(list->list,aux_m3_recycler_changed,list);
		lv_obj_remove_event_cb_with_user_data(list->list,aux_m3_recycler_deleted,list);
	}
	for(size_t i=0;i<list->slot_count;i++)aux_m3_recycler_slot_destroy(&list->slots[i]);
	free(list->slots);
	if(list->tail&&list->list)lv_obj_delete(list->tail);
	free(list);
}

/* Children: [icon,] text column (headline, supporting), trailing row. */
static lv_obj_t*aux_m3_list_item_text(lv_obj_t*item){
	return item?lv_obj_get_child(item,-2):NULL;
}

lv_obj_t*aux_m3_list_item(
	lv_obj_t*parent,const char*icon,const char*headline,const char*supporting
){
	const aux_m3_styles*s=aux_m3_styles_get();
	lv_obj_t*item=lv_obj_create(parent);
	lv_obj_t*text,*label;
	lv_obj_add_style(item,&s->item,0);
	lv_obj_add_style(item,&s->state_layer,LV_STATE_PRESSED);
	lv_obj_add_style(item,&s->item_selected,LV_STATE_CHECKED);
	lv_obj_add_style(item,&s->focus_ring_inset,LV_STATE_FOCUS_KEY);
	lv_obj_set_size(item,LV_PCT(100),LV_SIZE_CONTENT);
	lv_obj_set_flex_flow(item,LV_FLEX_FLOW_ROW);
	lv_obj_set_flex_align(item,LV_FLEX_ALIGN_START,LV_FLEX_ALIGN_CENTER,LV_FLEX_ALIGN_CENTER);
	lv_obj_remove_flag(item,LV_OBJ_FLAG_SCROLLABLE);
	aux_m3_focusable(item);
	if(icon){
		/* Glyphs differ in width; a fixed box keeps the text column aligned. */
		label=aux_m3_text(item,AUX_M3_TEXT_TITLE,icon);
		aux_m3_text_set_variant(label);
		lv_obj_set_width(label,aux_m3_dp(24));
		lv_obj_set_style_text_align(label,LV_TEXT_ALIGN_CENTER,0);
	}
	text=aux_m3_box(item,LV_FLEX_FLOW_COLUMN);
	lv_obj_set_flex_align(text,LV_FLEX_ALIGN_CENTER,LV_FLEX_ALIGN_START,LV_FLEX_ALIGN_START);
	lv_obj_set_flex_grow(text,1);
	lv_obj_set_style_pad_row(text,aux_m3_dp(2),0);
	label=aux_m3_text(text,AUX_M3_TEXT_BODY,headline);
	lv_obj_set_width(label,LV_PCT(100));
	label=aux_m3_text(text,AUX_M3_TEXT_BODY_SMALL,NULL);
	lv_obj_set_width(label,LV_PCT(100));
	aux_m3_text_set_variant(label);
	(void)aux_m3_box(item,LV_FLEX_FLOW_ROW);
	lv_obj_set_style_pad_column(lv_obj_get_child(item,-1),aux_m3_dp(8),0);
	aux_m3_list_item_set_supporting(item,supporting);
	return item;
}

void aux_m3_list_row(lv_obj_t*row){
	const aux_m3_styles*s=aux_m3_styles_get();
	if(!row)return;
	lv_obj_add_style(row,&s->state_layer,LV_STATE_PRESSED);
	lv_obj_add_style(row,&s->item_selected,LV_STATE_CHECKED);
	lv_obj_add_style(row,&s->focus_ring_inset,LV_STATE_FOCUS_KEY);
	lv_obj_remove_flag(row,LV_OBJ_FLAG_SCROLLABLE);
	lv_obj_add_flag(row,LV_OBJ_FLAG_CLICKABLE);
	if(!lv_obj_get_group(row))aux_m3_focusable(row);
}

lv_obj_t*aux_m3_list_item_trailing(lv_obj_t*item){
	return item?lv_obj_get_child(item,-1):NULL;
}

void aux_m3_list_item_set_headline(lv_obj_t*item,const char*headline){
	lv_obj_t*text=aux_m3_list_item_text(item);
	if(text)lv_label_set_text(lv_obj_get_child(text,0),headline?headline:"");
}

void aux_m3_list_item_set_supporting(lv_obj_t*item,const char*supporting){
	lv_obj_t*text=aux_m3_list_item_text(item);
	lv_obj_t*label=text?lv_obj_get_child(text,1):NULL;
	if(!label)return;
	/*
	 * One and two line items have Material's fixed heights. A flex row sized
	 * to content centres its children before a minimum height grows it, so
	 * only an item with more lines than that takes its content's height.
	 */
	if(supporting&&supporting[0]){
		lv_label_set_text(label,supporting);
		lv_obj_remove_flag(label,LV_OBJ_FLAG_HIDDEN);
		lv_obj_set_height(item,strchr(supporting,'\n')?LV_SIZE_CONTENT:aux_m3_dp(72));
	}else{
		lv_label_set_text(label,"");
		lv_obj_add_flag(label,LV_OBJ_FLAG_HIDDEN);
		lv_obj_set_height(item,aux_m3_dp(56));
	}
}

lv_obj_t*aux_m3_list_item_value(lv_obj_t*item,const char*value){
	lv_obj_t*trailing=aux_m3_list_item_trailing(item);
	lv_obj_t*label;
	if(!trailing)return NULL;
	label=aux_m3_text(trailing,AUX_M3_TEXT_BODY_SMALL,value);
	aux_m3_text_set_variant(label);
	return label;
}

static void aux_m3_item_toggle(lv_event_t*event){
	lv_obj_t*control=lv_event_get_user_data(event);
	if(lv_obj_has_state(control,LV_STATE_DISABLED))return;
	if(lv_obj_has_state(control,LV_STATE_CHECKED))lv_obj_remove_state(control,LV_STATE_CHECKED);
	else lv_obj_add_state(control,LV_STATE_CHECKED);
	lv_obj_send_event(control,LV_EVENT_VALUE_CHANGED,NULL);
}

lv_obj_t*aux_m3_list_item_switch(lv_obj_t*item,bool checked){
	lv_obj_t*trailing=aux_m3_list_item_trailing(item);
	lv_obj_t*control;
	if(!trailing)return NULL;
	control=lv_switch_create(trailing);
	/* The item takes the tap, so the switch and the text toggle alike. */
	lv_obj_remove_flag(control,LV_OBJ_FLAG_CLICKABLE);
	if(checked)lv_obj_add_state(control,LV_STATE_CHECKED);
	lv_obj_add_event_cb(item,aux_m3_item_toggle,LV_EVENT_CLICKED,control);
	return control;
}

lv_obj_t*aux_m3_list_item_chevron(lv_obj_t*item){
	lv_obj_t*trailing=aux_m3_list_item_trailing(item);
	lv_obj_t*label;
	if(!trailing)return NULL;
	label=aux_m3_text(trailing,AUX_M3_TEXT_BODY,LV_SYMBOL_RIGHT);
	aux_m3_text_set_variant(label);
	return label;
}

void aux_m3_list_item_set_selected(lv_obj_t*item,bool selected){
	if(!item)return;
	if(selected)lv_obj_add_state(item,LV_STATE_CHECKED);
	else lv_obj_remove_state(item,LV_STATE_CHECKED);
}

lv_obj_t*aux_m3_tile(lv_obj_t*parent,const char*icon,const char*label){
	const aux_m3_styles*s=aux_m3_styles_get();
	const lv_font_t*font=aux_m3_role_font(AUX_M3_TEXT_BODY_SMALL);
	lv_obj_t*tile=lv_obj_create(parent);
	lv_obj_t*text;
	lv_obj_add_style(tile,&s->item,0);
	lv_obj_add_style(tile,&s->state_layer,LV_STATE_PRESSED);
	lv_obj_add_style(tile,&s->item_selected,LV_STATE_CHECKED);
	lv_obj_add_style(tile,&s->focus_ring,LV_STATE_FOCUS_KEY);
	lv_obj_set_size(tile,aux_m3_dp(112),aux_m3_dp(112));
	lv_obj_set_style_pad_all(tile,aux_m3_dp(8),0);
	lv_obj_set_style_pad_row(tile,aux_m3_dp(6),0);
	lv_obj_set_flex_flow(tile,LV_FLEX_FLOW_COLUMN);
	lv_obj_set_flex_align(tile,LV_FLEX_ALIGN_CENTER,LV_FLEX_ALIGN_CENTER,LV_FLEX_ALIGN_CENTER);
	lv_obj_remove_flag(tile,LV_OBJ_FLAG_SCROLLABLE);
	aux_m3_focusable(tile);
	text=lv_label_create(tile);
	lv_label_set_text(text,icon?icon:"");
	lv_obj_set_style_text_font(text,aux_lv_font_px(36),0);
	text=aux_m3_text(tile,AUX_M3_TEXT_BODY_SMALL,label);
	lv_obj_set_width(text,LV_PCT(100));
	/* Two lines at most; a longer name ends in an ellipsis. */
	lv_obj_set_height(text,2*lv_font_get_line_height(font));
	lv_obj_set_style_text_align(text,LV_TEXT_ALIGN_CENTER,0);
	lv_label_set_long_mode(text,LV_LABEL_LONG_DOT);
	return tile;
}

lv_obj_t*aux_m3_section(lv_obj_t*parent,const char*title){
	lv_obj_t*label=lv_label_create(parent);
	lv_label_set_text(label,title?title:"");
	lv_obj_add_style(label,&aux_m3_styles_get()->section,0);
	return label;
}

lv_obj_t*aux_m3_divider(lv_obj_t*parent){
	lv_obj_t*line=lv_obj_create(parent);
	lv_obj_add_style(line,&aux_m3_styles_get()->divider,0);
	lv_obj_set_width(line,LV_PCT(100));
	lv_obj_remove_flag(line,LV_OBJ_FLAG_CLICKABLE);
	lv_obj_remove_flag(line,LV_OBJ_FLAG_SCROLLABLE);
	return line;
}

lv_obj_t*aux_m3_chip(lv_obj_t*parent,const char*icon,const char*label,bool checkable){
	const aux_m3_styles*s=aux_m3_styles_get();
	lv_obj_t*chip=aux_m3_button(parent,AUX_M3_BUTTON_TEXT,icon,label);
	lv_obj_add_style(chip,&s->chip,0);
	lv_obj_add_style(chip,&s->state_layer,LV_STATE_PRESSED);
	lv_obj_add_style(chip,&s->chip_checked,LV_STATE_CHECKED);
	if(checkable)lv_obj_add_flag(chip,LV_OBJ_FLAG_CHECKABLE);
	return chip;
}

lv_obj_t*aux_m3_text_field(lv_obj_t*parent,const char*label,const char*placeholder){
	lv_obj_t*field=aux_m3_box(parent,LV_FLEX_FLOW_COLUMN);
	lv_obj_t*input,*caption;
	lv_obj_set_width(field,LV_PCT(100));
	lv_obj_set_flex_align(field,LV_FLEX_ALIGN_START,LV_FLEX_ALIGN_START,LV_FLEX_ALIGN_START);
	lv_obj_set_style_pad_row(field,aux_m3_dp(4),0);
	caption=aux_m3_text(field,AUX_M3_TEXT_BODY_SMALL,label);
	aux_m3_text_set_variant(caption);
	if(!label)lv_obj_add_flag(caption,LV_OBJ_FLAG_HIDDEN);
	input=lv_textarea_create(field);
	lv_textarea_set_one_line(input,true);
	lv_obj_set_width(input,LV_PCT(100));
	aux_m3_focusable(input);
	if(placeholder)lv_textarea_set_placeholder_text(input,placeholder);
	return field;
}

lv_obj_t *aux_m3_text_field_input(lv_obj_t *field)
{
	lv_obj_t *child = field ? lv_obj_get_child(field, 1) : NULL;

	if (!child || !lv_obj_check_type(child, &lv_textarea_class))
		return NULL;
	return child;
}

lv_obj_t*aux_m3_nav_drawer(lv_obj_t*parent){
	lv_obj_t*drawer=lv_obj_create(parent);
	lv_obj_add_style(drawer,&aux_m3_styles_get()->drawer,0);
	lv_obj_set_size(drawer,aux_m3_dp(240),LV_PCT(100));
	lv_obj_set_flex_flow(drawer,LV_FLEX_FLOW_COLUMN);
	lv_obj_set_scroll_dir(drawer,LV_DIR_VER);
	lv_obj_remove_flag(drawer,LV_OBJ_FLAG_CLICKABLE);
	return drawer;
}

lv_obj_t*aux_m3_nav_drawer_item(lv_obj_t*drawer,const char*icon,const char*label){
	const aux_m3_styles*s=aux_m3_styles_get();
	lv_obj_t*item=lv_obj_create(drawer);
	lv_obj_t*text;
	lv_obj_add_style(item,&s->drawer_item,0);
	lv_obj_add_style(item,&s->state_layer,LV_STATE_PRESSED);
	lv_obj_add_style(item,&s->drawer_item_selected,LV_STATE_CHECKED);
	lv_obj_add_style(item,&s->focus_ring_inset,LV_STATE_FOCUS_KEY);
	lv_obj_set_width(item,LV_PCT(100));
	lv_obj_set_flex_flow(item,LV_FLEX_FLOW_ROW);
	lv_obj_set_flex_align(item,LV_FLEX_ALIGN_START,LV_FLEX_ALIGN_CENTER,LV_FLEX_ALIGN_CENTER);
	lv_obj_remove_flag(item,LV_OBJ_FLAG_SCROLLABLE);
	aux_m3_focusable(item);
	if(icon)(void)aux_m3_text(item,AUX_M3_TEXT_TITLE,icon);
	text=aux_m3_text(item,AUX_M3_TEXT_LABEL,label);
	lv_label_set_long_mode(text,LV_LABEL_LONG_DOT);
	lv_obj_set_flex_grow(text,1);
	return item;
}

void aux_m3_nav_drawer_select(lv_obj_t*drawer,lv_obj_t*item){
	uint32_t count=drawer?lv_obj_get_child_count(drawer):0;
	for(uint32_t index=0;index<count;index++){
		lv_obj_t*child=lv_obj_get_child(drawer,(int32_t)index);
		if(child==item)lv_obj_add_state(child,LV_STATE_CHECKED);
		else lv_obj_remove_state(child,LV_STATE_CHECKED);
	}
}

lv_obj_t*aux_m3_tabs(lv_obj_t*parent){
	lv_obj_t*tabs=lv_tabview_create(parent);
	lv_tabview_set_tab_bar_size(tabs,aux_m3_dp(48));
	lv_obj_set_width(tabs,LV_PCT(100));
	lv_obj_set_flex_grow(tabs,1);
	return tabs;
}

static lv_obj_t *aux_m3_dialog_dismiss_button(lv_obj_t *dialog)
{
	lv_obj_t *footer = dialog ? lv_msgbox_get_footer(dialog) : NULL;
	const char *cancel = _("Cancel");
	const char *close_lbl = _("Close");
	uint32_t count;

	if (!footer)
		return NULL;
	count = lv_obj_get_child_count(footer);
	for (uint32_t i = 0; i < count; i++) {
		lv_obj_t *btn = lv_obj_get_child(footer, (int32_t)i);
		lv_obj_t *lbl = aux_m3_button_label(btn);
		const char *txt = lbl ? lv_label_get_text(lbl) : NULL;

		if (!txt)
			continue;
		if (!strcmp(txt, cancel) || !strcmp(txt, close_lbl) ||
		    !strcmp(txt, "Cancel") || !strcmp(txt, "Close"))
			return btn;
	}
	return NULL;
}

static void aux_m3_dialog_dismiss(lv_obj_t *dialog)
{
	lv_obj_t *btn;

	if (!dialog || !lv_obj_is_valid(dialog))
		return;
	btn = aux_m3_dialog_dismiss_button(dialog);
	if (btn)
		lv_obj_send_event(btn, LV_EVENT_CLICKED, NULL);
	else
		lv_msgbox_close(dialog);
}

static void aux_m3_dialog_backdrop_clicked(lv_event_t *event)
{
	lv_obj_t *backdrop = lv_event_get_current_target(event);
	lv_obj_t *dialog = lv_event_get_user_data(event);

	if (lv_event_get_target(event) != backdrop)
		return;
	aux_m3_dialog_dismiss(dialog);
}

static void aux_m3_dialog_anchor_deleted(lv_event_t *event)
{
	lv_obj_t *anchor = lv_event_get_current_target(event);
	lv_obj_t *dialog = lv_obj_get_user_data(anchor);

	if (!dialog)
		return;
	lv_obj_set_user_data(anchor, NULL);
	lv_msgbox_close(dialog);
}

static void aux_m3_dialog_deleted(lv_event_t *event)
{
	lv_obj_t *anchor = lv_event_get_user_data(event);

	/* Cleared by an anchor that is being deleted itself. */
	if (!lv_obj_get_user_data(anchor))
		return;
	lv_obj_set_user_data(anchor, NULL);
	lv_obj_delete(anchor);
}

/* The dialog floats over the parent, but it is deleted along with the parent's children. */
static bool aux_m3_dialog_anchor(lv_obj_t *parent, lv_obj_t *dialog)
{
	lv_obj_t *anchor = lv_obj_create(parent);

	if (!anchor)
		return false;
	lv_obj_remove_style_all(anchor);
	lv_obj_set_size(anchor, 0, 0);
	lv_obj_add_flag(anchor, LV_OBJ_FLAG_HIDDEN | LV_OBJ_FLAG_IGNORE_LAYOUT);
	lv_obj_set_user_data(anchor, dialog);
	lv_obj_add_event_cb(anchor, aux_m3_dialog_anchor_deleted, LV_EVENT_DELETE, NULL);
	lv_obj_add_event_cb(dialog, aux_m3_dialog_deleted, LV_EVENT_DELETE, anchor);
	return true;
}

lv_obj_t *aux_m3_dialog(lv_obj_t *parent, const char *title, const char *text)
{
	lv_display_t *saved_disp = lv_display_get_default();
	lv_display_t *target_disp = parent ? lv_obj_get_display(parent) : saved_disp;
	lv_obj_t *dialog, *backdrop, *label, *content;

	if (target_disp && target_disp != saved_disp)
		lv_display_set_default(target_disp);
	/* Always create modal dialogs on layer_top with a full-screen scrim. */
	dialog = lv_msgbox_create(NULL);
	if (target_disp && target_disp != saved_disp)
		lv_display_set_default(saved_disp);
	if (!dialog)
		return NULL;
	if (parent && !aux_m3_dialog_anchor(parent, dialog)) {
		lv_msgbox_close(dialog);
		return NULL;
	}
	backdrop = lv_obj_get_parent(dialog);
	if (backdrop) {
		lv_obj_set_style_bg_opa(backdrop, LV_OPA_50, 0);
		lv_obj_add_flag(backdrop, LV_OBJ_FLAG_CLICKABLE);
		lv_obj_add_event_cb(backdrop, aux_m3_dialog_backdrop_clicked,
				    LV_EVENT_CLICKED, dialog);
	}
	int32_t disp_h = target_disp ?
		lv_display_get_vertical_resolution(target_disp) : 0;
	int32_t dialog_max_h = disp_h > 0 ? disp_h * 84 / 100 : aux_m3_dp(600);
	int32_t content_max_h = disp_h > 0 ? disp_h * 58 / 100 : aux_m3_dp(420);

	lv_obj_set_width(dialog, LV_PCT(90));
	lv_obj_set_height(dialog, LV_SIZE_CONTENT);
	lv_obj_set_style_max_width(dialog, aux_m3_dp(420), 0);
	lv_obj_set_style_max_height(dialog, dialog_max_h, 0);
	lv_obj_center(dialog);
	content = lv_msgbox_get_content(dialog);
	if (content) {
		lv_obj_set_width(content, LV_PCT(100));
		lv_obj_set_height(content, LV_SIZE_CONTENT);
		lv_obj_set_flex_grow(content, 0);
		lv_obj_set_style_max_height(content, content_max_h, 0);
		lv_obj_set_flex_flow(content, LV_FLEX_FLOW_COLUMN);
		lv_obj_set_style_pad_row(content, aux_m3_dp(8), 0);
		lv_obj_set_style_pad_bottom(content, aux_m3_dp(4), 0);
		lv_obj_set_scroll_dir(content, LV_DIR_VER);
		lv_obj_set_scrollbar_mode(content, LV_SCROLLBAR_MODE_AUTO);
	}
	if (title) {
		lv_obj_t *header;

		label = lv_msgbox_add_title(dialog, title);
		aux_m3_text_set_role(label, AUX_M3_TEXT_TITLE);
		lv_label_set_long_mode(label, LV_LABEL_LONG_WRAP);
		header = lv_msgbox_get_header(dialog);
		if (header) {
			lv_obj_set_width(header, LV_PCT(100));
			lv_obj_set_height(header, LV_SIZE_CONTENT);
		}
	}
	if (text && text[0]) {
		label = lv_msgbox_add_text(dialog, text);
		aux_m3_text_set_role(label, AUX_M3_TEXT_BODY_SMALL);
		lv_obj_set_width(label, LV_PCT(100));
		lv_label_set_long_mode(label, LV_LABEL_LONG_WRAP);
	}
	return dialog;
}

static void aux_m3_dialog_adopt_children(lv_obj_t *dialog)
{
	lv_obj_t *header = lv_msgbox_get_header(dialog);
	lv_obj_t *content = lv_msgbox_get_content(dialog);
	lv_obj_t *footer = lv_msgbox_get_footer(dialog);
	int32_t i = 0;

	if (!content)
		return;
	while (i < (int32_t)lv_obj_get_child_count(dialog)) {
		lv_obj_t *child = lv_obj_get_child(dialog, i);

		if (child == header || child == content || child == footer) {
			i++;
			continue;
		}
		lv_obj_set_parent(child, content);
	}
}

lv_obj_t *aux_m3_dialog_action(lv_obj_t *dialog, const char *label)
{
	lv_obj_t *footer;
	lv_obj_t *button = dialog ? lv_msgbox_add_footer_button(dialog, label) : NULL;

	if (!button)
		return NULL;
	aux_m3_dialog_adopt_children(dialog);
	footer = lv_msgbox_get_footer(dialog);
	if (footer) {
		lv_obj_set_width(footer, LV_PCT(100));
		lv_obj_set_height(footer, LV_SIZE_CONTENT);
		lv_obj_set_flex_flow(footer, LV_FLEX_FLOW_ROW_WRAP);
		lv_obj_set_flex_align(footer, LV_FLEX_ALIGN_END,
				      LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
		lv_obj_set_style_pad_column(footer, aux_m3_dp(8), 0);
		lv_obj_set_style_pad_row(footer, aux_m3_dp(6), 0);
	}
	lv_obj_set_size(button, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
	return button;
}

void aux_m3_dialog_close(lv_obj_t *dialog)
{
	if (dialog)
		lv_msgbox_close(dialog);
}

static void aux_m3_held_deleted(lv_event_t *event)
{
	lv_obj_t **slot = lv_event_get_user_data(event);

	/* The slot may hold a newer object by now. */
	if (*slot == lv_event_get_current_target(event))
		*slot = NULL;
}

lv_obj_t *aux_m3_hold(lv_obj_t **slot, lv_obj_t *object)
{
	*slot = object;
	if (object)
		lv_obj_add_event_cb(object, aux_m3_held_deleted, LV_EVENT_DELETE, slot);
	return object;
}

/* ---- Floating Action Button & Progress Indicators ---- */

lv_obj_t *aux_m3_fab(lv_obj_t *parent, const char *icon, const char *label)
{
	const aux_m3_scheme *scheme = aux_m3_scheme_current();
	bool extended = label && label[0];
	lv_obj_t *fab;

	if (!parent)
		return NULL;
	fab = lv_button_create(parent);
	if (!fab)
		return NULL;
	lv_obj_set_style_bg_color(fab, scheme->primary_container, 0);
	lv_obj_set_style_bg_opa(fab, LV_OPA_COVER, 0);
	lv_obj_set_style_text_color(fab, scheme->on_primary_container, 0);
	lv_obj_set_style_radius(fab, aux_m3_dp(16), 0);
	lv_obj_set_style_border_width(fab, aux_m3_dp(1), 0);
	lv_obj_set_style_border_color(fab, scheme->outline_variant, 0);
	lv_obj_set_style_shadow_width(fab, 0, 0);
	lv_obj_set_flex_flow(fab, LV_FLEX_FLOW_ROW);
	lv_obj_set_flex_align(fab, LV_FLEX_ALIGN_CENTER,
			      LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
	if (extended) {
		lv_obj_set_size(fab, LV_SIZE_CONTENT, aux_m3_dp(56));
		lv_obj_set_style_pad_hor(fab, aux_m3_dp(18), 0);
		lv_obj_set_style_pad_ver(fab, aux_m3_dp(12), 0);
		lv_obj_set_style_pad_column(fab, aux_m3_dp(10), 0);
	} else {
		lv_obj_set_size(fab, aux_m3_dp(56), aux_m3_dp(56));
		lv_obj_set_style_pad_all(fab, 0, 0);
	}
	if (icon && icon[0]) {
		lv_obj_t *glyph = lv_label_create(fab);

		lv_label_set_text(glyph, icon);
		lv_obj_set_style_text_color(glyph, scheme->on_primary_container, 0);
	}
	if (extended) {
		lv_obj_t *text = lv_label_create(fab);

		lv_label_set_text(text, label);
		aux_m3_text_set_role(text, AUX_M3_TEXT_LABEL);
		lv_obj_set_style_text_color(text, scheme->on_primary_container, 0);
		aux_lv_set_accessible_name(fab, label);
	} else if (icon && icon[0]) {
		const char *fallback = aux_m3_symbol_fallback_title(icon);

		if (fallback)
			aux_lv_set_accessible_name(fab, fallback);
	}
	return fab;
}

static void aux_m3_linear_indet_cb(void *var, int32_t value)
{
	lv_obj_t *bar = var;
	int32_t start, end;

	if (!bar || !lv_obj_is_valid(bar))
		return;
	start = value - 30;
	end = value;
	if (start < 0)
		start = 0;
	if (end > 100)
		end = 100;
	lv_bar_set_start_value(bar, start, LV_ANIM_OFF);
	lv_bar_set_value(bar, end, LV_ANIM_OFF);
}

lv_obj_t *aux_m3_progress_linear(
	lv_obj_t *parent, int32_t value, int32_t max_value
)
{
	lv_obj_t *bar;

	if (!parent)
		return NULL;
	bar = lv_bar_create(parent);
	if (!bar)
		return NULL;
	lv_obj_set_size(bar, LV_PCT(100), aux_m3_dp(4));
	lv_obj_set_style_radius(bar, LV_RADIUS_CIRCLE, 0);
	lv_obj_set_style_radius(bar, LV_RADIUS_CIRCLE, LV_PART_INDICATOR);
	if (max_value > 0) {
		lv_bar_set_mode(bar, LV_BAR_MODE_NORMAL);
		lv_bar_set_range(bar, 0, max_value);
		lv_bar_set_value(bar, value, LV_ANIM_OFF);
	} else {
		lv_anim_t a;

		lv_bar_set_mode(bar, LV_BAR_MODE_RANGE);
		lv_bar_set_range(bar, 0, 100);
		lv_anim_init(&a);
		lv_anim_set_var(&a, bar);
		lv_anim_set_values(&a, 0, 130);
		lv_anim_set_duration(&a, 1400);
		lv_anim_set_repeat_count(&a, LV_ANIM_REPEAT_INFINITE);
		lv_anim_set_path_cb(&a, lv_anim_path_ease_in_out);
		lv_anim_set_exec_cb(&a, aux_m3_linear_indet_cb);
		lv_anim_start(&a);
	}
	return bar;
}

lv_obj_t *aux_m3_progress_circular(lv_obj_t *parent, int32_t size_dp)
{
	lv_obj_t *spinner;
	int32_t sz = aux_m3_dp(size_dp > 0 ? size_dp : 36);

	if (!parent)
		return NULL;
	spinner = lv_spinner_create(parent);
	if (!spinner)
		return NULL;
	lv_spinner_set_anim_params(spinner, 1000, 240);
	lv_obj_set_size(spinner, sz, sz);
	lv_obj_set_style_arc_width(spinner, aux_m3_dp(3), LV_PART_MAIN);
	lv_obj_set_style_arc_width(spinner, aux_m3_dp(3), LV_PART_INDICATOR);
	lv_obj_set_style_arc_opa(spinner, LV_OPA_TRANSP, LV_PART_MAIN);
	return spinner;
}

/* ---- Snackbar / Toast ---- */

typedef struct aux_m3_snackbar_state {
	lv_display_t *display;
	lv_obj_t *box;
	lv_obj_t *label;
	lv_obj_t *action_btn;
	lv_obj_t *action_lbl;
	lv_timer_t *timer;
	aux_m3_snackbar_action_fn action_cb;
	void *opaque;
	struct aux_m3_snackbar_state *next;
} aux_m3_snackbar_state;

static aux_m3_snackbar_state *aux_m3_snackbars;

static void aux_m3_snackbar_style(aux_m3_snackbar_state *s)
{
	const aux_m3_scheme *scheme = aux_m3_scheme_current();

	if (!s || !s->box || !lv_obj_is_valid(s->box))
		return;
	lv_obj_set_style_bg_color(s->box, scheme->inverse_surface, 0);
	lv_obj_set_style_bg_opa(s->box, LV_OPA_COVER, 0);
	if (s->label && lv_obj_is_valid(s->label))
		lv_obj_set_style_text_color(s->label, scheme->inverse_on_surface, 0);
	if (s->action_lbl && lv_obj_is_valid(s->action_lbl))
		lv_obj_set_style_text_color(s->action_lbl,
					    scheme->primary_container, 0);
}

static void aux_m3_snackbar_unlink(aux_m3_snackbar_state *target)
{
	aux_m3_snackbar_state **slot = &aux_m3_snackbars;

	while (*slot) {
		if (*slot == target) {
			*slot = target->next;
			target->next = NULL;
			return;
		}
		slot = &(*slot)->next;
	}
}

static void aux_m3_snackbar_deleted(lv_event_t *event)
{
	aux_m3_snackbar_state *s = lv_event_get_user_data(event);

	if (!s)
		return;
	if (s->timer) {
		lv_timer_delete(s->timer);
		s->timer = NULL;
	}
	aux_m3_snackbar_unlink(s);
	free(s);
}

static void aux_m3_snackbar_timer_cb(lv_timer_t *timer)
{
	aux_m3_snackbar_state *s = lv_timer_get_user_data(timer);
	lv_obj_t *box;

	if (!s)
		return;
	s->timer = NULL;
	lv_timer_delete(timer);
	box = s->box;
	if (box && lv_obj_is_valid(box))
		lv_obj_delete(box);
}

static void aux_m3_snackbar_action_clicked(lv_event_t *event)
{
	aux_m3_snackbar_state *s = lv_event_get_user_data(event);
	aux_m3_snackbar_action_fn cb;
	void *opaque;
	lv_obj_t *box;

	if (!s)
		return;
	cb = s->action_cb;
	opaque = s->opaque;
	box = s->box;
	if (box && lv_obj_is_valid(box))
		lv_obj_delete(box);
	if (cb)
		cb(opaque);
}

void aux_m3_snackbar_dismiss(lv_display_t *display)
{
	if (!display)
		display = lv_display_get_default();
	for (aux_m3_snackbar_state *s = aux_m3_snackbars; s; ) {
		aux_m3_snackbar_state *next = s->next;

		if (!display || s->display == display) {
			lv_obj_t *box = s->box;

			if (box && lv_obj_is_valid(box))
				lv_obj_delete(box);
		}
		s = next;
	}
}

lv_obj_t *aux_m3_snackbar_show(
	lv_display_t *display, const char *message, const char *action_label,
	aux_m3_snackbar_action_fn action_cb, void *opaque, uint32_t duration_ms
)
{
	lv_obj_t *top, *box, *lbl;
	aux_m3_snackbar_state *s;

	if (!message || !message[0])
		return NULL;
	if (!display)
		display = lv_display_get_default();
	if (!display)
		return NULL;
	aux_m3_snackbar_dismiss(display);
	top = lv_display_get_layer_top(display);
	if (!top)
		return NULL;
	s = calloc(1, sizeof(*s));
	if (!s)
		return NULL;
	box = lv_obj_create(top);
	if (!box) {
		free(s);
		return NULL;
	}
	lv_obj_set_width(box, LV_PCT(92));
	lv_obj_set_height(box, LV_SIZE_CONTENT);
	lv_obj_set_style_max_width(box, aux_m3_dp(520), 0);
	lv_obj_set_style_radius(box, aux_m3_dp(12), 0);
	lv_obj_set_style_border_width(box, aux_m3_dp(1), 0);
	lv_obj_set_style_border_color(box, aux_m3_scheme_current()->outline_variant, 0);
	lv_obj_set_style_pad_hor(box, aux_m3_dp(16), 0);
	lv_obj_set_style_pad_ver(box, aux_m3_dp(12), 0);
	lv_obj_set_style_pad_column(box, aux_m3_dp(12), 0);
	lv_obj_set_style_shadow_width(box, 0, 0);
	lv_obj_set_flex_flow(box, LV_FLEX_FLOW_ROW);
	lv_obj_set_flex_align(box, LV_FLEX_ALIGN_SPACE_BETWEEN,
			      LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
	lv_obj_clear_flag(box, LV_OBJ_FLAG_SCROLLABLE);
	lv_obj_align(box, LV_ALIGN_BOTTOM_MID, 0, -aux_m3_dp(16));

	lbl = lv_label_create(box);
	lv_label_set_text(lbl, message);
	aux_m3_text_set_role(lbl, AUX_M3_TEXT_BODY);
	lv_label_set_long_mode(lbl, LV_LABEL_LONG_WRAP);
	lv_obj_set_flex_grow(lbl, 1);

	s->display = display;
	s->box = box;
	s->label = lbl;
	s->action_cb = action_cb;
	s->opaque = opaque;

	if (action_label && action_label[0]) {
		lv_obj_t *btn = aux_m3_button(box, AUX_M3_BUTTON_TEXT,
					      NULL, action_label);

		if (btn) {
			lv_obj_set_style_pad_hor(btn, aux_m3_dp(10), 0);
			lv_obj_set_style_pad_ver(btn, aux_m3_dp(6), 0);
			lv_obj_add_event_cb(btn, aux_m3_snackbar_action_clicked,
					    LV_EVENT_CLICKED, s);
			s->action_btn = btn;
			s->action_lbl = aux_m3_button_label(btn);
		}
	}

	aux_m3_snackbar_style(s);
	s->next = aux_m3_snackbars;
	aux_m3_snackbars = s;
	lv_obj_add_event_cb(box, aux_m3_snackbar_deleted, LV_EVENT_DELETE, s);

	if (duration_ms != UINT32_MAX) {
		uint32_t ms = duration_ms ? duration_ms : 3000U;

		s->timer = lv_timer_create(aux_m3_snackbar_timer_cb, ms, s);
		if (s->timer)
			lv_timer_set_repeat_count(s->timer, 1);
	}
	return box;
}

/* ---- Modal Bottom Sheet ---- */

typedef struct aux_m3_sheet_state {
	lv_display_t *display;
	lv_obj_t *scrim;
	lv_obj_t *sheet;
	lv_obj_t *handle;
	lv_obj_t *title_lbl;
	lv_obj_t *content;
	aux_m3_sheet_close_fn on_close;
	void *opaque;
	bool closed;
	struct aux_m3_sheet_state *next;
} aux_m3_sheet_state;

static aux_m3_sheet_state *aux_m3_sheets;

static void aux_m3_sheet_style(aux_m3_sheet_state *s)
{
	const aux_m3_scheme *scheme = aux_m3_scheme_current();

	if (!s || !s->sheet || !lv_obj_is_valid(s->sheet))
		return;
	lv_obj_set_style_bg_color(s->sheet, scheme->surface_container_low, 0);
	lv_obj_set_style_bg_opa(s->sheet, LV_OPA_COVER, 0);
	if (s->handle && lv_obj_is_valid(s->handle))
		lv_obj_set_style_bg_color(s->handle, scheme->outline_variant, 0);
	if (s->title_lbl && lv_obj_is_valid(s->title_lbl))
		lv_obj_set_style_text_color(s->title_lbl, scheme->on_surface, 0);
}

static void aux_m3_sheet_unlink(aux_m3_sheet_state *target)
{
	aux_m3_sheet_state **slot = &aux_m3_sheets;

	while (*slot) {
		if (*slot == target) {
			*slot = target->next;
			target->next = NULL;
			return;
		}
		slot = &(*slot)->next;
	}
}

static aux_m3_sheet_state *aux_m3_sheet_find(const lv_obj_t *sheet)
{
	for (aux_m3_sheet_state *s = aux_m3_sheets; s; s = s->next) {
		if (s->sheet == sheet || s->scrim == sheet)
			return s;
	}
	return NULL;
}

static void aux_m3_sheet_scrim_deleted(lv_event_t *event)
{
	aux_m3_sheet_state *s = lv_event_get_user_data(event);
	aux_m3_sheet_close_fn cb;
	void *opaque;
	bool notify;

	if (!s)
		return;
	aux_m3_sheet_unlink(s);
	cb = s->on_close;
	opaque = s->opaque;
	notify = !s->closed;
	s->closed = true;
	free(s);
	if (notify && cb)
		cb(opaque);
}

static void aux_m3_sheet_scrim_clicked(lv_event_t *event)
{
	lv_obj_t *scrim = lv_event_get_current_target(event);
	aux_m3_sheet_state *s = lv_event_get_user_data(event);

	if (lv_event_get_target(event) != scrim || !s)
		return;
	aux_m3_sheet_close(s->sheet);
}

lv_obj_t *aux_m3_sheet_create(
	lv_obj_t *parent, const char *title,
	aux_m3_sheet_close_fn on_close, void *opaque
)
{
	lv_display_t *disp = parent ? lv_obj_get_display(parent) :
		lv_display_get_default();
	lv_obj_t *top, *scrim, *sheet, *handle_row, *handle, *content;
	int32_t disp_h, sheet_max_h, content_max_h;
	aux_m3_sheet_state *s;

	if (!disp)
		return NULL;
	top = lv_display_get_layer_top(disp);
	if (!top)
		return NULL;
	s = calloc(1, sizeof(*s));
	if (!s)
		return NULL;

	scrim = lv_obj_create(top);
	if (!scrim) {
		free(s);
		return NULL;
	}
	lv_obj_set_size(scrim, LV_PCT(100), LV_PCT(100));
	lv_obj_set_pos(scrim, 0, 0);
	lv_obj_set_style_pad_all(scrim, 0, 0);
	lv_obj_set_style_border_width(scrim, 0, 0);
	lv_obj_set_style_radius(scrim, 0, 0);
	lv_obj_set_style_bg_color(scrim, lv_color_black(), 0);
	lv_obj_set_style_bg_opa(scrim, LV_OPA_50, 0);
	lv_obj_clear_flag(scrim, LV_OBJ_FLAG_SCROLLABLE);
	lv_obj_add_flag(scrim, LV_OBJ_FLAG_CLICKABLE);

	disp_h = lv_display_get_vertical_resolution(disp);
	sheet_max_h = disp_h > 0 ? disp_h * 82 / 100 : aux_m3_dp(600);
	content_max_h = disp_h > 0 ? disp_h * 66 / 100 : aux_m3_dp(480);

	sheet = lv_obj_create(scrim);
	if (!sheet) {
		lv_obj_delete(scrim);
		free(s);
		return NULL;
	}
	lv_obj_set_width(sheet, LV_PCT(100));
	lv_obj_set_height(sheet, LV_SIZE_CONTENT);
	lv_obj_set_style_max_width(sheet, aux_m3_dp(560), 0);
	lv_obj_set_style_max_height(sheet, sheet_max_h, 0);
	lv_obj_set_style_radius(sheet, aux_m3_dp(24), 0);
	lv_obj_set_style_border_width(sheet, 0, 0);
	lv_obj_set_style_pad_top(sheet, aux_m3_dp(12), 0);
	lv_obj_set_style_pad_bottom(sheet, aux_m3_dp(44), 0);
	lv_obj_set_style_pad_hor(sheet, aux_m3_dp(16), 0);
	lv_obj_set_style_pad_row(sheet, aux_m3_dp(10), 0);
	lv_obj_set_flex_flow(sheet, LV_FLEX_FLOW_COLUMN);
	lv_obj_clear_flag(sheet, LV_OBJ_FLAG_SCROLLABLE);
	lv_obj_align(sheet, LV_ALIGN_BOTTOM_MID, 0, aux_m3_dp(24));

	handle_row = lv_obj_create(sheet);
	lv_obj_set_size(handle_row, LV_PCT(100), aux_m3_dp(12));
	lv_obj_set_style_pad_all(handle_row, 0, 0);
	lv_obj_set_style_border_width(handle_row, 0, 0);
	lv_obj_set_style_bg_opa(handle_row, LV_OPA_TRANSP, 0);
	lv_obj_clear_flag(handle_row, LV_OBJ_FLAG_SCROLLABLE);

	handle = lv_obj_create(handle_row);
	lv_obj_set_size(handle, aux_m3_dp(36), aux_m3_dp(4));
	lv_obj_set_style_radius(handle, LV_RADIUS_CIRCLE, 0);
	lv_obj_set_style_border_width(handle, 0, 0);
	lv_obj_set_style_pad_all(handle, 0, 0);
	lv_obj_set_style_bg_opa(handle, LV_OPA_COVER, 0);
	lv_obj_center(handle);

	if (title && title[0]) {
		lv_obj_t *lbl = aux_m3_text(sheet, AUX_M3_TEXT_TITLE_MEDIUM,
					    title);

		lv_obj_set_width(lbl, LV_PCT(100));
		lv_label_set_long_mode(lbl, LV_LABEL_LONG_WRAP);
		s->title_lbl = lbl;
	}

	content = lv_obj_create(sheet);
	lv_obj_set_width(content, LV_PCT(100));
	lv_obj_set_height(content, LV_SIZE_CONTENT);
	lv_obj_set_style_max_height(content, content_max_h, 0);
	lv_obj_set_style_pad_all(content, 0, 0);
	lv_obj_set_style_pad_row(content, aux_m3_dp(8), 0);
	lv_obj_set_style_border_width(content, 0, 0);
	lv_obj_set_style_bg_opa(content, LV_OPA_TRANSP, 0);
	lv_obj_set_flex_flow(content, LV_FLEX_FLOW_COLUMN);
	lv_obj_set_scroll_dir(content, LV_DIR_VER);
	lv_obj_set_scrollbar_mode(content, LV_SCROLLBAR_MODE_AUTO);

	s->display = disp;
	s->scrim = scrim;
	s->sheet = sheet;
	s->handle = handle;
	s->content = content;
	s->on_close = on_close;
	s->opaque = opaque;

	aux_m3_sheet_style(s);
	s->next = aux_m3_sheets;
	aux_m3_sheets = s;

	lv_obj_add_event_cb(scrim, aux_m3_sheet_scrim_clicked,
			    LV_EVENT_CLICKED, s);
	lv_obj_add_event_cb(scrim, aux_m3_sheet_scrim_deleted,
			    LV_EVENT_DELETE, s);
	return sheet;
}

lv_obj_t *aux_m3_sheet_content(lv_obj_t *sheet)
{
	aux_m3_sheet_state *s = aux_m3_sheet_find(sheet);

	return s ? s->content : NULL;
}

void aux_m3_sheet_close(lv_obj_t *sheet)
{
	aux_m3_sheet_state *s = aux_m3_sheet_find(sheet);
	lv_obj_t *scrim;

	if (!s)
		return;
	scrim = s->scrim;
	if (scrim && lv_obj_is_valid(scrim))
		lv_obj_delete(scrim);
}

/* ---- Pull-to-Refresh ---- */

typedef struct aux_m3_pull_refresh_state {
	lv_obj_t *scrollable;
	lv_obj_t *header;
	aux_m3_pull_refresh_fn on_refresh;
	void *opaque;
	bool armed;
	bool refreshing;
	struct aux_m3_pull_refresh_state *next;
} aux_m3_pull_refresh_state;

static aux_m3_pull_refresh_state *aux_m3_pull_states;

static void aux_m3_pull_unlink(aux_m3_pull_refresh_state *target)
{
	aux_m3_pull_refresh_state **slot = &aux_m3_pull_states;

	while (*slot) {
		if (*slot == target) {
			*slot = target->next;
			target->next = NULL;
			return;
		}
		slot = &(*slot)->next;
	}
}

static aux_m3_pull_refresh_state *aux_m3_pull_find(const lv_obj_t *scrollable)
{
	for (aux_m3_pull_refresh_state *s = aux_m3_pull_states; s; s = s->next) {
		if (s->scrollable == scrollable)
			return s;
	}
	return NULL;
}

static void aux_m3_pull_event_cb(lv_event_t *event)
{
	lv_event_code_t code = lv_event_get_code(event);
	aux_m3_pull_refresh_state *s = lv_event_get_user_data(event);

	if (!s)
		return;
	if (code == LV_EVENT_DELETE) {
		aux_m3_pull_unlink(s);
		free(s);
		return;
	}
	if (s->refreshing || !s->scrollable || !lv_obj_is_valid(s->scrollable))
		return;
	if (code == LV_EVENT_SCROLL) {
		if (lv_obj_get_scroll_top(s->scrollable) <= -aux_m3_dp(52))
			s->armed = true;
		else if (lv_obj_get_scroll_top(s->scrollable) >= 0)
			s->armed = false;
	} else if (code == LV_EVENT_RELEASED && s->armed) {
		s->armed = false;
		s->refreshing = true;
		if (!s->header || !lv_obj_is_valid(s->header)) {
			lv_obj_t *hdr = lv_obj_create(s->scrollable);

			if (hdr) {
				lv_obj_set_size(hdr, LV_PCT(100), aux_m3_dp(44));
				lv_obj_set_style_pad_all(hdr, aux_m3_dp(6), 0);
				lv_obj_set_style_border_width(hdr, 0, 0);
				lv_obj_set_style_bg_opa(hdr, LV_OPA_TRANSP, 0);
				lv_obj_clear_flag(hdr, LV_OBJ_FLAG_SCROLLABLE);
				lv_obj_set_flex_flow(hdr, LV_FLEX_FLOW_ROW);
				lv_obj_set_flex_align(hdr, LV_FLEX_ALIGN_CENTER,
						      LV_FLEX_ALIGN_CENTER,
						      LV_FLEX_ALIGN_CENTER);
				(void)aux_m3_progress_circular(hdr, 28);
				lv_obj_move_to_index(hdr, 0);
				s->header = hdr;
			}
		}
		if (s->on_refresh)
			s->on_refresh(s->scrollable, s->opaque);
	}
}

int aux_m3_pull_refresh_attach(
	lv_obj_t *scrollable, aux_m3_pull_refresh_fn on_refresh, void *opaque
)
{
	aux_m3_pull_refresh_state *s;

	if (!scrollable || !on_refresh) {
		errno = EINVAL;
		return -1;
	}
	s = aux_m3_pull_find(scrollable);
	if (s) {
		s->on_refresh = on_refresh;
		s->opaque = opaque;
		return 0;
	}
	s = calloc(1, sizeof(*s));
	if (!s)
		return -1;
	s->scrollable = scrollable;
	s->on_refresh = on_refresh;
	s->opaque = opaque;
	s->next = aux_m3_pull_states;
	aux_m3_pull_states = s;
	lv_obj_add_flag(scrollable, LV_OBJ_FLAG_SCROLL_ELASTIC);
	lv_obj_add_event_cb(scrollable, aux_m3_pull_event_cb,
			    LV_EVENT_SCROLL, s);
	lv_obj_add_event_cb(scrollable, aux_m3_pull_event_cb,
			    LV_EVENT_RELEASED, s);
	lv_obj_add_event_cb(scrollable, aux_m3_pull_event_cb,
			    LV_EVENT_DELETE, s);
	return 0;
}

void aux_m3_pull_refresh_finish(lv_obj_t *scrollable)
{
	aux_m3_pull_refresh_state *s = aux_m3_pull_find(scrollable);

	if (!s)
		return;
	s->refreshing = false;
	s->armed = false;
	if (s->header && lv_obj_is_valid(s->header))
		lv_obj_delete(s->header);
	s->header = NULL;
}

/* ---- Long-Press Text Context Sheet (Copy / Cut / Paste / Clear) ---- */

#if LV_USE_TEXTAREA
typedef struct aux_m3_text_ctx {
	lv_obj_t *textarea;
	lv_obj_t *sheet;
} aux_m3_text_ctx;

static void aux_m3_text_ctx_close(void *opaque)
{
	free(opaque);
}

static gui_window_client *aux_m3_text_ctx_client(lv_obj_t *obj)
{
	lv_display_t *disp = obj ? lv_obj_get_display(obj) : NULL;
	aux_lv_window *win = aux_lv_window_for_display(disp);

	return win ? aux_lv_window_client(win) : NULL;
}

static void aux_m3_text_ctx_copy(lv_event_t *event)
{
	aux_m3_text_ctx *ctx = lv_event_get_user_data(event);
	gui_window_client *client;
	const char *txt;
	uint64_t gen = 0;

	if (!ctx || !ctx->textarea || !lv_obj_is_valid(ctx->textarea))
		return;
	client = aux_m3_text_ctx_client(ctx->textarea);
	txt = lv_textarea_get_text(ctx->textarea);
	if (client && (client->caps.features & WINDOW_FEATURE_CLIPBOARD) &&
	    txt && txt[0] &&
	    !gui_window_client_clipboard_set_text(client, txt, strlen(txt),
						  &gen))
		aux_m3_snackbar_show(lv_obj_get_display(ctx->textarea),
				     _("Copied"), NULL, NULL, NULL, 2000);
	aux_m3_sheet_close(ctx->sheet);
}

static void aux_m3_text_ctx_cut(lv_event_t *event)
{
	aux_m3_text_ctx *ctx = lv_event_get_user_data(event);
	gui_window_client *client;
	const char *txt;
	uint64_t gen = 0;

	if (!ctx || !ctx->textarea || !lv_obj_is_valid(ctx->textarea))
		return;
	client = aux_m3_text_ctx_client(ctx->textarea);
	txt = lv_textarea_get_text(ctx->textarea);
	if (client && (client->caps.features & WINDOW_FEATURE_CLIPBOARD) &&
	    txt && txt[0] &&
	    !gui_window_client_clipboard_set_text(client, txt, strlen(txt),
						  &gen)) {
		/* The text goes only once the clipboard has it. */
		lv_textarea_set_text(ctx->textarea, "");
		aux_m3_snackbar_show(lv_obj_get_display(ctx->textarea),
				     _("Cut"), NULL, NULL, NULL, 2000);
	}
	aux_m3_sheet_close(ctx->sheet);
}

static void aux_m3_text_ctx_paste(lv_event_t *event)
{
	aux_m3_text_ctx *ctx = lv_event_get_user_data(event);
	gui_window_client *client;
	gui_window_clipboard_status status;
	gui_window_clipboard_read rd;
	char *buf;

	if (!ctx || !ctx->textarea || !lv_obj_is_valid(ctx->textarea))
		return;
	client = aux_m3_text_ctx_client(ctx->textarea);
	if (client && (client->caps.features & WINDOW_FEATURE_CLIPBOARD) &&
	    gui_window_client_clipboard_query(client, &status) == 0 &&
	    status.format != WINDOW_CLIPBOARD_FORMAT_NONE &&
	    status.length > 0 && status.length <= 65536U) {
		buf = malloc((size_t)status.length + 1U);
		if (buf) {
			if (gui_window_client_clipboard_read_text(
				client, status.generation, buf,
				(size_t)status.length, false, &rd) == 0) {
				buf[rd.copied] = '\0';
				lv_textarea_add_text(ctx->textarea, buf);
			}
			free(buf);
		}
	}
	aux_m3_sheet_close(ctx->sheet);
}

static void aux_m3_text_ctx_clear(lv_event_t *event)
{
	aux_m3_text_ctx *ctx = lv_event_get_user_data(event);

	if (!ctx || !ctx->textarea || !lv_obj_is_valid(ctx->textarea))
		return;
	lv_textarea_set_text(ctx->textarea, "");
	aux_m3_sheet_close(ctx->sheet);
}

static void aux_m3_text_long_press_cb(lv_event_t *event)
{
	lv_obj_t *ta = lv_event_get_current_target(event);
	aux_m3_text_ctx *ctx;
	lv_obj_t *sheet, *content, *item;
	const char *txt;
	bool has_text;

	if (!ta || !lv_obj_is_valid(ta) ||
	    aux_m3_overlay_open(lv_obj_get_display(ta)))
		return;
	ctx = calloc(1, sizeof(*ctx));
	if (!ctx)
		return;
	sheet = aux_m3_sheet_create(ta, _("Text actions"),
				    aux_m3_text_ctx_close, ctx);
	if (!sheet) {
		free(ctx);
		return;
	}
	ctx->textarea = ta;
	ctx->sheet = sheet;
	content = aux_m3_sheet_content(sheet);
	txt = lv_textarea_get_text(ta);
	has_text = txt && txt[0];

	if (has_text && !lv_textarea_get_password_mode(ta)) {
		item = aux_m3_list_item(content, LV_SYMBOL_COPY,
					_("Copy"), NULL);
		if (item)
			lv_obj_add_event_cb(item, aux_m3_text_ctx_copy,
					    LV_EVENT_CLICKED, ctx);
		item = aux_m3_list_item(content, LV_SYMBOL_CUT,
					_("Cut"), NULL);
		if (item)
			lv_obj_add_event_cb(item, aux_m3_text_ctx_cut,
					    LV_EVENT_CLICKED, ctx);
	}
	item = aux_m3_list_item(content, LV_SYMBOL_PASTE, _("Paste"), NULL);
	if (item)
		lv_obj_add_event_cb(item, aux_m3_text_ctx_paste,
				    LV_EVENT_CLICKED, ctx);
	if (has_text) {
		item = aux_m3_list_item(content, LV_SYMBOL_TRASH,
					_("Clear"), NULL);
		if (item)
			lv_obj_add_event_cb(item, aux_m3_text_ctx_clear,
					    LV_EVENT_CLICKED, ctx);
	}
}
#endif

void aux_m3_text_context_attach(lv_obj_t *textarea)
{
#if LV_USE_TEXTAREA
	if (!textarea || !lv_obj_check_type(textarea, &lv_textarea_class))
		return;
	lv_obj_add_event_cb(textarea, aux_m3_text_long_press_cb,
			    LV_EVENT_LONG_PRESSED, NULL);
#else
	(void)textarea;
#endif
}

void aux_m3_overlays_refresh_theme(void)
{
	for (aux_m3_snackbar_state *s = aux_m3_snackbars; s; s = s->next)
		aux_m3_snackbar_style(s);
	for (aux_m3_sheet_state *s = aux_m3_sheets; s; s = s->next)
		aux_m3_sheet_style(s);
}

bool aux_m3_overlay_open(lv_display_t *display)
{
	lv_obj_t *top;
	uint32_t count;

	if (!display)
		display = lv_display_get_default();
	if (!display)
		return false;
	for (aux_m3_app_bar_state *s = aux_m3_app_bar_states; s; s = s->next) {
		if (s->display == display && s->panel &&
		    !lv_obj_has_flag(s->panel, LV_OBJ_FLAG_HIDDEN))
			return true;
	}
	for (aux_m3_sheet_state *s = aux_m3_sheets; s; s = s->next) {
		if (s->display == display && s->scrim &&
		    lv_obj_is_valid(s->scrim) &&
		    !lv_obj_has_flag(s->scrim, LV_OBJ_FLAG_HIDDEN))
			return true;
	}
	top = lv_display_get_layer_top(display);
	if (!top)
		return false;
	count = lv_obj_get_child_count(top);
	for (int32_t i = (int32_t)count - 1; i >= 0; i--) {
		lv_obj_t *child = lv_obj_get_child(top, i);

		if (!child || lv_obj_has_flag(child, LV_OBJ_FLAG_HIDDEN))
			continue;
#if LV_USE_DROPDOWN
		if (lv_obj_check_type(child, &lv_dropdownlist_class))
			return true;
#endif
#if LV_USE_MSGBOX
		if (lv_obj_check_type(child, &lv_msgbox_backdrop_class) ||
		    lv_obj_check_type(child, &lv_msgbox_class))
			return true;
#endif
	}
	return false;
}

bool aux_m3_handle_back(lv_display_t *display)
{
	lv_obj_t *top;
	uint32_t count;

	if (!display)
		display = lv_display_get_default();
	if (!display)
		return false;
	for (aux_m3_app_bar_state *s = aux_m3_app_bar_states; s; s = s->next) {
		if (s->display == display && s->panel &&
		    !lv_obj_has_flag(s->panel, LV_OBJ_FLAG_HIDDEN)) {
			aux_m3_app_bar_panel_close(s);
			return true;
		}
	}
	for (aux_m3_sheet_state *s = aux_m3_sheets; s; s = s->next) {
		if (s->display == display && s->scrim &&
		    lv_obj_is_valid(s->scrim) &&
		    !lv_obj_has_flag(s->scrim, LV_OBJ_FLAG_HIDDEN)) {
			aux_m3_sheet_close(s->sheet);
			return true;
		}
	}
	top = lv_display_get_layer_top(display);
	if (!top)
		return false;
	count = lv_obj_get_child_count(top);
	for (int32_t i = (int32_t)count - 1; i >= 0; i--) {
		lv_obj_t *child = lv_obj_get_child(top, i);

		if (!child || lv_obj_has_flag(child, LV_OBJ_FLAG_HIDDEN))
			continue;
#if LV_USE_DROPDOWN
		if (lv_obj_check_type(child, &lv_dropdownlist_class)) {
			lv_obj_delete(child);
			return true;
		}
#endif
#if LV_USE_MSGBOX
		if (lv_obj_check_type(child, &lv_msgbox_backdrop_class)) {
			lv_obj_t *box = lv_obj_get_child(child, 0);

			if (box && lv_obj_check_type(box, &lv_msgbox_class)) {
				aux_m3_dialog_dismiss(box);
				return true;
			}
		}
		if (lv_obj_check_type(child, &lv_msgbox_class)) {
			aux_m3_dialog_dismiss(child);
			return true;
		}
#endif
	}
	return false;
}
