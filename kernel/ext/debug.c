/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Lock order: process_rcu -> prp->vec_slock -> chp->lock.
 *
 * Debugger object lifetime (prp->debugger): readers take no lock. Attach
 * publishes it with a compare-and-swap and detach takes it with an exchange,
 * both under prp->vec_slock with the debug_detaching count, so no attach lands
 * while a detach runs, nor, after one that leaves a kill to its caller, before
 * the process is gone. Detach frees it after an RCU-sched grace period, so a
 * reader in the kernel never sees it freed; process destroy frees one still
 * attached once the process has no threads and no pins.
 */

#include <core/globals.h>
#include "ext-pid.h"
#include <private/perfregs.h>

struct kcall_args_debug_process {
    pid_t pid;
    int tid;
    union rtmux_debug_data *data;
    enum rtmux_debug_request request;
};

/* Service a debugger request against a process or thread. */
void kext_debug_process(void *args)
{
    process_t *prp;
    thread_t *thp, *act = get_active_thread(get_cpunum());
    debug_t *dep;
    struct kcall_args_debug_process *kap = args;
    int status;
    int stopped;
    int thp_pinned = 0;
    unsigned tid;

    if (!(prp = kext_pin_pid(act, kap->pid)))
        return;

    /* Valid until this call leaves the kernel: a detach frees it only after an
     * RCU-sched grace period, and process destroy only once the pin is gone.
     */
    dep = __atomic_load_n(&prp->debugger, __ATOMIC_ACQUIRE);

    if (kap->request == RTMUX_DEBUG_PROCESS_INFO ||
        kap->request == RTMUX_DEBUG_SET_FLAG ||
        kap->request == RTMUX_DEBUG_CLEAR_FLAG ||
        (prp->flags & RTMUX_FLG_PROC_TERMING)) {
        tid = 0;
    } else if (dep && kap->tid == 0) {
        tid = (unsigned) (dep->tid + 1);
    } else {
        tid = (unsigned) kap->tid;
    }

    thp = 0;
    if (tid > 0) {
        kspinlock_lock(&prp->vec_slock);
        thp = vector_search(&prp->threads, tid - 1,
                            (kap->request == RTMUX_DEBUG_THREAD_INFO ||
                             kap->request == RTMUX_DEBUG_STOP)
                                ? (unsigned *) &tid
                                : 0);
        if (thp)
            status = tthread_pin(thp);
        kspinlock_unlock(&prp->vec_slock);
        if (!thp) {
            status = ESRCH;
            goto out;
        }
        if (status != EOK)
            goto out;
        thp_pinned = 1;
    }

    stopped = 0;
    if (thp && ((thp->flags & RTMUX_FLG_THR_TO_BE_STOPPED) ||
                (thp->state != STATE_RUNNING && thp->state != STATE_READY))) {
        stopped = 1;
    }

    status = EINVAL;
    switch (kap->request) {
    case RTMUX_DEBUG_PROCESS_INFO: /* pid:na:debug_process_t */
        status = debug_process(prp, &kap->data->process);
        break;

    case RTMUX_DEBUG_THREAD_INFO: /* pid:tid:debug_thread_t */
        status = debug_thread(prp, thp, &kap->data->thread);
        break;

    case RTMUX_DEBUG_GET_GREG: /* pid:tid:debug_greg_t */
        if (thp) {
            memcpy(&kap->data->greg, &thp->reg, sizeof thp->reg);
            status = EOK;
        }
        break;

    case RTMUX_DEBUG_SET_GREG: /* pid:tid:debug_greg_t */
        if (stopped) {
            cpu_greg_load(thp, (CPU_REGISTERS *) &kap->data->greg);
            status = EOK;
        }
        break;

    case RTMUX_DEBUG_GET_FPREG: /* pid:tid:debug_fpreg_t */
        if (thp) {
#ifdef CPU_DEBUG_FPREG
            memcpy(&kap->data->fpreg, &CPU_DEBUG_FPREG(thp),
                   sizeof(FPU_REGISTERS));
            status = EOK;
#else
            FPU_REGISTERS *fpudata = FPUDATA_PTR(thp->fpudata);
            unsigned cpu = FPUDATA_CPU(thp->fpudata);

            status = ENXIO;
            if (fpudata) {
                if (FPUDATA_INUSE(thp->fpudata) && cpu != get_cpunum()) {
                    /* In use on another CPU; send ipi, restart kernel call */
                    SENDIPI(cpu, IPI_CONTEXT_SAVE);
                    if (thp_pinned)
                        tthread_unpin(thp);
                    process_unpin(prp);
                    KCALL_RESTART(act);
                    return;
                }
                if (pcpu_array[thp->runcpu].pc_active_fpu == thp) {
                    if (get_cpunum() == thp->runcpu) {
                        cpu_force_fpu_save(thp);
                        pcpu_array[get_cpunum()].pc_active_fpu = NULL;
                    }
                    /* else: the area was saved at the thread's last trap */
                }
                memcpy(&kap->data->fpreg, fpudata, sizeof *fpudata);
                status = EOK;
            } else if (thp->un.lcl.tls && thp->un.lcl.tls->__fpuemu_data) {
                /* @@@ NEED TO FIND PROPER SIZE OF EMULATOR DATA */
                memcpy(&kap->data->fpreg, thp->un.lcl.tls->__fpuemu_data,
                       sizeof(*fpudata) + 256);
                status = EOK;
            }
#endif
        }
        break;

    case RTMUX_DEBUG_SET_FPREG: /* pid:tid:debug_fpreg_t */
        if (thp && stopped) {
#ifdef CPU_DEBUG_FPREG
            memcpy(&CPU_DEBUG_FPREG(thp), &kap->data->fpreg,
                   sizeof(FPU_REGISTERS));
            status = EOK;
#else
            FPU_REGISTERS *fpudata = FPUDATA_PTR(thp->fpudata);
            unsigned cpu = FPUDATA_CPU(thp->fpudata);

            status = ENXIO;
            if (thp->fpudata) {
                if (FPUDATA_INUSE(thp->fpudata) && cpu != get_cpunum()) {
                    /* In use on another CPU; send ipi, restart kernel call */
                    SENDIPI(cpu, IPI_CONTEXT_SAVE);
                    if (thp_pinned)
                        tthread_unpin(thp);
                    process_unpin(prp);
                    KCALL_RESTART(act);
                    return;
                }
                if (pcpu_array[thp->runcpu].pc_active_fpu == thp) {
                    if (get_cpunum() == thp->runcpu) {
                        cpu_force_fpu_save(thp);
                        pcpu_array[get_cpunum()].pc_active_fpu = NULL;
                    } else {
                        /* Drop the remote hart's claim so the thread reloads
                         * the written state on its next FP use.
                         */
                        struct thread_entry *me = thp;

                        __atomic_compare_exchange_n(
                            &pcpu_array[thp->runcpu].pc_active_fpu, &me, NULL,
                            0, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED);
                    }
                }
                memcpy(fpudata, &kap->data->fpreg, sizeof *fpudata);
                status = EOK;
            } else if (thp->un.lcl.tls && thp->un.lcl.tls->__fpuemu_data) {
                /* @@@ NEED TO FIND PROPER SIZE OF EMULATOR DATA */
                memcpy(thp->un.lcl.tls->__fpuemu_data, &kap->data->fpreg,
                       sizeof(*fpudata) + 256);
                status = EOK;
            }
#endif
        }
        break;

    case RTMUX_DEBUG_STOP: /* pid:na:na */
        if (dep) {
            status = debug_stop(prp);
        }
        break;

    case RTMUX_DEBUG_RUN: /* pid:tid:debug_run_t */
        if (dep && stopped) {
            status = debug_run(prp, &kap->data->run);
        }
        break;

    case RTMUX_DEBUG_CURTHREAD: /* pid:tid:NULL */
        if (dep) {
            /* Returns the previous tid, then installs the new one. */
            SETKSTATUS(act, dep->tid + 1);
            if (thp) {
                dep->tid = (int) thp->tid;
            }
            if (thp_pinned)
                tthread_unpin(thp);
            process_unpin(prp);
            return;
        }
        break;

    case RTMUX_DEBUG_FREEZE: /* pid:tid:NULL */
        if (!thp) {
            status = EINVAL;
            break;
        }

        /* Only for an attached debugger, so no freeze lands after a detach's
         * thaw walk (see kext_debug_detach).
         */
        if (dep && stopped) {
            atomic_or(&thp->flags, RTMUX_FLG_THR_FROZEN);
            status = EOK;
        }
        break;

    case RTMUX_DEBUG_THAW: /* pid:tid:NULL */
        if (!thp) {
            status = EINVAL;
            break;
        }

        /* Only for an attached debugger, as a freeze: with a detach under way,
         * the thaw is the detach's, which resolves the stop as a whole.
         */
        if (dep && stopped) {
            bool frozen = (thp->flags & RTMUX_FLG_THR_FROZEN) != 0;

            atomic_clr(&thp->flags, RTMUX_FLG_THR_FROZEN);

            /* A debugger run leaves a frozen thread stopped, so continue it
             * here, unless a run stepping over a breakpoint still holds the
             * others. The fence pairs with thread_fault's: either the step's
             * end finds the freeze gone, or this finds the step over.
             */
            __atomic_thread_fence(__ATOMIC_SEQ_CST);
            if (frozen && !dep->skip_brk)
                thread_cont(prp, thp, 0, false);
            status = EOK;
        }
        break;

    case RTMUX_DEBUG_BREAK: /* pid:na:debug_break_t */
        if (dep && stopped) {
            status = debug_break(prp, &kap->data->brk);
        }
        break;

    case RTMUX_DEBUG_GET_BREAKLIST: /* pid:na:debug_breaklist_t */
        status = debug_break_list(prp, &kap->data->brklist);
        break;

    case RTMUX_DEBUG_SET_FLAG: /* pid:na:uint32_t */
        if (dep && kap->data &&
            !(kap->data->flags & ~(uint32_t) _DEBUG_FLAG_MASK)) {
            dep->flags |= kap->data->flags;
            status = EOK;
        }
        break;

    case RTMUX_DEBUG_CLEAR_FLAG: /* pid:na:uint32_t */
        if (dep && kap->data &&
            !(kap->data->flags & ~(uint32_t) _DEBUG_FLAG_MASK)) {
            dep->flags &= ~kap->data->flags;
            status = EOK;
        }
        break;

    case RTMUX_DEBUG_GET_ALTREG: /* pid:tid:debug_altreg_t */
        if (thp) {
            status = cpu_debug_get_altregs(thp, &kap->data->altreg);
        }
        break;

    case RTMUX_DEBUG_SET_ALTREG: /* pid:tid:debug_altreg_t */
        if (thp) {
            status = cpu_debug_set_altregs(thp, &kap->data->altreg);
        }
        break;

    case RTMUX_DEBUG_GET_PERFREG:
        if (thp) {
            status = cpu_debug_get_perfregs(thp, &kap->data->perfreg);
        }
        break;

    case RTMUX_DEBUG_SET_PERFREG:
        if (thp && !stopped)
            status = EINVAL;
        else {
            if ((kap->data->flags & ~PERFREGS_ENABLED_FLAG) ==
                cpu_perfreg_id()) {
                status = cpu_debug_set_perfregs(thp, &kap->data->perfreg);
            } else
                status = ENODEV;
        }
        break;
    }

out:
    if (thp_pinned)
        tthread_unpin(thp);
    process_unpin(prp);
    if (status != EOK) {
        kcall_err(act, status);
    } else {
        SETKSTATUS(act, 0);
    }
}

