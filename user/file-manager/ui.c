/* SPDX-License-Identifier: LGPL-3.0-or-later */

#include"file-manager-private.h"
#include<gui/lvgl-app-host.h>
#include<gui/lvgl-fonts.h>
#include<gui/lvgl-material.h>
#include<gui/i18n.h>
#include<gui/lvgl-window.h>
#include<errno.h>
#include<linux/input-event-codes.h>
#include<lvgl.h>
#include<signal.h>
#include<stdio.h>
#include<stdlib.h>
#include<string.h>
#include<strings.h>
#include<sys/wait.h>
#include<time.h>
#include<unistd.h>

/* FontAwesome glyphs the LVGL symbol set has no name for. */
#define FILES_ICON_GRID "\xEF\x80\x89"
#define FILES_ICON_LINK "\xEF\x83\x81"
#define FILES_ICON_TEXT "\xEF\x85\x9C"
#define FILES_ICON_ARCHIVE "\xEF\x87\x86"
#define FILES_ICON_RAMDISK "\xEF\x87\x80"

/* Below this width the bars keep their icons and drop the labels. */
#define FILES_NARROW_DP 600
/* How far the list scrolls before the path and sort strips fold away. */
#define FILES_COLLAPSE_SCROLL 24

typedef enum files_dialog_kind{
	FILES_DIALOG_NONE,
	FILES_DIALOG_PROMPT,
	FILES_DIALOG_DELETE,
	FILES_DIALOG_CHOOSER,
}files_dialog_kind;

typedef struct files_ctx{
	gui_file_manager*manager;
	file_manager_posix_context backend;
	lv_obj_t*screen;
	lv_obj_t*title;
	lv_obj_t*back;
	lv_obj_t*forward;
	lv_obj_t*up;
	lv_obj_t*hidden;
	lv_obj_t*view;
	lv_obj_t*crumbs;
	lv_obj_t*sorts;
	lv_obj_t*content;
	lv_obj_t*row_list;
	aux_m3_recycler*recycler;
	lv_obj_t*bar;
	lv_obj_t*snackbar;
	lv_obj_t*dialog;
	lv_obj_t*dialog_input;
	files_dialog_kind dialog_kind;
	/* What the drawn list shows, so a selection change does not redraw it. */
	uint64_t listing;
	uint64_t chooser_listing;
	size_t row_count;
	size_t last_click_index;
	uint64_t last_click_key,last_click_ticket;
	lv_obj_t*last_click_holder;
	lv_obj_t*press_holder;
	uint64_t press_key,press_ticket,press_listing,last_click_listing;
	uint32_t last_click_tick;
	unsigned output;
	bool focused;
	bool touch_input;
	bool shift;
	bool control;
	bool alt;
	bool follow_cursor;
	bool sync_pending;
	bool strips_collapsed;
}files_ctx;

static files_ctx files_main;
static lv_obj_t*files_rows[GUI_FILE_MANAGER_PAGE_CAPACITY];

static void files_sync(void*unused);
static void files_set_collapsed(bool collapsed);
static uint64_t files_hash(uint64_t hash,const void*data,size_t length);
static uint64_t files_row_key(size_t index,void*opaque);

static uint64_t files_row_hash(size_t index,gui_file_manager_model*model){
	const gui_file_manager_entry*entry;
	uint64_t hash=UINT64_C(0xcbf29ce484222325);
	if(index>=model->count)return 0;
	entry=&model->entries[index];
	hash=files_hash(hash,files_main.manager?files_main.manager->current_path:"",\
		files_main.manager?strlen(files_main.manager->current_path):0);
	hash=files_hash(hash,&model->source_epoch,sizeof(model->source_epoch));
	hash=files_hash(hash,entry->name,strlen(entry->name));
	hash=files_hash(hash,&entry->inode,sizeof(entry->inode));
	hash=files_hash(hash,&entry->type,sizeof(entry->type));
	return hash?:1;
}

static bool files_recycler_holder(lv_obj_t*holder){
	return files_main.recycler&&files_main.row_list&&holder&&
		lv_obj_get_parent(holder)==files_main.row_list;
}

gui_file_manager*files_model(void){
	return files_main.manager;
}

file_manager_posix_context*files_posix_context(void){
	return &files_main.backend;
}

/*
 * Every change goes through the model and is drawn on the next timer pass:
 * most come from an event of an object the redraw may delete.
 */
static void files_schedule(void){
	if(files_main.sync_pending)return;
	files_main.sync_pending=true;
	lv_async_call(files_sync,NULL);
}

static void files_dispatch(gui_file_manager_action action,size_t index,gui_file_manager_selection_mode mode){
	gui_file_manager_event event={.action=action,.index=index,.selection_mode=mode};
	(void)gui_file_manager_dispatch(files_main.manager,&event);
	files_schedule();
}

static void files_action_clicked(lv_event_t*event){
	files_dispatch((gui_file_manager_action)(uintptr_t)lv_event_get_user_data(event),0,GUI_FILE_MANAGER_SELECT_REPLACE);
}

static void files_prompt_clicked(lv_event_t*event){
	(void)gui_file_manager_begin_prompt(
		files_main.manager,(gui_file_manager_prompt_action)(uintptr_t)lv_event_get_user_data(event)
	);
	files_schedule();
}

static void files_delete_clicked(lv_event_t*event){
	(void)event;
	(void)gui_file_manager_request_delete(files_main.manager);
	files_schedule();
}

static void files_open_clicked(lv_event_t*event){
	const gui_file_manager_model*model=&files_main.manager->model;
	(void)event;
	for(size_t index=0;index<model->count;index++)if(model->entries[index].selected){
		files_dispatch(GUI_FILE_MANAGER_ACTION_ACTIVATE,index,GUI_FILE_MANAGER_SELECT_REPLACE);
		return;
	}
}

static void files_open_with_clicked(lv_event_t*event){
	const gui_file_manager_model*model=&files_main.manager->model;
	char*path;
	(void)event;
	for(size_t index=0;index<model->count;index++)if(model->entries[index].selected){
		if(!(path=malloc(GUI_FILE_MANAGER_PATH_MAX)))return;
		if(gui_file_manager_path_join(files_main.manager->current_path,model->entries[index].name,
			path,GUI_FILE_MANAGER_PATH_MAX)==0)
			(void)file_manager_posix_launch_open(&files_main.backend,path,true);
		free(path);return;
	}
}

static void files_dismiss_error(lv_event_t*event){
	(void)event;
	gui_file_manager_clear_error(files_main.manager);
	files_schedule();
}

static void files_view_clicked(lv_event_t*event){
	(void)event;
	files_dispatch(
		files_main.manager->model.view_mode==GUI_FILE_MANAGER_VIEW_LIST?
			GUI_FILE_MANAGER_ACTION_GRID_VIEW:GUI_FILE_MANAGER_ACTION_LIST_VIEW,
		0,GUI_FILE_MANAGER_SELECT_REPLACE
	);
}

static void files_sort_clicked(lv_event_t*event){
	(void)file_manager_sort_activate(
		files_main.manager,(gui_file_manager_sort_field)(uintptr_t)lv_event_get_user_data(event)
	);
	files_schedule();
}

static void files_crumb_clicked(lv_event_t*event){
	size_t index=(size_t)(uintptr_t)lv_event_get_user_data(event);
	char label[GUI_FILE_MANAGER_NAME_MAX];
	char*target=malloc(GUI_FILE_MANAGER_PATH_MAX);
	if(!target)return;
	if(gui_file_manager_breadcrumb(
		files_main.manager->current_path,index,label,sizeof(label),target,GUI_FILE_MANAGER_PATH_MAX
	)==0)(void)gui_file_manager_open_directory(files_main.manager,target,true);
	free(target);
	files_schedule();
}

