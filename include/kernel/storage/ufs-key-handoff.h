/* SPDX-License-Identifier: LGPL-3.0-or-later */
/*
 * Wrapped inline-crypto keys handed to the next OS on the same boot of the secure world.
 *
 * With qcom_ufs.key_handoff=1, or on a boot with the FBE probe unless that is 0, one page below 4 GiB
 * is reserved for the machine handoff (it is EfiReservedMemoryType in the EFI memory map) and published
 * as the second memory resource of the UFS host controller's _CRS. It is zero, which means no keys,
 * until key-handoff of /system/storage/AndroidData or that parameter is on. Then, while a handoff is
 * prepared it gets the 100-byte ephemeral wrapped keys the read-only FBE probe converted: the userdata
 * metadata key, the DE keys and the CE key if CE is unlocked, with the userdata extent. A handoff that
 * does not happen clears it. They are only usable through this boot's HWKM; no raw key, sw secret or
 * PIN is stored. The next OS copies the page and clears it.
 *
 * Version 2 makes it a 64 KiB region (the _CRS memory resource covers all of it): the first page as
 * before, then from write_offset the write_count ranges of userdata the next OS may write, in data units
 * from the partition start, sorted and disjoint. Unless qcom_ufs.key_handoff_write=0 or next-os-write is
 * off, AuxiliaryOS fills them with the blocks of the pinned VHDX files it mapped on /data after checking
 * each with its own f2fs reader; none means userdata stays read-only.
 *
 * Layout (little endian), shared with the UFS miniport of winvdisks on Windows.
 */
#ifndef KERNEL_STORAGE_UFS_KEY_HANDOFF_H
#define KERNEL_STORAGE_UFS_KEY_HANDOFF_H

#include<stdbool.h>
#include<stddef.h>
#include<stdint.h>
#include<errno.h>
#include<defines.h>

#define UFS_KEY_HANDOFF_MAGIC 0x484B4655U   /* "UFKH" */
#define UFS_KEY_HANDOFF_VERSION 2U
#define UFS_KEY_HANDOFF_PAGE 4096U
#define UFS_KEY_HANDOFF_SIZE 65536U
#define UFS_KEY_HANDOFF_WRITE_OFFSET UFS_KEY_HANDOFF_PAGE
#define UFS_KEY_HANDOFF_WRITE_MAX ((UFS_KEY_HANDOFF_SIZE-UFS_KEY_HANDOFF_WRITE_OFFSET)/8U)
#define UFS_KEY_HANDOFF_ENTRIES 8U
#define UFS_KEY_HANDOFF_WRAPPED_MAX 112U

enum ufs_key_handoff_role{
	UFS_KEY_ROLE_METADATA=1,    /* dm-default-key of userdata, DUN = 4 KiB unit in the partition */
	UFS_KEY_ROLE_DE_SYSTEM=2,   /* unencrypted/key */
	UFS_KEY_ROLE_DE_USER0=3,    /* misc/vold/user_keys/de/0 */
	UFS_KEY_ROLE_CE_USER0=4,
};

typedef struct __attribute__((packed)) ufs_key_handoff_entry{
	uint32_t role;
	uint32_t size;              /* bytes of wrapped */
	uint8_t key_id[16];         /* fscrypt v2 key identifier, zero for the metadata key */
	uint8_t wrapped[UFS_KEY_HANDOFF_WRAPPED_MAX];
}ufs_key_handoff_entry;

typedef struct __attribute__((packed)) ufs_key_handoff{
	uint32_t magic;
	uint16_t version;
	uint16_t header_size;       /* offsetof(entries) */
	uint32_t count;
	uint32_t lun;               /* SCSI LUN of the userdata partition */
	uint64_t start_sector;      /* partition start in 512-byte sectors */
	uint64_t sectors;           /* partition length in 512-byte sectors */
	uint32_t data_unit;         /* crypto data unit size in bytes (4096) */
	uint8_t partition_guid[16]; /* GPT unique partition GUID, on-disk byte order */
	uint32_t write_offset;      /* byte offset of the writable ranges in the region */
	uint32_t write_count;       /* ranges there, 0: userdata is read-only */
	uint32_t reserved;
	ufs_key_handoff_entry entries[UFS_KEY_HANDOFF_ENTRIES];
}ufs_key_handoff;

