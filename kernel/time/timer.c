/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <core/globals.h>
#include <user-slice.h>

#define VALID_CLOCKID(kap) \
    switch ((kap)->id) {   \
    case CLOCK_MONOTONIC:  \
    case CLOCK_REALTIME:   \
    case CLOCK_SOFTTIME:   \
        break;             \
    default:               \
        return EINVAL;     \
    }

/* Timer territory. Live kcalls: 70-75 (alarm = ENOSYS).
 *
 * Shared state:
 *   - prp->timers (per-process vector_t) — vector_add, vector_rem and every
 *     lookup run under prp->vec_slock.
 *   - tip->refs — lifetime: a lookup takes a reference under vec_slock
 *     (timer_hold) and drops it with timer_put, so a destroy on another hart
 *     cannot free a timer a settime or info is using; the last put frees it.
 *   - tip->{flags, itime, thread, event} — per-ktimer_t; tip->lock
 *     (LOCK_CLASS_TIMER) initialized in timer_alloc. Settime and info take
 *     it; destroy only marks the timer destroyed, so it never waits for a
 *     settime inside it. The expiry and destroy's retirement write flags and
 *     itime under timer_wheel_slock alone, so settime and info read those
 *     inside tip->lock under the wheel lock too (timer_deactivate_remaining,
 *     timer_snapshot). vec_slock (PROCVEC) ranks after the timer lock, so the
 *     two are never nested. A destroyed timer is never put back on the wheel
 *     (timer_retire).
 *   - Active-timer wheel — managed by timer_activate/deactivate
 *     internals; self-locking via the timer subsystem.
 */

/* Whether a timer found in prp->timers is being destroyed and so counts as
 * gone: its destroy retires it before it takes it out of the vector.
 */
static inline bool timer_gone(const ktimer_t *tip)
{
    return __atomic_load_n(&tip->destroyed, __ATOMIC_ACQUIRE) != 0;
}

/* Take a reference to a timer just looked up in prp->timers, under its
 * vec_slock.
 *
 * Return value: tip, or NULL when it is NULL or being destroyed.
 */
static ktimer_t *timer_ref_locked(ktimer_t *tip)
{
    if (!tip || timer_gone(tip))
        return NULL;
    __atomic_add_fetch(&tip->refs, 1, __ATOMIC_RELAXED);
    return tip;
}

/* Look up timer id of prp and take a reference to it. Parameters:
 *   prp : owning process
 *   id  : index in prp->timers
 * Return value: the timer, to be released with timer_put, or NULL (also for
 *               one being destroyed).
 */
ktimer_t *rdecl timer_hold(process_t *prp, unsigned id)
{
    ktimer_t *tip;

    kspinlock_lock(&prp->vec_slock);
    tip = timer_ref_locked(vector_lookup(&prp->timers, id));
    kspinlock_unlock(&prp->vec_slock);
    return tip;
}

/* Drop a reference timer_hold or the timers vector held. The last one frees the
 * timer, which its destroy retired first, so it is off the wheel for good. The
 * last put runs timer_free, so a caller holds no spinlock and is outside any
 * RCU read section: the kernel calls here and thread_destroy's timer walk.
 */
void rdecl timer_put(process_t *prp, ktimer_t *tip)
{
    if (__atomic_sub_fetch(&tip->refs, 1, __ATOMIC_ACQ_REL) == 0)
        timer_free(prp, tip);
}

/* Destroy timer id of prp. It is retired (no later expiry fires it, and a
 * settime holding it leaves it off the wheel) before it leaves prp->timers, so
 * a thread-exit walk that no longer finds it cannot leave it firing at the
 * exiting thread. Then the vector's reference is dropped; a settime or info
 * still holding the timer keeps it until its own timer_put.
 */
static int timer_remove(process_t *prp, unsigned id)
{
    ktimer_t *tip;
    bool removed;

    if (!(tip = timer_hold(prp, id)))
        return EINVAL;
    timer_retire(tip);

    /* A destroy of the same id on another hart may have removed it first. */
    kspinlock_lock(&prp->vec_slock);
    removed = vector_lookup(&prp->timers, id) == tip;
    if (removed)
        (void) vector_rem(&prp->timers, id);
    kspinlock_unlock(&prp->vec_slock);
    if (removed)
        timer_put(prp, tip);
    timer_put(prp, tip);
    return removed ? EOK : EINVAL;
}

