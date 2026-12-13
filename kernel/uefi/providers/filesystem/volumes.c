/* SPDX-License-Identifier: LGPL-3.0-or-later */

#include"filesystem-private.h"
#include"../boot-media.h"

/* A vendor media node identifies a real VFS mount; it does not invent a disk. */
static const efi_guid mount_path_guid={0x3399bd41,0x7e9f,0x430e,{0x9c,0x4a,0x33,0x5b,0x95,0x4a,0x51,0x61}};

typedef struct efi_volume_backing{
	efi_simple_file_system_protocol filesystem;
	uint8_t path[256];
}efi_volume_backing;

typedef struct cdecl_attr(packed) efi_mount_device_path{
	efi_device_path_protocol header;
	efi_guid guid;
	uint64_t mount_id;
	uint64_t device;
}efi_mount_device_path;

static efi_file_volume*find_volume(efi_file_state*state,uint64_t mount_id){
	for(list*l=list_first(state->volumes);l;l=list_next(l)){
		container_val(volume,l,efi_file_volume,node);
		if(volume->mount_id==mount_id)return volume;
	}
	return NULL;
}

int efi_file_volume_live(efi_domain*domain,efi_file_volume*volume){
	int r;
	if(volume->disk_id){
		gendisk*disk=blk_disk_get_by_id(volume->disk_id);
		blk_disk_record record;
		bool live=disk&&!blk_disk_record_get(disk,&record)&&record.media_present&&record.generation==volume->media_generation&&
			(!domain||!domain->vm_boot_disk||efi_vm_media_current(domain,disk,&record));
		blk_disk_put(disk);
		if(!live)return ESTALE;
		if(volume->kind==EFI_FILE_VOLUME_BLOCK)return volume->present?0:ESTALE;
	}
	filesystem*fs=NULL;
	if((r=filesystem_lookup_mount_checked(volume->target,&fs))!=0)return r;
	bool live=volume->present&&fs&&fs->mount_id==volume->mount_id;
	if(fs)filesystem_unref(fs);
	return live?0:ESTALE;
}

int efi_file_volume_root(efi_domain*domain,efi_file_volume*volume,file**root){
	int r=efi_file_volume_live(domain,volume);
	if(r)return r;
	if(volume->kind==EFI_FILE_VOLUME_BLOCK){
		if(volume->active_root){
			*root=file_ref(volume->active_root);
			return 0;
		}
		return efi_file_open_block(volume->driver,volume->disk_id,domain->vm_boot_disk||domain->handoff==EFI_HANDOFF_VM,root);
	}
	r=file_open_retry(NULL,root,volume->subdirectory?:volume->target,FILE_READ);
	if(r)return r;
	if(!(*root)->fs||(*root)->fs->mount_id!=volume->mount_id){
		file_unref(*root),*root=NULL;
		return ESTALE;
	}
	return 0;
}

void efi_file_retire_volume(efi_domain*domain,efi_file_volume*volume){
	volume->present=false;
	if(volume->shared_handle){
		(void)efi_protocol_modify(domain,volume->handle,&gEfiSimpleFileSystemProtocolGuid,volume->backing,0,true);
	}else efi_protocol_remove_handle(domain,volume->handle);
}

