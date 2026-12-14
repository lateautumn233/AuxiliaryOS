/* SPDX-License-Identifier: LGPL-3.0-or-later */

#ifndef KERNEL_FS_F2FS_F2FS_H
#define KERNEL_FS_F2FS_F2FS_H

#include"../optical/optical.h"
#include<kernel/crypt/crypto.h>
#include<kernel/fs/fscrypt.h>
#include<kernel/fs/f2fs-ns-store.h>
#include<kernel/fs/unicode.h>

header_func void f2fs_wipe(void*data,size_t size){
	if(data&&size)crypto_memzero(data,size);
}

header_func void f2fs_free(void*data,size_t size){
	f2fs_wipe(data,size);
	free(data);
}

#define F2FS_MAGIC 0xf2f52010U
#define F2FS_BLOCK_SIZE 4096U
#define F2FS_BLOCKS_PER_SEG 512U
#define F2FS_SIT_VBLOCKS_MASK 0x03ffU
#define F2FS_SUPER_OFFSET 1024U
#define F2FS_SUPER_SIZE 3072U
#define F2FS_SUPER_CRC_OFFSET 3068U
#define F2FS_SUPER_DEVS_OFFSET 2201U
#define F2FS_SUPER_QUOTA_OFFSET 2745U
#define F2FS_SUPER_ENCODING_OFFSET 2758U
#define F2FS_ROOT_INO_DEFAULT 3U
#define F2FS_NAME_MAX 255U
#define F2FS_SYMLINK_MAX 4096U
#define F2FS_DIRECTORY_MAX (64U*1024U*1024U)

#define F2FS_NAT_ENTRY_SIZE 9U
#define F2FS_SIT_ENTRY_SIZE 74U
#define F2FS_NAT_ENTRY_PER_BLOCK (F2FS_BLOCK_SIZE/F2FS_NAT_ENTRY_SIZE)
#define F2FS_SIT_ENTRY_PER_BLOCK (F2FS_BLOCK_SIZE/F2FS_SIT_ENTRY_SIZE)
#define F2FS_SUMMARY_SIZE 7U
#define F2FS_SUM_FOOTER_SIZE 5U
#define F2FS_ENTRIES_IN_SUM 512U
#define F2FS_SUM_JOURNAL_SIZE (F2FS_BLOCK_SIZE-F2FS_SUM_FOOTER_SIZE-F2FS_ENTRIES_IN_SUM*F2FS_SUMMARY_SIZE)
#define F2FS_NAT_JOURNAL_ENTRY_SIZE 13U
#define F2FS_SIT_JOURNAL_ENTRY_SIZE 78U

#define F2FS_CP_MIN_CHECKSUM 192U
#define F2FS_CP_CHECKSUM (F2FS_BLOCK_SIZE-4U)
#define F2FS_CP_UMOUNT 0x00000001U
#define F2FS_CP_ORPHAN_PRESENT 0x00000002U
#define F2FS_CP_COMPACT_SUM 0x00000004U
#define F2FS_CP_ERROR 0x00000008U
#define F2FS_CP_FSCK 0x00000010U
#define F2FS_CP_FASTBOOT 0x00000020U
#define F2FS_CP_CRC_RECOVERY 0x00000040U
#define F2FS_CP_NAT_BITS 0x00000080U
#define F2FS_CP_TRIMMED 0x00000100U
#define F2FS_CP_NOCRC_RECOVERY 0x00000200U
#define F2FS_CP_LARGE_NAT_BITMAP 0x00000400U
#define F2FS_CP_QUOTA_NEED_FSCK 0x00000800U
#define F2FS_CP_DISABLED 0x00001000U
#define F2FS_CP_DISABLED_QUICK 0x00002000U
#define F2FS_CP_RESIZEFS 0x00004000U
#define F2FS_CP_KNOWN_FLAGS (F2FS_CP_ORPHAN_PRESENT|F2FS_CP_ERROR|F2FS_CP_FSCK|F2FS_CP_CRC_RECOVERY|F2FS_CP_TRIMMED|F2FS_CP_NOCRC_RECOVERY|F2FS_CP_QUOTA_NEED_FSCK|F2FS_CP_DISABLED|F2FS_CP_DISABLED_QUICK|F2FS_CP_RESIZEFS|F2FS_CP_UMOUNT|F2FS_CP_COMPACT_SUM|F2FS_CP_FASTBOOT|F2FS_CP_NAT_BITS|F2FS_CP_LARGE_NAT_BITMAP)
#define F2FS_CP_SUPPORTED_FLAGS (F2FS_CP_UMOUNT|F2FS_CP_COMPACT_SUM|F2FS_CP_FASTBOOT|\
	F2FS_CP_CRC_RECOVERY|F2FS_CP_TRIMMED|F2FS_CP_NAT_BITS|F2FS_CP_LARGE_NAT_BITMAP)

