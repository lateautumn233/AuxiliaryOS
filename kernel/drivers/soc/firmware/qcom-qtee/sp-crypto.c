/* SPDX-License-Identifier: GPL-2.0-only */
#define TAG "qcom-sp"
#include"sp-crypto.h"
#include<kernel/core/log.h>
#include<kernel/crypt/crypto.h>
#include<kernel/crypt/hash.h>
#include<errno.h>
#include<stdlib.h>
#include<string.h>

static void put_be32(uint8_t*p,uint32_t v){
	p[0]=v>>24;p[1]=v>>16;p[2]=v>>8;p[3]=v;
}

/* ---------------- scrypt (RFC 7914) ----------------
 * Core (salsa20/8, blockMix, roMix) transcribed verbatim from a standalone
 * reference validated byte-for-byte against RFC 7914 test vectors; the PBKDF2
 * bookends use the in-tree crypto_pbkdf2(HMAC-SHA256).
 */
static uint32_t rotl32(uint32_t x,int c){return (x<<c)|(x>>(32-c));}

static void salsa20_8(uint8_t out[64],const uint8_t in[64]){
	uint32_t x[16],j[16];
	for(int i=0;i<16;i++){
		j[i]=(uint32_t)in[4*i]|((uint32_t)in[4*i+1]<<8)|((uint32_t)in[4*i+2]<<16)|((uint32_t)in[4*i+3]<<24);
		x[i]=j[i];
	}
	for(int r=0;r<8;r+=2){
		x[ 4]^=rotl32(x[ 0]+x[12], 7); x[ 8]^=rotl32(x[ 4]+x[ 0], 9);
		x[12]^=rotl32(x[ 8]+x[ 4],13); x[ 0]^=rotl32(x[12]+x[ 8],18);
		x[ 9]^=rotl32(x[ 5]+x[ 1], 7); x[13]^=rotl32(x[ 9]+x[ 5], 9);
		x[ 1]^=rotl32(x[13]+x[ 9],13); x[ 5]^=rotl32(x[ 1]+x[13],18);
		x[14]^=rotl32(x[10]+x[ 6], 7); x[ 2]^=rotl32(x[14]+x[10], 9);
		x[ 6]^=rotl32(x[ 2]+x[14],13); x[10]^=rotl32(x[ 6]+x[ 2],18);
		x[ 3]^=rotl32(x[15]+x[11], 7); x[ 7]^=rotl32(x[ 3]+x[15], 9);
		x[11]^=rotl32(x[ 7]+x[ 3],13); x[15]^=rotl32(x[11]+x[ 7],18);
		x[ 1]^=rotl32(x[ 0]+x[ 3], 7); x[ 2]^=rotl32(x[ 1]+x[ 0], 9);
		x[ 3]^=rotl32(x[ 2]+x[ 1],13); x[ 0]^=rotl32(x[ 3]+x[ 2],18);
		x[ 6]^=rotl32(x[ 5]+x[ 4], 7); x[ 7]^=rotl32(x[ 6]+x[ 5], 9);
		x[ 4]^=rotl32(x[ 7]+x[ 6],13); x[ 5]^=rotl32(x[ 4]+x[ 7],18);
		x[11]^=rotl32(x[10]+x[ 9], 7); x[ 8]^=rotl32(x[11]+x[10], 9);
		x[ 9]^=rotl32(x[ 8]+x[11],13); x[10]^=rotl32(x[ 9]+x[ 8],18);
		x[12]^=rotl32(x[15]+x[14], 7); x[13]^=rotl32(x[12]+x[15], 9);
		x[14]^=rotl32(x[13]+x[12],13); x[15]^=rotl32(x[14]+x[13],18);
	}
	for(int i=0;i<16;i++){
		uint32_t v=x[i]+j[i];
		out[4*i]=v;out[4*i+1]=v>>8;out[4*i+2]=v>>16;out[4*i+3]=v>>24;
	}
}

