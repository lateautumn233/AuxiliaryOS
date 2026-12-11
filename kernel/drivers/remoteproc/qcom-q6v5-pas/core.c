/*
 * Copyright (C) 2026 BigfootACA <bigfoot@classfun.cn>
 * SPDX-License-Identifier: GPL-2.0-only
 *
 * Qualcomm Peripheral Authentication Service remoteproc driver, derived
 * from Linux qcom_q6v5_pas.c.
 */

#define TAG "qcom-q6v5-pas"
#include "qcom-q6v5-pas.h"
#include<stdio.h>

static mutex qcom_pas_boot_lock=mutex_initiator("qcom-pas-boot");

static int qcom_pas_lock_boot(qcom_pas*pas){
	int r;
	if(unlikely(!pas))return EINVAL;
	if(pas->boot_lock_held)return EALREADY;
	if((r=mutex_lock(&qcom_pas_boot_lock))!=0)return r;
	pas->boot_lock_held=true;
	return 0;
}

static void qcom_pas_unlock_boot(qcom_pas*pas){
	if(!pas||!pas->boot_lock_held)return;
	pas->boot_lock_held=false;
	mutex_unlock(&qcom_pas_boot_lock);
}

static int qcom_pas_get_memory(qcom_pas*pas,unsigned index,uint64_t*physical,size_t*size){
	of_phandle_args args;
	uint64_t base,length;
	int r;
	if(unlikely(!pas||!physical||!size))return EINVAL;
	if((r=of_parse_phandle_with_fixed_args(&pas->dev->of,"memory-region",0,(int)index,&args))!=0)return r;
	if((r=of_reserved_memory_claim(&args.node)))return r;
	if(unlikely(!of_get_reg(&args.node,0,&base,&length)||!length||of_get_reg(&args.node,1,NULL,NULL)))return EINVAL;
	if(unlikely(base>UINT64_MAX-length||base>UINTN_MAX||length>SIZE_MAX||(base&(PAGE_SIZE-1U))||(length&(PAGE_SIZE-1U))))return ERANGE;
	*physical=base,*size=(size_t)length;
	return 0;
}

int qcom_pas_init_memory(qcom_pas*pas){
	int r;
	if(unlikely(!pas||!pas->desc))return EINVAL;
	if(pas->mem_size&&(!pas->desc->dtb_pas_id||pas->dtb_mem_size))return 0;
	if((r=qcom_pas_get_memory(pas,0,&pas->mem_phys,&pas->mem_size))!=0){
		dev_err(pas->dev,"unable to resolve firmware memory-region: %s",strerror(r));
		return r;
	}
	pas->mem_reloc=pas->mem_phys;
	if(!pas->desc->dtb_pas_id)return 0;
	if((r=qcom_pas_get_memory(pas,1,&pas->dtb_mem_phys,&pas->dtb_mem_size))!=0){
		dev_err(pas->dev,"unable to resolve DTB memory-region: %s",strerror(r));
		return r;
	}
	pas->dtb_mem_reloc=pas->dtb_mem_phys;
	return 0;
}

int qcom_pas_map_memory(qcom_pas*pas){
	memory_map_flags flags={.num=MEM_FLAG_RW|MEM_FLAG_UNCACHED};
	int r;
	if(unlikely(!pas))return EINVAL;
	if((r=qcom_pas_init_memory(pas))!=0)return r;
	if(!pas->mem_region){
		pas->mem_region=vmap_phys((uintn_t)pas->mem_phys,pas->mem_size,MEM_RESERVED,flags);
		if(!pas->mem_region)return errno?:ENOMEM;
	}
	if(!pas->desc->dtb_pas_id||pas->dtb_mem_region)return 0;
	pas->dtb_mem_region=vmap_phys((uintn_t)pas->dtb_mem_phys,pas->dtb_mem_size,MEM_RESERVED,flags);
	if(pas->dtb_mem_region)return 0;
	r=errno?:ENOMEM;
	vfree(pas->mem_region);
	pas->mem_region=NULL;
	return r;
}

