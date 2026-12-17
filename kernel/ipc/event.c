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

/* Direct notification delivery: sigevent producers (PLIC and STIMER traps,
 * timer_activate, trace events) deliver inline via sigevent_deliver_inline();
 * there is no softirq, deferred queue or drain.
 */


/* Ask a long-running kernel extension loop on this hart to yield to a ready
 * thread of priority prio (from clock_handler); NEED_PREEMPT reads the slot.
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


/* End thp's wait for a SIGEV_UNBLOCK event: a sleep with no error, any other
 * wait with ETIMEDOUT. With wait_seq only the wait of that wake_seq ends: a
 * timeout fire is delivered after its wheel lock is dropped, by when thp may be
 * in a later wait.
 *
 * Returns false when the wait was already over and nothing was woken (a bound
 * wait another hart ends after this check still counts).
 */
static bool sigevent_unblock(const struct sigevent *evp,
                             thread_t *thp,
                             const uint32_t *wait_seq)
{
    uint32_t seq = wait_seq ? *wait_seq : thread_wake_seq(thp);

    if (wait_seq && thread_wake_seq(thp) != seq)
        return false;

    if (evp->sigev_notify & SIGEV_FLAG_CRITICAL)
        CRITICAL_MARK_THREAD(thp);

    if (thp->state == STATE_NANOSLEEP) {
        /* A claim lost to force_ready on another hart: the sleep has ended. */
        if (!thread_wake_claim_blocked(thp, seq, STATE_NANOSLEEP,
                                       THREAD_WAIT_SLEEP))
            return false;
        ready(thp);
    } else {
        /* A reply wait armed with RTMUX_TIMEOUT_NO_UNBLOCK ends now, without an
         * unblock notification; an unbound SIGEV_UNBLOCK is not that timeout.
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

/* Whether inline delivery from trap or timer-expiry context can carry out evp;
 * otherwise an attachment or timer armed with it would succeed and its event
 * never arrive.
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

/* Check at registration that a SIGEV_NOTIFICATION event names a caller's
 * connection holding the endpoint send right on a non-global channel, so the
 * event is not accepted only to be dropped at every delivery. The connobj_rcu
 * section opened before lookup_connect keeps cop and its channel from a
 * concurrent _channel_destroy; it is closed here so a caller's guard stays
 * balanced. EBADF for a missing connection or right, EINVAL for global.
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

/* Deliver evp to target from trap context (PLIC INTR_KIND_EVENT, STIMER via
 * timer_fire) or from timer_activate's kernel extension context.
 *
 * Invariants the caller must honour:
 *   1. In trap context INKERNEL_NOW is clear, so notification_deliver takes the
 *      buffered RTMUX_FLG_THR_NOTIFICATION path and touches no user page; in
 *      timer_activate it is set and the inline copy is correct.
 *   2. No lock is held at entry: ready/force_ready, notification_deliver and
 * the sync chain locks are rank-disjoint from the trap-entry state.
 */
void sigevent_deliver_inline(const struct sigevent *evp,
                             thread_t *target,
                             int reserved)
{
    sigevent_deliver_wait(evp, target, reserved, NULL);
}

/* sigevent_deliver_inline bound to one wait of target (a thread timeout's
 * fire): see sigevent_unblock. A fire whose wait is over leaves the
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

    /* Preempt-sentinel for NEED_PREEMPT loops on this hart. Only this hart
     * writes its slot, so no atomic is needed.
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

/* Rows are sampled independently; a zero timer delta means no timer entries in
 * the interval. Written to the SBI console so a busy kprintf lock cannot hold
 * up the crash.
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

/* Wait for in-flight IRQ handlers on other harts to exit (INKERNEL_INTRMASK) so
 * the caller can destroy state the IRQ path touches (thread_t, interrupt_t).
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

        /* Let pending IPIs (notably IPI_CRASH) land during the spin. */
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


/* Deliver (or, with !deliver, only validate) a sigevent against thp; callable
 * from an interrupt handler. Signal kinds, SIGEV_THREAD and SIGEV_INTR are
 * refused: an interrupt thread is woken inline in the trap handler. reserved
 * selects the allocation-free reserve for SIGEV_NOTIFICATION.
 *
 * Returns EOK, -1 when delivery must be deferred out of interrupt context, or
 * an errno.
 */
int rdecl sigevent_exe(const struct sigevent *evp,
                       thread_t *thp,
                       int deliver,
                       int reserved)
{
    return sigevent_exe_limit(evp, thp, deliver, reserved, NUM_PRI - 1);
}

/* sigevent_exe with a ceiling on the delivered notification priority, whatever
 * it names or resolves to; a limit of 0 is taken as 1.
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
                /* From an interrupt handler: defer, timer_pending() frees. */
                return -1;
            }

            /* An event at the idle thread means pending timer operations. */
            timer_pending();
        }
        break;

    case SIGEV_SIGNAL_THREAD:
    case SIGEV_SIGNAL:
    case SIGEV_THREAD:
        /* Delivery may run in trap context, or inside a connobj_rcu read
         * section when the target is not the caller, and thread_create may
         * wait: no delivery creates a thread.
         */
        return EINVAL;

    case SIGEV_NOTIFICATION: {
        vector_t *vec;
        unsigned coid = (unsigned) evp->sigev_coid;

        prp = thp->process;
        vec = &prp->fdcons;
        if (coid & RTMUX_SIDE_CHANNEL) {
            coid &= ~RTMUX_SIDE_CHANNEL;
            vec = &prp->chancons;
        }

        /* No vec_slock here (an interrupt handler may deliver); a flagged
         * (close-on-exec) connection still counts.
         */
        cop = vector_lookup2(vec, coid);

        if (!cop || cop->type != TYPE_CONNECTION) {
            return ESRCH;
        }

        /* Re-check the send right at delivery: it may have been revoked
         * (RTMUX_FLG_COF_REVOKE_SEND) since registration. The revoke path
         * clears it atomically.
         */
        if ((__atomic_load_n(&cop->rights, __ATOMIC_RELAXED) &
             RTMUX_CAP_ENDPOINT_SEND) == 0) {
            return EPERM;
        }
        if (!(chp = cop->channel)) {
            return EBADF;
        }

        /* A global channel has no process for a -1 priority to read. */
        if (chp->flags & RTMUX_FLG_CHF_GLOBAL)
            return ENOSYS;

        /* Re-checked at delivery: the connection may name another channel by
         * now.
         */
        if (notification_code_foreign(chp, prp, evp->sigev_code))
            return EINVAL;

        if (deliver) {
            /* -1 takes the receiver process's priority, which the receiver
             * sets, so without RTMUX_PRIV_CAP_SCHED it is held to thp's own
             * priority. Only the 8-bit priority is taken: no other bit may
             * reach notification_deliver as a control bit.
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

    /* As in sigevent_notification_target. */
    lookup_rcvid_open();
    cop = lookup_connect((unsigned) evp->sigev_coid);
    if (cop && cop->type == TYPE_CONNECTION &&
        (chp = __atomic_load_n(&cop->channel, __ATOMIC_ACQUIRE)) &&
        notification_code_foreign(chp, act->process, evp->sigev_code))
        status = EINVAL;
    lookup_rcvid_release();
    return status;
}

/* Execute a sigevent against the kernel's idle thread; -1 if evp is NULL. */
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

/* Notify roottask's process channel directly. sigevent_proc cannot: the
 * kernel_threads_prp pseudo-process's chancons[0] is never wired, so a
 * SIGEV_NOTIFICATION to ROOTTASK_COID through it returns ESRCH.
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

    /* The slot holds the channel_t itself; accept a connection too. */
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

/* For a notice backed by a notification_souls reservation its source holds (as
 * a process's termination notice is, by kext_process_create): it folds into its
 * queued twin wherever it sits, so one reservation covers all its notices and
 * none can fail for want of a soul.
 */
int rdecl sigevent_notification_roottask_reserved(int code,
                                                  unsigned priority,
                                                  uintptr_t value)
{
    return notification_roottask(code, priority, value,
                                 NOTIFICATION_DELIVER_RESERVED_FLAG);
}
