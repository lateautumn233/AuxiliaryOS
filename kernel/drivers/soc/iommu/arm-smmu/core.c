#define TAG "arm-smmu"
#include"arm-smmu.h"
#include<stdio.h>
#include<kernel/mm/memory.h>
#include<kernel/mm/fault.h>
#include<kernel/mm/tlb.h>
#include<kernel/mm/unusable.h>

unsigned smmu_size_bits(unsigned value){
	static const uint8_t bits[]={32,36,40,42,44,48,52};
	return value<ARRAY_SIZE(bits)?bits[value]:48U;
}

unsigned smmu_limit_iova_bits(unsigned bits,bool three_level){
	return MIN(bits,three_level?39U:48U);
}

uint32_t smmu_fault_status(uint32_t fsr){
	return fsr&SMMU_FSR_FAULT;
}

int smmu_check(arm_smmu_hw*hw,uint32_t offset,size_t bytes){
	if(unlikely(!hw||!hw->base||offset>hw->size||bytes>hw->size-offset))return ERANGE;
	return 0;
}

uint32_t smmu_read(arm_smmu_hw*hw,uint32_t offset){
#ifdef CONFIG_FULL_SELFTEST
	if(hw->test_mmio)return hw->test_mmio->read(hw->test_data,offset);
#endif
	return mmio_read32(hw->base+offset);
}

void smmu_write(arm_smmu_hw*hw,uint32_t offset,uint32_t value){
#ifdef CONFIG_FULL_SELFTEST
	if(hw->test_mmio){
		hw->test_mmio->write(hw->test_data,offset,value,sizeof(value));
		return;
	}
#endif
	mmio_write32(hw->base+offset,value);
}

int smmu_write_checked(arm_smmu_hw*hw,uint32_t offset,uint32_t value,uint32_t mask){
	smmu_write(hw,offset,value);
	return (smmu_read(hw,offset)&mask)==(value&mask)?0:EIO;
}

/*
 * CLIENTPD does not close the port, it lets every client bypass translation.
 * Closed is the opposite: only a programmed route passes, the rest faults.
 * With skip_init the previous owner's choice of CLIENTPD stays.
 */
int smmu_fail_closed(arm_smmu_hw*hw){
	uint32_t scr0,mask=SMMU_SCR0_USFCFG;
	if(!hw)return EINVAL;
	scr0=smmu_read(hw,SMMU_GR0_SCR0)|SMMU_SCR0_USFCFG;
	if(!hw->skip_init){
		scr0&=~SMMU_SCR0_CLIENTPD;
		mask|=SMMU_SCR0_CLIENTPD;
	}
	return smmu_write_checked(hw,SMMU_GR0_SCR0,scr0,mask);
}

void smmu_mark_failed(arm_smmu_hw*hw){
	if(!hw)return;
	hw->failed=true;
	(void)smmu_fail_closed(hw);
	hw->configured=false;
}

uint32_t smmu_gr1_base(arm_smmu_hw*hw){
	return BIT(hw->pgshift);
}

uint32_t smmu_context_base(arm_smmu_hw*hw,unsigned context){
	return (uint32_t)((hw->numpage+context)<<hw->pgshift);
}

static void smmu_writeq(arm_smmu_hw*hw,uint32_t offset,uint64_t value){
#ifdef CONFIG_FULL_SELFTEST
	if(hw->test_mmio){
		hw->test_mmio->write(hw->test_data,offset,value,sizeof(value));
		return;
	}
#endif
	mmio_write64(hw->base+offset,value);
}

static uint32_t smmu_s2cr_shareability(const arm_smmu_hw *hw)
{
	return hw->profile->s2cr_shcfg ? SMMU_S2CR_SHCFG_NSH : 0;
}

int smmu_write_default_s2cr(arm_smmu_hw *hw, unsigned int index, bool valid)
{
	uint32_t value = SMMU_S2CR_TYPE_BYPASS | smmu_s2cr_shareability(hw);
	uint32_t mask = SMMU_S2CR_TYPE_MASK | (hw->extended_ids ? SMMU_S2CR_EXIDVALID : 0);

	/* CBNDX only exists in the translation format, a bypass has an optional VMID there. */
	if (hw->qcom_bypass_quirk) {
		value = hw->bypass_context_bank | smmu_s2cr_shareability(hw);
		mask |= SMMU_S2CR_CBNDX_MASK;
	}
	if (hw->extended_ids && valid)
		value |= SMMU_S2CR_EXIDVALID;
	return smmu_write_checked(hw, SMMU_GR0_S2CR(index), value, mask);
}

int smmu_write_bypass(arm_smmu_hw *hw, unsigned int index)
{
	return smmu_write_default_s2cr(hw, index, false);
}

int smmu_write_fault(arm_smmu_hw *hw, unsigned int index)
{
	uint32_t value = SMMU_S2CR_TYPE_FAULT | smmu_s2cr_shareability(hw);

	/* Qualcomm firmware ignores a literal FAULT write on this quirk path. */
	if (hw->qcom_bypass_quirk)
		value = SMMU_S2CR_TYPE_BYPASS | SMMU_S2CR_CBNDX_MASK |
			smmu_s2cr_shareability(hw);
	smmu_write(hw, SMMU_GR0_S2CR(index), value);
	/* Every other field is reserved in the fault format. */
	return (smmu_read(hw, SMMU_GR0_S2CR(index)) & SMMU_S2CR_TYPE_MASK) == SMMU_S2CR_TYPE_FAULT ? 0 : EIO;
}

int smmu_write_smr(arm_smmu_hw *hw, unsigned int index,
		    uint16_t sid, uint16_t mask, bool valid)
{
	uint32_t value = ((uint32_t)mask << 16) | sid;
	uint32_t compare = ((uint32_t)hw->smr_mask_mask << 16) | hw->streamid_mask;

	if (!hw->extended_ids && valid)
		value |= SMMU_SMR_VALID;
	if (!hw->extended_ids)
		compare |= SMMU_SMR_VALID;
	return smmu_write_checked(hw, SMMU_GR0_SMR(index), value, compare);
}

static void smmu_mmu500_reset(arm_smmu_hw*hw){
	uint32_t acr,major;
	if (hw->profile->qsmmuv500) {
		acr = smmu_read(hw, SMMU_GR0_ACR);
		smmu_write(hw, SMMU_GR0_ACR, acr & ~SMMU_MMU500_ACR_CACHE_LOCK);
		return;
	}
	if(!hw->profile->mmu500)return;
	major=(smmu_read(hw,SMMU_GR0_ID7)>>4)&0xfU;
	acr=smmu_read(hw,SMMU_GR0_ACR);
	if(major>=2U)acr&=~SMMU_MMU500_ACR_CACHE_LOCK;
	acr|=SMMU_MMU500_ACR_SMTNMB_TLBEN|SMMU_MMU500_ACR_S2CRB_TLBEN;
	smmu_write(hw,SMMU_GR0_ACR,acr);
}

static bool smmu_is_adreno(arm_smmu_hw*hw){
	fdt tree;
	if(unlikely(!hw||!hw->dev))return false;
	if(of_is_compatible(&hw->dev->of,"qcom,adreno-smmu"))return true;
	tree=of_node_get_fdt(&hw->dev->of);
	return tree&&
		fdt_getprop(tree,hw->dev->of.node,"qcom,dynamic",NULL)&&
		fdt_getprop(tree,hw->dev->of.node,"attach-impl-defs",NULL);
}

int smmu_qcom_bypass_probe_result(
	arm_smmu_hw*hw,unsigned index,uint32_t saved_s2cr,uint32_t value
){
	unsigned bypass_context;
	uint32_t gr1,cb;
	int r=0;
	if(!hw||!hw->profile||!hw->profile->qcom||
		index>=MIN(hw->num_mapping_groups,128U))return EINVAL;
	if(smmu_check(hw,SMMU_GR0_S2CR(index),sizeof(uint32_t)))return ERANGE;
	if((value&SMMU_S2CR_TYPE_MASK)==SMMU_S2CR_TYPE_BYPASS){
		smmu_write(hw,SMMU_GR0_S2CR(index),saved_s2cr);
		return 0;
	}
	if(hw->num_context_banks<=hw->num_s2_context_banks+1U){
		r=ENOSPC;
		goto restore;
	}
	bypass_context=hw->num_context_banks-1U;
	gr1=smmu_gr1_base(hw);
	cb=smmu_context_base(hw,bypass_context);
	if(smmu_check(hw,cb+SMMU_CB_SCTLR,sizeof(uint32_t))||
		smmu_check(hw,gr1+SMMU_GR1_CBAR(bypass_context),sizeof(uint32_t))){
		r=ERANGE;
		goto restore;
	}
	hw->qcom_bypass_quirk=true;
	hw->bypass_context_bank=(uint8_t)bypass_context;
	if(hw->num_mapping_groups>128U)hw->num_mapping_groups=128U;
	if(smmu_write_checked(hw,cb+SMMU_CB_SCTLR,0,UINT32_MAX) ||
		smmu_write_checked(hw,gr1+SMMU_GR1_CBAR(bypass_context),
			SMMU_CBAR_TYPE_S1_TRANS_S2_BYPASS,SMMU_CBAR_TYPE_MASK)){
		r=EIO;
		goto restore;
	}
	hw->context_owned[hw->bypass_context_bank]=true;
	__atomic_store_n(&hw->context_programmed[hw->bypass_context_bank],true,__ATOMIC_RELEASE);
	if(smmu_write_default_s2cr(hw,index,false)){
		r=EIO;
		goto restore;
	}
	dev_debug(hw->dev,"firmware S2CR bypass quirk enabled on context bank %u",
		hw->bypass_context_bank);
	return 0;

	restore:
	smmu_write(hw,SMMU_GR0_S2CR(index),saved_s2cr);
	if(smmu_read(hw,SMMU_GR0_S2CR(index))!=saved_s2cr&&!r)
		r=EIO;
	return r;
}

