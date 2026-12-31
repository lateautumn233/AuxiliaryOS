/* SPDX-License-Identifier: LGPL-3.0-or-later */
/* Platform extension plug-in (PEP0) and the processor aggregator (AGR0). */

#include<kernel/soc/qcom/acpi.h>
#include<stdarg.h>
#include<stdlib.h>
#include<stdio.h>

#define PEP_DEVICE_NAME "PEP0"
#define PEP_HID "QCOMF100"
#define PEP_CID "PNP0D80"
#define PEP_STA_PRESENT 0x0f

#define PEP_RSC_COMPATIBLE "qcom,rpmh-rsc"
#define PEP_RSC_LABEL "apps_rsc"
#define PEP_PPP_REGULATORS "-rpmh-regulators"
#define PEP_IPCC_COMPATIBLE "qcom,ipcc"
#define PEP_TSENS_COMPATIBLE "qcom,tsens-v2"
#define PEP_BWMON_COMPATIBLE "qcom,sdm845-bwmon"

#define PEP_CORE_TOPOLOGY "CORE_TOPOLOGY"
#define PEP_CPU_MAX_FREQUENCY "max-frequency-khz"
#define PEP_DCVS_CAP_METHOD "PGDS"
#define PEP_KHZ_PER_MHZ 1000

#define PEP_OEM_RESOURCE_LIST "DMPO"
#define PEP_OEM_RESOURCE_METHOD "OPMD"

#define PEP_VREG_TYPE_LDO 1
#define PEP_VREG_TYPE_SMPS 2
#define PEP_VREG_TYPE_CXO_BUFFER 6
#define PEP_VREG_TYPE_BUCK_BOOST 12
#define PEP_VREG_MODE_RET 3
#define PEP_VREG_MODE_LPM 4
#define PEP_VREG_MODE_HPM 7
#define PEP_DT_VREG_MODE_RET 0
#define PEP_DT_VREG_MODE_LPM 1
#define PEP_BOARD_MAX_SUPPLIES 7
#define PEP_RPMH_CLOCKS "rpmh-clk"
#define PEP_DT_RF_CLK1 6
#define PEP_DT_RF_CLK3_A 11
#define PEP_NAME_MAX 48

#define PEP_AGGREGATOR_NAME "AGR0"
#define PEP_AGGREGATOR_PATH "\\_SB.AGR0"
#define PEP_AGGREGATOR_PUR_PATH "\\_SB.AGR0._PUR"
#define PEP_AGGREGATOR_HID "ACPI000C"
#define PEP_PUR_REVISION 1
#define PEP_PUR_IDLE_INDEX 1
#define PEP_PUR_NOTIFY 0x80
#define PEP_OST_STATUS_ARG 2
#define PEP_ROST_NAME "ROST"
#define PEP_ROST_PATH "\\_SB.PEP0.ROST"
#define PEP_NPUR_NAME "NPUR"

static const char*const pep_tsens_interrupts[]={"uplow","critical"};

typedef struct pep_ppp_bank{
	const char*node;
	const char*kind;
	char pmic;
	uint32_t count;
	uint32_t contiguous;
}pep_ppp_bank;

/*
 * The PEP accepts a regulator only by a name from its PPPResourceName table
 * and finds the rail's cmd-db address from the PPRR range the name falls in,
 * counting from the bank's first entry. So these are the banks it both names
 * and maps, each with the highest index its table carries; PMIC ids are the
 * tree's qcom,pmic-id.
 */
static const pep_ppp_bank pep_ppp_banks[]={
	{"smps","SMPS",'a',20,20},
	{"smps","SMPS",'b',10,10},
	{"smps","SMPS",'c',10,10},
	{"smps","SMPS",'e',10,10},
	{"ldo","LDO",'a',35,35},
	{"ldo","LDO",'b',28,4},
	{"ldo","LDO",'c',18,18},
	{"ldo","LDO",'e',18,18},
	{"bob","BUCK_BOOST",'b',1,1},
	{"bob","BUCK_BOOST",'c',1,1},
	{"smps","SMPS",'d',20,20},
	{"smps","SMPS",'f',20,20},
	{"smps","SMPS",'g',10,10},
	{"smps","SMPS",'i',10,10},
	{"ldo","LDO",'d',30,30},
	{"ldo","LDO",'f',30,30},
	{"ldo","LDO",'g',8,8},
	{"ldo","LDO",'i',8,8},
};

typedef struct pep_board_device{
	const char*compatible;
	const char*path;
	const char*method;
	const char*stnd;
	const char*const*supplies;
	size_t supply_count;
	bool keep_on_d3;
}pep_board_device;

static const char*const pep_nanosic_supplies[]={"dvdd-supply","vdd-supply"};
static const char*const pep_novatek_supplies[]={"vddio-supply"};
static const char*const pep_fingerprint_supplies[]={"vdd-supply"};
static const char*const pep_wcn_supplies[]={
	"vddaon-supply",
	"vdddig-supply",
	"vddio-supply",
	"vddio1p2-supply",
	"vddrfa1p2-supply",
	"vddrfa1p8-supply",
};

/*
 * The WCN7850 vendor binding has one input more, vdd-wlan; QPMX raises its
 * rails in the order its PMU does. The antenna-share switch is left out: it
 * sits on PMIC K, a bank the PEP has no range for.
 */
static const char*const pep_wcn7850_supplies[]={
	"vdd-wlan-supply",
	"vdd-wlan-io-supply",
	"vdd-wlan-io12-supply",
	"vdd-wlan-aon-supply",
	"vdd-wlan-dig-supply",
	"vdd-wlan-rfa2-supply",
	"vdd-wlan-rfa1-supply",
};

#define PEP_OCP_NOTIFIER "qcom,regulator-ocp-notifier"
#define PEP_PCIE_METHOD "QPMX"
#define PEP_PCIE_STND "XMPQ"
#define PEP_PCIE_WLAN_ENABLE "wlan-enable-gpios"
#define PEP_PCIE_SETTLE_MS 1
#define PEP_PCIE_POWER_UP_MS 50
#define PEP_WCN7850_POWER_UP_MS 100
#define PEP_CLOCK_ENABLE 1
#define PEP_CLOCK_DISABLE 2
#define PEP_CLOCK_EN_SETFREQ 8
#define PEP_FREQ_MATCH_EXACT 3
#define PEP_PCIE_ICB_TYPE 3
#define PEP_PCIE_DDR_BANDWIDTH (400ULL<<20)
#define PEP_TLMM_OUTPUT 1
#define PEP_TLMM_PULL_DOWN 1
#define PEP_TLMM_8MA 3
#define PEP_TLMM_2MA 0
#define PEP_FAN_COMPATIBLE "xm,xm-pwm-fan"
#define PEP_FAN_PATH "\\_SB.FAN0"
#define PEP_FAN_METHOD "WPMX"
#define PEP_FAN_STND "XMPW"

typedef struct pep_wcn_pmu{
	const char*compatible;
	const char*const*supplies;
	size_t supply_count;
	uint64_t power_up_ms;
}pep_wcn_pmu;

/*
 * The rails QPMX raises for a WLAN power sequencer, and how long it settles
 * after the enable line: the first entry it is compatible with. A WCN7850
 * needs 100 ms, as its PMU waits.
 */
static const pep_wcn_pmu pep_wcn_pmus[]={
	{"qcom,cnss-kiwi",pep_wcn7850_supplies,ARRAY_SIZE(pep_wcn7850_supplies),PEP_WCN7850_POWER_UP_MS},
	{"qcom,wcn7860-pmu",pep_wcn_supplies,ARRAY_SIZE(pep_wcn_supplies),PEP_PCIE_POWER_UP_MS},
	{"qcom,wcn7850-pmu",pep_wcn_supplies,ARRAY_SIZE(pep_wcn_supplies),PEP_WCN7850_POWER_UP_MS},
};

static const char*const pep_pcie_footswitches[]={
	"gcc_pcie_0_gdsc",
	"gcc_pcie_0_phy_gdsc",
};

static const char*const pep_pcie_clocks[]={
	"tcsr_pcie_0_clkref_en",
	"gcc_pcie_0_aux_clk",
	"gcc_pcie_0_cfg_ahb_clk",
	"gcc_pcie_0_mstr_axi_clk",
	"gcc_pcie_0_phy_rchng_clk",
	"gcc_pcie_0_pipe_clk",
	"gcc_pcie_0_slv_axi_clk",
	"gcc_pcie_0_slv_q2a_axi_clk",
	"gcc_aggre_noc_pcie_axi_clk",
	"gcc_ddrss_pcie_sf_qtb_clk",
	"gcc_cnoc_pcie_sf_axi_clk",
	"gcc_cfg_noc_pcie_anoc_ahb_clk",
};

