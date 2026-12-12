/* SPDX-License-Identifier: GPL-2.0-only */
#define TAG "qcom-keymint"
#include"keymint.h"
#include<kernel/core/cmdline.h>
#include<kernel/core/log.h>
#include<kernel/crypt/crypto.h>
#include<errno.h>
#include<stdlib.h>
#include<string.h>

typedef struct cbor{
	uint8_t*data;
	size_t size,at;
}cbor;

static int put(cbor*c,unsigned type,uint64_t value){
	unsigned n=value<24?0:value<=UINT8_MAX?1:value<=UINT16_MAX?2:value<=UINT32_MAX?4:8;
	if(c->at>c->size||c->size-c->at<1U+n)return EMSGSIZE;
	c->data[c->at++]=(type<<5)|(n?(n==1?24:n==2?25:n==4?26:27):value);
	for(unsigned i=n;i;i--)c->data[c->at++]=value>>((i-1U)*8U);
	return 0;
}

static int pair(cbor*c,uint32_t tag,uint64_t value){
	int r=put(c,0,tag);
	return r?:put(c,0,value);
}

static int bytes(cbor*c,uint32_t tag,const void*data,size_t size){
	/* The client widens byte-tag labels from signed 32-bit enums. */
	int r=put(c,tag>INT32_MAX?1:0,tag>INT32_MAX?~tag:tag);
	if(!r)r=put(c,2,size);
	if(r)return r;
	if(size>c->size-c->at)return EMSGSIZE;
	memcpy(c->data+c->at,data,size);
	c->at+=size;
	return 0;
}

/* One byte string that is the concatenation of two buffers: the CE
 * APPLICATION_ID = secdiscardable_hash(64) || disk_key secret. */
static int bytes2(cbor*c,uint32_t tag,const void*d1,size_t s1,const void*d2,size_t s2){
	int r=put(c,tag>INT32_MAX?1:0,tag>INT32_MAX?~tag:tag);
	if(!r)r=put(c,2,s1+s2);
	if(r)return r;
	if(s1+s2>c->size-c->at)return EMSGSIZE;
	memcpy(c->data+c->at,d1,s1);c->at+=s1;
	if(s2){memcpy(c->data+c->at,d2,s2);c->at+=s2;}
	return 0;
}

int qcom_keymint_encode(uint32_t command,const qcom_keymint_input*input,
	void*buffer,size_t capacity,size_t*used){
	cbor c={.data=buffer,.size=capacity,.at=4};
	int r;
	if(used)*used=0;
	if(!input||!buffer||!used||capacity<4)return EINVAL;
	if(command!=QCOM_KEYMINT_CONFIGURE&&command!=QCOM_KEYMINT_CHARACTERISTICS)return EPERM;
	if(capacity>QCOM_KEYMINT_LIMIT)c.size=QCOM_KEYMINT_LIMIT;
	qcom_qtee_write32(buffer,command);
	if(command==QCOM_KEYMINT_CONFIGURE){
		if(!input->os_version||!input->os_patch||!input->vendor_patch)return EINVAL;
		r=put(&c,5,4);
		if(!r)r=pair(&c,22,3);
		if(!r)r=pair(&c,0x300002c1,input->os_version);
		if(!r)r=pair(&c,0x300002c2,input->os_patch);
		if(!r)r=pair(&c,0x300002ce,input->vendor_patch);
	}else{
		if(!input->blob_size||input->blob_size>sizeof(input->blob))return EINVAL;
		/* no_appid keys (SP protector) carry no APPLICATION_ID; sending tag 29
		 * makes getKeyCharacteristics reject the blob (-33). */
		r=put(&c,5,input->no_appid?1:2);
		if(!r)r=bytes(&c,23,input->blob,input->blob_size);
		if(!r&&!input->no_appid)r=bytes2(&c,29,input->appid,sizeof(input->appid),input->secret,input->secret_len);
	}
	if(!r)*used=c.at;
	return r;
}

