/* SPDX-License-Identifier: LGPL-3.0-or-later */
/* PMIC glink (PMGK), battery manager (PMBM), and charger-managed fuel gauges with UCSI. */

#ifndef ACPI_DT_HOST
#include<kernel/core/cmdline.h>
#endif
#include<kernel/soc/qcom/acpi.h>
#include<stdio.h>
#include"pmic-glink-mca-acpi.h"

#define PMGK_DEVICE_NAME "PMGK"
#define PMGK_HID "QCOMF189"
#define PMGK_STA 0x0b
#define PMGK_LINK_NAME "LKUP"
#define PMGK_LINK_PATH "\\_SB.PMGK.LKUP"
#define PMGK_PORT_METHOD "GEPT"
#define PMGK_LINK_METHOD "LKST"
#define PMBM_DEVICE_NAME "PMBM"
#define PMBM_HID "QCOMF18A"
#define PMBM_PATH "\\_SB.PMBM"
#define PMBM_LOADED_NAME "BMLD"
#define PMBM_LOADED_PATH "\\_SB.BMLD"
#define PMBM_DEPENDENCY "\\_SB.PMGK"
#define PMBM_STA_PRESENT 0x0f
#define PMBM_STA_ABSENT 0x00
#define ACPI_DEVICE_CHECK 0x01
#define AML_NULL_NAME 0x00

/* A charger-managed variant: the gauges and charge pump sit on the I2C buses. */
#define MCA_COMPATIBLE "xiaomi,mca-pmic-glink"
#define MCA_GAUGE_COMPATIBLE "ti,bq27z561"
/*
 * Windows' PMIC GLINK driver drives the last I2C device in PMGK _CRS as an
 * SC8541 charge pump, whatever it is. Only a pump it supports goes there;
 * with any other pump, or none, PMGK carries no pump I2C and asks for
 * buck-only charging through this _DSD property instead.
 */
#define MCA_MODE_PROPERTY "qcom,mca-mode"
#define MCA_MODE_BUCK_ONLY "buck-only"
#define MCA_PD_LAYOUT_PROPERTY "qcom,mca-pd-layout"
#define MCA_PD_LAYOUT_21014 "pd-21014"
#define MCA_FIXED_PD_MV_PROPERTY "qcom,mca-fixed-pd-mv"
#define MCA_FIXED_PD_MA_PROPERTY "qcom,mca-fixed-pd-ma"
#define MCA_CELL_PROFILE_PROPERTY "qcom,mca-cell-profile"
#define MCA_CELL_PROFILE_ATL_BUCK_V1 "atl-buck-v1"
#define MCA_SC8585_FIXED_PD_MV 5000U
#define MCA_SC8585_FIXED_PD_MA 1600U
static const char*const mca_supported_pumps[]={"southchip,sc8541"};
static const char*const mca_other_pumps[]={"sc8585_master","southchip,sc8585"};
#define MCA_MAX_GAUGES 2
#define MCA_DEFAULT_SPEED 100000
#define PMGK_MAX_DEPS 8
#define UCSI_GLINK_COMPATIBLE "qcom,ucsi-glink"
#define ALTMODE_GLINK_COMPATIBLE "qcom,altmode-glink"
#define ALTMODE_DEVICE_NAME "UCS0"
#define ALTMODE_PATH "\\_SB.UCS0"
#define ALTMODE_HID "CLFN000C"
#define ALTMODE_BUFFER "PANB"
#define ALTMODE_BUFFER_PATH "\\_SB.UCS0.PANB"
#define ALTMODE_BUFFER_SIZE 16
#define ALTMODE_NOTIFY_METHOD "UPAN"
#define ALTMODE_READ_METHOD "GPAN"
#define ALTMODE_ACK_METHOD "PACK"
#define ALTMODE_CHANGED 0x80
#define GAUGE_HID "CLFN0007"
/* Reserved (node not emitted yet) for standalone SC8585 master; CLFN000B/000C are used on mainline. */
/* #define SC8585_MASTER_HID "CLFN000D" */
#define GAUGE_DEVICE_PREFIX "BAT"
#define GAUGE_STA 0x1f

#define UCSI_DEVICE_NAME "UCSI"
#define UCSI_PATH "\\_SB.UCSI"
#define UCSI_HID "USBC000"
#define UCSI_STA_PRESENT 0x0f
#define UCSI_STA_ABSENT 0x00
#define UCSI_GENERATION_NAME "LGEN"
#define UCSI_LOCK_NAME "LMTX"
#define UCSI_LOCK_WAIT 0xffff
#define UCSI_READ_REPLY_METHOD "RDMB"
#define UCSI_READ_REPLY_PATH "\\_SB.PMGK.RDMB"
#define UCSI_MESSAGE_SIZE 0x10
#define UCSI_STATUS_INDEX 0
#define UCSI_DATA_LENGTH_INDEX 7
#define AML_OBJECT_TYPE_BUFFER 3
#define UCSI_CID "PNP0CA0"
#define UCSI_CONNECTOR_NAME "UCN0"
#define UCSI_DSM_UUID "6f8398c2-7ca4-11e4-ad36-631042b5008f"
#define UCSI_DEPENDENCY "\\_SB.PMGK"
#define UCSI_MAILBOX_REGION "USBC"
#define UCSI_MAILBOX_SIZE 0x30
#define UCSI_TRANSFER_SIZE 0x32
#define UCSI_ABD_PORT 0x03
#define UCSI_ABD_REGION "\\_SB.ABD.ROP1"
#define UCSI_ABD_CONTROLLER "\\_SB.ABD"
#define UCSI_ABD_FIELD "UCSI"
#define UCSI_ABD_PATH "\\_SB.PMGK.UCSI"
#define UCSI_PMGK_BUFFER "UBUF"
#define UCSI_DEVICE_BUFFER "BUFF"
#define UCSI_NOTIFY_METHOD "USBN"
#define UCSI_WRITE_METHOD "OPMW"
#define UCSI_READ_METHOD "OPMR"

