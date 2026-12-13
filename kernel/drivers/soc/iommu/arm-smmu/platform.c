#define TAG "arm-smmu-platform"
#ifdef ACPI_DT_HOST
#include<kernel/firmware/acpi-dt.h>
#else
#include"arm-smmu.h"
#include <kernel/core/boot-trace.h>
#include"../qcom-tbu.h"
#include<kernel/soc/dma.h>
#include<kernel/time/timer.h>
#ifdef CONFIG_FULL_SELFTEST
#include<kernel/tests/selftest.h>
#endif
#include<kernel/core/cmdline.h>

static const arm_smmu_profile profile_v1 = {
	.version = ARM_SMMU_V1, .s2cr_shcfg = true,
};
static const arm_smmu_profile profile_v1_64k = {
	.version = ARM_SMMU_V1_64K, .s2cr_shcfg = true,
};
static const arm_smmu_profile profile_v2 = {
	.version = ARM_SMMU_V2, .s2cr_shcfg = true,
};
static const arm_smmu_profile profile_mmu500 = {
	.version = ARM_SMMU_V2, .mmu500 = true, .s2cr_shcfg = true,
};

static bool smmu_consumer_handoff_bypass(device*consumer){
	return smmu_consumer_dma_direct(consumer);
}

static int smmu_attach(iommu_domain*core,device*consumer,const iommu_fwspec*specs,unsigned count){
	arm_smmu_domain*domain=core?core->private:NULL;
	arm_smmu_attachment*attachment,*existing;
	arm_smmu_hw*hw;
	unsigned processed=0,old_context;
	int handoff;
	bool context_published=false,started=false;
	int r=0;
	if(unlikely(!domain||(hw=domain->hw)==NULL||!consumer||!specs||!count))return EINVAL;
	if((size_t)count>SIZE_MAX/sizeof(*attachment->slots))return EOVERFLOW;
	if(unlikely(!(attachment=zalloc(sizeof(*attachment)))))return ENOMEM;
	attachment->slots=zalloc((size_t)count*sizeof(*attachment->slots));
	if(unlikely(!attachment->slots)){
		free(attachment);
		return ENOMEM;
	}
	attachment->consumer=consumer;
	attachment->domain=core;
	attachment->count=count;
	if(unlikely((r=smmu_lock(hw))!=0))goto fail;
	if(!domain->core.dma_direct&&domain->shared&&hw->shared_domain!=domain){
		r=EINVAL;
		goto out;
	}
	for(existing=hw->attachments;existing;existing=existing->next)if(existing->consumer==consumer){
		r=EEXIST;
		goto out;
	}
	if(unlikely(domain->attach_refs==UINT_MAX)){
		r=EOVERFLOW;
		goto out;
	}
	if((r=smmu_qcom_select_actlr(domain,consumer,specs,count))!=0)goto out;
	if(!domain->attach_refs){
		handoff=smmu_find_handoff_context(hw,specs,count);
		if(handoff>=0){
			old_context=domain->context_bank;
			if((unsigned)handoff>=hw->num_context_banks){
				r=ERANGE;
				goto out;
			}
			if(domain->owns_context&&old_context!=(unsigned)handoff)
				hw->context_owned[old_context]=false;
			domain->context_bank=(uint8_t)handoff;
			domain->asid=(uint16_t)(handoff+1U);
			domain->handoff_context=true;
			domain->owns_context=false;
			if(smmu_consumer_handoff_bypass(consumer)){
				domain->core.dma_direct=true;
				domain->core.aperture_end=UINT64_MAX;
				if(hw->shared_domain==domain)hw->shared_domain=NULL;
			}
			dev_debug(
				consumer,"reusing firmware SMMU context %u%s",domain->context_bank,
				domain->core.dma_direct?" in stage-1 bypass mode":""
			);
		}
		if((r=smmu_program_context(domain))!=0)goto out;
		started=true;
		hw->context_direct[domain->context_bank]=domain->core.dma_direct;
		mem_barrier();
		hw->context_active[domain->context_bank]=true;
		context_published=true;
	}
	for(;processed<count;processed++)
		if((r=smmu_get_stream(domain,&specs[processed],&attachment->slots[processed]))!=0)goto out;
	if((r=smmu_global_flush(hw))!=0)goto out;
	for(unsigned index=0;index<count;index++){
		uint32_t cb=smmu_context_base(hw,domain->context_bank),slot=attachment->slots[index];
		dev_debug(consumer,"SMMU SID %#x slot %u SMR %#x S2CR %#x CB %u SCTLR %#x SCR0 %#x root %#"FMT_H64" mode %s",
			specs[index].args[0],slot,hw->stream_match?smmu_read(hw,SMMU_GR0_SMR(slot)):0,
			smmu_read(hw,SMMU_GR0_S2CR(slot)),domain->context_bank,smmu_read(hw,cb+SMMU_CB_SCTLR),
			smmu_read(hw,SMMU_GR0_SCR0),domain->table.root->dma,domain->core.dma_direct?"stage-1-bypass":"translated");
	}
	{
		uintptr_t trace_base;
		size_t trace_size;

		if (boot_trace_get_range(&trace_base, &trace_size))
			for (unsigned int index = 0; index < count; index++)
				dev_debug(consumer,
					 "SMMU trace SID %#x mask %#x context %u"
					 " direct %u root %#" FMT_H64,
					 specs[index].args[0],
					 specs[index].args_count > 1 ? specs[index].args[1] : 0,
					 domain->context_bank, domain->core.dma_direct,
					 domain->table.root->dma);
	}
	attachment->next=hw->attachments;
	hw->attachments=attachment;
	domain->attach_refs++;
out:
	if(r){
		while(processed)smmu_put_stream(hw,attachment->slots[--processed]);
		if(started&&!domain->handoff_context){
			uint32_t cb=smmu_context_base(hw,domain->context_bank);
			smmu_write(hw,cb+SMMU_CB_SCTLR,0);
		}
		if(smmu_global_flush(hw)!=0)dev_error(hw->dev,"failed to flush context rollback");
		if(context_published){
			hw->context_active[domain->context_bank]=false;
			mem_barrier();
		}
	}
	mutex_unlock(&hw->lock);
	if(!r)return 0;
fail:
	free(attachment->slots);
	free(attachment);
	return r;
}

/* Warsaw KDNET uses physical buffer addresses. */
static bool warsaw_kdnet;
REGISTER_CMDLINE(warsaw_kdnet){
	.key="warsaw_kdnet=",.type=cmd_cb_bool,
	.target.boolean=&warsaw_kdnet,.val_len=sizeof(warsaw_kdnet),
};

/* Restoring S2CR alone leaves the firmware bank walking AuxOS tables.
 * Only change a bank dedicated to the expected physical-address stream. */
static int warsaw_handoff_direct(arm_smmu_domain*d,arm_smmu_attachment*a,uint16_t sid,uint16_t mask){
	arm_smmu_hw*hw=d->hw;
	unsigned bank=d->context_bank;
	if(!d->handoff_context||d->core.dma_direct)return 0;
	if(a->count!=1||d->attach_refs!=1||bank>=hw->num_context_banks)return EBUSY;
	unsigned slot=a->slots[0];
	if(slot>=hw->num_mapping_groups)return EINVAL;
	arm_smmu_stream*s=&hw->streams[slot];
	if(!s->valid||!s->firmware||s->refs!=1||s->id!=sid||s->mask!=mask||
	   (s->saved_s2cr&(SMMU_S2CR_TYPE_MASK|SMMU_S2CR_CBNDX_MASK))!=bank)return EINVAL;
	for(unsigned i=0;i<hw->num_mapping_groups;i++){
		if(i==slot||!hw->streams[i].valid)continue;
		uint32_t other=smmu_read(hw,SMMU_GR0_S2CR(i));
		if((other&(SMMU_S2CR_TYPE_MASK|SMMU_S2CR_CBNDX_MASK))==bank)return EBUSY;
	}
	uint32_t reg=smmu_context_base(hw,bank)+SMMU_CB_SCTLR;
	uint32_t saved=smmu_read(hw,reg);
	/* ExitBootServices repeats the release after the boot debugger. */
	if(a->debug_direct)return saved&SMMU_SCTLR_M?EIO:0;
	if(!(saved&SMMU_SCTLR_M))return EIO;
	/* Match smmu_firmware_stream() cacheability on a coherent master. */
	uint32_t direct=saved&~SMMU_SCTLR_M;
	if(dma_is_coherent(a->consumer)){
		direct&=~(SMMU_SCTLR_SHCFG_NSH|(3U<<24)|(3U<<26));
		direct|=SMMU_SCTLR_WACFG_WA|SMMU_SCTLR_RACFG_RA|SMMU_SCTLR_SHCFG_ISH|
			SMMU_SCTLR_MTCFG|SMMU_SCTLR_MEMATTR_WB;
	}
	smmu_write(hw,reg,direct);
	if(smmu_read(hw,reg)&SMMU_SCTLR_M){
		smmu_write(hw,reg,saved);
		return EIO;
	}
	a->debug_sctlr=saved;
	a->debug_direct=true;
	return 0;
}

static int smmu_handoff_release(iommu_domain*core,device*consumer){
	arm_smmu_domain*domain=core?core->private:NULL;
	arm_smmu_attachment*attachment;
	arm_smmu_hw*hw;
	int r;
	if(!domain||(hw=domain->hw)==NULL||!consumer)return EINVAL;
	if(device_dma_handoff_get_mode()==DEVICE_DMA_HANDOFF_UNMAP&&
		!__atomic_load_n(&consumer->dma_handoff_retained,__ATOMIC_ACQUIRE))return 0;
	if(unlikely((r=smmu_lock(hw))!=0))return r;
	for(attachment=hw->attachments;attachment&&attachment->consumer!=consumer;attachment=attachment->next);
	if(!attachment){
		mutex_unlock(&hw->lock);
		return ENOENT;
	}
	if(warsaw_kdnet&&!strcmp(consumer->id,"dwc3@a600000")){
		r=warsaw_handoff_direct(domain,attachment,0x40,0);
		if(r){
			dev_warn(hw->dev,"KDNET DWC3 context %u unavailable: %d",domain->context_bank,r);
			mutex_unlock(&hw->lock);
			return r;
		}
	}
	bool coherent=dma_is_coherent(consumer);
	for(unsigned index=0;index<attachment->count;index++){
		int error=smmu_firmware_stream(hw,attachment->slots[index],coherent);
		if(error)dev_warn(hw->dev,"%s keeps a plain bypass: %s",consumer->id,strerror(error));
	}
	r=smmu_global_flush(hw);
	mutex_unlock(&hw->lock);
	return r;
}

