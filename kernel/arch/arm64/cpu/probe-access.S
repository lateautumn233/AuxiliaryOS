/* SPDX-License-Identifier: LGPL-3.0-or-later */
/* One-instruction memory probes whose abort resumes at a fixed recovery
 * point instead of being fatal; see arm64_probe_fixup(). */
#include<asm.h>
#include<kernel/core/asm.h>

.text

/* int arm64_probe_read64(const volatile uint64_t*addr,uint64_t*out): 0 or 1 when it aborted */
DECL_ASM_FUNC(arm64_probe_read64)
	mov x2, x1
.global arm64_probe_read64_insn
arm64_probe_read64_insn:
	ldr x3, [x0]
	str x3, [x2]
	mov x0, #0
	ret
END_ASM_FUNC(arm64_probe_read64)

/* int arm64_probe_write64(volatile uint64_t*addr,uint64_t value): 0 or 1 when it aborted */
DECL_ASM_FUNC(arm64_probe_write64)
.global arm64_probe_write64_insn
arm64_probe_write64_insn:
	str x1, [x0]
	mov x0, #0
	ret
END_ASM_FUNC(arm64_probe_write64)

DECL_ASM_FUNC(arm64_probe_recover)
	mov x0, #1
	ret
END_ASM_FUNC(arm64_probe_recover)
