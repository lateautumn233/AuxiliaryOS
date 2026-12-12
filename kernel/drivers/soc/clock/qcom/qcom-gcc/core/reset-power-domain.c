#define TAG "qcom-gcc-reset-power-domain"
#include"qcom-gcc-private.h"
#include <kernel/core/boot-trace.h>

static int qcom_reset_valid(qcom_gcc_data*data,uint32_t id,const qcom_gcc_reset_desc**desc){
	if(unlikely(!data||!data->profile||id>=data->profile->num_resets))return EINVAL;
	*desc=&data->profile->resets[id];
	return (*desc)->valid?0:ENOTSUP;
}

static int qcom_reset_set(reset_controller*controller,uint32_t id,bool asserted){
	qcom_gcc_data*data=controller?controller->private:NULL;
	const qcom_gcc_reset_desc*desc;
	uint32_t mask;
	int r;
	if((r=qcom_reset_valid(data,id,&desc))!=0)return r;
	mask=desc->bitmask?:BIT(desc->bit);
	if((r=qcom_gcc_update(data,desc->bank,desc->reg,mask,asserted?mask:0))==0&&asserted&&desc->delay_us)usleep(desc->delay_us);
	return r;
}

/* A consumer's reset number, in the binding the profile was matched by. */
static uint32_t qcom_reset_id(reset_controller*controller,uint32_t id){
	qcom_gcc_data*data=controller?controller->private:NULL;
	if(!data||!data->binding||!data->binding->reset_ids)return id;
	return id<data->binding->num_reset_ids?data->binding->reset_ids[id]:UINT32_MAX;
}

/*
 * The power domains a consumer's numbers index, in the binding the profile
 * was matched by. Numbers the binding leaves unmapped resolve to nothing.
 */
power_domain**qcom_gcc_domain_slots(qcom_gcc_data*data,unsigned*count){
	const qcom_gcc_binding*binding=data->binding;
	if(!binding||!binding->domain_ids){
		*count=data->profile->num_gdscs;
		return data->domain_slots;
	}
	*count=binding->num_domain_ids;
	if(!data->binding_domain_slots){
		data->binding_domain_slots=zalloc(sizeof(*data->binding_domain_slots)*binding->num_domain_ids);
		if(!data->binding_domain_slots)return NULL;
	}
	for(unsigned id=0;id<binding->num_domain_ids;id++){
		unsigned internal=binding->domain_ids[id];
		data->binding_domain_slots[id]=internal<data->profile->num_gdscs?data->domain_slots[internal]:NULL;
	}
	return data->binding_domain_slots;
}

static int qcom_reset_assert(reset_controller*controller,uint32_t id){
	return qcom_reset_set(controller,qcom_reset_id(controller,id),true);
}

static int qcom_reset_deassert(reset_controller*controller,uint32_t id){
	return qcom_reset_set(controller,qcom_reset_id(controller,id),false);
}

static int qcom_reset_status(reset_controller*controller,uint32_t id){
	qcom_gcc_data*data=controller?controller->private:NULL;
	const qcom_gcc_reset_desc*desc;
	uint32_t mask,value;
	int r;
	if((r=qcom_reset_valid(data,qcom_reset_id(controller,id),&desc))!=0)return r;
	mask=desc->bitmask?:BIT(desc->bit);
	if((r=qcom_gcc_read(data,desc->bank,desc->reg,&value))!=0)return r;
	return !!(value&mask);
}

const reset_controller_ops qcom_reset_ops={
	.assert_reset=qcom_reset_assert,
	.deassert_reset=qcom_reset_deassert,
	.status=qcom_reset_status,
};