/* #70 __timer_create. */
int kdecl ksys_timer_create(thread_t *act, struct kcall_args_timer_create *kap)
{
    process_t *prp;
    ktimer_t *tip;
    int id;
    struct sigevent ev;

    VALID_CLOCKID(kap);

    if (!kap->event)
        return EINVAL;
    if (user_slice_get(act, &ev, kap->event, sizeof(ev)))
        return EFAULT;
    if (!sigevent_inline_ok(&ev))
        return EINVAL;
    sigevent_prio_clamp(act, &ev);

    prp = act->process;

    /* Allocate a timer entry. */
    if (!(tip = timer_alloc(prp))) {
        return EAGAIN;
    }

    tip->clockid = (uint8_t) kap->id;
    {
        tip->event = ev;

        if (SIGEV_GET_TYPE(&tip->event) == SIGEV_NOTIFICATION) {
            int status = sigevent_notification_target(&tip->event);

            if (status != EOK) {
                timer_free(prp, tip);
                return status;
            }

            /* Another process's channel takes only user-range codes. */
            if (sigevent_register_check(&tip->event) != EOK) {
                timer_free(prp, tip);
                return EINVAL;
            }

            /* Reserve one notification soul so timer-expiry delivery from the
             * fire path is allocation-free (§15). Fail the create rather than
             * risk a dropped wakeup under memory pressure later.
             */
            if (!object_reserve(&notification_souls)) {
                timer_free(prp, tip);
                return EAGAIN;
            }
            tip->nresv = 1;
        }
    }

    tip->flags &= (uint8_t) ~RTMUX_TI_ACTIVE;
    tip->flags |= RTMUX_TI_TARGET_PROCESS;

    /* Add the timer to the process's timers vector. The timer id goes in the
     * top 16 bits of the notify type before a lookup can see it: it is used in
     * intrevent_drain() to adjust overruns; interevent_exe() only looks at the
     * lower 16 bits. A full vector is grown with the lock dropped (vector_grow)
     * and the add made again.
     */
retry_add:
    kspinlock_lock(&prp->vec_slock);
    if ((id = vector_add(&prp->timers, tip, 0)) != -1)
        tip->event.sigev_notify += (id + 1) << 16;
    kspinlock_unlock(&prp->vec_slock);
    if (id == -1 && vector_grow(&prp->timers, 0, &prp->vec_slock) == 0)
        goto retry_add;
    if (id == -1) {
        timer_free(prp, tip);
        return EAGAIN;
    }

    SETKSTATUS(act, id);
    return ENOERROR;
}


/* _timer_destroy — internal variant with explicit process pointer, for
 * kext_timer_destroy.
 */
int _timer_destroy(process_t *prp, int id)
{
    return timer_remove(prp, (unsigned) id);
}

/* #71 timer_destroy. */
int kdecl ksys_timer_destroy(thread_t *act,
                             struct kcall_args_timer_destroy *kap)
{
    return timer_remove(act->process, (unsigned) kap->id);
}


/* #72 __timer_settime. The reference timer_hold takes keeps tip alive across a
 * destroy on another hart; tip->lock serializes settime calls on tip.
 */
int kdecl ksys_timer_settime(thread_t *act,
                             struct kcall_args_timer_settime *kap)
{
    ktimer_t *tip;
    struct _itimer left, in;
    struct user_slice old_slice;

    if ((uint32_t) kap->flags & ~(uint32_t) TIMER_ABSTIME)
        return EINVAL;

    left.nsec = 0;
    left.interval_nsec = 0;


    /* Make sure timer is valid. */
    if ((tip = timer_hold(act->process, (unsigned) kap->id)) == NULL) {
        return EINVAL;
    }
    if (user_slice_get(act, &in, kap->itime, sizeof(in)) ||
        (kap->oitime &&
         user_slice_init(act, kap->oitime, sizeof(left), sizeof(left),
                         USER_SLICE_WR, &old_slice))) {
        timer_put(act->process, tip);
        return EFAULT;
    }

    /* The timer's own lock makes the read of the time left, the deactivation
     * and the rearm one step against another settime of the same timer from
     * another thread, which would otherwise activate it while it is queued.
     * Taken before timer_wheel_slock, which timer_deactivate and the activation
     * take inside it (the order ktimer_t.lock documents); user memory is read
     * before it and written after it, as the lock disables interrupts.
     */
    kspinlock_lock(&tip->lock);

