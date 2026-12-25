/* SPDX-License-Identifier: LGPL-3.0-or-later */

#include"bootmenu-ui.h"
#include"item-manager.h"
#include<aux-log.h>
#include<gui/bus.h>
#include<gui/i18n.h>
#include<gui/lvgl-fonts.h>
#include<gui/lvgl-material.h>
#include<gui/theme-pack.h>
#include<gui/session.h>
#include<gui/window-client.h>
#include<gui/wm-client.h>
#include<errno.h>
#include<ipcbus.h>
#include<linux/input-event-codes.h>
#include<stdio.h>
#include<stdlib.h>
#include<string.h>
#include<unistd.h>

/* Entries are cards side by side, as many as fit at this width, up to this many. */
#define BOOTMENU_ENTRY_MIN_DP 360
#define BOOTMENU_ENTRY_COLUMNS_MAX 3
#define BOOTMENU_ENTRY_GAP_DP 12
/* What an entry starts, pictured at the head of its card. */
#define BOOTMENU_ENTRY_ICON_DP 40
#define BOOTMENU_LOGO_DP 64
/* The menu fading in around the kernel's logo: this many steps, this far apart. */
#define BOOTMENU_FADE_STEPS 5U
#define BOOTMENU_FADE_STEP_MS 30
/* Give the chosen desktop ten seconds to publish a shown shell. */
#define BOOTMENU_CONTINUE_TIMEOUT_MS 10000U
#define BOOTMENU_ENTRY_ANIM_MS 180U
#define BOOTMENU_ENTRY_ANIM_STAGGER_MS 24U
#define BOOTMENU_HANDOFF_ANIM_MS 220U

static void bootmenu_ui_anim_opa(void*object,int32_t value){
	if(object)lv_obj_set_style_opa(object,(lv_opa_t)value,0);
}

static void bootmenu_ui_anim_translate(void*object,int32_t value){
	if(object)lv_obj_set_style_translate_y(object,value,0);
}

static void bootmenu_ui_transition_done(lv_anim_t*animation){
	bootmenu_ui*ui=lv_anim_get_user_data(animation);
	if(!ui)return;
	ui->transitioning=false;
	ui->transition_done=true;
	if(ui->window)
		(void)gui_window_client_set_visible(
			aux_lv_window_client(ui->window),false,2
		);
	ui->running=false;
	gui_window_interrupt();
}

static void bootmenu_ui_start_handoff(bootmenu_ui*ui){
	lv_anim_t animation;
	if(!ui||!ui->screen||ui->transitioning||ui->transition_done)return;
	ui->transitioning=true;
	lv_anim_delete(ui->screen,bootmenu_ui_anim_opa);
	lv_anim_init(&animation);
	lv_anim_set_var(&animation,ui->screen);
	lv_anim_set_exec_cb(&animation,bootmenu_ui_anim_opa);
	lv_anim_set_values(&animation,LV_OPA_COVER,LV_OPA_TRANSP);
	lv_anim_set_duration(&animation,BOOTMENU_HANDOFF_ANIM_MS);
	lv_anim_set_path_cb(&animation,lv_anim_path_ease_out);
	lv_anim_set_user_data(&animation,ui);
	lv_anim_set_completed_cb(&animation,bootmenu_ui_transition_done);
	lv_anim_start(&animation);
}

static void bootmenu_ui_animate_card(bootmenu_ui*ui,lv_obj_t*card,size_t offset){
	lv_anim_t animation;
	uint32_t delay=(uint32_t)offset*BOOTMENU_ENTRY_ANIM_STAGGER_MS;
	if(!ui||!card)return;
	/* New cards start just below their final row and settle independently. */
	lv_obj_set_style_opa(card,LV_OPA_TRANSP,0);
	lv_obj_set_style_translate_y(card,aux_m3_dp(12),0);
	lv_anim_delete(card,bootmenu_ui_anim_opa);
	lv_anim_delete(card,bootmenu_ui_anim_translate);
	lv_anim_init(&animation);
	lv_anim_set_var(&animation,card);
	lv_anim_set_exec_cb(&animation,bootmenu_ui_anim_opa);
	lv_anim_set_values(&animation,LV_OPA_TRANSP,LV_OPA_COVER);
	lv_anim_set_duration(&animation,BOOTMENU_ENTRY_ANIM_MS);
	lv_anim_set_delay(&animation,delay);
	lv_anim_set_path_cb(&animation,lv_anim_path_ease_out);
	lv_anim_start(&animation);
	lv_anim_init(&animation);
	lv_anim_set_var(&animation,card);
	lv_anim_set_exec_cb(&animation,bootmenu_ui_anim_translate);
	lv_anim_set_values(&animation,aux_m3_dp(12),0);
	lv_anim_set_duration(&animation,BOOTMENU_ENTRY_ANIM_MS);
	lv_anim_set_delay(&animation,delay);
	lv_anim_set_path_cb(&animation,lv_anim_path_ease_out);
	lv_anim_start(&animation);
}

static void bootmenu_ui_set_status(bootmenu_ui*ui,const char*text){
	if(!ui->status)return;
	lv_label_set_text(ui->status,text?text:"");
	if(text&&text[0])lv_obj_remove_flag(ui->status,LV_OBJ_FLAG_HIDDEN);
	else lv_obj_add_flag(ui->status,LV_OBJ_FLAG_HIDDEN);
}

/* Any touch or key means someone is choosing: stop counting down. */
static void bootmenu_ui_cancel_countdown(bootmenu_ui*ui){
	bool cancelled=false;
	if(ui->entries_wait){
		lv_timer_delete(ui->entries_wait);
		ui->entries_wait=NULL;
		cancelled=true;
	}
	if(ui->countdown){
		lv_timer_delete(ui->countdown);
		ui->countdown=NULL;
		cancelled=true;
	}
	if(ui->deferred_wakeup){
		lv_timer_delete(ui->deferred_wakeup);
		ui->deferred_wakeup=NULL;
		cancelled=true;
	}
	if(cancelled&&ui->window&&!ui->booting&&!ui->entries_error[0]&&!ui->boot_error[0])
		bootmenu_ui_set_status(ui,NULL);
}

static void bootmenu_ui_cancel_autoboot(bootmenu_ui*ui){
	ipcbus_result result={0};
	int bus;
	if(!ui||ui->app||ui->autoboot_cancelled)return;
	if((bus=gui_bus())<0)return;
	if(ipcbus_call_method(bus,BOOTMGR_BUS_PATH,"CancelAutoboot",NULL,&result)<0)
		aux_log(AUX_LOG_DEBUG,"bootmenu","cancel autoboot: %s",strerror(errno));
	else if(result.status<0)
		aux_log(AUX_LOG_DEBUG,"bootmenu","cancel autoboot: %s",strerror(-result.status));
	else ui->autoboot_cancelled=true;
	ipcbus_result_release(bus,&result);
}

/* Someone else, a program over adb say, may have cancelled the automatic start: then nothing starts until it is chosen. */
static bool bootmenu_ui_told_to_stay(bootmenu_ui*ui){
	ipcbus_result result={0};
	bool cancelled=false;
	int bus;
	if(ui->app||(bus=gui_bus())<0||
		ipcbus_read_property(bus,BOOTMGR_BUS_PATH,BOOTMGR_AUTOBOOT_CANCELLED,&result)<0)return false;
	if(!ipcbus_view_bool(result.value,&cancelled))cancelled=false;
	ipcbus_result_release(bus,&result);
	if(cancelled)ui->chosen=ui->autoboot_cancelled=true;
	return cancelled;
}

static void bootmenu_ui_interaction(lv_event_t*event){
	bootmenu_ui*ui=lv_event_get_user_data(event);
	if(!ui||ui->focus_programmatic)return;
	ui->chosen=true;
	ui->automatic_boot_requested=false;
	ui->boot_error[0]=0;
	bootmenu_ui_cancel_autoboot(ui);
	bootmenu_ui_cancel_countdown(ui);
}

/* The loop sleeps until it is told: what a callback asks for is done between two waits. */
static void bootmenu_ui_request_boot(bootmenu_ui*ui,bool automatic){
	ui->boot_requested=true;
	if(automatic)ui->automatic_boot_requested=true;
	gui_window_interrupt();
}

static void bootmenu_ui_request_fallback(bootmenu_ui*ui){
	ui->fallback_requested=true;
	gui_window_interrupt();
}

static void bootmenu_ui_deferred_boot(lv_timer_t*timer){
	bootmenu_ui*ui=lv_timer_get_user_data(timer);
	if(ui->deferred_wakeup==timer)ui->deferred_wakeup=NULL;
	lv_timer_delete(timer);
	if(!ui->chosen&&!bootmenu_ui_told_to_stay(ui))bootmenu_ui_request_boot(ui,true);
}