/*
 * A finger opens what it taps and long-presses to select; a mouse selects on
 * a click and opens on a double click, with Control and Shift to extend.
 */
static void files_row_clicked(lv_event_t*event){
	size_t index;
	uint64_t key;
	const gui_file_manager_model*model=&files_main.manager->model;
	lv_obj_t*holder=lv_event_get_current_target(event);
	uint64_t ticket=0;
	bool recycler_holder=files_recycler_holder(holder);
	if(aux_m3_recycler_item(holder,&index,&key,&ticket)<0){
		if(recycler_holder){
			files_main.press_holder=NULL;
			files_main.last_click_index=SIZE_MAX;
			return;
		}
		index=(size_t)(uintptr_t)lv_event_get_user_data(event);
		key=index<model->count?files_row_key(index,(void*)model):0;
	}
	if(index>=model->count||key==0)return;
	if(files_main.press_holder&&
		(files_main.press_holder!=holder||files_main.press_key!=key||
			files_main.press_ticket!=ticket||
		 (!files_main.press_ticket&&files_main.press_listing!=files_main.listing)||
		 (files_main.press_ticket&&
			!aux_m3_recycler_ticket_valid(holder,files_main.press_ticket)))){
		files_main.press_holder=NULL;
		files_main.last_click_index=SIZE_MAX;
		return;
	}
	files_main.press_holder=NULL;
	if(holder&&files_main.last_click_holder&&
		(files_main.last_click_holder!=holder||files_main.last_click_key!=key))
		files_main.last_click_index=SIZE_MAX;
	if(files_main.touch_input){
		if(model->selected_count)
			files_dispatch(GUI_FILE_MANAGER_ACTION_SELECT,index,GUI_FILE_MANAGER_SELECT_TOGGLE);
		else files_dispatch(GUI_FILE_MANAGER_ACTION_ACTIVATE,index,GUI_FILE_MANAGER_SELECT_REPLACE);
		return;
	}
	if(files_main.control||files_main.shift){
		files_dispatch(
			GUI_FILE_MANAGER_ACTION_SELECT,index,
			files_main.control?GUI_FILE_MANAGER_SELECT_TOGGLE:GUI_FILE_MANAGER_SELECT_RANGE
		);
		return;
	}
	if(files_main.last_click_index==index&&files_main.last_click_holder==holder&&
		files_main.last_click_key==key&&files_main.last_click_ticket==ticket&&
		files_main.last_click_listing==files_main.listing&&
		lv_tick_elaps(files_main.last_click_tick)<=FILE_MANAGER_DOUBLE_CLICK_MS){
		files_main.last_click_index=SIZE_MAX;
		files_main.last_click_holder=NULL;
		files_dispatch(GUI_FILE_MANAGER_ACTION_ACTIVATE,index,GUI_FILE_MANAGER_SELECT_REPLACE);
		return;
	}
	files_main.last_click_index=index;
	files_main.last_click_holder=holder;
	files_main.last_click_key=key;
	files_main.last_click_ticket=ticket;
	files_main.last_click_listing=files_main.listing;
	files_main.last_click_tick=lv_tick_get();
	files_dispatch(GUI_FILE_MANAGER_ACTION_SELECT,index,GUI_FILE_MANAGER_SELECT_REPLACE);
}

static void files_row_pressed(lv_event_t*event){
	size_t index;
	uint64_t key,ticket;
	const gui_file_manager_model*model=&files_main.manager->model;
	lv_obj_t*holder=lv_event_get_current_target(event);
	if(aux_m3_recycler_item(holder,&index,&key,&ticket)==0){
		files_main.press_holder=holder;
		files_main.press_key=key;
		files_main.press_ticket=ticket;
		files_main.press_listing=files_main.listing;
	}else{
		index=(size_t)(uintptr_t)lv_event_get_user_data(event);
		if(index<model->count){
			files_main.press_holder=holder;
			files_main.press_key=files_row_key(index,(void*)model);
			files_main.press_ticket=0;
			files_main.press_listing=files_main.listing;
		}else files_main.press_holder=NULL;
	}
}

static void files_row_long_pressed(lv_event_t*event){
	size_t index;
	uint64_t key;
	lv_obj_t*holder=lv_event_get_current_target(event);
	uint64_t ticket=0;
	if(aux_m3_recycler_item(holder,&index,&key,&ticket)<0){
		if(files_recycler_holder(holder)){files_main.press_holder=NULL;return;}
		index=(size_t)(uintptr_t)lv_event_get_user_data(event);
	}else if(files_main.press_holder&&
		(files_main.press_holder!=holder||files_main.press_key!=key||
		 files_main.press_ticket!=ticket||
		 (!files_main.press_ticket&&files_main.press_listing!=files_main.listing)||
		 (files_main.press_ticket&&
			!aux_m3_recycler_ticket_valid(holder,files_main.press_ticket)))){
		files_main.press_holder=NULL;
		files_main.last_click_index=SIZE_MAX;
		return;
	}
	files_main.press_holder=NULL;
	if(index>=files_main.manager->model.count)return;
	files_main.last_click_index=SIZE_MAX;
	files_main.last_click_holder=NULL;
	files_dispatch(GUI_FILE_MANAGER_ACTION_SELECT,index,GUI_FILE_MANAGER_SELECT_TOGGLE);
}

static const char*files_entry_icon(const gui_file_manager_entry*entry){
	return gui_file_manager_entry_icon(entry);
}

static uint64_t files_hash(uint64_t hash,const void*data,size_t length){
	const uint8_t*bytes=data;
	for(size_t index=0;index<length;index++)hash=(hash^bytes[index])*UINT64_C(0x100000001b3);
	return hash;
}

/* Changes when the rows themselves would, and not when only the selection does. */
static uint64_t files_listing_key(const gui_file_manager*manager){
	const gui_file_manager_model*model=&manager->model;
	uint64_t hash=UINT64_C(0xcbf29ce484222325);
	uint32_t view[4]={model->view_mode,model->sort_field,model->sort_direction,model->show_hidden};
	hash=files_hash(hash,manager->current_path,strlen(manager->current_path));
	hash=files_hash(hash,&model->source_epoch,sizeof(model->source_epoch));
	hash=files_hash(hash,view,sizeof(view));
	hash=files_hash(hash,&model->page_start,sizeof(model->page_start));
	hash=files_hash(hash,&model->count,sizeof(model->count));
	for(size_t index=0;index<model->count;index++){
		const gui_file_manager_entry*entry=&model->entries[index];
		hash=files_hash(hash,entry->name,strlen(entry->name));
		hash=files_hash(hash,&entry->type,sizeof(entry->type));
		hash=files_hash(hash,&entry->size,sizeof(entry->size));
		hash=files_hash(hash,&entry->modified,sizeof(entry->modified));
	}
	return hash;
}

static bool files_narrow(void){
	return lv_obj_get_width(files_main.screen)<aux_m3_dp(FILES_NARROW_DP);
}

static void files_watch_row(lv_obj_t*row,size_t index){
	lv_obj_add_event_cb(row,files_row_pressed,LV_EVENT_PRESSED,(void*)(uintptr_t)index);
	lv_obj_add_event_cb(row,files_row_clicked,LV_EVENT_SHORT_CLICKED,(void*)(uintptr_t)index);
	lv_obj_add_event_cb(row,files_row_long_pressed,LV_EVENT_LONG_PRESSED,(void*)(uintptr_t)index);
	/* The keyboard is the window's: arrows move the model's cursor, not LVGL focus. */
	lv_group_remove_obj(row);
}

