/* SPDX-License-Identifier: LGPL-3.0-or-later
 *
 * Device mapper core: each dm-N owns a sorted table of targets and splits
 * every request at target boundaries, handing each piece to its target.
 */

#define TAG "dm"
#include<errno.h>
#include<defines.h>
#include<kernel/crypt/crypto.h>
#include<stdlib.h>
#include<string.h>
#include<kernel/storage/block.h>
#include<kernel/storage/block-registry.h>
#include<kernel/storage/device-mapper.h>
#include<kernel/task/task-api.h>
#include<kernel/task/sync.h>
#include<stdio.h>
#include"dm-internal.h"

typedef struct dm_device{
	gendisk disk;
	request_queue queue;
	dm_target*targets;
	char dm_name[FILE_NAME_MAX];
	char uuid[FILE_NAME_MAX];
	size_t count;
	bool used;
}dm_device;

static mutex dm_lock=mutex_initiator("dm");
static dm_device dm_devices[DM_DEVICES_MAX];
#ifdef CONFIG_FULL_SELFTEST
static int dm_add_disk_test_error;

void dm_test_set_add_disk_error(int error){
	dm_add_disk_test_error=error;
}
#endif

#ifdef CONFIG_FULL_SELFTEST
static void(*dm_teardown_wait_hook)(void);

void dm_test_set_teardown_wait_hook(void(*hook)(void)){
	dm_teardown_wait_hook=hook;
}
#endif

bool dm_disk_is_default_key(gendisk*disk){
	bool found=false;
	if(!disk)return false;
	mutex_lock_uninterruptible(&dm_lock);
	for(size_t index=0;index<DM_DEVICES_MAX;index++)
		if(dm_devices[index].used&&&dm_devices[index].disk==disk&&
			dm_devices[index].count==1&&dm_devices[index].targets[0].type==&dm_default_key_target){
			found=true;
			break;
		}
	mutex_unlock(&dm_lock);
	return found;
}

static int dm_claim_start(const dm_target*target,sector_t*start){
	gendisk*root;
	if(!target||!target->device||!start)return EINVAL;
	root=target->device;
	while(root->parent)root=root->parent;
	if(target->device->start_sector>UINT64_MAX-target->offset)return EOVERFLOW;
	*start=target->device->start_sector+target->offset;
	if(*start>root->capacity||target->length>root->capacity-*start)return ERANGE;
	return 0;
}

/* The target holding sector; the table is sorted and has no gaps. */
static dm_target*dm_find(dm_device*dm,sector_t sector){
	size_t low=0,high=dm->count;
	while(low<high){
		size_t middle=low+(high-low)/2U;
		dm_target*target=&dm->targets[middle];
		if(sector<target->start)high=middle;
		else if(sector-target->start>=target->length)low=middle+1U;
		else return target;
	}
	return NULL;
}

static int dm_flush_targets(dm_device*dm){
	int first=0;
	for(size_t index=0;index<dm->count;index++){
		dm_target*target=&dm->targets[index];
		int r=target->type->flush?target->type->flush(target):0;
		if(r&&!first)first=r;
	}
	return first;
}