static int qcom_gdsc_status(qcom_gcc_domain*gdsc,bool on){
	uint32_t reg,value,mask;
	int r;
	if(gdsc->desc->flags&QCOM_GDSC_POLL_CFG){
		reg=gdsc->desc->gdscr+QCOM_GDSC_CFG_OFFSET;
		mask=on?QCOM_GDSC_POWER_UP_COMPLETE:QCOM_GDSC_POWER_DOWN_COMPLETE;
	}else{
		reg=gdsc->desc->hw_ctrl?:gdsc->desc->gdscr;
		mask=QCOM_GDSC_POWER_ON;
	}
	if((r=qcom_gcc_read(gdsc->owner,gdsc->desc->bank,reg,&value))!=0)return -r;
	if(gdsc->desc->flags&QCOM_GDSC_POLL_CFG)return !!(value&mask);
	return on?!!(value&mask):!(value&mask);
}

static int qcom_gdsc_wait(qcom_gcc_domain*gdsc,bool on){
	for(unsigned timeout=0;timeout<2000U;timeout++){
		int status=qcom_gdsc_status(gdsc,on);
		if(status<0)return -status;
		if(status)return 0;
		usleep(1);
	}
	return ETIMEDOUT;
}

static int qcom_gdsc_claim_boot_handoff(qcom_gcc_domain*gdsc,int result){
	if(!result&&gdsc->owner->profile&&gdsc->owner->profile->hold_boot_handoff)
		gdsc->handoff_hold=false;
	return result;
}

static int qcom_gdsc_hwctrl(qcom_gcc_domain*gdsc,bool enable){
	return qcom_gcc_update(gdsc->owner,gdsc->desc->bank,gdsc->desc->gdscr,QCOM_GDSC_HW_CONTROL,enable?QCOM_GDSC_HW_CONTROL:0);
}

static int qcom_gdsc_collapse(qcom_gcc_domain*gdsc,bool collapse){
	const qcom_gcc_gdsc_desc*desc;
	uint32_t reg,mask;
	if(unlikely(!gdsc||!gdsc->owner||(desc=gdsc->desc)==NULL))return EINVAL;
	reg=desc->collapse_mask?desc->collapse_ctrl:desc->gdscr;
	mask=desc->collapse_mask?:QCOM_GDSC_SW_COLLAPSE;
	return qcom_gcc_update(gdsc->owner,desc->bank,reg,mask,collapse?mask:0);
}

struct qcom_gdsc_snapshot {
	const struct qcom_gcc_gdsc_observation *layout;
	uint32_t values[QCOM_GDSC_OBSERVE_MAX_REGS];
	int errors[QCOM_GDSC_OBSERVE_MAX_REGS];
	uint32_t parked_cfg;
	uint32_t cached_rate;
	bool parked;
	bool parked_valid;
	int layout_error;
	int cache_error;
};

static void qcom_gdsc_capture(qcom_gcc_domain *gdsc,
			      struct qcom_gdsc_snapshot *snapshot)
{
	qcom_gcc_data *data = gdsc->owner;
	const qcom_gcc_profile_group *group = data->match_data;
	const struct qcom_gcc_gdsc_observation *layout;
	qcom_gcc_clock *clock;

	if (!group || !group->observations)
		return;
	for (unsigned int i = 0; i < group->num_observations; i++) {
		layout = &group->observations[i];
		if (layout->profile != data->profile || layout->domain_id != gdsc->domain.id)
			continue;
		snapshot->layout = layout;
		if (layout->num_regs > QCOM_GDSC_OBSERVE_MAX_REGS ||
		    (layout->num_regs && !layout->regs)) {
			snapshot->layout_error = EINVAL;
			return;
		}
		for (unsigned int n = 0; n < layout->num_regs; n++)
			snapshot->errors[n] = qcom_gcc_read(data, layout->regs[n].bank,
							  layout->regs[n].reg,
							  &snapshot->values[n]);
		if (layout->cache_clock < 0)
			return;
		if (!data->clocks ||
		    (unsigned int)layout->cache_clock >= data->profile->num_clocks) {
			snapshot->cache_error = ERANGE;
			return;
		}
		clock = &data->clocks[layout->cache_clock];
		if (!clock->desc) {
			snapshot->cache_error = ENODEV;
			return;
		}
		/* Cache fields are sampled independently without clock operations. */
		snapshot->parked_cfg = __atomic_load_n(&clock->parked_cfg, __ATOMIC_RELAXED);
		snapshot->cached_rate = __atomic_load_n(&clock->cached_rate, __ATOMIC_RELAXED);
		snapshot->parked = __atomic_load_n(&clock->parked, __ATOMIC_RELAXED);
		snapshot->parked_valid = __atomic_load_n(&clock->parked_valid, __ATOMIC_RELAXED);
		return;
	}
}

