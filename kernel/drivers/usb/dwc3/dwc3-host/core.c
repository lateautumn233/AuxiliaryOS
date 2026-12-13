#define TAG "dwc3-host"
#include"dwc3-host.h"
#ifdef CONFIG_FULL_SELFTEST
#include<kernel/tests/selftest.h>
#endif

const char*const dwc3_phy_names[DWC3_PHY_NAME_COUNT]={
	"usb2-phy","usb3-phy",
	"usb2-0","usb3-0","usb2-1","usb3-1",
	"usb2-2","usb3-2","usb2-3","usb3-3",
	"usb2-4","usb2-5","usb2-6","usb2-7","usb2-8",
	"usb2-9","usb2-10","usb2-11","usb2-12","usb2-13","usb2-14",
};

#define XHCI_PORT_PLS(value)       (((value)>>5)&0xfU)
#define XHCI_PLS_U3                3U

int dwc3_qcom_port_l2_status(
	qcom_dwc3_binding*binding,unsigned port,bool*in_l2,bool*out_l2
){
	const qcom_dwc3_power_events*events;
	uint32_t offset,value;
	if(unlikely(!binding||!in_l2||!out_l2))RET(EINVAL);
	if(unlikely(!binding->qscratch.base))return ENODEV;
	events=qcom_dwc3_power_events_get(binding->layout);
	if(unlikely(!events||port>=events->count))RET(EINVAL);
	offset=events->offsets[port];
	if(offset>binding->qscratch.length||binding->qscratch.length-offset<4U)RET(ERANGE);
	if(binding->mmio&&binding->mmio->read)
		value=binding->mmio->read(binding->mmio_context,offset);
	else value=mmio_read32(binding->qscratch.base+offset);
	*in_l2=!!(value&QCOM_DWC3_PWR_EVENT_L2_IN);
	*out_l2=!!(value&QCOM_DWC3_PWR_EVENT_L2_OUT);
	return 0;
}

void dwc3_qcom_update_ports(dwc3_host*host){
	qcom_dwc3_binding*binding;
	unsigned count;
	if(unlikely(!host))return;
	binding=&host->qcom_binding;
	count=MIN(binding->port_count,QCOM_DWC3_MAX_PORTS);
	for(unsigned i=0;i<count;i++){
		qcom_dwc3_port*port=&binding->ports[i];
		usb_device*udev=NULL;
		bool in_l2=false,out_l2=false;
		port->speed=USB_SPEED_UNKNOWN;
		port->state=host->xhci_active?QCOM_DWC3_PORT_DISCONNECTED:
			QCOM_DWC3_PORT_UNKNOWN;
		if(!host->xhci_active||!host->xhci.running||i>=host->xhci.max_ports)
			continue;
		udev=usb_find_port_device(&host->xhci.hcd.bus,NULL,i+1U);
		if(!udev)continue;
		port->speed=udev->speed;
		port->state=QCOM_DWC3_PORT_CONNECTED;
		usb_put_device(udev);
		if(!dwc3_qcom_port_l2_status(binding,i,&in_l2,&out_l2)&&in_l2&&!out_l2)
			port->state=QCOM_DWC3_PORT_SUSPENDED;
		else{
			uint8_t*reg=host->xhci.op+0x400+i*0x10U;
			uint32_t value=mmio_read32(reg);
			if(value!=UINT32_MAX&&XHCI_PORT_PLS(value)==XHCI_PLS_U3)
				port->state=QCOM_DWC3_PORT_SUSPENDED;
		}
	}
}

static bool dwc3_valid_id(uint32_t id){
	unsigned ip=id>>16;
	return ip==0x5533||ip==0x3331||ip==0x3332||ip==0x3430;
}

bool dwc3_of_bool(device*dev,const char*name){
	fdt tree;
	int length;
	if(!dev||!name)return false;
	tree=of_node_get_fdt(&dev->of);
	return tree&&fdt_getprop(tree,dev->of.node,name,&length)!=NULL;
}

int dwc3_qcom_prepare(device*dev,usb_hcd_resources*resources,qcom_dwc3_binding*binding){
	reset_control*reset;
	int r;
	if(unlikely(!dev||!resources||!binding||!binding->qscratch.base))return EINVAL;
	reset=resources->reset;
	if(reset){
		if((r=reset_control_assert(reset))!=0)return r;
		resources->reset_deasserted=false;
		usleep(10);
		if((r=reset_control_deassert(reset))!=0)return r;
		resources->reset_deasserted=true;
	}
	if(!dwc3_of_bool(dev,"qcom,select-utmi-as-pipe-clk"))return 0;
	return qcom_dwc3_select_utmi_clk(binding);
}

