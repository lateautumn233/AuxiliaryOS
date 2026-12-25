#define TAG "arm-smmu-platform"
#ifdef ACPI_DT_HOST
#include<kernel/firmware/acpi-dt.h>
#include<kernel/core/of.h>
#else
#include"arm-smmu.h"
#include<kernel/core/cmdline.h>
#include<kernel/mm/unusable.h>
#include <kernel/core/boot-trace.h>
#include"../qcom-tbu.h"
#include<kernel/soc/dma.h>
#include<kernel/time/timer.h>
#ifdef CONFIG_FULL_SELFTEST
#include<kernel/tests/selftest.h>
#endif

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

static int smmu_disable(arm_smmu_hw*hw);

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
	int rollback_error=0;
	bool rollback_touched=false;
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
	if(hw->failed){
		r=EIO;
		goto out;
	}
	if((r=smmu_remap_recover(domain)))goto out;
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
		handoff=smmu_find_handoff_context(hw,domain,specs,count);
		/* The allocation claimed one particular live bank. Never fall
		 * through to programming it as a fresh bank if revalidation fails. */
		if(domain->reclaimed&&handoff!=(int)domain->context_bank){
			r=EBUSY;
			goto out;
		}
		domain->handoff_context=false;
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
			domain->owns_context=true;
			hw->context_owned[handoff]=true;
			hw->context_firmware[handoff/32U]&=~BIT(handoff%32U);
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
		/* Programming or rollback replaces the previous owner's state.
		 * A later attach must resolve its own handoff. */
		domain->reclaimed=false;
		hw->context_previous[domain->context_bank/32U]&=~BIT(domain->context_bank%32U);
		started=true;
		if((r=smmu_program_context(domain))!=0)goto out;
		hw->context_direct[domain->context_bank]=domain->core.dma_direct;
		mem_barrier();
		hw->context_active[domain->context_bank]=true;
		context_published=true;
	}
	for(;processed<count;processed++)
		if((r=smmu_get_stream(domain,&specs[processed],&attachment->slots[processed]))!=0)goto out;
	if((r=smmu_global_flush(hw))!=0)goto out;
	/* A bank that refuses stays reserved; the handoff tries it again and fails. */
	(void)smmu_release_previous_contexts(hw);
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
		rollback_touched=started||processed;
		while(processed){
			if(smmu_put_stream(hw,attachment->slots[--processed])){
				rollback_error=EIO;
				break;
			}
		}
		if(started){
			uint32_t cb=smmu_context_base(hw,domain->context_bank);
			if(smmu_write_checked(hw,cb+SMMU_CB_SCTLR,0,UINT32_MAX))
				rollback_error=EIO;
		}
		if(rollback_touched&&smmu_global_flush(hw))
			rollback_error=EIO;
		if(context_published){
			hw->context_active[domain->context_bank]=false;
			mem_barrier();
		}
		if(rollback_error){
			smmu_mark_failed(hw);
			r=rollback_error;
		}
	}
	smmu_fault_check_global(hw,"attach",false);
	mutex_unlock(&hw->lock);
	if(!r)return 0;
fail:
	free(attachment->slots);
	free(attachment);
	return r;
}