static void qcom_gdsc_report(qcom_gcc_domain *gdsc,
			     const struct qcom_gdsc_snapshot *snapshot)
{
	const struct qcom_gcc_gdsc_observation *layout = snapshot->layout;

	if (!layout)
		return;
	if (snapshot->layout_error) {
		dev_warn(gdsc->owner->dev, "%s pre-rollback observation layout invalid: %d",
			 gdsc->desc->name, snapshot->layout_error);
		return;
	}
	for (unsigned int n = 0; n < layout->num_regs; n++)
		dev_warn(gdsc->owner->dev, "%s pre-rollback %s %#x (read %d)",
			 gdsc->desc->name, layout->regs[n].name,
			 snapshot->values[n], snapshot->errors[n]);
	if (layout->cache_clock >= 0)
		dev_warn(gdsc->owner->dev,
			 "%s pre-rollback clock %d cache %d: parked %u valid %u CFG %#x rate %u",
			 gdsc->desc->name, layout->cache_clock, snapshot->cache_error,
			 snapshot->parked, snapshot->parked_valid,
			 snapshot->parked_cfg, snapshot->cached_rate);
}

static int qcom_gdsc_logic(qcom_gcc_domain*gdsc,bool on){
	const qcom_gcc_gdsc_desc*desc=gdsc->desc;
	uint32_t collapse_reg,collapse_mask,collapse_old;
	bool enabled_here=false;
	int cleanup,r;
	collapse_reg=desc->collapse_mask?desc->collapse_ctrl:desc->gdscr;
	collapse_mask=desc->collapse_mask?:QCOM_GDSC_SW_COLLAPSE;
	if((r=qcom_gcc_read(gdsc->owner,desc->bank,collapse_reg,&collapse_old))!=0)return r;
	if(on&&gdsc->supply&&!gdsc->supply_enabled){
		if((r=qcom_gdsc_supply_enable(gdsc))!=0)return r;
		enabled_here=true;
	}
	if((r=qcom_gdsc_collapse(gdsc,!on))!=0)goto disable_supply;
	if(!on&&(desc->flags&QCOM_GDSC_VOTABLE)){
		usleep(500);
		return 0;
	}
	if(desc->hw_ctrl)usleep(1);
	if((r=qcom_gdsc_wait(gdsc,on))!=0)goto restore_collapse;
	if(!on&&gdsc->supply&&(r=qcom_gdsc_supply_disable(gdsc))!=0)goto restore_collapse;
	return 0;
restore_collapse:
	{
		uintptr_t trace_base;
		size_t trace_size;
		uint32_t failed_gdscr = 0, failed_cfg = 0;
		int gdscr_read = ENOTSUP, cfg_read = ENOTSUP;
		struct qcom_gdsc_snapshot snapshot = { 0 };
		bool report = boot_trace_get_range(&trace_base, &trace_size);

		if (report) {
			gdscr_read = qcom_gcc_read(gdsc->owner, desc->bank,
						 desc->gdscr, &failed_gdscr);
			if (desc->flags & QCOM_GDSC_POLL_CFG)
				cfg_read = qcom_gcc_read(gdsc->owner, desc->bank,
						       desc->gdscr + QCOM_GDSC_CFG_OFFSET,
						       &failed_cfg);
			qcom_gdsc_capture(gdsc, &snapshot);
		}
		cleanup = qcom_gcc_update(gdsc->owner, desc->bank,
					  collapse_reg, collapse_mask, collapse_old);
		if (!cleanup)
			cleanup = qcom_gdsc_wait(gdsc, !on);
		if (cleanup)
			dev_warn(gdsc->owner->dev, "%s failed to restore collapse state: %s",
				 desc->name, strerror(cleanup));
		if (report)
			dev_warn(gdsc->owner->dev,
				 "%s target %s failed: %d; pre-rollback GDSCR %#x (read %d), CFG %#x (read %d)",
				 desc->name, on ? "on" : "off", r,
				 failed_gdscr, gdscr_read, failed_cfg, cfg_read);
		if (report)
			qcom_gdsc_report(gdsc, &snapshot);
	}
disable_supply:
	if(enabled_here)(void)qcom_gdsc_supply_disable(gdsc);
	return r;
}