#define F2FS_FEATURE_ENCRYPT 0x00000001U
#define F2FS_FEATURE_BLKZONED 0x00000002U
#define F2FS_FEATURE_EXTRA_ATTR 0x00000008U
#define F2FS_FEATURE_PRJQUOTA 0x00000010U
#define F2FS_FEATURE_INODE_CHKSUM 0x00000020U
#define F2FS_FEATURE_FLEXIBLE_INLINE_XATTR 0x00000040U
#define F2FS_FEATURE_QUOTA_INO 0x00000080U
#define F2FS_FEATURE_INODE_CRTIME 0x00000100U
#define F2FS_FEATURE_LOST_FOUND 0x00000200U
#define F2FS_FEATURE_VERITY 0x00000400U
#define F2FS_FEATURE_SB_CHKSUM 0x00000800U
#define F2FS_FEATURE_CASEFOLD 0x00001000U
#define F2FS_FEATURE_COMPRESSION 0x00002000U
#define F2FS_FEATURE_RO 0x00004000U
#define F2FS_FEATURE_DEVICE_ALIAS 0x00008000U
#define F2FS_FEATURE_PACKED_SSA 0x00010000U
#define F2FS_ENCODING_UTF8_12_1 1U
#define F2FS_FEATURE_KNOWN (F2FS_FEATURE_ENCRYPT|F2FS_FEATURE_BLKZONED|F2FS_FEATURE_EXTRA_ATTR|F2FS_FEATURE_PRJQUOTA|F2FS_FEATURE_INODE_CHKSUM|F2FS_FEATURE_FLEXIBLE_INLINE_XATTR|F2FS_FEATURE_QUOTA_INO|F2FS_FEATURE_INODE_CRTIME|F2FS_FEATURE_LOST_FOUND|F2FS_FEATURE_VERITY|F2FS_FEATURE_SB_CHKSUM|F2FS_FEATURE_CASEFOLD|F2FS_FEATURE_COMPRESSION|F2FS_FEATURE_RO|F2FS_FEATURE_DEVICE_ALIAS|F2FS_FEATURE_PACKED_SSA)
#define F2FS_FEATURE_PROBE_SUPPORTED (F2FS_FEATURE_ENCRYPT|F2FS_FEATURE_EXTRA_ATTR|F2FS_FEATURE_PRJQUOTA|F2FS_FEATURE_INODE_CHKSUM|F2FS_FEATURE_FLEXIBLE_INLINE_XATTR|F2FS_FEATURE_QUOTA_INO|F2FS_FEATURE_INODE_CRTIME|F2FS_FEATURE_LOST_FOUND|F2FS_FEATURE_VERITY|F2FS_FEATURE_SB_CHKSUM|F2FS_FEATURE_CASEFOLD)

#define F2FS_MAX_QUOTAS 3U
#define F2FS_MAX_STOP_REASON 32U
#define F2FS_MAX_ERRORS 16U

#define F2FS_INLINE_XATTR 0x01U
#define F2FS_INLINE_DATA 0x02U
#define F2FS_INLINE_DENTRY 0x04U
#define F2FS_PIN_FILE 0x40U          /* i_inline: GC never moves the blocks */
#define F2FS_DATA_EXIST 0x08U
#define F2FS_EXTRA_ATTR 0x20U
#define F2FS_CASEFOLD_FL 0x40000000U
#define F2FS_SB_ENCODING_STRICT_MODE 0x0001U
#define F2FS_COMPR_FL 0x00000004U

#define F2FS_XATTR_MAGIC 0xf2f52011U
#define F2FS_XATTR_INDEX_ENCRYPTION 9U

#define F2FS_NULL_ADDR 0x00000000U
#define F2FS_NEW_ADDR 0xffffffffU
#define F2FS_COMPRESS_ADDR 0xfffffffeU
#define F2FS_COMPRESS_LZ4 1U
#define F2FS_COMPRESS_ZSTD 2U
#define F2FS_COMPRESS_HEADER 24U

