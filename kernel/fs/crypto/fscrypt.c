/* SPDX-License-Identifier: GPL-2.0-only */
#include"fscrypt-private.h"
#include<kernel/crypt/hash.h>
#include<kernel/crypt/hwrng.h>
#include<kernel/crypt/rsn.h>
#include<kernel/storage/block.h>
#include<errno.h>
#include<stdlib.h>
#include<string.h>

/* Linux fscrypt HKDF contexts, with the fscrypt domain prefix. */
enum{
	KEY_IDENTIFIER=1,
	PER_FILE_KEY=2,
	IV_INO_LBLK_64_KEY=4,
	DIRHASH_KEY=5,
	IV_INO_LBLK_32_KEY=6,
	INODE_HASH_KEY=7,
};

struct fscrypt_master_key{
	fscrypt_master_key*next;
	uint8_t identifier[FSCRYPT_KEY_IDENTIFIER_SIZE];
	uint8_t prk[CRYPTO_SHA512_DIGEST_SIZE];
	/* A hardware-wrapped key keeps the ICE-held wrapped key for contents. */
	bool hw_wrapped;
	blk_crypto_key hw_key;
};

static int extract(const void*raw,size_t size,uint8_t prk[64]){
	static const uint8_t salt[64];
	if(!raw||size<32||size>64)return EINVAL;
	return crypto_hmac(CRYPTO_ALGORITHM_HMAC_SHA512,salt,sizeof(salt),raw,size,prk,64);
}

/* Every output in this profile fits in the first HKDF-Expand block. */
static int expand(const uint8_t prk[64],uint8_t context,const void*info,size_t size,
	void*out,size_t length){
	uint8_t message[27]="fscrypt",digest[64];
	int r;
	message[8]=context;
	if(size)memcpy(message+9,info,size);
	message[9+size]=1;
	r=crypto_hmac(CRYPTO_ALGORITHM_HMAC_SHA512,prk,64,message,10+size,digest,sizeof(digest));
	if(!r)memcpy(out,digest,length);
	crypto_memzero(digest,sizeof(digest));
	return r;
}

int fscrypt_key_identifier(const void*raw,size_t size,uint8_t identifier[16]){
	uint8_t prk[64];
	int r;
	if(!identifier)return EINVAL;
	r=extract(raw,size,prk);
	if(!r)r=expand(prk,KEY_IDENTIFIER,NULL,0,identifier,16);
	crypto_memzero(prk,sizeof(prk));
	return r;
}

static const fscrypt_master_key*find_key(const fscrypt_keyring*ring,const uint8_t id[16]){
	for(const fscrypt_master_key*k=ring->keys;k;k=k->next)
		if(!memcmp(k->identifier,id,16))return k;
	return NULL;
}

bool fscrypt_keyring_contains(const fscrypt_keyring*ring,const uint8_t id[16]){
	return ring&&id&&find_key(ring,id);
}

static void free_key(fscrypt_master_key*key){
	crypto_memzero(key,sizeof(*key));
	free(key);
}

static int keyring_add(fscrypt_keyring*ring,const void*raw,size_t size,
	const blk_crypto_key*hw_key,const uint8_t expected[16],uint8_t identifier[16]){
	fscrypt_master_key*key;
	int r;
	if(!ring)return EINVAL;
	if(!(key=malloc(sizeof(*key))))return ENOMEM;
	crypto_memzero(key,sizeof(*key));
	r=extract(raw,size,key->prk);
	if(!r)r=expand(key->prk,KEY_IDENTIFIER,NULL,0,key->identifier,16);
	if(!r&&expected&&!crypto_equal(key->identifier,expected,16))r=EKEYREJECTED;
	if(!r&&find_key(ring,key->identifier))r=EEXIST;
	if(r){
		free_key(key);
		return r;
	}
	if(hw_key){
		key->hw_wrapped=true;
		key->hw_key=*hw_key;
	}
	key->next=ring->keys;
	ring->keys=key;
	if(identifier)memcpy(identifier,key->identifier,16);
	return 0;
}

int fscrypt_keyring_add(fscrypt_keyring*ring,const void*raw,size_t size,
	const uint8_t expected[16],uint8_t identifier[16]){
	return keyring_add(ring,raw,size,NULL,expected,identifier);
}

int fscrypt_keyring_add_hw_wrapped(fscrypt_keyring*ring,const void*raw,size_t size,
	const blk_crypto_key*hw_key,const uint8_t expected[16],uint8_t identifier[16]){
	if(!hw_key)return EINVAL;
	return keyring_add(ring,raw,size,hw_key,expected,identifier);
}

int fscrypt_keyring_remove(fscrypt_keyring*ring,const uint8_t identifier[16]){
	fscrypt_master_key**at,*key;
	if(!ring||!identifier)return EINVAL;
	for(at=&ring->keys;*at;at=&(*at)->next){
		key=*at;
		if(memcmp(key->identifier,identifier,16))continue;
		*at=key->next;
		free_key(key);
		return 0;
	}
	return ENOKEY;
}

