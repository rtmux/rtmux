/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <core/globals.h>

/* Fill a debug_process_t snapshot. Fields kept in root_process_t (umask, pgrp,
 * sid, signal masks) are zero here; roottask fills them for procfs.
 */
int rdecl debug_process(process_t *prp, debug_process_t *dpp)
{
    credential_t *crp;
    uint64_t runtime;
    uint64_t systime;

    do {
        runtime = prp->running_time;
    } while (runtime != prp->running_time);
    systime = process_system_time(prp, runtime);
    dpp->utime = runtime - systime;
    dpp->stime = systime;
    dpp->cutime = prp->kids_running_time - prp->kids_system_time;
    dpp->cstime = prp->kids_system_time;
    dpp->start_time = prp->start_time;
    dpp->pid = prp->pid;
    dpp->parent = prp->parent ? prp->parent->pid : 0;
    dpp->flags = prp->flags;

    dpp->umask = 0;
    dpp->child = prp->child ? prp->child->pid : 0;
    dpp->sibling = prp->sibling ? prp->sibling->pid : 0;

    dpp->pgrp = 0;
    dpp->sid = 0;
    dpp->base_address = prp->base_addr;
    dpp->initial_stack = prp->initial_sp;
    if ((crp = prp->cred)) {
        dpp->uid = crp->info.ruid;
        dpp->gid = crp->info.rgid;
        dpp->euid = crp->info.euid;
        dpp->egid = crp->info.egid;
        dpp->suid = crp->info.suid;
        dpp->sgid = crp->info.sgid;
    } else {
        dpp->uid = dpp->gid = dpp->euid = dpp->egid = dpp->suid = dpp->sgid = 0;
    }
    memset(&dpp->sig_ignore, 0, sizeof(dpp->sig_ignore));
    memset(&dpp->sig_queue, 0, sizeof(dpp->sig_queue));
    memset(&dpp->sig_pending, 0, sizeof(dpp->sig_pending));
    dpp->num_chancons = prp->chancons.nentries - prp->chancons.nfree;
    dpp->num_fdcons = prp->fdcons.nentries - prp->fdcons.nfree;
    dpp->num_threads = prp->threads.nentries - prp->threads.nfree;
    dpp->num_timers = prp->timers.nentries - prp->timers.nfree;
    dpp->priority = prp->process_priority;
    dpp->pls = (uintptr_t) prp->pls;
    debug_moduleinfo(prp, NULL, &dpp->extsched);
    memset(dpp->reserved2, 0x00, sizeof dpp->reserved2);
    dpp->sigstub = 0;
    dpp->canstub = (uintptr_t) prp->canstub;
    memset(dpp->reserved, 0x00, sizeof dpp->reserved);
    return EOK;
}



/* The IPC caller holds the connection and channel through publication. */
void debug_set_blocked_connect(thread_t *thp, connect_t *cop, channel_t *chp)
{
    if (cop->flags & COF_NETCON) {
        thp->debug_connect.coid = (int32_t) cop->un.remote.coid;
        thp->debug_connect.nd = RTMUX_LOCAL_NODE;
        thp->debug_connect.pid = chp && chp->process ? chp->process->pid : -1;
        thp->debug_connect.chid = chp ? chp->chid : -1;
    } else {
        thp->debug_connect.coid = (int32_t) thp->args.ms.coid;
        thp->debug_connect.nd = cop->un.lcl.nd;
        thp->debug_connect.pid = cop->un.lcl.pid;
        thp->debug_connect.chid = (int32_t) cop->un.lcl.chid;
    }
    thp->debug_connect.scoid = cop->scoid | RTMUX_SIDE_CHANNEL;
}

/* Fill a debug_thread_t snapshot; thp NULL marks it IPINVAL and returns ESRCH.
 * Signal fields and siginfo are zero (roottask owns them).
 */