static uint64_t files_row_key(size_t index,void*opaque){
	gui_file_manager_model*model=opaque;
	uint64_t hash=files_row_hash(index,model);
	if(!hash)return 0;
	for(size_t other=0;other<model->count;other++)if(other!=index&&
		files_row_hash(other,model)==hash)return 0;
	return hash?:1;
}

static int files_row_find(uint64_t key,size_t*index,void*opaque){
	gui_file_manager_model*model=opaque;
	size_t found=SIZE_MAX;
	for(size_t i=0;i<model->count;i++)if(files_row_key(i,opaque)==key){
		if(found!=SIZE_MAX)return -(errno=EEXIST);
		found=i;
	}
	if(found!=SIZE_MAX){if(index)*index=found;return 0;}
	return -(errno=ENOENT);
}

static lv_obj_t*files_row_create(lv_obj_t*parent,void*opaque){
	/* Keep the icon slot in the pooled subtree; bind replaces its glyph. */
	lv_obj_t*row=aux_m3_list_item(parent,LV_SYMBOL_FILE,"","");
	(void)opaque;
	if(row)files_watch_row(row,0);
	return row;
}

static int files_row_bind(
	lv_obj_t*row,size_t index,uint64_t key,uint64_t ticket,void*opaque
){
	gui_file_manager_model*model=opaque;
	const gui_file_manager_entry*entry;
	if(index>=model->count||files_row_key(index,opaque)!=key)return -(errno=EAGAIN);
	entry=&model->entries[index];
	if(gui_file_manager_entry_bind_row(row,entry,entry->selected)<0)return -1;
	(void)ticket;
	return 0;
}

static void files_row_unbind(
	lv_obj_t*row,size_t index,uint64_t key,uint64_t ticket,void*opaque
){
	(void)index,(void)key,(void)ticket,(void)opaque;
	/* Keep press/click provenance until the release event consumes it.  A
	 * rebind changes the ticket, so a late release fails closed. */
	if(row){
		aux_m3_list_item_set_headline(row,"");
		aux_m3_list_item_set_supporting(row,NULL);
		aux_m3_list_item_set_selected(row,false);
		(void)aux_lv_set_accessible_name(row,NULL);
	}
}

static void files_row_destroy(lv_obj_t*row,void*opaque){
	(void)row,(void)opaque;
}

static aux_m3_recycler_model files_recycler_model(void){
	gui_file_manager_model*model=&files_main.manager->model;
	return (aux_m3_recycler_model){
		.count=model->count,.epoch=model->source_epoch?:1,.revision=model->generation?:1,
		.min_height=aux_m3_dp(56),.estimate_height=aux_m3_dp(72),.max_height=aux_m3_dp(4096),
		.gap=0,.layout_revision=1,.key_at=files_row_key,.find=files_row_find,
		.create=files_row_create,.bind=files_row_bind,.unbind=files_row_unbind,
		.destroy=files_row_destroy,.opaque=model,
	};
}

static void files_draw_rows(void){
	files_main.press_holder=NULL;
	files_main.last_click_holder=NULL;
	files_main.last_click_index=SIZE_MAX;
	const gui_file_manager_model*model=&files_main.manager->model;
	const aux_m3_scheme*scheme=aux_m3_scheme_current();
	lv_obj_t*holder,*row,*icon;
	if(files_main.recycler){
		aux_m3_recycler_destroy(files_main.recycler);
		files_main.recycler=NULL;
	}
	lv_obj_clean(files_main.content);
	files_main.row_count=0;
	files_main.row_list=NULL;
	if(!model->count){
		lv_obj_t*empty=lv_obj_create(files_main.content);
		lv_obj_set_size(empty,LV_PCT(100),LV_PCT(100));
		lv_obj_set_flex_flow(empty,LV_FLEX_FLOW_COLUMN);
		lv_obj_set_flex_align(empty,LV_FLEX_ALIGN_CENTER,LV_FLEX_ALIGN_CENTER,LV_FLEX_ALIGN_CENTER);
		lv_obj_set_style_pad_row(empty,aux_m3_dp(8),0);
		lv_obj_remove_flag(empty,LV_OBJ_FLAG_SCROLLABLE);
		icon=lv_label_create(empty);
		lv_label_set_text(icon,LV_SYMBOL_DIRECTORY);
		lv_obj_set_style_text_font(icon,aux_lv_font_px(48),0);
		lv_obj_set_style_text_color(icon,scheme->outline,0);
		aux_m3_text_set_variant(aux_m3_text(empty,AUX_M3_TEXT_BODY,_("Directory contents")));
		return;
	}
	if(model->view_mode==GUI_FILE_MANAGER_VIEW_GRID){
		holder=lv_obj_create(files_main.content);
		lv_obj_set_size(holder,LV_PCT(100),LV_SIZE_CONTENT);
		lv_obj_set_flex_flow(holder,LV_FLEX_FLOW_ROW_WRAP);
		lv_obj_set_style_pad_gap(holder,aux_m3_dp(8),0);
		lv_obj_remove_flag(holder,LV_OBJ_FLAG_SCROLLABLE);
	}else if(model->count>8U){
		aux_m3_recycler_model recycler_model;
		holder=aux_m3_list(files_main.content);
		lv_obj_set_height(holder,LV_PCT(100));
		lv_obj_set_flex_grow(holder,1);
		lv_obj_update_layout(files_main.content);
		lv_obj_update_layout(holder);
		recycler_model=files_recycler_model();
		files_main.recycler=aux_m3_recycler_create(holder,&recycler_model);
		if(files_main.recycler){
			files_main.row_list=holder;
			files_main.row_count=model->count;
		}else{
			lv_obj_delete(holder);
			(void)gui_file_manager_set_error(
				files_main.manager,"show files",files_main.manager->current_path,ENOMEM
			);
		}
		return;
	}else holder=aux_m3_list(files_main.content);
	for(size_t index=0;index<model->count;index++){
		const gui_file_manager_entry*entry=&model->entries[index];
		if(model->view_mode==GUI_FILE_MANAGER_VIEW_GRID)row=aux_m3_tile(holder,files_entry_icon(entry),entry->name);
		else{
			row=aux_m3_list_item(holder,files_entry_icon(entry),entry->name,NULL);
			(void)gui_file_manager_entry_bind_row(row,entry,entry->selected);
		}
		if(entry->type==GUI_FILE_MANAGER_ENTRY_DIRECTORY)
			lv_obj_set_style_text_color(lv_obj_get_child(row,0),scheme->primary,0);
		files_watch_row(row,index);
		files_rows[index]=row;
	}
	files_main.row_count=model->count;
}

