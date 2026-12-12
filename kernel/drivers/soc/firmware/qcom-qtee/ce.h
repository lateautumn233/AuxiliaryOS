/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef KERNEL_QCOM_QTEE_CE_H
#define KERNEL_QCOM_QTEE_CE_H

#include"qcom-qtee.h"

struct file;

extern int qcom_keymint_ce_weaver_unlock(qcom_qtee_session*session,uint32_t hal,struct file*data_root,
	const char*pin,uint8_t disk_key_out[32]);

#endif
