/* SPDX-License-Identifier: LGPL-3.0-or-later */
/* The display driver's panel XML, written from a downstream DSI panel node. */

#define TAG "panel-xml"
#include<defines.h>
#ifndef ACPI_DT_HOST
#include<kernel/core/cmdline.h>
#endif
#include<kernel/firmware/acpi-dt.h>
#include"panel-dsc.h"
#include<kernel/core/of.h>
#include"panels.h"
#include"../../../connections/pinctrl/qcom/qcom-msm/acpi.h"
#include<stdarg.h>
#include<stdio.h>
#include<stdlib.h>

#define PANEL_MAX_TIMINGS 8
#define PANEL_MAX_RATES 16
_Static_assert(PANEL_MAX_TIMINGS<=PANEL_MAX_RATES,"every native rate fits the rate list");
#define PANEL_MAX_COMMAND_RATES 4
/* The display driver's buffer for one of these commands. */
#define PANEL_MAX_RATE_COMMAND 512U
#define PANEL_MAX_SUPPLIES 8
#define PANEL_MAX_CONTROLLERS 2
#define PANEL_PHY_TIMINGS 14
#define PANEL_PACKET_HEADER 7
#define PANEL_DSI_CHANNEL_VIDEO 1
#define PANEL_DSI_CHANNEL_COMMAND 2
#define PANEL_INTERFACE_DSI_VIDEO 8
#define PANEL_INTERFACE_DSI_COMMAND 9
#define PANEL_COMMAND_BROADCAST 0xFD
#define PANEL_COMMAND_DELAY 0xFF
#define PANEL_BACKLIGHT_DSI 3
#define PANEL_BACKLIGHT_EXTERNAL 11
#define PANEL_POWER_TE 1
#define PANEL_POWER_RESET 2
#define PANEL_POWER_VDDI 3
#define PANEL_POWER_VDDD 4
#define PANEL_POWER_VCI 5
#define PANEL_POWER_OTHER_GPIO1 6

/* What the downstream binding calls the same thing on each display. */
typedef struct panel_binding{
	const char*selection;
	const char*label;
	const char*controllers;
	const char*reset;
	const char*supplies;
	const char*backlight;
}panel_binding;

static const panel_binding panel_bindings[ACPI_PANEL_DISPLAYS]={
	[ACPI_PANEL_PRIMARY]={
		.selection="msm_drm.dsi_display0=",
		.label="primary",
		.controllers="qcom,dsi-ctrl-num",
		.reset="qcom,platform-reset-gpio",
		.supplies="qcom,panel-supply-entries",
		.backlight="qcom,mdss-dsi-bl-pmic-control-type",
	},
	[ACPI_PANEL_SECONDARY]={
		.selection="msm_drm.dsi_display1=",
		.label="secondary",
		.controllers="qcom,dsi-sec-ctrl-num",
		.reset="qcom,platform-sec-reset-gpio",
		.supplies="qcom,panel-sec-supply-entries",
		.backlight="qcom,mdss-dsi-sec-bl-pmic-control-type",
	},
};

typedef struct panel_buffer{
	char*data;
	size_t length;
	size_t capacity;
	bool failed;
}panel_buffer;

typedef struct panel_timing{
	int node;
	uint32_t rate;
	uint32_t width,height;
	uint32_t hfp,hbp,hsw,hskew;
	uint32_t vfp,vbp,vsw;
	uint32_t top,bottom;
}panel_timing;

typedef struct panel_rate{
	uint32_t rate;
	uint32_t vfp,vbp,hfp;
	const panel_timing*timing;
}panel_rate;

typedef struct panel_packet{
	const uint8_t*payload;
	uint32_t length;
	uint8_t type;
	uint8_t wait;
	/* The last mark is a flag and the channel is one there is. */
	bool plain;
}panel_packet;

__attribute__((format(printf,2,3)))
static void panel_put(panel_buffer*buffer,const char*format,...){
	va_list args;
	int needed;
	if(buffer->failed)return;
	va_start(args,format);
	needed=vsnprintf(NULL,0,format,args);
	va_end(args);
	if(needed<0){
		buffer->failed=true;
		return;
	}
	if(buffer->length+(size_t)needed+1>buffer->capacity){
		size_t capacity=buffer->capacity?buffer->capacity:4096;
		char*data;
		while(buffer->length+(size_t)needed+1>capacity)capacity*=2;
		if(!(data=realloc(buffer->data,capacity))){
			buffer->failed=true;
			return;
		}
		buffer->data=data;
		buffer->capacity=capacity;
	}
	va_start(args,format);
	vsnprintf(buffer->data+buffer->length,buffer->capacity-buffer->length,format,args);
	va_end(args);
	buffer->length+=(size_t)needed;
}

static const char*boolean(bool value){
	return value?"True":"False";
}

static uint32_t integer(const void*fdt,int node,const char*name,uint32_t fallback){
	uint64_t value;
	return acpi_dt_get_integer(fdt,node,name,&value)?fallback:(uint32_t)value;
}

static bool has(const void*fdt,int node,const char*name){
	return fdt_getprop(fdt,node,name,NULL)!=NULL;
}

/* The bootloader names the panel it lit by node name in the command line it hands over. */
static int panel_selected(const void*fdt,const panel_binding*binding){
	int chosen=of_path_offset(fdt,"/chosen"),length;
	const char*bootargs=chosen>=0?fdt_getprop(fdt,chosen,"bootargs",&length):NULL,*name,*end;
	if(!bootargs||!(name=strstr(bootargs,binding->selection)))return -FDT_ERR_NOTFOUND;
	name+=strlen(binding->selection);
	for(end=name;*end&&*end!=':'&&*end!=' ';end++);
	for(int node=fdt_next_node(fdt,-1,NULL);end>name&&node>=0;node=fdt_next_node(fdt,node,NULL)){
		const char*node_name=fdt_get_name(fdt,node,NULL);
		if(node_name&&strlen(node_name)==(size_t)(end-name)&&!memcmp(node_name,name,(size_t)(end-name)))return node;
	}
	return -FDT_ERR_NOTFOUND;
}

/* The display the panel drives, which holds its TE line and supplies. */
static int panel_display(const void*fdt,const panel_binding*binding){
	int length;
	for(int node=acpi_dt_next_compatible(fdt,-1,"qcom,dsi-display");node>=0;node=acpi_dt_next_compatible(fdt,node,"qcom,dsi-display")){
		const char*label=fdt_getprop(fdt,node,"label",&length);
		if(acpi_dt_is_enabled(fdt,node)&&label&&!strcmp(label,binding->label))return node;
	}
	return -FDT_ERR_NOTFOUND;
}

/* The bootloader lights and names only the primary panel. The secondary one
 * is what its display names, and only a panel wired as a secondary counts.
 * Vendor trees keep a secondary display that names no panel on single-panel
 * boards; one that names a panel nothing can be made of is worth a warning. */
static int panel_find(const void*fdt,acpi_panel_display index,int display){
	const panel_binding*binding=&panel_bindings[index];
	int panel=panel_selected(fdt,binding),length;
	if(index==ACPI_PANEL_PRIMARY)return panel;
	if(display<0)return -FDT_ERR_NOTFOUND;
	if(panel<0){
		const fdt32_t*phandle=fdt_getprop(fdt,display,has(fdt,display,"qcom,dsi-panel")?"qcom,dsi-panel":"qcom,dsi-default-panel",&length);
		if(!phandle)return -FDT_ERR_NOTFOUND;
		if(length==(int)sizeof(*phandle))panel=acpi_dt_node_by_phandle(fdt,fdt32_to_cpu(*phandle));
		if(panel<0){
			acpi_dt_warn("%s names a panel that is not in the tree",fdt_get_name(fdt,display,NULL));
			return panel;
		}
	}
	if(has(fdt,panel,binding->controllers))return panel;
	acpi_dt_warn("%s is on the secondary display but has no %s",fdt_get_name(fdt,panel,NULL),binding->controllers);
	return -FDT_ERR_NOTFOUND;
}

/* How many DSI controllers the panel is wired to, one when it does not say; zero
 * when what it says is not a list of distinct ones its display can use. */