static void files_draw_crumbs(void){
	const char*path=files_main.manager->current_path;
	size_t count=gui_file_manager_breadcrumb_count(path),hidden=0;
	char label[GUI_FILE_MANAGER_NAME_MAX];
	char*target=malloc(GUI_FILE_MANAGER_PATH_MAX);
	lv_obj_t*ellipsis;
	lv_obj_clean(files_main.crumbs);
	if(!target)return;
	/* Stands for the leading folders when the path is wider than the window. */
	ellipsis=aux_m3_button(files_main.crumbs,AUX_M3_BUTTON_TEXT,NULL,"\xE2\x80\xA6");
	lv_obj_set_style_pad_hor(ellipsis,aux_m3_dp(8),0);
	lv_group_remove_obj(ellipsis);
	lv_obj_add_flag(ellipsis,LV_OBJ_FLAG_HIDDEN);
	for(size_t index=0;index<count;index++){
		lv_obj_t*button;
		if(gui_file_manager_breadcrumb(path,index,label,sizeof(label),target,GUI_FILE_MANAGER_PATH_MAX)<0)break;
		if(index){
			lv_obj_t*separator=aux_m3_text(files_main.crumbs,AUX_M3_TEXT_LABEL,LV_SYMBOL_RIGHT);
			aux_m3_text_set_variant(separator);
		}
		button=aux_m3_button(files_main.crumbs,AUX_M3_BUTTON_TEXT,NULL,label);
		lv_obj_set_style_pad_hor(button,aux_m3_dp(8),0);
		lv_group_remove_obj(button);
		if(index+1U==count){
			/* Where the window is: plain, not a link. */
			lv_obj_remove_flag(button,LV_OBJ_FLAG_CLICKABLE);
			lv_obj_set_style_text_color(button,aux_m3_scheme_current()->on_surface,0);
		}else lv_obj_add_event_cb(button,files_crumb_clicked,LV_EVENT_CLICKED,(void*)(uintptr_t)index);
	}
	free(target);
	lv_obj_update_layout(files_main.crumbs);
	/*
	 * Children: the ellipsis, then crumb 0, and a separator before each later
	 * crumb. Fold crumbs from the root until the rest fits, keeping the last
	 * and the separator before the first one shown.
	 */
	while(hidden+1U<count&&lv_obj_get_scroll_right(files_main.crumbs)>0){
		lv_obj_add_flag(lv_obj_get_child(files_main.crumbs,(int32_t)(1U+2U*hidden)),LV_OBJ_FLAG_HIDDEN);
		if(hidden)lv_obj_add_flag(lv_obj_get_child(files_main.crumbs,(int32_t)(2U*hidden)),LV_OBJ_FLAG_HIDDEN);
		hidden++;
		lv_obj_remove_flag(ellipsis,LV_OBJ_FLAG_HIDDEN);
		lv_obj_update_layout(files_main.crumbs);
	}
	if(hidden)lv_obj_add_event_cb(ellipsis,files_crumb_clicked,LV_EVENT_CLICKED,(void*)(uintptr_t)(hidden-1U));
	lv_obj_scroll_to_x(files_main.crumbs,LV_COORD_MAX,LV_ANIM_OFF);
}

static void files_draw_sorts(void){
	static const gui_file_manager_sort_field fields[]={
		GUI_FILE_MANAGER_SORT_NAME,GUI_FILE_MANAGER_SORT_SIZE,
		GUI_FILE_MANAGER_SORT_TYPE,GUI_FILE_MANAGER_SORT_MODIFIED,
	};
	static const char*const labels[]={N_("Name"),N_("Size"),N_("Type"),N_("Modified")};
	const gui_file_manager_model*model=&files_main.manager->model;
	lv_obj_clean(files_main.sorts);
	for(size_t index=0;index<sizeof(fields)/sizeof(fields[0]);index++){
		bool active=model->sort_field==fields[index];
		const char*arrow=model->sort_direction==GUI_FILE_MANAGER_SORT_ASCENDING?LV_SYMBOL_UP:LV_SYMBOL_DOWN;
		lv_obj_t*chip=aux_m3_chip(
			files_main.sorts,active?arrow:NULL,_(labels[index]),false
		);
		if(active)lv_obj_add_state(chip,LV_STATE_CHECKED);
		lv_group_remove_obj(chip);
		lv_obj_add_event_cb(chip,files_sort_clicked,LV_EVENT_CLICKED,(void*)(uintptr_t)fields[index]);
	}
}

static lv_obj_t*files_bar_button(
	const char*icon,const char*label,lv_event_cb_t callback,void*user,bool narrow
){
	lv_obj_t*button=aux_m3_button(
		files_main.bar,narrow?AUX_M3_BUTTON_ICON:AUX_M3_BUTTON_TEXT,icon,narrow?NULL:label
	);
	aux_m3_app_bar_remove_focus(button);
	lv_obj_add_event_cb(button,callback,LV_EVENT_CLICKED,user);
	return button;
}

/* The bottom bar: what is listed or chosen, the pages, and what can be done with the choice. */
static void files_draw_bar(void){
	const gui_file_manager_model*model=&files_main.manager->model;
	bool narrow=files_narrow();
	bool more=!model->source_done,earlier=model->page_start>0;
	char status[96];
	lv_obj_t*text,*button;
	lv_obj_clean(files_main.bar);
	if(earlier||more){
		button=files_bar_button(
			LV_SYMBOL_LEFT,NULL,files_action_clicked,
			(void*)(uintptr_t)GUI_FILE_MANAGER_ACTION_PREVIOUS_PAGE,true
		);
		if(!earlier)lv_obj_add_state(button,LV_STATE_DISABLED);
	}
	if(model->selected_count)
		snprintf(status,sizeof(status),"%zu %s",model->selected_count,_("selected"));
	else if(earlier||more)snprintf(
		status,sizeof(status),"%s %llu-%llu",_("items"),
		(unsigned long long)model->page_start+1U,(unsigned long long)(model->page_start+model->count)
	);
	else snprintf(status,sizeof(status),"%zu %s",model->count,_("items"));
	text=aux_m3_text(files_main.bar,AUX_M3_TEXT_BODY_SMALL,status);
	aux_m3_text_set_variant(text);
	if(earlier||more){
		button=files_bar_button(
			LV_SYMBOL_RIGHT,NULL,files_action_clicked,
			(void*)(uintptr_t)GUI_FILE_MANAGER_ACTION_NEXT_PAGE,true
		);
		if(!more)lv_obj_add_state(button,LV_STATE_DISABLED);
	}
	lv_obj_set_flex_grow(lv_obj_create(files_main.bar),1);
	if(!model->selected_count)return;
	if(model->selected_count==1U){
		(void)files_bar_button(LV_SYMBOL_RIGHT,_("Open"),files_open_clicked,NULL,narrow);
		(void)files_bar_button(LV_SYMBOL_LIST,_("Open with"),files_open_with_clicked,NULL,narrow);
		(void)files_bar_button(
			LV_SYMBOL_EDIT,_("Rename"),files_prompt_clicked,
			(void*)(uintptr_t)GUI_FILE_MANAGER_PROMPT_RENAME,narrow
		);
		for(size_t selected=0;selected<model->count;selected++){
			char*path;
			if(!model->entries[selected].selected)continue;
			path=malloc(GUI_FILE_MANAGER_PATH_MAX);
			if(path){
				if(gui_file_manager_path_join(
					files_main.manager->current_path,
					model->entries[selected].name,path,
					GUI_FILE_MANAGER_PATH_MAX
				)==0&&gui_file_manager_path_mountable(path))
					(void)files_bar_button(
						LV_SYMBOL_DRIVE,_("Mount"),files_action_clicked,
						(void*)(uintptr_t)GUI_FILE_MANAGER_ACTION_MOUNT_SELECTED,
						narrow
					);
				free(path);
			}
		}
	}
	(void)files_bar_button(
		LV_SYMBOL_COPY,_("Copy"),files_prompt_clicked,
		(void*)(uintptr_t)GUI_FILE_MANAGER_PROMPT_COPY,narrow
	);
	(void)files_bar_button(
		LV_SYMBOL_CUT,_("Move"),files_prompt_clicked,
		(void*)(uintptr_t)GUI_FILE_MANAGER_PROMPT_MOVE,narrow
	);
	button=files_bar_button(LV_SYMBOL_TRASH,_("Delete"),files_delete_clicked,NULL,narrow);
	lv_obj_set_style_text_color(button,aux_m3_scheme_current()->error,0);
}