static void block_mix(uint8_t*B,uint8_t*Y,unsigned r){
	uint8_t X[64];
	memcpy(X,B+(2*r-1)*64,64);
	for(unsigned i=0;i<2*r;i++){
		for(int k=0;k<64;k++)X[k]^=B[i*64+k];
		salsa20_8(X,X);
		memcpy(Y+i*64,X,64);
	}
	for(unsigned i=0;i<r;i++)memcpy(B+i*64,Y+(2*i)*64,64);
	for(unsigned i=0;i<r;i++)memcpy(B+(r+i)*64,Y+(2*i+1)*64,64);
	crypto_memzero(X,sizeof(X));
}

static uint64_t integerify(const uint8_t*B,unsigned r){
	const uint8_t*p=B+(2*r-1)*64;
	return (uint64_t)p[0]|((uint64_t)p[1]<<8)|((uint64_t)p[2]<<16)|((uint64_t)p[3]<<24);
}

static void ro_mix(uint8_t*B,uint32_t N,unsigned r,uint8_t*V,uint8_t*Y){
	size_t blen=128U*r;
	for(uint32_t i=0;i<N;i++){
		memcpy(V+(size_t)i*blen,B,blen);
		block_mix(B,Y,r);
	}
	for(uint32_t i=0;i<N;i++){
		uint64_t j=integerify(B,r)&(N-1);
		for(size_t k=0;k<blen;k++)B[k]^=V[j*blen+k];
		block_mix(B,Y,r);
	}
}

int sp_scrypt(
	const uint8_t*password,size_t password_len,
	const uint8_t*salt,size_t salt_len,
	uint8_t log_n,uint8_t log_r,uint8_t log_p,
	uint8_t*out,size_t out_len
){
	uint8_t*B=NULL,*V=NULL,*Y=NULL;
	uint32_t N;
	unsigned r,p;
	size_t blen,total;
	int rc;
	if(!password||!salt||!out||!out_len)return EINVAL;
	/* N must be a power of two >1 and r,p >=1; cap memory to guard .pwd. */
	if(log_n==0U||log_n>=31U||log_r>=24U||log_p>=16U)return EINVAL;
	N=1U<<log_n;
	r=1U<<log_r;
	p=1U<<log_p;
	blen=128U*(size_t)r;
	/* 128*r*N and 128*r*p must stay within the cap and not overflow. */
	if((uint64_t)blen*N>SP_SCRYPT_MAX_MEM||(uint64_t)blen*p>SP_SCRYPT_MAX_MEM)return EINVAL;
	total=blen*(size_t)p;
	B=malloc(total);
	V=malloc(blen*(size_t)N);
	Y=malloc(blen);
	if(!B||!V||!Y){rc=ENOMEM;goto out;}
	rc=crypto_pbkdf2(CRYPTO_ALGORITHM_HMAC_SHA256,password,password_len,salt,salt_len,1,B,total);
	if(rc)goto out;
	for(unsigned i=0;i<p;i++)ro_mix(B+(size_t)i*blen,N,r,V,Y);
	rc=crypto_pbkdf2(CRYPTO_ALGORITHM_HMAC_SHA256,password,password_len,B,total,1,out,out_len);
out:
	if(B){crypto_memzero(B,total);free(B);}
	if(V){crypto_memzero(V,blen*(size_t)N);free(V);}
	if(Y){crypto_memzero(Y,blen);free(Y);}
	if(rc)crypto_memzero(out,out_len);
	return rc;
}

