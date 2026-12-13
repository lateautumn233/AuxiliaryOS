/* SPDX-License-Identifier: LGPL-3.0-or-later */

#define TAG "kexec-arm64"
#include"handoff-private.h"
#include"psci-entry-private.h"
#include<kernel/mm/arm64-stage1.h>

static bool supported_environment(const kexec_target*target){
	if(arm_read_current_el().EL!=CURR_EL1)return false;
	if(target->level==KEXEC_LEVEL_EL2&&!kexec_arm64_owns_el2())return false;
	if(target->level!=KEXEC_LEVEL_EL1&&target->level!=KEXEC_LEVEL_EL2)return false;
	tcr_data tcr=arm_read_tcr_el1();
	return tcr.r.l.TG0==TCR_TG0_4KB&&tcr.r.l.T0SZ==16;
}

static void identity_table(kexec_arm64_handoff*handoff){
	uint64_t base=mm_pinned_phys(handoff->memory);
	mmu_table*tables=mm_pinned_data(handoff->memory)+KEXEC_ARM64_TABLE_OFFSET;
	virt_addr_desc address={.address=base};
	for(unsigned level=0;level<3;level++){
		table_desc*entry=&tables[level].entry[virt_level_index(address,level)];
		entry->valid=true;
		entry->type=TABLE_DESC_TABLE;
		entry->page=ADDR_TO_PAGE(base+KEXEC_ARM64_TABLE_OFFSET+(level+1)*PAGE_SIZE);
	}
	for(unsigned offset=0;offset<KEXEC_ARM64_MEMORY_SIZE;offset+=PAGE_SIZE){
		address.address=base+offset;
		table_desc*entry=&tables[3].entry[virt_level_index(address,3)];
		bool execute=offset==0||offset==KEXEC_ARM64_VECTOR_OFFSET;
		entry->valid=true;
		entry->type=TABLE_DESC_BLOCK_L3;
		entry->block.page=ADDR_TO_PAGE(base+offset);
		entry->block.mair_index=MAIR_INDEX_DEFAULT;
		entry->block.accessible=true;
		entry->block.shareable=true;
		entry->block.shareable_inner=true;
		entry->block.unwritable=execute;
		entry->block.priv_noexec=!execute;
		entry->block.unpriv_noexec=true;
	}
}

static void physical_vectors(kexec_arm64_handoff*handoff){
	uint32_t*vectors=mm_pinned_data(handoff->memory)+KEXEC_ARM64_VECTOR_OFFSET;
	/* A temporary physical VBAR must not branch into the discarded host.
	 * Each unexpected vector parks locally until the new OS replaces VBAR. */
	for(unsigned slot=0;slot<16;slot++){
		uint32_t*entry=vectors+slot*32;
		entry[0]=UINT32_C(0xd503205f); /* wfe */
		entry[1]=UINT32_C(0x17ffffff); /* b .-4 */
	}
}

int kexec_arm64_prepare(kexec_plan*plan,kexec_arm64_handoff**out){
	if(!plan||!out)return EINVAL;
	*out=NULL;
	const kexec_target*target=kexec_plan_target(plan);
	if(!supported_environment(target))return ENOTSUP;
	size_t count=0,size=kexec_arm64_trampoline_end-kexec_arm64_trampoline_start;
	const kexec_move*moves=kexec_plan_moves(plan,&count);
	if(!moves||count>KEXEC_SEGMENT_LIMIT||!size||size>PAGE_SIZE)return EINVAL;
	kexec_arm64_handoff*handoff=zalloc(sizeof(*handoff));
	if(!handoff)return ENOMEM;
	handoff->plan=plan;
	if(target->level==KEXEC_LEVEL_EL2){
		kexec_arm64_mmu disabled={0};
		int error=kexec_arm64_el2_format(&disabled,false,&handoff->el2);
		if(error){
			free(handoff);
			return error;
		}
	}
	handoff->memory=kexec_plan_control_alloc(plan,KEXEC_ARM64_ORDER);
	if(!handoff->memory){
		int error=errno?:ENOMEM;
		kexec_arm64_release(handoff);
		return error;
	}
	if(mm_pinned_phys(handoff->memory)%KEXEC_ARM64_MEMORY_SIZE){
		kexec_arm64_release(handoff);
		return EFAULT;
	}
	if(target->level==KEXEC_LEVEL_EL2)handoff->el2.vbar=mm_pinned_phys(handoff->memory)+KEXEC_ARM64_VECTOR_OFFSET;
	kexec_arm64_control*control=mm_pinned_data(handoff->memory)+KEXEC_ARM64_DATA_OFFSET;
	control->target=*target;
	control->move_count=count;
	memcpy(control->moves,moves,count*sizeof(*moves));
	memcpy(mm_pinned_data(handoff->memory),kexec_arm64_trampoline_start,size);
	identity_table(handoff);
	physical_vectors(handoff);
	cache_inv_ins(mm_pinned_data(handoff->memory),PAGE_SIZE);
	cache_inv_ins(mm_pinned_data(handoff->memory)+KEXEC_ARM64_VECTOR_OFFSET,PAGE_SIZE);
	cache_wb_data(mm_pinned_data(handoff->memory),KEXEC_ARM64_MEMORY_SIZE);
	int error=kexec_arm64_psci_prepare(handoff);
	if(error){
		kexec_arm64_release(handoff);
		return error;
	}
	*out=handoff;
	return 0;
}

