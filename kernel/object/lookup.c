/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <core/globals.h>



/* The pid generation check keeps a stale pid off a recycled slot. */
process_t *rdecl lookup_pid(pid_t pid)
{
    process_t *prp;

    /* No process_vector_slock: vector_lookup tolerates a concurrent grow */
    if ((prp = vector_lookup(&process_vector, (unsigned) PINDEX(pid))) &&
        prp->pid == pid) {
        return prp;
    }

    return NULL;
}


/* Returns with an RCU-sched read section open, even on NULL; the caller must
 * close it and not keep prp past it. No blocking inside, and keep it short:
 * writers wait for the longest section.
 */
process_t *rdecl lookup_pid_rcu(pid_t pid)
{
    process_t *prp;

    rcu_sched_read_lock();
    if ((prp = vector_lookup(&process_vector, (unsigned) PINDEX(pid))) &&
        prp->pid == pid) {
        return prp;
    }
    return NULL;
}


connect_t *rdecl lookup_connect(uint64_t coid)
{
    return connect_lookup_in(get_active_thread(get_cpunum())->process, coid,
                             NULL, NULL);
}


/* lookup_rcvid opens two RCU read sections (one for cop in chancons, one for
 * thp in the client's threads) and leaves them open on every return, NULL
 * included; lookup_rcvid_release closes them. The per-CPU nesting counter makes
 * only the outermost release close them, so nested trap cleanup cannot end the
 * outer window early.
 */
volatile uint8_t rcvid_rcu_nesting[PROCESSORS_MAX];

void rdecl lookup_rcvid_open(void)
{
    unsigned cpu = get_cpunum();
    uint8_t old;

    old = __atomic_load_n(&rcvid_rcu_nesting[cpu], __ATOMIC_RELAXED);
    for (;;) {
        if (old == UINT8_MAX)
            crash();
        if (__atomic_compare_exchange_n(&rcvid_rcu_nesting[cpu], &old,
                                        (uint8_t) (old + 1), 0,
                                        __ATOMIC_ACQUIRE, __ATOMIC_RELAXED))
            break;
    }
    rcu_sched_read_lock();
    rcu_sched_read_lock();
}

connect_t *rdecl lookup_rcvid(kcall_args_t *kap, int rcvid, thread_t **thpp)
{
    connect_t *cop;
    process_t *client = NULL;
    thread_t *thp, *act = get_active_thread(get_cpunum());
    unsigned tid;

    lookup_rcvid_open();

    /* A disconnect clears cop->process at any moment (connect_detach,
     * connect_client_drop): read it once and use that copy below.
     */
    if (!(cop = vector_lookup(&act->process->chancons, MCINDEX(rcvid))) ||
        cop->type != TYPE_CONNECTION ||
        !(client = __atomic_load_n(&cop->process, __ATOMIC_ACQUIRE))) {
        kcall_err(act, ESRCH);
        return NULL;
    }

    tid = MTINDEX(rcvid);
    if (cop->flags & COF_NETCON) {
        if (!cop->un.remote.cred) {
            kcall_err(act, EBADF);
            return NULL;
        }

        /* A channel destroy clears cop->channel at any moment: read it once.
         * With no chp or no server process there is no thread to look up.
         */
        channel_t *chp = __atomic_load_n(&cop->channel, __ATOMIC_ACQUIRE);

        if (act->process == remote_ipc.prp &&
            (cop->scoid != MCINDEX(rcvid) || !chp ||
             chp->process != remote_ipc.prp)) {
            thp = chp && chp->process
                      ? vector_lookup(&chp->process->threads, tid)
                      : NULL;
            inject_remote_reach(REMOTE_RCVID_SERVICE);
        } else {
            /* Nothing guarantees a vthread at tid, and remote_ipc_send
             * dereferences the one it is given.
             */
            thp = vector_lookup(&vthread_vector, tid);
            if (!thp) {
                kcall_err(act, ESRCH);
                return NULL;
            }
            inject_remote_reach(REMOTE_RCVID_VTHREAD);
            if (kap) {
                *thpp = thp;
                return remote_ipc_send(kap, tid, cop, thp);
            }
        }
    } else {
        thp = vector_lookup(&client->threads, tid);
    }

    if (!thp) {
        if (kap && (KTYPE(act) == __KSYS_MSG_DELIVER_EVENT ||
                    KTYPE(act) == __KSYS_MSG_VERIFY_EVENT)) {
            /* Process-directed event to a vanished thread: use valid_thp */
            switch (SIGEV_GET_TYPE(kap->msg_deliver_event.event)) {
            case SIGEV_SIGNAL_THREAD:
            case SIGEV_UNBLOCK:
                break;

            default:
                thp = client->valid_thp;
            }
        }

        if (!thp) {
            kcall_err(act, ESRCH);
            return NULL;
        }
    }

    *thpp = thp;
    return cop;
}


/* A no-op at nesting 0, so trap paths may call it as a safety net. */
void rdecl lookup_rcvid_release(void)
{
    unsigned cpu = get_cpunum();
    uint8_t old;

    old = __atomic_load_n(&rcvid_rcu_nesting[cpu], __ATOMIC_RELAXED);
    for (;;) {
        if (old == 0)
            return;
        if (__atomic_compare_exchange_n(&rcvid_rcu_nesting[cpu], &old,
                                        (uint8_t) (old - 1), 0,
                                        __ATOMIC_RELEASE, __ATOMIC_RELAXED))
            break;
    }
    if (old == 1) {
        rcu_sched_read_unlock();
        rcu_sched_read_unlock();
    }
}


limits_t *rdecl lookup_limits(uid_t uid)
{
    limits_t *lip;

    for (lip = limits_list; lip; lip = lip->next) {
        if (lip->uid == uid) {
            break;
        }
    }

    return lip;
}
