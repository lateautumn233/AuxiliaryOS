/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * What this boot does with the Android userdata beyond reading it, as Options of
 * /system/storage/AndroidData publishes it: map the VHDX files on it, hand its wrapped keys to
 * the next OS, and let that OS write the blocks of those VHDX files. Handing over the keys is off
 * by default; the scan is on, and so is the write wherever the keys are handed over at boot.
 */
#define TAG "android-data"
#include"fbe.h"
#include<defines.h>
#include<errno.h>
#include<string.h>
#include<kernel/core/cmdline.h>
#include<kernel/core/device-handoff.h>
#include<kernel/core/log.h>
#include<kernel/ipc/ipcbus.h>
#include<kernel/ns/capable.h>
#include<kernel/storage/device-mapper.h>
#include<kernel/storage/ufs-key-handoff.h>
#include<kernel/storage/vdisk.h>
#include<kernel/task/sync.h>

/* The service that applies the saved settings; anyone else must be a full administrator. */
#define OPTIONS_UNIT "android-data"

typedef struct fbe_option{
	const char*name;
	const char*parameter;
	bool enabled;
	qcom_fbe_source source;
	int error;	/* why the last handoff went on without it */
}fbe_option;

static fbe_option options[QCOM_FBE_OPTIONS]={
	[QCOM_FBE_VHDX_SCAN]={.name="vhdx-scan",.parameter="vhdmap.scan"},
	[QCOM_FBE_KEY_HANDOFF]={.name="key-handoff",.parameter="qcom_ufs.key_handoff"},
	[QCOM_FBE_NEXT_OS_WRITE]={.name="next-os-write",.parameter="qcom_ufs.key_handoff_write"},
};
static const char*const source_names[]={
	[QCOM_FBE_OFF]="off",[QCOM_FBE_BOOT]="boot",[QCOM_FBE_CONFIG]="config",[QCOM_FBE_RUNTIME]="runtime",
};

/* Taken before dm's and the key page's locks; never while waiting for the userdata lock. */
static mutex options_lock=mutex_initiator("android-data-options");
static bool options_loaded;
/* A handoff is under way: the choices and the keys it took stay as they are. */
static bool options_frozen;
/* The userdata behind those keys went away meanwhile. */
static bool options_stale;
/* Why no handoff can carry the keys at all in this boot. */
static int join_error;
static ipcbus_kproperty*options_prop;
/* Taken last: an unmount withdraws the channel while a handoff may still report on it. */
static mutex channel_lock=mutex_initiator("android-data-channel");
static ipcbus_kchannel*options_channel;
static ipcbus_kmethod*options_methods[3];

static void load_locked(void){
	if(options_loaded)return;
	options_loaded=true;
	for(unsigned i=0;i<QCOM_FBE_OPTIONS;i++){
		char value[3];
		/* On by default, as the shipped settings are, and off again when a setting says so. */
		if(i==QCOM_FBE_VHDX_SCAN||(i==QCOM_FBE_NEXT_OS_WRITE&&options[QCOM_FBE_KEY_HANDOFF].enabled)){
			options[i].enabled=true;
			options[i].source=QCOM_FBE_CONFIG;
		}
		if(!cmdline_get_value(value,sizeof(value),options[i].parameter))continue;
		if(!strcmp(value,"0")){
			options[i].enabled=false;
			options[i].source=QCOM_FBE_BOOT;
		}
		else if(!strcmp(value,"1")){
			if(i==QCOM_FBE_NEXT_OS_WRITE&&!options[QCOM_FBE_KEY_HANDOFF].enabled){
				log_warn("%s needs %s=1",options[i].parameter,options[QCOM_FBE_KEY_HANDOFF].parameter);
				continue;
			}
			options[i].enabled=true;
			options[i].source=QCOM_FBE_BOOT;
		}
	}
}

static void notify(const char*reason,const char*option){
	ipcbus_writer w;
	const void*data=NULL;
	size_t length=0;
	ipcbus_writer_init(&w,NULL,0);
	ipcbus_write_map_begin(&w);
	ipcbus_write_key(&w,"reason");
	ipcbus_write_string(&w,reason);
	if(option){
		ipcbus_write_key(&w,"option");
		ipcbus_write_string(&w,option);
	}
	ipcbus_write_map_end(&w);
	int r=ipcbus_writer_finish(&w,&data,&length);
	mutex_lock_uninterruptible(&channel_lock);
	if(!r&&options_channel)r=ipcbus_kchannel_send(options_channel,data,length);
	mutex_unlock(&channel_lock);
	if(r)log_debug("%s event r=%d",reason,r);
	ipcbus_writer_fini(&w);
}

