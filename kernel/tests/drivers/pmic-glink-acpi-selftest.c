/* SPDX-License-Identifier: LGPL-3.0-or-later */
#define TAG "pmic-glink-acpi-test"
#include<errno.h>
#include<stdlib.h>
#include<string.h>
#include<libfdt.h>
#include<kernel/core/log.h>
#include<kernel/firmware/acpi-dt.h>
#include<kernel/firmware/machine-description.h>
#include<kernel/tests/selftest.h>
#include"../../drivers/soc/qcom/pmic-glink-mca-acpi.h"

/*
 * PMGK on an MCA board: a supported charge pump (SC8541) goes into _CRS as
 * before; any other pump (here sc8585_master) or none gives no pump I2C and
 * the buck-only _DSD marker; a non-MCA PMIC GLINK gets neither. Gauge (0x55)
 * and pump (0x6e) share one bus: the pump's I2C descriptor is the one whose
 * slave address 0x006e precedes the controller path.
 */
extern const driver_acpi_ops qcom_pmic_glink_acpi;
extern const uint8_t battery_embedded_data[];
extern const uint64_t battery_embedded_size;
extern bool pmic_glink_sc8585_i2c;

static const uint8_t dsd_uuid[16]={
	0x14,0xd8,0xff,0xda,0xba,0x6e,0x8c,0x4d,0x8a,0x91,0xbc,0x9b,0xbf,0x4a,0xa3,0x01,
};

static unsigned passed,failed;

static void check(bool good,const char*what){
	if(good)passed++;
	else failed++,log_error("FAIL: %s",what);
}

static bool contains(const aml_bytes*aml,const void*needle,size_t n){
	if(!aml->data||aml->size<n)return false;
	for(size_t i=0;i+n<=aml->size;i++)if(!memcmp(aml->data+i,needle,n))return true;
	return false;
}

static bool has(const aml_bytes*aml,const char*text){
	return contains(aml,text,strlen(text));
}

static bool pump_i2c(const aml_bytes*aml){
	static const uint8_t pump[]={0x6e,0x00,'\\','_','S','B'};
	return contains(aml,pump,sizeof(pump));
}

static int build(void*tree,size_t size,const char*glink,const char*pump,const char*profile){
	int root,bus,node;
	if(fdt_create_empty_tree(tree,size))return -1;
	root=0;
	if((node=fdt_add_subnode(tree,root,"pmic-glink"))<0||fdt_setprop_string(tree,node,"compatible",glink)||
		(profile&&fdt_setprop_string(tree,node,"qcom,mca-cell-profile",profile)))return -1;
	if((bus=fdt_add_subnode(tree,root,"i2c0"))<0)return -1;
	if((node=fdt_add_subnode(tree,bus,"gauge@55"))<0||fdt_setprop_string(tree,node,"compatible","ti,bq27z561")||
		fdt_setprop_u32(tree,node,"reg",0x55))return -1;
	if(pump&&((node=fdt_add_subnode(tree,bus,"pump@6e"))<0||fdt_setprop_string(tree,node,"compatible",pump)||
		fdt_setprop_u32(tree,node,"reg",0x6e)))return -1;
	return 0;
}

static bool publish(const void*tree,aml_bytes*scope){
	acpi_dt_context*ctx=zalloc(sizeof(*ctx));
	int glink_node;
	if(!ctx)return false;
	ctx->fdt=tree;
	acpi_namespace_init(&ctx->namespace);
	(void)acpi_namespace_record(&ctx->namespace,fdt_path_offset(tree,"/i2c0"),DSDT_SYSTEM_BUS,"I2C0");
	glink_node=fdt_path_offset(tree,"/pmic-glink");
	qcom_pmic_glink_acpi.dt_begin(scope,ctx);
	qcom_pmic_glink_acpi.dt_describe(scope,ctx,glink_node,0);
	qcom_pmic_glink_acpi.dt_end(scope,ctx,1);
	acpi_namespace_free(&ctx->namespace);
	free(ctx);
	return scope->size>0;
}

static bool generate(const char*glink,const char*pump,const char*profile,aml_bytes*scope){
	static uint64_t storage[256];
	aml_bytes_init(scope);
	return !build(storage,sizeof(storage),glink,pump,profile)&&publish(storage,scope);
}

/*
 * The charge pump's policy. The tree's own tables hold the limits; a battery
 * description only says which cell they are for, and only when they are the
 * same byte for byte.
 */
#define JEITA_ROWS(first,low,high,last,ma,hot_mv) \
	first "\0" low "\0" "0\0" "0\0" "0\0" "4500\0" "452\0" "null\0" \
	low "\0" "45\0" "1\0" "2\0" ma "\0" "4480\0" "452\0" "null\0" \
	high "\0" last "\0" "2\0" "2\0" "0\0" hot_mv "\0" "452\0" "null"
#define JEITA_ENDS(low,high) JEITA_ROWS("-65535",low,high,"65535","5000","4060")
#define QUICK_ROWS(ma,steps) \
	"-65535\0" "0\0" "0\0" "1\0" "0\0" "4500\0" "4500\0" "null\0" "null\0" "null\0" "null\0" \
	"0\0" "45\0" "0\0" "2\0" ma "\0" "4480\0" "4550\0" steps "\0" "fast\0" "null\0" "null"
static const char jeita_good[]=JEITA_ENDS("0","45"),jeita_gap[]=JEITA_ENDS("0","46");
static const char jeita_cold[]=
	"-65535\0" "-5\0" "0\0" "0\0" "0\0" "4500\0" "452\0" "null\0"
	"-5\0" "0\0" "1\0" "2\0" "900\0" "4500\0" "452\0" "null\0"
	"0\0" "45\0" "1\0" "2\0" "5000\0" "4480\0" "452\0" "null\0"
	"45\0" "65535\0" "2\0" "2\0" "0\0" "4060\0" "452\0" "null";