static int qcom_gdsc_memory(qcom_gcc_domain*gdsc,bool retain){
	const qcom_gcc_gdsc_desc*desc=gdsc->desc;
	const qcom_gcc_profile*profile=gdsc->owner->profile;
	uint32_t previous[QCOM_GDSC_MAX_CXCS];
	uint32_t mask=QCOM_GDSC_RETAIN_MEM;
	unsigned end=(unsigned)desc->cxc_start+desc->cxc_count;
	int r;
	if(!(desc->flags&QCOM_GDSC_NO_RET_PERIPH))mask|=QCOM_GDSC_RETAIN_PERIPH;
	if(end>profile->num_gdsc_cxcs||desc->cxc_count>QCOM_GDSC_MAX_CXCS)return ERANGE;
	for(unsigned index=desc->cxc_start;index<end;index++)
		if((r=qcom_gcc_read(gdsc->owner,desc->bank,profile->gdsc_cxcs[index],&previous[index-desc->cxc_start]))!=0)return r;
	for(unsigned index=desc->cxc_start;index<end;index++)
		if((r=qcom_gcc_update(gdsc->owner,desc->bank,profile->gdsc_cxcs[index],mask,retain?mask:0))!=0){
			while(index-->desc->cxc_start)
				(void)qcom_gcc_update(gdsc->owner,desc->bank,profile->gdsc_cxcs[index],mask,previous[index-desc->cxc_start]);
			return r;
		}
	return 0;
}

static int qcom_gdsc_resets(qcom_gcc_domain*gdsc,bool asserted){
	const qcom_gcc_gdsc_desc*desc=gdsc->desc;
	const qcom_gcc_profile*profile=gdsc->owner->profile;
	bool previous[QCOM_GDSC_MAX_RESETS];
	unsigned end=(unsigned)desc->reset_start+desc->reset_count;
	int r,status;
	if(end>profile->num_gdsc_resets||desc->reset_count>QCOM_GDSC_MAX_RESETS)return ERANGE;
	for(unsigned index=desc->reset_start;index<end;index++){
		status=qcom_reset_status(&gdsc->owner->reset,profile->gdsc_resets[index]);
		if(status!=0&&status!=1)return status;
		previous[index-desc->reset_start]=status!=0;
	}
	for(unsigned index=desc->reset_start;index<end;index++)
		if((r=qcom_reset_set(&gdsc->owner->reset,profile->gdsc_resets[index],asserted))!=0){
			while(index-->desc->reset_start)
				(void)qcom_reset_set(&gdsc->owner->reset,profile->gdsc_resets[index],previous[index-desc->reset_start]);
			return r;
		}
	return 0;
}

static int qcom_gdsc_clamp(qcom_gcc_domain*gdsc,bool clamp){
	const qcom_gcc_gdsc_desc*desc=gdsc->desc;
	if(!desc->clamp_io)return EINVAL;
	return qcom_gcc_update(gdsc->owner,desc->bank,desc->clamp_io,QCOM_GDSC_CLAMP_IO_MASK,clamp?QCOM_GDSC_CLAMP_IO_MASK:0);
}

