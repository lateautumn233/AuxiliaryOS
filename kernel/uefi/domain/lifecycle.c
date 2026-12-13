/* SPDX-License-Identifier: LGPL-3.0-or-later */

#define TAG "efi-domain"
#include"domain-private.h"
#include<kernel/core/log.h>
#include<kernel/core/initdata.h>
#include<kernel/core/kernel.h>
#include<kernel/mm/page.h>
#include<kernel/mm/pinned-range.h>
#include<aux/efi.h>

#include<kernel/firmware/efi-protocol.h>
#include<kernel/firmware/efi-variable.h>
#include"../providers/provider-private.h"
#include"../providers/discovery.h"
#include"physical-map-private.h"
#include"memory-region.h"
#include"memory-arena.h"
#include"memory-views.h"
#include"attachment.h"
#include"../execution/virtual.h"

static spinlock registry_lock=spinlock_initiator;
static list*domains;
static uint64_t next_id=2;
static uint64_t default_generation;
static mutex default_lock=mutex_initiator("efi-default");
static efi_domain*default_domain;

efi_domain*efi_domain_ref(efi_domain*domain){
	if(domain)__atomic_add_fetch(&domain->refs,1,__ATOMIC_RELAXED);
	return domain;
}

void efi_domain_unref(efi_domain*domain){
	if(!domain||__atomic_sub_fetch(&domain->refs,1,__ATOMIC_ACQ_REL))return;
	efi_images_clear(domain);
	efi_providers_clear(domain);
	efi_domain_attachments_clear(domain);
	efi_regions_clear(domain);
	efi_inventory_remove(domain);
	efi_protocol_remove_handle(domain,0);
	efi_protocol_notifications_clear(domain);
	efi_variables_detach_store(domain);
	efi_variables_clear(domain);
	efi_events_clear(domain);
	mm_unref(domain->mm);
	mm_unref(domain->physical_mm);
	efi_arenas_clear(domain);
	mm_pinned_unref(domain->memory);
	free(domain->map_cache);
	free(domain->records);
	free(domain);
}

static efi_domain*create_domain(unsigned reserve_order,efi_execution_level execution,efi_handoff_mode handoff,
	bool is_default,uint64_t timeout_ms,const blk_disk_record*disk){
	efi_domain*domain;
	if(sizeof(uintn_t)!=8)EPRET(ENOTSUP);
	efi_execution_level selected;
	virt_engine_kind engine;
	int selected_error=efi_execution_select_handoff(execution,handoff,&selected,&engine);
	if(selected_error)EPRET(selected_error);
	if(handoff==EFI_HANDOFF_VM?reserve_order>AUX_EFI_VM_RAM_ORDER_MAX:reserve_order>=MAX_ORDER)EPRET(EINVAL);
	int prepared=handoff==EFI_HANDOFF_VM?0:efi_map_capture_prepare();
	if(prepared)EPRET(prepared);
	if(!(domain=zalloc(sizeof(*domain))))return NULL;
	domain->refs=1;
	domain->runtime_phase=EFI_DOMAIN_BOOT_SERVICES;
	domain->execution=selected;
	domain->handoff=handoff;
	domain->vm_timeout_ms=timeout_ms?:300000;
	if(disk){
		domain->vm_boot_disk=disk->id;
		domain->vm_boot_generation=disk->generation;
	}
	domain->engine=engine;
	domain->abi_pointer_bytes=sizeof(uintn_t);
	domain->pages=(size_t)1<<reserve_order;
	domain->free_pages=domain->pages;
	domain->memory_generation=1;
	domain->arena_generation=1;
	mutex_init(&domain->lifecycle_lock,"efi-domain-lifecycle");
	mutex_init(&domain->lock,"efi-domain");
	mutex_init(&domain->protocol_lock,"efi-protocols");
	mutex_init(&domain->provider_lock,"efi-providers");
	efi_provider_discovery_init(domain);
	mutex_init(&domain->variable_lock,"efi-variables");
	spinlock_init(&domain->event_lock);
	spinlock_init(&domain->controller_lock);
	domain->controller_wait=(wait_queue)wait_queue_initiator("efi-controllers");
	domain->event_wait=(wait_queue)wait_queue_initiator("efi-events");
	mutex_init(&domain->dispatcher_lock,"efi-dispatcher");
	domain->dispatcher_wait=(wait_queue)wait_queue_initiator("efi-dispatcher-exit");
	/* Claim the contiguous guest RAM before allocating its bookkeeping. */
	if(handoff==EFI_HANDOFF_VM){
		mm_page_range_request request={
			.pages=domain->pages,.minimum=VIRT_USER_START,.maximum=VIRT_USER_END-1,
			.alignment_pages=512,.policy=MM_PAGE_RANGE_FIRST,
		};
		domain->memory=mm_pinned_alloc_range(&request);
		if(!domain->memory)goto fail;
	}
	domain->records=zalloc(domain->pages*sizeof(*domain->records));
	if(!domain->records)goto fail;
	domain->mm=mm_new();
	if(!domain->mm)goto fail;
	domain->physical_mm=mm_new();
	if(!domain->physical_mm)goto fail;
	if(handoff!=EFI_HANDOFF_VM)domain->memory=mm_pinned_alloc(reserve_order);
	if(!domain->memory)goto fail;
	if(efi_domain_map_views(domain,domain->memory,
		EFI_PRIVATE_RAM_ACCESS,EFI_PRIVATE_RAM_ACCESS))goto fail;
	efi_inventory_add(domain);
	spinlock_lock(&registry_lock);
	domain->id=is_default?1:next_id++;
	domain->generation=is_default?++default_generation:1;
	list_obj_add(&domains,&domain->registry);
	domain->registered=true;
	efi_domain_ref(domain);
	spinlock_unlock(&registry_lock);
	return domain;
fail:
	efi_domain_unref(domain);
	EPRET(ENOMEM);
}

