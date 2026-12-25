/* SPDX-License-Identifier: LGPL-3.0-or-later */

#include"confd.h"
#include"secret.h"
#include"policy.h"
#include<aux/permissions.h>
#include<poll.h>
#include<sys/capability.h>
#include<sys/prctl.h>
#include<stdio.h>
#include<stdlib.h>
#include<string.h>
#include<unistd.h>

typedef struct confd_server confd_server;
typedef struct confd_method{
	confd_server*server;
	const char*name;
}confd_method;

typedef struct confd_saved_state_property{
	confd_saved_state_key key;
	int state,metadata;
	struct confd_saved_state_property*next;
}confd_saved_state_property;

struct confd_server{
	confd_store*store;
	confd_namespace_registry namespaces;
	confd_saved_state_store saved_state;
	confd_method state_methods[8];
	confd_saved_state_property*state_properties;
	int bus;
};

static bool state_key_equal(const confd_saved_state_key*a,const confd_saved_state_key*b){
	return a&&b&&a->user==b->user&&a->app==b->app&&a->task==b->task&&a->activity==b->activity;
}

static int state_property_path(const confd_saved_state_key*key,char*path,size_t size){
	int length;
	if(!key||!path){errno=EINVAL;return -1;}
	length=snprintf(path,size,"%s/u%llu/a%llu/t%llu/x%llu",CONF_SAVED_STATE_PATH,
		(unsigned long long)key->user,(unsigned long long)key->app,
		(unsigned long long)key->task,(unsigned long long)key->activity);
	if(length<0||(size_t)length>=size){errno=ENAMETOOLONG;return -1;}
	return 0;
}

static confd_saved_state_property*state_property_find(confd_server*s,
	const confd_saved_state_key*key,bool create,uint64_t owner_bus,uint64_t peer_bus){
	confd_saved_state_property*p;
	char path[IPCBUS_PATH_MAX];
	for(p=s->state_properties;p;p=p->next)if(state_key_equal(&p->key,key))return p;
	if(!create){errno=ENOENT;return NULL;}
	if(!owner_bus){errno=EACCES;return NULL;}
	if(!(p=calloc(1,sizeof(*p)))||state_property_path(key,path,sizeof(path))<0)goto fail;
	p->state=p->metadata=-1;p->key=*key;
	p->state=ipcbus_create_property(s->bus,path,"State",IPCBUS_PROP_READONLY,NULL,NULL,NULL);
	if(p->state<0||ipcbus_chown(p->state,(uid_t)key->user,(gid_t)-1)<0||ipcbus_chmod(p->state,0400)<0||
		(peer_bus&&ipcbus_set_peer_bus(p->state,peer_bus)<0)||ipcbus_set_owner_bus(p->state,owner_bus)<0)goto fail;
	p->metadata=ipcbus_create_property(s->bus,path,"Metadata",IPCBUS_PROP_READONLY,NULL,NULL,NULL);
	if(p->metadata<0||ipcbus_chown(p->metadata,(uid_t)key->user,(gid_t)-1)<0||ipcbus_chmod(p->metadata,0400)<0||
		(peer_bus&&ipcbus_set_peer_bus(p->metadata,peer_bus)<0)||ipcbus_set_owner_bus(p->metadata,owner_bus)<0)goto fail;
	p->next=s->state_properties;s->state_properties=p;return p;
fail:
	if(p){if(p->metadata>=0)ipcbus_close(p->metadata);if(p->state>=0)ipcbus_close(p->state);free(p);}
	return NULL;
}

static int state_property_update(confd_server*s,const confd_saved_state_key*key,uint64_t owner_bus,uint64_t peer_bus){
	if(!owner_bus&&peer_bus)owner_bus=peer_bus;
	confd_saved_state_property*p=state_property_find(s,key,true,owner_bus,peer_bus);ipcbus_value*payload=NULL,*metadata=NULL,*empty=NULL;
	int64_t schema=0;uint64_t generation=0,revision=0;int saved;
	if(!p)return -1;
	if(peer_bus&&((ipcbus_set_peer_bus(p->state,peer_bus)<0)||
		ipcbus_set_peer_bus(p->metadata,peer_bus)<0))return -1;
	if(owner_bus&&((ipcbus_set_owner_bus(p->state,owner_bus)<0)||
		ipcbus_set_owner_bus(p->metadata,owner_bus)<0))return -1;
	if(confd_saved_state_snapshot(&s->saved_state,key,&schema,&generation,&revision,&payload)<0)return -1;
	metadata=ipcbus_value_map();
	if(!metadata||ipcbus_value_set(metadata,"schema",ipcbus_value_int(schema))<0||
		ipcbus_value_set(metadata,"generation",ipcbus_value_int((int64_t)generation))<0||
		ipcbus_value_set(metadata,"revision",ipcbus_value_int((int64_t)revision))<0){
		ipcbus_value_free(payload);ipcbus_value_free(metadata);errno=ENOMEM;return -1;
	}
	if(!payload)empty=ipcbus_value_null();
	if(ipcbus_property_set(p->state,payload?payload:empty)<0||ipcbus_property_set(p->metadata,metadata)<0){
		saved=errno;ipcbus_value_free(empty);ipcbus_value_free(payload);ipcbus_value_free(metadata);errno=saved;return -1;
	}
	ipcbus_value_free(empty);ipcbus_value_free(payload);ipcbus_value_free(metadata);return 0;
}