static int smmu_handoff_restore(iommu_domain*core,device*consumer){
	arm_smmu_domain*domain=core?core->private:NULL;
	arm_smmu_attachment*attachment;
	arm_smmu_hw*hw;
	int r;
	if(!domain||(hw=domain->hw)==NULL||!consumer)return EINVAL;
	if(unlikely((r=smmu_lock(hw))!=0))return r;
	for(attachment=hw->attachments;attachment&&attachment->consumer!=consumer;attachment=attachment->next);
	if(!attachment){
		mutex_unlock(&hw->lock);
		return ENOENT;
	}
	if(attachment->debug_direct){
		uint32_t reg=smmu_context_base(hw,domain->context_bank)+SMMU_CB_SCTLR;
		smmu_write(hw,reg,attachment->debug_sctlr);
		if(!(smmu_read(hw,reg)&SMMU_SCTLR_M)){
			mutex_unlock(&hw->lock);
			return EIO;
		}
		attachment->debug_direct=false;
	}
	for(unsigned index=0;index<attachment->count;index++){
		unsigned slot=attachment->slots[index];
		arm_smmu_stream*stream;
		uint32_t s2cr;
		bool counted=false;
		if(slot>=hw->num_mapping_groups){
			r=ERANGE;
			break;
		}
		stream=&hw->streams[slot];
		if(!stream->valid||!stream->handed_over)continue;
		if(stream->firmware)s2cr=stream->saved_s2cr;
		else{
			if(stream->handoff_context_valid){
				uint32_t cb=smmu_context_base(hw,stream->handoff_context);
				smmu_write(hw,cb+SMMU_CB_SCTLR,0);
				smmu_write(hw,smmu_gr1_base(hw)+SMMU_GR1_CBAR(stream->handoff_context),
					SMMU_CBAR_TYPE_S1_TRANS_S2_BYPASS);
				hw->context_owned[stream->handoff_context]=false;
				stream->handoff_context_valid=false;
				counted=true;
			}
			s2cr=stream->context_bank|
				(hw->profile->s2cr_shcfg?SMMU_S2CR_SHCFG_NSH:0);
			if(hw->extended_ids)s2cr|=SMMU_S2CR_EXIDVALID;
		}
		smmu_write(hw,SMMU_GR0_S2CR(slot),s2cr);
		if(hw->stream_match&&!stream->firmware)
			smmu_write_smr(hw,slot,stream->id,stream->mask,true);
		stream->handed_over=false;
		if(counted&&hw->handoff_streams)hw->handoff_streams--;
	}
	if(!r)r=smmu_global_flush(hw);
	mutex_unlock(&hw->lock);
	return r;
}

static int smmu_detach(iommu_domain*core,device*consumer){
	arm_smmu_domain*domain=core?core->private:NULL;
	arm_smmu_attachment**at,*attachment;
	arm_smmu_hw*hw;
	uint32_t cb;
	int r;
	if(!domain||(hw=domain->hw)==NULL||!consumer)return EINVAL;
	if(unlikely((r=smmu_lock(hw))!=0))return r;
	if (domain->unmap_done) {
		mutex_unlock(&hw->lock);
		return EBUSY;
	}
	for(at=&hw->attachments;(attachment=*at)&&attachment->consumer!=consumer;at=&attachment->next);
	if(!attachment){
		mutex_unlock(&hw->lock);
		return ENOENT;
	}
	for(unsigned index=0;index<attachment->count;index++)smmu_put_stream(hw,attachment->slots[index]);
	*at=attachment->next;
	if(domain->attach_refs)domain->attach_refs--;
	if(!domain->attach_refs&&!domain->handoff_context){
		cb=smmu_context_base(hw,domain->context_bank);
		smmu_write(hw,cb+SMMU_CB_SCTLR,0);
	}
	if(smmu_global_flush(hw)!=0)dev_error(hw->dev,"failed to flush detached context");
	if(!domain->attach_refs&&!domain->handoff_context){
		hw->context_active[domain->context_bank]=false;
		mem_barrier();
	}
	mutex_unlock(&hw->lock);
	free(attachment->slots);
	free(attachment);
	return 0;
}

static int smmu_map_rejected(iommu_domain*core,const char*reason,int error){
	static unsigned reports;
	int saved=errno;
	if(__atomic_fetch_add(&reports,1U,__ATOMIC_RELAXED)<16U)
		log_warn("ARM SMMU map rejected: %s domain %p errno %d",reason,core,error);
	errno=saved;
	return error;
}

static int smmu_map(iommu_domain*core,uint64_t iova,uint64_t paddr,size_t size,unsigned prot){
	arm_smmu_domain*domain=core?core->private:NULL;
	arm_smmu_hw *hw;
	int r;

	if(domain&&domain->core.dma_direct){
		if(iova==paddr)return 0;
		return smmu_map_rejected(core,"direct address mismatch",EINVAL);
	}
	if (!domain)
		return smmu_map_rejected(core,"missing domain",EINVAL);
	hw = domain->hw;
	if (!hw)
		return smmu_map_rejected(core,"missing hardware",EINVAL);
	r = smmu_lock(hw);
	if (r)
		return smmu_map_rejected(core,"hardware lock",r);
	if (domain->unmap_done) {
		r = EBUSY;
		mutex_unlock(&hw->lock);
		return smmu_map_rejected(core,"pending unmap flush",r);
	} else
		r = arm_lpae_map(&domain->table, iova, paddr, size, prot);
	mutex_unlock(&hw->lock);
	return r;
}

static size_t smmu_unmap(iommu_domain*core,uint64_t iova,size_t size){
	arm_smmu_domain*domain=core?core->private:NULL;
	arm_smmu_hw *hw;
	uint64_t start=iova;
	size_t done=0,retained=0,requested=size;
	bool original_retry=false;

	if(domain&&domain->core.dma_direct)return size;
	if (!domain)
		return 0;
	hw = domain->hw;
	if (!hw || smmu_lock(hw))
		return 0;
	if (domain->unmap_done) {
		start=domain->unmap_iova;
		requested=domain->unmap_size;
		retained=domain->unmap_done;
		original_retry=iova==start&&size==requested;
		if(!original_retry&&(iova<start||iova-start!=retained||
			requested<retained||size!=requested-retained))
			goto out;
	}
	if(retained){
		/* Retired ranges must reach the TLB before further progress. */
		if(smmu_context_flush(domain))goto out;
		done=retained;
		domain->unmap_iova=0;
		domain->unmap_size=0;
		domain->unmap_done=0;
		if(original_retry){
			if(done==requested)goto complete;
			iova=start+done;
			size=requested-done;
		}else done=0;
	}
	{
		size_t progress=arm_lpae_unmap(&domain->table,iova,size);
		if(!progress)goto complete;
		done+=progress;
		domain->unmap_iova=original_retry?start:iova;
		domain->unmap_size=original_retry?requested:size;
		domain->unmap_done=done;
	}

	/* Retain deleted PTE progress until its TLB invalidation succeeds. */
	if(smmu_context_flush(domain))done=0;
	else{
		domain->unmap_iova=0;
		domain->unmap_size=0;
		domain->unmap_done=0;
	}
complete:
out:
	mutex_unlock(&hw->lock);
	return done;
}

static uint64_t smmu_iova_to_phys(iommu_domain*core,uint64_t iova){
	arm_smmu_domain*domain=core?core->private:NULL;
	if(domain&&domain->core.dma_direct)return iova;
	if(domain)return arm_lpae_iova_to_phys(&domain->table,iova);
	return UINT64_MAX;
}

static int smmu_get_resv_regions(device*consumer,iommu_resv_region**regions,size_t*count){
	fdt tree;
	of_node region;
	int parent,node,len;
	uint64_t base,size;
	const char*label;
	*regions=NULL;
	*count=0;
	if(!of_is_compatible(&consumer->of,"qcom,smmu_sde_unsec"))return 0;
	if(!(tree=of_node_get_fdt(&consumer->of)))return 0;
	parent=fdt_path_offset(tree,"/reserved-memory");
	if(parent<0)return 0;
	fdt_for_each_subnode(node,tree,parent){
		label=fdt_getprop(tree,node,"label",&len);
		if(!label||len!=sizeof("cont_splash_region")||
			memcmp(label,"cont_splash_region",len))continue;
		region=(of_node){.fdt=consumer->of.fdt,.node=node};
		if(!of_get_reg(&region,0,&base,&size)||!size||base%PAGE_SIZE||
			size>SIZE_MAX-(PAGE_SIZE-1))return EINVAL;
		if(!(*regions=zalloc(sizeof(**regions))))return ENOMEM;
		/* Preserve the bootloader's physical scanout before switching its context. */
		**regions=(iommu_resv_region){
			.iova=base,.physical=base,.size=round_up(size,PAGE_SIZE),
		};
		*count=1;
		return 0;
	}
	return 0;
}

static int smmu_context_bank(iommu_domain*core,unsigned*bank){
	arm_smmu_domain*domain=core?core->private:NULL;
	int error;
	if(!domain||!bank)return EINVAL;
	if((error=smmu_lock(domain->hw)))return error;
	error=domain->attach_refs?0:ENODEV;
	if(!error)*bank=domain->context_bank;
	mutex_unlock(&domain->hw->lock);
	return error;
}

static void smmu_report_translation(arm_smmu_domain*domain){
	arm_smmu_hw*hw=domain->hw;
	arm_lpae_page*page=domain->table.root;
	uint64_t iova=0,pte=0,start,par;
	uint32_t cb=smmu_context_base(hw,domain->context_bank),id0=smmu_read(hw,SMMU_GR0_ID0);
	if(domain->core.dma_direct)return;
	for(unsigned level=domain->table.start_level;page&&level<=3U;level++){
		unsigned i;
		for(i=0;i<ARM_LPAE_ENTRIES;i++)if(page->entries[i]&ARM_LPAE_VALID)break;
		if(i==ARM_LPAE_ENTRIES)return;
		pte=page->entries[i];
		if((pte&3U)!=3U)return;
		iova|=(uint64_t)i<<(ARM_LPAE_PAGE_SHIFT+9U*(3U-level));
		if(level==3U)break;
		for(page=domain->table.pages;page;page=page->next)
			if(page->dma==(pte&ARM_LPAE_ADDR_MASK))break;
	}
	if(!page)return;
	dev_debug(hw->dev,"context %u IOVA %#llx PTE %#llx",domain->context_bank,
		(unsigned long long)iova,(unsigned long long)pte);
	if(hw->profile->qcom&&!hw->disable_atos&&hw->profile->version==ARM_SMMU_V2){
		for(unsigned i=0;i<hw->num_mapping_groups;i++)if(hw->streams[i].refs&&
			hw->streams[i].context_bank==domain->context_bank){
			uint64_t phys;
			int error=qcom_tbu_iova_to_phys(domain,hw->streams[i].id,iova,&phys);
			if(error!=ENODEV){
				dev_debug(hw->dev,"context %u SID %#x IOVA %#llx QCOM PA %#llx error %d",
					domain->context_bank,hw->streams[i].id,(unsigned long long)iova,
					(unsigned long long)phys,error);
				return;
			}
			break;
		}
	}
	if(hw->disable_atos||hw->profile->version!=ARM_SMMU_V2||(id0&SMMU_ID0_ATOSNS)){
		dev_debug(hw->dev,"context %u standard ATOS unavailable (ID0 %#x)",domain->context_bank,id0);
		return;
	}
	mmio_write64(hw->base+cb+SMMU_CB_ATS1PR,iova);
	start=timer_read_milliseconds();
	while(smmu_read(hw,cb+SMMU_CB_ATSR)&SMMU_ATSR_ACTIVE){
		if(timer_read_milliseconds()-start>=2U){
			dev_warn(hw->dev,"context %u ATOS timed out",domain->context_bank);
			return;
		}
		cpu_relax();
	}
	par=mmio_read64(hw->base+cb+SMMU_CB_PAR);
	dev_debug(hw->dev,"context %u IOVA %#llx PTE %#llx ATOS PAR %#llx",
		domain->context_bank,(unsigned long long)iova,(unsigned long long)pte,(unsigned long long)par);
}