static const struct{
	const char*name;
	uint32_t bit;
	uint32_t bits;
}ucsi_buffer_fields[]={
	{"BSTA",0,8},
	{"BSIZ",8,8},
	{"BVER",16,16},
	{"BCCI",48,32},
	{"BCTL",80,64},
	{"BMGI",144,128},
	{"BMGO",272,128},
};

static const aml_field_unit ucsi_mailbox[]={
	{"VERS",16},
	{"RESV",16},
	{"CCI_",32},
	{"CTRL",64},
	{"MSGI",128},
	{"MSGO",128},
};

static const uint8_t ucsi_dsm_functions[]={0x0f};

/* Present once the link is up or the device was seen before. */
static void pmic_glink_add_link_gated_status(aml_bytes*device,const char*loaded_path){
	aml_bytes body,then,link,loaded,null,either,one,predicate,present,absent;
	aml_bytes_init(&body);
	aml_bytes_init(&then);
	aml_bytes_init(&link);
	aml_bytes_init(&loaded);
	aml_bytes_init(&null);
	aml_bytes_init(&either);
	aml_bytes_init(&one);
	aml_bytes_init(&predicate);
	aml_bytes_init(&present);
	aml_bytes_init(&absent);
	aml_gen_name_ref(&link,PMGK_LINK_PATH);
	aml_gen_name_ref(&loaded,loaded_path);
	aml_bytes_append_byte(&null,AML_NULL_NAME);
	aml_gen_integer(&one,1);
	aml_gen_integer(&present,PMBM_STA_PRESENT);
	aml_gen_integer(&absent,PMBM_STA_ABSENT);
	aml_gen_or(&either,&link,&loaded,&null);
	aml_gen_equal(&predicate,&either,&one);
	aml_gen_store(&then,&one,&loaded);
	aml_gen_return(&then,&present);
	aml_gen_if_else(&body,&predicate,&then,NULL);
	aml_gen_return(&body,&absent);
	aml_gen_method(device,"_STA",0,false,&body);
	aml_bytes_free(&absent);
	aml_bytes_free(&present);
	aml_bytes_free(&predicate);
	aml_bytes_free(&one);
	aml_bytes_free(&either);
	aml_bytes_free(&null);
	aml_bytes_free(&loaded);
	aml_bytes_free(&link);
	aml_bytes_free(&then);
	aml_bytes_free(&body);
}

static void ucsi_store_name(aml_bytes*body,const char*source,const char*target){
	aml_bytes from,to;
	aml_bytes_init(&from);
	aml_gen_name_ref(&from,source);
	aml_bytes_init(&to);
	aml_gen_name_ref(&to,target);
	aml_gen_store(body,&from,&to);
	aml_bytes_free(&to);
	aml_bytes_free(&from);
}

static void ucsi_add_transfer_buffer(aml_bytes*device,const char*name){
	aml_bytes value,source;
	aml_bytes_init(&value);
	aml_gen_sized_buffer(&value,UCSI_TRANSFER_SIZE);
	aml_gen_name_bytes(device,name,&value);
	aml_bytes_free(&value);
	for(size_t i=0;i<ARRAY_SIZE(ucsi_buffer_fields);i++){
		aml_bytes_init(&source);
		aml_gen_name_ref(&source,name);
		aml_gen_create_field(device,&source,ucsi_buffer_fields[i].bit,ucsi_buffer_fields[i].bits,ucsi_buffer_fields[i].name);
		aml_bytes_free(&source);
	}
}

static void ucsi_return_integer(aml_bytes*body,uint64_t value){
	aml_bytes result;
	aml_bytes_init(&result);
	aml_gen_integer(&result,value);
	aml_gen_return(body,&result);
	aml_bytes_free(&result);
}

static void ucsi_store_integer(aml_bytes*body,uint64_t value,const char*target){
	aml_bytes from,to;
	aml_bytes_init(&from);
	aml_gen_integer(&from,value);
	aml_bytes_init(&to);
	aml_gen_name_ref(&to,target);
	aml_gen_store(body,&from,&to);
	aml_bytes_free(&to);
	aml_bytes_free(&from);
}

static void ucsi_store_empty_message(aml_bytes*body,const char*target){
	aml_bytes from,to;
	aml_bytes_init(&from);
	aml_gen_sized_buffer(&from,UCSI_MESSAGE_SIZE);
	aml_bytes_init(&to);
	aml_gen_name_ref(&to,target);
	aml_gen_store(body,&from,&to);
	aml_bytes_free(&to);
	aml_bytes_free(&from);
}

static void ucsi_store_name_local(aml_bytes*body,const char*source,uint8_t local){
	aml_bytes from,to;
	aml_bytes_init(&from);
	aml_gen_name_ref(&from,source);
	aml_bytes_init(&to);
	aml_gen_local(&to,local);
	aml_gen_store(body,&from,&to);
	aml_bytes_free(&to);
	aml_bytes_free(&from);
}

static void ucsi_store_local_name(aml_bytes*body,uint8_t local,const char*target){
	aml_bytes from,to;
	aml_bytes_init(&from);
	aml_gen_local(&from,local);
	aml_bytes_init(&to);
	aml_gen_name_ref(&to,target);
	aml_gen_store(body,&from,&to);
	aml_bytes_free(&to);
	aml_bytes_free(&from);
}

static void ucsi_return_zero_unless(aml_bytes*body,const aml_bytes*predicate){
	aml_bytes then;
	aml_bytes_init(&then);
	ucsi_return_integer(&then,0);
	aml_gen_if_else(body,predicate,&then,NULL);
	aml_bytes_free(&then);
}