int qcom_keymint_status(const void*buffer,size_t size,int32_t*status){
	const uint8_t*p=buffer;
	if(!p||!status||size<8||size>QCOM_KEYMINT_LIMIT)return EPROTO;
	/* The KeyMint TA frames its reply as [status:4][body_len:4][body]; some TA
	 * builds (warsaw keymaster64) return the full output buffer rather than
	 * trimming it to the payload, so body_len is authoritative and may be < size-8. */
	if(qcom_qtee_read32(p+4)>size-8U)return EPROTO;
	*status=(int32_t)qcom_qtee_read32(p);
	return 0;
}

int qcom_keymint_encode_operation(uint32_t command,const qcom_keymint_input*input,uint64_t handle,void*buffer,size_t capacity,size_t*used){
	cbor c={.data=buffer,.size=MIN(capacity,QCOM_KEYMINT_LIMIT),.at=4};
	int r;
	if(used)*used=0;
	if(command!=QCOM_KEYMINT_BEGIN&&command!=QCOM_KEYMINT_UPDATE&&
		command!=QCOM_KEYMINT_FINISH&&command!=QCOM_KEYMINT_ABORT)return EPERM;
	if(!input||!buffer||!used||capacity<4||!input->decrypt)return EINVAL;
	if(command==QCOM_KEYMINT_BEGIN||command==QCOM_KEYMINT_UPDATE){
		if(!QCOM_KEYMINT_ENCRYPTED_VALID(input->encrypted_size))return EINVAL;
	}
	if(command==QCOM_KEYMINT_BEGIN){
		if(handle||!input->blob_size||input->blob_size>sizeof(input->blob))return EINVAL;
		r=put(&c,5,8);
		if(!r)r=pair(&c,22,6);
		if(!r)r=pair(&c,0x20000001,1);
		if(!r)r=pair(&c,0x20000004,32);
		if(!r)r=pair(&c,0x20000006,1);
		if(!r)r=pair(&c,0x300003eb,128);
		if(!r)r=bytes(&c,0x900003e9,input->encrypted,12);
		/* no_appid keys still carry the APPLICATION_ID slot, but empty; omitting
		 * the slot entirely makes the TA reject the operation (status 6). */
		if(!r){
			if(input->no_appid)r=bytes(&c,0x90000259,input->appid,0);
			else r=bytes2(&c,0x90000259,input->appid,sizeof(input->appid),input->secret,input->secret_len);
		}
		if(!r)r=bytes(&c,23,input->blob,input->blob_size);
	}else{
		if(!handle)return EINVAL;
		r=put(&c,5,command==QCOM_KEYMINT_ABORT?1:command==QCOM_KEYMINT_UPDATE?3:2);
		if(!r)r=pair(&c,34,handle);
		if(!r&&command!=QCOM_KEYMINT_ABORT)r=pair(&c,22,0);
		if(!r&&command==QCOM_KEYMINT_UPDATE)
			r=bytes(&c,35,input->encrypted+12,input->encrypted_size-12U);
	}
	if(!r){qcom_qtee_write32(buffer,command);*used=c.at;}
	return r;
}

static int head(cbor*c,unsigned*type,uint64_t*value){
	unsigned ai,n;
	if(c->at>=c->size)return EPROTO;
	*type=c->data[c->at]>>5;
	ai=c->data[c->at++]&31U;
	if(ai<24){*value=ai;return 0;}
	if(ai>27)return EPROTO;
	n=1U<<(ai-24U);
	if(n>c->size-c->at)return EPROTO;
	*value=0;
	for(unsigned i=0;i<n;i++)*value=(*value<<8)|c->data[c->at++];
	if(*value<(n==1?24ULL:1ULL<<((n/2U)*8U)))return EPROTO;
	return 0;
}

static int expect(cbor*c,unsigned want,uint64_t*value){
	unsigned type;
	int r=head(c,&type,value);
	return r?:type!=want?EPROTO:0;
}

static int read_bytes(cbor*c,const uint8_t**data,size_t*size){
	uint64_t n;
	int r=expect(c,2,&n);
	if(r||n>c->size-c->at)return EPROTO;
	*data=c->data+c->at,*size=n;
	c->at+=n;
	return 0;
}

