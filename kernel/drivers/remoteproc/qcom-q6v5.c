/*
 * Copyright (C) 2026 BigfootACA <bigfoot@classfun.cn>
 * SPDX-License-Identifier: GPL-2.0-only
 *
 * Qualcomm Q6V5 interrupt and stop-state support, derived from Linux.
 */

#define TAG "qcom-q6v5"
#include<defines.h>
#include<assert.h>
#include<errno.h>
#include<limits.h>
#include<stddef.h>
#include<stdint.h>
#include<stdbool.h>
#include<string.h>
#include<libfdt.h>
#include<kernel/core/fdt.h>
#include<kernel/core/of.h>
#include<kernel/core/log.h>
#include<kernel/core/driver.h>
#include<kernel/soc/interconnect.h>
#include<kernel/core/irq.h>
#include<kernel/connections/gpio.h>
#include<kernel/remoteproc/remoteproc.h>
#include<kernel/soc/qcom/aoss.h>
#include<kernel/soc/qcom/smem.h>
#include<kernel/soc/qcom/smem-state.h>
#include"qcom-q6v5.h"

enum{
	Q6V5_IRQ_WDOG,
	Q6V5_IRQ_FATAL,
	Q6V5_IRQ_READY,
	Q6V5_IRQ_HANDOVER,
	Q6V5_IRQ_STOP_ACK,
};

#define Q6V5_CRASH_WDOG BIT(0)
#define Q6V5_CRASH_FATAL BIT(1)

static const char*const q6v5_irq_names[]={
	"wdog","fatal","ready","handover","stop-ack",
};

static int q6v5_handover_worker(void*argument){
	qcom_q6v5*q6=argument;
	int r;
	for(;;){
		do{
			r=wait_for_completion_handoff(&q6->handover_event);
		}while(r==EINTR);
		if(r)return r;
		if(__atomic_load_n(&q6->handover_stopping,__ATOMIC_ACQUIRE))break;
		dev_debug(q6->dev, "Q6 handover worker begin");
		if(q6->handover)q6->handover(q6);
		if(q6->path&&(r=icc_set_bw(q6->path,0,0))!=0)
			dev_error(q6->dev,"Q6 handover bandwidth release failed: %s",strerror(r));
		__atomic_store_n(&q6->handover_finished,true,__ATOMIC_RELEASE);
		complete_all(&q6->handover_done);
		dev_debug(q6->dev, "Q6 handover worker complete");
	}
	return 0;
}

static int q6v5_start_handover_worker(qcom_q6v5*q6){
	task*worker;
	int r;
	if(q6->handover_worker)return 0;
	__atomic_store_n(&q6->handover_stopping,false,__ATOMIC_RELEASE);
	worker=task_create_kernel_ex("q6v5-handover",q6v5_handover_worker,q6,TASK_PRIORITY_DEFAULT,false);
	if(!worker)return errno?:ENOMEM;
	q6->handover_worker=worker;
	if((r=task_start(worker))!=0){
		q6->handover_worker=NULL;
		task_free(worker);
		return r;
	}
	return 0;
}

static void q6v5_capture_crash(qcom_q6v5*q6){
	const char*message;
	size_t length=0,used;
	if(!q6->crash_reason){
		__atomic_store_n(&q6->crash_message_length,0,__ATOMIC_RELEASE);
		return;
	}
	message=qcom_smem_get(QCOM_SMEM_HOST_ANY,q6->crash_reason,&length);
	if(!message||!length){
		__atomic_store_n(&q6->crash_message_length,0,__ATOMIC_RELEASE);
		return;
	}
	used=strnlen(message,length);
	if(used>=QCOM_Q6V5_CRASH_MESSAGE_SIZE)used=QCOM_Q6V5_CRASH_MESSAGE_SIZE-1U;
	memcpy(q6->crash_message,message,used);
	q6->crash_message[used]='\0';
	((char*)message)[0]='\0';
	__atomic_store_n(&q6->crash_message_length,(unsigned)used,__ATOMIC_RELEASE);
}

static void q6v5_log_crash(qcom_q6v5*q6,const char*kind){
	unsigned length;
	length=__atomic_load_n(&q6->crash_message_length,__ATOMIC_ACQUIRE);
	if(length)dev_error(q6->dev,"%s: %.*s",kind,(int)MIN(length,(unsigned)INT_MAX),q6->crash_message);
	else dev_error(q6->dev,"%s without a crash reason",kind);
}

