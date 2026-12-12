/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef KERNEL_QCOM_QTEE_KEYMINT_H
#define KERNEL_QCOM_QTEE_KEYMINT_H

#include"qcom-qtee.h"

#define QCOM_KEYMINT_LIMIT 1024U
#define QCOM_KEYMINT_CONFIGURE 0x2116U
#define QCOM_KEYMINT_CHARACTERISTICS 0x2109U
#define QCOM_KEYMINT_BEGIN 0x310fU
#define QCOM_KEYMINT_UPDATE 0x3111U
#define QCOM_KEYMINT_FINISH 0x3112U
#define QCOM_KEYMINT_ABORT 0x2113U
#define QCOM_KEYMINT_CONVERT 0x311dU
/*
 * vold's encrypted_key is a 12-byte GCM nonce, the ciphertext and a 16-byte
 * tag; the plaintext is a KeyMint storage key blob whose size depends on the
 * device (254 bytes on the first target, 250 on warsaw).
 */
#define QCOM_KEYMINT_GCM_OVERHEAD 28U
#define QCOM_KEYMINT_ENCRYPTED_MAX 512U
#define QCOM_KEYMINT_PLAIN_MAX (QCOM_KEYMINT_ENCRYPTED_MAX-QCOM_KEYMINT_GCM_OVERHEAD)
#define QCOM_KEYMINT_ENCRYPTED_VALID(n) ((n)>QCOM_KEYMINT_GCM_OVERHEAD&&(n)<=QCOM_KEYMINT_ENCRYPTED_MAX)
/* The first target's sizes, kept for fixtures. */
#define QCOM_KEYMINT_ENCRYPTED_SIZE 282U
#define QCOM_KEYMINT_PLAIN_SIZE 254U
#define QCOM_KEYMINT_EPHEMERAL_SIZE 100U
#define QCOM_KEYMINT_TAG_LIMIT 64U
#define QCOM_KEYMINT_REQUIRES_UPGRADE 62

typedef struct qcom_keymint_input{
	uint32_t os_version,os_patch,vendor_patch;
	uint8_t blob[QCOM_KEYMINT_LIMIT],appid[64];
	uint8_t encrypted[QCOM_KEYMINT_ENCRYPTED_MAX];
	size_t blob_size,encrypted_size;
	bool decrypt,convert,configure;
	/* Omit the APPLICATION_ID begin tag (keys created without an app id, e.g.
	 * the synthetic_password protector keystore key). */
	bool no_appid;
	/* Appended to APPLICATION_ID after the 64-byte secdiscardable hash: the
	 * vold ce/0 KeyStorage auth secret. 0 for DE/metadata (empty auth). */
	uint8_t secret[48];
	size_t secret_len;
	bool*conversion_attempted;
	int(*metadata)(void*data,const uint8_t*wrapped,size_t size);
	/* Like metadata, but handed the still-open session and HAL so it can unwrap
	 * further FBE containers before the operation closes. Takes precedence. */
	int(*fbe)(qcom_qtee_session*session,uint32_t hal,void*data,const uint8_t*wrapped,size_t size);
	void*metadata_data;
}qcom_keymint_input;

typedef struct qcom_keymint_metadata{
	struct gendisk*disk;
	bool retained;
	/* FBE probe: the read-only view decrypting userdata, and the key source. */
	bool fbe_unlock;
	/* Also drive the CE (user 0 credential) unlock through Weaver + the synthetic
	 * password after the DE roles are up. Off by default (preserves upstream). */
	bool ce_probe;
}qcom_keymint_metadata;

typedef int (*qcom_ce_action)(qcom_qtee_session*,uint32_t,void*);
extern int qcom_qtee_ce_query(qcom_qtee_session*s,qcom_ce_action action,void*data);
extern int qcom_qtee_native_ce(qcom_ce_action action,void*data);
extern int qcom_keymint_metadata_probe(void*data,const uint8_t*wrapped,size_t size);
extern int qcom_keymint_fbe_probe(qcom_qtee_session*session,uint32_t hal,void*data,const uint8_t*wrapped,size_t size);
extern int qcom_keymint_encode(uint32_t command,const qcom_keymint_input*input,
	void*buffer,size_t capacity,size_t*used);

typedef struct qcom_keymint_policy{
	uint32_t tags[2][QCOM_KEYMINT_TAG_LIMIT];
	unsigned count[2];
	bool decrypt_allowed;
}qcom_keymint_policy;

typedef struct qcom_keymint_operation{
	uint8_t request[QCOM_KEYMINT_LIMIT],response[QCOM_KEYMINT_LIMIT];
	uint8_t plaintext[QCOM_KEYMINT_PLAIN_MAX];
	uint64_t handle;
	size_t plaintext_size;
}qcom_keymint_operation;

extern int qcom_keymint_encode_operation(uint32_t command,const qcom_keymint_input*input,uint64_t handle,void*buffer,size_t capacity,size_t*used);
extern int qcom_keymint_status(const void*buffer,size_t size,int32_t*status);
extern int qcom_keymint_parse_policy(const void*blob,size_t size,qcom_keymint_policy*policy);
struct file;
extern int qcom_keymint_read_directory(struct file*directory,bool decrypt,qcom_keymint_input*input);
extern int qcom_keymint_read_input(qcom_keymint_input*input,const struct gendisk*userdata);
extern int qcom_keymint_read_bound_input(qcom_keymint_input*input,const struct gendisk*userdata,const char*partuuid);
/* Fill the CONFIGURE version values from the device's system and vendor build.prop. */
extern int qcom_keymint_build_prop_versions(qcom_keymint_input*input);
extern int qcom_keymint_read_vold_key(qcom_keymint_input*input,struct file*root);
extern bool qcom_keymint_conversion_available(qcom_qtee_session*session);
/* Hold across the entire metadata query, including operation cleanup. */
extern int qcom_keymint_session_enter(qcom_qtee_session*session);
extern void qcom_keymint_session_leave(qcom_qtee_session*session);
extern int qcom_keymint_gate_locked(qcom_qtee_session*session,uint32_t app,const qcom_keymint_input*input);
extern int qcom_keymint_unwrap(qcom_qtee_session*session,uint32_t hal,const qcom_keymint_input*input,qcom_keymint_operation*operation);
/* As qcom_keymint_unwrap but assumes the caller already holds the session. */
extern int qcom_keymint_unwrap_locked(qcom_qtee_session*session,uint32_t hal,const qcom_keymint_input*input,qcom_keymint_operation*operation);
/* AES-256-GCM decrypt a blob with a keystore key, returning the plaintext. */
extern int qcom_keymint_gcm_decrypt(qcom_qtee_session*session,uint32_t hal,const qcom_keymint_input*input,
	uint8_t*out,size_t cap,size_t*out_len);
/* Convert a software-decrypted storage key to the 100-byte wrapped FBE key. */
extern int qcom_keymint_convert_key(qcom_qtee_session*session,uint32_t hal,const uint8_t*storage_key,size_t len,
	uint8_t wrapped[100],size_t*wrapped_size);
extern int qcom_keymint_gate(qcom_qtee_session*session,uint32_t app,const qcom_keymint_input*input);

#endif