static uint32_t panel_controllers(const void*fdt,int panel,int display,const char*property,const fdt32_t**controllers){
	int length,listed=0;
	const fdt32_t*cells=fdt_getprop(fdt,panel,property,&length),*nodes;
	uint32_t used=0;
	*controllers=cells;
	if(!cells)return 1;
	if(length<=0||length%(int)sizeof(*cells)||length>PANEL_MAX_CONTROLLERS*(int)sizeof(*cells))return 0;
	nodes=display>=0?fdt_getprop(fdt,display,"qcom,dsi-ctrl",&listed):NULL;
	for(int i=0;i<length/(int)sizeof(*cells);i++){
		uint32_t index=fdt32_to_cpu(cells[i]);
		if(index>=PANEL_MAX_CONTROLLERS||(used&(1U<<index)))return 0;
		used|=1U<<index;
		if(!nodes)continue;
		if(listed%(int)sizeof(*nodes)||index>=(uint32_t)listed/sizeof(*nodes))return 0;
		int node=acpi_dt_node_by_phandle(fdt,fdt32_to_cpu(nodes[index]));
		if(node<0||!acpi_dt_is_enabled(fdt,node))return 0;
	}
	return (uint32_t)length/sizeof(*cells);
}

static size_t panel_timings(const void*fdt,int panel,panel_timing*timings){
	int parent=of_subnode_offset(fdt,panel,"qcom,mdss-dsi-display-timings"),node;
	size_t count=0;
	if(parent<0)return 0;
	fdt_for_each_subnode(node,fdt,parent){
		panel_timing*timing=timings+count;
		if(count>=PANEL_MAX_TIMINGS)break;
		timing->node=node;
		timing->rate=integer(fdt,node,"qcom,mdss-dsi-panel-framerate",0);
		timing->width=integer(fdt,node,"qcom,mdss-dsi-panel-width",0);
		timing->height=integer(fdt,node,"qcom,mdss-dsi-panel-height",0);
		timing->hfp=integer(fdt,node,"qcom,mdss-dsi-h-front-porch",0);
		timing->hbp=integer(fdt,node,"qcom,mdss-dsi-h-back-porch",0);
		timing->hsw=integer(fdt,node,"qcom,mdss-dsi-h-pulse-width",0);
		timing->hskew=integer(fdt,node,"qcom,mdss-dsi-h-sync-skew",0);
		timing->vfp=integer(fdt,node,"qcom,mdss-dsi-v-front-porch",0);
		timing->vbp=integer(fdt,node,"qcom,mdss-dsi-v-back-porch",0);
		timing->vsw=integer(fdt,node,"qcom,mdss-dsi-v-pulse-width",0);
		timing->top=integer(fdt,node,"qcom,mdss-dsi-v-top-border",0);
		timing->bottom=integer(fdt,node,"qcom,mdss-dsi-v-bottom-border",0);
		if(timing->rate&&timing->width&&timing->height)count++;
	}
	return count;
}

/* The front porch that brings timing down to rate at the same pixel clock,
 * over the whole vertical total the display driver uses (borders included);
 * a timing's own rate keeps its own porch. False when DT values overflow. */
static bool timing_rate_vfp(const panel_timing*timing,uint32_t rate,uint32_t*vfp){
	if(rate==timing->rate){
		*vfp=timing->vfp;
		return true;
	}
	uint64_t fixed=(uint64_t)timing->height+timing->vbp+timing->vsw+timing->top+timing->bottom;
	uint64_t total=fixed+timing->vfp;
	if(!rate||!timing->rate||total>UINT64_MAX/timing->rate)return false;
	uint64_t stretched=total*timing->rate/rate;
	if(stretched<fixed||stretched-fixed>UINT32_MAX)return false;
	*vfp=(uint32_t)(stretched-fixed);
	return true;
}

/* Each timing's own rate, and the lower ones it reaches by stretching the
 * vertical front porch: listed by mi,mdss-dsi-supported-fps-list, by the
 * panel's qcom,dfps-timings or else by qcom,dsi-supported-dfps-list. */
static size_t panel_rates(const void*fdt,int panel,const panel_timing*timings,size_t timing_count,panel_rate*rates){
	int dfps=fdt_subnode_offset(fdt,panel,"qcom,dfps-timings"),node;
	size_t count=0;
	/* Every timing's own rate first (PANEL_MAX_TIMINGS fit): extra rates are
	 * what a full list drops, never a rate the panel natively runs at. */
	for(unsigned pass=0;pass<2;pass++)for(size_t t=0;t<timing_count;t++){
		int length;
		const fdt32_t*list=pass?fdt_getprop(fdt,timings[t].node,"mi,mdss-dsi-supported-fps-list",&length):NULL;
		size_t entries=pass?(list&&length>0?(size_t)length/sizeof(*list):0):1;
		for(size_t i=0;i<entries;i++){
			uint32_t rate=pass?fdt32_to_cpu(list[i]):timings[t].rate;
			size_t at;
			if(!rate||rate>timings[t].rate)continue;
			for(at=0;at<count&&rates[at].rate!=rate;at++);
			uint32_t vfp;
			if(at<count||count>=PANEL_MAX_RATES||!timing_rate_vfp(timings+t,rate,&vfp))continue;
			rates[count++]=(panel_rate){rate,vfp,timings[t].vbp,timings[t].hfp,timings+t};
		}
	}
	/* Factory-calibrated porches (qcom,dfps-timings) take precedence over the
	 * ones derived by stretching the front porch at the same pixel clock. */
	if(dfps>=0){
		fdt_for_each_subnode(node,fdt,dfps){
			uint32_t rate=integer(fdt,node,"fps",0);
			uint32_t vfp=integer(fdt,node,"vfp",0);
			uint32_t vbp=integer(fdt,node,"vbp",0);
			uint32_t hfp=integer(fdt,node,"hfp",0);
			size_t at;
			if(!rate||!vfp)continue;
			for(size_t t=0;t<timing_count;t++){
				if(rate>timings[t].rate||vbp!=timings[t].vbp||hfp!=timings[t].hfp)continue;
				for(at=0;at<count&&rates[at].rate!=rate;at++);
				if(at==count&&count>=PANEL_MAX_RATES)break;
				/* A native mode keeps its timing's own porches: they are what
				 * the display driver returns to at that rate. */
				if(at<count&&rates[at].timing->rate==rate){
					if(rates[at].vfp!=vfp)
						acpi_dt_info("calibrated %u Hz VFP %u ignored for native VFP %u",rate,vfp,rates[at].vfp);
					break;
				}
				rates[at]=(panel_rate){rate,vfp,vbp,hfp,timings+t};
				if(at==count)count++;
				break;
			}
		}
	}else{
		int length;
		const fdt32_t*list=fdt_getprop(fdt,panel,"qcom,dsi-supported-dfps-list",&length);
		size_t entries=list&&length>0?(size_t)length/sizeof(*list):0;
		for(size_t i=0;i<entries;i++){
			uint32_t rate=fdt32_to_cpu(list[i]);
			size_t at;
			if(!rate)continue;
			for(size_t t=0;t<timing_count;t++){
				if(rate>timings[t].rate)continue;
				for(at=0;at<count&&rates[at].rate!=rate;at++);
				uint32_t vfp;
				if(at<count||count>=PANEL_MAX_RATES||!timing_rate_vfp(timings+t,rate,&vfp))continue;
				rates[count++]=(panel_rate){rate,vfp,timings[t].vbp,timings[t].hfp,timings+t};
				break;
			}
		}
	}
	for(size_t i=1;i<count;i++)for(size_t j=i;j>0&&rates[j-1].rate>rates[j].rate;j--){
		panel_rate swap=rates[j];
		rates[j]=rates[j-1];
		rates[j-1]=swap;
	}
	return count;
}

/* The packet at the offset, which moves behind it: type, last, channel, flags, wait in ms, a 16-bit length, then the payload. */
static bool next_packet(const uint8_t*bytes,int length,int*offset,panel_packet*packet){
	const uint8_t*header=bytes+*offset;
	int left=length-*offset-PANEL_PACKET_HEADER;
	if(left<0)return false;
	*packet=(panel_packet){
		.payload=header+PANEL_PACKET_HEADER,.length=((uint32_t)header[5]<<8)|header[6],
		.type=header[0],.wait=header[4],.plain=header[1]<=1U&&header[2]<=3U,
	};
	if((uint32_t)left<packet->length)return false;
	*offset+=PANEL_PACKET_HEADER+(int)packet->length;
	return true;
}