int rdecl debug_thread(process_t *prp, thread_t *thp, debug_thread_t *dtp)
{
    debug_t *dep;
    uint64_t runtime;

    dtp->flags = 0;
    if (thp) {
        if ((thp->flags & RTMUX_FLG_THR_TO_BE_STOPPED) ||
            thp->state == STATE_DEAD || thp->state == STATE_STOPPED) {
            dtp->flags |= _DEBUG_FLAG_STOPPED;
        }
    } else {
        memset(dtp, 0x00, sizeof *dtp);
        dtp->flags |= _DEBUG_FLAG_IPINVAL;
    }

    memset(&dtp->info, 0, sizeof dtp->info);
    if ((dep = prp->debugger)) {
        dtp->why = (uint16_t) dep->why;
        dtp->what = (uint16_t) dep->what;
        dtp->flags |= dep->flags;
        if (thp && dep->tid == thp->tid) {
            dtp->flags |= _DEBUG_FLAG_CURTID;
        }
    } else if (prp->flags & RTMUX_FLG_PROC_TERMING) {
        dtp->why = (uint16_t) _DEBUG_WHY_TERMINATED;
        dtp->what = 0;
    } else if ((prp->flags & RTMUX_FLG_PROC_COREDUMP) &&
               prp->valid_thp == thp) {
        dtp->why = (uint16_t) _DEBUG_WHY_SIGNALLED;
        dtp->what = 0;
    } else {
        dtp->why = _DEBUG_WHY_REQUESTED;
        dtp->what = 0;
    }
    if (prp->pid == ROOTTASK_PID) {
        dtp->flags |= _DEBUG_FLAG_ISSYS;
    }

    dtp->pid = prp->pid;
    if (!thp) {
        return ESRCH;
    }

    do {
        runtime = thp->running_time;
    } while (runtime != thp->running_time);
    dtp->sutime = runtime;
    dtp->start_time = thp->start_time;
    dtp->tid = (int) (thp->tid + 1); /* 1-based POSIX tid */
    dtp->ip = (dtp->flags & _DEBUG_FLAG_IPINVAL) ? 0 : KIP(thp);
    dtp->sp = KSP(thp);
    dtp->stkbase = (uintptr_t) thp->un.lcl.stackaddr;
    dtp->stksize = thp->un.lcl.stacksize;
    dtp->tls = (uintptr_t) thp->un.lcl.tls;
    dtp->tid_flags = thp->flags & RTMUX_FLG_THR_PUBLIC_MASK;
    dtp->priority = thp->priority;
    dtp->real_priority = thp->real_priority;
    dtp->policy = thp->policy;
    dtp->syscall = (int16_t) _TRACE_GETSYSCALL(thp->syscall);
    memset(&dtp->blocked, 0, sizeof dtp->blocked);
    switch (dtp->state = thp->state) {
    case STATE_SEND:
    case STATE_REPLY:
        dtp->blocked.connect = thp->debug_connect;
        break;
    case STATE_WAITTHREAD:
    case STATE_JOIN:
        dtp->blocked.join.tid = thp->debug_join_tid;
        break;
    case STATE_RECEIVE:
        dtp->blocked.channel.chid = thread_last_chid(thp);
        break;
    case STATE_WAITPAGE:
        waitpage_status_get(thp, dtp);
        break;
    case STATE_MUTEX:
    case STATE_CONDVAR:
        dtp->blocked.sync.sync = thp->debug_sync_mutex;
        break;
    case STATE_STACK:
        dtp->blocked.stack.size =
            (thp->flags & RTMUX_FLG_THR_WAAA) ? thp->un.lcl.stacksize : 0;
        break;
    default:
        break;
    }
    dtp->last_cpu = (uint16_t) thp->runcpu;
    dtp->timeout = thp->timeout_flags;
    dtp->last_chid = thread_last_chid(thp);
    memset(&dtp->sig_blocked, 0, sizeof(dtp->sig_blocked));

    dtp->nsec_since_block = get_nsec_since_block(thp);

    memset(&dtp->sig_pending, 0, sizeof(dtp->sig_pending));
    debug_moduleinfo(prp, thp, &dtp->extsched);
    memset(dtp->reserved2, 0x00, sizeof dtp->reserved2);
    return EOK;
}


