/* SPDX-License-Identifier: LGPL-3.0-or-later */

#include"touch-test-private.h"
#include<gui/i18n.h>
#include<gui/lvgl-app-host.h>
#include<gui/lvgl-material.h>
#include<gui/lvgl-window.h>
#include<linux/input-event-codes.h>
#include<stdio.h>
#include<stdlib.h>
#include<string.h>

#define TOUCH_TEST_STROKE_DP 3
#define TOUCH_TEST_MARK_DP 44

/* One colour per contact, the mouse's last. */
static lv_color_t touch_test_color(size_t contact){
	static const lv_palette_t palettes[TOUCH_TEST_CONTACTS]={
		LV_PALETTE_RED,LV_PALETTE_BLUE,LV_PALETTE_GREEN,LV_PALETTE_AMBER,LV_PALETTE_PURPLE,
		LV_PALETTE_TEAL,LV_PALETTE_PINK,LV_PALETTE_INDIGO,LV_PALETTE_LIME,LV_PALETTE_ORANGE,
		LV_PALETTE_GREY,
	};
	return lv_palette_main(palettes[contact%TOUCH_TEST_CONTACTS]);
}

static void touch_test_dirty(touch_test_ui*ui,int32_t x1,int32_t y1,int32_t x2,int32_t y2,int32_t margin){
	lv_area_t bounds,area;
	int64_t left=(int64_t)LV_MIN(x1,x2)-margin,top=(int64_t)LV_MIN(y1,y2)-margin;
	int64_t right=(int64_t)LV_MAX(x1,x2)+margin,bottom=(int64_t)LV_MAX(y1,y2)+margin;
	if(!ui->area)return;
	left=LV_MAX(left,0),top=LV_MAX(top,0);
	right=LV_MIN(right,lv_obj_get_width(ui->area)-1),bottom=LV_MIN(bottom,lv_obj_get_height(ui->area)-1);
	if(left>right||top>bottom)return;
	lv_obj_get_coords(ui->area,&bounds);
	area=(lv_area_t){bounds.x1+(int32_t)left,bounds.y1+(int32_t)top,
		bounds.x1+(int32_t)right,bounds.y1+(int32_t)bottom};
	lv_obj_invalidate_area(ui->area,&area);
}

static void touch_test_mark_dirty(touch_test_ui*ui,const touch_test_contact*contact){
	if(contact->down)touch_test_dirty(ui,contact->x,contact->y,contact->x,contact->y,
		aux_m3_dp(TOUCH_TEST_MARK_DP)/2+aux_m3_dp(2)+1);
}

static void touch_test_set_down(touch_test_ui*ui,size_t contact,bool down){
	touch_test_contact*state=&ui->contacts[contact];
	if(state->down==down)return;
	touch_test_mark_dirty(ui,state);
	state->down=down;
	touch_test_mark_dirty(ui,state);
}

