/* SPDX-License-Identifier: LGPL-3.0-or-later */

/*
 * A bus with nobody on it, for the preview.  Applications reach the system
 * (configuration, battery, network, the window manager) over ipcbus; here every
 * call fails the way it does when the service is not running, and every
 * subscription is accepted and never fires.  The applications already cope with
 * that, so each one comes up on its built-in defaults.
 *
 * Shared memory is the exception: window buffers are real memfds.
 */

#include<image-decode.h>
#include<ipcbus.h>
#include<boot-fdt.h>
#include<task-role.h>
#include<aux-log.h>
#include<errno.h>
#include<stdarg.h>
#include<stdio.h>
#include<stdlib.h>
#include<string.h>
#include<sys/epoll.h>
#include<sys/mman.h>
#include<unistd.h>
#include<wchar.h>
#include"../../user/ktools/kexec-private.h"

#define FAKE_HANDLE 4

#define FAIL(code) do{errno=(code);return -1;}while(0)

/*
 * The bus a client polls (desktop-shell waits on its fd itself) is an epoll
 * set holding what the preview serves: the page, the apps' connections, the
 * host. It reads ready whenever the preview's pump has work, so a wait on it
 * ends then rather than at a timeout.
 */
static int fake_bus=-1;
static int fake_bus_fd(void){
	if(fake_bus<0)fake_bus=epoll_create1(EPOLL_CLOEXEC);
	return fake_bus;
}
void preview_bus_watch(int fd){
	struct epoll_event event={.events=EPOLLIN,.data.fd=fd};
	if(fd>=0&&fake_bus_fd()>=0)(void)epoll_ctl(fake_bus,EPOLL_CTL_ADD,fd,&event);
}
#define FAKE_BUS fake_bus_fd()

int ipcbus_create(void){return FAKE_BUS;}
int ipcbus_create_ex(uint32_t flags,uint32_t pool_size){(void)flags,(void)pool_size;return FAKE_BUS;}
int ipcbus_destroy(int bus){(void)bus;return 0;}
int ipcbus_import(int fd){(void)fd;return FAKE_BUS;}
int ipcbus_close(int handle){(void)handle;return 0;}
int ipcbus_poll(int bus,int timeout_ms){(void)bus,(void)timeout_ms;return 0;}
/*
 * Windows here are served by the preview's pump; the bus fd wakes a wait for
 * that pump (see fake_bus). The timer is a backstop for anything it misses.
 */
int ipcbus_timeout(int bus){(void)bus;return 50;}
void ipcbus_set_timeout(int bus,int timeout_ms){(void)bus,(void)timeout_ms;}
uint64_t ipcbus_bus_id(int bus){return (uint64_t)bus;}
int ipcbus_set_mode(int bus,int mode){(void)bus,(void)mode;return 0;}
int ipcbus_chmod(int handle,mode_t mode){(void)handle,(void)mode;return 0;}
int ipcbus_chown(int handle,uid_t uid,gid_t gid){(void)handle,(void)uid,(void)gid;return 0;}
int ipcbus_set_acl(int handle,const void*acl,size_t len){(void)handle,(void)acl,(void)len;return 0;}

int ipcbus_subscribe(int bus,const char*path,const char*name,ipcbus_event_cb cb,void*userdata){
	(void)bus,(void)path,(void)name,(void)cb,(void)userdata;
	return FAKE_HANDLE;
}
int ipcbus_watch_property(int bus,const char*path,const char*name,ipcbus_event_cb cb,void*userdata){
	(void)bus,(void)path,(void)name,(void)cb,(void)userdata;
	return FAKE_HANDLE;
}
int ipcbus_watch_properties(int bus,const char*prefix,ipcbus_event_cb cb,void*userdata){
	(void)bus,(void)prefix,(void)cb,(void)userdata;
	return FAKE_HANDLE;
}
int ipcbus_watch_names(int bus,const char*prefix,ipcbus_event_cb cb,void*userdata){
	(void)bus,(void)prefix,(void)cb,(void)userdata;
	return FAKE_HANDLE;
}
int ipcbus_subscribe_prefix(int bus,const char*prefix,ipcbus_event_cb cb,void*userdata){
	(void)bus,(void)prefix,(void)cb,(void)userdata;
	return FAKE_HANDLE;
}

