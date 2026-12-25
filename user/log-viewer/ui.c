/* SPDX-License-Identifier: LGPL-3.0-or-later */

#include"log-viewer-private.h"
#include<gui/i18n.h>
#include<gui/lvgl-app-host.h>
#include<gui/lvgl-fonts.h>
#include<gui/lvgl-material.h>
#include<gui/lvgl-window.h>
#include<errno.h>
#include<linux/input-event-codes.h>
#include<stdio.h>
#include<stdlib.h>
#include<string.h>

#define LOG_VIEWER_TIME_WIDTH_DP 112
#define LOG_VIEWER_FONT_PX 13U
#define LOG_VIEWER_FONT_MIN_PX 8U
#define LOG_VIEWER_FONT_MAX_PX 26U

static uint32_t log_viewer_isqrt(uint64_t value)
{
	uint64_t res = 0, bit = 1ULL << 62;

	while (bit > value)
		bit >>= 2;
	while (bit) {
		if (value >= res + bit) {
			value -= res + bit;
			res = (res >> 1) + bit;
		} else {
			res >>= 1;
		}
		bit >>= 2;
	}
	return (uint32_t)res;
}

static const char*const log_viewer_filter_names[LOG_VIEWER_FILTER_COUNT]={N_("All"),N_("Warnings"),N_("Errors")};

/* A line takes its level's colour: errors the error colour, warnings amber, chatter muted. */
static lv_color_t log_viewer_level_color(log_viewer_level level){
	const aux_m3_scheme*scheme=aux_m3_scheme_current();
	if(level>=LOG_VIEWER_LEVEL_ERROR)return scheme->error;
	if (level == LOG_VIEWER_LEVEL_WARNING)
		return scheme->dark ? lv_palette_main(LV_PALETTE_AMBER) :
				      lv_color_hex(0xb45309);
	if(level==LOG_VIEWER_LEVEL_NOTICE)return scheme->primary;
	if(level&&level<=LOG_VIEWER_LEVEL_DEBUG)return scheme->on_surface_variant;
	return scheme->on_surface;
}

static uint64_t log_viewer_row_key(size_t index,void*opaque){
	log_viewer_ui*ui=opaque;
	if(index>=ui->row_count)return 0;
	return ((ui->model.source_epoch&UINT64_C(0xffffffff))<<32)|
		(ui->model.lines[ui->rows[index]].sequence&UINT64_C(0xffffffff));
}

static int log_viewer_row_find(uint64_t key,size_t*index,void*opaque){
	log_viewer_ui*ui=opaque;
	for(size_t i=0;i<ui->row_count;i++)if(log_viewer_row_key(i,opaque)==key){
		if(index)*index=i;
		return 0;
	}
	return -(errno=ENOENT);
}

static lv_obj_t*log_viewer_row_create(lv_obj_t*parent,void*opaque){
	(void)opaque;
	lv_obj_t*row=aux_m3_list_item(parent,NULL,"","");
	if(row)lv_group_remove_obj(row);
	return row;
}

static int log_viewer_row_bind(
	lv_obj_t*row,size_t index,uint64_t key,uint64_t ticket,void*opaque
){
	log_viewer_ui*ui=opaque;
	log_viewer_line*line;
	if(index>=ui->row_count||log_viewer_row_key(index,opaque)!=key)return -(errno=EAGAIN);
	line=&ui->model.lines[ui->rows[index]];
	aux_m3_list_item_set_headline(row,line->time);
	aux_m3_list_item_set_supporting(row,line->message);
	if(lv_obj_get_child(row,0))lv_obj_set_style_text_color(
		lv_obj_get_child(row,0),log_viewer_level_color(line->level),0);
	(void)ticket;
	return 0;
}

static void log_viewer_row_unbind(
	lv_obj_t*row,size_t index,uint64_t key,uint64_t ticket,void*opaque
){
	(void)index,(void)key,(void)ticket,(void)opaque;
	if(row){
		aux_m3_list_item_set_headline(row,"");
		aux_m3_list_item_set_supporting(row,NULL);
	}
}

static void log_viewer_row_destroy(lv_obj_t*row,void*opaque){
	(void)row,(void)opaque;
}