static void ucsi_reject_local(aml_bytes*body,void(*probe)(aml_bytes*,const aml_bytes*),uint64_t expected,bool greater){
	aml_bytes local,measured,limit,predicate;
	aml_bytes_init(&local);
	aml_gen_local(&local,0);
	aml_bytes_init(&measured);
	probe(&measured,&local);
	aml_bytes_init(&limit);
	aml_gen_integer(&limit,expected);
	aml_bytes_init(&predicate);
	if(greater)aml_gen_greater(&predicate,&measured,&limit);
	else aml_gen_not_equal(&predicate,&measured,&limit);
	ucsi_return_zero_unless(body,&predicate);
	aml_bytes_free(&predicate);
	aml_bytes_free(&limit);
	aml_bytes_free(&measured);
	aml_bytes_free(&local);
}

static void ucsi_status_byte(aml_bytes*bytes,const aml_bytes*source){
	aml_gen_byte_at(bytes,source,UCSI_STATUS_INDEX);
}

static void ucsi_data_length_byte(aml_bytes*bytes,const aml_bytes*source){
	aml_gen_byte_at(bytes,source,UCSI_DATA_LENGTH_INDEX);
}

/* Publishes a mailbox reply only if the link stayed up and unchanged while the bus read ran. */
static void ucsi_add_read_reply(aml_bytes*device){
	aml_bytes body,predicate,link,local,arg,generation,same,then,notify,object,value;
	aml_bytes_init(&body);
	aml_gen_acquire(&body,UCSI_LOCK_NAME,UCSI_LOCK_WAIT);
	ucsi_store_name_local(&body,UCSI_GENERATION_NAME,1);
	ucsi_store_name_local(&body,PMGK_LINK_NAME,2);
	aml_gen_release(&body,UCSI_LOCK_NAME);
	aml_bytes_init(&local);
	aml_gen_local(&local,2);
	aml_bytes_init(&predicate);
	aml_gen_lnot(&predicate,&local);
	ucsi_return_zero_unless(&body,&predicate);
	aml_bytes_free(&predicate);
	aml_bytes_free(&local);
	ucsi_store_name_local(&body,UCSI_ABD_FIELD,0);
	ucsi_reject_local(&body,aml_gen_object_type,AML_OBJECT_TYPE_BUFFER,false);
	ucsi_reject_local(&body,aml_gen_size_of,UCSI_TRANSFER_SIZE,false);
	ucsi_reject_local(&body,ucsi_status_byte,0,false);
	ucsi_reject_local(&body,ucsi_data_length_byte,UCSI_MESSAGE_SIZE,true);
	aml_gen_acquire(&body,UCSI_LOCK_NAME,UCSI_LOCK_WAIT);
	aml_bytes_init(&then);
	aml_bytes_init(&arg);
	aml_gen_arg(&arg,0);
	aml_bytes_init(&predicate);
	aml_gen_lnot(&predicate,&arg);
	aml_bytes_init(&notify);
	ucsi_store_local_name(&notify,0,UCSI_PATH "." UCSI_DEVICE_BUFFER);
	aml_gen_if_else(&then,&predicate,&notify,NULL);
	aml_bytes_free(&notify);
	aml_bytes_free(&predicate);
	ucsi_store_local_name(&then,0,UCSI_PMGK_BUFFER);
	ucsi_store_name(&then,"BVER",UCSI_PATH ".VERS");
	ucsi_store_name(&then,"BMGI",UCSI_PATH ".MSGI");
	ucsi_store_name(&then,"BCCI",UCSI_PATH ".CCI_");
	aml_bytes_init(&notify);
	aml_bytes_init(&object);
	aml_gen_name_ref(&object,UCSI_PATH);
	aml_bytes_init(&value);
	aml_gen_arg(&value,1);
	aml_gen_notify(&notify,&object,&value);
	aml_gen_if_else(&then,&arg,&notify,NULL);
	aml_bytes_free(&value);
	aml_bytes_free(&object);
	aml_bytes_free(&notify);
	aml_bytes_free(&arg);
	aml_bytes_init(&link);
	aml_gen_name_ref(&link,PMGK_LINK_NAME);
	aml_bytes_init(&local);
	aml_gen_local(&local,1);
	aml_bytes_init(&generation);
	aml_gen_name_ref(&generation,UCSI_GENERATION_NAME);
	aml_bytes_init(&same);
	aml_gen_equal(&same,&local,&generation);
	aml_bytes_init(&predicate);
	aml_gen_land(&predicate,&link,&same);
	aml_gen_if_else(&body,&predicate,&then,NULL);
	aml_bytes_free(&predicate);
	aml_bytes_free(&same);
	aml_bytes_free(&generation);
	aml_bytes_free(&local);
	aml_bytes_free(&link);
	aml_bytes_free(&then);
	aml_gen_release(&body,UCSI_LOCK_NAME);
	ucsi_return_integer(&body,0);
	aml_gen_method(device,UCSI_READ_REPLY_METHOD,2,true,&body);
	aml_bytes_free(&body);
}

static void ucsi_call_read_reply(aml_bytes*bytes,bool notify,bool pass_argument){
	aml_gen_name_ref(bytes,UCSI_READ_REPLY_PATH);
	aml_gen_integer(bytes,notify?1:0);
	if(pass_argument)aml_gen_arg(bytes,0);
	else aml_gen_integer(bytes,0);
}

/* The PMGK side of UCSI: the charger's mailbox over the ABD I2C region. */
static void ucsi_add_pmic_glink_part(aml_bytes*device){
	aml_bytes connection,body,call;
	aml_bytes_init(&connection);
	aml_gen_rd_i2c(&connection,UCSI_ABD_PORT,0,UCSI_ABD_CONTROLLER);
	aml_gen_connection_field(
		device,UCSI_ABD_REGION,AML_FIELD_ACCESS_BUFFER,&connection,
		AML_FIELD_ACCESS_BUFFER,AML_FIELD_ATTRIB_RAW_BYTES,UCSI_MAILBOX_SIZE,
		UCSI_ABD_FIELD,UCSI_MAILBOX_SIZE*8
	);
	aml_bytes_free(&connection);
	ucsi_add_transfer_buffer(device,UCSI_PMGK_BUFFER);
	ucsi_add_read_reply(device);
	aml_bytes_init(&body);
	aml_bytes_init(&call);
	ucsi_call_read_reply(&call,true,true);
	aml_gen_return(&body,&call);
	aml_bytes_free(&call);
	aml_gen_method(device,UCSI_NOTIFY_METHOD,1,false,&body);
	aml_bytes_free(&body);
}