static int value(cbor*c){
	unsigned type;
	uint64_t n,v;
	int r=head(c,&type,&n);
	if(r)return r;
	if(type==0||type==1||(type==7&&(n==20||n==21)))return 0;
	if(type==2){
		if(n>c->size-c->at)return EPROTO;
		c->at+=n;
		return 0;
	}
	if(type!=4||n>32)return EPROTO;
	for(uint64_t i=0;i<n;i++)if(expect(c,0,&v))return EPROTO;
	return 0;
}

static int policy_value(cbor c,unsigned level,uint32_t tag,unsigned*required){
	uint64_t v,count;
	unsigned bit=0,need=0,seen=0;
	if(!level)return tag==0x600002bdU?expect(&c,0,&v):EPERM;
	switch(tag){
		case 0x20000001:bit=1,need=1U<<1;break;
		case 0x20000004:bit=8,need=1;break;
		case 0x20000006:bit=16,need=1;break;
		case 0x10000002:bit=2,need=32;break;
		case 0x30000003:bit=4,need=256;break;
		case 0x30000008:
			/* MIN_MAC_LENGTH: 128 for the FBE KeyStorage key, 96 for the imported
			 * synthetic_password protector key. Both are valid AES-GCM keys. */
			return expect(&c,0,&v)||(v!=96&&v!=128)?EPERM:(*required|=32,0);
		case 0x700001f7:bit=64;break;
		case 0x7000012f:bit=128;break;
		case 0x100002be:
			/* ORIGIN: GENERATED(0) for FBE keys, IMPORTED(2) for the software-derived
			 * synthetic_password protector keystore imports. */
			return expect(&c,0,&v)||(v!=0&&v!=2)?EPERM:0;
		case 0x300002c1:case 0x300002c2:case 0x300002ce:case 0x300002cf:
			return expect(&c,0,&v)||v>UINT32_MAX?EPERM:0;
		default:return EPERM;
	}
	if((tag>>28)==2){
		if(expect(&c,4,&count)||!count||count>2)return EPERM;
		for(uint64_t i=0;i<count;i++){
			if(expect(&c,0,&v))return EPERM;
			if(tag==0x20000001){
				if(v>1)return EPERM;
			}else{
				if(v!=(tag==0x20000004?32U:1U))return EPERM;
				v=0;
			}
			if(seen&(1U<<v))return EPERM;
			seen|=1U<<v;
		}
		if(!(seen&need))return EPERM;
	}else if((tag>>28)==7){
		if(expect(&c,7,&v)||v!=21)return EPERM;
	}else if(expect(&c,0,&v)||v!=need)return EPERM;
	*required|=bit;
	return 0;
}

int qcom_keymint_parse_policy(const void*blob,size_t size,qcom_keymint_policy*policy){
	cbor c={.data=(void*)blob,.size=size},chars;
	const uint8_t*p;
	size_t n;
	uint64_t v,level,count,tag;
	bool seen[2]={false,false};
	unsigned required=0;
	if(!blob||!policy||!size||size>QCOM_KEYMINT_LIMIT)return EINVAL;
	memset(policy,0,sizeof(*policy));
	policy->decrypt_allowed=true;
	if(expect(&c,4,&v)||v!=5||expect(&c,0,&v)||v!=0x4b4d4b44U||
		expect(&c,0,&v)||v!=0x500000001ULL||expect(&c,0,&v)||read_bytes(&c,&p,&n))return EPROTO;
	chars=(cbor){.data=(void*)p,.size=n};
	if(expect(&chars,5,&v)||v!=2)return EPROTO;
	for(unsigned i=0;i<2;i++){
		if(expect(&chars,0,&level)||level>1||seen[level]||
			expect(&chars,5,&count)||count>QCOM_KEYMINT_TAG_LIMIT)return EPROTO;
		seen[level]=true;
		for(unsigned j=0;j<count;j++){
			if(expect(&chars,0,&tag)||tag>UINT32_MAX)return EPROTO;
			for(unsigned k=0;k<j;k++)if(policy->tags[level][k]==tag)return EPROTO;
			policy->tags[level][j]=tag;
			for(unsigned k=0;k<policy->count[1U-level];k++)
				if(policy->tags[1U-level][k]==tag)return EPROTO;
			if(policy_value(chars,level,tag,&required))policy->decrypt_allowed=false;
			if(value(&chars))return EPROTO;
		}
		policy->count[level]=count;
	}
	if(chars.at!=chars.size||expect(&c,4,&v)||v!=4)return EPROTO;
	for(unsigned i=0;i<4;i++)if(read_bytes(&c,&p,&n)||
		(i==0&&n)||(i==1&&n!=12)||(i==2&&n!=32)||(i==3&&n!=16))return EPROTO;
	policy->decrypt_allowed&=required==255;
	return c.at==c.size?0:EPROTO;
}

