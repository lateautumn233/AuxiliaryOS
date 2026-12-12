/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * GP Trusted-App client for the NXP SN220 eSE, reached through QTEE.
 *
 * Reversed from libGPMTEEC_vendor / libGPQeSE (see ~/kexec/docs/ce-decrypt-plan.md):
 *   IClientEnv::open(409) -> CGPAppClient
 *   CGPAppClient.OpenSession(op=0, counts=0x1556, UUID, connMethod=1) -> session
 *   session.InvokeCommand(op=1, counts=0x455, cmdId, GPParams)
 *     OPEN=0x10000001 / TRANSCEIVE=0x10000000 / CLOSE=0x10000002
 * TRANSCEIVE carries one ISO7816 APDU as GP memref params (input+output), which
 * AuxiliaryOS passes as pooled QTEE RAM memory objects.
 *
 * Weaver applet on the eSE: open a logical channel (MANAGE CHANNEL), SELECT the
 * Weaver AID, then Weaver Read to verify a slot and retrieve its payload.
 */
#ifndef KERNEL_QCOM_QTEE_GPESE_H
#define KERNEL_QCOM_QTEE_GPESE_H

#include"qcom-qtee.h"

#define QCOM_WEAVER_KEY_SIZE 16U
#define QCOM_WEAVER_VALUE_MAX 32U

/*
 * Run the full eSE/Weaver sequence read-only and return the Weaver payload for
 * (slot, key).  session must be a pooled QTEE session (CE probe path).
 * Returns 0 and fills payload/payload_len on success; negative/err on failure.
 */
extern int qcom_gpese_weaver_read(
	qcom_qtee_session*session,uint32_t slot,const uint8_t key[QCOM_WEAVER_KEY_SIZE],
	uint8_t*payload,size_t cap,size_t*payload_len);

#endif