static int dwc3_get_num_ports(uint8_t*base,size_t length,unsigned*usb2_ports,unsigned*usb3_ports){
	unsigned offset,seen=0;
	bool found=false;
	if(unlikely(!base||!usb2_ports||!usb3_ports||length<DWC3_GHWPARAMS3+4U))
		RET(EINVAL);
	*usb2_ports=*usb3_ports=0;
	offset=((mmio_read32(base+0x10)>>16)&0xffffU)*4U;
	while(offset&&seen++<256){
		uint32_t header,port_info;
		unsigned count,major,next;
		if(offset>length-12U)RET(EPROTO);
		header=mmio_read32(base+offset);
		next=((header>>8)&0xffU)*4U;
		if((header&0xffU)==XHCI_EXT_CAP_PROTOCOL){
			major=header>>24;
			port_info=mmio_read32(base+offset+8U);
			count=(port_info>>8)&0xffU;
			found=true;
			if(major==3){
				if(count>DWC3_USB3_MAX_PORTS-*usb3_ports)RET(EOVERFLOW);
				*usb3_ports+=count;
			}else if(major<=2){
				if(count>DWC3_USB2_MAX_PORTS-*usb2_ports)RET(EOVERFLOW);
				*usb2_ports+=count;
			}
		}
		if(!next)break;
		if(next<4U||next>length||offset>length-next)RET(EPROTO);
		offset+=next;
	}
	if(offset&&seen>256)RET(ELOOP);
	if(!found){
		uint32_t params=mmio_read32(base+DWC3_GHWPARAMS3);
		*usb2_ports=((params>>2)&3U)?1U:0U;
		*usb3_ports=(params&3U)?1U:0U;
	}
	if(!*usb2_ports&&!*usb3_ports)RET(ENODEV);
	if((*usb2_ports&&DWC3_GUSB2PHYCFG(*usb2_ports-1U)>length-4U)||(*usb3_ports&&DWC3_GUSB3PIPECTL(*usb3_ports-1U)>length-4U))RET(ERANGE);
	return 0;
}

int dwc3_device_soft_reset(device *dev, uint8_t *base, size_t length, dwc3_gadget *gadget)
{
	uint32_t id,value;
	unsigned retries,delay_us;
	if(unlikely(!dev||!base||length<DWC3_DCTL+4U))RET(EINVAL);
	id=mmio_read32(base+DWC3_GSNPSID)>>16;
	retries=id==0x5533U?1000U:10U;
	delay_us=id==0x5533U?1U:20000U;
	value=mmio_read32(base+DWC3_DCTL)|DWC3_DCTL_CSFTRST;
	value&=~DWC3_DCTL_RUN_STOP;
	if (gadget)
		dwc3_writel(gadget, DWC3_DCTL, value);
	else
		mmio_write32(base + DWC3_DCTL, value);
	for(unsigned i=0;i<retries;i++){
		value=mmio_read32(base+DWC3_DCTL);
		if(!(value&DWC3_DCTL_CSFTRST))return 0;
		usleep(delay_us);
	}
	dev_error(dev,"DWC3 device soft reset timed out (DCTL %#x)",value);
	return ETIMEDOUT;
}

void dwc3_setup_global_control(device *dev, uint8_t *base)
{
	uint32_t id = mmio_read32(base + DWC3_GSNPSID);
	unsigned int revision = id & 0xffffU;
	bool classic = (id >> 16) == 0x5533U;
	bool dis_ipgap = dwc3_of_bool(dev, "snps,dis-tx-ipgap-linecheck-quirk");
	bool disable_park = dwc3_of_bool(dev, "snps,parkmode-disable-ss-quirk");
	uint32_t value;

	if (classic && revision < 0x250aU)
		return;
	value = mmio_read32(base + DWC3_GUCTL1);

	/* Let queued transfers leave L1 without a software remote wakeup. */
	if (!classic || revision >= 0x290aU)
		value |= DWC3_GUCTL1_DEV_L1_EXIT_BY_HW;
	if (!classic || revision >= 0x300aU)
		value |= DWC3_GUCTL1_DEV_DECOUPLE_L1L2_EVT;
	if (dis_ipgap)
		value |= DWC3_GUCTL1_TX_IPGAP_DIS;
	if (disable_park)
		value |= DWC3_GUCTL1_PARKMODE_DISABLE_SS;
	mmio_write32(base + DWC3_GUCTL1, value);
}

