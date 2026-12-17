/*
 * plic-regs.h — PLIC register offsets from the spec; the base is plic_base.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef _RISCV_PLIC_REGS_H
#define _RISCV_PLIC_REGS_H

/* Priority registers: one 32-bit word per source (source 0 is reserved) */
#define PLIC_OFF_PRIORITY 0x0

/* Per-context registers are indexed by (hart, mode) context in FDT
 * "interrupts-extended" order, not by hart: QEMU virt gives hart N's S-mode
 * 2*N + 1, while FU540/FU740 shift it (hart 0 has only M-mode). board.c builds
 * plic_s_ctx[] from the FDT.
 */
extern unsigned plic_s_ctx[];
extern unsigned hart_ids[];

/* The context table is indexed by hart ID; callers pass a logical CPU. */
#define PLIC_S_CTX(cpu) plic_s_ctx[hart_ids[cpu]]
#define PLIC_OFF_SENABLE(cpu) (0x002000 + PLIC_S_CTX(cpu) * 0x80)
#define PLIC_OFF_SPRIORITY(cpu) (0x200000 + PLIC_S_CTX(cpu) * 0x1000)
#define PLIC_OFF_SCLAIM(cpu) (0x200004 + PLIC_S_CTX(cpu) * 0x1000)

#endif /* _RISCV_PLIC_REGS_H */