static int smmu_report_faults(iommu_domain*core){
	arm_smmu_domain*domain=core?core->private:NULL;
	arm_smmu_hw*hw=domain?domain->hw:NULL;
	uint32_t cb;
	int error;
	if(!hw)return EINVAL;
	if((error=smmu_lock(hw)))return error;
	if(!domain->attach_refs){mutex_unlock(&hw->lock);return ENODEV;}
	for(unsigned i=0;i<hw->clock_count;i++)if(clk_is_enabled(hw->clocks[i])!=1){
		dev_warn(hw->dev,"fault registers unavailable: clock %u disabled",i);
		mutex_unlock(&hw->lock);
		return EHOSTDOWN;
	}
	cb=smmu_context_base(hw,domain->context_bank);
	dev_debug(hw->dev,"global SCR0 %#x ACR %#x ID0 %#x ID1 %#x ID2 %#x",
		smmu_read(hw,SMMU_GR0_SCR0),smmu_read(hw,SMMU_GR0_ACR),smmu_read(hw,SMMU_GR0_ID0),
		smmu_read(hw,SMMU_GR0_ID1),smmu_read(hw,SMMU_GR0_ID2));
	dev_debug(hw->dev,"context %u FSR %#x FAR %#llx GFSR %#x",
		domain->context_bank,smmu_read(hw,cb+SMMU_CB_FSR),
		(unsigned long long)mmio_read64(hw->base+cb+SMMU_CB_FAR),smmu_read(hw,SMMU_GR0_GFSR));
	dev_debug(hw->dev,"context %u SCTLR %#x TCR %#x TTBR0 %#llx MAIR %#x; root %#llx",
		domain->context_bank,smmu_read(hw,cb+SMMU_CB_SCTLR),smmu_read(hw,cb+SMMU_CB_TCR),
		(unsigned long long)mmio_read64(hw->base+cb+SMMU_CB_TTBR0),
		smmu_read(hw,cb+SMMU_CB_MAIR0),(unsigned long long)domain->table.root->dma);
	dev_debug(hw->dev,"context %u ACTLR %#x TCR2 %#x",domain->context_bank,
		smmu_read(hw,cb+SMMU_CB_ACTLR),smmu_read(hw,cb+SMMU_CB_TCR2));
	dev_debug(hw->dev,"context %u CBAR %#x CBA2R %#x",domain->context_bank,
		smmu_read(hw,smmu_gr1_base(hw)+SMMU_GR1_CBAR(domain->context_bank)),
		hw->profile->version==ARM_SMMU_V2?smmu_read(hw,smmu_gr1_base(hw)+SMMU_GR1_CBA2R(domain->context_bank)):0U);
	for(unsigned i=0;i<hw->num_mapping_groups;i++)if(hw->streams[i].refs&&
		hw->streams[i].context_bank==domain->context_bank)
		dev_debug(hw->dev,"context %u SID %#x slot %u SMR %#x S2CR %#x",
			domain->context_bank,hw->streams[i].id,i,hw->stream_match?smmu_read(hw,SMMU_GR0_SMR(i)):0U,
			smmu_read(hw,SMMU_GR0_S2CR(i)));
	smmu_report_translation(domain);
	mutex_unlock(&hw->lock);
	return 0;
}

const iommu_ops smmu_ops={
	.domain_alloc=smmu_domain_alloc,
	.domain_free=smmu_domain_free,
	.attach_dev=smmu_attach,
	.detach_dev=smmu_detach,
	.handoff_release=smmu_handoff_release,
	.handoff_restore=smmu_handoff_restore,
	.map=smmu_map,
	.unmap=smmu_unmap,
	.iova_to_phys=smmu_iova_to_phys,
	.flush_all=smmu_flush_all,
	.get_resv_regions=smmu_get_resv_regions,
	.context_bank=smmu_context_bank,
	.report_faults=smmu_report_faults,
	.firmware_translates=smmu_firmware_translates,
};

static int smmu_request_irq(arm_smmu_hw*hw,unsigned irq,irq_type type,uint16_t owner){
	int r;
	for(unsigned index=0;index<hw->irq_count;index++)if(hw->irqs[index]==irq){
		if(hw->irq_owner[index]==owner)return 0;
		break;
	}
	if(hw->irq_count>=SMMU_MAX_IRQS)return E2BIG;
	for(unsigned index=0;index<hw->irq_count;index++)if(hw->irqs[index]==irq){
		unsigned slot=hw->irq_count++;
		hw->irqs[slot]=irq;
		hw->irq_owner[slot]=owner;
		hw->irq_claims[slot]=0U;
		return 0;
	}
	if((r=irq_register_exclusive(irq,smmu_fault_irq,hw,"arm-smmu")))
		return r==EEXIST||r==EBUSY?EBUSY:r;
	if((r=irq_set_type(irq,type))){
		(void)irq_unregister_handler(irq,smmu_fault_irq,hw);
		return r;
	}
	unsigned index=hw->irq_count++;
	hw->irqs[index]=irq;
	hw->irq_owner[index]=owner;
	hw->irq_claims[index]=0U;
	irq_enable(irq);
	return 0;
}

bool smmu_context_irq_owned(arm_smmu_hw*hw,unsigned context){
	if(!hw||context>=SMMU_MAX_CONTEXTS)return false;
	for(unsigned index=0;index<hw->irq_count;index++)
		if(hw->irq_owner[index]==(uint16_t)context&&!hw->irq_claims[index])return true;
	return false;
}

void smmu_release_context_irq(arm_smmu_hw*hw,unsigned context){
	if(!hw||context>=SMMU_MAX_CONTEXTS)return;
	unsigned index=0;
	while(index<hw->irq_count){
		unsigned irq,last;
		if(hw->irq_owner[index]!=(uint16_t)context){
			index++;
			continue;
		}
		irq=hw->irqs[index];
		last=--hw->irq_count;
		hw->irqs[index]=hw->irqs[last];
		hw->irq_owner[index]=hw->irq_owner[last];
		hw->irq_claims[index]=hw->irq_claims[last];
		hw->irqs[last]=0U;
		hw->irq_owner[last]=SMMU_IRQ_GLOBAL;
		hw->irq_claims[last]=0U;
		unsigned other=0;
		for(;other<hw->irq_count;other++)if(hw->irqs[other]==irq)break;
		if(other==hw->irq_count){
			irq_disable(irq);
			(void)irq_unregister_handler(irq,smmu_fault_irq,hw);
		}
	}
}

void smmu_release_irqs(arm_smmu_hw*hw){
	smmu_fault_stop(hw);
	for(unsigned index=0;index<hw->irq_count;index++){
		unsigned other=0;
		for(;other<index;other++)if(hw->irqs[other]==hw->irqs[index])break;
		if(other<index)continue;
		irq_disable(hw->irqs[index]);
		(void)irq_unregister_handler(hw->irqs[index],smmu_fault_irq,hw);
	}
	memzero(hw->irq_claims,sizeof(hw->irq_claims));
	hw->irq_count=0;
}

int smmu_request_context_irq(arm_smmu_hw*hw,unsigned context){
	irq_type type;
	unsigned index,irq;
	int r;
	if(!hw||context>=hw->num_context_banks)return EINVAL;
	if(context>=SMMU_MAX_CONTEXTS)return E2BIG;
	if(hw->context_firmware[context/32U]&BIT(context%32U))return EBUSY;
	if(!hw->context_irqs)return 0;
	if(hw->context_irq_base>=hw->irq_dt_count||
	   context>=hw->irq_dt_count-hw->context_irq_base)return ERANGE;
	index=hw->context_irq_base+context;
	if(index>INT_MAX)return EOVERFLOW;
	if((r=of_irq_get(&hw->dev->of,(int)index,&irq,&type)))return r;
	return smmu_request_irq(hw,irq,type,(uint16_t)context);
}

/*
 * A reused firmware context now translates through AuxOS tables, so its
 * faults are AuxOS's to complete although firmware set the context up.
 */
int smmu_request_handoff_irq(arm_smmu_hw*hw,unsigned context){
	uint32_t bit;
	int r;
	if(!hw||context>=hw->num_context_banks)return EINVAL;
	if(context>=SMMU_MAX_CONTEXTS)return E2BIG;
	bit=BIT(context%32U)&hw->context_firmware[context/32U];
	hw->context_firmware[context/32U]&=~bit;
	r=smmu_request_context_irq(hw,context);
	hw->context_firmware[context/32U]|=bit;
	return r;
}

int smmu_setup_irqs(arm_smmu_hw*hw){
	unsigned irqs[SMMU_MAX_IRQS];
	irq_type types[SMMU_MAX_IRQS];
	unsigned count,registered;
	uint32_t global;
	int r;
	if(!hw->fault_queue)return EPROBE_DEFER;
	if((r=of_irq_get_array(&hw->dev->of,irqs,types,SMMU_MAX_IRQS,&count)))return r;
	r=of_read_u32(&hw->dev->of,"#global-interrupts",&global);
	if(!r){
		if(global>SMMU_MAX_IRQS||hw->num_context_banks>SMMU_MAX_CONTEXTS)
			return E2BIG;
		if(hw->num_context_banks>SMMU_MAX_IRQS-global)return E2BIG;
		if(global>count||hw->num_context_banks>count-global)return EINVAL;
		hw->context_irq_base=global;
		hw->context_irqs=true;
		registered=global;
	}else if(r==ENOENT)registered=count;
	else return r;
	hw->irq_dt_count=count;
	for(unsigned index=0;index<registered;index++){
		if((r=smmu_request_irq(hw,irqs[index],types[index],SMMU_IRQ_GLOBAL))){
			smmu_release_irqs(hw);
			return r;
		}
	}
	return 0;
}

static void smmu_release_clocks(arm_smmu_hw*hw){
	while(hw->clock_count){
		clk*clock=hw->clocks[--hw->clock_count];
		clk_disable_unprepare(clock);
		clk_put(clock);
	}
	free(hw->clocks);
	hw->clocks=NULL;
}

