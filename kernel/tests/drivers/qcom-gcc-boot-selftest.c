/* SPDX-License-Identifier: LGPL-3.0-or-later */
#define TAG "qcom-gcc-boot-test"
#include"../../drivers/soc/clock/qcom/qcom-gcc/core/qcom-gcc-private.h"
#include<kernel/core/cmdline.h>
#include<kernel/fs/filesystem.h>
#include<kernel/tests/selftest.h>
#include<stdio.h>

static char test_dtb[128],test_node[128],test_consumer[128];
REGISTER_CMDLINE(gcc_boot_test_dtb){
	.key="gcc_boot_test_dtb=",.type=cmd_cb_str,
	.target.ptr=test_dtb,.val_len=sizeof(test_dtb),
};
REGISTER_CMDLINE(gcc_boot_test_node){
	.key="gcc_boot_test_node=",.type=cmd_cb_str,
	.target.ptr=test_node,.val_len=sizeof(test_node),
};
REGISTER_CMDLINE(gcc_boot_test_consumer){
	.key="gcc_boot_test_consumer=",.type=cmd_cb_str,
	.target.ptr=test_consumer,.val_len=sizeof(test_consumer),
};

struct boot_input{
	device dev;
	clk_fixed_rate fixed;
	clk_hw*hw;
	clk_hw*slots[64];
	clk_provider provider;
	char name[40];
	bool registered;
};

struct boot_fixture{
	fdt tree;
	device dev;
	device_mem resource;
	const driver*driver;
	struct boot_input inputs[16];
	unsigned num_inputs;
	uint8_t*before;
	bool probed;
};

static int boot_inputs(struct boot_fixture*f){
	int count=of_count_phandle_with_args(&f->dev.of,"clocks","#clock-cells");
	if(count<0||count>ARRAY_SIZE(f->inputs))return E2BIG;
	for(int i=0;i<count;i++){
		of_phandle_args args;
		struct boot_input*input=&f->inputs[f->num_inputs];
		uint32_t rate=19200000;
		int r=of_parse_phandle_with_args(&f->dev.of,"clocks","#clock-cells",i,&args);
		if(r)return r;
		if(args.args_count>1||(args.args_count&&args.args[0]>=ARRAY_SIZE(input->slots)))return E2BIG;
		bool duplicate=false;
		for(unsigned j=0;j<f->num_inputs;j++)
			if(f->inputs[j].provider.of_node==args.node.node)duplicate=true;
		if(duplicate)continue;
		(void)of_read_u32(&args.node,"clock-frequency",&rate);
		snprintf(input->name,sizeof(input->name),"gcc-boot-input-%u",f->num_inputs);
		input->dev.status=DEVICE_STARTED;
		strlcpy(input->dev.id,input->name,sizeof(input->dev.id));
		input->hw=clk_fixed_rate_init(&input->fixed,input->name,rate);
		if(!input->hw)return errno?:ENOMEM;
		if((r=clk_hw_register(input->hw))!=0)return r;
		input->registered=true;
		f->num_inputs++;
		for(unsigned j=0;j<ARRAY_SIZE(input->slots);j++)input->slots[j]=input->hw;
		input->provider=(clk_provider){
			.dev=&input->dev,.of_fdt=f->tree,.of_node=args.node.node,
			.clocks=input->slots,
			.num_clocks=ARRAY_SIZE(input->slots),.clock_cells=args.args_count,
		};
		/* Fixed test inputs must not execute a PHY's consumer assignments. */
		if((r=clk_provider_register(&input->provider))!=0)return r;
		input->provider.of_node_valid=true;
	}
	return 0;
}

static int boot_fixture_free(struct boot_fixture*f){
	int r;
	if(f->probed&&(r=f->driver->remove(&f->dev))!=0)return r;
	while(f->num_inputs){
		struct boot_input*input=&f->inputs[f->num_inputs-1];
		if(input->provider.registered&&(r=clk_provider_unregister(&input->provider))!=0)return r;
		if(input->registered&&(r=clk_hw_unregister(input->hw))!=0)return r;
		f->num_inputs--;
	}
	free(f->dev.data);
	free((void*)(uintptr_t)f->resource.base);
	free(f->before);
	free(f->tree);
	free(f);
	return 0;
}

