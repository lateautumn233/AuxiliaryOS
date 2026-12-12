/*
 * Copyright (C) 2023-2026 BigfootACA <bigfoot@classfun.cn>
 * SPDX-License-Identifier: LGPL-3.0-or-later
 * Qualcomm legacy DWC3 wrapper power, clock and reset glue
 */

#define TAG "dwc3-qcom"
#ifdef ACPI_DT_HOST
#include<kernel/firmware/acpi-dt.h>
#else
#include<defines.h>
#include<assert.h>
#include<errno.h>
#include<limits.h>
#include<stdint.h>
#include<stddef.h>
#include<stdbool.h>
#include<stdlib.h>
#include<string.h>
#include<libfdt.h>
#include<kernel/core/kernel.h>
#include<kernel/core/log.h>
#include<kernel/mm/mmio.h>
#include<kernel/core/fdt.h>
#include<kernel/core/of.h>
#include<kernel/core/of-tree.h>
#include<kernel/soc/interconnect.h>
#include<kernel/core/sections.h>
#include<kernel/core/initdata.h>
#include<kernel/core/driver.h>
#include<kernel/power/regulator.h>
#include<platform.h>
#include"../host/hcd-platform.h"
#include"dwc3-qcom.h"

#define USB_MEMORY_AVG_HS_BW  240000U
#define USB_MEMORY_PEAK_HS_BW 700000U
#define USB_MEMORY_AVG_SS_BW  1000000U
#define USB_MEMORY_PEAK_SS_BW 2500000U
#define APPS_USB_PEAK_BW      40000U

typedef struct qcom_dwc3_wrapper{
	usb_hcd_resources resources;
	qcom_dwc3_interconnect interconnect;
	qcom_dwc3_binding binding;
	regulator*gdsc;
	bool gdsc_enabled;
}qcom_dwc3_wrapper;

static const char*qcom_dwc3_maximum_speed(device*dev){
	fdt tree;
	const char*speed;
	int child,length;
	if(!dev||(tree=of_node_get_fdt(&dev->of))==NULL)return NULL;
	speed=fdt_getprop(tree,dev->of.node,"maximum-speed",&length);
	if(speed&&length>0&&strnlen(speed,(size_t)length)<(size_t)length)return speed;
	fdt_for_each_subnode(child,tree,dev->of.node){
		if(fdt_node_check_compatible(tree,child,"snps,dwc3")!=0&&fdt_node_check_compatible(tree,child,"synopsys,dwc3")!=0)continue;
		speed=fdt_getprop(tree,child,"maximum-speed",&length);
		if(speed&&length>0&&strnlen(speed,(size_t)length)<(size_t)length)
			return speed;
	}
	return NULL;
}

static bool qcom_dwc3_high_speed_only(device*dev){
	const char*speed=qcom_dwc3_maximum_speed(dev);
	return speed&&(!strcmp(speed,"low-speed")||!strcmp(speed,"full-speed")||
		!strcmp(speed,"high-speed")||!strcmp(speed,"wireless"));
}

void qcom_dwc3_interconnect_release(qcom_dwc3_interconnect*interconnect){
	if(!interconnect)return;
	icc_put(interconnect->apps);
	interconnect->apps=NULL;
	icc_put(interconnect->ddr);
	interconnect->ddr=NULL;
}

int qcom_dwc3_interconnect_prepare(device*dev,qcom_dwc3_interconnect*interconnect){
	fdt tree;
	uint32_t average,peak;
	int r;
	if(unlikely(!dev||!interconnect||(tree=of_node_get_fdt(&dev->of))==NULL))RET(EINVAL);
	if(!fdt_getprop(tree,dev->of.node,"interconnects",NULL))return 0;
	interconnect->ddr=icc_get(dev,"usb-ddr");
	if(!interconnect->ddr)return errno?:ENODEV;
	interconnect->apps=icc_get(dev,"apps-usb");
	if(!interconnect->apps&&errno==ENOENT)interconnect->apps=icc_get(dev,"ddr-usb");
	if(!interconnect->apps){
		r=errno?:ENODEV;
		goto fail;
	}
	if(qcom_dwc3_high_speed_only(dev)){
		average=USB_MEMORY_AVG_HS_BW;
		peak=USB_MEMORY_PEAK_HS_BW;
	}else{
		average=USB_MEMORY_AVG_SS_BW;
		peak=USB_MEMORY_PEAK_SS_BW;
	}
	if((r=icc_set_bw(interconnect->ddr,average,peak))!=0)goto fail;
	if((r=icc_set_bw(interconnect->apps,0,APPS_USB_PEAK_BW))!=0)goto fail;
	return 0;
fail:
	qcom_dwc3_interconnect_release(interconnect);
	return r;
}

static bool qcom_dwc3_of_bool(device*dev,const char*name){
	fdt tree=of_node_get_fdt(&dev->of);
	int length;
	return tree&&fdt_getprop(tree,dev->of.node,name,&length)!=NULL;
}