static const char*phase(uint32_t command){
	switch(command){
		case QCOM_KEYMINT_CONFIGURE:return "keymint-configure";
		case QCOM_KEYMINT_CHARACTERISTICS:return "keymint-characteristics";
		case QCOM_KEYMINT_BEGIN:return "keymint-begin";
		case QCOM_KEYMINT_UPDATE:return "keymint-update";
		case QCOM_KEYMINT_FINISH:return "keymint-finish";
		case QCOM_KEYMINT_ABORT:return "keymint-abort";
		case QCOM_KEYMINT_CONVERT:return "keymint-convert";
		default:return "keymint-abort";
	}
}

static void scrub(qcom_qtee_session*s,qcom_qtee_buffer*buffer){
	if(!buffer->data)return;
	crypto_memzero(buffer->data,buffer->size);
	if(s->ops&&s->ops->publish_clear)s->ops->publish_clear(s->data,buffer);
}

static int send_request(qcom_qtee_session*s,uint32_t hal,uint32_t command,void*request,size_t used,void*response,size_t*body_size){
	qcom_qtee_arg args[2]={{.data=request,.size=used},{.data=response,.size=QCOM_KEYMINT_LIMIT}};
	int32_t object=QCOM_QTEE_UNAVAILABLE,status=INT32_MIN;
	int r;
	*body_size=0;
	crypto_memzero(response,QCOM_KEYMINT_LIMIT);
	s->phase=phase(command);
	log_debug("sendCmd id=%#x request_bytes=%zu",command,used);
	r=qcom_qtee_invoke(s,hal,0,args,0x11,&object);
	if(s->stopped)r=EROFS;
	if(!r&&s->poisoned)r=ECANCELED;
	if(!r&&object)r=EREMOTEIO;
	if(!r)r=qcom_keymint_status(response,args[1].size,&status);
	if(!r&&(s->stopped||s->poisoned))r=ECANCELED;
	log_debug("sendCmd id=%#x transport_r=%d object_result=%d status=%d status_valid=%u",command,r,object,status,status!=INT32_MIN);
	if(!r)*body_size=qcom_qtee_read32((uint8_t*)response+4);
	if(!r&&status)r=status==-QCOM_KEYMINT_REQUIRES_UPGRADE?EKEYREJECTED:EREMOTEIO;
	if(s->shared_quiesced){
		scrub(s,&s->in);
		scrub(s,&s->out);
	}
	return r;
}

static int send(qcom_qtee_session*s,uint32_t hal,uint32_t command,
	const qcom_keymint_input*input){
	uint8_t request[QCOM_KEYMINT_LIMIT]={0},response[QCOM_KEYMINT_LIMIT]={0};
	size_t used=0,body_size;
	int r=qcom_keymint_encode(command,input,request,sizeof(request),&used);
	if(!r)r=send_request(s,hal,command,request,used,response,&body_size);
	crypto_memzero(request,sizeof(request));
	crypto_memzero(response,sizeof(response));
	return r;
}