static int boot_camera_clocks(struct boot_fixture*f,unsigned*passed,unsigned*failed){
	qcom_gcc_data*data=f->dev.data;
	uint8_t*regs=(void*)(uintptr_t)f->resource.base;
	uint32_t id=58;
	clk_hw*hw=qcom_gcc_xlate(&data->clock_provider,&id,1);
	clk clock={.hw=hw},*consumer_clock=NULL,*xo=NULL;
	int r=0;
#define check(c,w) do{if(c)(*passed)++;else{(*failed)++;log_error("FAIL: %s",w);}}while(0)
	check(hw&&!strcmp(hw->name,"cam_cc_drv_ahb_clk"),"resolve RSC AHB clock");
	if(!hw)return EINVAL;
	mmio_write32(regs+0x10,62);
	mmio_write32(regs+0x14,0x8000);
	mmio_write32(regs+0x18,(1U<<10)|(2U<<14));
	mmio_write32(regs+0x1014c,(2U<<8)|14U);
	check(clk_get_rate(&clock)==80000000,"derive the 80MHz RSC clock");
	mmio_write32(regs+0x1014c,1);
	check(clk_get_rate(&clock)==19200000,"derive the 19.2MHz RSC clock");
	xo=of_is_compatible(&f->dev.of,"qcom,sm8550-camcc")?
		clk_get_index(&f->dev,1):clk_get(&f->dev,"bi_tcxo");
	check(xo&&data->clocks[111].parent_hws[0]==xo->hw,
		"keep interface and oscillator inputs distinct");
	clk_put(xo);
	mmio_write32(regs+0x142d8,BIT(8));
	check(!hw->ops->enable(hw)&&
		mmio_read32(regs+0x142d8)==(BIT(8)|BIT(0)),
		"preserve unrelated RSC branch control bits");
	id=0;
	check(!qcom_gcc_xlate(&data->clock_provider,&id,1),
		"reject unsupported camera clock IDs");
	if(test_consumer[0]){
		device consumer={.status=DEVICE_STARTED};
		consumer.of=(of_node){.fdt=&f->tree,.node=fdt_path_offset(f->tree,test_consumer)};
		f->dev.status=DEVICE_STARTED;
		data->clock_provider.of_fdt=f->tree;
		data->clock_provider.of_node=f->dev.of.node;
		data->clock_provider.of_node_valid=true;
		if(consumer.of.node<0)return ENOENT;
		consumer_clock=clk_get_index(&consumer,0);
		if(!consumer_clock)r=errno?:ENODEV;
		check(consumer_clock&&consumer_clock->hw==hw,
			"resolve the camera RSC consumer");
		clk_put(consumer_clock);
	}
#undef check
	return r;
}