static int dm_submit(gendisk*disk,bio*b){
	dm_device*dm=disk?disk->private:NULL;
	sector_t sector;
	size_t bio_offset=0;
	int error=0;
	if(unlikely(!dm||!b))RET(EINVAL);
	if(b->op==BIO_FLUSH){
		bio_endio(b,dm_flush_targets(dm));
		return 0;
	}
	if(b->op==BIO_RESET){
		bio_endio(b,0);
		return 0;
	}
	if(b->op==BIO_WRITE&&disk->read_only)error=EROFS;
	for(size_t index=0;!error&&index<dm->count;index++){
		if(dm->targets[index].type!=&dm_default_key_target)continue;
		if(b->sector%(disk->logical_block_size/BLOCK_SECTOR_SIZE))error=EINVAL;
		for(size_t vec=0;!error&&vec<b->vec_count;vec++)
			if(b->vecs[vec].len%disk->logical_block_size)error=EINVAL;
		break;
	}
	/* The core has added the start of the disk the bio was sent to, which is a partition of this device when
	 * its table is partition-scanned (vhdmap): only the device's own start (a default-key mapping placed in
	 * its backing disk) is taken off again. */
	if(unlikely(dm->disk.start_sector>b->sector)){
		bio_endio(b,EIO);
		return 0;
	}
	sector=b->sector-dm->disk.start_sector;
	for(size_t index=0;!error&&index<b->vec_count;index++){
		uint8_t*data=bio_vec_data(&b->vecs[index]);
		size_t left=b->vecs[index].len;
		if(left%BLOCK_SECTOR_SIZE){
			error=EINVAL;
			break;
		}
		while(left&&!error){
			dm_target*target=dm_find(dm,sector);
			sector_t inside;
			size_t chunk;
			if(!target){
				error=EIO;
				break;
			}
			inside=sector-target->start;
			chunk=dm_target_chunk_bytes(target->length-inside,left);
			if(target->type==&dm_default_key_target)chunk=MIN(chunk,(size_t)target->block_size);
			if(!chunk){
				error=EIO;
				break;
			}
			error=target->type->io(target,b,inside,data,chunk,bio_offset);
			data+=chunk,left-=chunk,sector+=chunk/BLOCK_SECTOR_SIZE,bio_offset+=chunk;
		}
	}
	if(b->crypt_flags&(BIO_CRYPT_DEFAULT_KEY_CONSUMED|BIO_CRYPT_SKIP_DEFAULT_KEY)){
		b->crypt_flags&=~(BIO_CRYPT_DEFAULT_KEY_CONSUMED|BIO_CRYPT_SKIP_DEFAULT_KEY);
		b->crypt_default_key_owner=NULL;
	}
	bio_endio(b,error);
	return 0;
}

static int dm_flush(gendisk*disk){
	dm_device*dm=disk?disk->private:NULL;
	return dm?dm_flush_targets(dm):EINVAL;
}

static bool dm_flush_supported(gendisk*disk){
	dm_device*dm=disk?disk->private:NULL;
	if(!dm)return false;
	for(size_t index=0;index<dm->count;index++){
		dm_target*target=&dm->targets[index];
		if(!target->type->flush_supported||!target->type->flush_supported(target))
			return false;
	}
	return true;
}

static int dm_reset(gendisk*disk,bool extended_verify){
	(void)extended_verify;
	return disk&&disk->private?0:EINVAL;
}

/* A table with a hole can no longer serve the volume on it. */
static bool dm_lower_gone(gendisk*disk){
	dm_device*dm=disk?disk->private:NULL;
	bool gone=false;
	if(!dm)return false;
	mutex_lock_uninterruptible(&dm_lock);
	for(size_t index=0;!gone&&index<dm->count;index++)
		gone=dm->targets[index].device&&blk_disk_is_gone(dm->targets[index].device);
	mutex_unlock(&dm_lock);
	return gone;
}

/* Counts only the targets on a disk, unlike zero or error. */
static int dm_lower(gendisk*disk,unsigned index,gendisk**lower){
	dm_device*dm=disk->private;
	int r=ENOENT;
	mutex_lock_uninterruptible(&dm_lock);
	for(size_t at=0;r==ENOENT&&at<dm->count;at++)
		if(dm->targets[at].device&&!index--)r=(*lower=blk_disk_get(dm->targets[at].device))?0:ENODEV;
	mutex_unlock(&dm_lock);
	return r;
}

static const block_device_operations dm_ops={
	.lower_gone=dm_lower_gone,
	.lower=dm_lower,
	.submit=dm_submit,
	.flush=dm_flush,
	.flush_supported=dm_flush_supported,
	.reset=dm_reset,
};

static int dm_release_targets(dm_target*targets,size_t count){
	int first=0,r;
	for(size_t index=0;index<count;index++){
		if(!targets[index].type||!targets[index].type->release)continue;
		r=targets[index].type->release(&targets[index]);
		if(r&&!first)first=r;
	}
	return first;
}

static int dm_prepare_targets(dm_target*targets,size_t count){
	int first=0,r;
	for(size_t index=0;index<count;index++){
		if(!targets[index].type||!targets[index].type->prepare_release)continue;
		r=targets[index].type->prepare_release(&targets[index]);
		if(r&&!first)first=r;
	}
	return first;
}

