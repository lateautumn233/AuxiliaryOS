/* SPDX-License-Identifier: LGPL-3.0-or-later */
/*
 * Facts the machine description states and the device tree does not. They are
 * read from the embedded set with the tree alone, so the host tool and the
 * kernel's provider publish the same tables.
 */

#include"acpi-dt.h"
#include<kernel/core/of.h>
#include<kernel/firmware/machine-description.h>
#ifndef ACPI_DT_HOST
#include<kernel/core/cmdline.h>
#include<kernel/interaction/display/display-links.h>
#endif

/* The display core's limit, which the host tool cannot include. */
#define PANEL_MAX_MM 4000U
#ifndef ACPI_DT_HOST
_Static_assert(PANEL_MAX_MM==DISPLAY_PANEL_MAX_MM,"the ACPI tables and the display core take the same panel sizes");
#endif

extern const uint8_t machine_embedded_data[];
extern const uint64_t machine_embedded_size;
static const acpi_dt_machine_pack*pack_override;

void acpi_dt_set_machine_pack(const acpi_dt_machine_pack*pack){
	__atomic_store_n(&pack_override,pack,__ATOMIC_RELEASE);
}

static bool machine_select(const void*fdt,struct machine_description_selection*selection){
	const acpi_dt_machine_pack*pack=__atomic_load_n(&pack_override,__ATOMIC_ACQUIRE);
	const char*name=NULL;
	if(pack)return !machine_description_select(pack->data,pack->size,fdt,NULL,selection,NULL);
#ifndef ACPI_DT_HOST
	char board[CMDLINE_VALUE_MAX];
	name=firmware_board_name(board,sizeof(board));
#endif
	return !machine_description_select(machine_embedded_data,(size_t)machine_embedded_size,fdt,name,selection,NULL);
}

/* The enabled live node an entry stands for, or a negative error. */
static int machine_target(const void*fdt,const struct machine_description_selection*selection,int entry){
	const void*blob=selection->blob;
	const char*match=fdt_getprop(blob,entry,"match",NULL),*name;
	int node=-FDT_ERR_NOTFOUND;
	if(match){
		size_t i=0;
		while(i<selection->fitted_count&&strcmp(selection->fitted[i],match))i++;
		if(i==selection->fitted_count)return -FDT_ERR_NOTFOUND;
	}
	if((name=fdt_getprop(blob,entry,"target-path",NULL)))node=fdt_path_offset(fdt,name);
	else if((name=fdt_getprop(blob,entry,"target-compatible",NULL))){
		node=fdt_node_offset_by_compatible(fdt,-1,name);
		if(node>=0&&fdt_node_offset_by_compatible(fdt,node,name)>=0)return -FDT_ERR_NOTFOUND;
	}
	return node>=0&&acpi_dt_is_enabled(fdt,node)?node:-FDT_ERR_NOTFOUND;
}

bool acpi_dt_described_serdev(const void*fdt,const char*compatible,acpi_dt_described_child*result){
	struct machine_description_selection selection;
	int entry;
	if(!machine_select(fdt,&selection))return false;
	const void*blob=selection.blob;
	int devices=fdt_path_offset(blob,"/devices");
	if(devices<0)return false;
	fdt_for_each_subnode(entry,blob,devices){
		int container=fdt_subnode_offset(blob,entry,"serdev-children"),child;
		if(container<0)continue;
		fdt_for_each_subnode(child,blob,container){
			if(fdt_node_check_compatible(blob,child,compatible))continue;
			int parent=machine_target(fdt,&selection,entry);
			if(parent<0)continue;
			*result=(acpi_dt_described_child){.blob=blob,.node=child,.parent=parent};
			return true;
		}
	}
	return false;
}

int acpi_dt_described_reference(const void*fdt,const acpi_dt_described_child*child,const char*property){
	const char*path=fdt_getprop(child->blob,child->node,property,NULL);
	int node=path?fdt_path_offset(fdt,path):-FDT_ERR_NOTFOUND;
	return node>=0&&acpi_dt_is_enabled(fdt,node)?node:-FDT_ERR_NOTFOUND;
}

int acpi_dt_described_section(const void*fdt,int node,const char*path,const void**blob){
	struct machine_description_selection selection;
	if(!machine_select(fdt,&selection))return -FDT_ERR_NOTFOUND;
	int section=fdt_path_offset(selection.blob,path);
	int count=section<0?0:fdt_stringlist_count(selection.blob,section,"compatible");
	for(int i=0;i<count;i++){
		const char*compatible=fdt_stringlist_get(selection.blob,section,"compatible",i,NULL);
		if(!compatible||!acpi_dt_is_compatible(fdt,node,compatible))continue;
		*blob=selection.blob;
		return section;
	}
	return -FDT_ERR_NOTFOUND;
}