static bool put_packets(panel_buffer*buffer,const uint8_t*bytes,int length){
	panel_packet packet;
	for(int at=0;at<length;){
		if(!next_packet(bytes,length,&at,&packet))return false;
		panel_put(buffer," %02X",packet.type);
		for(uint32_t i=0;i<packet.length;i++)panel_put(buffer," %02X",packet.payload[i]);
		panel_put(buffer,"\n");
		if(packet.wait)panel_put(buffer," %02X %02X\n",PANEL_COMMAND_DELAY,packet.wait);
	}
	return true;
}

/* The packets of property, then those of the optional next one, under one tag. */
static bool put_sequence(panel_buffer*buffer,const void*fdt,int node,const char*property,const char*next,const char*tag,uint32_t broadcast){
	const char*const properties[]={property,next};
	int length;
	if(!fdt_getprop(fdt,node,property,&length)||length<=0)return false;
	panel_put(buffer,"<%s>\n",tag);
	if(broadcast)panel_put(buffer," %02X %02X\n",PANEL_COMMAND_BROADCAST,broadcast);
	for(size_t i=0;i<ARRAY_SIZE(properties)&&properties[i];i++){
		const uint8_t*bytes=fdt_getprop(fdt,node,properties[i],&length);
		if(!bytes||length<=0||put_packets(buffer,bytes,length))continue;
		acpi_dt_warn("%s %s is not a packet list",fdt_get_name(fdt,node,NULL),properties[i]);
		buffer->failed=true;
	}
	panel_put(buffer,"</%s>\n",tag);
	return true;
}

/* What the display driver takes to hold the packets, each behind its 32-bit length, or 0 when they are no packet list. */
static uint32_t packets_size(const uint8_t*bytes,int length){
	uint32_t size=0;
	panel_packet packet;
	for(int at=0;at<length;){
		if(!next_packet(bytes,length,&at,&packet)||!packet.plain)return 0;
		size+=sizeof(uint32_t)+1U+packet.length;
		if(packet.wait)size+=sizeof(uint32_t)+2U;
	}
	return size;
}

/* Whether the timing has a command to its rate that the display driver can hold, its broadcast and end marks included. */
static bool rate_command_usable(const void*fdt,int timing,uint32_t broadcast){
	int length;
	const uint8_t*bytes=fdt_getprop(fdt,timing,"qcom,mdss-dsi-timing-switch-command",&length);
	if(!bytes)return false;
	uint32_t size=packets_size(bytes,length),marks=sizeof(uint32_t)+(broadcast?sizeof(uint32_t)+2U:0U);
	if(size&&size<=PANEL_MAX_RATE_COMMAND-marks)return true;
	acpi_dt_warn("%s: the command to this rate is %s",fdt_get_name(fdt,timing,NULL),size?"too long for the display driver":"not a packet list");
	return false;
}

/*
 * The commands that take a command-mode panel to each listed rate, in the
 * order of the list. The display driver changes nothing but the rate, and
 * needs a command for every one: timings that differ in more get none, and
 * neither does a panel with a command that cannot be used.
 */
static void panel_rate_commands(panel_buffer*buffer,const void*fdt,const panel_timing*timing,const panel_rate*rates,size_t count,uint32_t broadcast){
	uint32_t clock=integer(fdt,timing->node,"qcom,mdss-dsi-panel-clockrate",0);
	if(count<2)return;
	for(size_t i=0;i<count;i++){
		const panel_timing*own=rates[i].timing;
		if(count<=PANEL_MAX_COMMAND_RATES&&own->rate==rates[i].rate&&own->width==timing->width&&own->height==timing->height&&
		   integer(fdt,own->node,"qcom,mdss-dsi-panel-clockrate",0)==clock&&rate_command_usable(fdt,own->node,broadcast))continue;
		acpi_dt_info("panel stays at %u Hz: the display driver cannot switch it to %u Hz",timing->rate,rates[i].rate);
		return;
	}
	for(size_t i=0;i<count;i++){
		char tag[32];
		snprintf(tag,sizeof(tag),"DSICmdModeRateCommand%u",(unsigned)i);
		put_sequence(buffer,fdt,rates[i].timing->node,"qcom,mdss-dsi-timing-switch-command",NULL,tag,broadcast);
	}
}

/*
 * panel_xml.rgb10_format=1: emit InterfaceColorFormat 38
 * (QDI_PIXEL_FORMAT_RGB_101010_30BPP) instead of 27 for 30-bpp panels.
 * Off by default until verified on the device.
 */
bool panel_xml_rgb10_format;
#ifndef ACPI_DT_HOST
REGISTER_CMDLINE(panel_xml_rgb10_format){
	.key="panel_xml.rgb10_format=",.type=cmd_cb_bool,
	.target.boolean=&panel_xml_rgb10_format,.val_len=sizeof(panel_xml_rgb10_format),
};
#endif

/* InterfaceColorFormat and DSIColorFormat for the panel's bits per pixel. */
static bool panel_formats(uint32_t bpp,uint32_t*interface,uint32_t*dsi){
	switch(bpp){
		case 24:*interface=3,*dsi=36;return true;
		case 30:*interface=panel_xml_rgb10_format?38:27,*dsi=42;return true;
		default:return false;
	}
}

static uint32_t panel_traffic(const char*mode){
	if(mode&&!strcmp(mode,"non_burst_sync_event"))return 1;
	if(mode&&!strcmp(mode,"burst_mode"))return 2;
	return 0;
}

/*
 * The display driver's DSC profiles come in fours per bits per component
 * and pixel (8/12, 8/8, 10/8, 10/10): one or two encoders per interface,
 * each without or with the layer mixers split.
 */
static bool panel_dsc_profile(const void*fdt,int timing,uint32_t interfaces,uint32_t*profile){
	static const uint8_t groups[][2]={{8,12},{8,8},{10,8},{10,10}};
	uint32_t bpc=integer(fdt,timing,"qcom,mdss-dsc-bit-per-component",0),bpp=integer(fdt,timing,"qcom,mdss-dsc-bit-per-pixel",0);
	int length;
	const fdt32_t*topology=fdt_getprop(fdt,timing,"qcom,display-topology",&length);
	uint32_t mixers,encoders;
	if(!topology||length<3*(int)sizeof(*topology)||!interfaces)return false;
	mixers=fdt32_to_cpu(topology[0])/interfaces;
	encoders=fdt32_to_cpu(topology[1])/interfaces;
	if((encoders!=1&&encoders!=2)||!mixers)return false;
	for(size_t i=0;i<ARRAY_SIZE(groups);i++)if(groups[i][0]==bpc&&groups[i][1]==bpp){
		*profile=(uint32_t)i*4+(encoders-1)*2+(mixers>encoders?1:0);
		return true;
	}
	return false;
}

static int panel_tlmm_pin(const void*fdt,const uint32_t*cells,uint32_t*pin){
	int controller=cells?acpi_dt_node_by_phandle(fdt,fdt32_to_cpu(cells[0])):-1;
	if(controller<0)return -1;
	*pin=fdt32_to_cpu(cells[1]);
	return controller;
}

/* The function the display's active pin states select on the TE pin. */
static bool panel_te_function(const void*fdt,int display,int controller,uint32_t pin,uint32_t*mux){
	char name[16];
	int length,group;
	const fdt32_t*states=fdt_getprop(fdt,display,"pinctrl-0",&length);
	snprintf(name,sizeof(name),"gpio%u",(unsigned)pin);
	for(int i=0;states&&i<length/(int)sizeof(*states);i++){
		int state=acpi_dt_node_by_phandle(fdt,fdt32_to_cpu(states[i]));
		if(state<0)continue;
		fdt_for_each_subnode(group,fdt,state){
			const char*function=fdt_getprop(fdt,group,"function",NULL);
			if(function&&fdt_stringlist_search(fdt,group,"pins",name)>=0)
				return acpi_pin_function_mux(fdt,controller,function,pin,mux);
		}
	}
	return false;
}

typedef struct panel_supply{
	uint32_t type;
	uint32_t on_delay;
	uint32_t off_delay;
}panel_supply;

/*
 * The panel's supply entries in order: rails named VDDI, VDDD or VCI by
 * kind, and those a fixed regulator switches with a GPIO as the next
 * DisplayOtherGpio. False when a reference on the way is malformed.
 */