static void dm_wait_disk_idle(gendisk*disk){
#ifdef CONFIG_FULL_SELFTEST
	if(dm_teardown_wait_hook)dm_teardown_wait_hook();
#endif
	for(;;){
		unsigned in_flight;
		spinlock_lock(&disk->lifetime_lock);
		in_flight=disk->in_flight;
		spinlock_unlock(&disk->lifetime_lock);
		if(!in_flight)return;
		task_yield();
	}
}

static int dm_begin_teardown(gendisk*disk){
	int r=0;
	spinlock_lock(&disk->lifetime_lock);
	if(disk->remove_active||disk->openers>disk->probe_users)r=EBUSY;
	else disk->removing=true;
	spinlock_unlock(&disk->lifetime_lock);
	return r;
}

static void dm_abort_teardown(gendisk*disk){
	spinlock_lock(&disk->lifetime_lock);
	disk->removing=false;
	disk->probe_stopped=false;
	completion_reinit(&disk->probe_idle);
	spinlock_unlock(&disk->lifetime_lock);
}

static void dm_disarm_targets(dm_target*targets,size_t count){
	for(size_t index=0;index<count;index++){
		targets[index].device=NULL;
		targets[index].private=NULL;
		targets[index].pinned_guard=NULL;
		targets[index].crypto_key=NULL;
		targets[index].owned_crypto_key=NULL;
		targets[index].crypto_profile=NULL;
		targets[index].crypto_keyslot=NULL;
	}
}

static bool dm_identifier_reserved(const char*value){
	return !strcmp(value,".")||!strcmp(value,"..")||!strcmp(value,"control");
}

static bool dm_name_reserved(const char*name){
	if(dm_identifier_reserved(name))return true;
	for(const char*cursor=name;*cursor;cursor++)
		if(*cursor=='/'||*cursor=='\\'||*cursor==' '||*cursor=='\t')return true;
	return false;
}

/* Contiguous from sector 0, aligned to the block size every target can serve. */
static int dm_check_table(const dm_target*targets,size_t count,bool read_only,unsigned*block,sector_t*capacity){
	sector_t next=0;
	unsigned size=BLOCK_SECTOR_SIZE;
	for(size_t index=0;index<count;index++){
		const dm_target*target=&targets[index];
		if(!target->type||!target->type->io||!target->length||target->start!=next)return EINVAL;
		if(target->block_size&&
			(target->block_size<BLOCK_SECTOR_SIZE||target->block_size%BLOCK_SECTOR_SIZE))return EINVAL;
		if(target->length>UINT64_MAX-next)return EOVERFLOW;
		if(target->device){
			if(target->device->logical_block_size>size)size=target->device->logical_block_size;
			if(!read_only&&blk_disk_read_only(target->device))return EROFS;
		}
		if(target->block_size>size)size=target->block_size;
		next+=target->length;
	}
	for(size_t index=0;index<count;index++){
		const dm_target*target=&targets[index];
		sector_t ratio=size/BLOCK_SECTOR_SIZE;
		if(target->start%ratio||target->length%ratio||(target->device&&target->offset%ratio))return EINVAL;
	}
	*block=size,*capacity=next;
	return 0;
}