int dwc3_prepare_core(device*dev,uint8_t*base,size_t length,usb_role initial_role){
	unsigned usb2_ports,usb3_ports;
	uint32_t gctl;
	char*phy_type;
	bool utmi=false,utmi_wide=false;
	bool dis_lpm, dis_freeclk, dis_rxdet, dis_phy_power, disable_clk_gating;
	if(unlikely(!dev||!base))return EINVAL;
	dev_verbose(dev,"prepare core: base=%p length=0x%zx role=%s",base,length,usb_role_string(initial_role));
	if(length<DWC3_GUSB3PIPECTL(0)+4U||!dwc3_valid_id(mmio_read32(base+DWC3_GSNPSID)))RET(ENODEV);
	dev_verbose(dev,"prepare core: Synopsys ID %#x",mmio_read32(base+DWC3_GSNPSID));
	if(initial_role>USB_ROLE_DEVICE)RET(EINVAL);
	phy_type=of_read_string(&dev->of,"phy_type",NULL);
	if(phy_type){
		utmi=!strcmp(phy_type,"utmi");
		utmi_wide=!strcmp(phy_type,"utmi_wide");
		free(phy_type);
	}
	dis_lpm=dwc3_of_bool(dev,"snps,dis_enblslpm_quirk");
	dis_freeclk=dwc3_of_bool(dev,"snps,dis-u2-freeclk-exists-quirk");
	dis_rxdet=dwc3_of_bool(dev,"snps,dis_rxdet_inp3_quirk");
	dis_phy_power=dwc3_of_bool(dev,"snps,dis-del-phy-power-chg-quirk");
	disable_clk_gating=dwc3_of_bool(dev,"snps,disable-clk-gating")||dwc3_of_bool(dev,"snps,disable_clk_gating");
	CHKRET(dwc3_get_num_ports(base,length,&usb2_ports,&usb3_ports));
	dev_verbose(dev,"prepare core: ports usb2=%u usb3=%u",usb2_ports,usb3_ports);
	gctl=mmio_read32(base+DWC3_GCTL)|DWC3_GCTL_CORESOFTRESET;
	mmio_write32(base+DWC3_GCTL,gctl);
	for(unsigned i=0;i<usb3_ports;i++)mmio_write32(
		base+DWC3_GUSB3PIPECTL(i),
		mmio_read32(base+DWC3_GUSB3PIPECTL(i))|DWC3_PHY_SOFT_RESET
	);
	for(unsigned i=0;i<usb2_ports;i++)mmio_write32(
		base+DWC3_GUSB2PHYCFG(i),
		mmio_read32(base+DWC3_GUSB2PHYCFG(i))|DWC3_PHY_SOFT_RESET
	);
	usb_hcd_delay_ms(1);
	for(unsigned i=0;i<usb3_ports;i++)mmio_write32(
		base+DWC3_GUSB3PIPECTL(i),
		mmio_read32(base+DWC3_GUSB3PIPECTL(i))&~DWC3_PHY_SOFT_RESET
	);
	for(unsigned i=0;i<usb2_ports;i++)mmio_write32(
		base+DWC3_GUSB2PHYCFG(i),
		mmio_read32(base+DWC3_GUSB2PHYCFG(i))&~DWC3_PHY_SOFT_RESET
	);
	/* DWC_usb31 needs its internal clocks synchronized for up to 100 ms
	 * before the core reset may be released, or xHCI can stay unready. */
	usb_hcd_delay_ms(100);
	gctl=mmio_read32(base+DWC3_GCTL);
	gctl&=~(DWC3_GCTL_CORESOFTRESET|DWC3_GCTL_PRTCAP_MASK|
		DWC3_GCTL_SCALEDOWN_MASK);
	if(disable_clk_gating)gctl|=DWC3_GCTL_DSBLCLKGTNG;
	gctl|=initial_role==USB_ROLE_HOST?DWC3_GCTL_PRTCAP_HOST:
		(initial_role==USB_ROLE_DEVICE?DWC3_GCTL_PRTCAP_DEVICE:DWC3_GCTL_PRTCAP_OTG);
	mmio_write32(base+DWC3_GCTL,gctl);
	if (initial_role != USB_ROLE_HOST)
		CHKRET(dwc3_device_soft_reset(dev, base, length, NULL));
	for(unsigned i=0;i<usb2_ports;i++){
		uint32_t value=mmio_read32(base+DWC3_GUSB2PHYCFG(i));
		value&=~DWC3_GUSB2PHYCFG_SUSPHY;
		if(utmi||utmi_wide){
			value&=~(DWC3_GUSB2PHYCFG_PHYIF|
				DWC3_GUSB2PHYCFG_USBTRDTIM_MASK);
			value|=(utmi_wide?DWC3_GUSB2PHYCFG_PHYIF:0)|
				((utmi_wide?5U:9U)<<10);
		}
		if(dis_lpm)
			value&=~DWC3_GUSB2PHYCFG_ENBLSLPM;
		if(dis_freeclk)
			value&=~DWC3_GUSB2PHYCFG_FREECLK;
		mmio_write32(base+DWC3_GUSB2PHYCFG(i),value);
	}
	for(unsigned i=0;i<usb3_ports;i++){
		uint32_t value=mmio_read32(base+DWC3_GUSB3PIPECTL(i));
		value&=~DWC3_GUSB3PIPECTL_SUSPHY;
		if(dis_rxdet)
			value|=DWC3_GUSB3PIPECTL_DISRXDETINP3;
		if(dis_phy_power)
			value&=~DWC3_GUSB3PIPECTL_DEPOCHANGE;
		mmio_write32(base+DWC3_GUSB3PIPECTL(i),value);
	}
	dwc3_setup_global_control(dev, base);
	return 0;
}

static int dwc3_set_prtcap(dwc3_host*host,usb_role role){
	uint32_t bits,value;
	if(unlikely(!host||!host->base||host->length<DWC3_GCTL+4U||role>USB_ROLE_DEVICE))RET(EINVAL);
	bits=role==USB_ROLE_HOST?DWC3_GCTL_PRTCAP_HOST:
		(role==USB_ROLE_DEVICE?DWC3_GCTL_PRTCAP_DEVICE:
		DWC3_GCTL_PRTCAP_OTG);
	value=mmio_read32(host->base+DWC3_GCTL)&~DWC3_GCTL_PRTCAP_MASK;
	value|=bits;
	mmio_write32(host->base+DWC3_GCTL,value);
	if((mmio_read32(host->base+DWC3_GCTL)&DWC3_GCTL_PRTCAP_MASK)!=bits)
		RET(EIO);
	return 0;
}

