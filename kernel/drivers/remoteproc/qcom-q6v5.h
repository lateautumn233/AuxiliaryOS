/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _QCOM_Q6V5_H
#define _QCOM_Q6V5_H

#include<defines.h>
#include<assert.h>
#include<stdbool.h>
#include<stdint.h>
#include<kernel/task/task.h>
#include<kernel/task/sync.h>

typedef struct device device;
typedef struct remoteproc remoteproc;
typedef struct qcom_smem_state qcom_smem_state;
typedef struct qmp qmp;
typedef struct icc_path icc_path;
typedef struct gpio_desc gpio_desc;

#define QCOM_Q6V5_CRASH_MESSAGE_SIZE 256U

typedef struct qcom_q6v5{
	device*dev;
	remoteproc*rproc;
	qcom_smem_state*stop_state;
	qmp*qmp_handle;
	icc_path*path;
	completion start_done;
	completion stop_done;
	completion handover_event;
	completion handover_done;
	completion crash_event;
	task*handover_worker;
	task*crash_worker;
	unsigned irq[5];
	gpio_desc*gpio[5];
	gpio_desc*force_stop;
	bool irq_registered[5];
	unsigned stop_bit;
	unsigned crash_reason;
	char crash_message[QCOM_Q6V5_CRASH_MESSAGE_SIZE];
	unsigned crash_message_length;
	const char*load_state;
	void(*handover)(struct qcom_q6v5*q6);
	bool running;
	bool prepared;
	bool handover_issued;
	bool handover_finished;
	bool handover_stopping;
	unsigned crash_pending;
	bool crash_stopping;
	bool legacy_gpio;
}qcom_q6v5;

extern int qcom_q6v5_init(qcom_q6v5*q6,device*dev,remoteproc*rproc,unsigned crash_reason,const char*load_state,void(*handover)(qcom_q6v5*q6));
extern void qcom_q6v5_deinit(qcom_q6v5*q6);
extern int qcom_q6v5_prepare(qcom_q6v5*q6);
extern int qcom_q6v5_unprepare(qcom_q6v5*q6);
extern int qcom_q6v5_wait_for_start(qcom_q6v5*q6,uint64_t timeout_ms);
extern int qcom_q6v5_request_stop(qcom_q6v5*q6,uint64_t timeout_ms);
extern bool qcom_q6v5_left_running(qcom_q6v5*q6);
extern int qcom_q6v5_stop_inherited(qcom_q6v5*q6,uint64_t timeout_ms);

#endif
