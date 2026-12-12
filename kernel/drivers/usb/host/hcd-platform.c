/*
 * Copyright (C) 2023-2026 BigfootACA <bigfoot@classfun.cn>
 * SPDX-License-Identifier: LGPL-3.0-or-later
 * Common host-controller platform resources and bounded polling helpers
 */

#include<defines.h>
#include<assert.h>
#include<errno.h>
#include<limits.h>
#include<stdint.h>
#include<stddef.h>
#include<stdbool.h>
#include<stdlib.h>
#include<string.h>
#include<list.h>
#include<libfdt.h>
#include<kernel/core/fdt.h>
#include<kernel/core/irq.h>
#include<kernel/core/log.h>
#include<kernel/core/of.h>
#include<kernel/core/kernel.h>
#include<kernel/mm/mmio.h>
#include<kernel/time/timer.h>
#include<kernel/core/driver.h>
#include<kernel/pci/pci.h>
#include<kernel/core/spinlock.h>
#include<kernel/task/task.h>
#include<kernel/task/sync.h>
#include<platform.h>
#include"hcd-platform.h"
#include <kernel/core/boot-trace.h>

void usb_hcd_delay_ms(unsigned milliseconds){
	if(timer_is_initialized()){
		uint64_t deadline=timer_read_milliseconds()+milliseconds;
		while(timer_read_milliseconds()<deadline)cpu_relax();
	}else for(uint64_t i=0;i<(uint64_t)milliseconds*100000U;i++)cpu_relax();
}

void usb_hcd_wait_event(usb_hcd*hcd,unsigned milliseconds){
	if(hcd&&sched_is_enabled()&&timer_is_initialized()){
		(void)wait_queue_wait_timeout(&hcd->event_wait,milliseconds?:1U);
		return;
	}
	usb_hcd_delay_ms(milliseconds?:1U);
}

static int usb_hcd_irq_register_common(
	usb_hcd_irq*state,usb_hcd*hcd,
	unsigned irq,irq_type type,irq_handler handler,void*arg,const char*name
){
	int r;
	if(unlikely(!state||!hcd||!handler||!name||!name[0]||irq>=IRQ_COUNT))
		RET(EINVAL);
	state->hcd=hcd;
	state->handler=handler;
	state->arg=arg;
	state->irq=irq;
	if((r=irq_register(irq,handler,arg,name))!=0)goto fail;
	state->registered=true;
	if(type!=IRQ_TYPE_NONE&&(r=irq_set_type(irq,type))!=0)goto fail;
	irq_enable(irq);
	return 0;
fail:
	usb_hcd_irq_release(state);
	return r;
}

int usb_hcd_irq_register_of(
	usb_hcd_irq*state,usb_hcd*hcd,
	device*dev,unsigned index,irq_handler handler,void*arg,const char*name
){
	irq_type type=IRQ_TYPE_NONE;
	unsigned irq;
	int r;
	if(unlikely(!state||!hcd||!dev||!handler||!name||!name[0]||index>INT_MAX))RET(EINVAL);
	memzero(state,sizeof(*state));
	if((r=of_irq_get(&dev->of,(int)index,&irq,&type))!=0)return r;
	return usb_hcd_irq_register_common(state,hcd,irq,type,handler,arg,name);
}

int usb_hcd_irq_register_pci(
	usb_hcd_irq*state,usb_hcd*hcd,
	pci_dev*pdev,unsigned flags,irq_handler handler,void*arg,const char*name
){
	int count,irq;
	int r;
	if(unlikely(!state||!hcd||!pdev||!handler||!name||!name[0]))RET(EINVAL);
	memzero(state,sizeof(*state));
	count=pci_alloc_irq_vectors(pdev,1,1,flags);
	if(count!=1)return count?:ENOSPC;
	state->pdev=pdev;
	state->vectors=true;
	state->shared=pdev->irq_mode==PCI_IRQ_LEGACY;
	irq=pci_irq_vector(pdev,0);
	if(irq<0){
		usb_hcd_irq_release(state);
		return -irq;
	}
	r=usb_hcd_irq_register_common(
		state,hcd,(unsigned)irq,IRQ_TYPE_NONE,handler,arg,name
	);
	if(r)usb_hcd_irq_release(state);
	return r;
}

