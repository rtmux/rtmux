/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <core/globals.h>
#include "ext-pid.h"
#include <sys/memmsg.h>

struct kcall_args_stack_cont {
    pid_t pid;
    int tid;
    int err;
    struct _thread_attr *attr;
};

/* Resume a thread in STATE_STACK with its allocated stack, or fail it with
 * kap->err (self-kill). prp->vec_slock guards the lookup and the thp writes; it
 * is dropped before ready(), whose sched_slock ranks below PROCVEC.
 */
void kext_stack_cont(void *data)
{
    struct kcall_args_stack_cont *kap = data;
    process_t *prp;
    thread_t *act = get_active_thread(get_cpunum()), *thp;
    int status;

    if (!(prp = kext_lookup_pid(act, kap->pid)))
        return;
    rcu_read_lock(&tthread_rcu);
    kspinlock_lock(&prp->vec_slock);
    if ((thp = vector_lookup2(&prp->threads, (unsigned) (kap->tid - 1))) ==
            NULL ||
        (thp->state != STATE_STACK)) {
        kspinlock_unlock(&prp->vec_slock);
        rcu_read_unlock(&tthread_rcu);
        rcu_read_unlock(&process_rcu);
        kcall_err(act, ESRCH);
        return;
    }
    status = tthread_pin(thp);
    if (status != EOK) {
        kspinlock_unlock(&prp->vec_slock);
        rcu_read_unlock(&tthread_rcu);
        rcu_read_unlock(&process_rcu);
        kcall_err(act, status);
        return;
    }

    /* A thread of an exiting process dies instead of starting. */
    if (kap->err ||
        (prp->flags & (RTMUX_FLG_PROC_TERMING | RTMUX_FLG_PROC_DESTROYALL))) {
        thp->status = (void *) (intptr_t) (kap->err ? kap->err : ESRCH);
        atomic_or(&thp->flags, (RTMUX_FLG_THR_KILLSELF | RTMUX_FLG_THR_ONLYME));
    } else {
        struct _thread_attr *attr = kap->attr;

        thp->un.lcl.stackaddr = attr->stackaddr;
        thp->un.lcl.stacksize = attr->stacksize;
        if (thp->flags & RTMUX_FLG_THR_WAAA) {
            atomic_or(&thp->flags, RTMUX_FLG_THR_ALLOCED_STACK);
        } else {
            atomic_clr(&thp->flags, RTMUX_FLG_THR_ALLOCED_STACK);
        }
    }
    kspinlock_unlock(&prp->vec_slock);
    rcu_read_unlock(&tthread_rcu);
    rcu_read_unlock(&process_rcu);
    ready(thp);
    tthread_unpin(thp);
    SETKSTATUS(act, EOK);
}

struct kcall_args_stack_wait_info {
    union sigval value;
    pid_t *ppid;
    int *ptid;
    struct _thread_attr *attr;
};

/* Copy out the saved attributes of the STATE_STACK thread that the sync value's
 * (process index, tid) names. process_rcu covers the process_vector read and
 * prp; vec_slock covers the thp lookup and reads.
 */
void kext_stack_wait_info(void *data)
{
    struct kcall_args_stack_wait_info *kap = data;
    int id;
    process_t *prp;
    thread_t *thp;
    int ret;

    rcu_read_lock(&process_rcu);
    ret = -1;
    id = SYNC_PINDEX(kap->value.sival_int);
    if ((prp = vector_lookup(&process_vector, (unsigned) id)) &&
        SYNC_PINDEX(kap->value.sival_int) == PINDEX(prp->pid)) {
        kspinlock_lock(&prp->vec_slock);
        if ((thp = vector_lookup2(&prp->threads,
                                  SYNC_TID(kap->value.sival_int))) &&
            (thp->state == STATE_STACK)) {
            struct _thread_attr *attr = kap->attr;

            *kap->ppid = prp->pid;
            *kap->ptid = (int) (thp->tid + 1);
            attr->stackaddr = thp->un.lcl.stackaddr;
            attr->stacksize = thp->un.lcl.stacksize;
            if (thp->flags & RTMUX_FLG_THR_WAAA) {
                attr->flags = (int) (uintptr_t) thp->next.thread;
                attr->guardsize = (unsigned) (uintptr_t) thp->prev.thread;
                attr->prealloc = (unsigned) (uintptr_t) thp->status;
            } else {
                attr->flags = 0;
                attr->prealloc = 0;
                attr->guardsize = ~0U;
            }

            ret = 0;
        }
        kspinlock_unlock(&prp->vec_slock);
    }
    rcu_read_unlock(&process_rcu);
    SETKSTATUS(get_active_thread(get_cpunum()), ret);
}