static int smmu_prepare_clocks(arm_smmu_hw*hw){
	int count,r;
	count=of_count_phandle_with_args(&hw->dev->of,"clocks","#clock-cells");
	if(count<0){
		if(count==-ENOENT)return 0;
		return -count;
	}
	if(!count)return 0;
	if(unlikely(!(hw->clocks=zalloc((size_t)count*sizeof(*hw->clocks)))))return ENOMEM;
	for(int index=0;index<count;index++){
		clk*clock=clk_get_index(hw->dev,(unsigned)index);
		if(!clock){
			r=errno;
			if(!r)r=EPROBE_DEFER;
			goto fail;
		}
		hw->clocks[hw->clock_count++]=clock;
		if((r=clk_prepare_enable(clock))!=0)goto fail;
	}
	return 0;
fail:
	smmu_release_clocks(hw);
	return r;
}

static void smmu_probe_smr_masks(arm_smmu_hw *hw)
{
	uint32_t value;
	unsigned int index;

	if (!hw->stream_match)
		return;
	for (index = 0; index < hw->num_mapping_groups; index++)
		if (!hw->streams[index].valid)
			break;
	if (index == hw->num_mapping_groups)
		return;
	smmu_write(hw, SMMU_GR0_SMR(index), hw->streamid_mask);
	value = smmu_read(hw, SMMU_GR0_SMR(index));
	hw->streamid_mask &= value & UINT16_MAX;
	smmu_write(hw, SMMU_GR0_SMR(index), hw->streamid_mask << 16);
	value = smmu_read(hw, SMMU_GR0_SMR(index));
	hw->smr_mask_mask = (value >> 16) & hw->streamid_mask;
	smmu_write(hw, SMMU_GR0_SMR(index), 0);
}

static int smmu_probe_config(arm_smmu_hw*hw){
	uint32_t id0,id1,id2,scr0,gfsr;
	uint32_t legacy_id_mask;
	unsigned pa_bits,preserved;
	int r;
	if(smmu_check(hw,SMMU_GR0_TLBGSTATUS,sizeof(uint32_t))!=0)return ERANGE;
	id0=smmu_read(hw,SMMU_GR0_ID0);
	if(!(id0&SMMU_ID0_S1TS))return ENOTSUP;
	hw->stream_match=!!(id0&SMMU_ID0_SMS);
	hw->extended_ids_supported = hw->profile->version == ARM_SMMU_V2 &&
				     (id0 & SMMU_ID0_EXIDS) != 0;
	scr0 = smmu_read(hw, SMMU_GR0_SCR0);
	hw->extended_ids = hw->extended_ids_supported && (scr0 & SMMU_SCR0_EXIDENABLE);
	/* NUMSIDB is not the legacy width when extended IDs are implemented. */
	legacy_id_mask = hw->extended_ids_supported ? SMMU_LEGACY_STREAMID_MASK :
			 (uint32_t)(BIT((id0 & SMMU_ID0_NUMSIDB) >> 9) - 1U);
	hw->streamid_mask = hw->extended_ids ? UINT16_MAX : legacy_id_mask;
	hw->num_mapping_groups = hw->stream_match ? (id0 & SMMU_ID0_NUMSMRG) :
		(hw->extended_ids_supported ? UINT16_MAX : legacy_id_mask) + 1U;
	if(!hw->num_mapping_groups||hw->num_mapping_groups>UINT16_MAX+1U)return ENODEV;
	id1=smmu_read(hw,SMMU_GR0_ID1);
	hw->pgshift=(id1&SMMU_ID1_PAGESIZE)?16U:12U;
	if(hw->profile->version==ARM_SMMU_V1_64K)hw->pgshift=16U;
	hw->numpage=BIT(((id1&SMMU_ID1_NUMPAGENDXB)>>28)+1U);
	hw->num_context_banks=id1&SMMU_ID1_NUMCB;
	hw->num_s2_context_banks=(id1&SMMU_ID1_NUMS2CB)>>16;
	if((r=smmu_qcom_limit_context_banks(hw))!=0)return r;
	if(!hw->num_context_banks||hw->num_s2_context_banks>=hw->num_context_banks)return ENODEV;
	id2=smmu_read(hw,SMMU_GR0_ID2);
	if(hw->profile->version==ARM_SMMU_V2&&!(id2&SMMU_ID2_PTFS_4K))return ENOTSUP;
	hw->oas_encoding=(uint8_t)MIN((id2&SMMU_ID2_OAS)>>4,5U);
	pa_bits=smmu_size_bits(hw->oas_encoding);
	hw->pa_mask=pa_bits>=64U?UINT64_MAX:BIT(pa_bits)-1U;
	hw->iova_bits=hw->profile->version==ARM_SMMU_V2?
		smmu_limit_iova_bits(smmu_size_bits((id2&SMMU_ID2_UBS)>>8),hw->three_level):32U;
	hw->vmid16=!!(id2&SMMU_ID2_VMID16);
	hw->smr_mask_mask = hw->streamid_mask;
	if(smmu_check(hw,smmu_context_base(hw,hw->num_context_banks-1U)+SMMU_CB_TLBSTATUS,sizeof(uint32_t))!=0)return ERANGE;
	hw->streams = zalloc(sizeof(*hw->streams) * hw->num_mapping_groups);
	if (unlikely(!hw->streams))
		return ENOMEM;
	if (hw->hyp_mediated)
		dev_info(hw->dev, "hypervisor-mediated SMMU: no stage-2 bypass, unused streams fault");
	if (!hw->skip_init && !hw->hyp_mediated) {
		r = smmu_qcom_configure_bypass(hw);
		if (r)
			return r;
	}
	/* Under Gunyah the previous OS's matches point at its own context banks: drop them all. */
	preserved = (hw->hyp_mediated && !hw->skip_init) ? 0 : smmu_preserve_firmware_streams(hw);
	if (!hw->skip_init && !preserved) {
		hw->extended_ids = hw->extended_ids_supported;
		hw->streamid_mask = hw->extended_ids ? UINT16_MAX : legacy_id_mask;
		hw->smr_mask_mask = hw->streamid_mask;
	}
	if(!hw->skip_init){
		gfsr=smmu_read(hw,SMMU_GR0_GFSR);
		if(gfsr)smmu_write(hw,SMMU_GR0_GFSR,gfsr);
		for (unsigned int index = 0; index < hw->num_mapping_groups; index++) {
			arm_smmu_stream *stream = &hw->streams[index];

			smmu_write_default_s2cr(hw, index, stream->valid);
			if (hw->stream_match)
				smmu_write_smr(hw, index, stream->id,
					       stream->mask, stream->valid);
		}
	}
	if (hw->skip_init)
		dev_info(hw->dev,
			 "preserving %u firmware SMMU stream mappings and context configuration",
			 preserved);
	else if (preserved)
		dev_info(hw->dev, "preserving %u firmware SMMU stream matches in bypass",
			 preserved);
	if (!hw->skip_init) {
		for (unsigned int index = 0; index < hw->num_context_banks; index++) {
			uint32_t cb = smmu_context_base(hw, index);

			smmu_write(hw, cb + SMMU_CB_SCTLR, 0);
			smmu_write(hw, cb + SMMU_CB_FSR, UINT32_MAX);
		}
		smmu_global_invalidate(hw);
	}
	if((r=smmu_apply_impl_reset(hw))!=0)return r;
	scr0=smmu_read(hw,SMMU_GR0_SCR0);
	scr0|=SMMU_SCR0_GFRE|SMMU_SCR0_GFIE|SMMU_SCR0_GCFGFRE|SMMU_SCR0_GCFGFIE|SMMU_SCR0_PTM|SMMU_SCR0_VMIDPNE;
	scr0&=~(SMMU_SCR0_CLIENTPD|SMMU_SCR0_USFCFG);
	if(hw->hyp_mediated)scr0|=SMMU_SCR0_USFCFG;
	if(hw->vmid16)scr0|=SMMU_SCR0_VMID16EN;
	scr0 &= ~SMMU_SCR0_EXIDENABLE;
	if (hw->extended_ids)
		scr0 |= SMMU_SCR0_EXIDENABLE;
	if (!hw->skip_init) {
		r = smmu_global_sync(hw);
		if (r)
			return r;
	}
	smmu_write(hw,SMMU_GR0_SCR0,scr0);
	hw->configured=true;
	if (!hw->skip_init)
		smmu_probe_smr_masks(hw);
	if((r=smmu_apply_impl_defs(hw))!=0)return r;
	if (hw->skip_init || hw->impl_def_count)
		r = smmu_global_flush(hw);
	return r;
}

static void smmu_disable(arm_smmu_hw*hw){
	if(!hw||!hw->configured)return;
	/* Match Linux shutdown: reject transactions before clocks and software-owned stream state disappear. */
	smmu_write(hw,SMMU_GR0_SCR0,SMMU_SCR0_CLIENTPD);
	hw->configured=false;
}

static void smmu_handoff_unmap_slot(arm_smmu_hw *hw, unsigned int slot);

static void smmu_handoff_keep_active(arm_smmu_hw *hw, bool retained_only)
{
	for (arm_smmu_attachment *attachment = hw->attachments; attachment; attachment = attachment->next) {
		bool coherent = dma_is_coherent(attachment->consumer);
		bool retained = __atomic_load_n(&attachment->consumer->dma_handoff_retained, __ATOMIC_ACQUIRE);
		bool stopped = __atomic_load_n(&attachment->consumer->dma_stopped, __ATOMIC_ACQUIRE);

		/* Retained scanout already uses the physical framebuffer address.
		 * The next OS may reuse the AuxOS translation tables. Switch only
		 * the dedicated non-secure display bank at final handoff. */
		fdt tree = of_node_get_fdt(&attachment->consumer->of);
		if (warsaw_kdnet && stopped && attachment->domain && attachment->domain->private &&
		    tree && !fdt_node_check_compatible(tree, 0, "qcom,sun") &&
		    !strcmp(attachment->consumer->id, "ufshc@1d84000")) {
			int error = warsaw_handoff_direct(attachment->domain->private, attachment, 0x60, 0);
			if (error)
				dev_warn(hw->dev, "UFS DMA context unavailable: %d", error);
		}
		if (retained && attachment->domain && attachment->domain->private && tree &&
		    !fdt_node_check_compatible(tree, 0, "qcom,sun") &&
		    of_is_compatible(&attachment->consumer->of, "qcom,smmu_sde_unsec")) {
			int error = warsaw_handoff_direct(attachment->domain->private, attachment, 0x800, 2);
			if (error)
				dev_warn(hw->dev, "display DMA context unavailable: %d", error);
		}

		for (unsigned int index = 0; index < attachment->count; index++) {
			unsigned int slot = attachment->slots[index];
			bool preserved = slot < hw->num_mapping_groups && hw->streams[slot].boot_preserved;
			int error;

			if (retained_only && !retained && !preserved)
				continue;
			if (stopped && !retained && !preserved) {
				if (slot < hw->num_mapping_groups && hw->streams[slot].firmware) {
					error = smmu_firmware_stream(hw, slot, coherent);
					if (error)
						dev_warn(hw->dev, "%s keeps a plain bypass: %s",
							 attachment->consumer->id, strerror(error));
					continue;
				}
				smmu_handoff_unmap_slot(hw, slot);
				continue;
			}
			error = smmu_firmware_stream(hw, slot, coherent);
			if (error)
				dev_warn(hw->dev, "%s keeps a plain bypass: %s", attachment->consumer->id,
					 strerror(error));
		}
	}
}