static const struct{
	const char*name;
	uint64_t frequency;
}pep_pcie_frequencies[]={
	{"gcc_pcie_0_aux_clk",19200000},
	{"gcc_pcie_0_phy_rchng_clk",100000000},
};

static const pep_board_device pep_board_devices[]={
	{"nanosic,803",DSDT_NANOSIC_PATH,"KPMX","XMPK",pep_nanosic_supplies,ARRAY_SIZE(pep_nanosic_supplies),false},
	{"novatek,nt36532",DSDT_NOVATEK_PATH,"TPMX","XMPT",pep_novatek_supplies,ARRAY_SIZE(pep_novatek_supplies),false},
	{"xiaomi,xiaomi-fp",DSDT_FINGERPRINT_PATH,"FPMX","XMPF",pep_fingerprint_supplies,ARRAY_SIZE(pep_fingerprint_supplies),false},
	{"qcom,wcn7860-pmu",DSDT_BLUETOOTH_PATH,"BPMX","XMPB",pep_wcn_supplies,ARRAY_SIZE(pep_wcn_supplies),false},
	/* Kiwi shares its seven PEP-nameable rails and RFCLK1 with QPMX; keep D3 empty so BTH0 never drops WLAN. */
	{"qcom,cnss-kiwi",DSDT_BLUETOOTH_PATH,"BPMX","XMPB",pep_wcn7850_supplies,ARRAY_SIZE(pep_wcn7850_supplies),true},
	{"qcom,wcn7850-pmu",DSDT_BLUETOOTH_PATH,"BPMX","XMPB",pep_wcn_supplies,ARRAY_SIZE(pep_wcn_supplies),false},
};

static char pep_upper(char pmic){
	return (char)(pmic-'a'+'A');
}

/*
 * The PEP creates its WDF interrupts in a fixed order and WDF hands them the
 * _CRS interrupts in that order, so this is a contract with its InitHardware:
 * first the AMC-completion interrupt of the RSC DRV the application processor
 * votes through. An rpmh-rsc node has one interrupt per DRV, so qcom,drv-id
 * is the index.
 */
/* The RSC's own DRV; downstream gives it to a drv@N child instead. */
static int pep_rsc_drv(const void*fdt,int node,uint64_t*drv){
	int child;
	if(!acpi_dt_get_integer(fdt,node,"qcom,drv-id",drv))return 0;
	fdt_for_each_subnode(child,fdt,node)if(!acpi_dt_get_integer(fdt,child,"qcom,drv-id",drv))return 0;
	return ENOENT;
}

static void pep_add_rsc_interrupt(aml_bytes*resources,const void*fdt){
	uint64_t drv;
	uint32_t gsi;
	for(int node=acpi_dt_next_compatible(fdt,-1,PEP_RSC_COMPATIBLE);node>=0;
		node=acpi_dt_next_compatible(fdt,node,PEP_RSC_COMPATIBLE)){
		const char*label=fdt_getprop(fdt,node,"label",NULL);
		if(!label||strcmp(label,PEP_RSC_LABEL))continue;
		if(pep_rsc_drv(fdt,node,&drv)||acpi_dt_get_interrupt(fdt,node,(size_t)drv,&gsi,NULL)){
			acpi_dt_error("%s has no interrupt for its DRV",PEP_RSC_LABEL);
			return;
		}
		aml_gen_rd_interrupt(resources,AML_RD_INT_CONSUMER,&gsi,1);
		acpi_dt_info("%s DRV%u completion is GSIV %u",PEP_RSC_LABEL,(unsigned)drv,gsi);
		return;
	}
	acpi_dt_error("no %s node",PEP_RSC_LABEL);
}

static void pep_add_named_interrupt(aml_bytes*resources,const void*fdt,int node,const char*name){
	uint32_t gsi;
	int index=fdt_stringlist_search(fdt,node,"interrupt-names",name);
	if(index<0||acpi_dt_get_interrupt(fdt,node,(size_t)index,&gsi,NULL)){
		acpi_dt_error("%s has no %s interrupt",fdt_get_name(fdt,node,NULL),name);
		return;
	}
	aml_gen_rd_interrupt(resources,AML_RD_INT_CONSUMER,&gsi,1);
	acpi_dt_info("%s %s is GSIV %u",fdt_get_name(fdt,node,NULL),name,gsi);
}

static void pep_add_tsens_interrupts(aml_bytes*resources,const void*fdt){
	for(int node=acpi_dt_next_compatible(fdt,-1,PEP_TSENS_COMPATIBLE);node>=0;
		node=acpi_dt_next_compatible(fdt,node,PEP_TSENS_COMPATIBLE))
		for(size_t i=0;i<ARRAY_SIZE(pep_tsens_interrupts);i++)pep_add_named_interrupt(resources,fdt,node,pep_tsens_interrupts[i]);
}

static void pep_add_bwmon_interrupt(aml_bytes*resources,const void*fdt){
	uint32_t gsi;
	int node=acpi_dt_next_compatible(fdt,-1,PEP_BWMON_COMPATIBLE);
	if(node<0)return;
	if(acpi_dt_get_interrupt(fdt,node,0,&gsi,NULL)){
		acpi_dt_error("%s has no interrupt",fdt_get_name(fdt,node,NULL));
		return;
	}
	aml_gen_rd_interrupt(resources,AML_RD_INT_CONSUMER,&gsi,1);
	acpi_dt_info("%s is GSIV %u",fdt_get_name(fdt,node,NULL),gsi);
}

/* One string, or a package holding only it when @wrap. */
__attribute__((format(printf,3,4)))
static void pep_add_string(aml_bytes*elements,bool wrap,const char*format,...){
	aml_bytes value,package;
	char name[PEP_NAME_MAX];
	va_list arguments;
	va_start(arguments,format);
	vsnprintf(name,sizeof(name),format,arguments);
	va_end(arguments);
	aml_bytes_init(&value);
	aml_gen_string(&value,name);
	if(wrap){
		aml_bytes_init(&package);
		aml_gen_package(&package,1,&value);
		aml_bytes_append_bytes(elements,&package);
		aml_bytes_free(&package);
	}else aml_bytes_append_bytes(elements,&value);
	aml_bytes_free(&value);
}

static void pep_add_method_package(aml_bytes*device,const char*method,size_t count,const aml_bytes*elements){
	aml_bytes package,body;
	aml_bytes_init(&package);
	aml_gen_package(&package,count,elements);
	aml_bytes_init(&body);
	aml_gen_return(&body,&package);
	aml_gen_method(device,method,0,false,&body);
	aml_bytes_free(&body);
	aml_bytes_free(&package);
}

static uint32_t pep_rf_clock(const void*fdt,int node){
	int length;
	const uint32_t*clocks=acpi_dt_getprop(fdt,node,"clocks",&length);
	if(!clocks||length<(int)(2*sizeof(uint32_t)))return 0;
	int controller=acpi_dt_node_by_phandle(fdt,fdt32_to_cpu(clocks[0]));
	if(controller<0||!acpi_dt_compatible_contains(fdt,controller,PEP_RPMH_CLOCKS))return 0;
	uint32_t id=fdt32_to_cpu(clocks[1]);
	if(id<PEP_DT_RF_CLK1||id>PEP_DT_RF_CLK3_A)return 0;
	return (id-PEP_DT_RF_CLK1)/2+1;
}

/*
 * PPPM lists every RPMh regulator the tree describes that the PEP can name,
 * one single-string package each. PPRR gives, per bank used, the range name
 * and its first and last ids as three flat strings; the first is always entry
 * 1, since the PEP counts the cmd-db index from it. The PEP refuses an empty
 * package for either method.
 */
