/* SPDX-License-Identifier: GPL-2.0-only */
#define TAG "qcom-qtee"
#include"qcom-qtee-ram.h"
#include<errno.h>
#include<limits.h>
#include<stdlib.h>
#include<string.h>
#include<kernel/core/kernel.h>
#include<kernel/core/log.h>
#include<kernel/task/sync.h>

typedef enum ram_kind{RAM_FREE,RAM_IMAGE,RAM_MAPPING,RAM_LISTENER,RAM_RETAINED}ram_kind;
typedef struct ram_object{
	uint32_t id,parent;
	unsigned refs,pins;
	ram_kind kind;
	qcom_qtee_listener listener;
	qcom_qtee_buffer buffer;
	bool writable;
	size_t length; /* logical size handed to create; <= buffer.size */
}ram_object;

struct qcom_qtee_pool{
	mutex lock;
	const qcom_qtee_ram_ops*ops;
	void*data;
	ram_object objects[QCOM_QTEE_OBJECT_LIMIT];
};

/* Start above low sequential IDs that a previous OS may leave in QTEE across kexec. */
static uint32_t next_object=0x100001U;

static uint32_t object_id(void){
	uint32_t id=__atomic_load_n(&next_object,__ATOMIC_RELAXED);
	while(id&&id<QCOM_QTEE_NS_BIT){
		if(__atomic_compare_exchange_n(&next_object,&id,id+1U,false,__ATOMIC_RELAXED,__ATOMIC_RELAXED))return id|QCOM_QTEE_NS_BIT;
	}
	return 0;
}

static ram_object*find_object(qcom_qtee_pool*p,uint32_t id){
	if(!(id&QCOM_QTEE_NS_BIT)||id==QCOM_QTEE_NS_BIT)return NULL;
	for(unsigned i=0;i<QCOM_QTEE_OBJECT_LIMIT;i++)
		if(p->objects[i].id==id)return &p->objects[i];
	return NULL;
}

static ram_object*new_object(qcom_qtee_pool*p){
	for(unsigned i=0;i<QCOM_QTEE_OBJECT_LIMIT;i++){
		ram_object*o=&p->objects[i];
		if(o->id)continue;
		o->id=object_id();
		if(!o->id)return NULL;
		o->refs=1;
		return o;
	}
	return NULL;
}

int qcom_qtee_pool_create(qcom_qtee_pool**out,const qcom_qtee_ram_ops*ops,void*data){
	qcom_qtee_pool*p;
	if(!out)return EINVAL;
	*out=NULL;
	if(!ops||!ops->alloc||!ops->free)return EINVAL;
	p=zalloc(sizeof(*p));
	if(!p)return ENOMEM;
	mutex_init(&p->lock,"qtee-ram");
	p->ops=ops,p->data=data;
	*out=p;
	return 0;
}

int qcom_qtee_pool_destroy(qcom_qtee_pool*p){
	int r;
	if(!p)return EINVAL;
	if((r=mutex_lock(&p->lock))!=0)return r;
	for(unsigned i=0;i<QCOM_QTEE_OBJECT_LIMIT;i++){
		if(p->objects[i].id){mutex_unlock(&p->lock);return EBUSY;}
	}
	mutex_unlock(&p->lock);
	free(p);
	return 0;
}

/* Create a RAM image object. image may be NULL for a zero-filled shared buffer
 * (GP memref OUT); otherwise its first size bytes are preloaded. */
static int ram_create(qcom_qtee_pool*p,const void*image,size_t size,uint32_t*id,bool writable){
	ram_object*o;
	int r,cleanup;
	if(!id)return EINVAL;
	*id=0;
	if(!p||!size||size>QCOM_QTEE_RAM_LIMIT)return EINVAL;
	if((r=mutex_lock(&p->lock))!=0)return r;
	o=new_object(p);
	if(!o){r=ENOSPC;goto out;}
	r=p->ops->alloc(p->data,size,&o->buffer);
	if(!r&&(!o->buffer.data||o->buffer.size<size||o->buffer.size>QCOM_QTEE_RAM_LIMIT||
		(o->buffer.address&(PAGE_SIZE-1U))||(o->buffer.size&(PAGE_SIZE-1U))||
		o->buffer.address>UINT64_MAX-o->buffer.size||
		(uintptr_t)o->buffer.data>UINTPTR_MAX-o->buffer.size))r=EINVAL;
	if(r){
		cleanup=o->buffer.data?p->ops->free(p->data,&o->buffer):0;
		if(cleanup){o->kind=RAM_RETAINED;*id=o->id;r=cleanup;}else memset(o,0,sizeof(*o));
		goto out;
	}
	memset(o->buffer.data,0,o->buffer.size);
	if(image)memcpy(o->buffer.data,image,size);
	o->kind=RAM_IMAGE;
	o->length=size;
	o->writable=writable;
	*id=o->id;
out:
	mutex_unlock(&p->lock);
	return r;
}