static int dm_create_disk(const char*name,const char*uuid,dm_target*targets,size_t count,
	bool read_only,bool partitions,uint64_t logical_of,gendisk**out){
	dm_device*dm=NULL;
	unsigned index,block;
	sector_t capacity,claim_start=0;
	size_t name_length,uuid_length=0;
	int r;
	if(unlikely(!name||!name[0]||!targets||!count||!out))RET(EINVAL);
	name_length=strnlen(name,sizeof(dm->dm_name));
	if(name_length>=sizeof(dm->dm_name))RET(ENAMETOOLONG);
	if(dm_name_reserved(name))RET(EINVAL);
	if(uuid){
		uuid_length=strnlen(uuid,sizeof(dm->uuid));
		if(uuid_length>=sizeof(dm->uuid))RET(ENAMETOOLONG);
		if(!uuid_length)RET(EINVAL);
		if(dm_identifier_reserved(uuid))RET(EINVAL);
	}
	if(count>SIZE_MAX/sizeof(*dm->targets))RET(EOVERFLOW);
	if(count>DM_MAX_TARGETS)RET(E2BIG);
	if((r=dm_check_table(targets,count,read_only,&block,&capacity))!=0)return r;
	mutex_lock_uninterruptible(&dm_lock);
	for(index=0;index<DM_DEVICES_MAX;index++)
		if(dm_devices[index].used&&
			(!strcmp(dm_devices[index].dm_name,name)||
			 (uuid&&dm_devices[index].uuid[0]&&!strcmp(dm_devices[index].uuid,uuid)))){
			mutex_unlock(&dm_lock);
			RET(EEXIST);
		}
	for(index=0;index<DM_DEVICES_MAX&&dm_devices[index].used;index++);
	if(index==DM_DEVICES_MAX){
		mutex_unlock(&dm_lock);
		RET(ENOSPC);
	}
	dm=&dm_devices[index];
	memset(dm,0,sizeof(*dm));
	if(!(dm->targets=malloc(count*sizeof(*targets)))){
		mutex_unlock(&dm_lock);
		RET(ENOMEM);
	}
	memcpy(dm->targets,targets,count*sizeof(*targets));
	strlcpy(dm->dm_name,name,sizeof(dm->dm_name));
	if(uuid)strlcpy(dm->uuid,uuid,sizeof(dm->uuid));
	dm->count=count;
	blk_queue_init(&dm->queue);
	dm->queue.crypto_passthrough=true;
	(void)snprintf(dm->disk.name,sizeof(dm->disk.name),"dm-%u",index);
	strlcpy(dm->disk.part_label,name,sizeof(dm->disk.part_label));
	/* Reserve the legacy partition minors even when the initial scan is disabled. */
	dm->disk.dev=makedev(DM_MAJOR,index*(BLOCK_LEGACY_PARTITIONS+1U));
	dm->disk.capacity=capacity;
	dm->disk.logical_block_size=block;
	dm->disk.physical_block_size=block;
	dm->disk.read_only=read_only;
	dm->disk.logical_of=logical_of;
	for(index=0;index<count;index++)
		if(blk_write_caching(dm->targets[index].device))
			dm->disk.write_caching=true;
	/* As Linux dm, a mapped device is not scanned for a partition table unless asked (a whole virtual disk). */
	dm->disk.no_partition_scan=!partitions;
	dm->disk.queue=&dm->queue;
	dm->disk.ops=&dm_ops;
	dm->disk.private=dm;
	if(count==1&&dm->targets[0].device&&dm->targets[0].type==&dm_default_key_target){
		if((r=dm_claim_start(&dm->targets[0],&claim_start))!=0){
			free(dm->targets);
			memset(dm,0,sizeof(*dm));
			mutex_unlock(&dm_lock);
			return r;
		}
		dm->disk.parent=dm->targets[0].device;
		dm->disk.start_sector=claim_start;
	}
	dm->used=true;
#ifdef CONFIG_FULL_SELFTEST
	if((r=dm_add_disk_test_error?:add_disk(&dm->disk))!=0){
#else
	if((r=add_disk(&dm->disk))!=0){
#endif
		free(dm->targets);
		memset(dm,0,sizeof(*dm));
		mutex_unlock(&dm_lock);
		return r;
	}
	dm_disarm_targets(targets,count);
	*out=&dm->disk;
	mutex_unlock(&dm_lock);
	dm_default_key_object_changed();
	return 0;
}

int dm_create_flags(const char*name,const char*uuid,dm_target*targets,size_t count,
	bool read_only,bool partitions,gendisk**out){
	return dm_create_disk(name,uuid,targets,count,read_only,partitions,0,out);
}

int dm_create_logical(const char*name,dm_target*targets,size_t count,const gendisk*super,gendisk**out){
	if(unlikely(!super||!super->registry_id))RET(EINVAL);
	return dm_create_disk(name,NULL,targets,count,true,false,super->registry_id,out);
}

int dm_default_key_resize(gendisk*disk,sector_t length){
	dm_device*dm=disk?disk->private:NULL;
	int r;
	if(unlikely(!dm||dm<dm_devices||dm>=dm_devices+DM_DEVICES_MAX||&dm->disk!=disk))RET(EINVAL);
	mutex_lock_uninterruptible(&dm_lock);
	if(!dm->used||dm->count!=1||dm->targets[0].type!=&dm_default_key_target){
		r=EINVAL;
		goto out;
	}
	if((r=dm_default_key_check_length(&dm->targets[0],length))!=0)goto out;
	spinlock_lock(&disk->lifetime_lock);
	if(!disk->registered||disk->removing)r=ENODEV;
	else if(disk->in_flight)r=EBUSY;
	else dm->targets[0].length=length,disk->capacity=length,r=0;
	spinlock_unlock(&disk->lifetime_lock);
out:
	mutex_unlock(&dm_lock);
	if(!r)dm_default_key_object_changed();
	return r;
}

static void dm_default_key_state_get(dm_device*dm,dm_default_key_state*state){
	dm_target*target=&dm->targets[0];
	memzero(state,sizeof(*state));
	strlcpy(state->name,dm->disk.name,sizeof(state->name));
	strlcpy(state->backing,target->device->name,sizeof(state->backing));
	state->start=target->start;state->length=target->length;state->offset=target->offset;
	state->backing_start=target->device->start_sector;state->params=target->default_key;
}

static bool dm_partition_identity_equal(const blk_partition_info*a,const blk_partition_info*b){
	static const uint8_t zero[16]={0};
	if(a->scheme!=b->scheme)return false;
	switch(a->scheme){
	case BLK_PARTITION_GPT:
		return memcmp(a->unique_guid,zero,sizeof(zero))&&
			memcmp(b->unique_guid,zero,sizeof(zero))&&
			!memcmp(a->unique_guid,b->unique_guid,sizeof(a->unique_guid));
	case BLK_PARTITION_MBR:
		return a->mbr_disk_signature&&a->mbr_disk_signature==b->mbr_disk_signature&&
			a->number==b->number;
	case BLK_PARTITION_NONE:
		return true;
	default:return false;
	}
}

size_t dm_default_key_states(dm_default_key_state*states,size_t count){
	size_t found=0;
	mutex_lock_uninterruptible(&dm_lock);
	for(size_t index=0;index<DM_DEVICES_MAX;index++){
		dm_device*dm=&dm_devices[index];
		if(!dm->used||dm->count!=1||dm->targets[0].type!=&dm_default_key_target)continue;
		if(found<count)dm_default_key_state_get(dm,&states[found]);
		found++;
	}
	mutex_unlock(&dm_lock);
	return found;
}

static int dm_default_key_detach_locked(dm_device*dm,dm_default_key_binding*binding,
	dm_default_key_state*state){
	gendisk*disk=&dm->disk;
	dm_default_key_binding saved={0};
	dm_target*target;
	gendisk*root;
	int r;
	if(!dm->used||dm->count!=1||dm->targets[0].type!=&dm_default_key_target){
		return EINVAL;
	}
	target=&dm->targets[0];
	root=target->device;
	while(root->parent)root=root->parent;
	saved=(dm_default_key_binding){
		.start=target->start,.offset=target->offset,.backing_start=target->device->start_sector,
		.backing_diskseq=blk_disk_sequence(root),
		.backing_media_generation=blk_disk_media_generation(root),
			.backing_partition=target->device->partition,.params=target->default_key,
			.key=target->crypto_key,.owned_key=target->owned_crypto_key,
				.crypto_profile=target->crypto_profile,.crypto_keyslot=target->crypto_keyslot,
		.read_only=disk->read_only,.valid=true,
	};
	strlcpy(saved.label,disk->part_label,sizeof(saved.label));
	if(target->default_key.wrapped_key){
		if((r=dm_begin_teardown(disk))!=0)return r;
		dm_wait_disk_idle(disk);
		if((r=dm_prepare_targets(dm->targets,dm->count))!=0)return r;
	}
	if((r=del_disk_no_notify(disk))!=0){
		if(target->default_key.wrapped_key)dm_abort_teardown(disk);
		return r;
	}
	if(state)dm_default_key_state_get(dm,state);
	if(target->default_key.wrapped_key){
		saved.crypto_profile=NULL;
		saved.crypto_keyslot=NULL;
		dm_target_default_key_transfer(target,&saved);
	}else{
		target->owned_crypto_key=NULL;
		dm_release_targets(dm->targets,dm->count);
	}
	free(dm->targets);
	memset(dm,0,sizeof(*dm));
	*binding=saved;
	return 0;
}

int dm_default_key_detach(gendisk*disk,dm_default_key_binding*binding){
	dm_device*dm=disk?disk->private:NULL;
	int r;
	if(unlikely(!binding||!dm||dm<dm_devices||dm>=dm_devices+DM_DEVICES_MAX||&dm->disk!=disk))RET(EINVAL);
	blk_disk_media_transaction_begin(NULL);
	mutex_lock_uninterruptible(&dm_lock);
	r=dm_default_key_detach_locked(dm,binding,NULL);
	mutex_unlock(&dm_lock);
	blk_disk_media_transaction_end(NULL);
	if(r&&r!=EINVAL&&r!=ENOMEM)blk_disk_notify_policy_change(disk);
	if(!r)dm_default_key_object_changed();
	return r;
}

int dm_default_key_detach_name(const char*name,dm_default_key_binding*binding,dm_default_key_state*state){
	int r=ENODEV;
	gendisk*notify_disk=NULL;
	if(!name||!binding||!state)return EINVAL;
	blk_disk_media_transaction_begin(NULL);
	mutex_lock_uninterruptible(&dm_lock);
	for(size_t index=0;index<DM_DEVICES_MAX;index++){
		dm_device*dm=&dm_devices[index];
		if(dm->used&&!strcmp(dm->disk.name,name)){
			notify_disk=&dm->disk;
			r=dm_default_key_detach_locked(dm,binding,state);
			break;
		}
	}
	mutex_unlock(&dm_lock);
	blk_disk_media_transaction_end(NULL);
	if(r&&r!=EINVAL&&r!=ENOMEM&&notify_disk)blk_disk_notify_policy_change(notify_disk);
	if(!r)dm_default_key_object_changed();
	return r;
}

int dm_default_key_rebind(dm_default_key_binding*binding,gendisk**device,
	sector_t start,sector_t length,sector_t offset,const dm_default_key_params*params,
		const blk_crypto_key*key,gendisk**out){
	gendisk*backing;
	gendisk*root;
	dm_target target;
	blk_crypto_key*lease_key;
	int r;
	if(unlikely(!binding||!binding->valid||!device||!(backing=*device)||!params||!key||!out))RET(EINVAL);
	root=backing;
	while(root->parent)root=root->parent;
	blk_disk_media_transaction_begin(root);
	if(start!=binding->start||offset!=binding->offset||backing->start_sector!=binding->backing_start||
		blk_disk_sequence(root)!=binding->backing_diskseq||
		blk_disk_media_generation(root)!=binding->backing_media_generation||
		!dm_partition_identity_equal(&backing->partition,&binding->backing_partition)||key!=binding->key||
		params->iv_offset!=binding->params.iv_offset||params->dun_start!=binding->params.dun_start||
		params->sector_size!=binding->params.sector_size||params->wrapped_key!=binding->params.wrapped_key||
		params->skip!=binding->params.skip||params->iv_large_sectors!=binding->params.iv_large_sectors||
		params->allow_discards!=binding->params.allow_discards){
		r=EINVAL;
		goto out;
	}
	if((r=dm_target_default_key(&target,start,length,backing,offset,params,key))!=0)goto out;
	*device=NULL;
	lease_key=binding->owned_key;
	if((r=dm_create(binding->label,NULL,&target,1,binding->read_only,out))!=0){
		dm_target_destroy(&target);
		goto out;
	}
	if(params->wrapped_key)dm_default_key_key_free(&binding->owned_key);
	else if(lease_key&&(r=dm_default_key_adopt_owned_key(*out,lease_key))!=0){
		(void)dm_remove(*out);
		*out=NULL;
		goto out;
	}
	binding->owned_key=NULL;
	binding->crypto_keyslot=NULL;
	binding->crypto_profile=NULL;
	binding->valid=false;
	binding->key=NULL;
out:
	blk_disk_media_transaction_end(root);
	return r;
}

int dm_default_key_binding_close(dm_default_key_binding*binding){
	if(!binding||!binding->valid)return EINVAL;
	dm_default_key_binding_release(binding);
	return 0;
}

int dm_target_destroy(dm_target*target){
	int r=0;
	if(!target)return EINVAL;
	if(target->type&&target->type->release)r=target->type->release(target);
	if(r)return r;
	explicit_bzero(target,sizeof(*target));
	return 0;
}

int dm_default_key_adopt_owned_key(gendisk*disk,blk_crypto_key*key){
	dm_device*dm=disk?disk->private:NULL;
	dm_target*target;
	int r;
	if(!dm||!key||dm<dm_devices||dm>=dm_devices+DM_DEVICES_MAX||&dm->disk!=disk)
		return EINVAL;
	mutex_lock_uninterruptible(&dm_lock);
	if(!dm->used||dm->count!=1||
		(target=&dm->targets[0])->type!=&dm_default_key_target||
		target->crypto_key!=key||target->owned_crypto_key)
		r=EINVAL;
	else if(!target->crypto_keyslot&&!target->crypto_profile)
		target->owned_crypto_key=key,r=0;
	else if(!target->crypto_keyslot||!target->crypto_profile)
		r=EINVAL;
	else target->owned_crypto_key=key,r=0;
	mutex_unlock(&dm_lock);
	return r;
}

void dm_default_key_binding_release(dm_default_key_binding*binding){
	if(!binding)return;
	if(binding->owned_key){
		int r=0;
		if(binding->crypto_profile&&binding->crypto_keyslot)
			r=blk_crypto_evict_key(binding->crypto_profile,binding->owned_key);
		if(r&&binding->crypto_keyslot&&
			!blk_crypto_keyslot_take_ownership(binding->crypto_keyslot,binding->owned_key))
			binding->owned_key=NULL;
	}
	dm_default_key_key_free(&binding->owned_key);
	explicit_bzero(binding,sizeof(*binding));
}

int dm_create(const char*name,const char*uuid,dm_target*targets,size_t count,bool read_only,gendisk**out){
	return dm_create_flags(name,uuid,targets,count,read_only,false,out);
}

int dm_for_each_target(gendisk*disk,int(*fn)(void*arg,const dm_target*target),void*arg){
	dm_device*dm=disk?disk->private:NULL;
	int r=0;
	if(unlikely(!fn||!dm||dm<dm_devices||dm>=dm_devices+DM_DEVICES_MAX||&dm->disk!=disk))RET(EINVAL);
	mutex_lock_uninterruptible(&dm_lock);
	if(!dm->used)r=EINVAL;
	for(size_t i=0;!r&&i<dm->count;i++)r=fn(arg,&dm->targets[i]);
	mutex_unlock(&dm_lock);
	return r;
}

int dm_remove(gendisk*disk){
	dm_device*dm=disk?disk->private:NULL;
	int r;
	if(unlikely(!dm||dm<dm_devices||dm>=dm_devices+DM_DEVICES_MAX||&dm->disk!=disk))RET(EINVAL);
	mutex_lock_uninterruptible(&dm_lock);
	if(!dm->used){
		mutex_unlock(&dm_lock);
		RET(EINVAL);
	}
	if((r=dm_begin_teardown(disk))!=0){
		mutex_unlock(&dm_lock);
		return r;
	}
	dm_wait_disk_idle(disk);
	if((r=dm_prepare_targets(dm->targets,dm->count))!=0){
		mutex_unlock(&dm_lock);
		return r;
	}
	if((r=del_disk(disk))!=0){
		dm_abort_teardown(disk);
		mutex_unlock(&dm_lock);
		return r;
	}
	r=dm_release_targets(dm->targets,dm->count);
	free(dm->targets);
	memset(dm,0,sizeof(*dm));
	mutex_unlock(&dm_lock);
	dm_default_key_object_changed();
	return r;
}
