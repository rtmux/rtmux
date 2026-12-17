/*
 * trap.S — RISC-V S-mode trap entry and exit; __strap_entry is stvec.
 *
 * sscratch protocol: &thp->reg while U-mode runs, 0 in S-mode. The entry
 * csrrw swaps it with t6, so t6 != 0 means a trap from U-mode. That path
 * saves straight into thp->reg (no copy, no actives[] lookup) and loads the
 * kernel sp and tp from thp->trap_aux; the S-mode path saves a nested frame
 * on the current kernel stack, where tp is already the pcpu pointer.
 */

#include <trap-asm.h>

    .section .text
    .align 4
    .option norvc
    .globl __strap_entry

/* Entered with SIE clear and every GPR as the interrupted code left it. */
__strap_entry:
    csrrw   t6, sscratch, t6
    beqz    t6, .Lsmode_save

    /* U-mode path: t6 = &thp->reg, the save area. t5 first, as scratch. */
    sd      t5, REG_T5(t6)

    /* Recover user t6 and zero sscratch in one swap. */
    csrrw   t5, sscratch, zero
    sd      t5, REG_T6(t6)

    sd      sp, REG_SP(t6)
    ld      sp, TAUX_KERNEL_SP(t6)

    sd      tp, REG_TP(t6)
    ld      tp, TAUX_KERNEL_TP(t6)

    sd      ra,  REG_RA(t6)
    sd      gp,  REG_GP(t6)
    sd      t0,  REG_T0(t6)
    sd      t1,  REG_T1(t6)
    sd      t2,  REG_T2(t6)
    sd      s0,  REG_S0(t6)
    sd      s1,  REG_S1(t6)
    sd      a0,  REG_A0(t6)
    sd      a1,  REG_A1(t6)
    sd      a2,  REG_A2(t6)
    sd      a3,  REG_A3(t6)
    sd      a4,  REG_A4(t6)
    sd      a5,  REG_A5(t6)
    sd      a6,  REG_A6(t6)
    sd      a7,  REG_A7(t6)
    sd      s2,  REG_S2(t6)
    sd      s3,  REG_S3(t6)
    sd      s4,  REG_S4(t6)
    sd      s5,  REG_S5(t6)
    sd      s6,  REG_S6(t6)
    sd      s7,  REG_S7(t6)
    sd      s8,  REG_S8(t6)
    sd      s9,  REG_S9(t6)
    sd      s10, REG_S10(t6)
    sd      s11, REG_S11(t6)
    sd      t3,  REG_T3(t6)
    sd      t4,  REG_T4(t6)

    csrr    t0, sepc
    sd      t0, REG_PC(t6)
    csrr    t0, sstatus
    sd      t0, REG_SSTATUS(t6)

    /* a0 = &thp->reg; keep it on the stack for the return path. */
    addi    sp, sp, -16
    sd      t6, 0(sp)
    mv      a0, t6
    call    strap_handler_c

    /*
     * Interrupt, ecall error or recovered exception (a kernel_exit path
     * never returns): __kernel_restore re-arms sscratch.
     */
    ld      a0, 0(sp)
    addi    sp, sp, 16
    tail    __kernel_restore

    /* S-mode path: a nested frame on the current kernel stack. */
.Lsmode_save:
    addi    sp, sp, -FRAME_SIZE

    sd      t5, REG_T5(sp)

    csrrw   t5, sscratch, zero      /* t5 = interrupted t6, sscratch = 0 */
    sd      t5, REG_T6(sp)

    sd      ra,  REG_RA(sp)
    addi    t5, sp, FRAME_SIZE      /* t5 = pre-trap sp */
    sd      t5,  REG_SP(sp)
    sd      gp,  REG_GP(sp)
    sd      tp,  REG_TP(sp)
    sd      t0,  REG_T0(sp)
    sd      t1,  REG_T1(sp)
    sd      t2,  REG_T2(sp)
    sd      s0,  REG_S0(sp)
    sd      s1,  REG_S1(sp)
    sd      a0,  REG_A0(sp)
    sd      a1,  REG_A1(sp)
    sd      a2,  REG_A2(sp)
    sd      a3,  REG_A3(sp)
    sd      a4,  REG_A4(sp)
    sd      a5,  REG_A5(sp)
    sd      a6,  REG_A6(sp)
    sd      a7,  REG_A7(sp)
    sd      s2,  REG_S2(sp)
    sd      s3,  REG_S3(sp)
    sd      s4,  REG_S4(sp)
    sd      s5,  REG_S5(sp)
    sd      s6,  REG_S6(sp)
    sd      s7,  REG_S7(sp)
    sd      s8,  REG_S8(sp)
    sd      s9,  REG_S9(sp)
    sd      s10, REG_S10(sp)
    sd      s11, REG_S11(sp)
    sd      t3,  REG_T3(sp)
    sd      t4,  REG_T4(sp)

    csrr    t0, sepc
    sd      t0, REG_PC(sp)
    csrr    t0, sstatus
    sd      t0, REG_SSTATUS(sp)

    mv      a0, sp
    call    strap_handler_c

.Lsmode_return:
    li      t0, SSTATUS_SIE
    csrc    sstatus, t0

    ld      t0, REG_PC(sp)
    csrw    sepc, t0
    ld      t0, REG_SSTATUS(sp)
    csrw    sstatus, t0

    ld      x1,  REG_RA(sp)
    /* x2 (sp) restored last */
    ld      x3,  REG_GP(sp)
    ld      x4,  REG_TP(sp)
    ld      x5,  REG_T0(sp)
    ld      x6,  REG_T1(sp)
    ld      x7,  REG_T2(sp)
    ld      x8,  REG_S0(sp)
    ld      x9,  REG_S1(sp)
    ld      x10, REG_A0(sp)
    ld      x11, REG_A1(sp)
    ld      x12, REG_A2(sp)
    ld      x13, REG_A3(sp)
    ld      x14, REG_A4(sp)
    ld      x15, REG_A5(sp)
    ld      x16, REG_A6(sp)
    ld      x17, REG_A7(sp)
    ld      x18, REG_S2(sp)
    ld      x19, REG_S3(sp)
    ld      x20, REG_S4(sp)
    ld      x21, REG_S5(sp)
    ld      x22, REG_S6(sp)
    ld      x23, REG_S7(sp)
    ld      x24, REG_S8(sp)
    ld      x25, REG_S9(sp)
    ld      x26, REG_S10(sp)
    ld      x27, REG_S11(sp)
    ld      x28, REG_T3(sp)
    ld      x29, REG_T4(sp)
    ld      x30, REG_T5(sp)
    ld      x31, REG_T6(sp)

    ld      sp, REG_SP(sp)

    sret
