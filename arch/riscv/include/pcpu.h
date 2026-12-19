/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/* struct pcpu — per-CPU control structure (RISC-V). In S-mode tp holds the
 * current hart's struct pcpu, invariant for the life of the kernel, so
 * get_curthread() is one "ld reg, 0(tp)" (pc_curthread MUST stay at offset 0)
 * and get_cpunum() one load of PC_CPU(tp).
 *
 * pc_cpu is the logical CPU number, dense in 0..num_processors-1 with the boot
 * hart at 0; every per-CPU array, mask and runmask bit is indexed by it. The
 * architectural hart ID (hart_ids[cpu]) can be sparse or large and is used only
 * for SBI, the PLIC context table and the FDT.
 *
 * Self access goes through tp, cross-hart access through pcpu_array[cpu]. The
 * struct is CPU-local except the cross-CPU fields: pc_ipicmds and
 * pc_ipi_refused are written by remote senders, and pc_alive is published by
 * its own CPU (cpu_idle) and read by peers.
 *
 * Struct tags only, so this is includable from <arch/runtime.h> before
 * <objects.h>. Needs <inttypes.h> and <stdatomic.h> first.
 */

#ifndef _KERNEL_ARCH_RISCV_PCPU_H
#define _KERNEL_ARCH_RISCV_PCPU_H

/* For asm and .S files; the _Static_asserts below pin them to the layout. */
#define PC_CURTHREAD 0
#define PC_CPU 8

#ifndef __ASSEMBLY__

#include <stddef.h>
#include <stdatomic.h>
#include <stdbool.h>

struct thread_entry;   /* thread_t */
struct process_entry;  /* process_t */
struct dispatch_entry; /* kdispatch_t */
struct fault_handlers;

struct pcpu {
    /* hot fields (first cache line); pc_curthread MUST be offset 0 */
    struct thread_entry *pc_curthread; /* offset 0  — current thread */
    unsigned pc_cpu;                   /* offset 8  — get_cpunum() */
    unsigned pc_in_kcall;              /* offset 12 */
    unsigned pc_reserved16;            /* offset 16: keeps later offsets */
    unsigned pc_in_specret;            /* offset 20 */
    uint8_t pc_pending_preempt_prio;
    uint8_t pc_soul_alloc_override;
    bool pc_alive;
    /* kspinlock nesting depth: only the outermost unlock restores SIE, or a
     * SEXT between two unlocks could re-enter ready_default and self-deadlock
     * on SCHED_LOCK_LOCAL.
     */
    uint8_t pc_kspin_depth;
    unsigned pc_in_kprintf;
    struct process_entry *pc_as_prp;     /* offset 32 */
    struct process_entry *pc_active_prp; /* offset 40 */
    struct thread_entry *pc_idle_thp;    /* offset 48 */
    uintptr_t pc_ksys_stack;             /* offset 56 */

    /* second cache line */
    uint32_t pc_rcu_qs;                  /* RCU-sched QS epoch */
    unsigned pc_rcu_waiting;             /* RCU-sched waiter state */
    /* RCU-sched read sections open outside a kernel call; synchronize waits
     * on this or in_kcall. Owner hart writes, any hart reads.
     */
    unsigned pc_rcu_reader;
    int pc_syscall;                      /* current syscall, or -1 */
    atomic_uint pc_ipicmds;             /* cross-hart */
    atomic_uint pc_tlb_flush_req;       /* requested remote sfence.vma ticket */
    atomic_uint pc_tlb_flush_done;      /* highest acked sfence.vma ticket */
    uint32_t pc_ipi_handler_count;
    struct dispatch_entry *pc_dispatch;
    const struct fault_handlers *volatile pc_xfer_handlers;
    struct thread_entry *pc_active_fpu;
    struct thread_entry *pc_active_pcr;
    uint64_t pc_clockcycles_offset;

    /* diagnostics (cold) */
    uint64_t pc_last_kernel_pc;
    uint64_t pc_last_scause;
    volatile uint32_t pc_inject_spin_ms; /* IPI_DEBUG_SPIN: ms, UINT32_MAX = hang */
    volatile uint32_t pc_inject_hold_console; /* IPI_DEBUG_SPIN: spin under the console lock */

