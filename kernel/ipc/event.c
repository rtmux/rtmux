/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <core/globals.h>
#ifdef CONFIG_DEBUG_INJECT
#include <private/inject.h>
#endif

/* RTMux direct notification delivery.
 *
 * Sigevent producers (PLIC trap, STIMER trap, timer_activate kernel extension,
 * trace events) deliver inline via sigevent_deliver_inline() — there is no
 * softirq, workqueue, deferred intrevent queue, free-list, or drain.
 * Cross-references:
 *   - arch/riscv/trap-handler.c PLIC + STIMER branches
 *   - kernel/time/timer-core.c timer_fire + timer_activate
 *   - kernel/trace/core.c trace event delivery
 *
 * This file provides:
 *   - sigevent_deliver_inline() — the producer-facing helper.
 *   - sigevent_exe() — the per-sigev_notify dispatcher; also used
 *     by sync event delivery.
 *   - sigevent_proc() — process-level sigevent validation.
 *   - sigevent_notification_roottask() — direct kernel→roottask notification
 * path.
 *   - intrevent_flush() — cross-CPU wait for in-flight IRQs to
 *     complete (an INKERNEL_INTRMASK spin).
 *   - intrevent_preemption() — preempt-signal entry from
 *     clock_handler; writes per-CPU pending_preempt_prio.
 */


/* intrevent_preemption — signal "a higher-priority thread is now ready, please
 * preempt the current kernel extension mid-loop if it's a long-running one."
 * Called from clock_handler when the time- slice expires and a different thread
 * should run.
 *
 * Writes this CPU's pcpu_array[cpu].pc_pending_preempt_prio; NEED_PREEMPT (in
 * macros.h) reads it. Parameters:
 *   prio : priority of the now-ready thread (clamped to 0xFF)
 */
void intrevent_preemption(unsigned prio)
{
    if (!kopt.nopreempt) {
        unsigned cpu = get_cpunum();
        if (prio > 0xFF)
            prio = 0xFF;
        if ((uint8_t) prio > pcpu_array[cpu].pc_pending_preempt_prio)
            pcpu_array[cpu].pc_pending_preempt_prio = (uint8_t) prio;
    }
}


/* End thp's wait for a SIGEV_UNBLOCK event: a sleep ends with no error, any
 * other wait with ETIMEDOUT. With wait_seq, only the wait of that wake_seq
 * (thread_wake_seq) ends, and a thread woken since is left alone: a timeout
 * timer's fire is delivered after its wheel lock is dropped, and the wait it
 * was armed for may have ended and the thread entered a later one meanwhile.
 * Without, whatever wait thp is in now ends.
 *
 * Returns false when the event found its wait over and woke nothing: a sleep
 * claimed by another waker, or a bound wait thp has left. A bound wait that
 * another hart ends under its own lock after this entry check still counts as
 * woken.
 */
static bool sigevent_unblock(const struct sigevent *evp,
                             thread_t *thp,
                             const uint32_t *wait_seq)
{
    uint32_t seq = wait_seq ? *wait_seq : thread_wake_seq(thp);

    /* A fire for a wait that is over leaves the thread's later wait alone. */
    if (wait_seq && thread_wake_seq(thp) != seq)
        return false;

    /* a critical unblock event seems unlikely, but wth. */
    if (evp->sigev_notify & SIGEV_FLAG_CRITICAL)
        CRITICAL_MARK_THREAD(thp);

    if (thp->state == STATE_NANOSLEEP) {
        /* force_ready may end the same sleep on another hart. A claim lost to
         * an older sequence means the sleep this timer was for has ended
         * already.
         */
        if (!thread_wake_claim_blocked(thp, seq, STATE_NANOSLEEP,
                                       THREAD_WAIT_SLEEP))
            return false;
        ready(thp);
    } else {
        /* The expiry of a reply wait armed with RTMUX_TIMEOUT_NO_UNBLOCK ends
         * it now, without waiting for the server to answer an unblock
         * notification. An unbound SIGEV_UNBLOCK (no wait_seq) is not that
         * timeout and keeps the notification.
         */
        unsigned err = ETIMEDOUT;

        if (wait_seq && (thp->timeout_flags & RTMUX_TIMEOUT_NO_UNBLOCK))
            err |= _FORCE_NO_UNBLOCK | _FORCE_LOCAL_TIMEOUT;
        if (wait_seq)
            (void) force_ready_wait(thp, err, seq);
        else
            force_ready(thp, err);
    }
    return true;
}

