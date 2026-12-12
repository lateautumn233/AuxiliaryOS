/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _KERNEL_FS_FSCRYPT_H
#define _KERNEL_FS_FSCRYPT_H

#include<stdbool.h>
#include<stddef.h>
#include<stdint.h>

typedef struct fscrypt_master_key fscrypt_master_key;
typedef struct blk_crypto_key blk_crypto_key;
struct file;

#define FSCRYPT_CONTEXT_V1 1U
#define FSCRYPT_CONTEXT_V2 2U
#define FSCRYPT_POLICY_V1 0U
#define FSCRYPT_POLICY_V2 2U
#define FSCRYPT_CONTEXT_V1_SIZE 28U
#define FSCRYPT_CONTEXT_V2_SIZE 40U
#define FSCRYPT_POLICY_V1_SIZE 12U
#define FSCRYPT_POLICY_V2_SIZE 24U
#define FSCRYPT_KEY_DESCRIPTOR_SIZE 8U
#define FSCRYPT_KEY_IDENTIFIER_SIZE 16U
#define FSCRYPT_FILE_NONCE_SIZE 16U
#define FSCRYPT_NOKEY_PREFIX_SIZE 149U
#define FSCRYPT_NOKEY_DIGEST_SIZE 32U
#define FSCRYPT_NOKEY_NAME_MAX 252U

#define FSCRYPT_MODE_AES_256_XTS 1U
#define FSCRYPT_MODE_AES_256_CTS 4U
#define FSCRYPT_MODE_AES_128_CBC 5U
#define FSCRYPT_MODE_AES_128_CTS 6U
#define FSCRYPT_MODE_SM4_XTS 7U
#define FSCRYPT_MODE_SM4_CTS 8U
#define FSCRYPT_MODE_ADIANTUM 9U
#define FSCRYPT_MODE_AES_256_HCTR2 10U

#define FSCRYPT_POLICY_FLAGS_PAD_MASK 0x03U
#define FSCRYPT_POLICY_FLAG_DIRECT_KEY 0x04U
#define FSCRYPT_POLICY_FLAG_IV_INO_LBLK_64 0x08U
#define FSCRYPT_POLICY_FLAG_IV_INO_LBLK_32 0x10U
#define FSCRYPT_MIN_DATA_UNIT_BITS 9U
#define FSCRYPT_IV_INO_MAX_DUN_BITS 32U

typedef struct fscrypt_policy_info{
	/* Policy v1 is zero even when the inode context version is one. */
	uint8_t version,contents_mode,filenames_mode,flags;
	uint8_t log2_data_unit_size,reserved[3];
	uint8_t key_reference[FSCRYPT_KEY_IDENTIFIER_SIZE];
	uint8_t key_reference_size;
}fscrypt_policy_info;

typedef struct fscrypt_context_info{
	fscrypt_policy_info policy;
	uint8_t nonce[FSCRYPT_FILE_NONCE_SIZE];
}fscrypt_context_info;

typedef struct fscrypt_policy_geometry{
	/* Maximum file data unit index bits for this policy's data units. */
	uint8_t block_bits,page_bits,file_dun_bits;
	bool stable_inodes,inodes_32bit,subblock_data_units,casefolded;
}fscrypt_policy_geometry;

typedef struct fscrypt_inode_info fscrypt_inode_info;
typedef struct fscrypt_keyring{
	fscrypt_master_key*keys;
}fscrypt_keyring;

typedef struct fscrypt_nokey_name{
	uint32_t hash,minor_hash;
	/* The exact ciphertext or the 149-byte prefix of a longer name. */
	uint8_t prefix[FSCRYPT_NOKEY_PREFIX_SIZE];
	uint8_t digest[FSCRYPT_NOKEY_DIGEST_SIZE];
	uint8_t prefix_length;
	bool abbreviated;
}fscrypt_nokey_name;

/* Format only; modes, flags, reserved bits and key availability are not validated. */
/* Input and output must not overlap; errors leave both unchanged. */
/* The policy decoder takes the payload without an ioctl size envelope. */
/* Unknown versions return ENOTSUP; malformed sizes and arguments return EINVAL. */
extern int fscrypt_policy_decode(const void*data,size_t size,fscrypt_policy_info*policy);
extern int fscrypt_context_decode(const void*data,size_t size,fscrypt_context_info*context);
/* Unknown modes, flags and versions return ENOTSUP. Malformed v2 reserved
   bits and invalid policy or geometry fields return EINVAL. v1 has no
   data-unit-size or reserved wire fields, so those decoder fields are ignored. */
/* Policy fields and geometry only; key, cipher and decryption are separate. */
extern int fscrypt_policy_supported(const fscrypt_policy_info*policy,
	const fscrypt_policy_geometry*geometry);

/* One zero-initialized ring per filesystem. Serialize operations with the
 * filesystem lock and release prepared inode keys before dropping that lock. */
