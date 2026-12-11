// SPDX-License-Identifier: GPL-2.0
/* Qualcomm QMP UFS PHY, adapted from Linux mainline. */

#define TAG "qcom-qmp-ufs-phy"
#include<limits.h>
#include"qcom-qmp-ufs.h"

bool qmp_ufs_range_valid(const qmp_ufs_block*block,unsigned offset){
	return block&&block->base&&offset<=block->length&&
		block->length-offset>=sizeof(uint32_t);
}

static int qmp_ufs_expand_downstream_v3_resource(qcom_qmp_ufs*qmp,device_mem*resource,size_t*length){
	size_t page_offset,span,mapped;
	if(!of_is_compatible(&qmp->dev->of,"qcom,ufs-phy-qmp-v3")||*length>=QMP_UFS_V3_DOWNSTREAM_LENGTH)return 0;
	page_offset=(size_t)(resource->real&(PAGE_SIZE-1U));
	if(*length>SIZE_MAX-page_offset)return ERANGE;
	span=page_offset+*length;
	if(span>SIZE_MAX-(PAGE_SIZE-1U))return ERANGE;
	mapped=round_up(span,PAGE_SIZE)-page_offset;
	if(mapped<QMP_UFS_V3_DOWNSTREAM_LENGTH)return ERANGE;
	*length=QMP_UFS_V3_DOWNSTREAM_LENGTH;
	dev_verbose(qmp->dev,"accept downstream QMP v3 PHY window through 0x%zx",*length);
	return 0;
}

static int qmp_ufs_write_table(
	qcom_qmp_ufs*qmp,const qmp_ufs_block*block,
	const struct qmp_phy_init_tbl*table,unsigned count,uint8_t lane_mask
){
	if(!table)return count?EINVAL:0;
	for(unsigned i=0;i<count;i++){
		const struct qmp_phy_init_tbl*entry=&table[i];
		if(!(entry->lane_mask&lane_mask))continue;
		if(!qmp_ufs_range_valid(block,entry->offset)){
			dev_err(qmp->dev,"%s register 0x%x is outside resource",entry->name?:"QMP UFS",entry->offset);
			return ERANGE;
		}
		mmio_write32(block->base+entry->offset,entry->val);
	}
	return 0;
}

static int qmp_ufs_update(
	const qmp_ufs_block*block,unsigned offset,
	uint32_t mask,uint32_t value
){
	uint32_t old;
	if(!qmp_ufs_range_valid(block,offset))return ERANGE;
	old=mmio_read32(block->base+offset);
	mmio_write32(block->base+offset,(old&~mask)|(value&mask));
	(void)mmio_read32(block->base+offset);
	return 0;
}

static int qmp_ufs_write_set(
	qcom_qmp_ufs*qmp,
	const struct qmp_phy_cfg_tbls*tbls
){
	int r;
	if((r=qmp_ufs_write_table(qmp,&qmp->serdes,tbls->serdes,(unsigned)tbls->serdes_num,0xff))!=0)return r;
	if((r=qmp_ufs_write_table(qmp,&qmp->tx,tbls->tx,(unsigned)tbls->tx_num,1))!=0)return r;
	if((r=qmp_ufs_write_table(qmp,&qmp->rx,tbls->rx,(unsigned)tbls->rx_num,1))!=0)return r;
	if((r=qmp_ufs_write_table(qmp,&qmp->pcs,tbls->pcs,(unsigned)tbls->pcs_num,0xff))!=0)return r;
	if(qmp->cfg->lanes>=2&&(r=qmp_ufs_write_table(qmp,&qmp->tx2,tbls->tx,(unsigned)tbls->tx_num,2))!=0)return r;
	if(qmp->cfg->lanes>=2&&(r=qmp_ufs_write_table(qmp,&qmp->rx2,tbls->rx,(unsigned)tbls->rx_num,2))!=0)return r;
	return 0;
}