/* Whether a user-supplied evp is one an inline delivery from trap or
 * timer-expiry context can carry out: no undefined notify bit, and a kind it
 * handles. SIGEV_THREAD cannot be created there, and the signal kinds,
 * SIGEV_INTR and unknown kinds are dropped, so an interrupt attachment or timer
 * armed with one would succeed and its event never arrive.
 */
bool sigevent_inline_ok(const struct sigevent *evp)
{
    if ((unsigned) evp->sigev_notify &
        ~(unsigned) (SIGEV_TYPE_MASK | SIGEV_FLAG_CRITICAL))
        return false;
    switch (SIGEV_GET_TYPE(evp)) {
    case SIGEV_NONE:
    case SIGEV_NOTIFICATION:
    case SIGEV_UNBLOCK:
        return true;
    default:
        return false;
    }
}

/* Check at registration that a SIGEV_NOTIFICATION event names a connection of
 * the calling process that holds the endpoint send right, on a channel that
 * takes notifications (not a global one), so a timer, timeout or interrupt
 * event is not accepted only to be dropped at every delivery. Opens a
 * connobj_rcu read section before lookup_connect, which looks the slot up under
 * vec_slock, so the connection and channel read here cannot be freed by a
 * concurrent _channel_destroy. The section is closed here, as in
 * sigevent_register_check, so a caller's own guard stays balanced.
 * Return value: EOK for any other kind or a deliverable target, EBADF for a
 * missing connection or send right, EINVAL for a global channel.
 */
int rdecl sigevent_notification_target(const struct sigevent *evp)
{
    connect_t *cop;
    channel_t *chp;
    int status;

    if (SIGEV_GET_TYPE(evp) != SIGEV_NOTIFICATION)
        return EOK;
    lookup_rcvid_open();
    if (!(cop = lookup_connect((unsigned) evp->sigev_coid)) ||
        cop->type != TYPE_CONNECTION ||
        (__atomic_load_n(&cop->rights, __ATOMIC_RELAXED) &
         RTMUX_CAP_ENDPOINT_SEND) == 0 ||
        !(chp = __atomic_load_n(&cop->channel, __ATOMIC_ACQUIRE)))
        status = EBADF;
    else
        status = chp->flags & RTMUX_FLG_CHF_GLOBAL ? EINVAL : EOK;
    lookup_rcvid_release();
    return status;
}

