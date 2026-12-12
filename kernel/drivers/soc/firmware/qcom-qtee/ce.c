/* SPDX-License-Identifier: GPL-2.0-only */
#define TAG "qcom-ce"
#include"ce.h"
#include"keymint.h"
#include"sqlite-ro.h"
#include"sp-crypto.h"
#include"gpese.h"
#include<kernel/core/cmdline.h>
#include<kernel/core/log.h>
#include<kernel/core/spinlock.h>
#include<kernel/crypt/crypto.h>
#include<kernel/fs/f2fs.h>
#include<kernel/fs/filesystem.h>
#include<kernel/fs/fscrypt.h>
#include<errno.h>
#include<stdio.h>
#include<stdlib.h>
#include<string.h>

/*
 * PIN interface. The CE unlock needs the user's lock-screen PIN, but it must
 * not be baked into the kernel cmdline in production. AuxiliaryOS userspace
 * stages the PIN here (out of band) before driving the CE unlock, and clears
 * it afterwards. qcom_qtee.pin on the cmdline remains only as a test feeder
 * used when userspace has staged nothing.
 */
static spinlock ce_pin_lock=spinlock_initiator;
static char ce_pin[64];
static size_t ce_pin_len;

int qcom_keymint_ce_set_pin(const char*pin,size_t len){
	if(!pin||!len||len>=sizeof(ce_pin))return EINVAL;
	for(size_t i=0;i<len;i++)if((unsigned char)pin[i]<' '||(unsigned char)pin[i]==0x7f)return EINVAL;
	spinlock_lock(&ce_pin_lock);
	memcpy(ce_pin,pin,len);
	ce_pin[len]=0;
	ce_pin_len=len;
	spinlock_unlock(&ce_pin_lock);
	return 0;
}

void qcom_keymint_ce_clear_pin(void){
	spinlock_lock(&ce_pin_lock);
	crypto_memzero(ce_pin,sizeof(ce_pin));
	ce_pin_len=0;
	spinlock_unlock(&ce_pin_lock);
}

/* Copy the staged PIN out for the unlock, falling back to the cmdline feeder
 * when userspace has not staged one. out must be zero-terminated capacity cap. */
static int ce_pin_take(char*out,size_t cap){
	int r=ENOENT;
	spinlock_lock(&ce_pin_lock);
	if(ce_pin_len>=cap)r=EMSGSIZE;
	else if(ce_pin_len){memcpy(out,ce_pin,ce_pin_len+1U);r=0;}
	spinlock_unlock(&ce_pin_lock);
	if(r==ENOENT&&cmdline_get_value(out,cap,"qcom_qtee.pin")&&out[0])r=0;
	return r;
}

static uint32_t get_be32(const uint8_t*p){
	return ((uint32_t)p[0]<<24)|((uint32_t)p[1]<<16)|((uint32_t)p[2]<<8)|p[3];
}

static void hex_encode(const uint8_t*data,size_t len,char*out){
	static const char hex[]="0123456789abcdef";
	for(size_t i=0;i<len;i++){
		out[i*2U]=hex[data[i]>>4];
		out[i*2U+1U]=hex[data[i]&15U];
	}
	out[len*2U]=0;
}

static int file_read_at_cb(void*ctx,uint64_t off,void*buf,size_t len){
	file*f=ctx;
	if(!f||off>(uint64_t)INT64_MAX)return EINVAL;
	return file_pread(f,(off_t)off,buf,len);
}

static int read_exact_bounded(file*root,const char*path,void*out,size_t cap,size_t*size_out){
	file*f=NULL;
	size_t sz=0,done=0;
	int r=file_open(root,&f,path,FILE_READ|FILE_NOFOLLOW);
	if(r)return r;
	if(f->type!=FILE_NORMAL){r=EINVAL;goto out;}
	r=file_get_size(f,&sz);
	if(r||!sz||sz>cap){if(!r)r=EFBIG;goto out;}
	r=file_read(f,out,sz,&done);
	if(!r&&done!=sz)r=EIO;
	if(!r&&size_out)*size_out=sz;
out:
	file_close(f);
	return r;
}