static int qmp_ufs_write_configuration(qcom_qmp_ufs*qmp){
	const struct qmp_phy_cfg*cfg=qmp->cfg;
	int selected=-1,r;
	uint32_t floor=cfg->max_supported_gear;
	if((r=qmp_ufs_write_set(qmp,&cfg->tbls))!=0)return r;
	for(int i=NUM_OVERLAY-1;i>=0;i--){
		uint32_t max=cfg->tbls_hs_overlay[i].max_gear;
		if(!max)continue;
		if(qmp->gear==max){
			selected=i;
			break;
		}
		if(max<floor)selected=i,floor=max;
	}
	if(selected>=0&&(r=qmp_ufs_write_set(qmp,&cfg->tbls_hs_overlay[selected]))!=0)
		return r;
	if(qmp->mode==PHY_MODE_UFS_HS_B)
		return qmp_ufs_write_set(qmp,&cfg->tbls_hs_b);
	return 0;
}

static void qmp_ufs_disable_clocks(qcom_qmp_ufs*qmp){
	if(!qmp->clocks_enabled)return;
	for(unsigned i=qmp->num_clks;i;i--)
		clk_disable_unprepare(qmp->clks[i-1]);
	qmp->clocks_enabled=false;
}

static int qmp_ufs_enable_clocks(qcom_qmp_ufs*qmp){
	int r;
	for(unsigned i=0;i<qmp->num_clks;i++)if((r=clk_prepare_enable(qmp->clks[i]))!=0){
		while(i)clk_disable_unprepare(qmp->clks[--i]);
		return r;
	}
	qmp->clocks_enabled=true;
	return 0;
}

/* vdd-phy-gdsc, vdda-refgen, vdda-qref, then the table's vdda-phy and vdda-pll. */
static const unsigned qmp_ufs_vreg_order[QMP_UFS_MAX_VREGS]={2,4,3,0,1};

/* A rail power on and off switch: not the domain probe holds for the PHY's life. */
static bool qmp_ufs_vreg_switched(const qcom_qmp_ufs*qmp,unsigned index){
	if(index>=QMP_UFS_MAX_VREGS||!qmp->vregs[index])return false;
	return index!=2||!qmp->domain_enabled;
}

void qmp_ufs_disable_regulators(qcom_qmp_ufs*qmp){
	unsigned total=QMP_UFS_MAX_VREGS;
	if(!qmp->regulators_enabled)return;
	while(total--){
		unsigned index=qmp_ufs_vreg_order[total];
		if(!qmp_ufs_vreg_switched(qmp,index))continue;
		(void)regulator_disable(qmp->vregs[index]);
	}
	qmp->regulators_enabled=false;
}

int qmp_ufs_enable_regulators(qcom_qmp_ufs*qmp){
	int r;
	for(unsigned i=0;i<ARRAY_SIZE(qmp_ufs_vreg_order);i++){
		unsigned index=qmp_ufs_vreg_order[i];
		if(!qmp_ufs_vreg_switched(qmp,index))continue;
		if((r=regulator_enable(qmp->vregs[index]))==0)continue;
		while(i--){
			unsigned previous=qmp_ufs_vreg_order[i];
			if(qmp_ufs_vreg_switched(qmp,previous))
				(void)regulator_disable(qmp->vregs[previous]);
		}
		return r;
	}
	qmp->regulators_enabled=true;
	return 0;
}

static int qmp_ufs_phy_init(phy*lane){
	qcom_qmp_ufs*qmp=lane?lane->private:NULL;
	if(unlikely(!qmp||!qmp->cfg))return EINVAL;
	if(!qmp->cfg->no_pcs_sw_reset)return 0;
	if(qmp->ufs_reset)return 0;
	qmp->ufs_reset=reset_control_get(qmp->dev,"ufsphy");
	if(!qmp->ufs_reset&&(errno==ENOENT||errno==ENODEV)&&lane->consumer)
		qmp->ufs_reset=reset_control_get_from_provider(qmp->dev,lane->consumer,0);
	return qmp->ufs_reset?0:(errno?:EPROBE_DEFER);
}

