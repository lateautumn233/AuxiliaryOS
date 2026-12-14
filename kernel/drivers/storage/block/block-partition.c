/*
 *
 * Copyright (C) 2023 BigfootACA <bigfoot@classfun.cn>
 *
 * SPDX-License-Identifier: LGPL-3.0-or-later
 *
 * Partition parser registry and shared helpers
 *
 */

#include<crc.h>
#include<stdio.h>
#include<kernel/storage/block.h>
#include<kernel/storage/block-registry.h>
#include<kernel/storage/device-mapper.h>
#include<kernel/core/initdata.h>
#include<kernel/core/log.h>
#include<kernel/soc/cpu.h>
#include<kernel/task/task-api.h>
#include"block-partition-private.h"
#include"block-registry-private.h"


unsigned block_extended_minor;

typedef struct blk_partition_candidate{
	bool present;
	sector_t start,count;
	char label[FILE_NAME_MAX];
	blk_partition_info info;
}blk_partition_candidate;

struct blk_partition_scan{
	blk_partition_info info;
	bool has_info;
	int error;
	blk_partition_candidate candidates[BLOCK_MAX_PARTITIONS];
	devfs_unregister_item items[BLOCK_MAX_PARTITIONS];
	devfs_register_item additions[BLOCK_MAX_PARTITIONS];
	gendisk*removed[BLOCK_MAX_PARTITIONS];
	gendisk*added[BLOCK_MAX_PARTITIONS];
	gendisk*disk;
	size_t removed_count,added_count;
	unsigned indices[BLOCK_MAX_PARTITIONS];
	bool marked[BLOCK_MAX_PARTITIONS];
};

static bool partition_owned(gendisk*disk){
	task*current=task_current();
	if(!__atomic_load_n(&disk->partition_owner_active,__ATOMIC_ACQUIRE)||
	   __atomic_load_n(&disk->partition_owner,__ATOMIC_RELAXED)!=current)return false;
	return current||__atomic_load_n(&disk->partition_owner_cpu,__ATOMIC_RELAXED)==cpu_get_current();
}

void blk_partition_scan_fail(gendisk*disk,int error){
	if(error&&partition_owned(disk)&&disk->partition_scan&&!disk->partition_scan->error)
		disk->partition_scan->error=error;
}

void blk_partition_note(gendisk*disk,const blk_partition_info*info){
	if(partition_owned(disk)&&disk->partition_scan){
		disk->partition_scan->info=*info;
		disk->partition_scan->has_info=true;
		return;
	}
	spinlock_lock(&disk->lifetime_lock);
	disk->partition=*info;
	spinlock_unlock(&disk->lifetime_lock);
	blk_disk_notify_policy_change(disk);
}

uint32_t block_partition_le32(const uint8_t*p){
	return (uint32_t)p[0]|(uint32_t)p[1]<<8|(uint32_t)p[2]<<16|(uint32_t)p[3]<<24;
}

uint64_t block_partition_le64(const uint8_t*p){
	return (uint64_t)block_partition_le32(p)|(uint64_t)block_partition_le32(p+4U)<<32;
}

void block_partition_store_le32(uint8_t*p,uint32_t value){
	p[0]=(uint8_t)value;
	p[1]=(uint8_t)(value>>8);
	p[2]=(uint8_t)(value>>16);
	p[3]=(uint8_t)(value>>24);
}

bool block_partition_bytes_zero(const uint8_t*data,size_t length){
	for(size_t i=0;i<length;i++)if(data[i])return false;
	return true;
}