void bootmenu_ui_policy_copy(bootmenu_view_policy*target,
	char*order,char*hidden,char*next_id,const bootmenu_view_policy*source){
	if(!target)return;
	strlcpy(order,source&&source->order?source->order:"",BOOTMENU_TEXT_MAX*4U);
	strlcpy(hidden,source&&source->hidden?source->hidden:"",BOOTMENU_TEXT_MAX*4U);
	strlcpy(next_id,source&&source->next_id?source->next_id:"",BOOTMENU_TEXT_MAX);
	target->order=order[0]?order:NULL;
	target->hidden=hidden[0]?hidden:NULL;
	target->next_id=next_id[0]?next_id:NULL;
	target->next_once=source&&source->next_once;
	target->next_cli=source&&source->next_cli;
}

/* Nothing is selected when selected is no entry, and nothing can be booted until somebody selects one. */
static void bootmenu_ui_mark_state(bootmenu_ui*ui,size_t selected){
	for(size_t index=0;index<ui->card_count;index++)
		aux_m3_list_item_set_selected(ui->cards[index],index==selected);
	ui->selected=selected<ui->list.count?selected:ui->list.count;
	if(ui->boot_button&&(ui->booting||selected>=ui->list.count))lv_obj_add_state(ui->boot_button,LV_STATE_DISABLED);
	else if(ui->boot_button)lv_obj_remove_state(ui->boot_button,LV_STATE_DISABLED);
	if(selected<ui->card_count)lv_obj_scroll_to_view(ui->cards[selected],LV_ANIM_OFF);
	if(ui->boot_error[0]){
		bootmenu_ui_set_status(ui,ui->boot_error);
		return;
	}
	if(selected<ui->list.count){
		char text[BOOTMENU_TEXT_MAX*2U+64U];
		const bootmenu_entry*entry=&ui->list.entries[selected];
		snprintf(text,sizeof(text),"%s%s%s",entry->title,entry->detail[0]?" — ":"",entry->detail);
		bootmenu_ui_set_status(ui,text);
	}
}

static void bootmenu_ui_mark(bootmenu_ui*ui,size_t selected,bool focus){
	bootmenu_ui_mark_state(ui,selected);
	if(focus&&selected<ui->list.count&&ui->cards[selected]&&ui->group){
		ui->focus_programmatic=true;
		lv_group_focus_obj(ui->cards[selected]);
		ui->focus_programmatic=false;
	}
}

uint32_t bootmenu_view_focus_key(uint32_t key){
	return key==LV_KEY_PREV?LV_KEY_UP:key==LV_KEY_NEXT?LV_KEY_DOWN:key;
}

bool bootmenu_view_sync_focus(size_t selected,lv_obj_t*const*cards,
	struct lv_group_t*group,size_t count){
	if(!cards||!group||selected>=count||!cards[selected])return false;
	lv_group_focus_obj(cards[selected]);
	return lv_group_get_focused(group)==cards[selected];
}

bool bootmenu_view_key(uint32_t key,size_t selected,size_t count,size_t*next){
	if(!next||!count)return false;
	*next=selected<count?selected:0;
	switch(key){
		case LV_KEY_UP:
		case LV_KEY_LEFT:
		case LV_KEY_PREV:
			if(!*next)*next=count-1U;else (*next)--;
			return true;
		case LV_KEY_DOWN:
		case LV_KEY_RIGHT:
		case LV_KEY_NEXT:
			*next=(*next+1U)%count;
			return true;
		case LV_KEY_HOME:*next=0;return true;
		case LV_KEY_END:*next=count-1U;return true;
		default:return false;
	}
}

bool bootmenu_view_is_error_key(uint32_t key){
	return key==LV_KEY_BACKSPACE;
}

bool bootmenu_view_countdown_key(uint32_t key){
	return key==LV_KEY_ESC||bootmenu_view_is_error_key(key)||key==LV_KEY_ENTER||
		key==LV_KEY_UP||key==LV_KEY_DOWN||key==LV_KEY_LEFT||
		key==LV_KEY_RIGHT||key==LV_KEY_PREV||key==LV_KEY_NEXT||
		key==LV_KEY_HOME||key==LV_KEY_END;
}

static void bootmenu_ui_card_focused(lv_event_t*event){
	bootmenu_ui*ui=lv_event_get_user_data(event);
	lv_obj_t*target=lv_event_get_current_target(event);
	if(!ui||ui->booting)return;
	for(size_t index=0;index<ui->card_count;index++)
		if(ui->cards[index]==target){
			if(!ui->focus_programmatic){
				ui->chosen=true;
				ui->boot_error[0]=0;
				bootmenu_ui_cancel_countdown(ui);
			}
			bootmenu_ui_mark_state(ui,index);
			return;
		}
}

static bool bootmenu_ui_visible(const bootmenu_ui*ui,size_t index){
	return index<ui->list.count&&ui->cards[index]&&
		!strcmp(ui->list.entries[index].parent,ui->folder)&&
		!lv_obj_has_flag(ui->cards[index],LV_OBJ_FLAG_HIDDEN);
}

static bool bootmenu_ui_key_visible(bootmenu_ui*ui,uint32_t key,size_t*next){
	int direction=0;
	if(!next||!ui->list.count)return false;
	if(key==LV_KEY_HOME){
		for(size_t at=0;at<ui->list.count;at++)if(bootmenu_ui_visible(ui,at)){*next=at;return true;}
		return false;
	}
	if(key==LV_KEY_END){
		for(size_t at=ui->list.count;at;at--)if(bootmenu_ui_visible(ui,at-1U)){*next=at-1U;return true;}
		return false;
	}
	if(key==LV_KEY_UP||key==LV_KEY_LEFT||key==LV_KEY_PREV)direction=-1;
	else if(key==LV_KEY_DOWN||key==LV_KEY_RIGHT||key==LV_KEY_NEXT)direction=1;
	else return false;
	/* With nothing selected, from before the first or after the last. */
	size_t from=ui->selected<ui->list.count?ui->selected:direction>0?ui->list.count-1U:0;
	for(size_t step=1;step<=ui->list.count;step++){
		size_t at=(from+(direction>0?step:ui->list.count-step))%ui->list.count;
		if(bootmenu_ui_visible(ui,at)){*next=at;return true;}
	}
	return false;
}

static void bootmenu_ui_select_target(bootmenu_ui*ui,const lv_obj_t*target){
	for(size_t index=0;index<ui->list.count;index++)
		if(ui->cards[index]==target){
			bootmenu_ui_mark(ui,index,true);
			return;
		}
}

static void bootmenu_ui_key(lv_event_t*event){
	bootmenu_ui*ui=lv_event_get_user_data(event);
	uint32_t key=lv_event_get_key(event);
	size_t next;
	if(!ui)return;
	if(bootmenu_view_countdown_key(key))bootmenu_ui_cancel_countdown(ui);
	if(bootmenu_ui_key_visible(ui,key,&next)){
		bootmenu_ui_mark(ui,next,true);
		ui->chosen=true;
		bootmenu_ui_cancel_countdown(ui);
	}else if(key==LV_KEY_ENTER&&ui->selected>=ui->list.count)
		bootmenu_ui_select_target(ui,lv_event_get_current_target(event));
	else if(key==LV_KEY_ENTER)bootmenu_ui_request_boot(ui,false);
	else if(bootmenu_view_is_error_key(key))bootmenu_ui_request_fallback(ui);
	bootmenu_ui_interaction(event);
}

static void bootmenu_ui_select_error(bootmenu_ui*ui,const char*title){
	char text[BOOTMENU_TEXT_MAX+128U];
	snprintf(text,sizeof(text),_("Cannot start %s: %s"),title,_("boot entry is unusable"));
	bootmenu_ui_set_status(ui,text);
}

static void bootmenu_ui_card_clicked(lv_event_t*event){
	bootmenu_ui*ui=lv_event_get_user_data(event);
	if(ui&&!ui->booting)bootmenu_ui_select_target(ui,lv_event_get_current_target(event));
}

static void bootmenu_ui_boot_clicked(lv_event_t*event){
	bootmenu_ui*ui=lv_event_get_user_data(event);
	if(ui)bootmenu_ui_request_boot(ui,false);
}

static void bootmenu_ui_manage_clicked(lv_event_t*event){
	bootmenu_ui*ui=lv_event_get_user_data(event);
	int bus=gui_bus();
	if(bus<0||boot_item_manager_open(ui->screen,bus)<0)
		bootmenu_ui_set_status(ui,_("Cannot open boot item manager"));
}

