/* SPDX-License-Identifier: LGPL-3.0-or-later */

#include"pointer-test-private.h"
#include<gui/i18n.h>
#include<gui/lvgl-app-host.h>
#include<linux/input-event-codes.h>
#include<stdio.h>
#include<stdlib.h>
#include<string.h>

#define POINTER_TEST_STROKE_DP 3

static void pointer_test_status_update(pointer_test_ui *ui)
{
	char text[POINTER_TEST_TEXT_MAX];

	if (!ui->status)
		return;
	if (!ui->model.known) {
		snprintf(text, sizeof(text), "%s",
			 _("Touch or move pointer anywhere to draw trails"));
	} else if (ui->model.source_known) {
		snprintf(text, sizeof(text),
			 _("%s  |  X: %d  Y: %d  |  %u/%04x:%04x:%04x"),
			 ui->model.down ? _("Pressed") : _("Released"),
			 (int)ui->model.x, (int)ui->model.y,
			 (unsigned int)ui->model.source_kind,
			 (unsigned int)ui->model.source_bus,
			 (unsigned int)ui->model.source_vendor,
			 (unsigned int)ui->model.source_product);
	} else {
		snprintf(text, sizeof(text), _("%s  |  X: %d  Y: %d"),
			 ui->model.down ? _("Pressed") : _("Released"),
			 (int)ui->model.x, (int)ui->model.y);
	}
	lv_label_set_text(ui->status, text);
}

static void pointer_test_draw_grid(lv_event_t *event)
{
	lv_obj_t *obj = lv_event_get_target(event);
	lv_layer_t *layer = lv_event_get_layer(event);
	const aux_m3_scheme *scheme = aux_m3_scheme_current();
	lv_area_t coords;
	lv_draw_line_dsc_t line;
	int32_t step = aux_m3_dp(48);
	int32_t cx, cy;

	if (!obj || !layer || step < 8)
		return;
	lv_obj_get_coords(obj, &coords);
	cx = (coords.x1 + coords.x2) / 2;
	cy = (coords.y1 + coords.y2) / 2;

	lv_draw_line_dsc_init(&line);
	line.color = scheme->outline_variant;
	line.opa = LV_OPA_40;
	line.width = 1;
	for (int32_t x = coords.x1 + step; x < coords.x2; x += step) {
		line.p1 = (lv_point_precise_t){ x, coords.y1 };
		line.p2 = (lv_point_precise_t){ x, coords.y2 };
		lv_draw_line(layer, &line);
	}
	for (int32_t y = coords.y1 + step; y < coords.y2; y += step) {
		line.p1 = (lv_point_precise_t){ coords.x1, y };
		line.p2 = (lv_point_precise_t){ coords.x2, y };
		lv_draw_line(layer, &line);
	}
	line.color = scheme->primary;
	line.opa = LV_OPA_50;
	line.width = aux_m3_dp(1) ?: 1;
	line.p1 = (lv_point_precise_t){ cx, coords.y1 };
	line.p2 = (lv_point_precise_t){ cx, coords.y2 };
	lv_draw_line(layer, &line);
	line.p1 = (lv_point_precise_t){ coords.x1, cy };
	line.p2 = (lv_point_precise_t){ coords.x2, cy };
	lv_draw_line(layer, &line);
}

static void pointer_test_dirty(
	pointer_test_ui*ui,int32_t x1,int32_t y1,int32_t x2,int32_t y2,int32_t margin
){
	lv_area_t bounds,area;
	int64_t left=(int64_t)LV_MIN(x1,x2)-margin,top=(int64_t)LV_MIN(y1,y2)-margin;
	int64_t right=(int64_t)LV_MAX(x1,x2)+margin,bottom=(int64_t)LV_MAX(y1,y2)+margin;
	if(!ui->area)return;
	left=LV_MAX(left,0),top=LV_MAX(top,0);
	right=LV_MIN(right,lv_obj_get_width(ui->area)-1);
	bottom=LV_MIN(bottom,lv_obj_get_height(ui->area)-1);
	if(left>right||top>bottom)return;
	lv_obj_get_coords(ui->area,&bounds);
	area=(lv_area_t){bounds.x1+(int32_t)left,bounds.y1+(int32_t)top,
		bounds.x1+(int32_t)right,bounds.y1+(int32_t)bottom};
	lv_obj_invalidate_area(ui->area,&area);
}