static aux_m3_recycler_model log_viewer_recycler_model(log_viewer_ui*ui){
	return (aux_m3_recycler_model){
		.count=ui->row_count,.epoch=ui->epoch?:1,.revision=ui->page?:1,
		.min_height=aux_m3_dp(56),.estimate_height=aux_m3_dp(72),.max_height=aux_m3_dp(4096),
		.gap=0,.layout_revision=1,.key_at=log_viewer_row_key,.find=log_viewer_row_find,
		.create=log_viewer_row_create,.bind=log_viewer_row_bind,
		.unbind=log_viewer_row_unbind,.destroy=log_viewer_row_destroy,.opaque=ui,
	};
}

static void log_viewer_apply_font(log_viewer_ui*ui,uint32_t px){
	if(!ui||!ui->table)return;
	if(px<LOG_VIEWER_FONT_MIN_PX)px=LOG_VIEWER_FONT_MIN_PX;
	if(px>LOG_VIEWER_FONT_MAX_PX)px=LOG_VIEWER_FONT_MAX_PX;
	if(ui->font_px==px)return;
	ui->font_px=px;
	lv_obj_set_style_text_font(ui->table,aux_lv_font_mono_px(px),0);
	lv_obj_update_layout(ui->table);
	if(ui->recycler)(void)aux_m3_recycler_invalidate(ui->recycler);
	lv_obj_invalidate(ui->table);
}

static void log_viewer_pager_update(log_viewer_ui*ui){
	char text[32];
	if(!ui->page_label||!ui->slider)return;
	if(ui->page_count)
		snprintf(text,sizeof(text),"%zu/%zu",ui->page,ui->page_count);
	else snprintf(text,sizeof(text),"0/0");
	lv_label_set_text(ui->page_label,text);
	ui->pager_updating=true;
	lv_slider_set_range(ui->slider,0,ui->page_count?ui->page_count-1U:0);
	lv_slider_set_value(ui->slider,ui->page_count?ui->page-1U:0,LV_ANIM_OFF);
	ui->pager_updating=false;
}

/* The level filter, and the words a host asks for. */
static bool log_viewer_matches(const log_viewer_ui*ui,const log_viewer_line*line){
	if(!log_viewer_line_shown(line,ui->filter))return false;
	return !ui->query||!ui->query[0]||strstr(line->message,ui->query)||strstr(line->time,ui->query);
}

/* The rows the filter keeps on the current page, newest last and in view. */
static int log_viewer_show(log_viewer_ui*ui){
	const log_viewer_model*model=&ui->model;
	size_t shown=0,first,rows_on_page,matching=0,seen=0;
	for(size_t index=0;index<model->count;index++)
		if(log_viewer_matches(ui,&model->lines[index]))matching++;
	ui->matching=matching;
	ui->page_count=log_viewer_page_count(matching,ui->per_page);
	ui->page=log_viewer_page_clamp(ui->page,ui->page_count);
	first=log_viewer_page_first(
		ui->page,ui->per_page,matching,&rows_on_page
	);
	if(rows_on_page>ui->row_capacity){
		size_t*rows=realloc(ui->rows,rows_on_page*sizeof(*rows));
		if(!rows)return -1;
		ui->rows=rows,ui->row_capacity=rows_on_page;
	}
	for(size_t index=0;index<model->count&&shown<rows_on_page;index++){
		if(!log_viewer_matches(ui,&model->lines[index]))continue;
		if(seen++<first)continue;
		ui->rows[shown++]=index;
	}
	ui->row_count=shown;
	log_viewer_pager_update(ui);
	if(!ui->recycler)return 0;
	ui->epoch++;
	{
		aux_m3_recycler_model recycler_model=log_viewer_recycler_model(ui);
		if(aux_m3_recycler_set_model(ui->recycler,&recycler_model)<0)return -1;
	}
	snprintf(ui->summary,sizeof(ui->summary),_("%zu of %zu lines"),matching,model->count);
	if(ui->status)lv_label_set_text(ui->status,ui->summary);
	lv_obj_update_layout(ui->table);
	lv_obj_scroll_to_y(ui->table,LV_COORD_MAX,LV_ANIM_OFF);
	(void)aux_m3_recycler_refresh(ui->recycler);
	return 0;
}