int qcom_gdsc_supply_enable(qcom_gcc_domain*gdsc){
	int r;
	if(!gdsc->supply||gdsc->supply_enabled)return 0;
	if((r=regulator_enable(gdsc->supply))==0)gdsc->supply_enabled=true;
	return r;
}

int qcom_gdsc_supply_disable(qcom_gcc_domain*gdsc){
	int r;
	if(!gdsc->supply||!gdsc->supply_enabled)return 0;
	if((r=regulator_disable(gdsc->supply))==0)gdsc->supply_enabled=false;
	return r;
}

static int qcom_gdsc_aon_reset(qcom_gcc_domain*gdsc){
	const qcom_gcc_gdsc_desc*desc=gdsc->desc;
	int cleanup,r;
	if(!desc->clamp_io)return EINVAL;
	if((r=qcom_gcc_update(gdsc->owner,desc->bank,desc->clamp_io,QCOM_GDSC_AON_RESET_MASK,QCOM_GDSC_AON_RESET_MASK))!=0)return r;
	usleep(1);
	if((r=qcom_gcc_update(gdsc->owner,desc->bank,desc->clamp_io,QCOM_GDSC_AON_RESET_MASK,0))==0)return 0;
	cleanup=qcom_gcc_update(gdsc->owner,desc->bank,desc->clamp_io,QCOM_GDSC_AON_RESET_MASK,0);
	if(cleanup)dev_warn(gdsc->owner->dev,"%s AON reset remained asserted",desc->name);
	return r;
}

static int qcom_gdsc_configure(qcom_gcc_domain*gdsc);

static int qcom_gdsc_hold(qcom_gcc_domain*gdsc){
	const qcom_gcc_gdsc_desc*desc=gdsc->desc;
	uint32_t reg=desc->collapse_mask?desc->collapse_ctrl:desc->gdscr;
	uint32_t mask=desc->collapse_mask?:QCOM_GDSC_SW_COLLAPSE;
	uint32_t before;
	bool supply_here=gdsc->supply&&!gdsc->supply_enabled;
	int r,cleanup;
	if((r=qcom_gcc_read(gdsc->owner,desc->bank,reg,&before))!=0)return r;
	if((r=qcom_gdsc_logic(gdsc,true))!=0)return r;
	if(desc->pwrsts!=QCOM_GDSC_PWRSTS_ON||(r=qcom_gdsc_resets(gdsc,false))==0)return 0;
	cleanup=qcom_gcc_update(gdsc->owner,desc->bank,reg,mask,before);
	if(supply_here){
		int supply_error=qcom_gdsc_supply_disable(gdsc);
		if(!cleanup)cleanup=supply_error;
	}
	if(cleanup)return cleanup;
	return r;
}