void qcom_pas_unmap_memory(qcom_pas*pas){
	if(!pas)return;
	if(pas->dtb_mem_region)vfree(pas->dtb_mem_region),pas->dtb_mem_region=NULL;
	if(pas->mem_region)vfree(pas->mem_region),pas->mem_region=NULL;
}

/*
 * A shared region is returned as well. Whoever loads the remote next, a later
 * load or the next OS, assigns it anew from HLOS alone, as firmware left it.
 */
int qcom_pas_unassign_memory(qcom_pas*pas){
	qcom_scm_vmperm hlos={
		.vmid=QCOM_SCM_VMID_HLOS,
		.perm=QCOM_SCM_PERM_RW,
	};
	int first=0,r;
	if(!pas)return 0;
	while(pas->assigned_count){
		unsigned index=pas->assigned_count-1U;
		if(!pas->region_assign_owners[index]){
			pas->assigned_count--;
			continue;
		}
		r=qcom_scm_assign_mem(
			pas->region_assign_phys[index],
			pas->region_assign_size[index],
			&pas->region_assign_owners[index],
			&hlos,
			1
		);
		if(r){
			dev_err(pas->dev,"failed to restore memory-region %u: %s",index,strerror(r));
			if(!first)first=r;
			break;
		}
		pas->assigned_count--;
	}
	return first;
}

int qcom_pas_assign_memory(qcom_pas*pas){
	qcom_scm_vmperm permissions[2];
	unsigned count;
	int r,rollback;
	if(!pas->desc->region_assign_idx)return 0;
	if(unlikely(!pas->desc->region_assign_count||pas->desc->region_assign_count>QCOM_PAS_MAX_ASSIGN_COUNT||pas->desc->region_assign_vmid>=64U))
		return EINVAL;
	for(unsigned index=0;index<pas->desc->region_assign_count;index++){
		r=qcom_pas_get_memory(pas,pas->desc->region_assign_idx+index,&pas->region_assign_phys[index],&pas->region_assign_size[index]);
		if(r)goto fail;
		pas->region_assign_owners[index]=UINT64_C(1)<<QCOM_SCM_VMID_HLOS;
		count=0;
		if(pas->desc->region_assign_shared)permissions[count++]=
			(qcom_scm_vmperm){QCOM_SCM_VMID_HLOS,QCOM_SCM_PERM_RW};
		permissions[count++]=(qcom_scm_vmperm){
			pas->desc->region_assign_vmid,QCOM_SCM_PERM_RW,
		};
		r=qcom_scm_assign_mem(
			pas->region_assign_phys[index],
			pas->region_assign_size[index],
			&pas->region_assign_owners[index],
			permissions,
			count
		);
		if(r&&pas->desc->region_assign_shared){
			/*
			 * After kexec the previous OS's PAS/ipclite drivers have already
			 * shared this region with an owner set we cannot know; leave it as
			 * it is and never hand it back (owners 0).
			 */
			dev_info(pas->dev,"memory-region %u already shared by the previous OS (%s), keeping it",index,strerror(r));
			pas->region_assign_owners[index]=0;
			r=0;
		}
		if(r)goto fail;
		pas->assigned_count++;
	}
	return 0;
fail:
	dev_err(pas->dev,"failed to assign shared memory-region %u: %s",pas->assigned_count,strerror(r));
	rollback=qcom_pas_unassign_memory(pas);
	return rollback?:r;
}