/* Nanoseconds since thp last blocked, or 0 while READY or RUNNING. */
uint64_t get_nsec_since_block(thread_t *thp)
{
    if (thp->state == STATE_READY || thp->state == STATE_RUNNING)
        return 0ULL;

    /* A thread still current on its hart has published its wait but not
     * switched away, and the switch stamps timestamp_last_block
     * (sched_account_switch): it has not been blocked for any time yet.
     */
    unsigned cpu = __atomic_load_n(&thp->runcpu, __ATOMIC_RELAXED);
    if (cpu < CONFIG_PROCESSORS_MAX &&
        __atomic_load_n(&pcpu_array[cpu].pc_curthread, __ATOMIC_ACQUIRE) == thp)
        return 0ULL;

    uint64_t snapshot, ts = thp->timestamp_last_block;
    snap_time(&snapshot, 0);
    return snapshot > ts ? snapshot - ts : 0ULL;
}


static int debug_code;

/* Notify the proc service of a debug event on pid; priority -1 uses the active
 * thread's real priority.
 */
static void debug_event(pid_t pid, int priority)
{
    struct sigevent event;

    event.sigev_notify = SIGEV_NOTIFICATION;
    event.sigev_coid = ROOTTASK_COID;
    event.sigev_value.sival_int = pid;
    event.sigev_priority =
        (short) (priority == -1 ? get_active_thread(get_cpunum())->real_priority
                                : priority);
    event.sigev_code = (short) debug_code;
    sigevent_proc(&event);
}

/* Debug-stop a process and notify the proc service.
 *
 * Debugger ops mutate prp->flags and the debug_t state and iterate prp->threads
 * without a dedicated lock; concurrency is bounded by the
 * one-debugger-per-target convention, and the in-kernel-call preemption fence
 * is the per-CPU fence around the multi-step mutation.
 */
int rdecl debug_stop(process_t *prp)
{
    debug_t *dep;

    if (!(dep = prp->debugger)) {
        return EINVAL;
    }
    if (!(prp->flags & RTMUX_FLG_PROC_DEBUG_STOPPED)) {
        PROC_FLG_SET(prp, RTMUX_FLG_PROC_DEBUG_STOPPED);
        stop_threads(prp, 0, 0);
        dep->flags |= _DEBUG_FLAG_ISTOP;
        dep->why = _DEBUG_WHY_REQUESTED;
        dep->what = 0;
        (void) vector_search(&prp->threads, 0, (unsigned *) &dep->tid);
        debug_event(prp->pid, -1);
    }
    return EOK;
}

