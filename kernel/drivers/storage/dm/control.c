/* SPDX-License-Identifier: LGPL-3.0-or-later
 *
 * Linux-compatible /dev/mapper/control device-mapper ioctl interface
 * (DM_VERSION, DM_DEV_CREATE, DM_TABLE_LOAD, DM_DEV_SUSPEND, DM_DEV_STATUS,
 * DM_DEV_REMOVE) with kernel-side swapfile-style extent pinning for regular
 * file linear targets.
 */

#define TAG "dm"
#include<errno.h>
#include<defines.h>
#include<limits.h>
#include<stdlib.h>
#include<string.h>
#include<kernel/core/log.h>
#include<kernel/core/sections.h>
#include<kernel/core/initdata.h>
#include<kernel/fs/fiemap.h>
#include<kernel/fs/filesystem.h>
#include<kernel/fs/devtmpfs.h>
#include<kernel/mm/vma.h>
#include<kernel/ns/capable.h>
#include<kernel/storage/block.h>
#include<kernel/storage/block-registry.h>
#include<kernel/storage/device-mapper.h>
#include<kernel/task/fd.h>
#include<kernel/task/sync.h>
#include<linux/dm-ioctl.h>
#include<linux/fiemap.h>
#include<sys/stat.h>

#define DM_CTL_SLOTS_MAX DM_DEVICES_MAX
#define DM_CTL_TARGETS_MAX DM_MAX_TARGETS
#define DM_CTL_DATA_MAX (8U<<20)
#define DM_FIEMAP_BAD_FLAGS ( \
	FIEMAP_EXTENT_UNKNOWN|FIEMAP_EXTENT_DELALLOC|FIEMAP_EXTENT_ENCODED| \
	FIEMAP_EXTENT_DATA_ENCRYPTED|FIEMAP_EXTENT_NOT_ALIGNED| \
	FIEMAP_EXTENT_DATA_INLINE|FIEMAP_EXTENT_UNWRITTEN|FIEMAP_EXTENT_SHARED)

typedef struct dm_ctl_slot{
	bool in_use;
	char name[DM_NAME_LEN];
	char uuid[DM_UUID_LEN];
	bool read_only;
	gendisk*active;
	file*active_pinned_file;
	dm_target*inactive;
	size_t inactive_count;
	bool inactive_ro;
	file*inactive_pinned_file;
}dm_ctl_slot;

static mutex dm_ctl_lock=mutex_initiator("dm-control");
static dm_ctl_slot dm_slots[DM_CTL_SLOTS_MAX];
static dm_pinned_map_hook pinned_map_hook;

void dm_register_pinned_map_hook(dm_pinned_map_hook hook){
	__atomic_store_n(&pinned_map_hook,hook,__ATOMIC_RELEASE);
}

static void notify_pinned_map(gendisk*disk,file*fo,bool active){
	dm_pinned_map_hook hook=__atomic_load_n(&pinned_map_hook,__ATOMIC_ACQUIRE);
	if(hook&&disk&&fo)hook(disk,fo,active);
}

int dm_replay_pinned_maps(void){
	int r=mutex_trylock(&dm_ctl_lock);
	if(r)return r;
	for(size_t i=0;i<DM_CTL_SLOTS_MAX;i++)
		if(dm_slots[i].in_use)notify_pinned_map(dm_slots[i].active,dm_slots[i].active_pinned_file,true);
	mutex_unlock(&dm_ctl_lock);
	return 0;
}

static void release_targets(dm_target*targets,size_t count){
	if(!targets)return;
	for(size_t i=0;i<count;i++)
		if(targets[i].type&&targets[i].type->release)targets[i].type->release(&targets[i]);
	free(targets);
}

static void clear_inactive(dm_ctl_slot*slot){
	release_targets(slot->inactive,slot->inactive_count);
	slot->inactive=NULL;
	slot->inactive_count=0;
	if(slot->inactive_pinned_file){
		file_unref(slot->inactive_pinned_file);
		slot->inactive_pinned_file=NULL;
	}
}

