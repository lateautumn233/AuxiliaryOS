/* SPDX-License-Identifier: LGPL-3.0-or-later */

#define TAG "efi-control"
#include"execution-private.h"
#include<kernel/core/initdata.h>
#include<kernel/fs/filesystem.h>
#include<kernel/ipc/ipcbus.h>
#include<kernel/soc/dma-handoff.h>
#include<kernel/core/device-handoff.h>
#include<kernel/task/handoff.h>
#include<kernel/task/file-url.h>
#include<kernel/ns/capable.h>

#define EFI_BUS_PATH "/kernel/efi"
#define EFI_CONTROL_PATH_MAX 1024U
#define EFI_CONTROL_ARGUMENT_BYTES 2048U
#define EFI_DMA_HANDOFF_UNMAP "unmap"
#define EFI_DMA_HANDOFF_IDENTITY "identity"

static ipcbus_kproperty*runtimes,*dma_handoff;
static ipcbus_kchannel*changed;
static ipcbus_kmethod*create_method,*destroy_method,*terminate_method,*run_method;
static mutex control_lock=mutex_initiator("efi-control");

static void domain_context_release(void*context){
	efi_domain_unref(context);
}

static efi_domain*request_domain(uint64_t id,uint64_t generation){
	efi_domain*domain=id<=1?efi_domain_default_get():efi_domain_find_get(id);
	efi_domain_info info;
	if(!domain)EPRET(ENOENT);
	if(efi_domain_query(domain,&info)||info.state!=EFI_DOMAIN_LIVE||(generation&&generation!=info.generation)){
		efi_domain_unref(domain);
		EPRET(ESTALE);
	}
	return domain;
}

static void write_integer(ipcbus_writer*w,const char*key,uint64_t value){
	ipcbus_write_key(w,key);
	ipcbus_write_int(w,(int64_t)value);
}

static void write_domain(ipcbus_writer*w,efi_domain*domain){
	efi_domain_info info={0};
	efi_domain_query(domain,&info);
	ipcbus_write_map_begin(w);
	write_integer(w,"id",info.id);
	write_integer(w,"generation",info.generation);
	write_integer(w,"physical_start",info.physical_start);
	write_integer(w,"pages",info.pages);
	write_integer(w,"free_pages",info.free_pages);
	write_integer(w,"memory_generation",info.memory_generation);
	write_integer(w,"state",info.state);
	write_integer(w,"execution",info.execution);
	write_integer(w,"handoff",info.handoff);
	ipcbus_write_map_end(w);
}

static int read_runtimes(ipcbus_writer*w,const ipcbus_kread*read,void*priv){
	efi_domain*domains[64];
	efi_domain*domain=efi_domain_default_get();
	uint64_t cursor=0,next;
	(void)read;
	(void)priv;
	if(!domain)return errno?:ENOMEM;
	efi_domain_unref(domain);
	ipcbus_write_array_begin(w);
	do{
		size_t count=efi_domain_list_get(domains,ARRAY_SIZE(domains),cursor,&next);
		for(size_t i=0;i<count;i++){
			write_domain(w,domains[i]);
			efi_domain_unref(domains[i]);
		}
		cursor=next;
	}while(cursor);
	ipcbus_write_array_end(w);
	return 0;
}

static int reply_writer(ipcbus_kcall*call,ipcbus_writer*w){
	const void*data;
	size_t len;
	int r=ipcbus_writer_finish(w,&data,&len);
	if(!r)r=ipcbus_kcall_reply(call,data,len);
	return r;
}

static void notify_change(const char*action,efi_domain*domain){
	ipcbus_writer w;
	const void*data;
	size_t len;
	ipcbus_writer_init(&w,NULL,0);
	ipcbus_write_map_begin(&w);
	ipcbus_write_key(&w,"action");
	ipcbus_write_string(&w,action);
	ipcbus_write_key(&w,"runtime");
	write_domain(&w,domain);
	ipcbus_write_map_end(&w);
	if(!ipcbus_writer_finish(&w,&data,&len))(void)ipcbus_kchannel_send(changed,data,len);
	ipcbus_writer_fini(&w);
}

static bool integer(ipcbus_view request,const char*key,uint64_t fallback,uint64_t*out){
	ipcbus_view value=ipcbus_view_get(request,key);
	int64_t number;
	if(!value.at){*out=fallback;return true;}
	if(!ipcbus_view_int(value,&number)||number<0)return false;
	*out=(uint64_t)number;
	return true;
}

