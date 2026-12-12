/* SPDX-License-Identifier: LGPL-3.0-or-later */

#include"mount-manager-private.h"
#include<gui/lvgl-app-host.h>
#include<gui/shell-prefs.h>
#include<errno.h>
#include<getopt.h>
#include<stdio.h>
#include<stdlib.h>
#include<string.h>

#define MOUNT_MANAGER_WINDOW_WIDTH 900U
#define MOUNT_MANAGER_WINDOW_HEIGHT 640U

static mount_manager_ui mount_manager_main;

static enum aux_lv_app_back_result mount_manager_back(void*opaque){
	return mount_manager_ui_back(opaque)?AUX_LV_APP_BACK_HANDLED:AUX_LV_APP_BACK_UNHANDLED;
}

static void mount_manager_cleanup(void*opaque){
	mount_manager_ui_destroy(opaque);
}

static void mount_manager_usage(const char*name){
	printf(
		"Usage: %s [OPTION]... [SOURCE]\n"
		"List, mount and unmount filesystems.\n\n"
		"  -d, --display=INDEX  use output INDEX (default: 0)\n"
		"  -m, --mount=SOURCE   open the mount dialog for SOURCE\n"
		"  -r, --ramdisk        open the RAM disk dialog\n"
		"      --once           render once and exit\n"
		"  -h, --help           display this help and exit\n",
		name
	);
}

static int mount_manager_parse_unsigned(
	const char*text,unsigned maximum,unsigned*result
){
	char*end;
	unsigned long value;
	if(!text||!text[0]||text[0]=='-')return -1;
	errno=0;
	value=strtoul(text,&end,10);
	if(errno||end==text||*end||value>maximum)return -1;
	*result=(unsigned)value;
	return 0;
}

int main(int argc,char**argv){
	enum{MOUNT_MANAGER_OPT_ONCE=256};
	static const struct option options[]={
		{"display",required_argument,NULL,'d'},
		{"mount",required_argument,NULL,'m'},
		{"ramdisk",no_argument,NULL,'r'},
		{"once",no_argument,NULL,MOUNT_MANAGER_OPT_ONCE},
		{"help",no_argument,NULL,'h'},
		{NULL,0,NULL,0},
	};
	struct aux_lv_app_host host={
		.domain="mount-manager",
		.title=N_("Mounts"),
		.build=mount_manager_ui_build,
		.back=mount_manager_back,
		.event=mount_manager_ui_event,
		.cleanup=mount_manager_cleanup,
		.opaque=&mount_manager_main,
	};
	gui_window_caps caps;
	shell_prefs prefs;
	uint32_t dpi;
	const char*source=NULL;
	bool ramdisk=false;
	int option,rc;
	while((option=getopt_long(argc,argv,"d:m:rh",options,NULL))!=-1)switch(option){
	case 'd':
		if(mount_manager_parse_unsigned(
			optarg,WINDOW_OUTPUT_INDEX_MAX,&host.output
		)<0){mount_manager_usage(argv[0]);return 2;}
		break;
	case 'm':
		if(source){mount_manager_usage(argv[0]);return 2;}
		source=optarg;
		break;
	case 'r':ramdisk=true;break;
	case MOUNT_MANAGER_OPT_ONCE:host.once=true;break;
	case 'h':mount_manager_usage(argv[0]);return 0;
	default:mount_manager_usage(argv[0]);return 2;
	}
	if(argc-optind>1){mount_manager_usage(argv[0]);return 2;}
	if(optind<argc){
		if(source){mount_manager_usage(argv[0]);return 2;}
		source=argv[optind];
	}
	if(source&&!source[0]){mount_manager_usage(argv[0]);return 2;}
	if(source&&ramdisk){mount_manager_usage(argv[0]);return 2;}
	mount_manager_ui_init(&mount_manager_main);
	if(ramdisk)mount_manager_main.ramdisk_prefill=true;
	if(source){
		strlcpy(mount_manager_main.initial_source,source,
			sizeof(mount_manager_main.initial_source));
		mount_manager_main.mount_prefill=true;
	}
	shell_prefs_init(&prefs);
	(void)shell_prefs_load(&prefs,NULL);
	host.dpi=prefs.dpi;
	dpi=aux_lv_app_output_dpi(host.output,host.dpi,&caps);
	host.width=shell_prefs_scale(MOUNT_MANAGER_WINDOW_WIDTH,dpi);
	host.height=shell_prefs_scale(MOUNT_MANAGER_WINDOW_HEIGHT,dpi);
	if(caps.width&&host.width>caps.width)host.width=caps.width;
	if(caps.height&&host.height>caps.height)host.height=caps.height;
	host.x=caps.width?(int64_t)(caps.width-host.width)/2:0;
	host.y=caps.height?(int64_t)(caps.height-host.height)/2:0;
	rc=aux_lv_app_run(&host);
	if(rc<0){
		fprintf(stderr,"mount-manager: %s\n",strerror(errno));
		return 1;
	}
	return rc;
}
