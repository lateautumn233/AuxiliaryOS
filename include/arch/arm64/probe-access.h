/* SPDX-License-Identifier: LGPL-3.0-or-later */
#ifndef ARM64_PROBE_ACCESS_H
#define ARM64_PROBE_ACCESS_H
#include<stdint.h>
#include<stdbool.h>

/* Return 0 when the access completed, 1 when it took a data abort; the
 * syndrome and fault address of the last aborted probe are kept below. */
extern int arm64_probe_read64(const volatile uint64_t*addr,uint64_t*out);
extern int arm64_probe_write64(volatile uint64_t*addr,uint64_t value);
extern uint64_t arm64_probe_last_esr;
extern uint64_t arm64_probe_last_far;
#endif
