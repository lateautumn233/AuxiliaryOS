/* SPDX-License-Identifier: LGPL-3.0-or-later */

#include"mount-manager-private.h"
#include<gui/i18n.h>
#include<gui/lvgl-app-host.h>
#include<errno.h>
#include<fcntl.h>
#include<unistd.h>
#include<linux/aux-fbe.h>
#include<linux/input-event-codes.h>
#include<stdint.h>
#include<stdio.h>
#include<stdlib.h>
#include<string.h>

static const struct toolbox_mount_info*mount_manager_selected_entry(
	mount_manager_ui*ui
){
	if(!ui||ui->selected>=ui->model.count)return NULL;
	return &ui->model.entries[ui->selected];
}

static void mount_manager_set_status(mount_manager_ui*ui,const char*text){
	if(ui->status)lv_label_set_text(ui->status,text);
}

static void mount_manager_clear_rows(mount_manager_ui*ui){
	if(ui->list)lv_obj_clean(ui->list);
	free(ui->items);
	ui->items=NULL,ui->item_count=0,ui->item_capacity=0,ui->selected=MOUNT_MANAGER_SELECTED_NONE;
}

static void mount_manager_select(mount_manager_ui*ui,size_t entry_index){
	ui->selected=entry_index;
	size_t visible=0;
	for(size_t index=0;index<ui->model.count;index++){
		if(!mount_manager_entry_visible(&ui->model.entries[index],ui->model.show_all))
			continue;
		if(visible<ui->item_count&&ui->items[visible])
			aux_m3_list_item_set_selected(ui->items[visible],index==entry_index);
		visible++;
	}
}

static void mount_manager_row_clicked(lv_event_t*event){
	mount_manager_ui*ui=lv_event_get_user_data(event);
	uintptr_t encoded=(uintptr_t)lv_obj_get_user_data(lv_event_get_target(event));
	if(encoded)mount_manager_select(ui,(size_t)encoded-1U);
}

static void mount_manager_build_rows(mount_manager_ui*ui){
	size_t visible=mount_manager_visible_count(&ui->model);
	mount_manager_clear_rows(ui);
	if(!visible){
		mount_manager_set_status(ui,_("No mount points found"));
		aux_m3_list_item(ui->list,LV_SYMBOL_LIST,_("No mount points found"),NULL);
		return;
	}
	if(visible>ui->item_capacity){
		lv_obj_t**items=realloc(ui->items,visible*sizeof(*items));
		if(!items){mount_manager_set_status(ui,strerror(ENOMEM));return;}
		ui->items=items,ui->item_capacity=visible;
	}
	for(size_t index=0;index<ui->model.count;index++){
		const struct toolbox_mount_info*entry=&ui->model.entries[index];
		char supporting[TOOLBOX_MOUNT_SOURCE_MAX+TOOLBOX_MOUNT_TYPE_MAX+16U];
		lv_obj_t*item;
		if(!mount_manager_entry_visible(entry,ui->model.show_all))continue;
		snprintf(supporting,sizeof(supporting),"%s  ·  %s%s",
			entry->source,entry->filesystemtype,
			entry->flags&MS_RDONLY?"  ·  ro":"");
		item=aux_m3_list_item(ui->list,LV_SYMBOL_DRIVE,entry->target,supporting);
		if(!item)continue;
		lv_obj_set_user_data(item,(void*)(uintptr_t)(index+1U));
		lv_obj_add_event_cb(item,mount_manager_row_clicked,LV_EVENT_CLICKED,ui);
		ui->items[ui->item_count++]=item;
	}
	{
		char summary[64];
		snprintf(summary,sizeof(summary),_("%zu mount points"),visible);
		mount_manager_set_status(ui,summary);
	}
}

static void mount_manager_reload(mount_manager_ui*ui){
	bool show_all=ui->model.show_all;
	if(mount_manager_model_load(&ui->model,show_all)<0){
		char text[128];
		snprintf(text,sizeof(text),_("Read mount table failed: %s"),strerror(errno));
		mount_manager_clear_rows(ui);
		mount_manager_set_status(ui,text);
		return;
	}
	mount_manager_build_rows(ui);
}

