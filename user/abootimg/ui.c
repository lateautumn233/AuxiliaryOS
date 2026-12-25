/* SPDX-License-Identifier: LGPL-3.0-or-later */

#include"abootimg-private.h"
#include<gui/i18n.h>
#include<gui/lvgl-app-host.h>
#include<errno.h>
#include<linux/input-event-codes.h>
#include<stdio.h>
#include<stdlib.h>
#include<string.h>

#define ABOOTIMG_ERROR_MAX 160U
#define ABOOTIMG_PATH_MAX 4096U

static const char*abootimg_field_text(lv_obj_t*field){
	return field?lv_textarea_get_text(aux_m3_text_field_input(field)):"";
}

static void abootimg_set_field(lv_obj_t*field,const char*text){
	if(!field)return;
	lv_textarea_set_text(aux_m3_text_field_input(field),text?text:"");
}

static void abootimg_set_status(abootimg_ui*ui,const char*text,bool error){
	if(!ui->status)return;
	lv_label_set_text(ui->status,text);
	lv_obj_set_style_text_color(ui->status,
		error?aux_m3_scheme_current()->error:aux_m3_scheme_current()->on_surface,0);
}

static void abootimg_dialog_close(abootimg_ui*ui){
	if(!ui->dialog)return;
	aux_m3_dialog_close(ui->dialog);
	ui->dialog=NULL,ui->dialog_error=NULL;
}

static lv_obj_t *abootimg_group(lv_obj_t *page, const char *title)
{
	lv_obj_t *section = aux_m3_section(page, title);
	lv_obj_t *box;

	lv_obj_set_style_pad_left(section, 0, 0);
	box = aux_m3_card(page, AUX_M3_CARD_FILLED);
	lv_obj_set_size(box, LV_PCT(100), LV_SIZE_CONTENT);
	lv_obj_set_flex_flow(box, LV_FLEX_FLOW_COLUMN);
	lv_obj_set_style_pad_all(box, aux_m3_dp(14), 0);
	lv_obj_set_style_pad_row(box, aux_m3_dp(12), 0);
	return box;
}

static uint32_t abootimg_selected_version(abootimg_ui*ui){
	return (uint32_t)lv_dropdown_get_selected(ui->version);
}

static uint32_t abootimg_selected_page(abootimg_ui*ui){
	static const uint32_t pages[]={2048,4096,8192,16384};
	uint32_t index=(uint32_t)lv_dropdown_get_selected(ui->page_size);
	return index<sizeof(pages)/sizeof(pages[0])?pages[index]:2048;
}

static void abootimg_set_page(abootimg_ui*ui,uint32_t page){
	uint32_t selected=0;
	if(page==4096)selected=1;
	else if(page==8192)selected=2;
	else if(page==16384)selected=3;
	lv_dropdown_set_selected(ui->page_size,selected);
}

static void abootimg_summary_update(abootimg_ui*ui){
	char summary[160];
	if(!ui->loaded){abootimg_set_status(ui,_("No boot image loaded"),false);return;}
	abootimg_summary(&ui->image,summary,sizeof(summary));
	abootimg_set_status(ui,summary,false);
}

static void abootimg_open(abootimg_ui*ui){
	char error[ABOOTIMG_ERROR_MAX]="";
	const char*path=abootimg_field_text(ui->image_path);
	if(!path[0]){
		abootimg_set_status(ui,_("Enter a boot image path"),true);
		return;
	}
	if(abootimg_image_load_file(path,&ui->image,error,sizeof(error))<0){
		abootimg_set_status(ui,error,true);
		return;
	}
	ui->loaded=true;
	abootimg_set_field(ui->name,ui->image.name);
	abootimg_set_field(ui->cmdline,ui->image.cmdline);
	lv_dropdown_set_selected(ui->version,ui->image.header_version);
	abootimg_set_page(ui,ui->image.page_size);
	abootimg_summary_update(ui);
}

static void abootimg_open_clicked(lv_event_t*event){
	abootimg_open(lv_event_get_user_data(event));
}

