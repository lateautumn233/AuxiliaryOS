/* SPDX-License-Identifier: LGPL-3.0-or-later */
#ifndef KERNEL_STORAGE_CRYPTO_READONLY_H
#define KERNEL_STORAGE_CRYPTO_READONLY_H
#include<kernel/storage/block.h>

/* Beyond the metadata key, a view can carry per-file FBE content keys: one for
 * system DE, user DE and user CE. The view forwards a read tagged with an FBE
 * crypt_ctx through that key; an untagged read uses the metadata key. */
#define BLK_CRYPTO_READONLY_MAX_FBE_KEYS 3U

typedef struct blk_crypto_readonly{
	gendisk disk;
	request_queue queue;
	blk_crypto_profile passthrough_profile;
	gendisk*source;
	blk_crypto_key key;
	blk_crypto_keyslot*slot;
	blk_crypto_key fbe_keys[BLK_CRYPTO_READONLY_MAX_FBE_KEYS];
	blk_crypto_keyslot*fbe_slots[BLK_CRYPTO_READONLY_MAX_FBE_KEYS];
	bool fbe_attempted[BLK_CRYPTO_READONLY_MAX_FBE_KEYS];
	unsigned fbe_count;
	int teardown_error;
	bool attempted,started;
}blk_crypto_readonly;

/* The caller pins source and this object through successful destruction. */
extern int blk_crypto_readonly_init(blk_crypto_readonly*view,gendisk*source,const uint8_t*key,size_t size);
extern int blk_crypto_readonly_start(blk_crypto_readonly*view);
/* Register and program one per-file FBE content key (100-byte wrapped). The
 * returned key pointer is the one f2fs must set in its content crypt_ctx. */
extern int blk_crypto_readonly_init_fbe_key(blk_crypto_readonly*view,const uint8_t*key,size_t size,
	unsigned*index_out,const blk_crypto_key**key_out);
extern int blk_crypto_readonly_start_fbe_key(blk_crypto_readonly*view,unsigned index);
extern int blk_crypto_readonly_destroy(blk_crypto_readonly*view);
#endif