int ipcbus_create_method(int bus,const char*path,const char*name,ipcbus_method_cb cb,void*userdata){
	(void)bus,(void)path,(void)name,(void)cb,(void)userdata;
	return FAKE_HANDLE;
}
int ipcbus_create_method_ex(
	int bus,const char*path,const char*name,uint32_t flags,ipcbus_method_cb cb,void*userdata
){
	(void)bus,(void)path,(void)name,(void)flags,(void)cb,(void)userdata;
	return FAKE_HANDLE;
}
/* No call is ever made, so none is cancelled. */
int ipcbus_method_on_cancel(int method,ipcbus_event_cb callback){(void)method,(void)callback;return 0;}
uint64_t ipcbus_call_id(const ipcbus_call*call){(void)call;return 0;}
int ipcbus_create_channel(int bus,const char*path,const char*name){
	(void)bus,(void)path,(void)name;
	return FAKE_HANDLE;
}
int ipcbus_send_channel(int channel,const ipcbus_value*event){(void)channel,(void)event;return 0;}
int ipcbus_send_channel_writer(int channel,ipcbus_writer*w){(void)channel,(void)w;return 0;}
int ipcbus_create_property(
	int bus,const char*path,const char*name,uint32_t flags,const ipcbus_value*value,
	ipcbus_property_cb cb,void*userdata
){
	(void)bus,(void)path,(void)name,(void)flags,(void)value,(void)cb,(void)userdata;
	return FAKE_HANDLE;
}
int ipcbus_create_property_writer(
	int bus,const char*path,const char*name,uint32_t flags,ipcbus_writer*w,
	ipcbus_property_cb cb,void*userdata
){
	(void)bus,(void)path,(void)name,(void)flags,(void)w,(void)cb,(void)userdata;
	return FAKE_HANDLE;
}
int ipcbus_property_set(int prop,const ipcbus_value*value){(void)prop,(void)value;return 0;}
int ipcbus_property_set_writer(int prop,ipcbus_writer*w){(void)prop,(void)w;return 0;}
int ipcbus_write_property(int bus,const char*path,const char*name,const ipcbus_value*value){
	(void)bus,(void)path,(void)name,(void)value;
	FAIL(ENOENT);
}

