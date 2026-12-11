/* SPDX-License-Identifier: GPL-2.0-only */
#define TAG "qcom-keymint"
#include"keymint.h"
#include<kernel/core/cmdline.h>
#include<kernel/core/log.h>
#include<kernel/crypt/hash.h>
#include<kernel/fs/block-volume.h>
#include<kernel/fs/filesystem.h>
#include<kernel/storage/ufs-readonly.h>
#include<kernel/task/perm.h>
#include<errno.h>
#include<stdlib.h>
#include<string.h>

static int read_file(file*directory,const char*name,void*data,size_t capacity,size_t*size,
	file_read_guard**guard){
	file*f=NULL;
	size_t length=0,done=0;
	/* A literal component lookup neither follows links nor opens a device. */
	int r=file_lookup(directory,&f,name,FILE_READ);
	if(r)return r;
	if(f->type!=FILE_NORMAL||f->alias_of||f->fs!=directory->fs){r=EINVAL;goto out;}
	if((r=file_permission(f,PERM_READ)))goto out;
	if((r=file_read_guard_acquire(f,guard)))goto out;
	r=file_get_size(f,&length);
	if(r)goto out;
	if(!length||length>capacity){r=EMSGSIZE;goto out;}
	r=file_read_at(f,0,data,length,&done);
	if(!r&&done!=length)r=EIO;
	if(!r)*size=length;
out:
	file_close(f);
	return r;
}

static int init_input(qcom_keymint_input*input,bool decrypt){
	crypto_memzero(input,sizeof(*input));
	if(!decrypt)return EPERM;
	input->decrypt=true;
	return 0;
}

static int reject_upgrade(file*directory){
	file*pending=NULL;
	int r=file_lookup(directory,&pending,"keymaster_key_blob_upgraded",FILE_PATH);
	if(r==ENOENT)return 0;
	if(pending)file_close(pending);
	return r?:EBUSY;
}

static int read_directory(file*directory,bool decrypt,bool require_ro,qcom_keymint_input*input){
	static const uint8_t prefix[128]="Android secdiscardable SHA512";
	file_read_guard*guards[4]={0};
	crypto_hash*hash=NULL;
	uint8_t*discardable=NULL,version;
	size_t size=0;
	int r;
	if(!directory||!input)return EINVAL;
	if((r=init_input(input,decrypt)))return r;
	if(!directory->fs||directory->type!=FILE_FOLDER||
		(directory->flags&FILE_RW)!=FILE_READ||
		(require_ro&&!(directory->fs->mount_flags&MS_RDONLY))){r=EROFS;goto out;}
	if((r=reject_upgrade(directory)))goto out;
	r=read_file(directory,"version",&version,1,&size,&guards[0]);
	if(r||size!=1||version!='1'){if(!r)r=ENOTSUP;goto out;}
	r=read_file(directory,"keymaster_key_blob",input->blob,sizeof(input->blob),&input->blob_size,&guards[1]);
	if(r)goto out;
	if(decrypt){
		r=read_file(directory,"encrypted_key",input->encrypted,sizeof(input->encrypted),&input->encrypted_size,&guards[2]);
		if(r||!QCOM_KEYMINT_ENCRYPTED_VALID(input->encrypted_size)){if(!r)r=EINVAL;goto out;}
	}
	discardable=malloc(16384);
	if(!discardable){r=ENOMEM;goto out;}
	r=read_file(directory,"secdiscardable",discardable,16384,&size,&guards[3]);
	if(r||size!=16384){if(!r)r=EINVAL;goto out;}
	hash=crypto_hash_create(CRYPTO_ALGORITHM_SHA512);
	if(!hash){r=errno?:ENOMEM;goto out;}
	r=crypto_hash_update(hash,prefix,sizeof(prefix));
	if(!r)r=crypto_hash_update(hash,discardable,size);
	if(!r)r=crypto_hash_final(hash,input->appid,sizeof(input->appid));
	if(!r)r=reject_upgrade(directory);
	if(!r)log_debug("read-only key container blob_bytes=%zu",input->blob_size);
out:
	if(hash)crypto_hash_free(hash);
	if(discardable){crypto_memzero(discardable,16384);free(discardable);}
	for(unsigned i=0;i<ARRAY_SIZE(guards);i++)file_read_guard_release(guards[i]);
	if(r)crypto_memzero(input,sizeof(*input));
	return r;
}

int qcom_keymint_read_directory(file*directory,bool decrypt,qcom_keymint_input*input){
	char binding[16];
	if(!cmdline_get_value(binding,sizeof(binding),"qcom_qtee.binding")||
		strcmp(binding,"none"))return EPERM;
	return read_directory(directory,decrypt,true,input);
}

int qcom_keymint_read_vold_key(qcom_keymint_input*input,file*root){
	static const char*const path[]={"vold","metadata_encryption","key"};
	file*directory=NULL;
	int r;
	if(!input)return EINVAL;
	crypto_memzero(input,sizeof(*input));
	if(!root||!root->fs||!(root->fs->mount_flags&MS_RDONLY))return EROFS;
	for(unsigned i=0;i<ARRAY_SIZE(path);i++){
		file*next=NULL;
		r=file_open(directory?:root,&next,path[i],FILE_READ|FILE_DIR|FILE_NOFOLLOW);
		if(r)goto out;
		if(directory)file_close(directory);
		directory=next;
		if(directory->fs!=root->fs){r=EXDEV;goto out;}
	}
	r=read_directory(directory,true,true,input);
out:
	if(directory)file_close(directory);
	return r;
}

int qcom_keymint_read_bound_input(qcom_keymint_input*input,const gendisk*userdata,const char*partuuid){
	gendisk*disk=blk_disk_get_by_partlabel("metadata");
	fs_driver*driver;
	file*root=NULL;
	int r;
	if(!qcom_ufs_readonly_metadata(disk,userdata,partuuid)){r=EROFS;goto out;}
	driver=fs_driver_lookup("f2fs");
	if(!driver){r=ENODEV;goto out;}
	r=file_open_block_volume(driver,disk->registry_id,true,&root);
	if(!r)r=qcom_keymint_read_vold_key(input,root);
out:
	if(root)file_close(root);
	if(disk)blk_disk_put(disk);
	return r;
}

int qcom_keymint_read_input(qcom_keymint_input*input,const gendisk*userdata){
	char binding[16],partuuid[38];
	if(!cmdline_get_value(binding,sizeof(binding),"qcom_qtee.binding")||
		strcmp(binding,"none"))return EPERM;
	if(!cmdline_get_value(partuuid,sizeof(partuuid),"qcom_ufs.metadata_partuuid"))return EPERM;
	return qcom_keymint_read_bound_input(input,userdata,partuuid);
}