#define F2FS_INODE_ADDR_OFFSET 360U
#define F2FS_INODE_NID_OFFSET 4052U
#define F2FS_NODE_FOOTER_OFFSET 4072U
#define F2FS_DEF_ADDRS_PER_INODE 923U
#define F2FS_ADDRS_PER_BLOCK 1018U
#define F2FS_DEFAULT_INLINE_XATTR_ADDRS 50U

#define F2FS_DENTRY_BITMAP_SIZE 27U
#define F2FS_DENTRY_RESERVED_SIZE 3U
#define F2FS_DENTRY_SIZE 11U
#define F2FS_DENTRY_PER_BLOCK 214U
#define F2FS_SLOT_SIZE 8U
#define F2FS_DIRECTORY_ENTRIES_MAX 65536U
#define F2FS_HASH_COL_BIT (1ULL<<63)

typedef struct f2fs_nat_entry{
	uint32_t ino;
	uint32_t block;
	uint8_t version;
}f2fs_nat_entry;

typedef struct f2fs_sit_entry{
	uint16_t vblocks;
	uint8_t valid[64];
	uint64_t mtime;
}f2fs_sit_entry;

typedef struct f2fs_nat_journal{
	uint32_t nid;
	f2fs_nat_entry entry;
}f2fs_nat_journal;

typedef struct f2fs_sit_journal{
	uint32_t segno;
	f2fs_sit_entry entry;
}f2fs_sit_journal;

typedef struct f2fs_volume{
	uint32_t feature;
	uint16_t encoding;
	uint16_t encoding_flags;
	uint8_t encryption_level;
	uint32_t root_ino;
	uint32_t segment_count;
	uint32_t segment_count_ckpt;
	uint32_t segment_count_sit;
	uint32_t segment_count_nat;
	uint32_t segment_count_ssa;
	uint32_t segment_count_main;
	uint32_t segs_per_sec;
	uint32_t section_count;
	uint32_t root_reserved;
	uint32_t segment0_blkaddr;
	uint32_t cp_blkaddr;
	uint32_t sit_blkaddr;
	uint32_t nat_blkaddr;
	uint32_t ssa_blkaddr;
	uint32_t main_blkaddr;
	uint32_t cp_payload;
	uint32_t sit_blocks;
	uint32_t nat_blocks;
	uint32_t max_nid;
	uint32_t valid_node_count;
	uint32_t valid_inode_count;
	uint64_t block_count;
	uint64_t user_block_count;
	uint64_t valid_block_count;
	uint64_t cp_version;
	uint32_t free_segment_count;
	uint32_t qf_ino[F2FS_MAX_QUOTAS];
	uint8_t s_errors[F2FS_MAX_ERRORS];
	uint8_t s_stop_reason[F2FS_MAX_STOP_REASON];
	uint8_t uuid[16];
	uint8_t*cp;
	size_t cp_size;
	uint32_t cp_start;
	uint32_t cp_flags;
	uint32_t cp_pack_total;
	uint32_t cp_pack_start;
	uint8_t*sit_bitmap;
	uint8_t*nat_bitmap;
	size_t sit_bitmap_size;
	size_t nat_bitmap_size;
	f2fs_nat_journal*nat_journal;
	size_t nat_journal_count;
	f2fs_sit_journal*sit_journal;
	size_t sit_journal_count;
	mutex write_lock;
	bool write_claim;
	bool write_poisoned;
	bool shrink_recovery;
	uint32_t*orphans;
	size_t orphan_count;
	fscrypt_keyring fscrypt_keys;
	mutex fscrypt_lock;
	fs_unicode_map encoding_map;
}f2fs_volume;

typedef struct f2fs_dirent{
	uint32_t ino;
	uint32_t hash;
	uint8_t length;
	uint8_t type;
	char name[FILE_NAME_MAX];
}f2fs_dirent;

typedef struct f2fs_inode{
	optical_super*super;
	uint8_t*raw;
	f2fs_dirent*entries;
	size_t entry_count;
	size_t entry_capacity;
	uint64_t size;
	uint64_t allocated;
	uint32_t ino;
	uint32_t flags;
	uint32_t direct_addrs;
	uint32_t extra_bytes;
	uint32_t inline_xattr;
	uint16_t mode;
	uint8_t inline_flags;
	uint8_t compress_algorithm;
	uint8_t log_cluster_size;
	uint16_t compress_flag;
	bool encrypted;
	bool truncated;
	bool compressed;
}f2fs_inode;