bool block_partition_name_append(char*name,size_t length,size_t*used,uint32_t codepoint){
	unsigned bytes;
	if(codepoint<=0x7fU)bytes=1;
	else if(codepoint<=0x7ffU)bytes=2;
	else if(codepoint<=0xffffU)bytes=3;
	else bytes=4;
	if(*used+bytes>=length)return false;
	if(bytes==1)name[(*used)++]=(char)codepoint;
	else if(bytes==2){
		name[(*used)++]=(char)(0xc0U|(codepoint>>6));
		name[(*used)++]=(char)(0x80U|(codepoint&0x3fU));
	}else if(bytes==3){
		name[(*used)++]=(char)(0xe0U|(codepoint>>12));
		name[(*used)++]=(char)(0x80U|((codepoint>>6)&0x3fU));
		name[(*used)++]=(char)(0x80U|(codepoint&0x3fU));
	}else{
		name[(*used)++]=(char)(0xf0U|(codepoint>>18));
		name[(*used)++]=(char)(0x80U|((codepoint>>12)&0x3fU));
		name[(*used)++]=(char)(0x80U|((codepoint>>6)&0x3fU));
		name[(*used)++]=(char)(0x80U|(codepoint&0x3fU));
	}
	return true;
}

void block_partition_utf16_name(const uint8_t*entry,size_t entry_size,char*name,size_t length){
	size_t units=entry_size>56U?MIN((entry_size-56U)/2U,36U):0,used=0;
	for(size_t index=0;index<units;index++){
		uint32_t codepoint=(uint32_t)entry[56U+index*2U]|(uint32_t)entry[57U+index*2U]<<8;
		if(!codepoint)break;
		if(codepoint>=0xd800U&&codepoint<=0xdbffU&&index+1U<units){
			uint32_t low=(uint32_t)entry[58U+index*2U]|(uint32_t)entry[59U+index*2U]<<8;
			if(low>=0xdc00U&&low<=0xdfffU){
				codepoint=0x10000U+((codepoint-0xd800U)<<10)+(low-0xdc00U);
				index++;
			}else codepoint=0xfffdU;
		}else if(codepoint>=0xdc00U&&codepoint<=0xdfffU)codepoint=0xfffdU;
		if(!block_partition_name_append(name,length,&used,codepoint))break;
	}
	name[used]=0;
}

dev_t blk_alloc_extended_dev(void){
	return makedev(BLOCK_EXTENDED_MAJOR,__atomic_fetch_add(&block_extended_minor,1U,__ATOMIC_RELAXED));
}

static int partition_alloc(gendisk*d,unsigned index,sector_t start,sector_t count,
	const char*label,const blk_partition_info*info,gendisk**out){
	gendisk*p;
	int used;
	if(unlikely(!d||index>=BLOCK_MAX_PARTITIONS||!count))return EINVAL;
	if(unlikely(start>d->capacity||count>d->capacity-start||d->start_sector>UINT64_MAX-start))return ERANGE;
	if(unlikely(!(p=zalloc(sizeof(*p)))))return ENOMEM;
	used=snprintf(p->name,sizeof(p->name),"%s%u",d->name,index+1U);
	if(unlikely(used<0||(size_t)used>=sizeof(p->name))){
		free(p);
		return ENAMETOOLONG;
	}
	if(index<BLOCK_LEGACY_PARTITIONS)
		p->dev=makedev(major(d->dev),minor(d->dev)+index+1U);
	else p->dev=blk_alloc_extended_dev();
	if(label)strlcpy(p->part_label,label,sizeof(p->part_label));
	p->partition.number=index+1U;
	if(info)p->partition=*info;
	else{
		p->partition.start_lba=d->start_sector/BLOCK_SECTOR_SIZE+start/BLOCK_SECTOR_SIZE;
		p->partition.size_lba=count/BLOCK_SECTOR_SIZE;
	}
	p->capacity=count;
	p->partition_capacity=count;
	p->start_sector=d->start_sector+start;
	p->logical_block_size=d->logical_block_size;
	p->max_raw_io_bytes=d->max_raw_io_bytes;
	p->physical_block_size=d->physical_block_size;
	p->io_align=d->io_align;
	p->minimum_io_size=d->minimum_io_size;
	p->optimal_io_size=d->optimal_io_size;
	p->max_discard_sectors=d->max_discard_sectors;
	p->discard_granularity=d->discard_granularity;
	p->max_secure_erase_sectors=d->max_secure_erase_sectors;
	p->secure_erase_granularity=d->secure_erase_granularity;
	p->discard_zeroes=d->discard_zeroes;
	if(d->physical_block_size){
		unsigned physical=d->physical_block_size;
		unsigned shift=(unsigned)(start%(physical/BLOCK_SECTOR_SIZE))*BLOCK_SECTOR_SIZE;
		p->alignment_offset=(unsigned)(((uint64_t)d->alignment_offset+physical-shift)%physical);
	}
	p->read_only=d->read_only;
	p->erase_read_only=d->erase_read_only;
	p->hardware_read_only=d->hardware_read_only;
	p->readonly_policy=d->readonly_policy;
	p->removable=d->removable;
	p->no_media=d->no_media;
	p->write_caching=d->write_caching;
	p->protection_valid=d->protection_valid;
	p->write_protected=d->write_protected;
	p->boot_lun_valid=d->boot_lun_valid;
	p->boot_lun_enabled=d->boot_lun_enabled;
	p->boot_lun=d->boot_lun;
		p->ufs_device_descriptor_crc = d->ufs_device_descriptor_crc;
		p->ufs_unit_descriptor_crc = d->ufs_unit_descriptor_crc;
	p->lun_valid=d->lun_valid;
	p->lun=d->lun;
	p->identity=d->identity;
	p->queue=d->queue,p->ops=d->ops,p->private=d->private,p->parent=d;
	*out=p;
	return 0;
}

