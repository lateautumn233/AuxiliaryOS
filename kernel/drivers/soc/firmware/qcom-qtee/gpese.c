/* SPDX-License-Identifier: GPL-2.0-only */
#define TAG "qcom-gpese"
#include"gpese.h"
#include"qcom-qtee-ram.h"
#include<kernel/core/log.h>
#include<kernel/crypt/crypto.h>
#include<kernel/firmware/firmware.h>
#include<kernel/soc/qcom/mdt-loader.h>
#include<errno.h>
#include<stdio.h>
#include<stdlib.h>
#include<string.h>

/* ---- GP object protocol constants (reversed, see gpese.h / plan) ---------- */
#define GP_CGPAPPCLIENT_UID 409U
#define GP_CAPPLOADER_UID 3U        /* CAppLoader_UID (minkipc), IClientEnv::open */
#define GP_OP_LOADFROMREGION 1U     /* IAppLoader::loadFromRegion (in memobj,out ctrl) */
#define GP_OP_OPENSESSION 0U
#define GP_OP_INVOKECMD 1U
#define GP_COUNTS_OPENSESSION 0x1556U /* ib6 ob5 io5 oo1 */
#define GP_COUNTS_INVOKECMD 0x455U    /* ib5 ob5 io4 oo0 */
#define GP_CONNMETHOD_LOGIN_USER 1U

#define GP_CMD_OPEN 0x10000001U
#define GP_CMD_TRANSCEIVE 0x10000000U
#define GP_CMD_CLOSE 0x10000002U

/* reqHeader (20B) and rspHeader (24B) blob sizes. */
#define GP_REQHDR_SIZE 20U
#define GP_RSPHDR_SIZE 24U

/* TEEC->Mink converted paramTypes for TRANSCEIVE: p0 input memref(5), p1 output
 * memref(6) -> 0x65.  exParamTypes stays 0 for two distinct buffers.
 * [iteration point: confirm on device if TA rejects.] */
#define GP_PARAMTYPES_NONE 0U
#define GP_PARAMTYPES_TRANSCEIVE 0x65U
#define GP_EXPARAMTYPES 0U

/* eSE GP TA UUID 32552b22-89fe-42b4-8a45-a0c4e2db0326, wire layout. */
static const uint8_t gp_uuid[16]={
	0x22,0x2b,0x55,0x32,0xfe,0x89,0xb4,0x42,0x8a,0x45,0xa0,0xc4,0xe2,0xdb,0x03,0x26};

/* Weaver AIDs (AOSP hardware/nxp/weaver kWeaverAIDs), primary first. */
static const uint8_t weaver_aid_primary[]={0xA0,0x00,0x00,0x03,0x96,0x10,0x10};
static const uint8_t weaver_aid_alt1[]={
	0xA0,0x00,0x00,0x03,0x96,0x54,0x53,0x00,0x00,0x00,0x01,0x00,0x23,0x00,0x00,0x00};
static const uint8_t weaver_aid_alt2[]={
	0xA0,0x00,0x00,0x03,0x96,0x10,0x10,0x00,0x00,0x00,0x01,0x00,0x23,0x00,0x00,0x00};

#define APDU_MAX 272U
#define RESP_MAX 272U

static uint32_t rand32(void){
	/* cancelCode need only be unique per call; QTEE does not verify randomness. */
	static uint32_t s=0x12345678U;
	s=s*1664525U+1013904223U;
	return s&0x7FFFFFFFU;
}

static int invoke(qcom_qtee_session*s,const char*phase,uint32_t object,uint32_t op,qcom_qtee_arg*args,uint32_t counts){
	int32_t result=QCOM_QTEE_UNAVAILABLE;
	int r;
	s->phase=phase;
	r=qcom_qtee_invoke(s,object,op,args,counts,&result);
	log_info("gpese phase=%s transport_r=%d object_valid=%u object_result=%d",phase,r,s->object_valid,result);
	return r?:result?EREMOTEIO:0;
}