int qcom_dwc3_legacy_set_vbus_override(device*child,bool enabled){
	device*parent;
	qcom_dwc3_wrapper*wrapper;
	if(unlikely(!child||(parent=child->parent)==NULL))return ENODEV;
	if(!qcom_dwc3_child_of_wrapper(child))return ENODEV;
	if(unlikely(!(wrapper=parent->data)||!wrapper->binding.qscratch.base))return EPROBE_DEFER;
	if(wrapper->binding.layout!=QCOM_DWC3_LAYOUT_LEGACY&&
	   wrapper->binding.layout!=QCOM_DWC3_LAYOUT_VENDOR)return ENODEV;
	return qcom_dwc3_set_vbus_override(&wrapper->binding,enabled);
}

bool qcom_dwc3_child_of_wrapper(device*child){
	qcom_dwc3_node_kind kind;
	device*parent;
	fdt tree;
	int parent_node;
	if(unlikely(!child||!(parent=child->parent)))return false;
	if(!(tree=of_node_get_fdt(&child->of)))return false;
	parent_node=fdt_parent_offset(tree,child->of.node);
	if(parent_node<0||parent->of.node!=parent_node)return false;
	return qcom_dwc3_node_classify(tree,parent_node,&kind)==0&&
		kind==QCOM_DWC3_NODE_WRAPPER;
}

int qcom_dwc3_legacy_child_device_mode(device*dev,bool*device_mode){
	const char*mode;
	fdt tree;
	int child,length;
	if(unlikely(!dev||!device_mode||(tree=of_node_get_fdt(&dev->of))==NULL))return EINVAL;
	*device_mode=true;
	fdt_for_each_subnode(child,tree,dev->of.node){
		if(fdt_node_check_compatible(tree,child,"snps,dwc3")!=0&&fdt_node_check_compatible(tree,child,"synopsys,dwc3")!=0)continue;
		mode=fdt_getprop(tree,child,"dr_mode",&length);
		/* Linux usb_get_dr_mode() reports UNKNOWN for a missing or an
		 * unrecognized value, and the legacy glue enables the VBUS
		 * override unless the child explicitly asks for host mode. */
		*device_mode=!(mode&&length>0&&strnlen(mode,(size_t)length)<(size_t)length&&
			!strcmp(mode,"host"));
		return 0;
	}
	return ENODEV;
}

static int qcom_dwc3_reset(qcom_dwc3_wrapper*wrapper){
	reset_control*reset=wrapper->resources.reset;
	int r;
	if(!reset)return 0;
	if((r=reset_control_assert(reset))!=0)return r;
	wrapper->resources.reset_deasserted=false;
	usleep(10);
	wrapper->resources.reset_deasserted = true;
	if((r=reset_control_deassert(reset))!=0)return r;
	wrapper->resources.reset_deasserted=true;
	return 0;
}

static int qcom_dwc3_cleanup(qcom_dwc3_wrapper *wrapper)
{
	int r;

	if (wrapper->binding.vbus_override_valid && wrapper->binding.vbus_override) {
		r = qcom_dwc3_set_vbus_override(&wrapper->binding, false);
		if (r)
			return r;
	}
	r = usb_hcd_resources_release_checked(&wrapper->resources);
	if (r)
		return r;
	if (wrapper->gdsc_enabled) {
		r = regulator_disable(wrapper->gdsc);
		if (r)
			return r;
		wrapper->gdsc_enabled = false;
	}
	regulator_put(wrapper->gdsc);
	wrapper->gdsc = NULL;
	qcom_dwc3_interconnect_release(&wrapper->interconnect);
	return 0;
}

static int qcom_dwc3_eud_ready(device*dev){
	int length=0;
	if(!of_get_property(&dev->of,"extcon",&length))return 0;
	if(length<=0||length%sizeof(fdt32_t))return EINVAL;
	for(int i=0;i<length/(int)sizeof(fdt32_t);i++){
		of_phandle_args args;
		int r=of_parse_phandle_with_fixed_args(&dev->of,"extcon",0,i,&args);
		if(r)return r;
		if(!of_is_compatible(&args.node,"qcom,msm-eud")||!of_is_enabled(&args.node))continue;
		device*supplier=device_find_by_of_node(&args.node);
		if(!supplier||supplier->status!=DEVICE_STARTED){
			device_defer_supplier(dev,&args.node,"EUD firmware handoff");
			return EPROBE_DEFER;
		}
	}
	return 0;
}