static int q6v5_crash_worker(void*argument){
	qcom_q6v5*q6=argument;
	for(;;){
		unsigned pending;
		int r;
		do{
			r=wait_for_completion_handoff(&q6->crash_event);
		}while(r==EINTR);
		if(r)return r;
		if(__atomic_load_n(&q6->crash_stopping,__ATOMIC_ACQUIRE))break;
		pending=__atomic_exchange_n(&q6->crash_pending,0,__ATOMIC_ACQ_REL);
		if(pending)q6v5_capture_crash(q6);
		if(pending&Q6V5_CRASH_WDOG){
			q6v5_log_crash(q6,"watchdog");
			remoteproc_report_crash(q6->rproc,REMOTEPROC_WATCHDOG);
		}
		if(pending&Q6V5_CRASH_FATAL){
			q6v5_log_crash(q6,"fatal error");
			remoteproc_report_crash(q6->rproc,REMOTEPROC_FATAL_ERROR);
		}
	}
	return 0;
}

static int q6v5_start_crash_worker(qcom_q6v5*q6){
	task*worker;
	int r;
	if(q6->crash_worker)return 0;
	__atomic_store_n(&q6->crash_stopping,false,__ATOMIC_RELEASE);
	worker=task_create_kernel_ex("q6v5-crash",q6v5_crash_worker,q6,TASK_PRIORITY_DEFAULT,false);
	if(!worker)return errno?:ENOMEM;
	q6->crash_worker=worker;
	if((r=task_start(worker))!=0){
		q6->crash_worker=NULL;
		task_free(worker);
		return r;
	}
	return 0;
}

static bool q6v5_irq(unsigned irq,void*argument){
	qcom_q6v5*q6=argument;
	if(unlikely(!q6))return false;
	if (irq == q6->irq[Q6V5_IRQ_READY]) {
		dev_debug(q6->dev, "Q6 ready IRQ");
		complete(&q6->start_done);
	} else if (irq == q6->irq[Q6V5_IRQ_HANDOVER]) {
		dev_debug(q6->dev, "Q6 handover IRQ");
		if(!__atomic_exchange_n(&q6->handover_issued,true,__ATOMIC_ACQ_REL))
			complete(&q6->handover_event);
	}
	else if(irq==q6->irq[Q6V5_IRQ_STOP_ACK])complete(&q6->stop_done);
	else if(irq==q6->irq[Q6V5_IRQ_WDOG]){
		if(!__atomic_load_n(&q6->running,__ATOMIC_ACQUIRE))complete(&q6->stop_done);
		else{
			__atomic_store_n(&q6->running,false,__ATOMIC_RELEASE);
			__atomic_fetch_or(&q6->crash_pending,Q6V5_CRASH_WDOG,__ATOMIC_ACQ_REL);
			complete(&q6->crash_event);
		}
	}else if(irq==q6->irq[Q6V5_IRQ_FATAL]){
		if(__atomic_load_n(&q6->running,__ATOMIC_ACQUIRE)){
			__atomic_store_n(&q6->running,false,__ATOMIC_RELEASE);
			__atomic_fetch_or(&q6->crash_pending,Q6V5_CRASH_FATAL,__ATOMIC_ACQ_REL);
			complete(&q6->crash_event);
		}
	}else return false;
	return true;
}

static int q6v5_get_irq(qcom_q6v5*q6,unsigned index){
	fdt tree=of_node_get_fdt(&q6->dev->of);
	irq_type type;
	int position,r;
	if(unlikely(!tree||index>=ARRAY_SIZE(q6v5_irq_names)))return EINVAL;
	position=fdt_stringlist_search(tree,q6->dev->of.node,"interrupt-names",q6v5_irq_names[index]);
	if(position<0)return ENOENT;
	if((r=of_irq_get(&q6->dev->of,position,&q6->irq[index],&type))!=0)return r;
	/* Like Linux's IRQF_TRIGGER_RISING request when the binding leaves the trigger open. */
	if(type==IRQ_TYPE_NONE)type=IRQ_TYPE_EDGE_RISING;
	if((r=irq_set_type(q6->irq[index],type))!=0)return r;
	if((r=irq_register(q6->irq[index],q6v5_irq,q6,q6v5_irq_names[index]))!=0)
		return r;
	q6->irq_registered[index]=true;
	irq_enable(q6->irq[index]);
	return 0;
}

