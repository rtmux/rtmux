/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <core/globals.h>
#include <user-slice.h>

void nsec2timespec(struct timespec *ts, uint64_t nsec)
{
    ts->tv_sec = (time_t) (nsec / (uint64_t) 1000000000);
    ts->tv_nsec = (long) (nsec % (uint64_t) 1000000000);
}

static int sched_set_noop_status(thread_t *thp,
                                 int policy,
                                 const struct sched_param *param,
                                 int *status)
{
    if (policy == RTMUX_SCHED_NOCHANGE) {
        policy = thp->policy;
    } else if (policy == RTMUX_SCHED_SETPRIO) {
        if (param->sched_priority <= 0 || param->sched_priority >= NUM_PRI) {
            *status = EINVAL;
            return 1;
        }
        if (!(thp->process->priv_caps & RTMUX_PRIV_CAP_SCHED) &&
            param->sched_priority >= kopt.priv_prio) {
            *status = EPERM;
            return 1;
        }
        if (thp->policy == SCHED_SPORADIC)
            return 0;
        *status = EOK;
        return param->sched_priority == thp->real_priority &&
               thp->priority == thp->real_priority;
    }
    if (policy == SCHED_SPORADIC || policy == RTMUX_SCHED_ADJTOHEAD ||
        policy == RTMUX_SCHED_ADJTOTAIL)
        return 0;
    *status = ksched_ok(thp, policy, param);
    if (*status != EOK)
        return 1;
    *status = EOK;
    return policy == thp->policy &&
           param->sched_priority == thp->real_priority &&
           thp->priority == thp->real_priority;
}

unsigned rdecl notify_prio_clamp(const thread_t *act, unsigned prio)
{
    if (!(act->process->priv_caps & RTMUX_PRIV_CAP_SCHED))
        prio = min(prio, (unsigned) act->priority);
    return prio;
}

void rdecl sigevent_prio_limit(struct sigevent *evp, unsigned max)
{
    if (SIGEV_GET_TYPE(evp) != SIGEV_NOTIFICATION || evp->sigev_priority == -1)
        return;

    /* A priority of 0 is never delivered, so a ceiling of 0 would turn an event
     * into one that is silently dropped.
     */
    max = max(max, 1U);
    if (((unsigned) evp->sigev_priority & RTMUX_NOTIFICATION_PRIORITY_MASK) >
        max)
        evp->sigev_priority = (short) max;
}

void rdecl sigevent_prio_clamp(const thread_t *act, struct sigevent *evp)
{
    sigevent_prio_limit(evp, notify_prio_clamp(act, NUM_PRI - 1));
}

/* The sched kcalls are process-local. prp->threads lookups run under the thread
 * RCU read section without vec_slock; thp's policy and priorities are written
 * under sched_slock (sched_thread), and prp->process_priority is written in
 * sched_set without a lock.
 */

/* sched_get kcall: the policy goes in KSTATUS. */
int kdecl ksys_sched_get(thread_t *act, struct kcall_args_sched_get *kap)
{
    process_t *prp;
    thread_t *thp;
    struct sched_param param;
    int policy;
    int thp_rcu = 0;
    struct user_slice param_slice;

    if (kap->param &&
        user_slice_init(act, kap->param, sizeof(param), sizeof(param),
                        USER_SLICE_WR, &param_slice))
        return EFAULT;

    /* Only the caller's own process: any other pid is refused unlooked. */
    if (kap->pid != 0 && kap->pid != act->process->pid)
        return EPERM;
    prp = act->process;

    if (kap->tid == (int32_t) (act->tid + 1) && prp == act->process) {
        thp = act;
    } else if (kap->tid) {
        rcu_read_lock(&tthread_rcu);
        thp_rcu = 1;
        thp = vector_lookup(&prp->threads, (unsigned) (kap->tid - 1));
        if (thp && thp->tid != (uint32_t) (kap->tid - 1))
            thp = NULL;
    } else {
        thp = act;
    }
    if (!thp) {
        if (thp_rcu)
            rcu_read_unlock(&tthread_rcu);
        return ESRCH;
    }

    memset(&param, 0, sizeof(param));
    if (kap->param) {
        param.sched_curpriority = thp->priority;
        param.sched_priority = thp->real_priority;

        /* A sibling on another hart may run sched_ss_cleanup() and free ss_info
         * mid-read: bracket with the ticker_using count that
         * WAIT_FOR_CLOCK_DONE() waits on, and read policy inside the bracket so
         * it agrees with the params. Atomic, as a tick may nest when thp ==
         * act.
         */
        __atomic_fetch_add(&thp->ticker_using, 1u, __ATOMIC_RELAXED);
        __cpu_membarrier();
        policy = thp->policy;
        if (policy == SCHED_SPORADIC) {
            sched_info_t *ss = thp->schedinfo.ss_info;
            if (ss) {
                if (ss->org_priority) {
                    /* Dropped: report the original priority. */
                    param.sched_priority = ss->org_priority;
                }
                param.ss_low_priority = ss->low_priority;
                param.ss_max_repl = ss->max_repl;
                nsec2timespec(&param.ss_init_budget, ss->init_budget);
                nsec2timespec(&param.ss_repl_period, ss->repl_period);
            }
        }
        __cpu_membarrier();
        __atomic_fetch_sub(&thp->ticker_using, 1u, __ATOMIC_RELAXED);
    } else {
        policy = thp->policy;
    }

    if (thp_rcu)
        rcu_read_unlock(&tthread_rcu);
    if (kap->param && user_slice_copyout(&param_slice, &param))
        return EFAULT;
    SETKSTATUS(act, policy);

    return ENOERROR;
}

