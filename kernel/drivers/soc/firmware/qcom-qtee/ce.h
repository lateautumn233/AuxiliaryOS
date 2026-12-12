/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef KERNEL_QCOM_QTEE_CE_H
#define KERNEL_QCOM_QTEE_CE_H

#include"qcom-qtee.h"

struct file;

/*
 * PIN interface for AuxiliaryOS userspace: stage the lock-screen PIN out of
 * band before driving the CE unlock, then clear it. When no PIN is staged the
 * unlock falls back to the qcom_qtee.pin cmdline value (test feeder only).
 */
extern int qcom_keymint_ce_set_pin(const char*pin,size_t len);
extern void qcom_keymint_ce_clear_pin(void);

extern int qcom_keymint_ce_weaver_unlock(qcom_qtee_session*session,uint32_t hal,struct file*data_root,
	uint8_t disk_key_out[32]);

#endif
