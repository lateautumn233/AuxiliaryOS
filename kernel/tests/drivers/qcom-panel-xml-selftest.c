/* SPDX-License-Identifier: LGPL-3.0-or-later */
/* The display driver's panel XML for a command-mode DSC panel: tear check and DSC tags. */

#define TAG "qcom-panel-xml-test"
#include<defines.h>
#include"../../drivers/interaction/display/qcom/panels.h"
#include<kernel/firmware/acpi-dt.h>
#include"../../drivers/interaction/display/qcom/panel-dsc.h"
#include<kernel/tests/selftest.h>
#include<kernel/core/fdt.h>
#include<kernel/core/log.h>
#include<libfdt.h>
#include<stdio.h>
#include<stdlib.h>
#include<string.h>

#define PANEL_XML_TREE_SIZE 16384

/* The downstream TE and tear-check properties a command-mode panel may carry. */
static const char*const panel_xml_te_flags[]={
	"qcom,mdss-dsi-te-check-enable","qcom,mdss-dsi-te-using-te-pin",
};
static const char*const panel_xml_tear_numbers[]={
	"qcom,mdss-tear-check-start-pos","qcom,mdss-tear-check-sync-threshold-continue",
	"qcom,mdss-tear-check-sync-threshold-start","qcom,mdss-tear-check-rd-ptr-trigger-intr",
	"qcom,mdss-tear-check-sync-init-val",
};

extern bool panel_xml_pbrt;
extern bool panel_xml_chromaticity;

static int panel_xml_add_timing(fdt tree,const char*name,uint32_t rate){
	const fdt32_t topology[]={cpu_to_fdt32(2),cpu_to_fdt32(2),cpu_to_fdt32(1)};
	int panel=fdt_path_offset(tree,"/soc/panel"),timings,timing;
	if(panel<0)return EIO;
	if((timings=fdt_subnode_offset(tree,panel,"qcom,mdss-dsi-display-timings"))<0&&
	   (timings=fdt_add_subnode(tree,panel,"qcom,mdss-dsi-display-timings"))<0)return EIO;
	if((timing=fdt_add_subnode(tree,timings,name))<0)return EIO;
	#define SET(_name,_value) do{if(fdt_setprop_u32(tree,timing,_name,_value)<0)return EIO;}while(0)
	SET("qcom,mdss-dsi-panel-width",1280);
	SET("qcom,mdss-dsi-panel-height",2772);
	SET("qcom,mdss-dsi-h-front-porch",408);
	SET("qcom,mdss-dsi-h-back-porch",4);
	SET("qcom,mdss-dsi-h-pulse-width",2);
	SET("qcom,mdss-dsi-v-front-porch",54);
	SET("qcom,mdss-dsi-v-back-porch",10);
	SET("qcom,mdss-dsi-v-pulse-width",10);
	SET("qcom,mdss-dsi-panel-framerate",rate);
	SET("qcom,mdss-dsi-panel-clockrate",1384000000);
	SET("qcom,mdss-dsc-version",0x12);
	SET("qcom,mdss-dsc-scr-version",0);
	SET("qcom,mdss-dsc-slice-width",640);
	SET("qcom,mdss-dsc-slice-height",12);
	SET("qcom,mdss-dsc-slice-per-pkt",2);
	SET("qcom,mdss-dsc-bit-per-component",10);
	SET("qcom,mdss-dsc-bit-per-pixel",8);
	#undef SET
	if(fdt_setprop_string(tree,timing,"qcom,compression-mode","dsc")<0||
	   fdt_setprop(tree,timing,"qcom,mdss-dsc-block-prediction-enable",NULL,0)<0||
	   fdt_setprop(tree,timing,"qcom,display-topology",topology,sizeof(topology))<0)return EIO;
	return 0;
}

/* A 1280x2772 command-mode panel, DSC 1.2 at 10 bpc and 8 bpp in two 640-pixel slices. */
static int panel_xml_build(fdt tree){
	int soc,panel,chosen;
	if(fdt_create_empty_tree(tree,PANEL_XML_TREE_SIZE)<0||
	   (soc=fdt_add_subnode(tree,0,"soc"))<0||fdt_add_subnode(tree,soc,"panel")<0||
	   (chosen=fdt_add_subnode(tree,0,"chosen"))<0||
	   fdt_setprop_string(tree,chosen,"bootargs","console=ttyMSM0 msm_drm.dsi_display0=panel:config0")<0)return EIO;
	if(panel_xml_add_timing(tree,"timing@0",60)||panel_xml_add_timing(tree,"timing@1",120))return EIO;
	panel=fdt_path_offset(tree,"/soc/panel");
	if(panel<0||
	   fdt_setprop_string(tree,panel,"qcom,mdss-dsi-panel-name","command mode dsc panel")<0||
	   fdt_setprop_string(tree,panel,"qcom,mdss-dsi-panel-type","dsi_cmd_mode")<0||
	   fdt_setprop_u32(tree,panel,"qcom,mdss-dsi-bpp",30)<0||
	   fdt_setprop(tree,panel,"qcom,mdss-dsi-te-check-enable",NULL,0)<0||
	   fdt_setprop(tree,panel,"qcom,mdss-dsi-te-using-te-pin",NULL,0)<0||
	   fdt_setprop_u32(tree,panel,"qcom,mdss-dsi-te-pin-select",1)<0||
	   fdt_setprop_u32(tree,panel,"qcom,mdss-dsi-te-dcs-command",1)<0||
	   fdt_setprop_string(tree,panel,"qcom,mdss-dsi-mdp-trigger","none")<0||
	   fdt_setprop_string(tree,panel,"qcom,mdss-dsi-dma-trigger","trigger_sw")<0)return EIO;
	for(unsigned lane=0;lane<4;lane++){
		char property[32];
		snprintf(property,sizeof(property),"qcom,mdss-dsi-lane-%u-state",lane);
		if(fdt_setprop(tree,fdt_path_offset(tree,"/soc/panel"),property,NULL,0)<0)return EIO;
	}
	return 0;
}

static bool panel_xml_has(const char*xml,const char*tag){
	return xml&&strstr(xml,tag);
}

/* The tag sits in the DSI interface group. */
static bool panel_xml_in_dsi_group(const char*xml,const char*tag){
	const char*group=xml?strstr(xml,"<Group id=\"DSI Interface\">"):NULL;
	const char*end=group?strstr(group,"</Group>"):NULL,*at=group?strstr(group,tag):NULL;
	return end&&at&&at<end;
}

static int panel_xml_set_flag(fdt tree,const char*name,bool set){
	int panel=fdt_path_offset(tree,"/soc/panel"),r;
	if(panel<0)return EIO;
	if(set)return fdt_setprop(tree,panel,name,NULL,0)<0?EIO:0;
	r=fdt_delprop(tree,panel,name);
	return r<0&&r!=-FDT_ERR_NOTFOUND?EIO:0;
}

