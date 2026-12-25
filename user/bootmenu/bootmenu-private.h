/* SPDX-License-Identifier: LGPL-3.0-or-later */

#ifndef USER_BOOTMENU_PRIVATE_H
#define USER_BOOTMENU_PRIVATE_H

#include<stdbool.h>
#include<stddef.h>
#include<stdint.h>
#include<ipcbus-value.h>
#include<aux/efi.h>

typedef struct lv_obj_t lv_obj_t;
struct lv_group_t;

/* bootmgrd: Entries holds what it found, as bootmenu_wire_write puts it, and Boot starts one by id. */
#define BOOTMGR_BUS_PATH "/system/bootmgr"
#define BOOTMGR_ENTRIES "Entries"
/* The id of the entry that bootmenu.default on the kernel command line means now, or an empty string. */
#define BOOTMGR_DEFAULT_ENTRY "DefaultEntry"
/* Whether someone called CancelAutoboot. The menu counts down itself, and starts nothing on its own then. */
#define BOOTMGR_AUTOBOOT_CANCELLED "AutobootCancelled"

#define BOOTMENU_ID_AUXILIARYOS "auxiliaryos"
#define BOOTMENU_DEFAULT_TIMEOUT 10
/* How long the countdown waits for the first entries when a certain disk is to be started. */
#define BOOTMENU_ENTRIES_WAIT_MS 60000
#define BOOTMENU_DEVICE_MAX 32U
#define BOOTMENU_TEXT_MAX 128U
#define BOOTMENU_ID_MAX (BOOTMENU_TEXT_MAX+8U)
#define BOOTMENU_ENTRY_MAX 256U
#define BOOTMENU_VHDMAP_DIR "/run/vhdmap"
#define BOOTMENU_NAME_MAX 16U
#define BOOTMENU_ICON_MAX 128U
#define BOOTMENU_FILE_LIMIT (64U*1024U)
/* What the kernel command line has the menu start by itself: see bootmenu_wish. */
#define BOOTMENU_WISH_KEY "bootmenu.default="
#define BOOTMENU_IMAGE_MAX 512U
/* Bytes of a name that is put after a title. */
#define BOOTMENU_TITLE_NAME_MAX 48U
#define BOOTMENU_ANDROID_DATA "/data"

/* The removable-media file name UEFI looks for on this architecture. */
#if defined(__aarch64__)
#define BOOTMENU_EFI_ARCH "aa64"
#define BOOTMENU_EFI_DEFAULT "/EFI/BOOT/BOOTAA64.EFI"
#elif defined(__arm__)
#define BOOTMENU_EFI_ARCH "arm"
#define BOOTMENU_EFI_DEFAULT "/EFI/BOOT/BOOTARM.EFI"
#elif defined(__x86_64__)
#define BOOTMENU_EFI_ARCH "x64"
#define BOOTMENU_EFI_DEFAULT "/EFI/BOOT/BOOTX64.EFI"
#elif defined(__riscv)&&__riscv_xlen==64
#define BOOTMENU_EFI_ARCH "riscv64"
#define BOOTMENU_EFI_DEFAULT "/EFI/BOOT/BOOTRISCV64.EFI"
#elif defined(__riscv)&&__riscv_xlen==32
#define BOOTMENU_EFI_ARCH "riscv32"
#define BOOTMENU_EFI_DEFAULT "/EFI/BOOT/BOOTRISCV32.EFI"
#else
#error "unsupported UEFI architecture"
#endif

typedef enum bootmenu_volume_role{
	BOOTMENU_VOLUME_OTHER,
	BOOTMENU_VOLUME_ESP,
	BOOTMENU_VOLUME_XBOOTLDR,
}bootmenu_volume_role;

/* A FAT filesystem one of the backends may find boot files on. */
typedef struct bootmenu_volume{
	char device[BOOTMENU_DEVICE_MAX];
	char label[BOOTMENU_TEXT_MAX];
	/* Opened without a mount, so the EFI image gets the partition's own device path. */
	char root[BOOTMENU_DEVICE_MAX+32U];
	bootmenu_volume_role role;
	/* Where a disk image this volume is inside lives ("vda2 /vhd/pe.vhdx"), shown in place
	 * of the device: vhdmap leaves it in BOOTMENU_VHDMAP_DIR under the mapped disk's name. */
	char source[BOOTMENU_TEXT_MAX];
	/* The partition's own GUID in small letters, empty without a GPT. */
	char partuuid[37];
	/* That disk image's path in the Android userdata, empty for one that lives elsewhere. */
	char image[BOOTMENU_IMAGE_MAX];
}bootmenu_volume;

typedef enum bootmenu_action{
	BOOTMENU_ACTION_CONTINUE,
	BOOTMENU_ACTION_EFI,
	BOOTMENU_ACTION_FOLDER,
}bootmenu_action;

