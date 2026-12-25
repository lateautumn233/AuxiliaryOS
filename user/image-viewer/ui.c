/* SPDX-License-Identifier: LGPL-3.0-or-later */

#include"image-viewer-private.h"
#include<gui/lvgl-app-host.h>
#include<gui/lvgl-fonts.h>
#include<gui/lvgl-material.h>
#include<gui/i18n.h>
#include<gui/lvgl-window.h>
#include<errno.h>
#include<linux/input-event-codes.h>
#include<lvgl.h>
#include<stdio.h>
#include<stdlib.h>
#include<string.h>

/* FontAwesome glyphs the LVGL symbol set has no name for. */
#define VIEWER_ICON_ROTATE "\xEF\x80\x9E"
#define VIEWER_ICON_ZOOM_IN "\xEF\x80\x8E"
#define VIEWER_ICON_ZOOM_OUT "\xEF\x80\x90"
#define VIEWER_ICON_FIT "\xEF\x81\xA5"
#define VIEWER_ICON_ACTUAL "\xEF\x81\xA6"
/* How far an arrow key pans, at SHELL_PREFS_DPI_DEFAULT. */
#define VIEWER_PAN_STEP 48

typedef struct viewer_ctx{
	gui_image_viewer viewer;
	lv_obj_t*screen;
	lv_obj_t*title;
	lv_obj_t*fit;
	image_viewer_canvas canvas;
	lv_obj_t*empty;
	lv_obj_t*info;
	lv_obj_t*zoom;
	lv_obj_t*previous;
	lv_obj_t *zoom_out;
	lv_obj_t *zoom_in;
	lv_obj_t*next;
	lv_obj_t*dialog;
	lv_obj_t*dialog_input;
	bool sync_pending;
}viewer_ctx;

static viewer_ctx viewer_main;

static void viewer_sync(void*unused);

gui_image_viewer*viewer_model(void){
	return &viewer_main.viewer;
}

static void viewer_schedule(void){
	if(viewer_main.sync_pending)return;
	viewer_main.sync_pending=true;
	lv_async_call(viewer_sync,NULL);
}

static void viewer_dispatch(gui_image_viewer_action action){
	uint32_t width,height;
	image_viewer_canvas_size(&viewer_main.canvas,&width,&height);
	(void)gui_image_viewer_dispatch(&viewer_main.viewer,action,width,height);
	viewer_schedule();
}

static void viewer_action_clicked(lv_event_t*event){
	viewer_dispatch((gui_image_viewer_action)(uintptr_t)lv_event_get_user_data(event));
}

static void viewer_fit_clicked(lv_event_t*event){
	(void)event;
	viewer_dispatch(
		viewer_main.viewer.zoom_mode==GUI_IMAGE_VIEWER_ZOOM_FIT?
			GUI_IMAGE_VIEWER_ACTION_ACTUAL:GUI_IMAGE_VIEWER_ACTION_FIT
	);
}

static void viewer_canvas_changed(void*opaque){
	(void)opaque;
	viewer_schedule();
}

static void viewer_canvas_action(gui_image_viewer_action action,void*opaque){
	(void)opaque;
	viewer_dispatch(action);
}

static void viewer_dialog_open(lv_event_t*event){
	gui_image_viewer*viewer=&viewer_main.viewer;
	const char*text=viewer_main.dialog_input?lv_textarea_get_text(viewer_main.dialog_input):"";
	(void)event;
	if(gui_text_edit_set_text(&viewer->prompt,text,strlen(text))==0)(void)image_viewer_submit_open(viewer);
	viewer_schedule();
}

static void viewer_dialog_cancel(lv_event_t*event){
	(void)event;
	viewer_dispatch(GUI_IMAGE_VIEWER_ACTION_CANCEL);
}