static int check_request(ipcbus_kcall*call){
	uid_t uid;
	ipcbus_kcall_creds(call,&uid,NULL);
	if(uid)return EACCES;
	return ipcbus_view_type(ipcbus_kcall_request(call))==IPCBUS_TYPE_MAP?0:EINVAL;
}

static int create_runtime(ipcbus_kcall*call,void*priv){
	ipcbus_view request=ipcbus_kcall_request(call);
	uint64_t order,level,handoff,timeout;
	size_t boot_disk_length=0;
	int r=check_request(call);
	(void)priv;
	if(r)return -r;
	if(!integer(request,"reserve_order",10,&order)||order>UINT32_MAX||
		!integer(request,"execution",0,&level)||level>EFI_EXECUTION_NATIVE||
		!integer(request,"handoff",EFI_HANDOFF_KEXEC,&handoff)||handoff>EFI_HANDOFF_VM||
		!integer(request,"timeout_ms",0,&timeout))return -EINVAL;
	ipcbus_view media=ipcbus_view_get(request,"boot_disk");
	const char*boot_disk=ipcbus_view_string(media,&boot_disk_length);
	if(media.at&&(!boot_disk||!boot_disk_length||boot_disk_length>=FILE_NAME_MAX||
		strlen(boot_disk)!=boot_disk_length))return -EINVAL;
	efi_domain*domain=boot_disk?efi_domain_create_media((unsigned)order,(efi_execution_level)level,(efi_handoff_mode)handoff,timeout,boot_disk):
		efi_domain_create_handoff((unsigned)order,(efi_execution_level)level,(efi_handoff_mode)handoff,timeout);
	if(!domain)return -(errno?:ENOMEM);
	ipcbus_writer w;
	ipcbus_writer_init(&w,NULL,0);
	write_domain(&w,domain);
	r=reply_writer(call,&w);
	ipcbus_writer_fini(&w);
	if(r)(void)efi_domain_destroy(domain);
	else notify_change("Create",domain);
	efi_domain_unref(domain);
	return -r;
}

static int runtime_action(ipcbus_kcall*call,void*priv){
	ipcbus_view request=ipcbus_kcall_request(call);
	uint64_t id,generation;
	bool terminate=priv!=NULL;
	int r=check_request(call);
	if(r)return -r;
	if(!integer(request,"id",1,&id)||!integer(request,"generation",0,&generation))return -EINVAL;
	efi_domain*domain=request_domain(id,generation);
	if(!domain)return -(errno?:ENOENT);
	r=terminate?efi_domain_terminate(domain):efi_domain_destroy(domain);
	if(!r){
		ipcbus_writer w;
		ipcbus_writer_init(&w,NULL,0);
		write_domain(&w,domain);
		r=reply_writer(call,&w);
		ipcbus_writer_fini(&w);
		notify_change(terminate?"Terminate":"Destroy",domain);
	}
	efi_domain_unref(domain);
	return -r;
}

static bool run_finished(void*priv){
	task*child=priv;
	return child->state==TASK_ZOMBIE||child->state==TASK_DEAD;
}

static int parse_dma_handoff(ipcbus_view value,device_dma_handoff_mode*out){
	size_t length;
	const char*mode=ipcbus_view_string(value,&length);
	if(mode&&length==sizeof(EFI_DMA_HANDOFF_IDENTITY)-1U&&!memcmp(mode,EFI_DMA_HANDOFF_IDENTITY,length))
		*out=DEVICE_DMA_HANDOFF_IDENTITY;
	else if(mode&&length==sizeof(EFI_DMA_HANDOFF_UNMAP)-1U&&!memcmp(mode,EFI_DMA_HANDOFF_UNMAP,length))
		*out=DEVICE_DMA_HANDOFF_UNMAP;
	else return EINVAL;
	return 0;
}