/* ---------------- personalizedHash (SHA-512, 128-byte padded prefix) ------- */
int sp_personalized_hash(
	const char*personalisation,
	const uint8_t*const*parts,const size_t*part_lens,unsigned nparts,
	uint8_t out[SP_SHA512_SIZE]
){
	uint8_t pad[SP_PERSONALIZATION_PAD]={0};
	crypto_hash*hash=NULL;
	size_t plen;
	int rc;
	if(!personalisation||!out||(nparts&&(!parts||!part_lens)))return EINVAL;
	plen=strlen(personalisation);
	if(plen>SP_PERSONALIZATION_PAD)return EINVAL;
	memcpy(pad,personalisation,plen);
	hash=crypto_hash_create(CRYPTO_ALGORITHM_SHA512);
	if(!hash)return errno?:ENOMEM;
	rc=crypto_hash_update(hash,pad,sizeof(pad));
	for(unsigned i=0;!rc&&i<nparts;i++)
		if(part_lens[i])rc=crypto_hash_update(hash,parts[i],part_lens[i]);
	if(!rc)rc=crypto_hash_final(hash,out,SP_SHA512_SIZE);
	crypto_hash_free(hash);
	crypto_memzero(pad,sizeof(pad));
	return rc;
}

/* ---------------- SP800-108 HMAC-SHA256 counter KDF ------------------------ */
int sp_sp800_derive(
	const uint8_t*key,size_t key_len,
	const char*label,const char*context,
	uint8_t out[SP_SP800_SIZE]
){
	uint8_t msg[256];
	size_t pos=0,llen,clen;
	int rc;
	if(!key||!key_len||!label||!context||!out)return EINVAL;
	llen=strlen(label);
	clen=strlen(context);
	/* BE32(1) | label | 0x00 | context | BE32(clen*8) | BE32(256) */
	if(4U+llen+1U+clen+4U+4U>sizeof(msg))return EINVAL;
	put_be32(msg+pos,1U);pos+=4U;
	memcpy(msg+pos,label,llen);pos+=llen;
	msg[pos++]=0U;
	memcpy(msg+pos,context,clen);pos+=clen;
	put_be32(msg+pos,(uint32_t)(clen*8U));pos+=4U;
	put_be32(msg+pos,256U);pos+=4U;
	rc=crypto_hmac(CRYPTO_ALGORITHM_HMAC_SHA256,key,key_len,msg,pos,out,SP_SP800_SIZE);
	crypto_memzero(msg,sizeof(msg));
	return rc;
}

/* ---------------- AES-256-GCM (software SP layer) -------------------------- */
int sp_gcm_decrypt(
	const uint8_t*key,size_t key_len,
	const uint8_t*blob,size_t blob_len,
	uint8_t*out,size_t out_cap,size_t*out_len
){
	uint8_t iv[SP_GCM_IV_SIZE],tag[SP_GCM_TAG_SIZE];
	size_t ct_len;
	crypto_request req;
	int rc;
	if(!key||key_len!=32U||!blob||!out||!out_len)return EINVAL;
	if(blob_len<SP_GCM_IV_SIZE+SP_GCM_TAG_SIZE)return EINVAL;
	ct_len=blob_len-SP_GCM_IV_SIZE-SP_GCM_TAG_SIZE;
	if(ct_len>out_cap)return EINVAL;
	memcpy(iv,blob,SP_GCM_IV_SIZE);
	memcpy(tag,blob+blob_len-SP_GCM_TAG_SIZE,SP_GCM_TAG_SIZE);
	memset(&req,0,sizeof(req));
	req.algorithm=CRYPTO_ALGORITHM_AES_GCM;
	req.encrypt=false;
	req.key=key;req.key_length=key_len;
	req.iv=iv;req.iv_length=SP_GCM_IV_SIZE;
	req.src=blob+SP_GCM_IV_SIZE;req.dst=out;req.length=ct_len;
	req.tag=tag;req.tag_length=SP_GCM_TAG_SIZE;
	rc=crypto_submit(&req);
	if(!rc)*out_len=ct_len;
	else crypto_memzero(out,out_cap);
	crypto_memzero(iv,sizeof(iv));
	crypto_memzero(tag,sizeof(tag));
	return rc;
}

int sp_spblob_v3_body(
	const uint8_t*spblob,size_t spblob_len,
	const uint8_t**body,size_t*body_len
){
	if(!spblob||!body||!body_len)return EINVAL;
	/* version=0x03, type=0x00 PASSWORD_BASED, then IV(12)||ct||tag(16). */
	if(spblob_len<2U+SP_GCM_IV_SIZE+SP_GCM_TAG_SIZE)return EINVAL;
	if(spblob[0]!=3U||spblob[1]!=0U)return ENOTSUP;
	*body=spblob+2U;
	*body_len=spblob_len-2U;
	return 0;
}

