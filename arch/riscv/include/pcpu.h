/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/* struct pcpu — per-CPU control structure (RISC-V).
 *
 * In RTMux's kernel mode the RISC-V tp register holds a pointer to the current
 * hart's "struct pcpu". This convention is borrowed from FreeBSD
 * (sys/riscv/include/pcpu.h). In S-mode:
 *
 *     get_pcpu()       =  mv  reg, tp                  (0 loads)
 *     get_curthread()  =  ld  reg, 0(tp)               (1 load, offset 0)
 *     get_cpunum()     =  lw  reg, PC_CPU(tp)          (1 load)
 *
 * Compare to the old TLS chain "tp -> TLS.__reserved2[0] -> cpupage->cpu",
 * which costs 2 loads per get_cpunum(). More importantly, the TLS chain stamps
 * a writable slot in the thread's TLS; the current model has tp invariant
 * per-hart for the life of the kernel, eliminating the "tp left pointing at the
 * wrong hart after migration" failure class.
 *
 * Field-order contract:
 *   "pc_curthread" MUST be at offset 0 so code that does "ld reg, 0(tp)" to
 *   get the current thread remains one instruction.
 *   "pc_cpu" is read by get_cpunum() — its offset is exposed via the PC_CPU
 *   macro for use in inline asm.
 *
 * CPU namespace: pc_cpu is the logical CPU number, a dense index in
 * 0..num_processors-1 with the boot hart at 0. Every per-CPU array, mask and
 * runmask bit is indexed by it. The architectural hart ID (the value the
 * platform and SBI use) is hart_ids[cpu], read-only after boot; only SBI calls,
 * the PLIC context table and the FDT need it. A hart ID can be
 * sparse or large (an FU740 boots on hart 1..4; a board may number harts in
 * the thousands), so nothing is indexed by it.
 *
 * Cross-hart access: a hart looking at another CPU's per-CPU state uses
 * "pcpu_array[cpu].field". Self access dereferences tp directly.
 *
 * Storage: one "struct pcpu" per slot in "pcpu_array[PROCESSORS_MAX]", defined
 * in kernel/core/globals.c. startup_entry stamps slot 0 for the boot hart and
 * syspage_init the others before any AP starts; from then on the struct is
 * CPU-local except for the cross-CPU fields: pc_ipicmds and
 * pc_ipi_refused are written by remote senders, and pc_alive is published by
 * the CPU it describes (cpu_idle) and read by its peers.
 *
 * Required prior includes:
 *   <inttypes.h>           (uint32_t, uint64_t, uintptr_t)
 *   <stdatomic.h>          (atomic_uint)
 *
 * Struct tags only (no typedef use) so this header is includable from
 * <arch/runtime.h> — which is pulled in BEFORE <objects.h> in the normal kernel
 * translation-unit order. Consumers that want to dereference pcpu fields need
 * to include <objects.h> themselves to get thread_t/process_t/kdispatch_t as
 * typedefs.
 *
 * This header is RISC-V-specific. Arch-neutral kernel code that needs the
 * current thread should call get_curthread() via <arch/runtime.h> rather than
 * dereferencing the struct directly.
 */

#ifndef _KERNEL_ARCH_RISCV_PCPU_H
#define _KERNEL_ARCH_RISCV_PCPU_H

/* Compile-time offset macros for use in inline asm AND .S files. Kept outside
 * the __ASSEMBLY__ guard so assembly sources see them. The C-side
 * _Static_assert below pins these to the actual struct layout — if a field is
 * reordered and an asm site silently uses the wrong offset, the build fails at
 * compile time.
 */
#define PC_CURTHREAD 0
#define PC_CPU 8

#ifndef __ASSEMBLY__

#include <stddef.h>
#include <stdatomic.h>
#include <stdbool.h>

/* Forward declarations — struct tags only.  Real definitions in <objects.h>. */
struct thread_entry;   /* thread_t */
struct process_entry;  /* process_t */
struct dispatch_entry; /* kdispatch_t */
struct fault_handlers;