static void pep_add_ppp(aml_bytes*device,const void*fdt){
	aml_bytes resources,ranges;
	uint32_t highest[ARRAY_SIZE(pep_ppp_banks)]={0};
	uint64_t listed[ARRAY_SIZE(pep_ppp_banks)]={0};
	size_t resource_count=0,range_count=0;
	aml_bytes_init(&resources);
	for(int node=fdt_next_node(fdt,-1,NULL);node>=0;node=fdt_next_node(fdt,node,NULL)){
		dsdt_rpmh_rail_id rail;
		if(!dsdt_rpmh_rail(fdt,node,&rail))continue;
		for(size_t bank=0;bank<ARRAY_SIZE(pep_ppp_banks);bank++){
			const pep_ppp_bank*entry=&pep_ppp_banks[bank];
			if(entry->pmic!=rail.pmic||strcmp(entry->node,rail.kind)||rail.index>entry->count||rail.index>=64)continue;
			/* Downstream may hang several regulator nodes off one rail. */
			if(listed[bank]&(UINT64_C(1)<<rail.index))continue;
			listed[bank]|=UINT64_C(1)<<rail.index;
			pep_add_string(&resources,true,"PPP_RESOURCE_ID_%s%u_%c",entry->kind,rail.index,pep_upper(rail.pmic));
			if(rail.index>highest[bank])highest[bank]=rail.index;
			resource_count++;
		}
	}
	aml_bytes_init(&ranges);
	for(size_t bank=0;bank<ARRAY_SIZE(pep_ppp_banks);bank++){
		const pep_ppp_bank*entry=&pep_ppp_banks[bank];
		if(!highest[bank])continue;
		uint32_t last=highest[bank]<entry->contiguous?highest[bank]:entry->contiguous;
		pep_add_string(&ranges,false,"PPP_RESOURCE_RANGE_INFO_%s_%c",entry->kind,pep_upper(entry->pmic));
		pep_add_string(&ranges,false,"PPP_RESOURCE_ID_%s%u_%c",entry->kind,1U,pep_upper(entry->pmic));
		pep_add_string(&ranges,false,"PPP_RESOURCE_ID_%s%u_%c",entry->kind,last,pep_upper(entry->pmic));
		range_count+=3;
	}
	for(size_t i=0;i<ARRAY_SIZE(pep_board_devices);i++){
		int node=acpi_dt_find_compatible(fdt,pep_board_devices[i].compatible);
		if(node<0||!acpi_dt_is_enabled(fdt,node))continue;
		uint32_t clock=pep_rf_clock(fdt,node);
		if(!clock)continue;
		pep_add_string(&resources,true,"PPP_RESOURCE_ID_CXO_BUFFERS_RFCLK%u_A",clock);
		resource_count++;
		pep_add_string(&ranges,false,"PPP_RESOURCE_RANGE_INFO_CXO_BUFFERS_A");
		pep_add_string(&ranges,false,"PPP_RESOURCE_ID_CXO_BUFFERS_BBCLK1_A");
		pep_add_string(&ranges,false,"PPP_RESOURCE_ID_CXO_BUFFERS_DIVCLK3_A");
		range_count+=3;
		break;
	}
	if(resource_count){
		pep_add_method_package(device,"PPPM",resource_count,&resources);
		pep_add_method_package(device,"PPRR",range_count,&ranges);
	}
	acpi_dt_info("%u PPP resources in %u ranges",(unsigned)resource_count,(unsigned)(range_count/3));
	aml_bytes_free(&ranges);
	aml_bytes_free(&resources);
}

/*
 * The PEP recognises its own device by comparing the first ID Windows reports
 * against PEPH, so PEPH spells that ID out in full rather than repeat _HID.
 */
static void pep_add_hid(aml_bytes*device,const void*fdt){
	aml_bytes value,package,body;
	char id[32];
	dsdt_hid hid=dsdt_soc_hid(fdt,PEP_HID);
	snprintf(id,sizeof(id),"ACPI\\VEN_%.4s&DEV_%s",hid.text,&hid.text[4]);
	aml_bytes_init(&value);
	aml_gen_string(&value,id);
	aml_bytes_init(&package);
	aml_gen_package(&package,1,&value);
	aml_bytes_init(&body);
	aml_gen_return(&body,&package);
	aml_gen_method(device,"PEPH",0,false,&body);
	aml_bytes_free(&body);
	aml_bytes_free(&package);
	aml_bytes_free(&value);
}

static void pep_add_core_topology(aml_bytes*device,const acpi_dt_topology*topology){
	aml_bytes elements;
	if(!topology->cluster_count)return;
	aml_bytes_init(&elements);
	aml_gen_string(&elements,PEP_CORE_TOPOLOGY);
	for(size_t i=0;i<topology->cluster_count;i++)aml_gen_integer(&elements,topology->clusters[i].core_count);
	pep_add_method_package(device,"CTPM",topology->cluster_count+1,&elements);
	aml_bytes_free(&elements);
	acpi_dt_info("%u clusters",(unsigned)topology->cluster_count);
}

static void pep_add_frequency_caps(aml_bytes*device,const void*fdt,const acpi_dt_topology*topology){
	aml_bytes caps,package;
	uint64_t khz;
	size_t capped=0;
	aml_bytes_init(&caps);
	for(size_t core=0;core<topology->core_count;core++){
		if(acpi_dt_get_integer(fdt,topology->cores[core].node,PEP_CPU_MAX_FREQUENCY,&khz))khz=0;
		if(khz){
			capped++;
			acpi_dt_info("cpu %u capped at %u MHz",(unsigned)core,(unsigned)(khz/PEP_KHZ_PER_MHZ));
		}
		aml_gen_integer(&caps,khz/PEP_KHZ_PER_MHZ);
	}
	if(capped){
		aml_bytes_init(&package);
		aml_gen_package(&package,topology->core_count,&caps);
		pep_add_method_package(device,PEP_DCVS_CAP_METHOD,1,&package);
		aml_bytes_free(&package);
	}
	aml_bytes_free(&caps);
	acpi_dt_info("%u of %u cores capped",(unsigned)capped,(unsigned)topology->core_count);
}

static uint32_t pep_vreg_mode(const void*fdt,int regulator){
	uint64_t mode;
	if(!dsdt_rpmh_initial_mode(fdt,regulator,&mode))return PEP_VREG_MODE_HPM;
	switch(mode){
		case PEP_DT_VREG_MODE_RET:return PEP_VREG_MODE_RET;
		case PEP_DT_VREG_MODE_LPM:return PEP_VREG_MODE_LPM;
		default:return PEP_VREG_MODE_HPM;
	}
}

/* ("KEYWORD", Package(count){fields}) appended as one package. */
static void pep_add_resource(aml_bytes*elements,const char*keyword,size_t count,const aml_bytes*fields){
	aml_bytes inner,pair;
	aml_bytes_init(&inner);
	aml_gen_package(&inner,count,fields);
	aml_bytes_init(&pair);
	aml_gen_string(&pair,keyword);
	aml_bytes_append_bytes(&pair,&inner);
	aml_bytes_free(&inner);
	aml_gen_package(elements,2,&pair);
	aml_bytes_free(&pair);
}

static void pep_emit_rail(aml_bytes*elements,const char*name,uint32_t type,uint64_t uv,
                          bool enable,uint32_t mode){
	aml_bytes fields;
	bool bob=type==PEP_VREG_TYPE_BUCK_BOOST;
	aml_bytes_init(&fields);
	aml_gen_string(&fields,name);
	aml_gen_integer(&fields,type);
	aml_gen_integer(&fields,uv);
	aml_gen_integer(&fields,enable?1:0);
	aml_gen_integer(&fields,mode);
	if(!bob)aml_gen_integer(&fields,0);
	pep_add_resource(elements,"PMICVREGVOTE",bob?5:6,&fields);
	aml_bytes_free(&fields);
}

static bool pep_add_rail_vote(aml_bytes*elements,const void*fdt,int regulator,bool enable,uint64_t floor,bool full_power){
	char name[PEP_NAME_MAX];
	uint64_t microvolt;
	dsdt_rpmh_rail_id rail;
	if(!dsdt_rpmh_rail(fdt,regulator,&rail))return false;
	if(acpi_dt_get_integer(fdt,regulator,"regulator-min-microvolt",&microvolt))return false;
	if(microvolt<floor)microvolt=floor;
	for(size_t bank=0;bank<ARRAY_SIZE(pep_ppp_banks);bank++){
		const pep_ppp_bank*entry=&pep_ppp_banks[bank];
		if(entry->pmic!=rail.pmic||strcmp(entry->node,rail.kind))continue;
		bool smps=!strcmp(entry->node,"smps");
		if(!smps&&strcmp(entry->node,"ldo"))continue;
		if(rail.index>entry->count)continue;
		snprintf(name,sizeof(name),"PPP_RESOURCE_ID_%s%u_%c",entry->kind,rail.index,pep_upper(rail.pmic));
		pep_emit_rail(elements,name,smps?PEP_VREG_TYPE_SMPS:PEP_VREG_TYPE_LDO,
		              microvolt,enable,full_power?PEP_VREG_MODE_HPM:pep_vreg_mode(fdt,regulator));
		return true;
	}
	return false;
}