static int smmu_handoff_release(iommu_domain*core,device*consumer){
	arm_smmu_domain*domain=core?core->private:NULL;
	arm_smmu_attachment*attachment;
	arm_smmu_hw*hw;
	int r;
	if(!domain||(hw=domain->hw)==NULL||!consumer)return EINVAL;
	if(!__atomic_load_n(&consumer->dma_handoff_retained,__ATOMIC_ACQUIRE) &&
		__atomic_load_n(&consumer->dma_stopped,__ATOMIC_ACQUIRE))
		return 0;
	if(device_dma_handoff_get_mode()==DEVICE_DMA_HANDOFF_UNMAP&&
		!__atomic_load_n(&consumer->dma_handoff_retained,__ATOMIC_ACQUIRE))return 0;
	if(unlikely((r=smmu_lock(hw))!=0))return r;
	for(attachment=hw->attachments;attachment&&attachment->consumer!=consumer;attachment=attachment->next);
	if(!attachment){
		mutex_unlock(&hw->lock);
		return ENOENT;
	}
	bool coherent=dma_is_coherent(consumer);
	for(unsigned index=0;index<attachment->count;index++){
		int error=smmu_firmware_stream(hw,attachment->slots[index],coherent);
		if(error){
			smmu_disable(hw);
			mutex_unlock(&hw->lock);
			return error;
		}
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
		if(stream->handoff_context_valid){
			uint32_t cb=smmu_context_base(hw,stream->handoff_context);
			if(smmu_write_checked(hw,cb+SMMU_CB_SCTLR,0,UINT32_MAX) ||
				smmu_write_checked(hw,smmu_gr1_base(hw)+SMMU_GR1_CBAR(stream->handoff_context),
					SMMU_CBAR_TYPE_S1_TRANS_S2_BYPASS,SMMU_CBAR_TYPE_MASK)){
				r=EIO;
				break;
			}
			hw->context_owned[stream->handoff_context]=false;
			stream->handoff_context_valid=false;
			counted=true;
		}
		/* Reconstruct the owner's route; never replay a firmware S2CR snapshot. */
		s2cr=stream->context_bank|
			(hw->profile->s2cr_shcfg?SMMU_S2CR_SHCFG_NSH:0);
		if(hw->extended_ids)s2cr|=SMMU_S2CR_EXIDVALID;
		if(smmu_write_checked(hw,SMMU_GR0_S2CR(slot),s2cr,
			SMMU_S2CR_TYPE_MASK|SMMU_S2CR_SHCFG_NSH|
			SMMU_S2CR_EXIDVALID|SMMU_S2CR_CBNDX_MASK) ||
			(hw->stream_match&&smmu_write_smr(hw,slot,stream->id,stream->mask,true))){
			r=EIO;
			break;
		}
		stream->firmware=false;
		stream->saved_s2cr=0;
		if (stream->context_bank < hw->num_context_banks &&
		    stream->context_bank < SMMU_MAX_CONTEXTS) {
			bool firmware_held=false;
			for (unsigned int other=0; other<hw->num_mapping_groups; other++)
				if (&hw->streams[other]!=stream && hw->streams[other].valid &&
				    hw->streams[other].firmware &&
				    hw->streams[other].context_bank==stream->context_bank) {
					firmware_held=true;
					break;
				}
			if (!firmware_held)
				hw->context_firmware[stream->context_bank/32U]&=
					~BIT(stream->context_bank%32U);
		}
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
	if (domain->unmap_done || smmu_remap_recover(domain)) {
		mutex_unlock(&hw->lock);
		return EBUSY;
	}
	for(at=&hw->attachments;(attachment=*at)&&attachment->consumer!=consumer;at=&attachment->next);
	if(!attachment){
		mutex_unlock(&hw->lock);
		return ENOENT;
	}
	for(unsigned index=0;index<attachment->count;index++)
		if((r=smmu_put_stream(hw,attachment->slots[index]))!=0){
			smmu_mark_failed(hw);
			mutex_unlock(&hw->lock);
			return r;
		}
	if(domain->attach_refs==1U){
		cb=smmu_context_base(hw,domain->context_bank);
		if((r=smmu_write_checked(hw,cb+SMMU_CB_SCTLR,0,UINT32_MAX))!=0){
			smmu_mark_failed(hw);
			mutex_unlock(&hw->lock);
			return r;
		}
	}
	if((r=smmu_global_flush(hw))!=0){
		smmu_mark_failed(hw);
		mutex_unlock(&hw->lock);
		return r;
	}
	if(domain->attach_refs==1U){
		hw->context_active[domain->context_bank]=false;
		mem_barrier();
	}
	if((r=smmu_fault_check_global(hw,"detach",false))!=0){
		smmu_mark_failed(hw);
		mutex_unlock(&hw->lock);
		return r;
	}
	*at=attachment->next;
	if(domain->attach_refs)domain->attach_refs--;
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
	if (domain->unmap_done || smmu_remap_recover(domain)) {
		r = EBUSY;
		smmu_fault_check_global(hw, "map failure", false);
		mutex_unlock(&hw->lock);
		return smmu_map_rejected(core,"pending unmap flush",r);
	} else
		r = arm_lpae_map(&domain->table, iova, paddr, size, prot);
	if (r) {
		smmu_fault_check_global(hw, "map failure", false);
	}
	mutex_unlock(&hw->lock);
	return r;
}

static int smmu_remap_sync(arm_smmu_domain*domain){
#ifdef CONFIG_SELFTEST
	if(domain->test_remap_sync_failures){
		domain->test_remap_sync_failures--;
		return EIO;
	}
#endif
	return smmu_context_flush(domain);
}

static int smmu_unmap_sync(arm_smmu_domain*domain){
#ifdef CONFIG_SELFTEST
	if(domain->test_unmap_sync_failures){
		domain->test_unmap_sync_failures--;
		return EIO;
	}
#endif
	return smmu_context_flush(domain);
}

int smmu_remap_recover(arm_smmu_domain*domain){
	int r;
	if(!domain||!domain->remap_pending)return 0;
	if(!domain->remap_restored){
#ifdef CONFIG_SELFTEST
		if(domain->test_remap_rollback_failures){
			domain->test_remap_rollback_failures--;
			return EBUSY;
		}
#endif
		r=arm_lpae_remap(&domain->table,domain->remap_iova,domain->remap_physical,
			domain->remap_size,domain->remap_new_prot,domain->remap_old_prot);
		if(r)return EBUSY;
		domain->remap_restored=true;
	}
	if(smmu_remap_sync(domain))return EBUSY;
	domain->remap_pending=false;
	return 0;
}

static int smmu_recover(iommu_domain*core){
	arm_smmu_domain*domain=core?core->private:NULL;
	int r;
	if(!domain||!domain->hw)return EINVAL;
	if((r=smmu_lock(domain->hw))!=0)return r;
	r=smmu_remap_recover(domain);
	mutex_unlock(&domain->hw->lock);
	return r;
}

static int smmu_remap(
	iommu_domain*core,uint64_t iova,uint64_t paddr,size_t size,
	unsigned old_prot,unsigned new_prot
){
	arm_smmu_domain*domain=core?core->private:NULL;
	arm_smmu_hw*hw;
	int r;

	if(domain&&domain->core.dma_direct)
		return iova==paddr?0:EINVAL;
	if(!domain||!(hw=domain->hw))
		return smmu_map_rejected(core,"remap missing domain",EINVAL);
	if((r=smmu_lock(hw)))
		return smmu_map_rejected(core,"remap hardware lock",r);
	if(domain->unmap_done||smmu_remap_recover(domain)){
		r=EBUSY;
		goto out;
	}
	r=arm_lpae_remap(&domain->table,iova,paddr,size,old_prot,new_prot);
	if(!r&&smmu_remap_sync(domain)){
		domain->remap_iova=iova,domain->remap_physical=paddr;
		domain->remap_size=size;
		domain->remap_old_prot=old_prot,domain->remap_new_prot=new_prot;
		domain->remap_pending=true,domain->remap_restored=false;
		(void)smmu_remap_recover(domain);
		r=EIO;
	}
out:
	mutex_unlock(&hw->lock);
	return r?smmu_map_rejected(core,"remap",r):0;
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
	if(smmu_remap_recover(domain))goto out;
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
		if(smmu_unmap_sync(domain))goto out;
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
	if(smmu_unmap_sync(domain))done=0;
	else{
		domain->unmap_iova=0;
		domain->unmap_size=0;
		domain->unmap_done=0;
	}
complete:
out:
	if (!done) {
		smmu_fault_check_global(hw, "unmap failure", false);
	}
	mutex_unlock(&hw->lock);
	return done;
}

static uint64_t smmu_iova_to_phys(iommu_domain*core,uint64_t iova){
	arm_smmu_domain*domain=core?core->private:NULL;
	if(domain&&domain->core.dma_direct)return iova;
	if(domain)return arm_lpae_iova_to_phys(&domain->table,iova);
	return UINT64_MAX;
}

static bool smmu_unmap_retained(iommu_domain*core){
	arm_smmu_domain*domain=core?core->private:NULL;
	return domain&&domain->unmap_done;
}

static int smmu_mapping_matches(iommu_domain*core,uint64_t iova,uint64_t paddr,size_t size,unsigned prot){
	arm_smmu_domain*domain=core?core->private:NULL;
	if(!domain)return EINVAL;
	if(domain->core.dma_direct)return ENOTSUP;
	return arm_lpae_mapping_matches(&domain->table,iova,paddr,size,prot);
}

static size_t smmu_unmapped_span(iommu_domain*core,uint64_t iova,size_t max_size){
	arm_smmu_domain*domain=core?core->private:NULL;
	if(domain&&!domain->core.dma_direct)
		return arm_lpae_unmapped_span(&domain->table,iova,max_size);
	return 0;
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
	parent=of_path_offset(tree,"/reserved-memory");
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
	.streams_overlap=smmu_specs_overlap,
	.attach_dev=smmu_attach,
	.detach_dev=smmu_detach,
	.handoff_release=smmu_handoff_release,
	.handoff_restore=smmu_handoff_restore,
	.map=smmu_map,
	.remap=smmu_remap,
	.unmap=smmu_unmap,
	.unmap_retained=smmu_unmap_retained,
	.iova_to_phys=smmu_iova_to_phys,
	.mapping_matches=smmu_mapping_matches,
	.recover=smmu_recover,
	.unmapped_span=smmu_unmapped_span,
	.flush_all=smmu_flush_all,
	.get_resv_regions=smmu_get_resv_regions,
	.context_bank=smmu_context_bank,
	.report_faults=smmu_report_faults,
	.firmware_translates=smmu_firmware_translates,
	.drop_previous=smmu_drop_previous,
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
	hw->context_fault_owner[context]=false;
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
	memzero(hw->context_fault_owner,sizeof(hw->context_fault_owner));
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
	if(!r)hw->context_fault_owner[context]=true;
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
	}else if(r<0)registered=count;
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

static int smmu_probe_refused(arm_smmu_hw*hw,const char*name,unsigned index,uint32_t offset,uint32_t value,int error){
	dev_error(hw->dev,"%s %u reads %#x after writing %#x",name,index,smmu_read(hw,offset),value);
	/* smmu_disable() only closes a configured SMMU. */
	if(smmu_fail_closed(hw))dev_error(hw->dev,"unmatched streams may bypass after a refused probe");
	return error;
}

static int smmu_probe_config(arm_smmu_hw*hw){
	uint32_t id0,id1,id2,scr0,gfsr;
	uint32_t legacy_id_mask;
	unsigned pa_bits,preserved;
	smmu_previous_system previous;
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
	if(!hw->skip_init){
		/* CLIENTPD stays as found until the routes exist; Qualcomm firmware keeps it at zero. */
		scr0=smmu_read(hw,SMMU_GR0_SCR0)|SMMU_SCR0_USFCFG;
		if(smmu_write_checked(hw,SMMU_GR0_SCR0,scr0,SMMU_SCR0_USFCFG))
			return smmu_probe_refused(hw,"SCR0",0,SMMU_GR0_SCR0,scr0,EIO);
	}
	id1=smmu_read(hw,SMMU_GR0_ID1);
	hw->pgshift=(id1&SMMU_ID1_PAGESIZE)?16U:12U;
	if(hw->profile->version==ARM_SMMU_V1_64K)hw->pgshift=16U;
	hw->numpage=BIT(((id1&SMMU_ID1_NUMPAGENDXB)>>28)+1U);
	hw->num_context_banks=id1&SMMU_ID1_NUMCB;
	hw->num_s2_context_banks=(id1&SMMU_ID1_NUMS2CB)>>16;
	if((r=smmu_qcom_limit_context_banks(hw))!=0)return r;
	if(hw->num_context_banks>SMMU_MAX_CONTEXTS)return E2BIG;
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
	if (!hw->skip_init && smmu_previous_system_translating(hw, &previous)) {
		hw->skip_init = true;
		hw->previous_system = true;
		dev_info(hw->dev,
			 "a previous system left %u streams translating in %u context banks (SIDs %s); keeping its stream mappings",
			 previous.streams, previous.contexts, previous.sids);
	}
	if (!hw->skip_init) {
		r = smmu_qcom_configure_bypass(hw);
		if (r) {
			dev_error(hw->dev, "bypass stream group setup failed: %s", strerror(r));
			return r;
		}
	}
	preserved = smmu_preserve_firmware_streams(hw);
	/* a bank that refuses is reported, and nothing of the previous system is taken back then */
	if (hw->previous_system && smmu_fence_previous_tables(hw))
		iommu_previous_left_running();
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

			if ((r=smmu_write_default_s2cr(hw, index, stream->valid)))
				return smmu_probe_refused(hw, "S2CR", index, SMMU_GR0_S2CR(index),
					hw->qcom_bypass_quirk ? hw->bypass_context_bank : SMMU_S2CR_TYPE_BYPASS, r);
			if (hw->stream_match)
				if ((r=smmu_write_smr(hw, index, stream->id,
					       stream->mask, stream->valid)))
					return smmu_probe_refused(hw, "SMR", index, SMMU_GR0_SMR(index),
						((uint32_t)stream->mask << 16) | stream->id, r);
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

			if ((r=smmu_write_checked(hw, cb + SMMU_CB_SCTLR, 0, SMMU_SCTLR_M)))
				return smmu_probe_refused(hw, "SCTLR", index, cb + SMMU_CB_SCTLR, 0, r);
			smmu_write(hw, cb + SMMU_CB_FSR, UINT32_MAX);
		}
		smmu_global_invalidate(hw);
	}
	if((r=smmu_apply_impl_reset(hw))!=0)return r;
	scr0=smmu_read(hw,SMMU_GR0_SCR0);
	scr0|=SMMU_SCR0_GFRE|SMMU_SCR0_GFIE|SMMU_SCR0_GCFGFRE|SMMU_SCR0_GCFGFIE|SMMU_SCR0_PTM|SMMU_SCR0_VMIDPNE;
	/* GFRE only: global faults are read at events, see smmu_fault_check_global() */
	scr0&=~SMMU_SCR0_GFIE;
	scr0&=~SMMU_SCR0_GCFGFIE;
	if (!hw->skip_init) {
		scr0&=~SMMU_SCR0_CLIENTPD;
		/* Unmatched streams must abort instead of silently bypassing. */
		scr0|=SMMU_SCR0_USFCFG;
	}
	if(hw->vmid16)scr0|=SMMU_SCR0_VMID16EN;
	scr0 &= ~SMMU_SCR0_EXIDENABLE;
	if (hw->extended_ids)
		scr0 |= SMMU_SCR0_EXIDENABLE;
	if (!hw->skip_init) {
		r = smmu_global_sync(hw);
		/* failing anyway: unmatched streams fault like after smmu_disable(), no global fault interrupts */
		if (r) {
			(void)smmu_write_checked(hw, SMMU_GR0_SCR0, scr0, SMMU_SCR0_CLIENTPD|
				SMMU_SCR0_USFCFG|SMMU_SCR0_EXIDENABLE);
			return r;
		}
	}
	/* MMU-500 reads GCFGFRE as zero, the other fault report and namespace bits are hints. */
	if ((r=smmu_write_checked(hw,SMMU_GR0_SCR0,scr0,
		SMMU_SCR0_USFCFG|SMMU_SCR0_EXIDENABLE|SMMU_SCR0_GFIE|
		SMMU_SCR0_GCFGFIE|SMMU_SCR0_CLIENTPD)))
		return smmu_probe_refused(hw,"SCR0",0,SMMU_GR0_SCR0,scr0,r);
	hw->configured=true;
	if (!hw->skip_init)
		smmu_probe_smr_masks(hw);
	if((r=smmu_apply_impl_defs(hw))!=0)return r;
	if (hw->skip_init || hw->impl_def_count)
		r = smmu_global_flush(hw);
	return r;
}