typedef struct bootmenu_entry{
	char id[BOOTMENU_ID_MAX];
	char parent[BOOTMENU_ID_MAX];
	char title[BOOTMENU_TEXT_MAX];
	char detail[BOOTMENU_TEXT_MAX*2U];
	char backend[BOOTMENU_NAME_MAX];
	/* A short mark for the entry's icon; the backend name when empty. */
	char badge[BOOTMENU_NAME_MAX];
	/* The icon theme's name for what the entry starts; a generic disk when empty. */
	char icon[BOOTMENU_ICON_MAX];
	bootmenu_action action;
	/* Boot Loader Specification ordering. */
	char sort_key[64];
	char machine_id[40];
	char version[64];
	/* Of the volume it was found on, for bootmenu_wish_find. */
	char partuuid[37];
	char image[BOOTMENU_IMAGE_MAX];
	/* That volume's device, and a name of it to show, for bootmenu_tell_apart. Empty without a volume. */
	char device[BOOTMENU_DEVICE_MAX];
	char volume[BOOTMENU_TITLE_NAME_MAX+1U];
	uint16_t boot_number;
	bool boot_number_valid;
	bool bad;
	char path[AUX_EFI_PATH_MAX];
	/* NUL-separated LoadOptions words for the EFI bus client. */
	char arguments[AUX_EFI_ARGUMENT_BYTES];
	size_t arguments_size;
}bootmenu_entry;

typedef struct bootmenu_list{
	bootmenu_entry*entries;
	size_t count;
	size_t capacity;
	char order[BOOTMENU_TEXT_MAX*4U];
	char hidden[BOOTMENU_TEXT_MAX*4U];
	char next_id[BOOTMENU_TEXT_MAX];
}bootmenu_list;

/* Explicit item policy and the one-shot choice used by the boot menu. */
typedef struct bootmenu_view_policy{
	const char*order;
	const char*hidden;
	const char*next_id;
	bool next_once;
	bool next_cli;
}bootmenu_view_policy;

/*
 * The entry another OS wants selected, told by what stays the same from boot to boot: ids have device
 * names in them. The start entry of Windows on that volume is meant, or else its UEFI default.
 *   bootmenu.default=partuuid:<GUID of the partition with the boot files>
 *   bootmenu.default=file:<path of a disk image in the Android userdata, %XX for what is not plain>
 */
typedef enum bootmenu_wish_kind{
	BOOTMENU_WISH_NONE,
	BOOTMENU_WISH_PARTUUID,
	BOOTMENU_WISH_FILE,
}bootmenu_wish_kind;

typedef struct bootmenu_wish{
	bootmenu_wish_kind kind;
	char text[BOOTMENU_IMAGE_MAX];
}bootmenu_wish;

typedef struct bootmenu_backend{
	const char*name;
	unsigned order;
	int(*scan)(const bootmenu_volume*volumes,size_t count,bootmenu_list*list);
}bootmenu_backend;

/* Keys of one Type #1 entry file; repeated keys are joined or counted. */
typedef struct bootmenu_bls_conf{
	char title[BOOTMENU_TEXT_MAX];
	char version[64];
	char machine_id[40];
	char sort_key[64];
	char architecture[16];
	char linux_path[256];
	char efi_path[256];
	char initrd[4][256];
	size_t initrd_count;
	char options[1024];
	bool devicetree;
}bootmenu_bls_conf;

typedef struct bootmenu_os_release{
	char pretty_name[BOOTMENU_TEXT_MAX];
	char name[64];
	char id[64];
	char version_id[64];
	char image_id[64];
	char image_version[64];
}bootmenu_os_release;

extern const bootmenu_backend bootmenu_backend_bls;
extern int bootmenu_backend_register(const bootmenu_backend*backend);
extern const bootmenu_backend bootmenu_backend_uefi;
extern int bootmenu_bls_entry_id(char*out,size_t size,const char*device,const char*kind,
	const char*name,size_t suffix);

extern bootmenu_entry*bootmenu_list_add(bootmenu_list*list);
extern void bootmenu_list_clear(bootmenu_list*list);
/*
 * Has saved ids, with commas between them, use the partition names of today. Asks for the whole list: with entries left out,
 * an old name that two partitions had would seem to be that of one. After this, ids are compared as they are.
 */
extern void bootmenu_settle_ids(const bootmenu_list*list,char*ids,size_t size);
/* Whether id is one of ids. */
extern bool bootmenu_policy_has(const char*ids,const char*id);
/* Resolves the requested id; NULL means discovery is still pending. */
extern const char*bootmenu_resolve_default(
	const bootmenu_list*list,const char*requested,bool settled
);
/* From the kernel command line; ENOENT without one there, EINVAL for one that is not as above. */
extern int bootmenu_wish_parse(const char*cmdline,bootmenu_wish*wish);
/* That of the running kernel */
extern int bootmenu_wish_read(bootmenu_wish*wish);
/* The id of the entry it means; NULL while there is none, or more than one (then *many is set). */
extern const char*bootmenu_wish_find(const bootmenu_wish*wish,const bootmenu_list*list,bool*many);
extern int bootmenu_list_set_policy(bootmenu_list*list,const bootmenu_view_policy*policy);
extern int bootmenu_entry_add_argument(bootmenu_entry*entry,const char*argument);
extern int bootmenu_entry_add_words(bootmenu_entry*entry,const char*words);
extern int bootmenu_version_compare(const char*first,const char*second);
extern void bootmenu_sort_bls(bootmenu_entry*entries,size_t count);
extern void bootmenu_view_apply(bootmenu_list*list,const bootmenu_view_policy*policy);
extern void bootmenu_view_policy_merge(bootmenu_view_policy*target,const bootmenu_view_policy*source,
	const bootmenu_view_policy*defaults);
