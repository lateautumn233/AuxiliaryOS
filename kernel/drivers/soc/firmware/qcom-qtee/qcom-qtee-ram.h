/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef KERNEL_QCOM_QTEE_RAM_H
#define KERNEL_QCOM_QTEE_RAM_H

#include"qcom-qtee.h"

#define QCOM_QTEE_RAM_LIMIT (64U*1024U*1024U)
#define QCOM_QTEE_OBJECT_LIMIT 32U

/* Callbacks cannot reenter the pool; failed free must preserve the buffer. */
typedef struct qcom_qtee_ram_ops{
	int(*alloc)(void*data,size_t size,qcom_qtee_buffer*buffer);
	int(*free)(void*data,qcom_qtee_buffer*buffer);
}qcom_qtee_ram_ops;

typedef enum qcom_qtee_listener{
	QCOM_QTEE_LISTENER_RPMB,
	QCOM_QTEE_LISTENER_GPT,
	QCOM_QTEE_LISTENER_FILE,
	QCOM_QTEE_LISTENER_TIME,
	QCOM_QTEE_LISTENER_COUNT,
}qcom_qtee_listener;

extern int qcom_qtee_pool_create(qcom_qtee_pool**pool,const qcom_qtee_ram_ops*ops,void*data);
/* Callers must be quiesced; live objects keep the pool busy. */
extern int qcom_qtee_pool_destroy(qcom_qtee_pool*pool);
/* A nonzero ID on failure identifies retained memory requiring release. */
extern int qcom_qtee_ram_create(qcom_qtee_pool*pool,const void*image,size_t size,uint32_t*id);
/* Writable object preloaded with image bytes (GP memref IN|OUT buffers). */
extern int qcom_qtee_ram_create_rw(qcom_qtee_pool*pool,const void*image,size_t size,uint32_t*id);
extern int qcom_qtee_ram_create_shared(qcom_qtee_pool*pool,size_t size,uint32_t*id);
extern int qcom_qtee_ram_read(qcom_qtee_pool*pool,uint32_t id,void*out,size_t length);
extern int qcom_qtee_listener_create(qcom_qtee_pool*pool,qcom_qtee_listener listener,uint32_t*id);
extern int qcom_qtee_object_retain(qcom_qtee_pool*pool,uint32_t id);
extern int qcom_qtee_object_release(qcom_qtee_pool*pool,uint32_t id);
extern int qcom_qtee_pool_callback(qcom_qtee_pool*pool,void*message,size_t size);
extern int qcom_qtee_pool_async(qcom_qtee_pool*pool,void*message,size_t size);
extern int qcom_qtee_pool_receive(qcom_qtee_pool*pool,void*message,size_t size,bool callback);
extern int qcom_qtee_pool_encode(qcom_qtee_pool*pool,void*buffer,size_t size,uint32_t object,uint32_t op,const qcom_qtee_arg*args,uint32_t counts);
extern int qcom_qtee_pool_sync(qcom_qtee_pool*pool,void(*sync)(void*,qcom_qtee_buffer*,bool),void*data,bool device);

#endif