bool dwc3_role_soft_reset_required(const dwc3_host*host,usb_role role){
	uint32_t id,revision;
	unsigned ip;
	if(!host||!host->base||!host->role_initialized||role==USB_ROLE_NONE)
		return false;
	id=mmio_read32(host->base+DWC3_GSNPSID);
	ip=id>>16;
	/* Linux decodes the IP and revision once: DWC_usb3 compares the
	 * full GSNPSID, the later cores read DWC3_VER_NUMBER. */
	revision=ip==0x5533U?id:mmio_read32(host->base+DWC3_VER_NUMBER);
	return ip==0x5533U||(ip==0x3331U&&revision<DWC31_REVISION_190A);
}

static int dwc3_reset_for_role(dwc3_host*host,usb_role role){
	uint32_t value;
	if(!dwc3_role_soft_reset_required(host,role))return 0;
	value=mmio_read32(host->base+DWC3_GCTL)|DWC3_GCTL_CORESOFTRESET;
	mmio_write32(host->base+DWC3_GCTL,value);
	usb_hcd_delay_ms(100);
	value=mmio_read32(host->base+DWC3_GCTL)&~DWC3_GCTL_CORESOFTRESET;
	mmio_write32(host->base+DWC3_GCTL,value);
	if(mmio_read32(host->base+DWC3_GCTL)&DWC3_GCTL_CORESOFTRESET)return EIO;
	return 0;
}

static int dwc3_host_handoff_stop(device*dev){
	dwc3_host*host=dev->data;
	if(unlikely(!host||!host->base))return ENODEV;
	if(host->yielded)return 0;
	return dwc3_handoff_halt(host->base,host->length);
}

/* The gadget participant already halts xHCI when it shares the DMA device. */
static int dwc3_host_handoff_register(dwc3_host*host){
	int r;
	if(host->gadget&&dwc3_gadget_dma_device(host->gadget)==host->dev)return 0;
	r=device_dma_handoff_register(&host->handoff,host->dev,dwc3_host_handoff_stop);
	if(r)memzero(&host->handoff,sizeof(host->handoff));
	return r;
}

static int dwc3_start_host(dwc3_host*host){
	int cleanup,r;
	if(unlikely(!host||!host->dev||!host->base))RET(EINVAL);
	if(host->xhci_active)return 0;
	dev_verbose(host->dev,"start host: initialize xHCI");
	r=xhci_controller_init(&host->xhci,host->dev,NULL,host->base,host->length,host->dev->id);
	dev_verbose(host->dev,"start host: xHCI init returned %d",r);
	if(r){
		cleanup=xhci_controller_destroy(&host->xhci);
		if(cleanup){
			host->xhci_active=true;
			return cleanup;
		}
		return r;
	}
	host->xhci_active=true;
	if((r=dwc3_host_handoff_register(host))!=0){
		if(xhci_controller_destroy(&host->xhci)==0)host->xhci_active=false;
		return r;
	}
	r=usb_rescan_hcd(&host->xhci.hcd);
	if(r&&r!=ENODEV)dev_warn(host->dev,"initial xHCI scan failed: %s",strerror(r));
	return 0;
}

static int dwc3_stop_host(dwc3_host*host){
	int r;
	if(unlikely(!host))RET(EINVAL);
	if(!host->xhci_active)return 0;
	if(host->handoff.dev&&(r=device_dma_handoff_unregister(&host->handoff))!=0)return r;
	if((r=xhci_controller_destroy(&host->xhci))!=0){
		(void)dwc3_host_handoff_register(host);
		return r;
	}
	host->xhci_active=false;
	return 0;
}

static int dwc3_start_device(dwc3_host*host,bool retrain){
	int r;
	if(unlikely(!host||!host->gadget))RET(ENODEV);
	if(host->gadget_active)return 0;
	dev_verbose(host->dev,"enter role: activate DWC3 gadget");
	if((r=dwc3_gadget_activate_retrain(host->gadget,retrain))!=0)return r;
	host->gadget_active=true;
	dev_verbose(host->dev,"enter role: DWC3 gadget active");
	return 0;
}

static int dwc3_stop_device(dwc3_host*host){
	int r;
	if(unlikely(!host))RET(EINVAL);
	if(!host->gadget_active)return 0;
	if((r=dwc3_gadget_deactivate(host->gadget))!=0)return r;
	host->gadget_active=false;
	return 0;
}

static int dwc3_set_vbus(dwc3_host*host,bool enabled){
	if(unlikely(!host||!host->resources_ready))RET(ENODEV);
	if(!host->resources.vbus)return 0;
	return usb_hcd_resources_set_vbus(&host->resources,enabled);
}

static int dwc3_qcom_set_vbus_override(dwc3_host*host,bool enabled){
	qcom_dwc3_node_kind kind;
	if(unlikely(!host||!host->base))return EINVAL;
	if(!host->qcom){
		if(host->dev&&host->dev->parent){
			fdt tree=of_node_get_fdt(&host->dev->parent->of);
			if(tree&&qcom_dwc3_node_classify(tree,host->dev->parent->of.node,&kind)==0&&
			   kind==QCOM_DWC3_NODE_WRAPPER)
				return qcom_dwc3_legacy_set_vbus_override(host->dev,enabled);
		}
		return 0;
	}
	return qcom_dwc3_set_vbus_override(&host->qcom_binding,enabled);
}