extern bool bootmenu_view_key(uint32_t key,size_t selected,size_t count,size_t*next);
extern bool bootmenu_view_is_error_key(uint32_t key);
extern bool bootmenu_view_countdown_key(uint32_t key);
extern int bootmenu_policy_read_conf(int bus,char*order,size_t order_size,
	char*hidden,size_t hidden_size,char*next_id,size_t next_id_size);
extern size_t bootmenu_view_default_index(const bootmenu_list*list,const char*default_id,const bootmenu_view_policy*policy);
extern bool bootmenu_view_select(bool interactive,const char*selected_id,size_t selected_index,
	const char*default_id,const bootmenu_view_policy*policy,const bootmenu_list*list,
	size_t*index);
extern bool bootmenu_view_fallback(const bootmenu_list*list,size_t selected,size_t*next);
extern bool bootmenu_view_start_timeout(bool entries_loaded,bool chosen,int timeout);
extern int bootmenu_view_one_shot_payload(const bootmenu_entry*entry,void*data,size_t*length);
extern int bootmenu_view_one_shot_number(const void*data,size_t length,uint16_t*number);
extern void bootmenu_view_finish_one_shot(bootmenu_view_policy*policy,int status);
extern void bootmenu_strip_boot_counter(char*name,bool*bad);

/* vdiskNN, or a partition of it, vdiskNNpN; disk gets the former. */
extern bool bootmenu_vdisk_name(const char*name,char disk[8]);
/* The node of a partition of disk, by its number: sda1, dm-1p1. False when it does not fit. */
extern bool bootmenu_partition_name(char*name,size_t size,const char*disk,unsigned number);
/* Whether old, of length bytes, is what the partition name, of size bytes, was called without a p: dm-11 for dm-1p1. */
extern bool bootmenu_partition_was(const char*name,size_t size,const char*old,size_t length);
/* Has a saved fat://[block:kernel:NAME]/... with such an old name use the present one, if only one partition is meant. */
extern void bootmenu_follow_partition(char*path,size_t size);
/* Parse a vhdmap record; returns -1 (ENAMETOOLONG) when an Android-data image path does not fit in image_size. */
extern int bootmenu_vhdmap_parse(const char*data,char*image,size_t image_size,char*source,size_t source_size);
/* Resolve the disk image backing a fat://[block:kernel:dm-N*|vdisk*] EFI path; 0 with empty image for non-mapped disks. */
extern int bootmenu_path_image_at(const char*vhdmap_dir,const char*path,char*image,size_t image_size);
extern int bootmenu_path_image(const char*path,char*image,size_t image_size);
extern int bootmenu_guid_parse(const char*text,uint8_t guid[16]);
extern void bootmenu_guid_text(const uint8_t guid[16],char text[37]);
extern int bootmenu_scan_volumes(bootmenu_volume**volumes,size_t*count);
extern int bootmenu_scan_partitions(const char*type_guid,char(**names)[BOOTMENU_DEVICE_MAX],size_t*count);
extern int bootmenu_volume_path(const bootmenu_volume*volume,const char*path,char*out,size_t size);
extern bool bootmenu_volume_has_file(const bootmenu_volume*volume,const char*path);
/* True when both files on the volume hold the same bytes. */
extern bool bootmenu_volume_same_file(const bootmenu_volume*volume,const char*first,const char*second);
extern int bootmenu_read_file(const char*path,char**data,size_t*length);
extern int bootmenu_list_directory(
	const char*path,int(*visit)(const char*name,void*opaque),void*opaque
);

extern int bootmenu_bls_parse_conf(const char*text,size_t length,bootmenu_bls_conf*conf);
extern int bootmenu_os_release_parse(const char*text,size_t length,bootmenu_os_release*release);
/* Finds a section from the PE headers at the start of a file; offset is within the file. */
extern int bootmenu_pe_section(
	const uint8_t*headers,size_t size,const char*name,size_t*offset,size_t*length
);

extern void bootmenu_wire_write(ipcbus_writer*writer,uint64_t generation,const bootmenu_list*list);
/* Appends the entries in value to list; EPROTO when value is not such a map. */
extern int bootmenu_wire_read(ipcbus_view value,uint64_t*generation,bootmenu_list*list);

extern int bootmenu_scan(bootmenu_list*list);
extern void bootmenu_note_volumes(bootmenu_list*list,const bootmenu_volume*volumes,size_t count);
/*
 * Entries of different volumes with one title get the name of their disk image, volume or device after it, once the
 * list is complete: one of no volume is not changed, but none of the others may look like it.
 */
extern void bootmenu_tell_apart(bootmenu_list*list);

#endif