static const char jeita_hot[]=
	"-65535\0" "0\0" "0\0" "0\0" "0\0" "4500\0" "452\0" "null\0"
	"0\0" "45\0" "1\0" "2\0" "5000\0" "4480\0" "452\0" "null\0"
	"45\0" "50\0" "2\0" "2\0" "2000\0" "4060\0" "452\0" "null\0"
	"50\0" "55\0" "2\0" "2\0" "3000\0" "4060\0" "452\0" "null\0"
	"55\0" "65535\0" "2\0" "2\0" "0\0" "4060\0" "452\0" "null";
static const char jeita_no_cold_end[]=JEITA_ROWS("-20","0","45","65535","5000","4060");
static const char jeita_no_hot_end[]=JEITA_ROWS("-65535","0","45","60","5000","4060");
static const char jeita_no_current[]=JEITA_ROWS("-65535","0","45","65535","0","4480");
static const char jeita_narrow[]=
	"-65535\0" "0\0" "0\0" "0\0" "0\0" "4500\0" "452\0" "null\0"
	"0\0" "45\0" "1\0" "2\0" "5000\0" "4480\0" "452\0" "null\0"
	"45\0" "46\0" "0\0" "2\0" "2000\0" "4060\0" "452\0" "null\0"
	"46\0" "65535\0" "2\0" "2\0" "0\0" "4060\0" "452\0" "null";
static const char jeita_steps[]=
	"-65535\0" "0\0" "0\0" "0\0" "0\0" "4500\0" "452\0" "null\0"
	"0\0" "45\0" "1\0" "2\0" "5000\0" "4480\0" "452\0" "own\0"
	"45\0" "65535\0" "2\0" "2\0" "0\0" "4060\0" "452\0" "null";
#define JEITA_FALLING(ma) \
	"-65535\0" "0\0" "0\0" "0\0" "0\0" "4500\0" "452\0" "null\0" \
	"0\0" "45\0" "1\0" "2\0" "5000\0" "4480\0" "452\0" "own\0" \
	"45\0" "50\0" "2\0" "2\0" ma "\0" "4480\0" "452\0" "null\0" \
	"50\0" "65535\0" "2\0" "2\0" "0\0" "4060\0" "452\0" "null"
static const char jeita_falling[]=JEITA_FALLING("3000"),jeita_crossing[]=JEITA_FALLING("4500");
/* The hotter band allows more up to 4100 mV and less past it. Both start at the same current. */
static const char jeita_mixed[]=
	"-65535\0" "0\0" "0\0" "0\0" "0\0" "4500\0" "452\0" "null\0"
	"0\0" "45\0" "1\0" "2\0" "5000\0" "4500\0" "452\0" "own\0"
	"45\0" "50\0" "2\0" "2\0" "5000\0" "4500\0" "452\0" "hot\0"
	"50\0" "65535\0" "2\0" "2\0" "0\0" "4060\0" "452\0" "null";
static const char own_mixed[]="4000\0" "5000\0" "4500\0" "3000",hot_mixed[]="4100\0" "5000\0" "4500\0" "2500";
static const char own_falling[]="4150\0" "4800\0" "4480\0" "3000";
static const char own_steps[]="4000\0" "5000\0" "4480\0" "4500",own_many[]="4000\0" "5000\0" "4300\0" "4500\0" "4480\0" "3000";
/* The steps of both tables end at one voltage; one table gives a voltage twice; steps go on past the float voltage. */
static const char own_same[]="4150\0" "4700\0" "4480\0" "3000",own_twice[]="4150\0" "4800\0" "4150\0" "3000";
static const char own_above[]="4000\0" "4700\0" "4490\0" "4600\0" "4520\0" "3000";
static const char quick_rows[]=QUICK_ROWS("9000","normal"),quick_cells[]="0\0" "abc\0" "rows";
static const char quick_no_current[]=QUICK_ROWS("0","normal"),quick_no_limit[]=QUICK_ROWS("0","null");
static const char steps_good[]="4150\0" "4800\0" "4000\0" "4470\0" "4000\0" "452";
static const char steps_rising[]="4150\0" "4000\0" "4000\0" "4470\0" "4800\0" "452";
static const char cell_models[]="Cell-1#\0" "Cell-2#";

/*
 * The connector's protection: with both its zones, naming none, not in the
 * tree, two zones in one property, there twice, or beside a disabled one that
 * the tree has before or after it.
 */
enum{CONN_ZONES,CONN_NO_ZONE,CONN_ABSENT,CONN_TWO_ZONES,CONN_TWICE,CONN_OFF_FIRST,CONN_OFF_LAST};
typedef struct charge_case{
	const char*jeita,*tree_jeita;
	size_t jeita_size;
	const char*steps;
	const char*code,*pump;
	bool second_channel,two_cells;
	const char*own;
	size_t own_size;
	int connector;
	const char*quick;
	size_t quick_size;
}charge_case;

static bool add_tables(void*tree,const char*jeita,const char*quick,const char*bands,const charge_case*c){
	return !fdt_setprop(tree,fdt_path_offset(tree,quick),"batt_para",quick_cells,sizeof(quick_cells))&&
		!fdt_setprop(tree,fdt_path_offset(tree,quick),"rows",c->quick,(int)c->quick_size)&&
		!fdt_setprop(tree,fdt_path_offset(tree,quick),"normal",c->steps,sizeof(steps_good))&&
		!fdt_setprop(tree,fdt_path_offset(tree,jeita),"jeita_para",bands,(int)c->jeita_size)&&
		!fdt_setprop(tree,fdt_path_offset(tree,jeita),"hot",hot_mixed,sizeof(hot_mixed))&&
		(!c->own||!fdt_setprop(tree,fdt_path_offset(tree,jeita),"own",c->own,(int)c->own_size));
}