/* The rows stay as they are; the status says why they are not newer. */
int log_viewer_ui_read_failed(log_viewer_ui*ui){
	if(ui->status){
		snprintf(ui->summary,sizeof(ui->summary),"%s: %s",ui->path,strerror(errno));
		lv_label_set_text(ui->status,ui->summary);
	}
	return -1;
}

int log_viewer_ui_reload(log_viewer_ui*ui){
	if(log_viewer_model_load(&ui->model,ui->path)<0)return log_viewer_ui_read_failed(ui);
	return log_viewer_show(ui);
}

int log_viewer_ui_merge(
	log_viewer_ui*ui,log_viewer_model*added,bool whole,bool newest
){
	int changed=log_viewer_model_merge(&ui->model,added,whole);
	if(changed<0)return log_viewer_ui_read_failed(ui);
	if(!changed)return 0;
	if(newest)ui->page=SIZE_MAX;
	return log_viewer_show(ui);
}

void log_viewer_ui_set_filter(log_viewer_ui*ui,log_viewer_filter filter){
	if(filter>=LOG_VIEWER_FILTER_COUNT)return;
	ui->filter=filter;
	ui->page=1;
	for(unsigned index=0;index<LOG_VIEWER_FILTER_COUNT;index++)if(ui->chips[index]){
		if(index==filter)lv_obj_add_state(ui->chips[index],LV_STATE_CHECKED);
		else lv_obj_remove_state(ui->chips[index],LV_STATE_CHECKED);
	}
	(void)log_viewer_show(ui);
}

static void log_viewer_reload_clicked(lv_event_t*event){
	(void)log_viewer_ui_reload(lv_event_get_user_data(event));
}

int log_viewer_ui_set_page(log_viewer_ui*ui,size_t page){
	if(!ui){errno=EINVAL;return -1;}
	ui->page=log_viewer_page_clamp(page,ui->page_count);
	return log_viewer_show(ui);
}

size_t log_viewer_ui_set_per_page(log_viewer_ui*ui,size_t per_page){
	if(!ui||per_page<LOG_VIEWER_PER_PAGE_MIN||per_page>LOG_VIEWER_PER_PAGE_MAX)
		return ui?ui->per_page:0;
	ui->per_page=per_page;
	ui->page=1;
	(void)log_viewer_show(ui);
	return ui->per_page;
}

void log_viewer_ui_page_action(log_viewer_ui*ui,const char*action){
	if(!strcmp(action,"first"))ui->page=1;
	else if(!strcmp(action,"previous"))ui->page=ui->page?ui->page-1U:1U;
	else if(!strcmp(action,"next"))ui->page=ui->page+1U;
	else if(!strcmp(action,"last"))ui->page=ui->page_count;
	(void)log_viewer_ui_set_page(ui,ui->page);
}

static void log_viewer_page_button(lv_event_t*event){
	const char*action=lv_obj_get_user_data(lv_event_get_target(event));
	if(action)log_viewer_ui_page_action(lv_event_get_user_data(event),action);
}

static void log_viewer_slider_changed(lv_event_t*event){
	log_viewer_ui*ui=lv_event_get_user_data(event);
	size_t page;
	if(ui->pager_updating)return;
	page=(size_t)lv_slider_get_value(lv_event_get_target(event))+1U;
	(void)log_viewer_ui_set_page(ui,page);
}

void log_viewer_ui_end(log_viewer_ui*ui){
	if(ui->recycler){
		lv_obj_update_layout(ui->table);
	}
	if(ui->table)lv_obj_scroll_to_y(ui->table,LV_COORD_MAX,LV_ANIM_OFF);
	if(ui->recycler)(void)aux_m3_recycler_refresh(ui->recycler);
}

static void log_viewer_end_clicked(lv_event_t*event){
	log_viewer_ui_end(lv_event_get_user_data(event));
}

static void log_viewer_chip_clicked(lv_event_t*event){
	log_viewer_ui*ui=lv_event_get_user_data(event);
	lv_obj_t*chip=lv_event_get_target(event);
	for(unsigned index=0;index<LOG_VIEWER_FILTER_COUNT;index++)
		if(ui->chips[index]==chip)log_viewer_ui_set_filter(ui,(log_viewer_filter)index);
}