/* IClientEnv::open(uid) -> object (feature-open form, counts 0x1001). */
static int env_open(qcom_qtee_session*s,uint32_t env,uint32_t uid,uint32_t*object,const char*phase){
	uint8_t value[4];
	qcom_qtee_arg args[2]={{.data=value,.size=sizeof(value)},{0}};
	int r;
	qcom_qtee_write32(value,uid);
	r=invoke(s,phase,env,0,args,0x1001);
	if(!r){*object=args[1].object;if(!*object)r=EPROTO;}
	return r;
}

/* CGPAppClient.OpenSession(UUID, connMethod=1) -> session object.  The GP TA
 * calls IClientEnv::open back during OpenSession (connMethod=LOGIN_USER); it
 * resolves that through the clientEnv threaded as the trailing IO object, so we
 * pass the root env (IO[4], the extra object after the 4 null param memrefs). */
static int gp_open_session(qcom_qtee_session*s,uint32_t client,uint32_t env,uint32_t*session_obj){
	uint8_t reqhdr[GP_REQHDR_SIZE]={0},rsphdr[GP_RSPHDR_SIZE]={0};
	qcom_qtee_arg args[17]={{0}};
	int r;
	qcom_qtee_write32(reqhdr+0,rand32());               /* cancelCode */
	qcom_qtee_write32(reqhdr+4,GP_CONNMETHOD_LOGIN_USER);/* connectionMethod */
	qcom_qtee_write32(reqhdr+8,0);                       /* connectionData */
	qcom_qtee_write32(reqhdr+12,GP_PARAMTYPES_NONE);     /* paramTypes */
	qcom_qtee_write32(reqhdr+16,GP_EXPARAMTYPES);        /* exParamTypes */
	args[0]=(qcom_qtee_arg){.data=reqhdr,.size=sizeof(reqhdr)};  /* IB0 */
	args[1]=(qcom_qtee_arg){.data=(void*)gp_uuid,.size=sizeof(gp_uuid)}; /* IB1 UUID */
	/* IB2..5 (args 2..5): no params -> empty */
	args[6]=(qcom_qtee_arg){.data=rsphdr,.size=sizeof(rsphdr)};  /* OB0 rspHeader */
	/* IGPAppClient::openSession wire order (minkipc libminkteec): IB=[reqHdr,uuid,
	 * i1..i4], OB=[rspHdr,o1..o4], IO=[waitCBO, imem1..imem4], OO=[session].
	 * waitCBO is optional (no cancellation) and imem1..4 are the null param
	 * memrefs, so IO0..4 stay empty; the TA no longer autoloads because the
	 * Weaver TA was preloaded via IAppLoader::loadFromRegion before this call. */
	(void)env;
	/* OO0 (args 16): output session object. */
	r=invoke(s,"gp-open-session",client,GP_OP_OPENSESSION,args,GP_COUNTS_OPENSESSION);
	if(!r){
		*session_obj=args[16].object;
		if(!*session_obj)r=EPROTO;
	}
	log_info("gpese open-session rsphdr %02x%02x%02x%02x ret=%u origin=%u",
		rsphdr[0],rsphdr[1],rsphdr[2],rsphdr[3],
		qcom_qtee_read32(rsphdr+16),qcom_qtee_read32(rsphdr+20));
	return r;
}

