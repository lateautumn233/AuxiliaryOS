/* SPDX-License-Identifier: GPL-2.0-only */
#define TAG "keymint-decrypt-test"
#include"../../drivers/soc/firmware/qcom-qtee/keymint.h"
#include<kernel/core/cmdline.h>
#include<kernel/tests/selftest.h>
#include<kernel/core/log.h>
#include<errno.h>
#include<stdlib.h>
#include<string.h>

#define TEST_HANDLE 0x123456789abcdef0ULL

typedef struct test_cbor{
	uint8_t data[QCOM_KEYMINT_LIMIT];
	size_t size;
}test_cbor;

enum failure{
	SUCCESS,AUTH_FAIL,PARTIAL,UPGRADE_BEGIN,
	UPGRADE_UPDATE,UPGRADE_FINISH,BAD_BEGIN,BAD_UPDATE,TRUNC_UPDATE,
	EXTRA_FINISH,SHORT_OUTPUT,WRITE_REQUEST,BAD_HANDLE,UNKNOWN_UPDATE,IO_FAIL,
	CUT_UPDATE,TRAIL_FINISH,INVALID_BLOB,
	CONVERT_UPGRADE,CONVERT_BAD,
	CONVERT_EMPTY,CONVERT_LONG,CONVERT_TRAIL,CONVERT_SHORT,
	CONVERT_BAD_REPLY,CONVERT_REPEAT_CALLBACK,CONVERT_IO_FAIL,
};

typedef struct decrypt_mock{
	qcom_qtee_session*session;
	qcom_keymint_operation*operation;
	const qcom_keymint_input*input;
	enum failure failure;
	uint32_t commands[4];
	unsigned sends,releases,replies,published;
	bool bad, quarantined, converted_private, metadata_query;
	unsigned continuations;
	int continuation_error;
}decrypt_mock;

static bool empty(const void*data,size_t size){
	const uint8_t*p=data;
	for(size_t i=0;i<size;i++)if(p[i])return false;
	return true;
}

static void number(test_cbor*w,unsigned type,uint64_t v){
	unsigned n=v<24?0:v<=UINT8_MAX?1:v<=UINT16_MAX?2:v<=UINT32_MAX?4:8;
	w->data[w->size++]=(type<<5)|(n?(n==1?24:n==2?25:n==4?26:27):v);
	for(unsigned i=n;i;i--)w->data[w->size++]=v>>((i-1U)*8U);
}

static void blob(test_cbor*w,const void*data,size_t size){
	number(w,2,size);
	memcpy(w->data+w->size,data,size);
	w->size+=size;
}