static int partition_add_locked(gendisk*d,unsigned index,sector_t start,sector_t count,
	const char*label,const blk_partition_info*info){
	gendisk*p;
	int r;
	if(d->partitions[index])return EEXIST;
	if((r=partition_alloc(d,index,start,count,label,info,&p)))return r;
	d->partitions[index]=p;
	if((r=add_disk(p))!=0){
		d->partitions[index]=NULL;
		free(p);
		return r;
	}
	/* Android dynamic partitions live inside "super"; map them as dm devices. */
	if(label&&!strcmp(label,"super"))(void)dm_android_super_scan(p);
	return 0;
}

int blk_partition_add(gendisk*d,unsigned index,sector_t start,sector_t count,const char*label,const blk_partition_info*info){
	int r;
	if(!d||index>=BLOCK_MAX_PARTITIONS||!count)return EINVAL;
	if(start>d->capacity||count>d->capacity-start||d->start_sector>UINT64_MAX-start)return ERANGE;
	if(partition_owned(d)&&d->partition_scan){
		blk_partition_candidate*c=&d->partition_scan->candidates[index];
		if(c->present)return EEXIST;
		if(info&&info->scheme==BLK_PARTITION_GPT&&
		   block_partition_bytes_zero(info->unique_guid,sizeof(info->unique_guid)))return EINVAL;
		for(unsigned i=0;i<BLOCK_MAX_PARTITIONS;i++){
			blk_partition_candidate*other=&d->partition_scan->candidates[i];
			if(!other->present)continue;
			if(info&&info->scheme!=BLK_PARTITION_ELTORITO&&
			   other->info.scheme!=BLK_PARTITION_ELTORITO&&
			   start<other->start+other->count&&other->start<start+count)return EINVAL;
			if(info&&info->scheme==BLK_PARTITION_GPT&&other->info.scheme==BLK_PARTITION_GPT&&
			   !memcmp(info->unique_guid,other->info.unique_guid,sizeof(info->unique_guid)))return EINVAL;
		}
		c->present=true,c->start=start,c->count=count;
		if(label)strlcpy(c->label,label,sizeof(c->label));
		if(info)c->info=*info;
		return 0;
	}
	if(partition_owned(d))
		return partition_add_locked(d,index,start,count,label,info);
	if((r=mutex_lock(&d->partition_lock)))return r;
	r=partition_add_locked(d,index,start,count,label,info);
	mutex_unlock(&d->partition_lock);
	return r;
}