static int ce_open(void);

static bool ce_refresh(mount_manager_ui*ui){
	int fd=ce_open();
	if(fd<0)lv_obj_add_flag(ui->unlock,LV_OBJ_FLAG_HIDDEN);
	else{
		close(fd);
		lv_obj_remove_flag(ui->unlock,LV_OBJ_FLAG_HIDDEN);
	}
	return fd>=0;
}

static void mount_manager_refresh_clicked(lv_event_t*event){
	mount_manager_ui*ui=lv_event_get_user_data(event);
	mount_manager_reload(ui);
	ce_refresh(ui);
}

static void mount_manager_show_all_changed(lv_event_t*event){
	mount_manager_ui*ui=lv_event_get_user_data(event);
	ui->model.show_all=lv_obj_has_state(ui->show_all,LV_STATE_CHECKED);
	mount_manager_reload(ui);
}

static void mount_manager_dialog_close(mount_manager_ui*ui){
	if(!ui->dialog)return;
	if(ui->pin)lv_textarea_wipe_password(ui->pin);
	aux_m3_dialog_close(ui->dialog);
	ui->dialog=NULL,ui->dialog_error=NULL;
	ui->source=NULL,ui->target=NULL,ui->type=NULL,ui->options=NULL;
}

static void mount_manager_cancel(lv_event_t*event){
	mount_manager_dialog_close(lv_event_get_user_data(event));
}

static void mount_manager_set_dialog_error(mount_manager_ui*ui,const char*text){
	if(ui->dialog_error)lv_label_set_text(ui->dialog_error,text);
}

static void ce_dialog_deleted(lv_event_t*event){
	mount_manager_ui*ui=lv_event_get_user_data(event);
	if(lv_event_get_target(event)!=ui->dialog)return;
	if(ui->ce_fd>=0)close(ui->ce_fd);
	ui->ce_fd=-1;
	ui->pin=NULL;
	ui->dialog=NULL;
	ui->dialog_error=NULL;
	aux_lv_window*window=aux_lv_window_for_display(lv_obj_get_display(lv_event_get_target(event)));
	if(window)(void)aux_lv_window_set_secure_input(window,false);
}

static void ce_submit(lv_event_t*event){
	mount_manager_ui*ui=lv_event_get_user_data(event);
	if(!ui->pin||ui->ce_fd<0)return;
	aux_fbe_pin request={0};
	strlcpy(request.digits,lv_textarea_get_text(ui->pin),sizeof(request.digits));
	lv_textarea_wipe_password(ui->pin);
	int error=0;
	if(!request.digits[0])error=EINVAL;
	else if(ioctl(ui->ce_fd,AUX_FBE_UNLOCK,&request)<0)error=errno;
	explicit_bzero(&request,sizeof(request));
	if(error&&error!=EALREADY){
		mount_manager_set_dialog_error(ui,error==EACCES?
			_("PIN not accepted. Wait before retrying."):strerror(error));
		return;
	}
	mount_manager_dialog_close(ui);
	lv_obj_add_flag(ui->unlock,LV_OBJ_FLAG_HIDDEN);
	mount_manager_set_status(ui,_("Android data unlocked (read-only)"));
}

static int ce_open(void){
	int fd=open(AUX_FBE_ROOT,O_RDONLY|O_DIRECTORY|O_NOFOLLOW|O_CLOEXEC);
	if(fd<0)return -1;
	int state=ioctl(fd,AUX_FBE_STATUS,(uintptr_t)0);
	if(state==0)return fd;
	int error=state<0?errno:EALREADY;
	close(fd);
	errno=error;
	return -1;
}

