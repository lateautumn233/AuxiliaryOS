#define TAG "qcom-gcc-pll-config-lifecycle"
#include"qcom-gcc-private.h"

static int qcom_pll_write_config(qcom_gcc_data*data,const qcom_gcc_pll_config*config,uint8_t offset,uint32_t value){
	if(!value)return 0;
	if(!offset)return EINVAL;
	return qcom_gcc_write(data,config->bank,config->offset+offset,value);
}

int qcom_gcc_configure_pll(qcom_gcc_data*data,const qcom_gcc_pll_config*config){
	const qcom_pll_layout*layout=qcom_pll_layout_for(config->type);
	uint32_t saved_reg[24],saved_value[24];
	uint32_t mode,opmode=0,l_existing,l_value,user_value;
	bool running;
	unsigned saved_count=0;
	int cleanup,r;
	if (data->clocks)
		for (unsigned int i = 0; i < data->profile->num_clocks; i++) {
			qcom_gcc_clock *clock = &data->clocks[i];
			const qcom_gcc_clock_desc *desc = clock->desc;

			if (!desc || desc->type != QCOM_CLK_PLL || desc->bank != config->bank ||
			    desc->reg != config->offset || !clk_hw_boot_protected(&clock->hw))
				continue;
			r = clock->hw.ops->is_enabled(&clock->hw);
			return r == 1 ? 0 : (r ? r : EBUSY);
		}
	if(unlikely(!layout))return EINVAL;
	if((r=qcom_gcc_read(data,config->bank,config->offset,&mode))!=0)return r;
	if(qcom_pll_has_opmode(layout)&&
	   (r=qcom_gcc_read(data,config->bank,config->offset+layout->opmode,&opmode)))return r;
	running=(mode&QCOM_PLL_OUTCTRL)&&
		(qcom_pll_has_opmode(layout)?opmode&QCOM_PLL_RUN:mode&QCOM_PLL_LOCK_DET);
	if(config->type==QCOM_PLL_TYPE_PONGO_ELU){
		if((r=qcom_gcc_update(data,config->bank,config->offset+layout->user,0x3U,0x3U)))return r;
		if(running||((mode&QCOM_PLL_VOTE_FSM_ENA)&&(mode&QCOM_PLL_ACTIVE_FLAG)))
			return 0;
		if((r=qcom_gcc_read(data,config->bank,config->offset+layout->l,&l_existing)))return r;
		if(l_existing&0xfffU)return 0;
	}else if(running||((mode&QCOM_PLL_VOTE_FSM_ENA)&&(mode&QCOM_PLL_ACTIVE_FLAG)))return 0;
	l_value=config->l;
	if(config->type==QCOM_PLL_TYPE_TAYCAN_ELU)
		l_value|=(config->cal_l?:QCOM_PLL_LUCID_CAL_L)<<
			QCOM_PLL_TAYCAN_CAL_SHIFT;
	else if(config->type==QCOM_PLL_TYPE_LUCID_OLE){
		l_value|=QCOM_PLL_LUCID_CAL_L<<QCOM_PLL_TAYCAN_CAL_SHIFT;
		l_value|=QCOM_PLL_LUCID_CAL_L<<QCOM_PLL_OLE_RING_CAL_SHIFT;
	}
	user_value=config->user_ctl;
	if(config->type==QCOM_PLL_TYPE_PONGO_ELU)user_value|=0x3U;
#define PLL_CONFIG_SAVE(_offset,_needed) do{ \
	if(_needed){ \
		uint32_t _reg=config->offset+(_offset); \
		unsigned _index; \
		for(_index=0;_index<saved_count;_index++) \
			if(saved_reg[_index]==_reg)break; \
		if(_index==saved_count){ \
			if(saved_count>=ARRAY_SIZE(saved_reg)){ \
				r=EOVERFLOW; \
				goto restore; \
			} \
			saved_reg[saved_count]=_reg; \
			if((r=qcom_gcc_read(data,config->bank,_reg,&saved_value[saved_count])))goto restore; \
			saved_count++; \
		} \
	} \
}while(0)
	PLL_CONFIG_SAVE(0,true);
	PLL_CONFIG_SAVE(layout->opmode,qcom_pll_has_opmode(layout));
	PLL_CONFIG_SAVE(layout->l,l_value!=0);
	PLL_CONFIG_SAVE(0x08U,config->type==QCOM_PLL_TYPE_LUCID||
		config->type==QCOM_PLL_TYPE_LUCID_5LPE);
	PLL_CONFIG_SAVE(layout->alpha,config->alpha!=0);
	PLL_CONFIG_SAVE(layout->config,config->config_ctl!=0);
	PLL_CONFIG_SAVE(layout->config_hi,config->config_ctl_hi!=0);
	PLL_CONFIG_SAVE(layout->config_hi1,config->config_ctl_hi1!=0);
	PLL_CONFIG_SAVE(layout->config_hi2,config->config_ctl_hi2!=0);
	PLL_CONFIG_SAVE(layout->user,user_value!=0||config->post_div_mask!=0);
	PLL_CONFIG_SAVE(layout->user_hi,config->user_ctl_hi!=0);
	PLL_CONFIG_SAVE(layout->user_hi1,config->user_ctl_hi1!=0);
	PLL_CONFIG_SAVE(layout->test,config->test_ctl!=0);
	PLL_CONFIG_SAVE(layout->test_hi,config->test_ctl_hi!=0);
	PLL_CONFIG_SAVE(layout->test_hi1,config->test_ctl_hi1!=0);
	PLL_CONFIG_SAVE(layout->test_hi2,config->test_ctl_hi2!=0);
	PLL_CONFIG_SAVE(layout->test_hi3,config->test_ctl_hi3!=0);