struct pcpu {
    /* hot fields (first cache line)
     *
     * pc_curthread MUST be offset 0. Don't reorder.
     */
    struct thread_entry *pc_curthread; /* offset 0  — current thread */
    unsigned pc_cpu;                   /* offset 8  — get_cpunum() */
    unsigned pc_in_kcall;            /* offset 12 — was in_kcall[] */
    unsigned pc_reserved16;            /* offset 16, reserved (was preempt_count,
                                          primitive removed; kept as a slot so the
                                          following first-cache-line field offsets
                                          do not shift)
                                          */
    unsigned pc_in_specret;            /* offset 20 — was in_specret[] */
    uint8_t pc_pending_preempt_prio;   /* was pending_preempt_prio[] */
    uint8_t pc_soul_alloc_override;    /* was soul_alloc_override[] */
    bool pc_alive;                     /* was alives[] */
    /* pc_kspin_depth — kspinlock nesting depth. Incremented after every
     * kspinlock_lock, decremented before every kspinlock_unlock. Only the
     * outermost unlock (depth 1 → 0) restores SIE via interrupt_enable. Without
     * this counter, an inner kspinlock_unlock would re-enable interrupts while
     * a still-held outer kspinlock expected them disabled — a SEXT firing in
     * the window between two unlocks could re-enter ready_default and
     * recursively self-deadlock on SCHED_LOCK_LOCAL. Capped at uint8_t (255) —
     * kernel hot paths nest at most ~3-4 deep.
     */
    uint8_t pc_kspin_depth;
    unsigned pc_in_kprintf;              /* was in_kprintf[] (kprintf.c) */
    struct process_entry *pc_as_prp; /* offset 32 — was as_prp[] */
    struct process_entry *pc_active_prp; /* offset 40 — was actives_prp[] */
    struct thread_entry *pc_idle_thp;    /* offset 48 — was idle_thp[] */
    uintptr_t pc_ksys_stack;             /* offset 56 — was ksys_stack[] */

    /* second cache line */
    uint32_t pc_rcu_qs;                  /* RCU-sched QS epoch */
    unsigned pc_rcu_waiting;             /* RCU-sched waiter state */
    /* RCU-sched read sections this hart has open outside a kernel call (the
     * interrupt dispatch, the idle orphan scan): rcu_sched_synchronize waits
     * for a hart with this or in_kcall nonzero. Owner hart writes
     * (rcu_sched_reader_enter/exit), any hart reads.
     */
    unsigned pc_rcu_reader;
    int pc_syscall;                      /* current syscall, or -1 */
    atomic_uint pc_ipicmds;             /* was ipicmds[] (cross-hart) */
    atomic_uint pc_tlb_flush_req;       /* requested remote sfence.vma ticket */
    atomic_uint pc_tlb_flush_done;      /* highest acked sfence.vma ticket */
    uint32_t pc_ipi_handler_count;      /* was ipi_handler_count[] */
    struct dispatch_entry *pc_dispatch; /* was percpu_dispatch[] */
    const struct fault_handlers
        *volatile pc_xfer_handlers;     /* was xfer_handlers[] */
    struct thread_entry *pc_active_fpu; /* was actives_fpu[] */
    struct thread_entry *pc_active_pcr; /* was actives_pcr[] */
    uint64_t pc_clockcycles_offset;     /* was clockcycles_offset[] */

    /* diagnostics (cold) */
    uint64_t pc_last_kernel_pc; /* was last_kernel_pc[] */
    uint64_t pc_last_scause;    /* was last_scause[] */
    volatile uint32_t pc_inject_spin_ms; /* IPI_DEBUG_SPIN: ms, UINT32_MAX = hang */
    volatile uint32_t pc_inject_hold_console; /* IPI_DEBUG_SPIN: spin under the console lock */

    /* CPU-time billing (sched_account_switch in kernel/sched/dispatch.c).
     * pc_account_stamp is the snap_time() ns at which the unbilled stretch of
     * pc_account_thp began; pc_account_thp is NULL once that stretch is closed
     * (billed for the last time before a switch) and no new one has begun.
     * Both are written only by the owner hart; pc_account_seq is the seqcount
     * (odd = update in flight) that lets another hart's clock read add the
     * live stretch to a running thread's banked running_time.
     */
    uint64_t pc_account_stamp;
    struct thread_entry *pc_account_thp;
    atomic_uint pc_account_seq;