/* On a narrow window the summary takes its own line under the filters instead of squeezing beside them. */
static void log_viewer_filters_resized(lv_event_t*event){
	log_viewer_ui*ui=lv_event_get_user_data(event);
	lv_obj_t*row=lv_event_get_target(event);
	bool narrow=lv_obj_get_width(row)<aux_m3_dp(600);
	if(!ui||!ui->status||narrow==(lv_obj_get_style_flex_flow(row,0)==LV_FLEX_FLOW_ROW_WRAP))return;
	lv_obj_set_flex_flow(row,narrow?LV_FLEX_FLOW_ROW_WRAP:LV_FLEX_FLOW_ROW);
	lv_obj_set_style_pad_row(row,aux_m3_dp(8),0);
	lv_obj_set_flex_grow(ui->status,narrow?0:1);
	lv_obj_set_width(ui->status,narrow?LV_PCT(100):LV_SIZE_CONTENT);
	lv_obj_set_style_text_align(ui->status,narrow?LV_TEXT_ALIGN_LEFT:LV_TEXT_ALIGN_RIGHT,0);
}

static void log_viewer_control_close(log_viewer_ui*ui){
	aux_m3_dialog_close(ui->control_dialog);
}

static void log_viewer_control_cancel(lv_event_t*event){
	log_viewer_control_close(lv_event_get_user_data(event));
}

static void log_viewer_control_apply(lv_event_t*event){
	log_viewer_ui*ui=lv_event_get_user_data(event);
	lv_obj_t*input=aux_m3_text_field_input(ui->control_field);
	const char*text=input?lv_textarea_get_text(input):NULL;
	char*end;
	unsigned long value;
	errno=0;
	value=text&&text[0]?strtoul(text,&end,10):0;
	if(errno||!text||!text[0]||end==text||*end||
	   value<LOG_VIEWER_PER_PAGE_MIN||value>LOG_VIEWER_PER_PAGE_MAX){
		if(input){
			lv_textarea_set_placeholder_text(input,_("Enter at least 64 lines"));
			lv_obj_set_style_border_color(
				ui->control_field,aux_m3_scheme_current()->error,0
			);
		}
		return;
	}
	(void)log_viewer_ui_set_per_page(ui,(size_t)value);
	(void)log_viewer_settings_save((size_t)value);
	log_viewer_control_close(ui);
}

static void log_viewer_control_clicked(lv_event_t*event){
	log_viewer_ui*ui=lv_event_get_user_data(event);
	lv_obj_t*apply,*cancel;
	char text[32];
	if(ui->control_dialog)return;
	if(!aux_m3_hold(&ui->control_dialog,
		aux_m3_dialog(ui->screen,_("Control"),NULL)))return;
	snprintf(text,sizeof(text),"%zu",ui->per_page);
	aux_m3_hold(&ui->control_field,
		aux_m3_text_field(ui->control_dialog,_("Lines per page"),text));
	if(ui->control_field)lv_textarea_set_text(
		aux_m3_text_field_input(ui->control_field),text
	);
	cancel=aux_m3_dialog_action(ui->control_dialog,_("Cancel"));
	lv_obj_add_event_cb(cancel,log_viewer_control_cancel,LV_EVENT_CLICKED,ui);
	apply=aux_m3_dialog_action(ui->control_dialog,_("Apply"));
	lv_obj_add_event_cb(apply,log_viewer_control_apply,LV_EVENT_CLICKED,ui);
}

void log_viewer_ui_init(log_viewer_ui*ui,const char*path){
	memset(ui,0,sizeof(*ui));
	ui->path=path?path:LOG_VIEWER_DEFAULT_PATH;
	ui->page=1;
	ui->font_px = LOG_VIEWER_FONT_PX;
	log_viewer_settings_load(&ui->per_page);
}

void log_viewer_ui_destroy(log_viewer_ui*ui){
	log_viewer_model_clear(&ui->model);
	aux_m3_recycler_destroy(ui->recycler);
	ui->recycler=NULL;
	free(ui->rows);
	ui->rows=NULL,ui->row_count=ui->row_capacity=0;
}