static bool panel_supplies(panel_buffer*buffer,const void*fdt,int panel,int display,const char*list,panel_supply*supplies,size_t*found){
	int length,entries,entry;
	const fdt32_t*reference=fdt_getprop(fdt,panel,list,&length);
	size_t count=0,gpios=0;
	*found=0;
	if(!reference)return true;
	entries=length==(int)sizeof(*reference)?acpi_dt_node_by_phandle(fdt,fdt32_to_cpu(*reference)):-1;
	if(entries<0){
		acpi_dt_warn("%s %s names no node",fdt_get_name(fdt,panel,NULL),list);
		return false;
	}
	fdt_for_each_subnode(entry,fdt,entries){
		char property[48];
		const char*name=fdt_getprop(fdt,entry,"qcom,supply-name",NULL);
		const uint32_t*phandle,*gpio;
		panel_supply*supply=supplies+count;
		int regulator;
		if(!name||count>=PANEL_MAX_SUPPLIES)continue;
		supply->on_delay=integer(fdt,entry,"qcom,supply-post-on-sleep",0);
		supply->off_delay=integer(fdt,entry,"qcom,supply-post-off-sleep",0);
		if(!strncmp(name,"vddi",4))supply->type=PANEL_POWER_VDDI;
		else if(!strncmp(name,"vddd",4))supply->type=PANEL_POWER_VDDD;
		else if(!strncmp(name,"vci",3))supply->type=PANEL_POWER_VCI;
		else{
			snprintf(property,sizeof(property),"%s-supply",name);
			phandle=fdt_getprop(fdt,display,property,&length);
			if(phandle&&length!=(int)sizeof(*phandle)){
				acpi_dt_warn("%s %s is not one phandle",fdt_get_name(fdt,display,NULL),property);
				return false;
			}
			regulator=phandle?acpi_dt_node_by_phandle(fdt,fdt32_to_cpu(*phandle)):-1;
			gpio=regulator>=0&&acpi_dt_is_compatible(fdt,regulator,"regulator-fixed")?acpi_dt_gpio_cells(fdt,regulator,"gpio",NULL):NULL;
			if(!gpio)continue;
			panel_put(buffer,"<DisplayOtherGpio%u>%u</DisplayOtherGpio%u>\n",(unsigned)gpios+1,fdt32_to_cpu(gpio[1]),(unsigned)gpios+1);
			supply->type=PANEL_POWER_OTHER_GPIO1+(uint32_t)gpios++;
		}
		count++;
	}
	*found=count;
	return true;
}

/*
 * The reset sequence is level and milliseconds pairs; the last three give
 * the level before the final assert, the assert and the release.
 */
static void panel_reset_info(panel_buffer*buffer,const void*fdt,int panel){
	int length;
	const fdt32_t*sequence=fdt_getprop(fdt,panel,"qcom,mdss-dsi-reset-sequence",&length);
	size_t pairs=sequence&&length>0?(size_t)length/(2*sizeof(*sequence)):0;
	uint32_t assert_level,assert_ms,pre_ms,post_ms;
	if(pairs<2)return;
	assert_level=fdt32_to_cpu(sequence[2*pairs-4]);
	assert_ms=fdt32_to_cpu(sequence[2*pairs-3]);
	post_ms=fdt32_to_cpu(sequence[2*pairs-1]);
	pre_ms=pairs>=3?fdt32_to_cpu(sequence[2*pairs-5]):0;
	if(fdt32_to_cpu(sequence[2*pairs-2])==assert_level){
		acpi_dt_warn("%s reset sequence does not end with a release",fdt_get_name(fdt,panel,NULL));
		return;
	}
	panel_put(buffer,"<DisplayResetInfo>%u %u %u %u 0</DisplayResetInfo>\n",assert_level,assert_ms*1000,pre_ms*1000,post_ms*1000);
}

/*
 * panel_xml.reset_line=0 keeps the reset GPIO out of the display device, for a
 * driver that would pulse a lit panel without initializing it again.
 */
static bool panel_xml_reset_line=true;
#ifndef ACPI_DT_HOST
REGISTER_CMDLINE(panel_xml_reset_line){
	.key="panel_xml.reset_line=",.type=cmd_cb_bool,
	.target.boolean=&panel_xml_reset_line,.val_len=sizeof(panel_xml_reset_line),
};
#endif

/* A display connection needs both a published GPIO controller and a
 * pulse the consumer can represent. Keep this separate from the legacy
 * GPIO number and power-off sequence, which need no pulse description. */
static void panel_reset_connection(panel_buffer*buffer,const void*fdt,int panel,int controller,
				   uint32_t pin,const acpi_namespace*ns,acpi_panel_reset*line){
	int length;
	const fdt32_t*sequence=fdt_getprop(fdt,panel,"qcom,mdss-dsi-reset-sequence",&length);
	if(!panel_xml_reset_line||!ns||!line||pin>UINT16_MAX||!has(fdt,controller,"gpio-controller")||
	   integer(fdt,controller,"#gpio-cells",0)!=2||!acpi_dt_is_enabled(fdt,controller))return;
	if(!sequence||(length!=6*(int)sizeof(*sequence)&&length!=8*(int)sizeof(*sequence)))return;
	size_t pairs=(size_t)length/(2*sizeof(*sequence));
	for(size_t i=0;i<pairs;i++){
		/* The consumer reconstructs alternating levels from a single polarity.
		 * A repeated level would introduce an edge that the DT never requested. */
		if(i&&sequence[2*i-2]==sequence[2*i])return;
		if(fdt32_to_cpu(sequence[2*i])>1||fdt32_to_cpu(sequence[2*i+1])>UINT16_MAX)return;
	}
	/* Downstream reset levels are physical. Zero initial delay denotes
	 * a three-step sequence with no leading assertion. */
	uint32_t initial=pairs==4?fdt32_to_cpu(sequence[1]):0;
	uint32_t pre=fdt32_to_cpu(sequence[2*pairs-5]);
	uint32_t level=fdt32_to_cpu(sequence[2*pairs-4]);
	uint32_t width=fdt32_to_cpu(sequence[2*pairs-3]);
	uint32_t post=fdt32_to_cpu(sequence[2*pairs-1]);
	if(!width||(pairs==4&&!initial))return;
	line->path=acpi_namespace_lookup(ns,controller);
	if(!line->path)return;
	line->pin=(uint16_t)pin;
	snprintf(line->name,sizeof(line->name),"PANEL_RESET_%u",(unsigned)pin);
	/* Keep the standard four fields, including pulse width in microseconds. */
	panel_put(buffer,"<Display1Reset1Info>%s,%u,%u,%u</Display1Reset1Info>\n",
		line->name,level,width*1000,has(fdt,panel,"qcom,platform-reset-gpio-always-on")?0U:1U);
	panel_put(buffer,"<Display1Reset1DelaysMs>%u,%u,%u</Display1Reset1DelaysMs>\n",initial,pre,post);
}

/* A tear-check number named by the timing or else by the panel. */
static bool tear_check_value(const void*fdt,int panel,int timing,const char*name,uint32_t*value){
	uint64_t raw;
	if(acpi_dt_get_integer(fdt,timing,name,&raw)&&acpi_dt_get_integer(fdt,panel,name,&raw))return false;
	if(raw>UINT32_MAX){
		acpi_dt_info("%s %s does not fit 32 bits; left out",fdt_get_name(fdt,panel,NULL),name);
		return false;
	}
	*value=(uint32_t)raw;
	return true;
}

/*
 * Tear check of a command-mode panel: on when the panel enables it and has
 * no tear-check disable, fed by the TE pin when it uses hardware vsync.
 * Only the tear-check numbers the tree names are written: the display driver
 * derives the others from the timing. The start threshold is given as the
 * divisor of the active height that yields it. The TE mode, the TE-on DCS
 * insertion and the command triggers have no tag of their own.
 */