static const char*bootmenu_ui_badge(const bootmenu_entry*entry){
	if(entry->badge[0])return entry->badge;
	return entry->backend[0]?entry->backend:"EFI";
}

/* The cards the same width, as many to a row as the width holds. */
static void bootmenu_ui_layout_entries(bootmenu_ui*ui){
	int32_t gap=aux_m3_dp(BOOTMENU_ENTRY_GAP_DP),width,columns,card;
	if(!ui->entries||!ui->cards)return;
	width=lv_obj_get_content_width(ui->entries);
	if(width<=0)return;
	columns=(width+gap)/(aux_m3_dp(BOOTMENU_ENTRY_MIN_DP)+gap);
	if(columns<1)columns=1;
	if(columns>BOOTMENU_ENTRY_COLUMNS_MAX)columns=BOOTMENU_ENTRY_COLUMNS_MAX;
	card=(width-gap*(columns-1))/columns;
	for(size_t index=0;index<ui->card_count;index++)
		if(lv_obj_get_width(ui->cards[index])!=card)lv_obj_set_width(ui->cards[index],card);
}

static void bootmenu_ui_entries_resized(lv_event_t*event){
	bootmenu_ui*ui=lv_event_get_user_data(event);
	if(ui)bootmenu_ui_layout_entries(ui);
}

/* The theme's icon for an entry, shared by the cards that show it; NULL when it cannot be read. */
static const lv_image_dsc_t*bootmenu_ui_icon_source(bootmenu_ui*ui,const char*name){
	bootmenu_ui_icon*icon;
	gui_image*image;
	for(size_t index=0;index<ui->icon_count;index++)
		if(!strcmp(ui->icons[index].name,name))
			return ui->icons[index].image?&ui->icons[index].source:NULL;
	if(ui->icon_count>=BOOTMENU_UI_ICONS)return NULL;
	icon=&ui->icons[ui->icon_count++];
	*icon=(bootmenu_ui_icon){0};
	strlcpy(icon->name,name,sizeof(icon->name));
	if(!(image=gui_icon_get(name,(uint32_t)aux_m3_dp(BOOTMENU_ENTRY_ICON_DP))))return NULL;
	icon->image=image;
	icon->source=(lv_image_dsc_t){
		.header={
			.magic=LV_IMAGE_HEADER_MAGIC,.cf=LV_COLOR_FORMAT_ARGB8888,
			.w=image->width,.h=image->height,.stride=(uint32_t)image->stride,
		},
		.data_size=(uint32_t)image->size,
		.data=(const uint8_t*)image->pixels,
	};
	return &icon->source;
}

/*
 * An entry leads with the icon of what it starts, AuxiliaryOS with its own
 * logo; the glyphs stand in when the theme cannot be read. A disk entry
 * names where it came from at the end.
 */
static lv_obj_t*bootmenu_ui_add_card(bootmenu_ui*ui,const bootmenu_entry*entry){
	bool builtin=entry->action==BOOTMENU_ACTION_CONTINUE;
	const char*detail=builtin?_(entry->detail):entry->detail;
	const lv_image_dsc_t*icon=bootmenu_ui_icon_source(
		ui,builtin?"auxiliaryos-logo":entry->icon[0]?entry->icon:"uefi"
	);
	lv_obj_t*card=aux_m3_list_item(
		ui->entries,icon?NULL:builtin?LV_SYMBOL_HOME:LV_SYMBOL_DRIVE,
		builtin?_(entry->title):entry->title,detail[0]?detail:NULL
	);
	if(icon){
		lv_obj_t*image=lv_image_create(card);
		lv_image_set_src(image,icon);
		lv_obj_remove_flag(image,LV_OBJ_FLAG_CLICKABLE);
		lv_obj_move_to_index(image,0);
	}
	/* A card of its own: the selected one still takes the theme's selected colour. */
	lv_obj_set_style_bg_color(card,aux_m3_scheme_current()->surface_container,0);
	lv_obj_set_style_bg_opa(card,LV_OPA_COVER,0);
	lv_obj_set_style_radius(card,aux_m3_dp(16),0);
	if(!builtin)(void)aux_m3_list_item_value(card,bootmenu_ui_badge(entry));
	lv_obj_add_flag(card,LV_OBJ_FLAG_SCROLL_ON_FOCUS);
	lv_obj_add_event_cb(card,bootmenu_ui_card_clicked,LV_EVENT_CLICKED,ui);
	lv_obj_add_event_cb(card,bootmenu_ui_interaction,LV_EVENT_PRESSED,ui);
	lv_obj_add_event_cb(card,bootmenu_ui_key,LV_EVENT_KEY,ui);
	lv_obj_add_event_cb(card,bootmenu_ui_card_focused,LV_EVENT_FOCUSED,ui);
	if(ui->group)lv_group_add_obj(ui->group,card);
	return card;
}

/* Cards come after the existing ones; the button stays last in the focus order. */
static int bootmenu_ui_add_cards(bootmenu_ui*ui,size_t first){
	lv_obj_t**cards=realloc(ui->cards,(ui->list.count?ui->list.count:1U)*sizeof(*cards));
	if(!cards)return -1;
	ui->cards=cards;
	/* Keeping Boot last moves the focus around; nobody chose anything by that. */
	ui->focus_programmatic=true;
	if(ui->group)lv_group_remove_obj(ui->boot_button);
	for(size_t index=first;index<ui->list.count;index++){
		ui->cards[index]=bootmenu_ui_add_card(ui,&ui->list.entries[index]);
		ui->card_count=index+1U;
		if(first)bootmenu_ui_animate_card(ui,ui->cards[index],index-first);
	}
	if(ui->group)lv_group_add_obj(ui->group,ui->boot_button);
	ui->focus_programmatic=false;
	lv_obj_update_layout(ui->screen);
	bootmenu_ui_layout_entries(ui);
	return 0;
}

static void bootmenu_ui_clear_cards(bootmenu_ui*ui){
	size_t count=ui->card_count;
	/* Deleting a card moves the focus and lays the cards out again: none may be listed by then. */
	ui->card_count=0;
	ui->focus_programmatic=true;
	for(size_t index=0;index<count;index++)lv_obj_delete(ui->cards[index]);
	ui->focus_programmatic=false;
}

/* A window with nothing on the disks says so, and has nothing to boot, until a disk comes. */
static void bootmenu_ui_set_empty(bootmenu_ui*ui,bool empty){
	if(empty&&!ui->empty){
		ui->empty=aux_m3_text(ui->page,AUX_M3_TEXT_BODY,_("No boot entries found"));
		aux_m3_text_set_variant(ui->empty);
		lv_obj_set_width(ui->empty,LV_PCT(100));
		lv_obj_set_style_text_align(ui->empty,LV_TEXT_ALIGN_CENTER,0);
		lv_obj_set_style_pad_top(ui->empty,aux_m3_dp(32),0);
	}
	if(ui->empty){
		if(empty)lv_obj_remove_flag(ui->empty,LV_OBJ_FLAG_HIDDEN);
		else lv_obj_add_flag(ui->empty,LV_OBJ_FLAG_HIDDEN);
	}
	if(empty)lv_obj_add_flag(ui->entries,LV_OBJ_FLAG_HIDDEN);
	else lv_obj_remove_flag(ui->entries,LV_OBJ_FLAG_HIDDEN);
	if(empty||ui->booting)lv_obj_add_state(ui->boot_button,LV_STATE_DISABLED);
	else lv_obj_remove_state(ui->boot_button,LV_STATE_DISABLED);
}

static size_t bootmenu_ui_folder(bootmenu_ui*ui,const char*preferred,bool focus){
	size_t first=ui->list.count,selected=ui->list.count,desktop=ui->list.count;
	/* Hiding what has the focus moves it elsewhere. */
	ui->focus_programmatic=true;
	for(size_t index=0;index<ui->list.count;index++){
		bool visible=!strcmp(ui->list.entries[index].parent,ui->folder);
		if(visible){
			lv_obj_remove_flag(ui->cards[index],LV_OBJ_FLAG_HIDDEN);
			if(first==ui->list.count)first=index;
			if(preferred&&!strcmp(ui->list.entries[index].id,preferred))selected=index;
			if(preferred&&!strcmp(ui->list.entries[index].id,BOOTMENU_ID_AUXILIARYOS))desktop=index;
		}else lv_obj_add_flag(ui->cards[index],LV_OBJ_FLAG_HIDDEN);
	}
	if(ui->folder[0])lv_obj_remove_flag(ui->back_button,LV_OBJ_FLAG_HIDDEN);
	else lv_obj_add_flag(ui->back_button,LV_OBJ_FLAG_HIDDEN);
	bootmenu_ui_set_empty(ui,first==ui->list.count);
	ui->focus_programmatic=false;
	/* In place of an entry that is gone never another system: Boot may be pressed right now. */
	if(selected==ui->list.count)selected=desktop;
	if(selected==ui->list.count&&(!preferred||!ui->chosen))selected=first;
	bootmenu_ui_mark(ui,selected,focus);
	if(selected==ui->list.count&&first<ui->list.count&&!ui->boot_error[0])
		bootmenu_ui_set_status(ui,_("The selected entry is gone. Select another one."));
	return selected;
}