struct kcall_args_debug_attach {
    pid_t pid;
    unsigned flags;
};

/* Attach a debugger to a process. A bad flag reports EINVAL whatever the pid
 * names; roottask and an already-debugged process are refused.
 */
void kext_debug_attach(void *args)
{
    struct kcall_args_debug_attach *kap = args;
    unsigned flags = kap->flags; /* read once: kap is the caller's memory */
    process_t *prp;
    thread_t *act = get_active_thread(get_cpunum());
    debug_t *dep;

    /* The other debug flags are status the kernel sets; an attach that stored
     * one would report a stop or a trace that never happened.
     */
    if (flags & ~(unsigned) _DEBUG_FLAG_MASK) {
        kcall_err(act, EINVAL);
        return;
    }
    if (!(prp = kext_lookup_pid(act, kap->pid)))
        return;
    if (process_pin(prp) != EOK) {
        rcu_read_unlock(&process_rcu);
        kcall_err(act, ESRCH);
        return;
    }
    rcu_read_unlock(&process_rcu);

    if (prp->pid == ROOTTASK_PID) {
        process_unpin(prp);
        kcall_err(act, EINVAL);
        return;
    }

    /* Fill in, then publish with one compare-and-swap: racing attaches cannot
     * both install, and a reader that sees the pointer sees it filled in.
     */
    if (!(dep = object_alloc(NULL, &debug_souls))) {
        process_unpin(prp);
        kcall_err(act, ENOMEM);
        return;
    }
    dep->process = prp;
    dep->flags = flags;
    {
        debug_t *none = NULL;
        bool installed = false;

        /* Not while a detach is resolving the last debugger's stop: it would
         * clear this one's stop or thaw what it froze.
         */
        kspinlock_lock(&prp->vec_slock);
        if (!prp->debug_detaching)
            installed =
                __atomic_compare_exchange_n(&prp->debugger, &none, dep, 0,
                                            __ATOMIC_RELEASE, __ATOMIC_RELAXED);
        kspinlock_unlock(&prp->vec_slock);
        if (!installed) {
            object_free(NULL, &debug_souls, dep);
            process_unpin(prp);
            kcall_err(act, EBUSY);
            return;
        }
    }
    process_unpin(prp);
    SETKSTATUS(act, 0);
}