/* The open prompt is the model's state; the dialog follows it. */
static void viewer_draw_dialog(void){
	gui_image_viewer*viewer=&viewer_main.viewer;
	lv_obj_t*button;
	if(viewer->open_dialog==(viewer_main.dialog!=NULL))return;
	if(viewer_main.dialog){
		aux_m3_dialog_close(viewer_main.dialog);
		viewer_main.dialog=NULL;
		viewer_main.dialog_input=NULL;
		return;
	}
	viewer_main.dialog=aux_m3_dialog(NULL,_("Open"),NULL);
	viewer_main.dialog_input=lv_textarea_create(lv_msgbox_get_content(viewer_main.dialog));
	lv_textarea_set_one_line(viewer_main.dialog_input,true);
	lv_obj_set_width(viewer_main.dialog_input,LV_PCT(100));
	if(viewer->prompt.text)lv_textarea_set_text(viewer_main.dialog_input,viewer->prompt.text);
	lv_obj_add_event_cb(viewer_main.dialog_input,viewer_dialog_open,LV_EVENT_READY,NULL);
	lv_group_focus_obj(viewer_main.dialog_input);
	button=aux_m3_dialog_action(viewer_main.dialog,_("Cancel"));
	lv_obj_add_event_cb(button,viewer_dialog_cancel,LV_EVENT_CLICKED,NULL);
	button=aux_m3_dialog_action(viewer_main.dialog,_("Open"));
	lv_obj_add_event_cb(button,viewer_dialog_open,LV_EVENT_CLICKED,NULL);
}

static void viewer_sync_ime(void){
	gui_image_viewer*viewer=&viewer_main.viewer;
	if(viewer_main.screen)(void)aux_lv_sync_ime(
		viewer_main.screen,viewer->focused&&viewer->open_dialog&&!viewer->quit_requested
	);
}

static void viewer_set_enabled(lv_obj_t*button,bool enabled){
	if(enabled)lv_obj_remove_state(button,LV_STATE_DISABLED);
	else lv_obj_add_state(button,LV_STATE_DISABLED);
}

static void viewer_sync(void*unused){
	gui_image_viewer*viewer=&viewer_main.viewer;
	const aux_m3_scheme*scheme=aux_m3_scheme_current();
	bool loaded=viewer->image.pixels!=NULL;
	char text[96];
	(void)unused;
	viewer_main.sync_pending=false;
	if(!viewer_main.screen)return;
	image_viewer_canvas_refresh(&viewer_main.canvas);
	lv_label_set_text(viewer_main.title,image_viewer_title(viewer));
	if(loaded)lv_obj_add_flag(viewer_main.empty,LV_OBJ_FLAG_HIDDEN);
	else lv_obj_remove_flag(viewer_main.empty,LV_OBJ_FLAG_HIDDEN);
	lv_label_set_text(
		aux_m3_button_label(viewer_main.fit),
		viewer->zoom_mode==GUI_IMAGE_VIEWER_ZOOM_FIT?VIEWER_ICON_ACTUAL:VIEWER_ICON_FIT
	);
	viewer_set_enabled(viewer_main.previous, viewer->path_count > 1U);
	viewer_set_enabled(viewer_main.next, viewer->path_count > 1U);
	viewer_set_enabled(viewer_main.zoom_out, loaded);
	viewer_set_enabled(viewer_main.zoom_in, loaded);
	if(viewer->status[0]&&viewer->status_code){
		lv_label_set_text(viewer_main.info,viewer->status);
		lv_obj_set_style_text_color(viewer_main.info,scheme->error,0);
	}else{
		image_viewer_info(viewer,text,sizeof(text));
		lv_label_set_text(viewer_main.info,text);
		lv_obj_set_style_text_color(viewer_main.info,scheme->on_surface_variant,0);
	}
	if(loaded){
		lv_area_t area;
		lv_obj_get_coords(viewer_main.canvas.obj,&area);
		snprintf(text,sizeof(text),"%u%%",(image_viewer_effective_zoom(
			viewer,(uint32_t)lv_area_get_width(&area),(uint32_t)lv_area_get_height(&area)
		)+5U)/10U);
	}else snprintf(text,sizeof(text),"%s","\xE2\x80\x93");
	lv_label_set_text(viewer_main.zoom,text);
	lv_obj_invalidate(viewer_main.canvas.obj);
	viewer_draw_dialog();
	viewer_sync_ime();
}