/* session.InvokeCommand(cmd) with no params (OPEN/CLOSE). */
static int gp_invoke_simple(qcom_qtee_session*s,uint32_t session_obj,uint32_t cmd,const char*phase){
	uint8_t reqhdr[GP_REQHDR_SIZE]={0},rsphdr[GP_RSPHDR_SIZE]={0};
	qcom_qtee_arg args[14]={{0}};
	int r;
	qcom_qtee_write32(reqhdr+0,cmd);                 /* cmdId */
	qcom_qtee_write32(reqhdr+4,rand32());            /* cancelCode */
	qcom_qtee_write32(reqhdr+8,0xFFFFFFFFU);         /* constant -1 */
	qcom_qtee_write32(reqhdr+12,GP_PARAMTYPES_NONE); /* paramTypes */
	qcom_qtee_write32(reqhdr+16,GP_EXPARAMTYPES);    /* exParamTypes */
	args[0]=(qcom_qtee_arg){.data=reqhdr,.size=sizeof(reqhdr)}; /* IB0 */
	args[5]=(qcom_qtee_arg){.data=rsphdr,.size=sizeof(rsphdr)}; /* OB0 */
	r=invoke(s,phase,session_obj,GP_OP_INVOKECMD,args,GP_COUNTS_INVOKECMD);
	log_info("gpese %s rsphdr ret=%u origin=%u",phase,
		qcom_qtee_read32(rsphdr+16),qcom_qtee_read32(rsphdr+20));
	return r;
}

/*
 * session.InvokeCommand(TRANSCEIVE, apdu) -> response (data || SW1 SW2).
 * APDU goes in as input memref (param0), response out as output memref (param1),
 * both passed as pooled QTEE RAM objects.
 */
static int gp_transceive(
	qcom_qtee_session*s,uint32_t session_obj,
	const uint8_t*apdu,size_t apdu_len,uint8_t*resp,size_t resp_cap,size_t*resp_len
){
	uint8_t reqhdr[GP_REQHDR_SIZE]={0},rsphdr[GP_RSPHDR_SIZE]={0};
	/* IGPSession_MemoryObjectParameters: {u64 size, u64 offset, u64 sharedObjIndex}. */
	uint8_t desc0[24]={0},desc1[24]={0};
	qcom_qtee_arg args[14]={{0}};
	uint32_t in_obj=0,out_obj=0;
	size_t got;
	int r,cleanup;
	if(!apdu||!apdu_len||apdu_len>APDU_MAX||!resp||!resp_len||resp_cap<2U)return EINVAL;
	if(!s->pool)return EINVAL;
	r=qcom_qtee_ram_create_rw(s->pool,apdu,apdu_len,&in_obj);
	if(r){log_error("gpese transceive in-obj r=%d",r);return r;}
	r=qcom_qtee_ram_create_shared(s->pool,RESP_MAX,&out_obj);
	if(r){log_error("gpese transceive out-obj r=%d",r);goto release_in;}
	log_info("gpese TRACE in_obj=%#x out_obj=%#x",in_obj,out_obj);

	qcom_qtee_write32(reqhdr+0,GP_CMD_TRANSCEIVE);
	qcom_qtee_write32(reqhdr+4,rand32());
	qcom_qtee_write32(reqhdr+8,0xFFFFFFFFU);
	qcom_qtee_write32(reqhdr+12,GP_PARAMTYPES_TRANSCEIVE);
	qcom_qtee_write32(reqhdr+16,GP_EXPARAMTYPES);
	/* Per-param MemoryObjectParameters: size (used portion), offset=0,
	 * sharedObjIndex=0xFF (not applicable: no memref reuse). */
	qcom_qtee_write32(desc0+0,(uint32_t)apdu_len);  /* param0 size = APDU length */
	qcom_qtee_write32(desc0+16,0xFFU);
	qcom_qtee_write32(desc1+0,(uint32_t)RESP_MAX);  /* param1 size = response capacity */
	qcom_qtee_write32(desc1+16,0xFFU);
	args[0]=(qcom_qtee_arg){.data=reqhdr,.size=sizeof(reqhdr)}; /* IB0 reqHeader */
	args[1]=(qcom_qtee_arg){.data=desc0,.size=sizeof(desc0)};   /* IB1 i1 = param0 memobj params */
	args[2]=(qcom_qtee_arg){.data=desc1,.size=sizeof(desc1)};   /* IB2 i2 = param1 memobj params */
	args[5]=(qcom_qtee_arg){.data=rsphdr,.size=sizeof(rsphdr)}; /* OB0 rspHeader = [memrefOutSz1..4,ret,origin] */
	/* OB1..4 (args 6..9): o1..o4 inline output buffers, unused for memrefs. */
	args[10].object=in_obj;  /* IO0 imem1 = APDU input memref */
	args[11].object=out_obj; /* IO1 imem2 = response output memref */
	r=invoke(s,"gp-transceive",session_obj,GP_OP_INVOKECMD,args,GP_COUNTS_INVOKECMD);
	if(r)goto release_out;
	/* rspHeader = memrefOutSz1..4 (4x u32) then retValue, retOrigin.  param1
	 * (output memref) actual size is memrefOutSz2 at rsphdr+4. */
	got=qcom_qtee_read32(rsphdr+4);
	if(qcom_qtee_read32(rsphdr+16)){
		log_error("gpese transceive ret=%#x origin=%u",qcom_qtee_read32(rsphdr+16),
			qcom_qtee_read32(rsphdr+20));
		r=EREMOTEIO;
		goto release_out;
	}
	if(got<2U||got>RESP_MAX||got>resp_cap){r=EPROTO;goto release_out;}
	r=qcom_qtee_ram_read(s->pool,out_obj,resp,got);
	if(r){log_error("gpese transceive readback r=%d",r);goto release_out;}
	*resp_len=got;
	log_info("gpese transceive apdu_len=%zu resp_len=%zu sw=%02x%02x ret=%u origin=%u",
		apdu_len,got,got>=2?resp[got-2]:0,got>=2?resp[got-1]:0,
		qcom_qtee_read32(rsphdr+16),qcom_qtee_read32(rsphdr+20));
release_out:
	cleanup=qcom_qtee_object_release(s->pool,out_obj);
	if(!r)r=cleanup;
release_in:
	cleanup=qcom_qtee_object_release(s->pool,in_obj);
	if(!r)r=cleanup;
	return r;
}