phy_mode dwc3_role_phy_mode(usb_role role){
	return role==USB_ROLE_HOST?PHY_MODE_USB_HOST:
		(role==USB_ROLE_DEVICE?PHY_MODE_USB_DEVICE:PHY_MODE_USB_OTG);
}

static int dwc3_quiesce_sides(dwc3_host*host){
	int first=0,r;
	if(host->xhci_active&&(r=dwc3_stop_host(host))!=0)first=r;
	if(host->gadget_active&&(r=dwc3_stop_device(host))!=0&&!first)first=r;
	return first;
}

typedef int(*dwc3_debug_dma_operation)(device*dev);
typedef int(*dwc3_debug_role_operation)(void*context,usb_role role);
typedef void(*dwc3_debug_state_operation)(void*context,bool yielded);

typedef struct dwc3_debug_restore_ops{
	dwc3_debug_dma_operation restore_dma;
	dwc3_debug_role_operation apply_role;
	dwc3_debug_state_operation set_yielded;
	void*context;
}dwc3_debug_restore_ops;

static int dwc3_apply_role_locked(dwc3_host*host,usb_role requested);

static int dwc3_debug_restore_dma(
	device**devices,unsigned count,dwc3_debug_dma_operation restore
){
	int first=0;
	if(!devices||!restore)return EINVAL;
	while(count){
		int r=restore(devices[--count]);
		if(r&&r!=ENOENT&&!first)first=r;
	}
	return first;
}

/* A failed release may have changed the stream before its final flush. */
static int dwc3_debug_release_dma(
	device**devices,unsigned count,dwc3_debug_dma_operation release,
	dwc3_debug_dma_operation restore,bool*recovered
){
	if(!devices||!release||!restore||!recovered)return EINVAL;
	*recovered=false;
	for(unsigned index=0;index<count;index++){
		int r=release(devices[index]);
		if(r==ENOENT)continue;
		if(r){
			int rollback=dwc3_debug_restore_dma(devices,index+1U,restore);
			if(rollback)return rollback;
			*recovered=true;
			return r;
		}
	}
	return 0;
}

static int dwc3_debug_restore_role(
	usb_role role,bool*role_dirty,const dwc3_debug_restore_ops*ops
){
	int r;
	if(!ops||!ops->apply_role||!ops->set_yielded)return EINVAL;
	/* dwc3_apply_role_locked records requests while yielded. */
	ops->set_yielded(ops->context,false);
	r=ops->apply_role(ops->context,role);
	if(r){
		ops->set_yielded(ops->context,true);
		if(role_dirty)*role_dirty=true;
		return r;
	}
	if(role_dirty)*role_dirty=false;
	return 0;
}

static void dwc3_host_debug_set_yielded(void*context,bool yielded){
	dwc3_host*host=context;
	host->yielded=yielded;
	dwc3_gadget_set_yielded(host->gadget,yielded);
}

static int dwc3_host_debug_apply_role(void*context,usb_role role){
	return dwc3_apply_role_locked(context,role);
}

static unsigned dwc3_host_debug_dma_devices(dwc3_host*host,device**devices){
	unsigned count=0;
	device*gadget_dma;
	if(host->dev)devices[count++]=host->dev;
	if(!host->gadget)return count;
	gadget_dma=dwc3_gadget_dma_device(host->gadget);
	if(gadget_dma&&(!count||gadget_dma!=devices[0]))devices[count++]=gadget_dma;
	return count;
}

unsigned dwc3_phy_orientation_submode(int orientation){
	if(orientation==0)return PHY_USB_ORIENTATION_NORMAL;
	if(orientation==1)return PHY_USB_ORIENTATION_REVERSE;
	return PHY_USB_ORIENTATION_UNKNOWN;
}

static int dwc3_connector_orientation(dwc3_host*host){
	return host&&host->connector_switch?usb_role_switch_get_orientation(host->connector_switch):-1;
}

/* Configure and start a role from a state where neither side is active. */
static int dwc3_enter_role(dwc3_host*host,usb_role role,int orientation,bool retrain){
	int r;
	dev_verbose(host->dev,"enter role %s: begin",usb_role_string(role));
	/* Linux updates QSCRATCH before GCTL.PRTCAP in its pre-role notifier,
	 * then programs VBUS and the PHYs for the selected port role. */
	if((r=dwc3_qcom_set_vbus_override(host,role==USB_ROLE_DEVICE))!=0)return r;
	dev_verbose(host->dev,"enter role %s: VBUS override ready",usb_role_string(role));
	if((r=dwc3_set_prtcap(host,role))!=0)return r;
	dev_verbose(host->dev,"enter role %s: port capability ready",usb_role_string(role));
	if (role == USB_ROLE_DEVICE && host->role_initialized) {
		r = dwc3_device_soft_reset(host->dev, host->base, host->length,
					   host->gadget);
		if (r)
			return r;
	}
	if(role!=USB_ROLE_HOST&&(r=dwc3_set_vbus(host,false))!=0)return r;
	if(role==USB_ROLE_HOST){
		if((r=dwc3_set_vbus(host,true))!=0)return r;
	}
	dev_verbose(host->dev,"enter role %s: external VBUS ready",usb_role_string(role));
	if((r=usb_hcd_resources_set_mode_ext(
		&host->resources,dwc3_role_phy_mode(role),
		dwc3_phy_orientation_submode(orientation)
	))!=0)return r;
	dev_verbose(host->dev,"enter role %s: PHY mode ready",usb_role_string(role));
	if(role==USB_ROLE_HOST)return dwc3_start_host(host);
	if(role==USB_ROLE_DEVICE)return dwc3_start_device(host,retrain);
	return 0;
}