static void bootmenu_ui_back_step(bootmenu_ui *ui)
{
	char previous[BOOTMENU_ID_MAX];

	strlcpy(previous, ui->folder, sizeof(previous));
	ui->folder[0] = 0;
	for (size_t index = 0; index < ui->list.count; index++)
		if (!strcmp(ui->list.entries[index].id, previous)) {
			strlcpy(ui->folder, ui->list.entries[index].parent, sizeof(ui->folder));
			break;
		}
	bootmenu_ui_cancel_countdown(ui);
	ui->chosen=true;
	(void)bootmenu_ui_folder(ui,previous,true);
}

static void bootmenu_ui_handle_back(bootmenu_ui *ui)
{
	char path[GUI_WINDOW_PATH_MAX];
	if(!ui||!ui->window)return;
	if(aux_m3_handle_back(aux_lv_window_display(ui->window)))return;
	if(ui->folder[0]){
		bootmenu_ui_back_step(ui);
		return;
	}
	if(ui->app&&gui_wm_client_path(ui->output,path,sizeof(path))==0)
		(void)gui_wm_client_minimize(path,aux_lv_window_id(ui->window),0);
}

static void bootmenu_ui_back(lv_event_t *event)
{
	bootmenu_ui_handle_back(lv_event_get_user_data(event));
}

static void bootmenu_ui_observe(
	void*opaque,aux_lv_window*window,const struct window_event*event
){
	bootmenu_ui*ui=opaque;
	if(!ui||!event)return;
	if(event->type==WINDOW_EVENT_KEYBOARD_KEY&&event->input.input_type==EV_KEY&&
		event->input.input_code==KEY_BACK&&event->input.input_value==1){
		bootmenu_ui_handle_back(ui);
		return;
	}
	if(event->type==WINDOW_EVENT_GESTURE&&
		event->gesture.action==WINDOW_GESTURE_ACTION_BACK_COMMIT){
		bootmenu_ui_handle_back(ui);
		if(window){
			gui_window_client*client=aux_lv_window_client(window);
			(void)gui_window_client_complete_back(client,client->info.navigation_epoch,
				event->gesture.gesture,event->gesture.revision,true);
		}
	}
}

static void bootmenu_ui_update_countdown(bootmenu_ui*ui){
	char text[BOOTMENU_TEXT_MAX*2U+256U];
	const bootmenu_entry*entry=ui->selected<ui->list.count?&ui->list.entries[ui->selected]:NULL;
	if(!entry)return;
	if(ui->entries_error[0])snprintf(text,sizeof(text),_("Auto boot in %d seconds: %s; %s"),
		ui->remaining,entry->action==BOOTMENU_ACTION_CONTINUE?_(entry->title):entry->title,
		ui->entries_error);
	else snprintf(text,sizeof(text),_("Auto boot in %d seconds: %s"),ui->remaining,
		entry->action==BOOTMENU_ACTION_CONTINUE?_(entry->title):entry->title);
	bootmenu_ui_set_status(ui,text);
}

static void bootmenu_ui_tick(lv_timer_t*timer){
	bootmenu_ui*ui=lv_timer_get_user_data(timer);
	if(bootmenu_ui_told_to_stay(ui)){
		bootmenu_ui_cancel_countdown(ui);
		return;
	}
	if(!ui->entries_loaded&&!ui->app&&ui->remaining<=2&&!ui->entries_error[0]){
		strlcpy(ui->entries_error,gettext("Boot service did not publish entries; using AuxiliaryOS"),
			sizeof(ui->entries_error));
		aux_log(AUX_LOG_WARN,"bootmenu","boot service did not publish entries; using AuxiliaryOS");
	}
	if(--ui->remaining<=0){
		if(ui->entries_error[0])bootmenu_ui_update_countdown(ui);
		bootmenu_ui_cancel_countdown(ui);
		bootmenu_ui_request_boot(ui,true);
		return;
	}
	bootmenu_ui_update_countdown(ui);
}

static void bootmenu_ui_start_countdown(bootmenu_ui*ui,int seconds){
	if(seconds<0||ui->chosen||ui->countdown_armed)return;
	ui->countdown_armed=true;
	if(!seconds){
		ui->deferred_wakeup=lv_timer_create(bootmenu_ui_deferred_boot,1,ui);
		if(!ui->deferred_wakeup&&!bootmenu_ui_told_to_stay(ui))bootmenu_ui_request_boot(ui,true);
		return;
	}
	ui->remaining=seconds;
	ui->countdown=lv_timer_create(bootmenu_ui_tick,1000,ui);
	bootmenu_ui_update_countdown(ui);
}

static void bootmenu_ui_end_entries_wait(bootmenu_ui*ui){
	if(!ui->entries_wait)return;
	bootmenu_ui_cancel_countdown(ui);
	bootmenu_ui_start_countdown(ui,ui->timeout);
}

static void bootmenu_ui_entries_late(lv_timer_t*timer){
	bootmenu_ui_end_entries_wait(lv_timer_get_user_data(timer));
}

/* The disk that is to be started may take longer to be found than the countdown does. */
static void bootmenu_ui_begin_countdown(bootmenu_ui*ui){
	if(ui->wish.kind!=BOOTMENU_WISH_NONE&&ui->timeout>=0&&!ui->entries_loaded)
		ui->entries_wait=lv_timer_create(bootmenu_ui_entries_late,BOOTMENU_ENTRIES_WAIT_MS,ui);
	if(ui->entries_wait)bootmenu_ui_set_status(ui,_("Looking for the disk to start from..."));
	else bootmenu_ui_start_countdown(ui,ui->timeout);
}

static void bootmenu_ui_fallback_default(bootmenu_ui*ui,const char*requested){
	if(!ui->default_fallback_warned)aux_log(
		AUX_LOG_WARN,"bootmenu","default entry %s was not found; using %s",
		requested[0]?requested:"(empty)",BOOTMENU_ID_AUXILIARYOS
	);
	ui->default_fallback_warned=true;
	ui->default_id=BOOTMENU_ID_AUXILIARYOS;
}

static void bootmenu_ui_add_builtin(bootmenu_list*list){
	bootmenu_entry*entry=bootmenu_list_add(list);
	if(!entry)return;
	strlcpy(entry->id,BOOTMENU_ID_AUXILIARYOS,sizeof(entry->id));
	strlcpy(entry->title,N_("Enter AuxiliaryOS"),sizeof(entry->title));
	strlcpy(entry->detail,N_("Continue to the desktop"),sizeof(entry->detail));
	strlcpy(entry->backend,"AuxiliaryOS",sizeof(entry->backend));
	entry->action=BOOTMENU_ACTION_CONTINUE;
}

/* The logo from the same SVG the kernel's boot screen draws, so one can become the other. */
static void bootmenu_ui_add_logo(bootmenu_ui*ui,lv_obj_t*parent){
	int32_t side=aux_m3_dp(BOOTMENU_LOGO_DP);
	gui_image*image;
	if(side<=0||!(image=gui_icon_get("auxiliaryos-logo",(uint32_t)side)))return;
	ui->logo_image=image;
	ui->logo_source=(lv_image_dsc_t){
		.header={
			.magic=LV_IMAGE_HEADER_MAGIC,.cf=LV_COLOR_FORMAT_ARGB8888,
			.w=image->width,.h=image->height,.stride=(uint32_t)image->stride,
		},
		.data_size=(uint32_t)image->size,
		.data=(const uint8_t*)image->pixels,
	};
	ui->logo=lv_image_create(parent);
	lv_image_set_src(ui->logo,&ui->logo_source);
	/* A margin, not padding: the image is centred in the whole object, padding included. */
	lv_obj_set_style_margin_bottom(ui->logo,aux_m3_dp(16),0);
	lv_obj_remove_flag(ui->logo,LV_OBJ_FLAG_CLICKABLE);
}

