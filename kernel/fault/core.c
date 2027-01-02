/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * User fault handling. With no signals, a fault either goes to an attached
 * debugger or kills the process. Kernel faults never come here: they go to
 * crash_rendezvous() (kernel/printk/kprintf.c).
 */

#include <core/globals.h>


/* Fatal fault: record it for the wait status and destroy every thread. */
void rdecl deliver_fault(thread_t *thp, siginfo_t *info)
{
    process_t *prp = thp->process;
    thread_t *t;
    int tid, got;

    /* Any process can fault on purpose, as often as it can respawn. */
    KPRINTF_RATELIMITED(
        "user fault: pid=%d tid=%d signo=%d code=%d fltno=%d addr=%p ip=%p\n",
        prp ? prp->pid : -1, thp->tid, info->si_signo, info->si_code,
        info->si_fltno, info->si_addr, info->si_fltip);

    /* Defensive: only a recycled, already-destroyed thread has no process. */
    if (!prp)
        return;

#ifdef CONFIG_DEBUG_INJECT
    /* A reaped thread must never have returned to user mode: its process soul
     * may belong to an unrelated process now, which this would kill.
     */
    if (vector_lookup2(&prp->threads, thp->tid) != thp) {
        kprintf(
            "FATAL: fault on thread %p (tid %d) not in process %p "
            "(pid %d): a reaped thread ran in user mode\n",
            (void *) thp, thp->tid, (void *) prp, prp->pid);
        crash();
    }
#endif

    prp->fault_siginfo = *info;

    /* thread_destroyall marks every thread DETACHED | KILLSELF; blocked ones
     * must also be destroyed explicitly so the KILLSELF is processed.
     */
    inject_fault_kill_begin(thp);
    kspinlock_lock(&prp->vec_slock);
    thread_destroyall(thp);
    kspinlock_unlock(&prp->vec_slock);
    inject_fault_kill_window(thp);

    /* Read each slot under vec_slock (a grow frees the old buffer), but do not
     * hold it across thread_destroy, which takes it. t stays valid after the
     * unlock: threads are freed only after an RCU-sched grace period, and
     * nothing here blocks before thread_destroy.
     */
    for (tid = 0;; ++tid) {
        kspinlock_lock(&prp->vec_slock);
        if (tid >= prp->threads.nentries) {
            kspinlock_unlock(&prp->vec_slock);
            break;
        }

        /* VECP2 so an unjoined zombie, whose slot is flagged invalid, is reaped
         * too; thread_destroyall detached it.
         */
        got = ((t = VECP2(t, &prp->threads, tid)) && t != thp);
        kspinlock_unlock(&prp->vec_slock);
        if (got)
            thread_destroy(t);
    }
}


/* A thread faulted in user space. code_signo = signo | (si_code << 8) |
 * (fault_num << 16). An attached debugger gets first crack.
 */
void rdecl usr_fault(int code_signo, thread_t *thp, uintptr_t addr)
{
    process_t *prp = thp->process;
    siginfo_t info;

    /* Atomic: other harts set KILLSELF / KCALL_ERR_SET on the same word. */
    if (thp->flags & RTMUX_FLG_THR_V86) {
        atomic_clr((volatile unsigned *) &thp->flags, RTMUX_FLG_THR_V86);
        kcall_err(thp, EFAULT);
        return;
    }

    memset(&info, 0, sizeof info);
    info.si_signo = SIGCODE_SIGNO(code_signo);
    info.si_code = SIGCODE_CODE(code_signo);
    info.si_fltno = SIGCODE_FAULT(code_signo);
    info.si_bdslot = (code_signo & SIGCODE_BDSLOT) ? 1 : 0;
    info.si_addr = (void *) addr;
    info.si_fltip = (void *) KIP(thp);

    /* No si_status: it shares storage with si_addr. */

    if (info.si_code <= SI_USER)
        crash();
    if (prp && prp->debugger && debug_thread_fault(thp, &info))
        return;
    deliver_fault(thp, &info);
}