int smmu_qcom_configure_bypass(arm_smmu_hw*hw){
	uint32_t index=UINT32_MAX,value,saved_s2cr=0;
	unsigned groups;
	bool extended;
	if(!hw||!hw->profile)return EINVAL;
	if(!hw->profile->qcom||!hw->stream_match)return 0;
	groups=MIN(hw->num_mapping_groups,128U);
	extended=hw->extended_ids&&
		(smmu_read(hw,SMMU_GR0_SCR0)&SMMU_SCR0_EXIDENABLE);
	/* Firmware may turn the probe into FAULT; never use a live match. */
	for(unsigned candidate=groups;candidate;candidate--){
		uint32_t slot=candidate-1U;
		uint32_t smr,s2cr;
		bool valid;
		if(smmu_check(hw,SMMU_GR0_SMR(slot),sizeof(uint32_t))||
			smmu_check(hw,SMMU_GR0_S2CR(slot),sizeof(uint32_t)))return ERANGE;
		smr=smmu_read(hw,SMMU_GR0_SMR(slot));
		s2cr=smmu_read(hw,SMMU_GR0_S2CR(slot));
		valid=extended?(s2cr&SMMU_S2CR_EXIDVALID)!=0:(smr&SMMU_SMR_VALID)!=0;
		if(valid)continue;
		index=slot;
		saved_s2cr=s2cr;
		break;
	}
	if(index==UINT32_MAX){
		dev_warn(hw->dev,"no unused stream group for firmware bypass probe");
		return EBUSY;
	}
	/* The firmware quirk is detected by observing this write's result. */
	smmu_write(hw,SMMU_GR0_S2CR(index),SMMU_S2CR_TYPE_BYPASS|
		smmu_s2cr_shareability(hw)|SMMU_S2CR_CBNDX_MASK);
	value=smmu_read(hw,SMMU_GR0_S2CR(index));
	return smmu_qcom_bypass_probe_result(hw,index,saved_s2cr,value);
}

int smmu_apply_impl_reset(arm_smmu_hw*hw){
	int r;
	smmu_mmu500_reset(hw);
	if(!hw->profile->sdm845)return 0;
	r=qcom_scm_qsmmu500_wait_safe_toggle(false);
	if(r==EPROBE_DEFER)return r;
	if(r){
		dev_error(hw->dev,"failed to disable MMU-500 wait-for-safe: %s",strerror(r));
		return r;
	}
	dev_verbose(hw->dev,"MMU-500 wait-for-safe disabled");
	return 0;
}

static int smmu_tlb_sync(arm_smmu_hw*hw,uint32_t sync,uint32_t status){
	smmu_write(hw,sync,0);
	for(unsigned timeout=0;timeout<1000000U;timeout++){
		if(!(smmu_read(hw,status)&SMMU_TLB_ACTIVE))return 0;
		cpu_relax();
	}
	smmu_fault_check_global(hw,"TLB sync timeout",false);
	return ETIMEDOUT;
}

void smmu_global_invalidate(arm_smmu_hw *hw)
{
	smmu_write(hw,SMMU_GR0_TLBIALLH,0);
	smmu_write(hw,SMMU_GR0_TLBIALLNSNH,0);
}

int smmu_global_sync(arm_smmu_hw *hw)
{
	return smmu_tlb_sync(hw,SMMU_GR0_TLBGSYNC,SMMU_GR0_TLBGSTATUS);
}

int smmu_global_flush(arm_smmu_hw *hw)
{
	smmu_global_invalidate(hw);
	return smmu_global_sync(hw);
}

static int smmu_context_invalidate(arm_smmu_hw*hw,unsigned context,uint16_t asid)
{
	uint32_t base=smmu_context_base(hw,context);
	smmu_write(hw,base+SMMU_CB_TLBIASID,asid);
	return smmu_tlb_sync(hw,base+SMMU_CB_TLBSYNC,base+SMMU_CB_TLBSTATUS);
}

/* Caller holds the hardware mutex. */
int smmu_context_flush(arm_smmu_domain *domain)
{
	arm_smmu_hw*hw=domain->hw;
	if(!domain->attach_refs)return 0;
	return smmu_context_invalidate(hw,domain->context_bank,domain->asid);
}

void smmu_flush_all(iommu_domain*core){
	arm_smmu_domain*domain=core?core->private:NULL;
	arm_smmu_hw *hw;

	if (!domain || domain->core.dma_direct)
		return;
	hw = domain->hw;
	if (!hw)
		return;
	if (smmu_lock(hw))
		return;
	(void)smmu_context_flush(domain);
	mutex_unlock(&hw->lock);
}

int smmu_lock(arm_smmu_hw*hw){
	int r;
	do{
		r=mutex_lock(&hw->lock);
	}while(r==EINTR);
	return r;
}

bool smmu_consumer_dma_direct(device*consumer){
	fdt tree;
	if(unlikely(!consumer||(tree=of_node_get_fdt(&consumer->of))==NULL))return false;
	return of_is_compatible(&consumer->of,"qcom,sde-kms")||
		fdt_getprop(tree,consumer->of.node,"qcom,smmu-s1-bypass",NULL)!=NULL||
		fdt_getprop(tree,consumer->of.node,"qcom,iommu-s1-bypass",NULL)!=NULL;
}

static bool smmu_consumer_private_domain(device*consumer){
	if(unlikely(!consumer))return false;
	if(consumer->dma_requester_valid)return true;
	if(consumer->driver&&consumer->driver->features.private_iommu)return true;
	return of_is_compatible(&consumer->of,"qcom,smmu_sde_unsec")||
		of_is_compatible(&consumer->of,"qcom,smmu_sde_sec")||
		of_is_compatible(&consumer->of,"qcom,ipa-smmu-ap-cb")||
		of_is_compatible(&consumer->of,"qcom,ipa-smmu-wlan-cb")||
		of_is_compatible(&consumer->of,"qcom,ipa-smmu-uc-cb");
}

/*
 * Whether every firmware stream that translates through context is one of
 * the consumer's own (and there is one). After a kexec handover the
 * previous system's GPU context is left on in bank 0; when only the GPU's
 * streams use it, it is the GPU's to take back, not a hypervisor's or a
 * secure world's, which route other streams there.
 */
static bool smmu_context_only_consumer(arm_smmu_hw*hw,unsigned context,const iommu_fwspec*specs,unsigned count){
	bool any=false;
	if(!hw->streams||!specs||!count)return false;
	for(unsigned slot=0;slot<hw->num_mapping_groups;slot++){
		const arm_smmu_stream*stream=&hw->streams[slot];
		bool mine=false;
		if(!stream->valid||!stream->firmware||(stream->saved_s2cr&SMMU_S2CR_TYPE_MASK)||
			stream->context_bank!=context)continue;
		for(unsigned i=0;i<count&&!mine;i++){
			uint32_t mask=specs[i].args_count>1U?specs[i].args[1]:0;
			mine=specs[i].args_count&&stream->id==(specs[i].args[0]&~mask)&&stream->mask==mask;
		}
		if(!mine)return false;
		any=true;
	}
	return any;
}

/*
 * reclaim: bank first may be taken although the firmware's streams hold it
 * and left it on (smmu_context_only_consumer()); a bank another domain of
 * this kernel owns is never taken.
 */
static int smmu_allocate_context(arm_smmu_hw*hw,unsigned first,unsigned count,unsigned*out,bool reclaim){
	unsigned context;
	if(unlikely(!hw||!out))return EINVAL;
	if(first>=hw->num_context_banks)return ENOSPC;
	count=MIN(count,hw->num_context_banks-first);
	for(context=first;context<first+count;context++){
		uint32_t base;
		bool firmware_held=context<SMMU_MAX_CONTEXTS&&(hw->context_firmware[context/32U]&BIT(context%32U));
		if(hw->context_owned[context]&&!(reclaim&&context==first&&firmware_held))continue;
		base=smmu_context_base(hw,context);
		if(hw->skip_init&&(smmu_read(hw,base+SMMU_CB_SCTLR)&SMMU_SCTLR_M)&&!(reclaim&&context==first&&firmware_held))continue;
		hw->context_owned[context]=true;
		*out=context;
		return 0;
	}
	return ENOSPC;
}

static bool smmu_adreno_gpu(device*consumer){
	return consumer&&(of_is_compatible(&consumer->of,"qcom,adreno")||
		of_is_compatible(&consumer->of,"qcom,kgsl-3d0"));
}

