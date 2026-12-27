/* SPDX-License-Identifier: LGPL-3.0-or-later */
/* Display, GPU and video as the one graphics device (GPU0). */

#include<kernel/firmware/acpi-dt.h>
#include<kernel/core/of.h>
#include"panels.h"
#include<stdio.h>
#include<stdlib.h>

#define GRAPHICS_NAME "GPU0"
#define GRAPHICS_HID "QCOMF18F"
#define GRAPHICS_CLASS 0x0003000000000000ULL
#define GRAPHICS_MDSS_COMPATIBLE "-mdss"
#define GRAPHICS_GPU_COMPATIBLE "qcom,adreno"
#define GRAPHICS_GMU_COMPATIBLE "qcom,adreno-gmu"
#define GRAPHICS_SMMU_COMPATIBLE "qcom,adreno-smmu"
#define GRAPHICS_RESI_MAJOR 3
#define GRAPHICS_RESI_MINOR 0
#define GRAPHICS_STA 0x0f
#define GRAPHICS_MAX_REGS 8
#define GRAPHICS_DSI_COMPATIBLE "qcom,mdss-dsi-ctrl"
#define GRAPHICS_ROM_CHUNK 0x1000
#define GRAPHICS_ROM_CHUNK_SHIFT 12
#define GRAPHICS_DP_PREFIX "displayport-controller"
#define GRAPHICS_DP_ROM_METHOD "ROE1"
#define GRAPHICS_DP_ROM_NAME "ECFG"
#define GRAPHICS_DP_LANES 4
#define GRAPHICS_DP_CONNECT_DP 14
#define GRAPHICS_DP_CONNECT_ALT 17
#define GRAPHICS_DP_FIXED_LANES 1
#define GRAPHICS_DP_COMBO_PHY "-usb3-dp-phy"
#define GRAPHICS_DP_CONFIG_MAX 256
/* The PEP, one SMMU for each engine, one reset controller for each panel. */
#define GRAPHICS_DEPENDENCY_MAX (4+ACPI_PANEL_DISPLAYS)
#define GRAPHICS_PEP_PATH DSDT_SYSTEM_BUS ".PEP0"
#define GRAPHICS_MAX_RESOURCES (8+ACPI_PANEL_DISPLAYS)
#define GRAPHICS_AML_ZERO 0x00
#define GRAPHICS_AML_DEREF_OF 0x83
#define GRAPHICS_SUPPLIES_PROPERTY "qcom,panel-supplies"
#define GRAPHICS_SUPPLY_LDO 1

typedef struct graphics_resource{
	const char*name;
	const char*owner;
}graphics_resource;

/* The methods the display driver reads each internal panel through. */
static const struct{
	const char*method;
	const char*table;
}graphics_panel_roms[ACPI_PANEL_DISPLAYS]={
	[ACPI_PANEL_PRIMARY]={"_ROM","PCFG"},
	[ACPI_PANEL_SECONDARY]={"ROM2","PCF2"},
};

static const struct{
	const char*soc;
	uint32_t base;
	uint32_t size;
}graphics_gpu_pdc[]={
	{"qcom,sm8750",0x0b290000,0x10000},
	{"qcom,eliza",0x0b290000,0x10000},
};

static const char*const graphics_iris_compatible[]={"qcom,sm8750-iris","qcom,eliza-iris",NULL};

static int graphics_find_gpu_pdc(const void*fdt){
	int root=of_path_offset(fdt,"/");
	for(size_t i=0;i<ARRAY_SIZE(graphics_gpu_pdc);i++)if(acpi_dt_is_compatible(fdt,root,graphics_gpu_pdc[i].soc))return (int)i;
	return -1;
}

static void graphics_add_dependency(const char*path,const char**dependencies,size_t*count){
	if(!path||*count>=GRAPHICS_DEPENDENCY_MAX)return;
	for(size_t i=0;i<*count;i++)if(!strcmp(dependencies[i],path))return;
	dependencies[(*count)++]=path;
}