void kexec_arm64_release(kexec_arm64_handoff*handoff){
	if(!handoff)return;
	mm_pinned_unref(handoff->memory);
	mm_pinned_unref(handoff->psci);
	free(handoff);
}

mm_pinned_region*kexec_arm64_memory(kexec_arm64_handoff*handoff){
	return handoff?handoff->memory:NULL;
}

mm_pinned_region*kexec_arm64_psci_memory(kexec_arm64_handoff*handoff){
	return handoff?handoff->psci:NULL;
}

int kexec_arm64_set_mmu(kexec_arm64_handoff*handoff,const kexec_arm64_mmu*mmu){
	if(!handoff||!mmu)return EINVAL;
	if(kexec_plan_get_state(handoff->plan)!=KEXEC_PLAN_READY)return EBUSY;
	if(mmu->apply&&kexec_plan_target(handoff->plan)->kind!=KEXEC_ENTRY_ARM64_CONTINUATION)return EINVAL;
	if(kexec_plan_target(handoff->plan)->translated&&(!mmu->apply||!(mmu->sctlr&KEXEC_ARM64_SCTLR_MMU_ENABLE)))return EINVAL;
	if(kexec_plan_target(handoff->plan)->level==KEXEC_LEVEL_EL2){
		uint64_t features;
		__asm__ volatile("mrs %0,id_aa64mmfr1_el1":"=r"(features));
		bool vhe=!!((features>>8)&15);
		kexec_arm64_el2_registers next;
		int error=kexec_arm64_el2_select(handoff->plan,mmu,vhe,&next);
		if(!error)error=kexec_arm64_el2_validate(handoff,mmu,&next);
		if(error)return error;
		if(!next.vbar)next.vbar=mm_pinned_phys(handoff->memory)+KEXEC_ARM64_VECTOR_OFFSET;
		handoff->el2=next;
	}
	handoff->mmu=*mmu;
	/* The firmware's vectors do not survive the handoff: a loader that kept
	 * them (VBAR still zero) would spin on the first exception. */
	if(!handoff->mmu.vbar)handoff->mmu.vbar=mm_pinned_phys(handoff->memory)+KEXEC_ARM64_VECTOR_OFFSET;
	return 0;
}