/* Extract SW from an APDU response and strip it; returns 0 if SW==0x9000. */
static int apdu_status(const uint8_t*resp,size_t len,size_t*data_len){
	uint16_t sw;
	if(len<2U)return EPROTO;
	sw=((uint16_t)resp[len-2U]<<8)|resp[len-1U];
	if(data_len)*data_len=len-2U;
	if(sw==0x9000U)return 0;
	log_error("gpese APDU SW=%04x",sw);
	return EREMOTEIO;
}

/* MANAGE CHANNEL (open) -> logical channel number. */
static int iso_open_channel(qcom_qtee_session*s,uint32_t session_obj,uint8_t*channel){
	static const uint8_t manage[]={0x00,0x70,0x00,0x00,0x01};
	uint8_t resp[RESP_MAX];
	size_t rl=0,dl=0;
	int r=gp_transceive(s,session_obj,manage,sizeof(manage),resp,sizeof(resp),&rl);
	if(!r)r=apdu_status(resp,rl,&dl);
	if(!r){
		if(dl<1U){r=EPROTO;}
		else{*channel=resp[0];log_info("gpese logical channel=%u",*channel);}
	}
	crypto_memzero(resp,sizeof(resp));
	return r;
}

/* SELECT one AID on the given channel. */
static int iso_select_aid(qcom_qtee_session*s,uint32_t session_obj,uint8_t channel,
	const uint8_t*aid,size_t aid_len){
	uint8_t apdu[5+16],resp[RESP_MAX];
	size_t rl=0,dl=0,n=0;
	int r;
	if(aid_len>16U)return EINVAL;
	apdu[n++]=(uint8_t)(0x00U|(channel&3U)); /* CLA with channel bits */
	apdu[n++]=0xA4;apdu[n++]=0x04;apdu[n++]=0x00;
	apdu[n++]=(uint8_t)aid_len;
	memcpy(apdu+n,aid,aid_len);n+=aid_len;
	r=gp_transceive(s,session_obj,apdu,n,resp,sizeof(resp),&rl);
	if(!r)r=apdu_status(resp,rl,&dl);
	crypto_memzero(resp,sizeof(resp));
	return r;
}