static void smmu_handoff_unmap_slot(arm_smmu_hw *hw, unsigned int slot)
{
	arm_smmu_stream *stream;

	if (unlikely(!hw || slot >= hw->num_mapping_groups))
		return;
	stream = &hw->streams[slot];
	if (stream->handed_over)
		return;
	if (hw->stream_match)
		smmu_write(hw, SMMU_GR0_SMR(slot), 0);
	/*
	 * On Qualcomm virtual SMMUs (including qcom,skip-init where bypass
	 * detection is skipped), leave unmapped slots faulting instead of
	 * pointing at bypass or an HLOS context bank so a next OS can write
	 * non-HLOS stream IDs into SMR before S2CR.
	 */
	if (hw->qcom_bypass_quirk || (hw->profile && hw->profile->qcom))
		smmu_write_fault(hw, slot);
	else
		smmu_write_bypass(hw, slot);
	if (stream->valid) {
		stream->handed_over = true;
		hw->handoff_unmapped++;
	}
}

static void smmu_handoff_reset_contexts(arm_smmu_hw *hw)
{
	bool kept[SMMU_MAX_CONTEXTS] = {0};
	uint32_t gr1 = smmu_gr1_base(hw);

	for (unsigned int slot = 0; slot < hw->num_mapping_groups; slot++) {
		uint32_t s2cr;
		unsigned int cb;

		if (!hw->streams[slot].valid || !hw->streams[slot].handed_over)
			continue;
		s2cr = smmu_read(hw, SMMU_GR0_S2CR(slot));
		if (s2cr & SMMU_S2CR_TYPE_MASK)
			continue;
		cb = s2cr & SMMU_S2CR_CBNDX_MASK;
		if (cb < SMMU_MAX_CONTEXTS)
			kept[cb] = true;
	}
	for (unsigned int cb = hw->num_s2_context_banks;
	     cb < hw->num_context_banks && cb < SMMU_MAX_CONTEXTS; cb++) {
		uint32_t base = smmu_context_base(hw, cb);

		if (!hw->context_programmed[cb] || kept[cb] ||
		    (hw->context_firmware[cb / 32U] & BIT(cb % 32U)))
			continue;
		if (smmu_check(hw, base + SMMU_CB_FSR, sizeof(uint32_t)) == 0) {
			smmu_write(hw, base + SMMU_CB_SCTLR, 0);
			smmu_write(hw, base + SMMU_CB_FSR, UINT32_MAX);
		}
		if (smmu_check(hw, gr1 + SMMU_GR1_CBAR(cb), sizeof(uint32_t)) == 0)
			smmu_write(hw, gr1 + SMMU_GR1_CBAR(cb), SMMU_CBAR_TYPE_S1_TRANS_S2_BYPASS);
	}
}

static int smmu_handoff_stop(device *dev)
{
	arm_smmu_hw *hw = dev->data;
	bool next_owns_smmu = device_dma_handoff_get_mode() == DEVICE_DMA_HANDOFF_UNMAP;
	bool qcom_smmu = hw->qcom_bypass_quirk || (hw->profile && hw->profile->qcom);

	/* Leave bypass contexts for consumers that may still master. */
	smmu_handoff_keep_active(hw, next_owns_smmu);
	for (unsigned int index = 0; index < hw->num_mapping_groups; index++) {
		int error;

		if (hw->streams[index].handed_over)
			continue;
		if ((next_owns_smmu || (qcom_smmu && !hw->streams[index].valid)) &&
		    !hw->streams[index].firmware &&
		    !hw->streams[index].boot_preserved) {
			smmu_handoff_unmap_slot(hw, index);
			continue;
		}
		error = smmu_firmware_stream(hw, index, false);

		if (error)
			dev_warn(hw->dev, "stream %#x keeps a plain bypass: %s",
				 hw->streams[index].id, strerror(error));
	}
	if (next_owns_smmu || qcom_smmu)
		smmu_handoff_reset_contexts(hw);
	(void)smmu_global_flush(hw);
	if (hw->handoff_streams || hw->handoff_unmapped)
		dev_debug(hw->dev, "handoff: %u streams in bypass contexts, %u coherent, %u unmapped",
			 hw->handoff_streams, hw->handoff_coherent, hw->handoff_unmapped);
	smmu_disable(hw);
	return 0;
}

#ifdef CONFIG_FULL_SELFTEST
int smmu_test_probe_config(arm_smmu_hw*hw){
	return smmu_probe_config(hw);
}

int smmu_test_handoff_stop(arm_smmu_hw*hw){
	return smmu_handoff_stop(hw->dev);
}

static int smmu_handoff_test_mode(device_dma_handoff_mode mode, const char *name)
{
	const uint32_t firmware_s2cr = 0;
	const uint32_t firmware_smr = SMMU_SMR_VALID | 0x21U;
	const uint32_t translated_s2cr = SMMU_S2CR_SHCFG_NSH;
	arm_smmu_stream streams[] = {
		{.valid = true, .id = 0x20},
		{.valid = true, .id = 0x21, .firmware = true, .saved_s2cr = firmware_s2cr},
		{.valid = true, .id = 0x22},
		{.valid = true, .id = 0x23},
		{.valid = true, .id = 0x24},
		{.valid = true, .id = 0x25, .boot_preserved = true},
		{.valid = true, .id = 0x26, .boot_preserved = true},
	};
	unsigned slots[] = {0, 1};
	unsigned retained_slots[] = {3};
	unsigned release_slots[] = {4};
	unsigned boot_slots[] = {5};
	arm_smmu_attachment boot_attachment = {.slots = boot_slots, .count = ARRAY_SIZE(boot_slots)};
	arm_smmu_attachment release_attachment = {
		.slots = release_slots,
		.count = ARRAY_SIZE(release_slots),
		.next = &boot_attachment,
	};
	arm_smmu_attachment retained_attachment = {
		.slots = retained_slots,
		.count = ARRAY_SIZE(retained_slots),
		.next = &release_attachment,
	};
	arm_smmu_attachment attachment = {
		.slots = slots,
		.count = ARRAY_SIZE(slots),
		.next = &retained_attachment,
	};
	arm_smmu_domain domain = {0};
	arm_smmu_domain release_domain = {0};
	bool unmap = mode == DEVICE_DMA_HANDOFF_UNMAP;
	arm_smmu_hw *hw = zalloc(sizeof(*hw));
	device *dev = zalloc(sizeof(*dev));
	device *retained_dev = zalloc(sizeof(*retained_dev));
	device *release_dev = zalloc(sizeof(*release_dev));
	device *boot_dev = zalloc(sizeof(*boot_dev));
	int error = ENOMEM;

	if (!hw || !dev || !retained_dev || !release_dev || !boot_dev)
		goto out;
	hw->size = 9U << 12;
	hw->base = zalloc(hw->size);
	if (!hw->base)
		goto out;
	mutex_init(&hw->lock, "arm-smmu-test");
	dev->data = hw;
	retained_dev->dma_stopped = true;
	retained_dev->dma_handoff_retained = true;
	release_dev->dma_stopped = true;
	release_dev->dma_handoff_retained = true;
	boot_dev->dma_stopped = true;
	attachment.consumer = dev;
	attachment.domain = &domain.core;
	retained_attachment.consumer = retained_dev;
	release_attachment.consumer = release_dev;
	boot_attachment.consumer = boot_dev;
	hw->dev = dev;
	hw->profile = &profile_v2;
	hw->configured = true;
	hw->stream_match = true;
	hw->streams = streams;
	hw->attachments = &attachment;
	hw->pgshift = 12;
	hw->numpage = 2;
	hw->num_context_banks = 7;
	hw->num_s2_context_banks = 1;
	hw->context_owned[0] = true;
	domain.hw = hw;
	domain.core.private = &domain;
	domain.context_bank = 0;
	domain.attach_refs = 1;
	hw->num_mapping_groups = ARRAY_SIZE(streams);
	release_domain.hw = hw;
	release_domain.core.private = &release_domain;
	for (unsigned int i = 0; i < ARRAY_SIZE(streams); i++)
		smmu_write_smr(hw, i, streams[i].id, 0, true);
	/* The firmware stream is still matched, but its context was repointed. */
	smmu_write(hw, SMMU_GR0_S2CR(1), 2U);
	device_dma_handoff_set_mode(mode);
	if(!unmap){
		error=smmu_handoff_release(&domain.core,dev);
		if(!error)error=smmu_handoff_restore(&domain.core,dev);
		if(error||streams[0].handed_over||streams[1].handed_over||
				smmu_read(hw,SMMU_GR0_S2CR(0))!=
					(domain.context_bank|translated_s2cr)||
			smmu_read(hw,SMMU_GR0_S2CR(1))!=firmware_s2cr){
			log_error("%s: reversible handoff did not restore translated streams",name);
			error=EIO;
		}
	}
	else error=0;
	if(error)goto out;
	error = smmu_handoff_release(&release_domain.core, release_dev);
	if (error)
		goto out;
	if (!streams[4].handed_over) {
		log_error("%s: retained stream %#x was not released to a bypass context", name, streams[4].id);
		error = EIO;
		goto out;
	}
	error = smmu_handoff_stop(dev);
	if (error)
		goto out;
	if (smmu_read(hw, SMMU_GR0_SMR(1)) != firmware_smr ||
	    smmu_read(hw, SMMU_GR0_S2CR(1)) != firmware_s2cr) {
		log_error("%s: firmware stream was not restored smr=%#x s2cr=%#x",
			name,smmu_read(hw,SMMU_GR0_SMR(1)),smmu_read(hw,SMMU_GR0_S2CR(1)));
		error = EIO;
	}
	for (unsigned int i = 0; i < 3U; i += 2) {
		uint32_t smr = smmu_read(hw, SMMU_GR0_SMR(i));
		uint32_t s2cr = smmu_read(hw, SMMU_GR0_S2CR(i));
		uint32_t expected = unmap ? 0 : SMMU_SMR_VALID | streams[i].id;
		uint32_t type = unmap ? SMMU_S2CR_TYPE_BYPASS : 0;
		unsigned int context = s2cr & SMMU_S2CR_CBNDX_MASK;

		if (smr != expected || (s2cr & SMMU_S2CR_TYPE_MASK) != type ||
		    (!unmap && (context >= hw->num_context_banks ||
		       (smmu_read(hw, smmu_context_base(hw, context) + SMMU_CB_SCTLR) & SMMU_SCTLR_M)))) {
			log_error("%s: non-firmware stream %#x has SMR %#x S2CR %#x expected %#x type %#x",
				name,streams[i].id,smr,s2cr,expected,type);
			error = EIO;
		}
	}
	for (unsigned int i = 3U; i < ARRAY_SIZE(streams); i++) {
		uint32_t smr = smmu_read(hw, SMMU_GR0_SMR(i));
		uint32_t s2cr = smmu_read(hw, SMMU_GR0_S2CR(i));
		unsigned int context = s2cr & SMMU_S2CR_CBNDX_MASK;

		if (smr != (SMMU_SMR_VALID | streams[i].id) || (s2cr & SMMU_S2CR_TYPE_MASK) != 0 ||
		    context >= hw->num_context_banks ||
		    (smmu_read(hw, smmu_context_base(hw, context) + SMMU_CB_SCTLR) & SMMU_SCTLR_M)) {
			log_error("%s: preserved stream %#x has SMR %#x S2CR %#x", name, streams[i].id, smr, s2cr);
			error = EIO;
		}
	}
	if (!error)
		log_debug("%s: stream handoff checks passed", name);
out:
	if (hw)
		free(hw->base);
	free(hw);
	free(dev);
	free(retained_dev);
	free(release_dev);
	free(boot_dev);
	return error;
}

