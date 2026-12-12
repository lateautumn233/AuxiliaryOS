/* SPDX-License-Identifier: GPL-2.0-only */
#define TAG "qcom-metadata"
#include"keymint.h"
#include"ce.h"
#include"sp-crypto.h"
#include<kernel/storage/crypto-readonly.h>
#include<kernel/storage/ufs-readonly.h>
#include<kernel/storage/block.h>
#include<kernel/fs/f2fs.h>
#include<kernel/fs/f2fs-ns-store.h>
#include<kernel/fs/fscrypt.h>
#include<kernel/fs/filesystem.h>
#include<kernel/core/log.h>
#include<kernel/crypt/crypto.h>
struct optical_super;
#include<errno.h>
#include<stdlib.h>
#include<string.h>

/* Program the metadata key into one ICE slot and expose userdata as a view with
 * the block-layer metadata encryption removed. */
static int view_start(qcom_keymint_metadata*m,const uint8_t*wrapped,size_t size,
	blk_crypto_readonly**view_out,bool*bound_out){
	blk_crypto_readonly*v;
	int r;
	*view_out=NULL,*bound_out=false;
	if(!m||!m->disk||m->retained||!qcom_ufs_readonly_ready(m->disk))return EROFS;
	if(!(v=zalloc(sizeof(*v))))return ENOMEM;
	r=blk_crypto_readonly_init(v,m->disk,wrapped,size);
	if(r){crypto_memzero(v,sizeof(*v));free(v);return r;}
	r=qcom_ufs_readonly_bind(m->disk,&v->key);
	if(!r){
		*bound_out=true;
		r=blk_crypto_readonly_start(v);
		log_debug("volatile metadata slot start r=%d",r);
	}
	*view_out=v;
	return r;
}

static int view_finish(qcom_keymint_metadata*m,blk_crypto_readonly*v,bool bound,int r){
	int cleanup;
	if(!v)return r;
	cleanup=blk_crypto_readonly_destroy(v);
	if(cleanup){
		m->retained=true;
		log_error("retaining private key/view/source; quiesce or clear r=%d; no retry",cleanup);
		return r?:cleanup;
	}
	if(bound){
		cleanup=qcom_ufs_readonly_finish(m->disk,&v->key);
		if(cleanup==EBUSY){m->retained=true;return cleanup;}
		if(!r)r=cleanup;
	}
	crypto_memzero(v,sizeof(*v));
	free(v);
	return r;
}

int qcom_keymint_metadata_probe(void*data,const uint8_t*wrapped,size_t size){
	qcom_keymint_metadata*m=data;
	blk_crypto_readonly*v=NULL;
	bool bound=false;
	int r=view_start(m,wrapped,size,&v,&bound);
#if defined(CONFIG_F2FS_FS) && CONFIG_F2FS_FS
	if(!r)r=f2fs_readonly_probe(&v->disk);
#else
	if(!r)r=ENOTSUP;
#endif
	r=view_finish(m,v,bound,r);
	log_debug("metadata read-only continuation r=%d",r);
	return r;
}

#if defined(CONFIG_F2FS_FS) && CONFIG_F2FS_FS
static void hex_encode(const uint8_t*data,size_t len,char*out){
	static const char hex[]="0123456789abcdef";
	for(size_t i=0;i<len;i++){out[i*2U]=hex[data[i]>>4];out[i*2U+1U]=hex[data[i]&15U];}
	out[len*2U]=0;
}

typedef struct fbe_capture{uint8_t wrapped[100];unsigned calls;}fbe_capture;

static int capture_wrapped(void*data,const uint8_t*wrapped,size_t size){
	fbe_capture*c=data;
	if(!c||c->calls||size!=sizeof(c->wrapped))return EPROTO;
	memcpy(c->wrapped,wrapped,size);
	c->calls++;
	return 0;
}

/* Common tail once the 100-byte ephemeral wrapped FBE key is in hand (from the
 * DE/metadata Keystore path or the CE software path): derive the software
 * secret, program an ICE content slot for the view, and add the hardware-wrapped
 * master key to the mounted volume keyring. */