void qmp_ufs_phy_exit(phy*lane){
	qcom_qmp_ufs*qmp=lane?lane->private:NULL;
	if(!qmp)return;
	reset_control_put(qmp->ufs_reset),qmp->ufs_reset=NULL;
}

/*
 * Downstream SM8750 PHY power-collapse sets RX_INTERFACE_MODE bit 6 (TX
 * pull-down) on every RX lane and clears it again on power-up. The PHY GDSC
 * retains registers and neither the PHY nor the controller reset clears
 * it, so after a kexec from Android the bit is still set: the link trains
 * but HS traffic sees line resets, replay timeouts and PA_INIT errors.
 */
#define QMP_UFS_V7_RX_INTERFACE_MODE 0x1f0U
#define QMP_UFS_RX_TX_PULL_DOWN BIT(6)
static void qmp_ufs_release_tx_pull_down(qcom_qmp_ufs*qmp){
	static const char*const compatibles[]={
		"qcom,sm8750-qmp-ufs-phy","qcom,ufs-phy-qmp-v4-sun",
		"qcom,kaanapali-qmp-ufs-phy","qcom,ufs-phy-qmp-v4-canoe",
	};
	bool v7=false;
	for(unsigned i=0;i<ARRAY_SIZE(compatibles)&&!v7;i++)
		v7=of_is_compatible(&qmp->dev->of,compatibles[i]);
	if(!v7||qmp->legacy)return;
	for(unsigned lane=0;lane<MIN(qmp->cfg->lanes,2U);lane++){
		const qmp_ufs_block*rx=lane?&qmp->rx2:&qmp->rx;
		uint32_t value;
		if(!rx->base||rx->length<=QMP_UFS_V7_RX_INTERFACE_MODE)continue;
		value=mmio_read32(rx->base+QMP_UFS_V7_RX_INTERFACE_MODE);
		if(!(value&QMP_UFS_RX_TX_PULL_DOWN))continue;
		mmio_write32(rx->base+QMP_UFS_V7_RX_INTERFACE_MODE,value&~QMP_UFS_RX_TX_PULL_DOWN);
		dev_info(qmp->dev,"lane %u: released TX pull-down left by the previous OS",lane);
	}
}

static int qmp_ufs_phy_power_on(phy*lane){
	qcom_qmp_ufs*qmp=lane?lane->private:NULL;
	const struct qmp_phy_cfg*cfg;
	uint32_t status=0;
	int r;
	if(
		unlikely(
			!qmp||!(cfg=qmp->cfg)||(cfg->no_pcs_sw_reset&&!qmp->ufs_reset)||
			(qmp->mode!=PHY_MODE_UFS_HS_A&&qmp->mode!=PHY_MODE_UFS_HS_B)||!qmp->gear
		)
	)return EINVAL;
	if((r=qmp_ufs_enable_regulators(qmp))!=0)return r;
	if((r=qmp_ufs_enable_clocks(qmp))!=0)goto fail_regulators;
	qmp_ufs_release_tx_pull_down(qmp);
	if((r=qmp_ufs_update(&qmp->pcs,cfg->regs[QPHY_PCS_POWER_DOWN_CONTROL],SW_PWRDN,SW_PWRDN))!=0)
		goto fail_clocks;
	if(qmp->ufs_reset&&(r=reset_control_assert(qmp->ufs_reset))!=0)goto fail_power;
	if((r=qmp_ufs_write_configuration(qmp))!=0)goto fail_reset;
	if(qmp->ufs_reset&&(r=reset_control_deassert(qmp->ufs_reset))!=0)goto fail_reset;
	if(!cfg->no_pcs_sw_reset&&(r=qmp_ufs_update(&qmp->pcs,cfg->regs[QPHY_SW_RESET],SW_RESET,0))!=0)
		goto fail_reset;
	if((r=qmp_ufs_update(&qmp->pcs,cfg->regs[QPHY_START_CTRL],SERDES_START,SERDES_START))!=0)goto fail_reset;
	for(unsigned elapsed=0;elapsed<QMP_UFS_INIT_TIMEOUT_US;
	elapsed+=QMP_UFS_POLL_US){
		status=mmio_read32(qmp->pcs.base+cfg->regs[QPHY_PCS_READY_STATUS]);
		if(status&PCS_READY){
			qmp->powered=true;
			return 0;
		}
		usleep(QMP_UFS_POLL_US);
	}
	dev_err(qmp->dev,"QMP UFS PHY initialization timed out (status 0x%08x)",status);
	r=ETIMEDOUT;
fail_reset:
	if(qmp->ufs_reset)(void)reset_control_assert(qmp->ufs_reset);
fail_power:
	(void)qmp_ufs_update(&qmp->pcs,cfg->regs[QPHY_PCS_POWER_DOWN_CONTROL],SW_PWRDN,0);
fail_clocks:
	qmp_ufs_disable_clocks(qmp);
fail_regulators:
	qmp_ufs_disable_regulators(qmp);
	return r;
}

