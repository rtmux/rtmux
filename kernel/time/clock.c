/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <core/globals.h>
#include <user-slice.h>

/* Don't use top bit so the clockid_t is positive */
#define CLOCK_ID_RUNTIME 0x40000000

#define MAKE_CLOCKID(pid, tid) \
    (CLOCK_ID_RUNTIME | (PINDEX(pid) << 16) | ((tid) & 0xffff))

/* Get and/or set the time, or read a process or thread running time. */
int kdecl ksys_clock_time(thread_t *act, struct kcall_args_clock_time *kap)
{
    uint64_t old, new = 0;
    clockid_t id;

    id = kap->id;

    switch (id) {
    case CLOCK_PROCESS_CPUTIME_ID:
        id = MAKE_CLOCKID(act->process->pid, 0);
        break;
    case CLOCK_THREAD_CPUTIME_ID:
        id = MAKE_CLOCKID(act->process->pid, act->tid + 1);
        break;
    default:
        break;
    }

    if (id & CLOCK_ID_RUNTIME) {
        unsigned pidx;
        unsigned tid;
        process_t *prp;
        thread_t *thp;

        if (kap->new) {
            return EINVAL;
        }
        pidx = SYNC_PINDEX(id);
        tid = SYNC_TID(id);
        if (pidx != PINDEX(act->process->pid))
            return EPERM;

        /* The RCU section covers both lookups and the running_time read; the
         * copy-out uses the local snapshot after the unlock.
         */
        rcu_read_lock(&process_rcu);
        if ((pidx == 0) ||
            !(prp = vector_lookup(&process_vector, (unsigned) pidx))) {
            rcu_read_unlock(&process_rcu);
            return ESRCH;
        }
        if ((tid + 1) != 0) {
            /* Add the live unbilled stretch, read-only under the owner hart's
             * seqcount (sched_account_read).
             */
            uint64_t now;

            thp = vector_lookup(&prp->threads, tid);
            if (!thp) {
                rcu_read_unlock(&process_rcu);
                return ESRCH;
            }
            snap_time(&now, 0);
            old = sched_account_read(thp, now);
        } else {
            /* The process clock is the banked total, which only grows, so it is
             * monotonic on every hart. Bank the caller's own stretch first, as
             * the tick would (owner-hart write), with interrupts off so the
             * tick cannot bill it twice. Adding a live stretch to an earlier
             * banked read instead could go backwards.
             */
            unsigned long sie = interrupt_save();

            if (act == get_active_thread(get_cpunum()))
                sched_account_current();
            old = __atomic_load_n(&prp->running_time, __ATOMIC_RELAXED);
            interrupt_restore(sie);
        }

        rcu_read_unlock(&process_rcu);

        if (kap->old && user_slice_put(act, kap->old, &old, sizeof(*kap->old)))
            return EFAULT;
        return EOK;
    }

    if ((id != CLOCK_REALTIME) && ((id != CLOCK_MONOTONIC) || kap->new)) {
        return EINVAL;
    }
    /* Copy in first: kap->new and kap->old may alias. */
    if (kap->new && user_slice_get(act, &new, kap->new, sizeof(new)))
        return EFAULT;

    if (kap->old) {
        uint64_t now;

        snap_time(&now, id != CLOCK_MONOTONIC);
        if (user_slice_put(act, kap->old, &now, sizeof(now)))
            return EFAULT;
    }

    SETKSTATUS(act, 0);

    /* Setting is gated by RTMUX_PRIV_CAP_TIME, not the root credential. */
    if (kap->new) {
        if ((act->process->flags & RTMUX_FLG_PROC_LOADING) ||
            !(act->process->priv_caps & RTMUX_PRIV_CAP_TIME))
            return EPERM;

        systime_t *qtp = qtimeptr;

        /* clock_slock guards qtp->adjust and nsec_tod_adjust. The offset is
         * taken against the counter snap_time reads, not qtp->nsec, which
         * stands still while the boot hart sleeps tickless.
         */
        INTR_LOCK(&clock_slock);
        memset(&qtp->adjust, 0, sizeof(qtp->adjust));

        qtp->nsec_tod_adjust = new - arch_timer_now_ns(qtp);

        INTR_UNLOCK(&clock_slock);

        /* The TOD step moved every TOD timer's monotonic deadline. */
        timer_deadline_refresh();
    }
    return ENOERROR;
}

/* Get and/or set the clock tick size. */
int kdecl ksys_clock_period(thread_t *act, struct kcall_args_clock_period *kap)
{
    struct _clockperiod new = {.nsec = 0, .fract = 0};

    if (kap->id != CLOCK_REALTIME || kap->external != 0)
        return EINVAL;
    /* Copy in first: kap->new and kap->old may alias. */
    if (kap->new && user_slice_get(act, &new, kap->new, sizeof(new)))
        return EFAULT;

    if (kap->old) {
        struct _clockperiod cur = {.nsec = qtimeptr->nsec_inc, .fract = 0};

        if (user_slice_put(act, kap->old, &cur, sizeof(cur)))
            return EFAULT;
    }

    KSTATUS(act) = 0;

    /* Setting is gated by RTMUX_PRIV_CAP_TIME, not the root credential. */
    if (kap->new) {
        if ((act->process->flags & RTMUX_FLG_PROC_LOADING) ||
            !(act->process->priv_caps & RTMUX_PRIV_CAP_TIME))
            return EPERM;
        if ((new.nsec < tick_minimum) || (new.nsec > RTMUX_TICKSIZE_MAX)) {
            return EINVAL;
        }

        clock_resolution(new.nsec);
        timer_period();
    }
    return ENOERROR;
}

/* Return a clock id for a process or thread running time. */
int kdecl ksys_clock_id(thread_t *act, struct kcall_args_clock_id *kap)
{
    unsigned id;
    int tid;
    process_t *prp;
    thread_t *thp;
    int prp_rcu = 0;
    int thp_rcu = 0;

    tid = kap->tid;
    if ((kap->pid == 0 || kap->pid == act->process->pid) &&
        (tid == 0 || tid == (int) (act->tid + 1))) {
        KSTATUS(act) = MAKE_CLOCKID(act->process->pid, tid);
        return ENOERROR;
    }

    if (!kap->pid || kap->pid == act->process->pid) {
        prp = act->process;
    } else {
        prp = lookup_pid_rcu(kap->pid);
        prp_rcu = 1;
        if (prp != act->process) { /* also covers !prp */
            rcu_read_unlock(&process_rcu);
            return EPERM;
        }
    }

    if (tid != 0 && !(prp == act->process && tid == (int) (act->tid + 1))) {
        rcu_read_lock(&tthread_rcu);
        thp_rcu = 1;
        thp = vector_lookup(&prp->threads, (unsigned) (tid - 1));
        if (!thp || thp->tid != (uint32_t) (tid - 1)) {
            rcu_read_unlock(&tthread_rcu);
            if (prp_rcu)
                rcu_read_unlock(&process_rcu);
            return ESRCH;
        }
    }

    id = MAKE_CLOCKID(prp->pid, tid);

    if (thp_rcu)
        rcu_read_unlock(&tthread_rcu);
    if (prp_rcu)
        rcu_read_unlock(&process_rcu);

    KSTATUS(act) = id;

    return ENOERROR;
}