static lv_obj_t*bootmenu_ui_column(lv_obj_t*parent){
	lv_obj_t*column=lv_obj_create(parent);
	lv_obj_remove_flag(column,LV_OBJ_FLAG_SCROLLABLE);
	lv_obj_set_flex_flow(column,LV_FLEX_FLOW_COLUMN);
	return column;
}

/*
 * At boot the menu is the whole screen: a headline over the entries, laid out
 * across its width. As an app it is a window with an app bar. Both end in the
 * status line and the button that boots the selected entry.
 */
static void bootmenu_ui_build(bootmenu_ui*ui){
	lv_obj_t*screen=ui->screen,*column,*footer,*text;
	int32_t edge;
	lv_display_t*display=lv_obj_get_display(screen);
	if(display){
		const char*id=ui->theme_pack[0]?ui->theme_pack:
			shell_prefs_theme_pack_default(ui->theme);
		aux_theme_pack*pack=aux_theme_pack_load(id);
		if(!pack&&strcmp(id,shell_prefs_theme_pack_default(ui->theme)))
			pack=aux_theme_pack_load(shell_prefs_theme_pack_default(ui->theme));
		if(pack)aux_m3_theme_init_pack(display,pack);
		else aux_m3_theme_init(display,ui->theme);
		aux_theme_pack_release(pack);
		aux_lv_fonts_apply(display);
	}
	/* The screen took its styles when it was made; give it the theme's. */
	lv_theme_apply(screen);
	lv_obj_remove_flag(screen,LV_OBJ_FLAG_SCROLLABLE);
	lv_obj_add_event_cb(screen,bootmenu_ui_interaction,LV_EVENT_PRESSED,ui);

	if(ui->app){
		lv_obj_set_flex_flow(screen,LV_FLEX_FLOW_COLUMN);
		(void)aux_m3_app_bar(screen,NULL,_("Boot Manager"));
		column=screen;
	}else{
		column=bootmenu_ui_column(screen);
		lv_obj_set_size(column,LV_PCT(100),LV_PCT(100));
		/* The whole width, with a margin that grows with the screen. */
		edge=(int32_t)ui->width/20;
		if(edge<aux_m3_dp(24))edge=aux_m3_dp(24);
		lv_obj_set_style_pad_hor(column,edge,0);
		lv_obj_set_style_pad_top(column,aux_m3_dp(48),0);
		lv_obj_set_style_pad_row(column,aux_m3_dp(8),0);
		lv_obj_remove_flag(column,LV_OBJ_FLAG_CLICKABLE);
		bootmenu_ui_add_logo(ui,column);
		(void)aux_m3_text(column,AUX_M3_TEXT_HEADLINE,_("Boot Menu"));
		text=aux_m3_text(column,AUX_M3_TEXT_BODY,_("Choose what to start"));
		aux_m3_text_set_variant(text);
		lv_obj_set_style_pad_bottom(text,aux_m3_dp(8),0);
	}

	ui->page=aux_m3_page(column);
	if(ui->app)lv_obj_set_style_pad_top(ui->page,aux_m3_dp(12),0);
	else lv_obj_set_style_pad_hor(ui->page,0,0);
	lv_obj_add_event_cb(ui->page,bootmenu_ui_interaction,LV_EVENT_PRESSED,ui);
	ui->entries=lv_obj_create(ui->page);
	lv_obj_set_size(ui->entries,LV_PCT(100),LV_SIZE_CONTENT);
	lv_obj_set_flex_flow(ui->entries,LV_FLEX_FLOW_ROW_WRAP);
	lv_obj_set_style_pad_all(ui->entries,0,0);
	lv_obj_set_style_pad_gap(ui->entries,aux_m3_dp(BOOTMENU_ENTRY_GAP_DP),0);
	lv_obj_remove_flag(ui->entries,LV_OBJ_FLAG_SCROLLABLE);
	lv_obj_remove_flag(ui->entries,LV_OBJ_FLAG_CLICKABLE);
	lv_obj_add_event_cb(ui->entries,bootmenu_ui_entries_resized,LV_EVENT_SIZE_CHANGED,ui);

	footer = bootmenu_ui_column(column);
	lv_obj_set_size(footer, LV_PCT(100), LV_SIZE_CONTENT);
	lv_obj_set_flex_flow(footer, LV_FLEX_FLOW_ROW);
	lv_obj_set_flex_align(footer, LV_FLEX_ALIGN_END,
			      LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
	if (ui->app) {
		const aux_m3_scheme *scheme = aux_m3_scheme_current();

		lv_obj_set_style_bg_color(footer, scheme->surface_container_low, 0);
		lv_obj_set_style_bg_opa(footer, LV_OPA_COVER, 0);
		lv_obj_set_style_border_color(footer, scheme->outline_variant, 0);
		lv_obj_set_style_border_width(footer, aux_m3_dp(1), 0);
		lv_obj_set_style_border_side(footer, LV_BORDER_SIDE_TOP, 0);
	}
	lv_obj_set_style_pad_hor(footer, aux_m3_dp(ui->app ? 16 : 0), 0);
	lv_obj_set_style_pad_ver(footer, aux_m3_dp(ui->app ? 10 : 16), 0);
	lv_obj_set_style_pad_column(footer, aux_m3_dp(12), 0);
	lv_obj_remove_flag(footer, LV_OBJ_FLAG_CLICKABLE);

	ui->status=aux_m3_text(footer,AUX_M3_TEXT_BODY_SMALL,"");
	aux_m3_text_set_variant(ui->status);
	lv_obj_set_flex_grow(ui->status,1);
	lv_label_set_long_mode(ui->status,LV_LABEL_LONG_DOT);
	lv_obj_add_flag(ui->status,LV_OBJ_FLAG_HIDDEN);

	ui->back_button=aux_m3_button(footer,AUX_M3_BUTTON_OUTLINED,NULL,_("Back"));
	lv_obj_add_flag(ui->back_button,LV_OBJ_FLAG_HIDDEN);
	lv_obj_add_event_cb(ui->back_button,bootmenu_ui_back,LV_EVENT_CLICKED,ui);
	lv_obj_add_event_cb(ui->back_button,bootmenu_ui_interaction,LV_EVENT_FOCUSED,ui);
	if(ui->group)lv_group_add_obj(ui->group,ui->back_button);
	ui->boot_button=aux_m3_button(footer,AUX_M3_BUTTON_FILLED,LV_SYMBOL_POWER,_("Boot"));
	/* Nothing to boot until bootmgrd lists the entries; bootmenu_ui_set_empty enables it then. */
	lv_obj_add_state(ui->boot_button,LV_STATE_DISABLED);
	if(ui->app){
		lv_obj_t*manage=aux_m3_button(footer,AUX_M3_BUTTON_OUTLINED,NULL,_("Manage"));
		lv_obj_add_event_cb(manage,bootmenu_ui_manage_clicked,LV_EVENT_CLICKED,ui);
	}
	lv_obj_add_event_cb(ui->boot_button,bootmenu_ui_boot_clicked,LV_EVENT_CLICKED,ui);
	lv_obj_add_event_cb(ui->boot_button,bootmenu_ui_interaction,LV_EVENT_FOCUSED,ui);
	lv_obj_add_event_cb(ui->boot_button,bootmenu_ui_interaction,LV_EVENT_PRESSED,ui);
}

static size_t bootmenu_ui_find(const bootmenu_ui*ui,const char*id){
	for(size_t index=0;id&&index<ui->list.count;index++)
		if(!strcmp(ui->list.entries[index].id,id))return index;
	return 0;
}

static bool bootmenu_ui_focused_card(const bootmenu_ui*ui){
	lv_obj_t*focused;
	if(!ui||!ui->group||(focused=lv_group_get_focused(ui->group))==NULL)return false;
	for(size_t index=0;index<ui->card_count;index++)
		if(ui->cards[index]==focused)return true;
	return false;
}

/*
 * bootmgrd found something new, or answered for the first time: the cards
 * are made again. Someone who picked an entry keeps it; until then the
 * default entry is selected as soon as it is there.
 */
static void bootmenu_ui_on_entries(int bus,int sub,const ipcbus_message*message,void*userdata){
	bootmenu_ui*ui=userdata;
	char selected[BOOTMENU_ID_MAX]="";
	bootmenu_list list={0};
	uint64_t generation=0;
	lv_obj_t*focused;
	bool focus_card;
	bool append=false;
	size_t old_count=ui->list.count;
	size_t index=0;
	char saved_boot_error[sizeof(ui->boot_error)];
	(void)bus,(void)sub;
	if(message->type!=IPCBUS_MSG_CHANGED||!ui->entries)return;
	strlcpy(saved_boot_error,ui->boot_error,sizeof(saved_boot_error));
	if(!ui->app)bootmenu_ui_add_builtin(&list);
	if(bootmenu_wire_read(message->value,&generation,&list)<0){
		char text[BOOTMENU_TEXT_MAX+128U];
		fprintf(stderr,"bootmenu: entries: %s\n",strerror(errno));
		snprintf(text,sizeof(text),_("Cannot read boot entries: %s"),strerror(errno));
		strlcpy(ui->entries_error,text,sizeof(ui->entries_error));
		bootmenu_ui_set_status(ui,text);
		bootmenu_list_clear(&list);
		return;
	}
	ui->entries_error[0]=0;
	if(ui->selected<ui->list.count)strlcpy(selected,ui->list.entries[ui->selected].id,sizeof(selected));
	focused=ui->group?lv_group_get_focused(ui->group):NULL;
	focus_card=bootmenu_ui_focused_card(ui);
	{
		bootmenu_view_policy merged={0};
		bootmenu_view_policy_merge(&merged,&ui->cli_policy,&(bootmenu_view_policy){
			.order=list.order[0]?list.order:NULL,
			.hidden=list.hidden[0]?list.hidden:NULL,
			.next_id=list.next_id[0]?list.next_id:NULL,
		});
		bootmenu_ui_policy_copy(&ui->policy,ui->policy_order,ui->policy_hidden,
			ui->policy_next_id,&merged);
	}
	bootmenu_settle_ids(&list,ui->policy_order,sizeof(ui->policy_order));
	bootmenu_settle_ids(&list,ui->policy_hidden,sizeof(ui->policy_hidden));
	bootmenu_settle_ids(&list,ui->policy_next_id,sizeof(ui->policy_next_id));
	if(ui->given&&(ui->default_id==ui->given||ui->default_id==ui->given_id)){
		strlcpy(ui->given_id,ui->given,sizeof(ui->given_id));
		bootmenu_settle_ids(&list,ui->given_id,sizeof(ui->given_id));
		ui->default_id=ui->given_id;
	}
	if(list.next_id[0]&&!ui->policy.next_cli)ui->policy.next_once=true;
	/* The disk it is on may turn up late, so every list is looked through until somebody chose. */
	if(!ui->app&&!ui->chosen&&ui->wish.kind!=BOOTMENU_WISH_NONE){
		bool many;
		const char*wished=bootmenu_wish_find(&ui->wish,&list,&many);
		if(wished){
			strlcpy(ui->wish_id,wished,sizeof(ui->wish_id));
			ui->default_id=ui->wish_id,ui->wish_missed=false;
		}else{
			if(ui->default_id==ui->wish_id)ui->default_id=BOOTMENU_ID_AUXILIARYOS;
			if(!ui->wish_missed)aux_log(AUX_LOG_WARN,"bootmenu","%s entry for %s; using %s for now",
				many?"more than one":"no",ui->wish.text,ui->default_id);
			ui->wish_missed=true;
		}
	}
	if(!ui->app&&!ui->chosen){
		const char*requested=ui->default_id?:BOOTMENU_ID_AUXILIARYOS;
		if(ui->policy.hidden&&bootmenu_policy_has(ui->policy.hidden,requested)){
			aux_log(AUX_LOG_WARN,"bootmenu","default entry %s is hidden; automatic boot disabled",
				requested);
			bootmenu_ui_cancel_countdown(ui);
			if(ui->automatic_boot_requested)ui->boot_requested=false;
			ui->automatic_boot_requested=false;
			ui->chosen=true;
		}
	}
	bootmenu_view_apply(&list,&ui->policy);
	if(old_count&&list.count>=old_count&&ui->card_count==old_count){
		append=true;
		for(size_t old=0;old<old_count;old++)
			if(memcmp(&ui->list.entries[old],&list.entries[old],sizeof(list.entries[old]))){
				append=false;
				break;
			}
	}
	if(!append)bootmenu_ui_clear_cards(ui);
	bootmenu_list_clear(&ui->list);
	ui->list=list;
	ui->generation=generation;
	if(bootmenu_ui_add_cards(ui,append?old_count:0)<0){
		fprintf(stderr,"bootmenu: cards: %s\n",strerror(errno));
		return;
	}
	if(ui->folder[0]){
		index=bootmenu_ui_find(ui,ui->folder);
		if(index>=ui->list.count||strcmp(ui->list.entries[index].id,ui->folder)||
		   ui->list.entries[index].action!=BOOTMENU_ACTION_FOLDER)ui->folder[0]=0;
	}
	bootmenu_ui_set_empty(ui,!ui->list.count);
	if(!ui->chosen&&ui->list.count)
		index=bootmenu_view_default_index(&ui->list,ui->default_id,&ui->policy);
	else index=ui->selected;
	/* Before the first list there was nothing to choose. */
	index=bootmenu_ui_folder(ui,ui->chosen?(old_count?selected:NULL):
		ui->list.count&&index<ui->list.count?ui->list.entries[index].id:ui->default_id,
		focus_card);
	if(focused&&(focused==ui->boot_button||focused==ui->back_button)){
		if(!lv_obj_has_flag(focused,LV_OBJ_FLAG_HIDDEN)){
			if(lv_group_get_focused(ui->group)!=focused){
				ui->focus_programmatic=true;
				lv_group_focus_obj(focused);
				ui->focus_programmatic=false;
			}
		}else{
			/* The focus goes to a card, which does not select it. */
			ui->focus_programmatic=true;
			for(size_t at=0;at<ui->list.count;at++)
				if(bootmenu_ui_visible(ui,index<ui->list.count?index:at)){
					lv_group_focus_obj(ui->cards[index<ui->list.count?index:at]);
					break;
				}
			ui->focus_programmatic=false;
			bootmenu_ui_mark_state(ui,index);
		}
	}
	ui->entries_loaded=true;
	bootmenu_ui_end_entries_wait(ui);
	if(ui->countdown)bootmenu_ui_update_countdown(ui);
	if(saved_boot_error[0]){
		strlcpy(ui->boot_error,saved_boot_error,sizeof(ui->boot_error));
		bootmenu_ui_set_status(ui,saved_boot_error);
	}
	aux_log(AUX_LOG_DEBUG,"bootmenu","%zu entries, generation %llu",ui->list.count,(unsigned long long)generation);
}

/* bootmgrd answered Boot: the image returned, or could not be started. */
static void bootmenu_ui_booted(int bus,int async,const ipcbus_message*message,void*userdata){
	bootmenu_ui*ui=userdata;
	char text[BOOTMENU_TEXT_MAX+128U];
	int error=message->error?message->error:message->status<0?-message->status:0;
	int64_t status=0;
	bool focus_card=bootmenu_ui_focused_card(ui);
	(void)bus,(void)async;
	ui->booting=false;
	if(ui->boot_button){
		bootmenu_ui_set_empty(ui,!ui->list.count);
		(void)bootmenu_ui_folder(ui,NULL,focus_card);
	}
	/* Someone cancelled the automatic start just before it. */
	if(message->status==-ECANCELED){
		ui->chosen=ui->autoboot_cancelled=true;
		bootmenu_ui_set_status(ui,NULL);
		return;
	}
	if(error){
		snprintf(text,sizeof(text),_("Cannot start %s: %s"),ui->booting_title,strerror(error));
		for(size_t at=0;at<ui->list.count;at++)
			if(!strcmp(ui->list.entries[at].id,ui->booting_id))ui->list.entries[at].bad=true;
		bootmenu_ui_request_fallback(ui);
	}
	else if(ipcbus_view_int(ipcbus_view_get(message->value,"status"),&status)&&status)
		snprintf(text,sizeof(text),_("%s returned an error"),ui->booting_title);
	else{
		snprintf(text,sizeof(text),_("%s returned"),ui->booting_title);
		bootmenu_ui_request_fallback(ui);
	}
	if(ui->one_shot_error[0]){
		char detail[sizeof(text)];
		strlcpy(detail,text,sizeof(detail));
		snprintf(text,sizeof(text),_("%s; %s"),detail,ui->one_shot_error);
	}
	bootmenu_ui_set_status(ui,text);
	strlcpy(ui->boot_error,text,sizeof(ui->boot_error));
}

/* bootmgrd starts the image; the menu keeps drawing until it answers, if the image returns. */
static void bootmenu_ui_start_efi(bootmenu_ui*ui,const bootmenu_entry*entry,bool automatic){
	char text[BOOTMENU_TEXT_MAX+128U];
	ipcbus_writer writer;
	int bus=gui_bus(),r=-1,saved=errno;
	ui->boot_error[0]=0;
	if(ui->one_shot_error[0])snprintf(text,sizeof(text),_("Starting %s...; %s"),
		entry->title,ui->one_shot_error);
	else snprintf(text,sizeof(text),_("Starting %s..."),entry->title);
	bootmenu_ui_set_status(ui,text);
	strlcpy(ui->booting_title,entry->title,sizeof(ui->booting_title));
	strlcpy(ui->booting_id,entry->id,sizeof(ui->booting_id));
	fprintf(stderr,"bootmenu: boot %s\n",entry->id);
	if(bus>=0){
		ipcbus_writer_init(&writer,NULL,0);
		ipcbus_write_map_begin(&writer);
		ipcbus_write_key(&writer,"id");
		ipcbus_write_string(&writer,entry->id);
		/* Refused if someone cancelled it since the menu last looked. */
		ipcbus_write_key(&writer,"automatic");
		ipcbus_write_bool(&writer,automatic);
		ipcbus_write_map_end(&writer);
		/* The image runs for as long as it likes before it returns, if it ever does. */
		ipcbus_set_timeout(bus,-1);
		r=ipcbus_call_method_async_writer(bus,BOOTMGR_BUS_PATH,"Boot",&writer,0,bootmenu_ui_booted,ui);
		saved=errno;
		ipcbus_set_timeout(bus,0);
		ipcbus_writer_fini(&writer);
	}else saved=errno;
	if(r<0){
		if(ui->one_shot_error[0])snprintf(text,sizeof(text),_("Cannot start %s: %s; %s"),
			entry->title,strerror(saved),ui->one_shot_error);
		else snprintf(text,sizeof(text),_("Cannot start %s: %s"),entry->title,strerror(saved));
		bootmenu_ui_set_status(ui,text);
		strlcpy(ui->boot_error,text,sizeof(ui->boot_error));
		return;
	}
	ui->booting=true;
	lv_obj_add_state(ui->boot_button,LV_STATE_DISABLED);
}

/* Arm a one-shot firmware choice only after a valid entry is selected. */
static void bootmenu_ui_write_one_shot(bootmenu_ui*ui,const bootmenu_entry*entry){
	ipcbus_writer writer;
	ipcbus_result result={0};
	int bus=gui_bus(),r=-1,status=0,saved=0;
	if(ui->next_consumed||!ui->policy.next_once||!ui->policy.next_id||!entry||
	   strcmp(entry->id,ui->policy.next_id)||entry->action!=BOOTMENU_ACTION_EFI)return;
	if(bus<0){
		saved=errno?errno:EIO;
		goto failed;
	}
	ipcbus_writer_init(&writer,NULL,0);
	ipcbus_write_map_begin(&writer);
	ipcbus_write_key(&writer,"id");
	ipcbus_write_string(&writer,entry->id);
	ipcbus_write_map_end(&writer);
	ipcbus_set_timeout(bus,5000);
	if(writer.error)r=-writer.error,saved=writer.error;
	else r=ipcbus_call_method_writer(bus,BOOTMGR_BUS_PATH,"SetNextBoot",&writer,&result),saved=errno;
	ipcbus_set_timeout(bus,0);
	if(r<0){
		saved=saved?saved:EIO;
		goto finish;
	}
	status=result.status;
	if(result.status<0){
		saved=(int)-result.status;
		goto finish;
	}
	goto finish;
failed:
	status=-saved;
finish:
	if(bus>=0)ipcbus_result_release(bus,&result);
	if(bus>=0)ipcbus_writer_fini(&writer);
	if(r>=0)bootmenu_view_finish_one_shot(&ui->policy,status);
	if(r>=0&&!status){
		ui->next_consumed=true;
		ui->cli_next_id[0]=0;
		ui->cli_policy.next_id=NULL;
		ui->cli_policy.next_once=false;
		return;
	}
	{
		char text[BOOTMENU_TEXT_MAX+128U];
		snprintf(text,sizeof(text),_("Cannot set next boot: %s"),strerror(saved?saved:EIO));
		strlcpy(ui->one_shot_error,text,sizeof(ui->one_shot_error));
		fprintf(stderr,"bootmenu: %s\n",text);
	}
}

static void bootmenu_ui_on_shown(int bus,int sub,const ipcbus_message*message,void*userdata){
	bootmenu_ui*ui=userdata;
	int64_t shown=0;
	(void)bus,(void)sub;
	if(message->type==IPCBUS_MSG_CHANGED&&ipcbus_view_int(message->value,&shown)&&shown){
		ui->desktop_shown=true;
		gui_window_interrupt();
		if(ui->continue_timeout){
			lv_timer_delete(ui->continue_timeout);
			ui->continue_timeout=NULL;
		}
	}
}

static void bootmenu_ui_continue_timeout(lv_timer_t*timer){
	bootmenu_ui*ui=lv_timer_get_user_data(timer);
	if(ui->continue_timeout==timer)ui->continue_timeout=NULL;
	lv_timer_delete(timer);
	if(ui->continuing&&!ui->desktop_shown)ui->desktop_shown=true;
	gui_window_interrupt();
}

static void bootmenu_ui_start_continue_timeout(bootmenu_ui*ui){
	if(ui->continue_timeout)lv_timer_delete(ui->continue_timeout);
	ui->continue_timeout=lv_timer_create(
		bootmenu_ui_continue_timeout,BOOTMENU_CONTINUE_TIMEOUT_MS,ui
	);
	if(!ui->continue_timeout)ui->desktop_shown=true;
}

/*
 * The boot-time menu stays on the screen while the desktop gets ready
 * under it, and goes once the session says a shell shows: the screen goes
 * from one to the other without an empty frame. Without a session to ask,
 * it goes at once, as the desktop then starts only after it.
 */
static void bootmenu_ui_continue(bootmenu_ui*ui){
	ui->booting=true;
	if(!ui->app&&(ui->shown_watch=gui_session_watch_shown(bootmenu_ui_on_shown,ui))>=0&&gui_session_continue()==0){
		ui->continuing=true;
		bootmenu_ui_start_continue_timeout(ui);
		return;
	}
	ui->running=false;
}

static void bootmenu_ui_boot(bootmenu_ui*ui){
	const bootmenu_entry*entry;
	const bool automatic=ui->automatic_boot_requested;
	ui->boot_requested=false,ui->automatic_boot_requested=false;
	if(ui->booting||ui->selected>=ui->list.count)return;
	bootmenu_ui_cancel_countdown(ui);
	if(!ui->app){
		const char*requested=ui->default_id?:BOOTMENU_ID_AUXILIARYOS;
		if(ui->policy.next_once&&ui->policy.next_id)
			for(size_t at=0;at<ui->list.count;at++)
				if(!ui->list.entries[at].bad&&
				   !strcmp(ui->list.entries[at].id,ui->policy.next_id)){
					requested=ui->policy.next_id;
					break;
				}
		const char*resolved=bootmenu_resolve_default(&ui->list,requested,true);
		if(!ui->chosen&&resolved&&strcmp(resolved,requested)){
			bootmenu_ui_fallback_default(ui,requested);
			ui->boot_requested=false;
			(void)bootmenu_ui_folder(ui,ui->default_id,true);
			ui->countdown_armed=false;
			bootmenu_ui_start_countdown(ui,ui->timeout);
			return;
		}
	}
	entry=&ui->list.entries[ui->selected];
	if(strcmp(entry->parent,ui->folder)||
	   (ui->cards[ui->selected]&&lv_obj_has_flag(ui->cards[ui->selected],LV_OBJ_FLAG_HIDDEN)))
		return;
	if(entry->action==BOOTMENU_ACTION_FOLDER){
		strlcpy(ui->folder,entry->id,sizeof(ui->folder));
		(void)bootmenu_ui_folder(ui,NULL,true);
		return;
	}
	ui->one_shot_error[0]=0;
	bootmenu_ui_write_one_shot(ui,entry);
	if(entry->action==BOOTMENU_ACTION_CONTINUE){
		bootmenu_ui_continue(ui);
		return;
	}
	bootmenu_ui_start_efi(ui,entry,automatic);
}

static void bootmenu_ui_fallback(bootmenu_ui*ui){
	size_t next;
	ui->fallback_requested=false;
	if(!ui->list.count||ui->selected>=ui->list.count)return;
	if(bootmenu_view_fallback(&ui->list,ui->selected,&next)){
			bootmenu_ui_mark(ui,next,true);
		ui->chosen=true;
		return;
	}
	if(ui->list.entries[ui->selected].bad)
		bootmenu_ui_select_error(ui,ui->list.entries[ui->selected].title);
}

/* Everything but the logo, from hidden (0) to shown (255), over a screen going from black to the theme's surface. */
static void bootmenu_ui_reveal(bootmenu_ui*ui,lv_obj_t*column,lv_color_t surface,uint8_t amount){
	uint32_t count=lv_obj_get_child_count(column);
	lv_obj_set_style_bg_color(ui->screen,lv_color_mix(surface,lv_color_black(),amount),0);
	for(uint32_t index=0;index<count;index++){
		lv_obj_t*child=lv_obj_get_child(column,(int32_t)index);
		if(child!=ui->logo)lv_obj_set_style_opa(child,amount,0);
	}
}

/*
 * The kernel's logo comes to rest where this menu draws its own; the menu's
 * first frame is that very picture, black but for the logo, and the rest of
 * the menu fades in around it. The window stays opaque: fading the window
 * itself makes the compositor blend the whole screen for every step.
 */
/* The app, painted, is shown by the manager with its frame; without one it shows itself. */
static void bootmenu_ui_show_app(bootmenu_ui*ui){
	char path[GUI_WINDOW_PATH_MAX];
	if(gui_wm_client_path(ui->output,path,sizeof(path))==0&&
		gui_wm_client_show(path,aux_lv_window_id(ui->window))==0)return;
	(void)gui_window_client_set_visible(aux_lv_window_client(ui->window),true,1);
}

/* Before the window's first frame: everything but the logo hidden, so that frame is the kernel's picture. */
static void bootmenu_ui_hide_for_reveal(bootmenu_ui*ui){
	lv_obj_t*column=ui->logo?lv_obj_get_parent(ui->logo):NULL;
	ui->surface=lv_obj_get_style_bg_color(ui->screen,0);
	if(column)bootmenu_ui_reveal(ui,column,ui->surface,LV_OPA_TRANSP);
}

static void bootmenu_ui_take_screen(bootmenu_ui*ui){
	gui_window_client*client=aux_lv_window_client(ui->window);
	lv_obj_t*column=ui->logo?lv_obj_get_parent(ui->logo):NULL;
	lv_color_t surface=ui->surface;
	int64_t x=0,y=0;
	uint32_t size=0;
	if(column){
		lv_area_t at;
		lv_obj_update_layout(ui->screen);
		lv_obj_get_coords(ui->logo,&at);
		x=at.x1,y=at.y1,size=(uint32_t)lv_area_get_width(&at);
		(void)aux_lv_window_poll(ui->window,0);
	}
	(void)gui_window_client_boot_logo(client,WINDOW_BOOT_LOGO_EXIT,x,y,size);
	(void)gui_window_client_set_visible(client,true,1);
	for(unsigned step=1;column&&step<=BOOTMENU_FADE_STEPS;step++){
		if(aux_lv_window_poll(ui->window,BOOTMENU_FADE_STEP_MS)<0)break;
		bootmenu_ui_reveal(ui,column,surface,(uint8_t)(255U*step/BOOTMENU_FADE_STEPS));
	}
	(void)aux_lv_window_poll(ui->window,0);
	(void)gui_window_client_boot_logo(client,WINDOW_BOOT_LOGO_DONE,0,0,0);
}

int bootmenu_ui_run(bootmenu_ui*ui){
	struct aux_lv_window_create options;
	int bus,wait;
	if(!ui){errno=EINVAL;return -1;}
	/* Without it nothing ends a wait, so the loop looks at what was asked for now and then. */
	wait=gui_window_interrupt_open()<0?BOOTMENU_FADE_STEP_MS:-1;
	/* The kernel shows the wordmark while the menu gets ready. */
	if(!ui->app)(void)gui_window_output_boot_logo(ui->output,WINDOW_BOOT_LOGO_REVEAL,0,0,0);
	/*
	 * The manager keeps the boot-time menu above everything by its title, so
	 * the app's window goes by another name and is framed like any app.
	 */
	options=(struct aux_lv_window_create){
		.output=ui->output,
		.x=ui->x,
		.y=ui->y,
		.width=ui->width,
		.height=ui->height,
		.dpi=ui->dpi,
		.title=ui->app?_("Boot Manager"):"Boot Menu",
		.application="bootmenu",
		/* The manager knows the boot-time menu by root's ownership, or else by the granted role. */
		.role=ui->app||!geteuid()?WINDOW_ROLE_NONE:WINDOW_ROLE_SHELL,
		.decorated=ui->app,
		.disable_cursor=ui->app,
		.map_volume_keys=true,
		/* At boot the window shows itself, faded in once painted; the app is shown with its frame. */
		.start_hidden=true,
		.event_observer = bootmenu_ui_observe,
		.event_opaque = ui,
	};
	if(!(ui->window=aux_lv_window_create(&options)))return -1;
	aux_lv_window_become_default(ui->window);
	ui->group=lv_group_get_default();
	ui->screen=(lv_obj_t*)aux_lv_window_screen(ui->window);
	(void)aux_lv_fonts_init();
	bootmenu_ui_build(ui);
	/* An app runs inside AuxiliaryOS already; only the boot-time menu offers to stay. */
	if(!ui->app)bootmenu_ui_add_builtin(&ui->list);
	if(bootmenu_ui_add_cards(ui,0)<0)goto fail;
	bootmenu_ui_mark(ui,0,true);
	if(!ui->app)bootmenu_ui_begin_countdown(ui);
	if(!ui->app)bootmenu_ui_hide_for_reveal(ui);
	if(aux_lv_window_poll(ui->window,0)<0)goto fail;
	if(!ui->app)bootmenu_ui_take_screen(ui);
	else bootmenu_ui_show_app(ui);
	aux_lv_window_set_refresh(ui->window, true);
	/* bootmgrd's entries come with the next poll, and again each time disks come or go. */
	if((bus=gui_bus())<0||(ui->entries_watch=ipcbus_watch_property(
		bus,BOOTMGR_BUS_PATH,BOOTMGR_ENTRIES,bootmenu_ui_on_entries,ui
	))<0){
		char text[BOOTMENU_TEXT_MAX+128U];
		fprintf(stderr,"bootmenu: watch %s: %s\n",BOOTMGR_BUS_PATH,strerror(errno));
		snprintf(text,sizeof(text),_("Cannot watch boot entries: %s"),strerror(errno));
		strlcpy(ui->entries_error,text,sizeof(ui->entries_error));
		bootmenu_ui_set_status(ui,text);
	}
	ui->running=true;
	/* Input, window events and timers are served inside the wait; a request ends it. */
	while(ui->running){
		gui_window_interrupt_clear();
		if(ui->boot_requested)bootmenu_ui_boot(ui);
		if(ui->fallback_requested)bootmenu_ui_fallback(ui);
		/* A one-shot timer releases the screen if the shell never appears. */
		if(ui->continuing&&ui->desktop_shown&&!ui->transitioning&&!ui->transition_done)
			bootmenu_ui_start_handoff(ui);
		if(!ui->running||(ui->continuing&&ui->transition_done))break;
		if(aux_lv_window_poll(ui->window,wait)<0){
			/* Closing the app's frame answers ENODEV until the destroyed event is read. */
			if(ui->app&&errno==ENODEV)break;
			goto fail;
		}
		if(!aux_lv_window_alive(ui->window))break;
	}
	bootmenu_ui_cancel_countdown(ui);
	if(ui->continue_timeout){
		lv_timer_delete(ui->continue_timeout);
		ui->continue_timeout=NULL;
	}
	aux_lv_window_destroy(ui->window);
	ui->window=NULL;
	return 0;
fail:
	{
		int saved=errno;
		bootmenu_ui_cancel_countdown(ui);
		if(ui->continue_timeout){
			lv_timer_delete(ui->continue_timeout);
			ui->continue_timeout=NULL;
		}
		aux_lv_window_destroy(ui->window);
		ui->window=NULL;
		errno=saved;
	}
	return -1;
}

void bootmenu_ui_destroy(bootmenu_ui*ui){
	if(!ui)return;
	bootmenu_ui_cancel_countdown(ui);
	if(ui->continue_timeout){
		lv_timer_delete(ui->continue_timeout);
		ui->continue_timeout=NULL;
	}
	if(ui->entries_watch>=0)(void)ipcbus_close(ui->entries_watch);
	if(ui->shown_watch>=0)(void)ipcbus_close(ui->shown_watch);
	free(ui->cards);
	if(ui->logo_image)gui_image_put(ui->logo_image);
	for(size_t index=0;index<ui->icon_count;index++)
		if(ui->icons[index].image)gui_image_put(ui->icons[index].image);
	bootmenu_list_clear(&ui->list);
	memset(ui,0,sizeof(*ui));
}