iommu_domain*smmu_domain_alloc(iommu_provider*provider,device*consumer,const iommu_fwspec*specs,unsigned int spec_count){
	arm_smmu_hw*hw=provider?provider->private:NULL;
	arm_smmu_domain*domain;
	unsigned context_bank,iova_bits,first,count;
	bool direct,shared,gpu;
	int r;
	if(unlikely(!hw))EPRET(EINVAL);
	if(unlikely((r=smmu_lock(hw))!=0))EPRET(r);
	if(hw->failed){
		mutex_unlock(&hw->lock);
		EPRET(EIO);
	}
	direct=smmu_consumer_dma_direct(consumer);
	/* Requesters with the same translated stream cannot be isolated. */
	if(!direct&&consumer&&consumer->dma_requester_valid&&
		!(consumer->driver&&consumer->driver->features.private_iommu)){
		domain=NULL;
		for(arm_smmu_attachment*a=hw->attachments;a;a=a->next){
			if(!a->domain||!a->consumer->dma_requester_valid||a->domain->dma_direct||
				(a->consumer->driver&&a->consumer->driver->features.private_iommu))continue;
			for(unsigned int i=0;i<spec_count;i++)
				for(unsigned int j=0;j<a->count;j++){
				arm_smmu_stream*stream=&hw->streams[a->slots[j]];
				uint32_t mask=specs[i].args_count>1U?specs[i].args[1]:0;
				if(!specs[i].args_count||stream->id!=(specs[i].args[0]&~mask)||
					stream->mask!=mask)continue;
				if(domain&&domain!=a->domain->private){
					mutex_unlock(&hw->lock);
					EPRET(EBUSY);
				}
				domain=a->domain->private;
			}
		}
		if(domain){
			if(domain->allocation_refs==UINT_MAX){
				mutex_unlock(&hw->lock);
				EPRET(EOVERFLOW);
			}
			domain->allocation_refs++;
			mutex_unlock(&hw->lock);
			return &domain->core;
		}
	}
	shared=!direct&&!smmu_consumer_private_domain(consumer)&&!smmu_qcom_private_context(hw,consumer);
	first=hw->num_s2_context_banks,count=hw->num_context_banks;
	gpu=smmu_is_adreno(hw)&&smmu_adreno_gpu(consumer);
	if(gpu)first=0,count=1;
	else if(smmu_is_adreno(hw))first=MAX(first,1U);
	if(shared&&(domain=hw->shared_domain)){
		domain->allocation_refs++;
		mutex_unlock(&hw->lock);
		return &domain->core;
	}
	if(unlikely(!(domain=zalloc(sizeof(*domain))))){
		mutex_unlock(&hw->lock);
		EPRET(ENOMEM);
	}
	domain->hw=hw;
	domain->allocation_refs=1;
	domain->core.private=domain;
	domain->core.aperture_start=0;
	domain->core.aperture_end=UINT64_MAX;
	domain->core.dma_direct=direct;
	domain->shared=shared;
	bool reclaim=gpu&&hw->skip_init&&smmu_context_only_consumer(hw,0,specs,spec_count);
	if((r=smmu_allocate_context(hw,first,count,&context_bank,reclaim))!=0){
		free(domain);
		mutex_unlock(&hw->lock);
		EPRET(r);
	}
	if(reclaim&&context_bank<SMMU_MAX_CONTEXTS&&
		(hw->context_firmware[context_bank/32U]&BIT(context_bank%32U))){
		/* the GPU's now: its faults and interrupt are this kernel's */
		hw->context_firmware[context_bank/32U]&=~BIT(context_bank%32U);
		domain->reclaimed=true;
		if(hw->dev)dev_info(hw->dev,"the GPU takes back context bank %u, left on by the previous system",context_bank);
	}
	domain->context_bank=(uint8_t)context_bank;
	domain->owns_context=true;
	domain->asid=(uint16_t)(domain->context_bank+1U);
	iova_bits=hw->iova_bits;
	if((r=arm_lpae_pgtable_init(&domain->table,hw->dev,iova_bits,hw->pa_mask))!=0){
		hw->context_owned[domain->context_bank]=false;
		/* nothing was programmed yet: the previous system's bank is as it was */
		if(domain->reclaimed)hw->context_firmware[domain->context_bank/32U]|=BIT(domain->context_bank%32U);
		free(domain);
		mutex_unlock(&hw->lock);
		EPRET(r);
	}
	if(!direct){
		domain->core.aperture_end=BIT(iova_bits)-1U;
		if(shared)hw->shared_domain=domain;
	}
	mutex_unlock(&hw->lock);
	return &domain->core;
}

void smmu_domain_free(iommu_domain*core){
	arm_smmu_domain*domain=core?core->private:NULL;
	arm_smmu_hw*hw;
	int r;
	if(!domain||(hw=domain->hw)==NULL)return;
	if(unlikely((r=smmu_lock(hw))!=0))return;
	if(domain->allocation_refs>1){
		domain->allocation_refs--;
		mutex_unlock(&hw->lock);
		return;
	}
	if (domain->attach_refs || domain->unmap_done || smmu_remap_recover(domain)) {
		mutex_unlock(&hw->lock);
		return;
	}
	smmu_release_context_irq(hw,domain->context_bank);
	/*
	 * A bank taken back from the previous system walks this domain's tables
	 * (or still the old ones if attach never got that far): switch it off
	 * before they go. The firmware mark stays cleared, the previous
	 * system's mapping is gone, so the bank is a plain free one again.
	 */
	if(domain->owns_context){
		r=smmu_write_checked(hw,
			smmu_context_base(hw,domain->context_bank)+SMMU_CB_SCTLR,0,UINT32_MAX);
		if(!r)r=smmu_global_flush(hw);
		if(r){
			smmu_mark_failed(hw);
			mutex_unlock(&hw->lock);
			return;
		}
		hw->context_owned[domain->context_bank]=false;
	}
	if(hw->shared_domain==domain)hw->shared_domain=NULL;
	mutex_unlock(&hw->lock);
	arm_lpae_pgtable_destroy(&domain->table);
	free(domain);
}

bool smmu_context_mode_valid(uint32_t cbar,uint32_t sctlr,bool direct){
	if((cbar&SMMU_CBAR_TYPE_MASK)!=SMMU_CBAR_TYPE_S1_TRANS_S2_BYPASS)return false;
	return !!(sctlr&SMMU_SCTLR_M)!=direct;
}

int smmu_complete_fault(arm_smmu_hw*hw,unsigned context,uint32_t fsr,int result){
	if(!hw||context>=hw->num_context_banks||!smmu_fault_status(fsr))return EINVAL;
	uint32_t cb=smmu_context_base(hw,context);
	smmu_write(hw,cb+SMMU_CB_FSR,fsr);
	mem_barrier();
	/* EAGAIN means a fault handler repaired the mapping and requests retry. */
	if(fsr&SMMU_FSR_SS)smmu_write(hw,cb+SMMU_CB_RESUME,result==EAGAIN?0:SMMU_RESUME_TERMINATE);
	mem_barrier();
	return result;
}

