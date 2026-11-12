/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef _RISCV_CPUINLINE_H
#define _RISCV_CPUINLINE_H

#include <inttypes.h>
#include "ticket-lock.h"
#include "kern-va-range.h" /* KERN_SP_LO_RAW, KERN_SP_HI_RAW */

/* Full hardware barrier: a compiler-only one is not enough on RVWMO. */
#define __cpu_membarrier() \
    ({ __asm__ __volatile__("fence rw, rw" : : : "memory"); })

#define cpu_smp_mb() ({ __asm__ __volatile__("fence rw, rw" : : : "memory"); })
/* Spin-wait hint: Zihintpause PAUSE, kept raw for older assemblers. */
#define cpu_relax() ({ __asm__ __volatile__(".word 0x0100000f" : : : "memory"); })

#define wfi()                                     \
    do {                                          \
        __asm__ __volatile__("wfi" ::: "memory"); \
    } while (0)
#define cpu_halt() \
    do {           \
        for (;;)   \
            wfi(); \
    } while (0)

static inline void *cpu_get_tls(void)
{
    void *tls;
    __asm__("mv %0, tp" : "=r"(tls));
    return tls;
}

static inline uint64_t r_sp(void)
{
    uint64_t sp;
    __asm__ volatile("mv %0, sp" : "=r"(sp));
    return sp;
}

#define SSTATUS_SUM (1UL << 18)
#define SSTATUS_FS (3UL << 13)
#define SSTATUS_FS_OFF (0UL << 13) /* FP instructions trap */
#define SSTATUS_FS_CLEAN (2UL << 13)
#define SSTATUS_FS_DIRTY (3UL << 13)
#define SSTATUS_SPP (1UL << 8) /* 1=S, 0=U */
#define SSTATUS_SPIE (1UL << 5)
#define SSTATUS_SIE (1UL << 1)

static inline uint64_t r_sstatus()
{
    uint64_t x;
    __asm__ volatile("csrr %0, sstatus" : "=r"(x));
    return x;
}

static inline void w_sstatus(uint64_t x)
{
    __asm__ volatile("csrw sstatus, %0" ::"r"(x) : "memory");
}

static inline uint64_t r_sip()
{
    uint64_t x;
    __asm__ volatile("csrr %0, sip" : "=r"(x));
    return x;
}

static inline void w_sip(uint64_t x)
{
    __asm__ volatile("csrw sip, %0" ::"r"(x));
}

#define SIE_SEIE (1UL << 9)
#define SIE_STIE (1UL << 5)
#define SIE_SSIE (1UL << 1)

#define SIP_SSIP (1UL << 1)
static inline uint64_t r_sie()
{
    uint64_t x;
    __asm__ volatile("csrr %0, sie" : "=r"(x));
    return x;
}

static inline void w_sie(uint64_t x)
{
    __asm__ volatile("csrw sie, %0" ::"r"(x));
}

static inline uint64_t r_sepc()
{
    uint64_t x;
    __asm__ volatile("csrr %0, sepc" : "=r"(x));
    return x;
}

/* Supervisor Trap-Vector Base Address; the low two bits are the mode. */
static inline void w_stvec(uint64_t x)
{
    __asm__ volatile("csrw stvec, %0" ::"r"(x));
}

#define SATP_SV39 (8UL << 60)

#define MAKE_SATP(pagetable) (SATP_SV39 | (((uint64_t) pagetable) >> 12))

static inline void w_satp(uint64_t x)
{
    __asm__ volatile("csrw satp, %0" ::"r"(x));
}

static inline uint64_t r_satp()
{
    uint64_t x;
    __asm__ volatile("csrr %0, satp" : "=r"(x));
    return x;
}

static inline uint64_t r_scause()
{
    uint64_t x;
    __asm__ volatile("csrr %0, scause" : "=r"(x));
    return x;
}

static inline uint64_t r_stval()
{
    uint64_t x;
    __asm__ volatile("csrr %0, stval" : "=r"(x));
    return x;
}

static inline uint64_t r_time()
{
    uint64_t x;
    __asm__ volatile("csrr %0, time" : "=r"(x));
    return x;
}

/* Non-zero when the boot line asked for the instruction-count clock
 * (rtmux.icount=), set by init_cpu. Only then are instruction counts exact, and
 * only then does the kernel read instret.
 */
