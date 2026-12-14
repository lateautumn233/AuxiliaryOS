/* SPDX-License-Identifier: GPL-2.0-only */
#define TAG "qcom-metadata"
#include"keymint.h"
#include"ce.h"
#include"sp-crypto.h"
#include<kernel/storage/crypto-readonly.h>
#include<kernel/storage/ufs-readonly.h>
#include<kernel/storage/ufs-key-handoff.h>
#include<kernel/storage/block.h>
#include<kernel/storage/device-mapper.h>
#include<kernel/fs/f2fs.h>
#include<kernel/fs/f2fs-ns-store.h>
#include<kernel/fs/fscrypt.h>
#include<kernel/fs/filesystem.h>
#include<kernel/core/log.h>
#include<kernel/crypt/crypto.h>
struct optical_super;
#include<linux/aux-fbe.h>
#include<kernel/mm/vma.h>
#include<kernel/ns/capable.h>
#include<kernel/task/perm.h>
#include<sys/mount.h>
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

/* With qcom_ufs.key_handoff=1, keep a copy of each converted wrapped key for the next OS. A failure
 * there only loses the handoff, never the AuxOS view. */
static void handoff_key(const char*label,const uint8_t*wrapped,size_t size,const uint8_t key_id[16]){
	uint32_t role=!strcmp(label,"de-system")?UFS_KEY_ROLE_DE_SYSTEM:!strcmp(label,"de-user0")?UFS_KEY_ROLE_DE_USER0:
		!strcmp(label,"ce-user0")?UFS_KEY_ROLE_CE_USER0:0;
	if(!role||!qcom_ufs_key_handoff_enabled())return;
	int r=qcom_ufs_key_handoff_add(role,wrapped,size,key_id);
	if(r)log_warn("key handoff %s r=%d",label,r);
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
	handoff_key(label,fbe_wrapped,fbe_len,key_id);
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

/* One boot-time userdata view. The mount pins the source until its last
 * handle closes. No PIN or active HAL is stored between requests. */
static struct {
	fs_driver driver;
	fs_driver*f2fs;
	qcom_keymint_metadata metadata;
	blk_crypto_readonly*view;
	qcom_qtee_session*boot_session;
	uint32_t boot_hal;
	void*root_node;
	bool unlocked;
	bool stopped;
} userdata;
static mutex ce_lock=mutex_initiator("userdata-ce");

typedef struct ce_request{
	file*root;
	aux_fbe_pin pin;
}ce_request;

static int unlock_ce(qcom_qtee_session*s,uint32_t hal,void*data){
	ce_request*req=data;
	uint8_t disk_key[32]={0};
	int r=qcom_keymint_ce_weaver_unlock(s,hal,req->root,req->pin.digits,disk_key);
	crypto_memzero(&req->pin,sizeof(req->pin));
	if(!r)r=unlock_ce_software(s,hal,&userdata.metadata,userdata.view,req->root,
		req->root->fs->userdata,"misc/vold/user_keys/ce/0/current","ce-user0",
		disk_key,sizeof(disk_key));
	crypto_memzero(disk_key,sizeof(disk_key));
	if(!r){
		__atomic_store_n(&userdata.unlocked,true,__ATOMIC_RELEASE);
		log_info("user 0 CE unlocked on read-only %s",AUX_FBE_ROOT);
	}
	if(s->stopped||s->poisoned||!qcom_keymint_conversion_available(s))userdata.stopped=true;
	return r;
}

/* ---- VHDX files the next OS may write (AUX_FBE_WRITABLE) ---- */

static struct{
	mutex lock;
	ufs_key_handoff_range ranges[UFS_KEY_HANDOFF_WRITE_MAX];
	uint32_t count;
}writable={.lock=mutex_initiator("userdata-writable")};

typedef struct vhdx_block_map{uint32_t*blocks;uint64_t count;}vhdx_block_map;

static int collect_block(void*arg,uint64_t logical,uint32_t block){
	vhdx_block_map*m=arg;
	if(logical>=m->count)return EFBIG;
	m->blocks[logical]=block;
	return 0;
}

/* The kernel has no qsort: an in-place heapsort, O(n log n) without recursion or extra memory. */
static void swap_items(uint8_t*a,uint8_t*b,size_t size){
	for(size_t i=0;i<size;i++){uint8_t t=a[i];a[i]=b[i];b[i]=t;}
}

static void sift_down(uint8_t*base,size_t root,size_t n,size_t size,int(*cmp)(const void*,const void*)){
	for(size_t child;(child=2*root+1)<n;root=child){
		if(child+1<n&&cmp(base+child*size,base+(child+1)*size)<0)child++;
		if(cmp(base+root*size,base+child*size)>=0)return;
		swap_items(base+root*size,base+child*size,size);
	}
}

static void sort_items(void*items,size_t n,size_t size,int(*cmp)(const void*,const void*)){
	uint8_t*base=items;
	for(size_t i=n/2;i-->0;)sift_down(base,i,n,size,cmp);
	for(size_t end=n;end>1;){
		end--;
		swap_items(base,base+end*size,size);
		sift_down(base,0,end,size,cmp);
	}
}

static int cmp_block(const void*a,const void*b){
	uint32_t x=*(const uint32_t*)a,y=*(const uint32_t*)b;
	return x<y?-1:x>y;
}

static int cmp_range(const void*a,const void*b){
	const ufs_key_handoff_range*x=a,*y=b;
	return x->start<y->start?-1:x->start>y->start;
}

typedef struct target_check{
	const uint32_t*sorted;      /* the file's blocks, sorted, distinct, no holes */
	size_t count;
	gendisk*view;
	ufs_key_handoff_range*out;
	uint32_t n,max;
}target_check;

/* A linear target over the view must cover blocks of the file only: f2fs block N is data unit N of
 * the partition the view decrypts, sector 8N of the view. */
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
	/* distinct sorted blocks: first and last in place means the whole run is the file's */
	if(lo+units>c->count||c->sorted[lo]!=unit||c->sorted[lo+units-1]!=unit+units-1)return EPERM;
	if(c->n>=c->max)return ENOSPC;
	c->out[c->n++]=(ufs_key_handoff_range){(uint32_t)unit,(uint32_t)units};
	return 0;
}