void usb_hcd_irq_release(usb_hcd_irq*state){
	if(!state)return;
	if(state->registered){
		if(!state->shared)irq_disable(state->irq);
		(void)irq_unregister_handler(state->irq,state->handler,state->arg);
		state->registered=false;
	}
	if(state->vectors&&state->pdev)pci_free_irq_vectors(state->pdev);
	memzero(state,sizeof(*state));
}

int usb_hcd_wait32(
	volatile void*reg,uint32_t mask,uint32_t expected,
	unsigned timeout_ms
){
	uint64_t deadline=timer_is_initialized()?
		timer_read_milliseconds()+timeout_ms:0;
	unsigned spins=timeout_ms?timeout_ms*100000U:100000U;
	while((mmio_read32((void*)reg)&mask)!=expected){
		if((deadline&&timer_read_milliseconds()>=deadline)||(!deadline&&!--spins))RET(ETIMEDOUT);
		cpu_relax();
	}
	return 0;
}

enum usb_hcd_phy_stage {
	USB_HCD_PHY_INIT = BIT(0),
	USB_HCD_PHY_POWER = BIT(1),
};

static int release_phys(usb_hcd_resources *r)
{
	int err;

	while (r->phy_count) {
		unsigned int i = r->phy_count - 1;
		phy *lane = r->phys[i];

		if (r->phy_stages[i] & USB_HCD_PHY_POWER) {
			err = phy_power_off_checked(lane);
			if (err)
				return err;
			r->phy_stages[i] &= ~USB_HCD_PHY_POWER;
		}
		if (r->phy_stages[i] & USB_HCD_PHY_INIT) {
			err = phy_exit_checked(lane);
			if (err)
				return err;
			r->phy_stages[i] &= ~USB_HCD_PHY_INIT;
		}
		err = phy_put_checked(lane);
		if (err)
			return err;
		r->phys[i] = NULL;
		r->phy_count--;
	}
	free(r->phys);
	free(r->phy_stages);
	r->phys = NULL;
	r->phy_stages = NULL;
	return 0;
}

static void release_clocks(usb_hcd_resources*r){
	while(r->clock_count){
		clk*clock=r->clocks[--r->clock_count];
		clk_disable_unprepare(clock);
		clk_put(clock);
		r->clocks[r->clock_count]=NULL;
	}
	free(r->clocks);
	r->clocks=NULL;
}

static int usb_hcd_resources_release_record(usb_hcd_resources *r, bool *reset_attempted,
					    int *reset_error)
{
	int err;

	if (!r)
		return EINVAL;
	r->releasing = true;
	if (r->vbus_enabled && r->vbus) {
		err = regulator_disable(r->vbus);
		if (err)
			return err;
		r->vbus_enabled = false;
	}
	if (r->vbus) {
		regulator_put(r->vbus);
		r->vbus = NULL;
	}
	err = release_phys(r);
	if (err)
		return err;
	if (r->reset_deasserted) {
		if (reset_attempted)
			*reset_attempted = true;
		err = reset_control_assert(r->reset);
		if (reset_error)
			*reset_error = err;
		if (err)
			return err;
		r->reset_deasserted = false;
	}
	if (r->reset) {
		reset_control_put(r->reset);
		r->reset = NULL;
	}
	release_clocks(r);
	memzero(r, sizeof(*r));
	return 0;
}

int usb_hcd_resources_release_checked(usb_hcd_resources *r)
{
	return usb_hcd_resources_release_record(r, NULL, NULL);
}

void usb_hcd_resources_release(usb_hcd_resources *r) { (void)usb_hcd_resources_release_checked(r); }

