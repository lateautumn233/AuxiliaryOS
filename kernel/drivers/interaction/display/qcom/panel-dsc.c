// SPDX-License-Identifier: LGPL-3.0-or-later

#include<stdbool.h>
#include<string.h>
#include<libfdt.h>
#include"panel-dsc.h"

extern const uint8_t panel_embedded_data[];
extern const uint64_t panel_embedded_size;

static bool is_string_list(const char*p,int length){
	if(length<=0||p[length-1])return false;
	for(int i=0;i<length;i++){
		if(!p[i]){
			if(!i||!p[i-1])return false;
		}else if((unsigned char)p[i]<0x20||(unsigned char)p[i]>=0x7f)return false;
	}
	return true;
}

static bool value_listed(const char*list,int list_length,const char*value,int value_length){
	if(value_length<=0||list_length<=0)return false;
	if(is_string_list(value,value_length)&&(int)strlen(value)+1==value_length){
		if(!is_string_list(list,list_length))return false;
		for(int at=0;at<list_length;at+=(int)strlen(list+at)+1)
			if(!strcmp(list+at,value))return true;
		return false;
	}
	if(list_length%value_length)return false;
	for(int at=0;at<list_length;at+=value_length)
		if(!memcmp(list+at,value,(size_t)value_length))return true;
	return false;
}

static bool match_downstream(const void*description,const void*fdt,int panel){
	int node=fdt_subnode_offset(description,0,"match-downstream"),property;
	if(node<0)return false;
	fdt_for_each_property_offset(property,description,node){
		const char*name;
		int list_length,value_length;
		const char*list=fdt_getprop_by_offset(description,property,&name,&list_length);
		const char*value=list?fdt_getprop(fdt,panel,name,&value_length):NULL;
		if(value&&value_listed(list,list_length,value,value_length))return true;
	}
	return false;
}

static bool match_mainline(const void*description,const void*fdt,int panel){
	int node=fdt_subnode_offset(description,0,"match-mainline"),length;
	const char*list=node<0?NULL:fdt_getprop(description,node,"compatible",&length);
	if(!list||!is_string_list(list,length))return false;
	for(int at=0;at<length;at+=(int)strlen(list+at)+1)
		if(!fdt_node_check_compatible(fdt,panel,list+at))return true;
	return false;
}

const void*panel_description_select(const void*pack,size_t size,const void*fdt,int panel){
	if(!pack||!fdt||panel<0)return NULL;
	for(int pass=0;pass<2;pass++){
		const uint8_t*p=pack;
		size_t left=size;
		while(left>=sizeof(struct fdt_header)){
			if(fdt_check_header(p))return NULL;
			size_t n=fdt_totalsize(p),padded=(n+7)&~(size_t)7;
			if(n<sizeof(struct fdt_header)||n>left)return NULL;
			if(!fdt_node_check_compatible(p,0,"auxiliaryos,panel-description")&&
			   (pass?match_mainline(p,fdt,panel):match_downstream(p,fdt,panel)))return p;
			if(padded>=left)break;
			p+=padded,left-=padded;
		}
	}
	return NULL;
}

static uint8_t rc_value(const void*description,const char*name){
	int length;
	const fdt32_t*cell=fdt_getprop(description,0,name,&length);
	uint32_t value=cell&&length==(int)sizeof(*cell)?fdt32_to_cpu(*cell):0;
	return value<=31?(uint8_t)value:0;
}

qcom_panel_dsc_rc qcom_panel_dsc_rc_of(const void*description){
	if(!description)return (qcom_panel_dsc_rc){0};
	return (qcom_panel_dsc_rc){
		rc_value(description,"auxiliaryos,dsc-first-line-bpg-offset"),
		rc_value(description,"auxiliaryos,dsc-range-max-qp0"),
	};
}

static const panel_description_pack*pack_override;

void panel_description_set_pack(const panel_description_pack*pack){
	__atomic_store_n(&pack_override,pack,__ATOMIC_RELEASE);
}

qcom_panel_dsc_rc qcom_panel_dsc_overrides(const void*fdt,int panel){
	const panel_description_pack*pack=__atomic_load_n(&pack_override,__ATOMIC_ACQUIRE);
	if(pack)return qcom_panel_dsc_rc_of(panel_description_select(pack->data,pack->size,fdt,panel));
	return qcom_panel_dsc_rc_of(panel_description_select(panel_embedded_data,(size_t)panel_embedded_size,fdt,panel));
}

#define PANEL_PBRT_ENTRIES 256
#define PANEL_PBRT_BYTES (PANEL_PBRT_ENTRIES*2)

const uint8_t*qcom_panel_pbrt_of(const void*description,size_t*length){
	int size=0;
	const uint8_t*table;
	uint16_t prev=0;
	if(length)*length=0;
	if(!description)return NULL;
	table=fdt_getprop(description,0,"auxiliaryos,backlight-pbrt-table",&size);
	if(!table||size!=PANEL_PBRT_BYTES)return NULL;
	/* Only entry 0 may be 0 (sends DCS 51 00 00); entries must rise to 65535. */
	for(size_t i=0;i<PANEL_PBRT_ENTRIES;i++){
		uint16_t value=(uint16_t)table[i*2]|((uint16_t)table[i*2+1]<<8);
		if(!i){
			if(value)return NULL;
		}else if(!value||value<prev)return NULL;
		prev=value;
	}
	if(prev!=UINT16_MAX)return NULL;
	if(length)*length=PANEL_PBRT_BYTES;
	return table;
}

const uint8_t*qcom_panel_pbrt(const void*fdt,int panel,size_t*length){
	const panel_description_pack*pack=__atomic_load_n(&pack_override,__ATOMIC_ACQUIRE);
	if(pack)return qcom_panel_pbrt_of(panel_description_select(pack->data,pack->size,fdt,panel),length);
	return qcom_panel_pbrt_of(panel_description_select(panel_embedded_data,(size_t)panel_embedded_size,fdt,panel),length);
}

qcom_panel_chromaticity qcom_panel_chromaticity_of(const void*description){
	qcom_panel_chromaticity out={0};
	int size=0;
	const uint8_t*bytes;
	if(!description)return out;
	bytes=fdt_getprop(description,0,"auxiliaryos,edid-chromaticity",&size);
	if(!bytes||size!=(int)sizeof(out.bytes))return out;
	memcpy(out.bytes,bytes,sizeof(out.bytes));
	out.valid=true;
	out.wide_gamut=fdt_getprop(description,0,"auxiliaryos,wide-gamut",NULL)!=NULL;
	return out;
}

qcom_panel_chromaticity qcom_panel_chromaticity_get(const void*fdt,int panel){
	const panel_description_pack*pack=__atomic_load_n(&pack_override,__ATOMIC_ACQUIRE);
	if(pack)return qcom_panel_chromaticity_of(panel_description_select(pack->data,pack->size,fdt,panel));
	return qcom_panel_chromaticity_of(panel_description_select(panel_embedded_data,(size_t)panel_embedded_size,fdt,panel));
}