static int smmu_disable(arm_smmu_hw*hw){
	if(!hw||!hw->configured)return 0;
	/* The routes stay as they are, everything without one faults. */
	if(smmu_fail_closed(hw)){
		hw->configured=false;
		return EIO;
	}
	hw->configured=false;
	return 0;
}

static int smmu_handoff_unmap_slot(arm_smmu_hw *hw, unsigned int slot);

static bool warsaw_kdnet;
REGISTER_CMDLINE(warsaw_kdnet){
	.key="warsaw_kdnet=",.type=cmd_cb_bool,
	.target.boolean=&warsaw_kdnet,.val_len=sizeof(warsaw_kdnet),
};

/*
 * With warsaw_kdnet=1 Windows on Warsaw starts these masters with physical
 * addresses although they are not the boot disk, for example when the EFI
 * image came from a RAM loop.
 */
static bool smmu_warsaw_physical(device *consumer)
{
	fdt tree = of_node_get_fdt(&consumer->of);

	if (!warsaw_kdnet || !tree || fdt_node_check_compatible(tree, 0, "qcom,sun"))
		return false;
	/* Leave QUP1 GPI (0xB6) unmapped once gpi_handoff_stop has quiesced it:
	 * keeping a bypass context in PopulateXBLEntries() makes Windows SPI3
	 * transfers time out (0xC0000001 -> 0xC00000B5), while unmapping it
	 * lets qcsmmu own the stream and matches working pre-rebase boots. */
	return !strcmp(consumer->id, "ufshc@1d84000");
}