/* Sort and merge ranges in place, overlaps included (each was checked against a pinned file). */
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

static int make_writable(file*root,const aux_fbe_writable*req){
	gendisk*disk=NULL;
	file*fo=NULL;
	vhdx_block_map map={0};
	uint32_t*sorted=NULL;
	ufs_key_handoff_range*found=NULL,*all=NULL;
	uint64_t size=0;
	size_t holes=0,count=0;
	bool pinned=false;
	int r;
	if(!memchr(req->disk,0,sizeof(req->disk))||!memchr(req->path,0,sizeof(req->path))||
		req->path[0]!='/'||strstr(req->path,"/../")||strstr(req->path,"/./"))return EINVAL;
	if(!userdata.view)return ENODEV;
	if(!(disk=blk_disk_get_by_name(req->disk)))return ENODEV;
	if((r=file_open(root,&fo,req->path+1,FILE_READ|FILE_NOFOLLOW)))goto out;
	if((r=file_get_size64(fo,&size)))goto out;
	if(!size||size%4096U||size/4096U>UINT32_MAX){r=EINVAL;goto out;}
	map.count=size/4096U;
	if(!(map.blocks=calloc(map.count,sizeof(*map.blocks)))){r=ENOMEM;goto out;}
	if((r=f2fs_file_blocks(fo,collect_block,&map,&size,&pinned)))goto out;
	if(!pinned){r=EPERM;log_warn("%s is not pinned: stays read-only",req->path);goto out;}
	if(!(sorted=malloc(map.count*sizeof(*sorted)))){r=ENOMEM;goto out;}
	for(uint64_t i=0;i<map.count;i++){
		if(map.blocks[i])sorted[count++]=map.blocks[i];
		else holes++;
	}
	sort_items(sorted,count,sizeof(*sorted),cmp_block);
	for(size_t i=1;i<count;i++)if(sorted[i]==sorted[i-1]){r=EIO;goto out;}
	if(!(found=malloc(UFS_KEY_HANDOFF_WRITE_MAX*sizeof(*found)))||
		!(all=malloc(2U*UFS_KEY_HANDOFF_WRITE_MAX*sizeof(*all)))){r=ENOMEM;goto out;}
	target_check c={.sorted=sorted,.count=count,.view=&userdata.view->disk,.out=found,
		.max=UFS_KEY_HANDOFF_WRITE_MAX};
	if((r=dm_for_each_target(disk,check_target,&c)))goto out;
	mutex_lock_uninterruptible(&writable.lock);
	memcpy(all,writable.ranges,writable.count*sizeof(*all));
	memcpy(all+writable.count,found,c.n*sizeof(*all));
	uint32_t merged=merge_ranges(all,writable.count+c.n);
	if(merged>UFS_KEY_HANDOFF_WRITE_MAX)r=ENOSPC;
	else if(!(r=qcom_ufs_key_handoff_writable(all,merged))){
		memcpy(writable.ranges,all,merged*sizeof(*all));
		writable.count=merged;
	}
	mutex_unlock(&writable.lock);
	if(!r)log_info("%s on %s: %u ranges writable for the next OS (%zu blocks, %zu holes)",req->path,
		req->disk,c.n,count,holes);
out:
	if(r)log_warn("%s on %s stays read-only: %s",req->path,req->disk,strerror(r));
	free(all);free(found);free(sorted);free(map.blocks);
	if(fo)file_close(fo);
	blk_disk_put(disk);
	return r;
}

