/* SPDX-License-Identifier: LGPL-3.0-or-later */
/* UFS host controllers (UFSn) with their embedded device. */

#include<kernel/firmware/acpi-dt.h>
#include<kernel/storage/ufs-key-handoff.h>

#define UFS_DEVICE_NAME "DEV0"
#define UFS_DEVICE_ADDRESS 0x08
#define UFS_STA_PRESENT 0x0f

static const struct{
	const char*compatible;
	const char*hid;
}ufs_kinds[]={
	{"qcom,ufshc","QCOM24A5"},
	{"jedec,ufs-2.0","QCOM24A5"},
};

static const char*ufs_hid(const void*fdt,int node){
	for(size_t i=0;i<ARRAY_SIZE(ufs_kinds);i++)if(acpi_dt_compatible_contains(fdt,node,ufs_kinds[i].compatible))return ufs_kinds[i].hid;
	return NULL;
}

static void ufs_add(aml_bytes*scope,acpi_dt_context*context,int node,size_t index){
	aml_bytes device,embedded,resources,property;
	char name[5];
	size_t properties=0;
	const char*hid=ufs_hid(context->fdt,node);
	if(!hid)return;
	if(!dsdt_device_name(name,"UFS","UF",index))return;
	aml_bytes_init(&resources);
	if(dsdt_add_register_span(&resources,context->fdt,node)||dsdt_add_interrupts(&resources,context->fdt,node)){
		acpi_dt_error("%s cannot be described; not published",fdt_get_name(context->fdt,node,NULL));
		aml_bytes_free(&resources);
		return;
	}
	if(index==0&&qcom_ufs_key_handoff_enabled()){
		uint64_t handoff;
		/* After the register span, so the controller still finds its registers first. */
		if(!qcom_ufs_key_handoff_page(&handoff))aml_gen_rd_memory32_fixed(&resources,true,(uint32_t)handoff,UFS_KEY_HANDOFF_PAGE);
	}
	aml_bytes_init(&property);
	aml_bytes_init(&embedded);
	aml_gen_name_integer(&embedded,"_ADR",UFS_DEVICE_ADDRESS);
	aml_gen_name_integer(&embedded,"_RMV",0);
	aml_bytes_init(&device);
	aml_gen_name_string8(&device,"_HID",hid);
	aml_gen_name_integer(&device,"_UID",index);
	dsdt_add_coherency(&device,context->fdt,node);
	aml_gen_name_integer(&device,"_STA",UFS_STA_PRESENT);
	aml_gen_current_resources(&device,&resources);
	aml_gen_device(&device,UFS_DEVICE_NAME,&embedded);
	dsdt_add_tree_compatible_id(&device);
	dsdt_add_device_properties_ex(&device,context->fdt,node,&property,properties);
	dsdt_add_tree_path(&device,context->fdt,node);
	aml_gen_device(scope,name,&device);
	acpi_namespace_record(&context->namespace,node,DSDT_SYSTEM_BUS,name);
	acpi_dt_info("%s is %s (%s), %u tree properties",name,hid,fdt_get_name(context->fdt,node,NULL),(unsigned)properties);
	aml_bytes_free(&device);
	aml_bytes_free(&embedded);
	aml_bytes_free(&property);
	aml_bytes_free(&resources);
}


const driver_acpi_ops qcom_ufs_acpi={
	.dt_order=ACPI_DT_UFS,
	.dt_describe=ufs_add,
};