/* Resume a debug-stopped process or single-step a thread. */
int rdecl debug_run(process_t *prp, debug_run_t *drp)
{
    debug_t *dep;
    thread_t *thp;
    int tid;
    unsigned drp_flags;

    if (!(dep = prp->debugger)) {
        return EBADF;
    }

    if (!(prp->flags & RTMUX_FLG_PROC_DEBUG_STOPPED)) {
        return EBUSY;
    }

    drp_flags = drp->flags;
    if (drp_flags &
        ~(unsigned) (_DEBUG_RUN_VADDR | _DEBUG_RUN_FAULT | _DEBUG_RUN_CURTID |
                     _DEBUG_RUN_STEP | _DEBUG_RUN_CLRSIG | _DEBUG_RUN_STEP_ALL |
                     _DEBUG_RUN_CLRFLT)) {
        return ENOTSUP;
    }
    if ((tid = dep->tid) && (drp_flags & _DEBUG_RUN_CURTID)) {
        tid = drp->tid - 1;
    }
    if (!(thp = vector_lookup(&prp->threads, (unsigned) tid))) {
        return ENXIO;
    }


    dep->tid = tid;

    if ((drp_flags & _DEBUG_RUN_CLRSIG) && dep->why == _DEBUG_WHY_SIGNALLED) {
        dep->why = _DEBUG_WHY_REQUESTED;
    }

    if (dep->why == _DEBUG_WHY_FAULTED) {
        if (drp_flags & _DEBUG_RUN_CLRFLT) {
            dep->why = _DEBUG_WHY_REQUESTED;
        } else {
            /* The saved siginfo lives in root_process_t, out of reach here:
             * deliver a synthetic SIGSEGV.
             */
            siginfo_t info;
            memset(&info, 0, sizeof info);
            info.si_signo = SIGSEGV;
            info.si_code = 0; /* SI_KERNEL not defined in RTMux */
            deliver_fault(thp, &info);
        }
    }

    if (drp_flags & _DEBUG_RUN_VADDR) {
        SETKIP(thp, drp->ip);
    }

    if (drp_flags & _DEBUG_RUN_FAULT) {
        dep->faults = drp->fault;
    }

    dep->flags &= ~(unsigned) (_DEBUG_FLAG_ISTOP | _DEBUG_FLAG_TRACE_EXEC |
                               _DEBUG_FLAG_TRACE_RD | _DEBUG_FLAG_TRACE_WR |
                               _DEBUG_FLAG_TRACE_MODIFY | _DEBUG_FLAG_SSTEP);

    ITF_CLR(thp, RTMUX_ITF_SSTEP_SUSPEND);
    atomic_clr(&thp->flags, RTMUX_FLG_THR_SSTEP);

    dep->skip_brk = 0;
    if (!(thp->flags & RTMUX_FLG_THR_THREADS_HOLD)) {
        breakpoint_t *d;

        for (d = dep->brk; d; d = d->next) {
            if ((d->brk.type & _DEBUG_BREAK_EXEC) && KIP(thp) == d->brk.addr) {
                dep->skip_brk = d;
                if (!(drp_flags & _DEBUG_RUN_STEP)) {
                    PROC_FLG_CLR(prp, RTMUX_FLG_PROC_DEBUG_STOPPED);
                }
                drp_flags = (drp_flags & ~(unsigned) _DEBUG_RUN_STEP_ALL) |
                            _DEBUG_RUN_STEP;
                break;
            }
        }
    }

    /* No hardware single-step on RISC-V: the flag alone marks the step. */
    if (drp_flags & (_DEBUG_RUN_STEP | _DEBUG_RUN_STEP_ALL))
        atomic_or(&thp->flags, RTMUX_FLG_THR_SSTEP);
    if (drp_flags & _DEBUG_RUN_STEP) {
        if (thp->flags & RTMUX_FLG_THR_THREADS_HOLD) {
            return EBUSY;
        }
        if (!(prp->flags & RTMUX_FLG_PROC_STOPPED))
            thread_stop_clear(thp);
    } else {
        PROC_FLG_CLR(prp, RTMUX_FLG_PROC_DEBUG_STOPPED);
        cont_threads(prp, 0);
    }
    return EOK;
}

/* Add, modify, or (size -1) remove a breakpoint in the sorted list. The list is
 * bookkeeping only: RISC-V arms no hardware breakpoint.
 */
int rdecl debug_break(process_t *prp, debug_break_t *dbp)
{
    debug_t *dep;
    breakpoint_t *d, **pd;

    if (!(dep = prp->debugger)) {
        return EBADF;
    }
    for (pd = &dep->brk; (d = *pd); pd = &d->next) {
        if ((dbp->type & _DEBUG_BREAK_MASK) ==
            (d->brk.type & _DEBUG_BREAK_MASK)) {
            if (dbp->addr == d->brk.addr) {
                break;
            }
            if (dbp->addr > d->brk.addr) {
                d = 0;
                break;
            }
        } else if ((dbp->type & _DEBUG_BREAK_MASK) >
                   (d->brk.type & _DEBUG_BREAK_MASK)) {
            d = 0;
            break;
        }
    }

    if (dbp->size < 0) {
        if (dbp->size != -1) {
            return EINVAL;
        }
        if (d) {
            *pd = d->next;
            object_free(NULL, &breakpt_souls, d);
            return EOK;
        }
        return EINVAL;
    }

    if (!d) {
        if (!(d = object_alloc(NULL, &breakpt_souls))) {
            return ENOMEM;
        }
        d->next = *pd;
        *pd = d;
    }
    d->brk = *dbp;
    return EOK;
}