/* Under options_lock: how handing the keys over went, told once when that changes. */
static void keys_result_locked(int error){
	bool changed=false;
	for(unsigned i=QCOM_FBE_KEY_HANDOFF;i<QCOM_FBE_OPTIONS;i++){
		int now=options[i].enabled?error:0;
		if(options[i].error!=now)changed=true;
		options[i].error=now;
	}
	if(changed)notify("option",options[QCOM_FBE_KEY_HANDOFF].name);
}

void qcom_fbe_state_changed(void){
	notify("state",NULL);
}

/* Under options_lock: make the key page and the writable ranges follow the two choices. */
static int apply_locked(bool keys,bool write){
	int r=qcom_ufs_key_handoff_select(keys,write);
	if(r)return r;
	if(!write){
		qcom_fbe_writable_clear();
		return 0;
	}
	/* The VHDX files mapped before the switch count as well. */
	if((r=dm_replay_pinned_maps())){
		(void)qcom_ufs_key_handoff_select(keys,false);
		qcom_fbe_writable_clear();
	}
	return r;
}

/* A setting never overrides what the boot parameter or an administrator decided for this boot. */
static bool settled_locked(const fbe_option*o,bool on,qcom_fbe_source by){
	if(on==o->enabled&&(on||by!=QCOM_FBE_RUNTIME))return true;
	if(by!=QCOM_FBE_CONFIG)return false;
	return on?o->source==QCOM_FBE_RUNTIME:o->source!=QCOM_FBE_CONFIG;
}

static int set_locked(qcom_fbe_option which,bool on,qcom_fbe_source by){
	fbe_option*o=&options[which],*write=&options[QCOM_FBE_NEXT_OS_WRITE];
	load_locked();
	if(__atomic_load_n(&options_frozen,__ATOMIC_ACQUIRE))return EBUSY;
	if(o->source==QCOM_FBE_BOOT&&!o->enabled)return on?EPERM:0;
	if(settled_locked(o,on,by)){
		/* Turning the setting off lets it be turned on again later. */
		if(!on&&!o->enabled)o->source=QCOM_FBE_OFF;
		return 0;
	}
	if(on&&o==write&&!options[QCOM_FBE_KEY_HANDOFF].enabled)return EPERM;
	bool was=o->enabled;
	int r=0;
	if(on&&!was&&o==write&&vdisk_boot_disk_present()){
		log_warn("%s stays off: a vdisk was made of a disk with snapshots, and the next OS could not write to it",o->name);
		return EBUSY;
	}
	/* Write goes on only with the keys on, and off only from there. */
	if(on!=was&&o==write)r=apply_locked(true,on);
	else if(on!=was&&which==QCOM_FBE_KEY_HANDOFF)r=apply_locked(on,false);
	if(r)return r;
	if(which==QCOM_FBE_KEY_HANDOFF&&!on&&write->enabled){
		write->enabled=false;
		write->source=QCOM_FBE_OFF;
		write->error=0;
	}
	if(on!=was)o->error=0;
	o->enabled=on;
	o->source=on||by==QCOM_FBE_RUNTIME?by:QCOM_FBE_OFF;
	if(on!=was)log_info("%s %s (%s)",o->name,on?"on":"off",source_names[by]);
	notify("option",o->name);
	return 0;
}

int qcom_fbe_option_set(qcom_fbe_option which,bool on,qcom_fbe_source by){
	if((unsigned)which>=QCOM_FBE_OPTIONS||(by!=QCOM_FBE_CONFIG&&by!=QCOM_FBE_RUNTIME))return EINVAL;
	mutex_lock_uninterruptible(&options_lock);
	int r=set_locked(which,on,by);
	mutex_unlock(&options_lock);
	return r;
}

bool qcom_fbe_option_get(qcom_fbe_option which,qcom_fbe_source*source){
	if((unsigned)which>=QCOM_FBE_OPTIONS)return false;
	mutex_lock_uninterruptible(&options_lock);
	load_locked();
	bool enabled=options[which].enabled;
	if(source)*source=options[which].source;
	mutex_unlock(&options_lock);
	return enabled;
}

bool qcom_fbe_frozen(void){
	return __atomic_load_n(&options_frozen,__ATOMIC_ACQUIRE);
}

/*
 * With the userdata lock held, which every fill holds too: nothing is written to the page after
 * this. The page goes at once; stale only makes a handoff that counted on it fail.
 */