efi_domain*efi_domain_create(unsigned reserve_order,efi_execution_level execution){
	return create_domain(reserve_order,execution,EFI_HANDOFF_KEXEC,false,0,NULL);
}

efi_domain*efi_domain_create_handoff(
	unsigned reserve_order,efi_execution_level execution,efi_handoff_mode handoff,uint64_t timeout_ms
){
	if(timeout_ms&&(handoff!=EFI_HANDOFF_VM||timeout_ms>3600000))EPRET(EINVAL);
	return create_domain(reserve_order,execution,handoff,false,timeout_ms,NULL);
}

efi_domain*efi_domain_create_media(unsigned reserve_order,efi_execution_level execution,efi_handoff_mode handoff,uint64_t timeout_ms,const char*boot_disk){
	if(handoff!=EFI_HANDOFF_VM&&(handoff!=EFI_HANDOFF_KEXEC||timeout_ms))EPRET(EINVAL);
	if(!boot_disk||!boot_disk[0]||strchr(boot_disk,'/')||timeout_ms>3600000)EPRET(EINVAL);
	gendisk*disk=blk_disk_get_by_name(boot_disk);
	if(!disk)EPRET(ENODEV);
	blk_disk_record record;
	int error=blk_disk_record_get(disk,&record);
	if(!error&&handoff==EFI_HANDOFF_KEXEC&&!blk_readonly_ram_loop(disk))error=EPERM;
	blk_disk_put(disk);
	if(error)EPRET(error);
	if(record.parent_id)EPRET(EINVAL);
	if(!record.media_present)EPRET(ENOMEDIUM);
	if(!record.read_only)EPRET(EROFS);
	return create_domain(reserve_order,execution,handoff,false,timeout_ms,&record);
}

efi_domain*efi_domain_find_get(uint64_t id){
	efi_domain*found=NULL;
	list*l;
	spinlock_lock(&registry_lock);
	if((l=list_first(domains)))do{
		container_val(domain,l,efi_domain,registry);
		if(domain->id==id){
			found=efi_domain_ref(domain);
			break;
		}
	}while((l=list_next(l)));
	spinlock_unlock(&registry_lock);
	return found;
}

size_t efi_domain_list_get(efi_domain**output,size_t capacity,uint64_t cursor,uint64_t*next){
	list*l;
	size_t count=0,total=0;
	if(!output||!capacity||!next)return 0;
	spinlock_lock(&registry_lock);
	if((l=list_first(domains)))do{
		container_val(domain,l,efi_domain,registry);
		if(domain->id<=cursor)continue;
		total++;
		size_t position=0;
		while(position<count&&output[position]->id<domain->id)position++;
		if(position==capacity)continue;
		if(count==capacity)efi_domain_unref(output[count-1]);
		else count++;
		for(size_t i=count-1;i>position;i--)output[i]=output[i-1];
		output[position]=efi_domain_ref(domain);
	}while((l=list_next(l)));
	*next=total>count?output[count-1]->id:0;
	spinlock_unlock(&registry_lock);
	return count;
}

