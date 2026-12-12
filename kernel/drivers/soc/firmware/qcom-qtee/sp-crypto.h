/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Synthetic-password credential cryptography for warsaw CE (user 0) read-only
 * decryption.  All primitives are offline (no QTEE); they implement the exact
 * byte formats of AOSP frameworks SyntheticPasswordManager / SyntheticPassword
 * Crypto / SP800Derive, cross-checked against TWRP vold Decrypt.cpp.
 *
 * Confirmed AOSP constants (android-14):
 *   personalizedHash  : SHA-512( pad(personalisation,128) || message... )
 *   SP800Derive(v3)   : HMAC-SHA256 ; msg = BE32(1) || label || 0x00 ||
 *                       context || BE32(len(context)*8) || BE32(256) ; out 32B
 *   PROTECTOR_SECRET_PERSONALIZATION = "application-id"
 *   PERSONALIZATION_FBE_KEY          = "fbe-key"
 *   PERSONALISATION_WEAVER_KEY       = "weaver-key"
 *   PERSONALISATION_WEAVER_PASSWORD  = "weaver-pwd"
 *   PERSONALISATION_CONTEXT = "android-synthetic-password-personalization-context"
 * spblob (v3): [0]=0x03 version, [1]=0x00 PASSWORD_BASED, then keystore GCM
 *   blob = IV(12) || ciphertext || tag(16).
 */
#ifndef KERNEL_QCOM_QTEE_SP_CRYPTO_H
#define KERNEL_QCOM_QTEE_SP_CRYPTO_H

#include<stdint.h>
#include<stddef.h>

#define SP_SHA512_SIZE 64U
#define SP_SP800_SIZE 32U
#define SP_GCM_IV_SIZE 12U
#define SP_GCM_TAG_SIZE 16U
#define SP_PASSWORD_TOKEN_SIZE 32U
/* application_id = password_token(32) || weaver_secret(64) */
#define SP_APPLICATION_ID_SIZE (SP_PASSWORD_TOKEN_SIZE + SP_SHA512_SIZE)
#define SP_PERSONALIZATION_PAD 128U
/* Upper bound on scrypt memory (128*r*N); guards against malformed .pwd. */
#define SP_SCRYPT_MAX_MEM (64U*1024U*1024U)

/* scrypt (RFC 7914) with N=1<<log_n, r=1<<log_r, p=1<<log_p. */
extern int sp_scrypt(
	const uint8_t*password,size_t password_len,
	const uint8_t*salt,size_t salt_len,
	uint8_t log_n,uint8_t log_r,uint8_t log_p,
	uint8_t*out,size_t out_len);

/* SHA-512( pad(personalisation,128) || data[0..n] concatenated ). */
extern int sp_personalized_hash(
	const char*personalisation,
	const uint8_t*const*parts,const size_t*part_lens,unsigned nparts,
	uint8_t out[SP_SHA512_SIZE]);

/* NIST SP800-108 HMAC-SHA256 counter KDF as used by SP800Derive.withContext. */
extern int sp_sp800_derive(
	const uint8_t*key,size_t key_len,
	const char*label,const char*context,
	uint8_t out[SP_SP800_SIZE]);

/*
 * AES-256-GCM decrypt of a SyntheticPasswordCrypto blob = IV(12)||ct||tag(16).
 * key_len must be 32.  Returns EBADMSG on authentication failure.
 */
extern int sp_gcm_decrypt(
	const uint8_t*key,size_t key_len,
	const uint8_t*blob,size_t blob_len,
	uint8_t*out,size_t out_cap,size_t*out_len);

/* Validate spblob v3 header; on success body/body_len point past the 2-byte
 * header to the keystore GCM blob (IV||ct||tag). */
extern int sp_spblob_v3_body(
	const uint8_t*spblob,size_t spblob_len,
	const uint8_t**body,size_t*body_len);

/* Known-answer self test (RFC 7914 scrypt + SP800 + personalizedHash KATs). */
extern int sp_crypto_selftest(void);

#endif