int smmu_program_context(arm_smmu_domain*domain){
	arm_smmu_hw*hw=domain->hw;
	unsigned context=domain->context_bank;
	uint32_t gr1=smmu_gr1_base(hw);
	uint32_t cb=smmu_context_base(hw,context);
	uint32_t actual_cbar,actual_sctlr,sctlr,tcr,actlr,stall=0;
	/* The walker follows the DMA coherence of the table allocator. */
	uint32_t walk=dma_is_coherent(domain->table.dev)?
		(1U<<8)|(1U<<10)|(3U<<12):(2U<<12);
	uint64_t ttbr;
	uint16_t old_asid=0;
	bool transitioning=false;
	bool had_irq=false;
	uintn_t fault_flags;
	int error;
	if(context>=hw->num_context_banks||context>=SMMU_MAX_CONTEXTS)return ENOSPC;
	if(!domain->table.root)return EINVAL;
	if(smmu_check(hw,cb+SMMU_CB_TLBSTATUS,sizeof(uint32_t))!=0)return ERANGE;
	if(!domain->handoff_context){
		had_irq=smmu_context_irq_owned(hw,context);
		if((error=smmu_request_context_irq(hw,context)))return error;
	}else{
		had_irq=smmu_context_irq_owned(hw,context);
		if((error=smmu_request_handoff_irq(hw,context)))return error;
	}
	/*
	 * A reused context keeps its stall policy, but nothing can repair a
	 * request stalled on the previous tables: terminate it, and take the
	 * fault IRQ so the handler terminates the stalls that follow.
	 */
	fault_flags=spinlock_lock_irqsave(&hw->fault_lock);
	/*
	 * context_programmed is the release publication for the software state:
	 * the IRQ may service an owned context while this is false, but readers
	 * never observe a completed context until every MMIO transition and TLB
	 * synchronization below has finished.
	 */
	__atomic_store_n(&hw->context_programmed[context],false,__ATOMIC_RELEASE);
	if(domain->handoff_context){
		stall=smmu_read(hw,cb+SMMU_CB_SCTLR)&SMMU_SCTLR_CFCFG;
		uint32_t fsr=smmu_fault_status(smmu_read(hw,cb+SMMU_CB_FSR));
		if(fsr&SMMU_FSR_SS)(void)smmu_complete_fault(hw,context,fsr,ENOSYS);
	}
	spinlock_unlock_irqrestore(&hw->fault_lock,fault_flags);
	/* Stop every walk before changing what the live context points at. */
	if(domain->handoff_context&&!domain->core.dma_direct){
		uint32_t old_sctlr;
		uint32_t fsr;
		fault_flags=spinlock_lock_irqsave(&hw->fault_lock);
		old_sctlr=smmu_read(hw,cb+SMMU_CB_SCTLR);
		if(old_sctlr&SMMU_SCTLR_M){
			transitioning=true;
			old_asid=(uint16_t)(smmu_read(hw,cb+SMMU_CB_TTBR0+4U)>>16);
			smmu_write(hw,cb+SMMU_CB_SCTLR,old_sctlr&~SMMU_SCTLR_CFCFG);
			mem_barrier();
			smmu_write(hw,cb+SMMU_CB_TCR,smmu_read(hw,cb+SMMU_CB_TCR)|SMMU_TCR_EPD0|SMMU_TCR_EPD1);
			mem_barrier();
			fsr=smmu_fault_status(smmu_read(hw,cb+SMMU_CB_FSR));
			if(fsr)(void)smmu_complete_fault(hw,context,fsr,ENOSYS);
		}else smmu_write(hw,cb+SMMU_CB_SCTLR,0);
		spinlock_unlock_irqrestore(&hw->fault_lock,fault_flags);
		if(transitioning){
			if((error=smmu_context_invalidate(hw,context,old_asid)))goto fail;
			mem_barrier();
		}
	}else{
		fault_flags=spinlock_lock_irqsave(&hw->fault_lock);
		smmu_write(hw,cb+SMMU_CB_SCTLR,0);
		spinlock_unlock_irqrestore(&hw->fault_lock,fault_flags);
	}
	if(domain->has_actlr&&!domain->core.dma_direct)smmu_write(hw,cb+SMMU_CB_ACTLR,domain->actlr);
	if(hw->profile->mmu500){
		/* Keep the CPRE erratum workaround after client-specific ACTLR writes. */
		actlr=smmu_read(hw,cb+SMMU_CB_ACTLR);
		smmu_write(hw,cb+SMMU_CB_ACTLR,actlr&~SMMU_MMU500_ACTLR_CPRE);
		if(smmu_read(hw,cb+SMMU_CB_ACTLR)&SMMU_MMU500_ACTLR_CPRE)
			dev_warn(hw->dev,"context %u prefetch remains enabled",domain->context_bank);
	}
	if(hw->profile->version==ARM_SMMU_V2){
		smmu_write(hw,gr1+SMMU_GR1_CBA2R(context),SMMU_CBA2R_VA64);
		tcr=(64U-domain->table.iova_bits)|SMMU_TCR_EPD1|walk;
		smmu_write(hw,cb+SMMU_CB_TCR2,SMMU_TCR2_SEP_UPSTREAM|SMMU_TCR2_AS|hw->oas_encoding);
	}else tcr=SMMU_TCR_EAE|SMMU_TCR_EPD1|walk;
	if(transitioning)tcr|=SMMU_TCR_EPD0;
	smmu_write(hw,gr1+SMMU_GR1_CBAR(context),SMMU_CBAR_TYPE_S1_TRANS_S2_BYPASS|SMMU_CBAR_S1_MEMATTR_WB|SMMU_CBAR_S1_BPSHCFG_NSH);
	if(hw->profile->qcom&&!hw->profile->mmu500)smmu_write(hw,cb+SMMU_CB_ACTLR,SMMU_QCOM_ACTLR_SHAREABLE);
	smmu_write(hw,cb+SMMU_CB_TCR,tcr);
	if(transitioning&&(error=smmu_context_invalidate(hw,context,domain->asid)))goto fail;
	ttbr=(domain->table.root->dma&ARM_LPAE_ADDR_MASK)|((uint64_t)domain->asid<<48);
	smmu_writeq(hw,cb+SMMU_CB_TTBR0,ttbr);
	smmu_writeq(hw,cb+SMMU_CB_TTBR1,0);
	smmu_write(hw,cb+SMMU_CB_CONTEXTIDR,domain->asid);
	smmu_write(hw,cb+SMMU_CB_MAIR0,(uint32_t)SMMU_MAIR);
	smmu_write(hw,cb+SMMU_CB_MAIR1,(uint32_t)(SMMU_MAIR>>32));
	/* New DMA contexts have no recoverable-fault client; retain handoff policy. */
	sctlr=(transitioning?0:stall)|SMMU_SCTLR_S1_ASIDPNE|SMMU_SCTLR_HUPCF|SMMU_SCTLR_CFIE|SMMU_SCTLR_CFRE|SMMU_SCTLR_SHCFG_NSH|SMMU_SCTLR_AFE|SMMU_SCTLR_TRE;
	if(!domain->core.dma_direct)sctlr|=SMMU_SCTLR_M;
	fault_flags=spinlock_lock_irqsave(&hw->fault_lock);
	smmu_write(hw,cb+SMMU_CB_FSR,UINT32_MAX);
	smmu_write(hw,cb+SMMU_CB_SCTLR,sctlr);
	actual_cbar=smmu_read(hw,gr1+SMMU_GR1_CBAR(context));
	actual_sctlr=smmu_read(hw,cb+SMMU_CB_SCTLR);
	/* Some Qualcomm MMU-500 cache and shareability fields are RAZ/WI. */
	if(!smmu_context_mode_valid(actual_cbar,actual_sctlr,domain->core.dma_direct)||
		(!domain->handoff_context&&(actual_sctlr&SMMU_SCTLR_CFCFG))){
		dev_error(
			hw->dev,"context %u essential register readback failed in %s mode: CBAR %#x SCTLR %#x",
			context,domain->core.dma_direct?"stage-1-bypass":"translated",actual_cbar,actual_sctlr
		);
		error=EIO;
		spinlock_unlock_irqrestore(&hw->fault_lock,fault_flags);
		goto fail;
	}
	spinlock_unlock_irqrestore(&hw->fault_lock,fault_flags);
	dev_debug(hw->dev,"context %u SCTLR %#x fault mode %s",context,
		actual_sctlr,actual_sctlr&SMMU_SCTLR_CFCFG?"stall":"terminate");
	error=0;
	if(domain->core.dma_direct){
		dev_verbose(hw->dev,"stage-1 bypass context %u programmed with complete translation registers",context);
		if((error=smmu_global_flush(hw)))goto fail;
	}else if(!transitioning){
		if((error=smmu_context_invalidate(hw,context,domain->asid)))goto fail;
	}
	if(!error&&transitioning){
		fault_flags=spinlock_lock_irqsave(&hw->fault_lock);
		smmu_write(hw,cb+SMMU_CB_TCR,tcr&~SMMU_TCR_EPD0);
		mem_barrier();
		smmu_write(hw,cb+SMMU_CB_SCTLR,sctlr|stall);
		mem_barrier();
		spinlock_unlock_irqrestore(&hw->fault_lock,fault_flags);
	}
	fault_flags=spinlock_lock_irqsave(&hw->fault_lock);
	__atomic_store_n(&hw->context_programmed[context],true,__ATOMIC_RELEASE);
	spinlock_unlock_irqrestore(&hw->fault_lock,fault_flags);
	return 0;

fail:
	/* A failed publication is never handed to teardown as a live context. */
	fault_flags=spinlock_lock_irqsave(&hw->fault_lock);
	smmu_write(hw,cb+SMMU_CB_SCTLR,0);
	smmu_write(hw,cb+SMMU_CB_FSR,UINT32_MAX);
	spinlock_unlock_irqrestore(&hw->fault_lock,fault_flags);
	if(smmu_check(hw,gr1+SMMU_GR1_CBAR(context),sizeof(uint32_t))==0)
		smmu_write(hw,gr1+SMMU_GR1_CBAR(context),SMMU_CBAR_TYPE_S1_TRANS_S2_BYPASS);
	if(error&&!had_irq)
		smmu_release_context_irq(hw,context);
	return error;
}

static bool smmu_streams_overlap(uint16_t first_id,uint16_t first_mask,uint16_t second_id,uint16_t second_mask){
	return !((first_id^second_id)&~(first_mask|second_mask));
}

static int smmu_find_stream(arm_smmu_hw*hw,uint16_t sid,uint16_t mask){
	int free_slot=-ENOSPC;
	if(!hw->stream_match)return sid<hw->num_mapping_groups?(int)sid:-ERANGE;
	for(unsigned index=0;index<hw->num_mapping_groups;index++){
		arm_smmu_stream*stream=&hw->streams[index];
		if(!stream->valid){
			if(free_slot<0)free_slot=(int)index;
			continue;
		}
		if((mask&stream->mask)==mask&&!((sid^stream->id)&~stream->mask))return (int)index;
		if(smmu_streams_overlap(stream->id,stream->mask,sid,mask))return -EINVAL;
	}
	return free_slot;
}