/* sigevent_deliver_inline — helper for the direct-from-trap notification
 * delivery model. Called from:
 *   - arch/riscv/trap-handler.c PLIC branch (per attached
 *     interrupt_t of INTR_KIND_EVENT, via the registered itp->event;
 *     an INTR_KIND_THREAD wake is inlined there).
 *   - arch/riscv/trap-handler.c STIMER branch (via
 *     timer-core.c::timer_fire).
 *   - kernel/time/timer-core.c::timer_activate (kernel extension context —
 *     past-deadline absolute timer).
 *
 * Calls sigevent_exe(evp, target, 1) directly — sigevent_exe handles every
 * sigev_notify kind correctly:
 *   - SIGEV_UNBLOCK → ready() or force_ready(ETIMEDOUT).
 *   - SIGEV_NOTIFICATION → notification_deliver() (channel_slock).
 *   - SIGEV_NONE  → no-op (or timer_pending() for the idle thread).
 *   - SIGEV_THREAD → sigevent_exe checks INKERNEL_NOW and returns -1
 *     when called from trap context (skipping thread_create), so it is
 *     dropped here.  This is fine because SIGEV_THREAD is rejected at
 *     registration (__interrupt_attach_event and ksys_timer_* return EINVAL),
 *     so it cannot reach trap context via these producers.
 *   - SIGEV_SIGNAL* — already EINVAL (no-signal rule in RTMux).
 *
 * Invariants the caller must honour:
 *   1. INKERNEL_NOW is NOT set in trap context.  notification_deliver
 *      observes that and uses the buffered (atomic_or
 *      RTMUX_FLG_THR_NOTIFICATION) path — no user-page touch, no fault risk.
 *      In kernel extension context (timer_activate of a past-deadline absolute
 *      timer) INKERNEL_NOW IS set; the inline xfer path is correct.
 *   2. No lock is held at entry.  Downstream lock acquisitions
 *      (sched_slock via ready/force_ready, channel_slock via
 *      notification_deliver, chain locks via force_ready STATE_CONDVAR/
 *      MUTEX/SEM) are rank-disjoint from the trap-entry state.
 */
void sigevent_deliver_inline(const struct sigevent *evp,
                             thread_t *target,
                             int reserved)
{
    sigevent_deliver_wait(evp, target, reserved, NULL);
}

/* sigevent_deliver_wait — sigevent_deliver_inline for an event bound to one
 * wait of target: with wait_seq, a SIGEV_UNBLOCK ends only the wait of that
 * wake_seq (sigevent_unblock). The timer expiry delivers a thread timeout's
 * fire through it. A bound fire whose wait is over wakes nothing and leaves the
 * preempt-sentinel alone.
 */
void sigevent_deliver_wait(const struct sigevent *evp,
                           thread_t *target,
                           int reserved,
                           const uint32_t *wait_seq)
{
    if (!evp || !target)
        return;
    if (wait_seq && SIGEV_GET_TYPE(evp) == SIGEV_UNBLOCK) {
        if (!sigevent_unblock(evp, target, wait_seq))
            return;
    } else {
        (void) sigevent_exe(evp, target, 1, reserved);
    }

    /* Preempt-sentinel: bump this CPU's pending_preempt_prio if the wake just
     * made a higher-priority thread runnable. Long-running kernel extension
     * loops on this hart (xfer copy, timer batch fire, ext/misc and ext/debug
     * iteration) consult NEED_PREEMPT each iteration and KCALL_RESTART when
     * they see a pending preemption, yielding to the dispatch.
     * Single-writer-by-cpu (this trap on this hart only writes this hart's
     * slot), no atomic needed.
     */
    {
        unsigned cpu = get_cpunum();
        uint8_t prio = target->priority;
        if (prio > pcpu_array[cpu].pc_pending_preempt_prio)
            pcpu_array[cpu].pc_pending_preempt_prio = prio;
    }
}

#ifdef INTR_CONTEXT_DIAGNOSTICS
extern _Atomic uint64_t stimer_intr_count[];

/* Rows are sampled independently. A zero timer delta means no observed guest
 * timer entries in the interval. Write each line directly to the SBI console so
 * a busy kprintf lock cannot hold up the existing timeout action.
 */