static void ce_dialog(mount_manager_ui*ui){
	if(ui->dialog)return;
	int fd=ce_open();
	if(fd<0){mount_manager_set_status(ui,strerror(errno));return;}
	aux_lv_window*window=aux_lv_window_for_display(lv_obj_get_display(ui->screen));
	if(!window||aux_lv_window_set_secure_input(window,true)<0){
		close(fd);
		mount_manager_set_status(ui,_("Secure input unavailable"));
		return;
	}
	ui->ce_fd=fd;
	ui->dialog=aux_m3_dialog(NULL,_("Unlock Android data"),NULL);
	lv_obj_add_event_cb(ui->dialog,ce_dialog_deleted,LV_EVENT_DELETE,ui);
	lv_obj_set_height(ui->dialog,LV_MIN(aux_m3_dp(470),lv_obj_get_height(ui->screen)*9/10));
	lv_obj_center(ui->dialog);
	lv_obj_t*body=lv_msgbox_get_content(ui->dialog);
	lv_obj_t*field=aux_m3_text_field(body,_("Android lock screen PIN"),"");
	ui->pin=aux_m3_text_field_input(field);
	lv_textarea_set_password_mode(ui->pin,true);
	lv_textarea_set_password_show_time(ui->pin,0);
	lv_textarea_set_accepted_chars(ui->pin,"0123456789");
	lv_textarea_set_max_length(ui->pin,sizeof(((aux_fbe_pin*)0)->digits)-1U);
	lv_obj_add_event_cb(ui->pin,ce_submit,LV_EVENT_READY,ui);
	lv_obj_add_event_cb(ui->pin,mount_manager_cancel,LV_EVENT_CANCEL,ui);
	ui->dialog_error=aux_m3_text(body,AUX_M3_TEXT_BODY_SMALL,"");
	lv_obj_set_style_text_color(ui->dialog_error,aux_m3_scheme_current()->error,0);
	lv_obj_t*keyboard=lv_keyboard_create(body);
	lv_keyboard_set_mode(keyboard,LV_KEYBOARD_MODE_NUMBER);
	lv_keyboard_set_textarea(keyboard,ui->pin);
	lv_obj_set_size(keyboard,lv_pct(100),aux_m3_dp(186));
	lv_group_remove_obj(keyboard);
	lv_obj_t*button=aux_m3_dialog_action(ui->dialog,_("Cancel"));
	lv_obj_add_event_cb(button,mount_manager_cancel,LV_EVENT_CLICKED,ui);
	button=aux_m3_dialog_action(ui->dialog,_("Unlock"));
	lv_obj_add_event_cb(button,ce_submit,LV_EVENT_CLICKED,ui);
	lv_group_focus_obj(ui->pin);
}

static void ce_clicked(lv_event_t*event){
	ce_dialog(lv_event_get_user_data(event));
}

static const char*mount_manager_ramdisk_error(int error){
	switch(error){
	case EFBIG:return _("Size exceeds half of the device memory");
	case ENOSPC:return _("Too many RAM disks are already mounted");
	case EACCES:return _("Target must be under /mnt, /media or your home");
	case EBUSY:return _("Target is already a mount point");
	case ELOOP:return _("Target path contains a symbolic link");
	case ENOTDIR:return _("Target path is not a directory");
	default:return strerror(error);
	}
}

static void mount_manager_apply(lv_event_t*event){
	mount_manager_ui*ui=lv_event_get_user_data(event);
	const char*source=ui->source?lv_textarea_get_text(ui->source):NULL;
	const char*target=ui->target?lv_textarea_get_text(ui->target):NULL;
	const char*type=ui->type?lv_dropdown_get_text(ui->type):NULL;
	const char*options=ui->options?lv_textarea_get_text(ui->options):NULL;
	if(mount_manager_validate(source,target,type)<0){
		mount_manager_set_dialog_error(ui,_("Enter a device and an absolute target"));
		return;
	}
	if(mount_manager_mount(source,target,type,options)<0){
		mount_manager_set_dialog_error(ui,strerror(errno));
		return;
	}
	mount_manager_dialog_close(ui);
	mount_manager_reload(ui);
	mount_manager_set_status(ui,_("Mounted"));
}