static bool dwc3_role_matches(const dwc3_host*host,usb_role role){
	if(!host)return false;
	if(role==USB_ROLE_HOST)return host->xhci_active&&!host->gadget_active;
	if(role==USB_ROLE_DEVICE)return !host->xhci_active&&host->gadget_active;
	return !host->xhci_active&&!host->gadget_active;
}

bool dwc3_has_orientation_phy(const dwc3_host*host){
	for(unsigned i=0;i<host->resources.phy_count;i++)
		if(host->resources.phys[i]->usb_orientation_events)return true;
	return false;
}

static bool dwc3_orientation_pending(const dwc3_host*host){
	for(unsigned i=0;i<host->resources.phy_count;i++){
		phy*lane=host->resources.phys[i];
		if(lane->usb_orientation_events&&
		   __atomic_load_n(&lane->usb_orientation_generation,__ATOMIC_ACQUIRE)!=
		   host->orientation_generations[i])return true;
	}
	return false;
}

/* A host-only or gadget-only core cannot follow the other role, so a
 * role switch must be clamped to the capability GHWPARAMS0 reports. */
usb_role dwc3_clamp_role(usb_role core_role,usb_role requested){
	if(core_role==USB_ROLE_NONE||requested==USB_ROLE_NONE)return requested;
	return core_role;
}

static int dwc3_apply_role_locked(dwc3_host*host,usb_role requested){
	usb_role old;
	int old_orientation,orientation;
	int original,rollback,r;
	unsigned generations[DWC3_PHY_NAME_COUNT]={0};
	unsigned staged=0;
	bool retrain=false;
	if(unlikely(!host||requested>USB_ROLE_DEVICE))RET(EINVAL);
	if(host->removing&&requested!=USB_ROLE_NONE)RET(ENODEV);
	if(host->core_role!=USB_ROLE_NONE&&requested!=USB_ROLE_NONE&&
	   requested!=host->core_role){
		dev_warn(host->dev,"DWC3 core cannot switch to %s, staying %s",
			usb_role_string(requested),usb_role_string(host->core_role));
		requested=host->core_role;
	}
	/* The boot debugger has the controller; the role is applied again when it is back. */
	if(host->yielded&&!host->removing){
		host->yielded_role=requested;
		host->role_dirty=true;
		return 0;
	}
	orientation=dwc3_connector_orientation(host);
	if(
		requested==host->current_role&&orientation==host->current_orientation&&
		!dwc3_orientation_pending(host)&&
		!host->role_dirty&&dwc3_role_matches(host,requested)
	)return 0;
	old=host->current_role;
	old_orientation=host->current_orientation;
	if((r=dwc3_quiesce_sides(host))!=0){
		host->role_dirty=true;
		return r;
	}
	if(!host->removing)for(unsigned i=0;i<host->resources.phy_count;i++){
		phy*lane=host->resources.phys[i];
		bool retry;
		if(!lane->usb_orientation_events)continue;
		r=phy_apply_usb_config(lane,&generations[i],&retry);
		if(r)break;
		staged|=BIT(i);
		retrain|=retry;
	}
	if(!r)r=dwc3_reset_for_role(host,requested);
	if(!r)r=dwc3_enter_role(host,requested,orientation,retrain);
	if(!r){
		for(unsigned i=0;i<host->resources.phy_count;i++){
			if(!(staged&BIT(i)))continue;
			r=phy_finish_usb_config(host->resources.phys[i],true);
			if(r){
				host->role_dirty=true;
				return r;
			}
		}
		host->current_role=requested;
		host->current_orientation=orientation;
		memcpy(host->orientation_generations,generations,sizeof(generations));
		host->role_dirty=false;
		host->role_initialized=true;
		if(host->qcom)dwc3_qcom_update_ports(host);
		if(old==requested&&dwc3_has_orientation_phy(host))
			dev_info(host->dev,"DWC3 reconfigured in %s role",usb_role_string(requested));
		else dev_info(host->dev,"DWC3 role changed to %s",usb_role_string(requested));
		return 0;
	}
	original=r;
	rollback=dwc3_quiesce_sides(host);
	if(!rollback)for(unsigned i=host->resources.phy_count;i>0;i--){
		if(!(staged&BIT(i-1)))continue;
		r=phy_finish_usb_config(host->resources.phys[i-1],false);
		if(r&&!rollback)rollback=r;
	}
	if(!rollback)rollback=dwc3_reset_for_role(host,old);
	if(!rollback)rollback=dwc3_enter_role(host,old,old_orientation,false);
	if(rollback){
		host->current_role=USB_ROLE_NONE;
		host->role_dirty=true;
		host->role_initialized=true;
		dev_error(
			host->dev,
			"DWC3 role %s failed (%s), rollback to %s failed: %s",
			usb_role_string(requested),
			strerror(original),
			usb_role_string(old),
			strerror(rollback)
		);
		return rollback;
	}
	host->current_role=old;
	host->current_orientation=old_orientation;
	host->role_dirty=false;
	host->role_initialized=true;
	return original;
}