static bool describe(void*blob,size_t size,const charge_case*c){
	return !fdt_create_empty_tree(blob,(int)size)&&
		!fdt_setprop_string(blob,0,"compatible","auxiliaryos,battery-description")&&
		!fdt_setprop_string(blob,0,"auxiliaryos,cell-code",c->code)&&
		!fdt_setprop(blob,0,"auxiliaryos,cell-model",cell_models,sizeof(cell_models))&&
		!fdt_setprop_string(blob,0,"auxiliaryos,cell-maker","Maker")&&
		fdt_add_subnode(blob,0,"match-buckchg-jeita")>0&&
		fdt_add_subnode(blob,0,"match-quick-charger")>0&&
		add_tables(blob,"/match-buckchg-jeita","/match-quick-charger",c->jeita,c);
}

static bool add_zone(void*tree,int zones,const char*name,uint32_t channel){
	fdt32_t cells[2]={cpu_to_fdt32(1),cpu_to_fdt32(channel)};
	int zone=fdt_add_subnode(tree,zones,name);
	return zone>0&&!fdt_setprop(tree,zone,"thermal-sensors",cells,sizeof(cells));
}

static bool add_channel(void*tree,const char*name,uint32_t channel,const char*label){
	int node=fdt_add_subnode(tree,fdt_path_offset(tree,"/adc"),name);
	return node>0&&!fdt_setprop_u32(tree,node,"reg",channel)&&!fdt_setprop_string(tree,node,"label",label);
}

/* A new node goes before the ones that are there. */
static bool add_connector(void*tree,const char*name,const char*zone,bool enabled){
	int node=fdt_add_subnode(tree,0,name);
	return node>0&&!fdt_setprop_string(tree,node,"compatible","xiaomi,connector_antiburn")&&
		!fdt_setprop_string(tree,node,"thermal-zone-name",zone)&&(enabled||!fdt_setprop_string(tree,node,"status","disabled"));
}

static bool add_charging(void*tree,const charge_case*c){
	int node;
	if((node=fdt_add_subnode(tree,0,"jeita"))<0||fdt_setprop_string(tree,node,"compatible","mca,buckchg_jeita"))return false;
	if((node=fdt_add_subnode(tree,0,"quick"))<0||fdt_setprop_string(tree,node,"compatible","mca,quick_charger")||
		!add_tables(tree,"/jeita","/quick",c->tree_jeita,c))return false;
	if(c->connector==CONN_OFF_FIRST){
		if(!add_connector(tree,"antiburn","conn",true)||!add_connector(tree,"antiburn2","conn2",false))return false;
	}else if(c->connector==CONN_OFF_LAST){
		if(!add_connector(tree,"antiburn","conn2",false)||!add_connector(tree,"antiburn2","conn",true))return false;
	}else if(c->connector!=CONN_ABSENT&&((node=fdt_add_subnode(tree,0,"antiburn"))<0||
		fdt_setprop_string(tree,node,"compatible","xiaomi,connector_antiburn")))return false;
	if((c->connector==CONN_ZONES||c->connector==CONN_TWICE)&&(fdt_setprop_string(tree,node,"thermal-zone-name","conn")||
		fdt_setprop_string(tree,node,"thermal-zone-name2","conn2")))return false;
	if(c->connector==CONN_TWO_ZONES&&fdt_setprop(tree,node,"thermal-zone-name","conn\0conn2",sizeof("conn\0conn2")))return false;
	if(c->connector==CONN_TWICE&&!add_connector(tree,"antiburn2","conn",true))return false;
	if((node=fdt_add_subnode(tree,0,"thermal-zones"))<0||!add_zone(tree,node,"conn",0x747)||
		!add_zone(tree,fdt_path_offset(tree,"/thermal-zones"),"conn2",0x14b))return false;
	if((node=fdt_add_subnode(tree,0,"adc"))<0||fdt_setprop_u32(tree,node,"phandle",1)||
		!add_channel(tree,"first",0x747,"first_therm"))return false;
	return !c->second_channel||add_channel(tree,"second",0x14b,"second_therm");
}

static bool generate_charging(const charge_case*c,aml_bytes*scope){
	static uint64_t tree[768],descriptions[2][384];
	static battery_description_pack pack;
	aml_bytes_init(scope);
	if(build(tree,sizeof(tree),"xiaomi,mca-pmic-glink",c->pump,NULL)||!add_charging(tree,c)||
		!describe(descriptions[0],sizeof(descriptions[0]),c)||!describe(descriptions[1],sizeof(descriptions[1]),c))return false;
	pack=(battery_description_pack){descriptions,c->two_cells?sizeof(descriptions):sizeof(descriptions[0])};
	battery_description_set_pack(&pack);
	bool built=publish(tree,scope);
	battery_description_set_pack(NULL);
	return built;
}

static const void*embedded_battery(const char*model){
	const uint8_t*p=battery_embedded_data;
	size_t left=(size_t)battery_embedded_size;
	while(left>=sizeof(struct fdt_header)&&!fdt_check_header(p)){
		size_t size=(fdt_totalsize(p)+7)&~(size_t)7;
		if(fdt_stringlist_search(p,0,"auxiliaryos,cell-model",model)>=0)return p;
		if(size>=left)break;
		p+=size;
		left-=size;
	}
	return NULL;
}