#undef PLL_CONFIG_SAVE
#define PLL_CONFIG_WRITE(_field,_offset) do{ \
	if((r=qcom_pll_write_config(data,config,layout->_offset,config->_field)))goto restore; \
}while(0)
	if((r=qcom_pll_write_config(data,config,layout->l,l_value))!=0)
		goto restore;
	if(
		(config->type==QCOM_PLL_TYPE_LUCID||config->type==QCOM_PLL_TYPE_LUCID_5LPE)&&
		(r=qcom_gcc_write(data,config->bank,config->offset+0x08U,QCOM_PLL_LUCID_CAL_L))
	)
		goto restore;
	PLL_CONFIG_WRITE(alpha,alpha);
	PLL_CONFIG_WRITE(config_ctl,config);
	PLL_CONFIG_WRITE(config_ctl_hi,config_hi);
	PLL_CONFIG_WRITE(config_ctl_hi1,config_hi1);
	PLL_CONFIG_WRITE(config_ctl_hi2,config_hi2);
	if((r=qcom_pll_write_config(data,config,layout->user,user_value))!=0)
		goto restore;
	PLL_CONFIG_WRITE(user_ctl_hi,user_hi);
	PLL_CONFIG_WRITE(user_ctl_hi1,user_hi1);
	PLL_CONFIG_WRITE(test_ctl,test);
	PLL_CONFIG_WRITE(test_ctl_hi,test_hi);
	PLL_CONFIG_WRITE(test_ctl_hi1,test_hi1);
	PLL_CONFIG_WRITE(test_ctl_hi2,test_hi2);
	PLL_CONFIG_WRITE(test_ctl_hi3,test_hi3);