static int select_weaver(qcom_qtee_session*s,uint32_t session_obj,uint8_t channel){
	int r=iso_select_aid(s,session_obj,channel,weaver_aid_primary,sizeof(weaver_aid_primary));
	if(r){
		log_info("gpese weaver primary AID failed, trying alternates");
		r=iso_select_aid(s,session_obj,channel,weaver_aid_alt1,sizeof(weaver_aid_alt1));
	}
	if(r)r=iso_select_aid(s,session_obj,channel,weaver_aid_alt2,sizeof(weaver_aid_alt2));
	return r;
}

/* Weaver Read: 80 06 00 00 <Lc=keysize+4> <slot BE4> <key[16]> 00  (CLA|=channel). */
static int weaver_read_apdu(qcom_qtee_session*s,uint32_t session_obj,uint8_t channel,
	uint32_t slot,const uint8_t key[QCOM_WEAVER_KEY_SIZE],
	uint8_t*payload,size_t cap,size_t*payload_len){
	uint8_t apdu[5+4+QCOM_WEAVER_KEY_SIZE+1],resp[RESP_MAX];
	size_t rl=0,dl=0,n=0;
	int r;
	apdu[n++]=(uint8_t)(0x80U|(channel&3U));
	apdu[n++]=0x06;apdu[n++]=0x00;apdu[n++]=0x00;
	apdu[n++]=(uint8_t)(QCOM_WEAVER_KEY_SIZE+4U); /* Lc */
	apdu[n++]=(uint8_t)(slot>>24);apdu[n++]=(uint8_t)(slot>>16);
	apdu[n++]=(uint8_t)(slot>>8);apdu[n++]=(uint8_t)slot; /* slot BE4 */
	memcpy(apdu+n,key,QCOM_WEAVER_KEY_SIZE);n+=QCOM_WEAVER_KEY_SIZE;
	apdu[n++]=0x00; /* Le */
	r=gp_transceive(s,session_obj,apdu,n,resp,sizeof(resp),&rl);
	if(!r)r=apdu_status(resp,rl,&dl);
	if(!r){
		/* Weaver Read data = [result(1)][value(16)]: result 0 = OK (value
		 * follows), nonzero = wrong key / throttle.  SP derivation uses the
		 * 16-byte value only, so strip the leading result byte. */
		if(dl<1U){r=EPROTO;}
		else if(resp[0]){log_error("gpese weaver read result=%u",resp[0]);r=EACCES;}
		else if(dl-1U==0U||dl-1U>cap){r=EPROTO;}
		else{memcpy(payload,resp+1,dl-1U);*payload_len=dl-1U;}
	}
	crypto_memzero(apdu,sizeof(apdu));
	crypto_memzero(resp,sizeof(resp));
	return r;
}

/*
 * Weaver eSE GP TA, read at runtime from the modem (NON-HLOS) firmware
 * partition's image directory as split .mdt/.bNN and reassembled into the
 * signed ELF for IAppLoader::loadFromRegion.  QCOM_FIRMWARE_PARTITION_DIR
 * resolves the modem partition label and boot slot through the firmware URL
 * layer, so nothing here hardcodes a block device or slot suffix.
 */
#define WEAVER_TA_UUID "32552B22-89FE-42B4-8A45-A0C4E2DB0326"

static uint64_t rd_le(const uint8_t*p,unsigned n){
	uint64_t v=0;
	for(unsigned i=0;i<n;i++)v|=(uint64_t)p[i]<<(8U*i);
	return v;
}