    /* If the timer is active we must unlink it from the list of active timers.
     * To let the user know if a real event was queued, we adjust the time left.
     * If nsec is zero, we guarantee the event was queued. The time left is read
     * in the same wheel-lock hold, as an expiry rearms the timer under that
     * lock alone.
     */
    if (!timer_deactivate_remaining(tip, kap->oitime ? &left : NULL)) {
        left.nsec = 0;
    } else if (!left.nsec) {
        left.nsec = 1;
    }
    inject_timer_settime_window(act->process);

    /* Destroyed on another hart since the lookup: leave it off the wheel. */
    if (timer_gone(tip)) {
        kspinlock_unlock(&tip->lock);
        timer_put(act->process, tip);
        return EINVAL;
    }

    /* Check for timer disable (nsec == 0). */
    if (in.nsec != 0) {
        tip->flags &= (uint8_t) ~RTMUX_TI_TOD_BASED;
        if (kap->flags & TIMER_ABSTIME) {
            tip->flags |= RTMUX_TI_ABSOLUTE;
            tip->itime.nsec = in.nsec;
            if (tip->clockid != CLOCK_MONOTONIC) {
                tip->flags |= RTMUX_TI_TOD_BASED;
            }
        } else {
            tip->flags &= (uint8_t) ~(RTMUX_TI_ABSOLUTE | RTMUX_TI_TOD_BASED);
            SNAP_TIME_INLINE(tip->itime.nsec, 0);

            /* Exact relative deadline — no tick roundup; the rearm path fires
             * at the earlier of the next periodic tick and the earliest active
             * timer.
             */
            tip->itime.nsec += in.nsec;
        }

        /* Save interval of the timer (repeat rate). This may be zero. */
        tip->itime.interval_nsec = in.interval_nsec;
        tip->flags &= (uint8_t) ~RTMUX_TI_EXPIRED;

        /* Releases tip->lock before a past-deadline fire is delivered. A
         * destroy that retired the timer since the check above leaves it
         * unarmed: report it gone, as the check would have.
         */
        if (!timer_activate_unlock(tip, act)) {
            timer_put(act->process, tip);
            return EINVAL;
        }
    } else {
        kspinlock_unlock(&tip->lock);
    }
    timer_put(act->process, tip);

    if (kap->oitime && user_slice_copyout(&old_slice, &left))
        return EFAULT;

    return EOK;
}