efi_domain*efi_domain_default_get(void){
	efi_domain*old,*result;
	bool live=false;
	mutex_lock_uninterruptible(&default_lock);
	if(default_domain){
		mutex_lock_uninterruptible(&default_domain->lock);
		live=default_domain->state==EFI_DOMAIN_LIVE;
		mutex_unlock(&default_domain->lock);
	}
	if(live){
		result=efi_domain_ref(default_domain);
		mutex_unlock(&default_lock);
		return result;
	}
	old=default_domain;
	efi_domain*created=create_domain(10,EFI_EXECUTION_AUTO,EFI_HANDOFF_KEXEC,true,0,NULL);
	if(created&&efi_variables_attach_default_store(created)!=EFI_SUCCESS)
		log_warn("cannot attach the persistent EFI variable store");
	default_domain=created;
	result=efi_domain_ref(created);
	mutex_unlock(&default_lock);
	efi_domain_unref(old);
	return result;
}

int efi_domain_destroy(efi_domain*domain){
	int r=0;
	bool removed=false;
	bool stopped=false;
	if(!domain)return EINVAL;
	if(efi_provider_discovery_current(domain))return EBUSY;
	mutex_lock_uninterruptible(&domain->lifecycle_lock);
	bool dispatcher_locked=false;
	mutex_lock_uninterruptible(&domain->lock);
	efi_domain_state previous=domain->state;
	if(domain->state==EFI_DOMAIN_DEAD){
		r=EALREADY;
		goto done;
	}
	spinlock_lock(&domain->event_lock);
	bool callbacks=domain->callback_active!=0;
	spinlock_unlock(&domain->event_lock);
	spinlock_lock(&domain->controller_lock);
	bool controllers=domain->controller_transactions||domain->controller_waiters;
	spinlock_unlock(&domain->controller_lock);
	if(domain->active||callbacks||controllers||domain->provider_calls||domain->attachment_pins){
		r=EBUSY;
		goto done;
	}
	__atomic_store_n(&domain->state,EFI_DOMAIN_DYING,__ATOMIC_RELEASE);
	mutex_unlock(&domain->lock);
	/* Discovery can create a dispatcher: drain it before acquiring the dispatcher's mutex. */
	efi_provider_discovery_stop(domain);
	mutex_lock_uninterruptible(&domain->dispatcher_lock);
	dispatcher_locked=true;
	efi_dispatcher_stop(domain);
	efi_providers_quiesce(domain);
	efi_domain_attachments_clear(domain);
	efi_regions_clear(domain);
	stopped=true;
	mutex_lock_uninterruptible(&domain->lock);
	r=efi_arenas_revoke_locked(domain);
	if(r){
		__atomic_store_n(&domain->state,previous,__ATOMIC_RELEASE);
		goto done;
	}
	/* Revoke primary mappings even when an external mm reference survives. */
	r=efi_domain_unmap_views(domain,domain->memory);
	if(r){
		__atomic_store_n(&domain->state,previous,__ATOMIC_RELEASE);
		goto done;
	}
	efi_inventory_lock();
	memset(domain->records,0,domain->pages*sizeof(*domain->records));
	efi_inventory_unlock();
	domain->free_pages=domain->pages;
	efi_domain_memory_changed_locked(domain,EFI_MEMORY_MAPPING_REVOKED);
	spinlock_lock(&registry_lock);
	if(domain->registered){
		list_obj_strip(&domains,&domain->registry);
		domain->registered=false;
		removed=true;
	}
	spinlock_unlock(&registry_lock);
	__atomic_store_n(&domain->state,EFI_DOMAIN_DEAD,__ATOMIC_RELEASE);
	efi_variables_detach_store(domain);
	efi_variables_clear(domain);
done:
	mutex_unlock(&domain->lock);
	if(!r){
		efi_images_clear(domain);
		efi_providers_clear(domain);
		efi_protocol_notifications_clear(domain);
		efi_events_clear(domain);
	}
	if(removed)efi_domain_unref(domain);
	if(dispatcher_locked)mutex_unlock(&domain->dispatcher_lock);
	mutex_unlock(&domain->lifecycle_lock);
	if(r&&stopped&&previous==EFI_DOMAIN_LIVE){
		(void)efi_provider_discovery_start(domain);
		(void)efi_dispatcher_ensure(domain);
	}
	return r;
}

