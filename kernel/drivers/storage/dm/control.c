/* SPDX-License-Identifier: LGPL-3.0-or-later
 *
 * /dev/mapper-control: build a device mapper device from a linear/zero table
 * supplied by user space (for example a VHDX on a file system, mapped onto
 * the raw volume by a tool that knows the file and image formats).
 */

#define TAG "dm"
#include<errno.h>
#include<defines.h>
#include<stdlib.h>
#include<string.h>
#include<kernel/core/log.h>
#include<kernel/core/sections.h>
#include<kernel/core/initdata.h>
#include<kernel/fs/filesystem.h>
#include<kernel/fs/devtmpfs.h>
#include<kernel/mm/vma.h>
#include<kernel/storage/block.h>
#include<kernel/storage/device-mapper.h>
#include<linux/aux-dm.h>
#include<sys/stat.h>

static void release_targets(dm_target*targets,size_t count){
	for(size_t i=0;i<count;i++)
		if(targets[i].type&&targets[i].type->release)targets[i].type->release(&targets[i]);
}

static int control_create(aux_dm_request*request,mm_struct*mm){
	if(!request->count||request->count>AUX_DM_TARGETS_MAX)return EINVAL;
	if(request->flags&~(AUX_DM_READ_ONLY|AUX_DM_PARTITIONS))return EINVAL;
	aux_dm_target*table=malloc((size_t)request->count*sizeof(*table));
	dm_target*targets=calloc(request->count,sizeof(*targets));
	int error=table&&targets?0:ENOMEM;
	if(!error&&(request->targets>UINTN_MAX||mm_copy_from_user(
		mm,table,(uintn_t)request->targets,(size_t)request->count*sizeof(*table)
	)))error=EFAULT;
	gendisk*device=NULL;
	if(!error){
		device=blk_disk_get_by_name(request->device);
		if(!device)error=ENODEV;
	}
	size_t built=0;
	for(;!error&&built<request->count;built++){
		const aux_dm_target*t=table+built;
		if(t->type==AUX_DM_TARGET_ZERO)dm_target_zero(&targets[built],t->start,t->length);
		else if(t->type==AUX_DM_TARGET_LINEAR){
			/* each linear target holds its own reference */
			gendisk*ref=blk_disk_get_by_name(request->device);
			if(!ref){error=ENODEV;break;}
			if((error=dm_target_linear(&targets[built],t->start,t->length,ref,t->offset))){
				blk_disk_put(ref);
				break;
			}
		}else error=EINVAL;
	}
	gendisk*disk=NULL;
	if(!error)error=dm_create_flags(
		request->label[0]?request->label:NULL,targets,request->count,
		!!(request->flags&AUX_DM_READ_ONLY),!!(request->flags&AUX_DM_PARTITIONS),&disk
	);
	if(error)release_targets(targets,built);
	else{
		strlcpy(request->name,disk->name,sizeof(request->name));
		log_info("%s: %u targets over %s, %"FMT_U64" MiB",disk->name,request->count,request->device,
			(uint64_t)(disk->capacity/2048U));
	}
	if(device)blk_disk_put(device);
	free(targets);
	free(table);
	return error;
}

static int control_remove(aux_dm_request*request){
	gendisk*disk=blk_disk_get_by_name(request->name);
	if(!disk)return ENODEV;
	blk_disk_put(disk);
	return dm_remove(disk);
}

static int control_ioctl(file*fo,uint64_t command,uint64_t value,mm_struct*mm,intn_t*result){
	(void)fo;
	if(!mm||!result||value>UINTN_MAX)return EFAULT;
	*result=0;
	if(command!=AUX_DM_CREATE&&command!=AUX_DM_REMOVE)return ENOTTY;
	aux_dm_request request;
	if(mm_copy_from_user(mm,&request,(uintn_t)value,sizeof(request)))return EFAULT;
	if(request.version!=AUX_DM_CONTROL_VERSION)return EPROTONOSUPPORT;
	request.device[sizeof(request.device)-1]=0;
	request.label[sizeof(request.label)-1]=0;
	request.name[sizeof(request.name)-1]=0;
	int error=command==AUX_DM_CREATE?control_create(&request,mm):control_remove(&request);
	if(!error&&command==AUX_DM_CREATE&&mm_copy_to_user(mm,(uintn_t)value,&request,sizeof(request)))error=EFAULT;
	return error;
}

static const file_operations control_operations={.ioctl=control_ioctl};

static void dm_control_init(void){
	int error=devfs_register("mapper-control",FILE_CHAR,makedev(10,236),0600,&control_operations,NULL);
	if(error)log_warn("cannot register /dev/mapper-control: %s",strerror(error));
}

KERNEL_CONSTRUCTOR(dm_control_init);