int dwc3_apply_role(dwc3_host*host,usb_role requested){
	int r;
	if(unlikely(!host||requested>USB_ROLE_DEVICE))RET(EINVAL);
	if((r=mutex_lock(&host->role_lock))!=0)return r;
	r=dwc3_apply_role_locked(host,requested);
	mutex_unlock(&host->role_lock);
	return r;
}

int dwc3_refresh_orientation(dwc3_host*host){
	int r;
	if((r=mutex_lock(&host->role_lock))!=0)return r;
	r=host->removing?ENODEV:dwc3_apply_role_locked(host,host->current_role);
	mutex_unlock(&host->role_lock);
	return r;
}

/*
 * The EFI image about to run may carry a boot debugger that takes this
 * controller from the DBG2 table. Stop the gadget or host side the way a role
 * change does, and give the SMMU stream the untranslated context the debugger
 * programs physical addresses through. Clocks, PHY and power stay as they are.
 */
static int dwc3_host_debug_yield(device_debug_yield*hook){
	dwc3_host*host=container_of(hook,dwc3_host,debug_yield);
	device*dma[2];
	unsigned dma_count=0;
	bool recovered;
	int r;
	if((r=mutex_lock(&host->role_lock))!=0)return r;
	if(host->removing||!host->core_ready){
		mutex_unlock(&host->role_lock);
		return ENODEV;
	}
	if((r=dwc3_quiesce_sides(host))==0){
		dma_count=dwc3_host_debug_dma_devices(host,dma);
		r=dwc3_debug_release_dma(
			dma,dma_count,iommu_handoff_release,iommu_handoff_restore,
			&recovered
		);
		if(r){
			if(!recovered){
				dwc3_host_debug_set_yielded(host,true);
				host->role_dirty=true;
				dev_warn(host->dev,
				"cannot restore DWC3 DMA after a failed boot debugger yield: %s",
				strerror(r));
			}else{
				dwc3_debug_restore_ops ops={
					.apply_role=dwc3_host_debug_apply_role,
					.set_yielded=dwc3_host_debug_set_yielded,
					.context=host,
				};
				int restore=dwc3_debug_restore_role(
					host->current_role,&host->role_dirty,&ops
				);
				if(restore)dev_warn(host->dev,
					"cannot restore DWC3 after a failed boot debugger yield: %s",
					strerror(restore));
			}
		}else{
			host->yielded_role=host->current_role;
			dwc3_gadget_prepare_debug_fifos(host->gadget);
			dwc3_gadget_set_yielded(host->gadget,true);
			host->yielded=true;
			host->role_dirty=true;
			r=0;
		}
	}
	mutex_unlock(&host->role_lock);
	return r;
}

static void dwc3_host_debug_restore(device_debug_yield*hook){
	dwc3_host*host=container_of(hook,dwc3_host,debug_yield);
	device*dma[2];
	unsigned dma_count;
	dwc3_debug_restore_ops ops={
		.restore_dma=iommu_handoff_restore,
		.apply_role=dwc3_host_debug_apply_role,
		.set_yielded=dwc3_host_debug_set_yielded,
		.context=host,
	};
	int r;
	if(mutex_lock(&host->role_lock)!=0)return;
	dma_count=dwc3_host_debug_dma_devices(host,dma);
	if(host->removing){
		r=0;
		ops.set_yielded(ops.context,false);
	}else{
		r=dwc3_debug_restore_dma(dma,dma_count,ops.restore_dma);
		if(!r)r=dwc3_debug_restore_role(
			host->yielded_role,&host->role_dirty,&ops
		);
	}
	if(!r){
		ops.set_yielded(ops.context,false);
	}
	mutex_unlock(&host->role_lock);
	if(r)dev_warn(host->dev,"cannot bring DWC3 back after the boot debugger: %s",strerror(r));
}

int dwc3_host_debug_yield_register(dwc3_host*host){
	host->debug_yield=(device_debug_yield){
		.name=host->dev->id,
		.yield=dwc3_host_debug_yield,
		.restore=dwc3_host_debug_restore,
	};
	return device_debug_yield_register(&host->debug_yield);
}

int dwc3_host_debug_yield_unregister(dwc3_host*host){
	return host->debug_yield.registered?device_debug_yield_unregister(&host->debug_yield):0;
}

#ifdef CONFIG_FULL_SELFTEST
typedef struct dwc3_debug_test_state{
	device*devices[2];
	int release_error[2];
	int restore_error[2];
	unsigned release_calls[2];
	unsigned restore_calls[2];
	unsigned role_calls;
	usb_role role;
	int role_error;
	bool yielded;
	bool gadget_yielded;
}dwc3_debug_test_state;