void fscrypt_keyring_destroy(fscrypt_keyring*ring){
	while(ring&&ring->keys){
		fscrypt_master_key*key=ring->keys;
		ring->keys=key->next;
		free_key(key);
	}
}

static uint64_t get_le64(const uint8_t*p){
	uint64_t value=0;
	for(unsigned i=0;i<8;i++)value|=(uint64_t)p[i]<<(8*i);
	return value;
}

static uint64_t rol(uint64_t value,unsigned bits){return (value<<bits)|(value>>(64-bits));}

static void sipround(uint64_t v[4]){
	v[0]+=v[1],v[1]=rol(v[1],13)^v[0],v[0]=rol(v[0],32);
	v[2]+=v[3],v[3]=rol(v[3],16)^v[2];
	v[0]+=v[3],v[3]=rol(v[3],21)^v[0];
	v[2]+=v[1],v[1]=rol(v[1],17)^v[2],v[2]=rol(v[2],32);
}

static void siphash_word(uint64_t v[4],uint64_t word){
	v[3]^=word;
	sipround(v);
	sipround(v);
	v[0]^=word;
}

static uint64_t siphash(const uint8_t key[16],const uint8_t*data,size_t length){
	uint64_t k0=get_le64(key),k1=get_le64(key+8),end=(uint64_t)length<<56;
	uint64_t v[4]={
		k0^UINT64_C(0x736f6d6570736575),k1^UINT64_C(0x646f72616e646f6d),
		k0^UINT64_C(0x6c7967656e657261),k1^UINT64_C(0x7465646279746573),
	};
	while(length>=8){
		siphash_word(v,get_le64(data));
		data+=8;
		length-=8;
	}
	for(size_t i=0;i<length;i++)end|=(uint64_t)data[i]<<(i*8);
	siphash_word(v,end);
	v[2]^=0xff;
	for(unsigned i=0;i<4;i++)sipround(v);
	uint64_t hash=v[0]^v[1]^v[2]^v[3];
	crypto_memzero(v,sizeof(v));
	return hash;
}

static uint32_t hash_inode(uint64_t ino,const uint8_t key[16]){
	uint8_t data[8];
	fscrypt_put_le32(data,(uint32_t)ino);
	fscrypt_put_le32(data+4,(uint32_t)(ino>>32));
	return (uint32_t)siphash(key,data,sizeof(data));
}

int fscrypt_fname_siphash(const fscrypt_inode_info*info,const void*name,size_t length,uint64_t*hash){
	if(!name||!length||!hash)return EINVAL;
	if(!info)return ENOKEY;
	if(!info->dirhash_key_ready)return EINVAL;
	*hash=siphash(info->dirhash_key,name,length);
	return 0;
}

int fscrypt_inode_setup(const fscrypt_keyring*ring,const fscrypt_context_info*context,
	uint64_t ino,const uint8_t uuid[16],const fscrypt_policy_geometry*geometry,
	bool contents,fscrypt_inode_info**out){
	const fscrypt_master_key*master;
	const fscrypt_policy_info*policy;
	fscrypt_inode_info*info;
	uint8_t mode_info[17],hash_key[16],mode,flags;
	size_t key_size=contents?64:32;
	int r;
	if(!ring||!context||!ino||!uuid||!out)return EINVAL;
	*out=NULL;
	policy=&context->policy;
	if((r=fscrypt_software_policy_supported(policy,geometry)))return r;
	flags=policy->flags;
	if((flags&(FSCRYPT_POLICY_FLAG_IV_INO_LBLK_64|FSCRYPT_POLICY_FLAG_IV_INO_LBLK_32))&&ino>UINT32_MAX)
		return EOVERFLOW;
	if(!(master=find_key(ring,policy->key_reference)))return ENOKEY;
	if(!(info=zalloc(sizeof(*info))))return ENOMEM;
	mode=contents?policy->contents_mode:policy->filenames_mode;
	info->ino=ino;
	info->flags=flags;
	info->contents=contents;
	info->data_unit_bits=policy->log2_data_unit_size?:geometry->block_bits;
	/* A hardware-wrapped master key decrypts contents through its ICE keyslot,
	 * so there is no software content key to derive. Only hardware wrapping with
	 * IV_INO_LBLK_64 is supported, matching Android's wrappedkey_v0 FBE. */
	if(master->hw_wrapped&&contents){
		if(!(flags&FSCRYPT_POLICY_FLAG_IV_INO_LBLK_64)){
			fscrypt_inode_destroy(info);
			return ENOTSUP;
		}
		info->hw_wrapped=true;
		info->hw_key=&master->hw_key;
		*out=info;
		return 0;
	}
	if(flags&(FSCRYPT_POLICY_FLAG_IV_INO_LBLK_64|FSCRYPT_POLICY_FLAG_IV_INO_LBLK_32)){
		mode_info[0]=mode;
		memcpy(mode_info+1,uuid,16);
		r=expand(master->prk,flags&FSCRYPT_POLICY_FLAG_IV_INO_LBLK_64?
			IV_INO_LBLK_64_KEY:IV_INO_LBLK_32_KEY,mode_info,sizeof(mode_info),info->key,key_size);
	}else r=expand(master->prk,PER_FILE_KEY,context->nonce,sizeof(context->nonce),info->key,key_size);
	if(!r&&(flags&FSCRYPT_POLICY_FLAG_IV_INO_LBLK_32)){
		r=expand(master->prk,INODE_HASH_KEY,NULL,0,hash_key,sizeof(hash_key));
		if(!r)info->hashed_ino=hash_inode(ino,hash_key);
		crypto_memzero(hash_key,sizeof(hash_key));
	}
	if(!r&&!contents&&geometry->casefolded){
		r=expand(master->prk,DIRHASH_KEY,context->nonce,sizeof(context->nonce),
			info->dirhash_key,sizeof(info->dirhash_key));
		if(!r)info->dirhash_key_ready=true;
	}
	if(!r&&contents&&crypto_equal(info->key,info->key+32,32))r=EKEYREJECTED;
	if(r)fscrypt_inode_destroy(info);
	else *out=info;
	return r;
}

