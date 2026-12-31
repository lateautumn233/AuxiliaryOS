/* SPDX-License-Identifier: LGPL-3.0-or-later
 *
 * Device mapper: block devices assembled from a table of targets, each
 * mapping a run of the device's sectors somewhere else, as Linux dm does.
 * Devices are named dm-N and may carry a partition label, so that
 * block:partlabel: lookups find them like any GPT partition.
 */

#ifndef _KERNEL_STORAGE_DEVICE_MAPPER_H
#define _KERNEL_STORAGE_DEVICE_MAPPER_H

#include<stdbool.h>
#include<stddef.h>
#include<stdint.h>
#include<kernel/storage/block.h>
#include<kernel/core/initdata.h>

#define DM_MAJOR 253U
#define DM_DEVICES_MAX 64U
#define DM_MAX_STR_SIZE 4096U
#define DM_MAX_TARGETS 65536U	/* a fragmented disk image takes one per extent */
#define DM_TARGET_MAX_ARGS 32U

typedef struct dm_target dm_target;
typedef struct dm_target_type dm_target_type;
struct file_read_guard;
struct file;

typedef struct dm_default_key_params{
	uint64_t iv_offset,dun_start;
	uint32_t sector_size;
	bool wrapped_key,skip,iv_large_sectors,allow_discards;
}dm_default_key_params;

typedef struct dm_default_key_binding{
	sector_t start,offset,backing_start;
	uint64_t backing_diskseq,backing_media_generation;
	blk_partition_info backing_partition;
	dm_default_key_params params;
	/* Published only by a successful Detach; a failed one leaves it untouched. */
	const blk_crypto_key*key;
	blk_crypto_key*owned_key;
	blk_crypto_profile*crypto_profile;
	blk_crypto_keyslot*crypto_keyslot;
	bool read_only,valid;
	char label[FILE_NAME_MAX];
}dm_default_key_binding;

struct dm_target_type{
	const char*name;
	int(*ctr)(dm_target*target,unsigned argc,char**argv,char*error,size_t error_size);
	int(*status)(dm_target*target,char*out,size_t size);
	int(*table)(dm_target*target,char*out,size_t size);
	/* Move bytes at sector, counted from the start of the target, to or from data. */
	int(*io)(dm_target*target,bio*bio,sector_t sector,void*data,size_t bytes,size_t bio_offset);
	int(*flush)(dm_target*target);
	bool(*flush_supported)(dm_target*target);
	/*
	 * Complete every operation that may fail before the disk is unregistered.
	 * A poisoned wrapped profile keeps the mapping registered and queryable;
	 * dm_remove()/Detach then return the poison errno until reboot.
	 */
	int(*prepare_release)(dm_target*target);
	/* Drop what the target holds; zero only after every resource is released. */
	int(*release)(dm_target*target);
};

/*
 * Positions count 512-byte units, the block layer's addressing unit as in
 * Linux, whatever the hardware block size. A device's logical block size
 * is the largest of its targets' devices (4096 on UFS), and every target
 * boundary must fall on such a block, so I/O reaches 4 KiB devices whole.
 */
struct dm_target{
	sector_t start;
	sector_t length;
	const dm_target_type*type;
	/* linear: the referenced device and the sector the target starts at on it. */
	gendisk*device;
	sector_t offset;
	void*private;
	struct file_read_guard*pinned_guard;	/* linear over a file: its blocks stay in place */
	unsigned block_size;
	const blk_crypto_key*crypto_key;
	blk_crypto_key*owned_crypto_key;
	blk_crypto_profile*crypto_profile;
	blk_crypto_keyslot*crypto_keyslot;
	dm_default_key_params default_key;
};

extern const dm_target_type dm_linear_target;
extern const dm_target_type dm_zero_target;
extern const dm_target_type dm_default_key_target;

#define REGISTER_DM_TARGET(_name,_target) \
	INITDATA(dm_target_##_name,INITDATA_DM_TARGET,&(_target))

extern const dm_target_type*dm_target_type_lookup(const char*name);
extern int dm_target_from_string(
	sector_t start,sector_t length,const char*type,const char*args,dm_target*out
);

/* Parse the frozen default-key target parameter string without key material. */
extern int dm_default_key_parse_params(const char*text,size_t size,
	dm_default_key_params*params);

/*
 * Fill target with a linear mapping onto device. The target takes over a
 * reference the caller holds on device (blk_disk_get_*), and releases it
 * with the mapped device; on failure the caller keeps it.
 */
extern int dm_target_linear(dm_target*target,sector_t start,sector_t length,gendisk*device,sector_t offset);
extern void dm_target_zero(dm_target*target,sector_t start,sector_t length);
extern int dm_target_default_key(dm_target*target,sector_t start,sector_t length,
	gendisk*device,sector_t offset,const dm_default_key_params*params,
	const blk_crypto_key*key);
extern int dm_target_destroy(dm_target*target);
extern int dm_default_key_resize(gendisk*disk,sector_t length);
extern int dm_default_key_detach(gendisk*disk,dm_default_key_binding*binding);
extern int dm_default_key_binding_close(dm_default_key_binding*binding);
extern int dm_default_key_rebind(dm_default_key_binding*binding,gendisk**device,
	sector_t start,sector_t length,sector_t offset,const dm_default_key_params*params,
	const blk_crypto_key*key,gendisk**out);
extern int dm_default_key_adopt_owned_key(gendisk*disk,blk_crypto_key*key);
extern void dm_default_key_binding_release(dm_default_key_binding*binding);

/*
 * Create dm-N from count targets that cover the device from sector 0 without
 * gaps. name is the non-empty Linux dm name; uuid is optional but non-empty
 * when supplied. On success the table is copied and target references move
 * to the device. On failure the caller retains ownership and must release
 * its targets. A writable device needs every linear target's device writable.
 * This is a kernel-internal API. A userspace entry must check the global-root
 * identity itself: /dev/mapper/control does, and so must D3's ipcbus handler.
 */
extern int dm_create(const char*name,const char*uuid,dm_target*targets,size_t count,bool read_only,gendisk**out);
/* partitions: scan the mapped disk for a partition table (a VHDX's virtual disk) */
extern int dm_create_flags(const char*name,const char*uuid,dm_target*targets,size_t count,
	bool read_only,bool partitions,gendisk**out);
/* A read-only logical partition of super. Nothing that userspace has mapped is marked as one, whatever its name. */
extern int dm_create_logical(const char*name,dm_target*targets,size_t count,const gendisk*super,gendisk**out);
/* Kernel-internal counterpart, under the same rule; EBUSY while the device is open. */
extern int dm_remove(gendisk*disk);

/* kernel/drivers/storage/dm/android-super.c: map the logical partitions of a "super" partition. */
extern int dm_android_super_scan(gendisk*super);

extern int dm_for_each_target(gendisk*disk,int(*fn)(void*arg,const dm_target*target),void*arg);
typedef void(*dm_pinned_map_hook)(gendisk*disk,struct file*fo,bool active);
extern void dm_register_pinned_map_hook(dm_pinned_map_hook hook);
/* Tell the hook of every map in use again; EBUSY while one is being changed. */
extern int dm_replay_pinned_maps(void);
#endif
