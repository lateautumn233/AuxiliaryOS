// SPDX-License-Identifier: GPL-2.0-only
/* Qualcomm Inline Crypto Engine, adapted from Linux mainline. */

#define TAG "qcom-ice"
#include"qcom-ice.h"

/*
 * Hardware-wrapped keys are always preferred: Android FBE on HWKM v2 parts uses
 * them, and the HWKM path below still falls back to legacy key programming when
 * the hardware or the SCM wrapped-key calls are absent. Not a cmdline option.
 */
static const bool qcom_ice_use_wrapped_keys=true;

static bool qcom_ice_range_valid(const qcom_ice*ice,size_t offset,size_t width){
	return ice&&offset<=ice->length&&width<=ice->length-offset;
}

static uint32_t qcom_ice_read(qcom_ice*ice,size_t offset){
	return mmio_read32(ice->base+offset);
}

static void qcom_ice_write(qcom_ice*ice,size_t offset,uint32_t value){
	mmio_write32(ice->base+offset,value);
}

void qcom_ice_secure_clear(void*buffer,size_t size){
	volatile uint8_t*bytes=buffer;
	while(size--)*bytes++=0;
	mem_barrier();
}

static device_mem*qcom_ice_nth_resource(device*dev,unsigned index){
	device_mem*resource;
	if(!dev)return NULL;
	resource=dev->res;
	while(resource&&index--)resource=resource->next;
	return resource;
}

device_mem*qcom_ice_named_resource(device*dev,const char*name){
	fdt tree;
	int index;
	int length;
	if(unlikely(!dev||!name))return NULL;
	if(unlikely(!(tree=of_node_get_fdt(&dev->of))))return NULL;
	if(!fdt_getprop(tree,dev->of.node,"reg-names",&length))return NULL;
	index=fdt_stringlist_search(tree,dev->of.node,"reg-names",name);
	if(index>=0)return qcom_ice_nth_resource(dev,(unsigned)index);
	return NULL;
}

static int qcom_ice_enable_clocks(qcom_ice*ice){
	unsigned enabled=0;
	int r;
	if(unlikely(!ice))return EINVAL;
	if(ice->clocks_enabled)return 0;
	for(;enabled<ice->clock_count;enabled++)
		if((r=clk_prepare_enable(ice->clocks[enabled]))!=0)goto fail;
	ice->clocks_enabled=true;
	return 0;
fail:
	while(enabled)clk_disable_unprepare(ice->clocks[--enabled]);
	return r;
}

static void qcom_ice_disable_clocks(qcom_ice*ice){
	if(!ice||!ice->clocks_enabled)return;
	for(unsigned index=ice->clock_count;index;index--)
		clk_disable_unprepare(ice->clocks[index-1U]);
	ice->clocks_enabled=false;
}

int qcom_ice_get_clocks(qcom_ice*ice){
	uint32_t rate;
	int count,rate_count,r;
	if(unlikely(!ice||!ice->dev))return EINVAL;
	count=of_count_phandle_with_args(&ice->dev->of,"clocks","#clock-cells");
	if(count<0)return -count;
	if(!count)return EINVAL;
	if((size_t)count>SIZE_MAX/sizeof(*ice->clocks))return EOVERFLOW;
	rate_count=of_count_u32(&ice->dev->of,"qcom,op-freq-hz");
	if(rate_count<0&&rate_count!=-FDT_ERR_NOTFOUND)return EINVAL;
	if(rate_count>=0&&rate_count!=count)return EINVAL;
	ice->clocks=zalloc((size_t)count*sizeof(*ice->clocks));
	if(!ice->clocks)return ENOMEM;
	for(int index=0;index<count;index++){
		ice->clocks[index]=clk_get_index(ice->dev,(unsigned)index);
		if(!ice->clocks[index]){
			r=errno?:EPROBE_DEFER;
			goto fail;
		}
		ice->clock_count++;
		if(rate_count>0){
			if(of_read_u32_index(&ice->dev->of,"qcom,op-freq-hz",index,&rate)!=0){
				r=EINVAL;
				goto fail;
			}
			if(rate&&(r=clk_set_rate(ice->clocks[index],rate))!=0)goto fail;
		}
	}
	if((r=qcom_ice_enable_clocks(ice))!=0)goto fail;
	return 0;
fail:
	while(ice->clock_count)clk_put(ice->clocks[--ice->clock_count]);
	free(ice->clocks);
	ice->clocks=NULL;
	return r;
}