bool smmu_specs_overlap(iommu_provider*provider,const iommu_fwspec*a,const iommu_fwspec*b){
	arm_smmu_hw*hw=provider->private;
	uint32_t am,bm;
	int first,second;
	bool same;
	if(!a->args_count||a->args_count>2||!b->args_count||b->args_count>2)return false;
	am=a->args_count>1?a->args[1]:0,bm=b->args_count>1?b->args[1]:0;
	if((a->args[0]|b->args[0])&~hw->streamid_mask||
		(am|bm)&~hw->smr_mask_mask)return false;
	if(smmu_lock(hw))return false;
	same=smmu_streams_overlap(a->args[0],am,b->args[0],bm);
	first=smmu_find_stream(hw,a->args[0]&~am,am);
	second=smmu_find_stream(hw,b->args[0]&~bm,bm);
	if(first>=0&&first==second&&hw->streams[first].valid)same=true;
	mutex_unlock(&hw->lock);
	return same;
}

int smmu_find_handoff_context(
	arm_smmu_hw*hw,arm_smmu_domain*domain,const iommu_fwspec*specs,unsigned count
){
	int context=-ENOENT;
	if(unlikely(!hw||!specs||!count||!hw->skip_init||!hw->streams))return -ENOENT;
	for(unsigned index=0;index<count;index++){
		const iommu_fwspec*spec=&specs[index];
		uint32_t raw_mask=spec->args_count>1?spec->args[1]:0;
		uint16_t sid,mask;
		int slot;
		arm_smmu_stream*stream;
		if(
			!spec->args_count||spec->args_count>2U||
			spec->args[0]&~hw->streamid_mask||raw_mask&~hw->smr_mask_mask
		)return -EINVAL;
		sid=(uint16_t)spec->args[0];
		mask=(uint16_t)raw_mask;
		if(!hw->stream_match&&mask)return -EINVAL;
		sid&=(uint16_t)~mask;
		slot=smmu_find_stream(hw,sid,mask);
		if(slot<0)continue;
		stream=&hw->streams[slot];
		if(!stream->valid||!stream->firmware||
			(stream->saved_s2cr&SMMU_S2CR_TYPE_MASK)||
			stream->context_bank>=hw->num_context_banks||
			stream->context_bank>=SMMU_MAX_CONTEXTS||
			hw->context_active[stream->context_bank])
			continue;
		/* The GPU's domain has its fixed bank: the attach moves the GPU's
		 * other streams there from the banks a previous system gave them. */
		if(domain&&domain->reclaimed&&domain->context_bank!=stream->context_bank)
			continue;
		/* Allocation transfers the firmware bit to the reclaiming domain
		 * before attach. Only that owner can still inherit this bank. */
		if(!(hw->context_firmware[stream->context_bank/32U]&BIT(stream->context_bank%32U))&&
			!(domain&&domain->reclaimed&&domain->owns_context&&
			  domain->context_bank==stream->context_bank&&hw->context_owned[stream->context_bank]))
			continue;
		if((hw->context_owned[stream->context_bank]&&
			(!domain||!domain->owns_context||
				domain->context_bank!=stream->context_bank))||
			!smmu_context_only_consumer(hw,stream->context_bank,specs,count)){
			/* As after a kexec: the device gets a bank of its own instead. */
			dev_dbg(hw->dev,
				"firmware context bank %u is shared; refusing handoff reuse",
				stream->context_bank);
			return -ENOENT;
		}
		if(context<0)context=stream->context_bank;
		else if(context!=(int)stream->context_bank)return -EBUSY;
	}
	return context;
}

/*
 * Whether a stream of the consumer that the firmware set up still walks
 * page tables: its own S2CR routes it to a context (not bypass or fault),
 * and that context has its MMU on. Another stream sharing the bank says
 * nothing about this one.
 */
int smmu_firmware_translates(iommu_provider*provider,const iommu_fwspec*specs,unsigned count,bool*translates){
	arm_smmu_hw*hw=provider?provider->private:NULL;
	int r;
	if(unlikely(!hw||!translates||(count&&!specs)))return EINVAL;
	*translates=false;
	if(!hw->skip_init||!hw->streams)return 0;
	if((r=smmu_lock(hw))!=0)return r;
	for(unsigned index=0;index<count&&!r;index++){
		const iommu_fwspec*spec=&specs[index];
		uint32_t raw_mask=spec->args_count>1?spec->args[1]:0;
		arm_smmu_stream*stream;
		uint16_t sid,mask;
		int slot;
		if(!spec->args_count||spec->args_count>2U||
			spec->args[0]&~hw->streamid_mask||raw_mask&~hw->smr_mask_mask){
			r=EINVAL;
			break;
		}
		sid=(uint16_t)spec->args[0];
		mask=(uint16_t)raw_mask;
		if(!hw->stream_match&&mask){
			r=EINVAL;
			break;
		}
		slot=smmu_find_stream(hw,sid&(uint16_t)~mask,mask);
		if(slot<0)continue;
		stream=&hw->streams[slot];
		if(!stream->valid||!stream->firmware||(stream->saved_s2cr&SMMU_S2CR_TYPE_MASK))continue;
		if(stream->context_bank>=hw->num_context_banks){
			r=ERANGE;
			break;
		}
		if(smmu_read(hw,smmu_context_base(hw,stream->context_bank)+SMMU_CB_SCTLR)&SMMU_SCTLR_M)
			*translates=true;
	}
	mutex_unlock(&hw->lock);
	return r;
}

/* qcom,handoff-smrs: the ID and mask pairs of the streams a bootloader may leave translating. */
static const fdt32_t *smmu_handoff_smrs(arm_smmu_hw *hw, int *pairs)
{
	const fdt32_t *cells;
	fdt tree;
	int length;

	tree = of_node_get_fdt(&hw->dev->of);
	cells = tree ? fdt_getprop(tree, hw->dev->of.node, "qcom,handoff-smrs", &length) : NULL;
	if (!cells || length <= 0 || length % (int)(2 * sizeof(*cells)))
		return NULL;
	*pairs = length / (int)(2 * sizeof(*cells));
	return cells;
}

static bool smmu_handoff_covers(arm_smmu_hw*hw,uint16_t id,uint16_t mask)
{
	int pairs;
	const fdt32_t *cells = smmu_handoff_smrs(hw, &pairs);

	if (!cells)
		return false;
	for (int pair = 0; pair < pairs; pair++) {
		uint32_t handoff_id = fdt32_to_cpu(cells[pair * 2]);
		uint32_t handoff_mask = fdt32_to_cpu(cells[pair * 2 + 1]);

		if ((handoff_mask & mask) == mask && !((handoff_id ^ id) & ~handoff_mask))
			return true;
	}
	return false;
}

/*
 * Whether a previous system (one that jumped here) left this Qualcomm SMMU
 * translating: client access on, and a valid stream match routed to a
 * context whose MMU is on that qcom,handoff-smrs does not declare as the
 * bootloader's. A cold boot leaves only those declared streams, and a stale
 * match whose context is off is reset as usual. Rewriting a live match can
 * be refused by the hypervisor, so such an SMMU keeps what it was given, as
 * qcom,skip-init asks. No bootloader uses the GPU's SMMU, but another one
 * without qcom,handoff-smrs may carry a boot display nobody declared, which
 * looks the same: it is not taken for a previous system's. found, when
 * given, sums up the live streams.
 */
bool smmu_previous_system_translating(arm_smmu_hw*hw,smmu_previous_system*found)
{
	uint32_t contexts[(SMMU_S2CR_CBNDX_MASK + 1U) / 32U] = {0};
	smmu_previous_system summary = {0};
	size_t used = 0;
	bool extended;
	int pairs;

	if (found)
		*found = summary;
	if (!hw || !hw->profile || !hw->profile->qcom || !hw->stream_match || !hw->dev)
		return false;
	if (!smmu_is_adreno(hw) && !smmu_handoff_smrs(hw, &pairs))
		return false;
	if (smmu_read(hw, SMMU_GR0_SCR0) & SMMU_SCR0_CLIENTPD)
		return false;
	extended = hw->extended_ids_supported &&
		   (smmu_read(hw, SMMU_GR0_SCR0) & SMMU_SCR0_EXIDENABLE);
	for (unsigned int index = 0; index < hw->num_mapping_groups; index++) {
		uint32_t s2cr = smmu_read(hw, SMMU_GR0_S2CR(index));
		uint32_t smr = smmu_read(hw, SMMU_GR0_SMR(index));
		bool valid = extended ? (s2cr & SMMU_S2CR_EXIDVALID) != 0 :
				       (smr & SMMU_SMR_VALID) != 0;
		unsigned int context = s2cr & SMMU_S2CR_CBNDX_MASK;
		uint16_t id = (uint16_t)(smr & hw->streamid_mask);
		uint16_t mask = (uint16_t)((smr >> 16) & hw->smr_mask_mask);
		int written;

		if (!valid || (s2cr & SMMU_S2CR_TYPE_MASK))
			continue;
		if (context >= hw->num_context_banks)
			continue;
		if (!(smmu_read(hw, smmu_context_base(hw, context) + SMMU_CB_SCTLR) & SMMU_SCTLR_M))
			continue;
		if (smmu_handoff_covers(hw, id, mask))
			continue;
		dev_debug(hw->dev, "previous system stream: slot %u SID %#x mask %#x S2CR %#x CB %u",
			index, id, mask, s2cr, context);
		summary.streams++;
		if (!(contexts[context / 32U] & BIT(context % 32U))) {
			contexts[context / 32U] |= BIT(context % 32U);
			summary.contexts++;
		}
		if (used < sizeof(summary.sids)) {
			written = snprintf(summary.sids + used, sizeof(summary.sids) - used,
				"%s%#x", used ? "," : "", id);
			used = written < 0 ? sizeof(summary.sids) : used + (size_t)written;
		}
	}
	if (used >= sizeof(summary.sids))
		strlcpy(summary.sids + sizeof(summary.sids) - 4U, "...", 4U);
	if (found)
		*found = summary;
	return summary.streams != 0;
}