#undef PLL_CONFIG_WRITE
	if(config->post_div_mask&&(r=qcom_gcc_update(data,config->bank,config->offset+layout->user,config->post_div_mask,config->post_div)))goto restore;
	if(config->type==QCOM_PLL_TYPE_ZONDA){
		if((r=qcom_gcc_update(data,config->bank,config->offset,QCOM_PLL_BYPASSNL|QCOM_PLL_OUTCTRL,0)))goto restore;
		if((r=qcom_gcc_write(data,config->bank,config->offset+layout->opmode,QCOM_PLL_STANDBY)))goto restore;
	}else if(config->type==QCOM_PLL_TYPE_LUCID||config->type==QCOM_PLL_TYPE_LUCID_5LPE){
		if((r=qcom_gcc_update(data,config->bank,config->offset,QCOM_PLL_UPDATE_BYPASS,QCOM_PLL_UPDATE_BYPASS)))goto restore;
		if((r=qcom_gcc_update(data,config->bank,config->offset,QCOM_PLL_OUTCTRL,0)))goto restore;
		if((r=qcom_gcc_write(data,config->bank,config->offset+layout->opmode,QCOM_PLL_STANDBY)))goto restore;
	}else if(config->type==QCOM_PLL_TYPE_TAYCAN_ELU||config->type==QCOM_PLL_TYPE_LUCID_OLE){
		if((r=qcom_gcc_update(data,config->bank,config->offset,QCOM_PLL_OUTCTRL,0)))goto restore;
		if((r=qcom_gcc_write(data,config->bank,config->offset+layout->opmode,QCOM_PLL_STANDBY)))goto restore;
	}else if(config->type==QCOM_PLL_TYPE_PONGO_ELU){
		if((r=qcom_gcc_update(data,config->bank,config->offset,QCOM_PLL_OUTCTRL,0))==0)return 0;
		goto restore;
	}else if(config->type==QCOM_PLL_TYPE_RIVIAN_ELU){
		if((r=qcom_gcc_write(data,config->bank,config->offset+layout->opmode,QCOM_PLL_STANDBY)))goto restore;
		if((r=qcom_gcc_update(data,config->bank,config->offset,QCOM_PLL_OUTCTRL|QCOM_PLL_BYPASSNL,QCOM_PLL_BYPASSNL)))goto restore;
	}else if((r=qcom_gcc_update(data,config->bank,config->offset,QCOM_PLL_UPDATE_BYPASS,QCOM_PLL_UPDATE_BYPASS)))goto restore;
	if((r=qcom_gcc_update(data,config->bank,config->offset,QCOM_PLL_RESET_N,QCOM_PLL_RESET_N))==0)return 0;
restore:
	cleanup=0;
	while(saved_count--)
		if(qcom_gcc_write(data,config->bank,saved_reg[saved_count],saved_value[saved_count])!=0)cleanup=EIO;
	if(cleanup)dev_warn(data->dev,"PLL at %#x failed configuration rollback",config->offset);
	return r;
}

