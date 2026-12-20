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

/* Shared state:
 *   - prp->timers: every add, remove and lookup runs under prp->vec_slock.
 *   - tip->refs: a lookup takes a reference under vec_slock (timer_hold) and
 *     drops it with timer_put, so a destroy on another hart cannot free a
 *     timer a settime or info is using; the last put frees it.
 *   - tip->{flags, itime, thread, event}: guarded by tip->lock, taken by
 *     settime and info. Destroy only marks the timer destroyed, so it never
 *     waits for a settime. The expiry and timer_retire write flags and itime
 *     under timer_wheel_slock alone, so settime and info read them under the
 *     wheel lock too. vec_slock (PROCVEC) ranks after the timer lock; the two
 *     never nest. A destroyed timer never goes back on the wheel.
 */

/* A timer being destroyed counts as gone: its destroy retires it before it
 * takes it out of the vector.
 */
static inline bool timer_gone(const ktimer_t *tip)
{
    return __atomic_load_n(&tip->destroyed, __ATOMIC_ACQUIRE) != 0;
}

/* Arm tip's first expiry: absolute nsec (TOD-based unless CLOCK_MONOTONIC), or
 * nsec from now, exact with no tick roundup.
 */
static inline void timer_set_expiry(ktimer_t *tip, uint64_t nsec, bool abs)
{
    tip->flags &= (uint8_t) ~RTMUX_TI_TOD_BASED;
    if (abs) {
        tip->flags |= RTMUX_TI_ABSOLUTE;
        tip->itime.nsec = nsec;
        if (tip->clockid != CLOCK_MONOTONIC)
            tip->flags |= RTMUX_TI_TOD_BASED;
    } else {
        tip->flags &= (uint8_t) ~(RTMUX_TI_ABSOLUTE | RTMUX_TI_TOD_BASED);
        SNAP_TIME_INLINE(tip->itime.nsec, 0);
        tip->itime.nsec = timer_rel_deadline(tip->itime.nsec, nsec);
    }
}

/* Reference a timer just looked up under vec_slock; NULL if gone. */
static ktimer_t *timer_ref_locked(ktimer_t *tip)
{
    if (!tip || timer_gone(tip))
        return NULL;
    __atomic_add_fetch(&tip->refs, 1, __ATOMIC_RELAXED);
    return tip;
}

/* Look up and reference timer id of prp (release with timer_put); NULL if
 * absent or being destroyed.
 */
ktimer_t *rdecl timer_hold(process_t *prp, unsigned id)
{
    ktimer_t *tip;

    kspinlock_lock(&prp->vec_slock);
    tip = timer_ref_locked(vector_lookup(&prp->timers, id));
    kspinlock_unlock(&prp->vec_slock);
    return tip;
}

/* Drop a reference. The last one runs timer_free, so a caller holds no spinlock
 * and is outside any RCU read section.
 */
void rdecl timer_put(process_t *prp, ktimer_t *tip)
{
    if (__atomic_sub_fetch(&tip->refs, 1, __ATOMIC_ACQ_REL) == 0)
        timer_free(prp, tip);
}

/* Destroy timer id of prp. It is retired before it leaves prp->timers, so a
 * thread-exit walk that no longer finds it cannot leave it firing at the
 * exiting thread. A settime or info still holding it keeps it until its put.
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

    if (!(tip = timer_alloc(prp))) {
        return EAGAIN;
    }

    tip->clockid = (uint8_t) kap->id;
    tip->event = ev;
    if (SIGEV_GET_TYPE(&tip->event) == SIGEV_NOTIFICATION) {
        int status = sigevent_notification_target(&tip->event);

        /* Another process's channel takes only user-range codes. */
        if (status == EOK && sigevent_register_check(&tip->event) != EOK)
            status = EINVAL;

        /* Reserve a notification soul so expiry delivery is allocation-free
         * (§15): fail now rather than drop a wakeup later.
         */
        if (status == EOK && !object_reserve(&notification_souls))
            status = EAGAIN;
        if (status != EOK) {
            timer_free(prp, tip);
            return status;
        }
        tip->nresv = 1;
    }

    tip->flags &= (uint8_t) ~RTMUX_TI_ACTIVE;
    tip->flags |= RTMUX_TI_TARGET_PROCESS;

    /* The timer id goes in the top 16 bits of the notify type before a lookup
     * can see it (intrevent_drain() uses it for overruns). A full vector is
     * grown with the lock dropped and the add retried.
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

/* For kext_timer_destroy. */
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

    /* tip->lock makes read-left, deactivate and rearm one step against a
     * concurrent settime of the same timer. It nests outside timer_wheel_slock;
     * user memory is touched only outside it, as it disables interrupts.
     */
    kspinlock_lock(&tip->lock);

    /* A zero time left means the event was queued, so an active timer reports
     * at least 1.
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

    /* nsec == 0 disables the timer. */
    if (in.nsec != 0) {
        timer_set_expiry(tip, in.nsec, (kap->flags & TIMER_ABSTIME) != 0);
        tip->itime.interval_nsec = in.interval_nsec;
        tip->flags &= (uint8_t) ~RTMUX_TI_EXPIRED;

        /* Releases tip->lock before a past-deadline fire is delivered. A
         * destroy since the check above leaves it unarmed: report it gone.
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

/* #73 timer_info: read tip fields, optionally clear overruns. */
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

    id = (unsigned) kap->id;
    kspinlock_lock(&prp->vec_slock);
    if (kap->flags & RTMUX_TIMER_SEARCH) {
        /* Skip timers being destroyed; check and reference in one step. */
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

        /* Not WR_PROBE_INT: its embedded return would skip out_unlock and leak
         * the RCU read section. The probe is only an early reject; the
         * fault-safe copy below is the guarantee.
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

        /* Copy out while tip is held, so a faulting reset gives its claim back
         * to the same timer. Fault-safe, not a raw store: this kcall arms no
         * fault handler. xfer_memcpy does not block, so it is safe in the read
         * section.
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

/* #75 __timer_timeout: set act's timeout for its next blocking call; a
 * NANOSLEEP request blocks here. act is this CPU's running thread, the sole
 * writer of the fields it changes.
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

    /* Validate only: special-return writes it back through xfer_memcpy. */
    if ((kap->timeout_flags & (1 << STATE_NANOSLEEP)) && kap->otime &&
        user_slice_init(act, kap->otime, sizeof(*kap->otime),
                        sizeof(*kap->otime), USER_SLICE_WR, &otime_slice))
        return EFAULT;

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

    /* Reuse the timeout timer thread_create allocated, so no wait grows the
     * pool; only a boot-made thread allocates one here, on its first timed
     * wait.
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
            tip->itime.nsec = timer_rel_deadline(tip->itime.nsec, ntime);
        else
            tip->flags |= RTMUX_TI_ABSOLUTE;
    }

    /* Remember where to save the time left if a signal hits. */
    if (act->timeout_flags & (1 << STATE_NANOSLEEP)) {
        if (PENDCAN(tls_flags_load(act))) {
            SETKIP_FUNC(act, act->process->canstub);
            return ENOERROR;
        }

        act->args.to.timeptr = kap->otime;
        SETKSTATUS(act, 0);
        inject_block_stall(act);
        thread_wake_open(act, THREAD_WAIT_SLEEP); /* one waker may end it now */
        act->state = STATE_NANOSLEEP;
        _TRACE_TH_EMIT_STATE(act, NANOSLEEP);
        block();
    }
    return ENOERROR;
}