#ifdef __aarch64__
#define PREVIOUS_TABLES_MAX 65536U

typedef struct previous_walk{
	uint64_t*window[3];
	unsigned left;
}previous_walk;

/* Whether the old system still held the table and every one below it. */
static bool previous_tables_held(previous_walk*walk,uint64_t table,unsigned level,unsigned entries){
	memory_map_flags flags={.num=MEM_FLAG_RO|MEM_FLAG_UNCACHED};
	volatile uint64_t*window;
	bool held=true;
	if(!walk->left||!mm_range_marked((uintn_t)table,PAGE_SIZE))return false;
	walk->left--;
	if(level>=3U)return true;
	window=walk->window[level];
	if(mm_map_marked((uintn_t)window,(uintn_t)table,PAGE_SIZE,MEM_RESERVED,flags))return false;
	for(unsigned i=0;held&&i<entries;i++){
		uint64_t desc=window[i];
		/* no address of this format has more than 48 bits */
		if((desc&3U)==3U)held=!(desc&UINT64_C(0x000f000000000000))&&previous_tables_held(walk,desc&UINT64_C(0x0000fffffffff000),level+1U,PAGE_SIZE/sizeof(desc));
	}
	(void)mm_unmap_virt((uintn_t)window,PAGE_SIZE);
	arch_flush_tlb_all();
	return held;
}

/*
 * A kexec's old system marks every page it cannot prove free, its IOMMU
 * tables too. But a driver may free a table its idle device still points
 * at, as the GPU's does with a process that ended: that page is RAM here,
 * and whoever got it would write descriptors. Where one table is not
 * marked, the whole half faults from now on.
 */
int smmu_fence_previous_tables(arm_smmu_hw*hw){
	previous_walk walk={.left=PREVIOUS_TABLES_MAX};
	unsigned fenced=0;
	int r=0;
	if(!mm_unusable_active())return 0;
	/* without a window nothing can be read: only the root is known, and that is not enough */
	for(unsigned i=0;i<ARRAY_SIZE(walk.window);i++)if(!(walk.window[i]=vmalloc(PAGE_SIZE)))walk.left=0;
	for(unsigned cb=0;cb<hw->num_context_banks&&cb<SMMU_MAX_CONTEXTS;cb++){
		uint32_t base=smmu_context_base(hw,cb),tcr;
		if(!(hw->context_previous[cb/32U]&BIT(cb%32U)))continue;
		tcr=smmu_read(hw,base+SMMU_CB_TCR);
		bool wide=(smmu_read(hw,smmu_gr1_base(hw)+SMMU_GR1_CBA2R(cb))&SMMU_CBA2R_VA64)!=0;
		for(unsigned half=0;half<2U;half++){
			/* PD0 and PD1 of the AArch32 short format are elsewhere */
			uint32_t off=wide||(tcr&SMMU_TCR_EAE)?half?SMMU_TCR_EPD1:SMMU_TCR_EPD0:half?BIT(5):BIT(4);
			uint32_t at=base+(half?SMMU_CB_TTBR1:SMMU_CB_TTBR0);
			unsigned bits=64U-((half?tcr>>16:tcr)&0x3fU);
			/* TG0 and TG1 name 4 KiB differently; only AArch64 tables of that are read */
			bool known=wide&&(half?(tcr>>30&3U)==2U:!(tcr>>14&3U));
			uint64_t root;
			if(tcr&off)continue;
			root=((uint64_t)smmu_read(hw,at+4U)<<32|smmu_read(hw,at))&UINT64_C(0x0000fffffffff000);
			if(known&&bits>12U&&bits<=48U){
				unsigned level=4U-(bits-4U)/9U;
				if(previous_tables_held(&walk,root,level,1U<<(bits-12U-9U*(3U-level))))continue;
			}
			/* the first is what idle GPU contexts always look like, and is dealt with here */
			if(known)dev_debug(hw->dev,"context bank %u: the previous system freed a table below TTBR%u %#"FMT_H64", its walks fault now",cb,half,root);
			else dev_warn(hw->dev,"context bank %u: tables of an unknown format below TTBR%u %#"FMT_H64", its walks fault now",cb,half,root);
			tcr|=off;
			fenced++;
			if(smmu_write_checked(hw,base+SMMU_CB_TCR,tcr,off)){
				dev_error(hw->dev,"context bank %u still walks it",cb);
				r=EIO;
			}
		}
	}
	for(unsigned i=0;i<ARRAY_SIZE(walk.window);i++)vfree(walk.window[i]);
	if(fenced&&smmu_global_flush(hw))r=EIO;
	return r;
}
#else
int smmu_fence_previous_tables(arm_smmu_hw*hw){
	(void)hw;
	return 0;
}
#endif

unsigned int smmu_preserve_firmware_streams(arm_smmu_hw *hw)
{
	unsigned int preserved = 0;
	bool extended;

	if (!hw || !hw->streams || !hw->stream_match)
		return 0;
	if (!hw->skip_init &&
	    (!hw->profile->preserve_boot_streams || smmu_is_adreno(hw)))
		return 0;
	extended = hw->extended_ids &&
		   (smmu_read(hw, SMMU_GR0_SCR0) & SMMU_SCR0_EXIDENABLE);
	for (unsigned int index = 0; index < hw->num_mapping_groups; index++) {
		arm_smmu_stream *stream = &hw->streams[index];
		uint32_t smr = smmu_read(hw, SMMU_GR0_SMR(index));
		uint32_t s2cr = smmu_read(hw, SMMU_GR0_S2CR(index));
		uint32_t s2cr_type = s2cr & SMMU_S2CR_TYPE_MASK;
		bool valid = extended ? (s2cr & SMMU_S2CR_EXIDVALID) != 0 :
				       (smr & SMMU_SMR_VALID) != 0;
		bool active_dma = s2cr_type == 0 || s2cr_type == SMMU_S2CR_TYPE_BYPASS;
		bool firmware_context = active_dma && s2cr_type == 0 &&
			(s2cr & SMMU_S2CR_CBNDX_MASK) < hw->num_context_banks;

		if (!valid)
			continue;
		if (!active_dma)
			continue;
		if (!extended)
			smr &= ~SMMU_SMR_VALID;
		stream->id = (uint16_t)(smr & hw->streamid_mask);
		stream->mask = (uint16_t)((smr >> 16) & hw->smr_mask_mask);
		stream->valid = true;
		/* Unowned boot mappings retain only active DMA matches, not faulted slots. */
		stream->boot_preserved = active_dma;
		stream->firmware = hw->skip_init && firmware_context;
		stream->boot_declared = hw->previous_system &&
			smmu_handoff_covers(hw, stream->id, stream->mask);
		if (stream->firmware) {
			stream->saved_s2cr = s2cr;
			stream->context_bank = (uint8_t)(s2cr & SMMU_S2CR_CBNDX_MASK);
			if (stream->context_bank < hw->num_context_banks &&
				stream->context_bank < SMMU_MAX_CONTEXTS)
				hw->context_firmware[stream->context_bank/32U] |=
					BIT(stream->context_bank%32U);
			if (hw->previous_system && stream->context_bank < SMMU_MAX_CONTEXTS)
				hw->context_previous[stream->context_bank / 32U] |=
					BIT(stream->context_bank % 32U);
			if (!(s2cr & SMMU_S2CR_TYPE_MASK) &&
			    stream->context_bank < hw->num_context_banks)
				hw->context_owned[stream->context_bank] = true;
		}
		preserved++;
	}
	return preserved;
}

/*
 * Turn off the banks a previous system left on once no stream routes to
 * them, and let this kernel allocate them. The caller has flushed the TLB
 * since the streams moved. A bank that refuses is never allocated, and is
 * tried again by the next call.
 * Gunyah nests a used bank for its stream's VMID, and aborts the write that
 * routes a stream of another VMID there, until its CBAR is written again.
 * Reads of the CBAR do not show the nesting.
 */
