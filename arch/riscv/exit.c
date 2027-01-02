/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/* RISC-V kernel_exit and the __kernel_restore sanity-check reports. */

#include <core/globals.h>
#include <rt-heap.h>
#include <stdatomic.h>
#include <cpu-inline.h>
#include <sys/storage.h>
#include <sbi.h>
#include <kexit-work.h>

/* __kernel_restore (entry.S) checks: each reports and crashes before sret, so
 * the post-mortem names the dispatch site, not where the bad context lands.
 */
void __kernel_restore_bad_ptr(CPU_REGISTERS *regs)
{
    kprintf(
        "FATAL: __kernel_restore bad ptr! a0=%p (expected kernel address)\n",
        (void *) regs);
    kprintf("  ra=%lx sp=%lx\n", (unsigned long) __builtin_return_address(0),
            (unsigned long) __builtin_frame_address(0));
    crash();
}

/* The active thread and the frame about to be restored, after a FATAL line. */
static void kernel_restore_dump(const thread_t *thp, const CPU_REGISTERS *regs)
{
    const uint64_t *r = regs->gpr;

    if (!thp)
        return;
    kprintf("  tid=%u pid=%d state=%u flags=0x%x syscall=%d\n", thp->tid,
            thp->process ? (int) thp->process->pid : -1, thp->state, thp->flags,
            thp->syscall);
    kprintf("  reg.ra=%lx reg.sp=%lx reg.gp=%lx reg.tp=%lx\n",
            (unsigned long) r[RISCV_REG_RA], (unsigned long) r[RISCV_REG_SP],
            (unsigned long) r[RISCV_REG_GP], (unsigned long) r[RISCV_REG_TP]);
    kprintf("  reg.pc=%lx reg.sstatus=%lx (SPP bit %d)\n",
            (unsigned long) regs->pc, (unsigned long) regs->sstatus,
            (regs->sstatus & SSTATUS_SPP) ? 1 : 0);
    kprintf("  reg.s0=%lx reg.s1=%lx reg.a0=%lx reg.a1=%lx reg.a2=%lx reg.a7=%lx\n",
            (unsigned long) r[RISCV_REG_FP], (unsigned long) r[RISCV_REG_S1],
            (unsigned long) r[RISCV_REG_A0], (unsigned long) r[RISCV_REG_A1],
            (unsigned long) r[RISCV_REG_A2], (unsigned long) r[RISCV_REG_A7]);
    kprintf("  trap_aux.kernel_sp=%lx kernel_tp=%lx\n",
            (unsigned long) thp->trap_aux.kernel_sp,
            (unsigned long) thp->trap_aux.kernel_tp);
}

void __kernel_restore_null_pc(CPU_REGISTERS *regs)
{
    unsigned cpu = get_cpunum();
    thread_t *thp = get_active_thread(cpu);

    kprintf("FATAL: __kernel_restore PC=0! cpu=%u thp=%p\n", cpu, (void *) thp);
    kernel_restore_dump(thp, regs);
    crash();
}

/* Bits 39-62 of sstatus are RES0: set, they mean a kernel VA was stored there. */
void __kernel_restore_bad_sstatus(CPU_REGISTERS *regs)
{
    unsigned cpu = get_cpunum();
    thread_t *thp = get_active_thread(cpu);

    kprintf("FATAL: __kernel_restore corrupted sstatus 0x%lx! cpu=%u thp=%p\n",
            (unsigned long) regs->sstatus, cpu, (void *) thp);
    kernel_restore_dump(thp, regs);
    crash();
}

/* S-mode return with sp outside the direct map or tp zero. */
void __kernel_restore_bad_smode_ctx(CPU_REGISTERS *regs)
{
    unsigned cpu = get_cpunum();
    thread_t *thp = get_active_thread(cpu);

    kprintf(
        "FATAL: __kernel_restore S-mode return with broken ctx! "
        "cpu=%u thp=%p sp=%lx tp=%lx\n",
        cpu, (void *) thp, (unsigned long) regs->gpr[RISCV_REG_SP],
        (unsigned long) regs->gpr[RISCV_REG_TP]);
    kernel_restore_dump(thp, regs);
    crash();
}

