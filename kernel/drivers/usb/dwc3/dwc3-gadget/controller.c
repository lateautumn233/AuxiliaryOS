#define TAG "dwc3-gadget"
#include"gadget-controller.h"

int dwc3_gadget_activate_retrain(dwc3_gadget*g,bool retrain){
	uint32_t count,dctl;
	uint64_t old_training;
	uintn_t flags;
	bool armed=false,old_fallback;
	int cleanup,r;
	if(unlikely(!g))RET(EINVAL);
	dev_verbose(g->dev,"DWC3 gadget activation: resolve interrupt");
	if((r=of_irq_get(&g->dev->of,0,&g->irq,&g->irq_type))!=0)return r;
	dev_verbose(g->dev,"DWC3 gadget activation: IRQ %u type %u",g->irq,(unsigned)g->irq_type);
	dev_verbose(g->dev,"DWC3 gadget activation: program event buffer and halt controller");
	flags=spinlock_lock_irqsave(&g->lock);
	if(g->destroying)r=ENODEV;
	else if(g->active)r=EALREADY;
	else r=0;
	if(r){
		spinlock_unlock_irqrestore(&g->lock,flags);
		return r;
	}
	g->command_failure.valid=false;
	old_fallback=g->ss_fallback;
	old_training=g->ss_training_started;
	if(retrain){
		g->ss_fallback=false;
		g->ss_training_started=0;
	}
	g->active=true;
	g->activating=true;
	g->stopping=false;
	g->running=false;
	g->connected=false;
	g->event_pos=0;
	g->event_count=0;
	g->event_overflow=0;
	__atomic_store_n(&g->event_fault, false, __ATOMIC_RELEASE);
	g->ep0_state=DWC3_EP0_UNCONNECTED;
	dwc3_writel(g,DWC3_DEVTEN,0);
	dwc3_writel(g,DWC3_GEVNTSIZ(0),DWC3_GEVNTSIZ_INTMASK|DWC3_GEVNTSIZ_SIZE(DWC3_EVENT_BUFFER_SIZE));
	dwc3_writel(g,DWC3_GEVNTADRLO(0),dwc3_dma_low(g->event_dma));
	dwc3_writel(g,DWC3_GEVNTADRHI(0),dwc3_dma_high(g->event_dma));
	count=dwc3_readl(g,DWC3_GEVNTCOUNT(0))&DWC3_GEVNTCOUNT_MASK;
	if(count)dwc3_writel(g,DWC3_GEVNTCOUNT(0),count);
	dctl=dwc3_readl(g,DWC3_DCTL)&~DWC3_DCTL_RUN_STOP;
	dwc3_writel(g,DWC3_DCTL,dctl);
	if(dwc3_classic(g)&&g->revision>=0x310aU&&dwc3_offset_valid(g,DWC3_GUCTL2))
		dwc3_writel(g,DWC3_GUCTL2,dwc3_readl(g,DWC3_GUCTL2)|DWC3_GUCTL2_RST_ACTBITLATER);
	r=dwc3_run_stop_locked(g,false);
	spinlock_unlock_irqrestore(&g->lock,flags);
	if(r)goto fail;
	dev_verbose(g->dev,"DWC3 gadget activation: controller halted, program DCFG");
	flags=spinlock_lock_irqsave(&g->lock);
	dwc3_program_dcfg_locked(g);
	if((g->dis_enblslpm||g->dis_u2_susphy)&&dwc3_offset_valid(g,DWC3_GUSB2PHYCFG(0))){
		uint32_t phy=dwc3_readl(g,DWC3_GUSB2PHYCFG(0));
		if(g->dis_enblslpm)phy&=~DWC3_GUSB2PHYCFG_ENBLSLPM;
		if(g->dis_u2_susphy)phy&=~DWC3_GUSB2PHYCFG_SUSPHY;
		dwc3_writel(g,DWC3_GUSB2PHYCFG(0),phy);
	}
	spinlock_unlock_irqrestore(&g->lock,flags);
	dev_verbose(g->dev,"DWC3 gadget activation: DCFG programmed, configure endpoints");
	flags=spinlock_lock_irqsave(&g->lock);
	dwc3_clear_tx_fifos_locked(g);
	r=dwc3_configure_endpoints_locked(g);
	spinlock_unlock_irqrestore(&g->lock,flags);
	if(r)goto fail;
	dev_verbose(g->dev,"DWC3 gadget activation: endpoints configured, register interrupt");
	if((r=dwc3_start_event_worker(g))!=0)goto fail;
	flags=spinlock_lock_irqsave(&g->lock);
	dwc3_setup_event_moderation(g);
	dwc3_writel(g,DWC3_DEVTEN,dwc3_event_enable_mask(g));
	if((r=irq_register(g->irq,dwc3_irq_handler,g,g->name))==0)
		g->irq_registered=true;
	if(!r&&g->irq_type!=IRQ_TYPE_NONE)r=irq_set_type(g->irq,g->irq_type);
	if(!r){
		dwc3_writel(g,DWC3_GEVNTSIZ(0),DWC3_GEVNTSIZ_SIZE(DWC3_EVENT_BUFFER_SIZE));
		irq_enable(g->irq);
		if(g->pullup_wanted&&g->bound){
			r=dwc3_ep0_arm_setup_locked(g);
			if(!r)armed=true;
			if(!r)r=dwc3_run_stop_locked(g,true);
		}
	}
	g->activating=false;
	spinlock_unlock_irqrestore(&g->lock,flags);
	if(!r){
		if(armed)dev_verbose(g->dev,"DWC3 gadget activation: EP0 setup armed for requested pull-up");
		else dev_verbose(g->dev,"DWC3 gadget activation: EP0 setup deferred until gadget pull-up");
		dev_verbose(g->dev,"DWC3 gadget activation: complete");
		return 0;
	}
fail:
	flags=spinlock_lock_irqsave(&g->lock);
	g->ss_fallback=old_fallback;
	g->ss_training_started=old_training;
	g->activating=false;
	spinlock_unlock_irqrestore(&g->lock,flags);
	dwc3_report_command_failure(g);
	cleanup=dwc3_gadget_deactivate(g);
	if(cleanup)return cleanup;
	return r;
}