/* ---------------- known-answer self test ---------------------------------- */
static bool eq(const uint8_t*a,const uint8_t*b,size_t n){return !memcmp(a,b,n);}

int sp_crypto_selftest(void){
	/* RFC 7914 scrypt("","",N=16,r=1,p=1,64) */
	static const uint8_t scrypt_empty[64]={
		0x77,0xd6,0x57,0x62,0x38,0x65,0x7b,0x20,0x3b,0x19,0xca,0x42,0xc1,0x8a,0x04,0x97,
		0xf1,0x6b,0x48,0x44,0xe3,0x07,0x4a,0xe8,0xdf,0xdf,0xfa,0x3f,0xed,0xe2,0x14,0x42,
		0xfc,0xd0,0x06,0x9d,0xed,0x09,0x48,0xf8,0x32,0x6a,0x75,0x3a,0x0f,0xc8,0x1f,0x17,
		0xe8,0xd3,0xe0,0xfb,0x2e,0x0d,0x36,0x28,0xcf,0x35,0xe2,0x0c,0x38,0xd1,0x89,0x06};
	/* personalizedHash("fbe-key","test") */
	static const uint8_t ph_kat[64]={
		0x38,0x6d,0xe5,0x49,0xda,0xea,0x3b,0xa5,0xf7,0x48,0xc1,0x67,0x23,0x4e,0x7d,0x1b,
		0xda,0x53,0xdc,0x41,0xe1,0x0c,0xad,0x7a,0x51,0x35,0x9f,0x80,0x4c,0x36,0xc5,0x28,
		0xbd,0x66,0x20,0x4c,0xda,0xce,0x69,0x93,0x9d,0x24,0x12,0x95,0xa5,0xb8,0xc2,0x0d,
		0xd1,0x86,0x9f,0x1c,0xb5,0xb4,0x74,0xe0,0xae,0xf3,0x69,0x80,0x2a,0xe4,0xfc,0xd4};
	/* SP800 withContext(key=0..31,"fbe-key",CONTEXT) */
	static const uint8_t sp800_kat[32]={
		0x92,0xdd,0x20,0x60,0xa8,0xb0,0xf4,0x31,0x59,0xb8,0x18,0x18,0x01,0x89,0x96,0x20,
		0x23,0x9b,0xd2,0xd4,0xfd,0x7f,0x6d,0x33,0xdd,0x1e,0xf2,0xb0,0x43,0xea,0x34,0x01};
	static const char context[]="android-synthetic-password-personalization-context";
	uint8_t buf[64],key[32];
	const uint8_t*parts[1];
	size_t lens[1];
	int rc;

	rc=sp_scrypt((const uint8_t*)"",0,(const uint8_t*)"",0,4,0,0,buf,64);
	if(rc||!eq(buf,scrypt_empty,64)){log_error("sp selftest scrypt rc=%d",rc);return rc?:EPROTO;}

	parts[0]=(const uint8_t*)"test";lens[0]=4;
	rc=sp_personalized_hash("fbe-key",parts,lens,1,buf);
	if(rc||!eq(buf,ph_kat,64)){log_error("sp selftest personalizedHash rc=%d",rc);return rc?:EPROTO;}

	for(unsigned i=0;i<32;i++)key[i]=i;
	rc=sp_sp800_derive(key,sizeof(key),"fbe-key",context,buf);
	if(rc||!eq(buf,sp800_kat,32)){log_error("sp selftest sp800 rc=%d",rc);return rc?:EPROTO;}

	crypto_memzero(buf,sizeof(buf));
	crypto_memzero(key,sizeof(key));
	log_info("sp selftest PASS (scrypt/personalizedHash/sp800)");
	return 0;
}
