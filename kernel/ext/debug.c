/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Locking discipline:
 *   Every kernel extension below is dispatched via syscall_priv, which acquires
 *   the kernel lock at entry.  The non-preemption markers in this file
 *   document where a fine-grained slock must be taken before mutating
 *   debugger / target-thread / target-process state once the kernel runs
 *   without the coarse lock.
 *
 *   Slocks needed (none of these exist yet):
 *     dep->lock            — per-debug_t lock for dep->flags / dep->tid
 *                            (the RTMUX_DEBUG_* flag/tid mutations).
 *     thp->lock            — per-thread lock for thp->flags / thp->reg /
 *                            RTMUX_FLG_THR_FROZEN; also needed for the
 *                            cpu_greg_load() write into a target thread
 *                            that is not the calling thread.
 *     prp->vec_slock       — already exists; needed to cover the
 *                            vector_lookup of the target thread_t inside
 *                            the kernel extension (today it's open-coded above
 * the switch). process_rcu — already exists; needed around lookup_pid
 *                            (via lookup_pid_rcu) for prp lifetime.
 *
 *   Lock order (when the slocks land):
 *     process_rcu  →  prp->vec_slock  →  dep->lock
 *                                     →  thp->lock
 *                                     →  chp->lock
 *
 *   Debugger object lifetime (prp->debugger): readers take no lock. Attach
 *   publishes the object with a compare-and-swap and detach takes it with an
 *   exchange, both under prp->vec_slock with the debug_detaching count, so no
 *   attach lands while a detach call runs, nor, after one that leaves a kill
 *   to its caller, before the process is gone. Detach
 *   frees the object after an RCU-sched grace period, so a reader inside the
 *   kernel (a debug call, a target thread's fault) never sees it freed;
 *   process destroy frees one still attached once the process has no threads
 *   and no pins. A debugger therefore never outlives its target.
 */

#include <core/globals.h>
#include <private/perfregs.h>

struct kcall_args_debug_process {
    pid_t pid;
    int tid;
    union rtmux_debug_data *data;
    enum rtmux_debug_request request;
};

/* Service a debugger request against a process or thread (kernel extension
 * body).
 *
 * Looks up the target process (and, where applicable, thread) and dispatches on
 * kap->request to read or write process/thread info, register sets, debug
 * flags, breakpoints, and run/stop/freeze state. Reports EOK or an errno back
 * to the calling thread. Parameters:
 *   args : pointer to a struct kcall_args_debug_process (pid, tid, request,
 * data)
 */
void kext_debug_process(void *args)
{
    process_t *prp;
    thread_t *thp, *act = get_active_thread(get_cpunum());
    debug_t *dep;
    struct kcall_args_debug_process *kap = args;
    int status;
    int stopped;
    int prp_pinned = 0;
    int thp_pinned = 0;
    unsigned tid;

    if (!(prp = lookup_pid_rcu(kap->pid))) {
        rcu_read_unlock(&process_rcu);
        kcall_err(act, ESRCH);
        return;
    }
    status = process_pin(prp);
    rcu_read_unlock(&process_rcu);
    if (status != EOK) {
        kcall_err(act, status);
        return;
    }
    prp_pinned = 1;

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
            /* Preempt-disable marker — needs thp->lock on the stopped target
             * thread; cpu_greg_load writes the full saved-register block.
             */
            cpu_greg_load(thp, (CPU_REGISTERS *) &kap->data->greg);
            status = EOK;
        }
        break;

    case RTMUX_DEBUG_GET_FPREG: /* pid:tid:debug_fpreg_t */
        if (thp) {
            FPU_REGISTERS *fpudata = FPUDATA_PTR(thp->fpudata);
            unsigned cpu = FPUDATA_CPU(thp->fpudata);

            status = ENXIO;
            if (fpudata) {
                if (FPUDATA_INUSE(thp->fpudata) && cpu != get_cpunum()) {
                    /* In use on another CPU; send ipi, restart kernel call */
                    SENDIPI(cpu, IPI_CONTEXT_SAVE);
                    if (thp_pinned)
                        tthread_unpin(thp);
                    if (prp_pinned)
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
        }
        break;

    case RTMUX_DEBUG_SET_FPREG: /* pid:tid:debug_fpreg_t */
        if (thp && stopped) {
            FPU_REGISTERS *fpudata = FPUDATA_PTR(thp->fpudata);
            unsigned cpu = FPUDATA_CPU(thp->fpudata);

            status = ENXIO;
            if (thp->fpudata) {
                if (FPUDATA_INUSE(thp->fpudata) && cpu != get_cpunum()) {
                    /* In use on another CPU; send ipi, restart kernel call */
                    SENDIPI(cpu, IPI_CONTEXT_SAVE);
                    if (thp_pinned)
                        tthread_unpin(thp);
                    if (prp_pinned)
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
            /* Preempt-disable marker — needs dep->lock for the dep->tid
             * read+write (returns previous tid, then installs the new one).
             */
            SETKSTATUS(act, dep->tid + 1);
            if (thp) {
                dep->tid = (int) thp->tid;
            }
            if (thp_pinned)
                tthread_unpin(thp);
            if (prp_pinned)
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
            /* Preempt-disable marker — needs thp->lock for the thp->flags RMW;
             * FROZEN bit is read by the dispatcher.
             */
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

            /* Preempt-disable marker — needs thp->lock for the thp->flags RMW.
             */
            atomic_clr(&thp->flags, RTMUX_FLG_THR_FROZEN);

            /* A debugger run leaves a frozen thread stopped, and with the
             * process running nothing else continues it once it is thawed. A
             * run still stepping over a breakpoint holds the other threads
             * itself, until the step ends. The fence pairs with the one in
             * thread_fault: either the end of the step finds the freeze gone,
             * or this finds the step over.
             */
            __atomic_thread_fence(__ATOMIC_SEQ_CST);
            if (frozen && !dep->skip_brk)
                thread_cont(prp, thp, 0);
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
            /* Preempt-disable marker — needs dep->lock for the dep->flags RMW.
             */
            dep->flags |= kap->data->flags;
            status = EOK;
        }
        break;

    case RTMUX_DEBUG_CLEAR_FLAG: /* pid:na:uint32_t */
        if (dep && kap->data &&
            !(kap->data->flags & ~(uint32_t) _DEBUG_FLAG_MASK)) {
            /* Preempt-disable marker — needs dep->lock for the dep->flags RMW.
             */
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
    if (prp_pinned)
        process_unpin(prp);
    if (status != EOK) {
        kcall_err(act, status);
    } else {
        /* Preempt-disable marker — SETKSTATUS writes act->status on the calling
         * thread; pure local write, but the BKL spans the entire dispatch
         * entry/exit so this stays as a marker. In a BKL-less world this is
         * lock-free (act IS this CPU; no cross-CPU writer of act->status).
         */
        SETKSTATUS(act, 0);
    }
}

/* debug_process_call wrapper: servers/roottask/proc/kext-wrappers.c */

struct kcall_args_debug_attach {
    pid_t pid;
    unsigned flags;
};

/* Attach a debugger to a process (kernel extension body).
 *
 * Rejects flags outside _DEBUG_FLAG_MASK (run-on-last-close,
 * kill-on-last-close) with EINVAL before looking at the target, so a bad flag
 * reports EINVAL whatever the pid names. Then looks up the target process,
 * rejects ROOTTASK_PID and already-debugged processes, allocates a debug_t and
 * installs it on prp->debugger with the requested flags. Fails with ESRCH /
 * EINVAL / EBUSY / ENOMEM as appropriate. Parameters:
 *   args : pointer to a struct kcall_args_debug_attach (pid + flags)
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
    if (!(prp = lookup_pid_rcu(kap->pid))) {
        rcu_read_unlock(&process_rcu);
        kcall_err(act, ESRCH);
        return;
    }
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

    /* Fill the object in before it is published, and publish it with one
     * compare-and-swap: two attaches racing on the same target cannot both
     * install one, and a reader that sees the pointer sees it filled in.
     * kext_process_destroy frees whatever is still attached once the process is
     * gone, so a debugger installed here never outlives its target.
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

/* debug_attach wrapper: servers/roottask/proc/kext-wrappers.c */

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

/* Look up and pin the process pid names for a detach, or NULL if there is none.
 */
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

/* Thaw every thread of prp that a debugger froze, and continue each one the
 * process lets run (thread_cont): a debugger run leaves a frozen thread
 * stopped, and the continue that ends a job-control stop releases only threads
 * that are not frozen. The process may be running, so each thread is looked up
 * under vec_slock and pinned, and continued after the lock is dropped
 * (thread_stop_slock ranks below it). Parameters:
 *   prp : the process being detached, pinned by the caller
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

        /* Thaw only a thread this can continue: one left frozen would stay
         * stopped for the next debugger to find, not stranded unmarked.
         */
        if (thp && (thp->flags & RTMUX_FLG_THR_FROZEN) &&
            tthread_pin(thp) == EOK) {
            atomic_clr(&thp->flags, RTMUX_FLG_THR_FROZEN);
            pinned = true;
        }
        kspinlock_unlock(&prp->vec_slock);
        if (!pinned)
            continue;
        thread_cont(prp, thp, 0);
        tthread_unpin(thp);
    }
}

/* Detach a debugger from a process (kernel extension body).
 *
 * Clears prp->debugger and, if the process was debug-stopped and is not
 * terminating, resolves the stop: under kill-on-last-close without
 * run-on-last-close the call reports 1 so the caller kills it, and otherwise
 * its threads continue. Threads the debugger froze are thawed unless the
 * process is killed or terminating, stopped or not. Frees the debug_t last.
 * Parameters:
 *   args : pointer to a struct kcall_args_debug_detach (pid)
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

    /* Take the object off the process first, so no new reader finds it, and
     * wait out the readers that loaded it before: a debug call, or a fault of a
     * target thread on another hart, still in the kernel. One of those can
     * still stop the process through the old object, so the stop is resolved
     * only after the grace period, when no stop can follow it.
     *
     * The wait runs unpinned. A hart that waits for this process's pins to
     * drain (process destroy or shutdown) spins inside a kernel call, so a
     * grace period waited for under a pin would wait on that hart, and that
     * hart on the pin. Debugger objects are charged to no process, so the
     * object can be freed whether or not the target is still there; the target
     * is looked up again, by its full pid, to resolve the stop. A freeze needs
     * dep, so one that loaded it ends within the grace period and none lands
     * after the thaw walk below.
     *
     * No attach installs a new debugger before this call returns: procfs opens
     * and closes a pid's debugger under its root_proc_lock, but a holder of the
     * debug capability attaches directly, so debug_detaching refuses an attach
     * from the exchange to the end. A detach whose target is gone by the time
     * it looks again leaves the count raised on a process that is being
     * destroyed. A detach that finds no debugger while another is under way
     * leaves the stop to that one, which knows the close flags it was taken
     * with: resolved here with the defaults, a kill-on-last-close stop would
     * resume and the other detach would see no stop to kill.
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

        /* A run from a breakpoint that has not finished its step over it: the
         * other threads are still held, with the process not marked stopped.
         */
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
     * thread to reap itself (exit_ready_stopped), and the last one out sends
     * the one teardown notification (thread_destroy). The extra notification
     * once sent from here dates from when exit held that one back; it went
     * through sigevent_proc, which cannot reach roottask (see
     * sigevent_notification_roottask), so it never arrived.
     *
     * Otherwise a stopped target runs again unless the debugger asked for
     * kill-on-last-close alone. One that asked for neither flag also leaves it
     * running: no debugger owns the stop once this one is gone, and a later one
     * could not resume it, as the debug-stopped flag that a debugger run needs
     * is cleared above. A thread the debugger froze is thawed for the same
     * reason, also when the process is no longer debug-stopped (a debugger run
     * leaves a frozen thread stopped) or is job-control stopped (cont_threads
     * then leaves every flag alone, and the SIGCONT that ends the job-control
     * stop releases only threads that are not frozen).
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

    /* A detach that leaves the kill to its caller stays under way until the
     * process is gone: a debugger attached before the kill landed would hold a
     * process about to die under it.
     */
    if (!kill)
        debug_detaching_drop(prp);
out:
    process_unpin(prp);

    /* Kill-on-last-close is roottask's to carry out, as for any SIGKILL: its
     * exit passes ready the stopped threads, retry the ones still on their way
     * into a stop, and record the wait status. The threads stay stopped until
     * then.
     */
    SETKSTATUS(act, kill);
}

/* debug_detach wrapper: servers/roottask/proc/kext-wrappers.c */

struct kcall_args_tctl_args {
    process_t *prp;
    int tid;
    struct kcall_args_thread_ctl tctl;
};

/* Apply a thread-control operation to a target thread (kernel extension body).
 *
 * Verifies the target thread exists within kap->prp, then runs
 * kcall_op_thread_ctl on it. On a real error it records the errno; on success
 * (ENOERROR or EOK) it sets the calling thread's status appropriately.
 * Parameters:
 *   data : pointer to a struct kcall_args_tctl_args (prp, tid, tctl)
 */
void kext_thread_ctl(void *data)
{
    thread_t *thp, *act = get_active_thread(get_cpunum());
    struct kcall_args_tctl_args *kap = (void *) data;
    int err;

    /* Verify the specified thread exists. */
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
            /* A caller that targeted itself may have moved to another hart and
             * be running there; its status was preset at kernel entry. Only
             * another target leaves it to be set here.
             */
            SETKSTATUS(act, 0);
        }
    }
}

/* kext_thread_ctl_call wrapper: servers/roottask/proc/kext-wrappers.c */