static void panel_tear_check(panel_buffer*buffer,const void*fdt,int panel,int display,const panel_timing*timing){
	bool check=has(fdt,panel,"qcom,mdss-dsi-te-check-enable")&&!has(fdt,panel,"qcom,mdss-tear-check-disable");
	uint32_t value,source=display>=0?integer(fdt,display,"qcom,panel-te-source",0):0;
	panel_put(buffer," <DSITECheckEnable>%s</DSITECheckEnable>\n",boolean(check));
	panel_put(buffer," <DSITEUsingDedicatedTEPin>%s</DSITEUsingDedicatedTEPin>\n",
		boolean(has(fdt,panel,"qcom,mdss-dsi-te-using-te-pin")));
	/* Zero, the first vsync input, is what the display driver assumes. */
	if(source)panel_put(buffer," <DSITEvSyncSelect>%u</DSITEvSyncSelect>\n",source);
	if(tear_check_value(fdt,panel,timing->node,"qcom,mdss-tear-check-start-pos",&value))
		panel_put(buffer," <DSITEvSyncStartPos>%u</DSITEvSyncStartPos>\n",value);
	if(tear_check_value(fdt,panel,timing->node,"qcom,mdss-tear-check-sync-threshold-continue",&value))
		panel_put(buffer," <DSITEvSyncContinueLines>%u</DSITEvSyncContinueLines>\n",value);
	if(tear_check_value(fdt,panel,timing->node,"qcom,mdss-tear-check-sync-threshold-start",&value)){
		if(value&&value<=timing->height)
			panel_put(buffer," <DSITEvSyncStartLineDivisor>%u</DSITEvSyncStartLineDivisor>\n",timing->height/value);
		else acpi_dt_info("%s tear-check start threshold %u is not within the %u active lines; left out",
			fdt_get_name(fdt,panel,NULL),value,timing->height);
	}
	if(tear_check_value(fdt,panel,timing->node,"qcom,mdss-tear-check-rd-ptr-trigger-intr",&value))
		panel_put(buffer," <DSITEvSyncRdPtrIrqLine>%u</DSITEvSyncRdPtrIrqLine>\n",value);
	if(tear_check_value(fdt,panel,timing->node,"qcom,mdss-tear-check-sync-init-val",&value))
		panel_put(buffer," <DSITEvSyncInitVal>%u</DSITEvSyncInitVal>\n",value);
}

/* A brightness level is one cell, as the DSI driver reads it. An absent one leaves the value. */
static bool brightness_level(const void*fdt,int panel,const char*name,uint32_t*value){
	int r=acpi_dt_described_number(fdt,panel,name,value);
	return !r||r==ENOENT;
}

/*
 * The range and form of the DCS brightness command. Without them the display
 * driver writes one byte. It sends a two-byte level high byte first, so a
 * panel that takes the low byte first can only have one of a single byte.
 * Levels above the vendor's normal maximum need commands of their own.
 */
static void panel_dcs_backlight(panel_buffer*buffer,const void*fdt,int panel){
	uint32_t max=0,normal=0,min=0;
	const char*state=fdt_getprop(fdt,panel,"qcom,bl-dsc-cmd-state",NULL);
	bool wide=has(fdt,panel,"qcom,mdss-dsi-bl-inverted-dbv")||has(fdt,panel,"qcom,mdss-dsi-bl-dcs-type-ss");
	bool read=brightness_level(fdt,panel,"qcom,mdss-dsi-bl-max-level",&max)&&
		brightness_level(fdt,panel,"qcom,mdss-dsi-bl-min-level",&min)&&
		brightness_level(fdt,panel,"mi,max-brightness-normal",&normal);
	if(!has(fdt,panel,"qcom,mdss-dsi-bl-max-level"))return;
	if(normal&&normal<max)max=normal;
	if(!read||!max||min>max||max>(wide?UINT16_MAX:UINT8_MAX)){
		acpi_dt_info("%s brightness range does not fit the display driver's command; left out",fdt_get_name(fdt,panel,NULL));
		return;
	}
	panel_put(buffer," <BacklightDcsBytes>%u</BacklightDcsBytes>\n",wide?2U:1U);
	panel_put(buffer," <BacklightDcsMin>%u</BacklightDcsMin>\n",(unsigned)min);
	panel_put(buffer," <BacklightDcsMax>%u</BacklightDcsMax>\n",(unsigned)max);
	panel_put(buffer," <BacklightDcsHighSpeed>%s</BacklightDcsHighSpeed>\n",boolean(!state||strcmp(state,"dsi_lp_mode")));
}

static void panel_backlight(panel_buffer*buffer,const void*fdt,int panel,const char*property){
	const char*control=fdt_getprop(fdt,panel,property,NULL);
	uint32_t type;
	if(!control)return;
	if(!strcmp(control,"bl_ctrl_external"))type=PANEL_BACKLIGHT_EXTERNAL;
	else if(!strcmp(control,"bl_ctrl_dcs"))type=PANEL_BACKLIGHT_DSI;
	else{
		acpi_dt_info("%s backlight control %s has no driver type; left out",fdt_get_name(fdt,panel,NULL),control);
		return;
	}
	panel_put(buffer,"<Group id='Backlight Configuration'>\n <BacklightType>%u</BacklightType>\n",(unsigned)type);
	if(type==PANEL_BACKLIGHT_DSI)panel_dcs_backlight(buffer,fdt,panel);
	panel_put(buffer," <LowBatteryClearScreen>True</LowBatteryClearScreen>\n <SetAfterRenderLogo>True</SetAfterRenderLogo>\n</Group>\n");
}

/*
 * panel_xml.edid_video_input=<0..255>: when non-zero, emit EDIDVersion=1,
 * EDIDRevision=4 and VideoInputDefinition=<value> in EDID Configuration.
 * Off (0) by default until verified on the device.
 */
uint32_t panel_xml_edid_video_input;
#ifndef ACPI_DT_HOST
REGISTER_CMDLINE(panel_xml_edid_video_input){
	.key="panel_xml.edid_video_input=",.type=cmd_cb_unsigned,
	.target.uint32=&panel_xml_edid_video_input,
	.val_len=sizeof(panel_xml_edid_video_input),
	.min.uint32=0,.max.uint32=255,
};
#endif

/*
 * panel_xml.chromaticity=1 emits optional per-panel EDID chromaticity bytes
 * (25..34) and InterfaceWideGamut from a panel description. Off by default so
 * single-unit factory measurements are never applied to other units.
 */
bool panel_xml_chromaticity;
#ifndef ACPI_DT_HOST
REGISTER_CMDLINE(panel_xml_chromaticity){
	.key="panel_xml.chromaticity=",.type=cmd_cb_bool,
	.target.boolean=&panel_xml_chromaticity,.val_len=sizeof(panel_xml_chromaticity),
};
#endif