    /* pc_timer_progress — supervisor timer interrupts this hart has taken.
     * Written only by the owner hart (relaxed fetch_add at timer-trap entry,
     * both the in-kernel and full paths); read by the neighbour-watchdog hart
     * (kernel/debug/hartwatch.c) with a relaxed load. No ordering is needed: the
     * reader only asks "did the value change", and a stale read delays a report
     * by one tick. Cross-hart rule: single writer, any reader.
     */
    atomic_ulong pc_timer_progress;
    atomic_uint pc_ipi_refused; /* IPIs sent to this CPU after it was dropped */
    uint32_t pc_block_recheck_seq; /* wait recorded below; owner hart only */

    /* A thread this hart just blocked while a kill or a cancel was pending on
     * it, pinned; kernel_exit delivers the request before it dispatches
     * anything (thread_block_recheck). Owner hart only.
     */
    struct thread_entry *pc_block_recheck;

    /* The identity (req_gen) of the request force_ready is making an unblock
     * notification for, for the length of that notification_deliver call, or
     * 0: a server that is waiting gets the notification at once, and is told
     * which request it is about (msg_unblock_received). Checked under the
     * channel lock with the request still blocked, not read at the delivery, by
     * which time the client may be in its next request. Owner hart only.
     */
    uint64_t pc_unblock_gen;

    /* The process whose address space as_switch is loading or last loaded,
     * stored, and fenced, before satp is written: a hart that is about to use a
     * translation of it shows here before it can, so a flush aimed at that
     * address space (cpu_tlb_flush_as) does not miss it. pc_as_prp is only
     * updated after the switch. Owner hart writes, any hart reads.
     */
    struct process_entry *pc_as_next;

    /* The address space as_switch is loading or last loaded, as pc_as_next
     * and pc_as_prp give its process: stored before the fence and satp write,
     * and after the switch. A flush of one address space (cpu_tlb_flush_adp)
     * reads these. Owner hart writes, any hart reads.
     */
    const void *pc_as_adp_next;
    const void *pc_as_adp;

    /* Dispatch locks this hart holds (SCHED_LOCK nesting), and the CPUs whose
     * reschedule IPIs it queued meanwhile: send_ipi posts the command bits at
     * once but leaves the SBI call to the outermost SCHED_UNLOCK, so no SBI
     * call is made with a dispatch lock held. Owner hart only.
     */
    uint64_t pc_ipi_defer;
    uint8_t pc_sched_depth;

    /* The realtime path class (enum rt_heap_ctx, kernel/include/rt-heap.h) of
     * the trap handler this hart is running, or 0 when no trap handler has
     * marked one: the kernel heap profile charges an allocation to it.
     * Owner hart only; unused without CONFIG_RT_HEAP_PROFILE.
     */
    uint8_t pc_heap_ctx;

    /* Interrupt handlers this hart is running, nested (the trap handler's
     * inkernel_intr_enter/leave). Unlike the low bits of the global inkernel,
     * which count every hart's, it says whether this hart is in one. Owner hart
     * only.
     */
    uint8_t pc_intr_depth;
    uint8_t pc_pad[5]; /* keep sizeof(struct pcpu) power-of-two */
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
/* Power-of-2 sizing lets _smpstart (arch/riscv/cpu-misc.c) index pcpu_array
 * with a single "slli + add" using __builtin_ctz(sizeof). If the struct grows
 * past the next power of 2 (current is 256), add padding to restore the
 * invariant or switch the AP boot asm to "mul".
 */
_Static_assert((sizeof(struct pcpu) & (sizeof(struct pcpu) - 1)) == 0,
               "sizeof(struct pcpu) must be a power of 2 for AP boot asm");
#endif

/* Storage: one slot per logical CPU, indexed by get_cpunum(). Definition lives in
 * kernel/core/globals.c. Allocated with PROCESSORS_MAX slots even though only
 * num_processors are live — the unused slots are zero (BSS) and unreferenced.
 *
 * Use:
 *   - self-hart:   get_pcpu()               (reads tp, no chain)
 *   - cross-hart:  &pcpu_array[remote_cpu]  (logical CPU, not hart_ids[])
 *
 * The get_pcpu() accessor is defined in <arch/runtime.h>.
 */
extern struct pcpu pcpu_array[];

/* Saved on the trap stack across each counted interrupt scope. Zero represents
 * idle, with no level or IST wake target. The IDs are copied while protected
 * by the dispatch read section.
 */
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