static int parse_signed_i64(const char*text,uint64_t*out){
	char*end=NULL;
	long long v;
	if(!text||!text[0])return EINVAL;
	errno=0;
	v=strtoll(text,&end,10);
	if(errno||!end||*end)return EINVAL;
	*out=(uint64_t)v;
	return 0;
}

static int query_locksettings_handle(file*data_root,uint64_t*primary_handle){
	file*f=NULL;
	size_t fsz=0;
	sqlite_ro_db db={0};
	char val[64]={0};
	int r=file_open(data_root,&f,"system/locksettings.db",FILE_READ|FILE_NOFOLLOW);
	if(r)return r;
	if(f->type!=FILE_NORMAL){r=EINVAL;goto out;}
	r=file_get_size(f,&fsz);
	if(!r)r=sqlite_ro_init(&db,file_read_at_cb,f,fsz);
	if(!r)r=sqlite_ro_find_locksetting(&db,0,"sp-handle",val,sizeof(val));
	if(!r)r=parse_signed_i64(val,primary_handle);
out:
	crypto_memzero(val,sizeof(val));
	file_close(f);
	return r;
}

static int query_keystore_blob(
	file*data_root,int64_t domain,int64_t ns,const char*alias,uint8_t*blob,size_t cap,size_t*blob_len
){
	file*f=NULL;
	size_t fsz=0;
	sqlite_ro_db db={0};
	int r=file_open(data_root,&f,"misc/keystore/persistent.sqlite",FILE_READ|FILE_NOFOLLOW);
	if(r)return r;
	if(f->type!=FILE_NORMAL){r=EINVAL;goto out;}
	r=file_get_size(f,&fsz);
	if(!r)r=sqlite_ro_init(&db,file_read_at_cb,f,fsz);
	if(!r)r=sqlite_ro_find_keystore_blob(&db,domain,ns,alias,blob,cap,blob_len);
out:
	file_close(f);
	return r;
}

static int query_keystore_sp_blob(
	file*data_root,const char*alias,uint8_t*blob,size_t cap,size_t*blob_len
){
	return query_keystore_blob(data_root,2,103,alias,blob,cap,blob_len);
}

/* ================= Phase 3 (P2): Weaver -> SP -> CE disk key =============== */

#define SP_CONTEXT "android-synthetic-password-personalization-context"

/* Parse .pwd: int cred_type(BE), byte N, byte R, byte P, int salt_len(BE),
 * salt[salt_len], ...  Returns scrypt log params and the salt bytes. */
static int read_pwd_scrypt(
	file*data_root,uint64_t handle,uint8_t*log_n,uint8_t*log_r,uint8_t*log_p,
	uint8_t*salt,size_t salt_cap,size_t*salt_len
){
	char path[96];
	uint8_t buf[256];
	size_t sz=0,pos=0,slen;
	int r;
	snprintf(path,sizeof(path),"system_de/0/spblob/%016llx.pwd",(unsigned long long)handle);
	r=read_exact_bounded(data_root,path,buf,sizeof(buf),&sz);
	if(r)goto out;
	if(sz<11U){r=EPROTO;goto out;}
	pos=4U; /* skip cred_type */
	*log_n=buf[pos++];
	*log_r=buf[pos++];
	*log_p=buf[pos++];
	slen=get_be32(buf+pos);pos+=4U;
	if(slen>sz-pos||slen>salt_cap||!slen){r=EPROTO;goto out;}
	memcpy(salt,buf+pos,slen);
	*salt_len=slen;
out:
	crypto_memzero(buf,sizeof(buf));
	crypto_memzero(path,sizeof(path));
	return r;
}

/* .weaver: byte version, int slot (BE, Java ByteBuffer.putInt), packed. */
static int read_weaver_slot(file*data_root,uint64_t handle,uint32_t*slot){
	char path[96];
	uint8_t buf[16];
	size_t sz=0;
	int r;
	snprintf(path,sizeof(path),"system_de/0/spblob/%016llx.weaver",(unsigned long long)handle);
	r=read_exact_bounded(data_root,path,buf,sizeof(buf),&sz);
	if(!r&&sz<5U)r=EPROTO;
	if(!r)*slot=get_be32(buf+1U);
	crypto_memzero(buf,sizeof(buf));
	crypto_memzero(path,sizeof(path));
	return r;
}