static int state_property_buses(confd_server*s,const confd_saved_state_key*key,
	const ipcbus_message*m,bool controller,uint64_t*owner_bus,uint64_t*peer_bus){
	if(!s||!key||!m||!owner_bus||!peer_bus||!m->bus){errno=EACCES;return -1;}
	*owner_bus=m->bus;*peer_bus=0;
	if(!m->uid){
		if(!key->user)return 0;
		*owner_bus=0;
		for(confd_client*client=s->namespaces.clients;client;client=client->next)
			if(client->bus&&client->uid==(uid_t)key->user&&client->namespace_name&&
				!strncmp(client->namespace_name,"app/",4)&&
				confd_saved_state_app_id(client->namespace_name+4)==key->app){
				*owner_bus=client->bus;break;
			}
		if(!*owner_bus){if(!controller){errno=EACCES;return -1;}*peer_bus=m->bus;return 0;}
		*peer_bus=m->bus;
	}
	else if(key->user){
		confd_client*client=confd_namespace_client(&s->namespaces,m->pid,m->uid);
		/* A registered app owns one bus; a second bus cannot become its peer. */
		if(!client||client->bus!=m->bus){errno=EACCES;return -1;}
	}
	return 0;
}

static void state_property_remove(confd_server*s,const confd_saved_state_key*key){
	confd_saved_state_property**at=&s->state_properties;
	while(*at){confd_saved_state_property*p=*at;if(!state_key_equal(&p->key,key)){at=&p->next;continue;}
		*at=p->next;ipcbus_close(p->state);ipcbus_close(p->metadata);free(p);return;}
}

static void state_properties_drop_app(confd_server*s,uint64_t app,bool root){
	confd_saved_state_property**at=&s->state_properties;
	while(*at){confd_saved_state_property*p=*at;if((!p->key.user&&!root)||p->key.app!=app){at=&p->next;continue;}
		*at=p->next;ipcbus_close(p->state);ipcbus_close(p->metadata);free(p);}
}

static void state_properties_free(confd_server*s){
	while(s->state_properties){confd_saved_state_property*p=s->state_properties->next;
		ipcbus_close(s->state_properties->state);ipcbus_close(s->state_properties->metadata);free(s->state_properties);s->state_properties=p;}
}

static int state_app_authorized(confd_server*s,const confd_saved_state_key*key,const ipcbus_message*m){
	if(!m->uid)return 0;
	confd_namespace*ns=confd_namespace_of_client(&s->namespaces,m->pid,m->uid);
	if(ns&&!strncmp(ns->name,"app/",4)&&confd_saved_state_app_id(ns->name+4)==key->app)return 0;
	errno=EACCES;return -1;
}

/* Selection lets only its client have an application namespace; there the client is the owner. */
static uid_t acting_uid(const confd_namespace*ns,const ipcbus_message*m){
	return m->uid&&!strncmp(ns->name,"app/",4)?ns->owner:m->uid;
}

static const char*string_arg(ipcbus_view value,const char*key){
	size_t n;
	const char*s=ipcbus_view_string(ipcbus_view_get(value,key),&n);
	return s&&!memchr(s,0,n)?s:NULL;
}

static void changed(confd_server*s,confd_namespace*ns,const char*path,bool deleted){
	ipcbus_writer w;
	bool app;
	if(!ns)return;
	/* Before anybody hears of it, so that who does already has the new time. */
	if(!strcmp(ns->name,CONF_NAMESPACE_SYSTEM)&&confd_contains(path,CONFD_ZONE))
		(void)confd_zone_apply(ns->store,CONFD_ZONE_FILE);
	if(ns->channel<0&&confd_namespace_open_channel(&s->namespaces,ns,s->bus)<0)return;
	ipcbus_writer_init(&w,NULL,0);
	ipcbus_write_map_begin(&w);
	ipcbus_write_key(&w,"namespace");ipcbus_write_string(&w,ns->name);
	ipcbus_write_key(&w,"path");ipcbus_write_string(&w,path);
	ipcbus_write_key(&w,"deleted");ipcbus_write_bool(&w,deleted);
	ipcbus_write_map_end(&w);
	app=!strncmp(ns->name,"app/",4);
	if(ns->channel>=0&&app){
		for(confd_client*client=s->namespaces.clients;client;client=client->next)
			if(client->bus&&!strcmp(client->namespace_name,ns->name))
				(void)ipcbus_send_channel_to_writer(ns->channel,client->bus,&w);
	}else if(ns->channel>=0&&ipcbus_send_channel_writer(ns->channel,&w)<0)
		perror("confd: Changed");
	ipcbus_writer_fini(&w);
}

static int32_t answer(ipcbus_call*call,ipcbus_value*v){
	int r;
	if(!v)return -errno;
	r=ipcbus_reply(call,0,v);ipcbus_value_free(v);
	return r<0?-errno:0;
}

static bool namespace_admin(const char*name){
	return !strcmp(name,"ListNamespaces")||!strcmp(name,"GetNamespace")||
		!strcmp(name,"CurrentNamespace")||!strcmp(name,"CreateNamespace")||
		!strcmp(name,"DeleteNamespace")||!strcmp(name,"RegisterClient")||
		!strcmp(name,"UnregisterClient")||!strcmp(name,"FlushNamespaces")||
		!strcmp(name,"SetReadonly")||!strcmp(name,"WatchNamespace")||
		!strcmp(name,"RenameNamespace")||!strcmp(name,"SetNamespaceOwner");
}