static int smmu_handoff_keep_active(arm_smmu_hw *hw, bool retained_only)
{
	for (arm_smmu_attachment *attachment = hw->attachments; attachment; attachment = attachment->next) {
		bool coherent = dma_is_coherent(attachment->consumer);
		bool retained = __atomic_load_n(&attachment->consumer->dma_handoff_retained, __ATOMIC_ACQUIRE);
		bool stopped = __atomic_load_n(&attachment->consumer->dma_stopped, __ATOMIC_ACQUIRE);
		/*
		 * The next OS starts its boot disk with physical addresses. A cold boot
		 * preserves that stream; one taken from a previous system needs the same.
		 */
		bool boot = hw->previous_system && stopped &&
			(device_dma_boot_kept(attachment->consumer) || smmu_warsaw_physical(attachment->consumer));

		for (unsigned int index = 0; index < attachment->count; index++) {
			unsigned int slot = attachment->slots[index];
			bool preserved = boot ||
				(slot < hw->num_mapping_groups && hw->streams[slot].boot_preserved);
			int error;

			if (retained_only && !retained && !preserved)
				continue;
			if (stopped && !retained && !preserved) {
				if (slot < hw->num_mapping_groups && hw->streams[slot].firmware) {
					error = smmu_handoff_unmap_slot(hw, slot);
					if (error)return error;
					continue;
				}
				if ((error=smmu_handoff_unmap_slot(hw, slot)))return error;
				continue;
			}
			error = smmu_firmware_stream(hw, slot, coherent);
			if (error)return error;
		}
	}
	return 0;
}

static int smmu_handoff_unmap_slot(arm_smmu_hw *hw, unsigned int slot)
{
	arm_smmu_stream *stream;
	int error;

	if (unlikely(!hw || slot >= hw->num_mapping_groups))
		return EINVAL;
	stream = &hw->streams[slot];
	/*
	 * A stopped consumer must fault on every profile.  Qualcomm firmware that
	 * ignores literal FAULT writes is handled by smmu_write_fault().
	 */
	if ((error=smmu_write_fault(hw, slot)))return error;
	if (hw->stream_match && (error=smmu_write_smr(hw, slot, 0, 0, false)))
		return error;
	if (stream->valid) {
		if (stream->handoff_context_valid && hw->handoff_streams)
			hw->handoff_streams--;
		stream->handoff_context_valid=false;
		stream->firmware=false;
		stream->saved_s2cr=0;
		stream->handed_over = true;
		hw->handoff_unmapped++;
	}
	return 0;
}

/*
 * A previous GPU driver can leave disabled stage-one banks with its
 * cache and shareability settings after detaching its streams. Such a
 * bank never entered the live-context set. Normalize only that inactive
 * configuration. Leave firmware, nested and still routed banks alone.
 */
static int smmu_handoff_idle_gpu_bank(arm_smmu_hw *hw, unsigned int cb)
{
	uint32_t gr1 = smmu_gr1_base(hw);
	uint32_t base = smmu_context_base(hw, cb);
	uint32_t attr = SMMU_CBAR_TYPE_S1_TRANS_S2_BYPASS |
			SMMU_CBAR_S1_MEMATTR_WB | SMMU_CBAR_S1_BPSHCFG_NSH;

	if (!mm_unusable_active() || !hw->dev || hw->skip_init || !hw->stream_match ||
	    !of_is_compatible(&hw->dev->of, "qcom,adreno-smmu") ||
	    (hw->context_firmware[cb / 32U] & BIT(cb % 32U)))
		return 0;
	if (smmu_check(hw, base + SMMU_CB_SCTLR, sizeof(uint32_t)) ||
	    smmu_check(hw, gr1 + SMMU_GR1_CBAR(cb), sizeof(uint32_t)) ||
	    smmu_check(hw, gr1 + SMMU_GR1_CBA2R(cb), sizeof(uint32_t)))
		return 0;
	if (smmu_read(hw, base + SMMU_CB_SCTLR) ||
	    smmu_read(hw, gr1 + SMMU_GR1_CBA2R(cb)) != SMMU_CBA2R_VA64 ||
	    smmu_read(hw, gr1 + SMMU_GR1_CBAR(cb)) != attr)
		return 0;
	for (unsigned int i = 0; i < hw->num_mapping_groups; i++) {
		uint32_t s2cr = smmu_read(hw, SMMU_GR0_S2CR(i));
		bool valid = hw->extended_ids ? (s2cr & SMMU_S2CR_EXIDVALID) != 0 :
			     (smmu_read(hw, SMMU_GR0_SMR(i)) & SMMU_SMR_VALID) != 0;
		if (valid && !(s2cr & SMMU_S2CR_TYPE_MASK) && (s2cr & SMMU_S2CR_CBNDX_MASK) == cb)
			return 0;
	}
	return smmu_write_checked(hw, gr1 + SMMU_GR1_CBAR(cb),
		SMMU_CBAR_TYPE_S1_TRANS_S2_BYPASS,SMMU_CBAR_TYPE_MASK);
}

static int smmu_handoff_reset_contexts(arm_smmu_hw *hw)
{
	bool kept[SMMU_MAX_CONTEXTS] = {0};
	uint32_t gr1 = smmu_gr1_base(hw);
	int error;

	for (unsigned int slot = 0; slot < hw->num_mapping_groups; slot++) {
		arm_smmu_stream *stream = &hw->streams[slot];
		unsigned int cb;

		if (!stream->valid || !stream->handed_over)
			continue;
		/* Handoff state is recorded in the stream table for kept routes.  The
		 * idle GPU-bank probe above may still sample live S2CR/SMR state. */
		if (stream->handoff_context_valid) {
			cb = stream->handoff_context;
		} else
			continue;
		if (cb < SMMU_MAX_CONTEXTS)
			kept[cb] = true;
	}
	for (unsigned int cb = hw->num_s2_context_banks;
	     cb < hw->num_context_banks && cb < SMMU_MAX_CONTEXTS; cb++) {
		uint32_t base = smmu_context_base(hw, cb);

		if (!__atomic_load_n(&hw->context_programmed[cb],__ATOMIC_ACQUIRE) && !kept[cb] &&
			(error=smmu_handoff_idle_gpu_bank(hw, cb)))
			return error;
		if (!__atomic_load_n(&hw->context_programmed[cb],__ATOMIC_ACQUIRE) || kept[cb] ||
		    (hw->context_firmware[cb / 32U] & BIT(cb % 32U)))
			continue;
		if (smmu_check(hw, base + SMMU_CB_FSR, sizeof(uint32_t)) == 0) {
			if ((error=smmu_write_checked(hw, base + SMMU_CB_SCTLR, 0, UINT32_MAX)))
				return error;
			smmu_write(hw, base + SMMU_CB_FSR, UINT32_MAX);
			if(smmu_fault_status(smmu_read(hw,base+SMMU_CB_FSR)))return EIO;
		}
		if (smmu_check(hw, gr1 + SMMU_GR1_CBAR(cb), sizeof(uint32_t)) == 0)
			if ((error=smmu_write_checked(hw, gr1 + SMMU_GR1_CBAR(cb),
				SMMU_CBAR_TYPE_S1_TRANS_S2_BYPASS,SMMU_CBAR_TYPE_MASK)))
				return error;
	}
	return 0;
}

