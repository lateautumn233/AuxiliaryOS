/* SPDX-License-Identifier: LGPL-3.0-or-later */

#ifndef LINUX_AUX_DM_H
#define LINUX_AUX_DM_H

#include<stdint.h>
#include<sys/ioctl.h>

#define AUX_DM_CONTROL_VERSION 1U
#define AUX_DM_NAME_MAX 32U
#define AUX_DM_TARGETS_MAX 65536U

/* The device rejects writes. */
#define AUX_DM_READ_ONLY (1U<<0)
/* Scan the new device for a partition table (it holds a whole virtual disk). */
#define AUX_DM_PARTITIONS (1U<<1)

#define AUX_DM_TARGET_ZERO 0U
#define AUX_DM_TARGET_LINEAR 1U

/* Sectors are 512 bytes; linear targets map onto aux_dm_request.device at offset. */
typedef struct aux_dm_target{
	uint64_t start;
	uint64_t length;
	uint64_t offset;
	uint32_t type;
	uint32_t reserved;
}aux_dm_target;

/* /dev/mapper-control: create fills @name with dm-N, remove takes it. */
typedef struct aux_dm_request{
	uint32_t version;
	uint32_t flags;
	char device[AUX_DM_NAME_MAX];
	char label[AUX_DM_NAME_MAX];
	char name[AUX_DM_NAME_MAX];
	uint64_t targets;
	uint32_t count;
	uint32_t reserved;
}aux_dm_request;

#define AUX_DM_CREATE _IOWR('D',0x60,aux_dm_request)
#define AUX_DM_REMOVE _IOW('D',0x61,aux_dm_request)

#endif