static bool copy_table(void*tree,const char*path,const void*battery,const char*name){
	int property,node=fdt_subnode_offset(battery,0,name);
	if(node<0)return false;
	fdt_for_each_property_offset(property,battery,node){
		const char*key;
		int length;
		const void*value=fdt_getprop_by_offset(battery,property,&key,&length);
		if(!value||fdt_setprop(tree,fdt_path_offset(tree,path),key,value,length))return false;
	}
	return true;
}

/* A machine with the charging tables of an embedded description, found among all the embedded ones. */
static bool generate_cell(const charge_case*c,const char*model,aml_bytes*scope){
	static uint64_t tree[1024];
	const void*battery=embedded_battery(model);
	aml_bytes_init(scope);
	return battery&&!build(tree,sizeof(tree),"xiaomi,mca-pmic-glink",c->pump,NULL)&&add_charging(tree,c)&&
		copy_table(tree,"/jeita",battery,"match-buckchg-jeita")&&copy_table(tree,"/quick",battery,"match-quick-charger")&&
		publish(tree,scope);
}

/* What data/battery/lwn-xm78-bm83.dts comes to, worked out by hand from the vendor's tables in it. */
static const int32_t bands_lwn[]={
	-100,-9,0,0,4473,0,0,0,0,0,
	-9,3,1,2,4473,880,0,0,0,0,
	3,8,1,2,4473,1768,0,0,0,0,
	8,13,1,2,4473,4320,0,0,0,0,
	13,18,0,2,4473,7100,0,0,0,0,
	18,35,2,2,4473,8000,4150,7230,0,0,
	35,48,2,0,4473,8000,4150,7230,0,0,
	48,55,2,2,4053,4320,0,0,0,0,
	55,200,2,2,4060,0,0,0,0,0,
};

static const int32_t bands_good[]={
	-100,0,0,0,4470,0,0,0,0,0,
	0,45,1,2,4470,4800,4150,4000,0,0,
	45,200,2,2,4060,0,0,0,0,0,
};
static const int32_t bands_cold[]={
	-100,-5,0,0,4470,0,0,0,0,0,
	-5,0,1,2,4470,900,0,0,0,0,
	0,45,1,2,4470,4800,4150,4000,0,0,
	45,200,2,2,4060,0,0,0,0,0,
};
static const int32_t bands_merged[]={
	-100,0,0,0,4470,0,0,0,0,0,
	0,45,1,2,4470,4800,4000,4500,4150,4000,
	45,200,2,2,4060,0,0,0,0,0,
};
static const int32_t bands_falling[]={
	-100,0,0,0,4470,0,0,0,0,0,
	0,45,1,2,4470,4800,4150,3000,0,0,
	45,50,2,2,4470,3000,0,0,0,0,
	50,200,2,2,4060,0,0,0,0,0,
};

static const int32_t bands_same[]={
	-100,0,0,0,4470,0,0,0,0,0,
	0,45,1,2,4470,4700,4150,3000,0,0,
	45,200,2,2,4060,0,0,0,0,0,
};
static const int32_t bands_above[]={
	-100,0,0,0,4470,0,0,0,0,0,
	0,45,1,2,4470,4700,4000,4600,4150,4000,
	45,200,2,2,4060,0,0,0,0,0,
};

typedef struct aml_cursor{
	const uint8_t*at;
	size_t left;
}aml_cursor;

static bool take(aml_cursor*c,size_t bytes,uint64_t*value){
	if(c->left<bytes)return false;
	*value=0;
	for(size_t i=0;i<bytes;i++)*value|=(uint64_t)c->at[i]<<(8*i);
	c->at+=bytes;
	c->left-=bytes;
	return true;
}

/* ZeroOp, OneOp, or a prefix with 1, 2, 4 or 8 bytes. */
static bool take_integer(aml_cursor*c,uint64_t*value){
	uint64_t op;
	if(!take(c,1,&op))return false;
	switch(op){
		case 0x00:case 0x01:*value=op;return true;
		case 0x0a:return take(c,1,value);
		case 0x0b:return take(c,2,value);
		case 0x0c:return take(c,4,value);
		case 0x0e:return take(c,8,value);
		default:return false;
	}
}

/* Goes into a package: the cursor ends where the package does. */
static bool take_package(aml_cursor*c,uint64_t*members){
	uint64_t op,lead,rest;
	if(!take(c,1,&op)||op!=0x12)return false;
	size_t start=c->left;
	if(!take(c,1,&lead)||!take(c,(size_t)(lead>>6),&rest))return false;
	uint64_t length=lead>>6?(lead&0x0f)|rest<<4:lead&0x3f;
	size_t used=start-c->left;
	if(length<used||length-used>c->left)return false;
	c->left=(size_t)length-used;
	return take(c,1,members);
}

/* The property goes out once and holds these bands and nothing else, every field in its place. */
static bool has_bands(const aml_bytes*scope,const int32_t*bands,size_t count){
	static const char name[]="qcom,mca-charge-bands-v2";
	aml_cursor c={0};
	uint64_t members,value;
	for(size_t i=0;scope->data&&i+sizeof(name)<=scope->size;i++){
		if(memcmp(scope->data+i,name,sizeof(name)))continue;
		if(c.at)return false;
		c=(aml_cursor){scope->data+i+sizeof(name),scope->size-i-sizeof(name)};
	}
	if(!c.at||!take_package(&c,&members)||members!=count)return false;
	for(size_t i=0;i<count;i++){
		if(!take_integer(&c,&value))return false;
		if(value==(uint32_t)bands[i])continue;
		log_error("band %u field %u is %d, not %d",(unsigned)(i/10),(unsigned)(i%10),(int)(uint32_t)value,(int)bands[i]);
		return false;
	}
	return !c.left;
}