static void ucsi_add_transfer_method(aml_bytes*device,const char*name,bool write){
	aml_bytes body,link,predicate,call;
	aml_bytes_init(&body);
	if(write){
		aml_bytes_init(&link);
		aml_gen_name_ref(&link,PMGK_LINK_PATH);
		aml_bytes_init(&predicate);
		aml_gen_lnot(&predicate,&link);
		ucsi_return_zero_unless(&body,&predicate);
		aml_bytes_free(&predicate);
		aml_bytes_free(&link);
		ucsi_store_name(&body,"CTRL","BCTL");
		ucsi_store_name(&body,"MSGO","BMGO");
		ucsi_store_name(&body,UCSI_DEVICE_BUFFER,UCSI_ABD_PATH);
		ucsi_return_integer(&body,0);
	}else{
		aml_bytes_init(&call);
		ucsi_call_read_reply(&call,false,false);
		aml_gen_return(&body,&call);
		aml_bytes_free(&call);
	}
	aml_gen_method(device,name,0,false,&body);
	aml_bytes_free(&body);
}

/* Present only while the PMIC link is up. */
static void ucsi_add_status(aml_bytes*device){
	aml_bytes body,link,then;
	aml_bytes_init(&body);
	aml_bytes_init(&link);
	aml_gen_name_ref(&link,PMGK_LINK_PATH);
	aml_bytes_init(&then);
	ucsi_return_integer(&then,UCSI_STA_PRESENT);
	aml_gen_if_else(&body,&link,&then,NULL);
	ucsi_return_integer(&body,UCSI_STA_ABSENT);
	aml_gen_method(device,"_STA",0,false,&body);
	aml_bytes_free(&then);
	aml_bytes_free(&link);
	aml_bytes_free(&body);
}
static bool ucsi_reserve_mailbox(acpi_dt_context*context,uint64_t*mailbox){
	int error=context->services.reserve_page?context->services.reserve_page(context->services.context,mailbox):ENOSYS;
	if(!error&&*mailbox>UINT32_MAX)error=ERANGE;
	if(error)acpi_dt_warn("no mailbox page for %s: %d",UCSI_DEVICE_NAME,error);
	return !error;
}

static void ucsi_add(aml_bytes*scope,uint64_t mailbox){
	static const aml_dsm_function functions[]={
		{.function=0,.kind=AML_DSM_RETURN_BUFFER,.bytes=ucsi_dsm_functions,.size=sizeof(ucsi_dsm_functions)},
		{.function=1,.kind=AML_DSM_RETURN_METHOD,.method=UCSI_WRITE_METHOD},
		{.function=2,.kind=AML_DSM_RETURN_METHOD,.method=UCSI_READ_METHOD},
		{.function=3,.kind=AML_DSM_RETURN_INTEGER,.value=0},
		{.function=4,.kind=AML_DSM_RETURN_INTEGER,.value=1},
	};
	aml_bytes device,connector,resources;
	aml_bytes_init(&device);
	aml_gen_name_string8(&device,"_HID",UCSI_HID);
	aml_gen_name_string8(&device,"_CID",UCSI_CID);
	aml_gen_name_integer(&device,"_UID",0);
	dsdt_add_dependency(&device,UCSI_DEPENDENCY);
	ucsi_add_status(&device);
	aml_bytes_init(&connector);
	aml_gen_name_integer(&connector,"_ADR",0);
#if defined(CONFIG_USB_DWC3)
	usb_add_port_capabilities(&connector);
#endif
	aml_gen_device(&device,UCSI_CONNECTOR_NAME,&connector);
	aml_bytes_free(&connector);
	aml_bytes_init(&resources);
	aml_gen_rd_memory32_fixed(&resources,true,(uint32_t)mailbox,UCSI_MAILBOX_SIZE);
	aml_gen_current_resources(&device,&resources);
	aml_bytes_free(&resources);
	aml_gen_operation_region(&device,UCSI_MAILBOX_REGION,0,mailbox,UCSI_MAILBOX_SIZE);
	aml_gen_field_units(&device,UCSI_MAILBOX_REGION,AML_FIELD_ACCESS_BYTE,ucsi_mailbox,ARRAY_SIZE(ucsi_mailbox));
	ucsi_add_transfer_buffer(&device,UCSI_DEVICE_BUFFER);
	ucsi_add_transfer_method(&device,UCSI_WRITE_METHOD,true);
	ucsi_add_transfer_method(&device,UCSI_READ_METHOD,false);
	aml_gen_dsm(&device,UCSI_DSM_UUID,functions,ARRAY_SIZE(functions));
	aml_gen_device(scope,UCSI_DEVICE_NAME,&device);
	aml_bytes_free(&device);
	acpi_dt_info("%s is %s, mailbox 0x%llx",UCSI_DEVICE_NAME,UCSI_HID,(unsigned long long)mailbox);
}

static const uint8_t pmgk_ports[]={0x03,0x04,0x06};

static const char*const pmgk_dependencies[]={"\\_SB.GLNK","\\_SB.ABD"};