int usb_hcd_resources_set_vbus(usb_hcd_resources*r,bool enable){
	int err;
	if(unlikely(!r||!r->dev))RET(EINVAL);
	if (r->releasing)
		return EBUSY;
	if(r->vbus_enabled==enable)return 0;
	if(!r->vbus)return enable?ENODEV:0;
	if(enable)err=regulator_enable(r->vbus);
	else err=regulator_disable(r->vbus);
	if(!err)r->vbus_enabled=enable;
	return err;
}

typedef struct usb_phy_mode_state{
	phy_mode mode;
	unsigned submode;
}usb_phy_mode_state;

int usb_hcd_resources_set_mode_ext(usb_hcd_resources*r,phy_mode mode,unsigned submode){
	usb_phy_mode_state*old=NULL;
	unsigned changed=0;
	int err;
	if(unlikely(!r||!r->dev||mode<PHY_MODE_USB_HOST||mode>PHY_MODE_USB_OTG))RET(EINVAL);
	if (r->releasing)
		return EBUSY;
	if(r->mode_set&&r->mode==mode&&r->submode==submode)return 0;
	if((size_t)r->phy_count>SIZE_MAX/sizeof(*old))RET(EOVERFLOW);
	if(r->phy_count&&unlikely(!(old=malloc(r->phy_count*sizeof(*old)))))RET(ENOMEM);
	for(unsigned i=0;i<r->phy_count;i++){
		old[i]=(usb_phy_mode_state){
			.mode=r->phys[i]->mode,
			.submode=r->phys[i]->submode,
		};
		if((err=phy_set_mode(r->phys[i],mode,submode))!=0)goto rollback;
		changed++;
	}
	r->mode=mode;
	r->submode=submode;
	r->mode_set=true;
	free(old);
	return 0;
rollback:
	while(changed){
		unsigned i=--changed;
		if(old[i].mode!=PHY_MODE_INVALID)
			(void)phy_set_mode(r->phys[i],old[i].mode,old[i].submode);
	}
	free(old);
	return err;
}

int usb_hcd_resources_set_mode(usb_hcd_resources*r,phy_mode mode){
	return usb_hcd_resources_set_mode_ext(r,mode,PHY_USB_ORIENTATION_UNKNOWN);
}