/* The names end with their NUL here, so the ones with -v2 do not match. */
static bool old_names(const aml_bytes*scope){
	static const char bands[]="qcom,mca-charge-bands",model[]="qcom,mca-cell-model",maker[]="qcom,mca-cell-maker";
	return contains(scope,bands,sizeof(bands))||contains(scope,model,sizeof(model))||contains(scope,maker,sizeof(maker));
}

static bool no_cell(const aml_bytes*scope){
	return !has(scope,"qcom,mca-charge-bands")&&!has(scope,"qcom,mca-cell-model")&&!has(scope,"qcom,mca-cell-maker");
}

static void check_charging(void){
	static const charge_case good={jeita_good,jeita_good,sizeof(jeita_good),steps_good,"abc","southchip,sc8541",true,false,NULL,0,
		CONN_ZONES,quick_rows,sizeof(quick_rows)};
	aml_bytes scope;
	charge_case c=good;
	bool built=generate_charging(&c,&scope);
	check(built&&has(&scope,"qcom,mca-charge-bands-v2")&&has_bands(&scope,bands_good,ARRAY_SIZE(bands_good))&&
		has(&scope,"qcom,mca-cell-model-v2")&&has(&scope,"qcom,mca-cell-maker-v2")&&
		has(&scope,"Cell-1#")&&has(&scope,"Cell-2#")&&has(&scope,"Maker"),"a known table gives its cell and the lowest of the vendor's limits");
	check(built&&!old_names(&scope),"the names that older drivers read are never published");
	check(built&&has(&scope,"qcom,mca-conn-sensors")&&has(&scope,"first_therm")&&has(&scope,"second_therm"),
		"both connector sensors go out under their ADC channel names");
	aml_bytes_free(&scope);
	c.tree_jeita=jeita_gap;
	built=generate_charging(&c,&scope);
	check(built&&no_cell(&scope)&&has(&scope,"qcom,mca-conn-sensors"),"a table of no known cell gives no cell at all");
	aml_bytes_free(&scope);
	c.jeita=jeita_gap;
	built=generate_charging(&c,&scope);
	check(built&&no_cell(&scope),"a known table with a gap between its bands is dropped as a whole");
	aml_bytes_free(&scope);
	c=good;
	c.jeita=c.tree_jeita=jeita_cold;
	c.jeita_size=sizeof(jeita_cold);
	built=generate_charging(&c,&scope);
	check(built&&has_bands(&scope,bands_cold,ARRAY_SIZE(bands_cold)),
		"a cold band the vendor floats higher is brought down to room temperature's voltage");
	aml_bytes_free(&scope);
	c=good;
	c.jeita=c.tree_jeita=jeita_steps;
	c.jeita_size=sizeof(jeita_steps);
	c.own=own_steps;
	c.own_size=sizeof(own_steps);
	built=generate_charging(&c,&scope);
	check(built&&has_bands(&scope,bands_merged,ARRAY_SIZE(bands_merged)),
		"a band with steps in both tables gets the lower current at every voltage");
	aml_bytes_free(&scope);
	c.own=own_many;
	c.own_size=sizeof(own_many);
	built=generate_charging(&c,&scope);
	check(built&&no_cell(&scope),"a known table which takes more steps than the driver knows is dropped as a whole");
	aml_bytes_free(&scope);
	c.own=own_same;
	c.own_size=sizeof(own_same);
	built=generate_charging(&c,&scope);
	check(built&&has_bands(&scope,bands_same,ARRAY_SIZE(bands_same)),"steps that both tables end at one voltage become one step");
	aml_bytes_free(&scope);
	c.own=own_twice;
	c.own_size=sizeof(own_twice);
	built=generate_charging(&c,&scope);
	check(built&&no_cell(&scope),"a known table which gives one voltage twice is dropped as a whole");
	aml_bytes_free(&scope);
	c.own=own_above;
	c.own_size=sizeof(own_above);
	built=generate_charging(&c,&scope);
	check(built&&has_bands(&scope,bands_above,ARRAY_SIZE(bands_above)),"steps past the float voltage are cut off there");
	aml_bytes_free(&scope);
	c=good;
	c.quick=quick_no_current;
	c.quick_size=sizeof(quick_no_current);
	built=generate_charging(&c,&scope);
	check(built&&has_bands(&scope,bands_good,ARRAY_SIZE(bands_good)),"a quick charging row without a current still limits by the steps it names");
	aml_bytes_free(&scope);
	c=good;
	c.jeita=c.tree_jeita=jeita_falling;
	c.jeita_size=sizeof(jeita_falling);
	c.own=own_falling;
	c.own_size=sizeof(own_falling);
	built=generate_charging(&c,&scope);
	check(built&&has_bands(&scope,bands_falling,ARRAY_SIZE(bands_falling)),
		"a hotter band may allow as much as the cooler one does at the highest voltage");
	aml_bytes_free(&scope);
	c.jeita=c.tree_jeita=jeita_crossing;
	c.jeita_size=sizeof(jeita_crossing);
	built=generate_charging(&c,&scope);
	check(built&&no_cell(&scope),"a known table whose hotter band allows more at some voltage is dropped as a whole");
	aml_bytes_free(&scope);
	c=good;
	c.quick=quick_no_limit;
	c.quick_size=sizeof(quick_no_limit);
	c.jeita=c.tree_jeita=jeita_mixed;
	c.jeita_size=sizeof(jeita_mixed);
	c.own=own_mixed;
	c.own_size=sizeof(own_mixed);
	built=generate_charging(&c,&scope);
	check(built&&no_cell(&scope),"a known table whose hotter band allows more at low voltages and less at high ones is dropped as a whole");
	aml_bytes_free(&scope);
	c=good;
	c.jeita=c.tree_jeita=jeita_hot;
	c.jeita_size=sizeof(jeita_hot);
	built=generate_charging(&c,&scope);
	check(built&&no_cell(&scope),"a known table which charges harder again when hotter is dropped as a whole");
	aml_bytes_free(&scope);
	static const struct{const char*jeita;size_t size;const char*what;}unusable[]={
		{jeita_no_cold_end,sizeof(jeita_no_cold_end),"a known table which leaves out the coldest temperatures is dropped as a whole"},
		{jeita_no_hot_end,sizeof(jeita_no_hot_end),"a known table which leaves out the hottest temperatures is dropped as a whole"},
		{jeita_narrow,sizeof(jeita_narrow),"a known table with a hysteresis wider than its band is dropped as a whole"},
		{jeita_no_current,sizeof(jeita_no_current),"a known table which never charges is dropped as a whole"},
	};
	for(size_t i=0;i<ARRAY_SIZE(unusable);i++){
		c=good;
		c.jeita=c.tree_jeita=unusable[i].jeita;
		c.jeita_size=unusable[i].size;
		built=generate_charging(&c,&scope);
		check(built&&no_cell(&scope),unusable[i].what);
		aml_bytes_free(&scope);
	}
	c=good;
	c.two_cells=true;
	built=generate_charging(&c,&scope);
	check(built&&no_cell(&scope),"a table that two descriptions claim gives no cell");
	aml_bytes_free(&scope);
	c=good;
	c.steps=steps_rising;
	built=generate_charging(&c,&scope);
	check(built&&no_cell(&scope),"a known table whose current rises with the voltage is dropped as a whole");
	aml_bytes_free(&scope);
	c=good;
	c.code="other";
	built=generate_charging(&c,&scope);
	check(built&&no_cell(&scope),"a cell code the charger does not list gives no cell");
	aml_bytes_free(&scope);
	c=good;
	c.second_channel=false;
	built=generate_charging(&c,&scope);
	check(built&&has_bands(&scope,bands_good,ARRAY_SIZE(bands_good))&&!has(&scope,"qcom,mca-conn-sensors"),"one connector sensor out of two is as good as none");
	aml_bytes_free(&scope);
	static const struct{int connector;const char*what;}unwatched[]={
		{CONN_TWO_ZONES,"with a supported pump, two zones in one property cost the sensors but not the cell's table"},
		{CONN_TWICE,"with a supported pump, a connector protection there twice costs the sensors but not the cell's table"},
	},disabled[]={
		{CONN_OFF_FIRST,"the enabled connector protection counts, not the disabled one before it"},
		{CONN_OFF_LAST,"the enabled connector protection counts, not the disabled one after it"},
	};
	for(size_t i=0;i<ARRAY_SIZE(unwatched);i++){
		c=good;
		c.connector=unwatched[i].connector;
		built=generate_charging(&c,&scope);
		check(built&&has_bands(&scope,bands_good,ARRAY_SIZE(bands_good))&&!has(&scope,"qcom,mca-conn-sensors"),unwatched[i].what);
		aml_bytes_free(&scope);
	}
	for(size_t i=0;i<ARRAY_SIZE(disabled);i++){
		c=good;
		c.connector=disabled[i].connector;
		built=generate_charging(&c,&scope);
		check(built&&has(&scope,"qcom,mca-conn-sensors")&&has(&scope,"first_therm")&&!has(&scope,"second_therm"),disabled[i].what);
		aml_bytes_free(&scope);
	}
	built=generate_cell(&good,"XM78@BM83-1#",&scope);
	check(built&&has_bands(&scope,bands_lwn,ARRAY_SIZE(bands_lwn))&&has(&scope,"XM78@BM83-1#")&&has(&scope,"XM78@BM83-2#")&&
		has(&scope,"MI6447daC9#@@@E"),"the embedded lwn cell gives the limits worked out by hand");
	aml_bytes_free(&scope);
	c=good;
	c.pump="sc8585_master";
	built=generate_charging(&c,&scope);
	check(built&&no_cell(&scope)&&!has(&scope,"qcom,mca-conn-sensors")&&has(&scope,"buck-only"),
		"a board without a supported pump gets no pump policy");
	aml_bytes_free(&scope);
}

