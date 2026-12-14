/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef KERNEL_STORAGE_UFS_READONLY_H
#define KERNEL_STORAGE_UFS_READONLY_H
#include<kernel/storage/block.h>

typedef enum qcom_ufs_write_window_stage{
	QCOM_UFS_WRITE_WINDOW_USERDATA=1,
	QCOM_UFS_WRITE_WINDOW_GPT,
	QCOM_UFS_WRITE_WINDOW_AUXOS_META,
	QCOM_UFS_WRITE_WINDOW_S11,
}qcom_ufs_write_window_stage;

/* All S11 coordinates are absolute 512-byte LBAs on target_lun. */
#define QCOM_UFS_S11_MAX_RANGES 8U

typedef struct qcom_ufs_s11_range{
	sector_t start;
	sector_t sectors;
}qcom_ufs_s11_range;

typedef struct qcom_ufs_s11_window{
	sector_t new_end;
	sector_t old_end;
	unsigned target_lun;
	uint32_t range_count;
	qcom_ufs_s11_range ranges[QCOM_UFS_S11_MAX_RANGES];
}qcom_ufs_s11_window;

#define QCOM_UFS_USERDATA_NAME_MAX 36U

typedef struct qcom_ufs_fs_verified_info{
	/* Absolute 512-byte LBA of the last block the S10 verifier accepted. */
	sector_t fs_end;
	unsigned target_lun;
	uint8_t userdata_name_len;
	char userdata_name[QCOM_UFS_USERDATA_NAME_MAX+1U];
	uint8_t userdata_guid[16];
}qcom_ufs_fs_verified_info;

typedef struct qcom_ufs_write_window_handle qcom_ufs_write_window_handle;
typedef struct qcom_ufs_fs_verified_token qcom_ufs_fs_verified_token;
typedef struct qcom_ufs_fs_verifier qcom_ufs_fs_verifier;

/* These opaque objects are kernel-owned; callers must never free them. */

typedef enum qcom_ufs_readonly_reason{
	QCOM_UFS_RO_REASON_NONE,
	QCOM_UFS_RO_REASON_WRONG_ROOT,
	QCOM_UFS_RO_REASON_WRONG_STAGE,
	QCOM_UFS_RO_REASON_NOT_FS_VERIFIED,
	QCOM_UFS_RO_REASON_USERDATA_PARSE,
	QCOM_UFS_RO_REASON_OUT_OF_RANGE,
	QCOM_UFS_RO_REASON_OVERLAP,
	QCOM_UFS_RO_REASON_DENIED_PARTITION,
	QCOM_UFS_RO_REASON_HANDLE,
	QCOM_UFS_RO_REASON_CLOSED,
	QCOM_UFS_RO_REASON_BUSY,
	QCOM_UFS_RO_REASON_UNMAP,
	QCOM_UFS_RO_REASON_RPMB,
	QCOM_UFS_RO_REASON_BIO_DIRECT,
	QCOM_UFS_RO_REASON_COMMAND,
}qcom_ufs_readonly_reason;

#ifdef CONFIG_UFS
extern bool qcom_ufs_readonly_ready(gendisk*disk);
extern bool qcom_ufs_readonly_userdata(const gendisk*disk,const char*partuuid);
extern bool qcom_ufs_readonly_metadata(const gendisk*metadata,const gendisk*userdata,const char*partuuid);
extern int qcom_ufs_readonly_bind(gendisk*disk,const blk_crypto_key*key);
extern int qcom_ufs_readonly_bind_fbe(gendisk*disk,const blk_crypto_key*key);
extern int qcom_ufs_readonly_finish(gendisk*disk,const blk_crypto_key*key);
extern int qcom_ufs_readonly_retain(gendisk*disk,const blk_crypto_key*key);
extern int qcom_ufs_readonly_arm_fs_verified(gendisk*disk,
	const blk_crypto_key*key,const void*owner,qcom_ufs_fs_verifier**verifier);
extern int qcom_ufs_readonly_disarm_fs_verified(gendisk*disk,
	qcom_ufs_fs_verifier*verifier);
extern int qcom_ufs_readonly_begin_fs_verified(gendisk*disk,
	qcom_ufs_fs_verifier*verifier,const qcom_ufs_fs_verified_info*info,
	qcom_ufs_fs_verified_token**token);