static int boot_exact_dt(unsigned*passed,unsigned*failed){
	struct boot_fixture*f=zalloc(sizeof(*f));
	qcom_gcc_data*data;
	const qcom_gcc_profile*profile;
	file*handle=NULL;
	size_t length,done;
	uint64_t base,size;
	int node,r,cleanup;
	if(!f)return ENOMEM;
	if((r=file_open(NULL,&handle,test_dtb,FILE_READ))!=0)goto out;
	if((r=file_get_size(handle,&length))!=0)goto out;
	if(length<sizeof(struct fdt_header)||length>4U*1024U*1024U){r=EINVAL;goto out;}
	if(!(f->tree=malloc(length))){r=ENOMEM;goto out;}
	if((r=file_read(handle,f->tree,length,&done))!=0)goto out;
	if(done!=length||fdt_check_header(f->tree)||fdt_totalsize(f->tree)>length){r=EINVAL;goto out;}
	if((node=fdt_path_offset(f->tree,test_node))<0){r=ENOENT;goto out;}
	f->driver=driver_find_by_node(f->tree,node,&f->dev.of.match);
	if(!f->driver||strcmp(f->driver->id,"qcom-gcc")){r=ENODEV;goto out;}
	f->dev.of.fdt=&f->tree;
	f->dev.of.node=node;
	f->dev.driver=f->driver;
	strcpy(f->dev.id,"gcc-boot-fixture");
	f->dev.status=DEVICE_PROBING;
	if(!fdt_get_reg(f->tree,node,0,&base,&size)||size<4||(size&3)||size>4U*1024U*1024U){r=EINVAL;goto out;}
	f->resource.length=size;
	f->resource.base=(uintptr_t)malloc(size);
	f->before=malloc(size);
	f->dev.data=zalloc(f->driver->data_size);
	if(!f->resource.base||!f->before||!f->dev.data){r=ENOMEM;goto out;}
	f->dev.res=&f->resource;
	for(unsigned offset=0;offset<size;offset+=4)
		mmio_write32((void*)(uintptr_t)(f->resource.base+offset),(0x80a50000U^offset)|QCOM_RCG_CMD_ROOT_EN);
	memcpy(f->before,(void*)(uintptr_t)f->resource.base,size);
	if((r=boot_inputs(f))!=0)goto out;
	r=f->driver->probe(&f->dev);
	data=f->dev.data;
	if(r){
		f->probed=data->probe_cleanup_pending;
		goto out;
	}
	f->probed=true;
	profile=data->profile;
	log_debug("exact DT %s -> %s: %u clocks, %u GDSCs",test_node,
		profile->compatible,profile->num_clocks,profile->num_gdscs);
	for(unsigned i=0;i<profile->num_inits;i++){
		const qcom_gcc_reg_init*init=&profile->inits[i];
		uint32_t*expected=(uint32_t*)(f->before+init->reg);
		*expected=(*expected&~init->mask)|(init->value&init->mask);
	}
	for(unsigned offset=0;offset<size;offset+=4){
		uint32_t actual=mmio_read32((void*)(uintptr_t)(f->resource.base+offset));
		uint32_t expected=*(uint32_t*)(f->before+offset);
		if(actual!=expected){
			(*failed)++;
			log_error("FAIL: unowned register %#x changed %#x -> %#x",offset,expected,actual);
			if(*failed>=16)break;
		}
	}
	if(!*failed)(*passed)++;
	for(unsigned i=0;i<profile->num_clocks;i++){
		qcom_gcc_clock*clock=&data->clocks[i];
		if(!clock->desc||!qcom_rcg_shared(clock))continue;
		if(clock->parked||!clock->parked_valid)(*failed)++;
		else (*passed)++;
	}
	if(!strcmp(profile->compatible,"qcom,sm8550-camcc")){
		r=boot_camera_clocks(f,passed,failed);
		goto out;
	}
	r=0;
out:
	file_close(handle);
	cleanup=boot_fixture_free(f);
	return cleanup?:r;
}

struct boot_domain_fixture{
	uint8_t tree_storage[512];
	fdt tree;
	device supplier,consumer;
	power_domain_provider provider;
	power_domain_handle*handle;
	power_domain*slot;
	qcom_gcc_domain gdsc;
	qcom_gcc_data data;
	qcom_gcc_profile profile;
	qcom_gcc_bank bank;
	qcom_gcc_gdsc_desc desc;
	uint32_t regs[256];
};

