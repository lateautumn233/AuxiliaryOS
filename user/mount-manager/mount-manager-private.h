/* SPDX-License-Identifier: LGPL-3.0-or-later */

#ifndef AUXILIARYOS_USER_MOUNT_MANAGER_PRIVATE_H
#define AUXILIARYOS_USER_MOUNT_MANAGER_PRIVATE_H

#include"../toolbox/mount_table.h"
#include<gui/lvgl-material.h>
#include<lvgl.h>
#include<stdbool.h>
#include<stddef.h>
#include<sys/window.h>

#define MOUNT_MANAGER_FILESYSTEM_MAX 64U
#define MOUNT_MANAGER_RAMDISK_MAX    4U
#define MOUNT_MANAGER_SELECTED_NONE SIZE_MAX
#define MOUNT_MANAGER_LOCK_DIR       "/run/mount-manager"
#define MOUNT_MANAGER_LOCK_DIR_NAME  "mount-manager"
#define MOUNT_MANAGER_LOCK_NAME      "ramdisk.lock"
#define MOUNT_MANAGER_LOCK_PATH      MOUNT_MANAGER_LOCK_DIR "/" MOUNT_MANAGER_LOCK_NAME

typedef struct mount_manager_model mount_manager_model;
typedef struct mount_manager_ui mount_manager_ui;

struct mount_manager_model{
	struct toolbox_mount_info*entries;
	size_t count;
	bool show_all;
};

struct mount_manager_ui{
	lv_obj_t*screen;
	lv_obj_t*list;
	lv_obj_t*status;
	lv_obj_t*show_all;
	lv_obj_t*dialog;
	lv_obj_t*dialog_error;
	lv_obj_t*pin;
	lv_obj_t*unlock;
	int ce_fd;
	lv_obj_t*source;
	lv_obj_t*target;
	lv_obj_t*type;
	lv_obj_t*options;
	lv_obj_t**items;
	size_t item_count;
	size_t item_capacity;
	size_t selected;
	char initial_source[256];
	bool mount_prefill;
	bool ramdisk_prefill;
	mount_manager_model model;
};

extern int mount_manager_model_load(mount_manager_model*model,bool show_all);
extern void mount_manager_model_clear(mount_manager_model*model);
extern bool mount_manager_entry_visible(
	const struct toolbox_mount_info*entry,bool show_all
);
extern size_t mount_manager_visible_count(const mount_manager_model*model);
extern int mount_manager_parse_options(
	unsigned long*flags,char*data,size_t size,const char*text
);
extern int mount_manager_validate(
	const char*source,const char*target,const char*type
);
extern bool mount_manager_target_path_valid(const char*target);
extern int mount_manager_filesystems(
	const char*path,char names[][MOUNT_MANAGER_FILESYSTEM_MAX],size_t capacity
);
extern int mount_manager_mount(
	const char*source,const char*target,const char*type,const char*options
);
extern int mount_manager_unmount(const char*target);
extern bool mount_manager_size_valid(const char*size);
extern bool mount_manager_size_allowed(const char*size,size_t total_memory);
extern bool mount_manager_ramdisk_target_allowed(
	const char*target,const struct toolbox_mount_info*entries,size_t count
);
extern bool mount_manager_ramdisk_slot_available(
	const struct toolbox_mount_info*entries,size_t count
);
extern void(*mount_manager_ramdisk_test_hook)(const char*target,bool opened);
extern int mount_manager_ramdisk(const char*target,const char*size);

extern void mount_manager_ui_init(mount_manager_ui*ui);
extern void mount_manager_ui_destroy(mount_manager_ui*ui);
extern void mount_manager_ui_build(lv_obj_t*screen,void*opaque);
extern bool mount_manager_ui_back(mount_manager_ui*ui);
extern int mount_manager_ui_event(const struct window_event*event,void*opaque);

#endif