static int abootimg_collect_sections(abootimg_ui*ui,char*error,size_t length){
	const char*kernel=abootimg_field_text(ui->kernel_path);
	const char*initrd=abootimg_field_text(ui->initrd_path);
	const char*second=abootimg_field_text(ui->second_path);
	const char*dtbo=abootimg_field_text(ui->dtbo_path);
	const char*dtb=abootimg_field_text(ui->dtb_path);
	return abootimg_image_update_sections(&ui->image,kernel,initrd,second,
		dtbo,dtb,error,length);
}

static void abootimg_create_clicked(lv_event_t*event){
	abootimg_ui*ui=lv_event_get_user_data(event);
	char error[ABOOTIMG_ERROR_MAX]="";
	const char*path=abootimg_field_text(ui->image_path);
	if(!path[0]){
		abootimg_set_status(ui,_("Enter a boot image path"),true);
		return;
	}
	if(strnlen(abootimg_field_text(ui->name),sizeof(ui->image.name))>=
	   sizeof(ui->image.name)||
	   strnlen(abootimg_field_text(ui->cmdline),sizeof(ui->image.cmdline))>=
	   sizeof(ui->image.cmdline)){
		abootimg_set_status(ui,_("Name or command line is too long"),true);
		return;
	}
	if(abootimg_collect_sections(ui,error,sizeof(error))<0){
		abootimg_set_status(ui,error,true);
		return;
	}
	ui->image.header_version=abootimg_selected_version(ui);
	ui->image.page_size=abootimg_selected_page(ui);
	strlcpy(ui->image.name,abootimg_field_text(ui->name),
		sizeof(ui->image.name));
	strlcpy(ui->image.cmdline,abootimg_field_text(ui->cmdline),
		sizeof(ui->image.cmdline));
	if(abootimg_image_save_file(path,&ui->image,error,sizeof(error))<0){
		abootimg_set_status(ui,error,true);
		return;
	}
	ui->loaded=true;
	{
		char done[160];
		snprintf(done,sizeof(done),_("Wrote %zu bytes to %s"),
			abootimg_total_size(&ui->image),path);
		abootimg_set_status(ui,done,false);
	}
}

static void abootimg_extract_clicked(lv_event_t*event){
	abootimg_ui*ui=lv_event_get_user_data(event);
	char error[ABOOTIMG_ERROR_MAX]="";
	char*defaults;
	const char*paths[]={abootimg_field_text(ui->kernel_path),
		abootimg_field_text(ui->initrd_path),abootimg_field_text(ui->second_path),
		abootimg_field_text(ui->dtbo_path),abootimg_field_text(ui->dtb_path)};
	const char*names[]={"zImage","initrd.img","stage2.img","dtbo.img","dtb.img"};
	const abootimg_section*sections[]={&ui->image.kernel,&ui->image.ramdisk,
		&ui->image.second,&ui->image.recovery_dtbo,&ui->image.dtb};
	if(!ui->loaded){
		abootimg_set_status(ui,_("Open or create a boot image first"),true);
		return;
	}
	if(!(defaults=malloc(5U*ABOOTIMG_PATH_MAX))){
		abootimg_set_status(ui,strerror(errno),true);
		return;
	}
	for(size_t index=0;index<5;index++){
		if(paths[index][0]||!sections[index]->size)continue;
		if(abootimg_extract_path(abootimg_field_text(ui->image_path),names[index],
			defaults+index*ABOOTIMG_PATH_MAX,ABOOTIMG_PATH_MAX)<0){
			abootimg_set_status(ui,strerror(errno),true);
			free(defaults);
			return;
		}
		paths[index]=defaults+index*ABOOTIMG_PATH_MAX;
	}
	if(abootimg_image_extract(&ui->image,paths[0],paths[1],paths[2],paths[3],
		paths[4],error,sizeof(error))<0){
		abootimg_set_status(ui,error,true);
		free(defaults);
		return;
	}
	free(defaults);
	abootimg_set_status(ui,_("Sections extracted"),false);
}

static void abootimg_new_clicked(lv_event_t*event){
	abootimg_ui*ui=lv_event_get_user_data(event);
	abootimg_image_free(&ui->image);
	abootimg_image_init(&ui->image);
	ui->loaded=false;
	abootimg_set_field(ui->name,"");
	abootimg_set_field(ui->cmdline,"console=ttyAMA0");
	lv_dropdown_set_selected(ui->version,0);
	abootimg_set_page(ui,2048);
	abootimg_set_status(ui,_("No boot image loaded"),false);
}