extern int fscrypt_keyring_add(fscrypt_keyring*ring,const void*raw,size_t raw_size,
	const uint8_t expected[FSCRYPT_KEY_IDENTIFIER_SIZE],
	uint8_t identifier[FSCRYPT_KEY_IDENTIFIER_SIZE]);
/* A hardware-wrapped master key: raw is its 32-byte software secret (filenames,
 * dirhash, key identifier), hw_key is the wrapped blk-crypto key an ICE keyslot
 * holds for contents. The caller must keep the registered key alive
 * until the ring and all derived inode references are destroyed. */
extern int fscrypt_keyring_add_hw_wrapped(fscrypt_keyring*ring,const void*raw,size_t raw_size,
	const blk_crypto_key*hw_key,const uint8_t expected[FSCRYPT_KEY_IDENTIFIER_SIZE],
	uint8_t identifier[FSCRYPT_KEY_IDENTIFIER_SIZE]);
extern bool fscrypt_keyring_contains(const fscrypt_keyring*ring,
	const uint8_t identifier[FSCRYPT_KEY_IDENTIFIER_SIZE]);
extern int fscrypt_keyring_remove(fscrypt_keyring*ring,const uint8_t identifier[FSCRYPT_KEY_IDENTIFIER_SIZE]);
extern void fscrypt_keyring_destroy(fscrypt_keyring*ring);
extern int fscrypt_key_identifier(const void*raw,size_t raw_size,
	uint8_t identifier[FSCRYPT_KEY_IDENTIFIER_SIZE]);

/* Inode setup and lifecycle. */
extern int fscrypt_software_policy_supported(const fscrypt_policy_info*policy,
	const fscrypt_policy_geometry*geometry);
extern bool fscrypt_policies_equal(const fscrypt_policy_info*a,const fscrypt_policy_info*b);
extern int fscrypt_inode_setup(const fscrypt_keyring*ring,const fscrypt_context_info*context,
	uint64_t ino,const uint8_t fs_uuid[16],const fscrypt_policy_geometry*geometry,
	bool contents,fscrypt_inode_info**out);
extern void fscrypt_inode_destroy(fscrypt_inode_info*info);
/* The registered ICE key for contents, or NULL for software crypto. */
extern const blk_crypto_key*fscrypt_inode_hw_key(const fscrypt_inode_info*info);
extern int fscrypt_prepare_new_inode(const fscrypt_keyring*ring,const fscrypt_policy_info*policy,
	const uint8_t parent_nonce[FSCRYPT_FILE_NONCE_SIZE],fscrypt_context_info*child);
extern int fscrypt_context_encode(const fscrypt_context_info*context,void*out,size_t size);

/* Software content and filename operations used by block filesystems. */
extern int fscrypt_generate_iv(const fscrypt_inode_info*info,uint64_t index,
	uint8_t iv[16]);
extern int fscrypt_get_dun(const fscrypt_inode_info*info,uint64_t index,uint64_t*dun);
extern int fscrypt_crypt_data_unit(const fscrypt_inode_info*info,uint64_t index,
	void*data,size_t length,bool encrypt);
/* Callers own and must wipe the returned block key after all BIOs complete. */
extern int fscrypt_prepare_blk_key(const fscrypt_inode_info*info,blk_crypto_key*key);
extern int fscrypt_fname_encrypted_size(const fscrypt_policy_info*policy,
	size_t plaintext_length,size_t maximum,size_t*encrypted_length);
extern int fscrypt_fname_encrypt(const fscrypt_inode_info*info,
	const void*plaintext,size_t plaintext_length,void*ciphertext,size_t capacity,
	size_t*encrypted_length);
extern int fscrypt_fname_decrypt(const fscrypt_inode_info*info,
	const void*ciphertext,size_t ciphertext_length,void*plaintext,size_t capacity,
	size_t*plaintext_length);
/* Prepare the directory with geometry.casefolded. The filesystem supplies
 * plaintext folded with its configured Unicode tables, or the original
 * bytes for invalid Unicode when its policy permits that fallback. */
extern int fscrypt_fname_siphash(const fscrypt_inode_info*info,
	const void*name,size_t length,uint64_t*hash);
extern int fscrypt_fname_to_nokey(const void*ciphertext,size_t ciphertext_length,
	uint32_t hash,uint32_t minor_hash,char*name,size_t capacity);
/* No-key lookup uses the saved directory hash and must also match ciphertext. */
extern int fscrypt_fname_from_nokey(const char*name,size_t length,fscrypt_nokey_name*out);
extern int fscrypt_fname_match_nokey(const fscrypt_nokey_name*name,
	const void*ciphertext,size_t length,bool*match);

/* Trusted kernel callers only. The filesystem is pinned by the file handle. */
#ifdef CONFIG_EXT4_FS
extern int ext_fscrypt_add_key(struct file*fo,const void*raw,size_t size,
	const uint8_t*expected,uint8_t*identifier);
extern int ext_fscrypt_remove_key(struct file*fo,const uint8_t identifier[16]);
extern int ext_fscrypt_set_policy(struct file*fo,const fscrypt_policy_info*policy);
#endif

#endif