static void files_draw_snackbar(void){
	const gui_file_manager_error*error=&files_main.manager->error;
	const aux_m3_scheme*scheme=aux_m3_scheme_current();
	size_t length=GUI_FILE_MANAGER_PATH_MAX+96U;
	lv_obj_t*text,*button;
	char*line;
	if(files_main.snackbar){
		lv_obj_delete(files_main.snackbar);
		files_main.snackbar=NULL;
	}
	/* The message holds a whole path, too long for the stack. */
	if(!error->visible||!(line=malloc(length)))return;
	snprintf(line,length,"%s %s: %s",error->operation,error->path,strerror(error->code));
	files_main.snackbar=lv_obj_create(files_main.screen);
	lv_obj_add_flag(files_main.snackbar,LV_OBJ_FLAG_FLOATING);
	lv_obj_set_size(files_main.snackbar,LV_PCT(90),LV_SIZE_CONTENT);
	lv_obj_set_style_max_width(files_main.snackbar,aux_m3_dp(560),0);
	lv_obj_align(files_main.snackbar,LV_ALIGN_BOTTOM_MID,0,-aux_m3_dp(72));
	lv_obj_set_style_bg_color(files_main.snackbar,scheme->inverse_surface,0);
	lv_obj_set_style_bg_opa(files_main.snackbar,LV_OPA_COVER,0);
	lv_obj_set_style_radius(files_main.snackbar,aux_m3_dp(4),0);
	lv_obj_set_style_pad_hor(files_main.snackbar,aux_m3_dp(16),0);
	lv_obj_set_style_pad_ver(files_main.snackbar,aux_m3_dp(6),0);
	lv_obj_set_flex_flow(files_main.snackbar,LV_FLEX_FLOW_ROW);
	lv_obj_set_flex_align(files_main.snackbar,LV_FLEX_ALIGN_START,LV_FLEX_ALIGN_CENTER,LV_FLEX_ALIGN_CENTER);
	lv_obj_remove_flag(files_main.snackbar,LV_OBJ_FLAG_SCROLLABLE);
	text=aux_m3_text(files_main.snackbar,AUX_M3_TEXT_BODY_SMALL,line);
	free(line);
	lv_obj_set_style_text_color(text,scheme->inverse_on_surface,0);
	lv_obj_set_flex_grow(text,1);
	button=aux_m3_button(files_main.snackbar,AUX_M3_BUTTON_ICON,LV_SYMBOL_CLOSE,NULL);
	lv_obj_set_style_text_color(button,scheme->inverse_on_surface,0);
	lv_group_remove_obj(button);
	lv_obj_add_event_cb(button,files_dismiss_error,LV_EVENT_CLICKED,NULL);
}

static void files_dialog_cancel(lv_event_t*event){
	(void)event;
	if(files_main.dialog_kind==FILES_DIALOG_PROMPT)gui_file_manager_cancel_prompt(files_main.manager);
	else if(files_main.dialog_kind==FILES_DIALOG_CHOOSER)
		gui_file_manager_chooser_cancel(files_main.manager);
	else gui_file_manager_cancel_confirmation(files_main.manager);
	files_schedule();
}

static void files_prompt_browse(lv_event_t*event){
	gui_file_manager*manager=files_main.manager;
	bool move;
	(void)event;
	move=manager->prompt.action==GUI_FILE_MANAGER_PROMPT_MOVE;
	files_dispatch(GUI_FILE_MANAGER_ACTION_CHOOSER_OPEN,move?1:0,
		GUI_FILE_MANAGER_SELECT_REPLACE);
}

static void files_chooser_back(lv_event_t*event){
	(void)event;
	files_dispatch(GUI_FILE_MANAGER_ACTION_CHOOSER_BACK,0,
		GUI_FILE_MANAGER_SELECT_REPLACE);
}

static void files_chooser_accept(lv_event_t*event){
	(void)event;
	files_dispatch(GUI_FILE_MANAGER_ACTION_CHOOSER_CONFIRM,0,
		GUI_FILE_MANAGER_SELECT_REPLACE);
}

static void files_dialog_accept(lv_event_t*event){
	gui_file_manager*manager=files_main.manager;
	(void)event;
	if(files_main.dialog_kind==FILES_DIALOG_PROMPT&&manager->prompt.visible){
		const char*text=lv_textarea_get_text(files_main.dialog_input);
		if(gui_text_edit_set_text(&manager->prompt.edit,text,strlen(text))==0)
			(void)gui_file_manager_submit_prompt(manager);
		else gui_file_manager_cancel_prompt(manager);
	}else if(files_main.dialog_kind==FILES_DIALOG_DELETE&&manager->confirmation.visible)
		(void)gui_file_manager_confirm_delete(manager,manager->confirmation.token);
	files_schedule();
}

static void files_chooser_row_clicked(lv_event_t*event){
	size_t index=(size_t)(uintptr_t)lv_event_get_user_data(event);
	const gui_file_manager_chooser*chooser=&files_main.manager->chooser;
	if(index<chooser->model.count)
		files_dispatch(GUI_FILE_MANAGER_ACTION_CHOOSER_ACTIVATE,index,
			GUI_FILE_MANAGER_SELECT_REPLACE);
}

/* Folders make copy and move destinations; the list follows the chooser model. */
static void files_draw_chooser_rows(lv_obj_t*content){
	const gui_file_manager_chooser*chooser=&files_main.manager->chooser;
	lv_obj_t*path,*list,*row;
	lv_obj_clean(content);
	path=aux_m3_text(content,AUX_M3_TEXT_LABEL,chooser->path);
	lv_obj_set_width(path,LV_PCT(100));
	list=aux_m3_list(content);
	lv_obj_set_flex_grow(list,1);
	lv_obj_set_width(list,LV_PCT(100));
	for(size_t index=0;index<chooser->model.count;index++){
		const gui_file_manager_entry*entry=&chooser->model.entries[index];
		if(entry->type!=GUI_FILE_MANAGER_ENTRY_DIRECTORY)continue;
		row=aux_m3_list_item(list,LV_SYMBOL_DIRECTORY,entry->name,NULL);
		lv_obj_add_flag(row,LV_OBJ_FLAG_CLICKABLE);
		lv_group_remove_obj(row);
		lv_obj_add_event_cb(row,files_chooser_row_clicked,LV_EVENT_SHORT_CLICKED,
			(void*)(uintptr_t)index);
		(void)aux_lv_set_accessible_name(row,entry->name);
	}
}

static const char*files_prompt_title(gui_file_manager_prompt_action action){
	switch(action){
	case GUI_FILE_MANAGER_PROMPT_CREATE_DIRECTORY:return _("New folder");
	case GUI_FILE_MANAGER_PROMPT_RENAME:return _("Rename");
	case GUI_FILE_MANAGER_PROMPT_COPY:return _("Copy");
	case GUI_FILE_MANAGER_PROMPT_MOVE:return _("Move");
	default:return _("Open location");
	}
}

static void files_dialog_close(void){
	if(!files_main.dialog)return;
	aux_m3_dialog_close(files_main.dialog);
	files_main.dialog=NULL;
	files_main.dialog_input=NULL;
	files_main.dialog_kind=FILES_DIALOG_NONE;
}

