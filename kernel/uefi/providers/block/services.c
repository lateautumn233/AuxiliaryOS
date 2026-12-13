/* SPDX-License-Identifier: LGPL-3.0-or-later */

#include"block-private.h"
#include"../boot-media.h"

static efi_block_interface method_interface(efi_block_method method){
	switch(method){
		case EFI_BLOCK_RESET_EX:case EFI_BLOCK_READ_EX:case EFI_BLOCK_WRITE_EX:case EFI_BLOCK_FLUSH_EX:return EFI_MEDIA_BLOCK2;
		case EFI_DISK_READ:case EFI_DISK_WRITE:return EFI_MEDIA_DISK;
		case EFI_DISK_CANCEL:case EFI_DISK_READ_EX:case EFI_DISK_WRITE_EX:case EFI_DISK_FLUSH_EX:return EFI_MEDIA_DISK2;
		default:return EFI_MEDIA_BLOCK;
	}
}

static efi_block_action method_action(efi_block_method method){
	switch(method){
		case EFI_BLOCK_WRITE:case EFI_BLOCK_WRITE_EX:case EFI_DISK_WRITE:case EFI_DISK_WRITE_EX:return EFI_MEDIA_WRITE;
		case EFI_BLOCK_FLUSH:case EFI_BLOCK_FLUSH_EX:case EFI_DISK_FLUSH_EX:return EFI_MEDIA_FLUSH;
		case EFI_BLOCK_RESET:case EFI_BLOCK_RESET_EX:return EFI_MEDIA_RESET;
		default:return EFI_MEDIA_READ;
	}
}

static bool method_extended(efi_block_method method){
	switch(method){
		case EFI_BLOCK_READ_EX:case EFI_BLOCK_WRITE_EX:case EFI_BLOCK_FLUSH_EX:
		case EFI_DISK_READ_EX:case EFI_DISK_WRITE_EX:case EFI_DISK_FLUSH_EX:return true;
		default:return false;
	}
}

static efi_status validate_range(const blk_disk_record*record,uint64_t location,size_t size,uintn_t buffer,bool block,uint64_t*offset){
	uint64_t bytes;
	if(record->capacity>UINT64_MAX/BLOCK_SECTOR_SIZE)return EFI_DEVICE_ERROR;
	bytes=record->capacity*BLOCK_SECTOR_SIZE;
	if(block){
		if(!record->logical_block_size||bytes%record->logical_block_size)return EFI_DEVICE_ERROR;
		if(size%record->logical_block_size)return EFI_BAD_BUFFER_SIZE;
		if(location>=bytes/record->logical_block_size)return EFI_INVALID_PARAMETER;
		if(record->io_align>1&&size&&buffer%record->io_align)return EFI_INVALID_PARAMETER;
		location*=record->logical_block_size;
	}
	if(location>bytes||size>bytes-location)return EFI_INVALID_PARAMETER;
	*offset=location;
	return EFI_SUCCESS;
}