static void graphics_add_iommu_dependency(acpi_dt_context*context,int node,const char**dependencies,size_t*count){
	const uint32_t*iommus;
	int length,smmu;
	if(node<0)return;
	iommus=fdt_getprop(context->fdt,node,"iommus",&length);
	if(!iommus||length<(int)sizeof(uint32_t))return;
	smmu=acpi_dt_node_by_phandle(context->fdt,fdt32_to_cpu(iommus[0]));
	if(smmu>=0)graphics_add_dependency(acpi_namespace_lookup(&context->namespace,smmu),dependencies,count);
}

static int graphics_find_node(const void*fdt,const char*compatible){
	int node=acpi_dt_find_compatible(fdt,compatible);
	if(node<0||!acpi_dt_is_enabled(fdt,node))return -1;
	return node;
}

static int graphics_find_iris(const void*fdt){
	int node;
	for(size_t i=0;graphics_iris_compatible[i];i++)if((node=graphics_find_node(fdt,graphics_iris_compatible[i]))>=0)return node;
	return -1;
}

static uint64_t graphics_register_end(const void*fdt,int node,uint64_t end,bool recurse){
	uint64_t base,size;
	int child;
	for(size_t i=0;i<GRAPHICS_MAX_REGS;i++){
		if(acpi_dt_get_reg(fdt,node,i,&base,&size))break;
		if(base+size>end)end=base+size;
	}
	if(recurse)fdt_for_each_subnode(child,fdt,node)end=graphics_register_end(fdt,child,end,true);
	return end;
}

static bool graphics_add_interrupt(aml_bytes*resources,const void*fdt,int node,size_t index,uint8_t flags){
	uint32_t gsi;
	if(acpi_dt_get_interrupt(fdt,node,index,&gsi,NULL))return false;
	aml_gen_rd_interrupt(resources,AML_RD_INT_CONSUMER|flags,&gsi,1);
	return true;
}

/*
 * The line of a gen8 GPU falls again within microseconds, handled or not: as a
 * level most are missed. A line shared with the GMU stays a level. The host tool
 * has no GPU driver to ask; the self test holds this against its irq_pulse.
 */
static uint8_t graphics_gpu_interrupt_flags(const void*fdt,int gpu,int gmu){
	static const char*const pulsed[]={
		"qcom,adreno-44050001","qcom,adreno-gpu-gen8-0-1","qcom,adreno-44050a01","qcom,adreno-gpu-gen8-2-1",
	};
	uint32_t line,other;
	if(acpi_dt_get_interrupt(fdt,gpu,0,&line,NULL))return 0;
	for(size_t i=0;i<2;i++)if(!acpi_dt_get_interrupt(fdt,gmu,i,&other,NULL)&&other==line)return 0;
	for(size_t i=0;i<ARRAY_SIZE(pulsed);i++)if(acpi_dt_is_compatible(fdt,gpu,pulsed[i]))return AML_RD_INT_EDGE;
	return 0;
}

static void graphics_add_resi(aml_bytes*device,const graphics_resource*entries,size_t count){
	aml_bytes elements,entry,package,body;
	aml_bytes_init(&elements);
	aml_gen_integer(&elements,GRAPHICS_RESI_MAJOR);
	aml_gen_integer(&elements,GRAPHICS_RESI_MINOR);
	for(size_t i=0;i<count;i++){
		aml_bytes_init(&entry);
		aml_gen_string(&entry,"RESOURCE");
		aml_gen_string(&entry,entries[i].name);
		aml_gen_string(&entry,entries[i].owner);
		aml_gen_package(&elements,3,&entry);
		aml_bytes_free(&entry);
	}
	aml_bytes_init(&package);
	aml_gen_package(&package,2+count,&elements);
	aml_bytes_free(&elements);
	aml_bytes_init(&body);
	aml_gen_return(&body,&package);
	aml_gen_method(device,"RESI",0,false,&body);
	aml_bytes_free(&body);
	aml_bytes_free(&package);
}

