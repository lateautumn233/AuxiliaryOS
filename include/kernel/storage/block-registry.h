/* SPDX-License-Identifier: LGPL-3.0-or-later */

#ifndef KERNEL_STORAGE_BLOCK_REGISTRY_H
#define KERNEL_STORAGE_BLOCK_REGISTRY_H

#include<kernel/storage/block.h>
#include<kernel/core/sections.h>
#include<kernel/core/initdata.h>

typedef enum blk_disk_capability{
	BLK_DISK_CAP_READ=1U<<0,
	BLK_DISK_CAP_WRITE=1U<<1,
	BLK_DISK_CAP_FLUSH=1U<<2,
	BLK_DISK_CAP_RESET=1U<<3,
	BLK_DISK_CAP_PHYSICAL_GEOMETRY=1U<<4,
	BLK_DISK_CAP_DISCARD=1U<<5,
	BLK_DISK_CAP_SECURE_ERASE=1U<<6,
}blk_disk_capability;

typedef struct blk_disk_record{
	uint64_t id;
	uint64_t parent_id;
	uint64_t diskseq;
	uint64_t read_bytes,write_bytes,read_ops,write_ops,errors;
	/* Media incarnation; policy-only changes do not invalidate cached MediaId. */
	uint64_t generation;
	dev_t dev;
	char name[FILE_NAME_MAX];
	char part_label[FILE_NAME_MAX];
	/* Core sectors are always 512 bytes; native geometry is explicit below. */
	sector_t capacity;
	sector_t start_sector;
	unsigned logical_block_size;
	unsigned physical_block_size;
	unsigned io_align;
	unsigned minimum_io_size;
	unsigned optimal_io_size;
	unsigned alignment_offset;
	sector_t max_discard_sectors;
	unsigned discard_granularity;
	sector_t max_secure_erase_sectors;
	unsigned secure_erase_granularity;
	bool read_only;
	bool discard_zeroes;
	bool removable;
	bool media_present;
	bool write_caching;
	bool protection_valid;
	bool write_protected;
	bool boot_lun_valid;
	bool boot_lun_enabled;
	uint8_t boot_lun;
	uint32_t ufs_device_descriptor_crc;
	uint32_t ufs_unit_descriptor_crc;
	bool lun_valid;
	uint8_t lun;
	blk_disk_capability capabilities;
	blk_partition_info partition;
	blk_disk_identity identity;
}blk_disk_record;

typedef enum blk_registry_event{
	BLK_DISK_ADDED,
	BLK_DISK_REMOVING,
	BLK_DISK_REMOVED,
	BLK_DISK_MEDIA_CHANGED,
	BLK_DISK_POLICY_CHANGED,
}blk_registry_event;

typedef void(*blk_registry_observer)(uint64_t generation,uint64_t id,blk_registry_event event);

/*
 * Observers run in task context outside registry/lifetime locks. REMOVING
 * means a removal attempt hit a pin; the disk stays published for a retry.
 */
#define REGISTER_BLOCK_OBSERVER(_name,_callback) \
	INITDATA(block_observer_##_name,INITDATA_BLOCK_OBSERVER,_callback)

extern int blk_registry_snapshot(blk_disk_record*records,size_t capacity,size_t*written,size_t*total);
extern int blk_disk_tree_snapshot(uint64_t id,uint64_t generation,blk_disk_record*records,
	size_t capacity,size_t*written,size_t*total);
extern uint64_t blk_registry_generation(void);
#ifdef CONFIG_FULL_SELFTEST
typedef void(*blk_registry_snapshot_test_hook)(void*context);
extern void blk_registry_test_set_snapshot_hook(blk_registry_snapshot_test_hook hook,void*context);
#endif
extern uint64_t blk_disk_sequence(gendisk*disk);
extern void blk_disk_bump_partition_generation(gendisk*disk);

/* Every successful lookup owns a temporary disk and parent opener pin. */
extern gendisk*blk_disk_get_by_id(uint64_t id);
extern gendisk*blk_disk_get(gendisk*disk);
extern gendisk*blk_disk_probe_get_by_id(uint64_t id);
extern void blk_disk_probe_put(gendisk*disk);
extern void blk_disk_probe_stop(gendisk*disk);
extern gendisk*blk_disk_get_by_dev(dev_t dev);
/* Caller holds a lookup pin or driver ownership throughout this operation. */
extern int blk_disk_record_get(gendisk*disk,blk_disk_record*record);

/*
 * Drivers change published fields under lifetime_lock, then release it before
 * publishing a generation change in task context (never in IRQ context).
 * notify_change identifies actual media replacement, geometry or presence;
 * notify_policy_change updates inventory without changing the media incarnation.
 * Partition geometry must remain consistent; observers may acquire mutexes.
 */
extern void blk_disk_notify_change(gendisk*disk);
extern void blk_disk_notify_policy_change(gendisk*disk);
/* Serialize media identity checks with media replacement publication. */
extern void blk_disk_media_transaction_begin(gendisk*disk);
extern void blk_disk_media_transaction_end(gendisk*disk);
extern bool blk_readonly_ram_loop(gendisk*disk);
extern bool blk_disk_read_only(gendisk*disk);
extern bool blk_disk_media_present(gendisk*disk);
/* Zero denotes an untracked disk; never manufacture a media identity for it. */
extern uint64_t blk_disk_media_generation(gendisk*disk);
/* On success hold the medium stable through a memory copy; do no I/O. */
extern int blk_disk_media_read_lock(gendisk*disk,uint64_t generation);
extern void blk_disk_media_read_unlock(gendisk*disk);
extern bool blk_raw_write_protected(gendisk*disk);
/* A privileged ipcbus switch; mounted media stay protected by default. */
extern bool blk_raw_write_while_mounted_allowed(void);
extern void blk_raw_write_set_while_mounted_allowed(bool allowed);
extern bool blk_raw_write_is_unprotected(gendisk*disk,void*token);
extern bool blk_write_protected_range(gendisk*disk,sector_t start,sector_t count);
extern bool blk_write_protected_range_owner(gendisk*disk,sector_t start,sector_t count,void*owner);
extern int blk_disk_set_read_only(gendisk*disk,bool read_only);

/*
 * Serialize a complete raw RMW operation across all partitions and domains.
 * token must be unique for this operation; end is required after begin succeeds.
 * Whole-parent claims conservatively protect every mounted sibling partition.
 * Temporary raw claims never generate registry observer callbacks.
 */
extern int blk_raw_write_begin(gendisk*disk,void*token);
extern int blk_raw_erase_begin(gendisk*disk,void*token);
extern void blk_raw_write_end(gendisk*disk,void*token);

#endif