static dm_ctl_slot*find_slot(const struct dm_ioctl*io){
	for(size_t i=0;i<DM_CTL_SLOTS_MAX;i++){
		if(!dm_slots[i].in_use)continue;
		if(io->name[0]&&!strcmp(dm_slots[i].name,io->name))return &dm_slots[i];
		if(io->uuid[0]&&!strcmp(dm_slots[i].uuid,io->uuid))return &dm_slots[i];
		if(io->dev&&dm_slots[i].active&&dm_slots[i].active->dev==io->dev)return &dm_slots[i];
	}
	return NULL;
}

static int parse_u64(const char*s,uint64_t*out){
	if(!s||!*s)return EINVAL;
	uint64_t v=0;
	for(const char*p=s;*p;p++){
		if(*p<'0'||*p>'9')return EINVAL;
		uint64_t d=(uint64_t)(*p-'0');
		if(v>(UINT64_MAX-d)/10ULL)return EOVERFLOW;
		v=v*10ULL+d;
	}
	*out=v;
	return 0;
}

static int open_linear_file(const char*spec,file**out){
	*out=NULL;
	if(!strncmp(spec,"/proc/self/fd/",14)){
		uint64_t fdn=0;
		int r=parse_u64(spec+14,&fdn);
		if(r||fdn>INT_MAX)return EINVAL;
		file*f=fd_get((int)fdn);
		if(!f)return EBADF;
		*out=f;
		return 0;
	}
	if(spec[0]=='/'){
		return file_open(filesystem_get_root(),out,spec+1,FILE_READ|FILE_NOFOLLOW);
	}
	return ENOENT;
}

static gendisk*fs_backing_disk(filesystem*fs){
	if(!fs||!fs->drv||!fs->source)return NULL;
	const char*n=fs->drv->name;
	if(!strcmp(n,"f2fs")||!strcmp(n,"ext4")||!strcmp(n,"ext2")||
	   !strcmp(n,"ext3")||!strcmp(n,"android_data")){
		return blk_disk_get((gendisk*)fs->source);
	}
	return NULL;
}

static int build_file_linear_target(dm_target*dst,uint64_t start,uint64_t length,
	file*fo,uint64_t file_sector,file**pinned_file_out){
	if(fo->type!=FILE_NORMAL)return EINVAL;
	if(file_sector>UINT64_MAX/BLOCK_SECTOR_SIZE||length>UINT64_MAX/BLOCK_SECTOR_SIZE)return EOVERFLOW;
	uint64_t byte_off=file_sector*BLOCK_SECTOR_SIZE;
	uint64_t byte_len=length*BLOCK_SECTOR_SIZE;
	if(byte_off>UINT64_MAX-byte_len)return EOVERFLOW;
	uint64_t fsize=0;
	int r=file_get_size64(fo,&fsize);
	if(r)return r;
	if(byte_off+byte_len>fsize)return ERANGE;
	gendisk*backing=fs_backing_disk(fo->fs);
	if(!backing)return ENOTSUP;

	/* Acquire swapfile-style kernel extent pin BEFORE querying FIEMAP (eliminates TOCTOU). */
	file_read_guard*guard=NULL;
	r=file_extent_pin_acquire(fo,&guard);
	if(r){
		blk_disk_put(backing);
		return r;
	}

	struct fiemap_extent ext[2];
	uint32_t mapped=0;
	r=vfs_fiemap_range(fo,byte_off,byte_len,0,ext,2,&mapped);
	if(!r&&mapped!=1)r=EINVAL;
	if(!r&&(ext[0].fe_flags&DM_FIEMAP_BAD_FLAGS))r=ENOTSUP;
	if(!r&&(ext[0].fe_logical>byte_off||
		ext[0].fe_length<byte_off-ext[0].fe_logical+byte_len))r=EINVAL;
	uint64_t phys_byte=0;
	if(!r){
		uint64_t delta=byte_off-ext[0].fe_logical;
		if(ext[0].fe_physical>UINT64_MAX-delta)r=EOVERFLOW;
		else phys_byte=ext[0].fe_physical+delta;
		if(!r&&(phys_byte%BLOCK_SECTOR_SIZE))r=EINVAL;
	}
	if(!r)r=dm_target_linear(dst,start,length,backing,phys_byte/BLOCK_SECTOR_SIZE);
	if(r){
		blk_disk_put(backing);
		file_read_guard_release(guard);
		return r;
	}
	dst->pinned_guard=guard;
	if(pinned_file_out&&!*pinned_file_out)*pinned_file_out=file_ref(fo);
	return 0;
}