int efi_file_publish_volume(efi_domain*domain,efi_file_state*state,efi_file_volume*volume){
	if(state->volume_count>=EFI_VOLUME_LIMIT)return ENOSPC;
	efi_status status=efi_domain_allocate_owned(domain,efi_bs_data,1,VM_READ|VM_WRITE,&volume->backing);
	if(status!=EFI_SUCCESS)return ENOMEM;
	efi_volume_backing*backing=(void*)mm_phys_to_virt(volume->backing);
	backing->filesystem.revision=EFI_SIMPLE_FILE_SYSTEM_PROTOCOL_REVISION1;
	backing->filesystem.open_volume=(void*)efi_file_stub(state,EFI_FILE_OPEN_VOLUME);
	void*parent_path=NULL;
	size_t path_size=0;
	uintn_t parent=0,existing=0;
	if(volume->disk_id)status=efi_provider_device(domain,EFI_PROVIDER_DEVICE_BLOCK,volume->disk_id,&parent,&parent_path,&path_size);
	else status=EFI_NOT_FOUND;
	if(status==EFI_SUCCESS&&efi_protocol_lookup(domain,parent,&gEfiSimpleFileSystemProtocolGuid,&existing)!=EFI_SUCCESS){
		volume->handle=parent;
		volume->shared_handle=true;
	}else{
		volume->handle=volume->backing;
		volume->shared_handle=false;
		size_t used=parent_path?path_size-sizeof(efi_device_path_protocol):0;
		efi_mount_device_path node={
			.header={MEDIA_DEVICE_PATH,MEDIA_VENDOR_DP,sizeof(efi_mount_device_path)},
			.guid=mount_path_guid,
			.mount_id=volume->mount_id,
			.device=volume->disk_id,
		};
		if(used+sizeof(node)+sizeof(efi_device_path_protocol)>sizeof(backing->path)){
			free(parent_path);
			(void)efi_domain_free_owned(domain,volume->backing,1);
			return E2BIG;
		}
		if(used)memcpy(backing->path,parent_path,used);
		memcpy(backing->path+used,&node,sizeof(node));
		efi_device_path_protocol end={DEVICE_PATH_TYPE_END,DEVICE_PATH_SUB_TYPE_END,sizeof(efi_device_path_protocol)};
		memcpy(backing->path+used+sizeof(node),&end,sizeof(end));
	}
	free(parent_path);
	efi_protocol_binding pairs[]={
		{gEfiSimpleFileSystemProtocolGuid,volume->backing},
		{gEfiDevicePathProtocolGuid,volume->backing+offsetof(efi_volume_backing,path)},
	};
	status=efi_protocol_install_many(domain,&volume->handle,pairs,volume->shared_handle?1:ARRAY_SIZE(pairs),false,true,NULL,NULL);
	if(status!=EFI_SUCCESS){
		(void)efi_domain_free_owned(domain,volume->backing,1);
		return status==EFI_OUT_OF_RESOURCES?ENOMEM:EIO;
	}
	volume->present=volume->seen=true;
	list_obj_add(&state->volumes,&volume->node);
	state->volume_count++;
	return 0;
}

static int publish_mount(efi_domain*domain,efi_file_state*state,const filesystem_mount_record*mount){
	efi_file_volume*volume=zalloc(sizeof(*volume));
	if(!volume)return ENOMEM;
	volume->mount_id=mount->mount_id;
	volume->kind=EFI_FILE_VOLUME_MOUNT;
	strlcpy(volume->target,mount->target,sizeof(volume->target));
	if(domain->handoff==EFI_HANDOFF_VM)volume->subdirectory="/efi";
	gendisk*disk=blk_disk_get_by_dev(mount->dev);
	if(disk){
		blk_disk_record record;
		if(!blk_disk_record_get(disk,&record)&&efi_vm_media_current(domain,disk,&record)){
			volume->disk_id=record.id;
			volume->media_generation=record.generation;
		}
		blk_disk_put(disk);
	}
	/* Publish only the selected loop's mount, never the host root or userdata. */
	if(domain->vm_boot_disk&&!volume->disk_id){
		free(volume);
		return 0;
	}
	for(list*l=list_first(state->volumes);l;l=list_next(l)){
		container_val(previous,l,efi_file_volume,node);
		if(previous->kind==EFI_FILE_VOLUME_BLOCK&&previous->disk_id==volume->disk_id&&previous->present&&!previous->open_files)
			efi_file_retire_volume(domain,previous);
	}
	int r=efi_file_publish_volume(domain,state,volume);
	if(r)free(volume);
	return r;
}