/* A machine description's fixed PD supply; a negative number leaves that property out. */
typedef struct supply_case{
	const char*compatible,*layout;
	int mv,ma;
}supply_case;

/* What describe_supply() then writes wrongly: a number of two cells, or a second numbering. */
static enum{SUPPLY_AS_IS,SUPPLY_WIDE_MV,SUPPLY_WIDE_MA,SUPPLY_TWO_LAYOUTS}supply_fault;

static bool spoil_supply(void*blob,int node,const supply_case*s){
	static const char layouts[]="pd-21014\0pd-21014";
	switch(supply_fault){
		case SUPPLY_WIDE_MV:return !fdt_setprop_u64(blob,node,"qcom,mca-fixed-pd-mv",(uint64_t)s->mv<<32|(uint32_t)s->mv);
		case SUPPLY_WIDE_MA:return !fdt_setprop_u64(blob,node,"qcom,mca-fixed-pd-ma",(uint64_t)s->ma<<32|(uint32_t)s->ma);
		case SUPPLY_TWO_LAYOUTS:return !fdt_setprop(blob,node,"qcom,mca-pd-layout",layouts,sizeof(layouts));
		default:return true;
	}
}

static bool describe_supply(void*blob,int size,const supply_case*s){
	int node;
	if(fdt_create_empty_tree(blob,size)||fdt_setprop_string(blob,0,"compatible",MACHINE_DESCRIPTION_COMPATIBLE)||
		fdt_setprop(blob,0,"fallback",NULL,0)||(node=fdt_add_subnode(blob,0,"pmic-glink"))<0)return false;
	return !fdt_setprop_string(blob,node,"compatible",s->compatible)&&
		(!s->layout||!fdt_setprop_string(blob,node,"qcom,mca-pd-layout",s->layout))&&
		(s->mv<0||!fdt_setprop_u32(blob,node,"qcom,mca-fixed-pd-mv",(uint32_t)s->mv))&&
		(s->ma<0||!fdt_setprop_u32(blob,node,"qcom,mca-fixed-pd-ma",(uint32_t)s->ma))&&spoil_supply(blob,node,s);
}