struct kcall_args_debug_detach {
    pid_t pid;
};

/* End one detach's refusal of attaches on prp (see kext_debug_detach). */
static void debug_detaching_drop(process_t *prp)
{
    kspinlock_lock(&prp->vec_slock);
    prp->debug_detaching--;
    kspinlock_unlock(&prp->vec_slock);
}

/* Look up and pin pid's process for a detach, or NULL. */
static process_t *debug_pin_pid(pid_t pid)
{
    process_t *prp = lookup_pid_rcu(pid);

    if (prp && prp->pid != 0)
        process_pin_reserved(prp);
    else
        prp = NULL;
    rcu_read_unlock(&process_rcu);
    return prp;
}

/* Thaw and continue every thread of prp (pinned) that a debugger froze: a
 * debugger run leaves one stopped, and a job-control continue releases only
 * unfrozen threads. Each is pinned under vec_slock and continued after it is
 * dropped (thread_stop_slock ranks below it).
 */
static void debug_detach_thaw(process_t *prp)
{
    for (unsigned tid = 0;; ++tid) {
        thread_t *thp;
        bool pinned = false;

        kspinlock_lock(&prp->vec_slock);
        if (tid >= (unsigned) prp->threads.nentries) {
            kspinlock_unlock(&prp->vec_slock);
            return;
        }
        thp = vector_lookup2(&prp->threads, tid);

        /* Thaw only a thread this can continue (pinned). */
        if (thp && (thp->flags & RTMUX_FLG_THR_FROZEN) &&
            tthread_pin(thp) == EOK) {
            atomic_clr(&thp->flags, RTMUX_FLG_THR_FROZEN);
            pinned = true;
        }
        kspinlock_unlock(&prp->vec_slock);
        if (!pinned)
            continue;
        thread_cont(prp, thp, 0, false);
        tthread_unpin(thp);
    }
}