static int install_fbe_wrapped(qcom_keymint_metadata*m,blk_crypto_readonly*v,
	struct optical_super*super,const uint8_t*fbe_wrapped,size_t fbe_len,const char*label){
	uint8_t sw_secret[BLK_CRYPTO_SW_SECRET_SIZE]={0},key_id[FSCRYPT_KEY_IDENTIFIER_SIZE]={0};
	char id_hex[FSCRYPT_KEY_IDENTIFIER_SIZE*2U+1U];
	const blk_crypto_key*blk_key=NULL;
	unsigned idx=0;
	int r;
	r=blk_crypto_derive_sw_secret(m->disk->queue->crypto_profile,fbe_wrapped,fbe_len,sw_secret);
	if(r){log_error("FBE %s derive_sw_secret r=%d",label,r);goto out;}
	r=fscrypt_key_identifier(sw_secret,sizeof(sw_secret),key_id);
	if(r)goto out;
	hex_encode(key_id,sizeof(key_id),id_hex);
	log_info("FBE unlock label=%s key_id=%s",label,id_hex);
	r=blk_crypto_readonly_init_fbe_key(v,fbe_wrapped,fbe_len,&idx,&blk_key);
	if(!r)r=qcom_ufs_readonly_bind_fbe(m->disk,blk_key);
	if(!r)r=blk_crypto_readonly_start_fbe_key(v,idx);
	log_info("FBE slot start label=%s idx=%u r=%d",label,idx,r);
	if(!r)r=f2fs_fscrypt_key_add_hw_wrapped(super,sw_secret,sizeof(sw_secret),blk_key,NULL,key_id);
out:
	crypto_memzero(sw_secret,sizeof(sw_secret));
	crypto_memzero(id_hex,sizeof(id_hex));
	return r;
}

/* Read one vold DE key directory, run it through the open HAL to the wrapped FBE
 * key, derive its software secret, program an ICE content slot for the view and
 * add the hardware-wrapped master key to the mounted volume keyring. */
static int unlock_de_role(qcom_qtee_session*s,uint32_t hal,qcom_keymint_metadata*m,
	blk_crypto_readonly*v,file*data_root,struct optical_super*super,const uint8_t fs_uuid[16],
	const char*dir_path,const char*label){
	(void)fs_uuid;
	file*dir=NULL;
	qcom_keymint_input*in=NULL;
	qcom_keymint_operation*op=NULL;
	fbe_capture cap={0};
	int r;
	r=file_open(data_root,&dir,dir_path,FILE_READ|FILE_DIR|FILE_NOFOLLOW);
	if(r){log_error("FBE %s open dir=%s r=%d",label,dir_path,r);return r;}
	if(!(in=malloc(sizeof(*in)))||!(op=malloc(sizeof(*op)))){r=ENOMEM;goto out;}
	r=qcom_keymint_read_directory(dir,true,in);
	if(r){log_error("FBE %s read container r=%d",label,r);goto out;}
	in->convert=true;
	in->metadata=capture_wrapped;
	in->metadata_data=&cap;
	in->fbe=NULL;
	/* Reuse the already-open HAL; the session lock is held by the metadata op. */
	r=qcom_keymint_unwrap_locked(s,hal,in,op);
	if(!r&&cap.calls!=1)r=EPROTO;
	if(r){log_error("FBE %s unwrap r=%d",label,r);goto out;}
	r=install_fbe_wrapped(m,v,super,cap.wrapped,sizeof(cap.wrapped),label);
out:
	if(in){crypto_memzero(in,sizeof(*in));free(in);}
	if(op){crypto_memzero(op,sizeof(*op));free(op);}
	crypto_memzero(&cap,sizeof(cap));
	file_close(dir);
	return r;
}

/* List a directory and, if present, read one file to prove content decryption. */
static int verify_read(file*root,const char*dir_path,const char*want){
	file*dir=NULL,*f=NULL;
	char*name=NULL;
	size_t idx=0,total=0;
	bool found=false;
	int r=file_open(root,&dir,dir_path,FILE_READ|FILE_DIR|FILE_NOFOLLOW);
	if(r){log_error("FBE verify open dir=%s r=%d",dir_path,r);return r;}
	if(!(name=malloc(FILE_NAME_MAX))){r=ENOMEM;goto out;}
	for(;;idx++){
		r=file_readdir(dir,idx,name,FILE_NAME_MAX);
		if(r==ENOENT){r=0;break;}
		if(r)goto out;
		total++;
		if(want&&!strcmp(name,want))found=true;
	}
	log_info("FBE verify dir=%s entries=%zu want=%s found=%u",dir_path,total,want?:"none",found);
	if(want&&found){
		uint8_t buf[64];
		size_t got=0;
		r=file_open(dir,&f,want,FILE_READ|FILE_NOFOLLOW);
		if(!r)r=file_read(f,buf,sizeof(buf),&got);
		log_info("FBE verify read %s bytes=%zu r=%d",want,got,r);
		crypto_memzero(buf,sizeof(buf));
	}
out:
	if(name){crypto_memzero(name,FILE_NAME_MAX);free(name);}
	if(f)file_close(f);
	file_close(dir);
	return r;
}

/* CE (user 0) KeyStorage uses vold's software path: the directory has no
 * keymaster_key_blob / secdiscardable, so encrypted_key is wrapped by
 * encryptWithoutKeystore with key = SHA512(pad("Android key wrapping key
 * generation SHA512",128) || disk_key)[:32].  Decrypt it in software, then
 * CONVERT the storage key to the 100-byte wrapped FBE key and install it. */