static int smmu_handoff_test_qcom_unmap(void)
{
	static const arm_smmu_profile qcom_500 = {
		.version = ARM_SMMU_V2,
		.qcom = true,
		.mmu500 = true,
		.qsmmuv500 = true,
	};
	arm_smmu_stream streams[] = {
		{.valid = true, .id = 0x0, .context_bank = 0},
		{.valid = false},
		{.valid = true, .id = 0x5, .context_bank = 1},
		{.valid = true, .id = 0x800, .boot_preserved = true},
	};
	arm_smmu_hw *hw = zalloc(sizeof(*hw));
	device *dev = zalloc(sizeof(*dev));
	const uint32_t nested_hlos_cbar = 0x00030003U;
	int error = ENOMEM;

	if (!hw || !dev)
		goto out;
	hw->size = 10U << 12;
	hw->base = zalloc(hw->size);
	if (!hw->base)
		goto out;
	mutex_init(&hw->lock, "arm-smmu-qcom-test");
	dev->data = hw;
	hw->dev = dev;
	hw->profile = &qcom_500;
	hw->configured = true;
	hw->stream_match = true;
	hw->qcom_bypass_quirk = true;
	hw->bypass_context_bank = 5;
	hw->streams = streams;
	hw->pgshift = 12;
	hw->numpage = 2;
	hw->num_context_banks = 6;
	hw->num_mapping_groups = ARRAY_SIZE(streams);
	hw->context_owned[0] = true;
	hw->context_owned[1] = true;
	hw->context_owned[5] = true;
	hw->context_programmed[0] = true;
	hw->context_programmed[1] = true;
	hw->context_programmed[5] = true;
	/* Unused slot 1 starts pointing at the HLOS bypass bank, as probe leaves it. */
	smmu_write(hw, SMMU_GR0_S2CR(0), 0U);
	smmu_write_smr(hw, 0, streams[0].id, 0, true);
	smmu_write(hw, SMMU_GR0_S2CR(1), hw->bypass_context_bank);
	smmu_write_smr(hw, 1, 0, 0, false);
	smmu_write(hw, SMMU_GR0_S2CR(2), 1U);
	smmu_write_smr(hw, 2, streams[2].id, 0, true);
	smmu_write(hw, SMMU_GR0_S2CR(3), hw->bypass_context_bank);
	smmu_write_smr(hw, 3, streams[3].id, 0, true);
	for (unsigned int cb = 0; cb < hw->num_context_banks; cb++) {
		if (!hw->context_programmed[cb])
			continue;
		smmu_write(hw, smmu_context_base(hw, cb) + SMMU_CB_SCTLR, SMMU_SCTLR_M);
		smmu_write(hw, smmu_gr1_base(hw) + SMMU_GR1_CBAR(cb), nested_hlos_cbar);
	}
	device_dma_handoff_set_mode(DEVICE_DMA_HANDOFF_UNMAP);
	error = smmu_handoff_stop(dev);
	if (error)
		goto out;
	/* Boot-preserved stream must stay active in its allocated bypass context. */
	uint32_t kept_smr = smmu_read(hw, SMMU_GR0_SMR(3));
	uint32_t kept_s2cr = smmu_read(hw, SMMU_GR0_S2CR(3));
	unsigned int kept_cb = kept_s2cr & SMMU_S2CR_CBNDX_MASK;

	if (kept_smr != (SMMU_SMR_VALID | 0x800U) || (kept_s2cr & SMMU_S2CR_TYPE_MASK) != 0 ||
	    kept_cb >= hw->num_context_banks ||
	    (smmu_read(hw, smmu_context_base(hw, kept_cb) + SMMU_CB_SCTLR) & SMMU_SCTLR_M) ||
	    smmu_read(hw, smmu_gr1_base(hw) + SMMU_GR1_CBAR(kept_cb)) != SMMU_CBAR_TYPE_S1_TRANS_S2_BYPASS) {
		log_error("qcom unmap: preserved stream 0x800 has SMR %#x S2CR %#x", kept_smr, kept_s2cr);
		error = EIO;
	}
	/* Unmapped and unused slots must be FAULT so a next OS can program non-HLOS SIDs. */
	for (unsigned int i = 0; i < 3U; i++) {
		uint32_t smr = smmu_read(hw, SMMU_GR0_SMR(i));
		uint32_t s2cr = smmu_read(hw, SMMU_GR0_S2CR(i));

		if (smr != 0 || (s2cr & SMMU_S2CR_TYPE_MASK) != SMMU_S2CR_TYPE_FAULT) {
			log_error("qcom unmap: slot %u has SMR %#x S2CR %#x", i, smr, s2cr);
			error = EIO;
		}
	}
	/* Released OS context banks must be disabled and reset to unbound stage-1 bypass. */
	for (unsigned int cb = 0; cb < hw->num_context_banks; cb++) {
		if (cb == kept_cb || !hw->context_programmed[cb])
			continue;
		uint32_t sctlr = smmu_read(hw, smmu_context_base(hw, cb) + SMMU_CB_SCTLR);
		uint32_t cbar = smmu_read(hw, smmu_gr1_base(hw) + SMMU_GR1_CBAR(cb));

		if (sctlr != 0 || cbar != SMMU_CBAR_TYPE_S1_TRANS_S2_BYPASS) {
			log_error("qcom unmap: CB %u has SCTLR %#x CBAR %#x", cb, sctlr, cbar);
			error = EIO;
		}
	}
out:
	if (hw)
		free(hw->base);
	free(hw);
	free(dev);
	return error;
}

static int smmu_handoff_test_boot_preserve(void)
{
	static const arm_smmu_profile qcom_500 = {
		.version = ARM_SMMU_V2,
		.qcom = true,
		.mmu500 = true,
		.qsmmuv500 = true,
		.preserve_boot_streams = true,
	};
	arm_smmu_stream streams[3] = {0};
	arm_smmu_hw *hw = zalloc(sizeof(*hw));
	device *dev = zalloc(sizeof(*dev));
	unsigned int preserved;
	int error = ENOMEM;

	if (!hw || !dev)
		goto out;
	hw->size = 8U << 12;
	hw->base = zalloc(hw->size);
	if (!hw->base)
		goto out;
	mutex_init(&hw->lock, "arm-smmu-boot-preserve-test");
	dev->data = hw;
	hw->dev = dev;
	hw->profile = &qcom_500;
	hw->configured = true;
	hw->stream_match = true;
	hw->qcom_bypass_quirk = true;
	hw->bypass_context_bank = 3;
	hw->streamid_mask = SMMU_LEGACY_STREAMID_MASK;
	hw->smr_mask_mask = SMMU_LEGACY_STREAMID_MASK;
	hw->streams = streams;
	hw->pgshift = 12;
	hw->numpage = 2;
	hw->num_context_banks = 4;
	hw->num_mapping_groups = ARRAY_SIZE(streams);
	hw->context_owned[3] = true;
	hw->context_programmed[3] = true;
	/* Slot 0: TRANS, slot 1: BYPASS, slot 2: deliberately parked TYPE_FAULT. */
	smmu_write(hw, SMMU_GR0_S2CR(0), 0U);
	smmu_write_smr(hw, 0, 0x60U, 0, true);
	smmu_write(hw, SMMU_GR0_S2CR(1), SMMU_S2CR_TYPE_BYPASS);
	smmu_write_smr(hw, 1, 0x80U, 0, true);
	smmu_write(hw, SMMU_GR0_S2CR(2), SMMU_S2CR_TYPE_FAULT);
	smmu_write_smr(hw, 2, 0x90U, 0, true);

	preserved = smmu_preserve_firmware_streams(hw);
	error = 0;
	if (preserved != 2U || !streams[0].boot_preserved || !streams[1].boot_preserved ||
	    streams[2].valid || streams[2].boot_preserved) {
		log_error("boot preserve: preserved=%u slot0=%d slot1=%d slot2=(%d,%d)",
			  preserved, streams[0].boot_preserved, streams[1].boot_preserved,
			  streams[2].valid, streams[2].boot_preserved);
		error = EIO;
	}
	device_dma_handoff_set_mode(DEVICE_DMA_HANDOFF_UNMAP);
	if (!error)
		error = smmu_handoff_stop(dev);
	if (!error) {
		for (unsigned int i = 0; i < 2U; i++) {
			uint32_t smr = smmu_read(hw, SMMU_GR0_SMR(i));
			uint32_t s2cr = smmu_read(hw, SMMU_GR0_S2CR(i));
			unsigned int cb = s2cr & SMMU_S2CR_CBNDX_MASK;

			if (smr != (SMMU_SMR_VALID | streams[i].id) ||
			    (s2cr & SMMU_S2CR_TYPE_MASK) != 0 ||
			    cb >= hw->num_context_banks ||
			    (smmu_read(hw, smmu_context_base(hw, cb) + SMMU_CB_SCTLR) &
			     SMMU_SCTLR_M)) {
				log_error("boot preserve: active slot %u SMR %#x S2CR %#x",
					  i, smr, s2cr);
				error = EIO;
			}
		}
		uint32_t fault_smr = smmu_read(hw, SMMU_GR0_SMR(2));
		uint32_t fault_s2cr = smmu_read(hw, SMMU_GR0_S2CR(2));

		if (fault_smr != 0 ||
		    (fault_s2cr & SMMU_S2CR_TYPE_MASK) != SMMU_S2CR_TYPE_FAULT) {
			log_error("boot preserve: faulted slot 2 reopened with SMR %#x S2CR %#x",
				  fault_smr, fault_s2cr);
			error = EIO;
		}
	}
out:
	if (hw)
		free(hw->base);
	free(hw);
	free(dev);
	return error;
}