static void pointer_test_canvas_ensure(pointer_test_ui*ui){
	lv_draw_buf_t*buffer,*old=ui->trail;
	int32_t width,height;
	if(!ui->area)return;
	width=lv_obj_get_width(ui->area),height=lv_obj_get_height(ui->area);
	if(width<1||height<1||(old&&old->header.w==(uint32_t)width&&
		old->header.h==(uint32_t)height))return;
	if((uint64_t)width*height>UINT32_MAX/4U||
		!(buffer=lv_draw_buf_create((uint32_t)width,(uint32_t)height,
			LV_COLOR_FORMAT_ARGB8888,LV_STRIDE_AUTO))){
		fputs("pointer-test: trail buffer allocation failed\n",stderr);
		return;
	}
	lv_draw_buf_clear(buffer,NULL);
	if(old){
		lv_area_t common={0,0,(int32_t)LV_MIN(old->header.w,(uint32_t)width)-1,
			(int32_t)LV_MIN(old->header.h,(uint32_t)height)-1};
		lv_draw_buf_copy(buffer,&common,old,&common);
	}
	ui->trail=buffer;
	lv_canvas_set_draw_buf(ui->area,buffer);
	if(old)lv_draw_buf_destroy(old);
}

static void pointer_test_canvas_size(lv_event_t*event){
	pointer_test_ui*ui=lv_event_get_user_data(event);
	if(lv_event_get_code(event)==LV_EVENT_DELETE){ui->area=NULL;return;}
	pointer_test_canvas_ensure(ui);
}

static void pointer_test_segment(
	pointer_test_ui*ui,int32_t x1,int32_t y1,int32_t x2,int32_t y2,bool down
){
	lv_draw_line_dsc_t line;
	lv_layer_t layer;
	lv_display_t*display;
	bool invalidation;
	if(!ui->trail||!ui->area)return;
	lv_canvas_init_layer(ui->area,&layer);
	lv_draw_line_dsc_init(&line);
	line.width=aux_m3_dp(POINTER_TEST_STROKE_DP)?:1;
	line.round_start=line.round_end=1;
	line.color=lv_palette_main(down?LV_PALETTE_RED:LV_PALETTE_BLUE);
	line.p1=(lv_point_precise_t){x1,y1};
	line.p2=(lv_point_precise_t){x2,y2};
	lv_draw_line(&layer,&line);
	display=lv_obj_get_display(ui->area);
	invalidation=lv_display_is_invalidation_enabled(display);
	lv_display_enable_invalidation(display,false);
	lv_canvas_finish_layer(ui->area,&layer);
	lv_display_enable_invalidation(display,invalidation);
	pointer_test_dirty(ui,x1,y1,x2,y2,line.width/2+2);
}

static void pointer_test_add(
	pointer_test_ui*ui,int32_t x,int32_t y,bool down,bool start
){
	const pointer_test_point*previous;
	if(!start&&ui->model.count&&
	   (previous=pointer_test_trail_at(&ui->model,ui->model.count-1U)))
		pointer_test_segment(ui,previous->x,previous->y,x,y,down);
	pointer_test_trail_add(&ui->model,x,y,down);
	pointer_test_status_update(ui);
}

void pointer_test_ui_clear(pointer_test_ui*ui){
	if(!ui)return;
	pointer_test_trail_reset(&ui->model);
	if(ui->trail)lv_draw_buf_clear(ui->trail,NULL);
	if(ui->area)lv_obj_invalidate(ui->area);
	pointer_test_status_update(ui);
}

static void pointer_test_clear_clicked(lv_event_t*event){
	pointer_test_ui_clear(lv_event_get_user_data(event));
}

static void pointer_test_close_clicked(lv_event_t*event){
	(void)event;
	aux_lv_app_request_quit();
}

void pointer_test_ui_init(pointer_test_ui*ui){
	memset(ui,0,sizeof(*ui));
	pointer_test_trail_init(&ui->model);
}