static int userdata_ioctl(file*fo,uint64_t action,uint64_t value,mm_struct*mm,intn_t*result){
	if(fo->userdata==userdata.root_node&&action==AUX_FBE_WRITABLE){
		aux_fbe_writable req;
		if(!mm||!ns_capable(NULL,NS_CAP_SYS_ADMIN))return EPERM;
		if(mm_copy_from_user(mm,&req,value,sizeof(req)))return EFAULT;
		return make_writable(fo,&req);
	}
	if(fo->userdata!=userdata.root_node||
		(action!=AUX_FBE_STATUS&&action!=AUX_FBE_UNLOCK))return ENOTTY;
	if(!mm||!ns_capable(NULL,NS_CAP_SYS_ADMIN))return EPERM;
	int r=mutex_trylock(&ce_lock);
	if(r)return r;
	ce_request req={.root=fo};
	if(__atomic_load_n(&userdata.unlocked,__ATOMIC_ACQUIRE)){
		if(action==AUX_FBE_STATUS)*result=1;
		else r=EALREADY;
	}else if(userdata.stopped)r=EIO;
	else if(action==AUX_FBE_UNLOCK){
		if(mm_copy_from_user(mm,&req.pin,value,sizeof(req.pin))){r=EFAULT;goto out;}
		size_t n=strnlen(req.pin.digits,sizeof(req.pin.digits));
		if(!n||n==sizeof(req.pin.digits)){r=EINVAL;goto out;}
		for(size_t i=0;i<n;i++)if(req.pin.digits[i]<'0'||req.pin.digits[i]>'9'){
			r=EINVAL;goto out;
		}
		r=qcom_qtee_native_ce(unlock_ce,&req);
		if(r==EBUSY)userdata.stopped=true;
	}
out:
	crypto_memzero(&req,sizeof(req));
	mutex_unlock(&ce_lock);
	return r;
}

/* /data is for everyone: DE can be read and run, and once the CE key is installed written too. The mount and
 * the UFS firewall stay read-only, so a write still fails (EROFS) without touching the disk. */
static int userdata_permission(file*fo,const perm_cred*cred,uint32_t want){
	(void)fo;(void)cred;
	if((want&PERM_WRITE)&&!__atomic_load_n(&userdata.unlocked,__ATOMIC_ACQUIRE))return EROFS;
	return 0;
}

static void userdata_release(void*source){
	(void)source;
	int r=view_finish(&userdata.metadata,userdata.view,true,0);
	if(!userdata.metadata.retained)blk_disk_put(userdata.metadata.disk);
	log_info("userdata view released r=%d",r);
}

static int userdata_mount(filesystem*fs,file*root){
	if(fs->userdata)return userdata.f2fs->fs_mount(fs,root);
	/* Only the boot probe can supply this private source. */
	if(fs->source!=&userdata||!userdata.boot_session)return EPERM;
	fs->source=&userdata.view->disk;
	fs->fixed_flags=MS_RDONLY|MS_NODEV|MS_NOSUID;
	int r=userdata.f2fs->fs_mount(fs,root);
	if(r)return r;
	r=unlock_de(userdata.boot_session,userdata.boot_hal,&userdata.metadata,userdata.view,root);
	if(r){
		userdata.f2fs->fs_close(root);
		return r;
	}
	userdata.root_node=root->userdata;
	fs->source_release=userdata_release;
	return 0;
}