/* All keyblob and plaintext bytes in this fixture are synthetic. */
static void input(qcom_keymint_input*in,unsigned mutation){
	static const uint32_t tags[]={0x20000001,0x10000002,0x30000003,0x20000004,
		0x20000006,0x30000008,0x700001f7,0x7000012f};
	static const uint32_t extra[]={0x30000195,0x30000194,0x30000193,0x70000131,
		0x700001fd,0xa00001f6,0x30009000,0x10000002};
	static test_cbor chars,key;
	static const uint8_t zero[32]={0};
	chars=(test_cbor){0},key=(test_cbor){0};
	*in=(qcom_keymint_input){.decrypt=true,.encrypted_size=QCOM_KEYMINT_ENCRYPTED_SIZE};
	memset(in->appid,0x61,sizeof(in->appid));
	memset(in->encrypted,0x42,sizeof(in->encrypted));
	number(&chars,5,2);
	number(&chars,0,0);number(&chars,5,mutation==20||mutation==24?1:0);
	if(mutation==20||mutation==24){
		number(&chars,0,mutation==20?0x700001f7:0x30000195);
		number(&chars,mutation==20?7:0,mutation==20?21:1);
	}
	number(&chars,0,1);number(&chars,5,ARRAY_SIZE(tags)+((mutation>=9&&mutation<=16)||mutation==21?1:0));
	for(unsigned i=0;i<ARRAY_SIZE(tags);i++){
		number(&chars,0,tags[i]);
		if(i==0){
			number(&chars,4,mutation==3?1:2);
			number(&chars,0,mutation==17?1:0);
			if(mutation!=3)number(&chars,0,mutation==22?3:1);
		}else if(i==3||i==4){
			number(&chars,4,mutation==23&&i==4?0:1);
			if(mutation!=23||i!=4)number(&chars,0,i==3?(mutation==4?2:32):(mutation==5?64:1));
		}else if(i==6||i==7)number(&chars,7,mutation==(i==6?7U:8U)?20:21);
		else if(i==1&&mutation==18)blob(&chars,zero,1);
		else if(i==5&&mutation==19)number(&chars,7,21);
		else number(&chars,0,i==1?(mutation==1?1:32):i==2?(mutation==2?128:256):(mutation==6?96:128));
	}
	if(mutation>=9&&mutation<=16){number(&chars,0,extra[mutation-9]);number(&chars,0,mutation==16?32:1);}
	if(mutation==21){number(&chars,0,0x100002be);number(&chars,0,2);}
	number(&key,4,5);number(&key,0,0x4b4d4b44);number(&key,0,0x500000001ULL);
	number(&key,0,1);blob(&key,chars.data,chars.size);number(&key,4,4);
	blob(&key,zero,0);blob(&key,zero,12);blob(&key,zero,32);blob(&key,zero,16);
	memcpy(in->blob,key.data,key.size);in->blob_size=key.size;
}

static int alloc(void*data,qcom_qtee_buffer*b){
	(void)data;
	b->size=QCOM_QTEE_BUFFER_SIZE,b->data=zalloc(b->size),b->address=(uintptr_t)b->data;
	return b->data?0:ENOMEM;
}

static int release(void*data,qcom_qtee_buffer*b){
	(void)data;
	free(b->data);*b=(qcom_qtee_buffer){0};
	return 0;
}

static void publish_clear(void*data,qcom_qtee_buffer*b){
	decrypt_mock*m=data;
	if(!empty(b->data,b->size))m->bad=true;
	m->published++;
}

static void check_request(decrypt_mock*m,uint32_t command,const uint8_t*p,size_t size){
	static test_cbor expected;
	const qcom_keymint_input*in=m->input;
	static const uint8_t begin[]={0xa8,0x16,6,
		0x1a,0x20,0,0,1,1,0x1a,0x20,0,0,4,0x18,0x20,
		0x1a,0x20,0,0,6,1,0x1a,0x30,0,3,0xeb,0x18,0x80,
		0x3a,0x6f,0xff,0xfc,0x16,0x4c};
	static const uint8_t appid[]={0x3a,0x6f,0xff,0xfd,0xa6,0x58,0x40};
	static const uint8_t handle[]={0x18,0x22,0x1b,0x12,0x34,0x56,0x78,0x9a,0xbc,0xde,0xf0};
	expected=(test_cbor){0};
	if(command==QCOM_KEYMINT_CONVERT){
		static const uint8_t prefix[]={0xa1,0x17,0x58,0xfe};
		memcpy(expected.data,prefix,sizeof(prefix));expected.size=sizeof(prefix);
		memset(expected.data+expected.size,0x5a,254);expected.size+=254;
		if(!in->convert||m->sends<2||m->commands[m->sends-2]!=QCOM_KEYMINT_FINISH)m->bad=true;
		if(m->operation)m->converted_private=!m->operation->handle&&
			empty(m->operation->plaintext,sizeof(m->operation->plaintext));
	}else if(command==QCOM_KEYMINT_BEGIN){
		memcpy(expected.data,begin,sizeof(begin));expected.size=sizeof(begin);
		memcpy(expected.data+expected.size,in->encrypted,12);expected.size+=12;
		memcpy(expected.data+expected.size,appid,sizeof(appid));expected.size+=sizeof(appid);
		memcpy(expected.data+expected.size,in->appid,64);expected.size+=64;
		number(&expected,0,23);blob(&expected,in->blob,in->blob_size);
	}else{
		expected.data[expected.size++]=command==QCOM_KEYMINT_UPDATE?0xa3:0xa2;
		memcpy(expected.data+expected.size,handle,sizeof(handle));expected.size+=sizeof(handle);
		number(&expected,0,22);number(&expected,0,0);
		if(command==QCOM_KEYMINT_UPDATE){number(&expected,0,35);blob(&expected,in->encrypted+12,270);}
	}
	if(size!=expected.size+4||memcmp(p+4,expected.data,expected.size))m->bad=true;
}