int qcom_qtee_ram_create(qcom_qtee_pool*p,const void*image,size_t size,uint32_t*id){
	if(!image)return EINVAL;
	return ram_create(p,image,size,id,false);
}

/* A writable object preloaded with image bytes (GP memref IN|OUT buffers). */
int qcom_qtee_ram_create_rw(qcom_qtee_pool*p,const void*image,size_t size,uint32_t*id){
	if(!image)return EINVAL;
	return ram_create(p,image,size,id,true);
}

/* A zero-filled writable object (GP memref OUT). */
int qcom_qtee_ram_create_shared(qcom_qtee_pool*p,size_t size,uint32_t*id){
	return ram_create(p,NULL,size,id,true);
}

/* Copy out the backing bytes of a RAM/image object after QTEE has written it.
 * length caps the copy to the meaningful prefix (e.g. a memref-output size). */
int qcom_qtee_ram_read(qcom_qtee_pool*p,uint32_t id,void*out,size_t length){
	ram_object*o;
	int r;
	if(!p||!out)return EINVAL;
	if((r=mutex_lock(&p->lock))!=0)return r;
	o=find_object(p,id);
	if(!o||o->kind!=RAM_IMAGE||!o->buffer.data||length>o->length){r=EINVAL;goto out;}
	memcpy(out,o->buffer.data,length);
out:
	mutex_unlock(&p->lock);
	return r;
}

int qcom_qtee_listener_create(qcom_qtee_pool*p,qcom_qtee_listener listener,uint32_t*id){
	ram_object*o;
	int r;
	if(!id)return EINVAL;
	*id=0;
	if(!p||(unsigned)listener>=QCOM_QTEE_LISTENER_COUNT)return EINVAL;
	if((r=mutex_lock(&p->lock))!=0)return r;
	o=new_object(p);
	if(!o)r=ENOSPC;
	else{o->kind=RAM_LISTENER;o->listener=listener;*id=o->id;r=0;}
	mutex_unlock(&p->lock);
	return r;
}

static int retain_object(ram_object*o){
	if(!o||!o->refs||o->kind==RAM_RETAINED)return EBADF;
	if(o->refs==UINT_MAX)return EOVERFLOW;
	o->refs++;
	return 0;
}

int qcom_qtee_object_retain(qcom_qtee_pool*p,uint32_t id){
	int r;
	if(!p)return EINVAL;
	if((r=mutex_lock(&p->lock))!=0)return r;
	r=retain_object(find_object(p,id));
	mutex_unlock(&p->lock);
	return r;
}

static int release_object(qcom_qtee_pool*p,ram_object*o){
	ram_object*parent;
	int r=0;
	if(!o||!o->refs)return EBADF;
	if(o->refs>1){o->refs--;return 0;}
	if(o->kind==RAM_MAPPING){
		parent=find_object(p,o->parent);
		if(!parent||parent->kind!=RAM_IMAGE||!parent->pins)return EPROTO;
		if(parent->pins==1&&!parent->refs){
			r=p->ops->free(p->data,&parent->buffer);
			if(r)return r;
			memset(parent,0,sizeof(*parent));
		}else parent->pins--;
	}else if(o->kind==RAM_IMAGE&&o->pins){
		o->refs=0;
		return 0;
	}else if(o->kind==RAM_IMAGE||o->kind==RAM_RETAINED)r=p->ops->free(p->data,&o->buffer);
	if(!r)memset(o,0,sizeof(*o));
	return r;
}

int qcom_qtee_object_release(qcom_qtee_pool*p,uint32_t id){
	int r;
	if(!p)return EINVAL;
	if((r=mutex_lock(&p->lock))!=0)return r;
	r=release_object(p,find_object(p,id));
	mutex_unlock(&p->lock);
	return r;
}

