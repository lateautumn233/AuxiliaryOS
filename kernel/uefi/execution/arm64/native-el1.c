/* SPDX-License-Identifier: LGPL-3.0-or-later */
/*
 * Native EL1 firmware on CPU0.
 *
 * The firmware shares the kernel's exception level. Its first state is the
 * firmware context a loader saves and restores around every firmware call:
 * the Runtime's identity tables and the vectors of an identity-mapped page
 * pair. Loaders switch to their own tables and vectors and back, masking
 * IRQs in between, so service calls and interrupts always arrive at those
 * vectors, which return to the kernel. Nothing else is emulated: the
 * firmware's own system register, TLB and cache maintenance run natively.
 */

#define TAG "efi-native"
#include"el1-private.h"
#include"native-el1.h"
#include"../../domain/memory-region.h"
#include"../../domain/attachment.h"
#include<kernel/core/irq.h>
#include<kernel/mm/cache.h>
#include<kernel/soc/cpu.h>
#include<kernel/task/handoff.h>
#include<reference/esr.h>

#define NATIVE_CPACR_FP (UINT64_C(3)<<20)
#define NATIVE_CPU 0

typedef struct efi_native_domain{
	efi_domain_attachment attachment;
	efi_memory_region*region;
	efi_native_serial*serial;
}efi_native_domain;

static const char native_key;
static spinlock route_lock=spinlock_initiator;
static unsigned native_domains;
#if defined(CONFIG_FULL_SELFTEST)
static efi_native_transition_test_hook transition_test_hook;
static void*transition_test_context;

void efi_native_set_transition_test_hook(
	efi_native_transition_test_hook hook,void*context
){
	transition_test_hook=hook;
	transition_test_context=context;
}

static void transition_test_point(
	bool away,efi_native_transition_phase phase
){
	if(transition_test_hook)
		transition_test_hook(away,phase,transition_test_context);
}
#else
static void transition_test_point(
	bool away,efi_native_transition_phase phase
){
	(void)away;(void)phase;
}
#endif

static uint64_t running_cpus(bool native){
	uint64_t mask=0;
	for(unsigned index=0;index<64;index++){
		cpu*c=cpus_virt_map[index];
		if(c&&c->status==CPU_RUNNING&&(native||index!=NATIVE_CPU))mask|=UINT64_C(1)<<index;
	}
	return mask;
}

/* Firmware keeps IRQs masked on CPU0 for as long as it likes; device
 * interrupts must not wait for it. Per-CPU ones stay: the tick still
 * returns firmware to the kernel whenever it unmasks. */
static int route_interrupts(bool away){
	uint64_t mask;
	unsigned moved=0;
	int error=0;
	transition_test_point(away,EFI_NATIVE_TRANSITION_BEFORE_LOCK);
	spinlock_lock(&route_lock);
	if(away){
		if(native_domains++){spinlock_unlock(&route_lock);return 0;}
		/* The locked test point is an atomic marker only. */
		transition_test_point(true,EFI_NATIVE_TRANSITION_BEFORE_TRANSITION);
		/* Publish the route before making CPU0 exclusive.  New affinity
		 * requests must observe it throughout the transition. */
		mask=running_cpus(false);
		moved=irq_route_all(mask);
		/* Service calls block on host I/O; the woken owner must not wait
		 * for another task's time slice on its CPU. */
		error=sched_cpu_set_exclusive(NATIVE_CPU,true);
		if(error){
			native_domains--;
			(void)irq_route_restore(running_cpus(true));
		}
	}else{
		if(!native_domains){spinlock_unlock(&route_lock);return 0;}
		if(--native_domains){spinlock_unlock(&route_lock);return 0;}
		/* The locked test point is an atomic marker only. */
		transition_test_point(false,EFI_NATIVE_TRANSITION_BEFORE_TRANSITION);
		error=sched_cpu_set_exclusive(NATIVE_CPU,false);
		if(error)native_domains++;
		else moved=irq_route_restore(running_cpus(true));
	}
	/* This point is also nonblocking: the transition is still locked. */
	transition_test_point(away,EFI_NATIVE_TRANSITION_AFTER_TRANSITION_LOCKED);
	spinlock_unlock(&route_lock);
	transition_test_point(away,EFI_NATIVE_TRANSITION_AFTER_TRANSITION);
	if(error)return error;
	log_info("%s CPU%u: %u interrupts rerouted",away?"firmware holds":"firmware released",NATIVE_CPU,moved);
	return 0;
}

static void release(efi_domain_attachment*attachment){
	efi_native_domain*native=container_of(attachment,efi_native_domain,attachment);
	int error;
	efi_native_serial_destroy(native->serial);
	error=route_interrupts(false);
	if(error){
		log_error("firmware release CPU%u failed: %d",NATIVE_CPU,error);
		return;
	}
	free(native);
}

static efi_native_domain*find(efi_domain*domain){
	efi_domain_attachment*attachment=efi_domain_attachment_find(domain,&native_key);
	return attachment?container_of(attachment,efi_native_domain,attachment):NULL;
}