static void intrevent_flush_report(uint64_t waited,
                                   uint64_t baseline_ticks,
                                   const uint64_t *baseline)
{
    char line[192];
    int len =
        ksnprintf(line, sizeof line,
                  "\nintrevent_flush: cpu=%u inkernel=0x%x waited_ticks=%lu "
                  "timer_baseline_ticks=%lu ticks_per_sec=%lu\n",
                  get_cpunum(), (unsigned) get_inkernel(),
                  (unsigned long) waited, (unsigned long) baseline_ticks,
                  (unsigned long) qtimeptr->cycles_per_sec);
    con_write(line, (size_t) len);
    for (unsigned cpu = 0; cpu < num_processors; ++cpu) {
        struct intr_context ctx;
        long delta = -1;

        if (baseline_ticks)
            delta = (long) (atomic_load_explicit(&stimer_intr_count[cpu],
                                                 memory_order_relaxed) -
                            baseline[cpu]);
        if (intr_context_sample(cpu, &ctx))
            len = ksnprintf(line, sizeof line,
                            "  cpu%u intr_nest=%u level=%ld ist_pid=%d "
                            "ist_tid=%ld timer_delta=%ld\n",
                            cpu, ctx.depth, (long) ctx.level_plus_one - 1,
                            ctx.ist_tid ? ctx.ist_pid : -1,
                            ctx.ist_tid ? (long) ctx.ist_tid : -1, delta);
        else
            len = ksnprintf(
                line, sizeof line,
                "  cpu%u interrupt context updating timer_delta=%ld\n", cpu,
                delta);
        con_write(line, (size_t) len);
    }
}
#endif

/* intrevent_flush — wait for in-flight IRQ handlers on remote CPUs to exit so
 * the caller can safely destroy state the IRQ path touches (thread_t,
 * interrupt_t). Called from thread_destroy (lifecycle.c), the stamped-dead
 * teardown in exit_destroy_threads (exit.c), interrupt_detach_owned (owner.c)
 * and interrupt_reap (core.c).
 *
 * Spins on the cross-CPU INKERNEL_INTRMASK bit.
 */
void intrevent_flush(void)
{
#if CONFIG_PROCESSORS_MAX > 1
#ifndef NDEBUG
    /* The hardware time counter keeps running during a minimal timer IRQ. */
    const uint64_t ticks_per_sec = qtimeptr->cycles_per_sec;
    uint64_t start = r_time();
#ifdef INTR_CONTEXT_DIAGNOSTICS
    uint64_t baseline[CONFIG_PROCESSORS_MAX];
    uint64_t baseline_ticks = 0;
    unsigned long long inj_token = inject_stall_token();
#endif
#endif
    for (;;) {
        MEM_BARRIER_RW();
        if ((get_inkernel() & INKERNEL_INTRMASK) == 0)
            break;

        /* Briefly enable interrupts during the spin so pending IPIs (notably
         * IPI_CRASH from a sibling that has crashed) can deliver as traps.
         * Re-disable immediately to match the surrounding kernel-state
         * expectations.
         */
        interrupt_enable();
        interrupt_disable();
#ifndef NDEBUG
        uint64_t waited = r_time() - start;
#ifdef INTR_CONTEXT_DIAGNOSTICS
        if (!baseline_ticks && waited > ticks_per_sec / 2 &&
            waited <= ticks_per_sec) {
            for (unsigned cpu = 0; cpu < num_processors; ++cpu)
                baseline[cpu] = atomic_load_explicit(&stimer_intr_count[cpu],
                                                     memory_order_relaxed);
            baseline_ticks = waited;
        }
#endif
        if (waited > ticks_per_sec) {
#ifdef INTR_CONTEXT_DIAGNOSTICS
            /* Give an overlapping injected stall a fresh one-second budget. */
            if (inject_stall_overlapped(inj_token)) {
                inj_token = inject_stall_token();
                start = r_time();
                baseline_ticks = 0;
                continue;
            }
            intrevent_flush_report(waited, baseline_ticks, baseline);
#endif
            crash();
        }
#endif
    }
#endif
}