static int smmu_handoff_stop(device *dev)
{
	arm_smmu_hw *hw = dev->data;
	bool next_owns_smmu = device_dma_handoff_get_mode() == DEVICE_DMA_HANDOFF_UNMAP;
	bool qcom_smmu = hw->qcom_bypass_quirk || (hw->profile && hw->profile->qcom);
	int error,disable_error;
	uint32_t scr0;

	/* Unmatched streams fault, for the next owner too. */
	scr0=smmu_read(hw,SMMU_GR0_SCR0)|SMMU_SCR0_USFCFG;
	error=smmu_write_checked(hw,SMMU_GR0_SCR0,scr0,SMMU_SCR0_USFCFG);
	if (error)
		goto finish;

	/*
	 * A previous system's unused streams can hold most context banks.
	 * Unmap them and release their banks before allocating bypass banks for
	 * the handed-over streams, so those streams stay in low banks instead
	 * of landing on 0x37, which Windows's SMMU driver assigns statically.
	 */
	if (hw->previous_system) {
		for (unsigned int index = 0; index < hw->num_mapping_groups; index++) {
			if (hw->streams[index].firmware && !hw->streams[index].boot_declared) {
				error = smmu_handoff_unmap_slot(hw, index);
				if (error)
					goto finish;
			}
		}
		error = smmu_global_flush(hw);
		if (!error)
			error = smmu_release_previous_contexts(hw);
		if (error)
			goto finish;
	}

	/* Leave bypass contexts for consumers that may still master. */
	error = smmu_handoff_keep_active(hw, next_owns_smmu);
	if (error)
		goto finish;
	for (unsigned int index = 0; index < hw->num_mapping_groups; index++) {
		if (hw->streams[index].handed_over)
			continue;
		/*
		 * A stream only the previous system used has no consumer here and
		 * its tables are gone. There can be more of them than free banks,
		 * and routing them all to one bank aborts under Gunyah. The boot
		 * display's streams stay with the next system as on a cold boot.
		 */
		bool orphan = hw->previous_system && hw->streams[index].firmware &&
			      !hw->streams[index].boot_declared;
		if (orphan || ((next_owns_smmu || (qcom_smmu && !hw->streams[index].valid)) &&
		    !hw->streams[index].boot_preserved))
			error = smmu_handoff_unmap_slot(hw, index);
		else
			error = smmu_firmware_stream(hw, index, false);
		if (error)
			goto finish;
	}
	if (hw->previous_system) {
		for (unsigned int index = 0; index < hw->num_mapping_groups; index++) {
			if (!hw->streams[index].handoff_context_valid)
				continue;
			error = smmu_handoff_relocate_stream(hw, index);
			if (error)
				goto finish;
		}
		error = smmu_global_flush(hw);
		if (!error)
			error = smmu_release_previous_contexts(hw);
		if (error)
			goto finish;
	}
	error = smmu_handoff_reset_contexts(hw);
	if (!error)
		error = smmu_global_flush(hw);
finish:
	/* Latched faults and queued reports may predate this stop. Report
	 * both even on early failure, but return the first hardware error. */
	disable_error = smmu_disable(hw);
	(void)smmu_fault_check_global(hw, "handoff stop", true);
	if (error)
		return error;
	if (disable_error)
		return disable_error;
	if (hw->handoff_streams || hw->handoff_unmapped)
		dev_debug(hw->dev, "handoff: %u streams in bypass contexts, %u coherent, %u unmapped",
			 hw->handoff_streams, hw->handoff_coherent, hw->handoff_unmapped);
	return 0;
}

#ifdef CONFIG_FULL_SELFTEST
int smmu_test_probe_config(arm_smmu_hw*hw){
	return smmu_probe_config(hw);
}

int smmu_test_handoff_stop(arm_smmu_hw*hw){
	return smmu_handoff_stop(hw->dev);
}

static uint32_t smmu_handoff_test_read(void*data,uint32_t offset)
{
	arm_smmu_hw*hw=data;
	uint32_t value=mmio_read32(hw->base+offset);
	/* Clearing the faults leaves the read-only format field. */
	for(unsigned cb=0;cb<hw->num_context_banks;cb++)
		if(offset==smmu_context_base(hw,cb)+SMMU_CB_FSR)return value|SMMU_FSR_FORMAT_AARCH64;
	return value;
}

static void smmu_handoff_test_write(void*data,uint32_t offset,uint64_t value,size_t size)
{
	arm_smmu_hw*hw=data;
	uint32_t word=(uint32_t)value;
	if(offset>=SMMU_GR0_S2CR(0)&&offset<SMMU_GR0_S2CR(hw->num_mapping_groups)&&
		hw->qcom_bypass_quirk&&(word&SMMU_S2CR_TYPE_MASK)==SMMU_S2CR_TYPE_BYPASS&&
		(word&SMMU_S2CR_CBNDX_MASK)==SMMU_S2CR_CBNDX_MASK)
		word=(word&~SMMU_S2CR_TYPE_MASK)|SMMU_S2CR_TYPE_FAULT;
	if(word==UINT32_MAX)
		for(unsigned cb=0;cb<hw->num_context_banks;cb++)
			if(offset==smmu_context_base(hw,cb)+SMMU_CB_FSR){
				word=0;
				break;
			}
	mmio_write32(hw->base+offset,word);
	if(size==sizeof(uint64_t))mmio_write32(hw->base+offset+4U,(uint32_t)(value>>32));
}

static const struct smmu_test_mmio smmu_handoff_test_mmio={
	.read=smmu_handoff_test_read,
	.write=smmu_handoff_test_write,
};

/* A hypervisor that keeps bank 0 nested. */
static void smmu_handoff_test_refuse_cbar(void*data,uint32_t offset,uint64_t value,size_t size)
{
	arm_smmu_hw*hw=data;
	if(offset!=smmu_gr1_base(hw)+SMMU_GR1_CBAR(0))smmu_handoff_test_write(data,offset,value,size);
}

static const struct smmu_test_mmio smmu_handoff_test_refusing_mmio={
	.read=smmu_handoff_test_read,
	.write=smmu_handoff_test_refuse_cbar,
};

static void smmu_handoff_test_mmio_init(arm_smmu_hw*hw)
{
	hw->test_mmio=&smmu_handoff_test_mmio;
	hw->test_data=hw;
}