void qcom_fbe_keys_gone(void){
	__atomic_store_n(&options_stale,true,__ATOMIC_RELEASE);
	qcom_ufs_key_handoff_clear();
}

/* Who asks, from the call itself: the settings service or a full administrator, both of the initial namespace. */
static int caller_source(ipcbus_kcall*call,qcom_fbe_source*source){
	ipcbus_kread caller;
	const char*unit=ipcbus_kcall_role_unit(call);
	ipcbus_kcall_read(call,&caller);
	if(caller.uid||!ipcbus_kcall_capable(call,NS_CAP_SYS_ADMIN))return EACCES;
	if(unit&&!strcmp(unit,OPTIONS_UNIT))*source=QCOM_FBE_CONFIG;
	else if(ipcbus_kcall_full_admin(call,NS_CAP_SYS_ADMIN))*source=QCOM_FBE_RUNTIME;
	else return EACCES;
	return 0;
}

static int option_call(ipcbus_kcall*call,bool on){
	qcom_fbe_source by;
	size_t length=0;
	int r=caller_source(call,&by);
	if(r)return -r;
	ipcbus_view request=ipcbus_kcall_request(call);
	if(!request.at||ipcbus_view_type(request)!=IPCBUS_TYPE_MAP)return -EINVAL;
	const char*name=ipcbus_view_string(ipcbus_view_get(request,"option"),&length);
	if(!name)return -EINVAL;
	for(unsigned i=0;i<QCOM_FBE_OPTIONS;i++)
		if(length==strlen(options[i].name)&&!memcmp(name,options[i].name,length))
			return -qcom_fbe_option_set((qcom_fbe_option)i,on,by);
	return -EINVAL;
}

static int enable_call(ipcbus_kcall*call,void*priv){
	(void)priv;
	return option_call(call,true);
}

static int disable_call(ipcbus_kcall*call,void*priv){
	(void)priv;
	return option_call(call,false);
}

/* One scan now, whatever vhdx-scan says; the service maps the files. */
static int scan_call(ipcbus_kcall*call,void*priv){
	qcom_fbe_source by;
	(void)priv;
	int r=caller_source(call,&by);
	if(r)return -r;
	if(qcom_fbe_frozen())return -EBUSY;
	if(!qcom_fbe_mounted())return -ENODEV;
	if(!ipcbus_kchannel_listening(options_channel))return -ENOTCONN;
	notify("scan",NULL);
	return 0;
}

static int options_read(ipcbus_writer*w,const ipcbus_kread*read,void*priv){
	(void)read;(void)priv;
	mutex_lock_uninterruptible(&options_lock);
	load_locked();
	ipcbus_write_map_begin(w);
	for(unsigned i=0;i<QCOM_FBE_OPTIONS;i++){
		ipcbus_write_key(w,options[i].name);
		ipcbus_write_map_begin(w);
		ipcbus_write_key(w,"enabled");
		ipcbus_write_bool(w,options[i].enabled);
		ipcbus_write_key(w,"source");
		ipcbus_write_string(w,source_names[options[i].source]);
		ipcbus_write_key(w,"error");
		ipcbus_write_int(w,i==QCOM_FBE_VHDX_SCAN?0:__atomic_load_n(&join_error,__ATOMIC_ACQUIRE)?:options[i].error);
		ipcbus_write_map_end(w);
	}
	ipcbus_write_map_end(w);
	mutex_unlock(&options_lock);
	return w->error;
}

int qcom_fbe_options_register(void){
	static const struct{const char*name;ipcbus_kmethod_fn call;}methods[]={
		{"Enable",enable_call},{"Disable",disable_call},{"Scan",scan_call},
	};
	int r=0;
	mutex_lock_uninterruptible(&channel_lock);
	if(!options_channel)r=ipcbus_kchannel_create_mode(FBE_IPCBUS_PATH,"Changed",0444,&options_channel);
	mutex_unlock(&channel_lock);
	if(!r&&!options_prop)r=ipcbus_kproperty_create_lazy(FBE_IPCBUS_PATH,"Options",
		IPCBUS_PROP_READONLY,0444,NULL,options_read,NULL,&options_prop);
	for(size_t i=0;!r&&i<ARRAY_SIZE(methods);i++)
		if(!options_methods[i])r=ipcbus_kmethod_create_group(FBE_IPCBUS_PATH,methods[i].name,0,0,0500,
			methods[i].call,NULL,&options_methods[i]);
	if(r)qcom_fbe_options_unregister();
	return r;
}