/* __sched_set kcall: one thread's policy and parameters, or with tid -1 the
 * process priority.
 */
int kdecl ksys_sched_set(thread_t *act, struct kcall_args_sched_set *kap)
{
    process_t *prp;
    thread_t *thp;
    struct sched_param param;
    int status;
    int prp_pinned = 0;
    int thp_pinned = 0;
    int policy = kap->policy & ~RTMUX_SCHED_RETPREV;
    bool retprev = (kap->policy & RTMUX_SCHED_RETPREV) != 0;
    int prev = -1; /* set under the claim whenever retprev can succeed */

    /* The caller's base priority, not its effective one: a loan that ends or
     * starts on another hart moves act->priority at any time, which would let
     * an unrelated or raising call read as a lowering one below.
     */
    unsigned old_prio = thread_base_prio(act);

    /* Only the caller's own process: any other pid is refused unlooked. */
    if (kap->pid != 0 && kap->pid != act->process->pid)
        return EPERM;
    prp = act->process;

    /* The flag goes only with a POSIX policy, so no other value it masks reads
     * as a valid one.
     */
    if (retprev && !rtmux_sched_posix_policy(policy))
        return EINVAL;

    if (kap->tid != -1) {
        if (kap->tid == (int32_t) (act->tid + 1) && prp == act->process) {
            thp = act;
        } else if (kap->tid) {
            rcu_read_lock(&tthread_rcu);
            thp = vector_lookup(&prp->threads, (unsigned) (kap->tid - 1));
            if (thp && thp->tid != (uint32_t) (kap->tid - 1))
                thp = NULL;
            rcu_read_unlock(&tthread_rcu);
        } else {
            thp = act;
        }
        if (!thp)
            return ESRCH;
    } else {
        if (retprev || policy != RTMUX_SCHED_NOCHANGE)
            return EINVAL;
        thp = NULL;
    }

    switch (policy) {
    case RTMUX_SCHED_ADJTOHEAD:
    case RTMUX_SCHED_ADJTOTAIL:
        memset(&param, 0, sizeof(param));
        break;
    case SCHED_SPORADIC:
        if (!kap->param)
            return EINVAL;
        if (user_slice_get(act, &param, kap->param, sizeof(param)))
            return EFAULT;
        break;
    default:
        if (!kap->param)
            return EINVAL;
        memset(&param, 0, sizeof(param));
        if (user_slice_get(act, &param.sched_priority,
                           &kap->param->sched_priority,
                           sizeof(param.sched_priority)))
            return EFAULT;
        break;
    }

    if (process_pin(prp) != EOK)
        return ESRCH;
    prp_pinned = 1;

    /* The thread is looked up again to pin it: the lookup above only fails an
     * unknown tid before the copy-in, which runs with nothing pinned, and the
     * process is pinned before the thread.
     */
    if (kap->tid > 0) {
        if (kap->tid == (int32_t) (act->tid + 1) && prp == act->process) {
            thp = act;
        } else {
            rcu_read_lock(&tthread_rcu);
            thp = vector_lookup(&prp->threads, (unsigned) (kap->tid - 1));
            if (thp && thp->tid != (uint32_t) (kap->tid - 1))
                thp = NULL;
            if (thp && tthread_pin(thp) != EOK)
                thp = NULL;
            if (thp)
                thp_pinned = 1;
            rcu_read_unlock(&tthread_rcu);
        }
        if (!thp) {
            status = ESRCH;
            goto out;
        }
    }

    if (!thp) {
        /* The priority of an event of priority -1 delivered to this process: a
         * priority some thread could run at, and in the privileged band only
         * for a caller that may put one there.
         */
        if (param.sched_priority <= 0 || param.sched_priority >= NUM_PRI) {
            status = EINVAL;
            goto out;
        }
        if (!(act->process->priv_caps & RTMUX_PRIV_CAP_SCHED) &&
            param.sched_priority >= kopt.priv_prio) {
            status = EPERM;
            goto out;
        }
        prp->process_priority = (uint8_t) param.sched_priority;
    } else if ((status = sched_set_claim(thp, act)) != EOK) {
        /* ESRCH: thread_destroy is past its scheduling cleanup. EAGAIN: another
         * change holds the claim and this hart has a thread to run; nothing is
         * changed yet, so the call runs again once it has.
         */
        if (status == EAGAIN) {
            KCALL_RESTART(act);
            status = ENOERROR;
        }
        goto out;
    } else if (sched_set_noop_status(thp, policy, &param, &status)) {
        prev = thp->policy; /* still under the claim, like the change below */
        sched_set_release(thp);
        if (status != EOK)
            goto out;
    } else {
        /* See RTMUX_ITF_DEFER_DISPLACE: a change to the caller's own priority
         * must not switch it out inside this kcall.
         */
        bool self = thp == act;

        prev = thp->policy;
        if (self)
            ITF_SET(act, RTMUX_ITF_DEFER_DISPLACE);
        status = sched_thread(thp, policy, &param);
        sched_set_release(thp);

        /* A SchedSet that changed the parameters does not leave the thread at
         * the priority of a send that is no longer queued. Only after the
         * request was accepted, and not for a move within the priority level,
         * which recomputes nothing.
         */
        if (status == EOK && policy != RTMUX_SCHED_ADJTOHEAD &&
            policy != RTMUX_SCHED_ADJTOTAIL) {
            thread_pend_loan_resettle(thp);
            thread_prio_update(thp);
        }
        if (self)
            ITF_CLR(act, RTMUX_ITF_DEFER_DISPLACE);
        if (status != EOK)
            goto out;
    }

    status = EOK;

    /* After the change; the caller's own switch waits for kernel_exit. */
    if (inject_should_fail_sched_set(
            act, thp == act && thread_base_prio(act) < old_prio))
        status = EINVAL;
out:
    if (thp_pinned)
        tthread_unpin(thp);
    if (prp_pinned)
        process_unpin(prp);
    if (status == EOK && retprev) {
        SETKSTATUS(act, prev);
        return ENOERROR;
    }
    return status;
}