static bool panel_write(panel_buffer*buffer,const void*fdt,int panel,int display,const panel_binding*binding,
			const acpi_namespace*ns,acpi_panel_reset*line){
	panel_timing timings[PANEL_MAX_TIMINGS];
	panel_rate rates[PANEL_MAX_RATES];
	panel_supply supplies[PANEL_MAX_SUPPLIES];
	const panel_timing*timing;
	const char*name=fdt_getprop(fdt,panel,"qcom,mdss-dsi-panel-name",NULL),*type=fdt_getprop(fdt,panel,"qcom,mdss-dsi-panel-type",NULL);
	const char*compression;
	const uint8_t*phy;
	const fdt32_t*controllers,*cells;
	uint32_t interface,dsi_format,profile,lanes=0,broadcast=0,pin,mux,interfaces;
	size_t timing_count=panel_timings(fdt,panel,timings),rate_count,supply_count=0;
	int length,controller;
	bool video=type&&!strcmp(type,"dsi_video_mode"),dsc,reset=false,te=false;
	if(!timing_count||!name){
		acpi_dt_warn("%s has no timings or name",fdt_get_name(fdt,panel,NULL));
		return false;
	}
	if(!panel_formats(integer(fdt,panel,"qcom,mdss-dsi-bpp",0),&interface,&dsi_format)){
		acpi_dt_warn("%s has a pixel depth the driver has no format for",fdt_get_name(fdt,panel,NULL));
		return false;
	}
	if(!(interfaces=panel_controllers(fdt,panel,display,binding->controllers,&controllers))){
		acpi_dt_warn("%s %s names no usable DSI controllers",fdt_get_name(fdt,panel,NULL),binding->controllers);
		return false;
	}
	timing=timings;
	dsc=(compression=fdt_getprop(fdt,timing->node,"qcom,compression-mode",NULL))&&!strcmp(compression,"dsc");
	if(dsc&&!panel_dsc_profile(fdt,timing->node,interfaces,&profile)){
		acpi_dt_warn("%s compresses in a way no DSC profile covers",fdt_get_name(fdt,panel,NULL));
		return false;
	}
	for(unsigned lane=0;lane<4;lane++){
		char property[32];
		snprintf(property,sizeof(property),"qcom,mdss-dsi-lane-%u-state",lane);
		if(has(fdt,panel,property))lanes++;
	}
	panel_put(buffer,"<?xml version=\"1.0\" encoding=\"utf-8\"?>\n");
	panel_put(buffer,"<PanelDescription>%s</PanelDescription>\n",name);
	qcom_panel_chromaticity chroma=panel_xml_chromaticity
		?qcom_panel_chromaticity_get(fdt,panel)
		:(qcom_panel_chromaticity){0};
	/* Range-checked at full width: a 64-bit cell must not wrap into range. */
	uint64_t size_w=0,size_h=0;
	bool has_size=acpi_dt_panel_size(fdt,panel,&size_w,&size_h)&&size_w<=4095U&&size_h<=4095U;
	if(has_size||chroma.valid||panel_xml_edid_video_input){
		panel_put(buffer,"<Group id=\"EDID Configuration\">\n");
		if(panel_xml_edid_video_input){
			panel_put(buffer," <EDIDVersion>1</EDIDVersion>\n");
			panel_put(buffer," <EDIDRevision>4</EDIDRevision>\n");
			panel_put(buffer," <VideoInputDefinition>%u</VideoInputDefinition>\n",
				(unsigned)panel_xml_edid_video_input);
		}
		if(has_size){
			uint32_t phys_w=(uint32_t)size_w,phys_h=(uint32_t)size_h;
			uint32_t w_cm=MIN((phys_w+5U)/10U,255U);
			uint32_t h_cm=MIN((phys_h+5U)/10U,255U);
			panel_put(buffer," <HorizontalScreenSize>%u</HorizontalScreenSize>\n",w_cm?:1U);
			panel_put(buffer," <VerticalScreenSize>%u</VerticalScreenSize>\n",h_cm?:1U);
			panel_put(buffer," <HorizontalScreenSizeMM>%u</HorizontalScreenSizeMM>\n",phys_w&0xffU);
			panel_put(buffer," <VerticalScreenSizeMM>%u</VerticalScreenSizeMM>\n",phys_h&0xffU);
			panel_put(buffer," <HorizontalVerticalScreenSizeMM>%u</HorizontalVerticalScreenSizeMM>\n",
				((phys_w>>4)&0xf0U)|((phys_h>>8)&0x0fU));
		}
		if(chroma.valid){
			static const char*const tags[10]={
				"Red.GreenBits","Blue.WhiteBits",
				"RedX","RedY","GreenX","GreenY","BlueX","BlueY","WhiteX","WhiteY",
			};
			for(size_t i=0;i<ARRAY_SIZE(tags);i++)
				panel_put(buffer," <%s>%u</%s>\n",tags[i],(unsigned)chroma.bytes[i],tags[i]);
		}
		panel_put(buffer,"</Group>\n");
	}
	panel_put(buffer,"<Group id=\"Active Timing\">\n");
	panel_put(buffer," <HorizontalActive>%u</HorizontalActive>\n",timing->width*interfaces);
	panel_put(buffer," <HorizontalFrontPorch>%u</HorizontalFrontPorch>\n",timing->hfp);
	panel_put(buffer," <HorizontalBackPorch>%u</HorizontalBackPorch>\n",timing->hbp);
	panel_put(buffer," <HorizontalSyncPulse>%u</HorizontalSyncPulse>\n",timing->hsw);
	panel_put(buffer," <HorizontalSyncSkew>%u</HorizontalSyncSkew>\n",timing->hskew);
	panel_put(buffer," <HorizontalLeftBorder>%u</HorizontalLeftBorder>\n",integer(fdt,timing->node,"qcom,mdss-dsi-h-left-border",0));
	panel_put(buffer," <HorizontalRightBorder>%u</HorizontalRightBorder>\n",integer(fdt,timing->node,"qcom,mdss-dsi-h-right-border",0));
	panel_put(buffer," <VerticalActive>%u</VerticalActive>\n",timing->height);
	panel_put(buffer," <VerticalFrontPorch>%u</VerticalFrontPorch>\n",timing->vfp);
	panel_put(buffer," <VerticalBackPorch>%u</VerticalBackPorch>\n",timing->vbp);
	panel_put(buffer," <VerticalSyncPulse>%u</VerticalSyncPulse>\n",timing->vsw);
	panel_put(buffer," <VerticalSyncSkew>0</VerticalSyncSkew>\n");
	panel_put(buffer," <VerticalTopBorder>%u</VerticalTopBorder>\n",integer(fdt,timing->node,"qcom,mdss-dsi-v-top-border",0));
	panel_put(buffer," <VerticalBottomBorder>%u</VerticalBottomBorder>\n",integer(fdt,timing->node,"qcom,mdss-dsi-v-bottom-border",0));
	panel_put(buffer," <InvertDataPolarity>False</InvertDataPolarity>\n");
	panel_put(buffer," <InvertVsyncPolairty>False</InvertVsyncPolairty>\n");
	panel_put(buffer," <InvertHsyncPolarity>False</InvertHsyncPolarity>\n");
	panel_put(buffer," <BorderColor>0x%X</BorderColor>\n",integer(fdt,panel,"qcom,mdss-dsi-border-color",0));
	panel_put(buffer,"</Group>\n");
	panel_put(buffer,"<Group id=\"Display Interface\">\n");
	panel_put(buffer," <InterfaceType>%u</InterfaceType>\n",video?PANEL_INTERFACE_DSI_VIDEO:PANEL_INTERFACE_DSI_COMMAND);
	panel_put(buffer," <InterfaceColorFormat>%u</InterfaceColorFormat>\n",interface);
	if(chroma.valid&&chroma.wide_gamut)
		panel_put(buffer," <InterfaceWideGamut>True</InterfaceWideGamut>\n");
	panel_put(buffer,"</Group>\n");
	panel_put(buffer,"<Group id=\"DSI Interface\">\n");
	panel_put(buffer," <DSIChannelId>%u</DSIChannelId>\n",video?PANEL_DSI_CHANNEL_VIDEO:PANEL_DSI_CHANNEL_COMMAND);
	panel_put(buffer," <DSIVirtualId>%u</DSIVirtualId>\n",integer(fdt,panel,"qcom,mdss-dsi-virtual-channel-id",0));
	panel_put(buffer," <DSIColorFormat>%u</DSIColorFormat>\n",dsi_format);
	panel_put(buffer," <DSITrafficMode>%u</DSITrafficMode>\n",panel_traffic(fdt_getprop(fdt,panel,"qcom,mdss-dsi-traffic-mode",NULL)));
	panel_put(buffer," <DSILanes>%u</DSILanes>\n",lanes);
	if(dsc){
		uint32_t version=integer(fdt,timing->node,"qcom,mdss-dsc-version",0x11);
		uint32_t slice=integer(fdt,timing->node,"qcom,mdss-dsc-slice-width",0);
		qcom_panel_dsc_rc overrides=qcom_panel_dsc_overrides(fdt,panel);
		panel_put(buffer," <DSIDSCEnable>True</DSIDSCEnable>\n");
		panel_put(buffer," <DSIDSCMajorVersion>%u</DSIDSCMajorVersion>\n",version>>4);
		panel_put(buffer," <DSIDSCMinorVersion>%u</DSIDSCMinorVersion>\n",version&0xf);
		panel_put(buffer," <DSIDSCScrVersion>%u</DSIDSCScrVersion>\n",integer(fdt,timing->node,"qcom,mdss-dsc-scr-version",0));
		panel_put(buffer," <DSIDSCProfileID>0x%X</DSIDSCProfileID>\n",profile);
		panel_put(buffer," <DSIDSCSliceWidth>%u</DSIDSCSliceWidth>\n",slice);
		panel_put(buffer," <DSIDSCSliceHeight>%u</DSIDSCSliceHeight>\n",integer(fdt,timing->node,"qcom,mdss-dsc-slice-height",0));
		if(overrides.first_line_bpg_offset)
			panel_put(buffer," <DSIDSCFirstLineBpgOffset>%u</DSIDSCFirstLineBpgOffset>\n",overrides.first_line_bpg_offset);
		if(overrides.range_max_qp0)
			panel_put(buffer," <DSIDSCRangeMaxQp0>%u</DSIDSCRangeMaxQp0>\n",overrides.range_max_qp0);
		panel_put(buffer," <DSIBitClockFrequency>%u</DSIBitClockFrequency>\n",integer(fdt,timing->node,"qcom,mdss-dsi-panel-clockrate",0));
		if(slice)panel_put(buffer," <DSIDSCSlicePerPacket>%u</DSIDSCSlicePerPacket>\n",integer(fdt,timing->node,"qcom,mdss-dsc-slice-per-pkt",timing->width/slice));
	}else panel_put(buffer," <DSIBitClockFrequency>%u</DSIBitClockFrequency>\n",integer(fdt,timing->node,"qcom,mdss-dsi-panel-clockrate",0));
	panel_put(buffer," <DSIHsaHseAfterVsVe>%s</DSIHsaHseAfterVsVe>\n",boolean(has(fdt,panel,"qcom,mdss-dsi-h-sync-pulse")));
	panel_put(buffer," <DSILowPowerModeInHFP>%s</DSILowPowerModeInHFP>\n",boolean(has(fdt,panel,"qcom,mdss-dsi-hfp-power-mode")));
	panel_put(buffer," <DSILowPowerModeInHBP>%s</DSILowPowerModeInHBP>\n",boolean(has(fdt,panel,"qcom,mdss-dsi-hbp-power-mode")));
	panel_put(buffer," <DSILowPowerModeInHSA>%s</DSILowPowerModeInHSA>\n",boolean(has(fdt,panel,"qcom,mdss-dsi-hsa-power-mode")));
	panel_put(buffer," <DSILowPowerModeInBLLPEOF>%s</DSILowPowerModeInBLLPEOF>\n",boolean(has(fdt,panel,"qcom,mdss-dsi-bllp-eof-power-mode")));
	panel_put(buffer," <DSILowPowerModeInBLLP>%s</DSILowPowerModeInBLLP>\n",boolean(has(fdt,panel,"qcom,mdss-dsi-bllp-power-mode")));
	panel_put(buffer," <DSIRefreshRate>0x%X</DSIRefreshRate>\n",timing->rate<<16);
	if((rate_count=panel_rates(fdt,panel,timings,timing_count,rates))>1){
		panel_put(buffer," <DSIDynamicBlankingRefreshRateList>");
		for(size_t i=0;i<rate_count;i++)panel_put(buffer,"%s0x%X",i?" ":"",rates[i].rate<<16);
		panel_put(buffer,"</DSIDynamicBlankingRefreshRateList>\n <DSIDynamicVFrontPorchList>");
		for(size_t i=0;i<rate_count;i++)panel_put(buffer,"%s%u",i?" ":"",rates[i].vfp);
		panel_put(buffer,"</DSIDynamicVFrontPorchList>\n <DSIDynamicVBackPorchList>");
		for(size_t i=0;i<rate_count;i++)panel_put(buffer,"%s%u",i?" ":"",rates[i].vbp);
		panel_put(buffer,"</DSIDynamicVBackPorchList>\n <DSIDynamicVSyncPulseList>");
		for(size_t i=0;i<rate_count;i++)panel_put(buffer,"%s%u",i?" ":"",rates[i].timing->vsw);
		panel_put(buffer,"</DSIDynamicVSyncPulseList>\n <DSIDynamicHFrontPorchList>");
		for(size_t i=0;i<rate_count;i++)panel_put(buffer,"%s%u",i?" ":"",rates[i].hfp);
		panel_put(buffer,"</DSIDynamicHFrontPorchList>\n <DSIDynamicHBackPorchList>");
		for(size_t i=0;i<rate_count;i++)panel_put(buffer,"%s%u",i?" ":"",rates[i].timing->hbp);
		panel_put(buffer,"</DSIDynamicHBackPorchList>\n <DSIDynamicHSyncPulseList>");
		for(size_t i=0;i<rate_count;i++)panel_put(buffer,"%s%u",i?" ":"",rates[i].timing->hsw);
		panel_put(buffer,"</DSIDynamicHSyncPulseList>\n");
	}
	panel_put(buffer," <DSIAVRSupported>%s</DSIAVRSupported>\n",boolean(has(fdt,panel,"qcom,mdss-dsi-pan-enable-dynamic-fps")));
	panel_put(buffer," <DSIPhyDCDCMode>True</DSIPhyDCDCMode>\n");
	panel_put(buffer," <DSILP11AtInit>%s</DSILP11AtInit>\n",boolean(has(fdt,panel,"qcom,mdss-dsi-lp11-init")));
	if(!video)panel_tear_check(buffer,fdt,panel,display,timing);
	/* The display driver takes a lone panel to be on controller 0. */
	if(controllers&&interfaces==1&&controllers[0])
		panel_put(buffer," <DSIControllerMapping>\n  %02X\n </DSIControllerMapping>\n",fdt32_to_cpu(controllers[0]));
	else if(controllers&&interfaces>1){
		panel_put(buffer," <DSIControllerMapping>\n ");
		for(uint32_t i=0;i<interfaces;i++){
			panel_put(buffer," %02X",fdt32_to_cpu(controllers[i]));
			broadcast|=1U<<fdt32_to_cpu(controllers[i]);
		}
		panel_put(buffer,"\n </DSIControllerMapping>\n");
		if(!has(fdt,panel,"qcom,mdss-dsi-panel-broadcast-mode"))broadcast=0;
	}
	phy=fdt_getprop(fdt,timing->node,"qcom,mdss-dsi-panel-phy-timings",&length);
	if(phy&&length==PANEL_PHY_TIMINGS){
		static const char*const names[]={
			"CLKZero","CLKPrepare","CLKTrail","HSExit","HSZero","HSPrepare","HSTrail",
			"HSRequest","TAGo","TAGet","TASure","CLKPre","CLKPost",
		};
		for(size_t i=0;i<ARRAY_SIZE(names);i++)
			panel_put(buffer," <DSITiming%sOverride>True</DSITiming%sOverride>\n <DSITiming%sValue>0x%02X</DSITiming%sValue>\n",
				names[i],names[i],names[i],phy[i+1],names[i]);
	}
	panel_put(buffer,"</Group>\n");
	/* The display driver has no step after the panel is on; the last commands,
	 * display-on among them on some panels, end the initialization. */
	if(!put_sequence(buffer,fdt,timing->node,"qcom,mdss-dsi-on-command","qcom,mdss-dsi-post-panel-on-command",
		"DSIInitSequence",broadcast))
		acpi_dt_warn("%s has no on command",fdt_get_name(fdt,panel,NULL));
	put_sequence(buffer,fdt,timing->node,"qcom,mdss-dsi-off-command",NULL,"DSITermSequence",broadcast);
	for(size_t i=0;i<timing_count;i++){
		char tag[32];
		snprintf(tag,sizeof(tag),"DSIModeSwitchCommand%u",(unsigned)i);
		put_sequence(buffer,fdt,timings[i].node,"qcom,mdss-dsi-timing-switch-video-command",NULL,tag,0);
	}
	if(!video)panel_rate_commands(buffer,fdt,timing,rates,rate_count,broadcast);
	cells=fdt_getprop(fdt,panel,"mi,mdss-dsi-panel-build-id-read-command",&length);
	if(cells&&length>PANEL_PACKET_HEADER)panel_put(buffer,"<PanelBuildIDAddr>0x%02X</PanelBuildIDAddr>\n",((const uint8_t*)cells)[PANEL_PACKET_HEADER]);
	/* Both consumers must drive the same pin. Only fall back to the generic
	 * binding when the downstream property is absent, never when malformed. */
	cells=acpi_dt_gpio_cells(fdt,panel,has(fdt,panel,binding->reset)?binding->reset:"reset-gpios",NULL);
	if(cells&&(controller=panel_tlmm_pin(fdt,cells,&pin))>=0){
		panel_put(buffer,"<DisplayResetGpio>%u</DisplayResetGpio>\n",(unsigned)pin);
		panel_reset_info(buffer,fdt,panel);
		panel_reset_connection(buffer,fdt,panel,controller,pin,ns,line);
		reset=true;
	}
	if(display>=0&&(cells=acpi_dt_gpio_cells(fdt,display,"qcom,platform-te-gpio",NULL))&&(controller=panel_tlmm_pin(fdt,cells,&pin))>=0){
		panel_put(buffer,"<DisplayTEGpio>%u</DisplayTEGpio>\n",(unsigned)pin);
		if(panel_te_function(fdt,display,controller,pin,&mux))panel_put(buffer,"<DisplayTEFuncSel>%u</DisplayTEFuncSel>\n",(unsigned)mux);
		te=true;
	}
	/* Downstream selects the TE pin before the rails come up and drives reset low before they go down. */
	if(display>=0&&!panel_supplies(buffer,fdt,panel,display,binding->supplies,supplies,&supply_count))return false;
	if(supply_count){
		panel_put(buffer,"<PowerOnSequence>\n");
		if(te)panel_put(buffer," %X 1 0\n",PANEL_POWER_TE);
		for(size_t i=0;i<supply_count;i++)panel_put(buffer," %X 1 %X\n",supplies[i].type,supplies[i].on_delay);
		panel_put(buffer,"</PowerOnSequence>\n<PowerOffSequence>\n");
		if(reset)panel_put(buffer," %X 0 0\n",PANEL_POWER_RESET);
		if(te)panel_put(buffer," %X 0 0\n",PANEL_POWER_TE);
		for(size_t i=supply_count;i>0;i--)panel_put(buffer," %X 0 %X\n",supplies[i-1].type,supplies[i-1].off_delay);
		panel_put(buffer,"</PowerOffSequence>\n");
	}
	panel_backlight(buffer,fdt,panel,binding->backlight);
	return !buffer->failed;
}