static int map_object(qcom_qtee_pool*p,uint32_t id,uint64_t*address,size_t*size,uint32_t*map_id,uint32_t*perms){
	ram_object*o,*map;
	int r;
	if((r=mutex_lock(&p->lock))!=0)return r;
	o=find_object(p,id);
	if(!o||!o->refs||o->kind!=RAM_IMAGE){r=EBADF;goto out;}
	if(o->pins==UINT_MAX){r=EOVERFLOW;goto out;}
	map=new_object(p);
	if(!map){r=ENOSPC;goto out;}
	map->kind=RAM_MAPPING,map->parent=id;
	o->pins++;
	*address=o->buffer.address,*size=o->buffer.size,*map_id=map->id;
	*perms=QCOM_SCM_PERM_READ|(o->writable?QCOM_SCM_PERM_WRITE:0);
	r=0;
out:
	mutex_unlock(&p->lock);
	return r;
}

static int callback_error(void*message,size_t size,int32_t result){
	int r=qcom_qtee_refuse_callback(message,size);
	if(!r)qcom_qtee_write32(message,(uint32_t)result);
	return r;
}

int qcom_qtee_pool_callback(qcom_qtee_pool*p,void*message,size_t size){
	static const char*const names[]={"rpmb","gpt","file","time"};
	uint8_t*m=message;
	uint32_t counts,id,op,map_id,perms;
	uint64_t address;
	size_t length,offset;
	ram_object*o;
	int r;
	if(!p)return EINVAL;
	if(size>QCOM_QTEE_BUFFER_SIZE)return E2BIG;
	if((r=qcom_qtee_callback_validate(message,size,&counts))!=0){
		log_warn("refused malformed RAM callback error=%d",r);
		return r;
	}
	id=qcom_qtee_read32(m+4),op=qcom_qtee_read32(m+8);
	if(id==QCOM_QTEE_NS_BIT&&op==0&&counts==0x1110){
		if(qcom_qtee_read32(m+20)<20||qcom_qtee_read32(m+28))return callback_error(message,size,4);
		r=map_object(p,qcom_qtee_read32(m+24),&address,&length,&map_id,&perms);
		if(r)return callback_error(message,size,r==EBADF?-92:-93);
		offset=qcom_qtee_read32(m+16);
		memset(m+offset,0,qcom_qtee_read32(m+20));
		qcom_qtee_write32(m+offset,(uint32_t)address);
		qcom_qtee_write32(m+offset+4,(uint32_t)(address>>32));
		qcom_qtee_write32(m+offset+8,(uint32_t)length);
		qcom_qtee_write32(m+offset+12,(uint32_t)((uint64_t)length>>32));
		qcom_qtee_write32(m+offset+16,perms);
		qcom_qtee_write32(m+20,20);
		qcom_qtee_write32(m+32,map_id);
		qcom_qtee_write32(m+36,0);
		qcom_qtee_write32(m,0);
		return 0;
	}
	if(!counts&&(op==0xffff||op==0xfffe)){
		r=op==0xffff?qcom_qtee_object_release(p,id):qcom_qtee_object_retain(p,id);
		if(r)return callback_error(message,size,r==EBADF?-92:-96);
		qcom_qtee_write32(m,0);
		return 0;
	}
	if((r=mutex_lock(&p->lock))!=0)return r;
	o=find_object(p,id);
	if(o&&o->kind==RAM_LISTENER)log_warn("refused listener service=%s operation=%#x",names[o->listener],op);
	else log_warn("refused RAM callback object=%#x operation=%#x",id,op);
	mutex_unlock(&p->lock);
	return callback_error(message,size,QCOM_QTEE_UNAVAILABLE);
}

int qcom_qtee_pool_encode(qcom_qtee_pool*p,void*buffer,size_t size,uint32_t object,uint32_t op,const qcom_qtee_arg*args,uint32_t counts){
	qcom_qtee_arg safe[60];
	unsigned buffers=(counts&15U)+((counts>>4)&15U),io=(counts>>8)&15U;
	unsigned total=buffers+io+((counts>>12)&15U);
	unsigned wanted[QCOM_QTEE_OBJECT_LIMIT]={0};
	int r;
	if(!p||counts>>16||(total&&!args))return EINVAL;
	if(total)memcpy(safe,args,total*sizeof(*safe));
	for(unsigned i=buffers;i<buffers+io;i++)if(safe[i].object&QCOM_QTEE_NS_BIT)safe[i].object=0;
	r=qcom_qtee_encode(buffer,size,object,op,safe,counts);
	if(r)return r;
	if((r=mutex_lock(&p->lock))!=0)return r;
	for(unsigned i=buffers;i<buffers+io;i++){
		if(!(args[i].object&QCOM_QTEE_NS_BIT))continue;
		ram_object*o=find_object(p,args[i].object);
		if(!o||!o->refs||o->kind==RAM_RETAINED){r=EBADF;goto out;}
		if(++wanted[o-p->objects]>UINT_MAX-o->refs){r=EOVERFLOW;goto out;}
	}
	for(unsigned i=0;i<QCOM_QTEE_OBJECT_LIMIT;i++)p->objects[i].refs+=wanted[i];
	for(unsigned i=buffers;i<buffers+io;i++)qcom_qtee_write32((uint8_t*)buffer+12+8U*i,args[i].object);
out:
	mutex_unlock(&p->lock);
	return r;
}