static int operation_reply(uint32_t command,qcom_keymint_operation*op,size_t size,size_t consumed){
	cbor c={.data=op->response+8,.size=size};
	const uint8_t*p;
	uint64_t count,label,v;
	size_t n;
	unsigned seen=0;
	if(expect(&c,5,&count))return EPROTO;
	if(command==QCOM_KEYMINT_BEGIN){
		if(count!=1||expect(&c,0,&label)||label!=34||expect(&c,0,&v)||!v||c.at!=c.size)return EPROTO;
		op->handle=v;
		return 0;
	}
	if(count>(command==QCOM_KEYMINT_UPDATE?2U:1U))return EPROTO;
	for(uint64_t i=0;i<count;i++){
		if(expect(&c,0,&label))return EPROTO;
		if(label==36){
			if((seen&1)||read_bytes(&c,&p,&n)||n>sizeof(op->plaintext))return EPROTO;
			if(command==QCOM_KEYMINT_FINISH&&n)return EPROTO;
			if(command==QCOM_KEYMINT_UPDATE){memcpy(op->plaintext,p,n);op->plaintext_size=n;}
			seen|=1;
		}else if(label==37&&command==QCOM_KEYMINT_UPDATE){
			if((seen&2)||expect(&c,0,&v)||v!=consumed)return EPROTO;
			seen|=2;
		}else return EPROTO;
	}
	if(c.at!=c.size||(command==QCOM_KEYMINT_UPDATE&&!(seen&2)))return EPROTO;
	return 0;
}

/*
 * Each 0x311d storage-key conversion touches the reviewed RPMB exception, so by
 * default only one is permitted per boot (metadata). Reading FBE DE/CE keys
 * needs one conversion per role; an operator opts in with
 * qcom_qtee.fbe_conversions=N (metadata + the roles to unlock), default 1.
 */
static uint32_t boot_conversions_used;
static uint32_t conversion_budget=1;
REGISTER_CMDLINE(qcom_qtee_fbe_conversions){
	.key="qcom_qtee.fbe_conversions=",.type=cmd_cb_unsigned,
	.target.uint32=&conversion_budget,.val_len=sizeof(conversion_budget),
	.min.uint32=1,.max.uint32=4,
};

bool qcom_keymint_conversion_available(qcom_qtee_session*s){
	return s&&s->ops&&__atomic_load_n(&boot_conversions_used,__ATOMIC_ACQUIRE)<conversion_budget;
}

/* Convert op->plaintext (a storage key) to the ephemeral wrapped key. Returns a
 * pointer into op->response. Consumes one unit of the per-boot conversion budget
 * and (if set) records conversion_attempted. */
static int convert_op(qcom_qtee_session*s,uint32_t hal,const qcom_keymint_input*input,
	qcom_keymint_operation*op,const uint8_t**wrapped,size_t*wrapped_len){
	cbor c={.data=op->request,.size=sizeof(op->request),.at=4};
	const uint8_t*p;
	uint64_t count,label;
	size_t size,n;
	int r;
	crypto_memzero(op->request,sizeof(op->request));
	qcom_qtee_write32(op->request,QCOM_KEYMINT_CONVERT);
	r=put(&c,5,1);
	if(!r)r=bytes(&c,23,op->plaintext,op->plaintext_size);
	crypto_memzero(op->plaintext,sizeof(op->plaintext));
	op->plaintext_size=0;
	if(!r){
		/* Reserve one unit of the boot conversion budget, rolling back if none left. */
		if(__atomic_fetch_add(&boot_conversions_used,1,__ATOMIC_ACQ_REL)>=conversion_budget){
			__atomic_fetch_sub(&boot_conversions_used,1,__ATOMIC_ACQ_REL);
			r=EALREADY;
		}
	}
	if(!r){
		if(input&&input->conversion_attempted)*input->conversion_attempted=true;
		r=send_request(s,hal,QCOM_KEYMINT_CONVERT,op->request,c.at,op->response,&size);
	}
	crypto_memzero(op->request,sizeof(op->request));
	if(r)return r;
	c=(cbor){.data=op->response+8,.size=size};
	if(expect(&c,5,&count)||count!=1||expect(&c,0,&label)||label!=36||
		read_bytes(&c,&p,&n)||n!=QCOM_KEYMINT_EPHEMERAL_SIZE||c.at!=c.size)return EPROTO;
	*wrapped=p;*wrapped_len=n;
	return 0;
}