static int call(void*data,const qcom_scm_desc*d,qcom_scm_res*r){
	decrypt_mock*m=data;
	uint8_t*p=m->session->in.data;
	uint32_t object=qcom_qtee_read32(p),op=qcom_qtee_read32(p+4),counts=qcom_qtee_read32(p+8);
	static test_cbor body;
	*r=(qcom_scm_res){0};
	if(d->owner!=50||d->svc!=6)m->bad=true;
	if(d->cmd==1){
		m->replies++;
		if((int32_t)qcom_qtee_read32(m->session->out.data)!=QCOM_QTEE_UNAVAILABLE)m->bad=true;
		if(m->failure==CONVERT_REPEAT_CALLBACK)r->result[0]=3;
		return 0;
	}
	if(d->cmd!=2){m->bad=true;return EIO;}
	if (m->metadata_query) {
		if (object == QCOM_QTEE_ROOT && op == 5 && counts == 0x1100) {
			qcom_qtee_write32(p + 20, 11);
			return 0;
		}
		if (object == 11 && op == 0 && counts == 0x1001) {
			if (qcom_qtee_read32(p + qcom_qtee_read32(p + 12)) != 151)
				m->bad = true;
			qcom_qtee_write32(p + 20, 12);
			return 0;
		}
		if (object == 12 && op == 0 && counts == 0x1001) {
			if (qcom_qtee_read32(p + 16) != 11 ||
			    memcmp(p + qcom_qtee_read32(p + 12), "keymaster64", 11))
				m->bad = true;
			qcom_qtee_write32(p + 20, 77);
			return 0;
		}
		if ((object == 77 || object == 12 || object == 11) && op == 0xffff && !counts) {
			m->releases++;
			return 0;
		}
	}
	if(object==77&&op==0&&counts==0x1001){
		if(qcom_qtee_read32(p+qcom_qtee_read32(p+12))!=150)m->bad=true;
		qcom_qtee_write32(p+20,9);return 0;
	}
	if(object==9&&op==0xffff&&!counts){m->releases++;return 0;}
	if(object!=9||op||counts!=0x11){m->bad=true;return EIO;}
	const uint8_t*request=p+qcom_qtee_read32(p+12);
	uint32_t command=qcom_qtee_read32(request);
	uint8_t*out=p+qcom_qtee_read32(p+20);
	if(m->sends>=ARRAY_SIZE(m->commands)){m->bad=true;return EIO;}
	m->commands[m->sends++]=command;
	if(command==QCOM_KEYMINT_BEGIN||command==QCOM_KEYMINT_UPDATE||command==QCOM_KEYMINT_FINISH||command==QCOM_KEYMINT_CONVERT)
		check_request(m,command,request,qcom_qtee_read32(p+16));
	else m->bad=true;
	if(command==QCOM_KEYMINT_CONVERT&&m->failure>=CONVERT_BAD_REPLY){
		uint8_t*cb=m->session->out.data;
		qcom_qtee_write32(cb+4,QCOM_QTEE_NS_BIT|1U);
		if(m->failure==CONVERT_IO_FAIL)return ETIMEDOUT;
		if(m->failure==CONVERT_REPEAT_CALLBACK)r->result[0]=3;
		else qcom_qtee_write32(p+20,UINT32_MAX);
		return 0;
	}
	if(command==QCOM_KEYMINT_UPDATE&&m->failure==IO_FAIL)return EIO;
	if(command==QCOM_KEYMINT_UPDATE&&m->failure==WRITE_REQUEST){
		uint8_t*cb=m->session->out.data;
		qcom_qtee_write32(cb+4,QCOM_QTEE_NS_BIT|1U);
		qcom_qtee_write32(cb+12,0x4020);
		qcom_qtee_write32(cb+16,64);qcom_qtee_write32(cb+20,16);
		qcom_qtee_write32(cb+24,80);qcom_qtee_write32(cb+28,4);
		r->result[0]=3;return 0;
	}
	int32_t status=0;
	if((command==QCOM_KEYMINT_BEGIN&&m->failure==UPGRADE_BEGIN)||
		(command==QCOM_KEYMINT_UPDATE&&m->failure==UPGRADE_UPDATE)||
		(command==QCOM_KEYMINT_FINISH&&m->failure==UPGRADE_FINISH))status=-62;
	if(command==QCOM_KEYMINT_FINISH&&m->failure==AUTH_FAIL)status=-30;
	if(command==QCOM_KEYMINT_BEGIN&&m->failure==INVALID_BLOB)status=-33;
	if(command==QCOM_KEYMINT_CONVERT&&m->failure==CONVERT_UPGRADE)status=-62;
	body=(test_cbor){0};
	if(command==QCOM_KEYMINT_BEGIN){
		number(&body,5,1);number(&body,0,34);number(&body,0,m->failure==BAD_BEGIN?0:TEST_HANDLE);
		if(m->failure==BAD_HANDLE){memset(body.data+4,0,8);body.data[11]=1;}
	}else if(command==QCOM_KEYMINT_UPDATE){
		uint8_t plain[254];
		memset(plain,0x5a,sizeof(plain));
		number(&body,5,m->failure==BAD_UPDATE?3:2);number(&body,0,36);
		blob(&body,plain,sizeof(plain)-(m->failure==SHORT_OUTPUT?1U:0U));
		if(m->failure==BAD_UPDATE){number(&body,0,36);blob(&body,plain,0);}
		number(&body,0,m->failure==UNKNOWN_UPDATE?35:37);
		number(&body,0,m->failure==PARTIAL?269:270);
	}else if(command==QCOM_KEYMINT_FINISH){
		if(m->operation){
			m->quarantined=m->operation->plaintext_size>0;
			for(size_t i=0;i<m->operation->plaintext_size;i++)
				if(m->operation->plaintext[i]!=0x5a)m->bad=true;
		}
		number(&body,5,m->failure==EXTRA_FINISH?1:0);
		if(m->failure==EXTRA_FINISH){number(&body,0,36);blob(&body,"x",1);}
		if(m->failure==TRAIL_FINISH)number(&body,0,0);
	}else if(command==QCOM_KEYMINT_CONVERT){
		static const uint8_t wrapped[100]={0x7e};
		number(&body,5,1);number(&body,0,m->failure==CONVERT_BAD?35:36);
		if(m->failure==CONVERT_LONG)number(&body,2,4096);
		else blob(&body,wrapped,m->failure==CONVERT_EMPTY?0:m->failure==CONVERT_SHORT?99:sizeof(wrapped));
		if(m->failure==CONVERT_TRAIL)number(&body,0,0);
	}
	qcom_qtee_write32(out,(uint32_t)status);
	if(command==QCOM_KEYMINT_UPDATE&&m->failure==CUT_UPDATE)body.size--;
	qcom_qtee_write32(out+4,command==QCOM_KEYMINT_UPDATE&&m->failure==TRUNC_UPDATE?UINT32_MAX:body.size);
	memcpy(out+8,body.data,body.size);qcom_qtee_write32(p+24,8+body.size);
	return 0;
}