/* sigevent_exe — execute a sigevent against a target thread.
 *
 * Dispatches on sigev_notify kind (SIGEV_NONE / SIGEV_THREAD /
 * SIGEV_NOTIFICATION / SIGEV_UNBLOCK; signal kinds and SIGEV_INTR are rejected:
 * an interrupt thread is woken by interrupt_attach_thread's inline wake in the
 * trap handler, and nothing sends it SIGEV_INTR as an event), either delivering
 * the event or just validating it. May be called directly from an interrupt
 * handler. Parameters:
 *   evp      : the sigevent to execute
 *   thp      : target thread
 *   deliver  : non-zero to actually deliver, zero to validate only
 *   reserved : non-zero when the source reserved a notification soul, so a
 *              SIGEV_NOTIFICATION delivery uses the allocation-free reserve
 * Return value: EOK on success, -1 if delivery must be deferred (called
 *               from interrupt context for a kind that needs allocation),
 *               or an errno.
 */
int rdecl sigevent_exe(const struct sigevent *evp,
                       thread_t *thp,
                       int deliver,
                       int reserved)
{
    return sigevent_exe_limit(evp, thp, deliver, reserved, NUM_PRI - 1);
}

/* sigevent_exe_limit: sigevent_exe with a ceiling on the priority a
 * notification is delivered at, whatever it names or resolves to (a -1 takes
 * that of the receiver's process, which the event's sender does not choose).
 * limit : the highest priority; 0 is taken as 1, since 0 is never delivered
 */
int rdecl sigevent_exe_limit(const struct sigevent *evp,
                             thread_t *thp,
                             int deliver,
                             int reserved,
                             unsigned limit)
{
    connect_t *cop;
    channel_t *chp;
    process_t *prp;
    int status;
    unsigned prio;

    switch (SIGEV_GET_TYPE(evp)) {
    case SIGEV_NONE:
        if (thp == vector_lookup(&kernel_threads_prp->threads, 0)) {
            if (!(get_inkernel() & INKERNEL_NOW)) {
                /* If we're being invoked by an interrupt handler, we must queue
                 * the event - timer_pending() needs to be able to free memory.
                 */
                return -1;
            }

            /* If the thread that signaled the event is the idle thread, that
             * was an indicator that we have pending timer operations that need
             * to be dealt with.
             */
            timer_pending();
        }
        break;

    case SIGEV_SIGNAL_THREAD:
    case SIGEV_SIGNAL:
        /* Signal events removed — use SIGEV_NOTIFICATION instead */
        return EINVAL;

    case SIGEV_THREAD:
        if (thp->process->flags & RTMUX_FLG_PROC_DESTROYALL) {
            return EBUSY;
        }
        if (!(get_inkernel() & INKERNEL_NOW)) {
            /* If we're being invoked by an interrupt handler, we must queue the
             * event - thread_create() might need to allocate memory.
             */
            return -1;
        }
        if (!deliver ||
            (status = thread_create(thp, thp->process, evp,
                                    evp->sigev_notify & SIGEV_FLAG_CRITICAL
                                        ? THREAD_CREATE_CRITICAL_FLAG
                                        : 0,
                                    NULL)) == ENOERROR) {
            status = EOK;
        }
        return status;

    case SIGEV_NOTIFICATION: {
        vector_t *vec;
        unsigned coid = (unsigned) evp->sigev_coid;

        prp = thp->process;
        vec = &prp->fdcons;
        if (coid & RTMUX_SIDE_CHANNEL) {
            coid &= ~RTMUX_SIDE_CHANNEL;
            vec = &prp->chancons;
        }

        /* No vec_slock here (an interrupt handler may deliver), so the slot is
         * read as a lock-free lookup must; a flagged (close-on-exec) connection
         * still counts.
         */
        cop = vector_lookup2(vec, coid);

        if (!cop || cop->type != TYPE_CONNECTION) {
            return ESRCH;
        }

        /* Re-check the connection's send right at delivery, not only when the
         * sigevent was registered, so a client that armed a notification and
         * then had its send right revoked (RTMUX_FLG_COF_REVOKE_SEND through
         * connect_flags) stops delivering. This closes the register-then-revoke
         * window. cop->rights is cleared with an atomic on the revoke path, so
         * read it with one here.
         */
        if ((__atomic_load_n(&cop->rights, __ATOMIC_RELAXED) &
             RTMUX_CAP_ENDPOINT_SEND) == 0) {
            return EPERM;
        }
        if (!(chp = cop->channel)) {
            return EBADF;
        }

        /* A global channel has no process (whose priority a -1 below would
         * read) and takes no notification; notification_deliver refuses it too.
         */
        if (chp->flags & RTMUX_FLG_CHF_GLOBAL)
            return ENOSYS;

        /* A code outside the user range on another process's channel is refused
         * here too, not only at registration: the connection may name another
         * channel by now. The kernel's own events (sigevent_proc) carry its
         * codes to roottask.
         */
        if (notification_code_foreign(chp, prp, evp->sigev_code))
            return EINVAL;

        if (deliver) {
            /* A -1 notification priority means use the priority of the
             * *process* of the receiver. The receiver sets that for itself, so
             * without RTMUX_PRIV_CAP_SCHED the thread the event is for is held
             * to its own set priority, as it is for a priority it names. Only
             * the 8-bit priority is taken: the send options (IF_UNIQUE,
             * REPLACE) apply to direct sends only, and no other bit of
             * sigev_priority may reach notification_deliver as an internal
             * control bit.
             */
            if (evp->sigev_priority == -1) {
                prio = chp->process->process_priority;
                if (!(prp->priv_caps & RTMUX_PRIV_CAP_SCHED))
                    prio = min(prio, max((unsigned) thp->real_priority, 1U));
            } else {
                prio = (unsigned) evp->sigev_priority &
                       RTMUX_NOTIFICATION_PRIORITY_MASK;
            }
            prio = min(prio, max(limit, 1U));
            _TRACE_COMM_EMIT_SNOTIFICATION_EXE(
                cop, cop->scoid | RTMUX_SIDE_CHANNEL, prio);
            if ((status = notification_deliver(
                     chp, prio, evp->sigev_code,
                     (uintptr_t) evp->sigev_value.sival_int,
                     cop->scoid | RTMUX_SIDE_CHANNEL,
                     (evp->sigev_notify & SIGEV_FLAG_CRITICAL
                          ? NOTIFICATION_DELIVER_CRITICAL_FLAG
                          : 0) |
                         (reserved ? NOTIFICATION_DELIVER_RESERVED_FLAG : 0),
                     NULL))) {
                return status;
            }
        }
        break;
    }

    case SIGEV_UNBLOCK:
        if (deliver)
            (void) sigevent_unblock(evp, thp, NULL);
        break;

    default:
        return EINVAL;
    }


    return EOK;
}

