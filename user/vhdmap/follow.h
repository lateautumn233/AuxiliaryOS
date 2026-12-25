/* SPDX-License-Identifier: LGPL-3.0-or-later */
#ifndef VHDMAP_FOLLOW_H
#define VHDMAP_FOLLOW_H

#include<ipcbus-value.h>
#include<stdbool.h>

enum{
	FOLLOW_VHDX_SCAN,
	FOLLOW_KEY_HANDOFF,
	FOLLOW_NEXT_OS_WRITE,
	FOLLOW_OPTIONS,
};

/* Apply the saved settings and call scan when the VHDX files are to be mapped; returns on failure only. */
extern int follow_run(void(*scan)(void));
/* Whether an option of the userdata object is on now; off without that object. 0, or an errno when nobody can tell. */
extern int follow_query(int bus,unsigned option,bool*on);
/* What one setting means: its default if missing, else anything but true is off. */
extern bool follow_value(unsigned option,const ipcbus_value*value);
/* The saved vhdx-scan, for the scan before the boot menu. */
extern bool follow_scan_setting(void);
#endif