static bool namespace_mutating(const char*name){
	return !strcmp(name,"Set")||!strcmp(name,"SetDefault")||!strcmp(name,"Delete")||!strcmp(name,"Transaction")||
		!strcmp(name,"Rename")||!strcmp(name,"Import")||!strcmp(name,"Load")||
		!strcmp(name,"Include")||!strcmp(name,"SetOwner")||!strcmp(name,"SetGroup")||
		!strcmp(name,"SetMode")||!strcmp(name,"SetSave")||!strcmp(name,"SetMimeDefault")||
		!strcmp(name,"DeleteMimeDefault");
}

static int integer_arg(ipcbus_view value,const char*key,int64_t minimum,int64_t maximum,
	int64_t*out,bool required){
	ipcbus_view field=ipcbus_view_get(value,key);
	int64_t number;
	if(!field.at){
		if(required){errno=EINVAL;return -1;}
		return 0;
	}
	if(!ipcbus_view_int(field,&number)||number<minimum||number>maximum){errno=EINVAL;return -1;}
	*out=number;return 1;
}

static int state_key_args(ipcbus_view value,confd_saved_state_key*key){
	int64_t user,app,task,activity;
	if(!key||integer_arg(value,"user",0,INT64_MAX,&user,true)<=0||
		integer_arg(value,"app",0,INT64_MAX,&app,true)<=0||
		integer_arg(value,"task",1,INT64_MAX,&task,true)<=0||
		integer_arg(value,"activity",1,INT64_MAX,&activity,true)<=0){errno=EINVAL;return -1;}
	key->user=(uint64_t)user;key->app=(uint64_t)app;key->task=(uint64_t)task;key->activity=(uint64_t)activity;return 0;
}

static int state_uint_arg(ipcbus_view value,const char*name,uint64_t*out,bool required){
	int64_t number;int present=integer_arg(value,name,0,INT64_MAX,&number,required);
	if(present<0)return -1;
	if(!present)return 0;
	*out=(uint64_t)number;
	return 1;
}

static int state_bool_arg(ipcbus_view value,const char*name,bool*out){
	ipcbus_view field=ipcbus_view_get(value,name);bool result;
	if(!field.at)return 0;
	if(!ipcbus_view_bool(field,&result)){errno=EINVAL;return -1;}
	*out=result;return 1;
}

static int32_t state_answer(ipcbus_call*call,uint64_t revision){
	ipcbus_value*value=ipcbus_value_map();
	if(!value||ipcbus_value_set(value,"revision",ipcbus_value_int((int64_t)revision))<0){ipcbus_value_free(value);return -ENOMEM;}
	return answer(call,value);
}

static bool state_writer_gone(pid_t tgid){
	return kill(tgid,0)<0&&errno==ESRCH;
}

static int32_t saved_state_dispatch(int bus,ipcbus_call*call,const ipcbus_message*m,void*userdata){
	confd_method*method=userdata;confd_server*server=method->server;confd_saved_state_key key;uint64_t epoch,command,expected,revision,generation,owner_bus,peer_bus;int64_t schema;bool controller=false;
	const char*name=method->name;
	(void)bus;
	if(!m||ipcbus_view_type(m->value)!=IPCBUS_TYPE_MAP||state_key_args(m->value,&key)<0)return -EINVAL;
	if(state_bool_arg(m->value,"controller",&controller)<0)return -EINVAL;
	if(controller&&m->uid)return -EACCES;
	if(!m->uid&&key.user&&strcmp(name,"BindActivity")&&!controller)return -EACCES;
	if(m->uid&&key.user!=(uint64_t)m->uid)return -EACCES;
	if(state_app_authorized(server,&key,m)<0)return -errno;
	if(!strcmp(name,"DropActivity")){
		if(m->uid){
			if(state_uint_arg(m->value,"runtimeEpoch",&epoch,true)<=0||
				state_uint_arg(m->value,"expectedRevision",&expected,true)<=0)return -EINVAL;
		}else expected=UINT64_MAX;
		if(confd_saved_state_drop_cas(&server->saved_state,&key,m->uid?epoch:0,expected,m->bus,m->uid,m->tgid)<0)return -errno;
		state_property_remove(server,&key);return 0;
	}
	if(state_uint_arg(m->value,"runtimeEpoch",&epoch,true)<=0)return -EINVAL;
	if(!strcmp(name,"BindActivity")){
		if(integer_arg(m->value,"schema",1,INT64_MAX,&schema,true)<=0||
			state_uint_arg(m->value,"generation",&generation,true)<=0)return -EINVAL;
		if(state_property_buses(server,&key,m,controller,&owner_bus,&peer_bus)<0)return -errno;
		/* The root broker publishes an app-owned property before the app binds. */
		if(m->uid||!key.user||controller){
			confd_saved_state_key left;
			while(confd_saved_state_reclaim(&server->saved_state,state_writer_gone,&left))state_property_remove(server,&left);
			confd_saved_state_forget(&server->saved_state,&key,state_writer_gone);
			int bind_result=controller?
				confd_saved_state_bind_controller(&server->saved_state,&key,schema,generation,epoch,
					m->bus,m->uid,m->tgid,&revision):
				confd_saved_state_bind(&server->saved_state,&key,schema,generation,epoch,
					m->bus,m->uid,m->tgid,&revision);
			if(bind_result<0)return -errno;
		}
		if(!m->uid&&key.user)revision=0;
		if(state_property_update(server,&key,owner_bus,peer_bus)<0)return -errno;
		return state_answer(call,revision);
	}
	if(state_uint_arg(m->value,"command",&command,true)<=0)return -EINVAL;
	if(!strcmp(name,"ArmSave")){
		if(confd_saved_state_arm(&server->saved_state,&key,epoch,command,m->bus,m->uid,m->tgid,&revision)<0)return -errno;
		return state_property_update(server,&key,0,0)<0?-errno:state_answer(call,revision);
	}
	if(!strcmp(name,"CancelSave")){
		if(confd_saved_state_cancel(&server->saved_state,&key,epoch,command,m->bus,m->uid,m->tgid,&revision)<0)return -errno;
		return state_property_update(server,&key,0,0)<0?-errno:state_answer(call,revision);
	}
	if(!strcmp(name,"RevokeWriter")){
		if(confd_saved_state_revoke(&server->saved_state,&key,epoch,m->bus,m->uid,m->tgid,&revision)<0)return -errno;
		return state_property_update(server,&key,0,0)<0?-errno:state_answer(call,revision);
	}
	if(!strcmp(name,"CommitSave")){
		ipcbus_view payload=ipcbus_view_get(m->value,"payload");
		if(state_uint_arg(m->value,"expectedRevision",&expected,true)<=0||
			integer_arg(m->value,"schema",1,INT64_MAX,&schema,true)<=0||
			confd_saved_state_commit(&server->saved_state,&key,epoch,command,expected,schema,payload,m->bus,m->uid,m->tgid,&revision)<0)return -errno;
		{
			ipcbus_value*value=ipcbus_value_map();
			if(!value||ipcbus_value_set(value,"revision",ipcbus_value_int((int64_t)revision))<0||
				ipcbus_value_set(value,"durable",ipcbus_value_bool(true))<0){ipcbus_value_free(value);return -ENOMEM;}
			if(state_property_update(server,&key,0,0)<0){ipcbus_value_free(value);return -errno;}
			return answer(call,value);
		}
	}
	return -ENOSYS;
}