/* The log itself: rows as tall as their message, recycled. */
static void log_viewer_build_table(log_viewer_ui*ui,lv_obj_t*parent){
	const aux_m3_scheme*scheme=aux_m3_scheme_current();
	ui->table=lv_obj_create(parent);
	lv_obj_remove_style_all(ui->table);
	lv_obj_set_width(ui->table,LV_PCT(100));
	lv_obj_set_flex_grow(ui->table,1);
	lv_obj_set_style_bg_color(ui->table,scheme->surface_container_lowest,0);
	lv_obj_set_style_bg_opa(ui->table,LV_OPA_COVER,0);
	lv_obj_set_style_border_width(ui->table,0,0);
	lv_obj_set_style_radius(ui->table,0,0);
	lv_obj_set_style_pad_bottom(ui->table,aux_m3_dp(6),0);
	lv_obj_set_style_pad_all(ui->table,0,0);
	lv_obj_set_style_text_font(ui->table,aux_lv_font_mono_px(ui->font_px?:LOG_VIEWER_FONT_PX),0);
	{
		aux_m3_recycler_model recycler_model;
		recycler_model=log_viewer_recycler_model(ui);
		ui->recycler=aux_m3_recycler_create(ui->table,&recycler_model);
	}
}

lv_obj_t*log_viewer_ui_embed(log_viewer_ui*ui,lv_obj_t*parent){
	/* The old table went with the host's old views. */
	aux_m3_recycler_destroy(ui->recycler);
	ui->recycler=NULL;
	ui->status=ui->page_label=ui->slider=NULL;
	memset(ui->chips,0,sizeof(ui->chips));
	ui->screen=lv_obj_get_screen(parent);
	log_viewer_build_table(ui,parent);
	return ui->table;
}

void log_viewer_ui_embed_chrome(
	log_viewer_ui*ui,lv_obj_t*const chips[LOG_VIEWER_FILTER_COUNT],
	lv_obj_t*status,lv_obj_t*slider,lv_obj_t*page_label
){
	ui->status=status,ui->slider=slider,ui->page_label=page_label;
	for(unsigned index=0;index<LOG_VIEWER_FILTER_COUNT;index++){
		if(!(ui->chips[index]=chips[index]))continue;
		lv_obj_add_event_cb(chips[index],log_viewer_chip_clicked,LV_EVENT_CLICKED,ui);
		if(index==ui->filter)lv_obj_add_state(chips[index],LV_STATE_CHECKED);
		else lv_obj_remove_state(chips[index],LV_STATE_CHECKED);
	}
	if(slider)lv_obj_add_event_cb(slider,log_viewer_slider_changed,LV_EVENT_VALUE_CHANGED,ui);
}

void log_viewer_ui_zoom(log_viewer_ui*ui,int delta){
	int px=(int)(ui->font_px?:LOG_VIEWER_FONT_PX)+delta;
	log_viewer_apply_font(ui,px>0?(uint32_t)px:1U);
}