static bool generate_supply(const supply_case*s,const charge_case*c,aml_bytes*scope){
	static uint64_t blob[128];
	aml_bytes_init(scope);
	if(!describe_supply(blob,sizeof(blob),s))return false;
	acpi_dt_machine_pack pack={blob,sizeof(blob)};
	acpi_dt_set_machine_pack(&pack);
	bool built=generate_charging(c,scope);
	acpi_dt_set_machine_pack(NULL);
	return built;
}

/* A name and its value as one property's members. */
static bool has_number(const aml_bytes*scope,const char*name,uint32_t value){
	aml_bytes pair;
	aml_bytes_init(&pair);
	aml_gen_string(&pair,name);
	aml_gen_integer(&pair,value);
	bool found=contains(scope,pair.data,pair.size);
	aml_bytes_free(&pair);
	return found;
}

static bool no_supply(const aml_bytes*scope){
	return !has(scope,"qcom,mca-pd-layout")&&!has(scope,"qcom,mca-fixed-pd-mv")&&!has(scope,"qcom,mca-fixed-pd-ma");
}

static void check_supply(void){
	static const charge_case other_pump={jeita_good,jeita_good,sizeof(jeita_good),steps_good,"abc","sc8585_master",true,false,NULL,0,
		CONN_ZONES,quick_rows,sizeof(quick_rows)};
	static const supply_case good={"xiaomi,mca-pmic-glink","pd-21014",5000,1600};
	static const struct{supply_case supply;const char*what;}refused[]={
		{{"test,other","pd-21014",5000,1600},"a supply described for another controller is not used"},
		{{"xiaomi,mca-pmic-glink",NULL,5000,1600},"a supply without its numbering is not used"},
		{{"xiaomi,mca-pmic-glink","pd-21011",5000,1600},"a supply with an unknown numbering is not used"},
		{{"xiaomi,mca-pmic-glink","pd-21014",-1,1600},"a supply without its voltage is not used"},
		{{"xiaomi,mca-pmic-glink","pd-21014",9000,1600},"a supply above 5 V is not used"},
		{{"xiaomi,mca-pmic-glink","pd-21014",5000,-1},"a supply without its current is not used"},
		{{"xiaomi,mca-pmic-glink","pd-21014",5000,499},"a supply below the lowest current is not used"},
		{{"xiaomi,mca-pmic-glink","pd-21014",5000,1601},"a supply above the highest current is not used"},
	};
	aml_bytes scope;
	bool built=generate_supply(&good,&other_pump,&scope);
	check(built&&has(&scope,"buck-only")&&has(&scope,"pd-21014")&&!pump_i2c(&scope)&&
		has_number(&scope,"qcom,mca-fixed-pd-mv",5000)&&has_number(&scope,"qcom,mca-fixed-pd-ma",1600)&&
		has_bands(&scope,bands_good,ARRAY_SIZE(bands_good))&&has(&scope,"qcom,mca-cell-model-v2")&&has(&scope,"qcom,mca-conn-sensors"),
		"a described supply goes out with the cell's table and the connector sensors");
	aml_bytes_free(&scope);
	for(size_t i=0;i<ARRAY_SIZE(refused);i++){
		built=generate_supply(&refused[i].supply,&other_pump,&scope);
		check(built&&has(&scope,"buck-only")&&no_supply(&scope)&&no_cell(&scope)&&!has(&scope,"qcom,mca-conn-sensors"),refused[i].what);
		aml_bytes_free(&scope);
	}
	static const char*const faults[]={
		[SUPPLY_WIDE_MV]="a supply whose voltage is two cells long is not used",
		[SUPPLY_WIDE_MA]="a supply whose current is two cells long is not used",
		[SUPPLY_TWO_LAYOUTS]="a supply with two numberings is not used",
	};
	for(size_t i=SUPPLY_WIDE_MV;i<ARRAY_SIZE(faults);i++){
		supply_fault=i;
		built=generate_supply(&good,&other_pump,&scope);
		check(built&&has(&scope,"buck-only")&&no_supply(&scope)&&no_cell(&scope)&&!has(&scope,"qcom,mca-conn-sensors"),faults[i]);
		aml_bytes_free(&scope);
	}
	supply_fault=SUPPLY_AS_IS;
	charge_case c=other_pump;
	c.connector=CONN_TWO_ZONES;
	built=generate_supply(&good,&c,&scope);
	check(built&&has(&scope,"buck-only")&&no_supply(&scope)&&no_cell(&scope)&&!has(&scope,"qcom,mca-conn-sensors"),
		"a described supply is not used when a property of the connector's protection names two zones");
	aml_bytes_free(&scope);
	c.connector=CONN_TWICE;
	built=generate_supply(&good,&c,&scope);
	check(built&&has(&scope,"buck-only")&&no_supply(&scope)&&no_cell(&scope)&&!has(&scope,"qcom,mca-conn-sensors"),
		"a described supply is not used when the connector's protection is there twice");
	aml_bytes_free(&scope);
	c=other_pump;
	c.tree_jeita=jeita_gap;
	built=generate_supply(&good,&c,&scope);
	check(built&&has(&scope,"buck-only")&&no_supply(&scope)&&no_cell(&scope),"a described supply without a known table is not used");
	aml_bytes_free(&scope);
	c=other_pump;
	c.connector=CONN_NO_ZONE;
	built=generate_supply(&good,&c,&scope);
	check(built&&has(&scope,"buck-only")&&no_supply(&scope)&&no_cell(&scope)&&!has(&scope,"qcom,mca-conn-sensors"),
		"a described supply is not used when the connector's protection names no sensor");
	aml_bytes_free(&scope);
	c=other_pump;
	c.second_channel=false;
	built=generate_supply(&good,&c,&scope);
	check(built&&has(&scope,"buck-only")&&no_supply(&scope)&&no_cell(&scope)&&!has(&scope,"qcom,mca-conn-sensors"),
		"a described supply is not used with one connector sensor out of two");
	aml_bytes_free(&scope);
	c=other_pump;
	c.connector=CONN_ABSENT;
	built=generate_supply(&good,&c,&scope);
	check(built&&has(&scope,"pd-21014")&&has_number(&scope,"qcom,mca-fixed-pd-ma",1600)&&
		has_bands(&scope,bands_good,ARRAY_SIZE(bands_good))&&!has(&scope,"qcom,mca-conn-sensors"),
		"a described supply goes out without sensors on a machine without connector protection");
	aml_bytes_free(&scope);
	c=other_pump;
	c.pump="southchip,sc8541";
	built=generate_supply(&good,&c,&scope);
	check(built&&!has(&scope,"buck-only")&&no_supply(&scope)&&has(&scope,"qcom,mca-charge-bands-v2"),
		"a machine with a supported pump does not use a described supply");
	aml_bytes_free(&scope);
}