static void graphics_add_child_devices(aml_bytes*device){
	aml_bytes elements,package,body;
	aml_bytes_init(&elements);
	aml_gen_integer(&elements,0);
	aml_bytes_init(&package);
	aml_gen_package(&package,1,&elements);
	aml_bytes_free(&elements);
	aml_bytes_init(&body);
	aml_gen_return(&body,&package);
	aml_gen_method(device,"CHDV",0,false,&body);
	aml_bytes_free(&body);
	aml_bytes_free(&package);
}

static const acpi_panel_config*graphics_find_panel(const void*fdt,int mdss){
	int dsi,panel;
	fdt_for_each_subnode(dsi,fdt,mdss){
		if(fdt_node_check_compatible(fdt,dsi,GRAPHICS_DSI_COMPATIBLE)||!acpi_dt_is_enabled(fdt,dsi))continue;
		fdt_for_each_subnode(panel,fdt,dsi){
			if(!acpi_dt_is_enabled(fdt,panel))continue;
			for(size_t i=0;i<acpi_panel_count;i++)
				if(!fdt_node_check_compatible(fdt,panel,acpi_panels[i].compatible))return &acpi_panels[i];
		}
	}
	return NULL;
}

/* _ROM(offset, length) returns the 4 KiB chunk the offset falls in. */
static void graphics_add_rom_method(aml_bytes*device,const void*config,size_t config_length,const char*method,const char*table_name){
	aml_bytes chunks,table,body,value,arg,shift,index,source,null,count;
	uint8_t*chunk,end=0;
	size_t total=0;
	if(!(chunk=malloc(GRAPHICS_ROM_CHUNK)))return;
	aml_bytes_init(&chunks);
	for(size_t offset=0;offset<config_length;offset+=GRAPHICS_ROM_CHUNK){
		size_t length=config_length-offset<GRAPHICS_ROM_CHUNK?config_length-offset:GRAPHICS_ROM_CHUNK;
		memset(chunk,' ',GRAPHICS_ROM_CHUNK);
		memcpy(chunk,(const uint8_t*)config+offset,length);
		aml_gen_buffer(&chunks,chunk,GRAPHICS_ROM_CHUNK);
		total++;
	}
	free(chunk);
	aml_gen_buffer(&chunks,&end,1);
	aml_bytes_init(&table);
	aml_gen_package(&table,total+1,&chunks);
	aml_bytes_free(&chunks);
	aml_gen_name_bytes(device,table_name,&table);
	aml_bytes_free(&table);
	aml_bytes_init(&arg);
	aml_gen_arg(&arg,0);
	aml_bytes_init(&count);
	aml_gen_integer(&count,GRAPHICS_ROM_CHUNK_SHIFT);
	aml_bytes_init(&null);
	aml_bytes_append_byte(&null,GRAPHICS_AML_ZERO);
	aml_bytes_init(&shift);
	aml_gen_shift_right(&shift,&arg,&count,&null);
	aml_bytes_init(&source);
	aml_gen_name_ref(&source,table_name);
	aml_bytes_init(&index);
	aml_gen_index(&index,&source,&shift,&null);
	aml_bytes_init(&value);
	aml_bytes_append_byte(&value,GRAPHICS_AML_DEREF_OF);
	aml_bytes_append_bytes(&value,&index);
	aml_bytes_init(&body);
	aml_gen_return(&body,&value);
	aml_gen_method(device,method,3,false,&body);
	acpi_dt_info("%s %u bytes in %u chunks",method,(unsigned)config_length,(unsigned)total);
	aml_bytes_free(&body);
	aml_bytes_free(&value);
	aml_bytes_free(&index);
	aml_bytes_free(&source);
	aml_bytes_free(&shift);
	aml_bytes_free(&null);
	aml_bytes_free(&count);
	aml_bytes_free(&arg);
}

