/* SPDX-License-Identifier: GPL-2.0-only */
#define TAG "qcom-metadata"
#include"keymint.h"
#include"ce.h"
#include"sp-crypto.h"
#include"fbe.h"
#include<kernel/storage/crypto-readonly.h>
#include<kernel/storage/ufs-readonly.h>
#include<kernel/storage/device-mapper.h>
#include<kernel/storage/ufs-key-handoff.h>
#include<kernel/storage/block.h>
#include<kernel/fs/f2fs.h>
#include<kernel/fs/f2fs-ns-store.h>
#include<kernel/fs/fscrypt.h>
#include<kernel/fs/filesystem.h>
#include<kernel/core/log.h>
#include<kernel/crypt/crypto.h>
struct optical_super;
#include<kernel/ipc/ipcbus.h>
#include<aux/permissions.h>
#include<kernel/mm/vma.h>
#include<kernel/ns/capable.h>
#include<kernel/task/perm.h>
#include<kernel/task/workqueue.h>
#include<sys/mount.h>
#include<errno.h>
#include<stdlib.h>
#include<string.h>

/* Where the read-only userdata is mounted, and the generic interface that unlocks CE. */
#define FBE_ROOT "/data"
#define FBE_PIN_MAX 32U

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

/* Ends the view whoever still has it open; those readers only keep its keyless rest until they close it. */
static int view_finish(qcom_keymint_metadata*m,blk_crypto_readonly*v,bool bound,int r){
	int cleanup;
	if(!v)return r;
	cleanup=blk_crypto_readonly_destroy(v);
	if(cleanup){
		m->retained=true;
		log_error("a key could not be cleared from its slot r=%d: keeping the source, without a retry",cleanup);
		return r?:cleanup;
	}
	if(bound){
		cleanup=qcom_ufs_readonly_finish(m->disk,&v->key);
		if(cleanup==EBUSY){m->retained=true;return cleanup;}
		if(!r)r=cleanup;
	}
	blk_crypto_readonly_free(v);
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
typedef struct fbe_capture{uint8_t wrapped[100];unsigned calls;}fbe_capture;

static int capture_wrapped(void*data,const uint8_t*wrapped,size_t size){
	fbe_capture*c=data;
	if(!c||c->calls||size!=sizeof(c->wrapped))return EPROTO;
	memcpy(c->wrapped,wrapped,size);
	c->calls++;
	return 0;
}

/* What each wrapped key of the view is for, so that a handoff can name it to the next OS. */
static struct fbe_key_name{
	uint32_t role;
	uint8_t key_id[16];
}key_names[BLK_CRYPTO_READONLY_MAX_FBE_KEYS];

static void name_key(unsigned idx,const char*label,const uint8_t key_id[16]){
	if(idx>=ARRAY_SIZE(key_names))return;
	key_names[idx].role=!strcmp(label,"de-system")?UFS_KEY_ROLE_DE_SYSTEM:!strcmp(label,"de-user0")?UFS_KEY_ROLE_DE_USER0:
		!strcmp(label,"ce-user0")?UFS_KEY_ROLE_CE_USER0:0;
	memcpy(key_names[idx].key_id,key_id,sizeof(key_names[idx].key_id));
}

/* Common tail once the 100-byte ephemeral wrapped FBE key is in hand (from the
 * DE/metadata Keystore path or the CE software path): derive the software
 * secret, program an ICE content slot for the view, and add the hardware-wrapped
 * master key to the mounted volume keyring. */
static int install_fbe_wrapped(qcom_keymint_metadata*m,blk_crypto_readonly*v,
	struct optical_super*super,const uint8_t*fbe_wrapped,size_t fbe_len,const char*label){
	uint8_t sw_secret[BLK_CRYPTO_SW_SECRET_SIZE]={0};
	uint8_t key_id[16]={0};
	const blk_crypto_key*blk_key=NULL;
	unsigned idx=0;
	int r;
	r=blk_crypto_derive_sw_secret(m->disk->queue->crypto_profile,fbe_wrapped,fbe_len,sw_secret);
	if(r){log_error("FBE %s derive_sw_secret r=%d",label,r);goto out;}
	r=fscrypt_key_identifier(sw_secret,sizeof(sw_secret),key_id);
	if(r)goto out;
	r=blk_crypto_readonly_init_fbe_key(v,fbe_wrapped,fbe_len,&idx,&blk_key);
	if(!r)r=qcom_ufs_readonly_bind_fbe(m->disk,blk_key);
	if(!r)r=blk_crypto_readonly_start_fbe_key(v,idx);
	log_debug("FBE slot start label=%s idx=%u r=%d",label,idx,r);
	if(!r)r=f2fs_fscrypt_key_add_hw_wrapped(super,sw_secret,sizeof(sw_secret),blk_key,NULL,NULL);
	if(!r)name_key(idx,label,key_id);
out:
	crypto_memzero(sw_secret,sizeof(sw_secret));
	crypto_memzero(key_id,sizeof(key_id));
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
	size_t pos=0,total=0;
	bool found=false;
	int r=file_open(root,&dir,dir_path,FILE_READ|FILE_DIR|FILE_NOFOLLOW);
	if(r){log_error("FBE verify open dir=%s r=%d",dir_path,r);return r;}
	if(!(name=malloc(FILE_NAME_MAX))){r=ENOMEM;goto out;}
	for(;;){
		r=file_readdir(dir,&pos,name,FILE_NAME_MAX);
		if(r==ENOENT){r=0;break;}
		if(r)goto out;
		total++;
		if(want&&!strcmp(name,want))found=true;
	}
	log_debug("FBE verify dir=%s entries=%zu want=%s found=%u",dir_path,total,want?:"none",found);
	if(want&&found){
		uint8_t buf[64];
		size_t got=0;
		r=file_open(dir,&f,want,FILE_READ|FILE_NOFOLLOW);
		if(!r)r=file_read(f,buf,sizeof(buf),&got);
		log_debug("FBE verify read %s bytes=%zu r=%d",want,got,r);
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

static int unlock_de(qcom_qtee_session*s,uint32_t hal,qcom_keymint_metadata*m,
	blk_crypto_readonly*v,file*root){
	struct optical_super*super=root->fs->userdata;
	uint8_t uuid[16];
	int r=f2fs_get_uuid(root,uuid);
	if(!r)r=unlock_de_role(s,hal,m,v,root,super,uuid,"unencrypted/key","de-system");
	if(!r)r=unlock_de_role(s,hal,m,v,root,super,uuid,"misc/vold/user_keys/de/0","de-user0");
	if(!r)r=verify_read(root,"system_de/0",NULL);
	return r;
}

static void userdata_release(void*source);
/* One boot-time userdata view. When CE unlock is required, FBE_ROOT stays unmounted
 * until it succeeds; a wrong PIN leaves it unmounted in an explicit error state.
 * No PIN or active HAL is stored between requests. */
static struct {
	fs_driver driver;
	fs_driver*f2fs;
	qcom_keymint_metadata metadata;
	blk_crypto_readonly*view;
	file*internal_root;
	qcom_qtee_session*boot_session;
	uint32_t boot_hal;
	void*root_node;
	file*root;		/* the mount's root, while it is mounted */
	ipcbus_kproperty*state_prop;
	ipcbus_kproperty*error_prop;
	ipcbus_kmethod*unlock_method;
	int last_error;
	bool driver_registered;
	bool mounted;
	bool unlocked;
	bool stopped;
#if defined(CONFIG_FULL_SELFTEST)&&CONFIG_FULL_SELFTEST
	gendisk*test_disk;
#endif
} userdata;
static mutex ce_lock=mutex_initiator("userdata-ce");

static void publish_view(blk_crypto_readonly*v){
	int r=blk_crypto_readonly_publish(v,"userdata-view");
	if(r)log_warn("userdata view not published r=%d",r);
	else log_info("userdata view published as %s (%llu sectors)",v->published.name,(unsigned long long)v->published.capacity);
}

static int userdata_mount(filesystem*fs,file*root){
	if(fs->userdata)return userdata.f2fs->fs_mount(fs,root);
	/* Only the boot probe or CE unlock may supply this private source. */
	if(fs->source!=&userdata)return EPERM;
	if(!userdata.boot_session&&!userdata.internal_root)return EPERM;
#if defined(CONFIG_FULL_SELFTEST)&&CONFIG_FULL_SELFTEST
	fs->source=userdata.test_disk?userdata.test_disk:&userdata.view->disk;
#else
	fs->source=&userdata.view->disk;
#endif
	fs->fixed_flags=MS_RDONLY|MS_NODEV|MS_NOSUID|MS_NOEXEC;
	int r=userdata.f2fs->fs_mount(fs,root);
	if(r)return r;
	if(userdata.boot_session){
		r=unlock_de(userdata.boot_session,userdata.boot_hal,&userdata.metadata,userdata.view,root);
		if(r){
			userdata.f2fs->fs_close(root);
			return r;
		}
	}
	userdata.root_node=root->userdata;
	return 0;
}

static int mount_userdata_root_locked(void){
	file*target=NULL;
	filesystem*fs=NULL;
	if(userdata.mounted)return 0;
	int r=file_mkdir(filesystem_get_root(),&target,&FBE_ROOT[1],0700);
	if(r==EEXIST)r=file_open(filesystem_get_root(),&target,&FBE_ROOT[1],FILE_READ|FILE_DIR|FILE_NOFOLLOW);
	if(r)return r;
	r=filesystem_mount_ex(target,"android_data","userdata",&userdata,
		MS_RDONLY|MS_NODEV|MS_NOSUID|MS_NOEXEC,"ro,allow_mounted",&fs);
	/* Only a finished mount owns the view: a failed one is released here, under
	 * ce_lock, and must leave the view to its caller. */
	if(!r)fs->source_release=userdata_release;
	file_close(target);
	if(!r){
		userdata.root=fs->mount;
		userdata.mounted=true;
		/* Each mount has its own keyring: the staged one hands its keys over and goes. */
		if(userdata.internal_root){
			(void)f2fs_fscrypt_keys_move(fs->userdata,userdata.internal_root->fs->userdata);
			file_close(userdata.internal_root);
			userdata.internal_root=NULL;
		}
		if(userdata.view)publish_view(userdata.view);
	}
	return r;
}

typedef struct ce_request{
	file*root;
	char pin[FBE_PIN_MAX];
}ce_request;

static int unlock_ce(qcom_qtee_session*s,uint32_t hal,void*data){
	ce_request*req=data;
	uint8_t disk_key[32]={0};
	int r=qcom_keymint_ce_weaver_unlock(s,hal,req->root,req->pin,disk_key);
	crypto_memzero(&req->pin,sizeof(req->pin));
	if(!r)r=unlock_ce_software(s,hal,&userdata.metadata,userdata.view,req->root,
		req->root->fs->userdata,"misc/vold/user_keys/ce/0/current","ce-user0",
		disk_key,sizeof(disk_key));
	crypto_memzero(disk_key,sizeof(disk_key));
	if(s->stopped||s->poisoned||!qcom_keymint_conversion_available(s))userdata.stopped=true;
	return r;
}

/*
 * CE unlock through /system/storage/AndroidData: State and LastError for
 * anyone, Unlock for root and the mount group (the mount manager runs as a
 * desktop app with only that group). The PIN never reaches a log.
 */
const char*qcom_fbe_state(void){
	if(!userdata.internal_root&&!userdata.mounted)return "uninitialized";
	if(__atomic_load_n(&userdata.unlocked,__ATOMIC_ACQUIRE))return "unlocked";
	if(userdata.stopped)return "stopped";
	return __atomic_load_n(&userdata.last_error,__ATOMIC_ACQUIRE)?"error":"locked";
}

bool qcom_fbe_unlock_allowed(const ipcbus_kread*caller){
	if(!caller)return false;
	if(caller->kernel||!caller->uid)return true;
	if(caller->gid==AUX_MOUNT_GID)return true;
	for(uint32_t i=0;i<caller->ngroups&&i<ARRAY_SIZE(caller->groups);i++)
		if(caller->groups[i]==AUX_MOUNT_GID)return true;
	return false;
}

#if defined(CONFIG_FULL_SELFTEST)&&CONFIG_FULL_SELFTEST
int(*qcom_fbe_test_unlock)(const char*pin);
void(*qcom_fbe_test_unlock_enter)(void);
#endif

/* With ce_lock held, on a kernel worker. */
static int fbe_unlock_locked(const char*pin){
	ce_request req={.root=userdata.internal_root};
	size_t n=strnlen(pin,FBE_PIN_MAX);
	int r=0;
#if defined(CONFIG_FULL_SELFTEST)&&CONFIG_FULL_SELFTEST
	if(qcom_fbe_test_unlock_enter)qcom_fbe_test_unlock_enter();
#endif
	/* An empty one is for a user without a screen lock. */
	if(n==FBE_PIN_MAX)return EINVAL;
	for(size_t i=0;i<n;i++)if(pin[i]<'0'||pin[i]>'9')return EINVAL;
	if(__atomic_load_n(&userdata.unlocked,__ATOMIC_ACQUIRE))return EALREADY;
	if(userdata.stopped){
		__atomic_store_n(&userdata.last_error,EIO,__ATOMIC_RELEASE);
		return EIO;
	}
	if(!userdata.internal_root)return ENODEV;
	memcpy(req.pin,pin,n);
#if defined(CONFIG_FULL_SELFTEST)&&CONFIG_FULL_SELFTEST
	if(qcom_fbe_test_unlock)r=qcom_fbe_test_unlock(req.pin);
	else
#endif
	r=qcom_qtee_native_ce(unlock_ce,&req);
	crypto_memzero(&req,sizeof(req));
	if(r==EBUSY)userdata.stopped=true;
	if(!r){
		r=mount_userdata_root_locked();
		if(!r){
			__atomic_store_n(&userdata.unlocked,true,__ATOMIC_RELEASE);
			__atomic_store_n(&userdata.last_error,0,__ATOMIC_RELEASE);
			log_info("user 0 CE unlocked and mounted read-only on %s",FBE_ROOT);
			qcom_fbe_state_changed();
			return 0;
		}
	}
	/* Wrong PIN or mount failure: nothing is mounted, in an explicit error state. */
	__atomic_store_n(&userdata.last_error,r,__ATOMIC_RELEASE);
	return r;
}

typedef struct fbe_unlock_work{
	work_struct work;
	const char*pin;
	int r;
}fbe_unlock_work;

static void fbe_unlock_worker(work_struct*work){
	fbe_unlock_work*uw=container_of(work,fbe_unlock_work,work);
	uw->r=fbe_unlock_locked(uw->pin);
}

/*
 * The caller is usually the mount manager, a desktop app: the CE key files
 * and the userdata view are read with the kernel's credentials, so the unlock
 * runs on a kernel worker while the caller waits, never on the caller's thread.
 * The TEE calls have no timeout, so the worker is one of its own, made on the
 * first unlock under ce_lock: a hung unlock must not hold a system_wq worker.
 */
static workqueue*unlock_wq;

int qcom_fbe_unlock(const char*pin){
	fbe_unlock_work uw={.pin=pin,.r=EIO};
	int r;
	if(!pin)return EINVAL;
	if((r=mutex_trylock(&ce_lock))!=0)return r;
	if(qcom_fbe_frozen()){
		mutex_unlock(&ce_lock);
		return EBUSY;
	}
	if(!unlock_wq&&!(unlock_wq=alloc_ordered_workqueue("fbe-unlock",0))){
		r=errno?:ENOMEM;
		mutex_unlock(&ce_lock);
		return r;
	}
	INIT_WORK(&uw.work,fbe_unlock_worker);
	if(queue_work(unlock_wq,&uw.work))flush_work(&uw.work);
	mutex_unlock(&ce_lock);
	return uw.r;
}

static int userdata_unlock_call(ipcbus_kcall*call,void*priv){
	ipcbus_kread caller;
	char pin[FBE_PIN_MAX];
	size_t len=0;
	(void)priv;
	ipcbus_kcall_read(call,&caller);
	if(!qcom_fbe_unlock_allowed(&caller))return -EACCES;
	ipcbus_view req=ipcbus_kcall_request(call);
	if(!req.at||ipcbus_view_type(req)!=IPCBUS_TYPE_MAP)return -EINVAL;
	const char*text=ipcbus_view_string(ipcbus_view_get(req,"pin"),&len);
	if(!text||len>=FBE_PIN_MAX)return -EINVAL;
	memcpy(pin,text,len);
	pin[len]=0;
	int r=qcom_fbe_unlock(pin);
	crypto_memzero(pin,sizeof(pin));
	return r?-r:0;
}

static int userdata_state_read(ipcbus_writer*w,const ipcbus_kread*read,void*priv){
	(void)read;(void)priv;
	ipcbus_write_string(w,qcom_fbe_state());
	return w->error;
}

static int userdata_error_read(ipcbus_writer*w,const ipcbus_kread*read,void*priv){
	(void)read;(void)priv;
	ipcbus_write_int(w,__atomic_load_n(&userdata.last_error,__ATOMIC_ACQUIRE));
	return w->error;
}

static int userdata_register_bus(void){
	int r=0;
	if(!userdata.state_prop)r=ipcbus_kproperty_create_lazy(FBE_IPCBUS_PATH,"State",
		IPCBUS_PROP_READONLY,0444,NULL,userdata_state_read,NULL,&userdata.state_prop);
	if(!r&&!userdata.error_prop)r=ipcbus_kproperty_create_lazy(FBE_IPCBUS_PATH,"LastError",
		IPCBUS_PROP_READONLY,0444,NULL,userdata_error_read,NULL,&userdata.error_prop);
	/*
	 * Anyone may call it (lookup needs execute); userdata_unlock_call() admits
	 * root and the mount group. Secret: no monitor sees the PIN or the answer.
	 */
	if(!r&&!userdata.unlock_method)r=ipcbus_kmethod_create_group(FBE_IPCBUS_PATH,"Unlock",IPCBUS_REG_SECRET,0,0555,
		userdata_unlock_call,NULL,&userdata.unlock_method);
	if(!r)r=qcom_fbe_options_register();
	return r;
}

static void userdata_unregister_bus(void){
	qcom_fbe_options_unregister();
	if(userdata.unlock_method){ipcbus_kmethod_destroy(userdata.unlock_method);userdata.unlock_method=NULL;}
	if(userdata.error_prop){ipcbus_kproperty_destroy(userdata.error_prop);userdata.error_prop=NULL;}
	if(userdata.state_prop){ipcbus_kproperty_destroy(userdata.state_prop);userdata.state_prop=NULL;}
}

#if defined(CONFIG_FULL_SELFTEST)&&CONFIG_FULL_SELFTEST
int qcom_fbe_test_bus(bool publish){
	int r=0;
	mutex_lock_uninterruptible(&ce_lock);
	if(publish&&(userdata.root||userdata.internal_root))r=EBUSY;	/* a real userdata owns the interface */
	else if(publish)r=userdata_register_bus();
	else if(!userdata.root&&!userdata.internal_root)userdata_unregister_bus();
	mutex_unlock(&ce_lock);
	return r;
}
#endif

typedef struct writable_map_entry{
	gendisk*disk;
	ufs_key_handoff_range*ranges;
	uint32_t count;
}writable_map_entry;

static struct{
	mutex lock;
	writable_map_entry entries[16];
	ufs_key_handoff_range ranges[UFS_KEY_HANDOFF_WRITE_MAX];
	uint32_t count;
}writable={0};

typedef struct vhdx_block_map{
	uint32_t*blocks;
	uint64_t count;
}vhdx_block_map;

static int collect_block(void*arg,uint64_t logical,uint32_t block){
	vhdx_block_map*m=arg;
	if(logical>=m->count)return EFBIG;
	m->blocks[logical]=block;
	return 0;
}

static int cmp_block(const void*a,const void*b){
	uint32_t x=*(const uint32_t*)a,y=*(const uint32_t*)b;
	return x<y?-1:x>y?1:0;
}

static int cmp_range(const void*a,const void*b){
	const ufs_key_handoff_range*x=a,*y=b;
	if(x->start!=y->start)return x->start<y->start?-1:1;
	return x->count<y->count?-1:x->count>y->count?1:0;
}

static void sort_items(void*base,size_t n,size_t size,int(*cmp)(const void*,const void*)){
	uint8_t*b=base,tmp[16];
	for(size_t gap=n/2;gap;gap/=2)for(size_t i=gap;i<n;i++){
		memcpy(tmp,b+i*size,size);
		size_t j=i;
		for(;j>=gap&&cmp(b+(j-gap)*size,tmp)>0;j-=gap)
			memcpy(b+j*size,b+(j-gap)*size,size);
		memcpy(b+j*size,tmp,size);
	}
}

typedef struct target_check{
	const uint32_t*sorted;
	size_t count;
	gendisk*view;
	ufs_key_handoff_range*out;
	uint32_t n,max;
}target_check;

static int check_target(void*arg,const dm_target*t){
	target_check*c=arg;
	uint64_t unit,units;
	size_t lo=0,hi;
	if(t->type==&dm_zero_target)return 0;
	if(t->type!=&dm_linear_target||t->device!=c->view)return EXDEV;
	if(!t->length||t->offset%8U||t->length%8U)return EINVAL;
	unit=t->offset/8U,units=t->length/8U;
	if(unit+units>UINT32_MAX)return ERANGE;
	for(hi=c->count;lo<hi;){
		size_t mid=lo+(hi-lo)/2;
		if(c->sorted[mid]<unit)lo=mid+1;
		else hi=mid;
	}
	if(lo+units>c->count||c->sorted[lo]!=unit||c->sorted[lo+units-1]!=unit+units-1)return EPERM;
	if(c->n>=c->max)return ENOSPC;
	c->out[c->n++]=(ufs_key_handoff_range){(uint32_t)unit,(uint32_t)units};
	return 0;
}

static uint32_t merge_ranges(ufs_key_handoff_range*r,uint32_t n){
	uint32_t out=0;
	sort_items(r,n,sizeof(*r),cmp_range);
	for(uint32_t i=0;i<n;i++){
		if(out&&(uint64_t)r[out-1].start+r[out-1].count>=r[i].start){
			uint64_t end=MAX((uint64_t)r[out-1].start+r[out-1].count,(uint64_t)r[i].start+r[i].count);
			r[out-1].count=(uint32_t)(end-r[out-1].start);
		}else r[out++]=r[i];
	}
	return out;
}

static int rebuild_writable_locked(void){
	uint32_t total=0;
	for(size_t i=0;i<ARRAY_SIZE(writable.entries);i++)
		if(writable.entries[i].disk)total+=writable.entries[i].count;
	ufs_key_handoff_range*all=total?malloc((size_t)total*sizeof(*all)):NULL;
	if(total&&!all)return ENOMEM;
	uint32_t pos=0;
	for(size_t i=0;i<ARRAY_SIZE(writable.entries);i++){
		if(!writable.entries[i].disk||!writable.entries[i].count)continue;
		memcpy(all+pos,writable.entries[i].ranges,writable.entries[i].count*sizeof(*all));
		pos+=writable.entries[i].count;
	}
	uint32_t merged=total?merge_ranges(all,pos):0;
	/* The end of the partition is checked when a handoff fills the page. */
	int r=qcom_ufs_key_handoff_validate_ranges(all,merged,(uint64_t)UINT32_MAX+1U);
	if(!r){
		if(merged)memcpy(writable.ranges,all,merged*sizeof(*all));
		writable.count=merged;
	}
	free(all);
	return r;
}

static void userdata_on_pinned_map(gendisk*disk,file*fo,bool active){
	if(!disk)return;
	if(!active){
		mutex_lock_uninterruptible(&writable.lock);
		bool changed=false;
		for(size_t i=0;i<ARRAY_SIZE(writable.entries);i++){
			if(writable.entries[i].disk==disk){
				free(writable.entries[i].ranges);
				writable.entries[i]=(writable_map_entry){0};
				changed=true;
			}
		}
		if(changed)(void)rebuild_writable_locked();
		mutex_unlock(&writable.lock);
		return;
	}
	if(!qcom_ufs_key_handoff_write_enabled())return;
	if(!fo||!userdata.mounted||!userdata.view||!fo->fs||fo->fs->drv!=&userdata.driver)return;
	vhdx_block_map map={0};
	uint32_t*sorted=NULL;
	ufs_key_handoff_range*found=NULL;
	uint64_t size=0;
	size_t count=0,holes=0;
	bool pinned=false;
	int r=file_get_size64(fo,&size);
	if(r)return;
	if(!size||size%4096U||size/4096U>UINT32_MAX)return;
	map.count=size/4096U;
	if(!(map.blocks=calloc(map.count,sizeof(*map.blocks))))return;
	if((r=f2fs_file_blocks(fo,collect_block,&map,&size,&pinned)))goto out;
	if(!pinned){log_debug("%s: backing file not F2FS_PIN_FILE, stays read-only",disk->name);goto out;}
	if(!(sorted=malloc(map.count*sizeof(*sorted)))){r=ENOMEM;goto out;}
	for(uint64_t i=0;i<map.count;i++){
		if(map.blocks[i])sorted[count++]=map.blocks[i];
		else holes++;
	}
	sort_items(sorted,count,sizeof(*sorted),cmp_block);
	for(size_t i=1;i<count;i++)if(sorted[i]==sorted[i-1]){r=EIO;goto out;}
	if(!(found=malloc(UFS_KEY_HANDOFF_WRITE_MAX*sizeof(*found)))){r=ENOMEM;goto out;}
	target_check c={.sorted=sorted,.count=count,.view=&userdata.view->disk,.out=found,
		.max=UFS_KEY_HANDOFF_WRITE_MAX};
	if((r=dm_for_each_target(disk,check_target,&c)))goto out;
	uint32_t merged_one=c.n?merge_ranges(found,c.n):0;
	ufs_key_handoff_range*copy=merged_one?malloc((size_t)merged_one*sizeof(*copy)):NULL;
	if(merged_one&&!copy){r=ENOMEM;goto out;}
	if(merged_one)memcpy(copy,found,merged_one*sizeof(*copy));
	mutex_lock_uninterruptible(&writable.lock);
	writable_map_entry*slot=NULL;
	for(size_t i=0;i<ARRAY_SIZE(writable.entries);i++){
		if(writable.entries[i].disk==disk){slot=&writable.entries[i];break;}
		if(!slot&&!writable.entries[i].disk)slot=&writable.entries[i];
	}
	/* Switched off since the check above, and the table is empty already. */
	bool off=!qcom_ufs_key_handoff_write_enabled();
	if(off)free(copy);
	else if(!slot){r=ENOSPC;free(copy);}
	else{
		writable_map_entry prev=*slot;
		slot->disk=disk;slot->ranges=copy;slot->count=merged_one;
		r=rebuild_writable_locked();
		if(r){*slot=prev;free(copy);}
		else free(prev.ranges);
	}
	mutex_unlock(&writable.lock);
	if(!r&&!off)log_info("%s: %u ranges writable for next OS (%zu blocks, %zu holes)",
		disk->name,merged_one,count,holes);
out:
	if(r)log_warn("%s stays read-only: %s",disk->name,strerror(r));
	free(found);free(sorted);free(map.blocks);
}

void qcom_fbe_writable_clear(void){
	mutex_lock_uninterruptible(&writable.lock);
	for(size_t i=0;i<ARRAY_SIZE(writable.entries);i++)free(writable.entries[i].ranges);
	memset(writable.entries,0,sizeof(writable.entries));
	writable.count=0;
	mutex_unlock(&writable.lock);
}

bool qcom_fbe_mounted(void){
	return __atomic_load_n(&userdata.mounted,__ATOMIC_ACQUIRE);
}

#if defined(CONFIG_FULL_SELFTEST)&&CONFIG_FULL_SELFTEST
int(*qcom_fbe_test_fill)(void);
#endif

/* With ce_lock held: the metadata key first, then every key the view decrypts with. */
static int fill_keys_locked(void){
	const blk_crypto_readonly*v=userdata.view;
#if defined(CONFIG_FULL_SELFTEST)&&CONFIG_FULL_SELFTEST
	if(qcom_fbe_test_fill)return qcom_fbe_test_fill();
#endif
	if((!userdata.mounted&&!userdata.internal_root)||!v||!userdata.metadata.disk)return ENODEV;
	int r=qcom_ufs_key_handoff_disk(userdata.metadata.disk);
	if(!r)r=qcom_ufs_key_handoff_add(UFS_KEY_ROLE_METADATA,v->key.bytes,v->key.size,NULL);
	for(unsigned i=0;!r&&i<v->fbe_count&&i<ARRAY_SIZE(key_names);i++){
		if(!key_names[i].role)continue;
		if(key_names[i].role==UFS_KEY_ROLE_CE_USER0&&!userdata.unlocked)continue;
		r=qcom_ufs_key_handoff_add(key_names[i].role,v->fbe_keys[i].bytes,v->fbe_keys[i].size,key_names[i].key_id);
	}
	if(r||!qcom_ufs_key_handoff_write_enabled())return r;
	mutex_lock_uninterruptible(&writable.lock);
	r=qcom_ufs_key_handoff_writable(writable.ranges,writable.count);
	mutex_unlock(&writable.lock);
	return r;
}

int qcom_fbe_fill_keys(void){
	int r=mutex_trylock(&ce_lock);
	if(r)return r;
	r=fill_keys_locked();
	mutex_unlock(&ce_lock);
	return r;
}

/* The mount and the view below it stay strictly read-only, with a UFS firewall or without: a write gets EROFS. */
static int userdata_permission(file*fo,const perm_cred*cred,uint32_t want){
	if(want&PERM_WRITE)return EROFS;
	if(want&PERM_RUN)return EACCES;
	if(!cred->mm)return 0;
	if(!cred->uid&&perm_capable(cred,NS_CAP_SYS_ADMIN)&&
		ns_capable(NULL,NS_CAP_SYS_ADMIN))return 0;
	/* Keep DE private until the CE key is installed. Then use normal VFS
	 * search and read permissions on each component, including the root. */
	if(!__atomic_load_n(&userdata.unlocked,__ATOMIC_ACQUIRE))return EACCES;
	want&=~(PERM_ACCESS|PERM_CHDIR);
	if(!want)return 0;
	file_perm perm;
	int r=file_get_perm(fo,&perm);
	if(r)return r;
	r=perm_check(cred,perm.uid,perm.gid,perm.mode,perm.acl,want);
	file_perm_fini(&perm);
	return r;
}

static void userdata_release(void*source){
	(void)source;
	mutex_lock_uninterruptible(&ce_lock);
	userdata_unregister_bus();
	if(userdata.internal_root){
		file_close(userdata.internal_root);
		userdata.internal_root=NULL;
	}
	userdata.root=NULL;
	userdata.mounted=false;
	/* From here on no handoff finds the keys, and one that has them already loses them and fails. */
	blk_crypto_readonly*view=userdata.view;
	qcom_keymint_metadata metadata=userdata.metadata;
	userdata.view=NULL;
	userdata.metadata.disk=NULL;
	crypto_memzero(key_names,sizeof(key_names));
	qcom_fbe_keys_gone();
	/* Blocks of this filesystem mean nothing to the next one mounted. */
	qcom_fbe_writable_clear();
	mutex_unlock(&ce_lock);
	int r=view?view_finish(&metadata,view,true,0):0;
	if(metadata.disk&&!metadata.retained)blk_disk_put(metadata.disk);
	log_debug("userdata view released r=%d",r);
}

static void join_handoffs(void){
	int r=qcom_fbe_handoff_register();
	if(r)log_warn("no userdata keys for the next OS: %s",strerror(r));
}

/* Stage Android userdata: when CE unlock is required (m->ce_probe), nothing is
 * mounted until it succeeds via /system/storage/AndroidData. In DE-only mode
 * (!m->ce_probe), mount at once, for root alone: CE is never unlocked. */
static int publish_userdata(qcom_qtee_session*s,uint32_t hal,qcom_keymint_metadata*m,
	blk_crypto_readonly*v,bool bound){
	if(m->ce_probe&&!qcom_keymint_conversion_available(s))return EALREADY;
	if(bound){
		int r=qcom_ufs_readonly_retain(m->disk,&v->key);
		if(r)return r;
	}
	userdata.f2fs=fs_driver_lookup("f2fs");
	if(!userdata.f2fs)return ENODEV;
	if(!userdata.driver_registered){
		userdata.driver=*userdata.f2fs;
		strlcpy(userdata.driver.name,"android_data",sizeof(userdata.driver.name));
		userdata.driver.fs_probe=NULL;
		userdata.driver.fs_mount=userdata_mount;
		userdata.driver.fs_permission=userdata_permission;
		int r=fs_driver_register(&userdata.driver);
		if(r)return r;
		userdata.driver_registered=true;
		dm_register_pinned_map_hook(userdata_on_pinned_map);
	}
	userdata.view=v;
	userdata.metadata=*m;
	userdata.unlocked=false;
	userdata.mounted=false;
	userdata.stopped=!m->ce_probe;
	__atomic_store_n(&userdata.last_error,0,__ATOMIC_RELEASE);
	if(m->ce_probe){
		file*iroot=NULL;
		int r=f2fs_mount_readonly(&v->disk,&iroot);
		if(!r)r=unlock_de(s,hal,&userdata.metadata,v,iroot);
		if(r){
			if(iroot)file_close(iroot);
			__atomic_store_n(&userdata.last_error,r,__ATOMIC_RELEASE);
			return r;
		}
		userdata.internal_root=iroot;
		r=userdata_register_bus();
		if(r){
			file_close(userdata.internal_root);
			userdata.internal_root=NULL;
			__atomic_store_n(&userdata.last_error,r,__ATOMIC_RELEASE);
			return r;
		}
		m->disk=NULL;
		join_handoffs();
		log_info("CE locked: %s kept unmounted until unlock via %s",FBE_ROOT,FBE_IPCBUS_PATH);
		return 0;
	}
	userdata.boot_session=s;
	userdata.boot_hal=hal;
	int r=mount_userdata_root_locked();
	userdata.boot_session=NULL;
	userdata.boot_hal=0;
	if(!r){
		/* Transfer the disk reference to the mount. */
		m->disk=NULL;
		(void)userdata_register_bus();
		join_handoffs();
		log_info("DE ready on %s",FBE_ROOT);
	}else{
		__atomic_store_n(&userdata.last_error,r,__ATOMIC_RELEASE);
	}
	return r;
}

#if defined(CONFIG_FULL_SELFTEST)&&CONFIG_FULL_SELFTEST
int qcom_fbe_test_stage(gendisk*disk,int(*unlock_fn)(const char*pin)){
	mutex_lock_uninterruptible(&ce_lock);
	if(!disk||!unlock_fn){mutex_unlock(&ce_lock);return EINVAL;}
	userdata.f2fs=fs_driver_lookup("f2fs");
	if(!userdata.f2fs){mutex_unlock(&ce_lock);return ENODEV;}
	if(!userdata.driver_registered){
		userdata.driver=*userdata.f2fs;
		strlcpy(userdata.driver.name,"android_data",sizeof(userdata.driver.name));
		userdata.driver.fs_probe=NULL;
		userdata.driver.fs_mount=userdata_mount;
		userdata.driver.fs_permission=userdata_permission;
		int r=fs_driver_register(&userdata.driver);
		if(r){mutex_unlock(&ce_lock);return r;}
		userdata.driver_registered=true;
	}
	if(userdata.internal_root){file_close(userdata.internal_root);userdata.internal_root=NULL;}
	userdata.test_disk=disk;
	userdata.view=NULL;
	userdata.boot_session=NULL;
	userdata.unlocked=false;
	userdata.mounted=false;
	userdata.stopped=false;
	__atomic_store_n(&userdata.last_error,0,__ATOMIC_RELEASE);
	userdata.metadata.ce_probe=true;
	qcom_fbe_test_unlock=unlock_fn;
	int r=f2fs_mount_readonly(disk,&userdata.internal_root);
	if(!r)r=userdata_register_bus();
	if(r){
		if(userdata.internal_root){file_close(userdata.internal_root);userdata.internal_root=NULL;}
		userdata.test_disk=NULL;
		qcom_fbe_test_unlock=NULL;
	}
	mutex_unlock(&ce_lock);
	return r;
}

void qcom_fbe_test_reset(void){
	mutex_lock_uninterruptible(&ce_lock);
	bool was_mounted=userdata.mounted;
	userdata_unregister_bus();
	mutex_unlock(&ce_lock);
	if(was_mounted){
		file*target=NULL;
		if(!file_open(filesystem_get_root(),&target,FBE_ROOT+1,FILE_READ|FILE_DIR|FILE_NOFOLLOW)){
			(void)filesystem_umount(target);
			(void)file_remove(target);
			file_close(target);
		}
	}
	mutex_lock_uninterruptible(&ce_lock);
	userdata_unregister_bus();
	if(userdata.internal_root){file_close(userdata.internal_root);userdata.internal_root=NULL;}
	qcom_fbe_test_unlock=NULL;
	userdata.test_disk=NULL;
	userdata.root=NULL;
	userdata.unlocked=false;
	userdata.mounted=false;
	userdata.stopped=false;
	__atomic_store_n(&userdata.last_error,0,__ATOMIC_RELEASE);
	mutex_unlock(&ce_lock);
}
#endif

int qcom_keymint_fbe_probe(qcom_qtee_session*s,uint32_t hal,void*data,const uint8_t*wrapped,size_t size){
	qcom_keymint_metadata*m=data;
	blk_crypto_readonly*v=NULL;
	bool bound=false;
	int r=view_start(m,wrapped,size,&v,&bound);
	if(!r){
		r=publish_userdata(s,hal,m,v,bound);
		if(!r)return 0;
	}
	r=view_finish(m,v,bound,r);
	log_debug("fbe read-only continuation r=%d",r);
	return r;
}
#else
int qcom_keymint_fbe_probe(qcom_qtee_session*s,uint32_t hal,void*data,const uint8_t*wrapped,size_t size){
	(void)s;(void)hal;(void)data;(void)wrapped;(void)size;
	return ENOTSUP;
}
#endif