extern int f2fs_inode_crypt_from_node(optical_super*super,struct f2fs_tx*tx,uint32_t ino,
	const uint8_t*raw,f2fs_inode_crypt_ref**out);
extern int f2fs_prepare_contents(optical_super*super,struct f2fs_tx*tx,const uint8_t*raw,
	uint32_t ino,f2fs_inode_crypt_ref**ref,blk_crypto_key*key);
extern int f2fs_contents_ctx(fscrypt_inode_info*info,const blk_crypto_key*key,
	uint32_t logical,bio_crypt_ctx*ctx);
extern int f2fs_contents_io(optical_super*super,bio_op op,uint32_t block,
	void*page,const bio_crypt_ctx*ctx);
extern int f2fs_crypt_read(f2fs_inode*inode,uint64_t offset,void*data,size_t length);

header_func f2fs_volume*f2fs_volume_of(optical_super*super){
	return super?super->private:NULL;
}

header_func bool f2fs_test_bit(unsigned bit,const uint8_t*bitmap){
	return bitmap[bit/8U]&(0x80U>>(bit&7U));
}

extern uint32_t f2fs_crc32(uint32_t seed,const void*data,size_t length);
extern int f2fs_verify_checkpoint_copy(gendisk*disk,uint32_t start,uint32_t payload,
	uint64_t block_count,uint64_t*version);
extern int f2fs_load_checkpoint(optical_super*super);
extern int f2fs_nat_lookup(optical_super*super,uint32_t nid,f2fs_nat_entry*entry);
extern int f2fs_sit_lookup(optical_super*super,uint32_t segno,f2fs_sit_entry*entry);
extern int f2fs_valid_block(optical_super*super,uint32_t block);
extern int f2fs_node_read(optical_super*super,uint32_t nid,uint8_t*block);
extern int f2fs_load_root(optical_super*super);
extern int f2fs_load(optical_super*super,uint64_t nid,optical_node**node);
extern int f2fs_next(optical_node*directory,uint64_t*cursor,optical_entry*entry);
extern int f2fs_map_block(f2fs_inode*inode,uint32_t logical,uint32_t*block);
/* fn(arg,logical,block) for every block below the file size in order (0: a hole), reading each node block
 * once; a block that is not a valid main-area block in the SIT ends the walk with EIO. */
extern int f2fs_for_each_block(f2fs_inode*inode,int(*fn)(void*arg,uint64_t logical,uint32_t block),void*arg);
extern int f2fs_plain_read(f2fs_inode*inode,uint64_t offset,void*data,size_t length);
extern int f2fs_read(optical_node*node,uint64_t offset,void*data,size_t length);
extern int f2fs_compressed_read(optical_node*node,uint64_t offset,void*data,size_t length);
extern int f2fs_directory_load(optical_node*node,f2fs_inode*inode);
extern int f2fs_file_open(file*parent,file**out,const char*name,file_flag flags);
extern int f2fs_file_create(file*parent,file**out,const char*name,file_flag flags,mode_t mode);
extern int f2fs_file_symlink(file*parent,file**out,const char*name,const char*target);
extern int f2fs_file_remove(file*fo);
extern int f2fs_file_link(file*source,file*parent,const char*name);
extern int f2fs_file_get_nlink(file*fo,unsigned*links);
extern int f2fs_file_move(file*fo,file*folder);
extern int f2fs_file_rename(file*fo,file*folder,const char*name,file*target,unsigned flags);
extern int f2fs_file_truncate(file*fo,uint64_t size);
extern int f2fs_file_readlink(file*fo,char*target,size_t capacity,size_t*used);
extern int f2fs_file_read(file*fo,void*data,size_t len,size_t*done,off_t*pos);
extern int f2fs_file_write(file*fo,const void*data,size_t len,size_t*done,off_t*pos);
extern int f2fs_file_size(file*fo,size_t*size);
extern int f2fs_file_metadata(file*fo,file_metadata*metadata);
extern int f2fs_file_times(file*fo,file_times*times);
extern int f2fs_file_perm(file*fo,file_perm*perm);
extern int f2fs_file_readdir(file*fo,size_t index,char*name,size_t size,file_dirent_info*info);
extern int f2fs_file_statfs(filesystem*fs,struct statfs*st);
extern int f2fs_sync_volume(filesystem*fs);

#endif