/* The icons say nothing to a screen reader: each button is named for what it does. */
static lv_obj_t*viewer_button(lv_obj_t*parent,const char*icon,lv_event_cb_t callback,void*user,const char*name){
	lv_obj_t*button=aux_m3_button(parent,AUX_M3_BUTTON_ICON,icon,NULL);
	lv_group_remove_obj(button);
	lv_obj_add_event_cb(button,callback,LV_EVENT_CLICKED,user);
	(void)aux_lv_set_accessible_name(button,_(name));
	return button;
}

static lv_obj_t*viewer_bar_action(lv_obj_t*bar,const char*icon,lv_event_cb_t callback,void*user,const char*name){
	lv_obj_t*button=aux_m3_app_bar_action(bar,icon,NULL);
	aux_m3_app_bar_remove_focus(button);
	lv_obj_add_event_cb(button,callback,LV_EVENT_CLICKED,user);
	(void)aux_lv_set_accessible_name(button,_(name));
	return button;
}

static void viewer_build_empty(void){
	const aux_m3_scheme*scheme=aux_m3_scheme_current();
	lv_obj_t*icon,*text,*button;
	viewer_main.empty=lv_obj_create(viewer_main.canvas.obj);
	lv_obj_set_size(viewer_main.empty,LV_PCT(100),LV_PCT(100));
	lv_obj_set_flex_flow(viewer_main.empty,LV_FLEX_FLOW_COLUMN);
	lv_obj_set_flex_align(viewer_main.empty,LV_FLEX_ALIGN_CENTER,LV_FLEX_ALIGN_CENTER,LV_FLEX_ALIGN_CENTER);
	lv_obj_set_style_pad_row(viewer_main.empty,aux_m3_dp(12),0);
	lv_obj_remove_flag(viewer_main.empty,LV_OBJ_FLAG_SCROLLABLE);
	lv_obj_remove_flag(viewer_main.empty,LV_OBJ_FLAG_CLICKABLE);
	icon=lv_label_create(viewer_main.empty);
	lv_label_set_text(icon,LV_SYMBOL_IMAGE);
	lv_obj_set_style_text_font(icon,aux_lv_font_px(56),0);
	lv_obj_set_style_text_color(icon,scheme->outline,0);
	(void)aux_m3_text(viewer_main.empty,AUX_M3_TEXT_TITLE,_("No image"));
	text=aux_m3_text(viewer_main.empty,AUX_M3_TEXT_BODY_SMALL,_("Open an image from the file manager."));
	aux_m3_text_set_variant(text);
	button=aux_m3_button(viewer_main.empty,AUX_M3_BUTTON_TONAL,LV_SYMBOL_DIRECTORY,_("Open"));
	lv_group_remove_obj(button);
	lv_obj_add_event_cb(button,viewer_action_clicked,LV_EVENT_CLICKED,(void*)(uintptr_t)GUI_IMAGE_VIEWER_ACTION_OPEN);
}