static int q6v5_register_irq(qcom_q6v5*q6,unsigned index,unsigned irq,irq_type type){
	int r;
	if(unlikely(index>=ARRAY_SIZE(q6->irq)||irq==IRQ_SPURIOUS))return EINVAL;
	if(type!=IRQ_TYPE_NONE&&(r=irq_set_type(irq,type))!=0)return r;
	if((r=irq_register(irq,q6v5_irq,q6,q6v5_irq_names[index]))!=0)return r;
	q6->irq[index]=irq;
	q6->irq_registered[index]=true;
	irq_enable(irq);
	return 0;
}

static int q6v5_get_legacy_gpio_irq(qcom_q6v5*q6,unsigned index,const char*property){
	gpio_desc*gpio;
	unsigned irq;
	int r;
	errno=0,gpio=gpiod_get(q6->dev,property,GPIO_ACTIVE_HIGH);
	if(!gpio)return errno?:EPROBE_DEFER;
	q6->gpio[index]=gpio;
	if((r=gpiod_request(gpio,q6v5_irq_names[index]))!=0)return r;
	if((r=gpiod_direction_input(gpio))!=0)return r;
	if((r=gpiod_to_irq(gpio,&irq))!=0)return r;
	return q6v5_register_irq(q6,index,irq,IRQ_TYPE_EDGE_RISING);
}

static int q6v5_init_legacy_irqs(qcom_q6v5*q6){
	static const char*const properties[]={
		[Q6V5_IRQ_FATAL]="qcom,gpio-err-fatal",
		[Q6V5_IRQ_READY]="qcom,gpio-err-ready",
		[Q6V5_IRQ_HANDOVER]="qcom,gpio-proxy-unvote",
		[Q6V5_IRQ_STOP_ACK]="qcom,gpio-stop-ack",
	};
	irq_type type;
	fdt tree=of_node_get_fdt(&q6->dev->of);
	unsigned irq;
	int r;
	if(unlikely(!tree))return ENODEV;
	if((r=of_irq_get(&q6->dev->of,0,&irq,&type))!=0)return r;
	if((r=q6v5_register_irq(q6,Q6V5_IRQ_WDOG,irq,type))!=0)return r;
	for(unsigned index=Q6V5_IRQ_FATAL;index<ARRAY_SIZE(q6->irq);index++){
		if(!fdt_getprop(tree,q6->dev->of.node,properties[index],NULL))continue;
		if((r=q6v5_get_legacy_gpio_irq(q6,index,properties[index]))!=0)return r;
	}
	if(fdt_getprop(tree,q6->dev->of.node,"qcom,gpio-force-stop",NULL)){
		errno=0,q6->force_stop=gpiod_get(q6->dev,"qcom,gpio-force-stop",GPIO_ACTIVE_HIGH);
		if(!q6->force_stop)return errno?:EPROBE_DEFER;
		if((r=gpiod_request(q6->force_stop,"q6v5-force-stop"))!=0)return r;
		if((r=gpiod_direction_output(q6->force_stop,false))!=0)return r;
	}
	q6->legacy_gpio=true;
	return 0;
}

int qcom_q6v5_init(qcom_q6v5*q6,device*dev,remoteproc*rproc,unsigned crash_reason,const char*load_state,void(*handover)(qcom_q6v5*q6)){
	fdt tree;
	int r;
	if(unlikely(!q6||!dev||!rproc))return EINVAL;
	tree=of_node_get_fdt(&dev->of);
	if(unlikely(!tree))return ENODEV;
	memzero(q6,sizeof(*q6));
	q6->dev=dev,q6->rproc=rproc,q6->crash_reason=crash_reason;
	q6->load_state=load_state,q6->handover=handover;
	completion_init(&q6->start_done,"q6v5-start");
	completion_init(&q6->stop_done,"q6v5-stop");
	completion_init(&q6->handover_event,"q6v5-handover-event");
	completion_init(&q6->handover_done,"q6v5-handover-done");
	completion_init(&q6->crash_event,"q6v5-crash-event");
	if(!fdt_getprop(tree,dev->of.node,"interrupt-names",NULL)){
		if((r=q6v5_init_legacy_irqs(q6))!=0)goto fail;
	}else for(unsigned index=0;index<ARRAY_SIZE(q6->irq);index++)
		if((r=q6v5_get_irq(q6,index))!=0){
			if(r!=EPROBE_DEFER)dev_err(dev,"Q6 interrupt %s: %s",q6v5_irq_names[index],strerror(r));
			goto fail;
		}
	if(q6->irq_registered[Q6V5_IRQ_HANDOVER])irq_disable(q6->irq[Q6V5_IRQ_HANDOVER]);
	if(!q6->legacy_gpio){
		errno=0,q6->stop_state=qcom_smem_state_get(dev,"stop",&q6->stop_bit);
		if(!q6->stop_state){
			r=errno?:EPROBE_DEFER;
			if(r!=EPROBE_DEFER)dev_err(dev,"Q6 stop state: %s",strerror(r));
			goto fail;
		}
	}
	errno=0,q6->qmp_handle=qmp_get(dev);
	if(!q6->qmp_handle){
		r=errno;
		if(r==ENOENT||r==ENODEV)r=0;
		else if(r){
			if(r!=EPROBE_DEFER)dev_err(dev,"Q6 AOSS QMP: %s",strerror(r));
			goto fail;
		}
	}
	errno=0,q6->path=icc_get_optional(dev,NULL);
	if(!q6->path&&(r=errno)!=0){
		if(r!=EPROBE_DEFER)dev_err(dev,"Q6 interconnect: %s",strerror(r));
		goto fail;
	}
	return 0;
fail:
	qcom_q6v5_deinit(q6);
	return r;
}