int smmu_release_previous_contexts(arm_smmu_hw *hw)
{
	uint32_t gr1 = smmu_gr1_base(hw);
	int error = 0;

	for (unsigned int cb = 0; cb < hw->num_context_banks && cb < SMMU_MAX_CONTEXTS; cb++) {
		bool used = false;
		uint32_t cbar;

		if (!(hw->context_previous[cb / 32U] & BIT(cb % 32U)))
			continue;
		for (unsigned int slot = 0; slot < hw->num_mapping_groups && !used; slot++) {
			arm_smmu_stream *stream = &hw->streams[slot];

			used = stream->valid && stream->firmware && stream->context_bank == cb;
		}
		if (used)
			continue;
		cbar = smmu_read(hw, gr1 + SMMU_GR1_CBAR(cb));
		if (smmu_write_checked(hw, smmu_context_base(hw, cb) + SMMU_CB_SCTLR, 0, UINT32_MAX) ||
		    smmu_write_checked(hw, gr1 + SMMU_GR1_CBAR(cb),
				       SMMU_CBAR_TYPE_S1_TRANS_S2_BYPASS, SMMU_CBAR_TYPE_MASK)) {
			dev_warn(hw->dev, "context bank %u of the previous system is not released, CBAR %#x", cb, cbar);
			error = EIO;
			continue;
		}
		dev_debug(hw->dev, "context bank %u of the previous system released, CBAR %#x -> %#x",
			  cb, cbar, smmu_read(hw, gr1 + SMMU_GR1_CBAR(cb)));
		hw->context_previous[cb / 32U] &= ~BIT(cb % 32U);
		hw->context_firmware[cb / 32U] &= ~BIT(cb % 32U);
		hw->context_owned[cb] = false;
	}
	return error;
}

/* Why the previous system's streams cannot all go now, or 0. */
static int smmu_previous_stays(arm_smmu_hw*hw){
	if(hw->failed||!hw->configured)return EIO;
	/* what no slot matches must fault, not pass */
	if((smmu_read(hw,SMMU_GR0_SCR0)&(SMMU_SCR0_CLIENTPD|SMMU_SCR0_USFCFG))!=SMMU_SCR0_USFCFG)return EIO;
	for(unsigned slot=0;slot<hw->num_mapping_groups;slot++){
		const arm_smmu_stream*stream=&hw->streams[slot];
		if(!stream->valid)continue;
		/* attached, but the master may go on with addresses the previous system gave it */
		if(stream->refs&&stream->adopted&&stream->direct)return EBUSY;
		if(!stream->refs&&(stream->boot_declared||stream->handed_over||!hw->previous_system))return EBUSY;
	}
	return 0;
}

int smmu_drop_previous(iommu_provider*provider,bool look){
	arm_smmu_hw*hw=provider?provider->private:NULL;
	unsigned dropped=0;
	int r;
	if(unlikely(!hw||!hw->streams))return EINVAL;
	if((r=smmu_lock(hw))!=0)return r;
	if((r=smmu_previous_stays(hw))||look){
		mutex_unlock(&hw->lock);
		return r;
	}
	for(unsigned slot=0;slot<hw->num_mapping_groups&&!r;slot++){
		arm_smmu_stream*stream=&hw->streams[slot];
		if(!stream->valid||stream->refs)continue;
		if((r=smmu_write_fault(hw,slot))!=0)break;
		if(hw->stream_match&&(r=smmu_write_smr(hw,slot,0,0,false))!=0)break;
		*stream=(arm_smmu_stream){0};
		dropped++;
	}
	/* also after a refusal: what was cut must not go on through a cached route */
	if(dropped&&smmu_global_flush(hw)&&!r)r=EIO;
	if(!r)r=smmu_release_previous_contexts(hw);
	for(unsigned word=0;word<ARRAY_SIZE(hw->context_previous)&&!r;word++)
		if(hw->context_previous[word])r=EBUSY;
	if(dropped)dev_info(hw->dev,"%u streams of the previous system cut off",dropped);
	mutex_unlock(&hw->lock);
	return r;
}

static bool smmu_stream_programmed(arm_smmu_hw*hw,unsigned index,uint16_t sid,uint16_t mask,uint32_t s2cr){
	uint32_t actual,expected,compare;
	actual=smmu_read(hw,SMMU_GR0_S2CR(index));
	compare = SMMU_S2CR_TYPE_MASK | smmu_s2cr_shareability(hw) |
		  SMMU_S2CR_EXIDVALID | SMMU_S2CR_CBNDX_MASK;
	if((actual&compare)!=(s2cr&compare))return false;
	if(!hw->stream_match)return true;
	actual=smmu_read(hw,SMMU_GR0_SMR(index));
	expected=((uint32_t)mask<<16)|sid;
	compare=(hw->smr_mask_mask<<16)|hw->streamid_mask;
	if(!hw->extended_ids)expected|=SMMU_SMR_VALID,compare|=SMMU_SMR_VALID;
	return (actual&compare)==expected;
}

static void smmu_drop_firmware_stream(arm_smmu_hw*hw,arm_smmu_stream*stream)
{
	unsigned context;

	if(!stream||!stream->firmware)return;
	context=stream->context_bank;
	stream->firmware=false;
	/* A claimed translation no longer belongs to an unowned boot device. */
	stream->boot_preserved=false;
	stream->saved_s2cr=0;
	if(context>=hw->num_context_banks||context>=SMMU_MAX_CONTEXTS)return;
	for(unsigned index=0;index<hw->num_mapping_groups;index++)
		if(&hw->streams[index]!=stream&&hw->streams[index].valid&&
			hw->streams[index].firmware&&hw->streams[index].context_bank==context)
			return;
	hw->context_firmware[context/32U]&=~BIT(context%32U);
}

int smmu_get_stream(arm_smmu_domain*domain,const iommu_fwspec*spec,unsigned*slot){
	arm_smmu_hw*hw=domain->hw;
	arm_smmu_stream*stream;
	uint32_t raw_mask;
	uint16_t sid,mask;
	uint32_t s2cr;
	int index;
	if(unlikely(!spec||!slot||!spec->args_count||spec->args_count>2U))return EINVAL;
	raw_mask=spec->args_count>1?spec->args[1]:0;
	if(spec->args[0]&~hw->streamid_mask)return ERANGE;
	if(raw_mask&~hw->smr_mask_mask)return ERANGE;
	sid=(uint16_t)spec->args[0];
	mask=(uint16_t)raw_mask;
	if(!hw->stream_match&&mask)return EINVAL;
	sid&=(uint16_t)~mask;
	if((index=smmu_find_stream(hw,sid,mask))<0)return -index;
	stream=&hw->streams[index];
	if (stream->valid && (stream->firmware || stream->refs)) {
		if(unlikely(stream->refs==UINT_MAX))return EOVERFLOW;
		if(stream->firmware&&!stream->refs){
			dev_debug(hw->dev,"firmware SID %#x mask %#x slot %u saved S2CR %#x",
				stream->id,stream->mask,(unsigned)index,stream->saved_s2cr);
			if(stream->id!=sid||stream->mask!=mask)return EBUSY;
			s2cr = domain->context_bank | smmu_s2cr_shareability(hw);
			if(hw->extended_ids)s2cr|=SMMU_S2CR_EXIDVALID;
				if(smmu_write_checked(hw,SMMU_GR0_S2CR((unsigned)index),s2cr,
					SMMU_S2CR_TYPE_MASK|SMMU_S2CR_SHCFG_NSH|
					SMMU_S2CR_EXIDVALID|SMMU_S2CR_CBNDX_MASK)||
					!smmu_stream_programmed(hw,(unsigned)index,sid,mask,s2cr)){
				(void)smmu_write_fault(hw,(unsigned)index);
				smmu_mark_failed(hw);
				smmu_drop_firmware_stream(hw,stream);
				return EIO;
			}
			smmu_drop_firmware_stream(hw,stream);
			stream->adopted=true;
			stream->direct=domain->core.dma_direct;
			stream->context_bank=domain->context_bank;
		}else if(stream->direct!=domain->core.dma_direct||stream->context_bank!=domain->context_bank)return EBUSY;
		stream->refs++;
		*slot=(unsigned)index;
		return 0;
	}
	s2cr = domain->context_bank | smmu_s2cr_shareability(hw);
	if(hw->extended_ids)s2cr|=SMMU_S2CR_EXIDVALID;
	if(hw->stream_match){
		if(smmu_write_checked(hw,SMMU_GR0_S2CR((unsigned)index),s2cr,
			SMMU_S2CR_TYPE_MASK|SMMU_S2CR_SHCFG_NSH|
			SMMU_S2CR_EXIDVALID|SMMU_S2CR_CBNDX_MASK)||
			smmu_write_smr(hw, (unsigned int)index, sid, mask, true)){
			(void)smmu_write_fault(hw,(unsigned)index);
			smmu_mark_failed(hw);
			return EIO;
		}
	}else if(smmu_write_checked(hw,SMMU_GR0_S2CR((unsigned)index),s2cr,
		SMMU_S2CR_TYPE_MASK|SMMU_S2CR_SHCFG_NSH|
		SMMU_S2CR_EXIDVALID|SMMU_S2CR_CBNDX_MASK)){
		(void)smmu_write_fault(hw,(unsigned)index);
		smmu_mark_failed(hw);
		return EIO;
	}
	if(!smmu_stream_programmed(hw,(unsigned)index,sid,mask,s2cr)){
		(void)smmu_write_default_s2cr(hw, (unsigned int)index, stream->valid);
		if (hw->stream_match)
			(void)smmu_write_smr(hw, (unsigned int)index,
				       stream->id, stream->mask, stream->valid);
		(void)smmu_write_fault(hw,(unsigned)index);
		smmu_mark_failed(hw);
		return EIO;
	}
	bool boot_preserved = stream->valid && stream->boot_preserved;
	*stream=(arm_smmu_stream){
		.id=sid,
		.mask=mask,
		.refs=1,
		.valid=true,
		.boot_preserved=boot_preserved,
		.adopted=stream->valid,
		.direct=domain->core.dma_direct,
		.context_bank=domain->context_bank,
	};
	*slot=(unsigned)index;
	return 0;
}