static int run_image(ipcbus_kcall*call,void*priv){
	ipcbus_view request=ipcbus_kcall_request(call),arguments=ipcbus_view_get(request,"arguments");
	ipcbus_view dma=ipcbus_view_get(request,"dma_handoff");
	ipcbus_view yield=ipcbus_view_get(request,"debug_yield");
	bool debug_yield=false,yielded=false;
	device_dma_handoff_mode mode=DEVICE_DMA_HANDOFF_DEFAULT;
	char*argv[65]={0};
	char*envp[]={"PATH=/bin:/sbin","TERM=linux",NULL};
	uint64_t id,generation;
	size_t length=0,bytes=0,argc=ipcbus_view_count(arguments);
	const char*path=ipcbus_view_string(ipcbus_view_get(request,"path"),&length);
	efi_domain*domain=NULL;
	task*child=NULL;
	task*pin=NULL;
	int r=check_request(call);
	(void)priv;
	if(r)return -r;
	if(!path||!length||length>=EFI_CONTROL_PATH_MAX||strlen(path)!=length||
		!integer(request,"id",1,&id)||!integer(request,"generation",0,&generation)||
		(arguments.at&&ipcbus_view_type(arguments)!=IPCBUS_TYPE_ARRAY)||argc>63)return -EINVAL;
	if(dma.at&&(r=parse_dma_handoff(dma,&mode)))return -r;
	if(yield.at&&!ipcbus_view_bool(yield,&debug_yield))return -EINVAL;
	if(file_path_is_url(path)&&(r=syscall_file_url_authorize(path))!=0)return -r;
	argv[0]=(char*)path;
	for(size_t i=0;i<argc;i++){
		const char*argument=ipcbus_view_string(ipcbus_view_at(arguments,i),&length);
		if(!argument||strlen(argument)!=length||length+1>EFI_CONTROL_ARGUMENT_BYTES-bytes)return -EINVAL;
		bytes+=length+1;
		argv[i+1]=(char*)argument;
	}
	if(ipcbus_kcall_cancelled(call))return -ECANCELED;
	if(!task_capable(task_current(),NS_CAP_SYS_BOOT))return -EPERM;
	if(!(domain=request_domain(id,generation)))return -(errno?:ENOENT);
	efi_domain_info info={0};
	efi_domain_query(domain,&info);
	child=user_task_create_format_args_with_flags(
		"efi",path,argv,envp,"efi-arm64",efi_domain_ref(domain),
		domain_context_release,file_path_is_url(path)?FILE_URL:0,mode
	);
	if(!child){r=errno?:ENOMEM;goto done;}
	ipcbus_view streams=ipcbus_view_get(request,"stdio");
	if(streams.at){
		if(ipcbus_view_type(streams)!=IPCBUS_TYPE_ARRAY||ipcbus_view_count(streams)!=3){
			user_task_discard(child);r=EINVAL;goto done;
		}
		file*files[3]={0};
		for(unsigned i=0;i<ARRAY_SIZE(files);i++){
			ipcbus_view value=ipcbus_view_at(streams,i);
			if(ipcbus_view_is_null(value))continue;
			files[i]=ipcbus_kcall_file(call,value);
			if(!files[i]||!has_bit(files[i]->flags,i?FILE_WRITE:FILE_READ)){r=EBADF;break;}
		}
		if(!r)r=user_task_set_stdio(child,files[0],files[1],files[2]);
		for(unsigned i=0;i<ARRAY_SIZE(files);i++)file_unref(files[i]);
		if(r){user_task_discard(child);goto done;}
	}
	/* A boot debugger in the image takes the USB debug port itself: let go of it first. */
	if(debug_yield){
		yielded=device_debug_yield_begin()>0;
		if(!yielded){user_task_discard(child);r=ENODEV;goto done;}
		if(domain->vm_boot_disk&&domain->handoff==EFI_HANDOFF_KEXEC)
			domain->warsaw_debug_yield=true;
	}
	pin=task_get(child);
	if((r=task_start(child))){user_task_discard(child);goto done;}
	notify_change("Running",domain);
	int waited=ipcbus_kcall_wait(call,&pin->exited,run_finished,pin);
	if(waited){
		(void)efi_domain_terminate(domain);
		signal_send(pin,SIGKILL,SI_KERNEL,0);
		notify_change("Disconnected",domain);
	}
	r=task_join_handoff(child,NULL);
	if(waited)r=waited;
	if(r)goto done;
	if(pin->exec_error){r=pin->exec_error;goto done;}
	uint32_t reset_type=0;
	uint64_t reset_status=0;
	uint8_t reset_data[EFI_DOMAIN_RESET_DATA_MAX]={0};
	size_t reset_data_size=sizeof(reset_data);
	bool reset_requested=efi_domain_reset_query(domain,&reset_type,&reset_status,reset_data,&reset_data_size);
	ipcbus_writer w;
	ipcbus_writer_init(&w,NULL,0);
	ipcbus_write_map_begin(&w);
	write_integer(&w,"id",info.id);
	write_integer(&w,"generation",info.generation);
	write_integer(&w,"status",pin->image_status);
	ipcbus_write_key(&w,"status_valid");
	ipcbus_write_bool(&w,pin->image_status_valid);
	ipcbus_write_key(&w,"exit_code");
	ipcbus_write_int(&w,pin->exit_code);
	write_integer(&w,"exit_data_size",pin->image_exit_data_size);
	ipcbus_write_key(&w,"exit_data");
	ipcbus_write_blob(&w,pin->image_exit_data,pin->image_exit_data_size);
	ipcbus_write_key(&w,"reset_requested");
	ipcbus_write_bool(&w,reset_requested);
	write_integer(&w,"reset_type",reset_type);
	write_integer(&w,"reset_status",reset_status);
	write_integer(&w,"reset_data_size",reset_data_size);
	ipcbus_write_key(&w,"reset_data");
	ipcbus_write_blob(&w,reset_data,reset_data_size);
	ipcbus_write_map_end(&w);
	r=reply_writer(call,&w);
	ipcbus_writer_fini(&w);
done:
	if(yielded){
		if(domain->warsaw_debug_yield){
			domain->warsaw_debug_yield=false;
			(void)efi_domain_unmap_device(domain,0xa600000,0xe000);
			(void)efi_domain_unmap_device(domain,0xa6f8000,0x1000);
		}
		device_debug_yield_end();
	}
	if(r)log_warn("efi run %s: %s",path,strerror(r));
	if(pin)task_put(pin);
	notify_change("Run",domain);
	efi_domain_unref(domain);
	return -r;
}