void qmp_ufs_phy_power_off(phy*lane){
	qcom_qmp_ufs*qmp=lane?lane->private:NULL;
	const struct qmp_phy_cfg*cfg;
	if(!qmp||!qmp->powered||!(cfg=qmp->cfg))return;
	(void)qmp_ufs_update(&qmp->pcs,cfg->regs[QPHY_PCS_POWER_DOWN_CONTROL],SW_PWRDN,0);
	qmp_ufs_disable_clocks(qmp);
	qmp_ufs_disable_regulators(qmp);
	qmp->powered=false;
}

static int qmp_ufs_phy_set_mode(phy*lane,phy_mode mode,unsigned submode){
	qcom_qmp_ufs*qmp=lane?lane->private:NULL;
	if(unlikely(!qmp||!qmp->cfg))return EINVAL;
	if(mode!=PHY_MODE_UFS_HS_A&&mode!=PHY_MODE_UFS_HS_B)return ENOTSUP;
	if(!submode||submode>qmp->cfg->max_supported_gear)return ERANGE;
	qmp->mode=mode,qmp->gear=submode;
	return 0;
}

int qmp_ufs_phy_configure(phy*lane,const void*options){
	qcom_qmp_ufs*qmp=lane?lane->private:NULL;
	const phy_configure_opts_ufs*config=options;
	const struct qmp_phy_cfg*cfg;
	if(unlikely(!qmp||!(cfg=qmp->cfg)||!config))return EINVAL;
	if(lane->mode!=PHY_MODE_UFS_HS_A&&lane->mode!=PHY_MODE_UFS_HS_B)return EINVAL;
	if(!config->set_rx_linecfg)return 0;
	if(!cfg->has_rx_linecfg)return ENOTSUP;
	return qmp_ufs_update(
		&qmp->pcs,cfg->rx_linecfg_disable,QMP_UFS_RX_LINECFG_DISABLE,
		config->rx_linecfg_enabled?0:QMP_UFS_RX_LINECFG_DISABLE
	);
}

const phy_ops qmp_ufs_phy_ops={
	.init=qmp_ufs_phy_init,
	.exit=qmp_ufs_phy_exit,
	.power_on=qmp_ufs_phy_power_on,
	.power_off=qmp_ufs_phy_power_off,
	.set_mode=qmp_ufs_phy_set_mode,
	.configure=qmp_ufs_phy_configure,
};

int qmp_ufs_find_provider_node(qcom_qmp_ufs*qmp){
	fdt tree=of_node_get_fdt(&qmp->dev->of);
	if(unlikely(!tree))return ENODEV;
	qmp->provider_node=qmp->dev->of;
	for(int node=fdt_first_subnode(tree,qmp->dev->of.node);node>=0;
	node=fdt_next_subnode(tree,node)){
		of_node child={.fdt=qmp->dev->of.fdt,.node=node};
		if(!of_is_enabled(&child)||!fdt_getprop(tree,node,"#phy-cells",NULL)||!fdt_getprop(tree,node,"reg",NULL))continue;
		qmp->provider_node=child,qmp->legacy=true;
		break;
	}
	return 0;
}