/* U-mode return with a kernel-virtual PC. */
void __kernel_restore_kernel_pc_on_u_return(CPU_REGISTERS *regs)
{
    unsigned cpu = get_cpunum();
    thread_t *thp = get_active_thread(cpu);

    kprintf(
        "FATAL: __kernel_restore U-mode return with kernel PC! "
        "cpu=%u thp=%p\n",
        cpu, (void *) thp);
    kernel_restore_dump(thp, regs);
    crash();
}

unsigned num_processors; /* set in syspage_init() */

extern void __attribute__((noreturn)) __kernel_restore(CPU_REGISTERS *regs);

/* Settle the servers a client's departure left stale on this hart (a timeout or
 * signal delivered from timer or event context, where the PI lock and the wait
 * chain are off limits). Returns whether it ran, and the caller starts over.
 * Interrupts are on while it runs and off again after.
 */
static inline bool kexit_settle_deferred(unsigned cpu)
{
    if (!__atomic_load_n(&prio_defer_pending[cpu], __ATOMIC_RELAXED))
        return false;
    interrupt_enable();
    thread_prio_run_deferred();
    interrupt_disable();
    return true;
}

/* A special return that gave the hart up to a reschedule posted on thp, which
 * the async flags below take only after special-return work: take it now, or
 * the special return gives way again. Other flags stay.
 *
 * Returns whether it rescheduled, and the caller starts over. Out of line and
 * cold: only a thread creation that met a contended scheduling claim and a
 * detach finished in the special return that stopped at a checkpoint come here,
 * and kept inline it costs the common exit registers.
 */
static bool __attribute__((noinline, cold)) kexit_specret_yield(thread_t *thp)
{
    uint8_t heap_ctx;

    ITF_CLR(thp, RTMUX_ITF_SPECRET_YIELD);
    if (!(atomic_fetch_and_explicit(
              &thp->async_flags,
              ~(unsigned) (RTMUX_ATF_TIMESLICE | RTMUX_ATF_SMP_RESCHED),
              memory_order_acquire) &
          (RTMUX_ATF_TIMESLICE | RTMUX_ATF_SMP_RESCHED)))
        return false;
    heap_ctx = rt_heap_ctx_enter(get_cpunum(), RT_HEAP_CTX_SCHED);
    resched();
    rt_heap_ctx_leave(get_cpunum(), heap_ctx);
    return true;
}

/* The same settle on a hart with no thread to run: kernel_exit about to idle,
 * or cpu_idle about to sleep after an interrupt taken in its wake window queued
 * a departure. Interrupts stay off, and the caller holds in_kcall. The settle
 * wakes and requeues through plain kspinlock pairs, whose outermost unlock
 * would turn SIE back on; hold the nesting depth across it, as the trap
 * dispatch does, so those unlocks are inner ones and SIE is still off after.
 * Returns whether it ran.
 */
bool rdecl idle_settle_deferred(unsigned cpu)
{
    if (!__atomic_load_n(&prio_defer_pending[cpu], __ATOMIC_RELAXED))
        return false;
    pcpu_array[cpu].pc_kspin_depth++;
#if defined(CONFIG_INSTRUMENTATION)
    irqoff_open(LOCK_CLASS_PRIO_DEFER);
#endif
    thread_prio_run_deferred();
#if defined(CONFIG_INSTRUMENTATION)
    irqoff_close();
#endif
    pcpu_array[cpu].pc_kspin_depth--;
    return true;
}