int qcom_pas_get_clocks(qcom_pas*pas){
	int r;
	if(pas->legacy_binding){
		int count;
		if(!pas->desc->auto_boot)return 0;
		count=of_count_string(&pas->dev->of,"qcom,proxy-clock-names");
		if(count==-FDT_ERR_NOTFOUND)return 0;
		if(count<0)return EINVAL;
		if((unsigned)count>QCOM_PAS_MAX_PROXY_CLOCKS)return E2BIG;
		for(int index=0;index<count;index++){
			char*name=of_read_string_index(&pas->dev->of,"qcom,proxy-clock-names",index,NULL);
			clk*clock;
			if(!name)return errno?:EINVAL;
			errno=0,clock=clk_get(pas->dev,name);
			free(name);
			if(!clock)return errno?:EPROBE_DEFER;
			pas->proxy_clocks[pas->proxy_clock_count++]=clock;
		}
		return 0;
	}
	if(pas->desc->no_q6v5)return 0;
	errno=0,pas->xo=clk_get(pas->dev,"xo");
	if(!pas->xo)return errno?:EPROBE_DEFER;
	errno=0,pas->aggre2=clk_get_optional(pas->dev,"aggre2");
	if(!pas->aggre2&&(r=errno)!=0)return r;
	return 0;
}

/* Proxy rails named by list, each with an optional <uV uA> vote under the property format. */
static int qcom_pas_get_proxy_regulators(qcom_pas*pas,const char*list,const char*vote_format){
	int count=of_count_string(&pas->dev->of,list),r;
	if(count==-FDT_ERR_NOTFOUND)return 0;
	if(count<0)return EINVAL;
	if((unsigned)count>QCOM_PAS_MAX_PROXY_REGULATORS)return E2BIG;
	for(int index=0;index<count;index++){
		char property[96];
		char*name=of_read_string_index(&pas->dev->of,list,index,NULL);
		regulator*reg;
		uint32_t voltage,load;
		int values,written;
		if(!name)return errno?:EINVAL;
		errno=0,reg=regulator_get_optional(pas->dev,name);
		if(!reg){
			r=errno;
			if(r==ENODEV)dev_warn(pas->dev,"proxy supply %s has no regulator",name);
			free(name);
			if(r==ENODEV)continue;
			return r?:EPROBE_DEFER;
		}
		written=snprintf(property,sizeof(property),vote_format,name);
		free(name);
		if(unlikely(written<0||(size_t)written>=sizeof(property))){
			regulator_put(reg);
			return ENAMETOOLONG;
		}
		values=of_count_u32(&pas->dev->of,property);
		if(values>=0&&values!=2){
			regulator_put(reg);
			return EINVAL;
		}
		if(values<0&&values!=-FDT_ERR_NOTFOUND){
			regulator_put(reg);
			return EINVAL;
		}
		pas->proxy_regulators[pas->proxy_regulator_count]=reg;
		if(values==2){
			if(of_read_u32_index(&pas->dev->of,property,0,&voltage)!=0||of_read_u32_index(&pas->dev->of,property,1,&load)!=0){
				regulator_put(reg);
				pas->proxy_regulators[pas->proxy_regulator_count]=NULL;
				return EINVAL;
			}
			pas->proxy_regulator_voltages[pas->proxy_regulator_count]=voltage;
			pas->proxy_regulator_loads[pas->proxy_regulator_count]=load;
		}
		pas->proxy_regulator_count++;
	}
	return 0;
}

int qcom_pas_get_regulators(qcom_pas*pas){
	const char*cx_name=pas->legacy_binding?"vdd_cx":"cx";
	const char*px_name=pas->legacy_binding?"vdd_mx":"px";
	int r;
	if(pas->legacy_binding){
		fdt tree=of_node_get_fdt(&pas->dev->of);
		if(!pas->desc->auto_boot)return 0;
		pas->keep_proxy_regulators_on=tree&&fdt_getprop(tree,pas->dev->of.node,"qcom,keep-proxy-regs-on",NULL);
		return qcom_pas_get_proxy_regulators(pas,"qcom,proxy-reg-names","qcom,%s-uV-uA");
	}
	/* Downstream votes its rails as supplies named in reg-names instead of power domains. */
	if(pas->supply_binding)return qcom_pas_get_proxy_regulators(pas,"reg-names","%s-uV-uA");
	errno=0,pas->cx=regulator_get_optional(pas->dev,cx_name);
	if(!pas->cx&&(r=errno)!=0&&r!=ENODEV)return r;
	if(pas->cx&&(r=regulator_set_load(pas->cx,100000))!=0&&r!=ENOTSUP)return r;
	errno=0,pas->px=regulator_get_optional(pas->dev,px_name);
	if(!pas->px&&(r=errno)!=0&&r!=ENODEV)return r;
	return 0;
}