    /* CPU-time billing (sched_account_switch): the unbilled stretch of
     * pc_account_thp (NULL when closed) began at pc_account_stamp. Owner hart
     * writes; pc_account_seq (odd = in flight) lets another hart's clock read
     * add the live stretch.
     */
    uint64_t pc_account_stamp;
    struct thread_entry *pc_account_thp;
    atomic_uint pc_account_seq;

    /* Timer interrupts taken; single writer, read relaxed by the neighbour
     * watchdog, which only asks whether it changed.
     */
    atomic_ulong pc_timer_progress;
    atomic_uint pc_ipi_refused; /* IPIs sent to this CPU after it was dropped */
    uint32_t pc_block_recheck_seq; /* wait recorded below; owner hart only */

    /* A thread just blocked with a kill or cancel pending, pinned, for
     * kernel_exit to deliver first. Owner hart only.
     */
    struct thread_entry *pc_block_recheck;

    /* req_gen of the request force_ready is notifying an unblock for, during
     * that notification_deliver, else 0; checked under the channel lock while
     * the request is still blocked. Owner hart only.
     */
    uint64_t pc_unblock_gen;

    /* The process as_switch is loading, stored and fenced before satp is
     * written, so cpu_tlb_flush_as cannot miss a hart about to use it.
     * pc_as_prp follows after the switch. Owner hart writes, any hart reads.
     */
    struct process_entry *pc_as_next;

    /* The same for the address space, read by cpu_tlb_flush_adp. */
    const void *pc_as_adp_next;
    const void *pc_as_adp;

    /* SCHED_LOCK nesting, and CPUs whose IPIs wait for the outermost
     * SCHED_UNLOCK, so no SBI call is made under a dispatch lock.
     */
    uint64_t pc_ipi_defer;
    uint8_t pc_sched_depth;

    /* enum rt_heap_ctx of the running trap handler (CONFIG_RT_HEAP_PROFILE). */
    uint8_t pc_heap_ctx;

    /* Interrupt handler nesting on this hart (in_interrupt()). */
    uint8_t pc_intr_depth;
    uint8_t pc_pad[1]; /* keep sizeof(struct pcpu) power-of-two */

    /* Odd while this hart is in one step of a transfer that writes another
     * address space through the direct map (xfer_write_step_begin). Owner hart
     * writes, a page refresh reads.
     */
    atomic_uint pc_xfer_step;
};

#ifndef __cplusplus
_Static_assert(offsetof(struct pcpu, pc_curthread) == PC_CURTHREAD,
               "pc_curthread must be at offset 0");
_Static_assert(offsetof(struct pcpu, pc_cpu) == PC_CPU,
               "pc_cpu offset mismatch — update PC_CPU macro");
_Static_assert(offsetof(struct pcpu, pc_rcu_qs) >= 64,
               "RCU-sched fields must not share the first pcpu cache line");
_Static_assert(offsetof(struct pcpu, pc_rcu_reader) < 128,
               "RCU-sched fields must stay in the second pcpu cache line");
/* _smpstart (cpu-misc.c) indexes pcpu_array with one slli. */
_Static_assert((sizeof(struct pcpu) & (sizeof(struct pcpu) - 1)) == 0,
               "sizeof(struct pcpu) must be a power of 2 for AP boot asm");
#endif

/* PROCESSORS_MAX slots (kernel/core/globals.c), indexed by logical CPU. */
extern struct pcpu pcpu_array[];

/* Saved on the trap stack across each counted interrupt scope; zero is idle. */
struct intr_context {
    unsigned depth;
    unsigned level_plus_one;
    int ist_pid;
    unsigned ist_tid; /* Public TID, zero when absent. */
};

#if CONFIG_PROCESSORS_MAX > 1 && !defined(NDEBUG) && defined(CONFIG_DEBUG_INJECT)
#define INTR_CONTEXT_DIAGNOSTICS 1
bool intr_context_sample(unsigned cpu, struct intr_context *sample);
#endif

#endif /* __ASSEMBLY__ */

#endif /* _KERNEL_ARCH_RISCV_PCPU_H */