static const qcom_qtee_ops ops={.alloc=alloc,.free=release,.call=call,.publish_clear=publish_clear};

static int metadata(void*data,const uint8_t*wrapped,size_t size){
	decrypt_mock*m=data;
	m->continuations++;
	if (size != 100 || wrapped[0] != 0x7e || !empty(wrapped + 1, 99) ||
	    (m->operation && (m->operation->handle ||
	     !empty(m->operation->plaintext, sizeof(m->operation->plaintext)) ||
	     !empty(m->operation->request, sizeof(m->operation->request)))) ||
	    m->sends != 4 || m->commands[2] != QCOM_KEYMINT_FINISH ||
	    m->commands[3] != QCOM_KEYMINT_CONVERT)
		m->bad = true;
	return m->continuation_error;
}

static int qcom_keymint_decrypt_selftest(void){
	static qcom_keymint_input in;
	static qcom_keymint_operation operation;
	static qcom_keymint_policy policy;
	static qcom_qtee_session session;
	static decrypt_mock mock;
	static uint8_t wire[QCOM_KEYMINT_LIMIT];
	unsigned passed=0,failed=0;
	size_t used;
	#define check(c,w) do{if(c)passed++;else{failed++;log_error("FAIL: %s",w);}}while(0)
	input(&in,0);
	check(!qcom_keymint_parse_policy(in.blob,in.blob_size,&policy)&&policy.decrypt_allowed,"typed AES GCM policy accepts the reviewed existing key");
	for(unsigned mutation=1;mutation<=24;mutation++){
		input(&in,mutation);
		check(qcom_keymint_parse_policy(in.blob,in.blob_size,&policy)||!policy.decrypt_allowed,
			"reject changed values, duplicates, auth, usage, velocity and unknown policy");
		mock=(decrypt_mock){.session=&session,.input=&in};
		check(!qcom_qtee_session_open(&session,&ops,&mock),"open policy mock");
		session.refuse_listeners=true;
		in.convert=true;in.metadata=metadata;in.metadata_data=&mock;
		check(qcom_keymint_gate(&session,77,&in)!=0&&!mock.sends&&!mock.bad,
			"policy rejection cannot reach BEGIN");
		check(!qcom_qtee_session_close(&session),"close policy mock");
	}
	input(&in,0);
	static const uint32_t forbidden[]={0x311d,0x3109,0x210b,0x2117,0x2116,0x2109};
	for(unsigned i=0;i<ARRAY_SIZE(forbidden);i++)
		check(qcom_keymint_encode_operation(forbidden[i],&in,0,wire,sizeof(wire),&used)==EPERM&&!used,
			"operation encoder cannot add conversion, generate, import or upgrade");
	check(!qcom_keymint_encode_operation(QCOM_KEYMINT_BEGIN,&in,0,wire,sizeof(wire),&used),"encode bounded BEGIN");
	mock=(decrypt_mock){.input=&in};
	check_request(&mock,QCOM_KEYMINT_BEGIN,wire,used);
	check(!mock.bad,"BEGIN matches the client signed NONCE and APPLICATION_ID labels within six parameters");
	for(size_t n=4;n<used;n++){
		size_t short_used=99;
		check(qcom_keymint_encode_operation(QCOM_KEYMINT_BEGIN,&in,0,wire,n,&short_used)==EMSGSIZE&&!short_used,
			"no truncated BEGIN request can be published");
	}
	check(qcom_keymint_encode_operation(QCOM_KEYMINT_UPDATE,&in,0,wire,sizeof(wire),&used)==EINVAL,
		"never invent a missing operation handle");
	in.encrypted_size--;
	mock=(decrypt_mock){.session=&session,.input=&in};
	check(!qcom_qtee_session_open(&session,&ops,&mock),"open malformed input mock");
	check(qcom_keymint_gate(&session,77,&in)==EINVAL&&!mock.sends,"reject a truncated encrypted file before any TA command");
	check(!qcom_qtee_session_close(&session),"close malformed input mock");
	unsigned vector=0;
	char selected[16];
	if(cmdline_get_value(selected,sizeof(selected),"keymint_test_vector")){
		char*end=NULL;
		unsigned long n=strtoul(selected,&end,10);
		if(!n||n>27||*end)return EINVAL;
		vector=n;
	}
	static const unsigned metadata_cases[]={SUCCESS,SUCCESS,AUTH_FAIL,PARTIAL,UPGRADE_BEGIN,UPGRADE_UPDATE,
		UPGRADE_FINISH,BAD_BEGIN,BAD_UPDATE,TRUNC_UPDATE,EXTRA_FINISH,TRAIL_FINISH,SHORT_OUTPUT,
		BAD_HANDLE,UNKNOWN_UPDATE,CUT_UPDATE,INVALID_BLOB,CONVERT_UPGRADE,CONVERT_BAD,
		CONVERT_EMPTY,CONVERT_LONG,CONVERT_TRAIL,CONVERT_SHORT};
	for(unsigned i=0;i<ARRAY_SIZE(metadata_cases);i++){
		if(vector!=i+1)continue;
		bool fail=i==1;
		input(&in,0);in.convert=true;in.metadata=metadata;in.metadata_data=&mock;
		mock=(decrypt_mock){.session=&session,.input=&in,.operation=&operation,
			.failure=metadata_cases[i],.continuation_error=fail?EIO:0};
		check(!qcom_qtee_session_open(&session,&ops,&mock),"open private metadata continuation mock");
		session.refuse_listeners=true;
		int r=qcom_keymint_unwrap(&session,9,&in,&operation);
		check((r!=0)==(metadata_cases[i]!=SUCCESS||fail)&&!mock.bad&&empty(&operation,sizeof(operation)),
			"metadata continuation receives exactly 100 bytes only after authenticated conversion and wipes all scratch");
		check(mock.continuations==(metadata_cases[i]==SUCCESS?1U:0U),"no continuation for malformed output or failed GCM");
		if(metadata_cases[i]==SUCCESS)check(mock.sends==4&&mock.commands[3]==QCOM_KEYMINT_CONVERT,
			"metadata continuation has no extra KeyMint call or retry");
		if(metadata_cases[i]==SUCCESS||metadata_cases[i]==AUTH_FAIL)
			check(mock.quarantined&&(metadata_cases[i]==AUTH_FAIL?mock.sends==3:mock.converted_private),
				"quarantine plaintext until FINISH authenticates and wipe it before CONVERT");
		check(!qcom_qtee_session_close(&session),"close metadata continuation mock");
	}
	static const enum failure shared_failures[]={CONVERT_BAD_REPLY,CONVERT_REPEAT_CALLBACK,CONVERT_IO_FAIL};
	for(unsigned i=0;i<ARRAY_SIZE(shared_failures);i++){
		if(vector!=ARRAY_SIZE(metadata_cases)+1+i)continue;
		input(&in,0);in.convert=true;in.metadata=metadata;in.metadata_data=&mock;
		mock=(decrypt_mock){.session=&session,.input=&in,.operation=&operation,.failure=shared_failures[i]};
		check(!qcom_qtee_session_open(&session,&ops,&mock),"open CONVERT DMA failure mock");
		session.refuse_listeners=true;
		int r=qcom_keymint_unwrap(&session,9,&in,&operation);
		check(r&&session.poisoned&&mock.sends==4&&!mock.continuations&&!mock.bad&&
			mock.replies==(shared_failures[i]==CONVERT_REPEAT_CALLBACK?1U:0U)&&
			qcom_qtee_session_close(&session)==EBUSY,"failed CONVERT stops without retry or dispatch");
		check(mock.published==(shared_failures[i]==CONVERT_BAD_REPLY?8U:6U),
			"publish shared clears only after a terminal firmware reply");
		if(shared_failures[i]==CONVERT_BAD_REPLY)
			check(empty(session.in.data,session.in.size)&&empty(session.out.data,session.out.size),
				"malformed terminal reply still permits clearing shared buffers");
		check(empty(&operation,sizeof(operation)),"ambiguous ownership does not retain private plaintext");
		session.poisoned=false;
		check(!qcom_qtee_session_close(&session),"close fake retained CONVERT buffers");
	}
	input(&in,0);in.convert=true;in.metadata=metadata;in.metadata_data=&mock;
	mock=(decrypt_mock){.session=&session,.input=&in,.operation=&operation,.failure=CONVERT_REPEAT_CALLBACK};
	check(!qcom_qtee_session_open(&session,&ops,&mock),"open metadata mock without listener refusal");
	check(qcom_keymint_unwrap(&session,9,&in,&operation)==EINVAL&&!mock.sends&&!mock.replies&&
		empty(&operation,sizeof(operation)),"direct unwrap requires listener refusal before sending any KeyMint command");
	session.poisoned=false;
	check(!qcom_qtee_session_close(&session),"close metadata mock without listener refusal");
	in.metadata=NULL;
	mock=(decrypt_mock){.session=&session,.input=&in};
	check(!qcom_qtee_session_open(&session,&ops,&mock),"open disabled diagnostic session");
	session.refuse_listeners=true;
	check(qcom_keymint_gate(&session,77,&in)==EINVAL&&!mock.sends&&!mock.releases,
		"non-metadata gate cannot issue KeyMint configure or characteristics");
	check(!qcom_qtee_session_close(&session),"close disabled diagnostic session");
	static const enum failure query_cases[] = { SUCCESS, PARTIAL, WRITE_REQUEST };

	for (unsigned int i = 0; i < ARRAY_SIZE(query_cases); i++) {
		int r;

		if(query_cases[i]==SUCCESS?vector!=27:vector!=0)continue;
		input(&in, 0);
		in.convert = true;
		in.metadata = metadata;
		in.metadata_data = &mock;
		mock = (decrypt_mock){
			.session = &session, .input = &in, .metadata_query = true,
			.failure = query_cases[i],
		};
		check(!qcom_qtee_session_open(&session, &ops, &mock), "open metadata query mock");
		r = qcom_qtee_metadata_query(&session, &in);
		check(!mock.bad && mock.commands[0] == QCOM_KEYMINT_BEGIN &&
		      mock.commands[1] == QCOM_KEYMINT_UPDATE,
		      "metadata query skips RPMB listener registration and KeyMint configure");
		if (query_cases[i] == SUCCESS)
			check(!r && mock.sends == 4 && mock.continuations == 1 &&
			      mock.releases == 4,
			      "authenticated conversion reaches exactly one continuation");
		else
			check(r && !mock.continuations && mock.sends == 2,
			      "failed UPDATE cannot issue FINISH, CONVERT, or ABORT");
		if (query_cases[i] == WRITE_REQUEST)
			check(r == EROFS && session.stopped && mock.replies == 1 && !mock.releases,
			      "listener refusal stops all later invocations");
		check(!qcom_qtee_session_close(&session), "close metadata query mock");
	}
	if(vector)log_info("KeyMint vector %u/27: %u passed, %u failed",vector,passed,failed);
	input(&in,0);in.convert=true;in.decrypt=false;
	mock=(decrypt_mock){.session=&session,.input=&in};
	check(!qcom_qtee_session_open(&session,&ops,&mock),"open invalid conversion mode mock");
	check(qcom_keymint_gate(&session,77,&in)==EINVAL&&!mock.sends,"conversion cannot bypass the authenticated decrypt mode");
	check(!qcom_qtee_session_close(&session),"close invalid conversion mode mock");
	log_info("=== Qualcomm KeyMint decrypt self test: %u passed, %u failed ===",passed,failed);
	#undef check
	return failed?EIO:0;
}

REGISTER_DRIVER_SELFTEST(qcom_keymint_decrypt,"qcom-keymint-decrypt","Qualcomm existing-key decrypt gate",qcom_keymint_decrypt_selftest,SELFTEST_DEFAULT);