int dwc3_gadget_activate(dwc3_gadget*g){
	return dwc3_gadget_activate_retrain(g,false);
}

int dwc3_gadget_deactivate(dwc3_gadget*g){
	dwc3_request*done=NULL,*tail=NULL;
	uintn_t flags;
	bool forced=false,registered,notify;
	int cleanup,r=0,deferred;
	if(unlikely(!g))RET(EINVAL);
	flags=spinlock_lock_irqsave(&g->lock);
	if(!g->active){
		spinlock_unlock_irqrestore(&g->lock,flags);
		return 0;
	}
	if(g->activating||g->stopping){
		spinlock_unlock_irqrestore(&g->lock,flags);
		RET(EBUSY);
	}
	g->stopping=true;
	dwc3_writel(g,DWC3_GEVNTSIZ(0),DWC3_GEVNTSIZ_INTMASK|DWC3_GEVNTSIZ_SIZE(DWC3_EVENT_BUFFER_SIZE));
	dwc3_writel(g,DWC3_DEVTEN,0);
	/* Always verify DSTS: activation may fail before g->running becomes true. */
	/* Live ADB requests can prevent DEVCTRLHLT. End transfers and
	 * drain the masked event ring as on gadget pull-up removal. */
	r=g->running?dwc3_quiesce_locked(g,&flags):dwc3_run_stop_locked(g,false);
	if(r){
		dwc3_writel(g,DWC3_DEVTEN,dwc3_event_enable_mask(g));
		dwc3_writel(g,DWC3_GEVNTSIZ(0),DWC3_GEVNTSIZ_SIZE(DWC3_EVENT_BUFFER_SIZE));
		g->stopping=false;
		spinlock_unlock_irqrestore(&g->lock,flags);
		return r;
	}
	registered=g->irq_registered;
	spinlock_unlock_irqrestore(&g->lock,flags);
	if(registered){
		irq_disable(g->irq);
		r=irq_unregister_handler(g->irq,dwc3_irq_handler,g);
		if(r&&r!=ENOENT){
			irq_enable(g->irq);
			flags=spinlock_lock_irqsave(&g->lock);
			dwc3_writel(g,DWC3_DEVTEN,dwc3_event_enable_mask(g));
			dwc3_writel(g,DWC3_GEVNTSIZ(0),DWC3_GEVNTSIZ_SIZE(DWC3_EVENT_BUFFER_SIZE));
			if(g->pullup_wanted&&g->bound)(void)dwc3_run_stop_locked(g,true);
			g->stopping=false;
			spinlock_unlock_irqrestore(&g->lock,flags);
			return r;
		}
	}
	cleanup=dwc3_stop_event_worker(g);
	if(cleanup)return cleanup;
	flags=spinlock_lock_irqsave(&g->lock);
	g->irq_registered=false;
	/* RUN_STOP halt is the ownership barrier for all outstanding DMA. */
	for(unsigned i=0;i<g->num_eps;i++){
		g->eps[i].transfer_started=false;
		g->eps[i].resource_index=0;
	}
	r=dwc3_detach_all_locked(g,ESHUTDOWN,&done,&tail);
	if(r){
		forced=true;
		dwc3_force_detach_all_locked(g,&done,&tail);
		r=0;
	}
	notify=g->connected;
	g->connected=false;
	g->suspended=false;
	g->running=false;
	g->ep0_state=DWC3_EP0_UNCONNECTED;
	g->setup_generation++;
	g->pending_test_mode_valid=false;
	dwc3_writel(g,DWC3_DALEPENA,0);
	for(unsigned i=0;i<g->num_eps;i++){
		g->eps[i].hw_enabled=false;
		g->eps[i].resource_allocated=false;
		g->eps[i].not_ready=false;
	}
	g->event_pos=0;
	g->event_count=0;
	g->event_overflow=0;
	spinlock_unlock_irqrestore(&g->lock,flags);
	if(forced)dev_warn(g->dev,"forcing DWC3 gadget request detach after halt");
	dwc3_finish_requests(g,done);
	if(notify)usb_gadget_udc_disconnect(&g->gadget);
	if((deferred=dwc3_retry_deferred_dma(g)))
		dev_warn(g->dev,"DWC3 deactivate deferred DMA retirement failed: %s",strerror(deferred));
	flags=spinlock_lock_irqsave(&g->lock);
	g->active=false;
	g->stopping=false;
	spinlock_unlock_irqrestore(&g->lock,flags);
	return r;
}