/* Reload and jump to the end in the bar, the level filter under it, then the log and pager. */
void log_viewer_ui_build(lv_obj_t*screen,void*opaque){
	const aux_m3_scheme*scheme=aux_m3_scheme_current();
	log_viewer_ui*ui=opaque;
	static const char*const actions[]={"first","previous","next","last"};
	static const char*const icons[]={LV_SYMBOL_PREV,LV_SYMBOL_LEFT,LV_SYMBOL_RIGHT,LV_SYMBOL_NEXT};
	static const char*const names[]={N_("First page"),N_("Previous page"),N_("Next page"),N_("Last page")};
	lv_obj_t*bar,*button,*row;
	ui->screen=screen;
	if(ui->recycler){
		aux_m3_recycler_destroy(ui->recycler);
		ui->recycler=NULL;
	}
	lv_obj_remove_flag(screen,LV_OBJ_FLAG_SCROLLABLE);
	lv_obj_set_flex_flow(screen,LV_FLEX_FLOW_COLUMN);
	bar=aux_m3_app_bar(screen,NULL,_("Log Viewer"));
	button=aux_m3_app_bar_action(bar,LV_SYMBOL_SETTINGS,NULL);
	(void)aux_lv_set_accessible_name(button,_("Control"));
	lv_obj_add_event_cb(button,log_viewer_control_clicked,LV_EVENT_CLICKED,ui);
	button=aux_m3_app_bar_action(bar,LV_SYMBOL_DOWN,NULL);
	(void)aux_lv_set_accessible_name(button,_("Newest"));
	lv_obj_add_event_cb(button,log_viewer_end_clicked,LV_EVENT_CLICKED,ui);
	button=aux_m3_app_bar_action(bar,LV_SYMBOL_REFRESH,NULL);
	(void)aux_lv_set_accessible_name(button,_("Refresh"));
	lv_obj_add_event_cb(button,log_viewer_reload_clicked,LV_EVENT_CLICKED,ui);
	row = lv_obj_create(screen);
	lv_obj_remove_style_all(row);
	lv_obj_set_size(row, LV_PCT(100), LV_SIZE_CONTENT);
	lv_obj_set_style_bg_color(row, scheme->surface_container_low, 0);
	lv_obj_set_style_bg_opa(row, LV_OPA_COVER, 0);
	lv_obj_set_style_border_color(row, scheme->outline_variant, 0);
	lv_obj_set_style_border_width(row, aux_m3_dp(1), 0);
	lv_obj_set_style_border_side(row, LV_BORDER_SIDE_BOTTOM, 0);
	lv_obj_set_style_pad_hor(row, aux_m3_dp(16), 0);
	lv_obj_set_style_pad_ver(row, aux_m3_dp(8), 0);
	lv_obj_set_style_pad_column(row, aux_m3_dp(8), 0);
	lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
	lv_obj_set_flex_align(row, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
	for(unsigned index=0;index<LOG_VIEWER_FILTER_COUNT;index++){
		ui->chips[index]=aux_m3_chip(row,NULL,_(log_viewer_filter_names[index]),true);
		lv_obj_add_event_cb(ui->chips[index],log_viewer_chip_clicked,LV_EVENT_CLICKED,ui);
	}
	ui->status=aux_m3_text(row,AUX_M3_TEXT_LABEL,"");
	aux_m3_text_set_variant(ui->status);
	lv_obj_set_flex_grow(ui->status,1);
	lv_obj_set_style_text_align(ui->status,LV_TEXT_ALIGN_RIGHT,0);
	lv_obj_add_event_cb(row,log_viewer_filters_resized,LV_EVENT_SIZE_CHANGED,ui);
	log_viewer_build_table(ui,screen);
	ui->pager=lv_obj_create(screen);
	lv_obj_remove_style_all(ui->pager);
	lv_obj_set_size(ui->pager, LV_PCT(100), LV_SIZE_CONTENT);
	lv_obj_set_style_bg_color(ui->pager, scheme->surface_container_low, 0);
	lv_obj_set_style_bg_opa(ui->pager, LV_OPA_COVER, 0);
	lv_obj_set_style_border_color(ui->pager, scheme->outline_variant, 0);
	lv_obj_set_style_border_width(ui->pager, aux_m3_dp(1), 0);
	lv_obj_set_style_border_side(ui->pager, LV_BORDER_SIDE_TOP, 0);
	lv_obj_set_style_pad_hor(ui->pager, aux_m3_dp(12), 0);
	lv_obj_set_style_pad_ver(ui->pager, aux_m3_dp(8), 0);
	lv_obj_set_style_pad_column(ui->pager,aux_m3_dp(6),0);
	lv_obj_set_flex_flow(ui->pager,LV_FLEX_FLOW_ROW);
	lv_obj_set_flex_align(ui->pager,LV_FLEX_ALIGN_START,LV_FLEX_ALIGN_CENTER,LV_FLEX_ALIGN_CENTER);
	for(unsigned index=0;index<4;index++){
		button=aux_m3_button(ui->pager,AUX_M3_BUTTON_ICON,icons[index],NULL);
		lv_obj_set_user_data(button,(void*)actions[index]);
		(void)aux_lv_set_accessible_name(button,_(names[index]));
		lv_obj_add_event_cb(button,log_viewer_page_button,LV_EVENT_CLICKED,ui);
	}
	ui->slider=lv_slider_create(ui->pager);
	lv_obj_set_flex_grow(ui->slider,1);
	lv_obj_add_event_cb(ui->slider,log_viewer_slider_changed,LV_EVENT_VALUE_CHANGED,ui);
	ui->page_label=aux_m3_text(ui->pager,AUX_M3_TEXT_LABEL,"0/0");
	lv_obj_update_layout(screen);
	log_viewer_pager_update(ui);
	log_viewer_ui_set_filter(ui,ui->filter);
	(void)log_viewer_ui_reload(ui);
}

static uint32_t log_viewer_pinch_dist(const log_viewer_ui *ui)
{
	int64_t dx = (int64_t)ui->pinch_x[1] - (int64_t)ui->pinch_x[0];
	int64_t dy = (int64_t)ui->pinch_y[1] - (int64_t)ui->pinch_y[0];

	return log_viewer_isqrt((uint64_t)(dx * dx + dy * dy));
}

/* Escape closes the window; two-finger pinch zooms the log font size. */
int log_viewer_ui_event(const struct window_event *event, void *opaque)
{
	log_viewer_ui *ui = opaque;

	if (!event)
		return AUX_LV_APP_EVENT_NONE;
	if (ui && event->type == WINDOW_EVENT_TOUCH_DOWN) {
		int32_t id = (int32_t)event->input.slot;
		int slot = -1;

		for (int i = 0; i < (int)ui->pinch_count; i++)
			if (ui->pinch_ids[i] == id)
				slot = i;
		if (slot < 0 && ui->pinch_count < 2U)
			slot = (int)ui->pinch_count++;
		if (slot >= 0) {
			ui->pinch_ids[slot] = id;
			ui->pinch_x[slot] = (int32_t)event->input.local_x;
			ui->pinch_y[slot] = (int32_t)event->input.local_y;
		}
		if (ui->pinch_count == 2U) {
			ui->pinch_start_dist = log_viewer_pinch_dist(ui);
			ui->pinch_start_font = ui->font_px ?: LOG_VIEWER_FONT_PX;
		}
		return AUX_LV_APP_EVENT_NONE;
	}
	if (ui && event->type == WINDOW_EVENT_TOUCH_MOTION) {
		int32_t id = (int32_t)event->input.slot;

		for (int i = 0; i < (int)ui->pinch_count; i++) {
			if (ui->pinch_ids[i] == id) {
				ui->pinch_x[i] = (int32_t)event->input.local_x;
				ui->pinch_y[i] = (int32_t)event->input.local_y;
			}
		}
		if (ui->pinch_count == 2U && ui->pinch_start_dist >= 24U) {
			uint32_t dist = log_viewer_pinch_dist(ui);

			if (dist >= 16U) {
				uint32_t target = (uint32_t)(
					((uint64_t)ui->pinch_start_font * dist +
					 ui->pinch_start_dist / 2U) / ui->pinch_start_dist
				);

				if (target != ui->font_px) {
					log_viewer_apply_font(ui, target);
					return AUX_LV_APP_EVENT_REDRAW;
				}
			}
		}
		return AUX_LV_APP_EVENT_NONE;
	}
	if (ui && (event->type == WINDOW_EVENT_TOUCH_UP ||
		   event->type == WINDOW_EVENT_TOUCH_CANCEL)) {
		if (event->type == WINDOW_EVENT_TOUCH_CANCEL) {
			ui->pinch_count = 0;
			ui->pinch_start_dist = 0;
		} else {
			int32_t id = (int32_t)event->input.slot;

			for (int i = 0; i < (int)ui->pinch_count; i++) {
				if (ui->pinch_ids[i] == id) {
					if (i == 0 && ui->pinch_count == 2U) {
						ui->pinch_ids[0] = ui->pinch_ids[1];
						ui->pinch_x[0] = ui->pinch_x[1];
						ui->pinch_y[0] = ui->pinch_y[1];
					}
					ui->pinch_count--;
					ui->pinch_start_dist = 0;
					break;
				}
			}
		}
		return AUX_LV_APP_EVENT_NONE;
	}
	if (event->type == WINDOW_EVENT_KEYBOARD_KEY && event->input.input_type == EV_KEY &&
	    event->input.input_code == KEY_ESC && event->input.input_value == 1) {
		if (ui && ui->control_dialog) {
			log_viewer_control_close(ui);
			return AUX_LV_APP_EVENT_NONE;
		}
		return AUX_LV_APP_EVENT_QUIT;
	}
	return AUX_LV_APP_EVENT_NONE;
}