static int refresh_volumes(efi_domain*domain,void*data,efi_provider_refresh_kind kind){
	efi_file_state*state=data;
	uint64_t generation=filesystem_mount_generation();
	if(domain->handoff==EFI_HANDOFF_VM&&domain->vm_boot_disk)return efi_file_refresh_block(domain,state,kind);
	if(generation==state->mount_generation)return domain->handoff==EFI_HANDOFF_VM?0:efi_file_refresh_block(domain,state,kind);
	/* Unmount can expose an existing disk without changing its media generation. */
	state->disk_generation=0;
	filesystem_mount_record*mounts=NULL;
	size_t written=0,total=0;
	int r=filesystem_mount_snapshot(NULL,0,&written,&total);
	if(r)return r;
	if(total>EFI_VOLUME_LIMIT)return ENOSPC;
	if(total&&!(mounts=zalloc(total*sizeof(*mounts))))return ENOMEM;
	r=filesystem_mount_snapshot(mounts,total,&written,&total);
	if(r||written<total){
		free(mounts);
		return r?:EAGAIN;
	}
	for(list*l=list_first(state->volumes);l;l=list_next(l)){
		container_val(volume,l,efi_file_volume,node);
		if(volume->kind==EFI_FILE_VOLUME_MOUNT)volume->seen=false;
	}
	for(size_t i=0;i<written;i++){
		if(domain->handoff==EFI_HANDOFF_VM&&strcmp(mounts[i].target,"/"))continue;
		efi_file_volume*volume=find_volume(state,mounts[i].mount_id);
		if(volume)volume->seen=true;
		else if((r=publish_mount(domain,state,&mounts[i])))break;
	}
	if(!r)for(list*l=list_first(state->volumes);l;l=list_next(l)){
		container_val(volume,l,efi_file_volume,node);
		if(volume->kind!=EFI_FILE_VOLUME_MOUNT||volume->seen||!volume->present)continue;
		efi_file_retire_volume(domain,volume);
	}
	if(!r)state->mount_generation=generation;
	free(mounts);
	if(!r&&domain->handoff!=EFI_HANDOFF_VM)r=efi_file_refresh_block(domain,state,kind);
	return r;
}

static int create_filesystem(efi_domain*domain,void**output){
	efi_file_state*state=zalloc(sizeof(*state));
	if(!state)return ENOMEM;
	if(efi_provider_stubs_create(domain,EFI_PROVIDER_FILESYSTEM,EFI_FILE_METHOD_COUNT,&state->stubs)!=EFI_SUCCESS){
		free(state);
		return ENOMEM;
	}
	*output=state;
	return 0;
}

static void destroy_filesystem(efi_domain*domain,void*data){
	efi_file_state*state=data;
	while(state->files){
		container_val(object,list_first(state->files),efi_file_object,node);
		list_obj_strip(&state->files,&object->node);
		efi_file_close_object(object);
		free(object);
	}
	while(state->volumes){
		container_val(volume,list_first(state->volumes),efi_file_volume,node);
		list_obj_strip(&state->volumes,&volume->node);
		efi_file_retire_volume(domain,volume);
		(void)efi_domain_free_owned(domain,volume->backing,1);
		free(volume);
	}
	for(size_t i=0;i<ARRAY_SIZE(state->arenas);i++)if(state->arenas[i])
		(void)efi_domain_free_owned(domain,state->arenas[i],1);
	if(state->stubs)(void)efi_domain_free_owned(domain,state->stubs,1);
	free(state);
}

static unsigned file_argument_count(unsigned method){
	static const uint8_t counts[EFI_FILE_METHOD_COUNT]={
		[EFI_FILE_OPEN_VOLUME]=2,
		[EFI_FILE_OPEN]=5,
		[EFI_FILE_CLOSE]=1,
		[EFI_FILE_DELETE]=1,
		[EFI_FILE_READ]=3,
		[EFI_FILE_WRITE]=3,
		[EFI_FILE_GET_POSITION]=2,
		[EFI_FILE_SET_POSITION]=2,
		[EFI_FILE_GET_INFO]=4,
		[EFI_FILE_SET_INFO]=4,
		[EFI_FILE_FLUSH]=1,
		[EFI_FILE_OPEN_EX]=6,
		[EFI_FILE_READ_EX]=2,
		[EFI_FILE_WRITE_EX]=2,
		[EFI_FILE_FLUSH_EX]=2,
	};
	return method<ARRAY_SIZE(counts)?counts[method]:0;
}

static const efi_provider_ops filesystem_provider={
	.vm_safe=true,
	.type=EFI_PROVIDER_FILESYSTEM,
	.dependencies=EFI_PROVIDER_DEPEND_BLOCK,
	.create=create_filesystem,
	.refresh=refresh_volumes,
	.destroy=destroy_filesystem,
	.invoke=efi_file_invoke,
	.argument_count=file_argument_count,
	.image_source=efi_filesystem_image_source,
	.file_path=efi_filesystem_file_path,
};

REGISTER_EFI_PROVIDER(filesystem_provider);
