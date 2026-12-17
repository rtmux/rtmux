/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <core/globals.h>

/* Bind the calling thread's address space to pid's (pid 0 unbinds), or with pid
 * < 0 return the current one. A foreign binding holds a process pin owned by
 * act->as_prp.
 */
void kext_process_bind(void *data)
{
    process_t *prp;
    pid_t pid = *(pid_t *) data;
    thread_t *act = get_active_thread(get_cpunum());
    int status;

    if (pid <= 0) {
        prp = NULL;
    } else if (!(prp = lookup_pid_rcu(pid))) {
        rcu_read_unlock(&process_rcu);
        kcall_err(act, ESRCH);
        return;
    } else if (prp->flags & RTMUX_FLG_PROC_TERMING) {
        rcu_read_unlock(&process_rcu);
        kcall_err(act, ESRCH);
        return;
    }

#ifndef NDEBUG
    if (prp) {
        /* Not already bound to a foreign as (unbound: as_prp is its own). */
        if (act->as_prp && act->as_prp != act->process)
            crash();
        if (prp->pid != pid)
            crash();
    }
    if (act != get_active_thread(get_cpunum())) {
        crash();
    }

    {
        if (act->process->pid != ROOTTASK_PID) {
            crash();
        }
    }
#endif

    if (pid >= 0) {
        status = thread_set_as_prp(act, prp);
        if (prp)
            rcu_read_unlock(&process_rcu);
        if (status != EOK) {
            kcall_err(act, status);
            return;
        }
    } else {
        prp = act->as_prp;
    }

    SETKSTATUS(act, prp ? prp->pid : 0);
}

/* Return the caller's process_t pointer, for roottask's startup self-discovery:
 * it has no other way to get one.
 */
void kext_self_prp(void *unused)
{
    (void) unused;
    thread_t *act = get_active_thread(get_cpunum());
    SETKSTATUS(act, act->process);
}

/* Return the caller's address_t pointer: roottask's own adp, which predates
 * process_create's adp_out.
 */
void kext_self_adp(void *unused)
{
    (void) unused;
    thread_t *act = get_active_thread(get_cpunum());
    SETKSTATUS(act, act->process->memory);
}