void viewer_build(lv_obj_t*screen,void*opaque){
	const aux_m3_scheme*scheme=aux_m3_scheme_current();
	lv_obj_t*bar,*bottom,*spacer;
	(void)opaque;
	viewer_main.screen=screen;
	/* A rebuild cleans the screen, but a dialog lives on the top layer. */
	if(viewer_main.dialog)aux_m3_dialog_close(viewer_main.dialog);
	viewer_main.dialog=NULL;
	viewer_main.dialog_input=NULL;
	lv_obj_remove_flag(screen,LV_OBJ_FLAG_SCROLLABLE);
	lv_obj_set_flex_flow(screen,LV_FLEX_FLOW_COLUMN);

	bar=aux_m3_app_bar(screen,NULL,"");
	viewer_main.title=aux_m3_app_bar_title(bar);
	(void)viewer_bar_action(bar,LV_SYMBOL_DIRECTORY,viewer_action_clicked,(void*)(uintptr_t)GUI_IMAGE_VIEWER_ACTION_OPEN,N_("Open"));
	(void)viewer_bar_action(
		bar,VIEWER_ICON_ROTATE,viewer_action_clicked,(void*)(uintptr_t)GUI_IMAGE_VIEWER_ACTION_ROTATE_CLOCKWISE,N_("Rotate")
	);
	viewer_main.fit=viewer_bar_action(bar,VIEWER_ICON_ACTUAL,viewer_fit_clicked,NULL,N_("Fit or actual size"));

	(void)image_viewer_canvas_create(&viewer_main.canvas,screen);
	lv_obj_set_width(viewer_main.canvas.obj,LV_PCT(100));
	lv_obj_set_flex_grow(viewer_main.canvas.obj,1);
	lv_obj_set_style_bg_color(viewer_main.canvas.obj,scheme->surface_container_lowest,0);
	lv_obj_set_style_bg_opa(viewer_main.canvas.obj,LV_OPA_COVER,0);
	viewer_build_empty();

	bottom = lv_obj_create(screen);
	lv_obj_set_size(bottom, LV_PCT(100), aux_m3_dp(56));
	lv_obj_set_style_bg_color(bottom, scheme->surface_container, 0);
	lv_obj_set_style_bg_opa(bottom, LV_OPA_COVER, 0);
	lv_obj_set_style_border_color(bottom, scheme->outline_variant, 0);
	lv_obj_set_style_border_width(bottom, aux_m3_dp(1), 0);
	lv_obj_set_style_border_side(bottom, LV_BORDER_SIDE_TOP, 0);
	lv_obj_set_style_pad_hor(bottom, aux_m3_dp(12), 0);
	lv_obj_set_style_pad_column(bottom, aux_m3_dp(4), 0);
	lv_obj_set_flex_flow(bottom, LV_FLEX_FLOW_ROW);
	lv_obj_set_flex_align(bottom, LV_FLEX_ALIGN_START,
			      LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
	lv_obj_remove_flag(bottom, LV_OBJ_FLAG_SCROLLABLE);
	lv_obj_remove_flag(bottom, LV_OBJ_FLAG_CLICKABLE);
	viewer_main.info = aux_m3_text(bottom, AUX_M3_TEXT_BODY_SMALL, "");
	lv_label_set_long_mode(viewer_main.info, LV_LABEL_LONG_DOT);
	lv_obj_set_flex_grow(viewer_main.info, 1);
	viewer_main.previous = viewer_button(
		bottom, LV_SYMBOL_LEFT, viewer_action_clicked,
		(void *)(uintptr_t)GUI_IMAGE_VIEWER_ACTION_PREVIOUS,
		N_("Previous image")
	);
	viewer_main.zoom_out = viewer_button(
		bottom, VIEWER_ICON_ZOOM_OUT, viewer_action_clicked,
		(void *)(uintptr_t)GUI_IMAGE_VIEWER_ACTION_ZOOM_OUT,
		N_("Zoom out")
	);
	viewer_main.zoom = aux_m3_text(bottom, AUX_M3_TEXT_LABEL, "");
	lv_obj_set_style_min_width(viewer_main.zoom, aux_m3_dp(44), 0);
	lv_obj_set_style_text_align(viewer_main.zoom, LV_TEXT_ALIGN_CENTER, 0);
	viewer_main.zoom_in = viewer_button(
		bottom, VIEWER_ICON_ZOOM_IN, viewer_action_clicked,
		(void *)(uintptr_t)GUI_IMAGE_VIEWER_ACTION_ZOOM_IN,
		N_("Zoom in")
	);
	viewer_main.next = viewer_button(
		bottom, LV_SYMBOL_RIGHT, viewer_action_clicked,
		(void *)(uintptr_t)GUI_IMAGE_VIEWER_ACTION_NEXT,
		N_("Next image")
	);
	/* Centre controls on wide displays; let metadata use left width on narrow screens. */
	spacer = lv_obj_create(bottom);
	lv_obj_set_flex_grow(spacer, 1);
	lv_obj_remove_flag(spacer, LV_OBJ_FLAG_CLICKABLE);
	if (lv_display_get_horizontal_resolution(lv_obj_get_display(screen)) < aux_m3_dp(520))
		lv_obj_add_flag(spacer, LV_OBJ_FLAG_HIDDEN);
	lv_obj_update_layout(screen);
	viewer_sync(NULL);
}

int viewer_event(const struct window_event*event,void*opaque){
	gui_image_viewer*viewer=&viewer_main.viewer;
	uint32_t width,height;
	struct window_event pen;
	(void)opaque;
	if(!event||event->version!=WINDOW_ABI_VERSION){errno=EPROTO;return -1;}
	/* A pen pans the picture as a finger does. */
	if(gui_window_event_stylus_input(
		event,WINDOW_EVENT_TOUCH_DOWN,WINDOW_EVENT_TOUCH_MOTION,
		WINDOW_EVENT_TOUCH_UP,WINDOW_EVENT_TOUCH_CANCEL,&pen
	))event=&pen;
	switch(event->type){
	case WINDOW_EVENT_KEYBOARD_FOCUS_IN:
		viewer->focused=true;
		viewer_sync_ime();
		break;
	case WINDOW_EVENT_KEYBOARD_FOCUS_OUT:
	case WINDOW_EVENT_KEYBOARD_RESET:
		viewer->focused=false;
		viewer->control_pressed=viewer->shift_pressed=viewer->alt_pressed=false;
		viewer_sync_ime();
		break;
	case WINDOW_EVENT_DESTROYED:return AUX_LV_APP_EVENT_QUIT;
	case WINDOW_EVENT_TOUCH_DOWN:
	case WINDOW_EVENT_TOUCH_MOTION:
	case WINDOW_EVENT_TOUCH_UP:
	case WINDOW_EVENT_TOUCH_CANCEL:
		image_viewer_canvas_touch(&viewer_main.canvas,event);
		break;
	case WINDOW_EVENT_POINTER_AXIS:
		/* The wheel zooms; the picture does not scroll. */
		if(viewer->open_dialog||(event->input.input_code!=REL_WHEEL&&event->input.input_code!=REL_WHEEL_HI_RES))break;
		if(event->input.input_value)viewer_dispatch(
			event->input.input_value>0?GUI_IMAGE_VIEWER_ACTION_ZOOM_IN:GUI_IMAGE_VIEWER_ACTION_ZOOM_OUT
		);
		break;
	case WINDOW_EVENT_KEYBOARD_KEY:
		if(event->input.input_type!=EV_KEY||!viewer->focused)break;
		/* The open field types for itself; the window only takes Escape from it. */
		if(viewer->open_dialog){
			if(event->input.input_code==KEY_ESC&&event->input.input_value==1)viewer_dialog_cancel(NULL);
			break;
		}
		image_viewer_canvas_size(&viewer_main.canvas,&width,&height);
		(void)image_viewer_handle_key(viewer,&event->input,width,height,aux_m3_dp(VIEWER_PAN_STEP));
		viewer_schedule();
		break;
	default:break;
	}
	return viewer->quit_requested?AUX_LV_APP_EVENT_QUIT:AUX_LV_APP_EVENT_NONE;
}

int viewer_ui_init(const gui_image_viewer_backend_ops*backend,void*opaque){
	memset(&viewer_main,0,sizeof(viewer_main));
	viewer_main.canvas.viewer=&viewer_main.viewer;
	viewer_main.canvas.changed=viewer_canvas_changed;
	viewer_main.canvas.action=viewer_canvas_action;
	return gui_image_viewer_init(&viewer_main.viewer,backend,opaque);
}

void viewer_ui_destroy(void){
	if(viewer_main.sync_pending)(void)lv_async_call_cancel(viewer_sync,NULL);
	viewer_main.sync_pending=false;
	viewer_main.screen=viewer_main.dialog=viewer_main.dialog_input=NULL;
	image_viewer_canvas_release(&viewer_main.canvas);
	(void)gui_image_viewer_destroy(&viewer_main.viewer);
}

void viewer_sync_now(void){
	if(viewer_main.sync_pending)(void)lv_async_call_cancel(viewer_sync,NULL);
	viewer_sync(NULL);
}