static void touch_test_canvas_size(lv_event_t*event){
	touch_test_ui*ui=lv_event_get_user_data(event);
	lv_draw_buf_t*buffer,*old=ui->trail;
	int32_t width,height;
	if(lv_event_get_code(event)==LV_EVENT_DELETE){ui->area=NULL;return;}
	width=lv_obj_get_width(ui->area),height=lv_obj_get_height(ui->area);
	if(width<1||height<1||(old&&old->header.w==(uint32_t)width&&old->header.h==(uint32_t)height))return;
	if((uint64_t)width*height>UINT32_MAX/4U||
		!(buffer=lv_draw_buf_create((uint32_t)width,(uint32_t)height,LV_COLOR_FORMAT_ARGB8888,LV_STRIDE_AUTO))){
		fputs("touch-test: trail buffer allocation failed\n",stderr);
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

static void touch_test_segment(touch_test_ui*ui,size_t contact,int32_t x,int32_t y){
	const touch_test_contact*before=&ui->contacts[contact];
	lv_draw_line_dsc_t line;
	lv_layer_t layer;
	lv_display_t*display;
	bool invalidation;
	if(!ui->trail||!ui->area)return;
	lv_canvas_init_layer(ui->area,&layer);
	lv_draw_line_dsc_init(&line);
	line.width=aux_m3_dp(TOUCH_TEST_STROKE_DP)?:1;
	line.round_start=line.round_end=1;
	line.color=touch_test_color(contact);
	line.p1=(lv_point_precise_t){before->x,before->y};
	line.p2=(lv_point_precise_t){x,y};
	lv_draw_line(&layer,&line);
	display=lv_obj_get_display(ui->area);
	invalidation=lv_display_is_invalidation_enabled(display);
	/* Canvas completion invalidates everything; only this segment changed. */
	lv_display_enable_invalidation(display,false);
	lv_canvas_finish_layer(ui->area,&layer);
	lv_display_enable_invalidation(display,invalidation);
	touch_test_dirty(ui,before->x,before->y,x,y,line.width/2+2);
}

const touch_test_point*touch_test_ui_point(const touch_test_ui*ui,size_t index){
	if(index>=ui->count)return NULL;
	return &ui->points[(ui->first+index)%TOUCH_TEST_POINTS];
}

size_t touch_test_ui_down(const touch_test_ui*ui){
	size_t down=0;
	for(size_t contact=0;contact<TOUCH_TEST_CONTACTS;contact++)down+=ui->contacts[contact].down;
	return down;
}

static void touch_test_add(touch_test_ui*ui,size_t contact,int32_t x,int32_t y,bool start){
	touch_test_point*point;
	touch_test_mark_dirty(ui,&ui->contacts[contact]);
	if(!start&&ui->contacts[contact].events&&ui->contacts[contact].down)
		touch_test_segment(ui,contact,x,y);
	if(ui->count==TOUCH_TEST_POINTS){
		ui->first=(ui->first+1U)%TOUCH_TEST_POINTS;
		ui->count--;
	}
	point=&ui->points[(ui->first+ui->count++)%TOUCH_TEST_POINTS];
	*point=(touch_test_point){x,y,(uint8_t)contact,start};
	ui->contacts[contact].x=x,ui->contacts[contact].y=y;
	ui->contacts[contact].events++;
	ui->last_contact=contact;
	touch_test_mark_dirty(ui,&ui->contacts[contact]);
}

static void touch_test_status(touch_test_ui*ui){
	const touch_test_contact*last=&ui->contacts[ui->last_contact];
	if(!ui->status)return;
	if(!last->events)snprintf(ui->text,sizeof(ui->text),"%s",_("Touch the screen anywhere"));
	else if(ui->last_contact==TOUCH_TEST_MOUSE)snprintf(
		ui->text,sizeof(ui->text),_("%zu down · mouse at %d, %d"),touch_test_ui_down(ui),
		(int)last->x,(int)last->y
	);
	else snprintf(
		ui->text,sizeof(ui->text),_("%zu down · contact %zu at %d, %d"),touch_test_ui_down(ui),
		ui->last_contact,(int)last->x,(int)last->y
	);
	lv_label_set_text(ui->status,ui->text);
}

void touch_test_ui_clear(touch_test_ui*ui){
	ui->first=ui->count=0;
	for(size_t contact=0;contact<TOUCH_TEST_CONTACTS;contact++)ui->contacts[contact].events=0;
	if(ui->trail)lv_draw_buf_clear(ui->trail,NULL);
	if(ui->area)lv_obj_invalidate(ui->area);
	touch_test_status(ui);
}

/* Contact markers move above the cached strokes. */
static void touch_test_draw(lv_event_t*event){
	touch_test_ui*ui=lv_event_get_user_data(event);
	lv_layer_t*layer=lv_event_get_layer(event);
	lv_draw_rect_dsc_t ring;
	int32_t radius=aux_m3_dp(TOUCH_TEST_MARK_DP)/2;
	lv_draw_rect_dsc_init(&ring);
	ring.radius=LV_RADIUS_CIRCLE;
	ring.bg_opa=LV_OPA_30;
	ring.border_width=aux_m3_dp(2)?:1;
	ring.border_opa=LV_OPA_COVER;
	for(size_t contact=0;contact<TOUCH_TEST_CONTACTS;contact++){
		const touch_test_contact*state=&ui->contacts[contact];
		lv_area_t area={state->x-radius,state->y-radius,state->x+radius,state->y+radius};
		if(!state->down)continue;
		ring.bg_color=ring.border_color=touch_test_color(contact);
		lv_draw_rect(layer,&ring,&area);
	}
}

static void touch_test_clear_clicked(lv_event_t*event){
	touch_test_ui_clear(lv_event_get_user_data(event));
}

static void touch_test_close_clicked(lv_event_t*event){
	(void)event;
	aux_lv_app_request_quit();
}

int touch_test_ui_init(touch_test_ui*ui){
	memset(ui,0,sizeof(*ui));
	if(!(ui->points=calloc(TOUCH_TEST_POINTS,sizeof(*ui->points))))return -1;
	return 0;
}

void touch_test_ui_destroy(touch_test_ui*ui){
	if(ui->trail)lv_draw_buf_destroy(ui->trail);
	ui->trail=NULL;
	free(ui->points);
	ui->points=NULL,ui->count=0;
}

static lv_obj_t*touch_test_button(touch_test_ui*ui,lv_obj_t*parent,const char*icon,const char*name,lv_event_cb_t action){
	lv_obj_t*button=aux_m3_button(parent,AUX_M3_BUTTON_TONAL,icon,NULL);
	(void)aux_lv_set_accessible_name(button,_(name));
	lv_obj_add_event_cb(button,action,LV_EVENT_CLICKED,ui);
	return button;
}

/* The whole screen to draw on; what is down and where reads at the top, with clear and close beside it. */
void touch_test_ui_build(lv_obj_t*screen,void*opaque){
	const aux_m3_scheme*scheme=aux_m3_scheme_current();
	touch_test_ui*ui=opaque;
	lv_obj_t*bar;
	ui->screen=screen;
	lv_obj_remove_flag(screen,LV_OBJ_FLAG_SCROLLABLE);
	lv_obj_set_style_bg_color(screen,scheme->surface_container_lowest,0);
	lv_obj_set_style_bg_opa(screen,LV_OPA_COVER,0);
	ui->area=lv_canvas_create(screen);
	lv_obj_remove_style_all(ui->area);
	lv_obj_set_size(ui->area,LV_PCT(100),LV_PCT(100));
	lv_obj_remove_flag(ui->area,LV_OBJ_FLAG_CLICKABLE);
	lv_image_set_inner_align(ui->area,LV_IMAGE_ALIGN_TOP_LEFT);
	lv_obj_add_event_cb(ui->area,touch_test_canvas_size,LV_EVENT_SIZE_CHANGED,ui);
	lv_obj_add_event_cb(ui->area,touch_test_canvas_size,LV_EVENT_DELETE,ui);
	lv_obj_add_event_cb(ui->area,touch_test_draw,LV_EVENT_DRAW_POST,ui);
	bar=lv_obj_create(screen);
	lv_obj_remove_style_all(bar);
	lv_obj_set_size(bar,LV_PCT(100),LV_SIZE_CONTENT);
	lv_obj_set_style_pad_all(bar,aux_m3_dp(12),0);
	/* The drawing area fills the panel; the controls stay clear of its cutouts and corners. */
	aux_m3_safe_area_pad(bar);
	lv_obj_set_style_pad_column(bar,aux_m3_dp(8),0);
	lv_obj_set_flex_flow(bar,LV_FLEX_FLOW_ROW);
	lv_obj_set_flex_align(bar,LV_FLEX_ALIGN_START,LV_FLEX_ALIGN_CENTER,LV_FLEX_ALIGN_CENTER);
	ui->status=aux_m3_text(bar,AUX_M3_TEXT_BODY,"");
	lv_obj_set_flex_grow(ui->status,1);
	lv_obj_set_style_bg_color(ui->status,scheme->surface_container_high,0);
	lv_obj_set_style_bg_opa(ui->status,LV_OPA_80,0);
	lv_obj_set_style_radius(ui->status,LV_RADIUS_CIRCLE,0);
	lv_obj_set_style_pad_hor(ui->status,aux_m3_dp(16),0);
	lv_obj_set_style_pad_ver(ui->status,aux_m3_dp(10),0);
	(void)touch_test_button(ui,bar,LV_SYMBOL_TRASH,N_("Clear"),touch_test_clear_clicked);
	(void)touch_test_button(ui,bar,LV_SYMBOL_CLOSE,N_("Close"),touch_test_close_clicked);
	touch_test_status(ui);
	lv_obj_update_layout(screen);
}

/* Touch contacts by slot and the mouse while its button is down leave trails. */
int touch_test_ui_event(const struct window_event*event,void*opaque){
	touch_test_ui*ui=opaque;
	const struct window_event_input*input;
	size_t contact;
	if(!event||!ui->points)return AUX_LV_APP_EVENT_NONE;
	input=&event->input;
	if(event->flags&WINDOW_EVENT_OVERFLOW)
		for(contact=0;contact<TOUCH_TEST_CONTACTS;contact++)touch_test_set_down(ui,contact,false);
	switch(event->type){
	case WINDOW_EVENT_KEYBOARD_KEY:
		if(input->input_type!=EV_KEY||input->input_value!=1)return AUX_LV_APP_EVENT_NONE;
		if(input->input_code==KEY_ESC)return AUX_LV_APP_EVENT_QUIT;
		if(input->input_code==KEY_C||input->input_code==KEY_DELETE)touch_test_ui_clear(ui);
		return AUX_LV_APP_EVENT_NONE;
	case WINDOW_EVENT_TOUCH_DOWN:case WINDOW_EVENT_TOUCH_MOTION:
		if((contact=input->slot)>=TOUCH_TEST_SLOTS)return AUX_LV_APP_EVENT_NONE;
		if(event->type==WINDOW_EVENT_TOUCH_MOTION&&!ui->contacts[contact].down)return AUX_LV_APP_EVENT_NONE;
		touch_test_add(ui,contact,(int32_t)input->local_x,(int32_t)input->local_y,event->type==WINDOW_EVENT_TOUCH_DOWN);
		touch_test_set_down(ui,contact,true);
		break;
	case WINDOW_EVENT_TOUCH_UP:case WINDOW_EVENT_TOUCH_CANCEL:
		if((contact=input->slot)>=TOUCH_TEST_SLOTS)return AUX_LV_APP_EVENT_NONE;
		touch_test_set_down(ui,contact,false);
		ui->last_contact=contact;
		break;
	case WINDOW_EVENT_POINTER_BUTTON:
		if(input->input_code!=BTN_LEFT)return AUX_LV_APP_EVENT_NONE;
		if(input->input_value)touch_test_add(ui,TOUCH_TEST_MOUSE,(int32_t)input->local_x,(int32_t)input->local_y,true);
		touch_test_set_down(ui,TOUCH_TEST_MOUSE,input->input_value!=0);
		break;
	case WINDOW_EVENT_POINTER_MOTION:
		if(!ui->contacts[TOUCH_TEST_MOUSE].down)return AUX_LV_APP_EVENT_NONE;
		touch_test_add(ui,TOUCH_TEST_MOUSE,(int32_t)input->local_x,(int32_t)input->local_y,false);
		break;
	default:return AUX_LV_APP_EVENT_NONE;
	}
	touch_test_status(ui);
	return AUX_LV_APP_EVENT_NONE;
}