static int smmu_handoff_test_mode(device_dma_handoff_mode mode, const char *name)
{
	const uint32_t firmware_s2cr = 0;
	const uint32_t translated_s2cr = SMMU_S2CR_SHCFG_NSH;
	const uint32_t nested_hlos_cbar = 0x00030003U;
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
	hw->size = 12U << 12;
	hw->base = zalloc(hw->size);
	if (!hw->base)
		goto out;
	smmu_handoff_test_mmio_init(hw);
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
	hw->num_context_banks = 9;
	hw->num_s2_context_banks = 1;
	hw->context_owned[0] = true;
	hw->context_programmed[8] = true;
	domain.hw = hw;
	domain.core.private = &domain;
	domain.context_bank = 0;
	domain.attach_refs = 1;
	hw->num_mapping_groups = ARRAY_SIZE(streams);
	release_domain.hw = hw;
	release_domain.core.private = &release_domain;
	for (unsigned int i = 0; i < ARRAY_SIZE(streams); i++)
		smmu_write_smr(hw, i, streams[i].id, 0, true);
	smmu_write(hw, smmu_context_base(hw, 8) + SMMU_CB_SCTLR, SMMU_SCTLR_M);
	smmu_write(hw, smmu_gr1_base(hw) + SMMU_GR1_CBAR(8), nested_hlos_cbar);
	/* The firmware stream is still matched, but its context was repointed. */
	smmu_write(hw, SMMU_GR0_S2CR(1), 2U);
	device_dma_handoff_set_mode(mode);
	if(!unmap){
		error=smmu_handoff_release(&domain.core,dev);
		if(!error)error=smmu_handoff_restore(&domain.core,dev);
		if(error||streams[0].handed_over||streams[1].handed_over||
				smmu_read(hw,SMMU_GR0_S2CR(0))!=
					(domain.context_bank|translated_s2cr)||
				smmu_read(hw,SMMU_GR0_S2CR(1))!=translated_s2cr){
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
	if (unmap) {
		if (smmu_read(hw, SMMU_GR0_SMR(1)) != 0 ||
		    (smmu_read(hw, SMMU_GR0_S2CR(1)) & SMMU_S2CR_TYPE_MASK) !=
			SMMU_S2CR_TYPE_FAULT) {
			log_error("%s: firmware stream was not retired to FAULT smr=%#x s2cr=%#x",
				name,smmu_read(hw,SMMU_GR0_SMR(1)),smmu_read(hw,SMMU_GR0_S2CR(1)));
			error = EIO;
		}
	}
	if (!error && (smmu_read(hw, smmu_context_base(hw, 8) + SMMU_CB_SCTLR) != 0 ||
			smmu_read(hw, smmu_gr1_base(hw) + SMMU_GR1_CBAR(8)) !=
			SMMU_CBAR_TYPE_S1_TRANS_S2_BYPASS)) {
		log_error("%s: unkept non-QCOM OS context was not reset", name);
		error = EIO;
	}
	for (unsigned int i = 0; i < 3U; i += 2) {
		uint32_t smr = smmu_read(hw, SMMU_GR0_SMR(i));
		uint32_t s2cr = smmu_read(hw, SMMU_GR0_S2CR(i));
		uint32_t expected = unmap ? 0 : SMMU_SMR_VALID | streams[i].id;
		uint32_t type = unmap ? SMMU_S2CR_TYPE_FAULT : 0;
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
	smmu_handoff_test_mmio_init(hw);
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
	for (unsigned int cb = 0; cb < hw->num_context_banks && cb < SMMU_MAX_CONTEXTS; cb++) {
		if (!__atomic_load_n(&hw->context_programmed[cb],__ATOMIC_ACQUIRE))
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
	for (unsigned int cb = 0; cb < hw->num_context_banks && cb < SMMU_MAX_CONTEXTS; cb++) {
		if (cb == kept_cb || !__atomic_load_n(&hw->context_programmed[cb],__ATOMIC_ACQUIRE))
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
	smmu_handoff_test_mmio_init(hw);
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
	smmu_handoff_test_mmio_init(hw);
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
	hw->context_programmed[0] = true;
	hw->context_owned[1] = true;
	hw->context_programmed[1] = true;
	smmu_write(hw, SMMU_GR0_S2CR(0), firmware_s2cr);
	smmu_write_smr(hw, 0, streams[0].id, 0, true);
	/* Untouched slot 1 carries a stale S2CR pointing at a CB/bypass state. */
	smmu_write(hw, SMMU_GR0_S2CR(1), 3U);
	smmu_write_smr(hw, 1, 0, 0, false);
	smmu_write(hw, SMMU_GR0_S2CR(2), 1U);
	smmu_write_smr(hw, 2, streams[2].id, 0, true);
	smmu_write(hw, smmu_context_base(hw, 0) + SMMU_CB_SCTLR, SMMU_SCTLR_M);
	smmu_write(hw, smmu_gr1_base(hw) + SMMU_GR1_CBAR(0), nested_hlos_cbar);
	smmu_write(hw, smmu_context_base(hw, 1) + SMMU_CB_SCTLR, SMMU_SCTLR_M);
	smmu_write(hw, smmu_gr1_base(hw) + SMMU_GR1_CBAR(1), nested_hlos_cbar);

	device_dma_handoff_set_mode(DEVICE_DMA_HANDOFF_UNMAP);
	error = smmu_handoff_stop(dev);
	if (error)
		goto out;
	if (smmu_read(hw, SMMU_GR0_SMR(0)) != 0 ||
	    (smmu_read(hw, SMMU_GR0_S2CR(0)) & SMMU_S2CR_TYPE_MASK) !=
		SMMU_S2CR_TYPE_FAULT) {
		log_error("qcom skip-init: firmware slot 0 was not retired to FAULT");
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
	if (smmu_read(hw, smmu_context_base(hw, 0) + SMMU_CB_SCTLR) != 0 ||
	    smmu_read(hw, smmu_gr1_base(hw) + SMMU_GR1_CBAR(0)) !=
		SMMU_CBAR_TYPE_S1_TRANS_S2_BYPASS) {
		log_error("qcom skip-init: non-stream CB 0 was not reset");
		error = EIO;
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
	smmu_handoff_test_mmio_init(hw);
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
	for (unsigned int cb = 0; cb < hw->num_context_banks && cb < SMMU_MAX_CONTEXTS; cb++) {
		if (!__atomic_load_n(&hw->context_programmed[cb],__ATOMIC_ACQUIRE))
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
	for (unsigned int cb = 0; cb < hw->num_context_banks && cb < SMMU_MAX_CONTEXTS; cb++) {
		if (kept_cb[cb] || !__atomic_load_n(&hw->context_programmed[cb],__ATOMIC_ACQUIRE))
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

/*
 * An Adreno SMMU with a stream this boot created (the GMU's SID 5 on CB 0):
 * once its consumer is DMA-stopped the handoff leaves no valid SMR and resets
 * the bank; while it may still master, the route is kept (bypass context).
 */
static int smmu_handoff_test_adreno_own_stream(bool stopped)
{
	static const arm_smmu_profile qcom_500 = {
		.version = ARM_SMMU_V2,
		.qcom = true,
		.mmu500 = true,
		.qsmmuv500 = true,
	};
	static uint64_t storage[64];
	arm_smmu_stream streams[] = {
		{.valid = true, .id = 5, .refs = 1, .context_bank = 0},
		{.valid = false},
	};
	unsigned slots[] = {0};
	arm_smmu_attachment attachment = {.slots = slots, .count = ARRAY_SIZE(slots)};
	const uint32_t cbar = 0x00030003U;
	fdt tree = storage;
	arm_smmu_hw *hw = zalloc(sizeof(*hw));
	device *dev = zalloc(sizeof(*dev));
	device *gmu = zalloc(sizeof(*gmu));
	int node = -1, error = ENOMEM;

	if (!hw || !dev || !gmu)
		goto out;
	error = EIO;
	if (fdt_create_empty_tree(tree, sizeof(storage)) || (node = fdt_add_subnode(tree, 0, "iommu")) < 0 ||
	    fdt_setprop_string(tree, node, "compatible", "qcom,adreno-smmu"))
		goto out;
	error = ENOMEM;
	hw->size = 8U << 12;
	hw->base = zalloc(hw->size);
	if (!hw->base)
		goto out;
	smmu_handoff_test_mmio_init(hw);
	mutex_init(&hw->lock, "arm-smmu-adreno-own-test");
	dev->data = hw;
	dev->of = (of_node){.fdt = &tree, .node = node};
	gmu->dma_stopped = stopped;
	attachment.consumer = gmu;
	hw->dev = dev;
	hw->profile = &qcom_500;
	hw->configured = true;
	hw->stream_match = true;
	hw->streams = streams;
	hw->attachments = &attachment;
	hw->pgshift = 12;
	hw->numpage = 2;
	hw->num_context_banks = 4;
	hw->num_mapping_groups = ARRAY_SIZE(streams);
	hw->context_owned[0] = true;
	hw->context_programmed[0] = true;
	smmu_write(hw, SMMU_GR0_S2CR(0), 0U);
	smmu_write_smr(hw, 0, streams[0].id, 0, true);
	smmu_write(hw, smmu_context_base(hw, 0) + SMMU_CB_SCTLR, SMMU_SCTLR_M);
	smmu_write(hw, smmu_gr1_base(hw) + SMMU_GR1_CBAR(0), cbar);
	device_dma_handoff_set_mode(DEVICE_DMA_HANDOFF_DEFAULT);
	error = smmu_handoff_stop(dev);
	if (error)
		goto out;
	for (unsigned int i = 0; i < ARRAY_SIZE(streams); i++) {
		uint32_t smr = smmu_read(hw, SMMU_GR0_SMR(i));
		uint32_t s2cr = smmu_read(hw, SMMU_GR0_S2CR(i));
		bool kept = !stopped && i == 0;

		if (kept ? smr != (SMMU_SMR_VALID | streams[i].id) || (s2cr & SMMU_S2CR_TYPE_MASK) :
			   (smr & SMMU_SMR_VALID) || (s2cr & SMMU_S2CR_TYPE_MASK) != SMMU_S2CR_TYPE_FAULT) {
			log_error("adreno own stream (stopped %d): slot %u SMR %#x S2CR %#x", stopped, i, smr, s2cr);
			error = EIO;
		}
	}
	if (stopped && (smmu_read(hw, smmu_context_base(hw, 0) + SMMU_CB_SCTLR) ||
			smmu_read(hw, smmu_gr1_base(hw) + SMMU_GR1_CBAR(0)) != SMMU_CBAR_TYPE_S1_TRANS_S2_BYPASS)) {
		log_error("adreno own stream: its context bank 0 was not reset");
		error = EIO;
	}
out:
	if (hw)
		free(hw->base);
	free(hw);
	free(dev);
	free(gmu);
	return error;
}

/*
 * The tablet a previous system left with 93 streams in 45 of 83 context
 * banks: its streams fault after the handoff and take no bank, while the
 * stream of a consumer of this boot and the declared boot display's stream
 * keep a route each. The banks its streams left are off and unnested; if the
 * hypervisor refuses that, the stop fails and they stay reserved.
 */
static int smmu_handoff_test_previous_system(bool refuse)
{
	enum { STREAMS = 93, GROUPS = 132, BANKS = 83, HELD = 45, DISPLAY = 7 };
	const uint32_t nested_hlos_cbar = 0x00030003U;
	static const arm_smmu_profile qcom_500 = {
		.version = ARM_SMMU_V2,
		.qcom = true,
		.mmu500 = true,
		.qsmmuv500 = true,
	};
	unsigned slots[] = {STREAMS};
	arm_smmu_attachment attachment = {.slots = slots, .count = ARRAY_SIZE(slots)};
	arm_smmu_hw *hw = zalloc(sizeof(*hw));
	arm_smmu_stream *streams = calloc(GROUPS, sizeof(*streams));
	device *dev = zalloc(sizeof(*dev));
	device *consumer = zalloc(sizeof(*consumer));
	int error = ENOMEM;

	if (!hw || !streams || !dev || !consumer)
		goto out;
	hw->size = (2U + BANKS) << 12;
	hw->base = zalloc(hw->size);
	if (!hw->base)
		goto out;
	smmu_handoff_test_mmio_init(hw);
	mutex_init(&hw->lock, "arm-smmu-previous-system-test");
	dev->data = hw;
	attachment.consumer = consumer;
	hw->dev = dev;
	hw->profile = &qcom_500;
	hw->configured = true;
	hw->stream_match = true;
	hw->skip_init = true;
	hw->previous_system = true;
	hw->streams = streams;
	hw->attachments = &attachment;
	hw->pgshift = 12;
	hw->numpage = 2;
	hw->num_context_banks = BANKS;
	hw->num_mapping_groups = GROUPS;
	for (unsigned int cb = 0; cb < HELD; cb++) {
		hw->context_owned[cb] = true;
		hw->context_firmware[cb / 32U] |= BIT(cb % 32U);
		hw->context_previous[cb / 32U] |= BIT(cb % 32U);
		smmu_write(hw, smmu_context_base(hw, cb) + SMMU_CB_SCTLR, SMMU_SCTLR_M);
		smmu_write(hw, smmu_gr1_base(hw) + SMMU_GR1_CBAR(cb), nested_hlos_cbar);
	}
	for (unsigned int slot = 0; slot <= STREAMS; slot++) {
		unsigned int cb = slot == STREAMS ? HELD : slot % HELD;

		streams[slot] = (arm_smmu_stream){
			.valid = true, .firmware = slot != STREAMS, .id = (uint16_t)(0x100U + slot),
			.saved_s2cr = cb, .context_bank = (uint8_t)cb,
			.boot_preserved = slot != STREAMS, .boot_declared = slot == DISPLAY,
		};
		smmu_write(hw, SMMU_GR0_S2CR(slot), cb);
		smmu_write_smr(hw, slot, streams[slot].id, 0, true);
	}
	hw->context_owned[HELD] = true;
	hw->context_programmed[HELD] = true;
	device_dma_handoff_set_mode(DEVICE_DMA_HANDOFF_DEFAULT);
	if (refuse)
		hw->test_mmio = &smmu_handoff_test_refusing_mmio;
	error = smmu_handoff_stop(dev);
	if (refuse) {
		bool reserved = hw->context_owned[0] && (hw->context_previous[0] & BIT(0));

		if (error != EIO || !reserved)
			log_error("previous system: a refused bank gives %d, reserved %d", error, reserved);
		error = error == EIO && reserved ? 0 : EIO;
		goto out;
	}
	if (error) {
		log_error("previous system: the stop failed: %s", strerror(error));
		goto out;
	}
	for (unsigned int slot = 0; slot < GROUPS; slot++) {
		uint32_t smr = smmu_read(hw, SMMU_GR0_SMR(slot));
		uint32_t s2cr = smmu_read(hw, SMMU_GR0_S2CR(slot));
		bool kept = slot == STREAMS || slot == DISPLAY;

		if (kept ? smr != (SMMU_SMR_VALID | streams[slot].id) || (s2cr & SMMU_S2CR_TYPE_MASK) :
			   smr != 0 || (s2cr & SMMU_S2CR_TYPE_MASK) != SMMU_S2CR_TYPE_FAULT) {
			log_error("previous system: slot %u has SMR %#x S2CR %#x", slot, smr, s2cr);
			error = EIO;
		}
	}
	for (unsigned int cb = 0; cb < HELD; cb++) {
		uint32_t sctlr = smmu_read(hw, smmu_context_base(hw, cb) + SMMU_CB_SCTLR);
		uint32_t cbar = smmu_read(hw, smmu_gr1_base(hw) + SMMU_GR1_CBAR(cb));
		bool on = (sctlr & SMMU_SCTLR_M) != 0;

		if (on != (cb == DISPLAY) || hw->context_owned[cb] != (cb == DISPLAY) ||
		    cbar != (cb == DISPLAY ? nested_hlos_cbar : SMMU_CBAR_TYPE_S1_TRANS_S2_BYPASS)) {
			log_error("previous system: bank %u is left with SCTLR %#x CBAR %#x, owned %d",
				  cb, sctlr, cbar, hw->context_owned[cb]);
			error = EIO;
		}
	}
out:
	if (hw)
		free(hw->base);
	free(hw);
	free(streams);
	free(dev);
	free(consumer);
	return error;
}

/*
 * Two stopped consumers of this boot, the first serving the boot disk. After
 * a previous system only that one stays reachable, untranslated; a cold boot
 * ignores the mark. Without a free bank the stop fails instead of faulting it.
 * That the previous system's own streams were cut off before (cut) changes nothing.
 */
/* Which of the two disks' controllers have to go on: by a mark, by their driver, or by neither any more. */
enum smmu_test_disks {
	SMMU_TEST_MARKED,
	SMMU_TEST_BUILTIN,
	SMMU_TEST_BOTH_BUILTIN,
	SMMU_TEST_ENDED,
};

static int smmu_handoff_test_disks(bool previous, bool cut, unsigned int banks, device_dma_handoff_mode mode,
				   enum smmu_test_disks disks)
{
	static const arm_smmu_profile qcom_500 = {
		.version = ARM_SMMU_V2,
		.qcom = true,
		.mmu500 = true,
		.qsmmuv500 = true,
	};
	arm_smmu_stream streams[] = {
		{.valid = true, .refs = 1, .id = 0x60, .context_bank = 0},
		{.valid = true, .refs = 1, .id = 0x80, .context_bank = 1},
	};
	unsigned slots[] = {0, 1};
	arm_smmu_attachment attachments[ARRAY_SIZE(streams)] = {
		{.slots = &slots[0], .count = 1, .next = &attachments[1]},
		{.slots = &slots[1], .count = 1},
	};
	arm_smmu_hw *hw = zalloc(sizeof(*hw));
	device *dev = zalloc(sizeof(*dev));
	device *consumers = calloc(ARRAY_SIZE(streams), sizeof(*consumers));
	bool full = banks == ARRAY_SIZE(streams);
	unsigned int kept = disks == SMMU_TEST_BOTH_BUILTIN ? 2U : disks == SMMU_TEST_ENDED ? 0U : 1U;
	int error = ENOMEM;

	if (!hw || !dev || !consumers)
		goto out;
	hw->size = (2U + banks) << 12;
	hw->base = zalloc(hw->size);
	if (!hw->base)
		goto out;
	smmu_handoff_test_mmio_init(hw);
	mutex_init(&hw->lock, "arm-smmu-boot-disk-test");
	dev->data = hw;
	hw->dev = dev;
	hw->profile = &qcom_500;
	hw->configured = true;
	hw->stream_match = true;
	hw->skip_init = previous;
	hw->previous_system = previous;
	hw->streams = streams;
	hw->attachments = attachments;
	hw->pgshift = 12;
	hw->numpage = 2;
	hw->num_context_banks = banks;
	hw->num_mapping_groups = ARRAY_SIZE(streams);
	for (unsigned int slot = 0; slot < ARRAY_SIZE(streams); slot++) {
		attachments[slot].consumer = &consumers[slot];
		consumers[slot].dma_stopped = true;
		hw->context_owned[slot] = true;
		hw->context_programmed[slot] = true;
		smmu_write(hw, smmu_context_base(hw, slot) + SMMU_CB_SCTLR, SMMU_SCTLR_M);
		smmu_write(hw, SMMU_GR0_S2CR(slot), slot);
		smmu_write_smr(hw, slot, streams[slot].id, 0, true);
	}
	if (cut) {
		iommu_provider provider = {.private = hw};

		smmu_write(hw, SMMU_GR0_SCR0, SMMU_SCR0_USFCFG);
		if ((error = smmu_drop_previous(&provider, false)))
			goto out;
	}
	device_dma_boot_begin();
	if (disks == SMMU_TEST_MARKED || disks == SMMU_TEST_ENDED) {
		device_dma_boot_mark(&consumers[0]);
	} else {
		/* As by a probe that ends after the marks were made. */
		for (unsigned int i = 0; i < kept; i++)
			consumers[i].dma_handoff_builtin = true;
	}
	if (disks == SMMU_TEST_ENDED) {
		/* That handoff failed; neither a mark of it nor a built-in disk counts for one to another kernel. */
		consumers[1].dma_handoff_builtin = true;
		device_dma_boot_end();
	}
	device_dma_handoff_set_mode(mode);
	error = smmu_handoff_stop(dev);
	if (full) {
		if (error != ENOSPC)
			log_error("boot disk: the stop returned %d without a free bank", error);
		error = error == ENOSPC ? 0 : EIO;
		goto out;
	}
	if (error)
		goto out;
	for (unsigned int slot = 0; slot < ARRAY_SIZE(streams); slot++) {
		uint32_t smr = smmu_read(hw, SMMU_GR0_SMR(slot));
		uint32_t s2cr = smmu_read(hw, SMMU_GR0_S2CR(slot));
		unsigned int cb = s2cr & SMMU_S2CR_CBNDX_MASK;
		bool open = smr == (SMMU_SMR_VALID | streams[slot].id) && !(s2cr & SMMU_S2CR_TYPE_MASK) &&
			    cb < banks && !(smmu_read(hw, smmu_context_base(hw, cb) + SMMU_CB_SCTLR) & SMMU_SCTLR_M);
		bool shut = !smr && (s2cr & SMMU_S2CR_TYPE_MASK) == SMMU_S2CR_TYPE_FAULT;

		if (previous && slot < kept ? !open : !shut) {
			log_error("boot disk %d: previous %d slot %u has SMR %#x S2CR %#x", disks, previous, slot,
				  smr, s2cr);
			error = EIO;
		}
	}
out:
	device_dma_boot_end();
	if (hw)
		free(hw->base);
	free(hw);
	free(dev);
	free(consumers);
	return error;
}

static int smmu_handoff_test_boot_disk(bool previous, bool cut, unsigned int banks, device_dma_handoff_mode mode)
{
	return smmu_handoff_test_disks(previous, cut, banks, mode, SMMU_TEST_MARKED);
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
	failed += smmu_handoff_test_adreno_own_stream(true) != 0;
	failed += smmu_handoff_test_adreno_own_stream(false) != 0;
	failed += smmu_handoff_test_previous_system(false) != 0;
	failed += smmu_handoff_test_previous_system(true) != 0;
	failed += smmu_handoff_test_boot_disk(true, false, 8, DEVICE_DMA_HANDOFF_DEFAULT) != 0;
	failed += smmu_handoff_test_boot_disk(true, false, 8, DEVICE_DMA_HANDOFF_UNMAP) != 0;
	failed += smmu_handoff_test_boot_disk(true, true, 8, DEVICE_DMA_HANDOFF_DEFAULT) != 0;
	failed += smmu_handoff_test_boot_disk(true, true, 8, DEVICE_DMA_HANDOFF_UNMAP) != 0;
	failed += smmu_handoff_test_boot_disk(true, false, 2, DEVICE_DMA_HANDOFF_DEFAULT) != 0;
	failed += smmu_handoff_test_boot_disk(false, false, 8, DEVICE_DMA_HANDOFF_DEFAULT) != 0;
	failed += smmu_handoff_test_disks(true, false, 8, DEVICE_DMA_HANDOFF_DEFAULT, SMMU_TEST_BUILTIN) != 0;
	failed += smmu_handoff_test_disks(true, false, 8, DEVICE_DMA_HANDOFF_UNMAP, SMMU_TEST_BOTH_BUILTIN) != 0;
	failed += smmu_handoff_test_disks(false, false, 8, DEVICE_DMA_HANDOFF_DEFAULT, SMMU_TEST_BUILTIN) != 0;
	failed += smmu_handoff_test_disks(true, false, 8, DEVICE_DMA_HANDOFF_DEFAULT, SMMU_TEST_ENDED) != 0;
	device_dma_handoff_set_mode(saved);
	log_info("ARM SMMU handoff self test done: %u passed, %u failed", 21U - failed, failed);
	return failed ? EIO : 0;
}

REGISTER_DRIVER_SELFTEST(arm_smmu_handoff, "arm-smmu-handoff", "ARM SMMU stream handoff modes",
	smmu_handoff_selftest, SELFTEST_EXPLICIT);
#endif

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
		.previous_system=hw->previous_system,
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