/* sched_info kcall: the priority range for the caller and, for round-robin
 * policies, the timeslice.
 */
int kdecl ksys_sched_info(thread_t *act, struct kcall_args_sched_info *kap)
{
    struct _sched_info si, *sip = &si;
    struct user_slice info_slice;

    /* Only the caller's own process: any other pid is refused unlooked. */
    if (kap->pid != 0 && kap->pid != act->process->pid)
        return EPERM;

    if (user_slice_init(act, kap->info, sizeof(si), sizeof(si), USER_SLICE_WR,
                        &info_slice))
        return EFAULT;

    memset(sip, 0x00, sizeof *sip);
    if (act->process->priv_caps & RTMUX_PRIV_CAP_SCHED)
        sip->priority_max = NUM_PRI - 1;
    else
        sip->priority_max = (int) (kopt.priv_prio - 1);
    sip->priority_min = 1; /* Only idle allowed at prio 0 */
    sip->priority_priv = (int) (kopt.priv_prio - 1);

    switch (kap->policy) {
    case SCHED_RR:
    case SCHED_OTHER:
        sip->interval = qtimeptr->nsec_inc * RTMUX_RR_INTERVAL_MUL;
        /* Fall Through */
    case SCHED_SPORADIC:
    case SCHED_FIFO:
        break;
    default:
        return EINVAL;
    }

    return user_slice_copyout(&info_slice, sip) ? EFAULT : EOK;
}

int kdecl ksys_sched_yield(thread_t *act, struct kcall_args_null *kap)
{
    (void) kap;
    SETKSTATUS(act, EOK);
    yield();

    /* FIFO may already have switched. Other policies set TIMESLICE and
     * kernel_exit handles that flag before returning to the caller.
     */
    return ENOERROR;
}