static int qcom_gdsc_power_on(power_domain*domain){
	qcom_gcc_domain*gdsc=domain?domain->private:NULL;
	const qcom_gcc_gdsc_desc*desc;
	uint32_t gdscr_before;
	bool clamp_open=false,hwctrl_on=false,logic_on=false,memory_on=false;
	bool reset_pulsed=false,retain_set=false;
	int on,r;
	if(unlikely(!gdsc||!gdsc->owner||(desc=gdsc->desc)==NULL))return EINVAL;
	if(desc->dummy_on)
		return qcom_gdsc_claim_boot_handoff(gdsc,qcom_gdsc_supply_enable(gdsc));
	on=qcom_gdsc_status(gdsc,true);
	if(on<0)return -on;
	if(on){
		/* A consumer now owns the domain the bootloader left on. */
		return qcom_gdsc_claim_boot_handoff(gdsc,qcom_gdsc_hold(gdsc));
	}
	if(!gdsc->configured&&(r=qcom_gdsc_configure(gdsc))!=0)return r;
	if(desc->pwrsts==QCOM_GDSC_PWRSTS_ON)
		return qcom_gdsc_claim_boot_handoff(gdsc,qcom_gdsc_resets(gdsc,false));
	on=qcom_gdsc_status(gdsc,true);
	if(on<0)return -on;
	if(on)return qcom_gdsc_claim_boot_handoff(gdsc,qcom_gdsc_hold(gdsc));
	if((r=qcom_gcc_read(gdsc->owner,desc->bank,desc->gdscr,&gdscr_before))!=0)return r;
	if(desc->flags&QCOM_GDSC_SW_RESET){
		if((r=qcom_gdsc_resets(gdsc,true))!=0)return r;
		usleep(1);
		if((r=qcom_gdsc_resets(gdsc,false))!=0)goto restore_reset;
		reset_pulsed=true;
	}
	if(desc->flags&QCOM_GDSC_CLAMP_IO){
		if((desc->flags&QCOM_GDSC_AON_RESET)&&(r=qcom_gdsc_aon_reset(gdsc))!=0)goto rollback;
		if((r=qcom_gdsc_clamp(gdsc,false))!=0)goto rollback;
		clamp_open=true;
	}
	if((r=qcom_gdsc_logic(gdsc,true))!=0)goto rollback;
	logic_on=true;
	if((desc->pwrsts&QCOM_GDSC_PWRSTS_OFF)&&(r=qcom_gdsc_memory(gdsc,true))!=0)goto rollback;
	memory_on=!!(desc->pwrsts&QCOM_GDSC_PWRSTS_OFF);
	usleep(1);
	if(
		(desc->flags&QCOM_GDSC_RETAIN_FF)&&
		(r=qcom_gcc_update(gdsc->owner,desc->bank,desc->gdscr,QCOM_GDSC_RETAIN_FF_ENABLE,QCOM_GDSC_RETAIN_FF_ENABLE))!=0
	)goto rollback;
	retain_set=!!(desc->flags&QCOM_GDSC_RETAIN_FF);
	if(desc->flags&QCOM_GDSC_HW_CTRL){
		if((r=qcom_gdsc_hwctrl(gdsc,true))!=0)goto rollback;
		hwctrl_on=true;
		usleep(1);
	}
	return qcom_gdsc_claim_boot_handoff(gdsc,0);
rollback:
	if(hwctrl_on)(void)qcom_gdsc_hwctrl(gdsc,false);
	if(retain_set)(void)qcom_gcc_update(gdsc->owner,desc->bank,desc->gdscr,QCOM_GDSC_RETAIN_FF_ENABLE,gdscr_before);
	if(memory_on)(void)qcom_gdsc_memory(gdsc,false);
	if(logic_on)(void)qcom_gdsc_logic(gdsc,false);
	if(clamp_open)(void)qcom_gdsc_clamp(gdsc,true);
restore_reset:
	if(reset_pulsed)(void)qcom_gdsc_resets(gdsc,true);
	return r;
}