static bool pmic_glink_add_i2c_device(aml_bytes*resources,acpi_dt_context*context,int node,const char**dependencies,size_t*count){
	uint64_t address,speed;
	size_t i;
	int bus=acpi_dt_parent(context->fdt,node);
	const char*path=acpi_namespace_lookup(&context->namespace,bus);
	if(!path||acpi_dt_get_integer(context->fdt,node,"reg",&address)||address>UINT16_MAX)return false;
	if(acpi_dt_get_integer(context->fdt,bus,"clock-frequency",&speed)||!speed||speed>UINT32_MAX)speed=MCA_DEFAULT_SPEED;
	aml_gen_rd_i2c(resources,(uint16_t)address,(uint32_t)speed,path);
	for(i=0;i<*count;i++)if(!strcmp(dependencies[i],path))break;
	if(i==*count&&*count<PMGK_MAX_DEPS)dependencies[(*count)++]=path;
	acpi_dt_info("%s 0x%llx on %s",fdt_get_name(context->fdt,node,NULL),(unsigned long long)address,path);
	return true;
}

/* The first enabled node of any listed compatible, or -1. */
static int mca_find_pump(acpi_dt_context*context,const char*const*compatibles,size_t count){
	for(size_t i=0;i<count;i++)
		for(int node=acpi_dt_next_compatible(context->fdt,-1,compatibles[i]);node>=0;
			node=acpi_dt_next_compatible(context->fdt,node,compatibles[i]))
			if(acpi_dt_is_enabled(context->fdt,node))return node;
	return -1;
}

/* The gauge sharing the pump's bus is the primary one. */
static size_t pmic_glink_find_gauges(acpi_dt_context*context,int*gauges,int*pump){
	size_t gauge_count=0;
	*pump=mca_find_pump(context,mca_supported_pumps,ARRAY_SIZE(mca_supported_pumps));
	for(
		int node=acpi_dt_next_compatible(context->fdt,-1,MCA_GAUGE_COMPATIBLE);node>=0&&gauge_count<MCA_MAX_GAUGES;
		node=acpi_dt_next_compatible(context->fdt,node,MCA_GAUGE_COMPATIBLE)
	)if(acpi_dt_is_enabled(context->fdt,node))gauges[gauge_count++]=node;
	if(gauge_count>1&&*pump>=0&&acpi_dt_parent(context->fdt,gauges[1])==acpi_dt_parent(context->fdt,*pump)){
		int swap=gauges[0];
		gauges[0]=gauges[1];
		gauges[1]=swap;
	}
	return gauge_count;
}

static void pmic_glink_add_gauges(aml_bytes*scope,acpi_dt_context*context){
	int gauges[MCA_MAX_GAUGES],pump;
	const char*dependencies[PMGK_MAX_DEPS];
	aml_bytes device,resources;
	char name[5];
	size_t gauge_count=pmic_glink_find_gauges(context,gauges,&pump);
	for(size_t i=0;i<gauge_count;i++){
		size_t count=0;
		aml_bytes_init(&resources);
		if(!pmic_glink_add_i2c_device(&resources,context,gauges[i],dependencies,&count)){
			aml_bytes_free(&resources);
			continue;
		}
		snprintf(name,sizeof(name),"%s%u",GAUGE_DEVICE_PREFIX,(unsigned)i);
		aml_bytes_init(&device);
		aml_gen_name_string8(&device,"_HID",GAUGE_HID);
		aml_gen_name_integer(&device,"_UID",i);
		aml_gen_name_integer(&device,"_STA",GAUGE_STA);
		dsdt_add_dependencies(&device,dependencies,count);
		aml_gen_current_resources(&device,&resources);
		dsdt_add_tree_path(&device,context->fdt,gauges[i]);
		aml_gen_device(scope,name,&device);
		acpi_dt_info("%s is %s for %s",name,GAUGE_HID,fdt_get_name(context->fdt,gauges[i],NULL));
		aml_bytes_free(&device);
		aml_bytes_free(&resources);
	}
}

/*
 * pmic_glink.sc8585_i2c=1: also hand the SC8585 to PMGK as an I2C resource, so
 * its Windows driver can set the pump's VBUS OVP before a 9 V request. Off by
 * default: qcpmicglink8750 up to 5483.538 refuses to start with any I2C
 * resource. The board stays buck-only either way.
 */
bool pmic_glink_sc8585_i2c;
#ifndef ACPI_DT_HOST
REGISTER_CMDLINE(pmic_glink_sc8585_i2c){
	.key="pmic_glink.sc8585_i2c=",.type=cmd_cb_bool,
	.target.boolean=&pmic_glink_sc8585_i2c,.val_len=sizeof(pmic_glink_sc8585_i2c),
};
#endif

/* *buck_only: no supported pump went into the resources. *sc8585_pd: Warsaw SC8585 PD layout/caps. */
static bool pmic_glink_add_mca_resources(aml_bytes*resources,acpi_dt_context*context,const char**dependencies,size_t*count,
	bool*buck_only,bool*sc8585_pd){
	int gauges[MCA_MAX_GAUGES],pump;
	*buck_only=false;
	*sc8585_pd=false;
	if(!pmic_glink_find_gauges(context,gauges,&pump))return false;
	if(pump>=0&&!pmic_glink_add_i2c_device(resources,context,pump,dependencies,count)){
		acpi_dt_warn("%s is not on a published bus",fdt_get_name(context->fdt,pump,NULL));
		pump=-1;
	}
	if(pump<0){
		int other=mca_find_pump(context,mca_other_pumps,ARRAY_SIZE(mca_other_pumps));
		*buck_only=true;
		*sc8585_pd=other>=0;
		acpi_dt_info("%s: charge pump %s not supported, %s",PMGK_DEVICE_NAME,
			other>=0?fdt_get_name(context->fdt,other,NULL):"absent or",MCA_MODE_BUCK_ONLY);
		if(pmic_glink_sc8585_i2c&&other>=0&&!pmic_glink_add_i2c_device(resources,context,other,dependencies,count))
			acpi_dt_warn("%s is not on a published bus",fdt_get_name(context->fdt,other,NULL));
	}
	return true;
}

