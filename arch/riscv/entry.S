/*
 * RISC-V kernel entry/exit assembly.
 */

#include <trap-asm.h>
#include <kern-va-range.h>
#include <arch/pcpu.h>          /* PC_CPU, PC_CURTHREAD — asm-visible */

    .text
    .option norvc           /* no compressed instructions in kernel asm */

    .globl ksys_start
    .globl __kernel_restore

/*
 * ksys_start — from kernel_init(), with tp = &pcpu_array[cpu]: switch to
 * ksys_stack[cpu] and enter kernel_exit to run this CPU's first thread.
 */
ksys_start:
    lwu  t1, PC_CPU(tp)         /* t1 = pc_cpu */
    slli t1, t1, 3              /* t1 = cpu * 8 */
    la   t0, ksys_stack
    add  t0, t0, t1             /* t0 = &ksys_stack[cpu] */
    ld   sp, 0(t0)

    csrw sscratch, zero                 /* S-mode convention */
    tail kernel_exit


/*
 * __kernel_restore(a0 = RISCV_CPU_REGISTERS in kernel memory) — restore every
 * GPR and sret; never returns. sscratch = a0 on a U-mode return (SPP=0), left
 * 0 for S-mode. Each sanity check below re-enables SIE and calls its C report
 * (arch/riscv/exit.c), which crashes.
 */
__kernel_restore:
    /* SIE off before reading the save area: a nested kernel_exit could
     * change actives[] under the restore.
     */
    li   t0, SSTATUS_SIE
    csrc sstatus, t0

    li   t0, 0xffffffc000000000
    bgeu a0, t0, 1f
    li   t0, SSTATUS_SIE
    csrs sstatus, t0                    /* re-enable for kprintf */
    call __kernel_restore_bad_ptr
1:
    ld   t0, REG_PC(a0)
    bnez t0, 2f
    li   t0, SSTATUS_SIE
    csrs sstatus, t0                    /* re-enable for kprintf */
    call __kernel_restore_null_pc
2:
    csrw sepc, t0

    /*
     * sstatus bits 39-62 are RES0: set, a stray kernel pointer was stored.
     * Do NOT require UXL (32-33) = 0b10: thread init and the S-mode ecall
     * fixup write sstatus without it, and csrw keeps the WARL field.
     */
    ld   t0, REG_SSTATUS(a0)
    li   t2, 0x7fffff8000000000UL       /* mask bits 39-62 */
    and  t1, t0, t2
    bnez t1, .Lker_restore_bad_sstatus

    csrw sstatus, t0
    andi t1, t0, SSTATUS_SPP
    beqz t1, .Lker_restore_u_return

    /* S-mode return: sp in [KERN_SP_LO, KERN_SP_HI), tp non-zero. */
    ld   t1, REG_SP(a0)
    li   t2, KERN_SP_LO_RAW             /* KERN_SP_LO */
    bltu t1, t2, .Lker_restore_bad_s_ctx
    li   t2, KERN_SP_HI_RAW             /* KERN_SP_HI */
    bgeu t1, t2, .Lker_restore_bad_s_ctx
    ld   t1, REG_TP(a0)
    beqz t1, .Lker_restore_bad_s_ctx
    j    3f

.Lker_restore_bad_s_ctx:
    li   t1, SSTATUS_SIE
    csrs sstatus, t1                    /* re-enable for kprintf */
    call __kernel_restore_bad_smode_ctx

.Lker_restore_bad_sstatus:
    li   t1, SSTATUS_SIE
    csrs sstatus, t1                    /* re-enable for kprintf */
    call __kernel_restore_bad_sstatus

.Lker_restore_u_return:
    /*
     * U-mode return with a kernel PC: the hardware allows it where kernel
     * text is PTE_U=1, and the fault would then pass as a U-mode one.
     */
    ld   t1, REG_PC(a0)                 /* reload saved PC */
    li   t2, 0xffffffc000000000UL
    bltu t1, t2, 4f                     /* PC < KERNEL_VIRT_BASE → ok */
    li   t1, SSTATUS_SIE
    csrs sstatus, t1                    /* re-enable for kprintf */
    call __kernel_restore_kernel_pc_on_u_return
4:
    csrw sscratch, a0                   /* for the next trap entry */
3:
    /* Every GPR but x0, and a0 (the base) last. */
    ld   x1,  REG_RA(a0)               /* ra  */
    ld   x2,  REG_SP(a0)               /* sp  */
    ld   x3,  REG_GP(a0)               /* gp  */
    ld   x4,  REG_TP(a0)               /* tp  */
    ld   x5,  REG_T0(a0)               /* t0  */
    ld   x6,  REG_T1(a0)               /* t1  */
    ld   x7,  REG_T2(a0)               /* t2  */
    ld   x8,  REG_S0(a0)               /* s0  */
    ld   x9,  REG_S1(a0)               /* s1  */
    ld   x11, REG_A1(a0)               /* a1  */
    ld   x12, REG_A2(a0)               /* a2  */
    ld   x13, REG_A3(a0)               /* a3  */
    ld   x14, REG_A4(a0)               /* a4  */
    ld   x15, REG_A5(a0)               /* a5  */
    ld   x16, REG_A6(a0)               /* a6  */
    ld   x17, REG_A7(a0)               /* a7  */
    ld   x18, REG_S2(a0)               /* s2  */
    ld   x19, REG_S3(a0)               /* s3  */
    ld   x20, REG_S4(a0)               /* s4  */
    ld   x21, REG_S5(a0)               /* s5  */
    ld   x22, REG_S6(a0)               /* s6  */
    ld   x23, REG_S7(a0)               /* s7  */
    ld   x24, REG_S8(a0)               /* s8  */
    ld   x25, REG_S9(a0)               /* s9  */
    ld   x26, REG_S10(a0)              /* s10 */
    ld   x27, REG_S11(a0)              /* s11 */
    ld   x28, REG_T3(a0)               /* t3  */
    ld   x29, REG_T4(a0)               /* t4  */
    ld   x30, REG_T5(a0)               /* t5  */
    ld   x31, REG_T6(a0)               /* t6  */

    ld   a0, REG_A0(a0)

    sret