int qcom_pas_get_power_domains(qcom_pas*pas){
	const char*const*names=pas->desc->proxy_pd_names;
	int r;
	if(!names||pas->supply_binding)return 0;
	for(unsigned index=0;names[index];index++){
		if(unlikely(index>=QCOM_PAS_MAX_PROXY_PDS))return E2BIG;
		errno=0,pas->proxy_pds[index]=power_domain_get(pas->dev,names[index]);
		if(!pas->proxy_pds[index])return errno?:EPROBE_DEFER;
		pas->proxy_pd_count++;
	}
	for(unsigned index=0;index<pas->proxy_pd_count;index++)if(!pas->proxy_pds[index]){
		r=EPROTO;
		return r;
	}
	return 0;
}

static int qcom_pas_enable_power_domains(qcom_pas*pas){
	unsigned enabled=0;
	int r;
	for(unsigned index=0;index<pas->proxy_pd_count;index++){
		r=power_domain_set_performance_state(pas->proxy_pds[index],UINT32_MAX);
		if(r&&r!=ENOTSUP)goto fail;
		if((r=power_domain_power_on(pas->proxy_pds[index]))!=0){
			(void)power_domain_set_performance_state(pas->proxy_pds[index],0);
			goto fail;
		}
		enabled++;
	}
	return 0;
fail:
	while(enabled){
		power_domain_handle*pd=pas->proxy_pds[--enabled];
		(void)power_domain_set_performance_state(pd,0);
		(void)power_domain_power_off(pd);
	}
	return r;
}

static void qcom_pas_disable_power_domains(qcom_pas*pas){
	for(unsigned index=0;index<pas->proxy_pd_count;index++){
		power_domain_handle*pd=pas->proxy_pds[index];
		(void)power_domain_set_performance_state(pd,0);
		(void)power_domain_power_off(pd);
	}
}

static void qcom_pas_disable_legacy_resources(qcom_pas*pas,bool handover){
	for(unsigned index=pas->proxy_clock_count;index>0;index--){
		uint32_t mask=(uint32_t)BIT(index-1U);
		if(!(pas->proxy_clock_enabled_mask&mask))continue;
		clk_disable_unprepare(pas->proxy_clocks[index-1U]);
		pas->proxy_clock_enabled_mask&=~mask;
	}
	for(unsigned index=pas->proxy_regulator_count;index>0;index--){
		uint32_t mask=(uint32_t)BIT(index-1U);
		if(pas->proxy_regulator_voltages[index-1U])
			(void)regulator_set_voltage(pas->proxy_regulators[index-1U],0,INT_MAX);
		if(pas->proxy_regulator_loads[index-1U])
			(void)regulator_set_load(pas->proxy_regulators[index-1U],0);
		if(!(pas->proxy_regulator_enabled_mask&mask))continue;
		if(handover&&pas->keep_proxy_regulators_on)continue;
		(void)regulator_disable(pas->proxy_regulators[index-1U]);
		pas->proxy_regulator_enabled_mask&=~mask;
	}
}