static int pmic_glink_acpi_selftest(void){
	aml_bytes scope;
	const bool sc8585_i2c=pmic_glink_sc8585_i2c;
	passed=failed=0;
	pmic_glink_sc8585_i2c=false;
	check_charging();
	check_supply();
	bool built=generate("xiaomi,mca-pmic-glink","southchip,sc8541",NULL,&scope);
	check(built&&has(&scope,"PMGK")&&pump_i2c(&scope)&&!has(&scope,"qcom,mca-mode"),
		"an MCA board with an SC8541 hands the pump I2C to PMGK and no marker");
	aml_bytes_free(&scope);
	built=generate("xiaomi,mca-pmic-glink","sc8585_master","atl-buck-v1",&scope);
	check(built&&has(&scope,"PMGK")&&!pump_i2c(&scope)&&has(&scope,"qcom,mca-mode")&&has(&scope,"buck-only")&&
		has(&scope,"qcom,mca-pd-layout")&&has(&scope,"pd-21014")&&
		has(&scope,"qcom,mca-fixed-pd-mv")&&has(&scope,"qcom,mca-fixed-pd-ma")&&
		has(&scope,"qcom,mca-cell-profile")&&has(&scope,"atl-buck-v1")&&
		contains(&scope,dsd_uuid,sizeof(dsd_uuid))&&has(&scope,"CLFN0007"),
		"an ATL test MCA board with SC8585 gets the profile, no pump I2C, existing caps, and its gauge");
	aml_bytes_free(&scope);
	built=generate("xiaomi,mca-pmic-glink",NULL,NULL,&scope);
	check(built&&!pump_i2c(&scope)&&has(&scope,"buck-only")&&!has(&scope,"pd-21014"),
		"an MCA board without a pump is buck-only without pd-21014 caps");
	aml_bytes_free(&scope);
	built=generate("xiaomi,mca-pmic-glink","sc8585_master",NULL,&scope);
	check(built&&!pump_i2c(&scope)&&has(&scope,"qcom,mca-mode")&&!has(&scope,"qcom,mca-cell-profile"),
		"the default MCA tree omits the ATL profile");
	aml_bytes_free(&scope);
	built=generate("qcom,pmic-glink","southchip,sc8541",NULL,&scope);
	check(built&&has(&scope,"PMGK")&&!pump_i2c(&scope)&&!has(&scope,"qcom,mca-mode")&&!has(&scope,"CLFN0007"),
		"a non-MCA PMIC GLINK gets neither pump I2C nor the marker");
	aml_bytes_free(&scope);
	pmic_glink_sc8585_i2c=true;
	built=generate("xiaomi,mca-pmic-glink","sc8585_master",NULL,&scope);
	check(built&&pump_i2c(&scope)&&has(&scope,"buck-only")&&has(&scope,"pd-21014"),
		"pmic_glink.sc8585_i2c=1 adds the SC8585 I2C and keeps buck-only and the PD caps");
	aml_bytes_free(&scope);
	pmic_glink_sc8585_i2c=sc8585_i2c;
	log_info("PMIC GLINK ACPI self test: %u passed, %u failed",passed,failed);
	return failed?EIO:0;
}

REGISTER_DRIVER_SELFTEST(pmic_glink_acpi,"pmic-glink-acpi","PMIC GLINK PMGK charge pump and buck-only marker",
	pmic_glink_acpi_selftest,SELFTEST_DEFAULT);