static int qcom_gdsc_power_off(power_domain*domain){
	qcom_gcc_domain*gdsc=domain?domain->private:NULL;
	const qcom_gcc_gdsc_desc*desc;
	bool hwctrl_off=false,logic_off=false,memory_off=false;
	uint32_t inherited=0;
	const uint32_t boot_mask=QCOM_GDSC_RETAIN_FF_ENABLE|QCOM_GDSC_HW_CONTROL;
	int cleanup,r;
	if(unlikely(!gdsc||!gdsc->owner||(desc=gdsc->desc)==NULL))return EINVAL;
	if(desc->flags&QCOM_GDSC_ALWAYS_ON)return 0;
	/* Keep a domain the bootloader left on until a consumer powers it. */
	if(gdsc->owner->profile->hold_boot_handoff&&gdsc->handoff_hold)return 0;
	if(desc->dummy_on)return qcom_gdsc_supply_disable(gdsc);
	if(desc->pwrsts==QCOM_GDSC_PWRSTS_ON)return qcom_gdsc_resets(gdsc,true);
	if(desc->flags&QCOM_GDSC_HW_CTRL){
		if((r=qcom_gdsc_hwctrl(gdsc,false))!=0)return r;
		hwctrl_off=true;
		usleep(1);
		if((r=qcom_gdsc_wait(gdsc,true))!=0)goto rollback;
	}
	if((desc->pwrsts&QCOM_GDSC_PWRSTS_OFF)&&(r=qcom_gdsc_memory(gdsc,false))!=0)goto rollback;
	memory_off=!!(desc->pwrsts&QCOM_GDSC_PWRSTS_OFF);
	if(desc->pwrsts==(QCOM_GDSC_PWRSTS_RET|QCOM_GDSC_PWRSTS_ON))return 0;
	/* A domain adopted while powered can still be under hardware control.
	 * Keep the inherited vote intact until its last user requests power off. */
	if((desc->flags&QCOM_GDSC_CLEAR_BOOT_RETENTION)&&!gdsc->configured){
		uint32_t before;
		if((r=qcom_gcc_read(gdsc->owner,desc->bank,desc->gdscr,&before)))goto rollback;
		if((r=qcom_gcc_update(gdsc->owner,desc->bank,desc->gdscr,boot_mask,0)))goto rollback;
		inherited=before&boot_mask;
	}
	if((r=qcom_gdsc_logic(gdsc,false))!=0)goto rollback;
	logic_off=true;
	if((desc->flags&QCOM_GDSC_CLAMP_IO)&&(r=qcom_gdsc_clamp(gdsc,true))!=0)goto rollback;
	return 0;
rollback:
	if(logic_off){
		if(desc->flags&QCOM_GDSC_CLAMP_IO)(void)qcom_gdsc_clamp(gdsc,false);
		cleanup=qcom_gdsc_logic(gdsc,true);
		if(cleanup)dev_warn(gdsc->owner->dev,"%s failed to restore power after shutdown error: %s",desc->name,strerror(cleanup));
	}
	if(inherited)(void)qcom_gcc_update(gdsc->owner,desc->bank,desc->gdscr,boot_mask,inherited);
	if(memory_off)(void)qcom_gdsc_memory(gdsc,true);
	if(hwctrl_off)(void)qcom_gdsc_hwctrl(gdsc,true);
	return r;
}

const power_domain_ops qcom_gdsc_ops={
	.power_on=qcom_gdsc_power_on,
	.power_off=qcom_gdsc_power_off,
	.adopt=qcom_gdsc_power_on,
};