static int parse_linear_target(dm_target*dst,uint64_t start,uint64_t length,
	const char*params,file**pinned_file_out){
	const char*sp=strchr(params,' ');
	if(!sp||sp==params||!sp[1])return EINVAL;
	size_t dlen=(size_t)(sp-params);
	if(dlen>=FILE_PATH_MAX)return ENAMETOOLONG;
	char dev_spec[FILE_PATH_MAX];
	memcpy(dev_spec,params,dlen);
	dev_spec[dlen]=0;
	const char*off_str=sp+1;
	while(*off_str==' ')off_str++;
	uint64_t offset=0;
	int r=parse_u64(off_str,&offset);
	if(r)return r;

	const char*bname=!strncmp(dev_spec,"/dev/",5)?dev_spec+5:dev_spec;
	gendisk*disk=blk_disk_get_by_name(bname);
	if(disk){
		r=dm_target_linear(dst,start,length,disk,offset);
		if(r)blk_disk_put(disk);
		return r;
	}
	file*fo=NULL;
	r=open_linear_file(dev_spec,&fo);
	if(r)return r;
	r=build_file_linear_target(dst,start,length,fo,offset,pinned_file_out);
	file_unref(fo);
	return r;
}

static int ctl_dev_create(struct dm_ioctl*io){
	if(!io->name[0])return EINVAL;
	if(find_slot(io))return EEXIST;
	dm_ctl_slot*slot=NULL;
	for(size_t i=0;i<DM_CTL_SLOTS_MAX;i++)if(!dm_slots[i].in_use){slot=&dm_slots[i];break;}
	if(!slot)return ENOSPC;
	memset(slot,0,sizeof(*slot));
	slot->in_use=true;
	strlcpy(slot->name,io->name,sizeof(slot->name));
	strlcpy(slot->uuid,io->uuid,sizeof(slot->uuid));
	slot->read_only=!!(io->flags&DM_READONLY_FLAG);
	io->flags=(slot->read_only?DM_READONLY_FLAG:0U);
	io->dev=0;
	io->target_count=0;
	return 0;
}

static int ctl_table_load(struct dm_ioctl*io,const uint8_t*payload,size_t payload_len){
	dm_ctl_slot*slot=find_slot(io);
	if(!slot)return ENXIO;
	if(!io->target_count||io->target_count>DM_CTL_TARGETS_MAX)return EINVAL;
	dm_target*targets=calloc(io->target_count,sizeof(*targets));
	if(!targets)return ENOMEM;
	file*pinned_file=NULL;
	size_t off=0,built=0;
	int r=0;
	for(uint32_t i=0;i<io->target_count;i++){
		if(off>payload_len||payload_len-off<sizeof(struct dm_target_spec)){r=EINVAL;break;}
		struct dm_target_spec spec;
		memcpy(&spec,payload+off,sizeof(spec));
		spec.target_type[sizeof(spec.target_type)-1]=0;
		size_t pstart=off+sizeof(spec);
		size_t next_off=spec.next?off+spec.next:payload_len;
		if(next_off<pstart||next_off>payload_len){r=EINVAL;break;}
		const char*params=(const char*)(payload+pstart);
		size_t max_plen=next_off-pstart;
		if(!memchr(params,0,max_plen)){r=EINVAL;break;}
		if(!strcmp(spec.target_type,"zero")){
			dm_target_zero(&targets[built],spec.sector_start,spec.length);
		}else if(!strcmp(spec.target_type,"linear")){
			r=parse_linear_target(&targets[built],spec.sector_start,spec.length,params,&pinned_file);
			if(r)break;
		}else{
			r=ENOTSUP;
			break;
		}
		built++;
		off=next_off;
	}
	/* A file's blocks belong to its mounted filesystem, and the file was opened for reading. */
	if(!r&&pinned_file&&!(io->flags&DM_READONLY_FLAG)&&!slot->read_only)r=EROFS;
	if(r){
		release_targets(targets,built);
		if(pinned_file)file_unref(pinned_file);
		return r;
	}
	clear_inactive(slot);
	slot->inactive=targets;
	slot->inactive_count=built;
	slot->inactive_ro=!!(io->flags&DM_READONLY_FLAG)||slot->read_only;
	slot->inactive_pinned_file=pinned_file;
	io->flags=DM_INACTIVE_PRESENT_FLAG|
		(slot->active?DM_ACTIVE_PRESENT_FLAG:0U)|
		(slot->inactive_ro?DM_READONLY_FLAG:0U);
	return 0;
}