static bool pep_add_vreg_vote(aml_bytes*elements,const void*fdt,int regulator,bool enable){
	return pep_add_rail_vote(elements,fdt,regulator,enable,0,false);
}

/*
 * A vendor consumer states what it needs of a rail in qcom,<supply>-config
 * (minimum and maximum microvolts, load); the rail's own node only bounds
 * it. Its idle mode is raised by the WLAN PDC, which nothing programs
 * after handoff, so a powered device holds the rail at full power.
 */
static bool pep_add_supply_vote(aml_bytes*elements,const void*fdt,int consumer,const char*supply,int regulator,bool enable){
	char config[64];
	const char*name=acpi_dt_property_name(fdt,consumer,supply);
	size_t length=name?strlen(name):0;
	const uint32_t*cells;
	if(length>7&&length-7+14<sizeof(config)){
		snprintf(config,sizeof(config),"qcom,%.*s-config",(int)(length-7),name);
		if((cells=fdt_getprop(fdt,consumer,config,NULL)))
			return pep_add_rail_vote(elements,fdt,regulator,enable,fdt32_to_cpu(cells[0]),true);
	}
	return pep_add_vreg_vote(elements,fdt,regulator,enable);
}

static void pep_add_clock_vote(aml_bytes*elements,uint32_t clock,bool enable){
	aml_bytes fields;
	char name[PEP_NAME_MAX];
	snprintf(name,sizeof(name),"PPP_RESOURCE_ID_CXO_BUFFERS_RFCLK%u_A",clock);
	aml_bytes_init(&fields);
	aml_gen_string(&fields,name);
	aml_gen_integer(&fields,PEP_VREG_TYPE_CXO_BUFFER);
	aml_gen_integer(&fields,enable?1:0);
	pep_add_resource(elements,"PMICVREGVOTE",3,&fields);
	aml_bytes_free(&fields);
}

static bool pep_is_supply(const char*name){
	size_t length=strlen(name);
	return length>=7&&!strcmp(name+length-7,"-supply");
}

static bool pep_node_among(const void*fdt,int node,const char*const*compatible,size_t count){
	for(size_t i=0;i<count;i++)if(!fdt_node_check_compatible(fdt,node,compatible[i]))return true;
	return false;
}

static bool pep_supply_shared(const void*fdt,int supply,int consumer,const char*const*except,size_t count){
	const char*name;
	int property,length;
	uint32_t phandle=fdt_get_phandle(fdt,supply);
	if(!phandle)return false;
	for(int node=fdt_next_node(fdt,-1,NULL);node>=0;node=fdt_next_node(fdt,node,NULL)){
		if(node==consumer||!acpi_dt_is_enabled(fdt,node))continue;
		/* The over-current notifier names every rail to watch it, and draws from none. */
		if(!fdt_node_check_compatible(fdt,node,PEP_OCP_NOTIFIER)||pep_node_among(fdt,node,except,count))continue;
		fdt_for_each_property_offset(property,fdt,node){
			const uint32_t*value=fdt_getprop_by_offset(fdt,property,&name,&length);
			if(!value||!name||length!=(int)sizeof(uint32_t)||!pep_is_supply(name))continue;
			if(fdt32_to_cpu(value[0])==phandle)return true;
		}
	}
	return false;
}

/* Package(5){"DEVICE",path,Package(3){"COMPONENT",0,Package(2){"FSTATE",0}},on,off} */
static void pep_add_device_entry(
	aml_bytes*device,const char*method,const char*path,const aml_bytes*on,size_t on_count,
	const aml_bytes*off,size_t off_count
){
	aml_bytes fields,component,entry;
	aml_bytes_init(&fields);
	aml_gen_string(&fields,"FSTATE");
	aml_gen_integer(&fields,0);
	aml_bytes_init(&component);
	aml_gen_string(&component,"COMPONENT");
	aml_gen_integer(&component,0);
	aml_gen_package(&component,2,&fields);
	aml_bytes_free(&fields);
	aml_bytes_init(&fields);
	aml_gen_string(&fields,"DEVICE");
	aml_gen_string(&fields,path);
	aml_gen_package(&fields,3,&component);
	aml_gen_package(&fields,2+on_count,on);
	aml_gen_package(&fields,2+off_count,off);
	aml_bytes_free(&component);
	aml_bytes_init(&entry);
	aml_gen_package(&entry,5,&fields);
	aml_bytes_free(&fields);
	pep_add_method_package(device,method,1,&entry);
	aml_bytes_free(&entry);
}

static void pep_dstate(aml_bytes*elements,uint64_t state){
	aml_bytes_init(elements);
	aml_gen_string(elements,"DSTATE");
	aml_gen_integer(elements,state);
}

static bool pep_add_board_device(aml_bytes*device,const void*fdt,const pep_board_device*board){
	aml_bytes on,off;
	int supplies[PEP_BOARD_MAX_SUPPLIES];
	size_t on_count=0,off_count=0;
	int node=acpi_dt_find_compatible(fdt,board->compatible);
	if(node<0||!acpi_dt_is_enabled(fdt,node)||board->supply_count>PEP_BOARD_MAX_SUPPLIES)return false;
	for(size_t i=0;i<board->supply_count;i++){
		const uint32_t*phandle=acpi_dt_getprop(fdt,node,board->supplies[i],NULL);
		supplies[i]=phandle?acpi_dt_node_by_phandle(fdt,fdt32_to_cpu(phandle[0])):-1;
		/* A vendor binding may leave a rail to another device, a TDDI's to its panel. */
		if(!phandle){
			acpi_dt_info("%s names no %s; its power is not managed here",board->compatible,board->supplies[i]);
			return false;
		}
		if(supplies[i]<0){
			acpi_dt_warn("%s has no %s",board->compatible,board->supplies[i]);
			return false;
		}
	}
	pep_dstate(&on,0);
	pep_dstate(&off,3);
	for(size_t i=0;i<board->supply_count;i++){
		if(!pep_add_supply_vote(&on,fdt,node,board->supplies[i],supplies[i],true)){
			acpi_dt_warn("%s supply %s is not a PEP-nameable LDO",board->compatible,board->supplies[i]);
			aml_bytes_free(&on);
			aml_bytes_free(&off);
			return false;
		}
		on_count++;
	}
	uint32_t clock=pep_rf_clock(fdt,node);
	if(clock){
		pep_add_clock_vote(&on,clock,true);
		on_count++;
		if(!board->keep_on_d3){
			pep_add_clock_vote(&off,clock,false);
			off_count++;
		}
	}
	/* Off in reverse; a rail another consumer shares stays on in D3. */
	if(!board->keep_on_d3)for(size_t i=board->supply_count;i>0;i--){
		if(fdt_getprop(fdt,supplies[i-1],"regulator-always-on",NULL))continue;
		if(pep_supply_shared(fdt,supplies[i-1],node,NULL,0)){
			acpi_dt_info(
				"%s keeps %s on in D3, another consumer shares it",
				board->compatible,fdt_get_name(fdt,supplies[i-1],NULL)
			);
			continue;
		}
		if(pep_add_supply_vote(&off,fdt,node,board->supplies[i-1],supplies[i-1],false))off_count++;
	}
	pep_add_device_entry(device,board->method,board->path,&on,on_count,&off,off_count);
	aml_bytes_free(&on);
	aml_bytes_free(&off);
	acpi_dt_info("%s powers %s with %u supplies",board->method,board->path,(unsigned)on_count);
	return true;
}

static void pep_add_delay(aml_bytes*elements,uint64_t milliseconds){
	aml_bytes fields;
	aml_bytes_init(&fields);
	aml_gen_integer(&fields,milliseconds);
	pep_add_resource(elements,"DELAY",1,&fields);
	aml_bytes_free(&fields);
}

static void pep_add_named_setting(aml_bytes*elements,const char*keyword,const char*name,uint64_t action){
	aml_bytes fields;
	aml_bytes_init(&fields);
	aml_gen_string(&fields,name);
	aml_gen_integer(&fields,action);
	pep_add_resource(elements,keyword,2,&fields);
	aml_bytes_free(&fields);
}