void fscrypt_inode_destroy(fscrypt_inode_info*info){
	if(info){
		/* hw_key only points into the master key the ring owns. */
		crypto_memzero(info,sizeof(*info));
		free(info);
	}
}

bool fscrypt_inode_is_hw_wrapped(const fscrypt_inode_info*info){
	return info&&info->hw_wrapped;
}

int fscrypt_prepare_new_inode(const fscrypt_keyring*ring,const fscrypt_policy_info*policy,
	const uint8_t parent_nonce[16],fscrypt_context_info*child){
	fscrypt_context_info context;
	int r;
	if(!ring||!policy||!child)return EINVAL;
	if(!fscrypt_keyring_contains(ring,policy->key_reference))return ENOKEY;
	context.policy=*policy;
	if((r=hwrng_read_random(context.nonce,sizeof(context.nonce),false)))return r;
	if(parent_nonce&&!memcmp(parent_nonce,context.nonce,sizeof(context.nonce)))return EEXIST;
	*child=context;
	return 0;
}

int fscrypt_get_dun(const fscrypt_inode_info*info,uint64_t index,uint64_t*out){
	if(!info||!out)return EINVAL;
	uint8_t flags=info->flags;
	if((flags&(FSCRYPT_POLICY_FLAG_IV_INO_LBLK_64|FSCRYPT_POLICY_FLAG_IV_INO_LBLK_32))&&index>UINT32_MAX)
		return EFBIG;
	if(flags&FSCRYPT_POLICY_FLAG_IV_INO_LBLK_64)index|=info->ino<<32;
	else if(flags&FSCRYPT_POLICY_FLAG_IV_INO_LBLK_32)index=(uint32_t)(info->hashed_ino+index);
	*out=index;
	return 0;
}

int fscrypt_generate_iv(const fscrypt_inode_info*info,uint64_t index,uint8_t iv[16]){
	int r;
	if(!info||!iv)return EINVAL;
	if((r=fscrypt_get_dun(info,index,&index)))return r;
	memset(iv,0,16);
	fscrypt_put_le32(iv,(uint32_t)index);
	fscrypt_put_le32(iv+4,(uint32_t)(index>>32));
	return 0;
}

int fscrypt_crypt_data_unit(const fscrypt_inode_info*info,uint64_t index,void*data,
	size_t length,bool encrypt){
	uint8_t iv[16];
	int r;
	if(!info)return ENOKEY;
	/* Hardware-wrapped contents are only ever read through an ICE keyslot. */
	if(info->hw_wrapped)return ENOTSUP;
	if(!info->contents||!data||length!=((size_t)1<<info->data_unit_bits))return EINVAL;
	if((r=fscrypt_generate_iv(info,index,iv)))return r;
	crypto_request request={.algorithm=CRYPTO_ALGORITHM_AES_XTS,.encrypt=encrypt,
		.key=info->key,.key_length=64,.iv=iv,.iv_length=sizeof(iv),
		.src=data,.dst=data,.length=length};
	return crypto_submit_provider("software-aes",&request);
}

int fscrypt_prepare_blk_key(const fscrypt_inode_info*info,blk_crypto_key*key){
	unsigned dun_bytes;
	if(!info)return ENOKEY;
	if(!info->contents||!key)return EINVAL;
	/* Hand back the wrapped key an ICE keyslot already holds; the DUN layout
	 * (IV_INO_LBLK_64, 8 bytes, 4096-byte units) matches the hardware program. */
	if(info->hw_wrapped){
		if(!info->hw_key)return ENOKEY;
		*key=*info->hw_key;
		return 0;
	}
	dun_bytes=info->flags&FSCRYPT_POLICY_FLAG_IV_INO_LBLK_32?4:8;
	return blk_crypto_init_key(key,info->key,64,BLK_CRYPTO_KEY_TYPE_RAW,
		BLK_ENCRYPTION_MODE_AES_256_XTS,dun_bytes,1U<<info->data_unit_bits);
}