/* The XML of the panel on one display, NULL when there is none or it cannot be described. */
char*acpi_panel_rom(const void*fdt,acpi_panel_display index,size_t*length,const acpi_namespace*ns,acpi_panel_reset*line){
	panel_buffer buffer={0};
	int display=panel_display(fdt,&panel_bindings[index]),panel=panel_find(fdt,index,display);
	if(line)*line=(acpi_panel_reset){0};
	if(panel<0)return NULL;
	if(!panel_write(&buffer,fdt,panel,display,&panel_bindings[index],ns,line)){
		if(line)line->path=NULL;
		free(buffer.data);
		return NULL;
	}
	acpi_dt_info("%s described in %zu bytes",fdt_get_name(fdt,panel,NULL),buffer.length);
	*length=buffer.length;
	return buffer.data;
}

char*acpi_panel_xml(const void*fdt,size_t*length){
	return acpi_panel_rom(fdt,ACPI_PANEL_PRIMARY,length,NULL,NULL);
}

/* The vote's name for an RPMh resource: ldob4 is LDO4_B. */
static bool panel_rail_name(const char*resource,int length,acpi_panel_rail*rail){
	unsigned long number;
	char*end;
	if(length<6||resource[length-1])return false;
	if(resource[3]<'a'||resource[3]>'z'||resource[4]<'1'||resource[4]>'9')return false;
	number=strtoul(resource+4,&end,10);
	if(*end||number>99)return false;
	snprintf(rail->name,sizeof(rail->name),"LDO%u_%c",(unsigned)number,resource[3]-'a'+'A');
	return true;
}