int usb_hcd_resources_prepare_mode_ext(
	device*dev,usb_hcd_resources*r,
	const char*const*phy_names,unsigned phy_name_count,
	phy_mode mode,unsigned submode,bool enable_vbus
){
	int clock_slots;
	int legacy_phy_slots;
	int err=0;
	const char *stage = "legacy-phy-count";
	int resource_index = -1;
	if(unlikely(!dev||!r||(phy_name_count&&!phy_names)||mode<PHY_MODE_USB_HOST||mode>PHY_MODE_USB_OTG))RET(EINVAL);
	if (dev->remove_pending || r->dev)
		return EBUSY;
	memzero(r,sizeof(*r));
	r->dev=dev;
	legacy_phy_slots=of_count_u32(&dev->of,"usb-phy");
	if(legacy_phy_slots<0){
		if(legacy_phy_slots==-FDT_ERR_NOTFOUND)legacy_phy_slots=0;
		else{
			err=-legacy_phy_slots;
			goto fail;
		}
	}
	stage = "clock-count";
	clock_slots=of_count_phandle_with_args(&dev->of,"clocks","#clock-cells");
	if(clock_slots<0){
		if(clock_slots==-ENOENT||clock_slots==-ENODEV)clock_slots=0;
		else{
			err=-clock_slots;
			goto fail;
		}
	}
	stage = "array-size";
	if((size_t)clock_slots>SIZE_MAX/sizeof(*r->clocks)||
	   (size_t)phy_name_count>SIZE_MAX/sizeof(*r->phys)){
		err=EOVERFLOW;
		goto fail;
	}
	stage = "clock-array";
	if(clock_slots&&unlikely(!(r->clocks=zalloc((size_t)clock_slots*sizeof(*r->clocks))))){
		err=ENOMEM;
		goto fail;
	}
	stage = "phy-array";
	if(phy_name_count&&unlikely(!(r->phys=zalloc((size_t)phy_name_count*sizeof(*r->phys))))){
		err=ENOMEM;
		goto fail;
	}
	if (phy_name_count) {
		r->phy_stages = zalloc((size_t)phy_name_count * sizeof(*r->phy_stages));
		if (!r->phy_stages) {
			err = ENOMEM;
			goto fail;
		}
	}
	/* A missing PHY must not leave the controller reset asserted on defer. */
	for (unsigned int i = 0; i < phy_name_count; i++) {
		phy *lane;

		resource_index = (int)i;
		stage = "phy-get";
		dev_verbose(dev, "USB PHY %u (%s) acquire begin", i, phy_names[i]);
		lane = phy_get_optional(dev, phy_names[i]);
		if (!lane && !errno && i < (unsigned int)legacy_phy_slots) {
			dev_verbose(dev, "USB PHY %u (%s) legacy acquire begin", i, phy_names[i]);
			stage = "legacy-phy-get";
			/* Some HS-only controllers pad the legacy USB3 slot with
			 * a nop transceiver that has no SuperSpeed PHY to probe. */
			if (!strcmp(phy_names[i], "usb3-phy")) {
				of_phandle_args args;
				if (!of_parse_phandle_with_fixed_args(&dev->of, "usb-phy", 0, i, &args) &&
				    of_is_compatible(&args.node, "usb-nop-xceiv")) {
					char *speed = of_read_string(&dev->of, "maximum-speed", NULL);
					bool skip = speed && !strcmp(speed, "high-speed");
					free(speed);
					if (skip)
						continue;
				}
			}
			lane = phy_get_fixed(dev, "usb-phy", i, 0);
		}
		if (!lane) {
			if (errno) {
				err = errno;
				goto fail;
			}
			dev_verbose(dev, "USB PHY %u (%s) not present", i, phy_names[i]);
			continue;
		}
		r->phys[r->phy_count++] = lane;
		dev_verbose(dev, "USB PHY %u (%s) acquire complete", i, phy_names[i]);
	}
	for(int i=0;i<clock_slots;i++){
		resource_index = i;
		stage = "clock-get";
		dev_verbose(dev,"USB clock %d acquire begin",i);
		clk*clock=clk_get_index(dev,i);
		if(!clock){
			err=errno;
			if(err==ENOENT||err==ENODEV){
				errno=0;
				continue;
			}
			goto fail;
		}
		dev_verbose(dev,"USB clock %d (%s) enable begin",i,clock->hw->name?:"unnamed");
		stage = "clock-enable";
		if((err=clk_prepare_enable(clock))!=0){
			clk_put(clock);
			goto fail;
		}
		r->clocks[r->clock_count++]=clock;
		dev_verbose(dev,"USB clock %d (%s) enable complete",i,clock->hw->name?:"unnamed");
	}
	resource_index = -1;
	stage = "reset-get";
	r->reset=reset_control_get_optional(dev,NULL);
	if(!r->reset&&errno){
		err=errno;
		goto fail;
	}
	stage = "reset-deassert";
	r->reset_deasserted = r->reset != NULL;
	if(r->reset&&(err=reset_control_deassert(r->reset))!=0)goto fail;
	stage = "vbus-get";
	r->vbus=regulator_get_optional(dev,"vbus");
	if(!r->vbus&&errno){
		if(errno==ENODEV)errno=0;
		else{
			err=errno;
			goto fail;
		}
	}
	for (unsigned int i = 0; i < r->phy_count; i++) {
		phy *lane = r->phys[i];

		resource_index = (int)i;
		dev_verbose(dev, "USB PHY %u set mode begin", i);
		stage = "phy-mode";
		err = phy_set_mode(lane, mode, submode);
		if (err)
			goto fail;
		dev_verbose(dev, "USB PHY %u set mode complete", i);
		dev_verbose(dev, "USB PHY %u init begin", i);
		stage = "phy-init";
		err = phy_init(lane);
		if (!err || phy_cleanup_pending(lane, PHY_CLEANUP_INIT))
			r->phy_stages[i] |= USB_HCD_PHY_INIT;
		if (err)
			goto fail;
		dev_verbose(dev, "USB PHY %u init complete", i);
		dev_verbose(dev, "USB PHY %u power on begin", i);
		stage = "phy-power";
		err = phy_power_on(lane);
		if (!err || phy_cleanup_pending(lane, PHY_CLEANUP_POWER))
			r->phy_stages[i] |= USB_HCD_PHY_POWER;
		if (err)
			goto fail;
		dev_verbose(dev, "USB PHY %u power on complete", i);
	}
	r->mode=mode;
	r->submode=submode;
	r->mode_set=true;
	resource_index = -1;
	stage = "vbus-enable";
	if(enable_vbus&&r->vbus&&(err=usb_hcd_resources_set_vbus(r,true))!=0)
		goto fail;
	return 0;
fail:
	{
		uintptr_t trace_base;
		size_t trace_size;
		unsigned int clocks = r->clock_count, phys = r->phy_count;
		bool reset = r->reset != NULL, deasserted = r->reset_deasserted;
		bool vbus = r->vbus != NULL, enabled = r->vbus_enabled;
		int reset_error = 0, cleanup;
		bool reset_attempted = false;
		bool report = boot_trace_get_range(&trace_base, &trace_size);

		cleanup = usb_hcd_resources_release_record(r, &reset_attempted, &reset_error);
		if (report)
			dev_warn(
			    dev,
			    "USB prepare %s index %d failed %d; cleanup clocks %u phys %u reset %u "
			    "deasserted %u VBUS %u enabled %u; reset assert attempted %u result %d",
			    stage, resource_index, err ? err : EIO, clocks, phys, reset, deasserted,
			    vbus, enabled, reset_attempted, reset_error);
		if (cleanup) {
			dev->remove_pending = true;
			return cleanup;
		}
	}
	return err?:EIO;
}