static int publish_method(const char*name,ipcbus_kmethod_fn handler,void*priv,ipcbus_kmethod**out){
	int r=ipcbus_kmethod_create(EFI_BUS_PATH,name,handler,priv,out);
	if(!r)r=ipcbus_kmethod_set_perm(*out,0,0,0600,NULL,0);
	return r;
}

static int set_dma_handoff(ipcbus_kproperty*property,ipcbus_view value,pid_t pid,void*priv){
	device_dma_handoff_mode mode;
	int r=parse_dma_handoff(value,&mode);
	(void)property;(void)pid;(void)priv;
	if(r)return -r;
	device_dma_handoff_set_mode(mode);
	return 0;
}

static int read_dma_handoff(ipcbus_writer*w,const ipcbus_kread*read,void*priv){
	(void)read;(void)priv;
	return ipcbus_write_string(w,device_dma_handoff_engine_identity()?EFI_DMA_HANDOFF_IDENTITY:EFI_DMA_HANDOFF_UNMAP);
}

static int control_prepare(void){
	int r=0;
	if(sizeof(uintn_t)!=8)return ENOTSUP;
	mutex_lock_uninterruptible(&control_lock);
	if(runtimes)goto done;
	r=ipcbus_kchannel_create(EFI_BUS_PATH,"Changed",&changed);
	if(!r)r=ipcbus_kchannel_set_perm(changed,0,0,0400,NULL,0);
	if(!r)r=publish_method("Create",create_runtime,NULL,&create_method);
	if(!r)r=publish_method("Destroy",runtime_action,NULL,&destroy_method);
	if(!r)r=publish_method("Terminate",runtime_action,(void*)1,&terminate_method);
	if(!r)r=publish_method("Run",run_image,NULL,&run_method);
	if(!r)r=ipcbus_kproperty_create_lazy(EFI_BUS_PATH,"Runtimes",IPCBUS_PROP_READONLY,0400,
		NULL,read_runtimes,NULL,&runtimes);
	if(!r)r=ipcbus_kproperty_create_lazy(EFI_BUS_PATH,"DmaHandoff",IPCBUS_PROP_REVIEW,0644,
		set_dma_handoff,read_dma_handoff,NULL,&dma_handoff);
	if(r){
		ipcbus_kproperty_destroy(dma_handoff);dma_handoff=NULL;
		ipcbus_kproperty_destroy(runtimes);runtimes=NULL;
		ipcbus_kmethod_destroy(run_method);run_method=NULL;
		ipcbus_kmethod_destroy(terminate_method);terminate_method=NULL;
		ipcbus_kmethod_destroy(destroy_method);destroy_method=NULL;
		ipcbus_kmethod_destroy(create_method);create_method=NULL;
		ipcbus_kchannel_destroy(changed);changed=NULL;
	}
done:
	mutex_unlock(&control_lock);
	return r;
}

REGISTER_IPCBUS_NAMESPACE(efi,EFI_BUS_PATH,control_prepare);

static void control_init(void){
	int r=control_prepare();
	if(r&&r!=ENOTSUP)log_warn("cannot publish EFI control: %s",strerror(r));
}

REGISTER_TASK_INIT(control_init);