static int ctl_dev_suspend(struct dm_ioctl*io){
	dm_ctl_slot*slot=find_slot(io);
	if(!slot)return ENXIO;
	if(io->flags&DM_SUSPEND_FLAG){
		io->flags=DM_SUSPEND_FLAG|
			(slot->active?DM_ACTIVE_PRESENT_FLAG:0U)|
			(slot->inactive?DM_INACTIVE_PRESENT_FLAG:0U);
		return 0;
	}
	if(slot->inactive){
		if(slot->active){
			notify_pinned_map(slot->active,slot->active_pinned_file,false);
			int r=dm_remove(slot->active);
			if(r){
				notify_pinned_map(slot->active,slot->active_pinned_file,true);
				return r;
			}
			slot->active=NULL;
			if(slot->active_pinned_file){
				file_unref(slot->active_pinned_file);
				slot->active_pinned_file=NULL;
			}
		}
		gendisk*disk=NULL;
		int r=dm_create_flags(slot->name,slot->uuid[0]?slot->uuid:NULL,slot->inactive,slot->inactive_count,
			slot->inactive_ro,true,&disk);
		if(r)return r;
		free(slot->inactive);
		slot->inactive=NULL;
		slot->inactive_count=0;
		slot->active=disk;
		slot->active_pinned_file=slot->inactive_pinned_file;
		slot->inactive_pinned_file=NULL;
		slot->read_only=slot->inactive_ro;
		notify_pinned_map(slot->active,slot->active_pinned_file,true);
		log_info("%s (%s): activated, %"FMT_U64" MiB",disk->name,slot->name,
			(uint64_t)(disk->capacity/2048U));
	}
	io->dev=slot->active?slot->active->dev:0;
	if(slot->active)strlcpy(io->name,slot->active->name,sizeof(io->name));
	io->flags=(slot->active?DM_ACTIVE_PRESENT_FLAG:0U)|
		(slot->read_only?DM_READONLY_FLAG:0U);
	return 0;
}

static int ctl_dev_status(struct dm_ioctl*io){
	dm_ctl_slot*slot=find_slot(io);
	if(!slot)return ENXIO;
	io->dev=slot->active?slot->active->dev:0;
	if(slot->active)strlcpy(io->name,slot->active->name,sizeof(io->name));
	io->flags=(slot->active?DM_ACTIVE_PRESENT_FLAG:0U)|
		(slot->inactive?DM_INACTIVE_PRESENT_FLAG:0U)|
		(slot->read_only?DM_READONLY_FLAG:0U);
	return 0;
}

static int ctl_dev_remove(struct dm_ioctl*io){
	dm_ctl_slot*slot=find_slot(io);
	if(!slot)return ENXIO;
	clear_inactive(slot);
	if(slot->active){
		notify_pinned_map(slot->active,slot->active_pinned_file,false);
		int r=dm_remove(slot->active);
		if(r){
			notify_pinned_map(slot->active,slot->active_pinned_file,true);
			return r;
		}
		slot->active=NULL;
	}
	if(slot->active_pinned_file){
		file_unref(slot->active_pinned_file);
		slot->active_pinned_file=NULL;
	}
	memset(slot,0,sizeof(*slot));
	io->flags=0;
	return 0;
}

static int copy_in_dm(mm_struct*mm,void*dst,uintn_t src,size_t len){
	if(!mm){memcpy(dst,(const void*)src,len);return 0;}
	return mm_copy_from_user(mm,dst,src,len)?EFAULT:0;
}

static int copy_out_dm(mm_struct*mm,uintn_t dst,const void*src,size_t len){
	if(!mm){memcpy((void*)dst,src,len);return 0;}
	return mm_copy_to_user(mm,dst,src,len)?EFAULT:0;
}