bool rdecl notification_code_foreign(const channel_t *chp,
                                     const process_t *prp,
                                     int code)
{
    return prp != kernel_threads_prp && !(chp->flags & RTMUX_FLG_CHF_GLOBAL) &&
           chp->process != prp &&
           (code < _NOTIFICATION_CODE_MINAVAIL ||
            code > _NOTIFICATION_CODE_MAXAVAIL);
}

int rdecl sigevent_register_check(const struct sigevent *evp)
{
    thread_t *act = get_active_thread(get_cpunum());
    connect_t *cop;
    channel_t *chp;
    int status = EOK;

    if (SIGEV_GET_TYPE(evp) != SIGEV_NOTIFICATION)
        return EOK;

    /* The read section keeps cop and its channel from being freed under the
     * look. It is closed here, so a caller's own guard stays balanced.
     */
    lookup_rcvid_open();
    cop = lookup_connect((unsigned) evp->sigev_coid);
    if (cop && cop->type == TYPE_CONNECTION &&
        (chp = __atomic_load_n(&cop->channel, __ATOMIC_ACQUIRE)) &&
        notification_code_foreign(chp, act->process, evp->sigev_code))
        status = EINVAL;
    lookup_rcvid_release();
    return status;
}

/* sigevent_proc — execute a sigevent against the proc service.
 *
 * Targets the first (idle) thread of kernel_threads_prp, which always exists.
 * Parameters:
 *   evp : the sigevent to execute (NULL returns -1)
 * Return value: result of sigevent_exe, or -1 if evp is NULL.
 */