/* A panel described from its node, else for the primary one a stored configuration for a compatible panel. */
static void graphics_add_panel_rom(aml_bytes*device,const void*fdt,int mdss,acpi_panel_display index,char*xml,size_t length){
	const char*method=graphics_panel_roms[index].method,*table=graphics_panel_roms[index].table;
	const acpi_panel_config*panel;
	if(xml){
		graphics_add_rom_method(device,xml,length,method,table);
		free(xml);
	}else if(index==ACPI_PANEL_PRIMARY&&(panel=graphics_find_panel(fdt,mdss))){
		acpi_dt_info("%s",panel->compatible);
		graphics_add_rom_method(device,panel->config,panel->length,method,table);
	}
}

/* PBRT(panel_id, size) returns the primary panel's 512-byte brightness table. */
static void graphics_add_pbrt(aml_bytes*device,const void*fdt){
	size_t length=0;
	const uint8_t*table=acpi_panel_pbrt(fdt,ACPI_PANEL_PRIMARY,&length);
	aml_bytes buffer,body;
	if(!table||length!=512)return;
	aml_bytes_init(&buffer);
	aml_gen_buffer(&buffer,table,length);
	aml_bytes_init(&body);
	aml_gen_return(&body,&buffer);
	aml_gen_method(device,"PBRT",2,false,&body);
	acpi_dt_info("PBRT %u bytes",(unsigned)length);
	aml_bytes_free(&body);
	aml_bytes_free(&buffer);
}

static int graphics_find_dp(const void*fdt,int mdss){
	int dp;
	fdt_for_each_subnode(dp,fdt,mdss)
		if(!strncmp(fdt_get_name(fdt,dp,NULL),GRAPHICS_DP_PREFIX,sizeof(GRAPHICS_DP_PREFIX)-1)&&acpi_dt_is_enabled(fdt,dp))return dp;
	return -1;
}

/* data-lanes as the 1-based rank of the lane permutation, 0 when absent. */
static uint32_t graphics_dp_lane_map(const void*fdt,int dp){
	const uint32_t*lanes;
	uint32_t order[GRAPHICS_DP_LANES],rank=0,lane,smaller;
	bool used[GRAPHICS_DP_LANES];
	size_t count,index,next,weight;
	int node,length;
	node=of_subnode_offset(fdt,dp,"ports");
	if(node>=0)node=of_subnode_offset(fdt,node,"port@1");
	if(node>=0)node=of_subnode_offset(fdt,node,"endpoint");
	if(node<0)return 0;
	lanes=fdt_getprop(fdt,node,"data-lanes",&length);
	if(!lanes||length<(int)sizeof(uint32_t))return 0;
	count=(size_t)length/sizeof(uint32_t);
	if(count>GRAPHICS_DP_LANES)count=GRAPHICS_DP_LANES;
	memset(used,0,sizeof(used));
	for(index=0;index<count;index++){
		lane=fdt32_to_cpu(lanes[index]);
		if(lane>=GRAPHICS_DP_LANES||used[lane])return 0;
		used[lane]=true;
		order[index]=lane;
	}
	for(next=0;index<GRAPHICS_DP_LANES;next++)if(!used[next])order[index++]=(uint32_t)next;
	memset(used,0,sizeof(used));
	weight=6;
	for(index=0;index<GRAPHICS_DP_LANES;index++){
		smaller=0;
		for(lane=0;lane<order[index];lane++)if(!used[lane])smaller++;
		rank+=smaller*(uint32_t)weight;
		used[order[index]]=true;
		if(index<GRAPHICS_DP_LANES-1)weight/=(GRAPHICS_DP_LANES-1-index);
	}
	return rank+1;
}

static bool graphics_is_combo_phy(const void*fdt,int phy){
	const char*compatible;
	int length,offset;
	compatible=fdt_getprop(fdt,phy,"compatible",&length);
	for(offset=0;compatible&&offset<length;offset+=(int)strlen(compatible+offset)+1)
		if(strstr(compatible+offset,GRAPHICS_DP_COMBO_PHY))return true;
	return false;
}