/* #73 timer_info — read tip fields, optionally clear overruns. */
int kdecl ksys_timer_info(thread_t *act, struct kcall_args_timer_info *kap)
{
    ktimer_t *tip = NULL;
    process_t *prp;
    unsigned id;
    struct _timer_info *inp = kap->info;
    struct _timer_info info;
    uint64_t overruns;
    int reset = (kap->flags & RTMUX_TIMER_RESET_OVERRUNS) != 0;
    int status = EOK;

    if ((uint32_t) kap->flags & ~(uint32_t) RTMUX_TIMER_INFO_FLAGS_ALL)
        return EINVAL;

    if (kap->pid == 0 || kap->pid == act->process->pid) {
        rcu_read_lock(&process_rcu);
        prp = act->process;
    } else {
        prp = lookup_pid_rcu(kap->pid);
    }
    if (prp != act->process) {
        status = EPERM;
        goto out_unlock;
    }

    /* Make sure timer is valid, and hold it against a destroy on another hart
     * (see timer_hold).
     */
    id = (unsigned) kap->id;
    kspinlock_lock(&prp->vec_slock);
    if (kap->flags & RTMUX_TIMER_SEARCH) {
        /* A timer being destroyed is skipped, as if already gone; the check and
         * the reference are one step, as a destroy can mark it meanwhile.
         */
        ktimer_t *found;

        tip = NULL;
        while ((found = vector_search(&prp->timers, id, &id)) != NULL &&
               (tip = timer_ref_locked(found)) == NULL)
            id++;
    } else {
        tip = timer_ref_locked(vector_lookup2(&prp->timers, id));
    }
    kspinlock_unlock(&prp->vec_slock);
    if (!tip) {
        status = EINVAL;
        goto out_unlock;
    }

    if (inp) {
        if (!WITHIN_BOUNDARY((uintptr_t) inp, (uintptr_t) inp + sizeof(*inp),
                             act->process->boundary_addr)) {
            status = EFAULT;
            goto out_unlock;
        }

        /* xfer_probe directly, not WR_PROBE_INT: the macro's embedded return
         * would skip out_unlock, and this runs inside the RCU read section
         * opened above. The bounds failure two lines up already goes there.
         *
         * Probe the whole struct, not just otime: the write below stores all of
         * *inp, so probing one member left the rest of the extent unchecked.
         * The store itself is fault-safe (see out_unlock) because it sits far
         * from this probe (the caller can unmap the page in between), so this
         * probe is the early reject for the deliberate case, not the guarantee.
         */
        if (xfer_probe(inp, sizeof(*inp) / sizeof(int), 1) != 0) {
            status = EFAULT;
            goto out_unlock;
        }
        memset(&info, 0, sizeof(info));
        /* One snapshot against a settime of the same timer. */
        kspinlock_lock(&tip->lock);
        info.event = tip->event;
        info.event.sigev_notify &=
            0xffff; /* Turn off timer id in top 16 bits */
        info.notify = info.event.sigev_notify;

        /* The expiry and a destroy write the flags and times under the wheel
         * lock alone, so they are read under it.
         */
        timer_snapshot(tip, &info.flags, &info.itime, &info.otime);

        /* A reset claims the count with an exchange, so concurrent resets each
         * take a distinct count and periods timer_rearm adds meanwhile stay for
         * the next reader; a failed copy below gives the claim back.
         */
        if (reset)
            overruns = __atomic_exchange_n(&tip->overruns, 0, __ATOMIC_RELAXED);
        else
            overruns = __atomic_load_n(&tip->overruns, __ATOMIC_RELAXED);
        info.overruns =
            overruns < UINT32_MAX ? (uint32_t) overruns : UINT32_MAX;
        if (info.flags & RTMUX_TI_TARGET_PROCESS) {
            info.tid = 0;
        } else {
            info.tid = (int32_t) (tip->thread->tid + 1); /* 1-based POSIX tid */
        }
        info.clockid = tip->clockid;
        kspinlock_unlock(&tip->lock);

        /* Copy out while tip is held, so a reset whose copy faults gives its
         * claim back to the same timer.
         *
         * Fault-safe, not `*inp = info`: the probe above cannot promise the
         * page survives to the store, and this kcall arms no fault handler, so
         * a raw store was an unrecoverable S-mode fault. xfer_memcpy does not
         * block, so it is safe inside the read section; it recovers into its
         * own setjmp and returns, which is why it can sit here rather than
         * after the unlock.
         */
        if (xfer_memcpy(inp, &info, sizeof(info)) != 0) {
            if (reset)
                timer_add_overruns(tip, overruns);
            status = EFAULT;
        }
    } else if (reset) {
        /* No info buffer: the reset just discards the count. */
        __atomic_store_n(&tip->overruns, 0, __ATOMIC_RELAXED);
    }

out_unlock:
    rcu_read_unlock(&process_rcu);
    /* Outside the read section: the last put frees the timer. */
    if (tip)
        timer_put(act->process, tip);
    if (status != EOK)
        return status;

    SETKSTATUS(act, id);
    return ENOERROR;
}


/* #75 __timer_timeout — set per-thread timeout for upcoming syscall blocking;
 * if NANOSLEEP requested, block here.
 *
 * Per-thread state mutated: act->{timeout_flags, timeout, args.to.timeptr,
 * state}. All single-writer-by-CPU since act IS the running thread on this CPU.
 */
int kdecl ksys_timer_timeout(thread_t *act,
                             struct kcall_args_timer_timeout *kap)
{
    ktimer_t *tip;
    int id = (int) kap->id; /* kap->id may be corrupted by SETKSTATUS */
    uint64_t ntime;
    struct sigevent ev;
    struct user_slice otime_slice;
    int status;

    VALID_CLOCKID(kap);

    if (kap->timeout_flags &
        ~((uint32_t) RTMUX_TIMEOUT_USER_STATES | (uint32_t) TIMER_ABSTIME |
          (act->process->pid == ROOTTASK_PID ? RTMUX_TIMEOUT_NO_UNBLOCK : 0)))
        return EINVAL;

    if (kap->ntime && user_slice_get(act, &ntime, kap->ntime, sizeof(ntime)))
        return EFAULT;
    if (kap->event && user_slice_get(act, &ev, kap->event, sizeof(ev)))
        return EFAULT;
    if (kap->event &&
        (!sigevent_inline_ok(&ev) || sigevent_register_check(&ev) != EOK))
        return EINVAL;