void qcom_ice_put_clocks(qcom_ice*ice){
	if(!ice)return;
	qcom_ice_disable_clocks(ice);
	while(ice->clock_count)clk_put(ice->clocks[--ice->clock_count]);
	free(ice->clocks);
	ice->clocks=NULL;
}

int qcom_ice_check_supported(qcom_ice*ice){
	const char*mode="";
	uint32_t version;
	uint32_t fuses;
	unsigned major;
	unsigned minor;
	unsigned step;
	if(unlikely(!ice||!ice->dev))return EINVAL;
	if(!qcom_ice_range_valid(ice,QCOM_ICE_REG_ADVANCED_CONTROL,sizeof(uint32_t)))return ERANGE;
	version=qcom_ice_read(ice,QCOM_ICE_REG_VERSION);
	major=version>>24;
	minor=(version>>16)&0xffU;
	step=version&0xffffU;
	if(major!=3U&&major!=4U){
		dev_warn(ice->dev,"unsupported ICE version %u.%u.%u",major,minor,step);
		return ENOTSUP;
	}
	if(major>3U||(major==3U&&(minor>=3U||(minor==2U&&step>=1U))))ice->hwkm_version=QCOM_ICE_HWKM_V2;
	else if(major==3U&&minor==2U)ice->hwkm_version=QCOM_ICE_HWKM_V1;
	else ice->hwkm_version=0;
	fuses=qcom_ice_read(ice,QCOM_ICE_REG_FUSE_SETTING);
	if(fuses&(QCOM_ICE_FUSE_SETTING_MASK|QCOM_ICE_FORCE_HW_KEY0_MASK|QCOM_ICE_FORCE_HW_KEY1_MASK)){
		dev_warn(ice->dev,"ICE fuses disable software key programming");
		return ENOTSUP;
	}
	ice->use_hwkm=qcom_ice_use_wrapped_keys&&ice->hwkm_version==QCOM_ICE_HWKM_V2&&
		qcom_scm_has_wrapped_key_support()&&qcom_scm_ice_wrapped_available();
	if(ice->use_hwkm&&!qcom_ice_range_valid(ice,0,QCOM_ICE_HWKM_MIN_LENGTH)){
		dev_warn(ice->dev,"ICE register resource is too small for HWKM");
		return ERANGE;
	}
	if(ice->hwkm_version==QCOM_ICE_HWKM_V2&&!ice->use_hwkm)
		dev_warn(ice->dev,"HWKM v2 present but wrapped-key SCM calls are unavailable");
	if(ice->use_hwkm)mode=" using HWKM";
	else if(ice->hwkm_version)mode=" with HWKM disabled";
	dev_info(ice->dev,"Qualcomm ICE %u.%u.%u%s",major,minor,step,mode);
	return 0;
}

static int qcom_ice_wait_bist(qcom_ice*ice){
	uint64_t elapsed=0;
	uint32_t expected;
	uint32_t status;
	while(qcom_ice_read(ice,QCOM_ICE_REG_BIST_STATUS)&QCOM_ICE_BIST_STATUS_MASK){
		if(elapsed>=QCOM_ICE_BIST_TIMEOUT_US){
			dev_error(ice->dev,"timed out waiting for ICE BIST");
			return ETIMEDOUT;
		}
		usleep(QCOM_ICE_BIST_POLL_US);
		elapsed+=QCOM_ICE_BIST_POLL_US;
	}
	if(!ice->use_hwkm)return 0;
	expected=QCOM_ICE_HWKM_KT_CLEAR_DONE|QCOM_ICE_HWKM_BOOT_LIST0_DONE|QCOM_ICE_HWKM_BOOT_LIST1_DONE|
		QCOM_ICE_HWKM_CRYPTO_BIST_DONE(ice->hwkm_version)|QCOM_ICE_HWKM_BIST_DONE(ice->hwkm_version);
	status=qcom_ice_read(ice,QCOM_ICE_REG_HWKM_TZ_KM_STATUS);
	if(status!=expected){
		dev_warn(ice->dev,"HWKM self-test status is 0x%08x, expected 0x%08x",status,expected);
		return EIO;
	}
	return 0;
}

/*
 * Leave legacy key mode before the self-test is checked.  Nothing in the
 * HWKM block is touched yet: as in the vendor driver, the first HWKM access
 * waits for ICE BIST, and on SM8750 reading HWKM registers any earlier
 * stalls the bus (a kexec from Android hung here).
 */