static void graphics_add_dp_config(aml_bytes*device,const void*fdt,int mdss){
	char config[GRAPHICS_DP_CONFIG_MAX];
	const uint32_t*phys;
	uint32_t connect=GRAPHICS_DP_CONNECT_DP,lane_map;
	bool fixed=false;
	size_t length;
	int dp,phy,size;
	if((dp=graphics_find_dp(fdt,mdss))<0)return;
	phys=fdt_getprop(fdt,dp,"phys",&size);
	if(phys&&size>=(int)sizeof(uint32_t)){
		phy=acpi_dt_node_by_phandle(fdt,fdt32_to_cpu(phys[0]));
		if(phy>=0&&graphics_is_combo_phy(fdt,phy)){
			connect=GRAPHICS_DP_CONNECT_ALT;
			fixed=!fdt_getprop(fdt,phy,"orientation-switch",NULL);
			/*
			 * A Type-C port needs the alt mode stack and the DP clock votes before
			 * the display driver may touch the controller; without them the first
			 * DP register read is an unclocked NoC slave error.
			 */
			if(!fixed){
				acpi_dt_info("%s is a Type-C alt mode port, no %s",fdt_get_name(fdt,dp,NULL),GRAPHICS_DP_ROM_METHOD);
				return;
			}
		}
	}
	lane_map=graphics_dp_lane_map(fdt,dp);
	/* CRLF: firmware's print library turns every newline into one, and the driver has only seen that. */
	length=(size_t)snprintf(
		config,sizeof(config),"<?xml version='1.0' encoding='utf-8'?>\r\n<DPConnectionType>%u</DPConnectionType>\r\n",
		(unsigned)connect
	);
	if(lane_map)
		length+=(size_t)snprintf(config+length,sizeof(config)-length,"<DPLaneMapping>%u</DPLaneMapping>\r\n",(unsigned)lane_map);
	if(fixed)length+=(size_t)snprintf(
		config+length,sizeof(config)-length,"<DPFixedLanedConfiguration>%u</DPFixedLanedConfiguration>\r\n",
		(unsigned)GRAPHICS_DP_FIXED_LANES
	);
	acpi_dt_info(
		"%s connect %u lanemap %u fixed %u",fdt_get_name(fdt,dp,NULL),(unsigned)connect,(unsigned)lane_map,(unsigned)fixed
	);
	graphics_add_rom_method(device,config,length,GRAPHICS_DP_ROM_METHOD,GRAPHICS_DP_ROM_NAME);
}

/*
 * { "qcom,panel-supplies", { { name, kind, microvolts, mode }, ... } }
 * The rails the display driver has to vote for itself. Kind 1 is an LDO.
 */
bool acpi_panel_add_supplies(aml_bytes*properties,const acpi_panel_rail*rails,size_t count){
	aml_bytes list,rail,pair;
	if(!count)return false;
	aml_bytes_init(&list);
	for(size_t i=0;i<count;i++){
		aml_bytes_init(&rail);
		aml_gen_string(&rail,rails[i].name);
		aml_gen_integer(&rail,GRAPHICS_SUPPLY_LDO);
		aml_gen_integer(&rail,rails[i].microvolt);
		aml_gen_integer(&rail,rails[i].mode);
		aml_gen_package(&list,4,&rail);
		aml_bytes_free(&rail);
		acpi_dt_info("panel runs from %s at %u uV, mode %u",rails[i].name,(unsigned)rails[i].microvolt,(unsigned)rails[i].mode);
	}
	aml_bytes_init(&pair);
	aml_gen_string(&pair,GRAPHICS_SUPPLIES_PROPERTY);
	aml_gen_package(&pair,count,&list);
	aml_gen_package(properties,2,&pair);
	aml_bytes_free(&pair);
	aml_bytes_free(&list);
	return true;
}