/* Copy up to dbpl->count breakpoints from dbpl->offset; report the total. */
int rdecl debug_break_list(process_t *prp, debug_breaklist_t *dbpl)
{
    debug_t *dep;
    breakpoint_t *d;
    int add_count, total_count;

    if (!(dep = prp->debugger)) {
        return EBADF;
    }

    add_count = 0;
    total_count = 0;

    for (d = dep->brk; d; d = d->next) {
        if (add_count < dbpl->count && total_count >= dbpl->offset) {
            memcpy(&dbpl->breakpoints[add_count], &d->brk, sizeof(d->brk));
            add_count++;

            if (add_count == dbpl->count && dbpl->offset != 0) {
                break;
            }
        }
        total_count++;
    }

    dbpl->count = add_count;
    dbpl->total_count = total_count;

    return EOK;
}

/* Free an unreachable debugger object and its breakpoints. The caller has taken
 * dep off its process and no reader can hold it (an RCU-sched grace period, or
 * a process with no threads and no pins). Nothing is charged to a process, so
 * this works after the target is gone.
 */
void rdecl debug_free(debug_t *dep)
{
    breakpoint_t *d, *next;

    dep->skip_brk = 0;

    for (d = dep->brk; d; d = next) {
        next = d->next;
        object_free(NULL, &breakpt_souls, d);
    }
    object_free(NULL, &debug_souls, dep);
}

/* Hand a thread fault to an attached debugger.
 *
 * Returns 1 if it consumed the fault, 0 for normal (fatal) delivery.
 */
static int rdecl thread_fault(thread_t *thp, siginfo_t *info)
{
    debug_t *dep;
    process_t *prp;

    prp = thp->process;
    if (!(dep = prp->debugger)) {
        return 0;
    }

    /* RISC-V reports no breakpoint or step of its own here (no hardware debug
     * state), so a fault is the debugger's only by its fault set.
     */
    if (dep->skip_brk) {
        debug_detach_brkpts(dep);
        dep->skip_brk = 0;
        debug_attach_brkpts(dep);
        if (!(prp->flags & RTMUX_FLG_PROC_DEBUG_STOPPED)) {
            /* Pairs with the thaw's fence (kext_debug_process). */
            __atomic_thread_fence(__ATOMIC_SEQ_CST);
            cont_threads(prp, 0);
        }
    }

    if (info->si_code <= SI_USER) {
        crash();
    }

    atomic_clr(&thp->flags, RTMUX_FLG_THR_SSTEP);

    if (!BITSET_TST(dep->faults, info->si_fltno)) {
        return 0;
    }

    _TRACE_SYS_EMIT_ADDRESS(thp, KIP(thp));

    PROC_FLG_SET(prp, RTMUX_FLG_PROC_DEBUG_STOPPED);
    stop_threads(prp, 0, 0);

    dep->flags |= _DEBUG_FLAG_ISTOP;
    dep->why = _DEBUG_WHY_FAULTED;

    dep->what = info->si_fltno;
    dep->tid = (int) thp->tid;

    /* Don't enqueue a signal for the fault. */
    debug_event(prp->pid, thp->priority);
    return 1;
}

/* Install the debug callbacks; data carries the notification code. */
void kext_debug_install(void *data)
{
    debug_code = (int) (intptr_t) data;
    debug_thread_fault = thread_fault;
    debug_attach_brkpts = cpu_debug_attach_brkpts;
    debug_detach_brkpts = cpu_debug_detach_brkpts;
}
