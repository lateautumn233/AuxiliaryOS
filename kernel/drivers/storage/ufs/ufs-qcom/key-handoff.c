/* SPDX-License-Identifier: LGPL-3.0-or-later */
/* Wrapped userdata keys for the next OS; see include/kernel/storage/ufs-key-handoff.h. */

#include"ufs-qcom.h"
#include<kernel/core/cmdline.h>
#include<kernel/core/kexec.h>
#include<kernel/crypt/crypto.h>
#include<kernel/mm/cache.h>
#include<kernel/mm/page.h>
#include<kernel/storage/block.h>
#include<kernel/storage/ufs-key-handoff.h>
#include<kernel/task/sync.h>

/* The region: one page of header and keys, then the writable ranges. */
#define HANDOFF_ORDER 4U
_Static_assert((UFS_KEY_HANDOFF_PAGE<<HANDOFF_ORDER)==UFS_KEY_HANDOFF_SIZE,"handoff region order");

static mutex handoff_lock=mutex_initiator("ufs-key-handoff");
static ufs_key_handoff*handoff;
static uint64_t handoff_physical;
static int handoff_error;

bool qcom_ufs_key_handoff_enabled(void){
	char value[3];
	return cmdline_get_value(value,sizeof(value),"qcom_ufs.key_handoff")&&!strcmp(value,"1");
}

static void publish_locked(void){
	cache_wb_data(handoff,UFS_KEY_HANDOFF_SIZE);
}

/* Under handoff_lock. A failed reservation is final: no key is ever written to an unreserved page. */
static int reserve_locked(void){
	page*p;
	if(handoff)return 0;
	if(handoff_error)return handoff_error;
	if(!qcom_ufs_key_handoff_enabled())return handoff_error=ENOTSUP;
	/* The UFS _CRS describes it with a 32-bit fixed memory descriptor. */
	p=alloc_pages_below(HANDOFF_ORDER,UINT32_MAX);
	if(!p)return handoff_error=ENOMEM;
	handoff_physical=page_to_phys(p);
	int r=kexec_reserve_physical(handoff_physical,UFS_KEY_HANDOFF_SIZE);
	if(r){
		free_pages(p,HANDOFF_ORDER);
		log_error("key handoff page %#llx not reserved r=%d",(unsigned long long)handoff_physical,r);
		handoff_physical=0;
		return handoff_error=r;
	}
	handoff=page_to_virt(p);
	memset(handoff,0,UFS_KEY_HANDOFF_SIZE);
	publish_locked();
	log_info("key handoff region %#llx (%u KiB) reserved",(unsigned long long)handoff_physical,UFS_KEY_HANDOFF_SIZE/1024U);
	return 0;
}

int qcom_ufs_key_handoff_page(uint64_t*physical){
	int r;
	if(!physical)return EINVAL;
	mutex_lock_uninterruptible(&handoff_lock);
	r=reserve_locked();
	if(!r)*physical=handoff_physical;
	mutex_unlock(&handoff_lock);
	return r;
}

int qcom_ufs_key_handoff_disk(const struct gendisk*d){
	int r;
	if(!d||!d->parent||!d->parent->identity||!d->parent->identity->scsi_valid||
		d->partition.scheme!=BLK_PARTITION_GPT)return EINVAL;
	mutex_lock_uninterruptible(&handoff_lock);
	r=reserve_locked();
	if(!r&&handoff->magic&&(handoff->start_sector!=d->start_sector||handoff->sectors!=d->capacity))r=EEXIST;
	else if(!r&&!handoff->magic){
		handoff->version=UFS_KEY_HANDOFF_VERSION;
		handoff->header_size=offsetof(ufs_key_handoff,entries);
		handoff->lun=d->parent->identity->scsi_lun;
		handoff->start_sector=d->start_sector;
		handoff->sectors=d->capacity;
		handoff->data_unit=4096;
		handoff->write_offset=UFS_KEY_HANDOFF_WRITE_OFFSET;
		memcpy(handoff->partition_guid,d->partition.unique_guid,sizeof(handoff->partition_guid));
		handoff->magic=UFS_KEY_HANDOFF_MAGIC;
		publish_locked();
	}
	mutex_unlock(&handoff_lock);
	return r;
}

int qcom_ufs_key_handoff_add(uint32_t role,const uint8_t*wrapped,size_t size,const uint8_t key_id[16]){
	int r;
	if(!role||!wrapped||!size||size>UFS_KEY_HANDOFF_WRAPPED_MAX)return EINVAL;
	mutex_lock_uninterruptible(&handoff_lock);
	r=reserve_locked();
	if(!r&&handoff->magic!=UFS_KEY_HANDOFF_MAGIC)r=ENODEV;
	for(uint32_t i=0;!r&&i<handoff->count;i++)if(handoff->entries[i].role==role)r=EEXIST;
	if(!r&&handoff->count>=UFS_KEY_HANDOFF_ENTRIES)r=ENOSPC;
	if(!r){
		ufs_key_handoff_entry*e=&handoff->entries[handoff->count];
		e->role=role;
		e->size=(uint32_t)size;
		memcpy(e->wrapped,wrapped,size);
		if(key_id)memcpy(e->key_id,key_id,sizeof(e->key_id));
		handoff->count++;
		publish_locked();
		log_info("key handoff role=%u bytes=%zu",role,size);
	}
	mutex_unlock(&handoff_lock);
	return r;
}

int qcom_ufs_key_handoff_writable(const ufs_key_handoff_range*ranges,uint32_t count){
	int r;
	if(count&&!ranges)return EINVAL;
	if(count>UFS_KEY_HANDOFF_WRITE_MAX)return ENOSPC;
	mutex_lock_uninterruptible(&handoff_lock);
	r=reserve_locked();
	if(!r&&handoff->magic!=UFS_KEY_HANDOFF_MAGIC)r=ENODEV;
	if(!r){
		uint64_t units=handoff->sectors/(handoff->data_unit/512U),end=0;
		for(uint32_t i=0;!r&&i<count;i++){
			uint64_t start=ranges[i].start,stop=start+ranges[i].count;
			if(!ranges[i].count||start<end||stop>units)r=EINVAL;
			end=stop;
		}
	}
	if(!r){
		ufs_key_handoff_range*out=(void*)((uint8_t*)handoff+UFS_KEY_HANDOFF_WRITE_OFFSET);
		/* the count goes last: a reader never sees ranges of another list under it */
		handoff->write_count=0;
		memcpy(out,ranges,(size_t)count*sizeof(*ranges));
		memset(out+count,0,(size_t)(UFS_KEY_HANDOFF_WRITE_MAX-count)*sizeof(*ranges));
		handoff->write_count=count;
		publish_locked();
		log_info("key handoff: %u writable userdata ranges",count);
	}
	mutex_unlock(&handoff_lock);
	return r;
}