int blk_partition_add_next(gendisk*d,sector_t start,sector_t count,const char*label,const blk_partition_info*info){
	blk_partition_info next;
	bool owner;
	unsigned index;
	int r;
	if(!d||!info||!count)return EINVAL;
	if(start>d->capacity||count>d->capacity-start||d->start_sector>UINT64_MAX-start)return ERANGE;
	owner=partition_owned(d);
	if(!owner&&(r=mutex_lock(&d->partition_lock)))return r;
	for(index=0;index<BLOCK_MAX_PARTITIONS;index++){
		if(owner&&d->partition_scan){
			if(!d->partition_scan->candidates[index].present)break;
		}else if(!d->partitions[index])break;
	}
	if(index==BLOCK_MAX_PARTITIONS)r=ENOSPC;
	else{
		next=*info;
		next.number=index+1;
		if(owner&&d->partition_scan)r=blk_partition_add(d,index,start,count,label,&next);
		else r=partition_add_locked(d,index,start,count,label,&next);
	}
	if(!owner)mutex_unlock(&d->partition_lock);
	return r;
}

int blk_partition_publish(gendisk*disk,const blk_partition_info*info,const char*label){
	if(!disk||!info||!info->size_lba||info->start_lba>UINT64_MAX)return EINVAL;
	return blk_partition_add_next(
		disk,(sector_t)(info->start_lba*BLOCK_SECTOR_SIZE),
		(sector_t)(info->size_lba*BLOCK_SECTOR_SIZE),label,info
	);
}

static int partition_parse(gendisk*disk,const uint8_t*sector,sector_t ratio){
	int result=ENOENT;
	FOREACH_INITDATA(INITDATA_PARTITION_PARSER,item){
		const blk_partition_parser*parser=item.data?item.data->value:NULL;
		if(!parser||!parser->parse)continue;
		result=parser->parse(disk,sector,ratio);
		if(result!=ENOENT)return result;
	}
	return result;
}

static int parse_partitions_locked(gendisk*disk){
	uint8_t*sector;
	size_t block;
	sector_t ratio;
	int r;
	if(unlikely(!disk||disk->parent))RET(EINVAL);
	block=disk->logical_block_size?:BLOCK_SECTOR_SIZE;
	ratio=block/BLOCK_SECTOR_SIZE;
	if(unlikely(block<BLOCK_SECTOR_SIZE||block%BLOCK_SECTOR_SIZE||!ratio))RET(EINVAL);
	if(unlikely((r=blk_disk_enter_io(disk))))return r;
	if(disk->readonly_policy&&blk_readonly_window_disk_open(disk->readonly_policy,disk)){
		r=EBUSY;
		goto out;
	}
	if(unlikely(!(sector=malloc(block)))){
		r=ENOMEM;
		goto out;
	}
	r=blk_read(disk,0,sector,block);
	if(!r)r=partition_parse(disk,sector,ratio);
	if(disk->partition_scan&&disk->partition_scan->error)r=disk->partition_scan->error;
	if(!r)blk_disk_bump_partition_generation(disk);
	free(sector);
out:
	blk_disk_exit_io(disk);
	return r;
}

int blk_parse_partitions(gendisk*disk){
	int r;
	if(!disk||disk->parent)return EINVAL;
	if((r=mutex_lock(&disk->partition_lock)))return r;
	__atomic_store_n(&disk->partition_owner,task_current(),__ATOMIC_RELAXED);
	__atomic_store_n(&disk->partition_owner_cpu,cpu_get_current(),__ATOMIC_RELAXED);
	__atomic_store_n(&disk->partition_owner_active,true,__ATOMIC_RELEASE);
	r=parse_partitions_locked(disk);
	__atomic_store_n(&disk->partition_owner_active,false,__ATOMIC_RELEASE);
	__atomic_store_n(&disk->partition_owner,NULL,__ATOMIC_RELAXED);
	__atomic_store_n(&disk->partition_owner_cpu,NULL,__ATOMIC_RELAXED);
	mutex_unlock(&disk->partition_lock);
	return r;
}