static void mount_manager_mount_dialog(
	mount_manager_ui*ui,const char*source
){
	char(*filesystems)[MOUNT_MANAGER_FILESYSTEM_MAX];
	char*list;
	lv_obj_t*field,*button,*label;
	size_t used=0;
	int count=0;
	if(ui->dialog)return;
	filesystems=malloc(
		MOUNT_MANAGER_FILESYSTEM_MAX*MOUNT_MANAGER_FILESYSTEM_MAX
	);
	list=malloc(MOUNT_MANAGER_FILESYSTEM_MAX*MOUNT_MANAGER_FILESYSTEM_MAX);
	if(!filesystems||!list){
		free(filesystems),free(list);
		mount_manager_set_status(ui,strerror(ENOMEM));
		return;
	}
	ui->dialog=aux_m3_dialog(ui->screen,_("Add mount"),NULL);
	field=aux_m3_text_field(ui->dialog,_("Device"),"/dev/…");
	ui->source=aux_m3_text_field_input(field);
	lv_textarea_set_text(ui->source,source?source:"");
	field=aux_m3_text_field(ui->dialog,_("Target"),"/mnt");
	ui->target=aux_m3_text_field_input(field);
	lv_textarea_set_text(ui->target,"/mnt");
	label=aux_m3_text(ui->dialog,AUX_M3_TEXT_BODY_SMALL,_("Filesystem type"));
	aux_m3_text_set_variant(label);
	ui->type=lv_dropdown_create(ui->dialog);
	if(filesystems)count=mount_manager_filesystems(
		"/proc/filesystems",filesystems,MOUNT_MANAGER_FILESYSTEM_MAX
	);
	list[0]=0;
	for(int index=0;index<count;index++){
		int written=snprintf(
			list+used,sizeof(list)-used,"%s%s",used?"\n":"",filesystems[index]
		);
		if(written<0||(size_t)written>=sizeof(list)-used)break;
		used+=(size_t)written;
	}
	lv_dropdown_set_options(ui->type,count?list:"ext4");
	for(int index=0;index<count;index++)
		if(!strcmp(filesystems[index],"ext4")){
			lv_dropdown_set_selected(ui->type,(uint32_t)index);
			break;
		}
	lv_obj_set_width(ui->type,LV_PCT(100));
	(void)aux_lv_set_accessible_name(ui->type,_("Filesystem type"));
	free(filesystems),free(list);
	field=aux_m3_text_field(ui->dialog,_("Options"),"rw,noatime");
	ui->options=aux_m3_text_field_input(field);
	lv_textarea_set_text(ui->options,"rw,noatime");
	ui->dialog_error=aux_m3_text(ui->dialog,AUX_M3_TEXT_BODY_SMALL,"");
	lv_obj_set_style_text_color(ui->dialog_error,aux_m3_scheme_current()->error,0);
	button=aux_m3_dialog_action(ui->dialog,_("Cancel"));
	lv_obj_add_event_cb(button,mount_manager_cancel,LV_EVENT_CLICKED,ui);
	button=aux_m3_dialog_action(ui->dialog,_("Mount"));
	lv_obj_add_event_cb(button,mount_manager_apply,LV_EVENT_CLICKED,ui);
}

static void mount_manager_mount_clicked(lv_event_t*event){
	mount_manager_ui*ui=lv_event_get_user_data(event);
	if(ui->dialog)return;
	mount_manager_mount_dialog(ui,NULL);
}

static void mount_manager_unmount_apply(lv_event_t*event){
	mount_manager_ui*ui=lv_event_get_user_data(event);
	const struct toolbox_mount_info*entry=mount_manager_selected_entry(ui);
	if(!entry){
		mount_manager_dialog_close(ui);
		mount_manager_set_status(ui,_("Select a mount point"));
		return;
	}
	if(mount_manager_unmount(entry->target)<0){
		mount_manager_set_dialog_error(ui,strerror(errno));
		return;
	}
	mount_manager_dialog_close(ui);
	mount_manager_reload(ui);
	mount_manager_set_status(ui,_("Unmounted"));
}

