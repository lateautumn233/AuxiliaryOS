/* SPDX-License-Identifier: LGPL-3.0-or-later */
#ifndef LINUX_AUX_FBE_H
#define LINUX_AUX_FBE_H
#include<sys/ioctl.h>

/* Only on the root of the read-only Android userdata mount. */
#define AUX_FBE_ROOT "/android-data"
typedef struct aux_fbe_pin{
	char digits[32];
}aux_fbe_pin;
#define AUX_FBE_STATUS _IO('F',0xe0) /* 0 = DE only, 1 = CE unlocked */
#define AUX_FBE_UNLOCK _IOW('F',0xe1,aux_fbe_pin)
#endif