static void qcom_ice_hwkm_prepare(qcom_ice*ice){
	uint32_t value;
	if(!ice->use_hwkm)return;
	if(ice->hwkm_version==QCOM_ICE_HWKM_V2){
		value=qcom_ice_read(ice,QCOM_ICE_REG_CONTROL)&~QCOM_ICE_LEGACY_MODE_ENABLED;
		qcom_ice_write(ice,QCOM_ICE_REG_CONTROL,value);
	}else if(ice->hwkm_version==QCOM_ICE_HWKM_V1){
		value=qcom_ice_read(ice,QCOM_ICE_REG_HWKM_TZ_KM_CTL)&~QCOM_ICE_HWKM_V1_LEGACY_MODE;
		qcom_ice_write(ice,QCOM_ICE_REG_HWKM_TZ_KM_CTL,value);
	}
}

/* After BIST passed: configure HWKM, then read its version for slot translation. */
static int qcom_ice_hwkm_init(qcom_ice*ice){
	if(!ice->use_hwkm)return 0;
	ice->hwkm_initialized=false;
	if(ice->wrapped_retained)return EBUSY;
	if(!qcom_ice_range_valid(ice,0,QCOM_ICE_HWKM_MIN_LENGTH))return ERANGE;
	if(ice->hwkm_version!=QCOM_ICE_HWKM_V2&&ice->hwkm_version!=QCOM_ICE_HWKM_V1)return ENOTSUP;
	qcom_ice_write(ice,QCOM_ICE_REG_HWKM_TZ_KM_CTL,QCOM_ICE_HWKM_DISABLE_CRC_CHECKS);
	for(unsigned i=0;i<QCOM_ICE_REG_HWKM_BBAC_COUNT;i++)
		qcom_ice_write(ice,QCOM_ICE_REG_HWKM_BBAC0+i*sizeof(uint32_t),UINT32_MAX);
	qcom_ice_write(ice,QCOM_ICE_REG_HWKM_IRQ_STATUS,QCOM_ICE_HWKM_CLEAR_RESPONSE_FIFO);
	mem_barrier();
	ice->hwkm_ip_version=qcom_ice_read(ice,QCOM_ICE_REG_HWKM_VERSION);
	if(ice->hwkm_version==QCOM_ICE_HWKM_V2&&ice->hwkm_ip_version>>24!=2U)return ENOTSUP;
	dev_debug(ice->dev,"HWKM IPCAT_VERSION=%#x translation_offset=%u",ice->hwkm_ip_version,
		ice->hwkm_ip_version>>16==0x0200U?10U:0U);
	return 0;
}

int qcom_ice_enable(qcom_ice*ice){
	bool was_enabled;
	uint32_t value;
	int r;
	if(unlikely(!ice||!ice->ready||ice->removing))return ENODEV;
	if(unlikely(!ice->hardware_supported))return ENOTSUP;
	was_enabled=ice->clocks_enabled;
	if((r=qcom_ice_enable_clocks(ice))!=0)return r;
	value=qcom_ice_read(ice,QCOM_ICE_REG_ADVANCED_CONTROL)|QCOM_ICE_LOW_POWER_ENABLE;
	qcom_ice_write(ice,QCOM_ICE_REG_ADVANCED_CONTROL,value);
	value|=QCOM_ICE_OPTIMIZATION_ENABLE;
	usleep(5);
	qcom_ice_write(ice,QCOM_ICE_REG_ADVANCED_CONTROL,value);
	(void)qcom_ice_read(ice,QCOM_ICE_REG_ADVANCED_CONTROL);
	usleep(5);
	qcom_ice_hwkm_prepare(ice);
	if((r=qcom_ice_wait_bist(ice))==0)r=qcom_ice_hwkm_init(ice);
	if(!r&&ice->use_hwkm)ice->hwkm_initialized=true;
	if(r&&!was_enabled){
		qcom_ice_disable_clocks(ice);
		ice->hwkm_initialized=false;
	}
	return r;
}

int qcom_ice_resume(qcom_ice*ice){
	bool was_enabled;
	int r;
	if(unlikely(!ice||!ice->ready||ice->removing))return ENODEV;
	if(unlikely(!ice->hardware_supported))return ENOTSUP;
	was_enabled=ice->clocks_enabled;
	if((r=qcom_ice_enable_clocks(ice))!=0)return r;
	qcom_ice_hwkm_prepare(ice);
	if((r=qcom_ice_wait_bist(ice))==0)r=qcom_ice_hwkm_init(ice);
	if(!r&&ice->use_hwkm)ice->hwkm_initialized=true;
	if(r&&!was_enabled){
		qcom_ice_disable_clocks(ice);
		ice->hwkm_initialized=false;
	}
	return r;
}

