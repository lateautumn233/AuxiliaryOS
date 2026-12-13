/* SPDX-License-Identifier: LGPL-3.0-or-later */
/* File-backed block devices, attached through the loop core. */

#define TAG "loop"
#include<kernel/storage/block.h>
#include<kernel/storage/block-registry.h>
#include<kernel/fs/filesystem.h>
#include<kernel/fs/devtmpfs.h>
#include<kernel/core/sections.h>
#include<kernel/core/initdata.h>
#include<kernel/core/log.h>
#include<kernel/task/sync.h>
#include<kernel/task/workqueue.h>
#include<kernel/mm/vma.h>
#include<linux/aux-loop.h>
#include<stdio.h>
#include<sys/stat.h>
#include<sys/statfs.h>
#include"loop-private.h"

/* ISO images use CD sectors so El Torito and UDF see their geometry. */
#define LOOP_ISO_BLOCK 2048U
#define LOOP_MIN_BLOCK 512U
#define LOOP_MAX_BLOCK 4096U

typedef struct loop_device{
	gendisk disk;
	request_queue queue;
	file*backing;
	uint64_t offset;
	uint64_t bytes;
	uint64_t size_limit;
	unsigned block;
	bool used;
	bool autoclear;
	bool direct_io;
}loop_device;

static mutex loop_lock=mutex_initiator("loop");
static loop_device loops[LOOP_LIMIT];
static void loop_autoclear_workfn(work_struct*work);
static DECLARE_DELAYED_WORK(loop_autoclear_work,loop_autoclear_workfn);

static loop_device*loop_find_locked(const char*name){
	if(!name)return NULL;
	for(unsigned i=0;i<LOOP_LIMIT;i++)
		if(loops[i].used&&!strcmp(loops[i].disk.name,name))return loops+i;
	return NULL;
}

static int loop_submit(gendisk*d,bio*b){
	loop_device*loop=d?d->private:NULL;
	if(unlikely(!loop||!b))RET(EINVAL);
	if(unlikely(b->sector>UINT64_MAX/BLOCK_SECTOR_SIZE))RET(EOVERFLOW);
	uint64_t offset=loop->offset+b->sector*BLOCK_SECTOR_SIZE;
	int error=0;
	if(offset>loop->bytes||b->bytes>loop->bytes-offset)error=EIO;
	else if(b->op==BIO_WRITE&&loop->disk.read_only)error=EROFS;
	for(size_t i=0;!error&&i<b->vec_count;i++){
		if(b->op==BIO_WRITE)error=file_pwrite(loop->backing,(off_t)offset,
			b->vecs[i].data,b->vecs[i].len);
		else error=file_pread(loop->backing,(off_t)offset,b->vecs[i].data,
			b->vecs[i].len);
		offset+=b->vecs[i].len;
	}
	bio_endio(b,error);
	return 0;
}

static int loop_flush(gendisk*d){
	(void)d;
	return 0;
}

static int loop_reset(gendisk*d,bool extended_verify){
	(void)extended_verify;
	return d&&d->private?0:EINVAL;
}

static void loop_release(gendisk*d);
static const block_device_operations loop_ops={
	.submit=loop_submit,
	.flush=loop_flush,
	.reset=loop_reset,
	.release=loop_release,
};

static bool iso_name(const char*path){
	size_t length=strlen(path);
	return length>4&&!strcasecmp(path+length-4,".iso");
}

static bool loop_block_valid(unsigned block){
	return block>=LOOP_MIN_BLOCK&&block<=LOOP_MAX_BLOCK&&
		!(block&(block-1));
}

/* Require a real read-only loop backed by a regular tmpfs file. */
bool blk_readonly_ram_loop(gendisk*disk){
	file*backing=NULL;
	struct statfs stats={0};
	mutex_lock_uninterruptible(&loop_lock);
	for(unsigned i=0;i<LOOP_LIMIT;i++){
		loop_device*loop=&loops[i];
		if(loop->used && &loop->disk==disk&&loop->disk.read_only&&
		   loop->backing&&loop->backing->type==FILE_NORMAL){
			backing=file_ref(loop->backing);
			break;
		}
	}
	mutex_unlock(&loop_lock);
	if(!backing)return false;
	bool ok=!file_statfs(backing,&stats)&&stats.f_type==0x01021994;
	file_unref(backing);
	return ok;
}

static int loop_geometry(file*backing,const struct loop_config*config,
	unsigned*block_out,uint64_t*bytes_out){
	size_t file_size;
	unsigned block=config->logical_block_bytes;
	uint64_t bytes;
	int r;
	if((r=file_get_size(backing,&file_size)))return r;
	if(!block)block=iso_name(backing->name)&&!(file_size%LOOP_ISO_BLOCK)?
		LOOP_ISO_BLOCK:LOOP_MIN_BLOCK;
	if(!loop_block_valid(block))return EINVAL;
	if(config->offset_bytes>file_size)return ERANGE;
	if(config->offset_bytes%block)return EINVAL;
	bytes=(uint64_t)file_size-config->offset_bytes;
	if(config->size_limit_bytes){
		if(config->size_limit_bytes%block)return EINVAL;
		bytes=MIN(bytes,config->size_limit_bytes);
	}
	bytes-=bytes%block;
	if(bytes<block)return EINVAL;
	if(config->offset_bytes>INT64_MAX)return EOVERFLOW;
	*block_out=block;
	*bytes_out=bytes;
	return 0;
}