/* The prompt and the delete question are the model's state; the dialog follows it. */
static void files_draw_dialog(void){
	gui_file_manager*manager=files_main.manager;
	files_dialog_kind wanted=manager->chooser.visible?FILES_DIALOG_CHOOSER:
		manager->prompt.visible?FILES_DIALOG_PROMPT:
		manager->confirmation.visible?FILES_DIALOG_DELETE:FILES_DIALOG_NONE;
	lv_obj_t*button;
	char text[64];
	if(wanted==files_main.dialog_kind)return;
	files_dialog_close();
	if(wanted==FILES_DIALOG_NONE)return;
	if(wanted==FILES_DIALOG_PROMPT){
		files_main.dialog=aux_m3_dialog(NULL,files_prompt_title(manager->prompt.action),NULL);
		files_main.dialog_input=lv_textarea_create(lv_msgbox_get_content(files_main.dialog));
		lv_textarea_set_one_line(files_main.dialog_input,true);
		lv_obj_set_width(files_main.dialog_input,LV_PCT(100));
		lv_textarea_set_text(files_main.dialog_input,manager->prompt.edit.text);
		lv_obj_add_event_cb(files_main.dialog_input,files_dialog_accept,LV_EVENT_READY,NULL);
		lv_group_focus_obj(files_main.dialog_input);
		if(manager->prompt.action==GUI_FILE_MANAGER_PROMPT_COPY||
		   manager->prompt.action==GUI_FILE_MANAGER_PROMPT_MOVE){
			button=aux_m3_dialog_action(files_main.dialog,_("Browse"));
			lv_obj_add_event_cb(button,files_prompt_browse,LV_EVENT_CLICKED,NULL);
		}
	}else if(wanted==FILES_DIALOG_CHOOSER){
		files_main.dialog=aux_m3_dialog(NULL,_("Choose folder"),NULL);
		files_draw_chooser_rows(lv_msgbox_get_content(files_main.dialog));
	}else{
		/* Name the one entry going away; for several, say how many. */
		const char*name=NULL;
		for(size_t index=0;index<manager->model.count&&manager->confirmation.count==1U;index++)
			if(gui_file_manager_confirmation_contains(&manager->confirmation,index))
				name=manager->model.entries[index].name;
		if(!name)snprintf(text,sizeof(text),"%zu %s",manager->confirmation.count,_("items"));
		files_main.dialog=aux_m3_dialog(NULL,_("Delete"),name?name:text);
	}
	files_main.dialog_kind=wanted;
	if(wanted==FILES_DIALOG_CHOOSER){
		button=aux_m3_dialog_action(files_main.dialog,_("Back"));
		lv_obj_add_event_cb(button,files_chooser_back,LV_EVENT_CLICKED,NULL);
	}
	button=aux_m3_dialog_action(files_main.dialog,_("Cancel"));
	lv_obj_add_event_cb(button,files_dialog_cancel,LV_EVENT_CLICKED,NULL);
	if(wanted==FILES_DIALOG_CHOOSER){
		button=aux_m3_dialog_action(files_main.dialog,_("Choose"));
		lv_obj_add_event_cb(button,files_chooser_accept,LV_EVENT_CLICKED,NULL);
		return;
	}
	button=aux_m3_dialog_action(
		files_main.dialog,wanted==FILES_DIALOG_DELETE?_("Delete"):_("Confirm")
	);
	if(wanted==FILES_DIALOG_DELETE)lv_obj_set_style_text_color(button,aux_m3_scheme_current()->error,0);
	lv_obj_add_event_cb(button,files_dialog_accept,LV_EVENT_CLICKED,NULL);
}

static void files_sync_ime(void)
{
	if (files_main.screen)
		(void)aux_lv_sync_ime(files_main.screen,
				      files_main.dialog_kind == FILES_DIALOG_PROMPT);
}

static void files_set_enabled(lv_obj_t*button,bool enabled){
	if(enabled)lv_obj_remove_state(button,LV_STATE_DISABLED);
	else lv_obj_add_state(button,LV_STATE_DISABLED);
}

static void files_sync(void*unused){
	gui_file_manager*manager=files_main.manager;
	const gui_file_manager_model*model=&manager->model;
	uint64_t listing;
	const char*name;
	(void)unused;
	files_main.sync_pending=false;
	if(!files_main.screen)return;
	name = strrchr(manager->current_path, '/');
	lv_label_set_text(files_main.title, name && name[1] ? name + 1 : _("Files"));
	files_set_enabled(files_main.back,manager->history.current>0);
	files_set_enabled(files_main.forward,manager->history.current+1U<manager->history.count);
	files_set_enabled(files_main.up,strcmp(manager->current_path,"/")!=0);
	lv_label_set_text(aux_m3_button_label(files_main.hidden),model->show_hidden?LV_SYMBOL_EYE_OPEN:LV_SYMBOL_EYE_CLOSE);
	lv_label_set_text(
		aux_m3_button_label(files_main.view),
		model->view_mode==GUI_FILE_MANAGER_VIEW_LIST?FILES_ICON_GRID:LV_SYMBOL_LIST
	);
	listing=files_listing_key(manager);
	if(listing!=files_main.listing){
		files_main.listing=listing;
		files_draw_crumbs();
		files_draw_sorts();
		files_draw_rows();
		lv_obj_scroll_to_y(files_main.content,0,LV_ANIM_OFF);
		files_set_collapsed(false);
	}
	if(files_main.recycler&&listing==files_main.listing){
		/* Selection changes do not change row identity.  Rebinding here would
		 * retire the click ticket between the two halves of a double click. */
		for(int32_t child=0;child<lv_obj_get_child_count(files_main.row_list);child++){
			lv_obj_t*row=lv_obj_get_child(files_main.row_list,child);
			size_t index;
			if(aux_m3_recycler_item(row,&index,NULL,NULL)==0&&index<model->count)
				aux_m3_list_item_set_selected(row,model->entries[index].selected);
		}
	}
	else for(size_t index=0;index<files_main.row_count&&index<model->count;index++)
		aux_m3_list_item_set_selected(files_rows[index],model->entries[index].selected);
	if(files_main.follow_cursor&&model->selection_cursor<model->count){
		lv_obj_update_layout(files_main.screen);
		if(files_main.recycler)(void)aux_m3_recycler_ensure_key_visible(
			files_main.recycler,files_row_key(model->selection_cursor,(void*)model)
		);
		else if(model->selection_cursor<files_main.row_count)
			lv_obj_scroll_to_view_recursive(files_rows[model->selection_cursor],LV_ANIM_OFF);
	}
	files_main.follow_cursor=false;
	files_draw_bar();
	files_draw_snackbar();
	files_draw_dialog();
	if(manager->chooser.visible&&files_main.dialog_kind==FILES_DIALOG_CHOOSER){
		uint64_t key=manager->chooser.model.generation*
			GUI_FILE_MANAGER_PAGE_CAPACITY+manager->chooser.model.count;
		if(key!=files_main.chooser_listing){
			files_main.chooser_listing=key;
			files_draw_chooser_rows(lv_msgbox_get_content(files_main.dialog));
		}
	}
	files_sync_ime();
}

/* Children the file manager opens are fire and forget: their exit reaps them. */
static void files_reap(int signal_number){
	int saved=errno;
	(void)signal_number;
	while(waitpid(-1,NULL,WNOHANG)>0);
	errno=saved;
}

static lv_obj_t*files_strip(lv_obj_t*parent){
	lv_obj_t*strip=lv_obj_create(parent);
	lv_obj_set_size(strip,LV_PCT(100),LV_SIZE_CONTENT);
	lv_obj_set_flex_flow(strip,LV_FLEX_FLOW_ROW);
	lv_obj_set_flex_align(strip,LV_FLEX_ALIGN_START,LV_FLEX_ALIGN_CENTER,LV_FLEX_ALIGN_CENTER);
	lv_obj_set_style_pad_hor(strip,aux_m3_dp(16),0);
	lv_obj_set_style_pad_column(strip,aux_m3_dp(4),0);
	lv_obj_set_scroll_dir(strip,LV_DIR_HOR);
	lv_obj_set_scrollbar_mode(strip,LV_SCROLLBAR_MODE_OFF);
	lv_obj_remove_flag(strip,LV_OBJ_FLAG_CLICKABLE);
	return strip;
}