/* The package manager clears an application's data; root's state goes too, as a system package runs so. */
static int32_t saved_state_drop_app(int bus,ipcbus_call*call,const ipcbus_message*m,void*userdata){
	confd_server*s=((confd_method*)userdata)->server;
	const char*name=string_arg(m->value,"name");
	uint64_t app;
	(void)bus;(void)call;
	if(m->uid)return -EACCES;
	if(!name||!*name)return -EINVAL;
	app=confd_saved_state_app_id(name);
	if(confd_saved_state_drop_app(&s->saved_state,CONFD_ANY_APP_USER,app)<0||
		confd_saved_state_drop_app(&s->saved_state,0,app)<0)return -errno;
	state_properties_drop_app(s,app,true);
	return 0;
}

/* To whoever spares read-only namespaces EROFS means one was spared, not storage that cannot be written. */
static int32_t namespace_delete_error(bool keep){
	return keep&&errno==EROFS?-EIO:-errno;
}

static int32_t namespace_method(confd_server*s,ipcbus_call*call,const ipcbus_message*m,const char*name){
	confd_namespace_registry*registry=&s->namespaces;
	const char*target=string_arg(m->value,"name");
	confd_namespace*ns;
	int64_t owner=m->uid,group=m->gid,mode=0700,quota=CONF_NAMESPACE_DEFAULT_QUOTA,pid=0;
	bool read_only=false;
	ipcbus_view field;
	if(!strcmp(name,"ListNamespaces")){
		ipcbus_value*list;
		if(target)return -EINVAL;
		list=confd_namespace_list_groups(registry,m->uid,m->gid,m->groups,
			m->ngroups,m->pid);
		return list?answer(call,list):-errno;
	}
	if(!strcmp(name,"CurrentNamespace")){
		ns=confd_namespace_select_groups(registry,NULL,m->uid,m->gid,m->groups,
			m->ngroups,m->pid);
		if(!ns)return -errno;
		if(ns->channel<0&&confd_namespace_open_channel(registry,ns,s->bus)<0)return -errno;
		return answer(call,confd_namespace_info(ns,acting_uid(ns,m),m->gid));
	}
	if(!strcmp(name,"GetNamespace")){
		if(!target)return -EINVAL;
		ns=confd_namespace_select_groups(registry,target,m->uid,m->gid,m->groups,
			m->ngroups,m->pid);
		if(!ns)return -errno;
		return answer(call,confd_namespace_info(ns,acting_uid(ns,m),m->gid));
	}
	if(!strcmp(name,"WatchNamespace")){
		if(!target||!confd_namespace_name_valid(target))return -EINVAL;
		ns=confd_namespace_select_groups(registry,target,m->uid,m->gid,m->groups,
			m->ngroups,m->pid);
		if(!ns)return -errno;
		if(!strncmp(target,"app/",4)&&confd_namespace_bind_bus(registry,m->pid,m->uid,m->bus)<0)
			return -errno;
		if(ns->channel<0&&confd_namespace_open_channel(registry,ns,s->bus)<0)return -errno;
		if(!strncmp(target,"app/",4)&&confd_namespace_admit_channel(ns,m->uid)<0)return -errno;
		return answer(call,ipcbus_value_null());
	}
	if(!strcmp(name,"FlushNamespaces")){
		if(m->uid)return -EACCES;
		return confd_namespace_flush(registry)<0?-errno:0;
	}
	if(!strcmp(name,"RegisterClient")||!strcmp(name,"UnregisterClient")){
		int64_t uid;
		if(m->uid)return -EACCES;
		if(integer_arg(m->value,"pid",1,INT32_MAX,&pid,true)<0||
			integer_arg(m->value,"uid",0,UINT32_MAX,&uid,true)<0)return -EINVAL;
		/* An application that runs as another user than its namespace's owner names that one too. */
		owner=uid;
		if(integer_arg(m->value,"owner",1,UINT32_MAX,&owner,false)<0)return -EINVAL;
		if(!strcmp(name,"UnregisterClient")){
			confd_namespace_unregister_client(registry,(pid_t)pid,(uid_t)uid);
			return answer(call,ipcbus_value_null());
		}
		if(!target||!*target||!confd_namespace_name_valid(target))return -EINVAL;
		ns=confd_namespace_find(registry,target);
		if(!ns)return -ENOENT;
		if(strncmp(target,"app/",4))return -EACCES;
		if(confd_namespace_register_client(registry,(pid_t)pid,(uid_t)uid,(uid_t)owner,target)<0)return -errno;
		return answer(call,ipcbus_value_null());
	}
	if(!strcmp(name,"DeleteNamespace")){
		bool keep=false;
		if(!target||!confd_namespace_name_valid(target))return -EINVAL;
		ns=confd_namespace_find(registry,target);
		if(!ns)return -ENOENT;
		if(m->uid&&(m->uid!=ns->owner||!strcmp(target,CONF_NAMESPACE_SYSTEM)||
			!strncmp(target,"user/",5)||!strncmp(target,"app/",4)||
			!strncmp(target,"defaults/",9)||!strncmp(target,"vm/",3)))return -EACCES;
		field=ipcbus_view_get(m->value,"keepReadonly");
		if(field.at&&!ipcbus_view_bool(field,&keep))return -EINVAL;
		if(keep&&ns->read_only)return -EROFS;
		if(!strncmp(target,"app/",4)){
			uint64_t app=confd_saved_state_app_id(target+4);
			if(confd_saved_state_drop_app(&s->saved_state,CONFD_ANY_APP_USER,app)<0)
				return namespace_delete_error(keep);
			state_properties_drop_app(s,app,false);
		}
		if(confd_namespace_delete(registry,target,m->uid)<0)return namespace_delete_error(keep);
		if(confd_namespace_flush(registry)<0)return namespace_delete_error(keep);
		return answer(call,ipcbus_value_null());
	}
	if(!strcmp(name,"RenameNamespace")){
		const char*to=string_arg(m->value,"to");
		if(m->uid)return -EACCES;
		if(!target||!to||strncmp(target,"app/",4)||strncmp(to,"app/",4)||
			!confd_namespace_name_valid(target)||!confd_namespace_name_valid(to))return -EINVAL;
		if(!confd_namespace_find(registry,target))return -ENOENT;
		if(confd_namespace_find(registry,to))return -EEXIST;
		/* The saved state goes by the name, which another application may get. */
		uint64_t app=confd_saved_state_app_id(target+4);
		if(confd_saved_state_drop_app(&s->saved_state,CONFD_ANY_APP_USER,app)<0)return -errno;
		state_properties_drop_app(s,app,false);
		if(confd_namespace_rename(registry,target,to)<0||confd_namespace_flush(registry)<0)return -errno;
		return answer(call,ipcbus_value_null());
	}
	if(!strcmp(name,"SetNamespaceOwner")){
		if(m->uid)return -EACCES;
		if(!target||strncmp(target,"app/",4)||!confd_namespace_name_valid(target)||
			integer_arg(m->value,"owner",0,UINT32_MAX,&owner,true)<0||
			integer_arg(m->value,"group",0,UINT32_MAX,&group,true)<0)return -EINVAL;
		if(confd_namespace_set_owner(registry,target,(uid_t)owner,(gid_t)group)<0||
			confd_namespace_flush(registry)<0)return -errno;
		return answer(call,ipcbus_value_null());
	}
	if(!strcmp(name,"SetReadonly")){
		bool readonly;
		if(!target||!confd_namespace_name_valid(target))return -EINVAL;
		field=ipcbus_view_get(m->value,"readonly");
		if(!ipcbus_view_bool(field,&readonly))return -EINVAL;
		if(confd_namespace_set_readonly(registry,target,m->uid,readonly)<0)return -errno;
		if(confd_namespace_flush(registry)<0)return -errno;
		return answer(call,ipcbus_value_null());
	}
	if(!strcmp(name,"CreateNamespace")){
		const char*parents[CONF_NAMESPACE_PARENTS_MAX];
		ipcbus_view list=ipcbus_view_get(m->value,"parents");
		size_t parent_count=0;
		if(!target||!*target||!confd_namespace_name_valid(target))return -EINVAL;
		if(integer_arg(m->value,"owner",0,UINT32_MAX,&owner,false)<0||
			integer_arg(m->value,"group",0,UINT32_MAX,&group,false)<0||
			integer_arg(m->value,"mode",0,0777,&mode,false)<0||
			integer_arg(m->value,"quota",CONF_NAMESPACE_MIN_QUOTA,CONF_NAMESPACE_MAX_QUOTA,&quota,false)<0)
			return -EINVAL;
		field=ipcbus_view_get(m->value,"readonly");
		if(field.at&&!ipcbus_view_bool(field,&read_only))return -EINVAL;
		if(list.at){
			if(ipcbus_view_type(list)!=IPCBUS_TYPE_ARRAY)return -EINVAL;
			for(size_t i=0;i<ipcbus_view_count(list);i++){
				size_t length;
				const char*parent=ipcbus_view_string(ipcbus_view_at(list,i),&length);
				if(!parent||memchr(parent,0,length)||parent_count==CONF_NAMESPACE_PARENTS_MAX)return -EINVAL;
				parents[parent_count++]=parent;
			}
		}
		if(m->uid){
			char own[64];
			if(read_only||owner!=(int64_t)m->uid||group!=(int64_t)m->gid)return -EACCES;
			snprintf(own,sizeof(own),"user/%u",(unsigned)m->uid);
			if(!strcmp(target,CONF_NAMESPACE_SYSTEM)||!strncmp(target,"app/",4)||
				!strncmp(target,"defaults/",9)||!strncmp(target,"vm/",3)||
				(!strncmp(target,"user/",5)&&strcmp(target,own)))return -EACCES;
		}
		for(size_t i=0;i<parent_count;i++){
			confd_namespace*parent=confd_namespace_find(registry,parents[i]);
			if(!parent)return -ENOENT;
			if(!confd_namespace_accessible_groups(parent,m->uid,m->gid,m->groups,
				m->ngroups,4))return -EACCES;
			if(m->uid&&!strncmp(parents[i],"app/",4)){
				confd_client*client=confd_namespace_client(registry,m->pid,m->uid);
				if(!client||strcmp(client->namespace_name,parents[i]))return -EACCES;
			}
		}
		ns=confd_namespace_create(registry,target,(uid_t)owner,(gid_t)group,(mode_t)mode,(size_t)quota,
			parents,parent_count,read_only,!strncmp(target,"user/",5)||!strncmp(target,"app/",4)||
			!strncmp(target,"defaults/",9));
		if(!ns)return -errno;
		if(confd_namespace_open_channel(registry,ns,s->bus)<0||confd_namespace_flush(registry)<0){
			int saved=errno;(void)confd_namespace_delete(registry,target,0);(void)confd_namespace_flush(registry);
			return -saved;
		}
		return answer(call,ipcbus_value_null());
	}
	return -ENOSYS;
}