static void pmic_glink_append_str_prop(aml_bytes*properties,size_t*count,const char*key,const char*value){
	aml_bytes pair;
	aml_bytes_init(&pair);
	aml_gen_string(&pair,key);
	aml_gen_string(&pair,value);
	aml_gen_package(properties,2,&pair);
	aml_bytes_free(&pair);
	(*count)++;
}

static void pmic_glink_append_int_prop(aml_bytes*properties,size_t*count,const char*key,uint64_t value){
	aml_bytes pair;
	aml_bytes_init(&pair);
	aml_gen_string(&pair,key);
	aml_gen_integer(&pair,value);
	aml_gen_package(properties,2,&pair);
	aml_bytes_free(&pair);
	(*count)++;
}

/*
 * pmic_glink.atl_cell=1 declares the ATL cell on a stock tree, whose nodes do
 * not name it; the Windows driver then charges by that cell's table.
 */
static bool pmic_glink_atl_cell;
#ifndef ACPI_DT_HOST
REGISTER_CMDLINE(pmic_glink_atl_cell){
	.key="pmic_glink.atl_cell=",.type=cmd_cb_bool,
	.target.boolean=&pmic_glink_atl_cell,.val_len=sizeof(pmic_glink_atl_cell),
};
#endif

/* A separate test tree opts in after its cell and active Android table are verified. */
static const char*pmic_glink_cell_profile(acpi_dt_context*context,int node){
	int length,gauges[MCA_MAX_GAUGES],pump;
	uint64_t address;
	const char*profile=acpi_dt_getprop(context->fdt,node,MCA_CELL_PROFILE_PROPERTY,&length);
	if(!profile&&pmic_glink_atl_cell){
		profile=MCA_CELL_PROFILE_ATL_BUCK_V1;
		length=sizeof(MCA_CELL_PROFILE_ATL_BUCK_V1);
	}
	if(!profile)return NULL;
	if(length!=sizeof(MCA_CELL_PROFILE_ATL_BUCK_V1)||
		memcmp(profile,MCA_CELL_PROFILE_ATL_BUCK_V1,sizeof(MCA_CELL_PROFILE_ATL_BUCK_V1))){
		acpi_dt_warn("%s: unsupported cell profile",PMGK_DEVICE_NAME);
		return NULL;
	}
	if(pmic_glink_find_gauges(context,gauges,&pump)!=1||
		!acpi_namespace_lookup(&context->namespace,acpi_dt_parent(context->fdt,gauges[0]))||
		acpi_dt_get_integer(context->fdt,gauges[0],"reg",&address)||address!=0x55){
		acpi_dt_warn("%s: cell profile requires one published BQ27Z561 at 0x55",PMGK_DEVICE_NAME);
		return NULL;
	}
	return MCA_CELL_PROFILE_ATL_BUCK_V1;
}

/*
 * _DSD: buck-only marker and the described fixed PD supply. When the machine
 * description has no pmic-glink section, Warsaw SC8585 still declares the
 * pd-21014 layout and Phase 1 5V/1.6A caps, and an opted-in cell profile.
 */
static void pmic_glink_add_buck_only(aml_bytes*device,acpi_dt_context*context,int node,bool sc8585_pd){
	aml_bytes properties;
	size_t count=0,described;
	aml_bytes_init(&properties);
	pmic_glink_append_str_prop(&properties,&count,MCA_MODE_PROPERTY,MCA_MODE_BUCK_ONLY);
	described=pmic_glink_mca_fixed_pd_properties(&properties,context->fdt,node);
	count+=described;
	if(!described&&sc8585_pd&&!acpi_dt_describes(context->fdt,"/pmic-glink")){
		pmic_glink_append_str_prop(&properties,&count,MCA_PD_LAYOUT_PROPERTY,MCA_PD_LAYOUT_21014);
		pmic_glink_append_int_prop(&properties,&count,MCA_FIXED_PD_MV_PROPERTY,MCA_SC8585_FIXED_PD_MV);
		pmic_glink_append_int_prop(&properties,&count,MCA_FIXED_PD_MA_PROPERTY,MCA_SC8585_FIXED_PD_MA);
		const char*profile=pmic_glink_cell_profile(context,node);
		if(profile)pmic_glink_append_str_prop(&properties,&count,MCA_CELL_PROFILE_PROPERTY,profile);
	}
	dsdt_add_properties(device,&properties,count);
	aml_bytes_free(&properties);
}

/* What the driver needs before it lets the pump charge above 5 V. */
static void pmic_glink_add_charge_policy(aml_bytes*device,const void*fdt){
	aml_bytes properties;
	aml_bytes_init(&properties);
	size_t count=pmic_glink_mca_charge_properties(&properties,fdt);
	dsdt_add_properties(device,&properties,count);
	aml_bytes_free(&properties);
}

static void pmic_glink_add_ports(aml_bytes*device){
	aml_bytes body,value;
	aml_bytes_init(&body);
	aml_bytes_init(&value);
	aml_gen_buffer(&value,pmgk_ports,sizeof(pmgk_ports));
	aml_gen_return(&body,&value);
	aml_gen_method(device,PMGK_PORT_METHOD,0,false,&body);
	aml_bytes_free(&value);
	aml_bytes_free(&body);
}

static void pmic_glink_add_link_state(aml_bytes*device,const char*waiter,const char*second){
	aml_bytes body,arg,link,battery,other,check,zero;
	aml_bytes_init(&body);
	aml_bytes_init(&arg);
	aml_bytes_init(&link);
	aml_bytes_init(&battery);
	aml_bytes_init(&other);
	aml_bytes_init(&check);
	aml_bytes_init(&zero);
	aml_gen_arg(&arg,0);
	aml_gen_name_ref(&link,PMGK_LINK_PATH);
	aml_gen_name_ref(&battery,waiter);
	aml_gen_integer(&check,ACPI_DEVICE_CHECK);
	aml_gen_integer(&zero,0);
	aml_gen_store(&body,&arg,&link);
	aml_gen_notify(&body,&battery,&check);
	if(second){
		aml_gen_name_ref(&other,second);
		aml_gen_notify(&body,&other,&check);
	}
	aml_bytes_free(&other);
	aml_gen_return(&body,&zero);
	aml_gen_method(device,PMGK_LINK_METHOD,1,false,&body);
	aml_bytes_free(&zero);
	aml_bytes_free(&check);
	aml_bytes_free(&battery);
	aml_bytes_free(&link);
	aml_bytes_free(&arg);
	aml_bytes_free(&body);
}

