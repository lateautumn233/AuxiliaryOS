#define TAG "dwc3-gadget"
#include"gadget-controller.h"

#define DWC3_CALLBACK_DISCONNECT BIT(0)
#define DWC3_CALLBACK_RESET      BIT(1)
#define DWC3_CALLBACK_SUSPEND    BIT(2)
#define DWC3_CALLBACK_RESUME     BIT(3)

static usb_speed dwc3_speed_from_dsts(uint32_t dsts){
	switch(DWC3_DSTS_CONNECTSPD(dsts)){
		case DWC3_DSTS_SUPERSPEED_PLUS:return USB_SPEED_SUPER_PLUS;
		case DWC3_DSTS_SUPERSPEED:return USB_SPEED_SUPER;
		case DWC3_DSTS_HIGHSPEED:return USB_SPEED_HIGH;
		case DWC3_DSTS_FULLSPEED:return USB_SPEED_FULL;
		default:return USB_SPEED_UNKNOWN;
	}
}

static bool dwc3_pending_setup(dwc3_gadget*g){
	return g->ep0_state==DWC3_EP0_SETUP&&g->eps[0].transfer_started&&
		!g->eps[1].transfer_started&&!g->ep0_request;
}

void dwc3_device_event(dwc3_gadget*g,unsigned event,unsigned info){
	dwc3_request*done=NULL,*tail=NULL;
	unsigned callbacks=0;
	uintn_t flags;
	bool hibernation=false,unknown=false,disconnect=false;
	int r=0,deferred=0;
	flags=spinlock_lock_irqsave(&g->lock);
	if(!g->active||g->stopping){
		spinlock_unlock_irqrestore(&g->lock,flags);
		return;
	}
	switch(event){
		case DWC3_DEVICE_EVENT_DISCONNECT:{
			bool preserve_setup=dwc3_pending_setup(g);
			disconnect=g->disconnecting=true;
			g->connected=false;
			r=dwc3_detach_non_ep0_locked(g,ESHUTDOWN,&done,&tail);
			if(r)break;
			r=dwc3_ep0_reset_locked(g,preserve_setup,&done,&tail);
			if(r)break;
			dwc3_writel(g,DWC3_DCTL,dwc3_readl(g,DWC3_DCTL)&~(DWC3_DCTL_INITU1ENA|DWC3_DCTL_INITU2ENA));
			g->suspended=false;
			g->link_state=DWC3_LINK_STATE_RX_DET;
			if(!preserve_setup)g->ep0_state=DWC3_EP0_UNCONNECTED;
			g->setup_generation++;
			g->pending_test_mode_valid=false;
			callbacks|=DWC3_CALLBACK_DISCONNECT;
			break;
		}
		case DWC3_DEVICE_EVENT_RESET:{
			uint32_t dcfg,dctl;
			bool preserve_setup;
			g->connected=false;
			preserve_setup=dwc3_pending_setup(g);
			r=dwc3_detach_non_ep0_locked(g,ECONNRESET,&done,&tail);
			if(r)break;
			g->suspended=false;
			g->link_state = DWC3_DSTS_USBLNKST(dwc3_readl(g, DWC3_DSTS));
			if(preserve_setup)g->setup_generation++;
			g->pending_test_mode_valid=false;
			g->ep0_delayed_status=false;
			g->ep0_completing_delayed=false;
			g->ep0_internal=false;
			g->ep0_internal_out=false;
			dcfg=dwc3_readl(g,DWC3_DCFG)&~DWC3_DCFG_DEVADDR_MASK;
			dwc3_writel(g,DWC3_DCFG,dcfg);
			dctl=dwc3_readl(g,DWC3_DCTL)&~(DWC3_DCTL_TSTCTRL_MASK|
				DWC3_DCTL_INITU1ENA|DWC3_DCTL_INITU2ENA);
			dwc3_writel(g,DWC3_DCTL,dctl);
			for(unsigned i=1;i<g->num_eps;i++)if(g->eps[i].hw_enabled&&
				(g->eps[i].ep.halted||g->eps[i].ep.wedged)){
				uint32_t command=DWC3_DEPCMD_CLEARSTALL;
				if(
					g->eps[i].direction_in&&dwc3_classic(g)&&g->revision>=0x260aU&&
					g->gadget.speed>=USB_SPEED_SUPER
				)command|=DWC3_DEPCMD_CLEARPENDIN;
				(void)dwc3_dep_command_locked(&g->eps[i],command,0,0,0);
				g->eps[i].ep.halted=false;
				g->eps[i].ep.wedged=false;
			}
			r=dwc3_ep0_reset_locked(g,preserve_setup,&done,&tail);
			if(!r){
				callbacks|=DWC3_CALLBACK_RESET;
				g->connected=true;
			}
			break;
		}
		case DWC3_DEVICE_EVENT_CONNECT_DONE:{
			usb_endpoint_descriptor descriptor={
				.bLength=sizeof(descriptor),
				.bDescriptorType=USB_DT_ENDPOINT,
				.bmAttributes=USB_ENDPOINT_XFER_CONTROL,
			};
			usb_speed speed=dwc3_speed_from_dsts(dwc3_readl(g,DWC3_DSTS));
			uint16_t packet=speed>=USB_SPEED_SUPER?512U:64U;
			if(speed==USB_SPEED_UNKNOWN){
				r=EPROTO;
				break;
			}
			if(g->gadget.max_speed>=USB_SPEED_SUPER){
				r=dwc3_sync_speed_locked(g,speed);
				if(r)break;
			}
			g->gadget.speed=speed;
			g->suspended=false;
			g->link_state = DWC3_DSTS_USBLNKST(dwc3_readl(g, DWC3_DSTS));
			dwc3_program_lpm_locked(g);
			descriptor.wMaxPacketSize=usb_cpu_to_le16(packet);
			descriptor.bEndpointAddress=0;
			r=dwc3_hw_enable_ep_locked(&g->eps[0],&descriptor,NULL,DWC3_DEPCFG_ACTION_MODIFY);
			descriptor.bEndpointAddress=USB_DIR_IN;
			if(!r)r=dwc3_hw_enable_ep_locked(&g->eps[1],&descriptor,NULL,DWC3_DEPCFG_ACTION_MODIFY);
			if(!r){
				g->eps[0].ep.maxpacket=g->eps[1].ep.maxpacket=packet;
				g->connected=true;
				g->ss_training_started=0;
			}else g->connected=false;
			break;
		}
		case DWC3_DEVICE_EVENT_LINK_STATUS:{
			unsigned int next = info & 0xfU;
			unsigned int previous = g->link_state;

			g->link_state = (uint8_t)next;
			if(next==DWC3_LINK_STATE_U0)g->ss_training_started=0;
			if (next == DWC3_LINK_STATE_U3 && !g->suspended) {
				g->suspended=true;
				callbacks|=DWC3_CALLBACK_SUSPEND;
			} else if ((next == DWC3_LINK_STATE_U0 || next == DWC3_LINK_STATE_U1 ||
				  next == DWC3_LINK_STATE_U2 || next == DWC3_LINK_STATE_RESUME) &&
				 (g->suspended || previous == DWC3_LINK_STATE_U3)) {
				g->suspended=false;
				callbacks|=DWC3_CALLBACK_RESUME;
				for(unsigned i=2;i<g->num_eps;i++)
					dwc3_kick_pending_locked(&g->eps[i],&done,&tail);
			}
			break;
		}
		case DWC3_DEVICE_EVENT_WAKEUP: {
			unsigned int previous = g->link_state;

			g->link_state = (uint8_t)(info & 0xfU);
			if (g->suspended || previous == DWC3_LINK_STATE_U3) {
				g->suspended=false;
				callbacks|=DWC3_CALLBACK_RESUME;
				for(unsigned i=2;i<g->num_eps;i++)
					dwc3_kick_pending_locked(&g->eps[i],&done,&tail);
			}
			break;
		}
		case DWC3_DEVICE_EVENT_SUSPEND:
			g->link_state = (uint8_t)(info & 0xfU);
			if(!g->suspended&&(info&0xfU)==DWC3_LINK_STATE_U3){
				g->suspended=true;
				callbacks|=DWC3_CALLBACK_SUSPEND;
			}
			break;
		case DWC3_DEVICE_EVENT_OVERFLOW:
			r=dwc3_detach_all_locked(g,EOVERFLOW,&done,&tail);
			if(r)break;
			g->setup_generation++;
			r=dwc3_ep0_arm_setup_locked(g);
			break;
		case DWC3_DEVICE_EVENT_ERRATIC:
			r=dwc3_detach_all_locked(g,EIO,&done,&tail);
			if(r)break;
			g->setup_generation++;
			r=dwc3_ep0_arm_setup_locked(g);
			break;
		case DWC3_DEVICE_EVENT_HIBER_REQ:
			hibernation=true;break;
		case DWC3_DEVICE_EVENT_CMD_CMPL:
		case DWC3_DEVICE_EVENT_SOF:break;
		default:unknown=true;break;
	}
	spinlock_unlock_irqrestore(&g->lock,flags);
	if(r){
		dwc3_report_command_failure(g);
		if(dwc3_failure_log_allowed(g))
			dev_warn(g->dev,"device event %u failed: %s",event,strerror(r));
	}
	if(hibernation&&dwc3_failure_log_allowed(g))dev_warn(g->dev,"hibernation request is not enabled");
	if(unknown&&dwc3_failure_log_allowed(g))dev_warn(g->dev,"unknown device event %u",event);
	dwc3_finish_requests(g,done);
	if(callbacks&DWC3_CALLBACK_DISCONNECT){
		usb_gadget_udc_disconnect(&g->gadget);
		if((deferred=dwc3_retry_deferred_dma(g)))
			dev_warn(g->dev,"DWC3 disconnect deferred DMA retirement failed: %s",strerror(deferred));
	}
	if(disconnect){
		flags=spinlock_lock_irqsave(&g->lock);
		g->disconnecting=false;
		if(!r&&!deferred)
			r=dwc3_rearm_superspeed_locked(g);
		spinlock_unlock_irqrestore(&g->lock,flags);
		if(r)dwc3_report_command_failure(g);
	}
	if(callbacks&DWC3_CALLBACK_RESET)usb_gadget_udc_reset(&g->gadget);
	if(callbacks&DWC3_CALLBACK_SUSPEND)usb_gadget_udc_suspend(&g->gadget);
	if(callbacks&DWC3_CALLBACK_RESUME)usb_gadget_udc_resume(&g->gadget);
}