void pointer_test_ui_destroy(pointer_test_ui*ui){
	if(!ui)return;
	if(ui->trail)lv_draw_buf_destroy(ui->trail);
	ui->trail=NULL;
}

void pointer_test_ui_build(lv_obj_t *screen, void *opaque)
{
	pointer_test_ui *ui = opaque;
	const aux_m3_scheme *scheme = aux_m3_scheme_current();
	lv_obj_t *hud, *title, *footer, *button, *note, *overlay;

	ui->screen = screen;
	lv_obj_remove_flag(screen, LV_OBJ_FLAG_SCROLLABLE);
	lv_obj_set_style_bg_color(screen, scheme->surface_container_lowest, 0);
	lv_obj_set_style_bg_opa(screen, LV_OPA_COVER, 0);
	lv_obj_add_event_cb(screen, pointer_test_draw_grid, LV_EVENT_DRAW_MAIN_END, ui);

	ui->area = lv_canvas_create(screen);
	lv_obj_set_pos(ui->area, 0, 0);
	lv_obj_set_size(ui->area, LV_PCT(100), LV_PCT(100));
	lv_obj_add_event_cb(ui->area, pointer_test_canvas_size,
			    LV_EVENT_SIZE_CHANGED, ui);
	lv_obj_add_event_cb(ui->area, pointer_test_canvas_size, LV_EVENT_DELETE, ui);

	/*
	 * The canvas fills the panel; the controls over it sit in a layer that
	 * keeps clear of the panel's cutouts and corners and lets taps through.
	 */
	overlay = lv_obj_create(screen);
	lv_obj_remove_style_all(overlay);
	lv_obj_set_pos(overlay, 0, 0);
	lv_obj_set_size(overlay, LV_PCT(100), LV_PCT(100));
	lv_obj_remove_flag(overlay, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);
	aux_m3_safe_area_pad(overlay);

	hud = lv_obj_create(overlay);
	lv_obj_remove_style_all(hud);
	lv_obj_set_width(hud, LV_PCT(92));
	lv_obj_set_height(hud, LV_SIZE_CONTENT);
	lv_obj_align(hud, LV_ALIGN_TOP_MID, 0, aux_m3_dp(16));
	lv_obj_set_flex_flow(hud, LV_FLEX_FLOW_COLUMN);
	lv_obj_set_style_pad_hor(hud, aux_m3_dp(16), 0);
	lv_obj_set_style_pad_ver(hud, aux_m3_dp(12), 0);
	lv_obj_set_style_pad_row(hud, aux_m3_dp(4), 0);
	lv_obj_set_style_bg_color(hud, scheme->surface_container, 0);
	lv_obj_set_style_bg_opa(hud, LV_OPA_90, 0);
	lv_obj_set_style_border_color(hud, scheme->outline_variant, 0);
	lv_obj_set_style_border_width(hud, aux_m3_dp(1), 0);
	lv_obj_set_style_radius(hud, aux_m3_dp(14), 0);
	lv_obj_remove_flag(hud, LV_OBJ_FLAG_SCROLLABLE);
	lv_obj_remove_flag(hud, LV_OBJ_FLAG_CLICKABLE);

	title = aux_m3_text(hud, AUX_M3_TEXT_TITLE, _("Pointer Test"));
	lv_obj_set_width(title, LV_PCT(100));
	ui->status = aux_m3_text(hud, AUX_M3_TEXT_BODY, "");
	lv_obj_set_width(ui->status, LV_PCT(100));
	lv_obj_set_style_text_color(ui->status, scheme->primary, 0);
	note = aux_m3_text(hud, AUX_M3_TEXT_BODY_SMALL, _(pointer_test_identity_note()));
	aux_m3_text_set_variant(note);
	lv_obj_set_width(note, LV_PCT(100));

	footer = lv_obj_create(overlay);
	lv_obj_remove_style_all(footer);
	lv_obj_set_size(footer, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
	lv_obj_set_style_bg_color(footer, scheme->surface_container, 0);
	lv_obj_set_style_bg_opa(footer, LV_OPA_90, 0);
	lv_obj_set_style_border_color(footer, scheme->outline_variant, 0);
	lv_obj_set_style_border_width(footer, aux_m3_dp(1), 0);
	lv_obj_set_style_radius(footer, LV_RADIUS_CIRCLE, 0);
	lv_obj_set_style_pad_hor(footer, aux_m3_dp(8), 0);
	lv_obj_set_style_pad_ver(footer, aux_m3_dp(6), 0);
	lv_obj_set_style_pad_column(footer, aux_m3_dp(6), 0);
	lv_obj_set_flex_flow(footer, LV_FLEX_FLOW_ROW);
	lv_obj_align(footer, LV_ALIGN_BOTTOM_RIGHT, -aux_m3_dp(16), -aux_m3_dp(16));
	button = aux_m3_button(footer, AUX_M3_BUTTON_TEXT, _("Clear"), NULL);
	lv_obj_add_event_cb(button, pointer_test_clear_clicked, LV_EVENT_CLICKED, ui);
	button = aux_m3_button(footer, AUX_M3_BUTTON_FILLED, _("Close"), NULL);
	lv_obj_add_event_cb(button, pointer_test_close_clicked, LV_EVENT_CLICKED, ui);
	lv_obj_update_layout(screen);
	pointer_test_canvas_ensure(ui);
	pointer_test_status_update(ui);
}

int pointer_test_ui_event(const struct window_event*event,void*opaque){
	pointer_test_ui*ui=opaque;
	const struct window_event_input*input;
	bool changed;
	if(!event||!ui)return AUX_LV_APP_EVENT_NONE;
	input=&event->input;
	if(event->flags&WINDOW_EVENT_OVERFLOW){
		if(ui->model.down)pointer_test_trail_add(
			&ui->model,ui->model.x,ui->model.y,false
		);
		pointer_test_status_update(ui);
		return AUX_LV_APP_EVENT_NONE;
	}
	changed=false;
	if(event->type>=WINDOW_EVENT_POINTER_ENTER&&
	   event->type<=WINDOW_EVENT_TOUCH_CANCEL){
		changed=pointer_test_trail_source(&ui->model,
			(event->flags&WINDOW_EVENT_HAS_SOURCE)!=0,input->source_kind,
			input->source_bustype,input->source_vendor,input->source_product,
			input->source_version);
		if(changed)ui->model.down=false;
	}
	switch(event->type){
	case WINDOW_EVENT_KEYBOARD_KEY:
		if(input->input_type!=EV_KEY||input->input_value!=1)
			return AUX_LV_APP_EVENT_NONE;
		if(input->input_code==KEY_ESC)return AUX_LV_APP_EVENT_QUIT;
		if(input->input_code==KEY_C||input->input_code==KEY_DELETE)
			pointer_test_ui_clear(ui);
		return AUX_LV_APP_EVENT_NONE;
	case WINDOW_EVENT_POINTER_BUTTON:
		pointer_test_add(ui,(int32_t)input->local_x,(int32_t)input->local_y,
			input->input_value!=0,changed);
		break;
	case WINDOW_EVENT_POINTER_MOTION:
		pointer_test_add(ui,(int32_t)input->local_x,(int32_t)input->local_y,
			ui->model.down,changed);
		break;
	case WINDOW_EVENT_POINTER_CANCEL:
		pointer_test_add(ui,(int32_t)input->local_x,(int32_t)input->local_y,
			false,changed);
		break;
	case WINDOW_EVENT_TOUCH_DOWN:
		if(input->slot)return AUX_LV_APP_EVENT_NONE;
		pointer_test_add(ui,(int32_t)input->local_x,(int32_t)input->local_y,
			true,changed);
		break;
	case WINDOW_EVENT_TOUCH_MOTION:
		if(input->slot||!ui->model.down)return AUX_LV_APP_EVENT_NONE;
		pointer_test_add(ui,(int32_t)input->local_x,(int32_t)input->local_y,
			true,false);
		break;
	case WINDOW_EVENT_TOUCH_UP:case WINDOW_EVENT_TOUCH_CANCEL:
		if(input->slot||!ui->model.down)return AUX_LV_APP_EVENT_NONE;
		pointer_test_add(ui,(int32_t)input->local_x,(int32_t)input->local_y,
			false,false);
		break;
	default:return AUX_LV_APP_EVENT_NONE;
	}
	return AUX_LV_APP_EVENT_NONE;
}