static bool partition_matches(gendisk*disk,gendisk*part,const blk_partition_candidate*candidate){
	if(!candidate->present||part->start_sector!=disk->start_sector+candidate->start||
	   part->capacity!=candidate->count||part->partition.scheme!=candidate->info.scheme)return false;
	return candidate->info.scheme!=BLK_PARTITION_GPT||
		!memcmp(part->partition.unique_guid,candidate->info.unique_guid,sizeof(candidate->info.unique_guid));
}

static void partition_publish_batch(void*data){
	blk_partition_scan*scan=data;
	gendisk*disk=scan->disk;
	blk_registry_replace_partitions(scan->removed,scan->removed_count,scan->added,scan->added_count);
	for(size_t i=0;i<scan->removed_count;i++)disk->partitions[scan->indices[i]]=NULL;
	for(size_t i=0;i<scan->added_count;i++){
		gendisk*part=scan->added[i];
		disk->partitions[part->partition.number-1]=part;
	}
}

int blk_rescan_partitions_owner(gendisk*disk,file*owner){
	blk_partition_scan*scan;
	devfs_unregister_item*items;
	gendisk**removed;
	unsigned*indices;
	bool*marked;
	size_t count=0,reserved=0;
	bool active=false,editing=false;
	int r;
	if(!disk||disk->parent)return EINVAL;
	if(!(scan=zalloc(sizeof(*scan))))return ENOMEM;
	scan->disk=disk;
	items=scan->items,removed=scan->removed,indices=scan->indices,marked=scan->marked;
	if((r=mutex_lock(&disk->partition_lock)))goto free_scan;
	spinlock_lock(&disk->lifetime_lock);
	if(!disk->registered||disk->removing||disk->remove_active)r=ENODEV;
	else r=0;
	spinlock_unlock(&disk->lifetime_lock);
	if(r)goto unlock_partition;
	if((r=mutex_lock(&disk->raw_io_lock)))goto unlock_partition;
	spinlock_lock(&disk->claim_lock);
	if(disk->rescan_active||(disk->partition_editor&&disk->partition_editor!=owner))r=EBUSY;
	else{
		disk->rescan_active=active=true;
		editing=disk->partition_editor!=NULL;
		r=0;
	}
	spinlock_unlock(&disk->claim_lock);
	mutex_unlock(&disk->raw_io_lock);
	if(r)goto unlock_partition;
	disk->partition_scan=scan;
	__atomic_store_n(&disk->partition_owner,task_current(),__ATOMIC_RELAXED);
	__atomic_store_n(&disk->partition_owner_cpu,cpu_get_current(),__ATOMIC_RELAXED);
	__atomic_store_n(&disk->partition_owner_active,true,__ATOMIC_RELEASE);
	r=parse_partitions_locked(disk);
	__atomic_store_n(&disk->partition_owner_active,false,__ATOMIC_RELEASE);
	__atomic_store_n(&disk->partition_owner,NULL,__ATOMIC_RELAXED);
	__atomic_store_n(&disk->partition_owner_cpu,NULL,__ATOMIC_RELAXED);
	disk->partition_scan=NULL;
	if(r==ENOENT&&scan->has_info)r=0;
	if(r||!scan->has_info){if(!r)r=EILSEQ;goto release;}
	for(unsigned i=0;i<BLOCK_MAX_PARTITIONS;i++){
		gendisk*part=disk->partitions[i];
		blk_partition_candidate*candidate=&scan->candidates[i];
		if(!candidate->present||(part&&partition_matches(disk,part,candidate)))continue;
		if((r=partition_alloc(disk,i,candidate->start,candidate->count,candidate->label,
		   &candidate->info,&part)))goto release;
		part->partition.number=i+1;
		scan->added[scan->added_count++]=part;
		if((r=blk_prepare_disk(part)))goto release;
		spinlock_init(&part->stat_lock);
		part->stat_io_depth=0,part->stat_read_depth=0,part->stat_write_depth=0;
		part->stat_io_ticks=0,part->stat_time_in_queue=0;
		blk_disk_device(part,&scan->additions[scan->added_count-1]);
	}
	if((r=blk_registry_prepare_partitions(scan->added,scan->added_count)))goto release;
	for(unsigned i=0;i<BLOCK_MAX_PARTITIONS;i++){
		gendisk*part=disk->partitions[i];
		if(!part||partition_matches(disk,part,&scan->candidates[i]))continue;
		if((r=devfs_reserve_unregister(part->name,FILE_BLOCK,part->dev,scan)))goto cancel;
		removed[count]=part;
		indices[count]=i;
		items[count]=(devfs_unregister_item){.name=part->name,.type=FILE_BLOCK,.rdev=part->dev};
		count++,reserved++;
		spinlock_lock(&part->lifetime_lock);
		/* An editor already excludes all other claims on the disk. */
		if(!part->registered||part->removing||part->remove_active||part->openers||part->in_flight||
		   (!editing&&blk_range_claimed(part,0,part->capacity)))r=EBUSY;
		else part->removing=marked[count-1]=true;
		spinlock_unlock(&part->lifetime_lock);
		if(r)goto cancel;
		for(unsigned j=0;j<BLOCK_MAX_PARTITIONS;j++)if(part->partitions[j]){r=EBUSY;goto cancel;}
	}
	scan->removed_count=count;
	if((count||scan->added_count)&&(r=devfs_replace_batch(items,count,scan->additions,
	   scan->added_count,scan,partition_publish_batch)))goto cancel;
	reserved=0;
	for(size_t i=0;i<count;i++){
		gendisk*part=removed[i];
		file_url_forget_disk(part);
		blk_disk_stats_unpublish(part);
		free(part);
	}
	spinlock_lock(&disk->lifetime_lock);
	disk->partition=scan->info;
	spinlock_unlock(&disk->lifetime_lock);
	blk_disk_notify_policy_change(disk);
	for(unsigned i=0;i<BLOCK_MAX_PARTITIONS;i++){
		blk_partition_candidate*candidate=&scan->candidates[i];
		gendisk*part=disk->partitions[i];
		if(!candidate->present)continue;
		if(part){
			spinlock_lock(&part->lifetime_lock);
			part->partition=candidate->info;
			strlcpy(part->part_label,candidate->label,sizeof(part->part_label));
			spinlock_unlock(&part->lifetime_lock);
			blk_disk_notify_policy_change(part);
		}
	}
	for(size_t i=0;i<scan->added_count;i++)
		if(blk_disk_stats_publish(scan->added[i]))
			log_debug("%s: statistics were not published",scan->added[i]->name);
	for(size_t i=0;i<scan->added_count;i++)
		if(!strcmp(scan->added[i]->part_label,"super"))(void)dm_android_super_scan(scan->added[i]);
	scan->added_count=0;
	r=0;
	goto release;
cancel:
	for(size_t i=0;i<reserved;i++){
		gendisk*part=removed[i];
		if(marked[i]){
			spinlock_lock(&part->lifetime_lock);
			part->removing=false;
			spinlock_unlock(&part->lifetime_lock);
		}
		(void)devfs_cancel_unregister(part->name,FILE_BLOCK,part->dev,scan);
	}
release:
	for(size_t i=0;i<scan->added_count;i++)free(scan->added[i]);
	if(active){
		spinlock_lock(&disk->claim_lock);
		disk->rescan_active=false;
		spinlock_unlock(&disk->claim_lock);
	}
unlock_partition:
	mutex_unlock(&disk->partition_lock);
free_scan:
	free(scan);
	return r;
}

int blk_rescan_partitions(gendisk*disk){
	return blk_rescan_partitions_owner(disk,NULL);
}
