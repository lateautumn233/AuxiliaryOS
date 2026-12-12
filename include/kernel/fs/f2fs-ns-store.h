/* SPDX-License-Identifier: LGPL-3.0-or-later */
#ifndef KERNEL_FS_F2FS_NS_STORE_H
#define KERNEL_FS_F2FS_NS_STORE_H
#include <stdint.h>
#include <stddef.h>
#include <sys/stat.h>
#include <kernel/fs/fscrypt.h>

typedef struct f2fs_ns_inode f2fs_ns_inode;
typedef struct f2fs_ns_dir_info f2fs_ns_dir_info;
typedef struct f2fs_ns_name f2fs_ns_name;
struct optical_super;
struct f2fs_tx;

/* A per-inode crypto state prepared from the on-disk context xattr. */
typedef struct f2fs_inode_crypt_ref{
	uint32_t ino;
	struct optical_super*super;
	fscrypt_inode_info*info;
}f2fs_inode_crypt_ref;

/* P4 uses the live F2FS mount's optical_super (filesystem.userdata).
 * add/remove take volume->fscrypt_lock internally. P2c acquires write_lock
 * via transaction begin before obtaining any crypto reference. Never begin
 * a transaction or add/remove a key while holding a crypto reference. */
extern int f2fs_fscrypt_key_add(struct optical_super*super,const void*raw,
	size_t raw_size,const uint8_t expected[FSCRYPT_KEY_IDENTIFIER_SIZE],
	uint8_t identifier[FSCRYPT_KEY_IDENTIFIER_SIZE]);
/* Add a hardware-wrapped master key: raw is its software secret, hw_key the
 * wrapped blk-crypto key an ICE keyslot holds for contents. */
extern int f2fs_fscrypt_key_add_hw_wrapped(struct optical_super*super,const void*raw,
	size_t raw_size,const struct blk_crypto_key*hw_key,
	const uint8_t expected[FSCRYPT_KEY_IDENTIFIER_SIZE],
	uint8_t identifier[FSCRYPT_KEY_IDENTIFIER_SIZE]);
extern int f2fs_fscrypt_key_remove(struct optical_super*super,
	const uint8_t identifier[FSCRYPT_KEY_IDENTIFIER_SIZE]);

/* Requires an active transaction. Plaintext returns ENODATA. A successful
 * reference holds the per-filesystem crypto lock until put and must be put
 * before the transaction completes. */
extern int f2fs_inode_crypt_get(struct optical_super*super,struct f2fs_tx*tx,
	uint32_t ino,f2fs_inode_crypt_ref**out);
extern void f2fs_inode_crypt_put(f2fs_inode_crypt_ref*ref);

typedef struct f2fs_ns_store_ops{
	void*ctx;
	int(*begin)(void*ctx);
	void(*abort)(void*ctx);
	int(*commit)(void*ctx,uint32_t flags);
	int(*inode_get)(void*ctx,uint32_t ino,f2fs_ns_inode*inode);
	int(*inode_create)(void*ctx,uint32_t parent,mode_t mode,f2fs_ns_inode*inode);
	int(*inode_write)(void*ctx,const f2fs_ns_inode*inode);
	int(*inode_drop)(void*ctx,uint32_t ino);
	int(*inode_orphan)(void*ctx,uint32_t ino);
	int(*dir_info)(void*ctx,uint32_t ino,f2fs_ns_dir_info*info);
	int(*dir_read)(void*ctx,uint32_t ino,uint32_t block,void*data,size_t bytes);
	int(*dir_write)(void*ctx,uint32_t ino,uint32_t block,const void*data,size_t bytes);
	int(*dir_resize)(void*ctx,uint32_t ino,uint64_t size);
	int(*dir_convert_inline)(void*ctx,uint32_t ino,const void*old_data,
		size_t old_bytes,void*new_data,size_t new_bytes);
	int(*data_write)(void*ctx,uint32_t ino,uint64_t offset,
		const void*data,size_t bytes);
	int(*data_truncate)(void*ctx,uint32_t ino,uint64_t size);
	int(*xattr_set)(void*ctx,uint32_t ino,uint8_t index,const uint8_t*name,
		size_t name_length,const void*value,size_t value_length,unsigned flags);
	int(*xattr_remove)(void*ctx,uint32_t ino,uint8_t index,const uint8_t*name,
		size_t name_length);
	int(*prepare_name)(void*ctx,uint32_t dir,const uint8_t*name,size_t length,
		f2fs_ns_name*prepared);
	int(*prepare_context)(void*ctx,uint32_t parent,uint32_t ino,
		fscrypt_context_info*context);
	/* Called with the new symlink inode after its context xattr is staged. */
	int(*prepare_symlink)(void*ctx,uint32_t ino,const uint8_t*target,
		size_t length,uint8_t*out,size_t capacity,size_t*used);
	int(*write_encoded_symlink)(void*ctx,uint32_t ino,const void*payload,size_t size);
}f2fs_ns_store_ops;
#endif