void qcom_q6v5_deinit(qcom_q6v5*q6){
	task*crash_worker,*handover_worker;
	int r;
	if(!q6)return;
	if(q6->prepared)qcom_q6v5_unprepare(q6);
	crash_worker=q6->crash_worker,q6->crash_worker=NULL;
	if(crash_worker){
		__atomic_store_n(&q6->crash_stopping,true,__ATOMIC_RELEASE);
		complete_all(&q6->crash_event);
		do{
			r=task_join(crash_worker,NULL);
		}while(r==EINTR);
	}
	handover_worker=q6->handover_worker,q6->handover_worker=NULL;
	if(handover_worker){
		__atomic_store_n(&q6->handover_stopping,true,__ATOMIC_RELEASE);
		complete_all(&q6->handover_event);
		do{
			r=task_join(handover_worker,NULL);
		}while(r==EINTR);
	}
	if(q6->path)icc_put(q6->path),q6->path=NULL;
	if(q6->qmp_handle)qmp_put(q6->qmp_handle),q6->qmp_handle=NULL;
	if(q6->stop_state)qcom_smem_state_put(q6->stop_state),q6->stop_state=NULL;
	if(q6->force_stop){
		(void)gpiod_set_value(q6->force_stop,false);
		gpiod_put(q6->force_stop),q6->force_stop=NULL;
	}
	for(unsigned index=ARRAY_SIZE(q6->irq);index>0;index--){
		unsigned slot=index-1U;
		if(!q6->irq_registered[slot])continue;
		irq_disable(q6->irq[slot]);
		(void)irq_unregister_handler(q6->irq[slot],q6v5_irq,q6);
		q6->irq_registered[slot]=false;
	}
	for(unsigned index=0;index<ARRAY_SIZE(q6->gpio);index++)
		if(q6->gpio[index])gpiod_put(q6->gpio[index]),q6->gpio[index]=NULL;
}

int qcom_q6v5_prepare(qcom_q6v5*q6){
	int r;
	if(unlikely(!q6||q6->prepared))return q6?EALREADY:EINVAL;
	if((r=q6v5_start_handover_worker(q6))!=0)return r;
	if((r=q6v5_start_crash_worker(q6))!=0)return r;
	if(q6->path&&(r=icc_set_bw(q6->path,0,UINT32_MAX))!=0)return r;
	if(q6->qmp_handle&&q6->load_state){
		r=qmp_send(q6->qmp_handle,"{class: image, res: load_state, name: %s, val: on}",q6->load_state);
		if(r){
			if(q6->path)(void)icc_set_bw(q6->path,0,0);
			return r;
		}
	}
	completion_reinit(&q6->start_done);
	completion_reinit(&q6->stop_done);
	completion_reinit(&q6->handover_event);
	completion_reinit(&q6->handover_done);
	completion_reinit(&q6->crash_event);
	__atomic_store_n(&q6->crash_pending,0,__ATOMIC_RELEASE);
	__atomic_store_n(&q6->crash_message_length,0,__ATOMIC_RELEASE);
	__atomic_store_n(&q6->running,true,__ATOMIC_RELEASE);
	q6->handover_issued=false,q6->handover_finished=false;
	q6->prepared=true;
	if(q6->irq_registered[Q6V5_IRQ_HANDOVER])irq_enable(q6->irq[Q6V5_IRQ_HANDOVER]);
	return 0;
}