/* Link changes bump LGEN under LMTX; a lost link drops the last PPM reply first. */
static void ucsi_add_link_state(aml_bytes*device,const char*waiter,const char*second){
	aml_bytes body,arg,zero,up,local,was,changed,then,lost,generation,link,object,check;
	aml_gen_name_integer(device,UCSI_GENERATION_NAME,0);
	aml_gen_mutex(device,UCSI_LOCK_NAME,0);
	aml_bytes_init(&body);
	aml_gen_acquire(&body,UCSI_LOCK_NAME,UCSI_LOCK_WAIT);
	aml_bytes_init(&arg);
	aml_gen_arg(&arg,0);
	aml_bytes_init(&zero);
	aml_gen_integer(&zero,0);
	aml_bytes_init(&up);
	aml_gen_not_equal(&up,&arg,&zero);
	aml_bytes_init(&local);
	aml_gen_local(&local,0);
	aml_gen_store(&body,&up,&local);
	aml_bytes_init(&link);
	aml_gen_name_ref(&link,PMGK_LINK_NAME);
	aml_bytes_init(&was);
	aml_gen_not_equal(&was,&link,&zero);
	aml_bytes_init(&changed);
	aml_gen_not_equal(&changed,&was,&local);
	aml_bytes_init(&then);
	aml_bytes_init(&generation);
	aml_gen_name_ref(&generation,UCSI_GENERATION_NAME);
	aml_gen_increment(&then,&generation);
	aml_bytes_init(&lost);
	ucsi_store_integer(&lost,0,UCSI_PATH ".CCI_");
	ucsi_store_empty_message(&lost,UCSI_PATH ".MSGI");
	ucsi_store_integer(&lost,0,UCSI_PATH ".BCCI");
	ucsi_store_empty_message(&lost,UCSI_PATH ".BMGI");
	aml_bytes_free(&up);
	aml_bytes_init(&up);
	aml_gen_lnot(&up,&local);
	aml_gen_if_else(&then,&up,&lost,NULL);
	aml_gen_if_else(&body,&changed,&then,NULL);
	aml_gen_store(&body,&arg,&link);
	aml_gen_release(&body,UCSI_LOCK_NAME);
	aml_bytes_init(&object);
	aml_gen_name_ref(&object,waiter);
	aml_bytes_init(&check);
	aml_gen_integer(&check,ACPI_DEVICE_CHECK);
	aml_gen_notify(&body,&object,&check);
	if(second){
		aml_bytes_free(&object);
		aml_bytes_init(&object);
		aml_gen_name_ref(&object,second);
		aml_gen_notify(&body,&object,&check);
	}
	ucsi_return_integer(&body,0);
	aml_gen_method(device,PMGK_LINK_METHOD,1,false,&body);
	aml_bytes_free(&check);
	aml_bytes_free(&object);
	aml_bytes_free(&lost);
	aml_bytes_free(&generation);
	aml_bytes_free(&then);
	aml_bytes_free(&changed);
	aml_bytes_free(&was);
	aml_bytes_free(&link);
	aml_bytes_free(&local);
	aml_bytes_free(&up);
	aml_bytes_free(&zero);
	aml_bytes_free(&arg);
	aml_bytes_free(&body);
}

static int pmic_glink_node;

static bool pmic_glink_has_child(const void*fdt,int node,const char*compatible){
	int child;
	fdt_for_each_subnode(child,fdt,node)
		if(acpi_dt_is_compatible(fdt,child,compatible)&&acpi_dt_is_enabled(fdt,child))return true;
	return false;
}

/* PMGK hands each pin assignment notification to UCS0, which reads it back and acknowledges through PMGK. */
static void altmode_add_pmic_glink_part(aml_bytes*device){
	aml_bytes body,source,target,value;
	aml_bytes_init(&body);
	aml_bytes_init(&source);
	aml_bytes_init(&target);
	aml_gen_arg(&source,0);
	aml_gen_name_ref(&target,ALTMODE_BUFFER_PATH);
	aml_gen_store(&body,&source,&target);
	aml_bytes_free(&target);
	aml_bytes_free(&source);
	aml_bytes_init(&target);
	aml_bytes_init(&value);
	aml_gen_name_ref(&target,ALTMODE_PATH);
	aml_gen_integer(&value,ALTMODE_CHANGED);
	aml_gen_notify(&body,&target,&value);
	aml_bytes_free(&value);
	aml_bytes_free(&target);
	aml_bytes_init(&value);
	aml_gen_integer(&value,0);
	aml_gen_return(&body,&value);
	aml_bytes_free(&value);
	aml_gen_method(device,ALTMODE_NOTIFY_METHOD,1,false,&body);
	aml_bytes_free(&body);
}