static int qcom_dwc3_probe(device*dev){
	qcom_dwc3_wrapper*wrapper;
	bool device_mode;
	int r;
	if(unlikely(!dev||!(wrapper=dev->data)||!dev->res))RET(EINVAL);
	if (dev->remove_pending)
		return EBUSY;
	/* The legacy extcon owns the line switch before any PHY supply is enabled. */
	if((r=qcom_dwc3_eud_ready(dev))!=0)return r;
	memzero(wrapper,sizeof(*wrapper));
	if((r=qcom_dwc3_binding_parse(dev,&wrapper->binding))!=0)goto fail;
	dev_verbose(dev,"DWC3 resource-ok");
	dev_verbose(dev,"DWC3 mode-scan");
	if((r=qcom_dwc3_legacy_child_device_mode(dev,&device_mode))!=0){
		/* Without a child no core can claim either role; keep the
		 * Linux UNKNOWN-to-non-host default instead of asserting host. */
		if(r!=ENODEV)goto fail;
		device_mode=true;
	}
	dev_verbose(dev,"DWC3 mode: %s",device_mode?"device":"host");
	/* Paths may defer; take them before powering the controller so a retry does not cycle its GDSC. */
	dev_verbose(dev,"DWC3 wrapper interconnect setup begin");
	if((r=qcom_dwc3_interconnect_prepare(dev,&wrapper->interconnect))!=0)goto fail;
	dev_verbose(dev,"DWC3 wrapper interconnect setup complete");
	errno=0;
	wrapper->gdsc=regulator_get_optional(dev,"USB3_GDSC");
	if(!wrapper->gdsc&&errno!=ENODEV){
		r=errno?:EPROBE_DEFER;
		goto fail;
	}
	if(wrapper->gdsc){
		dev_verbose(dev,"DWC3 wrapper enable legacy GDSC begin");
		if((r=regulator_enable(wrapper->gdsc))!=0)goto fail;
		wrapper->gdsc_enabled=true;
		dev_verbose(dev,"DWC3 wrapper enable legacy GDSC complete");
	}else errno=0;
	dev_verbose(dev,"DWC3 wrapper clock and reset preparation begin");
	if((r=usb_hcd_resources_prepare(dev,&wrapper->resources,NULL,0))!=0)goto fail;
	dev_verbose(dev,"DWC3 wrapper clock and reset preparation complete");
	dev_verbose(dev,"DWC3 wrapper reset sequence begin");
	if((r=qcom_dwc3_reset(wrapper))!=0)goto fail;
	dev_verbose(dev,"DWC3 wrapper reset sequence complete");
	/* Downstream HS-only wrappers lack the explicit PIPE clock property. */
	if(qcom_dwc3_of_bool(dev,"qcom,select-utmi-as-pipe-clk")||
	   (of_is_compatible(&dev->of,"qcom,dwc-usb3-msm")&&qcom_dwc3_high_speed_only(dev))){
		dev_verbose(dev,"DWC3 wrapper UTMI pipe clock selection begin");
		if((r=qcom_dwc3_select_utmi_clk(&wrapper->binding))!=0)goto fail;
		dev_verbose(dev,"DWC3 wrapper UTMI pipe clock selection complete");
	}
	if(device_mode){
		dev_verbose(dev,"DWC3 wrapper VBUS override setup begin");
		if((r=qcom_dwc3_set_vbus_override(&wrapper->binding,true))!=0)goto fail;
		dev_verbose(dev,"DWC3 wrapper VBUS override setup complete");
	}
	dev_info(dev,"Qualcomm DWC3 wrapper resources enabled");
	return 0;
fail: {
	int cleanup = qcom_dwc3_cleanup(wrapper);

	if (cleanup) {
		dev->remove_pending = true;
		return cleanup;
	}
}
	return r;
}

static int qcom_dwc3_remove(device*dev){
	qcom_dwc3_wrapper*wrapper;
	int r;
	if(unlikely(!dev||!(wrapper=dev->data)))RET(EINVAL);
	r = qcom_dwc3_cleanup(wrapper);
	if (r)
		return r;
	memzero(&wrapper->binding,sizeof(wrapper->binding));
	return 0;
}

static bool qcom_dwc3_wrapper_of_check(fdt tree,int node,const of_match*match){
	qcom_dwc3_node_kind kind;
	(void)match;
	return qcom_dwc3_node_classify(tree,node,&kind)==0&&kind==QCOM_DWC3_NODE_WRAPPER;
}
#endif

static of_match qcom_dwc3_of_match[]={
	/* SoC compatibles are shared by legacy and flat bindings. */
	{"qcom,dwc3",NULL},
	{"qcom,sdm845-dwc3",NULL},
	{"qcom,sdm660-dwc3",NULL},
	{"qcom,dwc-usb3-msm",NULL},
	{NULL,NULL},
};

#ifdef ACPI_DT_HOST
ACPI_DRIVER_HOST(dwc3_acpi,qcom_dwc3_of_match,false);
#else
extern const struct driver_acpi_ops dwc3_acpi;

static driver qcom_dwc3_driver={
	.acpi=&dwc3_acpi,
	.id="qcom-dwc3",
	.name="Qualcomm DWC3 wrapper",
	.type=DRIVER_GENERIC,
	.probe=qcom_dwc3_probe,
	.remove=qcom_dwc3_remove,
	.data_size=sizeof(qcom_dwc3_wrapper),
	.of=qcom_dwc3_of_match,
	.of_check=qcom_dwc3_wrapper_of_check,
	.features={
		.mmio=true,
		.translatable=true,
	},
};

REGISTER_DRIVER(qcom_dwc3_driver);
#endif
