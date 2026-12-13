/* SPDX-License-Identifier: LGPL-3.0-or-later */

#include"filesystem-private.h"

static bool input_range(mm_struct*mm,uintn_t address,size_t length){
	if(!length)return true;
	if(!address||address<VIRT_USER_START||length>VIRT_USER_END||address>VIRT_USER_END-length)return false;
	uintn_t end=address+length;
	spinlock_lock(&mm->lock);
	for(list*l=list_first(mm->areas);l;l=list_next(l)){
		container_val(area,l,vm_area,node);
		if(area->end<=address)continue;
		if(area->start>address||!(area->prot&VM_READ))break;
		address=MIN(end,area->end);
		if(address==end)break;
	}
	spinlock_unlock(&mm->lock);
	return address==end;
}

static efi_status open_volume(efi_domain*domain,efi_file_state*state,const uint64_t*args){
	if(!efi_service_protocol_output(domain->mm,args[1],sizeof(uintn_t)))return EFI_INVALID_PARAMETER;
	for(list*l=list_first(state->volumes);l;l=list_next(l)){
		container_val(volume,l,efi_file_volume,node);
		if(volume->backing!=args[0])continue;
		file*root=NULL;
		int r=efi_file_volume_root(domain,volume,&root);
		if(r)return efi_file_errno(r);
		uintn_t interface=0;
		efi_status status=efi_file_publish(domain,state,volume,root,root,EFI_FILE_MODE_READ,&interface);
		file_unref(root);
		if(status==EFI_SUCCESS&&mm_copy_to_user(domain->mm,args[1],&interface,sizeof(interface))){
			efi_file_close_object(efi_file_find(state,interface));
			status=EFI_INVALID_PARAMETER;
		}
		return status;
	}
	return EFI_INVALID_PARAMETER;
}

static efi_status open_file(efi_domain*domain,efi_file_state*state,efi_file_object*object,const uint64_t*args){
	uint64_t mode=args[3],attributes=args[4];
	if(mode!=EFI_FILE_MODE_READ&&mode!=(EFI_FILE_MODE_READ|EFI_FILE_MODE_WRITE)&&
		mode!=(EFI_FILE_MODE_READ|EFI_FILE_MODE_WRITE|EFI_FILE_MODE_CREATE))return EFI_INVALID_PARAMETER;
	if((mode&EFI_FILE_MODE_CREATE)&&(attributes&~EFI_FILE_VALID_ATTR))return EFI_INVALID_PARAMETER;
	if(object->file->type!=FILE_FOLDER)return EFI_INVALID_PARAMETER;
	if(!efi_service_protocol_output(domain->mm,args[1],sizeof(uintn_t)))return EFI_INVALID_PARAMETER;
	if(state->allocated>=EFI_FILE_HANDLE_LIMIT)return EFI_OUT_OF_RESOURCES;
	if(mode&EFI_FILE_MODE_WRITE&&object->file->fs->mount_flags&MS_RDONLY)return EFI_WRITE_PROTECTED;
	char*name=malloc(FILE_PATH_MAX);
	if(!name)return EFI_OUT_OF_RESOURCES;
	int r=efi_file_utf16_read(domain,args[2],name,FILE_PATH_MAX);
	file*f=NULL;
	bool created=false;
	if(!r)r=efi_file_resolve(object->root,object->file,name,mode,attributes,&f,&created);
	free(name);
	if(r)return efi_file_errno(r);
	if(created&&attributes&~EFI_FILE_DIRECTORY){
		file_metadata metadata={.fields=FILE_METADATA_ATTRIBUTES};
		if(attributes&EFI_FILE_READ_ONLY)metadata.attributes|=FILE_ATTRIBUTE_READ_ONLY;
		if(attributes&EFI_FILE_HIDDEN)metadata.attributes|=FILE_ATTRIBUTE_HIDDEN;
		if(attributes&EFI_FILE_SYSTEM)metadata.attributes|=FILE_ATTRIBUTE_SYSTEM;
		if(attributes&EFI_FILE_ARCHIVE)metadata.attributes|=FILE_ATTRIBUTE_ARCHIVE;
		r=file_set_metadata(f,&metadata);
	}
	uintn_t interface=0;
	efi_status status=r?efi_file_errno(r):efi_file_publish(domain,state,object->volume,object->root,f,mode,&interface);
	if(status==EFI_SUCCESS&&mm_copy_to_user(domain->mm,args[1],&interface,sizeof(interface))){
		efi_file_close_object(efi_file_find(state,interface));
		status=EFI_INVALID_PARAMETER;
	}
	if(status!=EFI_SUCCESS&&created)(void)file_remove(f);
	file_unref(f);
	return status;
}