static int boot_adopt_domain(void){
	struct boot_domain_fixture*f=zalloc(sizeof(*f));
	fdt32_t spec[]={cpu_to_fdt32(1),0};
	int node,r=EIO,cleanup;
	if(!f)return ENOMEM;
	f->tree=f->tree_storage;
	if(fdt_create_empty_tree(f->tree,sizeof(f->tree_storage)))goto out;
	if((node=fdt_add_subnode(f->tree,0,"provider"))<0||
	   fdt_setprop_u32(f->tree,node,"phandle",1)||
	   fdt_setprop_u32(f->tree,node,"#power-domain-cells",1))goto out;
	if((node=fdt_add_subnode(f->tree,0,"consumer"))<0||
	   fdt_setprop(f->tree,node,"power-domains",spec,sizeof(spec)))goto out;
	f->supplier.status=f->consumer.status=DEVICE_STARTED;
	f->consumer.of=(of_node){.fdt=&f->tree,.node=node};
	f->desc=(qcom_gcc_gdsc_desc){.gdscr=0x100,.pwrsts=QCOM_GDSC_PWRSTS_OFF|QCOM_GDSC_PWRSTS_ON,
		.flags=QCOM_GDSC_VOTABLE,.collapse_ctrl=0x104,.collapse_mask=BIT(3)};
	f->bank=(qcom_gcc_bank){.base=(uint8_t*)f->regs,.size=sizeof(f->regs)};
	f->data=(qcom_gcc_data){.profile=&f->profile,.banks=&f->bank,.num_banks=1};
	f->gdsc=(qcom_gcc_domain){.owner=&f->data,.desc=&f->desc};
	f->gdsc.domain=(power_domain){.name="gcc-boot-domain",.ops=&qcom_gdsc_ops,.private=&f->gdsc};
	f->regs[0x100/4]=QCOM_GDSC_POWER_ON;
	f->regs[0x104/4]=BIT(3)|BIT(7);
	if(qcom_gdsc_initialize(&f->gdsc))goto out;
	f->slot=&f->gdsc.domain;
	f->provider=(power_domain_provider){.dev=&f->supplier,.domains=&f->slot,.num_domains=1,
		.power_domain_cells=1,.of_fdt=f->tree,.of_node=fdt_subnode_offset(f->tree,0,"provider"),.of_node_valid=true};
	if(power_domain_provider_register(&f->provider))goto out;
	if(!(f->handle=power_domain_get_index(&f->consumer,0)))goto out;
	if(!f->gdsc.domain.boot_hold||f->gdsc.configured)goto out;
	f->bank.size=0x100;
	if(power_domain_power_on(f->handle)!=ERANGE||f->handle->enable_count||
	   f->gdsc.domain.use_count||!f->gdsc.domain.boot_hold)goto out;
	f->bank.size=sizeof(f->regs);
	if(power_domain_power_on(f->handle)||f->gdsc.configured||f->gdsc.domain.boot_hold||
	   f->gdsc.domain.use_count!=1||(f->regs[0x104/4]&BIT(3))||!(f->regs[0x104/4]&BIT(7)))goto out;
	if(power_domain_power_off(f->handle)||!(f->regs[0x104/4]&BIT(3)))goto out;
	r=0;
out:
	if(f->handle){
		f->bank.size=sizeof(f->regs);
		while(f->handle->enable_count)
			if((cleanup=power_domain_power_off(f->handle))!=0)return cleanup;
		power_domain_put(f->handle);
	}
	if(f->provider.registered&&(cleanup=power_domain_provider_unregister(&f->provider))!=0)return cleanup;
	free(f);
	return r;
}

static void boot_camera_power(unsigned*passed,unsigned*failed){
	uint8_t storage[512];
	fdt tree=storage;
	device dev={.status=DEVICE_PROBING};
	device_mem resource={.length=0x20000};
	const driver*driver=NULL;
	uint8_t*before=NULL;
	int node,r;
#define check(c,w) do{if(c)(*passed)++;else{(*failed)++;log_error("FAIL: %s",w);}}while(0)
	if(fdt_create_empty_tree(tree,sizeof(storage))||
	   (node=fdt_add_subnode(tree,0,"supply"))<0||
	   fdt_setprop_u32(tree,node,"phandle",1)||
	   (node=fdt_add_subnode(tree,0,"clock-controller"))<0||
	   fdt_setprop_string(tree,node,"compatible","qcom,kalama-camcc-v2")||
	   fdt_setprop_u32(tree,node,"vdd_mm-supply",1)){
		check(false,"create a camera power dependency fixture");
		return;
	}
	dev.of=(of_node){.fdt=&tree,.node=node};
	driver=driver_find_by_node(tree,node,&dev.of.match);
	resource.base=(uintptr_t)zalloc(resource.length);
	before=zalloc(resource.length);
	dev.driver=driver;
	dev.res=&resource;
	dev.data=driver?zalloc(driver->data_size):NULL;
	if(!dev.data||!resource.base||!before){
		check(false,"allocate a camera power dependency fixture");
		goto done;
	}
	r=driver->probe(&dev);
	check(r==EPROBE_DEFER,"wait for the camera power supplier before probing");
	check(!memcmp(before,(void*)(uintptr_t)resource.base,resource.length),
		"leave camera registers untouched until power is available");
	if(!r)check(!driver->remove(&dev),"remove the camera power fixture");
done:
	free(dev.data);
	free((void*)(uintptr_t)resource.base);
	free(before);
#undef check
}