int dwc3_gadget_destroy(dwc3_gadget*g){
	uintn_t flags;
	bool registered;
	int r;
	if(unlikely(!g))RET(EINVAL);
	flags=spinlock_lock_irqsave(&g->lock);
	if(g->active||g->stopping||g->irq_registered){
		spinlock_unlock_irqrestore(&g->lock,flags);
		RET(EBUSY);
	}
	if(g->destroying){
		spinlock_unlock_irqrestore(&g->lock,flags);
		RET(EBUSY);
	}
	g->destroying=true;
	spinlock_unlock_irqrestore(&g->lock,flags);
	/* The controller is halted; buffers stay until freed below. */
	registered=g->gadget.registered;
	if((r=dwc3_gadget_handoff_unregister(g))!=0||
	   (registered&&(r=usb_del_gadget_udc(&g->gadget))!=0)){
		if(!g->handoff.dev)(void)dwc3_gadget_handoff_register(g);
		flags=spinlock_lock_irqsave(&g->lock);
		g->destroying=false;
		spinlock_unlock_irqrestore(&g->lock,flags);
		return r;
	}
	if((r=dwc3_retry_deferred_dma(g))!=0){
		flags=spinlock_lock_irqsave(&g->lock);
		g->destroying=false;
		spinlock_unlock_irqrestore(&g->lock,flags);
		return r;
	}
	dwc3_counters_destroy(g);
	dwc3_free_resources(g);
	free(g);
	return 0;
}