static int panel_xml_set_number(fdt tree,const char*path,const char*name,uint32_t value){
	int node=fdt_path_offset(tree,path);
	return node<0||fdt_setprop_u32(tree,node,name,value)<0?EIO:0;
}

static void panel_xml_drop(fdt tree,const char*path,const char*const*names,size_t count){
	for(size_t i=0;i<count;i++){
		int node=fdt_path_offset(tree,path);
		if(node>=0)fdt_delprop(tree,node,names[i]);
	}
}

/* A display on DSI1 whose panel names its wiring the way a secondary does. */
static int panel_xml_add_secondary(fdt tree){
	static const uint8_t on[]={0x15,0x01,0x00,0x00,0x00,0x00,0x02,0x60,0x01};
	static const uint8_t post[]={0x05,0x01,0x00,0x00,0x32,0x00,0x01,0x29};
	int soc,panel,display,timings,timing;
	if((soc=fdt_path_offset(tree,"/soc"))<0||(panel=fdt_add_subnode(tree,soc,"lower"))<0||
	   fdt_setprop_u32(tree,panel,"phandle",0x40)<0||
	   fdt_setprop_string(tree,panel,"qcom,mdss-dsi-panel-name","lower panel")<0||
	   fdt_setprop_string(tree,panel,"qcom,mdss-dsi-panel-type","dsi_cmd_mode")<0||
	   fdt_setprop_u32(tree,panel,"qcom,mdss-dsi-bpp",24)<0||
	   fdt_setprop_string(tree,panel,"qcom,mdss-dsi-sec-bl-pmic-control-type","bl_ctrl_dcs")<0||
	   (timings=fdt_add_subnode(tree,panel,"qcom,mdss-dsi-display-timings"))<0||
	   (timing=fdt_add_subnode(tree,timings,"timing@0"))<0||
	   fdt_setprop_u32(tree,timing,"qcom,mdss-dsi-panel-width",1280)<0||
	   fdt_setprop_u32(tree,timing,"qcom,mdss-dsi-panel-height",960)<0||
	   fdt_setprop_u32(tree,timing,"qcom,mdss-dsi-panel-framerate",120)<0||
	   fdt_setprop(tree,timing,"qcom,mdss-dsi-on-command",on,sizeof(on))<0||
	   fdt_setprop(tree,timing,"qcom,mdss-dsi-post-panel-on-command",post,sizeof(post))<0)return EIO;
	if((soc=fdt_path_offset(tree,"/soc"))<0||(display=fdt_add_subnode(tree,soc,"lower-display"))<0||
	   fdt_setprop_string(tree,display,"compatible","qcom,dsi-display")<0||
	   fdt_setprop_string(tree,display,"label","secondary")<0||
	   fdt_setprop_u32(tree,display,"qcom,panel-te-source",1)<0)return EIO;
	return 0;
}

/* An RPMh resource with its one regulator, and a supply of the display that names it. */
static int panel_xml_add_rail(fdt tree,const char*resource,const char*supply,uint32_t phandle,uint32_t microvolt,uint32_t mode){
	int soc=fdt_path_offset(tree,"/soc"),node,regulator,display;
	if(soc<0||(node=fdt_add_subnode(tree,soc,resource))<0||
	   fdt_setprop_string(tree,node,"compatible","qcom,rpmh-vrm-regulator")<0||
	   fdt_setprop_string(tree,node,"qcom,resource-name",resource)<0||
	   fdt_setprop_string(tree,node,"qcom,regulator-type","pmic5-ldo")<0||
	   (regulator=fdt_add_subnode(tree,node,"regulator"))<0||
	   fdt_setprop_u32(tree,regulator,"phandle",phandle)<0||
	   fdt_setprop_u32(tree,regulator,"regulator-min-microvolt",microvolt)<0||
	   fdt_setprop_u32(tree,regulator,"qcom,init-mode",mode)<0)return EIO;
	display=fdt_path_offset(tree,"/soc/upper-display");
	return display<0||fdt_setprop_u32(tree,display,supply,phandle)<0?EIO:0;
}

static bool panel_xml_rail_is(const acpi_panel_rail*rail,const char*name,uint32_t microvolt,uint32_t mode){
	return !strcmp(rail->name,name)&&rail->microvolt==microvolt&&rail->mode==mode;
}

/* The _DSD of a display with two rails: its compatible, then the rails. */
static const char panel_xml_supplies_dsd[]=
	"\x08""_DSD""\x12\x42\x08\x02"
	"\x11\x13\x0a\x10\x14\xd8\xff\xda\xba\x6e\x8c\x4d\x8a\x91\xbc\x9b\xbf\x4a\xa3\x01"
	"\x12\x4a\x06\x02"
	"\x12\x23\x02\x0d""compatible\0""\x12\x14\x01\x0d""qcom,dsi-display\0"
	"\x12\x42\x04\x02\x0d""qcom,panel-supplies\0""\x12\x29\x02"
	"\x12\x13\x04\x0d""LDO12_B\0""\x01\x0c\xe0\xfd\x1c\x00\x0a\x05"
	"\x12\x12\x04\x0d""LDO4_B\0""\x01\x0c\x40\x77\x1b\x00\x0a\x07";

static bool panel_xml_supplies_encoded(fdt tree,const acpi_panel_rail*rails,size_t count){
	aml_bytes properties,device;
	bool same;
	aml_bytes_init(&properties);
	aml_bytes_init(&device);
	same=acpi_panel_add_supplies(&properties,rails,count);
	dsdt_add_device_properties_ex(&device,tree,fdt_path_offset(tree,"/soc/upper-display"),&properties,1);
	same=same&&!device.error&&device.size==sizeof(panel_xml_supplies_dsd)-1&&
		!memcmp(device.data,panel_xml_supplies_dsd,device.size);
	aml_bytes_free(&device);
	aml_bytes_free(&properties);
	return same;
}

static bool panel_xml_supplies_absent(void){
	aml_bytes properties;
	bool absent;
	aml_bytes_init(&properties);
	absent=!acpi_panel_add_supplies(&properties,NULL,0)&&!properties.size&&!properties.error;
	aml_bytes_free(&properties);
	return absent;
}