static int gcc_boot_selftest(void){
	const qcom_gcc_clock_desc rcg={.type=QCOM_CLK_RCG2,.flags=QCOM_CLK_RCG_SHARED,.reg=0x100};
	const qcom_gcc_clock_desc pll={.type=QCOM_CLK_PLL,.shift=QCOM_PLL_TYPE_ZONDA,.width=16};
	const qcom_gcc_pll_config config={.type=QCOM_PLL_TYPE_ZONDA,.l=10};
	const qcom_gcc_profile profile={.clocks=&pll,.num_clocks=1,.pll_configs=&config,.num_pll_configs=1};
	const qcom_gcc_gdsc_desc domain={.gdscr=0x200,.pwrsts=QCOM_GDSC_PWRSTS_OFF|QCOM_GDSC_PWRSTS_ON,
		.flags=QCOM_GDSC_HW_CTRL|QCOM_GDSC_VOTABLE,.collapse_ctrl=0x204,.collapse_mask=BIT(3)};
	const qcom_gcc_reset_desc reset={.reg=0x300,.bit=2,.valid=true};
	const uint16_t reset_id=0;
	const qcom_gcc_profile reset_profile={.resets=&reset,.num_resets=1,.gdsc_resets=&reset_id,.num_gdsc_resets=1};
	const qcom_gcc_gdsc_desc reset_domain={.gdscr=0x200,.pwrsts=QCOM_GDSC_PWRSTS_ON,.reset_count=1};
	uint32_t*regs=zalloc(4096),*before=zalloc(4096);
	qcom_gcc_bank bank={.base=(uint8_t*)regs,.size=4096};
	qcom_gcc_data data={.profile=&profile,.banks=&bank,.num_banks=1};
	qcom_gcc_clock clock={.owner=&data,.desc=&rcg};
	qcom_gcc_domain gdsc={.owner=&data,.desc=&domain};
	unsigned passed=0,failed=0;
	int r=0;
	boot_camera_power(&passed,&failed);
	if(!regs||!before){r=ENOMEM;goto out;}
#define check(c,w) do{if(c)passed++;else{failed++;log_error("FAIL: %s",w);}}while(0)
	regs[0x100/4]=QCOM_RCG_CMD_ROOT_EN;
	regs[0x104/4]=0x10b;
	memcpy(before,regs,4096);
	check(!qcom_rcg_initialize(&clock)&&!memcmp(before,regs,4096),"register a live unowned RCG without changing its source");
	check(clock.parked_valid&&!clock.parked&&clock.parked_cfg==0x10b,"cache the live configuration without claiming a completed park");
	clock.desc=&pll;
	clock.hw=(clk_hw){.private=&clock,.ops=qcom_clock_ops(QCOM_CLK_PLL)};
	data.clocks=&clock;
	check(!qcom_gcc_initialize(&data)&&!memcmp(before,regs,4096),"defer an unused PLL configuration at provider registration");
	check(!clock.hw.ops->prepare(&clock.hw)&&clock.pll_configured,"configure the PLL when its consumer prepares it");
	check(!clock.hw.ops->set_rate(&clock.hw,384000000,19200000),"let the consumer select a PLL rate");
	check(!clock.hw.ops->prepare(&clock.hw)&&regs[1]==20,"do not restore the default PLL rate on another prepare");
	gdsc.domain=(power_domain){.private=&gdsc,.ops=&qcom_gdsc_ops};
	regs[0x200/4]=QCOM_GDSC_POWER_ON|QCOM_GDSC_HW_CONTROL|0x123000;
	regs[0x204/4]=BIT(3)|BIT(7);
	memcpy(before,regs,4096);
	check(!qcom_gdsc_initialize(&gdsc)&&!memcmp(before,regs,4096),"preserve a firmware-enabled GDSC and its vote during registration");
	check(gdsc.domain.powered&&!gdsc.configured,"record the live domain without taking its hardware control");
	check(!gdsc.domain.ops->power_on(&gdsc.domain)&&!gdsc.configured&&regs[0x200/4]==before[0x200/4],"adopt a live GDSC without changing firmware hardware control");
	check((regs[0x204/4]&BIT(7))&&!(regs[0x204/4]&BIT(3)),"acquire the domain vote without changing unrelated bits");
	{
		qcom_gcc_gdsc_desc retained=domain;
		retained.flags=QCOM_GDSC_CLEAR_BOOT_RETENTION;
		gdsc.desc=&retained;
		regs[0x200/4]|=QCOM_GDSC_RETAIN_FF_ENABLE;
		uint32_t live=regs[0x200/4];

		check(!gdsc.domain.ops->power_on(&gdsc.domain)&&regs[0x200/4]==live,
			"adopting a retained display domain leaves live scanout intact");
		/* Keep POWER_ON high to simulate a stuck collapse request. */
		check(gdsc.domain.ops->power_off(&gdsc.domain)==ETIMEDOUT&&
			regs[0x200/4]==live&&regs[0x204/4]==BIT(7),
			"restore the firmware control bits and vote on collapse timeout");
		regs[0x200/4]&=~QCOM_GDSC_POWER_ON;
		check(!gdsc.domain.ops->power_off(&gdsc.domain)&&regs[0x200/4]==0x123000&&
			regs[0x204/4]==(BIT(3)|BIT(7)),
			"release inherited retention and hardware control on owned collapse");
		gdsc.desc=&domain;
	}
	regs[0x200/4]=QCOM_GDSC_SW_COLLAPSE;
	gdsc.configured=false;
	memcpy(before,regs,4096);
	check(!qcom_gdsc_initialize(&gdsc)&&!memcmp(before,regs,4096)&&!gdsc.domain.powered,"leave an unused powered-off domain untouched");
	check(gdsc.domain.ops->power_on(&gdsc.domain)==ETIMEDOUT&&gdsc.configured&&!gdsc.domain.powered,"retain configuration for retry after an owned power-on timeout");
	regs[0x200/4]|=QCOM_GDSC_POWER_ON;
	check(!gdsc.domain.ops->power_on(&gdsc.domain),"retry the initialized domain after hardware becomes ready");
	check(!boot_adopt_domain(),"adopt a live domain on first consumer use, retain it on error and release the owned vote");
	data.profile=&reset_profile;
	data.reset.private=&data;
	gdsc.desc=&reset_domain;
	regs[0x300/4]=BIT(2);
	regs[0x200/4]|=QCOM_GDSC_SW_COLLAPSE;
	memcpy(before,regs,4096);
	bank.size=0x300;
	check(gdsc.domain.ops->power_on(&gdsc.domain)==ERANGE&&!memcmp(before,regs,4096),"restore the live domain vote if reset adoption fails");
	bank.size=4096;
	check(!gdsc.domain.ops->power_on(&gdsc.domain)&&!regs[0x300/4],"deassert reset when adopting a domain with no power-off state");
	check(!gdsc.domain.ops->power_off(&gdsc.domain)&&regs[0x300/4]==BIT(2)&&
		!gdsc.domain.ops->power_on(&gdsc.domain)&&!regs[0x300/4],"retain reset-only domain off/on transitions");
	if(*test_dtb&&(r=boot_exact_dt(&passed,&failed))!=0)goto out;
	log_info("GCC firmware boot self test: %u passed, %u failed",passed,failed);
	r=failed?EIO:0;
#undef check
out:
	free(before);
	free(regs);
	return r;
}

REGISTER_DRIVER_SELFTEST(qcom_gcc_boot,"qcom-gcc-boot","GCC firmware state preservation",gcc_boot_selftest,SELFTEST_DEFAULT);