void efi_domain_begin_abort(efi_domain*domain){
	bool removed=false;
	mutex_lock_uninterruptible(&domain->lock);
	if(domain->state==EFI_DOMAIN_LIVE){
		__atomic_store_n(&domain->state,EFI_DOMAIN_DYING,__ATOMIC_RELEASE);
		spinlock_lock(&registry_lock);
		if(domain->registered){
			list_obj_strip(&domains,&domain->registry);
			domain->registered=false;
			removed=true;
		}
		spinlock_unlock(&registry_lock);
	}
	mutex_unlock(&domain->lock);
	efi_provider_discovery_request_stop(domain);
	wait_queue_wake_all(&domain->event_wait);
	wait_queue_wake_all(&domain->controller_wait);
	if(removed)efi_domain_unref(domain);
}

void efi_domain_record_reset(efi_domain*domain,mm_struct*mm,const uint64_t*args){
	uint8_t data[EFI_DOMAIN_RESET_DATA_MAX]={0};
	size_t size=args&&args[2]>0?MIN((uint64_t)EFI_DOMAIN_RESET_DATA_MAX,args[2]):0;
	if(size&&(!args[3]||!mm||mm_copy_from_user(mm,data,args[3],size)))size=0;
	if(!domain||!args)return;
	mutex_lock_uninterruptible(&domain->lock);
	if(domain->state==EFI_DOMAIN_LIVE){
		domain->reset_requested=true;
		domain->reset_type=(uint32_t)args[0];
		domain->reset_status=args[1];
		domain->reset_data_size=(uint32_t)size;
		if(size)memcpy(domain->reset_data,data,size);
	}
	mutex_unlock(&domain->lock);
}

bool efi_domain_reset_query(efi_domain*domain,uint32_t*type,uint64_t*status,void*data,size_t*size){
	bool requested;
	if(!domain)return false;
	mutex_lock_uninterruptible(&domain->lock);
	requested=domain->reset_requested;
	if(requested){
		if(type)*type=domain->reset_type;
		if(status)*status=domain->reset_status;
		if(size){
			size_t capacity=*size;
			*size=domain->reset_data_size;
			if(data&&capacity>=domain->reset_data_size&&domain->reset_data_size)
				memcpy(data,domain->reset_data,domain->reset_data_size);
		}
	}
	mutex_unlock(&domain->lock);
	return requested;
}

int efi_domain_query(efi_domain*domain,efi_domain_info*info){
	if(!domain||!info)return EINVAL;
	mutex_lock_uninterruptible(&domain->lock);
	*info=(efi_domain_info){
		.id=domain->id,
		.generation=domain->generation,
		.state=domain->state,
		.execution=domain->execution,
		.handoff=domain->handoff,
		.physical_start=mm_pinned_phys(domain->memory),
		.pages=domain->pages,
		.free_pages=domain->free_pages,
		.memory_generation=domain->memory_generation,
		.runtime_phase=__atomic_load_n(&domain->runtime_phase,__ATOMIC_ACQUIRE),
	};
	for(list*l=list_first(domain->arenas);l;l=list_next(l)){
		container_val(arena,l,efi_memory_arena,node);
		info->pages+=arena->pages;
		info->free_pages+=arena->free_pages;
	}
	mutex_unlock(&domain->lock);
	return 0;
}

bool efi_domain_runtime_phase_enter(
	efi_domain*domain,efi_domain_runtime_phase expected,efi_domain_runtime_phase next
){
	if(!domain||expected==next)return false;
	uint32_t wanted=expected;
	return __atomic_compare_exchange_n(
		&domain->runtime_phase,&wanted,next,false,__ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE
	);
}

void efi_domain_runtime_phase_restore(efi_domain*domain,efi_domain_runtime_phase previous){
	if(domain)__atomic_store_n(&domain->runtime_phase,previous,__ATOMIC_RELEASE);
}

mm_struct*efi_domain_mm_get(efi_domain*domain){
	mm_struct*mm=NULL;
	if(!domain)return NULL;
	mutex_lock_uninterruptible(&domain->lock);
	if(domain->state==EFI_DOMAIN_LIVE)mm=mm_ref(domain->mm);
	mutex_unlock(&domain->lock);
	return mm;
}

static void efi_domain_init(void){
	if(sizeof(uintn_t)!=8)return;
	efi_domain*domain=efi_domain_default_get();
	if(!domain)log_warn("cannot create default execution domain: %s",strerror(errno));
	else efi_domain_unref(domain);
}

REGISTER_TASK_INIT(efi_domain_init);