static unsigned dwc3_debug_test_index(device*dev){
	dwc3_debug_test_state*state=dev?dev->data:NULL;
	if(!state)return 2U;
	for(unsigned index=0;index<ARRAY_SIZE(state->devices);index++)
		if(state->devices[index]==dev)return index;
	return 2U;
}

static int dwc3_debug_test_release(device*dev){
	dwc3_debug_test_state*state=dev->data;
	unsigned index=dwc3_debug_test_index(dev);
	if(index>=ARRAY_SIZE(state->devices))return ENODEV;
	state->release_calls[index]++;
	return state->release_error[index];
}

static int dwc3_debug_test_restore(device*dev){
	dwc3_debug_test_state*state=dev->data;
	unsigned index=dwc3_debug_test_index(dev);
	if(index>=ARRAY_SIZE(state->devices))return ENODEV;
	state->restore_calls[index]++;
	return state->restore_error[index];
}

static void dwc3_debug_test_set_yielded(void*context,bool yielded){
	dwc3_debug_test_state*state=context;
	state->yielded=yielded;
	state->gadget_yielded=yielded;
}

static int dwc3_debug_test_apply_role(void*context,usb_role role){
	dwc3_debug_test_state*state=context;
	state->role_calls++;
	state->role=role;
	return state->role_error;
}

static void dwc3_debug_test_check(
	bool condition,const char*name,unsigned*passed,unsigned*failed
){
	if(condition)(*passed)++;
	else (*failed)++,log_error("FAIL: %s",name);
}

static void dwc3_debug_test_reset(
	dwc3_debug_test_state*state,device*host_dma,device*gadget_dma
){
	memzero(state,sizeof(*state));
	state->devices[0]=host_dma;
	state->devices[1]=gadget_dma;
	state->yielded=true;
	state->gadget_yielded=true;
	host_dma->data=state;
	gadget_dma->data=state;
}

static int dwc3_debug_yield_selftest(void){
	dwc3_debug_test_state state;
	dwc3_debug_restore_ops ops={
		.restore_dma=dwc3_debug_test_restore,
		.apply_role=dwc3_debug_test_apply_role,
		.set_yielded=dwc3_debug_test_set_yielded,
		.context=&state,
	};
	device*host_dma=zalloc(sizeof(*host_dma));
	device*gadget_dma=zalloc(sizeof(*gadget_dma));
	device*devices[2];
	unsigned passed=0,failed=0;
	bool recovered,role_dirty=true;
	int r;
	if(!host_dma||!gadget_dma){
		free(host_dma),free(gadget_dma);
		return ENOMEM;
	}
	dwc3_debug_test_reset(&state,host_dma,gadget_dma);
	devices[0]=host_dma,devices[1]=gadget_dma;
	r=dwc3_debug_release_dma(
		devices,ARRAY_SIZE(devices),dwc3_debug_test_release,
		dwc3_debug_test_restore,&recovered
	);
	dwc3_debug_test_check(!r&&!recovered&&state.release_calls[0]==1&&
		state.release_calls[1]==1,"yield releases host and gadget DMA streams",
		&passed,&failed);
	r=dwc3_debug_restore_dma(
		devices,ARRAY_SIZE(devices),dwc3_debug_test_restore
	);
	if(!r)r=dwc3_debug_restore_role(USB_ROLE_HOST,&role_dirty,&ops);
	dwc3_debug_test_check(!r&&!state.yielded&&!state.gadget_yielded&&
		!role_dirty&&state.role_calls==1,"restore clears yielded before applying the role",
		&passed,&failed);

	dwc3_debug_test_reset(&state,host_dma,gadget_dma);
	state.release_error[1]=EIO;
	r=dwc3_debug_release_dma(
		devices,ARRAY_SIZE(devices),dwc3_debug_test_release,
		dwc3_debug_test_restore,&recovered
	);
	dwc3_debug_test_check(r==EIO&&recovered&&state.restore_calls[0]==1&&
		state.restore_calls[1]==1,"release failure restores every attempted stream",
		&passed,&failed);
	role_dirty=true;
	r=dwc3_debug_restore_role(USB_ROLE_HOST,&role_dirty,&ops);
	dwc3_debug_test_check(!r&&state.role_calls==1&&!state.yielded,
		"release rollback then restores the controller role",&passed,&failed);

	dwc3_debug_test_reset(&state,host_dma,gadget_dma);
	state.restore_error[1]=EIO;
	role_dirty=true;
	r=dwc3_debug_restore_dma(
		devices,ARRAY_SIZE(devices),dwc3_debug_test_restore
	);
	dwc3_debug_test_check(r==EIO&&state.yielded&&state.gadget_yielded,
		"restore failure keeps DWC3 halted",&passed,&failed);
	free(host_dma),free(gadget_dma);
	log_info("DWC3 debug yield self test done: %u passed, %u failed",passed,failed);
	return failed?EIO:0;
}

REGISTER_DRIVER_SELFTEST(dwc3_debug_yield,"dwc3-debug-yield",
	"DWC3 boot debugger yield and restore",dwc3_debug_yield_selftest,
	SELFTEST_EXPLICIT);
#endif
