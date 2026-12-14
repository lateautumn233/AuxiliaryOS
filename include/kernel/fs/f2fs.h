/* SPDX-License-Identifier: LGPL-3.0-or-later */
#ifndef KERNEL_FS_F2FS_H
#define KERNEL_FS_F2FS_H
#include<kernel/storage/block.h>
extern int f2fs_readonly_probe(gendisk*disk);
/* Mount a disk read-only for reading arbitrary files (not the strict metadata
 * probe). The caller owns *root_out and closes it to unmount. */
extern int f2fs_mount_readonly(gendisk*disk,struct file**root_out);
/* The 16-byte volume UUID of a mounted f2fs root; needed to derive FBE keys. */
extern int f2fs_get_uuid(struct file*root,uint8_t uuid[16]);
/* The blocks of a regular file of a mounted f2fs: fn(arg,logical,block) for each block below its size in
 * order (0: a hole), every other one checked valid in the SIT. *pinned: F2FS_IOC_SET_PIN_FILE was set. */
extern int f2fs_file_blocks(struct file*fo,int(*fn)(void*arg,uint64_t logical,uint32_t block),void*arg,
	uint64_t*size,bool*pinned);
extern int f2fs_probe_superblock_magic(gendisk *disk);
/* Metadata ciphertext must decode to two coherent superblocks and a clean CP. */
extern int f2fs_verify_default_key(gendisk*disk);
/* Offline only. Zero sections replays a committed shrink. On success the
 * caller may shorten the mapping to *blocks 4096-byte blocks. */
extern int f2fs_shrink(gendisk*disk,uint32_t sections,uint32_t reserve_root,
	uint64_t*blocks);
#endif