static int loop_configure_locked(unsigned index,
	const struct loop_config*config,char*name,size_t name_size){
	loop_device*loop=loops+index;
	unsigned block;
	uint64_t bytes;
	int r;
	if(loop->used)return EBUSY;
	if((r=loop_geometry(config->backing,config,&block,&bytes)))return r;
	memset(loop,0,sizeof(*loop));
	blk_queue_init(&loop->queue);
	loop->backing=file_ref(config->backing);
	loop->offset=config->offset_bytes;
	loop->bytes=bytes;
	loop->size_limit=config->size_limit_bytes;
	loop->block=block;
	loop->autoclear=config->autoclear;
	loop->direct_io=config->direct_io;
	snprintf(loop->disk.name,sizeof(loop->disk.name),"loop%u",index);
	/* Partitions take the minors after their disk. */
	loop->disk.dev=makedev(LOOP_MAJOR,index*256U);
	loop->disk.capacity=bytes/BLOCK_SECTOR_SIZE;
	loop->disk.logical_block_size=block;
	loop->disk.physical_block_size=block;
	loop->disk.read_only=config->read_only;
	loop->disk.queue=&loop->queue;
	loop->disk.ops=&loop_ops;
	loop->disk.private=loop;
	loop->used=true;
	if((r=add_disk(&loop->disk))){
		loop->used=false;
		file_unref(loop->backing);
		loop->backing=NULL;
		return r;
	}
	if(name)strlcpy(name,loop->disk.name,name_size);
	log_info("%s: offset %llu, %llu bytes, %u-byte sectors%s%s",
		loop->disk.name,(unsigned long long)loop->offset,
		(unsigned long long)loop->bytes,block,
		config->read_only?", read-only":"",
		config->autoclear?", autoclear":"");
	return 0;
}

int loop_configure(const struct loop_config*config,char*name,size_t name_size){
	unsigned index;
	int r;
	if(!config||!config->backing)return EINVAL;
	if(config->direct_io)return EOPNOTSUPP;
	if(config->backing->type!=FILE_NORMAL&&
	   config->backing->type!=FILE_BLOCK)return EINVAL;
	if(!config->read_only&&!(config->backing->flags&FILE_WRITE))return EACCES;
	if(config->backing->type==FILE_BLOCK&&
	   major(config->backing->rdev)==LOOP_MAJOR)return ELOOP;
	mutex_lock_uninterruptible(&loop_lock);
	for(index=0;index<LOOP_LIMIT&&loops[index].used;index++);
	if(index==LOOP_LIMIT){
		mutex_unlock(&loop_lock);
		return ENOSPC;
	}
	r=loop_configure_locked(index,config,name,name_size);
	if(!r)loop_object_configured(loops[index].disk.name);
	mutex_unlock(&loop_lock);
	return r;
}

int loop_configure_slot(unsigned index,const struct loop_config*config,
	char*name,size_t name_size){
	int r;
	if(!config||!config->backing||index>=LOOP_LIMIT)return EINVAL;
	if(config->direct_io)return EOPNOTSUPP;
	if(config->backing->type!=FILE_NORMAL&&
	   config->backing->type!=FILE_BLOCK)return EINVAL;
	if(!config->read_only&&!(config->backing->flags&FILE_WRITE))return EACCES;
	if(config->backing->type==FILE_BLOCK&&
	   major(config->backing->rdev)==LOOP_MAJOR)return ELOOP;
	mutex_lock_uninterruptible(&loop_lock);
	r=loop_configure_locked(index,config,name,name_size);
	if(!r)loop_object_configured(loops[index].disk.name);
	mutex_unlock(&loop_lock);
	return r;
}

static int loop_detach_locked(loop_device*loop){
	int r;
	if(!loop||!loop->used)return ENODEV;
	if((r=del_disk(&loop->disk)))return r;
	file_unref(loop->backing);
	loop->backing=NULL;
	loop->used=false;
	return 0;
}

int loop_detach(const char*name){
	loop_device*loop;
	int r=ENODEV;
	mutex_lock_uninterruptible(&loop_lock);
	if((loop=loop_find_locked(name))){
		char disk_name[FILE_NAME_MAX];
		strlcpy(disk_name,loop->disk.name,sizeof(disk_name));
		if(!(r=loop_detach_locked(loop)))
			loop_object_unconfigured(disk_name);
	}
	mutex_unlock(&loop_lock);
	return r;
}