/* A run of userdata the next OS may write: data units (data_unit bytes) from the partition start. */
typedef struct __attribute__((packed)) ufs_key_handoff_range{
	uint32_t start;
	uint32_t count;
}ufs_key_handoff_range;

_Static_assert(sizeof(ufs_key_handoff_entry)==136,"handoff entry layout");
_Static_assert(sizeof(ufs_key_handoff)<=UFS_KEY_HANDOFF_WRITE_OFFSET,"handoff header fits its page");
_Static_assert(sizeof(ufs_key_handoff_range)==8,"handoff range layout");

struct gendisk;

#ifdef CONFIG_UFS
extern bool qcom_ufs_key_handoff_enabled(void);
/* A switch of its own: only then may the next OS write any of userdata. */
extern bool qcom_ufs_key_handoff_write_enabled(void);
/* Switch both and clear the region; EPERM for write without keys. The caller checked who asks. */
extern int qcom_ufs_key_handoff_select(bool keys,bool write);
/* Wipe the region, which stays reserved. */
extern void qcom_ufs_key_handoff_clear(void);
/*
 * For the ACPI tables: the page to describe, reserved and all zero if the handoff may still be
 * switched on during this boot. ENOTSUP if not, or if the boot parameter is 0.
 */
extern int qcom_ufs_key_handoff_describe(uint64_t*physical);
/* Reserve the page on first use; 0 and its physical address, or errno. */
extern int qcom_ufs_key_handoff_page(uint64_t*physical);
/* Record the userdata extent; must precede the first key. */
extern int qcom_ufs_key_handoff_disk(const struct gendisk*userdata);
extern int qcom_ufs_key_handoff_add(uint32_t role,const uint8_t*wrapped,size_t size,const uint8_t key_id[16]);
/* Validate sorted, disjoint writable ranges against max_units. */
extern int qcom_ufs_key_handoff_validate_ranges(const ufs_key_handoff_range*ranges,uint32_t count,uint64_t max_units);
/* Replace the writable ranges (sorted, disjoint, inside the recorded userdata extent). */
extern int qcom_ufs_key_handoff_writable(const ufs_key_handoff_range*ranges,uint32_t count);
#else
header_func bool qcom_ufs_key_handoff_enabled(void){return false;}
header_func bool qcom_ufs_key_handoff_write_enabled(void){return false;}
header_func int qcom_ufs_key_handoff_select(bool keys,bool write){return keys||write?ENOTSUP:0;}
header_func void qcom_ufs_key_handoff_clear(void){}
header_func int qcom_ufs_key_handoff_describe(uint64_t*physical){(void)physical;return ENOTSUP;}
header_func int qcom_ufs_key_handoff_page(uint64_t*physical){(void)physical;return ENOTSUP;}
header_func int qcom_ufs_key_handoff_disk(const struct gendisk*userdata){(void)userdata;return ENOTSUP;}
header_func int qcom_ufs_key_handoff_add(uint32_t role,const uint8_t*wrapped,size_t size,const uint8_t key_id[16]){
	(void)role;(void)wrapped;(void)size;(void)key_id;return ENOTSUP;
}
header_func int qcom_ufs_key_handoff_validate_ranges(const ufs_key_handoff_range*ranges,uint32_t count,uint64_t max_units){
	(void)ranges;(void)count;(void)max_units;return ENOTSUP;
}
header_func int qcom_ufs_key_handoff_writable(const ufs_key_handoff_range*ranges,uint32_t count){
	(void)ranges;(void)count;return ENOTSUP;
}
#endif

#endif