    /* A notification the expiry could never deliver is refused now instead. */
    if (kap->event && (status = sigevent_notification_target(&ev)) != EOK)
        return status;
    if (kap->event)
        sigevent_prio_clamp(act, &ev);

    /* Validate only: the pointer is kept in act->args.to.timeptr and written
     * back at special-return through xfer_memcpy
     * (kernel/thread/special-return.c)
     */
    if ((kap->timeout_flags & (1 << STATE_NANOSLEEP)) && kap->otime &&
        user_slice_init(act, kap->otime, sizeof(*kap->otime),
                        sizeof(*kap->otime), USER_SLICE_WR, &otime_slice))
        return EFAULT;

    /* Return prev flags and load new flags. */
    unsigned previous = act->timeout_flags;
    if (act->internal_flags & RTMUX_ITF_LOCAL_EXPIRED) {
        if (!kap->timeout_flags)
            previous |= RTMUX_TIMEOUT_LOCAL_EXPIRED;
        ITF_CLR(act, RTMUX_ITF_LOCAL_EXPIRED);
    }
    SETKSTATUS(act, previous);
    act->timeout_flags = kap->timeout_flags &
                         (RTMUX_FLG_TIMEOUT_MASK | RTMUX_TIMEOUT_NO_UNBLOCK);

    /* A call with no flags disarms and leaves nothing armed, or the next arm
     * would report the flag as its previous state. With flags and no ntime the
     * caller does not want to block at all.
     */
    if (kap->timeout_flags &&
        (!kap->ntime || timer_past(id, (int) kap->timeout_flags, &ntime)))
        act->timeout_flags |= RTMUX_FLG_TIMEOUT_IMMEDIATE;

    /* Reuse the thread's timeout timer, which thread_create allocated. Clearing
     * the timeout keeps it for the next timed wait, so no wait grows the timer
     * pool; only a thread made at boot gets one here, on its first timed wait.
     */
    tip = act->timeout;
    if (tip && (tip->flags & RTMUX_TI_ACTIVE))
        crash();
    if (kap->timeout_flags == 0)
        return ENOERROR;
    if (!tip && !(act->timeout = tip = timer_alloc(NULL))) { /* uncharged */
        act->timeout_flags = 0;
        return EAGAIN;
    }

    tip->clockid = (uint8_t) id;
    tip->thread = act;
    if (!kap->event) {
        tip->event.sigev_notify = SIGEV_UNBLOCK;
    } else {
        tip->event = ev;
    }
    tip->itime.interval_nsec = 0;
    tip->flags &= (uint8_t) ~RTMUX_TI_TOD_BASED;
    if (kap->ntime && (kap->timeout_flags & (uint32_t) TIMER_ABSTIME)) {
        tip->flags |= RTMUX_TI_ABSOLUTE;
        tip->itime.nsec = ntime;
        if (tip->clockid != CLOCK_MONOTONIC)
            tip->flags |= RTMUX_TI_TOD_BASED;
    } else {
        /* Exact relative deadline (see __timer_create), no tick roundup. With
         * no time it is now: some paths test the immediate flag for the
         * matching wait before they block (IPC, join, interrupt waits), and a
         * wait that blocks in a matching state starts this timer, which must
         * not keep the deadline of the thread's previous timed wait. That
         * deadline is made absolute on the monotonic clock, so the start sees
         * it past and fires at once instead of at the next wheel walk.
         */
        tip->flags &= (uint8_t) ~RTMUX_TI_ABSOLUTE;
        SNAP_TIME_INLINE(tip->itime.nsec, 0);
        if (kap->ntime)
            tip->itime.nsec += ntime;
        else
            tip->flags |= RTMUX_TI_ABSOLUTE;
    }

    /* Must remember address to save time left if a signal hits us. */
    if (act->timeout_flags & (1 << STATE_NANOSLEEP)) {
        if (PENDCAN(tls_flags_load(act))) {
            SETKIP_FUNC(act, act->process->canstub);
            return ENOERROR;
        }

        act->args.to.timeptr = kap->otime; /* Save return time ptr. */
        SETKSTATUS(act, 0);
        inject_block_stall(act);
        thread_wake_open(act, THREAD_WAIT_SLEEP); /* one waker may end it now */
        act->state = STATE_NANOSLEEP;
        _TRACE_TH_EMIT_STATE(act, NANOSLEEP);
        /* block() is sched_slock-internal; drop preempt fence first. */
        block();
        return ENOERROR;
    }
    return ENOERROR;
}
