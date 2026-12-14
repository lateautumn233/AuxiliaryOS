/* SPDX-License-Identifier: LGPL-3.0-or-later */
#ifndef LINUX_AUX_FBE_H
#define LINUX_AUX_FBE_H
#include<sys/ioctl.h>

/* Only on the root of the read-only Android userdata mount. */
#define AUX_FBE_ROOT "/data"
typedef struct aux_fbe_pin{
	char digits[32];
}aux_fbe_pin;
#define AUX_FBE_STATUS _IO('F',0xe0) /* 0 = DE only, 1 = CE unlocked */
#define AUX_FBE_UNLOCK _IOW('F',0xe1,aux_fbe_pin)
/* The next OS may write the blocks of a VHDX file mapped as a dm disk: the kernel checks with its own
 * f2fs reader that every linear target of disk maps blocks of the pinned file path (from the mount's
 * root) on the userdata view, then hands their ranges over (ufs-key-handoff.h). AuxiliaryOS itself
 * never writes them. */
typedef struct aux_fbe_writable{
	char disk[32];              /* dm-N */
	char path[256];             /* the VHDX file, e.g. /vhdx/pe.vhdx */
}aux_fbe_writable;
#define AUX_FBE_WRITABLE _IOW('F',0xe2,aux_fbe_writable)
#endif