int rdecl sigevent_proc(const struct sigevent *evp)
{
    if (evp) {
        CRASHCHECK(SIGEV_GET_TYPE(evp) == SIGEV_NOTIFICATION &&
                   evp->sigev_priority == -1);
        return sigevent_exe(evp, vector_lookup(&kernel_threads_prp->threads, 0),
                            1, 0);
    }

    return -1;
}

/* notification_roottask — kernel-side direct notification to roottask's process
 * channel, the body of sigevent_notification_roottask and
 * sigevent_notification_roottask_reserved. Bypasses sigevent_exe()'s
 * SIGEV_NOTIFICATION connection lookup, which resolves ROOTTASK_COID through
 * "kernel_threads_prp->chancons[0]".
 *
 * "kernel_threads_prp" is a dangling pseudo-process: roottask.c installs the
 * real U-mode-roottask process_t in process_vector[ROOTTASK_PID], and the
 * pseudo-process's chancons[0] was never wired to anything, so
 * sigevent_proc(SIGEV_NOTIFICATION → ROOTTASK_COID) returns ESRCH. This helper
 * locates roottask via its pid slot and notification_deliver()s straight into
 * its process channel — no connection-table indirection. Parameters:
 *   code     : notification code
 *   priority : notification priority
 *   value    : notification value
 *   flags    : NOTIFICATION_DELIVER_*_FLAG bits
 * Return value: result of notification_deliver, or ESRCH/EBADF if roottask's
 *               channel can't be located.
 */
static int notification_roottask(int code,
                                 unsigned priority,
                                 uintptr_t value,
                                 unsigned flags)
{
    process_t *prp;
    void *obj;
    channel_t *chp;

    if (!(prp = vector_lookup(&process_vector, ROOTTASK_PID)))
        return ESRCH;

    if (!(obj = vector_lookup(&prp->chancons, ROOTTASK_CHID)))
        return ESRCH;

    /* roottask owns the process channel locally, so chancons[ROOTTASK_CHID] is
     * the channel_t itself. Fall back to the connect_t path in case the slot is
     * ever rewired through a connection.
     */
    if (((channel_t *) obj)->type == TYPE_CHANNEL) {
        chp = (channel_t *) obj;
    } else if (((connect_t *) obj)->type == TYPE_CONNECTION) {
        chp = ((connect_t *) obj)->channel;
        if (!chp)
            return EBADF;
    } else {
        return ESRCH;
    }

    return notification_deliver(chp, priority, code, value,
                                (intptr_t) RTMUX_SIDE_CHANNEL, flags, NULL);
}

int rdecl sigevent_notification_roottask(int code,
                                         unsigned priority,
                                         uintptr_t value)
{
    return notification_roottask(code, priority, value, 0);
}

/* sigevent_notification_roottask for a notice backed by a notification_souls
 * reservation (object_reserve) its source holds: a queued notice draws on the
 * reserve and never grows the pool, so it cannot fail for want of a soul. A
 * notice that matches one already queued (same code, value and id) is folded
 * into it wherever it sits, so a source queues at most one soul at a time and
 * one reservation covers all its notices; the source keeps the reservation for
 * as long as it may send. The termination notice of a process uses it, against
 * the reservation kext_process_create takes.
 */
int rdecl sigevent_notification_roottask_reserved(int code,
                                                  unsigned priority,
                                                  uintptr_t value)
{
    return notification_roottask(code, priority, value,
                                 NOTIFICATION_DELIVER_RESERVED_FLAG);
}