static int unlock_ce_software(qcom_qtee_session*s,uint32_t hal,qcom_keymint_metadata*m,
	blk_crypto_readonly*v,file*data_root,struct optical_super*super,
	const char*key_dir_path,const char*label,const uint8_t*disk_key,size_t disk_key_len){
	file*dir=NULL,*f=NULL;
	uint8_t encrypted[QCOM_KEYMINT_ENCRYPTED_MAX]={0};
	uint8_t wrapkey[SP_SHA512_SIZE]={0};
	uint8_t storage[QCOM_KEYMINT_PLAIN_MAX]={0};
	uint8_t fbe_wrapped[100]={0};
	const uint8_t*parts[1];
	size_t plens[1];
	size_t enc_size=0,done=0,storage_len=0,fbe_len=0;
	int r;
	if(!disk_key||!disk_key_len)return EINVAL;
	r=file_open(data_root,&dir,key_dir_path,FILE_READ|FILE_DIR|FILE_NOFOLLOW);
	if(r){log_error("FBE %s open dir=%s r=%d",label,key_dir_path,r);return r;}
	r=file_open(dir,&f,"encrypted_key",FILE_READ|FILE_NOFOLLOW);
	if(r){log_error("FBE %s open encrypted_key r=%d",label,r);goto out;}
	r=file_get_size(f,&enc_size);
	if(!r&&!QCOM_KEYMINT_ENCRYPTED_VALID(enc_size))r=EINVAL;
	if(!r)r=file_read(f,encrypted,enc_size,&done);
	if(!r&&done!=enc_size)r=EIO;
	file_close(f);f=NULL;
	if(r){log_error("FBE %s read encrypted_key r=%d",label,r);goto out;}
	parts[0]=disk_key;plens[0]=disk_key_len;
	r=sp_personalized_hash("Android key wrapping key generation SHA512",parts,plens,1,wrapkey);
	if(r)goto out;
	r=sp_gcm_decrypt(wrapkey,32U,encrypted,enc_size,storage,sizeof(storage),&storage_len);
	if(r){log_error("FBE %s software unwrap r=%d",label,r);goto out;}
	r=qcom_keymint_convert_key(s,hal,storage,storage_len,fbe_wrapped,&fbe_len);
	if(r){log_error("FBE %s convert r=%d",label,r);goto out;}
	r=install_fbe_wrapped(m,v,super,fbe_wrapped,fbe_len,label);
out:
	if(f)file_close(f);
	file_close(dir);
	crypto_memzero(encrypted,sizeof(encrypted));
	crypto_memzero(wrapkey,sizeof(wrapkey));
	crypto_memzero(storage,sizeof(storage));
	crypto_memzero(fbe_wrapped,sizeof(fbe_wrapped));
	return r;
}

int qcom_keymint_fbe_probe(qcom_qtee_session*s,uint32_t hal,void*data,const uint8_t*wrapped,size_t size){
	qcom_keymint_metadata*m=data;
	blk_crypto_readonly*v=NULL;
	file*data_root=NULL;
	struct optical_super*super=NULL;
	uint8_t fs_uuid[16]={0};
	bool bound=false;
	int r=view_start(m,wrapped,size,&v,&bound);
	if(!r)r=f2fs_mount_readonly(&v->disk,&data_root);
	if(!r){
		super=data_root->fs?data_root->fs->userdata:NULL;
		if(!super)r=EUCLEAN;
	}
	if(!r)r=f2fs_get_uuid(data_root,fs_uuid);
	/* System DE, then user 0 DE: each needs one conversion of the per-boot budget. */
	if(!r)r=unlock_de_role(s,hal,m,v,data_root,super,fs_uuid,"unencrypted/key","de-system");
	if(!r)r=unlock_de_role(s,hal,m,v,data_root,super,fs_uuid,"misc/vold/user_keys/de/0","de-user0");
	if(!r)r=verify_read(data_root,"system_de/0",NULL);
	if(!r&&m->ce_probe){
		/* Phase 2: Weaver -> synthetic password -> CE disk key, then unlock the
		 * vold ce/0 KeyStorage key and load it into the volume keyring. */
		uint8_t disk_key[32]={0};
		r=qcom_keymint_ce_weaver_unlock(s,hal,data_root,disk_key);
		if(!r)r=unlock_ce_software(s,hal,m,v,data_root,super,
			"misc/vold/user_keys/ce/0/current","ce-user0",disk_key,sizeof(disk_key));
		if(!r)r=verify_read(data_root,"system_ce/0",NULL);
		crypto_memzero(disk_key,sizeof(disk_key));
	}
	if(data_root)file_close(data_root);
	crypto_memzero(fs_uuid,sizeof(fs_uuid));
	r=view_finish(m,v,bound,r);
	log_info("fbe read-only continuation r=%d",r);
	return r;
}
#else
int qcom_keymint_fbe_probe(qcom_qtee_session*s,uint32_t hal,void*data,const uint8_t*wrapped,size_t size){
	(void)s;(void)hal;(void)data;(void)wrapped;(void)size;
	return ENOTSUP;
}
#endif
