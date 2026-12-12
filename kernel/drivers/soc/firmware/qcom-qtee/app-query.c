/* SPDX-License-Identifier: GPL-2.0-only */
#define TAG "qcom-qtee"
#include"keymint.h"
#include<kernel/core/log.h>
#include<errno.h>
#include<string.h>

static int invoke(qcom_qtee_session*s,const char*phase,uint32_t object,uint32_t op,qcom_qtee_arg*args,uint32_t counts){
	int32_t result=QCOM_QTEE_UNAVAILABLE;
	int r;
	s->phase=phase;
	r=qcom_qtee_invoke(s,object,op,args,counts,&result);
	log_debug("phase=%s transport_r=%d object_valid=%u object_result=%d",phase,r,s->object_valid,result);
	if(s->stopped)return EROFS;
	return r?:result?EREMOTEIO:0;
}

static int open_service(qcom_qtee_session*s,uint32_t env,uint32_t uid,uint32_t*object,const char*phase){
	uint8_t value[4];
	qcom_qtee_arg args[2]={{.data=value,.size=sizeof(value)},{0}};
	int r;
	qcom_qtee_write32(value,uid);
	r=invoke(s,phase,env,0,args,0x1001);
	if(!r){*object=args[1].object;if(!*object)r=EPROTO;}
	return r;
}

static int app_query(qcom_qtee_session*s,const qcom_keymint_input*input,
	qcom_ce_action action,void*data)
{
	static const char name[] = "keymaster64";
	static const char *const phases[] = {
		"app-release", "app-client-release", "env-release",
	};
	qcom_qtee_arg args[2] = { 0 };
	uint32_t app = 0, client = 0, env = 0;
	uint32_t objects[ARRAY_SIZE(phases)];
	int r, cleanup;

	r = qcom_keymint_session_enter(s);
	if (r)
		return r;
	if (s->pool || s->stopped || s->poisoned ||
	    (!action && (!input || (!input->metadata && !input->fbe) || !input->decrypt || !input->convert))) {
		r = EINVAL;
		goto done;
	}
	if (!qcom_keymint_conversion_available(s)) {
		r = EALREADY;
		goto done;
	}
	s->refuse_listeners = true;
	r = invoke(s, "root-register", QCOM_QTEE_ROOT, 5, args, 0x1100);
	if (r)
		goto out;
	env = args[1].object;
	if (!env) {
		r = EPROTO;
		goto out;
	}
	r = open_service(s, env, 151, &client, "app-client-open");
	if (r)
		goto out;
	memset(args, 0, sizeof(args));
	args[0].data = (void *)name;
	args[0].size = sizeof(name) - 1U;
	r = invoke(s, "get-app-object", client, 0, args, 0x1001);
	if (r)
		goto out;
	app = args[1].object;
	if(!app){r=EPROTO;goto out;}
	if(action){
		uint32_t hal=0;
		r=open_service(s,app,150,&hal,"keymint-hal-open");
		if(!r)r=action(s,hal,data);
		if(hal&&!s->poisoned&&!s->stopped){
			cleanup=invoke(s,"keymint-hal-release",hal,0xffff,NULL,0);
			if(!r)r=cleanup;
		}
	}else r=qcom_keymint_gate_locked(s,app,input);
out:
	objects[0] = app;
	objects[1] = client;
	objects[2] = env;
	for (unsigned int i = 0; i < ARRAY_SIZE(objects) && !s->poisoned && !s->stopped; i++) {
		if (!objects[i])
			continue;
		cleanup = invoke(s, phases[i], objects[i], 0xffff, NULL, 0);
		if (!r)
			r = cleanup;
	}
done:
	qcom_keymint_session_leave(s);
	return r;
}

int qcom_qtee_metadata_query(qcom_qtee_session*s,const qcom_keymint_input*input){
	return app_query(s,input,NULL,NULL);
}

int qcom_qtee_ce_query(qcom_qtee_session*s,qcom_ce_action action,void*data){
	if(!action)return EINVAL;
	return app_query(s,NULL,action,data);
}