static void pep_add_bus_vote(aml_bytes*elements,const char*master,const char*slave,uint64_t instantaneous,uint64_t average){
	aml_bytes fields;
	aml_bytes_init(&fields);
	aml_gen_integer(&fields,PEP_PCIE_ICB_TYPE);
	aml_gen_string(&fields,master);
	aml_gen_string(&fields,slave);
	aml_gen_integer(&fields,instantaneous);
	aml_gen_integer(&fields,average);
	pep_add_resource(elements,"BUSARB",5,&fields);
	aml_bytes_free(&fields);
}

static bool pep_add_tlmm_output(aml_bytes*elements,const void*fdt,int node,const char*property){
	aml_bytes fields;
	int length;
	const uint32_t*cells=acpi_dt_getprop(fdt,node,property,&length);
	if(!cells||length<(int)(3*sizeof(uint32_t)))return false;
	int controller=acpi_dt_node_by_phandle(fdt,fdt32_to_cpu(cells[0]));
	if(controller<0||!acpi_dt_compatible_contains(fdt,controller,"-tlmm"))return false;
	aml_bytes_init(&fields);
	aml_gen_integer(&fields,fdt32_to_cpu(cells[1]));
	aml_gen_integer(&fields,(fdt32_to_cpu(cells[2])&1)?0:1);
	aml_gen_integer(&fields,0);
	aml_gen_integer(&fields,PEP_TLMM_OUTPUT);
	aml_gen_integer(&fields,PEP_TLMM_PULL_DOWN);
	aml_gen_integer(&fields,PEP_TLMM_8MA);
	pep_add_resource(elements,"TLMMGPIO",6,&fields);
	aml_bytes_free(&fields);
	return true;
}

/*
 * The fan's level shifter follows its supply: raised after it on the way to
 * D0, dropped before it on the way to D3. The driver has zeroed the PWM by then.
 */
static void pep_add_fan_switch(aml_bytes*elements,uint32_t pin,bool on){
	aml_bytes fields;
	aml_bytes_init(&fields);
	aml_gen_integer(&fields,pin);
	aml_gen_integer(&fields,on?1:0);
	aml_gen_integer(&fields,0);
	aml_gen_integer(&fields,PEP_TLMM_OUTPUT);
	aml_gen_integer(&fields,PEP_TLMM_PULL_DOWN);
	aml_gen_integer(&fields,PEP_TLMM_2MA);
	pep_add_resource(elements,"TLMMGPIO",6,&fields);
	aml_bytes_free(&fields);
}

static bool pep_add_fan_device(aml_bytes*device,const void*fdt){
	aml_bytes on,off;
	int length;
	int node=acpi_dt_find_compatible(fdt,PEP_FAN_COMPATIBLE);
	if(node<0||!acpi_dt_is_enabled(fdt,node))return false;
	const uint32_t*supply=fdt_getprop(fdt,node,"ldo-supply",&length);
	int regulator=supply&&length==(int)sizeof(uint32_t)?acpi_dt_node_by_phandle(fdt,fdt32_to_cpu(supply[0])):-1;
	const uint32_t*cells=fdt_getprop(fdt,node,"shifter_en",&length);
	if(regulator<0||!cells||length!=(int)(3*sizeof(uint32_t))||fdt32_to_cpu(cells[2]))return false;
	int controller=acpi_dt_node_by_phandle(fdt,fdt32_to_cpu(cells[0]));
	if(controller<0||!acpi_dt_compatible_contains(fdt,controller,"-tlmm"))return false;
	uint32_t pin=fdt32_to_cpu(cells[1]);
	pep_dstate(&on,0);
	pep_dstate(&off,3);
	bool ok=pep_add_rail_vote(&on,fdt,regulator,true,0,true);
	if(ok){
		pep_add_fan_switch(&on,pin,true);
		pep_add_fan_switch(&off,pin,false);
		pep_add_rail_vote(&off,fdt,regulator,false,0,true);
		pep_add_device_entry(device,PEP_FAN_METHOD,PEP_FAN_PATH,&on,2,&off,2);
		acpi_dt_info("%s powers %s with its supply and GPIO%u",PEP_FAN_METHOD,PEP_FAN_PATH,(unsigned)pin);
	}
	aml_bytes_free(&on);
	aml_bytes_free(&off);
	return ok;
}

static size_t pep_add_node_supplies(aml_bytes*elements,const void*fdt,int node){
	const char*name;
	int property,length;
	size_t count=0;
	fdt_for_each_property_offset(property,fdt,node){
		const uint32_t*value=fdt_getprop_by_offset(fdt,property,&name,&length);
		if(!value||!name||length!=(int)sizeof(uint32_t)||!pep_is_supply(name))continue;
		int regulator=acpi_dt_node_by_phandle(fdt,fdt32_to_cpu(value[0]));
		if(regulator>=0&&pep_add_vreg_vote(elements,fdt,regulator,true))count++;
		else acpi_dt_warn("%s %s is not a PEP-nameable regulator",fdt_get_name(fdt,node,NULL),name);
	}
	return count;
}

static size_t pep_add_listed_supplies(aml_bytes*elements,const void*fdt,int node,const char*const*names,size_t count){
	size_t added=0;
	for(size_t i=0;i<count;i++){
		const uint32_t*phandle=acpi_dt_getprop(fdt,node,names[i],NULL);
		int regulator=phandle?acpi_dt_node_by_phandle(fdt,fdt32_to_cpu(phandle[0])):-1;
		if(regulator>=0&&pep_add_supply_vote(elements,fdt,node,names[i],regulator,true))added++;
		else acpi_dt_warn("%s %s is not a PEP-nameable regulator",fdt_get_name(fdt,node,NULL),names[i]);
	}
	return added;
}

static const pep_wcn_pmu*pep_wcn_pmu_of(const void*fdt,int node){
	for(size_t i=0;i<ARRAY_SIZE(pep_wcn_pmus);i++)
		if(acpi_dt_is_compatible(fdt,node,pep_wcn_pmus[i].compatible))return &pep_wcn_pmus[i];
	return NULL;
}

static bool pep_add_pcie_device(aml_bytes*device,const void*fdt){
	aml_bytes on,off,fields;
	size_t on_count=0;
	int phy=-1,length;
	int bridge=pcie_qcppx_bridge(fdt);
	if(bridge<0)return false;
	const uint32_t*phys=fdt_getprop(fdt,bridge,"phys",&length);
	if(phys&&length>=(int)sizeof(uint32_t))phy=acpi_dt_node_by_phandle(fdt,fdt32_to_cpu(phys[0]));
	int pmu=pcie_wcn_pmu(fdt);
	pep_dstate(&on,0);
	if(phy>=0)on_count+=pep_add_node_supplies(&on,fdt,phy);
	const pep_wcn_pmu*wcn=pmu>=0?pep_wcn_pmu_of(fdt,pmu):NULL;
	if(wcn){
		on_count+=pep_add_listed_supplies(&on,fdt,pmu,wcn->supplies,wcn->supply_count);
		uint32_t clock=pep_rf_clock(fdt,pmu);
		if(clock){
			pep_add_clock_vote(&on,clock,true);
			on_count++;
		}
		pep_add_delay(&on,PEP_PCIE_SETTLE_MS);
		on_count++;
		if(pep_add_tlmm_output(&on,fdt,pmu,PEP_PCIE_WLAN_ENABLE)){
			on_count++;
			pep_add_delay(&on,wcn->power_up_ms);
			on_count++;
		}
	}
	for(size_t i=0;i<ARRAY_SIZE(pep_pcie_footswitches);i++){
		pep_add_named_setting(&on,"FOOTSWITCH",pep_pcie_footswitches[i],1);
		on_count++;
	}
	pep_add_bus_vote(&on,"ICBID_MASTER_PCIE_0","ICBID_SLAVE_EBI1",PEP_PCIE_DDR_BANDWIDTH,PEP_PCIE_DDR_BANDWIDTH);
	on_count++;
	for(size_t i=0;i<ARRAY_SIZE(pep_pcie_clocks);i++){
		pep_add_named_setting(&on,"CLOCK",pep_pcie_clocks[i],PEP_CLOCK_ENABLE);
		on_count++;
	}
	for(size_t i=0;i<ARRAY_SIZE(pep_pcie_frequencies);i++){
		aml_bytes_init(&fields);
		aml_gen_string(&fields,pep_pcie_frequencies[i].name);
		aml_gen_integer(&fields,PEP_CLOCK_EN_SETFREQ);
		aml_gen_integer(&fields,pep_pcie_frequencies[i].frequency);
		aml_gen_integer(&fields,PEP_FREQ_MATCH_EXACT);
		pep_add_resource(&on,"CLOCK",4,&fields);
		aml_bytes_free(&fields);
		on_count++;
	}
	pep_dstate(&off,3);
	pep_add_device_entry(device,PEP_PCIE_METHOD,PCIE_QPPX_PATH,&on,on_count,&off,0);
	aml_bytes_free(&on);
	aml_bytes_free(&off);
	acpi_dt_info("%s powers %s with %u resources",PEP_PCIE_METHOD,PCIE_QPPX_PATH,(unsigned)on_count);
	return true;
}

