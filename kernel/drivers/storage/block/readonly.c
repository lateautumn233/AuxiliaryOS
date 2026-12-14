/* SPDX-License-Identifier: LGPL-3.0-or-later */
#include<kernel/storage/block.h>

void blk_readonly_init(blk_readonly_policy*policy){
	memzero(policy,sizeof(*policy));
	spinlock_init(&policy->lock);
	policy->enabled=true;
}

int blk_readonly_check(blk_readonly_policy*policy,bio_op op){
	int r=0;
	if(!policy)return 0;
	spinlock_lock(&policy->lock);
	if(policy->enabled){
		if(policy->stopped)r=EROFS;
		else if(op==BIO_READ)r=0;
		else if(policy->window_open&&(op==BIO_WRITE||op==BIO_FLUSH))r=0;
		else{
			/* a write is refused alone: the disk below keeps serving reads */
			policy->refused++;
			r=EROFS;
		}
	}
	spinlock_unlock(&policy->lock);
	return r;
}

int blk_readonly_refuse(blk_readonly_policy*policy){
	if(!policy)return 0;
	spinlock_lock(&policy->lock);
	if(policy->enabled){
		policy->stopped=true,policy->window_open=false,policy->refused++;
		spinlock_unlock(&policy->lock);
		return EROFS;
	}
	spinlock_unlock(&policy->lock);
	return 0;
}

/* Refuse one write without stopping the policy: count it, EROFS while enabled. */
int blk_readonly_reject(blk_readonly_policy*policy){
	int r=0;
	if(!policy)return 0;
	spinlock_lock(&policy->lock);
	if(policy->enabled)policy->refused++,r=EROFS;
	spinlock_unlock(&policy->lock);
	return r;
}

bool blk_readonly_stopped(blk_readonly_policy*policy){
	bool stopped;
	if(!policy)return false;
	spinlock_lock(&policy->lock);
	stopped=policy->enabled&&policy->stopped;
	spinlock_unlock(&policy->lock);
	return stopped;
}

static gendisk*root_disk(gendisk*d){
	while(d&&d->parent)d=d->parent;
	return d;
}

static bool window_range(gendisk*disk,sector_t start,sector_t sectors,
	sector_t*out_start){
	gendisk*root=root_disk(disk);
	if(!root||!sectors||start>disk->capacity||sectors>disk->capacity-start||
		disk->start_sector>UINT64_MAX-start)return false;
	start+=disk->start_sector;
	if(start>UINT64_MAX-sectors||start>root->capacity||sectors>root->capacity-start)return false;
	if(out_start)*out_start=start;
	return true;
}

int blk_readonly_window_begin(blk_readonly_policy*policy,gendisk*disk,
	sector_t start,sector_t sectors){
	blk_readonly_range range={start,sectors};
	return blk_readonly_window_begin_ranges(policy,disk,&range,1);
}

int blk_readonly_window_begin_ranges(blk_readonly_policy*policy,gendisk*disk,
	const blk_readonly_range*ranges,unsigned count){
	int r=0;
	blk_readonly_range absolute[BLK_READONLY_MAX_RANGES];
	if(!policy||!disk||!ranges||!count||count>BLK_READONLY_MAX_RANGES)return EINVAL;
	for(unsigned i=0;i<count;i++){
		if(!window_range(disk,ranges[i].start,ranges[i].sectors,&absolute[i].start))return EINVAL;
		absolute[i].sectors=ranges[i].sectors;
		for(unsigned j=0;j<i;j++)if(absolute[i].start<absolute[j].start+absolute[j].sectors&&
			absolute[j].start<absolute[i].start+absolute[i].sectors)return EINVAL;
	}
	spinlock_lock(&policy->lock);
	if(!policy->enabled||policy->stopped)r=EROFS;
	else if(policy->window_open)r=EBUSY;
	else{
		policy->window_disk=root_disk(disk),policy->window_start=absolute[0].start;
		policy->window_sectors=absolute[0].sectors;
		memcpy(policy->window_ranges,absolute,sizeof(absolute[0])*count);
		policy->window_range_count=count,policy->window_open=true;
	}
	spinlock_unlock(&policy->lock);
	return r;
}

void blk_readonly_window_end(blk_readonly_policy*policy){
	if(!policy)return;
	spinlock_lock(&policy->lock);
	policy->window_open=false,policy->window_disk=NULL;
	policy->window_start=policy->window_sectors=0;
	policy->window_range_count=0;
	spinlock_unlock(&policy->lock);
}

bool blk_readonly_window_open(blk_readonly_policy*policy){
	bool open=false;
	if(!policy)return false;
	spinlock_lock(&policy->lock);
	open=policy->enabled&&policy->window_open&&!policy->stopped;
	spinlock_unlock(&policy->lock);
	return open;
}

bool blk_readonly_window_disk_open(blk_readonly_policy*policy,gendisk*disk){
	bool open=false;
	if(!policy||!disk)return false;
	spinlock_lock(&policy->lock);
	open=policy->enabled&&policy->window_open&&!policy->stopped&&
		disk==policy->window_disk;
	spinlock_unlock(&policy->lock);
	return open;
}

bool blk_readonly_window_contains(blk_readonly_policy*policy,gendisk*disk,
	sector_t start,sector_t sectors){
	sector_t absolute,end;
	bool open;
	bool allowed=false;
	if(!policy||!window_range(disk,start,sectors,&absolute))return false;
	if(absolute>UINT64_MAX-sectors)return false;
	end=absolute+sectors;
	spinlock_lock(&policy->lock);
	open=policy->enabled&&policy->window_open&&!policy->stopped&&
		root_disk(disk)==policy->window_disk;
	if(open)for(unsigned i=0;i<policy->window_range_count;i++){
		sector_t range_end=policy->window_ranges[i].start+policy->window_ranges[i].sectors;
		if(absolute>=policy->window_ranges[i].start&&end<=range_end){allowed=true;break;}
	}
	spinlock_unlock(&policy->lock);
	return allowed;
}