/* Exit the kernel (in_kcall held on entry) and resume the active thread. */
void __attribute__((noreturn)) kernel_exit(void)
{
    thread_t *thp;
    unsigned aflags;

    xfer_handler_check_exit();
    for (;;) {
        unsigned cpu = get_cpunum();
        thread_t *blocked = pcpu_array[cpu].pc_block_recheck;
        uint32_t blocked_seq = pcpu_array[cpu].pc_block_recheck_seq;

        /* A kill or a cancel was pending on the thread this hart just blocked.
         * Deliver it before anything is dispatched. On a hart with no active
         * thread interrupts stay off and the nesting depth is held, as for the
         * settle below: the delivery takes and drops kspinlocks, and a nested
         * trap would have no thread to run on.
         */
        if (blocked) {
            bool idle = !get_active_thread(cpu);

            pcpu_array[cpu].pc_block_recheck = NULL;
            if (idle) {
                interrupt_disable();
                pcpu_array[cpu].pc_kspin_depth++;
#if defined(CONFIG_INSTRUMENTATION)
                irqoff_open(LOCK_CLASS_SCHED);
#endif
            }
            thread_block_recheck(blocked, blocked_seq);
            if (idle) {
#if defined(CONFIG_INSTRUMENTATION)
                irqoff_close();
#endif
                pcpu_array[cpu].pc_kspin_depth--;
            }
        }
        /* Reaps a long grace period left queued (thread_destroy). On a hart
         * with no active thread interrupts stay off and the nesting depth is
         * held, as for the recheck above.
         */
        if (__atomic_load_n(&thread_reap_list, __ATOMIC_RELAXED)) {
            bool idle = !get_active_thread(cpu);

            if (idle) {
                interrupt_disable();
                pcpu_array[cpu].pc_kspin_depth++;
            }
            thread_reap_poll();
            if (idle)
                pcpu_array[cpu].pc_kspin_depth--;
        }
        /* A timer that fell due while the boot hart was in a kernel call is
         * expired here (clock_catch_up), not a tick later.
         */
        if (clock_catch_up_due(cpu)) {
            uint8_t heap_ctx = rt_heap_ctx_enter(cpu, RT_HEAP_CTX_TIMER);

            clock_catch_up();
            rt_heap_ctx_leave(cpu, heap_ctx);
        }
        thp = get_active_thread(cpu);
        if (!thp) {
            /* A hart about to idle settles its stale servers first. Interrupts
             * stay off: with no active thread a nested trap has no thread to
             * run on, and an idle hart has no thread to delay.
             */
            if (idle_settle_deferred(cpu))
                continue;

            /* Tail into cpu_idle on a reset stack (no growth across repeated
             * kernel_exit -> cpu_idle) with tp = &pcpu_array[cpu].
             */
            __asm__ volatile("mv tp, %0" ::"r"(&pcpu_array[cpu]));
            in_kcall_dec();
            __asm__ volatile(
                "slli t0, %0, 3\n"
                "la   t1, ksys_stack\n"
                "add  t1, t1, t0\n"
                "ld   sp, 0(t1)\n" /* sp = ksys_stack[cpu] */
                "mv   a0, %0\n"
                "tail cpu_idle\n" ::"r"((unsigned long) cpu)
                : "memory");
            __builtin_unreachable();
        }

        /* A concurrent thread_destroy may have torn down pc_curthread: abandon
         * it and idle. Do not key on reg.pc==0, which a new WAAA thread has
         * until specialret() below.
         */
        if (thp->state == STATE_DEAD || !thp->process) {
            rcu_sched_quiescent();
            set_active_thread(cpu, NULL);
            continue;
        }

        interrupt_enable();

        /* Deferred timer work timer_expiry could not do in trap context. The
         * CAS lets one hart at a time in, or idle harts livelock on the
         * clock_slock walk.
         */
        int expected = 0;
        if (timer_ops_delayed &&
            atomic_compare_exchange_strong_explicit(
                &timer_drain_busy, &expected, 1, memory_order_acq_rel,
                memory_order_acquire)) {
            uint8_t heap_ctx =
                rt_heap_ctx_enter(get_cpunum(), RT_HEAP_CTX_TIMER);

            timer_pending();
            rt_heap_ctx_leave(get_cpunum(), heap_ctx);
            atomic_store_explicit(&timer_drain_busy, 0, memory_order_release);
            if (get_active_thread(get_cpunum()) != thp)
                continue;
        }

        /* An inline sigevent readied a higher-priority thread: reschedule, or
         * a busy SCHED_FIFO thread (no async flag) strands it until the next
         * tick. Read and clear with interrupts off so a nested IRQ cannot lose
         * a raise to the clear.
         */
        interrupt_disable();
        uint8_t pend = pcpu_array[get_cpunum()].pc_pending_preempt_prio;
        pcpu_array[get_cpunum()].pc_pending_preempt_prio = 0;
        interrupt_enable();
        if (pend > thp->priority) {
            thread_t *old_act = thp;
            uint8_t heap_ctx =
                rt_heap_ctx_enter(get_cpunum(), RT_HEAP_CTX_SCHED);

            resched();
            rt_heap_ctx_leave(get_cpunum(), heap_ctx);
            if (get_active_thread(get_cpunum()) != old_act)
                continue;
        }

        /* A U-mode roottask thread must return in its own pgdir, so a
         * process_bind lasts only until this return. Nothing relies on more:
         * calls on another process take its pid or prp, and as_prp is read only
         * to enter a peer thread's address space (xfer, notification, trace).
         */
        if (thp->process && thp->process->pid == ROOTTASK_PID &&
            !(thp->reg.sstatus & SSTATUS_SPP)) {
            (void) thread_set_as_prp(thp, thp->process);
        }

        if (thp->as_prp && pcpu_array[get_cpunum()].pc_as_prp != thp->as_prp) {
            vm_ops->as(thp->as_prp, &pcpu_array[get_cpunum()].pc_as_prp);
        }
        /* A thread with no as of its own leaves satp on whatever ran last: if
         * that process is dying, drop to roottask's as here, so every hart
         * leaves a dying as within one tick without an IPI.
         */
        else if (!thp->as_prp && roottask_prp && roottask_prp->memory) {
            process_t *cur = pcpu_array[get_cpunum()].pc_as_prp;
            if (cur && cur != roottask_prp &&
                (cur->flags & RTMUX_FLG_PROC_TERMING)) {
                vm_ops->as(roottask_prp, &pcpu_array[get_cpunum()].pc_as_prp);
            }
        }

        /* thp->process is NULL if thread_destroy ran mid-fault-delivery. */
        if (thp->process &&
            pcpu_array[get_cpunum()].pc_active_prp != thp->process) {
            pcpu_array[get_cpunum()].pc_active_prp = thp->process;
            if (cpupageptr[get_cpunum()])
                cpupageptr[get_cpunum()]->pls = thp->process->pls;
        }

        /* Rare: kept out of the common exit's straight line. */
        if (__builtin_expect(thp->flags & RTMUX_FLG_THR_SPECRET_MASK, 0)) {
            /* Settle a departed loan first: special-return work such as a
             * detach gives way at its checkpoints by this priority.
             */
            if (atomic_load_explicit(&thp->async_flags, memory_order_relaxed) &
                RTMUX_ATF_PRIO_SETTLE) {
                atomic_fetch_and_explicit(&thp->async_flags,
                                          ~(unsigned) RTMUX_ATF_PRIO_SETTLE,
                                          memory_order_acquire);
                thread_prio_settle_own(thp);
            }
            if ((thp->internal_flags & RTMUX_ITF_SPECRET_YIELD) &&
                kexit_specret_yield(thp))
                continue;
            specialret(thp);
            continue;
        }

        inject_kexit_kill_window(thp);
        interrupt_disable();

        /* The last look, with interrupts off: a departure delivered since the
         * check at the top is settled before the thread resumes, and none can
         * be queued from here to the restore.
         */
        if (kexit_settle_deferred(cpu))
            continue;

        aflags = atomic_exchange_explicit(&thp->async_flags, 0,
                                          memory_order_acquire);
        if (aflags) {
            interrupt_enable();
            /* One test for both rare bits: the common exit keeps its count. */
            if (aflags & (RTMUX_ATF_CANCEL | RTMUX_ATF_PRIO_SETTLE)) {
                if (aflags & RTMUX_ATF_CANCEL) {
                    /* A cross-hart cancel becomes CANCELSELF unless the thread
                     * has disabled cancellation since (it stays pending in
                     * TLS). The as is the thread's by now unless bound
                     * elsewhere: deliver.
                     */
                    if ((thp->as_prp && thp->as_prp != thp->process) ||
                        !(tls_flags_load(thp) & PTHREAD_CANCEL_DISABLE))
                        atomic_or(&thp->flags, RTMUX_FLG_THR_CANCELSELF);
                    /* Re-post the other bits we consumed (TIMESLICE/SMP_RESCHED
                     * ride the same IPI) so the next pass still reschedules. */
                    aflags &= ~(unsigned) RTMUX_ATF_CANCEL;
                    if (aflags)
                        atomic_fetch_or_explicit(&thp->async_flags, aflags,
                                                 memory_order_release);
                    continue;
                }
                thread_prio_settle_own(thp); /* loops below */
            }
            if (aflags & (RTMUX_ATF_TIMESLICE | RTMUX_ATF_SMP_RESCHED)) {
                thread_t *old_act = thp;
                uint8_t heap_ctx = rt_heap_ctx_enter(cpu, RT_HEAP_CTX_SCHED);

                resched();
                rt_heap_ctx_leave(cpu, heap_ctx);
                /* Loop only on a change (else the tick re-arms the flag for
                 * ever) or new special-return work (an RLIMIT_CPU KILLSELF).
                 */
                if (get_active_thread(cpu) != old_act ||
                    (thp->flags & RTMUX_FLG_THR_SPECRET_MASK))
                    continue;
            }
            if (aflags &
                ~(unsigned) (RTMUX_ATF_TIMESLICE | RTMUX_ATF_SMP_RESCHED))
                continue;
            /* Interrupts have been on since the exchange, and one taken
             * meanwhile left only its marks: look again with them off, which
             * they stay until the sret. A timeslice mark alone does not loop,
             * as the tick re-arms it, nor a due boot-hart timer: each catch-up
             * can leave the next deadline due, and looping on it would hold
             * the thread here for as long as timers keep falling due; the
             * re-armed timer expires it.
             */
            interrupt_disable();
            if (kexit_work_pending(thp, cpu, RTMUX_ATF_TIMESLICE, false))
                continue;
        } else if ((thp->flags & RTMUX_FLG_THR_SPECRET_MASK) ||
                   pcpu_array[cpu].pc_pending_preempt_prio > thp->priority) {
            /* The common exit, with interrupts off since the exchange: a kill
             * marked since the special-return check before its IPI (a fault
             * marks every sibling, then sends the IPIs), or an inline wake's
             * preemption since the preemption check, raised by an interrupt
             * that left no async mark. A due boot-hart timer waits for its
             * re-armed interrupt.
             */
            continue;
        }
        break;
    }

    /* The interrupt the wait it returns from took is the thread's now
     * (interrupt_heir_replay). Only a user-mode thread can hold the marker:
     * the only S-mode threads are the idle threads, which never call
     * interrupt_wait. A return bypassing this function clears it in the trap
     * handler.
     */
    if (!(thp->reg.sstatus & SSTATUS_SPP) &&
        (thp->internal_flags & RTMUX_ITF_INTR_WOKEN))
        ITF_CLR(thp, RTMUX_ITF_INTR_WOKEN_ALL);

    /* Lazy FP: only a thread whose context is still live in this hart's
     * registers resumes with FP on; any other gets FS=Off and fpu_first_use
     * loads it, so no f0-f31/fcsr leak between threads.
     */
    if (!(thp->reg.sstatus & SSTATUS_SPP)) {
        unsigned cpu = get_cpunum();

        if (!(thp->fpudata && pcpu_array[cpu].pc_active_fpu == thp &&
              FPUDATA_CPU(thp->fpudata) == cpu))
            thp->reg.sstatus &= ~(uint64_t) SSTATUS_FS;
    }

    if (cpupageptr[get_cpunum()])
        cpupageptr[get_cpunum()]->tls = thp->un.lcl.tls;

    /* tp: the user TLS pointer for U-mode, this hart's pcpu for S-mode. A
     * U-mode thread's next trap takes its pcpu from trap_aux.kernel_tp.
     */
    if (!(thp->reg.sstatus & SSTATUS_SPP)) {
        thp->reg.gpr[RISCV_REG_TP] = (uint64_t) thp->un.lcl.tls;
        inject_note_user_return(thp);
    } else {
        unsigned cpu = get_cpunum();
        thp->reg.gpr[RISCV_REG_TP] = (uint64_t) &pcpu_array[cpu];
    }

    /* trap.S reads these at fixed offsets past the save area sscratch names. */
    {
        unsigned cpu = get_cpunum();
        chk_kernel_sp((uintptr_t) ksys_stack[cpu],
                      "ksys_exit:trap_aux.kernel_sp");
        thp->trap_aux.kernel_sp = (uint64_t) ksys_stack[cpu];
        thp->trap_aux.kernel_tp = (uint64_t) &pcpu_array[cpu];
    }

    if (!(thp->reg.sstatus & SSTATUS_SPP))
        rcu_sched_quiescent();

    in_kcall_dec();

    if ((thp->reg.sstatus & SSTATUS_SPP) &&
        thp->reg.gpr[RISCV_REG_TP] < 0xffffffc000000000UL) {
        sbi_ecall_console_puts(
            "FATAL ksys_exit: S-mode thread with user tp\r\n");
        crash();
    }

    /* Sets sscratch = &thp->reg on a U-mode return. */

    __kernel_restore(&thp->reg);
}