int qcom_gcc_validate(qcom_gcc_data*data){
	const qcom_gcc_profile*profile=data->profile;
	int r;
	if(unlikely(
		!profile||!profile->compatible||!profile->num_banks||profile->num_banks!=data->num_banks||
		profile->num_gdscs>QCOM_GCC_MAX_GDSCS||(profile->num_clocks&&!profile->clocks)||
		(profile->num_parents&&!profile->parents)||(profile->num_rates&&!profile->rates)||
		(profile->num_dividers&&!profile->dividers)||(profile->num_resets&&!profile->resets)||
		(profile->num_gdscs&&!profile->gdscs)||(profile->num_gdsc_cxcs&&!profile->gdsc_cxcs)||
		(profile->num_gdsc_resets&&!profile->gdsc_resets)||(profile->num_pll_configs&&!profile->pll_configs)||
		(profile->num_inits&&!profile->inits)
	))return EINVAL;
	for(unsigned id=0;id<profile->num_clocks;id++){
		const qcom_gcc_clock_desc*desc=&profile->clocks[id];
		unsigned end;
		if(!desc->name)continue;
		if(desc->bank>=profile->num_banks||desc->type>QCOM_CLK_PLL_LN)return EINVAL;
		if(
			desc->flags&~(QCOM_CLK_NO_DISABLE|QCOM_CLK_RATE_PARENT|QCOM_CLK_DFS|QCOM_CLK_RCG_SHARED|
			QCOM_CLK_RCG_NO_INIT_PARK|QCOM_CLK_PLL_FIXED|QCOM_CLK_RCG_FLOOR|QCOM_CLK_PLL_RESET)
		)return EINVAL;
		if(!qcom_is_rcg(desc->type)&&(desc->flags&(QCOM_CLK_DFS|QCOM_CLK_RCG_SHARED|QCOM_CLK_RCG_NO_INIT_PARK|QCOM_CLK_RCG_FLOOR)))return EINVAL;
		if((desc->flags&QCOM_CLK_RCG_NO_INIT_PARK)&&!(desc->flags&QCOM_CLK_RCG_SHARED))return EINVAL;
		if((desc->flags&QCOM_CLK_PLL_FIXED)&&desc->type!=QCOM_CLK_PLL)return EINVAL;
		if(desc->safe_src>7U)return EINVAL;
		if(desc->type==QCOM_CLK_BRANCH){
			uint8_t halt=desc->halt_check&~QCOM_BRANCH_VOTED;
			if(desc->branch_mode>QCOM_BRANCH_MODE_STATUS2||halt>QCOM_BRANCH_HALT_SKIP||desc->halt_bit>=32U||desc->hwcg_bit>=32U)return EINVAL;
			if(desc->branch_mode!=QCOM_BRANCH_MODE_SIMPLE&&(r=qcom_gcc_check_reg(data,desc->bank,desc->halt_reg))!=0)return r;
			if(desc->hwcg_reg&&(r=qcom_gcc_check_reg(data,desc->bank,desc->hwcg_reg))!=0)return r;
		}
		end=(unsigned)desc->parent_start+desc->parent_count;
		if(end>profile->num_parents)return EINVAL;
		for(unsigned index=desc->parent_start;index<end;index++){
			const qcom_gcc_parent_desc*parent=&profile->parents[index];
			if(parent->internal>=0&&(unsigned)parent->internal>=profile->num_clocks)return EINVAL;
			if(parent->config>7U)return EINVAL;
		}
		if(qcom_is_rcg(desc->type)){
			end=(unsigned)desc->rate_start+desc->rate_count;
			if(end>profile->num_rates||desc->width>31U||desc->shift>32U)return EINVAL;
			if((r=qcom_gcc_check_reg(data,desc->bank,desc->reg+QCOM_RCG_D_REG))!=0)return r;
			if(desc->flags&QCOM_CLK_DFS){
				if((r=qcom_gcc_check_reg(data,desc->bank,desc->reg+QCOM_RCG_DFS_CMD_OFFSET))!=0)return r;
				if((r=qcom_gcc_check_reg(data,desc->bank,desc->reg+QCOM_RCG_DFS_CFG_OFFSET(QCOM_RCG_DFS_LEVELS-1U)))!=0)return r;
				if((r=qcom_gcc_check_reg(data,desc->bank,desc->reg+QCOM_RCG_DFS_M_OFFSET(QCOM_RCG_DFS_LEVELS-1U)))!=0)return r;
				if((r=qcom_gcc_check_reg(data,desc->bank,desc->reg+QCOM_RCG_DFS_N_OFFSET(QCOM_RCG_DFS_LEVELS-1U)))!=0)return r;
			}
			for(unsigned rate=desc->rate_start;rate<end;rate++){
				bool mapped=false;
				for(unsigned parent=desc->parent_start;parent<(unsigned)desc->parent_start+desc->parent_count;parent++)
					if(profile->parents[parent].config==profile->rates[rate].source){
						mapped=true;
						break;
					}
				if(!mapped)return EINVAL;
			}
		}else if(desc->type==QCOM_CLK_DIV_RO||desc->type==QCOM_CLK_DIV){
			if(!desc->width||desc->width>31U||desc->shift>31U||desc->width>32U-desc->shift)return EINVAL;
			if((r=qcom_gcc_check_reg(data,desc->bank,desc->reg))!=0)return r;
		}else if(desc->type==QCOM_CLK_MUX_RO||desc->type==QCOM_CLK_MUX){
			if(!desc->width||desc->width>31U||desc->shift>31U||desc->width>32U-desc->shift||!desc->parent_count)return EINVAL;
			for(unsigned index=desc->parent_start;index<(unsigned)desc->parent_start+desc->parent_count;index++)
				if(profile->parents[index].config>qcom_mask(desc->width))return EINVAL;
			if((r=qcom_gcc_check_reg(data,desc->bank,desc->reg))!=0)return r;
		}else if(desc->type==QCOM_CLK_PLL){
			const qcom_pll_layout*layout=qcom_pll_layout_for(desc->shift);
			if(!layout||(!desc->mask)!=(!desc->vote_reg)||(desc->mask&&(desc->mask&(desc->mask-1U))))return EINVAL;
			if((r=qcom_gcc_check_reg(data,desc->bank,desc->reg+layout->l))!=0)return r;
			if((r=qcom_gcc_check_reg(data,desc->bank,desc->reg+layout->alpha))!=0)return r;
			if((r=qcom_gcc_check_reg(data,desc->bank,desc->reg+layout->user))!=0)return r;
			if((r=qcom_gcc_check_reg(data,desc->bank,desc->reg+layout->test))!=0)return r;
			if((r=qcom_gcc_check_reg(data,desc->bank,desc->reg+layout->status))!=0)return r;
			if(qcom_pll_has_opmode(layout)&&
			   (r=qcom_gcc_check_reg(data,desc->bank,desc->reg+layout->opmode))!=0)return r;
			if(desc->vote_reg&&(r=qcom_gcc_check_reg(data,desc->bank,desc->vote_reg))!=0)return r;
		}else if(desc->type==QCOM_CLK_PLL_LN){
			if(desc->shift>=32U||(r=qcom_gcc_check_reg(data,desc->bank,desc->reg))!=0)return r;
			if((r=qcom_gcc_check_reg(data,desc->bank,desc->reg+0x04U))!=0)return r;
			if((r=qcom_gcc_check_reg(data,desc->bank,desc->reg+0x08U))!=0)return r;
			if((r=qcom_gcc_check_reg(data,desc->bank,desc->reg+0x0cU))!=0)return r;
		}else if(desc->type==QCOM_CLK_PLL_POSTDIV){
			end=(unsigned)desc->rate_start+desc->rate_count;
			if(end>profile->num_dividers||desc->width>31U||desc->shift>31U)return EINVAL;
			if((r=qcom_gcc_check_reg(data,desc->bank,desc->reg))!=0)return r;
		}else if(desc->type!=QCOM_CLK_FIRMWARE&&(r=qcom_gcc_check_reg(data,desc->bank,desc->reg))!=0)return r;
	}
	for(unsigned id=0;id<profile->num_resets;id++){
		const qcom_gcc_reset_desc*desc=&profile->resets[id];
		if(!desc->valid)continue;
		if(!desc->bitmask&&desc->bit>=32U)return EINVAL;
		if((r=qcom_gcc_check_reg(data,desc->bank,desc->reg))!=0)return r;
	}
	for(unsigned id=0;id<profile->num_gdscs;id++){
		const qcom_gcc_gdsc_desc*desc=&profile->gdscs[id];
		unsigned cxc_end,reset_end;
		if(!desc->name)continue;
		cxc_end=(unsigned)desc->cxc_start+desc->cxc_count;
		reset_end=(unsigned)desc->reset_start+desc->reset_count;
		if(
			desc->bank>=profile->num_banks||cxc_end>profile->num_gdsc_cxcs||reset_end>profile->num_gdsc_resets||
			desc->cxc_count>QCOM_GDSC_MAX_CXCS||desc->reset_count>QCOM_GDSC_MAX_RESETS||desc->en_rest_wait>15U||
			desc->en_few_wait>15U||desc->clk_dis_wait>15U||!desc->pwrsts||
			(desc->pwrsts&~(QCOM_GDSC_PWRSTS_OFF|QCOM_GDSC_PWRSTS_RET|QCOM_GDSC_PWRSTS_ON))||
			!(desc->pwrsts&QCOM_GDSC_PWRSTS_ON)||(desc->parent>=0&&(unsigned)desc->parent>=profile->num_gdscs)||
			(desc->flags&~(QCOM_GDSC_VOTABLE|QCOM_GDSC_ALWAYS_ON|QCOM_GDSC_RETAIN_FF|QCOM_GDSC_POLL_CFG|QCOM_GDSC_HW_CTRL|
			QCOM_GDSC_HW_TRIGGER|QCOM_GDSC_CLAMP_IO|QCOM_GDSC_SW_RESET|QCOM_GDSC_AON_RESET|QCOM_GDSC_NO_RET_PERIPH|
			QCOM_GDSC_CLEAR_BOOT_RETENTION))||
			(!desc->collapse_ctrl)!=(!desc->collapse_mask)||
			((desc->flags&(QCOM_GDSC_CLAMP_IO|QCOM_GDSC_AON_RESET))&&!desc->clamp_io)||
			((desc->flags&QCOM_GDSC_AON_RESET)&&!(desc->flags&QCOM_GDSC_CLAMP_IO))
		)return EINVAL;
		if((r=qcom_gcc_check_reg(data,desc->bank,desc->gdscr))!=0)return r;
		if((desc->flags&QCOM_GDSC_POLL_CFG)&&(r=qcom_gcc_check_reg(data,desc->bank,desc->gdscr+QCOM_GDSC_CFG_OFFSET))!=0)return r;
		if(desc->collapse_mask&&(r=qcom_gcc_check_reg(data,desc->bank,desc->collapse_ctrl))!=0)return r;
		if(desc->hw_ctrl&&(r=qcom_gcc_check_reg(data,desc->bank,desc->hw_ctrl))!=0)return r;
		if(desc->clamp_io&&(r=qcom_gcc_check_reg(data,desc->bank,desc->clamp_io))!=0)return r;
		for(unsigned index=desc->cxc_start;index<cxc_end;index++)
			if((r=qcom_gcc_check_reg(data,desc->bank,profile->gdsc_cxcs[index]))!=0)return r;
		for(unsigned index=desc->reset_start;index<reset_end;index++)
			if(profile->gdsc_resets[index]>=profile->num_resets||!profile->resets[profile->gdsc_resets[index]].valid)return EINVAL;
	}
	for(unsigned index=0;index<profile->num_pll_configs;index++){
		const qcom_gcc_pll_config*config=&profile->pll_configs[index];
		const qcom_pll_layout*layout=qcom_pll_layout_for(config->type);
		const uint8_t offsets[]={layout?layout->l:0,layout?layout->alpha:0,
			layout?layout->config:0,layout?layout->config_hi:0,
			layout?layout->config_hi1:0,layout?layout->config_hi2:0,
			layout?layout->user:0,
			layout?layout->user_hi:0,layout?layout->user_hi1:0,
			layout?layout->test:0,layout?layout->test_hi:0,
			layout?layout->test_hi1:0,layout?layout->test_hi2:0,
			layout?layout->test_hi3:0};
		const uint32_t values[]={config->l,config->alpha,config->config_ctl,
			config->config_ctl_hi,config->config_ctl_hi1,
			config->config_ctl_hi2,config->user_ctl,
			config->user_ctl_hi,config->user_ctl_hi1,config->test_ctl,
			config->test_ctl_hi,config->test_ctl_hi1,
			config->test_ctl_hi2,config->test_ctl_hi3};
		bool found=false;
		if(!layout||config->bank>=profile->num_banks||(config->post_div&~config->post_div_mask))return EINVAL;
		for(unsigned id=0;id<profile->num_clocks;id++){
			const qcom_gcc_clock_desc*clock=&profile->clocks[id];
			if(clock->name&&clock->type==QCOM_CLK_PLL&&clock->bank==config->bank&&clock->reg==config->offset&&clock->shift==config->type){
				found=true;
				break;
			}
		}
		if(!found)return EINVAL;
		if((r=qcom_gcc_check_reg(data,config->bank,config->offset))!=0)return r;
		if((r=qcom_gcc_check_reg(data,config->bank,config->offset+layout->status))!=0)return r;
		if((r=qcom_gcc_check_reg(data,config->bank,config->offset+layout->opmode))!=0)return r;
		if(
			(config->type==QCOM_PLL_TYPE_LUCID||config->type==QCOM_PLL_TYPE_LUCID_5LPE)&&
			(r=qcom_gcc_check_reg(data,config->bank,config->offset+0x08U))!=0
		)return r;
		for(unsigned field=0;field<ARRAY_SIZE(offsets);field++){
			if(!values[field])continue;
			if(!offsets[field])return EINVAL;
			if((r=qcom_gcc_check_reg(data,config->bank,config->offset+offsets[field]))!=0)return r;
		}
		if(config->post_div_mask&&(r=qcom_gcc_check_reg(data,config->bank,config->offset+layout->user))!=0)return r;
	}
	for(unsigned index=0;index<profile->num_inits;index++)
		if((r=qcom_gcc_check_reg(data,profile->inits[index].bank,profile->inits[index].reg))!=0)return r;
	return 0;
}

int qcom_gcc_initialize(qcom_gcc_data*data){
	const qcom_gcc_profile*profile=data->profile;
	int r;
	for(unsigned index=0;index<profile->num_inits;index++){
		const qcom_gcc_reg_init*init=&profile->inits[index];
		if(!profile->hold_boot_handoff){
			if((r=qcom_gcc_update(data,init->bank,init->reg,init->mask,init->value))!=0)return r;
			continue;
		}
		uint32_t current;
		/* Never rewrite a register the bootloader already configured. */
		if((r=qcom_gcc_read(data,init->bank,init->reg,&current))!=0)return r;
		if((current&init->mask)==(init->value&init->mask))continue;
		if((r=qcom_gcc_update(data,init->bank,init->reg,init->mask,init->value))!=0)return r;
	}
	return 0;
}