extern int qcom_ufs_readonly_commit_fs_verified(gendisk*disk,
	qcom_ufs_fs_verified_token*token);
extern int qcom_ufs_readonly_open_window(gendisk*disk,
	const void*owner,qcom_ufs_write_window_stage stage,sector_t start,sector_t sectors,
	qcom_ufs_write_window_handle**handle);
/*
 * Open the one-shot S11 window after the trusted S10 verifier publishes
 * FS_VERIFIED.  target_lun selects the only whole disk that may carry the
 * unique userdata partition; all other LUs and both GPT copies stay read-only.
 * The caller lists each approved staging range in [new_end,old_end), and a
 * SCSI command must remain wholly inside one listed userdata range.
 */
extern int qcom_ufs_readonly_open_s11_window(gendisk*disk,
	qcom_ufs_fs_verified_token*token,const qcom_ufs_s11_window*window,
	qcom_ufs_write_window_handle**handle);
extern int qcom_ufs_readonly_close_window(qcom_ufs_write_window_handle*handle);
extern bool qcom_ufs_readonly_window_allows(gendisk*disk);
extern qcom_ufs_readonly_reason qcom_ufs_readonly_last_reason(gendisk*disk);
#else
header_func bool qcom_ufs_readonly_ready(gendisk*disk){(void)disk;return false;}
header_func bool qcom_ufs_readonly_userdata(const gendisk*d,const char*uuid){(void)d;(void)uuid;return false;}
header_func bool qcom_ufs_readonly_metadata(const gendisk*m,const gendisk*u,const char*uuid){(void)m;(void)u;(void)uuid;return false;}
header_func int qcom_ufs_readonly_bind(gendisk*disk,const blk_crypto_key*key){(void)disk;(void)key;return ENOTSUP;}
header_func int qcom_ufs_readonly_bind_fbe(gendisk*disk,const blk_crypto_key*key){(void)disk;(void)key;return ENOTSUP;}
header_func int qcom_ufs_readonly_finish(gendisk*disk,const blk_crypto_key*key){(void)disk;(void)key;return ENOTSUP;}
header_func int qcom_ufs_readonly_retain(gendisk*disk,const blk_crypto_key*key){(void)disk;(void)key;return ENOTSUP;}
header_func int qcom_ufs_readonly_arm_fs_verified(gendisk*disk,
	const blk_crypto_key*key,const void*owner,qcom_ufs_fs_verifier**verifier){
	(void)disk;(void)key;(void)owner;(void)verifier;return ENOTSUP;
}
header_func int qcom_ufs_readonly_disarm_fs_verified(gendisk*disk,
	qcom_ufs_fs_verifier*verifier){
	(void)disk;(void)verifier;return ENOTSUP;
}
header_func int qcom_ufs_readonly_begin_fs_verified(gendisk*disk,
	qcom_ufs_fs_verifier*verifier,const qcom_ufs_fs_verified_info*info,
	qcom_ufs_fs_verified_token**token){
	(void)disk;(void)verifier;(void)info;(void)token;return ENOTSUP;
}
header_func int qcom_ufs_readonly_commit_fs_verified(gendisk*disk,
	qcom_ufs_fs_verified_token*token){
	(void)disk;(void)token;return ENOTSUP;
}
header_func int qcom_ufs_readonly_open_window(gendisk*disk,
	const void*owner,qcom_ufs_write_window_stage stage,sector_t start,sector_t sectors,
	qcom_ufs_write_window_handle**handle){
	(void)disk;(void)owner;(void)stage;(void)start;(void)sectors;(void)handle;return ENOTSUP;
}
header_func int qcom_ufs_readonly_open_s11_window(gendisk*disk,
	qcom_ufs_fs_verified_token*token,const qcom_ufs_s11_window*window,
	qcom_ufs_write_window_handle**handle){
	(void)disk;(void)token;(void)window;(void)handle;return ENOTSUP;
}
header_func int qcom_ufs_readonly_close_window(qcom_ufs_write_window_handle*handle){
	(void)handle;return ENOTSUP;
}
header_func bool qcom_ufs_readonly_window_allows(gendisk*disk){(void)disk;return false;}
header_func qcom_ufs_readonly_reason qcom_ufs_readonly_last_reason(gendisk*disk){
	(void)disk;return QCOM_UFS_RO_REASON_COMMAND;
}
#endif
#endif