/* Detach a debugger from a process and resolve its stop: reports 1 under
 * kill-on-last-close alone so the caller kills it, else its threads continue
 * and frozen ones are thawed. A terminating process is left alone.
 */
void kext_debug_detach(void *args)
{
    struct kcall_args_debug_detach *kap = args;
    pid_t pid = kap->pid; /* read once: both lookups must name one process */
    process_t *prp;
    debug_t *dep;
    thread_t *act = get_active_thread(get_cpunum());
    unsigned flags = _DEBUG_FLAG_RLC;
    int kill = 0;
    bool stopped, stepping = false;

    if (!(prp = debug_pin_pid(pid))) {
        kcall_err(act, ESRCH);
        return;
    }

    /* Take the object off first, then wait out the readers that loaded it (a
     * debug call, a target fault on another hart): one can still stop the
     * process through it, so the stop is resolved only after the grace period.
     * A freeze needs dep, so none lands after the thaw walk below.
     *
     * The wait runs unpinned: a hart draining this process's pins spins in a
     * kernel call, so waiting under a pin would deadlock with it. The object is
     * charged to no process, so it is freed either way, and the target is
     * looked up again by full pid.
     *
     * debug_detaching refuses an attach (a debug-capability holder attaches
     * directly) from the exchange to the end. A detach that finds no debugger
     * while another runs leaves the stop to that one, which knows the close
     * flags it was taken with.
     */
    kspinlock_lock(&prp->vec_slock);
    dep = __atomic_exchange_n(&prp->debugger, NULL, __ATOMIC_ACQ_REL);
    if (!dep && prp->debug_detaching) {
        kspinlock_unlock(&prp->vec_slock);
        goto out;
    }
    prp->debug_detaching++;
    kspinlock_unlock(&prp->vec_slock);
    if (dep) {
        flags = dep->flags;
        process_unpin(prp);
        (void) rcu_sched_synchronize();

        /* Mid-step over a breakpoint: the other threads are still held. */
        stepping = dep->skip_brk != NULL;
        debug_free(dep);
        if (!(prp = debug_pin_pid(pid))) {
            SETKSTATUS(act, 0);
            return;
        }
    }
    stopped = (prp->flags & RTMUX_FLG_PROC_DEBUG_STOPPED) != 0;
    if (stopped)
        PROC_FLG_CLR(prp, RTMUX_FLG_PROC_DEBUG_STOPPED);

    /* A terminating process is left alone: its exit readies every stopped
     * thread (exit_ready_stopped). Otherwise a stopped target runs again unless
     * only kill-on-last-close was asked: with neither flag no later debugger
     * could resume it, as the debug-stopped flag is cleared above. Frozen
     * threads are thawed whether or not the process is still stopped.
     */
    if (!(prp->flags & RTMUX_FLG_PROC_TERMING)) {
        if (stopped &&
            (flags & (_DEBUG_FLAG_RLC | _DEBUG_FLAG_KLC)) == _DEBUG_FLAG_KLC)
            kill = 1;
        else {
            if (stopped || stepping)
                cont_threads(prp, 0);
            debug_detach_thaw(prp);
        }
    }

    /* One that leaves the kill to its caller stays under way until the process
     * is gone.
     */
    if (!kill)
        debug_detaching_drop(prp);
out:
    process_unpin(prp);

    /* Roottask carries out kill-on-last-close, as any SIGKILL. */
    SETKSTATUS(act, kill);
}

struct kcall_args_tctl_args {
    process_t *prp;
    int tid;
    struct kcall_args_thread_ctl tctl;
};

/* Apply a thread-control operation to thread tid of kap->prp. */
void kext_thread_ctl(void *data)
{
    thread_t *thp, *act = get_active_thread(get_cpunum());
    struct kcall_args_tctl_args *kap = (void *) data;
    int err;

    if ((thp = vector_lookup2(&kap->prp->threads, (unsigned) (kap->tid - 1))) ==
        NULL) {
        kcall_err(act, ESRCH);
        return;
    }

    err = kcall_op_thread_ctl(act, thp, &kap->tctl);
    if (err != ENOERROR) {
        if (err != EOK) {
            kcall_err(act, err);
        } else if (thp != act) {
            /* A self-target may be running on another hart already; its status
             * was preset at kernel entry.
             */
            SETKSTATUS(act, 0);
        }
    }
}