static device_mem*qmp_ufs_find_resource(qcom_qmp_ufs*qmp,uint64_t real){
	for(device_mem*mem=qmp->dev->res;mem;mem=mem->next)
		if(mem->real==real)return mem;
	return NULL;
}

static int qmp_ufs_map_legacy(
	qcom_qmp_ufs*qmp,unsigned index,
	qmp_ufs_block*block
){
	device_mem*parent=qmp->dev->res,*mem;
	uint64_t address,size;
	if(unlikely(!block||!parent))return EINVAL;
	if(!of_get_reg(&qmp->provider_node,(int)index,&address,&size)||!size||size>SIZE_MAX||address>(uint64_t)(uintptr_t)-1)return EINVAL;
	if(address>=parent->real&&address-parent->real<parent->length&&size<=parent->length-(address-parent->real)){
		block->base=(uint8_t*)(uintptr_t)parent->base+(size_t)(address-parent->real);
		block->length=(size_t)size;
		return 0;
	}
	if(address<parent->length&&size<=parent->length-address){
		block->base=(uint8_t*)(uintptr_t)parent->base+(size_t)address;
		block->length=(size_t)size;
		return 0;
	}
	mem=qmp_ufs_find_resource(qmp,address);
	if(!mem)mem=device_mem_add(qmp->dev,(uintptr_t)address,(uintn_t)size);
	if(!mem)return errno?:ENOMEM;
	if(mem->length<size)return ERANGE;
	block->base=(uint8_t*)(uintptr_t)mem->base,block->length=(size_t)size;
	return 0;
}

int qmp_ufs_parse_resources(qcom_qmp_ufs*qmp){
	device_mem*resource=qmp->dev->res;
	const struct qmp_ufs_offsets*o=qmp->cfg->offsets;
	uint8_t*base;
	size_t length;
	int r;
	if(unlikely(!resource||resource->length>SIZE_MAX||resource->base>(uint64_t)(uintptr_t)-1))return EINVAL;
	base=(uint8_t*)(uintptr_t)resource->base,length=(size_t)resource->length;
	if((r=qmp_ufs_expand_downstream_v3_resource(qmp,resource,&length))!=0)return r;
	if(qmp->legacy){
		qmp->serdes=(qmp_ufs_block){.base=base,.length=length};
		if((r=qmp_ufs_map_legacy(qmp,0,&qmp->tx))!=0)return r;
		if((r=qmp_ufs_map_legacy(qmp,1,&qmp->rx))!=0)return r;
		if((r=qmp_ufs_map_legacy(qmp,2,&qmp->pcs))!=0)return r;
		if(qmp->cfg->lanes>=2&&(r=qmp_ufs_map_legacy(qmp,3,&qmp->tx2))!=0)return r;
		if(qmp->cfg->lanes>=2&&(r=qmp_ufs_map_legacy(qmp,4,&qmp->rx2))!=0)return r;
		return 0;
	}
	if(
		!o||o->serdes>=length||o->pcs>=length||o->tx>=length||o->rx>=length||
		(qmp->cfg->lanes>=2&&(o->tx2>=length||o->rx2>=length))
	)
		return ERANGE;
#define QMP_UFS_BLOCK(_name) qmp->_name=(qmp_ufs_block){.base=base+o->_name,.length=length-o->_name}
	QMP_UFS_BLOCK(serdes),QMP_UFS_BLOCK(pcs),QMP_UFS_BLOCK(tx),QMP_UFS_BLOCK(rx);
	if(qmp->cfg->lanes>=2)QMP_UFS_BLOCK(tx2),QMP_UFS_BLOCK(rx2);
#undef QMP_UFS_BLOCK
	return 0;
}