/* Reassemble the signed TA ELF; caller frees *image_out on success. */
static int load_weaver_ta(uint8_t**image_out,size_t*size_out){
	const firmware*mdt=NULL,*seg=NULL;
	uint8_t*buf=NULL;
	char name[64];
	uint64_t e_phoff,e_phentsize,e_phnum;
	size_t hdrlen,total;
	int r;
	*image_out=NULL,*size_out=0;
	snprintf(name,sizeof(name),"%s.mdt",WEAVER_TA_UUID);
	r=request_firmware_in(&mdt,QCOM_FIRMWARE_PARTITION_DIR,name,NULL);
	if(r){log_error("gpese weaver-ta mdt r=%d",r);return r;}
	if(mdt->size<64U||memcmp(mdt->data,"\177ELF",4)||mdt->data[4]!=2){r=ENOEXEC;goto out;}
	e_phoff=rd_le(mdt->data+0x20,8);
	e_phentsize=rd_le(mdt->data+0x36,2);
	e_phnum=rd_le(mdt->data+0x38,2);
	if(e_phentsize<56U||!e_phnum||e_phnum>64U||e_phoff>mdt->size){r=ENOEXEC;goto out;}
	hdrlen=(size_t)e_phoff+(size_t)e_phnum*(size_t)e_phentsize;
	if(hdrlen>mdt->size){r=ENOEXEC;goto out;}
	total=hdrlen;
	for(unsigned i=0;i<e_phnum;i++){
		const uint8_t*ph=mdt->data+e_phoff+(size_t)i*e_phentsize;
		uint64_t off=rd_le(ph+8,8),fsz=rd_le(ph+0x20,8);
		if(!fsz)continue;
		if(off>QCOM_QTEE_RAM_LIMIT||fsz>QCOM_QTEE_RAM_LIMIT||off+fsz>QCOM_QTEE_RAM_LIMIT){r=ENOEXEC;goto out;}
		if(off+fsz>total)total=off+fsz;
	}
	if(!(buf=zalloc(total))){r=ENOMEM;goto out;}
	memcpy(buf,mdt->data,hdrlen);
	for(unsigned i=0;i<e_phnum;i++){
		const uint8_t*ph=mdt->data+e_phoff+(size_t)i*e_phentsize;
		uint64_t off=rd_le(ph+8,8),fsz=rd_le(ph+0x20,8);
		if(!fsz)continue;
		snprintf(name,sizeof(name),"%s.b%02u",WEAVER_TA_UUID,i);
		r=request_firmware_in(&seg,QCOM_FIRMWARE_PARTITION_DIR,name,NULL);
		if(r){log_error("gpese weaver-ta %s r=%d",name,r);goto out;}
		if(seg->size!=fsz){r=ENOEXEC;goto out;}
		memcpy(buf+off,seg->data,seg->size);
		release_firmware(seg);seg=NULL;
	}
	*image_out=buf;*size_out=total;buf=NULL;r=0;
out:
	if(seg)release_firmware(seg);
	if(buf)free(buf);
	if(mdt)release_firmware(mdt);
	return r;
}