static efi_status directory_read(efi_domain*domain,efi_file_object*object,uintn_t*size,uintn_t buffer){
	char name[FILE_NAME_MAX];
	size_t index=object->directory_index;
	int r;
	do{
		r=file_readdir(object->file,index,name,sizeof(name));
		if(r==ENOENT){
			*size=0;
			return EFI_SUCCESS;
		}
		if(r)return efi_file_errno(r);
		index++;
	}while(!strcmp(name,".")||!strcmp(name,".."));
	file*entry=NULL;
	r=file_lookup(object->file,&entry,name,FILE_READ);
	if(r)return efi_file_errno(r);
	void*info=NULL;
	size_t required=0;
	r=efi_file_build_info(entry,false,&info,&required);
	file_unref(entry);
	if(r)return efi_file_errno(r);
	efi_status status=EFI_SUCCESS;
	if(*size<required)status=EFI_BUFFER_TOO_SMALL;
	else if(!buffer||mm_copy_to_user(domain->mm,buffer,info,required))status=EFI_INVALID_PARAMETER;
	else object->directory_index=index;
	*size=required;
	free(info);
	return status;
}

static efi_status transfer(efi_domain*domain,efi_file_object*object,bool write,uintn_t*size,uintn_t buffer){
	if(object->file->type==FILE_FOLDER){
		if(write)return EFI_UNSUPPORTED;
		return directory_read(domain,object,size,buffer);
	}
	if(write){
		if(!(object->mode&EFI_FILE_MODE_WRITE))return EFI_ACCESS_DENIED;
		if(object->file->fs->mount_flags&MS_RDONLY)return EFI_WRITE_PROTECTED;
		file_metadata metadata;
		int r=file_get_metadata(object->file,&metadata);
		if(r)return efi_file_errno(r);
		if(metadata.attributes&FILE_ATTRIBUTE_READ_ONLY)return EFI_WRITE_PROTECTED;
	}
	if(!*size)return EFI_SUCCESS;
	bool valid=write?input_range(domain->mm,buffer,*size):efi_service_protocol_output(domain->mm,buffer,*size);
	if(!valid)return EFI_INVALID_PARAMETER;
	off_t position=0;
	size_t file_size=0;
	int r=file_get_pos(object->file,&position);
	if(r)return efi_file_errno(r);
	if((r=file_get_size(object->file,&file_size)))return efi_file_errno(r);
	if(!write&&position>(off_t)file_size)return EFI_DEVICE_ERROR;
	uintn_t requested=*size;
	if(!write)requested=MIN(requested,file_size-position);
	if(!requested){
		*size=0;
		return EFI_SUCCESS;
	}
	if(position<0||requested>(uint64_t)INT64_MAX-(uint64_t)position)return EFI_INVALID_PARAMETER;
	const size_t batch=write?PAGE_SIZE:1024U*1024U;
	void*chunk=malloc(MIN(requested,batch));
	if(!chunk)return EFI_OUT_OF_RESOURCES;
	uintn_t completed=0;
	while(completed<requested){
		size_t length=MIN(requested-completed,batch),done=0;
		if(write){
			if(mm_copy_from_user(domain->mm,chunk,buffer+completed,length)){
				r=EFAULT;
				break;
			}
			r=file_write(object->file,chunk,length,&done);
		}else{
			r=file_read(object->file,chunk,length,&done);
			if(done&&mm_copy_to_user(domain->mm,buffer+completed,chunk,done))r=EFAULT;
		}
		completed+=done;
		if(r||done<length)break;
	}
	*size=completed;
	free(chunk);
	return efi_file_errno(r);
}

static efi_status transfer_pointer(efi_domain*domain,efi_file_object*object,bool write,const uint64_t*args){
	uintn_t size;
	if(!efi_service_protocol_output(domain->mm,args[1],sizeof(size))||
		mm_copy_from_user(domain->mm,&size,args[1],sizeof(size)))return EFI_INVALID_PARAMETER;
	efi_status status=transfer(domain,object,write,&size,args[2]);
	if(mm_copy_to_user(domain->mm,args[1],&size,sizeof(size)))return EFI_INVALID_PARAMETER;
	return status;
}

static efi_status flush_file(efi_file_object*object){
	if(object->file->fs->mount_flags&MS_RDONLY)return EFI_WRITE_PROTECTED;
	if(!(object->mode&EFI_FILE_MODE_WRITE))return EFI_ACCESS_DENIED;
	return efi_file_errno(file_sync(object->file));
}