/* ref_aux_clk exists only on some PHYs; qref_clk is a downstream-only pad clock. */
bool qmp_ufs_clock_optional(const char*name){
	return name&&(!strcmp(name,"ref_aux_clk")||!strcmp(name,"qref_clk"));
}

static int qmp_ufs_vreg_load(qcom_qmp_ufs*qmp,regulator*reg,const char*supply,int default_load){
	char property[64];
	uint32_t load;
	int length,r;
	length=snprintf(property,sizeof(property),"%s-max-microamp",supply);
	if(length<0||(size_t)length>=sizeof(property))return EOVERFLOW;
	if(of_read_u32(&qmp->dev->of,property,&load))
		load=default_load>0?(uint32_t)default_load:0;
	if(load>INT_MAX)return EOVERFLOW;
	if(!load)return 0;
	r=regulator_set_load(reg,(int)load);
	return r==ENOTSUP?0:r;
}

static int qmp_ufs_get_optional_vreg(qcom_qmp_ufs*qmp,unsigned index,const char*supply){
	int r;
	qmp->vregs[index]=regulator_get_optional(qmp->dev,supply);
	if(!qmp->vregs[index])return errno==ENODEV||errno==ENOENT?0:errno?:ENODEV;
	if((r=qmp_ufs_vreg_load(qmp,qmp->vregs[index],supply,0))!=0)return r;
	return 0;
}

int qmp_ufs_get_resources(qcom_qmp_ufs*qmp){
	const struct qmp_phy_cfg*cfg=qmp->cfg;
	fdt tree=of_node_get_fdt(&qmp->dev->of);
	int r,count=of_count_string(&qmp->dev->of,"clock-names");
	const char*name;
	if(count<0||!tree)return EINVAL;
	if((unsigned)count>QMP_UFS_MAX_CLOCKS)return E2BIG;
	for(int i=0;i<count;i++){
		clk*clock;
		if(!(name=fdt_stringlist_get(tree,qmp->dev->of.node,"clock-names",i,NULL)))
			return EINVAL;
		clock=qmp_ufs_clock_optional(name)?
			clk_get_optional(qmp->dev,name):clk_get(qmp->dev,name);
		if(!clock){
			if(errno)return errno;
			continue;
		}
		qmp->clks[qmp->num_clks++]=clock;
	}
	if(cfg->num_vregs<0||(unsigned)cfg->num_vregs>QMP_UFS_MAX_VREGS)
		return E2BIG;
	for(unsigned i=0;i<(unsigned)cfg->num_vregs;i++){
		qmp->vregs[i]=regulator_get(qmp->dev,cfg->vreg_list[i].supply);
		if(!qmp->vregs[i])return errno?:EPROBE_DEFER;
		qmp->num_vregs++;
		if((r=qmp_ufs_vreg_load(
			qmp,qmp->vregs[i],cfg->vreg_list[i].supply,
			cfg->vreg_list[i].init_load_uA
		))!=0)return r;
	}
	if((r=qmp_ufs_get_optional_vreg(qmp,2,"vdd-phy-gdsc"))!=0)return r;
	if((r=qmp_ufs_get_optional_vreg(qmp,3,"vdda-qref"))!=0)return r;
	/* Downstream trees supply the PHY's reference generator separately. */
	if((r=qmp_ufs_get_optional_vreg(qmp,4,"vdda-refgen"))!=0)return r;
	return 0;
}

void qmp_ufs_put_resources(qcom_qmp_ufs*qmp){
	for(unsigned i=0;i<QMP_UFS_MAX_VREGS;i++)
		regulator_put(qmp->vregs[i]),qmp->vregs[i]=NULL;
	qmp->num_vregs=0;
	for(unsigned i=0;i<qmp->num_clks;i++)
		clk_put(qmp->clks[i]),qmp->clks[i]=NULL;
	qmp->num_clks=0;
}
