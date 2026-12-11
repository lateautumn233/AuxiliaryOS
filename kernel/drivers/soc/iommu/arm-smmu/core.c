#define TAG "arm-smmu"
#include"arm-smmu.h"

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

void smmu_write_default_s2cr(arm_smmu_hw *hw, unsigned int index, bool valid)
{
	uint32_t value = SMMU_S2CR_TYPE_BYPASS | smmu_s2cr_shareability(hw);

	if (hw->hyp_mediated)
		value = SMMU_S2CR_TYPE_FAULT;
	else if (hw->qcom_bypass_quirk)
		value = hw->bypass_context_bank | smmu_s2cr_shareability(hw);
	if (hw->extended_ids && valid)
		value |= SMMU_S2CR_EXIDVALID;
	smmu_write(hw, SMMU_GR0_S2CR(index), value);
}

void smmu_write_bypass(arm_smmu_hw *hw, unsigned int index)
{
	smmu_write_default_s2cr(hw, index, false);
}

void smmu_write_fault(arm_smmu_hw *hw, unsigned int index)
{
	smmu_write(hw, SMMU_GR0_S2CR(index), SMMU_S2CR_TYPE_FAULT | smmu_s2cr_shareability(hw));
}

void smmu_write_smr(arm_smmu_hw *hw, unsigned int index,
		    uint16_t sid, uint16_t mask, bool valid)
{
	uint32_t value = ((uint32_t)mask << 16) | sid;

	if (!hw->extended_ids && valid)
		value |= SMMU_SMR_VALID;
	smmu_write(hw, SMMU_GR0_SMR(index), value);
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
	smmu_write(hw,cb+SMMU_CB_SCTLR,0);
	smmu_write(hw,gr1+SMMU_GR1_CBAR(bypass_context),
		SMMU_CBAR_TYPE_S1_TRANS_S2_BYPASS);
	hw->context_owned[hw->bypass_context_bank]=true;
	hw->context_programmed[hw->bypass_context_bank]=true;
	smmu_write_default_s2cr(hw,index,false);
	dev_debug(hw->dev,"firmware S2CR bypass quirk enabled on context bank %u",
		hw->bypass_context_bank);
	return 0;

	restore:
	smmu_write(hw,SMMU_GR0_S2CR(index),saved_s2cr);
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

/* Caller holds the hardware mutex. */
int smmu_context_flush(arm_smmu_domain *domain)
{
	arm_smmu_hw*hw=domain->hw;
	uint32_t base=smmu_context_base(hw,domain->context_bank);
	if(!domain->attach_refs)return 0;
	smmu_write(hw,base+SMMU_CB_TLBIASID,domain->asid);
	return smmu_tlb_sync(hw,base+SMMU_CB_TLBSYNC,base+SMMU_CB_TLBSTATUS);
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

static int smmu_allocate_context(arm_smmu_hw*hw,unsigned first,unsigned count,unsigned*out){
	unsigned context;
	if(unlikely(!hw||!out))return EINVAL;
	if(first>=hw->num_context_banks)return ENOSPC;
	count=MIN(count,hw->num_context_banks-first);
	for(context=first;context<first+count;context++){
		uint32_t base;
		if(hw->context_owned[context])continue;
		base=smmu_context_base(hw,context);
		if(hw->skip_init&&(smmu_read(hw,base+SMMU_CB_SCTLR)&SMMU_SCTLR_M))continue;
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
	if((r=smmu_allocate_context(hw,first,count,&context_bank))!=0){
		free(domain);
		mutex_unlock(&hw->lock);
		EPRET(r);
	}
	domain->context_bank=(uint8_t)context_bank;
	domain->owns_context=true;
	domain->asid=(uint16_t)(domain->context_bank+1U);
	iova_bits=hw->iova_bits;
	if((r=arm_lpae_pgtable_init(&domain->table,hw->dev,iova_bits,hw->pa_mask))!=0){
		hw->context_owned[domain->context_bank]=false;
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
	if (domain->attach_refs || domain->unmap_done) {
		mutex_unlock(&hw->lock);
		return;
	}
	smmu_release_context_irq(hw,domain->context_bank);
	if(domain->owns_context)hw->context_owned[domain->context_bank]=false;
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
	uint32_t gr1=smmu_gr1_base(hw);
	uint32_t cb=smmu_context_base(hw,domain->context_bank);
	uint32_t actual_cbar,actual_sctlr,sctlr,tcr,actlr,stall=0;
	/* The walker follows the DMA coherence of the table allocator. */
	uint32_t walk=dma_is_coherent(domain->table.dev)?
		(1U<<8)|(1U<<10)|(3U<<12):(2U<<12);
	uint64_t ttbr;
	bool had_irq=false;
	int error;
	if(domain->context_bank>=hw->num_context_banks)return ENOSPC;
	if(!domain->table.root)return EINVAL;
	if(smmu_check(hw,cb+SMMU_CB_TLBSTATUS,sizeof(uint32_t))!=0)return ERANGE;
	if(!domain->handoff_context){
		had_irq=smmu_context_irq_owned(hw,domain->context_bank);
		if((error=smmu_request_context_irq(hw,domain->context_bank)))return error;
	}
	if(domain->handoff_context)stall=smmu_read(hw,cb+SMMU_CB_SCTLR)&SMMU_SCTLR_CFCFG;
	/*
	 * A reused context keeps its stall policy, but nothing can repair a
	 * request stalled on the previous tables: terminate it, and take the
	 * fault IRQ so the handler terminates the stalls that follow.
	 */
	if(domain->handoff_context){
		uint32_t fsr=smmu_fault_status(smmu_read(hw,cb+SMMU_CB_FSR));
		had_irq=smmu_context_irq_owned(hw,domain->context_bank);
		if((error=smmu_request_handoff_irq(hw,domain->context_bank)))return error;
		if(fsr&SMMU_FSR_SS)(void)smmu_complete_fault(hw,domain->context_bank,fsr,ENOSYS);
	}
	smmu_write(hw,cb+SMMU_CB_SCTLR,0);
	if(domain->has_actlr&&!domain->core.dma_direct)smmu_write(hw,cb+SMMU_CB_ACTLR,domain->actlr);
	if(hw->profile->mmu500){
		/* Keep the CPRE erratum workaround after client-specific ACTLR writes. */
		actlr=smmu_read(hw,cb+SMMU_CB_ACTLR);
		smmu_write(hw,cb+SMMU_CB_ACTLR,actlr&~SMMU_MMU500_ACTLR_CPRE);
		if(smmu_read(hw,cb+SMMU_CB_ACTLR)&SMMU_MMU500_ACTLR_CPRE)
			dev_warn(hw->dev,"context %u prefetch remains enabled",domain->context_bank);
	}
	if(hw->profile->version==ARM_SMMU_V2){
		smmu_write(hw,gr1+SMMU_GR1_CBA2R(domain->context_bank),SMMU_CBA2R_VA64);
		tcr=(64U-domain->table.iova_bits)|SMMU_TCR_EPD1|walk;
		smmu_write(hw,cb+SMMU_CB_TCR2,SMMU_TCR2_SEP_UPSTREAM|SMMU_TCR2_AS|hw->oas_encoding);
	}else tcr=SMMU_TCR_EAE|SMMU_TCR_EPD1|walk;
	smmu_write(hw,gr1+SMMU_GR1_CBAR(domain->context_bank),SMMU_CBAR_TYPE_S1_TRANS_S2_BYPASS|SMMU_CBAR_S1_MEMATTR_WB|SMMU_CBAR_S1_BPSHCFG_NSH);
	if (domain->context_bank < SMMU_MAX_CONTEXTS)
		hw->context_programmed[domain->context_bank] = true;
	if(hw->profile->qcom&&!hw->profile->mmu500)smmu_write(hw,cb+SMMU_CB_ACTLR,SMMU_QCOM_ACTLR_SHAREABLE);
	smmu_write(hw,cb+SMMU_CB_TCR,tcr);
	ttbr=(domain->table.root->dma&ARM_LPAE_ADDR_MASK)|((uint64_t)domain->asid<<48);
	smmu_writeq(hw,cb+SMMU_CB_TTBR0,ttbr);
	smmu_writeq(hw,cb+SMMU_CB_TTBR1,0);
	smmu_write(hw,cb+SMMU_CB_CONTEXTIDR,domain->asid);
	smmu_write(hw,cb+SMMU_CB_MAIR0,(uint32_t)SMMU_MAIR);
	smmu_write(hw,cb+SMMU_CB_MAIR1,(uint32_t)(SMMU_MAIR>>32));
	smmu_write(hw,cb+SMMU_CB_FSR,UINT32_MAX);
	/* New DMA contexts have no recoverable-fault client; retain handoff policy. */
	sctlr=stall|SMMU_SCTLR_S1_ASIDPNE|SMMU_SCTLR_HUPCF|SMMU_SCTLR_CFIE|SMMU_SCTLR_CFRE|SMMU_SCTLR_SHCFG_NSH|SMMU_SCTLR_AFE|SMMU_SCTLR_TRE;
	if(!domain->core.dma_direct)sctlr|=SMMU_SCTLR_M;
	smmu_write(hw,cb+SMMU_CB_SCTLR,sctlr);
	actual_cbar=smmu_read(hw,gr1+SMMU_GR1_CBAR(domain->context_bank));
	actual_sctlr=smmu_read(hw,cb+SMMU_CB_SCTLR);
	/* Some Qualcomm MMU-500 cache and shareability fields are RAZ/WI. */
	if(!smmu_context_mode_valid(actual_cbar,actual_sctlr,domain->core.dma_direct)||
		(!domain->handoff_context&&(actual_sctlr&SMMU_SCTLR_CFCFG))){
		dev_error(
			hw->dev,"context %u essential register readback failed in %s mode: CBAR %#x SCTLR %#x",
			domain->context_bank,domain->core.dma_direct?"stage-1-bypass":"translated",actual_cbar,actual_sctlr
		);
		error=EIO;
		goto out;
	}
	dev_debug(hw->dev,"context %u SCTLR %#x fault mode %s",domain->context_bank,
		actual_sctlr,actual_sctlr&SMMU_SCTLR_CFCFG?"stall":"terminate");
	if(domain->core.dma_direct){
		dev_verbose(hw->dev,"stage-1 bypass context %u programmed with complete translation registers",domain->context_bank);
		error=smmu_global_flush(hw);
		goto out;
	}
	error=smmu_context_flush(domain);
out:
	if(error&&!had_irq)
		smmu_release_context_irq(hw,domain->context_bank);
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

int smmu_find_handoff_context(
	arm_smmu_hw*hw,const iommu_fwspec*specs,unsigned count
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
		if(!stream->valid||!stream->firmware)continue;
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

		if (!valid)
			continue;
		if (!hw->skip_init && !active_dma)
			continue;
		if (!extended)
			smr &= ~SMMU_SMR_VALID;
		stream->id = (uint16_t)(smr & hw->streamid_mask);
		stream->mask = (uint16_t)((smr >> 16) & hw->smr_mask_mask);
		stream->valid = true;
		/* Unowned boot mappings retain only active DMA matches, not faulted slots. */
		stream->boot_preserved = active_dma;
		stream->firmware = hw->skip_init;
		if (stream->firmware) {
			stream->saved_s2cr = s2cr;
			stream->context_bank = (uint8_t)(s2cr & SMMU_S2CR_CBNDX_MASK);
			if (stream->context_bank < hw->num_context_banks &&
			    stream->context_bank < SMMU_MAX_CONTEXTS)
				hw->context_firmware[stream->context_bank/32U] |=
					BIT(stream->context_bank%32U);
			if (!(s2cr & SMMU_S2CR_TYPE_MASK) &&
			    stream->context_bank < hw->num_context_banks)
				hw->context_owned[stream->context_bank] = true;
		}
		preserved++;
	}
	return preserved;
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
			smmu_write(hw,SMMU_GR0_S2CR((unsigned)index),s2cr);
			if(!smmu_stream_programmed(hw,(unsigned)index,sid,mask,s2cr)){
				smmu_write(hw,SMMU_GR0_S2CR((unsigned)index),stream->saved_s2cr);
				return EIO;
			}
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
		smmu_write(hw,SMMU_GR0_S2CR((unsigned)index),s2cr);
		smmu_write_smr(hw, (unsigned int)index, sid, mask, true);
	}else smmu_write(hw,SMMU_GR0_S2CR((unsigned)index),s2cr);
	if(!smmu_stream_programmed(hw,(unsigned)index,sid,mask,s2cr)){
		smmu_write_default_s2cr(hw, (unsigned int)index, stream->valid);
		if (hw->stream_match)
			smmu_write_smr(hw, (unsigned int)index,
				       stream->id, stream->mask, stream->valid);
		return EIO;
	}
	bool boot_preserved = stream->valid && stream->boot_preserved;
	*stream=(arm_smmu_stream){
		.id=sid,
		.mask=mask,
		.refs=1,
		.valid=true,
		.boot_preserved=boot_preserved,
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
	stream->handed_over=true;
	if(stream->firmware){
		smmu_write(hw,SMMU_GR0_S2CR(slot),stream->saved_s2cr);
		return 0;
	}
	/* Without a free bank, physical addresses through a plain bypass. */
	if((r=smmu_allocate_context(hw,hw->num_s2_context_banks,
		hw->num_context_banks,&context))!=0){
		smmu_write_default_s2cr(hw,slot,true);
		return r;
	}
	stream->handoff_context=(uint8_t)context;
	stream->handoff_context_valid=true;
	cb=smmu_context_base(hw,context);
	gr1=smmu_gr1_base(hw);
	smmu_write(hw,cb+SMMU_CB_SCTLR,0);
	smmu_write(hw,gr1+SMMU_GR1_CBA2R(context),SMMU_CBA2R_VA64);
	smmu_write(hw,gr1+SMMU_GR1_CBAR(context),SMMU_CBAR_TYPE_S1_TRANS_S2_BYPASS);
	if (context < SMMU_MAX_CONTEXTS)
		hw->context_programmed[context] = true;
	smmu_write(hw,cb+SMMU_CB_FSR,UINT32_MAX);
	sctlr=SMMU_SCTLR_CFCFG|SMMU_SCTLR_CFIE|SMMU_SCTLR_CFRE;
	if(coherent)sctlr|=SMMU_SCTLR_WACFG_WA|SMMU_SCTLR_RACFG_RA|SMMU_SCTLR_SHCFG_ISH|SMMU_SCTLR_MTCFG|SMMU_SCTLR_MEMATTR_WB;
	smmu_write(hw,cb+SMMU_CB_SCTLR,sctlr);
	s2cr=context|smmu_s2cr_shareability(hw);
	if(hw->extended_ids)s2cr|=SMMU_S2CR_EXIDVALID;
	smmu_write(hw,SMMU_GR0_S2CR(slot),s2cr);
	hw->handoff_streams++;
	if(coherent)hw->handoff_coherent++;
	return 0;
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

void smmu_put_stream(arm_smmu_hw*hw,unsigned slot){
	arm_smmu_stream*stream;
	if(unlikely(!hw||slot>=hw->num_mapping_groups))return;
	stream=&hw->streams[slot];
	if(unlikely(!stream->valid||!stream->refs))return;
	if(--stream->refs)return;
	if(stream->firmware){
		smmu_write(hw,SMMU_GR0_S2CR(slot),stream->saved_s2cr);
		stream->direct=false;
		stream->context_bank=(uint8_t)(stream->saved_s2cr&SMMU_S2CR_CBNDX_MASK);
		return;
	}
	if(stream->boot_preserved){
		smmu_write_default_s2cr(hw,slot,true);
		stream->direct=false;
		stream->context_bank=0;
		return;
	}
	smmu_write_bypass(hw,slot);
	if(hw->stream_match)smmu_write(hw,SMMU_GR0_SMR(slot),0);
	*stream=(arm_smmu_stream){0};
}