static void files_set_collapsed(bool collapsed){
	if(collapsed==files_main.strips_collapsed)return;
	files_main.strips_collapsed=collapsed;
	if(collapsed){
		lv_obj_add_flag(files_main.crumbs,LV_OBJ_FLAG_HIDDEN);
		lv_obj_add_flag(files_main.sorts,LV_OBJ_FLAG_HIDDEN);
	}else{
		lv_obj_remove_flag(files_main.crumbs,LV_OBJ_FLAG_HIDDEN);
		lv_obj_remove_flag(files_main.sorts,LV_OBJ_FLAG_HIDDEN);
	}
}

/*
 * Scrolling the list folds the path and sort strips away, leaving the app bar
 * and the list; back at the top they return. A list that would fit once they
 * fold is left alone, or the fold itself would scroll it back to the top and
 * bring them back again.
 */
static void files_content_scrolled(lv_event_t*event){
	lv_obj_t*content=lv_event_get_target(event);
	int32_t top=lv_obj_get_scroll_y(content);
	int32_t range=top+lv_obj_get_scroll_bottom(content);
	int32_t freed;
	if(!files_main.strips_collapsed&&top>aux_m3_dp(FILES_COLLAPSE_SCROLL)){
		freed=lv_obj_get_height(files_main.crumbs)+lv_obj_get_height(files_main.sorts);
		if(range>freed+aux_m3_dp(FILES_COLLAPSE_SCROLL))files_set_collapsed(true);
	}else if(files_main.strips_collapsed&&top<=0)files_set_collapsed(false);
}

/* The icons say nothing to a screen reader: each button is named for what it does. */
static lv_obj_t*files_bar_action(lv_obj_t*bar,const char*icon,lv_event_cb_t callback,void*user,const char*name){
	lv_obj_t*button=aux_m3_app_bar_action(bar,icon,NULL);
	aux_m3_app_bar_remove_focus(button);
	lv_obj_add_event_cb(button,callback,LV_EVENT_CLICKED,user);
	(void)aux_lv_set_accessible_name(button,_(name));
	return button;
}

void files_build(lv_obj_t*screen,void*opaque){
	const aux_m3_scheme*scheme=aux_m3_scheme_current();
	lv_obj_t*bar;
	(void)opaque;
	files_main.screen=screen;
	files_main.listing=0;
	/* A rebuild cleans the screen, but a dialog lives on the top layer. */
	files_main.snackbar=NULL;
	files_dialog_close();
	{
		struct sigaction reap={.sa_handler=files_reap,.sa_flags=SA_RESTART|SA_NOCLDSTOP};
		(void)sigaction(SIGCHLD,&reap,NULL);
	}
	lv_obj_remove_flag(screen,LV_OBJ_FLAG_SCROLLABLE);
	lv_obj_set_flex_flow(screen,LV_FLEX_FLOW_COLUMN);

	bar=aux_m3_app_bar(screen,LV_SYMBOL_LEFT,"");
	files_main.title=aux_m3_app_bar_title(bar);
	files_main.back=aux_m3_app_bar_navigation(bar);
	aux_m3_app_bar_remove_focus(files_main.back);
	(void)aux_lv_set_accessible_name(files_main.back, _("Back"));
	lv_obj_add_event_cb(files_main.back,files_action_clicked,LV_EVENT_CLICKED,(void*)(uintptr_t)GUI_FILE_MANAGER_ACTION_BACK);
	files_main.forward=aux_m3_button(bar,AUX_M3_BUTTON_ICON,LV_SYMBOL_RIGHT,NULL);
	lv_obj_move_to_index(files_main.forward,1);
	aux_m3_app_bar_remove_focus(files_main.forward);
	(void)aux_lv_set_accessible_name(files_main.forward, _("Forward"));
	lv_obj_add_event_cb(files_main.forward,files_action_clicked,LV_EVENT_CLICKED,(void*)(uintptr_t)GUI_FILE_MANAGER_ACTION_FORWARD);
	files_main.up=aux_m3_button(bar,AUX_M3_BUTTON_ICON,LV_SYMBOL_UP,NULL);
	lv_obj_move_to_index(files_main.up,2);
	aux_m3_app_bar_remove_focus(files_main.up);
	(void)aux_lv_set_accessible_name(files_main.up, _("Up"));
	lv_obj_add_event_cb(files_main.up,files_action_clicked,LV_EVENT_CLICKED,(void*)(uintptr_t)GUI_FILE_MANAGER_ACTION_UP);
	(void)files_bar_action(
		bar,LV_SYMBOL_PLUS,files_prompt_clicked,(void*)(uintptr_t)GUI_FILE_MANAGER_PROMPT_CREATE_DIRECTORY,N_("New folder")
	);
	(void)files_bar_action(
		bar,LV_SYMBOL_EDIT,files_prompt_clicked,(void*)(uintptr_t)GUI_FILE_MANAGER_PROMPT_OPEN_LOCATION,N_("Open location")
	);
	files_main.hidden=files_bar_action(
		bar,LV_SYMBOL_EYE_CLOSE,files_action_clicked,(void*)(uintptr_t)GUI_FILE_MANAGER_ACTION_TOGGLE_HIDDEN,N_("Hidden files")
	);
	files_main.view=files_bar_action(bar,FILES_ICON_GRID,files_view_clicked,NULL,N_("Grid or list"));
	(void)files_bar_action(
		bar,LV_SYMBOL_REFRESH,files_action_clicked,(void*)(uintptr_t)GUI_FILE_MANAGER_ACTION_REFRESH,N_("Refresh")
	);
	(void)files_bar_action(
		bar,FILES_ICON_RAMDISK,files_action_clicked,(void*)(uintptr_t)GUI_FILE_MANAGER_ACTION_RAMDISK,N_("RAM disk")
	);

	files_main.crumbs=files_strip(screen);
	lv_obj_set_style_pad_hor(files_main.crumbs,aux_m3_dp(8),0);
	files_main.sorts=files_strip(screen);
	lv_obj_set_style_pad_column(files_main.sorts,aux_m3_dp(8),0);
	lv_obj_set_style_pad_ver(files_main.sorts,aux_m3_dp(8),0);

	files_main.strips_collapsed=false;

	files_main.content = aux_m3_page(screen);
	lv_obj_set_style_pad_top(files_main.content, aux_m3_dp(4), 0);
	lv_obj_set_style_pad_bottom(files_main.content, aux_m3_dp(16), 0);
	lv_obj_add_event_cb(files_main.content, files_content_scrolled, LV_EVENT_SCROLL, NULL);

	files_main.bar = lv_obj_create(screen);
	lv_obj_set_size(files_main.bar, LV_PCT(100), aux_m3_dp(56));
	lv_obj_set_style_bg_color(files_main.bar, scheme->surface_container, 0);
	lv_obj_set_style_bg_opa(files_main.bar, LV_OPA_COVER, 0);
	lv_obj_set_style_border_color(files_main.bar, scheme->outline_variant, 0);
	lv_obj_set_style_border_width(files_main.bar, aux_m3_dp(1), 0);
	lv_obj_set_style_border_side(files_main.bar, LV_BORDER_SIDE_TOP, 0);
	lv_obj_set_style_pad_hor(files_main.bar,aux_m3_dp(8),0);
	lv_obj_set_style_pad_column(files_main.bar,aux_m3_dp(4),0);
	lv_obj_set_flex_flow(files_main.bar,LV_FLEX_FLOW_ROW);
	lv_obj_set_flex_align(files_main.bar,LV_FLEX_ALIGN_START,LV_FLEX_ALIGN_CENTER,LV_FLEX_ALIGN_CENTER);
	lv_obj_remove_flag(files_main.bar,LV_OBJ_FLAG_SCROLLABLE);
	lv_obj_remove_flag(files_main.bar,LV_OBJ_FLAG_CLICKABLE);
	lv_obj_update_layout(screen);
	files_sync(NULL);
	/* The first build happens before flex layout; size the viewport before
	 * asking the recycler for its initial visible holders. */
	lv_obj_update_layout(screen);
	if(files_main.recycler)(void)aux_m3_recycler_refresh(files_main.recycler);
}