#ifdef DSDT_CAMERA_POWER
/*
 * Camera clocks are runtime components, not boot or D0 votes. Component zero
 * holds the rails, and each other one a sensor clock, a receiver, the CCI, the
 * fabric or the TFE. PoFx moves them in any order, and the PEP waits without
 * limit for a domain to collapse: so each holds all that supplies its own part.
 */
static void pep_camera_rate(aml_bytes*state,const dsdt_camera_clock*clock){
	aml_bytes fields;
	aml_bytes_init(&fields);
	aml_gen_string(&fields,clock->name);
	aml_gen_integer(&fields,PEP_CLOCK_EN_SETFREQ);
	aml_gen_integer(&fields,clock->rate);
	aml_gen_integer(&fields,PEP_FREQ_MATCH_EXACT);
	pep_add_resource(state,"CLOCK",4,&fields);
	aml_bytes_free(&fields);
}

static void pep_camera_rail(aml_bytes*state,const char*rail,uint32_t corner){
	aml_bytes fields;
	aml_bytes_init(&fields);
	aml_gen_integer(&fields,1); /* required client */
	aml_gen_string(&fields,rail);
	aml_gen_integer(&fields,corner);
	pep_add_resource(state,"NPARESOURCE",3,&fields);
	aml_bytes_free(&fields);
}

/* PEP selects the peripheral function. Keep the GPIO output driver off.
 * The peripheral itself controls the direction while the pin is muxed. */
static void pep_camera_pad(aml_bytes*state,const dsdt_tlmm_pin*pin){
	aml_bytes fields;
	aml_bytes_init(&fields);
	aml_gen_integer(&fields,pin->number);
	aml_gen_integer(&fields,0);
	aml_gen_integer(&fields,pin->mux);
	aml_gen_integer(&fields,0);
	aml_gen_integer(&fields,pin->pull);
	aml_gen_integer(&fields,pin->drive);
	pep_add_resource(state,"TLMMGPIO",6,&fields);
	aml_bytes_free(&fields);
}

static size_t pep_camera_domain(aml_bytes*state,const dsdt_camera_plan*plan,bool active,bool reference){
	const dsdt_camera_soc*soc=plan->soc;
	size_t count=0;
	for(size_t i=0;i<soc->count;i++){
		const dsdt_camera_resource*r=soc->resources+(active?i:soc->count-i-1);
		if(r->type==CAMERA_MCLK_AHB&&!plan->sensors)continue;
		/* Critical references have no matching release. Never add a
		 * fresh reference to those branches on every F1 exit. */
		if(soc->keep_enabled(r))continue;
		if(reference!=(r->type==CAMERA_RAIL))continue;
		if(r->type==CAMERA_RAIL)pep_camera_rail(state,r->name,active?r->value:0);
		else pep_add_named_setting(state,r->type==CAMERA_DOMAIN?"FOOTSWITCH":"CLOCK",
		                            r->name,active?PEP_CLOCK_ENABLE:PEP_CLOCK_DISABLE);
		count++;
	}
	return count;
}

/*
 * One component's votes for the rails and the top domain. The PEP counts them
 * by component, so the domain goes with the last of them, and as it has seen it
 * collapse before it goes on, the rails after that.
 */
static size_t pep_camera_hold(aml_bytes*state,const dsdt_camera_plan*plan,bool active){
	size_t count=pep_camera_domain(state,plan,active,active);
	return count+pep_camera_domain(state,plan,active,!active);
}

static size_t pep_camera_cci(aml_bytes*state,const dsdt_camera_plan*plan,bool active){
	size_t count;
	if(active){
		count=pep_camera_hold(state,plan,true);
		for(size_t i=0;i<plan->pad_count;i++)pep_camera_pad(state,&plan->cci_pads[i].active);
		for(size_t i=0;i<plan->buses;i++)pep_camera_rate(state,&plan->cci[i]);
	}else{
		for(size_t i=plan->buses;i>0;i--)
			pep_add_named_setting(state,"CLOCK",plan->cci[i-1].name,PEP_CLOCK_DISABLE);
		for(size_t i=plan->pad_count;i>0;i--)pep_camera_pad(state,&plan->cci_pads[i-1].sleep);
		count=pep_camera_hold(state,plan,false);
	}
	return count+plan->buses+plan->pad_count;
}

bool dsdt_supply_shared(const void*fdt,int supply,int consumer,const char*const*except,size_t count){
	return pep_supply_shared(fdt,supply,consumer,except,count);
}

/* Reject a missing PPP resource before publishing a matching CPLN entry. The
 * PEP's ids of PMIC B's LDOs above 4 lie apart, where no range can reach them.
 * It takes the number of an id outside every range from its name, and only needs
 * the bank to have a range, which pep_add_ppp gives each bank it lists. */
bool dsdt_camera_rail(const dsdt_rpmh_rail_id*rail,dsdt_camera_vote*vote){
	bool ldo=rail&&!strcmp(rail->kind,"ldo"),bob=rail&&!strcmp(rail->kind,"bob");
	if(!rail||!rail->index||(!ldo&&!bob))return false;
	for(size_t i=0;i<ARRAY_SIZE(pep_ppp_banks);i++){
		const pep_ppp_bank*bank=pep_ppp_banks+i;
		if(bank->pmic!=rail->pmic||strcmp(bank->node,rail->kind))continue;
		if(rail->index>bank->count)return false;
		snprintf(vote->name,sizeof(vote->name),"PPP_RESOURCE_ID_%s%u_%c",
		         bank->kind,rail->index,pep_upper(rail->pmic));
		vote->type=bob?PEP_VREG_TYPE_BUCK_BOOST:PEP_VREG_TYPE_LDO;
		vote->mode=PEP_VREG_MODE_HPM;
		return true;
	}
	return false;
}

/* PPP combines independent component voters by OR for enable and MAX for
 * voltage. Each receiver must release its own vote, including shared rails. */
static size_t pep_camera_phy(aml_bytes*state,const dsdt_camera_plan*plan,const dsdt_camera_phy*p,bool enable){
	size_t count;
	if(enable){
		count=pep_camera_hold(state,plan,true);
		pep_emit_rail(state,p->pll.name,PEP_VREG_TYPE_LDO,p->pll.uv,true,PEP_VREG_MODE_HPM);
		pep_emit_rail(state,p->analog.name,PEP_VREG_TYPE_LDO,p->analog.uv,true,PEP_VREG_MODE_HPM);
		pep_camera_rate(state,&p->rx);
		pep_camera_rate(state,&p->timer);
	}else{
		pep_add_named_setting(state,"CLOCK",p->timer.name,PEP_CLOCK_DISABLE);
		pep_add_named_setting(state,"CLOCK",p->rx.name,PEP_CLOCK_DISABLE);
		pep_emit_rail(state,p->analog.name,PEP_VREG_TYPE_LDO,p->analog.uv,false,PEP_VREG_MODE_HPM);
		pep_emit_rail(state,p->pll.name,PEP_VREG_TYPE_LDO,p->pll.uv,false,PEP_VREG_MODE_HPM);
		count=pep_camera_hold(state,plan,false);
	}
	return count+4;
}

static size_t pep_camera_gates(aml_bytes*state,const dsdt_camera_gate*gates,size_t count,bool active){
	for(size_t i=0;i<count;i++){
		const dsdt_camera_gate*g=gates+(active?i:count-1-i);
		if(active&&g->rate){
			dsdt_camera_clock clock={.name=g->name,.rate=g->rate};
			pep_camera_rate(state,&clock);
		}else pep_add_named_setting(state,"CLOCK",g->name,active?PEP_CLOCK_ENABLE:PEP_CLOCK_DISABLE);
	}
	return count;
}