int efi_native_prepare(efi_domain*domain){
	int error=0;
	mutex_lock_uninterruptible(&domain->lifecycle_lock);
	/* DWC3 core and QSCRATCH on Warsaw. Require the published DBG2
	 * aperture and normal MMIO validation for both page ranges. */
	if(domain->warsaw_debug_yield){
		error=efi_configuration_debug_port(domain,0xa600000,0x100000);
		if(!error)error=efi_arm64_cpu_map_device_locked(domain,0xa600000,0xe000);
		if(!error)error=efi_arm64_cpu_map_device_locked(domain,0xa6f8000,0x1000);
		if(error){
			log_error("KDNET DWC3 map failed: %d",error);
			goto done;
		}
	}
	if(find(domain))goto done;
	efi_native_domain*native=zalloc(sizeof(*native));
	if(!native){
		error=ENOMEM;
		goto done;
	}
	/* Contiguous: the code reaches the data page PC-relative. */
	size_t size=(size_t)(efi_native_blob_end-efi_native_blob);
	efi_status status=efi_domain_allocate_region_below(
		domain,efi_bs_code,size,VM_READ|VM_WRITE|VM_EXEC,UINT64_MAX,&native->region
	);
	if(status!=EFI_SUCCESS){
		free(native);
		error=ENOMEM;
		goto done;
	}
	uint8_t*copy=mm_pinned_data(native->region->memory);
	memcpy(copy,efi_native_blob,size);
	cache_inv_ins(copy,EFI_NATIVE_DATA);
	/* Firmware drives the console itself; the host steps aside. */
	if(!(native->serial=efi_native_serial_create(domain))&&errno!=ENOENT){
		error=errno?:ENODEV;
		(void)efi_domain_release_region(domain,native->region);
		free(native);
		goto done;
	}
	if((error=route_interrupts(true))!=0){
		efi_native_serial_destroy(native->serial);
		(void)efi_domain_release_region(domain,native->region);
		free(native);
		goto done;
	}
	native->attachment=(efi_domain_attachment){.key=&native_key,.release=release};
	if(efi_domain_attachment_install(domain,&native->attachment)!=EFI_SUCCESS){
		(void)route_interrupts(false);
		efi_native_serial_destroy(native->serial);
		(void)efi_domain_release_region(domain,native->region);
		free(native);
		error=ECANCELED;
		goto done;
	}
done:
	mutex_unlock(&domain->lifecycle_lock);
	return error;
}

static void load(efi_native_frame*frame,const arm64_native_state*state,uint64_t base){
	memcpy(frame->x,state->x,sizeof(frame->x));
	frame->sp=state->sp_el1;
	frame->sp_el0=state->sp_el0;
	frame->pc=state->pc;
	frame->pstate=state->pstate;
	frame->ttbr0=state->sys[NATIVE_TTBR0];
	frame->ttbr1=state->sys[NATIVE_TTBR1];
	frame->tcr=state->sys[NATIVE_TCR];
	frame->mair=state->sys[NATIVE_MAIR];
	frame->sctlr=state->sys[NATIVE_SCTLR];
	/* Until firmware installs its own, the firmware context's vectors. */
	frame->vbar=state->sys[NATIVE_VBAR]?state->sys[NATIVE_VBAR]:base+EFI_NATIVE_VECTORS;
	frame->tpidr=state->sys[NATIVE_TPIDR1];
	frame->cpacr=NATIVE_CPACR_FP;
	memcpy(frame->q,state->q,sizeof(frame->q));
	frame->fpsr=state->fpsr;
	frame->fpcr=state->fpcr;
}

static void store(arm64_native_state*state,const efi_native_frame*frame){
	memcpy(state->x,frame->x,sizeof(state->x));
	state->sp_el1=frame->sp;
	state->sp_el0=frame->sp_el0;
	state->pc=frame->pc;
	state->pstate=frame->pstate;
	state->sys[NATIVE_TTBR0]=frame->ttbr0;
	state->sys[NATIVE_TTBR1]=frame->ttbr1;
	state->sys[NATIVE_TCR]=frame->tcr;
	state->sys[NATIVE_MAIR]=frame->mair;
	state->sys[NATIVE_SCTLR]=frame->sctlr;
	state->sys[NATIVE_VBAR]=frame->vbar;
	state->sys[NATIVE_TPIDR1]=frame->tpidr;
	memcpy(state->q,frame->q,sizeof(state->q));
	state->fpsr=(uint32_t)frame->fpsr;
	state->fpcr=(uint32_t)frame->fpcr;
}

static virt_exit_reason reason(const efi_native_frame*frame){
	unsigned vector=(unsigned)frame->vector;
	if(vector>=EFI_NATIVE_VECTOR_LOWER)return VIRT_EXIT_FAULT;
	switch(vector&3U){
		case 1:case 2:return VIRT_EXIT_INTERRUPT;
		case 3:return VIRT_EXIT_FAULT;
		default:break;
	}
	switch((frame->esr>>26)&63U){
		/* Service stubs leave with SVC; an HVC would have reached EL2. */
		case ESR_EC_SVC_AARCH64:return VIRT_EXIT_HVC;
		default:return VIRT_EXIT_FAULT;
	}
}

int efi_native_run(efi_execution*image,task*owner,virt_exit*exit){
	efi_el1_thread*thread=image->el1;
	cpu*target=cpus_virt_map[NATIVE_CPU];
	if(cpu_get_current()!=target){
		/* Firmware owns the boot CPU, the one a loader hands over from. */
		int error=task_bind_cpu(owner,NATIVE_CPU);
		return error?error:EAGAIN;
	}
	efi_native_domain*native=find(image->domain);
	if(!native)return ENODEV;
	uint8_t*copy=mm_pinned_data(native->region->memory);
	uint64_t base=mm_pinned_phys(native->region->memory);
	efi_native_frame*frame=(efi_native_frame*)(copy+EFI_NATIVE_DATA);
	load(frame,&thread->state,base);
	efi_native_serial_running(native->serial,true);
	uintn_t flags=irq_save();
	efi_native_enter(base+EFI_NATIVE_ENTRY,frame,frame->ttbr0);
	irq_restore(flags);
	efi_native_serial_running(native->serial,false);
	store(&thread->state,frame);
	*exit=(virt_exit){.reason=reason(frame)};
	exit->arm64.esr=frame->esr;
	exit->arm64.far=frame->far;
	exit->arm64.vector=frame->vector;
	return 0;
}