static void graphics_publish(aml_bytes*scope,acpi_dt_context*context,int mdss){
	graphics_resource entries[GRAPHICS_MAX_RESOURCES];
	const char*dependencies[GRAPHICS_DEPENDENCY_MAX];
	size_t dependency_count,count=0;
	aml_bytes device,resources,properties;
	uint64_t mdss_base,mdss_end,gpu_base,gpu_end,smmu_base,iris_base,iris_size;
	int gpu,gmu,smmu,iris,pdc;
	const void*fdt=context->fdt;
	if(acpi_dt_get_reg(fdt,mdss,0,&mdss_base,NULL))return;
	mdss_end=graphics_register_end(fdt,mdss,mdss_base,true);
	aml_bytes_init(&resources);
	aml_gen_rd_memory32_fixed(&resources,true,(uint32_t)mdss_base,(uint32_t)(mdss_end-mdss_base));
	entries[count++]=(graphics_resource){"MDP_REGS","DISPLAY"};
	if(graphics_add_interrupt(&resources,fdt,mdss,0,0))entries[count++]=(graphics_resource){"VSYNC_INTERRUPT","DISPLAY"};
	gpu=graphics_find_node(fdt,GRAPHICS_GPU_COMPATIBLE);
	gmu=graphics_find_node(fdt,GRAPHICS_GMU_COMPATIBLE);
	if(gpu>=0&&gmu>=0&&!acpi_dt_get_reg(fdt,gpu,0,&gpu_base,NULL)){
		gpu_end=graphics_register_end(fdt,gpu,gpu_base,false);
		gpu_end=graphics_register_end(fdt,gmu,gpu_end,false);
		/* The GPU's own SMMU sits inside that span and is described on its own. */
		smmu=acpi_dt_find_compatible(fdt,GRAPHICS_SMMU_COMPATIBLE);
		if(smmu>=0&&!acpi_dt_get_reg(fdt,smmu,0,&smmu_base,NULL)&&smmu_base>gpu_base&&gpu_end>smmu_base)gpu_end=smmu_base;
		aml_gen_rd_memory32_fixed(&resources,true,(uint32_t)gpu_base,(uint32_t)(gpu_end-gpu_base));
		entries[count++]=(graphics_resource){"GFX_REGS","GRAPHICS"};
		if(graphics_add_interrupt(&resources,fdt,gpu,0,graphics_gpu_interrupt_flags(fdt,gpu,gmu)))
			entries[count++]=(graphics_resource){"GFX_INTERRUPT","GRAPHICS"};
		if(graphics_add_interrupt(&resources,fdt,gmu,0,0))entries[count++]=(graphics_resource){"GMU_TO_HOST_INTERRUPT","GRAPHICS"};
		if((pdc=graphics_find_gpu_pdc(fdt))>=0){
			aml_gen_rd_memory32_fixed(&resources,true,graphics_gpu_pdc[pdc].base,graphics_gpu_pdc[pdc].size);
			entries[count++]=(graphics_resource){"GPU_PDC_REGS","GRAPHICS"};
		}
	}
	iris=graphics_find_iris(fdt);
	if(iris>=0&&!acpi_dt_get_reg(fdt,iris,0,&iris_base,&iris_size)){
		aml_gen_rd_memory32_fixed(&resources,true,(uint32_t)iris_base,(uint32_t)iris_size);
		entries[count++]=(graphics_resource){"VIDEO_REGS","VIDEO"};
		if(graphics_add_interrupt(&resources,fdt,iris,0,0))entries[count++]=(graphics_resource){"VIDEO_INTERRUPT","VIDEO"};
	}
	/* Keep the existing resource indices. Bind the XML to the same final
	 * entry in _CRS and RESI only when its controller was published. */
	acpi_panel_reset resets[ACPI_PANEL_DISPLAYS];
	size_t lengths[ACPI_PANEL_DISPLAYS]={0};
	char*xml[ACPI_PANEL_DISPLAYS];
	acpi_panel_rail rails[ACPI_PANEL_MAX_RAILS];
	size_t rail_count=0;
	for(int i=0;i<ACPI_PANEL_DISPLAYS;i++){
		xml[i]=acpi_panel_rom(fdt,i,&lengths[i],&context->namespace,&resets[i]);
		if(xml[i])rail_count=acpi_panel_rails(fdt,i,rails,rail_count);
		if(!resets[i].path)continue;
		/* GpioIo has no polarity field. The reset tag carries the active level. */
		aml_gen_rd_gpio_io(&resources,resets[i].pin,false,resets[i].path);
		entries[count++]=(graphics_resource){resets[i].name,"DISPLAY"};
	}
	aml_bytes_init(&device);
	aml_gen_name_string8(&device,"_HID",dsdt_soc_hid(fdt,GRAPHICS_HID).text);
	aml_gen_name_integer(&device,"_UID",0);
	aml_gen_alias(&device,"\\_SB.PSUB","_SUB");
	aml_gen_name_integer(&device,"_CLS",GRAPHICS_CLASS);
	dependencies[0]=GRAPHICS_PEP_PATH;
	dependency_count=1;
	graphics_add_iommu_dependency(context,mdss,dependencies,&dependency_count);
	graphics_add_iommu_dependency(context,gpu,dependencies,&dependency_count);
	graphics_add_iommu_dependency(context,iris,dependencies,&dependency_count);
	for(int i=0;i<ACPI_PANEL_DISPLAYS;i++)graphics_add_dependency(resets[i].path,dependencies,&dependency_count);
	dsdt_add_dependencies(&device,dependencies,dependency_count);
	dsdt_add_coherency(&device,fdt,mdss);
	aml_gen_name_integer(&device,"_STA",GRAPHICS_STA);
	aml_gen_current_resources(&device,&resources);
	graphics_add_resi(&device,entries,count);
	graphics_add_child_devices(&device);
	for(int i=0;i<ACPI_PANEL_DISPLAYS;i++)graphics_add_panel_rom(&device,fdt,mdss,i,xml[i],lengths[i]);
	graphics_add_pbrt(&device,fdt);
	graphics_add_dp_config(&device,fdt,mdss);
	dsdt_add_tree_compatible_id(&device);
	aml_bytes_init(&properties);
	size_t property_count=dsdt_add_standard_properties(&properties,fdt,mdss);
	if(dsdt_add_reserved_region_property(&properties,fdt,"cmd-db",NULL,"qcom,cmd-db"))property_count++;
	if(acpi_panel_add_supplies(&properties,rails,rail_count))property_count++;
	dsdt_add_device_properties_ex(&device,fdt,mdss,&properties,property_count);
	aml_bytes_free(&properties);
	dsdt_add_tree_path(&device,fdt,mdss);
	aml_gen_device(scope,GRAPHICS_NAME,&device);
	acpi_namespace_record_verbatim(&context->namespace,mdss,DSDT_SYSTEM_BUS,GRAPHICS_NAME);
	if(gpu>=0)acpi_namespace_record_verbatim(&context->namespace,gpu,DSDT_SYSTEM_BUS,GRAPHICS_NAME);
	acpi_dt_info(
		"%s is %s with %u resources (MDSS %llx-%llx)",GRAPHICS_NAME,fdt_get_name(fdt,mdss,NULL),(unsigned)count,
		(unsigned long long)mdss_base,(unsigned long long)mdss_end
	);
	aml_bytes_free(&device);
	aml_bytes_free(&resources);
}

static void mdss_add(aml_bytes*scope,acpi_dt_context*context,int node,size_t index){
	if(!acpi_dt_compatible_contains(context->fdt,node,GRAPHICS_MDSS_COMPATIBLE))return;
	if(index)return;
	graphics_publish(scope,context,node);
}

const driver_acpi_ops qcom_mdss_acpi={
	.dt_order=ACPI_DT_MDSS,
	.dt_describe=mdss_add,
};