int loop_resize(const char*name,uint64_t size_limit_bytes){
	struct loop_config config;
	loop_device*loop;
	unsigned block;
	uint64_t bytes;
	int r;
	mutex_lock_uninterruptible(&loop_lock);
	if(!(loop=loop_find_locked(name))){r=ENODEV;goto out;}
	for(unsigned i=0;i<BLOCK_MAX_PARTITIONS;i++)if(loop->disk.partitions[i]){
		r=EBUSY;goto out;
	}
	config=(struct loop_config){
		.backing=loop->backing,
		.offset_bytes=loop->offset,
		.size_limit_bytes=size_limit_bytes,
		.logical_block_bytes=loop->block,
	};
	if((r=loop_geometry(loop->backing,&config,&block,&bytes)))goto out;
	loop->size_limit=size_limit_bytes;
	loop->bytes=bytes;
	spinlock_lock(&loop->disk.lifetime_lock);
	loop->disk.capacity=bytes/BLOCK_SECTOR_SIZE;
	spinlock_unlock(&loop->disk.lifetime_lock);
	blk_disk_notify_change(&loop->disk);
	loop_object_changed(loop->disk.name,"Backing");
	loop_object_changed(loop->disk.name,"State");
out:
	mutex_unlock(&loop_lock);
	return r;
}

int loop_set_flags(const char*name,bool autoclear,bool direct_io){
	loop_device*loop;
	int r=0;
	if(direct_io)return EOPNOTSUPP;
	mutex_lock_uninterruptible(&loop_lock);
	if(!(loop=loop_find_locked(name)))r=ENODEV;
	else{
		loop->autoclear=autoclear;
		loop_object_changed(loop->disk.name,"Backing");
	}
	mutex_unlock(&loop_lock);
	return r;
}

int loop_backing_info(const char*name,struct loop_backing_info*out){
	loop_device*loop;
	if(!out)return EINVAL;
	mutex_lock_uninterruptible(&loop_lock);
	loop=loop_find_locked(name);
	if(loop){
		*out=(struct loop_backing_info){
			.configured=true,
			.offset_bytes=loop->offset,
			.size_limit_bytes=loop->size_limit,
			.read_only=loop->disk.read_only,
			.autoclear=loop->autoclear,
			.direct_io=loop->direct_io,
			.logical_block_bytes=loop->block,
		};
	}else{
		memset(out,0,sizeof(*out));
		out->logical_block_bytes=LOOP_MIN_BLOCK;
	}
	mutex_unlock(&loop_lock);
	return 0;
}

static void loop_autoclear_workfn(work_struct*work){
	bool retry=false;
	(void)work;
	mutex_lock_uninterruptible(&loop_lock);
	for(unsigned i=0;i<LOOP_LIMIT;i++){
		loop_device*loop=loops+i;
		if(!loop->used||!loop->autoclear)continue;
		if(loop->disk.openers||loop->disk.in_flight)continue;
		if(blk_claimed(&loop->disk)){
			retry=true;
			continue;
		}
		if(loop_detach_locked(loop))
			retry=true;
		else loop_object_unconfigured(loop->disk.name);
	}
	mutex_unlock(&loop_lock);
	if(retry)queue_delayed_work(system_wq,&loop_autoclear_work,100);
}

static void loop_release(gendisk*d){
	if(d&&d->private&&((loop_device*)d->private)->autoclear)
		queue_delayed_work(system_wq,&loop_autoclear_work,50);
}

static int control_ioctl(file*fo,uint64_t command,uint64_t value,mm_struct*mm,
	intn_t*result){
	struct loop_config config;
	aux_loop_request*request;
	int error;
	(void)fo;
	if(!mm||!result||value>UINTN_MAX)return EFAULT;
	*result=0;
	if(command!=AUX_LOOP_ATTACH&&command!=AUX_LOOP_DETACH)return ENOTTY;
	request=malloc(sizeof(*request));
	if(!request)return ENOMEM;
	error=mm_copy_from_user(mm,request,(uintn_t)value,sizeof(*request))?EFAULT:0;
	if(!error&&request->version!=AUX_LOOP_CONTROL_VERSION)
		error=EPROTONOSUPPORT;
	if(!error&&command==AUX_LOOP_DETACH){
		request->name[sizeof(request->name)-1]=0;
		error=loop_detach(request->name);
	}
	if(!error&&command==AUX_LOOP_ATTACH){
		file*backing=NULL;
		request->path[sizeof(request->path)-1]=0;
		error=file_open(NULL,&backing,request->path,
			request->flags&AUX_LOOP_READ_ONLY?FILE_READ:FILE_RW);
		if(!error){
			config=(struct loop_config){
				.backing=backing,
				.read_only=!!(request->flags&AUX_LOOP_READ_ONLY),
			};
			error=loop_configure(&config,request->name,
				sizeof(request->name));
			file_unref(backing);
		}
	}
	if(!error&&command==AUX_LOOP_ATTACH&&mm_copy_to_user(mm,(uintn_t)value,
	   request,sizeof(*request)))error=EFAULT;
	free(request);
	return error;
}

static const file_operations control_operations={.ioctl=control_ioctl};

static void loop_init(void){
	int error=devfs_register("loop-control",FILE_CHAR,makedev(10,237),0600,
		&control_operations,NULL);
	if(error)log_warn("cannot register /dev/loop-control: %s",strerror(error));
}

KERNEL_CONSTRUCTOR(loop_init);