static int read_spblob_body(
	file*data_root,uint64_t handle,uint8_t*out,size_t cap,size_t*body_len
){
	char path[96];
	uint8_t buf[512];
	const uint8_t*body=NULL;
	size_t sz=0,blen=0;
	int r;
	snprintf(path,sizeof(path),"system_de/0/spblob/%016llx.spblob",(unsigned long long)handle);
	r=read_exact_bounded(data_root,path,buf,sizeof(buf),&sz);
	if(!r)r=sp_spblob_v3_body(buf,sz,&body,&blen);
	if(!r){
		if(blen>cap)r=EINVAL;
		else{memcpy(out,body,blen);*body_len=blen;}
	}
	crypto_memzero(buf,sizeof(buf));
	crypto_memzero(path,sizeof(path));
	return r;
}

/*
 * Full Weaver -> synthetic-password -> CE disk-key derivation (read-only).
 * Stops at disk_key; CE storage unlock (KeyStorage unwrap + fscrypt keyring)
 * is the remaining P2 sub-step.
 */
int qcom_keymint_ce_weaver_unlock(qcom_qtee_session*session,uint32_t hal,file*data_root,
	uint8_t disk_key_out[SP_SP800_SIZE]){
	char pin[32]={0},alias[64]={0},hex[SP_SP800_SIZE*2U+1U]={0};
	uint64_t handle=0;
	uint8_t log_n=0,log_r=0,log_p=0;
	uint8_t salt[64]={0},token[SP_PASSWORD_TOKEN_SIZE]={0};
	uint8_t wk_hash[SP_SHA512_SIZE]={0};
	uint8_t payload[QCOM_WEAVER_VALUE_MAX]={0};
	uint8_t ws_hash[SP_SHA512_SIZE]={0};
	uint8_t app_id[SP_APPLICATION_ID_SIZE]={0};
	uint8_t spbody[512]={0},intermediate[256]={0};
	uint8_t pah[SP_SHA512_SIZE]={0},secret_key[256]={0},disk_key[SP_SP800_SIZE]={0};
	uint8_t*sp_blob=NULL;
	size_t salt_len=0,payload_len=0,spbody_len=0,inter_len=0,secret_len=0,sp_blob_len=0;
	uint32_t slot=0;
	const uint8_t*parts[1];
	size_t plens[1];
	qcom_keymint_input*in=NULL;
	int r;
	if(!session||!hal||!data_root||!disk_key_out)return EINVAL;
	r=sp_crypto_selftest();
	if(r){log_error("CE sp-crypto selftest r=%d",r);goto out;}
	r=ce_pin_take(pin,sizeof(pin));
	if(r){
		log_error("CE weaver: no PIN supplied (stage via qcom_keymint_ce_set_pin or qcom_qtee.pin) r=%d",r);
		goto out;
	}
	r=query_locksettings_handle(data_root,&handle);
	if(r){log_error("CE weaver sp-handle r=%d",r);goto out;}
	log_info("CE weaver handle=%016llx",(unsigned long long)handle);

	r=read_pwd_scrypt(data_root,handle,&log_n,&log_r,&log_p,salt,sizeof(salt),&salt_len);
	if(r){log_error("CE weaver pwd r=%d",r);goto out;}
	r=sp_scrypt((const uint8_t*)pin,strlen(pin),salt,salt_len,log_n,log_r,log_p,token,sizeof(token));
	if(r){log_error("CE weaver scrypt r=%d N=%u r=%u p=%u",r,log_n,log_r,log_p);goto out;}

	parts[0]=token;plens[0]=sizeof(token);
	r=sp_personalized_hash("weaver-key",parts,plens,1,wk_hash);
	if(r)goto out;

	r=read_weaver_slot(data_root,handle,&slot);
	if(r){log_error("CE weaver slot r=%d",r);goto out;}
	log_info("CE weaver slot=%u",slot);

	r=qcom_gpese_weaver_read(session,slot,wk_hash,payload,sizeof(payload),&payload_len);
	if(r){log_error("CE WeaverVerify r=%d",r);goto out;}
	log_info("CE WeaverVerify ok payload_len=%zu",payload_len);

	parts[0]=payload;plens[0]=payload_len;
	r=sp_personalized_hash("weaver-pwd",parts,plens,1,ws_hash);
	if(r)goto out;
	memcpy(app_id,token,sizeof(token));
	memcpy(app_id+sizeof(token),ws_hash,sizeof(ws_hash));

	r=read_spblob_body(data_root,handle,spbody,sizeof(spbody),&spbody_len);
	if(r){log_error("CE weaver spblob r=%d",r);goto out;}

	/* keystore outer layer: synthetic_password_<handle> (no_auth, no app id). */
	sp_blob=zalloc(QCOM_KEYMINT_LIMIT);
	in=zalloc(sizeof(*in));
	if(!sp_blob||!in){r=ENOMEM;goto out;}
	snprintf(alias,sizeof(alias),"synthetic_password_%016llx",(unsigned long long)handle);
	r=query_keystore_sp_blob(data_root,alias,sp_blob,QCOM_KEYMINT_LIMIT,&sp_blob_len);
	if(r){log_error("CE weaver keystore %s r=%d",alias,r);goto out;}
	if(sp_blob_len>sizeof(in->blob)||spbody_len>sizeof(in->encrypted)){r=EPROTO;goto out;}
	memcpy(in->blob,sp_blob,sp_blob_len);
	in->blob_size=sp_blob_len;
	memcpy(in->encrypted,spbody,spbody_len);
	in->encrypted_size=spbody_len;
	in->decrypt=true;
	in->no_appid=true;
	r=qcom_keymint_gcm_decrypt(session,hal,in,intermediate,sizeof(intermediate),&inter_len);
	if(r){log_error("CE weaver keystore decrypt r=%d",r);goto out;}
	log_info("CE weaver keystore intermediate_len=%zu",inter_len);

	/* software inner layer: key = SHA512(pad("application-id",128)||app_id)[:32]. */
	parts[0]=app_id;plens[0]=sizeof(app_id);
	r=sp_personalized_hash("application-id",parts,plens,1,pah);
	if(r)goto out;
	r=sp_gcm_decrypt(pah,32U,intermediate,inter_len,secret_key,sizeof(secret_key),&secret_len);
	if(r){log_error("CE weaver software decrypt r=%d",r);goto out;}
	log_info("CE weaver secret_key_len=%zu",secret_len);

	/* v3: disk_key = SP800(secret_key, "fbe-key", context). */
	r=sp_sp800_derive(secret_key,secret_len,"fbe-key",SP_CONTEXT,disk_key);
	if(r)goto out;
	hex_encode(disk_key,sizeof(disk_key),hex);
	log_info("CE weaver DISK KEY derived sp800=%s", hex);
	memcpy(disk_key_out,disk_key,sizeof(disk_key));
out:
	if(sp_blob){crypto_memzero(sp_blob,QCOM_KEYMINT_LIMIT);free(sp_blob);}
	if(in){crypto_memzero(in,sizeof(*in));free(in);}
	crypto_memzero(pin,sizeof(pin));
	crypto_memzero(salt,sizeof(salt));
	crypto_memzero(token,sizeof(token));
	crypto_memzero(wk_hash,sizeof(wk_hash));
	crypto_memzero(payload,sizeof(payload));
	crypto_memzero(ws_hash,sizeof(ws_hash));
	crypto_memzero(app_id,sizeof(app_id));
	crypto_memzero(spbody,sizeof(spbody));
	crypto_memzero(intermediate,sizeof(intermediate));
	crypto_memzero(pah,sizeof(pah));
	crypto_memzero(secret_key,sizeof(secret_key));
	crypto_memzero(disk_key,sizeof(disk_key));
	crypto_memzero(alias,sizeof(alias));
	crypto_memzero(hex,sizeof(hex));
	return r;
}