static void altmode_add(aml_bytes*scope){
	aml_bytes device,body,value,target;
	aml_bytes_init(&device);
	aml_gen_name_string8(&device,"_HID",ALTMODE_HID);
	aml_gen_name_integer(&device,"_UID",0);
	aml_gen_name_integer(&device,"_STA",0x0f);
	dsdt_add_dependency(&device,UCSI_DEPENDENCY);
	aml_bytes_init(&value);
	aml_gen_sized_buffer(&value,ALTMODE_BUFFER_SIZE);
	aml_gen_name_bytes(&device,ALTMODE_BUFFER,&value);
	aml_bytes_free(&value);
	aml_bytes_init(&body);
	aml_bytes_init(&value);
	aml_gen_name_ref(&value,ALTMODE_BUFFER);
	aml_gen_return(&body,&value);
	aml_bytes_free(&value);
	aml_gen_method(&device,ALTMODE_READ_METHOD,0,false,&body);
	aml_bytes_free(&body);
	aml_bytes_init(&body);
	aml_bytes_init(&target);
	aml_bytes_init(&value);
	aml_gen_name_ref(&target,UCSI_DEPENDENCY);
	aml_gen_arg(&value,0);
	aml_gen_notify(&body,&target,&value);
	aml_bytes_free(&value);
	aml_bytes_init(&value);
	aml_gen_integer(&value,0);
	aml_gen_return(&body,&value);
	aml_bytes_free(&value);
	aml_bytes_free(&target);
	aml_gen_method(&device,ALTMODE_ACK_METHOD,1,false,&body);
	aml_bytes_free(&body);
	aml_gen_device(scope,ALTMODE_DEVICE_NAME,&device);
	aml_bytes_free(&device);
	acpi_dt_info("%s is %s",ALTMODE_DEVICE_NAME,ALTMODE_HID);
}

static void pmic_glink_begin(aml_bytes*scope,acpi_dt_context*context){
	pmic_glink_node=-1;
}

/* Published once the walk is done: its chargers and gauges sit on I2C buses a vendor tree may list later. */
static void pmic_glink_add(aml_bytes*scope,acpi_dt_context*context,int node,size_t index){
	if(!index)pmic_glink_node=node;
}

static void pmic_glink_end(aml_bytes*scope,acpi_dt_context*context,size_t claimed){
	aml_bytes device,resources;
	const char*dependencies[PMGK_MAX_DEPS];
	size_t count;
	uint64_t mailbox=0;
	bool gauges=false,buck_only=false,sc8585_pd=false,ucsi=false,altmode=false;
	int node=pmic_glink_node;
	if(node<0)return;
	ucsi=pmic_glink_has_child(context->fdt,node,UCSI_GLINK_COMPATIBLE);
	altmode=pmic_glink_has_child(context->fdt,node,ALTMODE_GLINK_COMPATIBLE);
	for(count=0;count<ARRAY_SIZE(pmgk_dependencies);count++)dependencies[count]=pmgk_dependencies[count];
	aml_bytes_init(&resources);
	if(acpi_dt_is_compatible(context->fdt,node,MCA_COMPATIBLE)){
		gauges=pmic_glink_add_mca_resources(&resources,context,dependencies,&count,&buck_only,&sc8585_pd);
		if(!gauges)acpi_dt_warn("%s has no published fuel gauge; charging stays with firmware",fdt_get_name(context->fdt,node,NULL));
	}
	aml_bytes_init(&device);
	aml_gen_name_string8(&device,"_HID",dsdt_soc_hid(context->fdt,PMGK_HID).text);
	aml_gen_alias(&device,"\\_SB.PSUB","_SUB");
	aml_gen_name_integer(&device,"_UID",0);
	aml_gen_name_integer(&device,"_STA",PMGK_STA);
	aml_gen_name_integer(&device,PMGK_LINK_NAME,0);
	dsdt_add_dependencies(&device,dependencies,count);
	if(resources.size)aml_gen_current_resources(&device,&resources);
	aml_bytes_free(&resources);
	if(gauges&&buck_only)pmic_glink_add_buck_only(&device,context,node,sc8585_pd);
	else if(gauges)pmic_glink_add_charge_policy(&device,context->fdt);
	pmic_glink_add_ports(&device);
	ucsi=(ucsi||gauges)&&ucsi_reserve_mailbox(context,&mailbox);
	if(ucsi)ucsi_add_link_state(&device,gauges?UCSI_PATH:PMBM_PATH,gauges?NULL:UCSI_PATH);
	else pmic_glink_add_link_state(&device,PMBM_PATH,NULL);
	if(ucsi)ucsi_add_pmic_glink_part(&device);
	if(altmode)altmode_add_pmic_glink_part(&device);
	dsdt_add_tree_compatible_id(&device);
	dsdt_add_tree_path(&device,context->fdt,node);
	aml_gen_device(scope,PMGK_DEVICE_NAME,&device);
	acpi_namespace_record(&context->namespace,node,DSDT_SYSTEM_BUS,PMGK_DEVICE_NAME);
	aml_bytes_free(&device);
	aml_gen_name_integer(scope,PMBM_LOADED_NAME,0);
	aml_bytes_init(&device);
	aml_gen_name_string8(&device,"_HID",dsdt_soc_hid(context->fdt,PMBM_HID).text);
	aml_gen_alias(&device,"\\_SB.PSUB","_SUB");
	aml_gen_name_integer(&device,"_UID",0);
	dsdt_add_dependency(&device,PMBM_DEPENDENCY);
	if(gauges)aml_gen_name_integer(&device,"_STA",PMBM_STA_ABSENT);
	else pmic_glink_add_link_gated_status(&device,PMBM_LOADED_PATH);
	aml_gen_device(scope,PMBM_DEVICE_NAME,&device);
	aml_bytes_free(&device);
	if(gauges)pmic_glink_add_gauges(scope,context);
	if(ucsi)ucsi_add(scope,mailbox);
	if(altmode)altmode_add(scope);
	acpi_dt_info(
		"%s is %s, %s is %s (%s)",PMGK_DEVICE_NAME,dsdt_soc_hid(context->fdt,PMGK_HID).text,
		PMBM_DEVICE_NAME,dsdt_soc_hid(context->fdt,PMBM_HID).text,fdt_get_name(context->fdt,node,NULL)
	);
}


const driver_acpi_ops qcom_pmic_glink_acpi={
	.dt_order=ACPI_DT_PMIC_GLINK,
	.dt_begin=pmic_glink_begin,
	.dt_describe=pmic_glink_add,
	.dt_end=pmic_glink_end,
};