/* The view also as block device "userdata-view" for the EFI domain (vhdmap maps the VHDX files on it). It is
 * never released while mounted: the next OS takes the controller over. */
static void publish_view(blk_crypto_readonly*v){
	int r;
	strlcpy(v->disk.name,"userdata-view",sizeof(v->disk.name));
	v->disk.dev=blk_alloc_extended_dev();
	/* The block core checks a disk's policy before its driver and refuses any non-read, a flush included
	 * (something flushes newly published disks). The view's submit makes the decision itself: reads
	 * decrypted, flushes are no-ops (nothing is forwarded), anything else is refused. */
	v->disk.readonly_policy=NULL;
	v->disk.registered=false;
	r=add_disk(&v->disk);
	if(r){
		v->disk.registered=true;
		log_warn("userdata view not published r=%d",r);
	}else log_info("userdata view published as %s (%llu sectors)",v->disk.name,(unsigned long long)v->disk.capacity);
}

/* Mount the userdata view read-only on /data and unlock DE on it (see userdata_mount). With qcom_qtee.ce=1 the
 * session stays usable for a later CE unlock through AUX_FBE_UNLOCK. */
static int publish_userdata(qcom_qtee_session*s,uint32_t hal,qcom_keymint_metadata*m,
	blk_crypto_readonly*v,bool bound){
	file*target=NULL;
	if(m->ce_probe&&!qcom_keymint_conversion_available(s))return EALREADY;
	/* EFI handoff stops the controller with the view's key still bound: mark it retained first */
	if(bound){
		int r=qcom_ufs_readonly_retain(m->disk,&v->key);
		if(r)return r;
	}
	userdata.f2fs=fs_driver_lookup("f2fs");
	if(!userdata.f2fs)return ENODEV;
	userdata.driver=*userdata.f2fs;
	strlcpy(userdata.driver.name,"android_data",sizeof(userdata.driver.name));
	userdata.driver.fs_probe=NULL;
	userdata.driver.fs_mount=userdata_mount;
	userdata.driver.fs_permission=userdata_permission;
	userdata.driver.fs_ioctl=userdata_ioctl;
	int r=fs_driver_register(&userdata.driver);
	if(r)return r;
	r=file_mkdir(filesystem_get_root(),&target,AUX_FBE_ROOT+1,0755);
	if(r==EEXIST)r=file_open(filesystem_get_root(),&target,AUX_FBE_ROOT+1,FILE_READ|FILE_DIR|FILE_NOFOLLOW);
	if(r)return r;
	userdata.view=v;
	userdata.metadata=*m;
	userdata.boot_session=s;
	userdata.boot_hal=hal;
	userdata.stopped=!m->ce_probe;
	r=filesystem_mount_ex(target,"android_data","userdata",&userdata,
		MS_RDONLY|MS_NODEV|MS_NOSUID,"ro,allow_mounted,disk_owners",NULL);
	userdata.boot_session=NULL;
	userdata.boot_hal=0;
	if(!r){
		/* Transfer the disk reference to the mount. */
		m->disk=NULL;
		publish_view(v);
		log_info("DE ready on %s%s",AUX_FBE_ROOT,m->ce_probe?"; waiting for userspace CE unlock":"");
	}
	file_close(target);
	return r;
}

int qcom_keymint_fbe_probe(qcom_qtee_session*s,uint32_t hal,void*data,const uint8_t*wrapped,size_t size){
	qcom_keymint_metadata*m=data;
	blk_crypto_readonly*v=NULL;
	bool bound=false;
	int r=view_start(m,wrapped,size,&v,&bound);
	if(!r&&qcom_ufs_key_handoff_enabled()){
		int h=qcom_ufs_key_handoff_disk(m->disk);
		if(!h)h=qcom_ufs_key_handoff_add(UFS_KEY_ROLE_METADATA,wrapped,size,NULL);
		if(h)log_warn("key handoff metadata r=%d",h);
	}
	if(!r){
		r=publish_userdata(s,hal,m,v,bound);
		if(!r)return 0;
	}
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