static int convert_probe(qcom_qtee_session*s,uint32_t hal,const qcom_keymint_input*input,qcom_keymint_operation*op){
	const uint8_t*p;
	size_t n;
	int r=convert_op(s,hal,input,op,&p,&n);
	if(r)return r;
	/* The FBE callback needs the still-open HAL to unwrap further containers. */
	if(input->fbe)return input->fbe(s,hal,input->metadata_data,p,n);
	return input->metadata(input->metadata_data,p,n);
}

static bool metadata_session(const qcom_qtee_session*s,const qcom_keymint_input*input){
	return s&&s->ops&&s->refuse_listeners&&!s->pool&&!s->stopped&&!s->poisoned&&
		input&&(input->metadata||input->fbe)&&input->decrypt&&input->convert&&QCOM_KEYMINT_ENCRYPTED_VALID(input->encrypted_size);
}

int qcom_keymint_session_enter(qcom_qtee_session*s){
	if(!s||!s->ops)return EINVAL;
	return __atomic_exchange_n(&s->keymint_busy,true,__ATOMIC_ACQUIRE)?EBUSY:0;
}

void qcom_keymint_session_leave(qcom_qtee_session*s){
	__atomic_store_n(&s->keymint_busy,false,__ATOMIC_RELEASE);
}

static int keymint_unwrap(qcom_qtee_session*s,uint32_t hal,const qcom_keymint_input*input,qcom_keymint_operation*op){
	static const uint32_t commands[]={QCOM_KEYMINT_BEGIN,QCOM_KEYMINT_UPDATE,QCOM_KEYMINT_FINISH};
	qcom_keymint_policy policy={0};
	uint64_t handle;
	size_t used,body_size;
	int r=EINVAL;
	if(!op)return EINVAL;
	crypto_memzero(op,sizeof(*op));
	if(!hal||!metadata_session(s,input))goto out;
	if(!qcom_keymint_conversion_available(s)){r=EALREADY;goto out;}
	r=qcom_keymint_parse_policy(input->blob,input->blob_size,&policy);
	if(r)goto out;
	if(!policy.decrypt_allowed){r=EPERM;goto out;}
	for(unsigned i=0;i<ARRAY_SIZE(commands);i++){
		uint32_t command=commands[i];
		crypto_memzero(op->request,sizeof(op->request));
		r=qcom_keymint_encode_operation(command,input,op->handle,op->request,sizeof(op->request),&used);
		if(!r)r=send_request(s,hal,command,op->request,used,op->response,&body_size);
		if(!r)r=operation_reply(command,op,body_size,input->encrypted_size-12U);
		crypto_memzero(op->response,sizeof(op->response));
		if(r)break;
	}
	/* Retain the BEGIN handle only for cleanup through conversion. */
	handle=op->handle;
	op->handle=0;
	if(!r&&op->plaintext_size!=input->encrypted_size-QCOM_KEYMINT_GCM_OVERHEAD)r=EPROTO;
	if(!r){
		log_debug("metadata decrypt authenticated bytes=%zu; conversion probe",input->encrypted_size-QCOM_KEYMINT_GCM_OVERHEAD);
		r=convert_probe(s,hal,input,op);
	}
	if(r&&input->configure&&handle&&!s->stopped&&!s->poisoned){
		crypto_memzero(op,sizeof(*op));
		if(!qcom_keymint_encode_operation(QCOM_KEYMINT_ABORT,input,handle,op->request,sizeof(op->request),&used))
			(void)send_request(s,hal,QCOM_KEYMINT_ABORT,op->request,used,op->response,&body_size);
	}
out:
	crypto_memzero(&policy,sizeof(policy));
	crypto_memzero(op,sizeof(*op));
	return r;
}