static int smmu_handoff_test_qcom_skip_init_unmap(void)
{
	static const arm_smmu_profile qcom_500 = {
		.version = ARM_SMMU_V2,
		.qcom = true,
		.mmu500 = true,
		.qsmmuv500 = true,
	};
	const uint32_t firmware_s2cr = 2U;
	const uint32_t nested_hlos_cbar = 0x00030003U;
	arm_smmu_stream streams[] = {
		{.valid = true, .id = 0x60, .firmware = true, .saved_s2cr = firmware_s2cr},
		{.valid = false},
		{.valid = true, .id = 0x10, .context_bank = 1},
	};
	arm_smmu_hw *hw = zalloc(sizeof(*hw));
	device *dev = zalloc(sizeof(*dev));
	int error = ENOMEM;

	if (!hw || !dev)
		goto out;
	hw->size = 8U << 12;
	hw->base = zalloc(hw->size);
	if (!hw->base)
		goto out;
	mutex_init(&hw->lock, "arm-smmu-qcom-skip-init-test");
	dev->data = hw;
	hw->dev = dev;
	hw->profile = &qcom_500;
	hw->configured = true;
	hw->skip_init = true;
	hw->stream_match = true;
	/* Under qcom,skip-init, bypass detection is skipped so qcom_bypass_quirk is false. */
	hw->qcom_bypass_quirk = false;
	hw->streams = streams;
	hw->pgshift = 12;
	hw->numpage = 2;
	hw->num_context_banks = 4;
	hw->num_mapping_groups = ARRAY_SIZE(streams);
	hw->context_firmware[0] = BIT(2);
	hw->context_owned[1] = true;
	hw->context_programmed[1] = true;
	smmu_write(hw, SMMU_GR0_S2CR(0), firmware_s2cr);
	smmu_write_smr(hw, 0, streams[0].id, 0, true);
	/* Untouched slot 1 carries a stale S2CR pointing at a CB/bypass state. */
	smmu_write(hw, SMMU_GR0_S2CR(1), 3U);
	smmu_write_smr(hw, 1, 0, 0, false);
	smmu_write(hw, SMMU_GR0_S2CR(2), 1U);
	smmu_write_smr(hw, 2, streams[2].id, 0, true);
	smmu_write(hw, smmu_context_base(hw, 1) + SMMU_CB_SCTLR, SMMU_SCTLR_M);
	smmu_write(hw, smmu_gr1_base(hw) + SMMU_GR1_CBAR(1), nested_hlos_cbar);

	device_dma_handoff_set_mode(DEVICE_DMA_HANDOFF_UNMAP);
	error = smmu_handoff_stop(dev);
	if (error)
		goto out;
	if (smmu_read(hw, SMMU_GR0_SMR(0)) != (SMMU_SMR_VALID | streams[0].id) ||
	    smmu_read(hw, SMMU_GR0_S2CR(0)) != firmware_s2cr) {
		log_error("qcom skip-init: firmware slot 0 not restored");
		error = EIO;
	}
	for (unsigned int i = 1U; i < ARRAY_SIZE(streams); i++) {
		uint32_t smr = smmu_read(hw, SMMU_GR0_SMR(i));
		uint32_t s2cr = smmu_read(hw, SMMU_GR0_S2CR(i));

		if (smr != 0 || (s2cr & SMMU_S2CR_TYPE_MASK) != SMMU_S2CR_TYPE_FAULT) {
			log_error("qcom skip-init: unhanded slot %u SMR %#x S2CR %#x", i, smr, s2cr);
			error = EIO;
		}
	}
	if (smmu_read(hw, smmu_context_base(hw, 1) + SMMU_CB_SCTLR) != 0 ||
	    smmu_read(hw, smmu_gr1_base(hw) + SMMU_GR1_CBAR(1)) != SMMU_CBAR_TYPE_S1_TRANS_S2_BYPASS) {
		log_error("qcom skip-init: released CB 1 not reset");
		error = EIO;
	}
out:
	if (hw)
		free(hw->base);
	free(hw);
	free(dev);
	return error;
}

static int smmu_handoff_test_qcom_default(void)
{
	static const arm_smmu_profile qcom_500 = {
		.version = ARM_SMMU_V2,
		.qcom = true,
		.mmu500 = true,
		.qsmmuv500 = true,
	};
	arm_smmu_stream streams[] = {
		{.valid = true, .id = 0x0, .context_bank = 0},
		{.valid = false},
		{.valid = true, .id = 0x5, .context_bank = 1},
		{.valid = true, .id = 0x800, .boot_preserved = true},
	};
	unsigned stopped_slots[] = {2};
	arm_smmu_attachment stopped_attachment = {
		.slots = stopped_slots,
		.count = ARRAY_SIZE(stopped_slots),
	};
	arm_smmu_hw *hw = zalloc(sizeof(*hw));
	device *dev = zalloc(sizeof(*dev));
	device *stopped_dev = zalloc(sizeof(*stopped_dev));
	const uint32_t nested_hlos_cbar = 0x00030003U;
	int error = ENOMEM;

	if (!hw || !dev || !stopped_dev)
		goto out;
	hw->size = 10U << 12;
	hw->base = zalloc(hw->size);
	if (!hw->base)
		goto out;
	mutex_init(&hw->lock, "arm-smmu-qcom-default-test");
	dev->data = hw;
	stopped_dev->dma_stopped = true;
	stopped_attachment.consumer = stopped_dev;
	hw->dev = dev;
	hw->profile = &qcom_500;
	hw->configured = true;
	hw->stream_match = true;
	hw->qcom_bypass_quirk = true;
	hw->bypass_context_bank = 5;
	hw->streams = streams;
	hw->attachments = &stopped_attachment;
	hw->pgshift = 12;
	hw->numpage = 2;
	hw->num_context_banks = 6;
	hw->num_mapping_groups = ARRAY_SIZE(streams);
	hw->context_owned[0] = true;
	hw->context_owned[1] = true;
	hw->context_owned[5] = true;
	hw->context_programmed[0] = true;
	hw->context_programmed[1] = true;
	hw->context_programmed[5] = true;
	smmu_write(hw, SMMU_GR0_S2CR(0), 0U);
	smmu_write_smr(hw, 0, streams[0].id, 0, true);
	smmu_write(hw, SMMU_GR0_S2CR(1), hw->bypass_context_bank);
	smmu_write_smr(hw, 1, 0, 0, false);
	smmu_write(hw, SMMU_GR0_S2CR(2), 1U);
	smmu_write_smr(hw, 2, streams[2].id, 0, true);
	smmu_write(hw, SMMU_GR0_S2CR(3), hw->bypass_context_bank);
	smmu_write_smr(hw, 3, streams[3].id, 0, true);
	for (unsigned int cb = 0; cb < hw->num_context_banks; cb++) {
		if (!hw->context_programmed[cb])
			continue;
		smmu_write(hw, smmu_context_base(hw, cb) + SMMU_CB_SCTLR, SMMU_SCTLR_M);
		smmu_write(hw, smmu_gr1_base(hw) + SMMU_GR1_CBAR(cb), nested_hlos_cbar);
	}
	device_dma_handoff_set_mode(DEVICE_DMA_HANDOFF_DEFAULT);
	error = smmu_handoff_stop(dev);
	if (error)
		goto out;
	/* Active and boot-preserved streams stay in bypass contexts in DEFAULT mode. */
	bool kept_cb[SMMU_MAX_CONTEXTS] = {0};
	for (unsigned int i = 0; i < ARRAY_SIZE(streams); i += 3U) {
		uint32_t smr = smmu_read(hw, SMMU_GR0_SMR(i));
		uint32_t s2cr = smmu_read(hw, SMMU_GR0_S2CR(i));
		unsigned int cb = s2cr & SMMU_S2CR_CBNDX_MASK;

		if (smr != (SMMU_SMR_VALID | streams[i].id) || (s2cr & SMMU_S2CR_TYPE_MASK) != 0 ||
		    cb >= hw->num_context_banks ||
		    (smmu_read(hw, smmu_context_base(hw, cb) + SMMU_CB_SCTLR) & SMMU_SCTLR_M) ||
		    smmu_read(hw, smmu_gr1_base(hw) + SMMU_GR1_CBAR(cb)) != SMMU_CBAR_TYPE_S1_TRANS_S2_BYPASS) {
			log_error("qcom default: kept slot %u has SMR %#x S2CR %#x", i, smr, s2cr);
			error = EIO;
		} else if (cb < SMMU_MAX_CONTEXTS) {
			kept_cb[cb] = true;
		}
	}
	/* Unused slot 1 and stopped slot 2 must be FAULT, never bypass CB. */
	for (unsigned int i = 1U; i <= 2U; i++) {
		uint32_t smr = smmu_read(hw, SMMU_GR0_SMR(i));
		uint32_t s2cr = smmu_read(hw, SMMU_GR0_S2CR(i));

		if (smr != 0 || (s2cr & SMMU_S2CR_TYPE_MASK) != SMMU_S2CR_TYPE_FAULT) {
			log_error("qcom default: unused/stopped slot %u has SMR %#x S2CR %#x", i, smr, s2cr);
			error = EIO;
		}
	}
	/* Unkept OS-programmed context banks must be disabled and have CBAR reset. */
	for (unsigned int cb = 0; cb < hw->num_context_banks; cb++) {
		if (kept_cb[cb] || !hw->context_programmed[cb])
			continue;
		uint32_t sctlr = smmu_read(hw, smmu_context_base(hw, cb) + SMMU_CB_SCTLR);
		uint32_t cbar = smmu_read(hw, smmu_gr1_base(hw) + SMMU_GR1_CBAR(cb));

		if (sctlr != 0 || cbar != SMMU_CBAR_TYPE_S1_TRANS_S2_BYPASS) {
			log_error("qcom default: unkept CB %u has SCTLR %#x CBAR %#x", cb, sctlr, cbar);
			error = EIO;
		}
	}
out:
	if (hw)
		free(hw->base);
	free(hw);
	free(dev);
	free(stopped_dev);
	return error;
}

static int smmu_handoff_selftest(void)
{
	device_dma_handoff_mode saved = device_dma_handoff_get_mode();
	unsigned failed = 0;

	failed += smmu_handoff_test_mode(DEVICE_DMA_HANDOFF_DEFAULT, "default") != 0;
	failed += smmu_handoff_test_mode(DEVICE_DMA_HANDOFF_IDENTITY, "identity") != 0;
	failed += smmu_handoff_test_mode(DEVICE_DMA_HANDOFF_UNMAP, "explicit unmap") != 0;
	failed += smmu_handoff_test_qcom_unmap() != 0;
	failed += smmu_handoff_test_boot_preserve() != 0;
	failed += smmu_handoff_test_qcom_skip_init_unmap() != 0;
	failed += smmu_handoff_test_qcom_default() != 0;
	device_dma_handoff_set_mode(saved);
	log_info("ARM SMMU handoff self test done: %u passed, %u failed", 7U - failed, failed);
	return failed ? EIO : 0;
}

REGISTER_DRIVER_SELFTEST(arm_smmu_handoff, "arm-smmu-handoff", "ARM SMMU stream handoff modes",
	smmu_handoff_selftest, SELFTEST_EXPLICIT);
#endif
static bool arm_smmu_handoff;
REGISTER_CMDLINE(arm_smmu_handoff){
	.key="arm_smmu.handoff=",.type=cmd_cb_bool,
	.target.boolean=&arm_smmu_handoff,.val_len=sizeof(arm_smmu_handoff),
};