static int qcom_gdsc_configure(qcom_gcc_domain*gdsc){
	const qcom_gcc_gdsc_desc*desc=gdsc->desc;
	uint32_t collapse_mask,collapse_reg,collapse_value,gdscr_before;
	uint32_t mask,value;
	bool hwctrl_set=false,retain_set=false,supply_here=false,vote_set=false;
	int cleanup,on,r;
	uint8_t rest=desc->en_rest_wait?:2U;
	uint8_t few=desc->en_few_wait?:8U;
	uint8_t clock=desc->clk_dis_wait?:2U;
	mask=QCOM_GDSC_HW_CONTROL|QCOM_GDSC_SW_OVERRIDE|QCOM_GDSC_EN_REST_WAIT_MASK|QCOM_GDSC_EN_FEW_WAIT_MASK|QCOM_GDSC_CLK_DIS_WAIT_MASK;
	value=((uint32_t)rest<<20)|((uint32_t)few<<16)|((uint32_t)clock<<12);
	if((r=qcom_gcc_read(gdsc->owner,desc->bank,desc->gdscr,&gdscr_before))!=0)return r;
	collapse_reg=desc->collapse_mask?desc->collapse_ctrl:desc->gdscr;
	collapse_mask=desc->collapse_mask?:QCOM_GDSC_SW_COLLAPSE;
	if((r=qcom_gcc_read(gdsc->owner,desc->bank,collapse_reg,&collapse_value))!=0)return r;
	if((r=qcom_gcc_update(gdsc->owner,desc->bank,desc->gdscr,mask,value))!=0)return r;
	if(desc->pwrsts==QCOM_GDSC_PWRSTS_ON&&(r=qcom_gdsc_logic(gdsc,true))!=0)goto restore_config;
	on=qcom_gdsc_status(gdsc,true);
	if(on<0){
		r=-on;
		goto restore_config;
	}
	if(on){
		supply_here=gdsc->supply&&!gdsc->supply_enabled;
		if((r=qcom_gdsc_supply_enable(gdsc))!=0)goto restore_config;
		if((desc->flags&QCOM_GDSC_VOTABLE)&&(r=qcom_gdsc_collapse(gdsc,false))!=0)goto rollback;
		vote_set=!!(desc->flags&QCOM_GDSC_VOTABLE);
		if(
			(desc->flags&QCOM_GDSC_RETAIN_FF)&&
			(r=qcom_gcc_update(gdsc->owner,desc->bank,desc->gdscr,QCOM_GDSC_RETAIN_FF_ENABLE,QCOM_GDSC_RETAIN_FF_ENABLE))!=0
		)goto rollback;
		retain_set=!!(desc->flags&QCOM_GDSC_RETAIN_FF);
		if((desc->flags&QCOM_GDSC_HW_CTRL)&&(r=qcom_gdsc_hwctrl(gdsc,true))!=0)goto rollback;
		hwctrl_set=!!(desc->flags&QCOM_GDSC_HW_CTRL);
	}
	if((on||(desc->pwrsts&QCOM_GDSC_PWRSTS_RET))&&(r=qcom_gdsc_memory(gdsc,true))!=0)goto rollback;
	if(!on&&!(desc->pwrsts&QCOM_GDSC_PWRSTS_RET)&&(r=qcom_gdsc_memory(gdsc,false))!=0)goto rollback;
	gdsc->domain.powered=on!=0;
	gdsc->configured=true;
	return 0;
rollback:
	if(hwctrl_set)(void)qcom_gcc_update(gdsc->owner,desc->bank,desc->gdscr,QCOM_GDSC_HW_CONTROL,gdscr_before);
	if(retain_set)(void)qcom_gcc_update(gdsc->owner,desc->bank,desc->gdscr,QCOM_GDSC_RETAIN_FF_ENABLE,gdscr_before);
	if(vote_set)(void)qcom_gcc_update(gdsc->owner,desc->bank,collapse_reg,collapse_mask,collapse_value);
	if(supply_here)(void)qcom_gdsc_supply_disable(gdsc);
restore_config:
	cleanup=qcom_gcc_update(gdsc->owner,desc->bank,desc->gdscr,mask,gdscr_before);
	if(cleanup)dev_warn(gdsc->owner->dev,"%s failed to restore GDSCR after initialization error",desc->name);
	return r;
}

int qcom_gdsc_initialize(qcom_gcc_domain*gdsc){
	int on,r;
	if(unlikely(!gdsc||!gdsc->owner||!gdsc->desc))return EINVAL;
	on=qcom_gdsc_status(gdsc,true);
	if(on<0)return -on;
	gdsc->domain.powered=on!=0;
	/* Only opted-in profiles retain domains that firmware left powered. */
	if(gdsc->owner->profile->hold_boot_handoff&&on){
		gdsc->handoff_hold=true;
		return 0;
	}
	if(!(gdsc->desc->flags&QCOM_GDSC_ALWAYS_ON))return 0;
	if((r=qcom_gdsc_power_on(&gdsc->domain))!=0)return r;
	gdsc->domain.powered=true;
	return 0;
}