int qcom_keymint_gate_locked(qcom_qtee_session*s,uint32_t app,const qcom_keymint_input*input){
	qcom_keymint_policy policy={0};
	qcom_keymint_operation *operation;
	uint8_t uid[4];
	qcom_qtee_arg args[2]={{.data=uid,.size=sizeof(uid)},{0}};
	int32_t result=QCOM_QTEE_UNAVAILABLE;
	uint32_t hal=0;
	int r,cleanup;
	if(!app||!metadata_session(s,input))return EINVAL;
	if(!qcom_keymint_conversion_available(s))return EALREADY;
	r=qcom_keymint_parse_policy(input->blob,input->blob_size,&policy);
	if(r)goto out;
	if(!policy.decrypt_allowed){r=EPERM;goto out;}
	qcom_qtee_write32(uid,150);
	s->phase="keymint-hal-open";
	r=qcom_qtee_invoke(s,app,0,args,0x1001,&result);
	if(s->stopped)r=EROFS;
	if(!r&&s->poisoned)r=ECANCELED;
	if(!r&&result)r=EREMOTEIO;
	if(r)goto out;
	hal=args[1].object;
	if(!hal){r=EPROTO;goto out;}
	if(input->configure){
		r=send(s,hal,QCOM_KEYMINT_CONFIGURE,input);
		if(!r)r=send(s,hal,QCOM_KEYMINT_CHARACTERISTICS,input);
	}
	if(!r&&input->decrypt){
		operation=malloc(sizeof(*operation));
		if(!operation){r=ENOMEM;goto out;}
		r=keymint_unwrap(s,hal,input,operation);
		free(operation);
	}
out:
	if(hal&&!s->poisoned&&!s->stopped){
		s->phase="keymint-hal-release";
		cleanup=qcom_qtee_invoke(s,hal,0xffff,NULL,0,&result);
		if(s->stopped)cleanup=EROFS;
		if(!cleanup&&result)cleanup=EREMOTEIO;
		if(!r)r=cleanup;
	}
	crypto_memzero(&policy,sizeof(policy));
	return r;
}

int qcom_keymint_unwrap(qcom_qtee_session*s,uint32_t hal,const qcom_keymint_input*input,qcom_keymint_operation*op){
	int r=qcom_keymint_session_enter(s);
	if(r)return r;
	r=keymint_unwrap(s,hal,input,op);
	qcom_keymint_session_leave(s);
	return r;
}

/* Unwrap another container through an already-open HAL, without re-entering the
 * session lock: for use from inside a metadata callback that still holds it. */
int qcom_keymint_unwrap_locked(qcom_qtee_session*s,uint32_t hal,const qcom_keymint_input*input,qcom_keymint_operation*op){
	return keymint_unwrap(s,hal,input,op);
}

/* BEGIN/UPDATE/FINISH an AES-GCM decrypt, leaving the plaintext in op. No
 * conversion. The caller holds the session and an open HAL. */
static int decrypt_to_plaintext(qcom_qtee_session*s,uint32_t hal,const qcom_keymint_input*input,qcom_keymint_operation*op){
	static const uint32_t commands[]={QCOM_KEYMINT_BEGIN,QCOM_KEYMINT_UPDATE,QCOM_KEYMINT_FINISH};
	size_t used,body_size;
	int r=0;
	for(unsigned i=0;i<ARRAY_SIZE(commands)&&!r;i++){
		uint32_t command=commands[i];
		crypto_memzero(op->request,sizeof(op->request));
		r=qcom_keymint_encode_operation(command,input,op->handle,op->request,sizeof(op->request),&used);
		if(!r)r=send_request(s,hal,command,op->request,used,op->response,&body_size);
		if(!r)r=operation_reply(command,op,body_size,input->encrypted_size-12U);
		crypto_memzero(op->response,sizeof(op->response));
	}
	return r;
}