static size_t pep_camera_fabric(aml_bytes*state,const dsdt_camera_plan*plan,bool active){
	const dsdt_camera_pipeline*p=&plan->pipeline;
	size_t count;
	if(active){
		count=pep_camera_hold(state,plan,true);
		/* A 1280x960 NV12 viewfinder writes 55.3 MB/s at 30 fps.
		 * CPAS also specifies a minimum peak rate for the RT fabric. */
		pep_add_bus_vote(state,"ICBID_MASTER_CAMNOC_HF0","ICBID_SLAVE_EBI1",p->min_ib,64ULL<<20);
		pep_add_bus_vote(state,"ICBID_MASTER_CAMNOC_SF","ICBID_SLAVE_EBI1",400ULL<<20,64ULL<<20);
		count+=pep_camera_gates(state,p->fabric,ARRAY_SIZE(p->fabric),true);
	}else{
		count=pep_camera_gates(state,p->fabric,ARRAY_SIZE(p->fabric),false);
		pep_add_bus_vote(state,"ICBID_MASTER_CAMNOC_SF","ICBID_SLAVE_EBI1",0,0);
		pep_add_bus_vote(state,"ICBID_MASTER_CAMNOC_HF0","ICBID_SLAVE_EBI1",0,0);
		count+=pep_camera_hold(state,plan,false);
	}
	return count+2;
}

/* The TFE writes through the fabric, and holds that too. */
static size_t pep_camera_tfe(aml_bytes*state,const dsdt_camera_plan*plan,bool active){
	const dsdt_camera_pipeline*p=&plan->pipeline;
	size_t count;
	if(active){
		count=pep_camera_fabric(state,plan,true);
		pep_add_named_setting(state,"FOOTSWITCH",p->tfe_domain,PEP_CLOCK_ENABLE);
		count+=pep_camera_gates(state,p->tfe,ARRAY_SIZE(p->tfe),true);
	}else{
		count=pep_camera_gates(state,p->tfe,ARRAY_SIZE(p->tfe),false);
		pep_add_named_setting(state,"FOOTSWITCH",p->tfe_domain,PEP_CLOCK_DISABLE);
		count+=pep_camera_fabric(state,plan,false);
	}
	return count+1;
}

static size_t pep_camera_supply(aml_bytes*state,const dsdt_camera_supply*s,bool on){
	aml_bytes fields;
	if(!on&&s->keep)return 0;
	if(s->rail.name[0]){
		pep_emit_rail(state,s->rail.name,s->rail.type?:PEP_VREG_TYPE_LDO,s->rail.uv,on,
		              s->rail.mode?:PEP_VREG_MODE_HPM);
		return 1;
	}
	aml_bytes_init(&fields);
	aml_gen_integer(&fields,s->pin.number);
	aml_gen_integer(&fields,on==s->high);
	aml_gen_integer(&fields,s->pin.mux);
	aml_gen_integer(&fields,PEP_TLMM_OUTPUT);
	aml_gen_integer(&fields,s->pin.pull);
	aml_gen_integer(&fields,s->pin.drive);
	pep_add_resource(state,"TLMMGPIO",6,&fields);
	aml_bytes_free(&fields);
	return 1;
}

/* Follow each sensor's planned supply order on power-up, each settled before the next, and back in reverse. */
static size_t pep_camera_supplies(aml_bytes*state,const dsdt_camera_plan*plan,unsigned i,bool active){
	const uint8_t*order=plan->supply_order[i];
	size_t n_roles=plan->supply_count[i],count=0;
	for(size_t n=0;n<n_roles;n++){
		unsigned role=order[active?n:n_roles-1-n];
		if(!(plan->supplied[i]&(1U<<role))||!pep_camera_supply(state,&plan->supplies[i][role],active))continue;
		count++;
		/* The lens is no supply that another waits for as it goes. */
		if(!active&&role==CAMERA_VAF)continue;
		pep_add_delay(state,1);
		count++;
	}
	return count;
}

/*
 * A sensor's supplies. The PEP runs F-states by itself, as a device starts again
 * and after hibernation, and would power a camera that nobody opened. P-states
 * wait for the driver to ask. No clock, domain or bus vote may be in them: such
 * a one keeps the crystal on, and the PEP stops the system for it.
 */
static void pep_camera_supply_states(aml_bytes*component,const dsdt_camera_plan*plan,unsigned i){
	aml_bytes state,set;
	for(unsigned n=0;n<2;n++){
		aml_bytes_init(&state);
		aml_gen_string(&state,"FSTATE");
		aml_gen_integer(&state,n);
		aml_gen_package(component,2,&state);
		aml_bytes_free(&state);
	}
	aml_bytes_init(&set);
	aml_gen_string(&set,"PSTATE_SET");
	aml_gen_integer(&set,0);
	for(unsigned on=0;on<2;on++){
		aml_bytes_init(&state);
		aml_gen_string(&state,"PSTATE");
		aml_gen_integer(&state,on);
		size_t count=pep_camera_supplies(&state,plan,i,on!=0);
		aml_gen_package(&set,2+count,&state);
		aml_bytes_free(&state);
	}
	aml_bytes_init(&state);
	aml_gen_string(&state,"ABANDON_PSTATE");
	aml_gen_integer(&state,0);
	aml_gen_package(&set,2,&state);
	aml_bytes_free(&state);
	aml_gen_package(component,5,&set);
	aml_bytes_free(&set);
}

static size_t pep_camera_sensor(aml_bytes*state,const dsdt_camera_plan*plan,unsigned i,bool active){
	const dsdt_camera_pad*pad=plan->mclk_pads+i;
	size_t count;
	if(active){
		count=pep_camera_hold(state,plan,true);
		pep_camera_pad(state,&pad->active);
		pep_camera_rate(state,&plan->mclk[i]);
		return count+2;
	}
	pep_add_named_setting(state,"CLOCK",plan->mclk[i].name,PEP_CLOCK_DISABLE);
	if(pad->sleep.function)pep_camera_pad(state,&pad->sleep);
	count=pep_camera_hold(state,plan,false);
	return count+(pad->sleep.function?2:1);
}

static bool pep_add_camera_device(aml_bytes*device,acpi_dt_context*context){
	aml_bytes fields,component,state,entry,idle;
	if(!context->topology.core_count||context->camera_plan)return false;
	/* Too large for the stack. The later camera descriptor publishes the same resolved plan. */
	dsdt_camera_plan*plan=malloc(sizeof(*plan));
	if(!plan||!dsdt_camera_power_plan(context,plan)){
		free(plan);
		return false;
	}
	context->camera_plan=plan;
	aml_bytes_init(&fields);
	aml_gen_string(&fields,"DEVICE");
	aml_gen_string(&fields,"\\_SB.CMSS");
	unsigned cci=1+plan->sensors+plan->receivers;
	unsigned count_components=cci+1+(plan->pipeline.cpas_size?2:0);
	for(unsigned i=0;i<count_components;i++){
		aml_bytes_init(&component);
		aml_gen_string(&component,"COMPONENT");
		aml_gen_integer(&component,i);
		/* F0 preparation must not power the camera. The first F1 idle
		 * callback precedes activation. PEP owns both domain votes. */
		aml_bytes_init(&state);
		aml_gen_string(&state,"FSTATE");
		aml_gen_integer(&state,0);
		aml_gen_package(&component,2,&state);
		aml_bytes_free(&state);
		aml_bytes_init(&idle);
		aml_gen_string(&idle,"FSTATE");
		aml_gen_integer(&idle,1);
		for(unsigned level=0;level<=1;level++){
			size_t count;
			aml_bytes_init(&state);
			aml_gen_string(&state,level?"EXIT":"ENTER");
			if(!i)count=pep_camera_domain(&state,plan,level!=0,true);
			else if(i<=plan->sensors)count=pep_camera_sensor(&state,plan,i-1,level!=0);
			else if(i<cci)count=pep_camera_phy(&state,plan,&plan->phy[i-plan->sensors-1],level!=0);
			else if(i==cci)count=pep_camera_cci(&state,plan,level!=0);
			else if(i==cci+1)count=pep_camera_fabric(&state,plan,level!=0);
			else count=pep_camera_tfe(&state,plan,level!=0);
			aml_gen_package(&idle,1+count,&state);
			aml_bytes_free(&state);
		}
		aml_gen_package(&component,4,&idle);
		aml_bytes_free(&idle);
		/* PoFx leaves the components in F0 as the driver unregisters, and nobody idles them after that. */
		aml_bytes_init(&state);
		aml_gen_string(&state,"ABANDON_FSTATE");
		aml_gen_integer(&state,1);
		aml_gen_package(&component,2,&state);
		aml_bytes_free(&state);
		aml_gen_package(&fields,5,&component);
		aml_bytes_free(&component);
	}
	/* Last, so that the numbers before do not depend on who powers a sensor. */
	for(unsigned i=0;i<plan->sensors;i++){
		if(!plan->supplied[i])continue;
		aml_bytes_init(&component);
		aml_gen_string(&component,"COMPONENT");
		aml_gen_integer(&component,dsdt_camera_supply_component(plan,i));
		pep_camera_supply_states(&component,plan,i);
		aml_gen_package(&fields,5,&component);
		aml_bytes_free(&component);
		count_components++;
	}
	aml_bytes_init(&entry);
	aml_gen_package(&entry,2+count_components,&fields);
	pep_add_method_package(device,"CPMX",1,&entry);
	aml_bytes_free(&entry);
	aml_bytes_free(&fields);
	acpi_dt_info("camera power: %u control clocks and %u sensor clocks",plan->buses,plan->sensors);
	return true;
}
#endif

