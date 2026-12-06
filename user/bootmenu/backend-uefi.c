/* SPDX-License-Identifier: LGPL-3.0-or-later */

#include"bootmenu-private.h"
#include<stdio.h>
#include<string.h>

/*
 * Loaders an OS installs in its own directory of the ESP, titled as the
 * firmware entry the OS creates for it is. Their IDs are loader:device,
 * for example windows:sda7 for the Windows Boot Manager on /dev/sda7.
 */
static const struct{
	const char*id;
	const char*title;
	const char*badge;
	const char*icon;
	const char*path;
}bootmenu_uefi_loaders[]={
	{"windows","Windows Boot Manager","WIN","distributor-logo-windows","/EFI/Microsoft/Boot/bootmgfw.efi"},
};

static int bootmenu_uefi_add(
	bootmenu_list*list,const bootmenu_volume*volume,
	const char*id,const char*title,const char*badge,const char*icon,const char*path
){
	bootmenu_entry*entry;
	if(!(entry=bootmenu_list_add(list)))return -1;
	strlcpy(entry->backend,bootmenu_backend_uefi.name,sizeof(entry->backend));
	strlcpy(entry->badge,badge,sizeof(entry->badge));
	strlcpy(entry->icon,icon,sizeof(entry->icon));
	entry->action=BOOTMENU_ACTION_EFI;
	snprintf(entry->id,sizeof(entry->id),"%s:%s",id,volume->device);
	snprintf(entry->title,sizeof(entry->title),"%s",title);
	/* a volume inside a disk image is named by the image, not the device it was mapped to */
	if(volume->source[0])snprintf(entry->detail,sizeof(entry->detail),"%s",volume->source);
	else snprintf(entry->detail,sizeof(entry->detail),"%s %s",volume->device,path);
	if(bootmenu_volume_path(volume,path,entry->path,sizeof(entry->path))<0){
		list->count--;
		return -1;
	}
	return 0;
}

/*
 * UEFI Standard Boot: a filesystem holding the removable-media file for this
 * architecture boots from it, as firmware enumerates such volumes itself.
 * A known OS loader on the same volume is listed under its own name, and the
 * removable-media file is left out when it is a copy of that loader.
 */
static int bootmenu_uefi_scan(const bootmenu_volume*volumes,size_t count,bootmenu_list*list){
	for(size_t index=0;index<count;index++){
		const bootmenu_volume*volume=&volumes[index];
		bool fallback=bootmenu_volume_has_file(volume,BOOTMENU_EFI_DEFAULT);
		char title[BOOTMENU_TEXT_MAX];
		for(size_t loader=0;loader<sizeof(bootmenu_uefi_loaders)/sizeof(*bootmenu_uefi_loaders);loader++){
			const char*path=bootmenu_uefi_loaders[loader].path;
			if(!bootmenu_volume_has_file(volume,path))continue;
			if(bootmenu_uefi_add(
				list,volume,bootmenu_uefi_loaders[loader].id,bootmenu_uefi_loaders[loader].title,
				bootmenu_uefi_loaders[loader].badge,bootmenu_uefi_loaders[loader].icon,path
			)<0)return -1;
			if(fallback&&bootmenu_volume_same_file(volume,BOOTMENU_EFI_DEFAULT,path))fallback=false;
		}
		if(!fallback)continue;
		snprintf(title,sizeof(title),"UEFI OS (%s)",volume->label[0]?volume->label:volume->device);
		if(bootmenu_uefi_add(list,volume,"uefi",title,NULL,"uefi",BOOTMENU_EFI_DEFAULT)<0)return -1;
	}
	return 0;
}

const bootmenu_backend bootmenu_backend_uefi={
	.name="UEFI",
	.order=20,
	.scan=bootmenu_uefi_scan,
};

static void __attribute__((constructor)) bootmenu_uefi_register(void){
	bootmenu_backend_register(&bootmenu_backend_uefi);
}