static void mount_manager_unmount_clicked(lv_event_t*event){
	mount_manager_ui*ui=lv_event_get_user_data(event);
	const struct toolbox_mount_info*entry=mount_manager_selected_entry(ui);
	lv_obj_t*button;
	if(ui->dialog)return;
	if(!entry){
		mount_manager_set_status(ui,_("Select a mount point"));
		return;
	}
	ui->dialog=aux_m3_dialog(ui->screen,_("Unmount"),entry->target);
	ui->dialog_error=aux_m3_text(ui->dialog,AUX_M3_TEXT_BODY_SMALL,"");
	lv_obj_set_style_text_color(ui->dialog_error,aux_m3_scheme_current()->error,0);
	button=aux_m3_dialog_action(ui->dialog,_("Cancel"));
	lv_obj_add_event_cb(button,mount_manager_cancel,LV_EVENT_CLICKED,ui);
	button=aux_m3_dialog_action(ui->dialog,_("Unmount"));
	lv_obj_add_event_cb(button,mount_manager_unmount_apply,LV_EVENT_CLICKED,ui);
}

static void mount_manager_ramdisk_apply(lv_event_t*event){
	mount_manager_ui*ui=lv_event_get_user_data(event);
	const char*target=ui->target?lv_textarea_get_text(ui->target):NULL;
	const char*size=ui->options?lv_textarea_get_text(ui->options):NULL;
	int error=mount_manager_ramdisk(target,size)<0?errno:0;
	if(error){
		mount_manager_set_dialog_error(ui,mount_manager_ramdisk_error(error));
		return;
	}
	mount_manager_dialog_close(ui);
	mount_manager_reload(ui);
	mount_manager_set_status(ui,_("RAM disk created"));
}

static void mount_manager_ramdisk_dialog(mount_manager_ui*ui){
	lv_obj_t*field,*button;
	if(ui->dialog)return;
	ui->dialog=aux_m3_dialog(ui->screen,_("RAM disk"),NULL);
	field=aux_m3_text_field(ui->dialog,_("Size"),"16M");
	ui->options=aux_m3_text_field_input(field);
	lv_textarea_set_text(ui->options,"16M");
	field=aux_m3_text_field(ui->dialog,_("Target"),"/mnt/ramdisk");
	ui->target=aux_m3_text_field_input(field);
	lv_textarea_set_text(ui->target,"/mnt/ramdisk");
	ui->dialog_error=aux_m3_text(ui->dialog,AUX_M3_TEXT_BODY_SMALL,"");
	lv_obj_set_style_text_color(ui->dialog_error,aux_m3_scheme_current()->error,0);
	button=aux_m3_dialog_action(ui->dialog,_("Cancel"));
	lv_obj_add_event_cb(button,mount_manager_cancel,LV_EVENT_CLICKED,ui);
	button=aux_m3_dialog_action(ui->dialog,_("Create"));
	lv_obj_add_event_cb(button,mount_manager_ramdisk_apply,LV_EVENT_CLICKED,ui);
}

void mount_manager_ui_init(mount_manager_ui*ui){
	memset(ui,0,sizeof(*ui));
	ui->ce_fd=-1;
	ui->selected=MOUNT_MANAGER_SELECTED_NONE;
}

void mount_manager_ui_destroy(mount_manager_ui*ui){
	if(!ui)return;
	if(ui->pin)mount_manager_dialog_close(ui);
	mount_manager_clear_rows(ui);
	mount_manager_model_clear(&ui->model);
}