static int qcom_pas_enable_legacy_resources(qcom_pas*pas){
	int r;
	for(unsigned index=0;index<pas->proxy_regulator_count;index++){
		if(pas->proxy_regulator_voltages[index]){
			r=regulator_set_voltage(pas->proxy_regulators[index],(int)pas->proxy_regulator_voltages[index],INT_MAX);
			if(r)goto fail;
		}
		if(pas->proxy_regulator_loads[index]){
			r=regulator_set_load(pas->proxy_regulators[index],(int)pas->proxy_regulator_loads[index]);
			if(r&&r!=ENOTSUP)goto fail;
		}
		if((r=regulator_enable(pas->proxy_regulators[index]))!=0)goto fail;
		pas->proxy_regulator_enabled_mask|=(uint32_t)BIT(index);
	}
	for(unsigned index=0;index<pas->proxy_clock_count;index++){
		if((r=clk_prepare_enable(pas->proxy_clocks[index]))!=0)goto fail;
		pas->proxy_clock_enabled_mask|=(uint32_t)BIT(index);
	}
	return 0;
fail:
	qcom_pas_disable_legacy_resources(pas,false);
	return r;
}

int qcom_pas_enable_resources(qcom_pas*pas){
	int r;
	if((r=qcom_pas_enable_power_domains(pas))!=0)return r;
	if(pas->legacy_binding){
		if((r=qcom_pas_enable_legacy_resources(pas))!=0)goto disable_pds;
		pas->resources_on=true;
		return 0;
	}
	if(pas->xo&&(r=clk_prepare_enable(pas->xo))!=0)goto disable_pds;
	if(pas->aggre2&&(r=clk_prepare_enable(pas->aggre2))!=0)goto disable_xo;
	if(pas->cx&&(r=regulator_enable(pas->cx))!=0)goto disable_aggre2;
	if(pas->px&&(r=regulator_enable(pas->px))!=0)goto disable_cx;
	if(pas->supply_binding&&(r=qcom_pas_enable_legacy_resources(pas))!=0)goto disable_px;
	pas->resources_on=true;
	return 0;
disable_px:
	if(pas->px)(void)regulator_disable(pas->px);
disable_cx:
	if(pas->cx)(void)regulator_disable(pas->cx);
disable_aggre2:
	if(pas->aggre2)clk_disable_unprepare(pas->aggre2);
disable_xo:
	if(pas->xo)clk_disable_unprepare(pas->xo);
disable_pds:
	qcom_pas_disable_power_domains(pas);
	return r;
}

static void qcom_pas_disable_resources_mode(qcom_pas*pas,bool handover){
	if(!pas)return;
	if(pas->legacy_binding){
		if(!pas->resources_on&&!pas->proxy_clock_enabled_mask&&!pas->proxy_regulator_enabled_mask)return;
		qcom_pas_disable_legacy_resources(pas,handover);
		if(pas->resources_on)qcom_pas_disable_power_domains(pas);
		pas->resources_on=false;
		return;
	}
	if(!pas->resources_on)return;
	if(pas->supply_binding)qcom_pas_disable_legacy_resources(pas,handover);
	if(pas->px)(void)regulator_disable(pas->px);
	if(pas->cx)(void)regulator_disable(pas->cx);
	if(pas->aggre2)clk_disable_unprepare(pas->aggre2);
	if(pas->xo)clk_disable_unprepare(pas->xo);
	qcom_pas_disable_power_domains(pas);
	pas->resources_on=false;
}

void qcom_pas_disable_resources(qcom_pas*pas){
	qcom_pas_disable_resources_mode(pas,false);
}

void qcom_pas_handover(qcom_q6v5*q6){
	qcom_pas*pas=q6?container_of(q6,qcom_pas,q6v5):NULL;
	if (pas)
		dev_debug(pas->dev,
			 "PAS %u handover release: clocks %#x regulators %#x resources %u",
			 pas->desc->pas_id, pas->proxy_clock_enabled_mask,
			 pas->proxy_regulator_enabled_mask, pas->resources_on);
	qcom_pas_disable_resources_mode(pas,true);
	if (pas)
		dev_debug(pas->dev, "PAS %u handover release complete",
			 pas->desc->pas_id);
}

static int qcom_pas_iommu_map(qcom_pas*pas,uint64_t physical,size_t size,bool*mapped){
	int r;
	if(!iommu_device_is_attached(pas->dev))return 0;
	if((r=iommu_map_device(pas->dev,physical,physical,size,IOMMU_READ|IOMMU_WRITE))!=0)return r;
	*mapped=true;
	return 0;
}