int ipcbus_call_method(
	int bus,const char*path,const char*name,const ipcbus_value*args,ipcbus_result*result
){
	(void)bus,(void)path,(void)name,(void)args,(void)result;
	FAIL(ENOENT);
}
int ipcbus_call_method_writer(
	int bus,const char*path,const char*name,ipcbus_writer*w,ipcbus_result*result
){
	(void)bus,(void)w;
	/*
	 * The shell puts every app it starts in a session scope of esysmgr first;
	 * here a scope is only a number, and joining or removing it succeeds.
	 */
	if(path&&!strcmp(path,"/system/esysmgr/sessions")&&result){
		static uint64_t scopes;
		static ipcbus_writer answer;
		const void*data;
		size_t length;
		memset(result,0,sizeof(*result));
		if(answer.buf)ipcbus_writer_fini(&answer);
		ipcbus_writer_init(&answer,NULL,0);
		ipcbus_write_map_begin(&answer);
		if(!strcmp(name,"CreateScope")){
			ipcbus_write_key(&answer,"scope");
			ipcbus_write_int(&answer,(int64_t)++scopes);
		}
		ipcbus_write_map_end(&answer);
		if(ipcbus_writer_finish(&answer,&data,&length))FAIL(ENOMEM);
		result->value=ipcbus_view_root(data,length,&result->fds);
		return 0;
	}
	(void)name,(void)result;
	FAIL(ENOENT);
}
int ipcbus_call_method_oneway_writer(int bus,const char*path,const char*name,ipcbus_writer*w){
	(void)bus,(void)path,(void)name,(void)w;
	FAIL(ENOENT);
}
int ipcbus_call_method_async(
	int bus,const char*path,const char*name,const ipcbus_value*args,int timeout_ms,
	ipcbus_done_cb cb,void*userdata
){
	(void)bus,(void)path,(void)name,(void)args,(void)timeout_ms,(void)cb,(void)userdata;
	FAIL(ENOENT);
}
int ipcbus_call_method_async_writer(
	int bus,const char*path,const char*name,ipcbus_writer*w,int timeout_ms,
	ipcbus_done_cb cb,void*userdata
){
	(void)bus,(void)path,(void)name,(void)w,(void)timeout_ms,(void)cb,(void)userdata;
	FAIL(ENOENT);
}
int ipcbus_read_property(int bus,const char*path,const char*name,ipcbus_result*result){
	(void)bus,(void)path,(void)name,(void)result;
	FAIL(ENOENT);
}
int ipcbus_read_property_into(
	int bus,const char*path,const char*name,void*data,size_t capacity,ipcbus_view*value
){
	(void)bus,(void)path,(void)name,(void)data,(void)capacity,(void)value;
	FAIL(ENOENT);
}
/* An empty bus lists nothing: an empty array, and the cursor at its end. */
static int empty_listing(ipcbus_result*result){
	static ipcbus_writer answer;
	const void*data;
	size_t length;
	if(!result)FAIL(EINVAL);
	memset(result,0,sizeof(*result));
	if(answer.buf)ipcbus_writer_fini(&answer);
	ipcbus_writer_init(&answer,NULL,0);
	ipcbus_write_array_begin(&answer);
	ipcbus_write_array_end(&answer);
	if(ipcbus_writer_finish(&answer,&data,&length))FAIL(ENOMEM);
	result->value=ipcbus_view_root(data,length,&result->fds);
	return 0;
}
int ipcbus_list(int bus,const char*prefix,ipcbus_result*result){
	(void)bus,(void)prefix;
	return empty_listing(result);
}
int ipcbus_list_page(int bus,const char*prefix,ipcbus_list_cursor*cursor,ipcbus_result*result){
	(void)bus,(void)prefix;
	if(cursor)cursor->done=true;
	return empty_listing(result);
}
int ipcbus_list_page_ex(
	int bus,const char*prefix,ipcbus_list_cursor*cursor,ipcbus_result*result,ipcbus_view*unavailable
){
	if(unavailable)memset(unavailable,0,sizeof(*unavailable));
	return ipcbus_list_page(bus,prefix,cursor,result);
}
int ipcbus_read_properties(int bus,const char*path,ipcbus_result*result){
	(void)bus,(void)path,(void)result;
	FAIL(ENOENT);
}
int ipcbus_reply_writer(ipcbus_call*call,int32_t status,ipcbus_writer*w){
	(void)call,(void)status,(void)w;
	FAIL(ENOENT);
}
int ipcbus_reply_error(ipcbus_call*call,int32_t status,const char*name,const char*message){
	(void)call,(void)status,(void)name,(void)message;
	FAIL(ENOENT);
}
/* No message ever arrives, so no sender is privileged. */
int ipcbus_peer_capable(const ipcbus_message*message,uint32_t cap){
	(void)message,(void)cap;
	return 0;
}
bool ipcbus_peer_admin_or_unit(const ipcbus_message*message,const char*env){
	(void)message,(void)env;
	return false;
}
bool ipcbus_peer_in_group(const ipcbus_message*message,gid_t group){
	(void)message,(void)group;
	return false;
}
ipcbus_call*ipcbus_defer(ipcbus_call*call){return call;}
const char*ipcbus_error_name(ipcbus_view value,uint32_t flags,const char**message){
	(void)value,(void)flags;
	if(message)*message=NULL;
	return NULL;
}

/* No log service: the viewer shows an empty log. */
int aux_log_read(int bus,aux_log_query*query,aux_log_read_fn fn,void*opaque,uint64_t*lost){
	(void)bus,(void)query,(void)fn,(void)opaque;
	if(lost)*lost=0;
	FAIL(ENOENT);
}
int aux_log_format(const aux_log_record*record,char*text,size_t size){
	(void)record;
	if(size)text[0]=0;
	return 0;
}
void ipcbus_result_release(int bus,ipcbus_result*result){(void)bus,(void)result;}
int ipcbus_reply(ipcbus_call*call,int32_t status,const ipcbus_value*answer){
	(void)call,(void)status,(void)answer;
	FAIL(ENOENT);
}