void mount_manager_ui_build(lv_obj_t*screen,void*opaque){
	mount_manager_ui*ui=opaque;
	lv_obj_t*bar,*page,*footer,*button;
	if(ui->pin)mount_manager_dialog_close(ui);
	ui->screen=screen;
	lv_obj_remove_flag(screen,LV_OBJ_FLAG_SCROLLABLE);
	lv_obj_set_flex_flow(screen,LV_FLEX_FLOW_COLUMN);
	bar=aux_m3_app_bar(screen,NULL,_("Mounts"));
	button=aux_m3_app_bar_action(bar,LV_SYMBOL_PLUS,NULL);
	(void)aux_lv_set_accessible_name(button,_("Add mount"));
	lv_obj_add_event_cb(button,mount_manager_mount_clicked,LV_EVENT_CLICKED,ui);
	button=aux_m3_app_bar_action(bar,LV_SYMBOL_REFRESH,NULL);
	(void)aux_lv_set_accessible_name(button,_("Refresh"));
	lv_obj_add_event_cb(button,mount_manager_refresh_clicked,LV_EVENT_CLICKED,ui);
	footer=lv_obj_create(screen);
	lv_obj_remove_style_all(footer);
	lv_obj_set_size(footer,LV_PCT(100),LV_SIZE_CONTENT);
	lv_obj_set_style_pad_hor(footer,aux_m3_dp(16),0);
	lv_obj_set_style_pad_ver(footer,aux_m3_dp(8),0);
	lv_obj_set_style_pad_column(footer,aux_m3_dp(8),0);
	lv_obj_set_flex_flow(footer,LV_FLEX_FLOW_ROW);
	lv_obj_set_flex_align(footer,LV_FLEX_ALIGN_START,LV_FLEX_ALIGN_CENTER,LV_FLEX_ALIGN_CENTER);
	ui->show_all=aux_m3_chip(footer,NULL,_("Show all"),true);
	lv_obj_add_event_cb(ui->show_all,mount_manager_show_all_changed,LV_EVENT_VALUE_CHANGED,ui);
	ui->unlock=aux_m3_button(footer,AUX_M3_BUTTON_TONAL,NULL,_("Unlock Android data"));
	lv_obj_add_event_cb(ui->unlock,ce_clicked,LV_EVENT_CLICKED,ui);
	bool locked=ce_refresh(ui);
	ui->status=aux_m3_text(footer,AUX_M3_TEXT_LABEL,"");
	aux_m3_text_set_variant(ui->status);
	lv_obj_set_flex_grow(ui->status,1);
	lv_obj_set_style_text_align(ui->status,LV_TEXT_ALIGN_RIGHT,0);
	page=aux_m3_page(screen);
	ui->list=aux_m3_list(page);
	lv_obj_set_width(ui->list,LV_PCT(100));
	button=aux_m3_button(footer,AUX_M3_BUTTON_FILLED,_("Unmount"),NULL);
	lv_obj_add_event_cb(button,mount_manager_unmount_clicked,LV_EVENT_CLICKED,ui);
	mount_manager_reload(ui);
	if(ui->ramdisk_prefill)mount_manager_ramdisk_dialog(ui);
	else if(ui->mount_prefill)mount_manager_mount_dialog(ui,ui->initial_source);
	else if(locked)ce_dialog(ui);
}

bool mount_manager_ui_back(mount_manager_ui*ui){
	if(!ui||!ui->dialog)return false;
	mount_manager_dialog_close(ui);
	return true;
}

int mount_manager_ui_event(const struct window_event*event,void*opaque){
	mount_manager_ui*ui=opaque;
	if(ui&&ui->pin&&event&&event->type==WINDOW_EVENT_KEYBOARD_FOCUS_OUT)
		mount_manager_dialog_close(ui);
	if(event&&event->type==WINDOW_EVENT_KEYBOARD_KEY&&event->input.input_type==EV_KEY&&
	   event->input.input_code==KEY_ESC&&event->input.input_value==1){
		if(mount_manager_ui_back(ui))return AUX_LV_APP_EVENT_NONE;
		return AUX_LV_APP_EVENT_QUIT;
	}
	return AUX_LV_APP_EVENT_NONE;
}