void qcom_pas_iommu_unmap(qcom_pas*pas,uint64_t physical,size_t size,bool*mapped){
	if(!*mapped)return;
	if(iommu_unmap_device(pas->dev,physical,size)!=size)
		dev_err(pas->dev,"failed to fully unmap PAS carveout 0x%"FMT_H64,physical);
	*mapped=false;
}

void qcom_pas_release_metadata(remoteproc*rproc){
	qcom_pas*pas=rproc?rproc->private:NULL;
	if(!pas)return;
	qcom_scm_pas_metadata_release(&pas->pas_context);
	qcom_scm_pas_metadata_release(&pas->dtb_context);
	pas->firmware=NULL;
	qcom_pas_unlock_boot(pas);
}

static int qcom_pas_check_boot_dependency(qcom_pas*pas){
	const char*const*dependencies;
	fdt tree;
	if(unlikely(!pas||!pas->desc))return EINVAL;
	dependencies=pas->desc->boot_dependency_compatibles;
	if(!dependencies)return 0;
	if(unlikely(!(tree=of_node_get_fdt(&pas->dev->of))))return EINVAL;
	for(unsigned index=0;dependencies[index];index++){
		const char*compatible=dependencies[index];
		device*candidate=NULL;
		bool started=false;
		int node=-1;
		while((node=fdt_node_offset_by_compatible(tree,node,compatible))>=0){
			device*dependency=device_find_by_node(tree,node);
			if(!dependency)continue;
			if(dependency->status==DEVICE_STARTED){
				started=true;
				break;
			}
			candidate=dependency;
		}
		if(started)continue;
		if(candidate)dev_err(
			pas->dev,
			"PAS %u prerequisite %s device %s is not started (status %u); refusing authentication",
			pas->desc->pas_id,compatible,candidate->id,(unsigned)candidate->status
		);
		else dev_err(
			pas->dev,
			"PAS %u prerequisite %s has no registered device; refusing authentication",
			pas->desc->pas_id,compatible
		);
		return ENODEV;
	}
	return 0;
}

/*
 * Android does not stop its DSPs before kexec, so the first load here may
 * find the previous OS's image still running with its carveout locked by
 * TZ; authenticating over it hangs.  Stop it like a crashed processor.
 */
static void qcom_pas_stop_inherited(qcom_pas*pas){
	bool running;
	int r;
	if(pas->inherited_checked)return;
	pas->inherited_checked=true;
	running=pas->q6_initialized&&qcom_q6v5_left_running(&pas->q6v5);
	if(!running){
		dev_info(pas->dev,"PAS %u not running before load",pas->desc->pas_id);
		return;
	}
	dev_info(pas->dev,"PAS %u left running by the previous OS, stopping it",pas->desc->pas_id);
	if((r=qcom_q6v5_stop_inherited(&pas->q6v5,QCOM_PAS_STOP_TIMEOUT_MS))!=0)
		dev_warn(pas->dev,"PAS %u stop handshake failed: %s",pas->desc->pas_id,strerror(r));
	if((r=qcom_scm_pas_shutdown(pas->desc->pas_id))!=0)
		dev_warn(pas->dev,"PAS %u shutdown failed: %s",pas->desc->pas_id,strerror(r));
	if(pas->desc->dtb_pas_id&&(r=qcom_scm_pas_shutdown(pas->desc->dtb_pas_id))!=0)
		dev_warn(pas->dev,"DTB PAS %u shutdown failed: %s",pas->desc->dtb_pas_id,strerror(r));
	if(pas->desc->smem_host_id&&(r=qcom_smem_bust_hwspin_lock_by_host(pas->desc->smem_host_id))!=0)
		dev_warn(pas->dev,"PAS %u SMEM lock release failed: %s",pas->desc->pas_id,strerror(r));
	dev_info(pas->dev,"PAS %u previous image stopped",pas->desc->pas_id);
}