/* The number RPMh takes for a downstream initial mode; zero when it is not known. */
static uint32_t panel_rail_mode(const void*fdt,int resource,int regulator){
	const char*type=fdt_getprop(fdt,resource,"qcom,regulator-type",NULL);
	if(!type||strcmp(type,"pmic5-ldo"))return 0;
	switch(integer(fdt,regulator,"qcom,init-mode",0)){
		case 2:return 5;
		case 4:return 7;
		default:return 0;
	}
}

/* The voltage a regulator starts at; zero when it has none, or one outside its own limits. */
static uint32_t panel_rail_microvolt(const void*fdt,int regulator){
	uint64_t least=0,most=UINT32_MAX,value;
	int low=acpi_dt_get_integer(fdt,regulator,"regulator-min-microvolt",&least);
	int high=acpi_dt_get_integer(fdt,regulator,"regulator-max-microvolt",&most);
	int start=acpi_dt_get_integer(fdt,regulator,"qcom,init-voltage",&value);
	if((low&&low!=ENOENT)||(high&&high!=ENOENT)||(start&&start!=ENOENT))return 0;
	if(start)value=least;
	return value>=least&&value<=most&&value<=UINT32_MAX?(uint32_t)value:0;
}

/* A supply that is off for this board, or that is no LDO of RPMh, has no such vote. */
static size_t panel_add_rail(const void*fdt,int display,const char*property,acpi_panel_rail*rails,size_t count){
	acpi_panel_rail rail;
	int length,regulator,resource;
	const fdt32_t*phandle=fdt_getprop(fdt,display,property,&length);
	const char*name;
	if(!phandle)return count;
	regulator=length==(int)sizeof(*phandle)?acpi_dt_node_by_phandle(fdt,fdt32_to_cpu(*phandle)):-1;
	if(regulator<0||(resource=acpi_dt_parent(fdt,regulator))<0){
		acpi_dt_warn("%s %s names no regulator",fdt_get_name(fdt,display,NULL),property);
		return count;
	}
	if(!acpi_dt_is_enabled(fdt,regulator)||!acpi_dt_is_enabled(fdt,resource)||
	   fdt_node_check_compatible(fdt,resource,"qcom,rpmh-vrm-regulator"))return count;
	name=fdt_getprop(fdt,resource,"qcom,resource-name",&length);
	if(name&&length>=3&&memcmp(name,"ldo",3))return count;
	rail.microvolt=panel_rail_microvolt(fdt,regulator);
	rail.mode=panel_rail_mode(fdt,resource,regulator);
	if(!name||!panel_rail_name(name,length,&rail)||!rail.microvolt||!rail.mode){
		acpi_dt_warn("%s %s has no usable name, voltage or mode to vote",fdt_get_name(fdt,display,NULL),property);
		return count;
	}
	for(size_t i=0;i<count;i++)if(!strcmp(rails[i].name,rail.name))return count;
	if(count>=ACPI_PANEL_MAX_RAILS){
		acpi_dt_warn("%s is one panel rail too many",rail.name);
		return count;
	}
	rails[count]=rail;
	return count+1;
}

/*
 * The supply entries of a panel say which of its display's supplies it uses.
 * Without them nothing does, so take each supply the display names.
 */
size_t acpi_panel_rails(const void*fdt,acpi_panel_display index,acpi_panel_rail rails[ACPI_PANEL_MAX_RAILS],size_t count){
	static const char suffix[]="-supply";
	const panel_binding*binding=&panel_bindings[index];
	int display=panel_display(fdt,binding),panel=panel_find(fdt,index,display),entries,entry,property,length;
	const fdt32_t*list;
	const char*name;
	if(display<0||panel<0)return count;
	if((list=fdt_getprop(fdt,panel,binding->supplies,&length))){
		entries=length==(int)sizeof(*list)?acpi_dt_node_by_phandle(fdt,fdt32_to_cpu(*list)):-1;
		if(entries<0)return count;
		fdt_for_each_subnode(entry,fdt,entries){
			char supply[48];
			if(!(name=fdt_getprop(fdt,entry,"qcom,supply-name",NULL)))continue;
			if(snprintf(supply,sizeof(supply),"%s%s",name,suffix)<(int)sizeof(supply))
				count=panel_add_rail(fdt,display,supply,rails,count);
		}
		return count;
	}
	fdt_for_each_property_offset(property,fdt,display){
		size_t size;
		if(!fdt_getprop_by_offset(fdt,property,&name,NULL)||(size=strlen(name))<sizeof(suffix))continue;
		if(!strcmp(name+size-(sizeof(suffix)-1),suffix))count=panel_add_rail(fdt,display,name,rails,count);
	}
	return count;
}

/*
 * panel_xml.pbrt=1 publishes the primary panel's 256-entry PBRT brightness
 * table on GPU0. Off by default because qcdx 4008 already applies gamma 2.2
 * to DCS 0x51; enable only with the linear unified display driver.
 */
bool panel_xml_pbrt;
#ifndef ACPI_DT_HOST
REGISTER_CMDLINE(panel_xml_pbrt){
	.key="panel_xml.pbrt=",.type=cmd_cb_bool,
	.target.boolean=&panel_xml_pbrt,.val_len=sizeof(panel_xml_pbrt),
};
#endif

const uint8_t*acpi_panel_pbrt(const void*fdt,acpi_panel_display index,size_t*length){
	if(length)*length=0;
	if(!panel_xml_pbrt)return NULL;
	int display=panel_display(fdt,&panel_bindings[index]),panel=panel_find(fdt,index,display);
	if(panel<0)return NULL;
	return qcom_panel_pbrt(fdt,panel,length);
}