static int arm_smmu_probe(device*dev){
	arm_smmu_hw*hw;
	fdt tree;
	uint32_t cells=1;
	int r;
	if(unlikely(
		!dev||(hw=dev->data)==NULL||!dev->of.match||!(hw->profile=dev->of.match->data)||!dev->res||dev->res->length>SIZE_MAX
	))return EINVAL;
	memzero(hw,sizeof(*hw));
	hw->profile=dev->of.match->data;
	hw->dev=dev;
	smmu_fault_init(hw);
	hw->base=(uint8_t*)(uintptr_t)dev->res->base;
	hw->size=(size_t)dev->res->length;
	tree=device_get_fdt(dev);
	hw->skip_init=tree&&fdt_getprop(tree,dev->of.node,"qcom,skip-init",NULL)!=NULL;
	hw->hyp_mediated=tree&&hw->profile->qcom&&
		fdt_node_offset_by_compatible(tree,-1,"qcom,gunyah-hypervisor")>=0;
	/*
	 * After a kexec the previous OS's bus masters may still be running
	 * through its stream mappings; faulting them wedges the SoC within
	 * milliseconds. arm_smmu.handoff=1 keeps every mapping and context
	 * bank we do not claim, as qcom,skip-init does.
	 */
	if(hw->hyp_mediated&&arm_smmu_handoff)hw->skip_init=true;
	hw->three_level=tree&&fdt_getprop(tree,dev->of.node,"qcom,use-3-lvl-tables",NULL)!=NULL;
	hw->disable_atos=tree&&fdt_getprop(tree,dev->of.node,"qcom,disable-atos",NULL)!=NULL;
	mutex_init(&hw->lock,"arm-smmu");
	if((r=smmu_parse_impl_defs(hw))!=0)return r;
	if((r=smmu_qcom_parse_actlr(hw))!=0)goto fail_impl_defs;
	if((r=smmu_prepare_regulators(hw))!=0)goto fail_impl_defs;
	if((r=smmu_prepare_clocks(hw))!=0)goto fail_regulators;
	if((r=smmu_probe_config(hw))!=0)goto fail_config;
	if((r=smmu_setup_irqs(hw))!=0)goto fail_irqs;
	if(of_read_u32(&dev->of,"#iommu-cells",&cells))cells=1;
	if(cells>2U){
		r=EINVAL;
		goto fail_irqs;
	}
	hw->provider=(iommu_provider){
		.dev=dev,
		.ops=&smmu_ops,
		.iommu_cells=cells,
		.private=hw,
	};
	if((r=iommu_provider_register(&hw->provider))!=0)goto fail_irqs;
	/* Consumers register after their IOMMU and stop before it at handoff. */
	if((r=device_dma_handoff_register_translator(&hw->handoff,dev,smmu_handoff_stop))!=0){
		(void)iommu_provider_unregister(&hw->provider);
		goto fail_irqs;
	}
	dev_info(
		dev,"ARM SMMUv%u: %u context banks, %u stream groups",
		hw->profile->version==ARM_SMMU_V2?2U:1U,hw->num_context_banks,hw->num_mapping_groups
	);
	dev_debug(dev,"fault IRQs %u SCR0 %#x",hw->irq_count,smmu_read(hw,SMMU_GR0_SCR0));
	return 0;
fail_irqs:
	smmu_release_irqs(hw);
fail_config:
	smmu_disable(hw);
	free(hw->streams);
	hw->streams=NULL;
fail_clocks:
	smmu_release_clocks(hw);
fail_regulators:
	{
		int cleanup=smmu_release_regulators(hw);
		if(cleanup)r=cleanup;
	}
fail_impl_defs:
	smmu_qcom_release_actlr(hw);
	smmu_release_impl_defs(hw);
	return r;
}

static int arm_smmu_remove(device*dev){
	arm_smmu_hw*hw;
	int r;
	if(unlikely(!dev||!(hw=dev->data)))return EINVAL;
	if(qcom_tbu_smmu_busy(hw))return EBUSY;
	if(hw->handoff.dev&&(r=device_dma_handoff_unregister(&hw->handoff))!=0)return r;
	if(hw->provider.registered&&(r=iommu_provider_unregister(&hw->provider))!=0)return r;
	/* A registered attachment owns the only domain; do not tear down an orphaned domain either. */
	if(hw->shared_domain)return EBUSY;
	smmu_disable(hw);
	smmu_release_irqs(hw);
	free(hw->streams);
	hw->streams=NULL;
	smmu_release_clocks(hw);
	if((r=smmu_release_regulators(hw))!=0)return r;
	smmu_release_impl_defs(hw);
	smmu_qcom_release_actlr(hw);
	hw->base=NULL;
	hw->size=0;
	return 0;
}

#endif
static const of_match arm_smmu_of_match[]={
	OF_MATCH("arm,smmu-v1",&profile_v1),
	OF_MATCH("arm,smmu-v2",&profile_v2),
	OF_MATCH("arm,mmu-400",&profile_v1),
	OF_MATCH("arm,mmu-401",&profile_v1_64k),
	OF_MATCH("arm,mmu-500",&profile_mmu500),
	OF_MATCH("cavium,smmu-v2",&profile_v2),
	OF_MATCH("nvidia,smmu-500",&profile_mmu500),
	OF_MATCH("qcom,smmu-v2",&arm_smmu_profile_qcom_v2),
	OF_MATCH("qcom,adreno-smmu",&arm_smmu_profile_qcom_v2),
	OF_MATCH("qcom,msm8996-smmu-v2",&arm_smmu_profile_qcom_v2),
	OF_MATCH("qcom,msm8998-smmu-v2",&arm_smmu_profile_msm8998_v2),
	OF_MATCH("qcom,eliza-smmu-500",&arm_smmu_profile_qcom_500),
	OF_MATCH("qcom,glymur-smmu-500",&arm_smmu_profile_qcom_500),
	OF_MATCH("qcom,hawi-smmu-500",&arm_smmu_profile_qcom_500),
	OF_MATCH("qcom,kaanapali-smmu-500",&arm_smmu_profile_qcom_500),
	OF_MATCH("qcom,milos-smmu-500",&arm_smmu_profile_qcom_500),
	OF_MATCH("qcom,maili-smmu-500",&arm_smmu_profile_qcom_500),
	OF_MATCH("qcom,qcm2290-smmu-500",&arm_smmu_profile_qcom_500),
	OF_MATCH("qcom,qcs615-smmu-500",&arm_smmu_profile_qcom_500),
	OF_MATCH("qcom,qcs8300-smmu-500",&arm_smmu_profile_qcom_500),
	OF_MATCH("qcom,qdu1000-smmu-500",&arm_smmu_profile_qcom_500),
	OF_MATCH("qcom,sa8255p-smmu-500",&arm_smmu_profile_qcom_500),
	OF_MATCH("qcom,sa8775p-smmu-500",&arm_smmu_profile_qcom_500),
	OF_MATCH("qcom,sar2130p-smmu-500",&arm_smmu_profile_qcom_500),
	OF_MATCH("qcom,sc7180-smmu-500",&arm_smmu_profile_qcom_500),
	OF_MATCH("qcom,sc7180-smmu-v2",&arm_smmu_profile_qcom_v2),
	OF_MATCH("qcom,sc7280-smmu-500",&arm_smmu_profile_qcom_500),
	OF_MATCH("qcom,sc8180x-smmu-500",&arm_smmu_profile_qcom_500),
	OF_MATCH("qcom,sc8280xp-smmu-500",&arm_smmu_profile_qcom_500),
	OF_MATCH("qcom,sdm630-smmu-v2",&arm_smmu_profile_sdm630_v2),
	OF_MATCH("qcom,sdm670-smmu-v2",&arm_smmu_profile_qcom_v2),
	OF_MATCH("qcom,sdm670-smmu-500",&arm_smmu_profile_qcom_500),
	OF_MATCH("qcom,sdm845-smmu-v2",&arm_smmu_profile_qcom_v2),
	OF_MATCH("qcom,sdm845-smmu-500",&arm_smmu_profile_sdm845_500),
	OF_MATCH("qcom,qsmmu-v500",&arm_smmu_profile_qsmmuv500),
	OF_MATCH("qcom,sm6115-smmu-500",&arm_smmu_profile_qcom_500),
	OF_MATCH("qcom,sm6125-smmu-500",&arm_smmu_profile_qcom_500),
	OF_MATCH("qcom,sm6350-smmu-v2",&arm_smmu_profile_qcom_v2),
	OF_MATCH("qcom,sm6350-smmu-500",&arm_smmu_profile_qcom_500),
	OF_MATCH("qcom,sm6375-smmu-v2",&arm_smmu_profile_qcom_v2),
	OF_MATCH("qcom,sm6375-smmu-500",&arm_smmu_profile_qcom_500),
	OF_MATCH("qcom,sm7150-smmu-v2",&arm_smmu_profile_qcom_v2),
	OF_MATCH("qcom,sm8150-smmu-500",&arm_smmu_profile_qcom_500),
	OF_MATCH("qcom,sm8250-smmu-500",&arm_smmu_profile_qcom_500),
	OF_MATCH("qcom,sm8350-smmu-500",&arm_smmu_profile_qcom_500),
	OF_MATCH("qcom,sm8450-smmu-500",&arm_smmu_profile_qcom_500),
	OF_MATCH("qcom,sm8550-smmu-500",&arm_smmu_profile_qcom_500),
	OF_MATCH("qcom,sm8650-smmu-500",&arm_smmu_profile_qcom_500),
	OF_MATCH("qcom,sm8750-smmu-500",&arm_smmu_profile_qcom_500),
	OF_MATCH("qcom,sdx55-smmu-500",&arm_smmu_profile_qcom_500),
	OF_MATCH("qcom,sdx65-smmu-500",&arm_smmu_profile_qcom_500),
	OF_MATCH("qcom,sdx75-smmu-500",&arm_smmu_profile_qcom_500),
	OF_MATCH("qcom,x1e80100-smmu-500",&arm_smmu_profile_qcom_500),
	OF_MATCH("qcom,smmu-500",&arm_smmu_profile_qcom_500),
	{NULL,NULL},
};

#ifdef ACPI_DT_HOST
ACPI_DRIVER_HOST(arm_smmu_acpi,arm_smmu_of_match,false);
#else
extern const struct driver_acpi_ops arm_smmu_acpi;

static driver arm_smmu_driver={
	.acpi=&arm_smmu_acpi,
	.id="arm-smmu",
	.name="ARM SMMUv1/v2",
	.type=DRIVER_GENERIC,
	.data_size=sizeof(arm_smmu_hw),
	.of=(of_match*)arm_smmu_of_match,
	.probe=arm_smmu_probe,
	.remove=arm_smmu_remove,
	.features={
		.mmio=true,
		.translatable=true,
		.irq=true,
	},
};

REGISTER_DRIVER(arm_smmu_driver);
#endif
