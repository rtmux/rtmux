/* SPDX-License-Identifier: Apache-2.0 */
#include <core/globals.h>
#include <rt-heap.h>
#include <stdatomic.h>
#include <sys/storage.h>
extern void aarch64_idle_enter(unsigned, uintptr_t) __attribute__((noreturn));
extern void aarch64_restore(CPU_REGISTERS *, uintptr_t)
    __attribute__((noreturn));
extern _Atomic int timer_drain_busy;

/* Settle the servers a client's departure left stale on this hart (a timeout or
 * signal delivered from timer or event context, where the PI lock and the wait
 * chain are off limits).
 *
 * Returns whether it ran, and the caller starts over. Interrupts are on while
 * it runs and off again after.
 */
static inline bool kexit_settle_deferred(unsigned cpu)
{
    if (!atomic_load_explicit(&prio_defer_pending[cpu], memory_order_relaxed))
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
 * would turn IRQs back on; hold the nesting depth across it, as the trap
 * dispatch does, so those unlocks are inner ones and IRQs is still off after.
 * Returns whether it ran.
 */
bool rdecl idle_settle_deferred(unsigned cpu)
{
    if (!atomic_load_explicit(&prio_defer_pending[cpu], memory_order_relaxed))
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

void __attribute__((noreturn)) kernel_exit(void)
{
    thread_t *thp;
    unsigned aflags;
    unsigned loop_count = 0;

    xfer_handler_check_exit();
    for (;;) {
        interrupt_disable();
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

            /* No runnable thread (block() cleared actives[cpu]). Re-enter
             * cpu_idle, which will pick a thread from the dispatch queue. Reset
             * the stack to the per-CPU kernel stack top to prevent stack growth
             * from repeated kernel_exit → cpu_idle transitions. Set tp =
             * &pcpu_array[cpu] before tail-calling cpu_idle so get_cpunum()
             * reads pc_cpu at offset PC_CPU(tp).
             */
            in_kcall_dec();
            aarch64_idle_enter(cpu, ksys_stack[cpu]);
            __builtin_unreachable();
        }

        /* pc_curthread may be a thread that a concurrent thread_destroy on
         * another hart tore down while it was still THIS CPU's current thread.
         * Once process is NULL, restoring it cannot be valid; once object_free
         * recycles the soul, state is zeroed to STATE_DEAD and reg.pc may be 0.
         * Abandon it and loop: the !thp branch above tail-calls cpu_idle, which
         * picks the next runnable thread. Do not key on reg.pc==0 — a
         * freshly-created WAAA thread has pc==0 until specialret() below sets
         * it up. Single-writer preserved: this CPU only ever writes its own
         * pc_curthread.
         */
        if (thp->state == STATE_DEAD || !thp->process) {
            rcu_sched_quiescent();
            set_active_thread(cpu, NULL);
            continue;
        }

        if (++loop_count > 100) {
            loop_count = 0;
        }

        /* If no thread is active (block() found nothing runnable), decrement
         * the in-kernel counter and return to the cpu_idle loop.
         */
        if (!thp) {
            in_kcall_dec();
            cpu_idle(cpu);
            __builtin_unreachable();
        }

        /* The "this CPU is doing kernel work" signal is in_kcall[], which the
         * trap-entry handler maintains; there is no separate in-kernel flag
         * word to update here.
         */
        interrupt_enable();

        /* Sigevents deliver inline from their producer, so there is no
         * pending-event queue to drain here. mark_running()'s active changes
         * are picked up at the top of the loop on the next iteration (continue
         * path below).
         */

        /* Drain deferred timer-pending work. timer_expiry in trap context
         * cannot safely call timer_pending() (which expects INKERNEL_NOW); it
         * sets timer_ops_delayed instead. Here we're in kernel extension
         * context with INKERNEL_NOW set, so the call is safe. timer_pending()
         * clears timer_ops_delayed at its top.
         *
         * CAS-claim ensures at most one hart enters timer_pending()
         * concurrently — without it, every idle hart races into the
         * clock_slock-protected queue walk and livelocks on the
         * interrupt_disable/release sequence inside timer_pending.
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

        /* Consume this CPU's pending-preempt-prio sentinel, set when an inline
         * sigevent (a timer fire or a device IRQ during the trap we are
         * exiting) made a higher-priority thread runnable. If it outranks the
         * thread we were about to resume, reschedule so it actually dispatches:
         * without this a busy SCHED_FIFO thread, which carries no timeslice or
         * resched async flag of its own, resumes and strands the readied
         * higher-priority thread on the run queue until the next tick, so an
         * interrupt-driven wake fails to preempt it. Read and clear with
         * interrupts off so a nested IRQ cannot raise the sentinel between the
         * two and lose it to the clear; resched() then runs with interrupts
         * enabled, the same context the timeslice path below uses.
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

        /* Roottask runs at low VA in its own pgdir; switching TTBR0 away from
         * that pgdir would lose roottask text entirely and the next EL0 fetch
         * would fault. So for EL0 returns of ROOTTASK threads, force as_prp
         * back to act's own process so TTBR0 stays at roottask. Kexts that need
         * to operate on a bound as must do the temporary TTBR0 switch
         * themselves (xfer paths already do this). A process_bind by a EL0
         * roottask thread therefore lasts only until this return: the next
         * kernel call starts with as_prp naming roottask again. Nothing relies
         * on more: every kernel call that works on another process takes its
         * pid or prp as an argument, and the kernel reads a thread's as_prp
         * only to switch into the address space a peer thread runs in (xfer,
         * notification, trace), never as the target of roottask's own call.
         */
        if (thp->process && thp->process->pid == ROOTTASK_PID &&
            (thp->reg.pstate & 15) == 0) {
            (void) thread_set_as_prp(thp, thp->process);
        }

        /* Address space switch */
        if (thp->as_prp && pcpu_array[get_cpunum()].pc_as_prp != thp->as_prp) {
            vm_ops->as(thp->as_prp, &pcpu_array[get_cpunum()].pc_as_prp);
        }

        /* Autonomous dead-as drop.
         *
         * When we resume a thread with NO as of its own (the idle or a kernel
         * thread) the code above leaves TTBR0 pointing at whatever process ran
         * here last. If that process is now being torn down, we'd keep its
         * dying pgdir loaded, forcing the shutdown path to chase us off it with
         * a cross-hart IPI. Instead, drop to the long-lived roottask as HERE,
         * in our own context, on the way out of every trap. The timer interrupt
         * guarantees this path runs on every hart regardless of IPI delivery,
         * so a dying as is relinquished within one tick and the teardown's "is
         * anyone still on the dying as?" check clears on its own. roottask's
         * pgdir is never freed during normal operation; the kernel is mapped
         * high-half in every as, so execution continues seamlessly.
         */
        else if (!thp->as_prp && roottask_prp && roottask_prp->memory) {
            process_t *cur = pcpu_array[get_cpunum()].pc_as_prp;
            if (cur && cur != roottask_prp &&
                (cur->flags & RTMUX_FLG_PROC_TERMING)) {
                vm_ops->as(roottask_prp, &pcpu_array[get_cpunum()].pc_as_prp);
            }
        }

        /* Process switch — update actives_prp and PLS.
         *
         * thp->process can be NULL if thread_destroy ran on this thread
         * mid-fault-delivery (the thread is on its way out but was still the
         * active for this CPU when we re-entered kernel_exit). Skip the update
         * in that case — actives_prp will be refreshed on the next dispatch
         * pick. Without this guard the deref of thp->process->pls below
         * NULL-deref's at offset 0x58.
         */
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

        interrupt_disable();

        /* The last look, with interrupts off: a departure delivered since the
         * check at the top is settled before the thread resumes, and none can
         * be queued from here to the restore.
         */
        if (kexit_settle_deferred(cpu))
            continue;

        /* Atomically read and clear async flags */
        aflags = atomic_exchange_explicit(&thp->async_flags, 0,
                                          memory_order_acquire);
        if (aflags) {
            interrupt_enable();
            if (aflags & RTMUX_ATF_CANCEL) {
                /* A cancel posted by another hart. Turn it into the owner-side
                 * special return that redirects to the cancel stub, unless the
                 * thread has disabled cancellation since the canceller read it:
                 * something else woke it first and it went on to disable. The
                 * cancel stays pending in its TLS for the enable to act on. The
                 * address space is the thread's by now (tls_flags_load), unless
                 * it is bound to another process's: then deliver.
                 */
                if ((thp->as_prp && thp->as_prp != thp->process) ||
                    !(tls_flags_load(thp) & PTHREAD_CANCEL_DISABLE))
                    atomic_or(&thp->flags, RTMUX_FLG_THR_CANCELSELF);

                /* Re-post the other bits we consumed (TIMESLICE/SMP_RESCHED
                 * ride the same IPI) so the next pass still reschedules.
                 */
                aflags &= ~(unsigned) RTMUX_ATF_CANCEL;
                if (aflags)
                    atomic_fetch_or_explicit(&thp->async_flags, aflags,
                                             memory_order_release);
                continue;
            }
            if (aflags & RTMUX_ATF_PRIO_SETTLE)
                thread_prio_settle_own(thp);
            if (aflags & (RTMUX_ATF_TIMESLICE | RTMUX_ATF_SMP_RESCHED)) {
                thread_t *old_act = thp;
                uint8_t heap_ctx = rt_heap_ctx_enter(cpu, RT_HEAP_CTX_SCHED);

                resched();
                rt_heap_ctx_leave(cpu, heap_ctx);

                /* Only loop if actives[] actually changed (otherwise the timer
                 * tick just re-arms the same flag endlessly), or if resched
                 * left this thread special-return work: an RLIMIT_CPU stop
                 * marks it KILLSELF, and the kill is taken now, not after the
                 * thread has run on in user mode to its next interrupt.
                 */
                if (get_active_thread(cpu) != old_act ||
                    (thp->flags & RTMUX_FLG_THR_SPECRET_MASK))
                    continue;
            }
            /* Other async flags (not timeslice): always recheck */
            if (aflags &
                ~(unsigned) (RTMUX_ATF_TIMESLICE | RTMUX_ATF_SMP_RESCHED))
                continue;
        }

        break;
    }

    /* The thread resumes in user mode with no kill left to take: an interrupt
     * the wait it returns from took is the thread's now, and an exit hands
     * nothing on for it (interrupt_heir_replay).
     *
     * Only user mode is cleared, because only a user-mode thread can hold the
     * marker here: a blocking interrupt_wait returns through this function
     * (ksys_interrupt_wait returns ENOERROR), as can a non-blocking one when a
     * reschedule is pending, so an EL1 caller would keep it, but no EL1 thread
     * makes that call in the tree. The only EL1 threads are the idle threads of
     * the kernel thread process, one per CPU, which call interrupt_wait never
     * (the boot CPU's idle thread starts the clock through the in-kernel
     * privileged call, and that attachment is a handler, which wakes no
     * thread); roottask runs in user mode (kernel/init/roottask.c), and so does
     * the loader thread of a loading process (thread_create enters user mode
     * for the loader path). A process-wide thread attachment is made by a
     * kernel call of a user-mode thread, and a user-mode caller's saved pstate
     * selects EL0t. A return that bypasses this function clears the marker at
     * the direct return of the trap handler.
     */
    if ((thp->reg.pstate & 15) == 0 &&
        (thp->internal_flags & RTMUX_ITF_INTR_WOKEN))
        ITF_CLR(thp, RTMUX_ITF_INTR_WOKEN_ALL);

    /* FP/SIMD state is switched eagerly: context.S saves and restores
     * q0-q31, fpsr and fpcr. boot.S enables access through cpacr_el1;
     * there is no first-use trap or per-CPU FP owner.
     */
    if (cpupageptr[get_cpunum()])
        cpupageptr[get_cpunum()]->tls = thp->un.lcl.tls;
    thp->reg.tls = (uintptr_t) thp->un.lcl.tls;
    if ((thp->reg.pstate & 15) == 0)
        rcu_sched_quiescent();
    in_kcall_dec();
    aarch64_restore(&thp->reg, ksys_stack[get_cpunum()]);
}