static int qcom_panel_xml_selftest(void){
	void*storage=zalloc(PANEL_XML_TREE_SIZE);
	fdt tree=storage;
	size_t length=0,bare_length=0;
	char*xml=NULL,*bare=NULL;
	int passed=0,failed=0,r=0,panel;
	#define check(_condition,_message) do{ \
		if(_condition){ \
			passed++; \
			log_debug("PASS: %s",_message); \
		}else{ \
			failed++; \
			log_error("FAIL: %s",_message); \
		} \
	}while(0)
	#define REBUILD() do{free(xml);xml=acpi_panel_xml(tree,&length);}while(0)
	if(!storage)return ENOMEM;
	if(panel_xml_build(tree)){
		r=EIO;
		goto out;
	}

	REBUILD();
	check(xml,"describe the command-mode DSC panel");
	check(panel_xml_has(xml,"<InterfaceType>9</InterfaceType>")&&panel_xml_has(xml,"<DSIChannelId>2</DSIChannelId>"),
		"write the panel as a DSI command-mode interface");
	check(panel_xml_in_dsi_group(xml," <DSITECheckEnable>True</DSITECheckEnable>\n"),
		"enable tear check for a panel with te-check-enable");
	check(panel_xml_in_dsi_group(xml," <DSITEUsingDedicatedTEPin>True</DSITEUsingDedicatedTEPin>\n"),
		"feed tear check from the TE pin for a panel using hardware vsync");
	check(!panel_xml_has(xml,"<DSITEvSync")&&!panel_xml_has(xml,"DSITEPercentVariance"),
		"write no tear-check numbers the tree does not name");
	check(!panel_xml_has(xml,"<DSICMD"),
		"write no command tags for the TE mode, TE DCS and trigger properties");
	check(panel_xml_has(xml,"<DSIDSCEnable>True</DSIDSCEnable>")&&panel_xml_has(xml,"<DSIDSCProfileID>0xA</DSIDSCProfileID>"),
		"select the two-encoder 10 bpc, 8 bpp DSC profile without a mixer split");
	check(panel_xml_has(xml,"<DSIDSCMajorVersion>1</DSIDSCMajorVersion>")&&
		panel_xml_has(xml,"<DSIDSCMinorVersion>2</DSIDSCMinorVersion>")&&
		panel_xml_has(xml,"<DSIDSCScrVersion>0</DSIDSCScrVersion>"),"write DSC version 1.2 with SCR 0");
	check(panel_xml_has(xml,"<DSIDSCSliceWidth>640</DSIDSCSliceWidth>")&&
		panel_xml_has(xml,"<DSIDSCSliceHeight>12</DSIDSCSliceHeight>")&&
		panel_xml_has(xml,"<DSIDSCSlicePerPacket>2</DSIDSCSlicePerPacket>"),"write the 640x12 slices, two per packet");
	check(panel_xml_has(xml,"<DSIBitClockFrequency>1384000000</DSIBitClockFrequency>")&&
		panel_xml_has(xml,"<DSILanes>4</DSILanes>"),"write the 1384 MHz bit clock on four lanes");
	check(panel_xml_has(xml,"<HorizontalActive>1280</HorizontalActive>")&&
		panel_xml_has(xml,"<VerticalActive>2772</VerticalActive>")&&
		panel_xml_has(xml,"<HorizontalFrontPorch>408</HorizontalFrontPorch>")&&
		panel_xml_has(xml,"<VerticalFrontPorch>54</VerticalFrontPorch>")&&
		panel_xml_has(xml,"<VerticalBackPorch>10</VerticalBackPorch>"),"write the panel's active timing");

	#define TIMING "/soc/panel/qcom,mdss-dsi-display-timings/timing@"
	static const uint8_t slow[]={0x39,0x00,0x00,0x40,0x00,0x00,0x02,0x2f,0x03,0x39,0x01,0x00,0x40,0x00,0x00,0x02,0x26,0x00};
	static const uint8_t fast[]={0x39,0x01,0x00,0x40,0x00,0x00,0x02,0x2f,0x00};
	check(!panel_xml_has(xml,"DSICmdModeRateCommand"),"write no rate commands for a panel that names none");
	panel=fdt_path_offset(tree,TIMING "0");
	check(panel>=0&&fdt_setprop(tree,panel,"qcom,mdss-dsi-timing-switch-command",slow,sizeof(slow))>=0,"name the command to 60 Hz only");
	REBUILD();
	check(xml&&!panel_xml_has(xml,"DSICmdModeRateCommand"),"write no rate commands unless every rate has one");
	panel=fdt_path_offset(tree,TIMING "1");
	check(panel>=0&&fdt_setprop(tree,panel,"qcom,mdss-dsi-timing-switch-command",fast,sizeof(fast))>=0,"name the command to 120 Hz too");
	REBUILD();
	check(panel_xml_has(xml,"<DSIDynamicBlankingRefreshRateList>0x3C0000 0x780000</DSIDynamicBlankingRefreshRateList>")&&
		panel_xml_has(xml,"<DSICmdModeRateCommand0>\n 39 2F 03\n 39 26 00\n</DSICmdModeRateCommand0>\n"
			"<DSICmdModeRateCommand1>\n 39 2F 00\n</DSICmdModeRateCommand1>\n"),"write the commands in the order of the rate list");
	static const struct{
		const char*name;
		uint32_t other,own;
		const char*message;
	}differences[]={
		{"qcom,mdss-dsi-panel-width",960,1280,"write no rate commands for timings of another width"},
		{"qcom,mdss-dsi-panel-height",2079,2772,"write no rate commands for timings of another height"},
		{"qcom,mdss-dsi-panel-clockrate",1100000000,1384000000,"write no rate commands for timings of another bit clock"},
	};
	for(size_t i=0;i<ARRAY_SIZE(differences);i++){
		check(!panel_xml_set_number(tree,TIMING "0",differences[i].name,differences[i].other),"let the timings differ in more than the rate");
		REBUILD();
		check(xml&&!panel_xml_has(xml,"DSICmdModeRateCommand"),differences[i].message);
		check(!panel_xml_set_number(tree,TIMING "0",differences[i].name,differences[i].own),"let them differ in the rate alone");
	}
	/* One packet of a type and 503 bytes fills the driver's 512 with its length and the end mark. */
	static uint8_t full[7+504]={0x39,0x01,0x00,0x40,0x00,0x01,0xf7};
	static const struct{
		int length;
		uint8_t last,channel,wait,low;
		bool written;
		const char*message;
	}commands[]={
		{7+503,1,0,0,0xf7,true,"write a command that just fits the display driver"},
		{7+503,1,3,0,0xf7,true,"write a command on the last channel there is"},
		{7+504,1,0,0,0xf8,false,"write the panel without rate commands when one is a byte too long"},
		{7+503,1,0,1,0xf7,false,"count the wait after a packet"},
		{7+502,1,0,0,0xf7,false,"write the panel without rate commands when one is cut short"},
		{6,1,0,0,0xf7,false,"write the panel without rate commands when one is less than a packet"},
		{0,1,0,0,0xf7,false,"write the panel without rate commands when one is empty"},
		{7+503,2,0,0,0xf7,false,"write the panel without rate commands when a packet's last mark is no flag"},
		{7+503,1,4,0,0xf7,false,"write the panel without rate commands when a packet names no channel"},
	};
	for(size_t i=0;i<ARRAY_SIZE(commands);i++){
		full[1]=commands[i].last,full[2]=commands[i].channel,full[4]=commands[i].wait,full[6]=commands[i].low;
		panel=fdt_path_offset(tree,TIMING "1");
		check(panel>=0&&fdt_setprop(tree,panel,"qcom,mdss-dsi-timing-switch-command",full,commands[i].length)>=0,"change the command to 120 Hz");
		REBUILD();
		check(panel_xml_has(xml,"<VerticalActive>2772</VerticalActive>")&&
			panel_xml_has(xml,"DSICmdModeRateCommand")==commands[i].written,commands[i].message);
	}
	/* Sent to both controllers, the command shares the 512 bytes with a broadcast mark of six. */
	static const struct{
		int payload;
		bool broadcast,written;
		const char*message;
	}pairs[]={
		{497,true,true,"write a broadcast command that just fits the display driver"},
		{498,true,false,"write the panel without rate commands when a broadcast one is a byte too long"},
		{503,false,true,"count no broadcast mark for two controllers that take their own commands"},
	};
	const fdt32_t both[]={cpu_to_fdt32(0),cpu_to_fdt32(1)};
	full[1]=1,full[2]=0,full[4]=0;
	panel=fdt_path_offset(tree,"/soc/panel");
	check(panel>=0&&fdt_setprop(tree,panel,"qcom,dsi-ctrl-num",both,sizeof(both))>=0,"wire the panel to both controllers");
	for(size_t i=0;i<ARRAY_SIZE(pairs);i++){
		full[5]=(uint8_t)(pairs[i].payload>>8),full[6]=(uint8_t)pairs[i].payload;
		check(!panel_xml_set_flag(tree,"qcom,mdss-dsi-panel-broadcast-mode",pairs[i].broadcast)&&
			(panel=fdt_path_offset(tree,TIMING "1"))>=0&&
			fdt_setprop(tree,panel,"qcom,mdss-dsi-timing-switch-command",full,7+pairs[i].payload)>=0,"change the command both controllers take");
		REBUILD();
		check(panel_xml_has(xml,"<HorizontalActive>2560</HorizontalActive>")&&
			panel_xml_has(xml,"<DSICmdModeRateCommand1>")==pairs[i].written&&
			panel_xml_has(xml,"<DSICmdModeRateCommand1>\n FD 03\n 39 ")==(pairs[i].written&&pairs[i].broadcast),pairs[i].message);
	}
	check(!panel_xml_set_flag(tree,"qcom,mdss-dsi-panel-broadcast-mode",false)&&
		!panel_xml_set_flag(tree,"qcom,dsi-ctrl-num",false),"wire the panel to one controller again");
	panel=fdt_path_offset(tree,TIMING "1");
	check(panel>=0&&fdt_setprop(tree,panel,"qcom,mdss-dsi-timing-switch-command",fast,sizeof(fast))>=0,"put the command to 120 Hz back");
	#undef TIMING

	#define DCS(_bytes,_min,_max,_fast) " <BacklightType>3</BacklightType>\n <BacklightDcsBytes>" _bytes "</BacklightDcsBytes>\n" \
		" <BacklightDcsMin>" _min "</BacklightDcsMin>\n <BacklightDcsMax>" _max "</BacklightDcsMax>\n" \
		" <BacklightDcsHighSpeed>" _fast "</BacklightDcsHighSpeed>\n"
	panel=fdt_path_offset(tree,"/soc/panel");
	check(panel>=0&&fdt_setprop_string(tree,panel,"qcom,mdss-dsi-bl-pmic-control-type","bl_ctrl_dcs")>=0,"control the brightness over DCS");
	REBUILD();
	check(panel_xml_has(xml,"<BacklightType>3</BacklightType>")&&!panel_xml_has(xml,"BacklightDcs"),
		"write no brightness range the tree does not name");
	check(!panel_xml_set_number(tree,"/soc/panel","qcom,mdss-dsi-bl-max-level",255),"name a one-byte maximum");
	REBUILD();
	check(panel_xml_has(xml,DCS("1","0","255","True")),"write a one-byte range from zero, at high speed by default");
	check(!panel_xml_set_number(tree,"/soc/panel","qcom,mdss-dsi-bl-max-level",0x3fff)&&
		!panel_xml_set_number(tree,"/soc/panel","qcom,mdss-dsi-bl-min-level",5),"name a two-byte maximum");
	REBUILD();
	check(xml&&!panel_xml_has(xml,"BacklightDcs"),"leave out a two-byte range whose low byte goes first");
	check(!panel_xml_set_flag(tree,"qcom,mdss-dsi-bl-inverted-dbv",true),"send the high byte first");
	REBUILD();
	check(panel_xml_has(xml,DCS("2","5","16383","True")),"write a two-byte range whose high byte goes first");
	check(!panel_xml_set_number(tree,"/soc/panel","mi,max-brightness-normal",0x1a5e)&&
		(panel=fdt_path_offset(tree,"/soc/panel"))>=0&&
		fdt_setprop_string(tree,panel,"qcom,bl-dsc-cmd-state","dsi_lp_mode")>=0,"name a lower normal maximum and low-power commands");
	REBUILD();
	check(panel_xml_has(xml,DCS("2","5","6750","False")),"end the range at the normal maximum and send it in low power");
	check(!panel_xml_set_number(tree,"/soc/panel","mi,max-brightness-normal",0x7fff),"name a normal maximum above the panel's");
	REBUILD();
	check(panel_xml_has(xml,DCS("2","5","16383","False")),"never go above the panel's maximum");
	/* The DSI driver takes one cell for a level and no other length. */
	static const struct{
		const char*name;
		uint32_t value;
		const char*message;
	}levels[]={
		{"qcom,mdss-dsi-bl-max-level",0x3fff,"leave out a range whose maximum is two cells"},
		{"qcom,mdss-dsi-bl-min-level",5,"leave out a range whose minimum is two cells"},
		{"mi,max-brightness-normal",0x7fff,"leave out a range whose normal maximum is two cells"},
	};
	for(size_t i=0;i<ARRAY_SIZE(levels);i++){
		panel=fdt_path_offset(tree,"/soc/panel");
		check(panel>=0&&fdt_setprop_u64(tree,panel,levels[i].name,levels[i].value)>=0,"name a brightness level in two cells");
		REBUILD();
		check(panel_xml_has(xml,"<BacklightType>3</BacklightType>")&&!panel_xml_has(xml,"BacklightDcs"),levels[i].message);
		check(!panel_xml_set_number(tree,"/soc/panel",levels[i].name,levels[i].value),"name it in one cell again");
	}
	panel=fdt_path_offset(tree,"/soc/panel");
	check(panel>=0&&fdt_setprop_string(tree,panel,"qcom,bl-dsc-cmd-state","dsi_other_mode")>=0,"name a command state there is none of");
	REBUILD();
	check(panel_xml_has(xml,DCS("2","5","16383","True")),"send the brightness at high speed for a state it does not know");
	panel=fdt_path_offset(tree,"/soc/panel");
	check(panel>=0&&fdt_setprop_string(tree,panel,"qcom,bl-dsc-cmd-state","dsi_lp_mode")>=0,"send it in low power again");
	check(!panel_xml_set_number(tree,"/soc/panel","qcom,mdss-dsi-bl-min-level",0x4000),"name a minimum above the maximum");
	REBUILD();
	check(xml&&!panel_xml_has(xml,"BacklightDcs"),"leave out a range that is empty");
	panel=fdt_path_offset(tree,"/soc/panel");
	check(panel>=0&&fdt_setprop(tree,panel,"qcom,mdss-dsi-bl-min-level",slow,2)>=0,"name half a cell as the minimum");
	REBUILD();
	check(xml&&!panel_xml_has(xml,"BacklightDcs"),"leave out a range whose minimum cannot be read");
	check(!panel_xml_set_number(tree,"/soc/panel","qcom,mdss-dsi-bl-min-level",5)&&
		(panel=fdt_path_offset(tree,"/soc/panel"))>=0&&
		fdt_setprop_string(tree,panel,"qcom,mdss-dsi-bl-pmic-control-type","bl_ctrl_external")>=0,"let another chip control the brightness");
	REBUILD();
	check(panel_xml_has(xml,"<BacklightType>11</BacklightType>")&&!panel_xml_has(xml,"BacklightDcs"),
		"write no DCS range for a brightness the panel does not control");
	#undef DCS

	{
		uint8_t desc[1024],table[512];
		panel_description_pack pack={desc,sizeof(desc)};
		size_t pbrt_length=0;
		const bool pbrt_enabled=panel_xml_pbrt;
		int match;
		for(size_t i=0;i<256;i++){
			uint16_t value=i==0?0:(i==255?65535U:(uint16_t)(i*256U));
			table[i*2]=(uint8_t)(value&0xffU);
			table[i*2+1]=(uint8_t)(value>>8);
		}
		check(fdt_create_empty_tree(desc,sizeof(desc))>=0&&
			fdt_setprop_string(desc,0,"compatible","auxiliaryos,panel-description")>=0&&
			fdt_setprop(desc,0,"auxiliaryos,backlight-pbrt-table",table,sizeof(table))>=0&&
			(match=fdt_add_subnode(desc,0,"match-downstream"))>=0&&
			fdt_setprop_string(desc,match,"qcom,mdss-dsi-panel-name","command mode dsc panel")>=0,
			"build a panel description with a 512-byte PBRT table");
		panel_description_set_pack(&pack);
		panel_xml_pbrt=false;
		check(!acpi_panel_pbrt(tree,ACPI_PANEL_PRIMARY,&pbrt_length)&&!pbrt_length,
			"withhold PBRT by default while the driver applies gamma");
		panel_xml_pbrt=true;
		const uint8_t*pbrt=acpi_panel_pbrt(tree,ACPI_PANEL_PRIMARY,&pbrt_length);
		check(pbrt&&pbrt_length==sizeof(table)&&!memcmp(pbrt,table,sizeof(table)),
			"expose the validated 512-byte PBRT table when enabled");
		/* Reject wrong length, nonzero entry 0, zero entry 1, non-monotonic, and max != 65535. */
		check(fdt_setprop(desc,0,"auxiliaryos,backlight-pbrt-table",table,sizeof(table)-2)>=0&&
			!acpi_panel_pbrt(tree,ACPI_PANEL_PRIMARY,&pbrt_length),
			"reject a PBRT table that is not 512 bytes");
		table[0]=1;
		check(fdt_setprop(desc,0,"auxiliaryos,backlight-pbrt-table",table,sizeof(table))>=0&&
			!acpi_panel_pbrt(tree,ACPI_PANEL_PRIMARY,&pbrt_length),
			"reject a PBRT table with a nonzero entry 0");
		table[0]=0;table[2]=0;table[3]=0;
		check(fdt_setprop(desc,0,"auxiliaryos,backlight-pbrt-table",table,sizeof(table))>=0&&
			!acpi_panel_pbrt(tree,ACPI_PANEL_PRIMARY,&pbrt_length),
			"reject a PBRT table with a zero entry 1");
		table[2]=0;table[3]=2;table[4]=0;table[5]=1;
		check(fdt_setprop(desc,0,"auxiliaryos,backlight-pbrt-table",table,sizeof(table))>=0&&
			!acpi_panel_pbrt(tree,ACPI_PANEL_PRIMARY,&pbrt_length),
			"reject a non-monotonic PBRT table");
		table[4]=0;table[5]=2;table[510]=0xfe;
		check(fdt_setprop(desc,0,"auxiliaryos,backlight-pbrt-table",table,sizeof(table))>=0&&
			!acpi_panel_pbrt(tree,ACPI_PANEL_PRIMARY,&pbrt_length),
			"reject a PBRT table that does not end at 65535");
		panel_description_set_pack(NULL);
		panel_xml_pbrt=pbrt_enabled;
	}

	{
		static const uint8_t chroma[10]={7,135,175,81,63,183,34,13,78,82};
		uint8_t desc[512];
		panel_description_pack pack={desc,sizeof(desc)};
		const bool chroma_enabled=panel_xml_chromaticity;
		int match;
		check(fdt_create_empty_tree(desc,sizeof(desc))>=0&&
			fdt_setprop_string(desc,0,"compatible","auxiliaryos,panel-description")>=0&&
			fdt_setprop(desc,0,"auxiliaryos,edid-chromaticity",chroma,sizeof(chroma))>=0&&
			fdt_setprop(desc,0,"auxiliaryos,wide-gamut",NULL,0)>=0&&
			(match=fdt_add_subnode(desc,0,"match-downstream"))>=0&&
			fdt_setprop_string(desc,match,"qcom,mdss-dsi-panel-name","command mode dsc panel")>=0,
			"build a panel description with EDID chromaticity and wide gamut");
		panel_description_set_pack(&pack);
		panel_xml_chromaticity=false;
		REBUILD();
		check(xml&&!panel_xml_has(xml,"Red.GreenBits")&&!panel_xml_has(xml,"InterfaceWideGamut"),
			"withhold optional EDID chromaticity and wide gamut by default");
		panel_xml_chromaticity=true;
		REBUILD();
		check(xml&&panel_xml_has(xml,
			"<Group id=\"EDID Configuration\">\n"
			" <Red.GreenBits>7</Red.GreenBits>\n"
			" <Blue.WhiteBits>135</Blue.WhiteBits>\n"
			" <RedX>175</RedX>\n"
			" <RedY>81</RedY>\n"
			" <GreenX>63</GreenX>\n"
			" <GreenY>183</GreenY>\n"
			" <BlueX>34</BlueX>\n"
			" <BlueY>13</BlueY>\n"
			" <WhiteX>78</WhiteX>\n"
			" <WhiteY>82</WhiteY>\n"
			"</Group>\n")&&
			panel_xml_has(xml," <InterfaceWideGamut>True</InterfaceWideGamut>\n"),
			"emit EDID chromaticity tags and InterfaceWideGamut when enabled");
		check(fdt_setprop(desc,0,"auxiliaryos,edid-chromaticity",chroma,9)>=0,
			"shorten chromaticity property to 9 bytes");
		REBUILD();
		check(xml&&!panel_xml_has(xml,"Red.GreenBits")&&!panel_xml_has(xml,"InterfaceWideGamut"),
			"omit malformed chromaticity property and wide gamut flag");
		panel_description_set_pack(NULL);
		panel_xml_chromaticity=chroma_enabled;
	}

	check(!panel_xml_set_flag(tree,"qcom,mdss-dsi-te-check-enable",false),"drop te-check-enable");
	REBUILD();
	check(panel_xml_in_dsi_group(xml," <DSITECheckEnable>False</DSITECheckEnable>\n"),
		"leave tear check off for a panel without te-check-enable");
	check(!panel_xml_set_flag(tree,"qcom,mdss-dsi-te-check-enable",true)&&
		!panel_xml_set_flag(tree,"qcom,mdss-tear-check-disable",true),"enable tear check and also disable it");
	REBUILD();
	check(panel_xml_has(xml,"<DSITECheckEnable>False</DSITECheckEnable>"),"a tear-check disable wins over te-check-enable");
	check(!panel_xml_set_flag(tree,"qcom,mdss-tear-check-disable",false)&&
		!panel_xml_set_flag(tree,"qcom,mdss-dsi-te-using-te-pin",false),"drop te-using-te-pin");
	REBUILD();
	check(panel_xml_has(xml,"<DSITECheckEnable>True</DSITECheckEnable>")&&
		panel_xml_has(xml,"<DSITEUsingDedicatedTEPin>False</DSITEUsingDedicatedTEPin>"),
		"keep the TE pin off for a panel without hardware vsync");
	check(!panel_xml_set_flag(tree,"qcom,mdss-dsi-te-using-te-pin",true),"restore te-using-te-pin");

	check(!panel_xml_set_number(tree,"/soc/panel","qcom,mdss-tear-check-start-pos",11)&&
		!panel_xml_set_number(tree,"/soc/panel","qcom,mdss-tear-check-sync-threshold-continue",5)&&
		!panel_xml_set_number(tree,"/soc/panel","qcom,mdss-tear-check-sync-threshold-start",4)&&
		!panel_xml_set_number(tree,"/soc/panel","qcom,mdss-tear-check-rd-ptr-trigger-intr",2773)&&
		!panel_xml_set_number(tree,"/soc/panel","qcom,mdss-tear-check-sync-init-val",2772),
		"name every tear-check number on the panel");
	REBUILD();
	check(panel_xml_in_dsi_group(xml," <DSITEvSyncStartPos>11</DSITEvSyncStartPos>\n")&&
		panel_xml_in_dsi_group(xml," <DSITEvSyncContinueLines>5</DSITEvSyncContinueLines>\n")&&
		panel_xml_in_dsi_group(xml," <DSITEvSyncRdPtrIrqLine>2773</DSITEvSyncRdPtrIrqLine>\n")&&
		panel_xml_in_dsi_group(xml," <DSITEvSyncInitVal>2772</DSITEvSyncInitVal>\n"),
		"write the named start position, continue threshold, read-pointer line and init value");
	check(panel_xml_in_dsi_group(xml," <DSITEvSyncStartLineDivisor>693</DSITEvSyncStartLineDivisor>\n")&&2772/693==4,
		"give the start threshold as the active-height divisor that yields it");
	/* The generator describes the first timing the tree lists. */
	panel=fdt_first_subnode(tree,fdt_path_offset(tree,"/soc/panel/qcom,mdss-dsi-display-timings"));
	check(panel>=0&&fdt_setprop_u32(tree,panel,"qcom,mdss-tear-check-start-pos",20)>=0,
		"name another start position on the described timing");
	REBUILD();
	check(panel_xml_has(xml,"<DSITEvSyncStartPos>20</DSITEvSyncStartPos>")&&!panel_xml_has(xml,"<DSITEvSyncStartPos>11<"),
		"a timing's own tear-check number wins over the panel's");
	check(!panel_xml_set_number(tree,"/soc/panel","qcom,mdss-tear-check-sync-threshold-start",0),"zero start threshold");
	REBUILD();
	check(!panel_xml_has(xml,"DSITEvSyncStartLineDivisor"),"leave out a zero start threshold");
	check(!panel_xml_set_number(tree,"/soc/panel","qcom,mdss-tear-check-sync-threshold-start",2773),
		"a start threshold beyond the active height");
	REBUILD();
	check(!panel_xml_has(xml,"DSITEvSyncStartLineDivisor"),"leave out a start threshold beyond the active height");
	panel=fdt_path_offset(tree,"/soc/panel");
	check(panel>=0&&fdt_setprop_u64(tree,panel,"qcom,mdss-tear-check-sync-init-val",UINT64_C(0x100000000))>=0,
		"an init value wider than 32 bits");
	REBUILD();
	check(!panel_xml_has(xml,"DSITEvSyncInitVal"),"leave out a tear-check number wider than 32 bits");

	/* Video mode: the TE and tear-check properties change nothing. */
	panel=fdt_path_offset(tree,"/soc/panel");
	check(panel>=0&&fdt_setprop_string(tree,panel,"qcom,mdss-dsi-panel-type","dsi_video_mode")>=0&&
		!panel_xml_set_number(tree,"/soc/panel","qcom,mdss-tear-check-sync-init-val",2772),
		"turn the panel into a video-mode panel that keeps every TE property");
	REBUILD();
	check(xml&&!panel_xml_has(xml,"DSITE")&&panel_xml_has(xml,"<InterfaceType>8</InterfaceType>"),
		"write no tear-check tags for a video-mode panel");
	panel_xml_drop(tree,"/soc/panel",panel_xml_te_flags,ARRAY_SIZE(panel_xml_te_flags));
	panel_xml_drop(tree,"/soc/panel",panel_xml_tear_numbers,ARRAY_SIZE(panel_xml_tear_numbers));
	panel_xml_drop(tree,"/soc/panel/qcom,mdss-dsi-display-timings/timing@0",panel_xml_tear_numbers,ARRAY_SIZE(panel_xml_tear_numbers));
	panel_xml_drop(tree,"/soc/panel/qcom,mdss-dsi-display-timings/timing@1",panel_xml_tear_numbers,ARRAY_SIZE(panel_xml_tear_numbers));
	bare=acpi_panel_xml(tree,&bare_length);
	check(xml&&bare&&length==bare_length&&!memcmp(xml,bare,length),
		"a video-mode panel's XML is byte-identical with and without TE and tear-check properties");

	/* The brightness tags follow who controls the brightness, not the panel's mode. */
	static const char*const range[]={
		"qcom,mdss-dsi-bl-max-level","qcom,mdss-dsi-bl-min-level","mi,max-brightness-normal",
		"qcom,mdss-dsi-bl-inverted-dbv","qcom,bl-dsc-cmd-state",
	};
	#define CONTROL(_name) (panel=fdt_path_offset(tree,"/soc/panel"),panel>=0&&fdt_setprop_string(tree,panel,"qcom,mdss-dsi-bl-pmic-control-type",_name)>=0)
	check(CONTROL("bl_ctrl_dcs")&&!panel_xml_set_number(tree,"/soc/panel","mi,max-brightness-normal",0x1a5e),"control a video-mode panel's brightness over DCS");
	REBUILD();
	check(panel_xml_has(xml," <BacklightType>3</BacklightType>\n <BacklightDcsBytes>2</BacklightDcsBytes>\n"
		" <BacklightDcsMin>5</BacklightDcsMin>\n <BacklightDcsMax>6750</BacklightDcsMax>\n"
		" <BacklightDcsHighSpeed>False</BacklightDcsHighSpeed>\n"),"write the DCS range for a video-mode panel too");
	check(CONTROL("bl_ctrl_external"),"let another chip control it again");
	panel_xml_drop(tree,"/soc/panel",range,ARRAY_SIZE(range));
	REBUILD();
	check(xml&&bare&&length==bare_length&&!memcmp(xml,bare,length)&&
		panel_xml_has(xml,"<Group id='Backlight Configuration'>\n <BacklightType>11</BacklightType>\n"
			" <LowBatteryClearScreen>True</LowBatteryClearScreen>\n <SetAfterRenderLogo>True</SetAfterRenderLogo>\n</Group>\n"),
		"an external backlight's XML is byte-identical with and without a DCS range");
	#undef CONTROL

	#define SECOND() do{free(xml);xml=acpi_panel_rom(tree,ACPI_PANEL_SECONDARY,&length,NULL,NULL);}while(0)
	SECOND();
	check(!xml,"describe no second panel without a secondary display");
	check(!panel_xml_add_secondary(tree),"add a secondary display and its panel");
	SECOND();
	check(!xml,"describe no second panel for a secondary display that names none");
	check(!panel_xml_set_number(tree,"/soc/lower-display","qcom,dsi-default-panel",0x40),"name the panel on the display");
	SECOND();
	check(!xml,"describe no second panel that is not wired as a secondary");
	check(!panel_xml_set_number(tree,"/soc/lower","qcom,dsi-sec-ctrl-num",1),"wire the panel to DSI1");
	SECOND();
	check(panel_xml_has(xml,"<PanelDescription>lower panel</PanelDescription>")&&
		panel_xml_has(xml,"<VerticalActive>960</VerticalActive>"),"describe the panel the secondary display names");
	check(panel_xml_in_dsi_group(xml," <DSIControllerMapping>\n  01\n </DSIControllerMapping>\n"),
		"name the controller of a lone panel on DSI1");
	check(panel_xml_in_dsi_group(xml," <DSITEvSyncSelect>1</DSITEvSyncSelect>\n"),"feed tear check from the display's TE source");
	check(panel_xml_has(xml,"<DSIInitSequence>\n 15 60 01\n 05 29\n FF 32\n</DSIInitSequence>\n"),
		"end the initialization with the commands due once the panel is on");
	check(panel_xml_has(xml,"<BacklightType>3</BacklightType>"),"take the backlight control from the secondary's property");
	check(!panel_xml_set_number(tree,"/soc/lower","qcom,dsi-sec-ctrl-num",0)&&
		!panel_xml_set_number(tree,"/soc/lower-display","qcom,panel-te-source",0),"move the panel to DSI0 and the first TE source");
	SECOND();
	check(xml&&!panel_xml_has(xml,"DSIControllerMapping")&&!panel_xml_has(xml,"DSITEvSyncSelect"),
		"write neither tag for what the display driver assumes");
	REBUILD();
	check(xml&&length==bare_length&&!memcmp(xml,bare,length),"a second panel leaves the first one's XML alone");

	static const uint8_t cells[8]={0,0,0,1,0,0,0,1};
	static const struct{
		int length;
		const char*message;
	}wirings[]={
		{0,"an empty secondary controller list"},
		{2,"half a cell as the secondary controller"},
		{6,"a cell and a half as the secondary controllers"},
		{8,"the same secondary controller twice"},
	};
	for(size_t i=0;i<ARRAY_SIZE(wirings);i++){
		panel=fdt_path_offset(tree,"/soc/lower");
		check(panel>=0&&fdt_setprop(tree,panel,"qcom,dsi-sec-ctrl-num",cells,wirings[i].length)>=0,wirings[i].message);
		SECOND();
		check(!xml,"describe no second panel with that wiring");
	}
	check(!panel_xml_set_number(tree,"/soc/lower","qcom,dsi-sec-ctrl-num",2),"wire the panel to a third controller");
	SECOND();
	check(!xml,"describe no second panel on a controller there is not");
	check(!panel_xml_set_number(tree,"/soc/lower","qcom,dsi-sec-ctrl-num",1)&&
		!panel_xml_set_number(tree,"/soc/lower","qcom,panel-sec-supply-entries",0x41)&&
		(panel=fdt_path_offset(tree,"/soc"))>=0&&(panel=fdt_add_subnode(tree,panel,"entries"))>=0&&
		fdt_setprop_u32(tree,panel,"phandle",0x41)>=0&&(panel=fdt_add_subnode(tree,panel,"entry@0"))>=0&&
		fdt_setprop_string(tree,panel,"qcom,supply-name","avdd")>=0,"give the second panel a supply its display does not name");
	SECOND();
	check(xml,"describe a second panel whose rail nothing switches");
	panel=fdt_path_offset(tree,"/soc/lower-display");
	check(panel>=0&&fdt_setprop(tree,panel,"avdd-supply",cells,2)>=0,"half a phandle as the supply");
	SECOND();
	check(!xml,"describe no second panel with half a phandle as its supply");
	panel=fdt_path_offset(tree,"/soc/lower-display");
	check(panel>=0&&fdt_setprop(tree,panel,"avdd-supply",NULL,0)>=0,"an empty supply");
	SECOND();
	check(!xml,"describe no second panel with an empty supply");
	#undef SECOND

	acpi_panel_rail rails[ACPI_PANEL_MAX_RAILS];
	#define RAILS() acpi_panel_rails(tree,ACPI_PANEL_PRIMARY,rails,0)
	check(!RAILS(),"find no rails without a display");
	panel=fdt_add_subnode(tree,fdt_path_offset(tree,"/soc"),"upper-display");
	check(panel>=0&&fdt_setprop_string(tree,panel,"compatible","qcom,dsi-display")>=0&&
		fdt_setprop_string(tree,panel,"label","primary")>=0,"add the primary display");
	check(!panel_xml_add_rail(tree,"ldob4","tvdd-supply",0x50,1800000,4)&&
		!panel_xml_add_rail(tree,"ldob12","vddio-supply",0x51,1800000,2)&&
		!panel_xml_add_rail(tree,"smpb1","vcc-supply",0x52,1200000,4)&&
		!panel_xml_set_number(tree,"/soc/upper-display","vdd-supply",0x50),"name two LDOs, one of them twice, and a buck");
	panel=fdt_path_offset(tree,"/soc/ldob12");
	check(panel>=0&&fdt_setprop_string(tree,panel,"status","disabled")>=0,"turn one LDO off");
	check(RAILS()==1&&panel_xml_rail_is(rails,"LDO4_B",1800000,7),"take the one LDO that is on, once, from the display's supplies");
	check(acpi_panel_rails(tree,ACPI_PANEL_PRIMARY,rails,1)==1,"add no rail that is there already");
	panel=fdt_path_offset(tree,"/soc/ldob12");
	check(panel>=0&&fdt_setprop_string(tree,panel,"status","okay")>=0&&
		!panel_xml_set_number(tree,"/soc/ldob12/regulator","qcom,init-voltage",1900000),"turn it on at another initial voltage");
	check(RAILS()==2,"take both LDOs that are on");
	check(!panel_xml_set_number(tree,"/soc/panel","qcom,panel-supply-entries",0x41)&&
		(panel=fdt_path_offset(tree,"/soc/entries/entry@0"))>=0&&
		fdt_setprop_string(tree,panel,"qcom,supply-name","vddio")>=0,"list one supply on the panel");
	check(RAILS()==1&&panel_xml_rail_is(rails,"LDO12_B",1900000,5),"take only the supply the panel lists, at its initial voltage");
	check(!panel_xml_set_number(tree,"/soc/lower-display","vddio-supply",0x50),"let the second display's vddio be the other LDO");
	check(acpi_panel_rails(tree,ACPI_PANEL_SECONDARY,rails,RAILS())==2&&panel_xml_rail_is(rails,"LDO12_B",1900000,5)&&
		panel_xml_rail_is(rails+1,"LDO4_B",1800000,7),"add the second panel's rail to the first one's");
	check(panel_xml_supplies_encoded(tree,rails,2),"list both rails in the device's _DSD beside its compatible");
	check(panel_xml_supplies_absent(),"add no property without rails");
	panel=fdt_path_offset(tree,"/soc/lower-display");
	check(panel>=0&&fdt_setprop_string(tree,panel,"status","disabled")>=0,"turn the second display off");
	check(acpi_panel_rails(tree,ACPI_PANEL_SECONDARY,rails,RAILS())==1,"take no rail for a panel whose display is off");
	static const struct{
		uint64_t least,most,start;
		const char*message;
	}voltages[]={
		{1800000,1800000,1900000,"leave out a rail that starts above its limit"},
		{2000000,2100000,1900000,"leave out a rail that starts below its limit"},
		{0,1900000,0,"leave out a rail that starts at nothing"},
		{0,UINT64_C(0x200000000),UINT64_C(0x100000001),"leave out a voltage wider than 32 bits"},
	};
	for(size_t i=0;i<ARRAY_SIZE(voltages);i++){
		panel=fdt_path_offset(tree,"/soc/ldob12/regulator");
		check(panel>=0&&fdt_setprop_u64(tree,panel,"regulator-min-microvolt",voltages[i].least)>=0&&
			fdt_setprop_u64(tree,panel,"regulator-max-microvolt",voltages[i].most)>=0&&
			fdt_setprop_u64(tree,panel,"qcom,init-voltage",voltages[i].start)>=0,"give the LDO other voltages");
		check(!RAILS(),voltages[i].message);
	}
	check(!panel_xml_set_number(tree,"/soc/ldob12/regulator","regulator-min-microvolt",1200000)&&
		!panel_xml_set_number(tree,"/soc/ldob12/regulator","regulator-max-microvolt",1900000)&&
		!panel_xml_set_number(tree,"/soc/ldob12/regulator","qcom,init-voltage",1900000),"start the LDO at its upper limit");
	check(RAILS()==1&&panel_xml_rail_is(rails,"LDO12_B",1900000,5),"take a rail that starts at its limit");
	check(!panel_xml_set_number(tree,"/soc/ldob12/regulator","qcom,init-mode",9),"an initial mode there is not");
	check(!RAILS(),"leave out a rail whose mode is not known");
	check(!panel_xml_set_number(tree,"/soc/ldob12/regulator","qcom,init-mode",4)&&
		(panel=fdt_path_offset(tree,"/soc/ldob12"))>=0&&
		fdt_setprop_string(tree,panel,"qcom,resource-name","ldob")>=0,"a resource without a number");
	check(!RAILS(),"leave out a rail that has no name to vote");
	static const struct{
		const char*name;
		int length;
	}names[]={{"ldo",4},{"ldob12",6},{"",0}};
	for(size_t i=0;i<ARRAY_SIZE(names);i++){
		panel=fdt_path_offset(tree,"/soc/ldob12");
		check(panel>=0&&fdt_setprop(tree,panel,"qcom,resource-name",names[i].name,names[i].length)>=0,"a name that is cut short");
		check(!RAILS(),"read no name past the end of its property");
	}
	#undef RAILS

	log_info("=== Qualcomm panel XML self test: %d passed, %d failed ===",passed,failed);
	r=failed?EIO:0;
out:
	free(xml);
	free(bare);
	free(storage);
	#undef REBUILD
	#undef check
	return r;
}

REGISTER_DRIVER_SELFTEST(qcom_panel_xml,"qcom-panel-xml","Qualcomm panel XML tear check and DSC self test",
	qcom_panel_xml_selftest,SELFTEST_DEFAULT);