static int weaver_read(
	qcom_qtee_session*s,uint32_t slot,const uint8_t key[QCOM_WEAVER_KEY_SIZE],
	uint8_t*payload,size_t cap,size_t*payload_len
){
	qcom_qtee_arg env_args[2]={{0},{0}},load_args[2]={{0},{0}};
	uint32_t env=0,client=0,session_obj=0,app_loader=0,elf_mem=0,app_ctrl=0;
	uint8_t channel=0;
	int r,cleanup;
	if(!s||!s->pool||!key||!payload||!payload_len)return EINVAL;

	r=invoke(s,"gp-root-register",QCOM_QTEE_ROOT,5,env_args,0x1100);
	if(r)return r;
	env=env_args[1].object;
	if(!env)return EPROTO;

	/* Preload the Weaver TA into QTEE (IClientEnv::open(CAppLoader) ->
	 * IAppLoader::loadFromRegion(reassembled ELF memobj)).  Without this the GP
	 * OpenSession below would try to autoload the TA by UUID via an
	 * IRequestTABuffer callback that qseecomd normally serves, which we stop. */
	r=env_open(s,env,GP_CAPPLOADER_UID,&app_loader,"gp-apploader-open");
	if(r)goto rel_env;
	{
		uint8_t*ta=NULL;
		size_t ta_size=0;
		r=load_weaver_ta(&ta,&ta_size);
		if(!r){
			r=qcom_qtee_ram_create(s->pool,ta,ta_size,&elf_mem);
			free(ta);
		}
	}
	if(r){log_error("gpese weaver-ta memobj r=%d",r);goto rel_loader;}
	load_args[0].object=elf_mem;
	r=invoke(s,"gp-load-weaver",app_loader,GP_OP_LOADFROMREGION,load_args,0x1100);
	if(r)goto rel_loader;
	app_ctrl=load_args[1].object;

	r=env_open(s,env,GP_CGPAPPCLIENT_UID,&client,"gp-open-409");
	if(r)goto rel_loader;
	r=gp_open_session(s,client,env,&session_obj);
	if(r)goto rel_client;

	r=gp_invoke_simple(s,session_obj,GP_CMD_OPEN,"gp-cmd-open");
	if(r)goto rel_session;
	r=iso_open_channel(s,session_obj,&channel);
	if(r)goto gp_close;
	r=select_weaver(s,session_obj,channel);
	if(r)goto gp_close;
	r=weaver_read_apdu(s,session_obj,channel,slot,key,payload,cap,payload_len);

gp_close:
	cleanup=gp_invoke_simple(s,session_obj,GP_CMD_CLOSE,"gp-cmd-close");
	if(!r)r=cleanup;
rel_session:
	if(!s->poisoned&&!s->stopped){
		cleanup=invoke(s,"gp-session-release",session_obj,0xffff,NULL,0);
		if(!r)r=cleanup;
	}
rel_client:
	if(!s->poisoned&&!s->stopped){
		cleanup=invoke(s,"gp-client-release",client,0xffff,NULL,0);
		if(!r)r=cleanup;
	}
rel_loader:
	/* Release after the session closed: the TA stayed loaded throughout. */
	if(app_ctrl&&!s->poisoned&&!s->stopped){
		cleanup=invoke(s,"gp-appctrl-release",app_ctrl,0xffff,NULL,0);
		if(!r)r=cleanup;
	}
	if(elf_mem){
		cleanup=qcom_qtee_object_release(s->pool,elf_mem);
		if(!r)r=cleanup;
	}
	if(app_loader&&!s->poisoned&&!s->stopped){
		cleanup=invoke(s,"gp-apploader-release",app_loader,0xffff,NULL,0);
		if(!r)r=cleanup;
	}
rel_env:
	if(!s->poisoned&&!s->stopped){
		cleanup=invoke(s,"gp-env-release",env,0xffff,NULL,0);
		if(!r)r=cleanup;
	}
	return r;
}

/* GP needs RAM objects for its TA and memrefs. Keep the KeyMint session
 * pool-free outside this call and never register storage listeners. */
int qcom_gpese_weaver_read(
	qcom_qtee_session*s,uint32_t slot,const uint8_t key[QCOM_WEAVER_KEY_SIZE],
	uint8_t*payload,size_t cap,size_t*payload_len
){
	if(!s||!s->ops||s->poisoned||s->stopped)return EINVAL;
	if(s->pool)return weaver_read(s,slot,key,payload,cap,payload_len);
	if(!s->ops->ram)return ENOTSUP;
	int r=qcom_qtee_pool_create(&s->pool,s->ops->ram,s->data);
	if(r)return r;
	r=weaver_read(s,slot,key,payload,cap,payload_len);
	if(s->poisoned)return r?:EIO;
	int cleanup=qcom_qtee_pool_destroy(s->pool);
	if(cleanup){
		/* Keep the native DMA owner alive while QTEE still has references. */
		s->poisoned=true;
		log_error("retaining GP RAM objects r=%d",cleanup);
		return r?:cleanup;
	}
	s->pool=NULL;
	return r;
}