int qcom_pas_load(remoteproc*rproc,const firmware*fw){
	qcom_pas*pas=rproc?rproc->private:NULL;
	const firmware*dtb=NULL;
	int r;
	if(unlikely(!pas||!fw))return EINVAL;
	if(unlikely(pas->main_started||pas->dtb_started||pas->resources_on))
		return EBUSY;
	if((r=qcom_pas_lock_boot(pas))!=0)return r;
	if((r=qcom_pas_check_boot_dependency(pas))!=0)goto unlock;
	qcom_pas_stop_inherited(pas);
	if((r=qcom_pas_map_memory(pas))!=0)goto unlock;
	if(!pas->assigned_count&&(r=qcom_pas_assign_memory(pas))!=0)goto unlock;
	pas->firmware=fw;
	dev_debug(pas->dev,
		 "PAS %u firmware %s accepted by remoteproc loader (%zu bytes)",
		 pas->desc->pas_id, fw->name ?: pas->firmware_name, fw->size);
	if(pas->desc->lite_pas_id)
		(void)qcom_scm_pas_shutdown(pas->desc->lite_pas_id);
	if(pas->desc->lite_dtb_pas_id)
		(void)qcom_scm_pas_shutdown(pas->desc->lite_dtb_pas_id);
	if(!pas->desc->dtb_pas_id)return 0;
	if((r=remoteproc_request_firmware(&pas->rproc,&dtb,pas->dtb_firmware_name,pas->desc->dtb_firmware_name))!=0){
		dev_err(pas->dev,"PAS DTB firmware %s load failed: %s",pas->dtb_firmware_name,strerror(r));
		goto fail;
	}
	r=qcom_mdt_pas_load(&pas->dtb_context,dtb,pas->dtb_firmware_name,pas->dtb_mem_region,&pas->dtb_mem_reloc);
	release_firmware(dtb);
	if(r){
		dev_err(pas->dev,"PAS DTB firmware %s metadata load failed: %s",pas->dtb_firmware_name,strerror(r));
		goto fail;
	}
	return 0;
fail:
	qcom_scm_pas_metadata_release(&pas->dtb_context);
	pas->firmware=NULL;
	qcom_pas_unlock_boot(pas);
	return r;
unlock:
	qcom_pas_unlock_boot(pas);
	return r;
}