static void abort_operation(qcom_qtee_session*s,uint32_t hal,const qcom_keymint_input*input,qcom_keymint_operation*op){
	size_t used,body_size;
	uint64_t handle=op->handle;
	if(!handle||s->stopped||s->poisoned)return;
	crypto_memzero(op->request,sizeof(op->request));
	if(!qcom_keymint_encode_operation(QCOM_KEYMINT_ABORT,input,handle,op->request,sizeof(op->request),&used))
		(void)send_request(s,hal,QCOM_KEYMINT_ABORT,op->request,used,op->response,&body_size);
	op->handle=0;
}

/*
 * Decrypt an AES-256-GCM blob with a keystore key and return the plaintext.
 * input->encrypted = nonce(12)||ciphertext||tag(16); input->blob = KM key blob.
 * Set input->no_appid for keys created without an APPLICATION_ID (the SP
 * protector key). Used for the synthetic-password spblob keystore layer.
 */
int qcom_keymint_gcm_decrypt(qcom_qtee_session*s,uint32_t hal,const qcom_keymint_input*input,
	uint8_t*out,size_t cap,size_t*out_len){
	qcom_keymint_policy policy={0};
	qcom_keymint_operation*op=NULL;
	int r;
	if(out_len)*out_len=0;
	if(!s||!hal||!input||!out||!out_len||!input->decrypt||
		!QCOM_KEYMINT_ENCRYPTED_VALID(input->encrypted_size))return EINVAL;
	if((r=qcom_keymint_parse_policy(input->blob,input->blob_size,&policy)))goto out;
	if(!policy.decrypt_allowed){r=EPERM;goto out;}
	/* getKeyCharacteristics primes the keyblob in the TA; begin alone fails
	 * (status 6) on these keystore keys without it. */
	if((r=send(s,hal,QCOM_KEYMINT_CHARACTERISTICS,input)))goto out;
	if(!(op=zalloc(sizeof(*op)))){r=ENOMEM;goto out;}
	r=decrypt_to_plaintext(s,hal,input,op);
	if(!r){
		if(op->plaintext_size>cap)r=EINVAL;
		else{memcpy(out,op->plaintext,op->plaintext_size);*out_len=op->plaintext_size;}
	}
	if(r)abort_operation(s,hal,input,op);
	crypto_memzero(op,sizeof(*op));
	free(op);
out:
	crypto_memzero(&policy,sizeof(policy));
	return r;
}

/*
 * Convert a software-decrypted vold storage key into the 100-byte ephemeral
 * wrapped key for blk_crypto. The CE software path decrypts encrypted_key itself
 * and still needs the TA CONVERT step the DE path gets from convert_probe.
 */
int qcom_keymint_convert_key(qcom_qtee_session*s,uint32_t hal,const uint8_t*storage_key,size_t len,
	uint8_t wrapped[100],size_t*wrapped_size){
	qcom_keymint_operation*op=NULL;
	const uint8_t*conv=NULL;
	size_t conv_len=0;
	int r;
	if(wrapped_size)*wrapped_size=0;
	if(!s||!hal||!storage_key||!len||len>QCOM_KEYMINT_PLAIN_MAX||!wrapped||!wrapped_size)return EINVAL;
	if(!(op=zalloc(sizeof(*op))))return ENOMEM;
	memcpy(op->plaintext,storage_key,len);
	op->plaintext_size=len;
	r=convert_op(s,hal,NULL,op,&conv,&conv_len);
	if(!r){
		if(conv_len!=QCOM_KEYMINT_EPHEMERAL_SIZE)r=EPROTO;
		else{memcpy(wrapped,conv,QCOM_KEYMINT_EPHEMERAL_SIZE);*wrapped_size=QCOM_KEYMINT_EPHEMERAL_SIZE;}
	}
	crypto_memzero(op,sizeof(*op));
	free(op);
	if(r)crypto_memzero(wrapped,100U);
	return r;
}

int qcom_keymint_gate(qcom_qtee_session*s,uint32_t app,const qcom_keymint_input*input){
	int r=qcom_keymint_session_enter(s);
	if(r)return r;
	r=qcom_keymint_gate_locked(s,app,input);
	qcom_keymint_session_leave(s);
	return r;
}