static void files_track_modifier(uint16_t code,bool down){
	switch(code){
	case KEY_LEFTSHIFT:case KEY_RIGHTSHIFT:files_main.shift=down;break;
	case KEY_LEFTCTRL:case KEY_RIGHTCTRL:files_main.control=down;break;
	case KEY_LEFTALT:case KEY_RIGHTALT:files_main.alt=down;break;
	default:break;
	}
}

static void files_key_select(gui_file_manager_action action){
	files_main.follow_cursor=true;
	files_dispatch(
		action,0,files_main.shift?GUI_FILE_MANAGER_SELECT_RANGE:GUI_FILE_MANAGER_SELECT_REPLACE
	);
}

static void files_prompt(gui_file_manager_prompt_action action){
	(void)gui_file_manager_begin_prompt(files_main.manager,action);
	files_schedule();
}

/* Window keys: the dialog's field types for itself, the rest drive the model. */
static void files_key(uint16_t code){
	gui_file_manager_model*model=&files_main.manager->model;
	if(files_main.dialog_kind!=FILES_DIALOG_NONE){
		if(code==KEY_ESC)files_dialog_cancel(NULL);
		return;
	}
	if(files_main.alt){
		if(code==KEY_LEFT)files_dispatch(GUI_FILE_MANAGER_ACTION_BACK,0,GUI_FILE_MANAGER_SELECT_REPLACE);
		else if(code==KEY_RIGHT)files_dispatch(GUI_FILE_MANAGER_ACTION_FORWARD,0,GUI_FILE_MANAGER_SELECT_REPLACE);
		else if(code==KEY_UP)files_dispatch(GUI_FILE_MANAGER_ACTION_UP,0,GUI_FILE_MANAGER_SELECT_REPLACE);
		return;
	}
	if(files_main.control){
		if(code==KEY_A)files_dispatch(GUI_FILE_MANAGER_ACTION_SELECT_ALL,0,GUI_FILE_MANAGER_SELECT_REPLACE);
		else if(code==KEY_H)files_dispatch(GUI_FILE_MANAGER_ACTION_TOGGLE_HIDDEN,0,GUI_FILE_MANAGER_SELECT_REPLACE);
		else if(code==KEY_L)files_prompt(GUI_FILE_MANAGER_PROMPT_OPEN_LOCATION);
		else if(code==KEY_N&&files_main.shift)files_prompt(GUI_FILE_MANAGER_PROMPT_CREATE_DIRECTORY);
		return;
	}
	switch(code){
	case KEY_UP:files_key_select(GUI_FILE_MANAGER_ACTION_SELECT_PREVIOUS);break;
	case KEY_DOWN:files_key_select(GUI_FILE_MANAGER_ACTION_SELECT_NEXT);break;
	case KEY_HOME:files_key_select(GUI_FILE_MANAGER_ACTION_SELECT_FIRST);break;
	case KEY_END:files_key_select(GUI_FILE_MANAGER_ACTION_SELECT_LAST);break;
	case KEY_PAGEUP:files_key_select(GUI_FILE_MANAGER_ACTION_SELECT_PAGE_UP);break;
	case KEY_PAGEDOWN:files_key_select(GUI_FILE_MANAGER_ACTION_SELECT_PAGE_DOWN);break;
	case KEY_ENTER:case KEY_KPENTER:
		if(model->selection_cursor<model->count)
			files_dispatch(GUI_FILE_MANAGER_ACTION_ACTIVATE,model->selection_cursor,GUI_FILE_MANAGER_SELECT_REPLACE);
		break;
	case KEY_BACKSPACE:files_dispatch(GUI_FILE_MANAGER_ACTION_BACK,0,GUI_FILE_MANAGER_SELECT_REPLACE);break;
	case KEY_DELETE:files_delete_clicked(NULL);break;
	case KEY_F2:files_prompt(GUI_FILE_MANAGER_PROMPT_RENAME);break;
	case KEY_F5:files_dispatch(GUI_FILE_MANAGER_ACTION_REFRESH,0,GUI_FILE_MANAGER_SELECT_REPLACE);break;
	case KEY_ESC:
		gui_file_manager_model_clear_selection(model);
		files_schedule();
		break;
	default:break;
	}
}

enum aux_lv_app_back_result files_back_step(void*opaque){
	(void)opaque;
	if(files_main.dialog){
		files_dialog_cancel(NULL);
		return AUX_LV_APP_BACK_HANDLED;
	}
	if(!files_main.manager||!files_main.manager->history.current)return AUX_LV_APP_BACK_UNHANDLED;
	files_dispatch(GUI_FILE_MANAGER_ACTION_BACK,0,GUI_FILE_MANAGER_SELECT_REPLACE);
	return AUX_LV_APP_BACK_HANDLED;
}

int files_event(const struct window_event*event,void*opaque){
	(void)opaque;
	if(!event||event->version!=WINDOW_ABI_VERSION){errno=EPROTO;return -1;}
	switch(event->type){
	case WINDOW_EVENT_TOUCH_DOWN:files_main.touch_input=true;break;
	case WINDOW_EVENT_POINTER_BUTTON:files_main.touch_input=false;break;
	case WINDOW_EVENT_KEYBOARD_FOCUS_IN:
		files_main.focused=true;
		files_sync_ime();
		break;
	case WINDOW_EVENT_KEYBOARD_FOCUS_OUT:
	case WINDOW_EVENT_KEYBOARD_RESET:
		files_main.focused=false;
		files_main.shift=files_main.control=files_main.alt=false;
		files_sync_ime();
		break;
	case WINDOW_EVENT_DESTROYED:return AUX_LV_APP_EVENT_QUIT;
	case WINDOW_EVENT_KEYBOARD_KEY:
		if(event->input.input_type!=EV_KEY)break;
		files_track_modifier(event->input.input_code,event->input.input_value!=0);
		if(event->input.input_value&&files_main.focused)files_key(event->input.input_code);
		break;
	default:break;
	}
	return AUX_LV_APP_EVENT_NONE;
}

int files_ui_init(
	const gui_file_manager_backend_ops*backend,void*opaque,unsigned output,const char*path
){
	memset(&files_main,0,sizeof(files_main));
	files_main.output=output;
	files_main.last_click_index=SIZE_MAX;
	file_manager_posix_context_init(&files_main.backend,output);
	if(!(files_main.manager=calloc(1,sizeof(*files_main.manager))))return -1;
	if(gui_file_manager_init(files_main.manager,backend,opaque?:&files_main.backend)<0){
		free(files_main.manager);
		files_main.manager=NULL;
		return -1;
	}
	return gui_file_manager_open_directory(files_main.manager,path,true);
}

void files_ui_destroy(void){
	if(files_main.sync_pending)(void)lv_async_call_cancel(files_sync,NULL);
	files_main.sync_pending=false;
	aux_m3_recycler_destroy(files_main.recycler);
	files_main.recycler=NULL;
	files_main.screen=files_main.dialog=files_main.dialog_input=files_main.snackbar=NULL;
	if(files_main.manager){
		(void)gui_file_manager_destroy(files_main.manager);
		free(files_main.manager);
		files_main.manager=NULL;
	}
}

void files_sync_now(void){
	if(files_main.sync_pending)(void)lv_async_call_cancel(files_sync,NULL);
	files_sync(NULL);
}
