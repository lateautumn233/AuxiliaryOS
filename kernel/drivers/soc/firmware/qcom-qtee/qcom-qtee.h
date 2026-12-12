/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef KERNEL_QCOM_QTEE_PRIVATE_H
#define KERNEL_QCOM_QTEE_PRIVATE_H

#include<kernel/soc/qcom/scm.h>

struct gendisk;

#define QCOM_QTEE_BUFFER_SIZE 4096U
#define QCOM_QTEE_ROOT 1U
#define QCOM_QTEE_NS_BIT (1U<<31)
#define QCOM_QTEE_UNAVAILABLE (-96)
#define QCOM_QTEE_KEYMINT_NAME "keymint"

typedef struct qcom_qtee_pool qcom_qtee_pool;

typedef struct qcom_qtee_arg{
	void*data;
	size_t size;
	uint32_t object;
}qcom_qtee_arg;

typedef struct qcom_qtee_buffer{
	void*data;
	size_t size;
	uint64_t address;
	uint64_t bridge;
	bool shared;
}qcom_qtee_buffer;

typedef struct qcom_qtee_ops{
	int(*alloc)(void*data,qcom_qtee_buffer*buffer);
	int(*free)(void*data,qcom_qtee_buffer*buffer);
	int(*call)(void*data,const qcom_scm_desc*desc,qcom_scm_res*result);
	void(*publish_clear)(void*data,qcom_qtee_buffer*buffer);
	const struct qcom_qtee_ram_ops*ram;
}qcom_qtee_ops;

typedef struct qcom_qtee_session{
	const qcom_qtee_ops*ops;
	void*data;
	qcom_qtee_buffer in,out;
	const char*phase;
	int scm_error;
	uint64_t response_type;
	unsigned callback_replies;
	unsigned callbacks;
	qcom_qtee_pool*pool;
	int32_t object_result;
	bool shared_quiesced;
	bool object_valid;
	bool poisoned;
	bool stopped;
	bool refuse_listeners;
	bool keymint_busy;
}qcom_qtee_session;

extern uint32_t qcom_qtee_read32(const void*buffer);
extern void qcom_qtee_write32(void*buffer,uint32_t value);
extern int qcom_qtee_callback_validate(const void*buffer,size_t size,uint32_t*counts);
extern int qcom_qtee_encode(void*buffer,size_t size,uint32_t object,uint32_t op,const qcom_qtee_arg*args,uint32_t counts);
extern int qcom_qtee_decode(const void*buffer,size_t size,uint32_t object,uint32_t op,qcom_qtee_arg*args,uint32_t counts);
extern int qcom_qtee_refuse_callback(void*buffer,size_t size);
extern int qcom_qtee_session_open(qcom_qtee_session*session,const qcom_qtee_ops*ops,void*data);
extern int qcom_qtee_session_close(qcom_qtee_session*session);
extern int qcom_qtee_invoke(qcom_qtee_session*session,uint32_t object,uint32_t op,qcom_qtee_arg*args,uint32_t counts,int32_t*result);
extern int qcom_qtee_version_query(qcom_qtee_session*session,uint32_t*version);
extern int qcom_qtee_keymint_lookup(qcom_qtee_session*session,uint32_t*app_id);
extern bool qcom_qtee_is_app_query(const char*query);
extern bool qcom_qtee_app_query_ready(const char*query,struct gendisk*disk);
struct qcom_keymint_input;
extern int qcom_qtee_metadata_query(qcom_qtee_session *session,
				   const struct qcom_keymint_input *input);

#endif