bool acpi_dt_describes(const void*fdt,const char*path){
	struct machine_description_selection selection;
	return machine_select(fdt,&selection)&&fdt_path_offset(selection.blob,path)>=0;
}

int acpi_dt_described_number(const void*blob,int node,const char*property,uint32_t*value){
	int length;
	const uint32_t*cell=fdt_getprop(blob,node,property,&length);
	if(!cell)return ENOENT;
	if(length!=(int)sizeof(*cell))return EINVAL;
	*value=fdt32_to_cpu(*cell);
	return 0;
}

/* The two are one fact, of one cell each: ENOENT when the panel states neither, EINVAL when what it states is no size. */
static int panel_live_size(const void*fdt,int panel,const char*wide,const char*high,uint64_t*width,uint64_t*height){
	uint32_t w=0,h=0;
	int no_width=acpi_dt_described_number(fdt,panel,wide,&w),no_height=acpi_dt_described_number(fdt,panel,high,&h);
	if(no_width==ENOENT&&no_height==ENOENT)return ENOENT;
	if(no_width||no_height||!w||!h)return EINVAL;
	*width=w;
	*height=h;
	return 0;
}

/* The pixels of the whole panel: a dual-DSI timing gives each controller's half. */
static bool panel_pixels(const void*fdt,int panel,uint64_t*width,uint64_t*height){
	int timings=of_subnode_offset(fdt,panel,"qcom,mdss-dsi-display-timings"),length;
	int timing=timings<0?timings:fdt_first_subnode(fdt,timings);
	if(timing<0||panel_live_size(fdt,timing,"qcom,mdss-dsi-panel-width","qcom,mdss-dsi-panel-height",width,height))return false;
	if(*width>UINT16_MAX||*height>UINT16_MAX)return false;
	/* Two controllers are numbers 0 and 1, in either order. */
	const fdt32_t*links=fdt_getprop(fdt,panel,"qcom,dsi-ctrl-num",&length);
	if(links&&length==(int)(2*sizeof(*links))&&fdt32_to_cpu(links[0])<2U&&fdt32_to_cpu(links[1])<2U&&links[0]!=links[1])*width*=2U;
	return true;
}

static bool panel_find_size(const void*fdt,int panel,uint64_t*width,uint64_t*height){
	struct machine_description_selection selection;
	uint64_t columns,rows;
	int entry,r;
	r=panel_live_size(fdt,panel,"qcom,mdss-pan-physical-width-dimension","qcom,mdss-pan-physical-height-dimension",width,height);
	if(!r){
		/* Some vendors write tenths: as the DSI driver, above half the pixel count is no size in millimetres. */
		if(panel_pixels(fdt,panel,&columns,&rows)&&(*width>columns/2U||*height>rows/2U)){
			*width=*width/10U+(*width%10U>=5U);
			*height=*height/10U+(*height%10U>=5U);
		}
		return true;
	}
	if(r==ENOENT)r=panel_live_size(fdt,panel,"width-mm","height-mm",width,height);
	if(!r)return true;
	/* A tree that states half a size is not completed. */
	if(r!=ENOENT||!machine_select(fdt,&selection))return false;
	const void*blob=selection.blob;
	int devices=fdt_path_offset(blob,"/devices");
	if(devices<0)return false;
	fdt_for_each_subnode(entry,blob,devices){
		if(machine_target(fdt,&selection,entry)!=panel)continue;
		uint32_t w=0,h=0;
		int no_width=acpi_dt_described_number(blob,entry,"width-mm",&w),no_height=acpi_dt_described_number(blob,entry,"height-mm",&h);
		if(no_width==EINVAL||no_height==EINVAL){
			acpi_dt_warn("the description %s has a malformed panel size",fdt_get_name(blob,entry,NULL));
			return false;
		}
		if(no_width||no_height)continue;
		*width=w;
		*height=h;
		return true;
	}
	return false;
}

bool acpi_dt_panel_size(const void*fdt,int panel,uint64_t*width,uint64_t*height){
	*width=*height=0;
	if(panel<0||!panel_find_size(fdt,panel,width,height))return false;
	if(*width&&*height&&*width<=PANEL_MAX_MM&&*height<=PANEL_MAX_MM)return true;
	acpi_dt_warn("%s: ignoring a physical size outside 1 to %u mm",fdt_get_name(fdt,panel,NULL),PANEL_MAX_MM);
	*width=*height=0;
	return false;
}
