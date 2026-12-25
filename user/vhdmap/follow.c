/* SPDX-License-Identifier: LGPL-3.0-or-later
 *
 * Applies the saved settings below /storage/android-data through the methods of the Android
 * userdata object, and maps its VHDX files once it is mounted and vhdx-scan is on, or on a Scan.
 */
#define TAG "android-data"
#include"follow.h"
#include<aux-log.h>
#include<conf.h>
#include<errno.h>
#include<ipcbus.h>
#include<poll.h>
#include<stdio.h>
#include<string.h>

#define OBJECT "/system/storage/AndroidData"
#define SETTINGS "/storage/android-data"
#define RETRY_MS 200
#define RETRY_MAX 25U

static const char*const names[FOLLOW_OPTIONS]={
	[FOLLOW_VHDX_SCAN]="vhdx-scan",[FOLLOW_KEY_HANDOFF]="key-handoff",[FOLLOW_NEXT_OS_WRITE]="next-os-write",
};

typedef struct follower{
	int bus;
	int config;             /* the system namespace's changes, -1 until confd answered once */
	bool settings;          /* to be read again */
	bool look;              /* the files may have changed: scan if vhdx-scan is on */
	bool scan;              /* asked for by a Scan */
	unsigned retries;
}follower;

/* As the kernel has them without a boot parameter. */
static const bool defaults[FOLLOW_OPTIONS]={[FOLLOW_VHDX_SCAN]=true,[FOLLOW_NEXT_OS_WRITE]=true};

bool follow_value(unsigned option,const ipcbus_value*value){
	bool on=false;
	if(!value)return defaults[option];
	return ipcbus_value_as_bool(value,&on)&&on;
}

static bool setting(int bus,unsigned option){
	char path[CONF_PATH_MAX];
	ipcbus_value*value=NULL;
	snprintf(path,sizeof(path),SETTINGS "/%s",names[option]);
	if(conf_get(bus,CONF_NAMESPACE_SYSTEM,path,&value))value=NULL;
	bool on=follow_value(option,value);
	ipcbus_value_free(value);
	return on;
}

bool follow_scan_setting(void){
	int bus=ipcbus_create();
	if(bus<0)return defaults[FOLLOW_VHDX_SCAN];
	bool on=setting(bus,FOLLOW_VHDX_SCAN);
	(void)ipcbus_destroy(bus);
	return on;
}

static int choose(int bus,const char*name,bool on){
	ipcbus_result reply={.timeout_ms=10000};
	ipcbus_writer w;
	ipcbus_writer_init(&w,NULL,0);
	ipcbus_write_map_begin(&w);
	ipcbus_write_key(&w,"option");
	ipcbus_write_string(&w,name);
	ipcbus_write_map_end(&w);
	int r=ipcbus_call_method_writer(bus,OBJECT,on?"Enable":"Disable",&w,&reply)<0?errno:-reply.status;
	ipcbus_result_release(bus,&reply);
	ipcbus_writer_fini(&w);
	return r;
}

/*
 * Off before on, and the write after the keys it needs: the kernel refuses it without them, which
 * a boot parameter may have switched on. True when one was busy.
 */
static bool apply_settings(follower*f){
	static const uint8_t off[]={FOLLOW_NEXT_OS_WRITE,FOLLOW_KEY_HANDOFF,FOLLOW_VHDX_SCAN};
	bool wanted[FOLLOW_OPTIONS],busy=false;
	for(unsigned i=0;i<FOLLOW_OPTIONS;i++)wanted[i]=setting(f->bus,i);
	for(unsigned i=0;i<2U*FOLLOW_OPTIONS;i++){
		bool on=i>=FOLLOW_OPTIONS;
		unsigned which=off[on?2U*FOLLOW_OPTIONS-1U-i:i];
		if(wanted[which]!=on)continue;
		int r=choose(f->bus,names[which],on);
		if(r==EBUSY)busy=true;
		else if(r)aux_log(AUX_LOG_DEBUG,TAG,"%s %s: %s",names[which],on?"on":"off",strerror(r));
	}
	return busy;
}

