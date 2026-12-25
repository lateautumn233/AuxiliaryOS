/* SPDX-License-Identifier: LGPL-3.0-or-later */

/*
 * imaged, in process.  On the device the shell maps icons that the imaged
 * service rasterised (user/imaged/cache.c: gui_icon_path, then
 * gui_image_animation_load).  The preview has no imaged, so the same two calls
 * run here; linked in with --wrap=gui_image_client_attach/detach.
 */

#include<gui/image.h>
#include<gui/image-client.h>
#include<gui/image-protocol.h>
#include<errno.h>
#include<stdlib.h>
#include<string.h>

typedef struct preview_image{
	struct preview_image*next;
	gui_image_animation image;
}preview_image;

static preview_image*images;

extern int __real_gui_image_client_attach(
	const char*path,uint32_t type,const char*name,uint32_t size,gui_image_view*view
);
extern void __real_gui_image_client_detach(gui_image_view*view);

int __wrap_gui_image_client_attach(
	const char*bus_path,uint32_t type,const char*name,uint32_t size,gui_image_view*view
){
	char path[IMAGED_NAME_MAX+64U];
	preview_image*entry;
	(void)bus_path;
	if(!name||!view){errno=EINVAL;return -1;}
	if(type==IMAGED_REQUEST_ICON){
		if(gui_icon_path(name,path,sizeof(path))<0)return -1;
	}else if(type==IMAGED_REQUEST_FILE&&name[0]=='/'){
		if(strlen(name)>=sizeof(path)){errno=ENAMETOOLONG;return -1;}
		strcpy(path,name);
	}else{errno=EINVAL;return -1;}
	if(!(entry=calloc(1,sizeof(*entry))))return -1;
	if(gui_image_animation_load(path,size,false,&entry->image)<0){
		int saved=errno;
		free(entry);
		errno=saved;
		return -1;
	}
	*view=(gui_image_view){
		.width=entry->image.width,.height=entry->image.height,
		.stride=entry->image.stride,
		.bytes=entry->image.stride*entry->image.height,
		.pixels=entry->image.pixels,
	};
	entry->next=images;
	images=entry;
	return 0;
}

void __wrap_gui_image_client_detach(gui_image_view*view){
	for(preview_image**link=&images;view&&*link;link=&(*link)->next)
		if((*link)->image.pixels==view->pixels){
			preview_image*entry=*link;
			*link=entry->next;
			gui_image_animation_destroy(&entry->image);
			free(entry);
			memset(view,0,sizeof(*view));
			return;
		}
	__real_gui_image_client_detach(view);
}