int kexec_arm64_set_banks(kexec_arm64_handoff*handoff,const kexec_arm64_mmu*el1,const kexec_arm64_el2_registers*el2){
	if(!handoff||!handoff->plan||!handoff->memory||!el1||!el2)return EINVAL;
	if(kexec_plan_get_state(handoff->plan)!=KEXEC_PLAN_READY)return EBUSY;
	const kexec_target*target=kexec_plan_target(handoff->plan);
	if(target->level!=KEXEC_LEVEL_EL2||target->kind!=KEXEC_ENTRY_ARM64_CONTINUATION||!el1->apply)return EINVAL;
	/* Only regimes whose routing and entry format this backend implements
	 * may cross the last irreversible boundary. Do not retain old VM traps. */
	uint64_t supported=KEXEC_ARM64_HCR_RW|KEXEC_ARM64_HCR_E2H|KEXEC_ARM64_HCR_TGE;
	if((el2->hcr&~supported)||!(el2->hcr&KEXEC_ARM64_HCR_RW))return ENOTSUP;
	bool vhe=!!(el2->hcr&KEXEC_ARM64_HCR_E2H);
	if(vhe&&!(el2->hcr&KEXEC_ARM64_HCR_TGE))return ENOTSUP;
	if(!vhe&&el2->ttbr1)return EINVAL;
	if(vhe){
		uint64_t features;
		__asm__ volatile("mrs %0,id_aa64mmfr1_el1":"=r"(features));
		if(!((features>>8)&15))return ENOTSUP;
	}
	if((el1->vbar|el2->vbar)&UINT64_C(0x7ff))return EINVAL;
	if(target->translated&&!(el2->sctlr&KEXEC_ARM64_SCTLR_MMU_ENABLE))return EINVAL;
	arm64_stage1_state lower;
	arm64_stage1_init(&lower);
	int error=arm64_stage1_register_write(&lower,ARM64_STAGE1_SCTLR,el1->sctlr);
	if(!error&&(el1->sctlr&KEXEC_ARM64_SCTLR_MMU_ENABLE))error=arm64_stage1_register_write(&lower,ARM64_STAGE1_TCR,el1->tcr);
	arm64_stage1_state upper;
	arm64_stage1_init(&upper);
	if(!vhe)upper.regime=ARM64_STAGE1_REGIME_EL2;
	if(!error)error=arm64_stage1_register_write(&upper,ARM64_STAGE1_SCTLR,el2->sctlr);
	if(!error)error=kexec_arm64_el2_validate(handoff,el1,el2);
	if(error)return error;
	handoff->mmu=*el1;
	handoff->el2=*el2;
	return 0;
}

noreturn void kexec_arm64_enter(kexec_arm64_handoff*handoff){
	PANIC_IF(!handoff||!handoff->memory,"physical handoff without retained control memory");
	kexec_plan*plan=handoff->plan;
	PANIC_IF(kexec_plan_get_state(plan)!=KEXEC_PLAN_COMMITTED,"physical handoff before machine commit");
	PANIC_IF(!supported_environment(kexec_plan_target(plan)),"physical handoff environment changed after preparation");
	kexec_arm64_control*control=mm_pinned_data(handoff->memory)+KEXEC_ARM64_DATA_OFFSET;
	control->target=*kexec_plan_target(plan);
	control->mmu=handoff->mmu;
	control->el2=handoff->el2;
	control->psci=handoff->psci_bsp;
	if(!control->mmu.apply){
		control->mmu.sctlr=KEXEC_ARM64_SCTLR_MMU_OFF;
		__asm__ volatile("mrs %0,mair_el1":"=r"(control->mmu.mair));
	}
	/* The last word before the machine changes hands. */
	log_info("entering EL%u at %#llx",(unsigned)control->target.level,
		(unsigned long long)(control->target.translated?control->target.physical_pc:control->target.pc));
	log_verb(
		"entry pc %#llx sp %#llx sctlr %#llx ttbr0 %#llx tcr %#llx vbar %#llx, %zu retained resources, %zu staged segments",
		(unsigned long long)control->target.pc,(unsigned long long)control->target.sp,
		(unsigned long long)control->mmu.sctlr,(unsigned long long)control->mmu.ttbr0,
		(unsigned long long)control->mmu.tcr,(unsigned long long)control->mmu.vbar,plan->resource_count,plan->segment_count
	);
	/* Other CPUs and DMA have stopped before commit. Clean retained and staged
	 * data to PoC while virtual access and its normal cache attributes remain. */
	for(size_t i=0;i<plan->resource_count;i++){
		kexec_resource*r=plan->resources+i;
		cache_wb_data(mm_pinned_data(r->memory)+r->offset,r->size);
	}
	for(size_t i=0;i<plan->segment_count;i++){
		kexec_staged_segment*s=plan->segments+i;
		cache_wb_data(mm_pinned_data(s->memory),s->size);
	}
	cache_wb_data(mm_pinned_data(handoff->memory),KEXEC_ARM64_MEMORY_SIZE);
	uint64_t base=mm_pinned_phys(handoff->memory);
	kexec_arm64_install(base+KEXEC_ARM64_TABLE_OFFSET,base,base+KEXEC_ARM64_DATA_OFFSET);
}