extern uint8_t cpu_icount_boot;

static inline uint64_t r_instret()
{
    uint64_t x;
    __asm__ volatile("csrr %0, instret" : "=r"(x) : : "memory");
    return x;
}

/* Sstc: the supervisor timer compare. The timer interrupt is pending while
 * time >= stimecmp, so the next deadline is one CSR write, no SBI call.
 */
static inline void w_stimecmp(uint64_t x)
{
    __asm__ volatile("csrw 0x14d, %0" ::"r"(x) : "memory");
}

/* The time, read after every memory read before it. The time CSR counts as
 * device input, which an acquire load does not order, so a time read could
 * otherwise come from before a load that precedes it in program order.
 */
static inline uint64_t cpu_time_after_reads(void)
{
    __asm__ volatile("fence r, i" ::: "memory");
    return r_time();
}

/* Counters U-mode may read: bit 0 CY, 1 TM, 2 IR. */
static inline void w_scounteren(uint64_t x)
{
    __asm__ volatile("csrw scounteren, %0" ::"r"(x));
}

/* A kernel SP must lie in the direct-mapped RAM (kern-va-range.h). Crash with a
 * banner now rather than take a silent nested fault at the next trap save.
 */
#define KERN_SP_LO ((unsigned long) (KERN_SP_LO_RAW))
#define KERN_SP_HI ((unsigned long) (KERN_SP_HI_RAW))
static inline void chk_kernel_sp(uintptr_t sp, const char *site)
{
    if (sp < KERN_SP_LO || sp >= KERN_SP_HI) {
        extern void crash_halt(const char *fmt, ...) __attribute__((noreturn));
        crash_halt(
            "BAD kernel sp 0x%lx at %s — outside direct-map RAM "
            "VA range %lx..%lx\n",
            sp, site, (unsigned long) KERN_SP_LO, (unsigned long) KERN_SP_HI);
    }
}

/* The "memory" clobber keeps gcc from moving a store out of the IRQ-off section. */
static inline void interrupt_enable()
{
    __asm__ volatile("csrsi sstatus, %0" ::"i"(SSTATUS_SIE) : "memory");
}

static inline void interrupt_disable()
{
    __asm__ volatile("csrci sstatus, %0" ::"i"(SSTATUS_SIE) : "memory");
}

static inline int intr_get()
{
    uint64_t x = r_sstatus();
    return (x & SSTATUS_SIE) != 0;
}

/* Flush the whole TLB. The memory clobber keeps a PTE store before it, and
 * as_switch's record of the switch after it.
 */
static inline void sfence_vma()
{
    __asm__ volatile("sfence.vma zero, zero" ::: "memory");
}

static inline void cpu_icache_sync(void)
{
    __asm__ volatile("fence.i" ::: "memory");
}

static inline void interrupt_lock(struct intrspin *__spin)
{
    interrupt_disable();
    intrspin_acquire(__spin);
}

static inline void interrupt_unlock(struct intrspin *__spin)
{
    intrspin_release(__spin);
    interrupt_enable();
}

/* Disable interrupts in one csrrci; returns whether they were enabled. */
static inline unsigned long interrupt_save(void)
{
    unsigned long sstatus;

    __asm__ __volatile__("csrrci %0, sstatus, %1"
                         : "=r"(sstatus)
                         : "i"(SSTATUS_SIE)
                         : "memory");
    return sstatus & SSTATUS_SIE;
}

static inline void interrupt_restore(unsigned long sie)
{
    if (sie)
        interrupt_enable();
}

static inline void interrupt_unlock_restore(struct intrspin *__spin,
                                            unsigned long sie)
{
    intrspin_release(__spin);
    interrupt_restore(sie);
}

static inline unsigned long cpu_irq_save(void)
{
    return interrupt_save();
}

static inline void cpu_irq_restore(unsigned long flags)
{
    interrupt_restore(flags);
}

static inline uintptr_t cpu_page_table_root(void) { return r_satp(); }

static inline uintptr_t cpu_exception_pc(void) { return r_sepc(); }

/* Architecture-neutral hooks used by common kernel code. */
#define __cpu_store_barrier() __asm__ volatile("fence rw, w" ::: "memory")
static inline void cpu_tlb_flush(void)
{
    __asm__ volatile("sfence.vma" ::: "memory");
}

#endif