/* Root with the admin role and every capability, or esysmgr, which restores the saved settings. */
static bool full_admin(const ipcbus_message*m){
	const uint64_t all=(UINT64_C(1)<<(CAP_LAST_CAP+1))-1;
	if(m->uid||m->ruid)return false;
	if(m->role==AUX_ROLE_MANAGER)return ipcbus_peer_capable(m,CAP_SYS_ADMIN);
	return m->role==AUX_ROLE_ADMIN&&(m->caps&all)==all;
}

/* confd's own unit loads the shipped defaults, which may have such a setting on. */
static bool loads_defaults(const ipcbus_message*m,const char*method){
	bool defaults=false;
	return !strcmp(method,"Load")&&!m->uid&&m->role==AUX_ROLE_SERVICE&&
		ipcbus_view_bool(ipcbus_view_get(m->value,"defaults"),&defaults)&&defaults&&
		m->role_unit&&!strcmp(m->role_unit,"confd");
}

static int32_t dispatch(int bus,ipcbus_call*call,const ipcbus_message*m,void*userdata){
	confd_method*method=userdata;
	confd_server*s=method->server;
	confd_namespace*ns;
	confd_store*store;
	const char*name=method->name,*path=string_arg(m->value,"path"),*format=string_arg(m->value,"format");
	const char*ns_name=string_arg(m->value,"ns");
	ipcbus_view field=ipcbus_view_get(m->value,"tree");
	bool tree=false;
	int r=-1;
	(void)bus;
	if(namespace_admin(name))return namespace_method(s,call,m,name);
	field=ipcbus_view_get(m->value,"ns");
	if(field.at&&!ns_name)return -EINVAL;
	ns=confd_namespace_authorize_groups(&s->namespaces,ns_name&&*ns_name?ns_name:NULL,
		m->uid,m->gid,m->groups,m->ngroups,m->pid,namespace_mutating(name)?6:4);
	if(!ns)return -errno;
	if(m->uid&&!strncmp(ns->name,"app/",4)&&
		confd_namespace_bind_bus(&s->namespaces,m->pid,m->uid,m->bus)<0)
		return -errno;
	if(ns->channel<0&&confd_namespace_open_channel(&s->namespaces,ns,s->bus)<0)return -errno;
	store=ns->store;
	store->uid=acting_uid(ns,m);store->gid=store->uid==m->uid?m->gid:ns->gid;store->ngroups=m->ngroups;
	memcpy(store->groups,m->groups,m->ngroups*sizeof(*m->groups));
	store->limited=!strcmp(ns->name,CONF_NAMESPACE_SYSTEM)&&!full_admin(m)&&!loads_defaults(m,name);
	if(ns->read_only&&namespace_mutating(name))return -EROFS;
	field=ipcbus_view_get(m->value,"tree");
	if(field.at&&!ipcbus_view_bool(field,&tree))return -EINVAL;
	if(!strcmp(name,"GetMimeDefault")||!strcmp(name,"SetMimeDefault")||
		!strcmp(name,"DeleteMimeDefault")){
		const char*media_type=string_arg(m->value,"mediaType");
		char default_path[CONF_PATH_MAX];
		ipcbus_value*value;
		if(!media_type||!confd_mime_type_valid(media_type))return -EINVAL;
		if(!strcmp(name,"GetMimeDefault"))
			return answer(call,confd_mime_default_get(store,media_type));
		if(!strcmp(name,"SetMimeDefault")){
			const char*app_id=string_arg(m->value,"appId");
			if(!app_id||!confd_app_id_valid(app_id))return -EINVAL;
			r=confd_mime_default_set(store,media_type,app_id);
		}else r=confd_mime_default_delete(store,media_type);
		if(r<0)return -errno;
		confd_namespace_mark_dirty(ns);
		if(confd_mime_default_path(store->uid,media_type,default_path,sizeof(default_path))==0)
			changed(s,ns,default_path,!strcmp(name,"DeleteMimeDefault"));
		value=ipcbus_value_null();
		return answer(call,value);
	}
	if(!path)return -EINVAL;
	if(!strcmp(name,"Load")||!strcmp(name,"Include")||!strcmp(name,"Save")||!strcmp(name,"Flush")){
		bool defaults=false;
		if(m->uid)return -EACCES;
		field=ipcbus_view_get(m->value,"format");
		if(field.at&&!format)return -EINVAL;
		field=ipcbus_view_get(m->value,"defaults");
		if(field.at&&!ipcbus_view_bool(field,&defaults))return -EINVAL;
		if(!strcmp(name,"Save")||!strcmp(name,"Flush")){
			r=confd_save(store,path,format);
			if(!r)ns->dirty=false;
			return r<0?-errno:0;
		}
		if(confd_load(store,path,format,defaults,!strcmp(name,"Include"))<0){
			int saved=errno;
			if(store->secrets&&store->secrets->migration_pending)changed(s,ns,"/",false);
			return -saved;
		}
		if(defaults&&!strcmp(ns->name,CONF_NAMESPACE_SYSTEM)&&
			!strcmp(path,CONFD_DEFAULTS)){
			confd_handover_load(store,CONFD_HANDOVER);
			if(confd_settings_permissions(store,AUX_SETTINGS_GID)<0||
				 confd_config_read_permissions(store,AUX_CONFIG_READ_GID)<0||
				 confd_app_permissions(store)<0)return -errno;
		}
		confd_namespace_mark_dirty(ns);
		changed(s,ns,"/",false);return 0;
	}
	if(!confd_path_valid(path))return -EINVAL;
	if(!strcmp(name,"Get")||!strcmp(name,"List")||!strcmp(name,"Count")){
		ipcbus_value*v=confd_namespace_get(ns,path,strcmp(name,"Get")!=0);
		if(v&&!strcmp(name,"Count")){
			size_t count=ipcbus_value_count(v);
			ipcbus_value_free(v);v=ipcbus_value_int(count);
		}
		return answer(call,v);
	}
	if(!strcmp(name,"Export")){
		ipcbus_value*v,*result;
		char*text;
		if(!format)return -EINVAL;
		if(!(v=confd_namespace_get(ns,path,false)))return -errno;
		text=confd_format(v,format);ipcbus_value_free(v);
		if(!text)return -errno;
		result=ipcbus_value_string(text);free(text);
		return answer(call,result);
	}
	if(!strncmp(name,"Get",3)||(!strncmp(name,"Set",3)&&strcmp(name,"SetDefault")&&strcmp(name,"Set"))){
		const char*attr=name+3;
		const char*key=!strcmp(attr,"Owner")?"owner":!strcmp(attr,"Group")?"group":
			!strcmp(attr,"Mode")?"mode":"save";
		if(name[0]=='G'){
			confd_node*n=confd_lookup(store,path,4);
			if(!n)return -errno;
			return answer(call,!strcmp(key,"save")?ipcbus_value_bool(n->save):
				ipcbus_value_int(!strcmp(key,"owner")?n->uid:!strcmp(key,"group")?n->gid:n->mode));
		}
		r=confd_meta(store,path,key,ipcbus_view_get(m->value,"value"));
	}else if(!strcmp(name,"Set")||!strcmp(name,"SetDefault")){
		ipcbus_view value=ipcbus_view_get(m->value,"value");
		ipcbus_view save_field=ipcbus_view_get(m->value,"save");
		bool save;
		if(save_field.at){
			if(strcmp(name,"Set")||!ipcbus_view_bool(save_field,&save))return -EINVAL;
			r=confd_set_save(store,path,value,tree,save);
		}else r=!strcmp(name,"Set")?confd_set(store,path,value,tree):confd_default(store,path,value,tree);
	}else if(!strcmp(name,"Transaction")){
		bool exists;
		ipcbus_view expected=ipcbus_view_get(m->value,"expected");
		if(m->uid)return -EACCES;
		if(!ipcbus_view_bool(ipcbus_view_get(m->value,"exists"),&exists)||
		   (exists&&!expected.at)||(!exists&&expected.at))return -EINVAL;
		r=confd_transaction(store,path,exists,expected,ipcbus_view_get(m->value,"operations"));
	}else if(!strcmp(name,"Delete")){
		r=confd_delete(store,path);
		if(r<0&&errno==ENOENT&&ns->parent_count){
			int saved=errno;
			r=confd_hide(store,path);
			if(r<0&&errno==ENOENT)errno=saved;
		}
	}else if(!strcmp(name,"Rename")){
		const char*to=string_arg(m->value,"to");
		if(!to)return -EINVAL;
		r=confd_rename(store,path,to);
		if(!r)changed(s,ns,to,false);
	}else if(!strcmp(name,"Import")){
		const char*text=string_arg(m->value,"data");
		ipcbus_value*v;
		ipcbus_writer w;
		int saved;
		if(!text||!format)return -EINVAL;
		if(!(v=confd_parse(text,strlen(text),format)))return -errno;
		ipcbus_writer_init(&w,NULL,0);
		r=confd_result(ipcbus_value_write(v,&w));
		if(!r)r=confd_set(store,path,ipcbus_view_root(w.buf,w.len,NULL),tree);
		saved=errno;ipcbus_writer_fini(&w);ipcbus_value_free(v);errno=saved;
	}
	if(r<0){
		int saved=errno;
		if(store->secrets&&store->secrets->migration_pending)changed(s,ns,"/",false);
		return -saved;
	}
	confd_namespace_mark_dirty(ns);
	changed(s,ns,path,!strcmp(name,"Delete")||!strcmp(name,"Rename"));
	return 0;
}