/* desktop-shell drops privileges before launching an app: there are none to drop here. */
int desktop_shell_app_principal(uint64_t granted,uint32_t groups){
	(void)granted,(void)groups;
	return 0;
}

/* Host processes have no AuxiliaryOS role or service unit. */
int task_role(pid_t pid){(void)pid;FAIL(ENOENT);}
int task_role_unit(pid_t pid,char*buffer,size_t size){(void)pid,(void)buffer,(void)size;FAIL(ENOENT);}
int task_lookup_path_bus(int bus,pid_t pid,char*buffer,size_t size){
	(void)bus,(void)pid,(void)buffer,(void)size;
	FAIL(ENOENT);
}
int task_lookup_start_bus(int bus,pid_t pid,uint64_t*start_ns){
	(void)bus,(void)pid,(void)start_ns;
	FAIL(ENOENT);
}

/* Boot Linux never loads a kernel on the host. */
int boot_fdt_load_file(const char*path,void**out,size_t*out_size){
	(void)path,(void)out,(void)out_size;
	FAIL(ENOSYS);
}
int kexec_file_load(
	int kernel_fd,int initrd_fd,unsigned long commandline_length,const char*commandline,unsigned long flags
){
	(void)kernel_fd,(void)initrd_fd,(void)commandline_length,(void)commandline,(void)flags;
	FAIL(ENOSYS);
}
int ktool_kexec_raw_load(const kexec_options*options){(void)options;FAIL(ENOSYS);}

/* ------------------------------------------------------ shared memory */

int ipcbus_shm_create(const char*name,size_t size,void**addr){
	void*memory;
	int fd=memfd_create(name?name:"ipcbus-shm",MFD_CLOEXEC);
	if(fd<0)return -1;
	if(ftruncate(fd,(off_t)size)<0||
		(memory=mmap(NULL,size,PROT_READ|PROT_WRITE,MAP_SHARED,fd,0))==MAP_FAILED){
		int saved=errno;
		close(fd);
		errno=saved;
		return -1;
	}
	if(addr)*addr=memory;
	return fd;
}

int ipcbus_shm_map(const ipcbus_shm_ref*ref,bool writable,void**addr){
	void*memory=mmap(NULL,(size_t)ref->size,PROT_READ|(writable?PROT_WRITE:0),MAP_SHARED,
		ref->fd,(off_t)ref->offset);
	if(memory==MAP_FAILED)return -1;
	*addr=memory;
	return 0;
}

int ipcbus_shm_unmap(const ipcbus_shm_ref*ref,void*addr){
	return munmap(addr,(size_t)ref->size);
}

/* ------------------------------------------------ libc extension */

int __wcwidth32(unsigned code){return wcwidth((wchar_t)code);}

/* The system log is the terminal the preview runs in. */
int aux_log(int level,const char*tag,const char*fmt,...){
	va_list list;
	int length;
	fprintf(stderr,"[%d] %s: ",level,tag?tag:"");
	va_start(list,fmt);
	length=vfprintf(stderr,fmt,list);
	va_end(list);
	fputc('\n',stderr);
	return length;
}

/* ----------------------------------------------------------- images */
/* Decoders are not part of the preview yet: pictures simply fail to load. */

image_limits image_limits_default(void){return (image_limits){0};}
int image_probe(
	const void*bytes,size_t size,const char*mime,const char*extension,image_probe_result*result
){
	(void)bytes,(void)size,(void)mime,(void)extension,(void)result;
	FAIL(ENOSYS);
}
int image_decode_auto(
	const void*bytes,size_t size,const char*mime,const char*extension,bool animate,
	const image_limits*limits,decoded_animation*image
){
	(void)bytes,(void)size,(void)mime,(void)extension,(void)animate,(void)limits,(void)image;
	FAIL(ENOSYS);
}
void image_decode_animation_release(decoded_animation*image){(void)image;}