void abootimg_ui_init(abootimg_ui*ui){
	memset(ui,0,sizeof(*ui));
	abootimg_image_init(&ui->image);
}

void abootimg_ui_destroy(abootimg_ui*ui){
	if(!ui)return;
	abootimg_dialog_close(ui);
	abootimg_image_free(&ui->image);
}

static lv_obj_t*abootimg_form_field(
	lv_obj_t*parent,const char*label,const char*placeholder
){
	lv_obj_t*field=aux_m3_text_field(parent,label,placeholder);
	lv_obj_t*input=aux_m3_text_field_input(field);
	lv_obj_set_width(input,LV_PCT(100));
	(void)aux_lv_set_accessible_name(input,label);
	return field;
}

void abootimg_ui_build(lv_obj_t*screen,void*opaque){
	abootimg_ui*ui=opaque;
	lv_obj_t*bar,*page,*area,*footer,*button,*dropdown;
	ui->screen=screen;
	lv_obj_remove_flag(screen,LV_OBJ_FLAG_SCROLLABLE);
	lv_obj_set_flex_flow(screen,LV_FLEX_FLOW_COLUMN);
	bar=aux_m3_app_bar(screen,NULL,ui->title);
	button=aux_m3_app_bar_action(bar,LV_SYMBOL_DIRECTORY,NULL);
	(void)aux_lv_set_accessible_name(button,_("Open boot image"));
	lv_obj_add_event_cb(button,abootimg_open_clicked,LV_EVENT_CLICKED,ui);
	button=aux_m3_app_bar_action(bar,LV_SYMBOL_PLUS,NULL);
	(void)aux_lv_set_accessible_name(button,_("New boot image"));
	lv_obj_add_event_cb(button,abootimg_new_clicked,LV_EVENT_CLICKED,ui);
	const aux_m3_scheme *scheme = aux_m3_scheme_current();

	ui->status = aux_m3_text(screen, AUX_M3_TEXT_BODY_SMALL, "");
	aux_m3_text_set_variant(ui->status);
	lv_obj_set_width(ui->status, LV_PCT(100));
	lv_obj_set_style_bg_color(ui->status, scheme->surface_container_low, 0);
	lv_obj_set_style_bg_opa(ui->status, LV_OPA_COVER, 0);
	lv_obj_set_style_border_color(ui->status, scheme->outline_variant, 0);
	lv_obj_set_style_border_width(ui->status, aux_m3_dp(1), 0);
	lv_obj_set_style_border_side(ui->status, LV_BORDER_SIDE_BOTTOM, 0);
	lv_obj_set_style_pad_hor(ui->status, aux_m3_dp(16), 0);
	lv_obj_set_style_pad_ver(ui->status, aux_m3_dp(8), 0);
	page = aux_m3_page(screen);
	lv_obj_set_flex_grow(page, 1);
	lv_obj_set_style_pad_bottom(page, aux_m3_dp(16), 0);
	area=abootimg_group(page,_("Image"));
	ui->image_path=abootimg_form_field(area,_("Android Boot Image"),
		"/boot/boot.img");
	area=abootimg_group(page,_("Header"));
	ui->name=abootimg_form_field(area,_("Name"),"auxiliary");
	ui->cmdline=abootimg_form_field(area,_("Command line"),
		"console=ttyAMA0");
	{
		lv_obj_t*row=lv_obj_create(area);
		lv_obj_remove_style_all(row);
		lv_obj_set_size(row,LV_PCT(100),LV_SIZE_CONTENT);
		lv_obj_set_style_pad_column(row,aux_m3_dp(12),0);
		lv_obj_set_flex_flow(row,LV_FLEX_FLOW_ROW);
		lv_obj_set_flex_align(row,LV_FLEX_ALIGN_START,LV_FLEX_ALIGN_START,
			LV_FLEX_ALIGN_START);
		lv_obj_t*column=lv_obj_create(row);
		lv_obj_remove_style_all(column);
		lv_obj_set_height(column,LV_SIZE_CONTENT);
		lv_obj_set_flex_grow(column,1);
		lv_obj_set_flex_flow(column,LV_FLEX_FLOW_COLUMN);
		lv_obj_set_style_pad_row(column,aux_m3_dp(4),0);
		dropdown=aux_m3_text(column,AUX_M3_TEXT_LABEL,_("Header version"));
		aux_m3_text_set_variant(dropdown);
		ui->version=lv_dropdown_create(column);
		lv_dropdown_set_options(ui->version,"0\n1\n2");
		lv_obj_set_width(ui->version,LV_PCT(100));
		column=lv_obj_create(row);
		lv_obj_remove_style_all(column);
		lv_obj_set_height(column,LV_SIZE_CONTENT);
		lv_obj_set_flex_grow(column,1);
		lv_obj_set_flex_flow(column,LV_FLEX_FLOW_COLUMN);
		lv_obj_set_style_pad_row(column,aux_m3_dp(4),0);
		dropdown=aux_m3_text(column,AUX_M3_TEXT_LABEL,_("Page size"));
		aux_m3_text_set_variant(dropdown);
		ui->page_size=lv_dropdown_create(column);
		lv_dropdown_set_options(ui->page_size,"2048\n4096\n8192\n16384");
		lv_obj_set_width(ui->page_size,LV_PCT(100));
	}
	area=abootimg_group(page,_("Sections"));
	ui->kernel_path=abootimg_form_field(area,_("Kernel"),"/boot/Image");
	ui->initrd_path=abootimg_form_field(area,_("Ramdisk"),"/boot/initrd");
	ui->second_path=abootimg_form_field(area,_("Second stage"),"");
	ui->dtbo_path=abootimg_form_field(area,_("Recovery DTBO"),"");
	ui->dtb_path=abootimg_form_field(area,_("DTB"),"");
	footer = lv_obj_create(screen);
	lv_obj_remove_style_all(footer);
	lv_obj_set_size(footer, LV_PCT(100), LV_SIZE_CONTENT);
	lv_obj_set_style_bg_color(footer, scheme->surface_container_low, 0);
	lv_obj_set_style_bg_opa(footer, LV_OPA_COVER, 0);
	lv_obj_set_style_border_color(footer, scheme->outline_variant, 0);
	lv_obj_set_style_border_width(footer, aux_m3_dp(1), 0);
	lv_obj_set_style_border_side(footer, LV_BORDER_SIDE_TOP, 0);
	lv_obj_set_style_pad_hor(footer, aux_m3_dp(16), 0);
	lv_obj_set_style_pad_ver(footer, aux_m3_dp(10), 0);
	lv_obj_set_style_pad_column(footer, aux_m3_dp(8), 0);
	lv_obj_set_flex_flow(footer, LV_FLEX_FLOW_ROW);
	lv_obj_set_flex_align(footer, LV_FLEX_ALIGN_END, LV_FLEX_ALIGN_CENTER,
			      LV_FLEX_ALIGN_CENTER);
	button=aux_m3_button(footer,AUX_M3_BUTTON_TEXT,_("Extract"),NULL);
	lv_obj_add_event_cb(button,abootimg_extract_clicked,LV_EVENT_CLICKED,ui);
	/* "Write" saves the form to the path; the app bar "+" starts a new one. */
	button=aux_m3_button(footer,AUX_M3_BUTTON_FILLED,_("Write"),NULL);
	lv_obj_add_event_cb(button,abootimg_create_clicked,LV_EVENT_CLICKED,ui);
	abootimg_set_field(ui->name,"auxiliary");
	abootimg_set_field(ui->cmdline,"console=ttyAMA0");
	abootimg_set_status(ui,_("No boot image loaded"),false);
	if(ui->initial_path){
		abootimg_set_field(ui->image_path,ui->initial_path);
		abootimg_open(ui);
	}
}

int abootimg_ui_event(const struct window_event*event,void*opaque){
	abootimg_ui*ui=opaque;
	if(event&&event->type==WINDOW_EVENT_KEYBOARD_KEY&&
	   event->input.input_type==EV_KEY&&event->input.input_code==KEY_ESC&&
	   event->input.input_value==1){
		if(ui&&ui->dialog){abootimg_dialog_close(ui);return AUX_LV_APP_EVENT_NONE;}
		return AUX_LV_APP_EVENT_QUIT;
	}
	return AUX_LV_APP_EVENT_NONE;
}