int qcom_ice_suspend(qcom_ice*ice){
	if(unlikely(!ice||!ice->ready||ice->removing))return ENODEV;
	qcom_ice_disable_clocks(ice);
	ice->hwkm_initialized=false;
	return 0;
}

int qcom_ice_translate_slot(const qcom_ice*ice,unsigned slot,uint32_t*translated){
	unsigned offset;
	if(unlikely(!ice||!translated))return EINVAL;
	if(ice->hwkm_version==QCOM_ICE_HWKM_V1){
		*translated=slot;
		return 0;
	}
	if(ice->hwkm_version!=QCOM_ICE_HWKM_V2)return ENOTSUP;
	if(!ice->hwkm_initialized||ice->hwkm_ip_version>>24!=2U)return EAGAIN;
	offset=ice->hwkm_ip_version>>16==0x0200U?10U:0U;
	if(unlikely(slot>(UINT32_MAX-offset)/2U))return EOVERFLOW;
	*translated=(uint32_t)slot*2U+offset;
	return 0;
}

int qcom_ice_disable_slot(qcom_ice*ice,unsigned slot){
	if(!ice||(size_t)slot>(SIZE_MAX-QCOM_ICE_REG_CRYPTOCFG_BASE)/QCOM_ICE_REG_CRYPTOCFG_SIZE||
		!qcom_ice_range_valid(ice,QCOM_ICE_REG_CRYPTOCFG(slot),sizeof(uint32_t)))return ERANGE;
	qcom_ice_write(ice,QCOM_ICE_REG_CRYPTOCFG(slot),0);
	mem_barrier();
	return 0;
}

static int qcom_ice_program_wrapped(qcom_ice*ice,unsigned slot,const blk_crypto_key*key){
	uint32_t translated;
	uint32_t config;
	unsigned data_units;
	int r;
	if(!ice->use_hwkm)return ENOTSUP;
	if(!ice->hwkm_initialized)return EAGAIN;
	if(ice->wrapped_retained)return EBUSY;
	if(key->size!=QCOM_ICE_HWKM_WRAPPED_KEY_SIZE_V2||!ice->wrapped_ops||!ice->wrapped_ops->set)return EINVAL;
	if(unlikely(key->crypto_cfg.data_unit_size<512U||key->crypto_cfg.data_unit_size%512U))return EINVAL;
	data_units=key->crypto_cfg.data_unit_size/512U;
	if(unlikely(data_units>UINT8_MAX))return ERANGE;
	if(unlikely((size_t)slot>(SIZE_MAX-QCOM_ICE_REG_CRYPTOCFG_BASE)/QCOM_ICE_REG_CRYPTOCFG_SIZE))return ERANGE;
	if(!qcom_ice_range_valid(ice,QCOM_ICE_REG_CRYPTOCFG(slot),sizeof(uint32_t)))return ERANGE;
	if((r=qcom_ice_translate_slot(ice,slot,&translated))!=0)return r;
	qcom_ice_write(ice,QCOM_ICE_REG_CRYPTOCFG(slot),0);
	mem_barrier();
	r=ice->wrapped_ops->set(ice->wrapped_data,translated,key->bytes,key->size,&ice->wrapped_retained);
	dev_debug(ice->dev,"wrapped program slot=%u HWKM_slot=%u bytes=%u unit=%u r=%d retained=%u",
		slot,translated,key->size,key->crypto_cfg.data_unit_size,r,ice->wrapped_retained);
	if(r||ice->wrapped_retained)return r?:EBUSY;
	config = QCOM_ICE_HWKM_CFG_ENABLE | QCOM_ICE_HWKM_CFG_AES_256_XTS | data_units;
	qcom_ice_write(ice,QCOM_ICE_REG_CRYPTOCFG(slot),config);
	mem_barrier();
	return qcom_ice_read(ice,QCOM_ICE_REG_CRYPTOCFG(slot))==config?0:EIO;
}

int qcom_ice_program_key(qcom_ice*ice,unsigned slot,const blk_crypto_key*key){
	if(unlikely(!ice||!ice->ready||ice->removing))return ENODEV;
	if(unlikely(!key))return EINVAL;
	if (!qcom_ice_get_supported_key_type(ice) ||
	    key->crypto_cfg.key_type != BLK_CRYPTO_KEY_TYPE_HW_WRAPPED ||
	    key->crypto_cfg.crypto_mode != BLK_ENCRYPTION_MODE_AES_256_XTS)
		return ENOTSUP;
	if(unlikely(!ice->clocks_enabled))return EAGAIN;
	return qcom_ice_program_wrapped(ice, slot, key);
}