static int control_ioctl(file*fo,uint64_t command,uint64_t value,mm_struct*mm,intn_t*result){
	(void)fo;
	if(!result||!value||value>UINTN_MAX)return EFAULT;
	*result=0;
	if(command!=DM_VERSION&&command!=DM_DEV_CREATE&&command!=DM_DEV_REMOVE&&
	   command!=DM_DEV_SUSPEND&&command!=DM_DEV_STATUS&&command!=DM_TABLE_LOAD&&
	   command!=DM_TABLE_CLEAR)return ENOTTY;
	/* The global root only, whoever was handed the descriptor. */
	if(mm&&(!task_current()||task_current()->euid||!ns_capable(NULL,NS_CAP_SYS_ADMIN)))return EACCES;

	uint32_t uver[3]={0,0,0};
	int r=copy_in_dm(mm,uver,(uintn_t)value,sizeof(uver));
	if(r)return r;
	uint32_t kver[3]={DM_VERSION_MAJOR,DM_VERSION_MINOR,DM_VERSION_PATCHLEVEL};
	if(uver[0]!=DM_VERSION_MAJOR||uver[1]>DM_VERSION_MINOR){
		(void)copy_out_dm(mm,(uintn_t)value,kver,sizeof(kver));
		return EINVAL;
	}
	if(command==DM_VERSION)
		return copy_out_dm(mm,(uintn_t)value,kver,sizeof(kver));

	struct dm_ioctl io;
	r=copy_in_dm(mm,&io,(uintn_t)value,sizeof(io));
	if(r)return r;
	if(io.data_size<sizeof(io)||io.data_size>DM_CTL_DATA_MAX||
	   io.data_start<sizeof(io)||io.data_start>io.data_size){
		(void)copy_out_dm(mm,(uintn_t)value,kver,sizeof(kver));
		return EINVAL;
	}
	io.name[sizeof(io.name)-1]=0;
	io.uuid[sizeof(io.uuid)-1]=0;

	uint8_t*payload=NULL;
	size_t payload_len=io.data_size-io.data_start;
	if(command==DM_TABLE_LOAD&&payload_len){
		if((uintn_t)value>UINTN_MAX-io.data_size){
			(void)copy_out_dm(mm,(uintn_t)value,kver,sizeof(kver));
			return EFAULT;
		}
		payload=malloc(payload_len);
		if(!payload){
			(void)copy_out_dm(mm,(uintn_t)value,kver,sizeof(kver));
			return ENOMEM;
		}
		r=copy_in_dm(mm,payload,(uintn_t)value+io.data_start,payload_len);
		if(r){
			free(payload);
			(void)copy_out_dm(mm,(uintn_t)value,kver,sizeof(kver));
			return r;
		}
	}

	mutex_lock_uninterruptible(&dm_ctl_lock);
	switch(command){
	case DM_DEV_CREATE:r=ctl_dev_create(&io);break;
	case DM_TABLE_LOAD:r=ctl_table_load(&io,payload,payload_len);break;
	case DM_TABLE_CLEAR:{
		dm_ctl_slot*slot=find_slot(&io);
		if(!slot)r=ENXIO;
		else{clear_inactive(slot);r=0;}
		break;
	}
	case DM_DEV_SUSPEND:r=ctl_dev_suspend(&io);break;
	case DM_DEV_STATUS:r=ctl_dev_status(&io);break;
	case DM_DEV_REMOVE:r=ctl_dev_remove(&io);break;
	default:r=ENOTTY;break;
	}
	mutex_unlock(&dm_ctl_lock);
	free(payload);

	io.version[0]=DM_VERSION_MAJOR;
	io.version[1]=DM_VERSION_MINOR;
	io.version[2]=DM_VERSION_PATCHLEVEL;
	if(r){
		(void)copy_out_dm(mm,(uintn_t)value,kver,sizeof(kver));
		return r;
	}
	return copy_out_dm(mm,(uintn_t)value,&io,sizeof(io));
}

static const file_operations control_operations={.ioctl=control_ioctl};

static void dm_control_init(void){
	int error=devfs_register(DM_DIR "/" DM_CONTROL_NODE,FILE_CHAR,makedev(10,236),0600,&control_operations,NULL);
	if(error)log_warn("cannot register /dev/%s/%s: %s",DM_DIR,DM_CONTROL_NODE,strerror(error));
}

KERNEL_CONSTRUCTOR(dm_control_init);