int qcom_pas_start(remoteproc*rproc){
	qcom_pas*pas=rproc?rproc->private:NULL;
	int cleanup,r;
	if(unlikely(!pas||!pas->firmware))return EINVAL;
	if(unlikely(!pas->boot_lock_held))return EPROTO;
	if(unlikely(pas->main_started||pas->dtb_started||pas->resources_on)){
		qcom_pas_unlock_boot(pas);
		return EBUSY;
	}
	if((r=qcom_pas_check_boot_dependency(pas))!=0){
		qcom_pas_unlock_boot(pas);
		return r;
	}
	dev_debug(pas->dev, "PAS %u start begin", pas->desc->pas_id);
	if(pas->q6_initialized&&(r=qcom_q6v5_prepare(&pas->q6v5))!=0){
		dev_err(pas->dev,"PAS Q6 prepare failed: %s",strerror(r));
		qcom_pas_unlock_boot(pas);
		return r;
	}
	if((r=qcom_pas_enable_resources(pas))!=0){
		dev_err(pas->dev,"PAS resource enable failed: %s",strerror(r));
		goto unprepare_q6;
	}
	dev_debug(pas->dev,
		 "PAS %u resources enabled: clocks %#x regulators %#x",
		 pas->desc->pas_id, pas->proxy_clock_enabled_mask,
		 pas->proxy_regulator_enabled_mask);
	if(pas->desc->dtb_pas_id){
		r=qcom_pas_iommu_map(pas,pas->dtb_mem_phys,pas->dtb_mem_size,&pas->dtb_iommu_mapped);
		if(r){
			dev_err(pas->dev,"PAS DTB IOMMU map failed: %s",strerror(r));
			goto disable_resources;
		}
		if((r=qcom_scm_pas_prepare_and_auth_reset(&pas->dtb_context))!=0){
			dev_err(pas->dev,"PAS DTB authenticate/reset failed: %s",strerror(r));
			goto unmap_dtb;
		}
		pas->dtb_started=true;
	}
	dev_debug(pas->dev, "PAS %u firmware %s load begin",
		 pas->desc->pas_id, pas->firmware_name);
	r=qcom_mdt_pas_load(&pas->pas_context,pas->firmware,pas->firmware_name,pas->mem_region,&pas->mem_reloc);
	if(r){
		dev_err(pas->dev,"PAS firmware %s segment load failed: %s",pas->firmware_name,strerror(r));
		goto stop_dtb;
	}
	dev_debug(pas->dev, "PAS %u firmware %s loaded",
		 pas->desc->pas_id, pas->firmware_name);
	(void)qcom_pil_info_store(pas->desc->sysmon_name?:pas->dev->id,pas->mem_phys,pas->mem_size);
	r=qcom_pas_iommu_map(pas,pas->mem_phys,pas->mem_size,&pas->mem_iommu_mapped);
	if(r){
		dev_err(pas->dev,"PAS IOMMU map failed: %s",strerror(r));
		goto release_main_metadata;
	}
	dev_debug(pas->dev, "PAS %u authenticate/reset begin",
		 pas->desc->pas_id);
	if((r=qcom_scm_pas_prepare_and_auth_reset(&pas->pas_context))!=0){
		dev_err(pas->dev,"PAS authenticate/reset failed: %s",strerror(r));
		goto unmap_main;
	}
	pas->main_started=true;
	dev_debug(pas->dev, "PAS %u authenticate/reset rc=%d",
		 pas->desc->pas_id, r);
	if(pas->q6_initialized&&(r=qcom_q6v5_wait_for_start(&pas->q6v5,QCOM_PAS_START_TIMEOUT_MS))!=0){
		dev_err(pas->dev,"remote processor start timed out: %s",strerror(r));
		goto stop_main;
	}
	dev_debug(pas->dev, "PAS %u ready IRQ observed, releasing metadata",
		 pas->desc->pas_id);
	qcom_pas_release_metadata(rproc);
	dev_debug(pas->dev, "PAS %u metadata released", pas->desc->pas_id);
	return 0;
stop_main:
	cleanup=qcom_scm_pas_shutdown(pas->desc->pas_id);
	if(cleanup){
		r=cleanup;
		goto retain_resources;
	}
	pas->main_started=false;
unmap_main:
	qcom_pas_iommu_unmap(pas,pas->mem_phys,pas->mem_size,&pas->mem_iommu_mapped);
release_main_metadata:
	qcom_scm_pas_metadata_release(&pas->pas_context);
stop_dtb:
	if(pas->dtb_started){
		cleanup=qcom_scm_pas_shutdown(pas->desc->dtb_pas_id);
		if(cleanup){
			r=cleanup;
			goto retain_resources;
		}
		pas->dtb_started=false;
	}
unmap_dtb:
	qcom_pas_iommu_unmap(pas,pas->dtb_mem_phys,pas->dtb_mem_size,&pas->dtb_iommu_mapped);
	qcom_scm_pas_metadata_release(&pas->dtb_context);
disable_resources:
	qcom_pas_disable_resources(pas);
unprepare_q6:
	if(pas->q6_initialized)(void)qcom_q6v5_unprepare(&pas->q6v5);
	pas->firmware=NULL;
	qcom_pas_unlock_boot(pas);
	return r;
retain_resources:
	dev_err(pas->dev,"PAS rollback shutdown failed; retaining resources: %s",strerror(r));
	qcom_pas_release_metadata(rproc);
	return r;
}