static void pep_add_standard_resources(aml_bytes*device,acpi_dt_context*context){
	const void*fdt=context->fdt;
	aml_bytes names,empty;
	const char*emitted[ARRAY_SIZE(pep_board_devices)];
	size_t count=1,emitted_count=0;
	aml_bytes_init(&names);
	aml_gen_string(&names,PEP_OEM_RESOURCE_LIST);
	for(size_t i=0;i<ARRAY_SIZE(pep_board_devices);i++){
		bool duplicate=false;
		for(size_t j=0;j<emitted_count;j++)
			if(!strcmp(emitted[j],pep_board_devices[i].method)){
				duplicate=true;
				break;
			}
		if(duplicate||!pep_add_board_device(device,fdt,&pep_board_devices[i]))continue;
		emitted[emitted_count++]=pep_board_devices[i].method;
		aml_gen_string(&names,pep_board_devices[i].stnd);
		count++;
	}
	if(pep_add_fan_device(device,fdt)){
		aml_gen_string(&names,PEP_FAN_STND);
		count++;
	}
	if(pep_add_pcie_device(device,fdt)){
		aml_gen_string(&names,PEP_PCIE_STND);
		count++;
	}
#ifdef DSDT_CAMERA_POWER
	if(pep_add_camera_device(device,context)){
		aml_gen_string(&names,"XMPC");
		count++;
	}
#endif
	pep_add_method_package(device,"STND",count,&names);
	aml_bytes_free(&names);
	aml_bytes_init(&empty);
	pep_add_method_package(device,PEP_OEM_RESOURCE_METHOD,0,&empty);
	aml_bytes_free(&empty);
}

/* NPUR(idle) stores the idle count in AGR0._PUR and notifies AGR0. */
static void pep_add_core_parking(aml_bytes*device){
	aml_bytes body,store,arg,pur,slot,index,null,object,value;
	aml_gen_name_integer(device,PEP_ROST_NAME,0);
	aml_bytes_init(&arg);
	aml_gen_arg(&arg,0);
	aml_bytes_init(&pur);
	aml_gen_name_string(&pur,PEP_AGGREGATOR_PUR_PATH);
	aml_bytes_init(&slot);
	aml_gen_integer(&slot,PEP_PUR_IDLE_INDEX);
	aml_bytes_init(&null);
	aml_bytes_append_byte(&null,0);
	aml_bytes_init(&index);
	aml_gen_index(&index,&pur,&slot,&null);
	aml_bytes_init(&body);
	aml_bytes_init(&store);
	aml_gen_store(&store,&arg,&index);
	aml_bytes_append_bytes(&body,&store);
	aml_bytes_init(&object);
	aml_gen_name_string(&object,PEP_AGGREGATOR_PATH);
	aml_bytes_init(&value);
	aml_gen_integer(&value,PEP_PUR_NOTIFY);
	aml_gen_notify(&body,&object,&value);
	aml_gen_method(device,PEP_NPUR_NAME,1,false,&body);
	aml_bytes_free(&value);
	aml_bytes_free(&object);
	aml_bytes_free(&store);
	aml_bytes_free(&body);
	aml_bytes_free(&index);
	aml_bytes_free(&null);
	aml_bytes_free(&slot);
	aml_bytes_free(&pur);
	aml_bytes_free(&arg);
}

static void pep_add_processor_aggregator(aml_bytes*scope){
	aml_bytes device,elements,package,body,status,target;
	aml_bytes_init(&device);
	aml_gen_name_string8(&device,"_HID",PEP_AGGREGATOR_HID);
	aml_bytes_init(&elements);
	aml_gen_integer(&elements,PEP_PUR_REVISION);
	aml_gen_integer(&elements,0);
	aml_bytes_init(&package);
	aml_gen_package(&package,2,&elements);
	aml_gen_name_bytes(&device,"_PUR",&package);
	aml_bytes_init(&status);
	aml_gen_arg(&status,PEP_OST_STATUS_ARG);
	aml_bytes_init(&target);
	aml_gen_name_string(&target,PEP_ROST_PATH);
	aml_bytes_init(&body);
	aml_gen_store(&body,&status,&target);
	aml_gen_method(&device,"_OST",3,false,&body);
	aml_gen_device(scope,PEP_AGGREGATOR_NAME,&device);
	aml_bytes_free(&body);
	aml_bytes_free(&target);
	aml_bytes_free(&status);
	aml_bytes_free(&package);
	aml_bytes_free(&elements);
	aml_bytes_free(&device);
	acpi_dt_info("%s is %s",PEP_AGGREGATOR_NAME,PEP_AGGREGATOR_HID);
}

static void pep_begin(aml_bytes*scope,acpi_dt_context*context){
	aml_bytes device,resources,properties;
	const void*fdt=context->fdt;
	if(!context->topology.core_count)return;
	aml_bytes_init(&device);
	aml_gen_name_string8(&device,"_HID",dsdt_soc_hid(fdt,PEP_HID).text);
	aml_gen_name_string8(&device,"_CID",PEP_CID);
	aml_gen_alias(&device,"\\_SB.PSUB","_SUB");
	aml_gen_name_integer(&device,"_UID",0);
	aml_gen_name_integer(&device,"_STA",PEP_STA_PRESENT);
	aml_bytes_init(&properties);
	if(dsdt_add_reserved_region_property(&properties,fdt,"cmd-db",NULL,"qcom,cmd-db"))
		dsdt_add_properties(&device,&properties,1);
	aml_bytes_free(&properties);
	aml_bytes_init(&resources);
	pep_add_rsc_interrupt(&resources,fdt);
	pep_add_tsens_interrupts(&resources,fdt);
	pep_add_bwmon_interrupt(&resources,fdt);
	if(resources.size)aml_gen_current_resources(&device,&resources);
	aml_bytes_free(&resources);
	pep_add_hid(&device,fdt);
	pep_add_ppp(&device,fdt);
	pep_add_core_topology(&device,&context->topology);
	pep_add_frequency_caps(&device,fdt,&context->topology);
	pep_add_standard_resources(&device,context);
	pep_add_core_parking(&device);
	aml_gen_device(scope,PEP_DEVICE_NAME,&device);
	aml_bytes_free(&device);
	pep_add_processor_aggregator(scope);
	acpi_dt_info("%s is %s",PEP_DEVICE_NAME,dsdt_soc_hid(fdt,PEP_HID).text);
}

/* The IPCC is published later in the walk, so its dependency goes in a scope. */
static void pep_end(aml_bytes*scope,acpi_dt_context*context,size_t claimed){
	aml_bytes body;
	if(!context->topology.core_count)return;
	int node=acpi_dt_next_compatible(context->fdt,-1,PEP_IPCC_COMPATIBLE);
	if(node<0)return;
	const char*path=acpi_namespace_lookup(&context->namespace,node);
	if(!path)return;
	aml_bytes_init(&body);
	dsdt_add_dependency(&body,path);
	aml_gen_scope(scope,PEP_DEVICE_NAME,&body);
	aml_bytes_free(&body);
	acpi_dt_info("%s depends on %s",PEP_DEVICE_NAME,path);
}

const driver_acpi_ops qcom_rpmhpd_acpi={
	.dt_order=ACPI_DT_PEP,
	.dt_begin=pep_begin,
	.dt_end=pep_end,
};
ACPI_DRIVER_HOST(qcom_rpmhpd_acpi,NULL,false);