int follow_query(int bus,unsigned which,bool*on){
	ipcbus_result reply={.timeout_ms=10000};
	int r=0;
	*on=false;
	if(ipcbus_read_property(bus,OBJECT,"Options",&reply)<0)return errno==ENOENT?0:errno;
	ipcbus_view option=ipcbus_view_get(reply.value,names[which]);
	if(!option.at||!ipcbus_view_bool(ipcbus_view_get(option,"enabled"),on))r=EPROTO;
	ipcbus_result_release(bus,&reply);
	return r;
}

static void on_config(int bus,int sub,const ipcbus_message*m,void*userdata){
	follower*f=userdata;
	(void)bus;(void)sub;
	if(!conf_changed(m,SETTINGS))return;
	f->settings=true;
	f->retries=0;
}

static void on_object(int bus,int sub,const ipcbus_message*m,void*userdata){
	follower*f=userdata;
	(void)bus;(void)sub;
	if(m->type==IPCBUS_MSG_HANGUP)return;
	if(m->type!=IPCBUS_MSG_EVENT){
		/* It appeared, or events were lost. */
		f->settings=f->look=true;
		f->retries=0;
		return;
	}
	const char*reason=ipcbus_view_string(ipcbus_view_get(m->value,"reason"),NULL);
	const char*option=ipcbus_view_string(ipcbus_view_get(m->value,"option"),NULL);
	if(!reason)return;
	if(!strcmp(reason,"scan"))f->scan=true;
	else if(option&&!strcmp(option,names[FOLLOW_VHDX_SCAN]))f->look=true;
	/* With the keys switched on, the write may go on as well. */
	else if(option&&!strcmp(option,names[FOLLOW_KEY_HANDOFF]))f->settings=true;
	else if(!strcmp(reason,"state")){
		/* Unlocked, or a handoff was given up: what was refused meanwhile may go now. */
		f->settings=f->look=true;
		f->retries=0;
	}
}

int follow_run(void(*scan)(void)){
	follower f={.bus=ipcbus_create(),.config=-1,.settings=true,.look=true};
	if(f.bus<0){
		aux_log(AUX_LOG_ERR,TAG,"ipcbus: %s",strerror(errno));
		return 1;
	}
	if(ipcbus_subscribe(f.bus,OBJECT,"Changed",on_object,&f)<0||
		ipcbus_watch_method(f.bus,CONF_BUS_PATH,"WatchNamespace",on_config,&f)<0){
		aux_log(AUX_LOG_ERR,TAG,"watch the userdata object and confd: %s",strerror(errno));
		(void)ipcbus_destroy(f.bus);
		return 1;
	}
	for(;;){
		int timeout=-1;
		/* confd came up after us: its first answer makes the namespace's channel. */
		if(f.config<0&&f.settings)f.config=conf_watch(f.bus,CONF_NAMESPACE_SYSTEM,on_config,&f);
		if(f.settings){
			f.settings=false;
			if(apply_settings(&f)){
				/* Only a change of the dm maps passes; a handoff stays, or ends in the next OS. */
				if(f.retries++<RETRY_MAX){
					f.settings=true;
					timeout=RETRY_MS;
				}else aux_log(AUX_LOG_DEBUG,TAG,"settings not applied: busy");
			}
		}
		bool wanted=f.scan,look=f.look;
		f.scan=f.look=false;
		bool on=false;
		if(wanted||(look&&!follow_query(f.bus,FOLLOW_VHDX_SCAN,&on)&&on))scan();
		struct pollfd ready={.fd=f.bus,.events=POLLIN};
		if(poll(&ready,1,timeout)<0&&errno!=EINTR)break;
		if(ipcbus_poll(f.bus,0)<0&&errno!=EINTR)break;
	}
	aux_log(AUX_LOG_ERR,TAG,"ipcbus: %s",strerror(errno));
	(void)ipcbus_destroy(f.bus);
	return 1;
}