efi_status efi_block_invoke(efi_domain*domain,void*data,unsigned number,const uint64_t*args){
	if(number>=EFI_BLOCK_METHOD_COUNT)return EFI_UNSUPPORTED;
	efi_block_method method=(efi_block_method)number;
	efi_block_state*state=data;
	if(method>=EFI_EXT_SCSI_PASS_THRU)return efi_block_passthru_invoke(domain,state,number,args);
	efi_block_interface type=method_interface(method);
	mutex_lock_uninterruptible(&state->devices_lock);
	efi_block_device*device=efi_block_find(state,args[0],type);
	mutex_unlock(&state->devices_lock);
	if(!device)return EFI_INVALID_PARAMETER;
	if(method==EFI_DISK_CANCEL){
		efi_block_cancel(state,device,false);
		return EFI_SUCCESS;
	}
	gendisk*disk=blk_disk_get_by_id(device->id);
	if(!disk)return EFI_NO_MEDIA;
	blk_disk_record record;
	int r=blk_disk_record_get(disk,&record);
	efi_status status=efi_block_errno(r);
	if(r)goto done;
	if(!efi_vm_media_current(domain,disk,&record)){
		status=EFI_NO_MEDIA;
		goto done;
	}
	mutex_lock_uninterruptible(&state->devices_lock);
	efi_block_media_update(device,disk,&record);
	mutex_unlock(&state->devices_lock);
	if(!record.media_present){
		status=EFI_NO_MEDIA;
		goto done;
	}
	efi_block_action action=method_action(method);
	bool transfer=action==EFI_MEDIA_READ||action==EFI_MEDIA_WRITE;
	if((domain->vm_boot_disk||domain->handoff==EFI_HANDOFF_VM)&&action!=EFI_MEDIA_READ){
		status=action==EFI_MEDIA_RESET?EFI_UNSUPPORTED:EFI_WRITE_PROTECTED;
		goto done;
	}
	if(transfer){
		if(args[1]>UINT32_MAX){
			status=EFI_INVALID_PARAMETER;
			goto done;
		}
		if(args[1]!=device->media_id){
			status=EFI_MEDIA_CHANGED;
			goto done;
		}
	}
	bool extended=method_extended(method);
	uintn_t token_address=extended?(transfer?args[3]:args[1]):0;
	efi_block_io2_token token={0};
	efi_domain_event*event=NULL;
	if(token_address){
		if(!efi_provider_user_range(domain->mm,token_address,sizeof(token),VM_READ|VM_WRITE)||
			mm_copy_from_user(domain->mm,&token,token_address,sizeof(token))){
			status=EFI_INVALID_PARAMETER;
			goto done;
		}
		if(token.event){
			status=efi_event_pin(domain,(uintn_t)token.event,&event);
			if(status!=EFI_SUCCESS)goto done;
		}
	}
	uint64_t offset=0;
	size_t size=transfer?args[extended?4:3]:0;
	uintn_t buffer=transfer?args[extended?5:4]:0;
	if(transfer){
		bool block=type==EFI_MEDIA_BLOCK||type==EFI_MEDIA_BLOCK2;
		status=validate_range(&record,args[2],size,buffer,block,&offset);
		if(status!=EFI_SUCCESS)goto release_event;
		if(size&&!efi_provider_user_range(domain->mm,buffer,size,action==EFI_MEDIA_WRITE?VM_READ:VM_WRITE)){
			status=EFI_INVALID_PARAMETER;
			goto release_event;
		}
		if(action==EFI_MEDIA_WRITE&&blk_raw_write_protected(disk)){
			status=EFI_WRITE_PROTECTED;
			goto release_event;
		}
	}
	if(action==EFI_MEDIA_RESET){
		if(args[1]>1){
			status=EFI_INVALID_PARAMETER;
			goto release_event;
		}
		if(method==EFI_BLOCK_RESET_EX)efi_block_cancel(state,device,true);
		if(!(record.capabilities&BLK_DISK_CAP_RESET)){
			status=EFI_UNSUPPORTED;
			goto release_event;
		}
	}
	efi_block_request*request=zalloc(sizeof(*request));
	if(!request){
		status=EFI_OUT_OF_RESOURCES;
		goto release_event;
	}
	request->refs=1;
	request->domain=domain;
	request->owner=state;
	request->device=device;
	request->disk=disk;
	request->action=action;
	request->generation=record.generation;
	request->offset=offset;
	request->buffer=buffer;
	request->size=size;
	request->block_size=record.logical_block_size;
	request->io_align=record.io_align;
	request->token=token_address;
	request->event=event;
	request->extended=action==EFI_MEDIA_RESET&&args[1];
	disk=NULL,event=NULL;
	status=efi_block_submit(state,request,request->event!=NULL);
	efi_block_request_put(request);
	return status;
release_event:
	if(event)efi_event_release(domain,event);
done:
	blk_disk_put(disk);
	return status;
}