/*
 * A stream the next OS inherits: matched, and translating through a context
 * bank of its own whose translation is off, so the master keeps physical
 * addresses and the OS's SMMU driver finds an owned stream rather than a
 * bare bypass. A coherent master's transactions stay cacheable.
 */
int smmu_firmware_stream(arm_smmu_hw*hw,unsigned slot,bool coherent){
	arm_smmu_stream*stream;
	uint32_t cb,gr1,sctlr,s2cr;
	unsigned context;
	int r;
	if(unlikely(!hw||slot>=hw->num_mapping_groups))return EINVAL;
	stream=&hw->streams[slot];
	if(!stream->valid||stream->handed_over)return 0;
	/* A retained stream always gets a newly constructed, untranslated context. */
	if((r=smmu_allocate_context(hw,hw->num_s2_context_banks,
		hw->num_context_banks,&context,false))!=0){
		if(smmu_write_fault(hw,slot))return EIO;
		return r;
	}
	cb=smmu_context_base(hw,context);
	gr1=smmu_gr1_base(hw);
	if(smmu_write_checked(hw,cb+SMMU_CB_SCTLR,0,UINT32_MAX) ||
		smmu_write_checked(hw,gr1+SMMU_GR1_CBA2R(context),SMMU_CBA2R_VA64,
			SMMU_CBA2R_VA64) ||
		smmu_write_checked(hw,gr1+SMMU_GR1_CBAR(context),
			SMMU_CBAR_TYPE_S1_TRANS_S2_BYPASS,SMMU_CBAR_TYPE_MASK))
		goto fail;
	if (context < SMMU_MAX_CONTEXTS)
		__atomic_store_n(&hw->context_programmed[context],true,__ATOMIC_RELEASE);
	smmu_write(hw,cb+SMMU_CB_FSR,UINT32_MAX);
	if(smmu_fault_status(smmu_read(hw,cb+SMMU_CB_FSR)))goto fail;
	sctlr=SMMU_SCTLR_CFCFG|SMMU_SCTLR_CFIE|SMMU_SCTLR_CFRE;
	if(coherent)sctlr|=SMMU_SCTLR_WACFG_WA|SMMU_SCTLR_RACFG_RA|SMMU_SCTLR_SHCFG_ISH|SMMU_SCTLR_MTCFG|SMMU_SCTLR_MEMATTR_WB;
	/* The cacheability and shareability fields may be read-only zero. */
	if(smmu_write_checked(hw,cb+SMMU_CB_SCTLR,sctlr,
		SMMU_SCTLR_M|SMMU_SCTLR_CFCFG|SMMU_SCTLR_CFIE|SMMU_SCTLR_CFRE))goto fail;
	s2cr=context|smmu_s2cr_shareability(hw);
	if(hw->extended_ids)s2cr|=SMMU_S2CR_EXIDVALID;
	if(smmu_write_checked(hw,SMMU_GR0_S2CR(slot),s2cr,
		SMMU_S2CR_TYPE_MASK|SMMU_S2CR_SHCFG_NSH|
		SMMU_S2CR_EXIDVALID|SMMU_S2CR_CBNDX_MASK))goto fail;
	stream->handoff_context=(uint8_t)context;
	stream->handoff_context_valid=true;
	stream->handed_over=true;
	hw->handoff_streams++;
	if(coherent)hw->handoff_coherent++;
	return 0;

fail:
	(void)smmu_write_checked(hw,cb+SMMU_CB_SCTLR,0,UINT32_MAX);
	(void)smmu_write_fault(hw,slot);
	if(context<hw->num_context_banks)hw->context_owned[context]=false;
	return EIO;
}

/*
 * Move an already handed-over bypass stream to a lower free context bank once
 * orphan banks from a previous system have been released.
 */
int smmu_handoff_relocate_stream(arm_smmu_hw *hw, unsigned slot)
{
	arm_smmu_stream *stream;
	uint32_t old_cb, new_cb, gr1, sctlr, s2cr;
	unsigned old_context, new_context;
	int r;

	if (unlikely(!hw || slot >= hw->num_mapping_groups))
		return EINVAL;
	stream = &hw->streams[slot];
	if (!stream->valid || !stream->handed_over || !stream->handoff_context_valid)
		return 0;
	old_context = stream->handoff_context;
	if (old_context <= hw->num_s2_context_banks)
		return 0;
	r = smmu_allocate_context(hw, hw->num_s2_context_banks,
				  old_context - hw->num_s2_context_banks, &new_context, false);
	if (r == ENOSPC)
		return 0;
	if (r)
		return r;
	old_cb = smmu_context_base(hw, old_context);
	new_cb = smmu_context_base(hw, new_context);
	gr1 = smmu_gr1_base(hw);
	sctlr = smmu_read(hw, old_cb + SMMU_CB_SCTLR);
	if (smmu_write_checked(hw, new_cb + SMMU_CB_SCTLR, 0, UINT32_MAX) ||
	    smmu_write_checked(hw, gr1 + SMMU_GR1_CBA2R(new_context), SMMU_CBA2R_VA64,
			       SMMU_CBA2R_VA64) ||
	    smmu_write_checked(hw, gr1 + SMMU_GR1_CBAR(new_context),
			       SMMU_CBAR_TYPE_S1_TRANS_S2_BYPASS, SMMU_CBAR_TYPE_MASK))
		goto fail;
	if (new_context < SMMU_MAX_CONTEXTS)
		__atomic_store_n(&hw->context_programmed[new_context], true, __ATOMIC_RELEASE);
	smmu_write(hw, new_cb + SMMU_CB_FSR, UINT32_MAX);
	if (smmu_fault_status(smmu_read(hw, new_cb + SMMU_CB_FSR)))
		goto fail;
	if (smmu_write_checked(hw, new_cb + SMMU_CB_SCTLR, sctlr,
			       SMMU_SCTLR_M | SMMU_SCTLR_CFCFG | SMMU_SCTLR_CFIE | SMMU_SCTLR_CFRE))
		goto fail;
	s2cr = new_context | smmu_s2cr_shareability(hw);
	if (hw->extended_ids)
		s2cr |= SMMU_S2CR_EXIDVALID;
	if (smmu_write_checked(hw, SMMU_GR0_S2CR(slot), s2cr,
			       SMMU_S2CR_TYPE_MASK | SMMU_S2CR_SHCFG_NSH |
			       SMMU_S2CR_EXIDVALID | SMMU_S2CR_CBNDX_MASK))
		goto fail;
	stream->handoff_context = (uint8_t)new_context;
	if (old_context < hw->num_context_banks)
		hw->context_owned[old_context] = false;
	return 0;
fail:
	(void)smmu_write_checked(hw, new_cb + SMMU_CB_SCTLR, 0, UINT32_MAX);
	if (new_context < hw->num_context_banks)
		hw->context_owned[new_context] = false;
	return EIO;
}

/* A stream whose consumer no longer masters leaves no mapping behind. */
void smmu_unmap_stream(arm_smmu_hw*hw,unsigned slot){
	arm_smmu_stream*stream;
	if(unlikely(!hw||slot>=hw->num_mapping_groups))return;
	stream=&hw->streams[slot];
	if(!stream->valid||stream->handed_over)return;
	stream->handed_over=true;
	smmu_write_bypass(hw,slot);
	if(hw->stream_match)smmu_write(hw,SMMU_GR0_SMR(slot),0);
	hw->handoff_unmapped++;
}

int smmu_put_stream(arm_smmu_hw*hw,unsigned slot){
	arm_smmu_stream*stream;
	if(unlikely(!hw||slot>=hw->num_mapping_groups))return EINVAL;
	stream=&hw->streams[slot];
	if(unlikely(!stream->valid||!stream->refs))return EINVAL;
	if(stream->refs>1U){
		stream->refs--;
		return 0;
	}
	if(stream->firmware){
		/* The firmware CB may have been reused and its snapshot is not a route. */
		if(smmu_write_fault(hw,slot))goto fail;
		if(hw->stream_match&&smmu_write_smr(hw,slot,0,0,false))goto fail;
		smmu_drop_firmware_stream(hw,stream);
		*stream=(arm_smmu_stream){0};
		return 0;
	}
	if(stream->boot_preserved){
		if(smmu_write_default_s2cr(hw,slot,true))goto fail;
		stream->refs=0;
		stream->direct=false;
		stream->context_bank=0;
		return 0;
	}
	if(smmu_write_fault(hw,slot))goto fail;
	if(hw->stream_match&&smmu_write_smr(hw,slot,0,0,false))goto fail;
	*stream=(arm_smmu_stream){0};
	return 0;

fail:
	smmu_mark_failed(hw);
	return EIO;
}