int qcom_q6v5_unprepare(qcom_q6v5*q6){
	int r=0,t;
	if(unlikely(!q6))return EINVAL;
	if(!q6->prepared)return 0;
	if(q6->irq_registered[Q6V5_IRQ_HANDOVER])irq_disable(q6->irq[Q6V5_IRQ_HANDOVER]);
	if(!__atomic_exchange_n(&q6->handover_issued,true,__ATOMIC_ACQ_REL)){
		if(q6->handover)q6->handover(q6);
		__atomic_store_n(&q6->handover_finished,true,__ATOMIC_RELEASE);
		complete_all(&q6->handover_done);
	}else if(!__atomic_load_n(&q6->handover_finished,__ATOMIC_ACQUIRE)){
		do{
			t=wait_for_completion(&q6->handover_done);
		}while(t==EINTR);
		if(t&&!r)r=t;
	}
	if(q6->qmp_handle&&q6->load_state){
		t=qmp_send(q6->qmp_handle,"{class: image, res: load_state, name: %s, val: off}",q6->load_state);
		if(t&&!r)r=t;
	}
	if(q6->path&&(t=icc_set_bw(q6->path,0,0))!=0&&!r)r=t;
	__atomic_store_n(&q6->running,false,__ATOMIC_RELEASE);
	if(!r)q6->prepared=false;
	return r;
}

int qcom_q6v5_wait_for_start(qcom_q6v5*q6,uint64_t timeout_ms){
	if(unlikely(!q6))return EINVAL;
	return wait_for_completion_timeout(&q6->start_done,timeout_ms);
}

int qcom_q6v5_request_stop(qcom_q6v5*q6,uint64_t timeout_ms){
	remoteproc_state state;
	uint32_t mask;
	int r,t;
	if(unlikely(!q6||(!q6->legacy_gpio&&q6->stop_bit>=32U)))return EINVAL;
	__atomic_store_n(&q6->running,false,__ATOMIC_RELEASE);
	state=remoteproc_get_state(q6->rproc);
	if(state!=REMOTEPROC_RUNNING&&state!=REMOTEPROC_CRASHED&&state!=REMOTEPROC_STOPPING)return 0;
	if(q6->legacy_gpio){
		if(!q6->force_stop)return ENOTSUP;
		if((r=gpiod_set_value(q6->force_stop,true))!=0)return r;
		r=wait_for_completion_timeout(&q6->stop_done,timeout_ms);
		t=gpiod_set_value(q6->force_stop,false);
		return r?:t;
	}
	mask=(uint32_t)BIT(q6->stop_bit);
	if((r=qcom_smem_state_update_bits(q6->stop_state,mask,mask))!=0)return r;
	r=wait_for_completion_timeout(&q6->stop_done,timeout_ms);
	t=qcom_smem_state_update_bits(q6->stop_state,mask,0);
	return r?:t;
}

bool qcom_q6v5_left_running(qcom_q6v5*q6){
	bool level=false;
	if(unlikely(!q6)||q6->legacy_gpio||!q6->irq_registered[Q6V5_IRQ_READY])return false;
	if(irq_get_irqchip_state(q6->irq[Q6V5_IRQ_READY],IRQCHIP_STATE_LINE_LEVEL,&level)!=0)return false;
	return level;
}

/*
 * Ask a processor that the previous OS left running to stop, before this OS
 * owns it in remoteproc terms; request_stop() refuses that by state.
 */
int qcom_q6v5_stop_inherited(qcom_q6v5*q6,uint64_t timeout_ms){
	uint32_t mask;
	int r,t;
	if(unlikely(!q6||q6->legacy_gpio||!q6->stop_state||q6->stop_bit>=32U))return EINVAL;
	__atomic_store_n(&q6->running,false,__ATOMIC_RELEASE);
	completion_reinit(&q6->stop_done);
	mask=(uint32_t)BIT(q6->stop_bit);
	if((r=qcom_smem_state_update_bits(q6->stop_state,mask,mask))!=0)return r;
	r=wait_for_completion_timeout(&q6->stop_done,timeout_ms);
	t=qcom_smem_state_update_bits(q6->stop_state,mask,0);
	return r?:t;
}