int qcom_qtee_pool_sync(qcom_qtee_pool*p,void(*sync)(void*,qcom_qtee_buffer*,bool),void*data,bool device){
	int r;
	if(!p||!sync)return EINVAL;
	if((r=mutex_lock(&p->lock))!=0)return r;
	for(unsigned i=0;i<QCOM_QTEE_OBJECT_LIMIT;i++){
		ram_object*o=&p->objects[i];
		if(o->kind==RAM_IMAGE)sync(data,&o->buffer,device);
	}
	mutex_unlock(&p->lock);
	return 0;
}

int qcom_qtee_pool_async(qcom_qtee_pool*p,void*message,size_t size){
	unsigned wanted[QCOM_QTEE_OBJECT_LIMIT]={0};
	uint8_t*copy;
	size_t used,bytes;
	uint32_t version,count,id;
	ram_object*o;
	int r;
	if(!p||(!message&&size)||size>QCOM_QTEE_BUFFER_SIZE)return EINVAL;
	if(!size)return 0;
	copy=malloc(size);
	if(!copy)return ENOMEM;
	memcpy(copy,message,size);
	if((r=mutex_lock(&p->lock))!=0){free(copy);return r;}
	/* Validate the complete batch before changing any reference. */
	for(unsigned pass=0;pass<2;pass++){
		used=0;
		while(used<size){
			if(size-used<8){r=EPROTO;goto out;}
			version=qcom_qtee_read32(copy+used);
			if(!version){
				for(size_t i=used;i<size;i++)if(copy[i]){r=EPROTO;goto out;}
				break;
			}
			if(version>>16!=1||qcom_qtee_read32(copy+used+4)!=0xffff){r=ENOTSUP;goto out;}
			if(size-used<12){r=EPROTO;goto out;}
			count=qcom_qtee_read32(copy+used+8);
			if(count>(size-used-12)/4U){r=EPROTO;goto out;}
			bytes=(12U+4U*count+7U)&~(size_t)7U;
			if(bytes>size-used){r=EPROTO;goto out;}
			for(unsigned i=0;i<count;i++){
				id=qcom_qtee_read32(copy+used+12+4U*i);
				if(!id)continue;
				o=find_object(p,id);
				if(!o||!o->refs){r=EBADF;goto out;}
				if(!pass){
					if(++wanted[o-p->objects]>o->refs){r=EBADF;goto out;}
				}else{
					r=release_object(p,o);
					if(r){memcpy(message,copy,size);goto out;}
					qcom_qtee_write32(copy+used+12+4U*i,0);
				}
			}
			used+=bytes;
		}
	}
	memset(message,0,size);
	r=0;
out:
	mutex_unlock(&p->lock);
	free(copy);
	return r;
}

int qcom_qtee_pool_receive(qcom_qtee_pool*p,void*message,size_t size,bool callback){
	uint8_t*m=message;
	uint32_t counts;
	size_t offset=0;
	int r;
	if(!p||!message||size>QCOM_QTEE_BUFFER_SIZE)return EINVAL;
	if(callback){
		if((r=qcom_qtee_callback_validate(message,size,&counts))!=0)return r;
		unsigned buffers=(counts&15U)+((counts>>4)&15U);
		unsigned objects=((counts>>8)&15U)+((counts>>12)&15U);
		offset=(16U+8U*(buffers+objects)+7U)&~(size_t)7U;
		for(unsigned i=0;i<buffers;i++){
			size_t length=qcom_qtee_read32(m+20+8U*i);
			if(qcom_qtee_read32(m+16+8U*i)!=offset||length>size-offset)return EPROTO;
			length=(length+7U)&~(size_t)7U;
			if(length>size-offset)return EPROTO;
			offset+=length;
		}
	}
	return qcom_qtee_pool_async(p,m+offset,size-offset);
}