static efi_status extended(efi_domain*domain,efi_file_state*state,efi_file_object*object,efi_file_method method,const uint64_t*args){
	uintn_t address=method==EFI_FILE_OPEN_EX?args[5]:args[1];
	efi_file_io_token token;
	if(!efi_service_protocol_output(domain->mm,address,sizeof(token))||
		mm_copy_from_user(domain->mm,&token,address,sizeof(token)))return EFI_INVALID_PARAMETER;
	if(token.event&&efi_event_validate(domain,(uintn_t)token.event)!=EFI_SUCCESS)return EFI_INVALID_PARAMETER;
	efi_status status;
	switch(method){
		case EFI_FILE_OPEN_EX:status=open_file(domain,state,object,args);break;
		case EFI_FILE_READ_EX:status=transfer(domain,object,false,&token.size,(uintn_t)token.buffer);break;
		case EFI_FILE_WRITE_EX:status=transfer(domain,object,true,&token.size,(uintn_t)token.buffer);break;
		case EFI_FILE_FLUSH_EX:status=flush_file(object);break;
		default:return EFI_UNSUPPORTED;
	}
	token.status=status;
	if(mm_copy_to_user(domain->mm,address,&token,sizeof(token)))return EFI_INVALID_PARAMETER;
	/* Completion is synchronous: returned errors never signal the token event. */
	if(status==EFI_SUCCESS&&token.event)(void)efi_event_signal(domain,(uintn_t)token.event);
	return status;
}

efi_status efi_file_invoke(efi_domain*domain,void*data,unsigned method,const uint64_t*args){
	if(method>=EFI_FILE_METHOD_COUNT)return EFI_UNSUPPORTED;
	if(domain->vm_boot_disk||domain->handoff==EFI_HANDOFF_VM){
		if((method==EFI_FILE_OPEN||method==EFI_FILE_OPEN_EX)&&args[3]!=EFI_FILE_MODE_READ)return EFI_WRITE_PROTECTED;
		if(method==EFI_FILE_WRITE||method==EFI_FILE_WRITE_EX||method==EFI_FILE_DELETE||method==EFI_FILE_SET_INFO)
			return EFI_WRITE_PROTECTED;
	}
	efi_file_state*state=data;
	if(method==EFI_FILE_OPEN_VOLUME)return open_volume(domain,state,args);
	efi_file_object*object=efi_file_find(state,args[0]);
	if(!object)return EFI_INVALID_PARAMETER;
	if(method==EFI_FILE_CLOSE){
		efi_file_close_object(object);
		return EFI_SUCCESS;
	}
	if(method==EFI_FILE_DELETE){
		int r=EACCES;
		file_metadata metadata;
		if(object->mode&EFI_FILE_MODE_WRITE&&
			efi_file_volume_live(domain,object->volume)==0&&!object->deleted){
			r=file_get_metadata(object->file,&metadata);
			if(!r){
				if(metadata.attributes&FILE_ATTRIBUTE_READ_ONLY)r=EACCES;
				else r=file_remove(object->file);
			}
		}
		if(!r)for(list*l=list_first(state->files);l;l=list_next(l)){
			container_val(other,l,efi_file_object,node);
			if(!other->closed&&other->volume==object->volume&&other->file->ino==object->file->ino)other->deleted=true;
		}
		efi_file_close_object(object);
		return r?EFI_WARN_DELETE_FAILURE:EFI_SUCCESS;
	}
	int live=efi_file_volume_live(domain,object->volume);
	if(live)return efi_file_errno(live);
	if(object->deleted)return EFI_DEVICE_ERROR;
	switch((efi_file_method)method){
		case EFI_FILE_OPEN:return open_file(domain,state,object,args);
		case EFI_FILE_READ:case EFI_FILE_WRITE:return transfer_pointer(domain,object,method==EFI_FILE_WRITE,args);
		case EFI_FILE_GET_INFO:return efi_file_get_information(domain,object,args);
		case EFI_FILE_SET_INFO:return efi_file_set_information(domain,object,args);
		case EFI_FILE_GET_POSITION:{
			if(object->file->type==FILE_FOLDER)return EFI_UNSUPPORTED;
			off_t position;
			int r=file_get_pos(object->file,&position);
			if(r)return efi_file_errno(r);
			uint64_t value=position;
			return mm_copy_to_user(domain->mm,args[1],&value,sizeof(value))?EFI_INVALID_PARAMETER:EFI_SUCCESS;
		}
		case EFI_FILE_SET_POSITION:{
			if(object->file->type==FILE_FOLDER){
				if(args[1])return EFI_UNSUPPORTED;
				object->directory_index=0;
				return EFI_SUCCESS;
			}
			uint64_t position=args[1];
			if(position==UINT64_MAX){
				size_t length;
				int r=file_get_size(object->file,&length);
				if(r)return efi_file_errno(r);
				position=length;
			}
			if(position>INT64_MAX)return EFI_INVALID_PARAMETER;
			return efi_file_errno(file_set_pos(object->file,position));
		}
		case EFI_FILE_FLUSH:return flush_file(object);
		case EFI_FILE_OPEN_EX:case EFI_FILE_READ_EX:case EFI_FILE_WRITE_EX:case EFI_FILE_FLUSH_EX:
			return extended(domain,state,object,(efi_file_method)method,args);
		default:return EFI_UNSUPPORTED;
	}
}