void qcom_fbe_options_unregister(void){
	for(size_t i=0;i<ARRAY_SIZE(options_methods);i++){
		if(options_methods[i])ipcbus_kmethod_destroy(options_methods[i]);
		options_methods[i]=NULL;
	}
	if(options_prop)ipcbus_kproperty_destroy(options_prop);
	options_prop=NULL;
	mutex_lock_uninterruptible(&channel_lock);
	ipcbus_kchannel*channel=options_channel;
	options_channel=NULL;
	mutex_unlock(&channel_lock);
	if(channel)ipcbus_kchannel_destroy(channel);
}

/*
 * The key page is filled only here, while tasks still run, and wiped again
 * unless the machine really goes to the next OS.
 */
static int keys_prepare(device_handoff_participant*participant,void**prepared){
	(void)participant;
	*prepared=NULL;
	int r=mutex_trylock(&options_lock);
	if(r)return r;
	load_locked();
	/* First, so that an unlock which starts now sees it and one already running keeps the lock. */
	__atomic_store_n(&options_frozen,true,__ATOMIC_RELEASE);
	__atomic_store_n(&options_stale,false,__ATOMIC_RELEASE);
	qcom_ufs_key_handoff_clear();
	r=options[QCOM_FBE_KEY_HANDOFF].enabled?qcom_fbe_fill_keys():0;
	/* Busy is asked again; anything else is this handoff's answer. */
	if(r!=EBUSY)keys_result_locked(r);
	if(r){
		qcom_ufs_key_handoff_clear();
		if(r==EBUSY)__atomic_store_n(&options_frozen,false,__ATOMIC_RELEASE);
		else{
			/* The next OS starts without the keys, as with the switch off. */
			log_warn("no userdata keys for the next OS: %s",strerror(r));
			r=0;
		}
	}
	mutex_unlock(&options_lock);
	return r;
}

static int keys_drain(device_handoff_participant*participant,void*prepared){
	(void)participant;(void)prepared;
	return __atomic_load_n(&options_stale,__ATOMIC_ACQUIRE)?ESTALE:0;
}

static void keys_rollback(device_handoff_participant*participant,void*prepared){
	(void)participant;(void)prepared;
}

static void keys_release(device_handoff_participant*participant,void*prepared){
	(void)participant;(void)prepared;
	qcom_ufs_key_handoff_clear();
	if(__atomic_exchange_n(&options_frozen,false,__ATOMIC_ACQ_REL))notify("state",NULL);
}

static int keys_stop(device_handoff_participant*participant,void*prepared){
	(void)participant;(void)prepared;
	return 0;
}

static const device_handoff_ops keys_ops={
	.prepare=keys_prepare,.drain=keys_drain,.rollback=keys_rollback,.release=keys_release,.stop=keys_stop,
};
static device_handoff_participant keys_participant={.name="android-data-keys",.ops=&keys_ops};

#if defined(CONFIG_FULL_SELFTEST)&&CONFIG_FULL_SELFTEST
int qcom_fbe_test_join;
#endif

int qcom_fbe_handoff_register(void){
	int r=0;
#if defined(CONFIG_FULL_SELFTEST)&&CONFIG_FULL_SELFTEST
	r=qcom_fbe_test_join;
#endif
	if(!r)r=device_handoff_register(&keys_participant);
	if(r==EEXIST)r=0;
	if(__atomic_exchange_n(&join_error,r,__ATOMIC_ACQ_REL)!=r)notify("option",options[QCOM_FBE_KEY_HANDOFF].name);
	return r;
}

#if defined(CONFIG_FULL_SELFTEST)&&CONFIG_FULL_SELFTEST
int qcom_fbe_test_handoff(bool begin){
	void*prepared=NULL;
	if(begin){
		int r=keys_prepare(&keys_participant,&prepared);
		return r?r:keys_drain(&keys_participant,prepared);
	}
	keys_release(&keys_participant,NULL);
	return 0;
}

void qcom_fbe_test_options(unsigned boot_off){
	mutex_lock_uninterruptible(&options_lock);
	(void)apply_locked(false,false);
	__atomic_store_n(&options_frozen,false,__ATOMIC_RELEASE);
	__atomic_store_n(&options_stale,false,__ATOMIC_RELEASE);
	__atomic_store_n(&join_error,0,__ATOMIC_RELEASE);
	for(unsigned i=0;i<QCOM_FBE_OPTIONS;i++){
		options[i].enabled=false;
		options[i].error=0;
		options[i].source=boot_off&(1U<<i)?QCOM_FBE_BOOT:QCOM_FBE_OFF;
	}
	options_loaded=true;
	mutex_unlock(&options_lock);
}
#endif