int confd_run(confd_store*store,volatile sig_atomic_t*stop){
	static const char*const names[]={
		"Get","Set","Delete","List","Count","Rename","SetDefault","Transaction",
		"GetMimeDefault","SetMimeDefault","DeleteMimeDefault",
		"GetOwner","SetOwner","GetGroup","SetGroup","GetMode","SetMode","GetSave","SetSave",
		"Load","Include","Save","Flush","Export","Import",
		"ListNamespaces","GetNamespace","CurrentNamespace","CreateNamespace",
		"DeleteNamespace","RegisterClient","UnregisterClient","FlushNamespaces",
		"SetReadonly","WatchNamespace","RenameNamespace","SetNamespaceOwner",
	};
	confd_server s={.store=store};
	confd_secrets secrets={0};
	confd_method methods[sizeof(names)/sizeof(*names)];
	const char*ready=getenv("ESYSMGR_STARTUP_FD");
	int bus,r=-1,saved;
	char state_path[CONF_PATH_MAX];int state_path_length;
	store->quota=CONFD_MAX_STORE;
	store->save_set_only=true;
	confd_namespace_registry_init(&s.namespaces,store);
	if(!s.namespaces.system){errno=ENOMEM;return -1;}
	if((bus=ipcbus_create())<0)return -1;
	s.bus=bus;
	if(ipcbus_ensure_policy(bus,CONF_BUS_PATH,0,-1)<0||ipcbus_set_mode(bus,0555)<0)goto done;
	if(confd_namespace_load(&s.namespaces,NULL)<0){
		fprintf(stderr,"confd: namespace registry unavailable: %s\n",strerror(errno));
		goto done;
	}
	state_path_length=snprintf(state_path,sizeof(state_path),"%s/savedstate.bin",s.namespaces.directory);
	if(state_path_length<0||(size_t)state_path_length>=sizeof(state_path)||
		confd_saved_state_init(&s.saved_state,state_path)<0)goto done;
	for(confd_namespace*ns=s.namespaces.namespaces;ns;ns=ns->next)
		if(confd_namespace_open_channel(&s.namespaces,ns,bus)<0)goto done;
	if(confd_secret_register(bus,&secrets,store)<0)goto done;
	if(confd_policy_register(bus,s.namespaces.directory)<0)goto done;
	for(size_t i=0;i<sizeof(names)/sizeof(*names);i++){
		int h;
		methods[i]=(confd_method){.server=&s,.name=names[i]};
		if((h=ipcbus_create_method(bus,CONF_BUS_PATH,names[i],dispatch,&methods[i]))<0)goto done;
		if((!strcmp(names[i],"Save")||!strcmp(names[i],"Flush")||!strcmp(names[i],"Load")||
			!strcmp(names[i],"Include")||!strcmp(names[i],"RegisterClient")||
			!strcmp(names[i],"UnregisterClient")||!strcmp(names[i],"FlushNamespaces")||
			!strcmp(names[i],"Transaction"))&&
			ipcbus_chmod(h,0500)<0)goto done;
	}
	{
		static const char*const state_names[]={"BindActivity","RevokeWriter","DropActivity","ArmSave","CancelSave","CommitSave"};
		for(size_t i=0;i<sizeof(state_names)/sizeof(*state_names);i++){
			int h;
			s.state_methods[i]=(confd_method){.server=&s,.name=state_names[i]};
			h=ipcbus_create_method_ex(bus,CONF_SAVED_STATE_PATH,state_names[i],IPCBUS_REG_SECRET,saved_state_dispatch,&s.state_methods[i]);
			if(h<0||ipcbus_chmod(h,0555)<0)goto done;
		}
		{
			confd_method*drop=&s.state_methods[sizeof(state_names)/sizeof(*state_names)];
			int h;
			*drop=(confd_method){.server=&s,.name="DropApp"};
			h=ipcbus_create_method(bus,CONF_SAVED_STATE_PATH,drop->name,saved_state_drop_app,drop);
			if(h<0||ipcbus_chmod(h,0500)<0)goto done;
		}
	}
	if(ready){
		char*end;
		long fd=strtol(ready,&end,10);
		if(*ready&&!*end&&fd>=0&&fd<=INT32_MAX){
			if(write((int)fd,"OK\n",3)!=3)goto done;
			close((int)fd);
		}
	}
	r=0;
	while(!*stop){
		struct pollfd pfd={.fd=bus,.events=POLLIN};
		if(poll(&pfd,1,500)<0&&errno!=EINTR){r=-1;break;}
		if(ipcbus_poll(bus,0)<0&&errno!=EINTR){r=-1;break;}
		bool dirty=s.namespaces.metadata_dirty;
		for(confd_namespace*ns=s.namespaces.namespaces;ns&&!dirty;ns=ns->next)dirty=ns->dirty;
		if(dirty&&confd_namespace_flush(&s.namespaces)<0)perror("confd: namespace flush");
	}
	if(confd_namespace_flush(&s.namespaces)<0)perror("confd: namespace flush");
done:
	saved=errno;state_properties_free(&s);confd_saved_state_fini(&s.saved_state);confd_namespace_registry_fini(&s.namespaces);ipcbus_destroy(bus);
	confd_secret_fini(&secrets);store->secrets=NULL;errno=saved;return r;
}