int usb_hcd_resources_prepare_mode(
	device*dev,usb_hcd_resources*r,
	const char*const*phy_names,unsigned phy_name_count,phy_mode mode,
	bool enable_vbus
){
	return usb_hcd_resources_prepare_mode_ext(
		dev,r,phy_names,phy_name_count,mode,
		PHY_USB_ORIENTATION_UNKNOWN,enable_vbus
	);
}

int usb_hcd_resources_prepare(
	device*dev,usb_hcd_resources*r,
	const char*const*phy_names,unsigned phy_name_count
){
	return usb_hcd_resources_prepare_mode(dev,r,phy_names,phy_name_count,PHY_MODE_USB_HOST,true);
}

int usb_hcd_result_from_cc(unsigned code){
	switch(code){
		case 1:return 0;
		case 2:return EFAULT;
		case 3:return EOVERFLOW;
		case 4:return EPROTO;
		case 5:return EPROTO;
		case 6:return EPIPE;
		case 7:return ENOSPC;
		case 8:return ENOSPC;
		case 9:return ENOSPC;
		case 10:return EINVAL;
		case 11:return ENODEV;
		case 12:return ENOENT;
		case 13:return 0;
		case 14:return EIO;
		case 15:return EOVERFLOW;
		case 16:return EOVERFLOW;
		case 17:return EINVAL;
		case 18:return ENOSPC;
		case 19:return EPROTO;
		case 20:return EPROTO;
		case 21:return EOVERFLOW;
		case 22:return ENODEV;
		case 23:return ECOMM;
		case 24:return EBUSY;
		case 25:return ECANCELED;
		case 26:return ECANCELED;
		case 27:return ECANCELED;
		case 28:return ECANCELED;
		case 29:return ENOSPC;
		case 31:return EOVERFLOW;
		case 32:return EIO;
		case 33:return EIO;
		case 34:return EINVAL;
		case 35:return ENOSPC;
		case 36:return EPROTO;
		default:return EIO;
	}
}
