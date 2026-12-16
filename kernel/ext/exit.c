/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Process-exit PRIV callbacks.
 *
 * These bodies run in the kernel so that S-mode instruction fetch into
 * syscall_priv callbacks does not need PTE_U=0 pages in roottask text; roottask
 * (U-mode) reaches them via syscall_priv.
 */

#include <core/globals.h>

#define THR_IN_IPC_WAIT(t) \
    ((t)->state == STATE_REPLY || (t)->state == STATE_SEND)

/* How long to wait in the kcall for a message-delivery claim to clear before
 * handing the wait back to roottask (EAGAIN). A claim normally clears within
 * one transfer; one that does not may belong to a claimer that needs this hart.
 */
#define EXIT_CLAIM_SPIN 4096U

/* kernel-internal: destroy with explicit process pointer */
extern int _channel_destroy(process_t *prp, int chid);
extern int _timer_destroy(process_t *prp, int id);
extern int _connect_detach(process_t *prp, int coid);

/* exit_ready_stopped — ready a parked stopped thread so it self-reaps.
 *
 * KILLSELF is the lowest special-return bit, so a readied thread self-destructs
 * before any pending stop takes it again. STATE_STOPPED is also seen briefly on
 * a thread still running toward block() (specialret's stop), which is reported
 * for a retry instead. The RTMUX_ITF_EXIT_READIED claim makes sure only one
 * teardown path readies a thread: ready_default drops a duplicate only while it
 * is still READY, not once another hart has run it. Parameters:
 *   thp : a thread of a dying process, pinned by the caller
 * Return value: 1 if thp is stopped but not parked yet (call again), else 0.
 */
int exit_ready_stopped(thread_t *thp)
{
    unsigned spins = 0;

    if (thp->state != STATE_STOPPED)
        return 0;

    /* A thread on its way into block() parks within microseconds: wait for it
     * briefly before handing the retry to roottask, which costs a 1 ms sleep
     * and a repeat of the whole pass.
     */
    while (thread_active_hart(thp) >= 0 && ++spins < EXIT_CLAIM_SPIN)
        __asm__ volatile("" ::: "memory");

    cpu_smp_mb();
    if (thp->state != STATE_STOPPED)
        return 0;
    if (thread_active_hart(thp) >= 0)
        return 1;
    if (atomic_or_value(&thp->internal_flags, RTMUX_ITF_EXIT_READIED) &
        RTMUX_ITF_EXIT_READIED)
        return 0;
    ready(thp);
    return 0;
}

/* exit_pass_thread — the thread in slot tid of prp that a destroy pass may act
 * on, or NULL.
 *
 * The slot is read under vec_slock, which a vector_add that grows the vector
 * holds while it replaces the slot array. A thread that thread_create is still
 * setting up (CREATING, see thread_destroy) is left to its creator and may not
 * yet be counted active: *creating is set for it, so the pass asks to be made
 * again rather than report the threads gone. The creator holds nothing a pass
 * waits for and readies the thread within its call. A debug kernel's
 * HOLD_EXIT_THREAD hides the thread it holds from an exit's passes (not an
 * exec's, which keep a thread), as one no pass can destroy. The thread returned
 * stays valid for the rest of the pass even if it is reaped meanwhile: a reap
 * waits for an RCU-sched grace period, and this kernel call is no quiescent
 * state.
 */
static thread_t *exit_pass_thread(process_t *prp,
                                  int tid,
                                  const thread_t *keep,
                                  bool *creating)
{
    thread_t *thp;

    kspinlock_lock(&prp->vec_slock);
    thp = vector_lookup2(&prp->threads, (unsigned) tid);
    if (thp && (thp->internal_flags & RTMUX_ITF_CREATING)) {
        *creating = true;
        thp = NULL;
    }
    if (thp && !keep && inject_exit_thread_held(prp, thp))
        thp = NULL;
    kspinlock_unlock(&prp->vec_slock);
    return thp == keep ? NULL : thp;
}

/* exit_destroy_threads — tear down the threads of a process, all but one.
 *
 * keep is NULL for a dying process, where every thread goes. An exec keeps the
 * thread that called it: that one is reply-blocked in roottask for the whole
 * swap and becomes the new image's first thread, so no pass here may touch it.
 * A request to try again (EAGAIN) is left in the caller's kcall status, as for
 * any teardown call; it is made while a thread is still being created. The
 * passes run without vec_slock (thread_destroy takes it), so they read each
 * slot through exit_pass_thread. Parameters:
 *   prp  : process whose threads to destroy
 *   keep : thread to leave alone, or NULL
 */
void exit_destroy_threads(process_t *prp, thread_t *keep)
{
    thread_t *act = get_active_thread(get_cpunum());
    int tid;
    thread_t *thp;
    int destroyed = 0;
    int unparked = 0;
    bool creating = false;

    /* Defensive guard: refuse to destroy the ROOTTASK_PID (roottask) process.
     * In the U-mode pool model the loader thread (a roottask pool thread) calls
     * _exit() on spawn failure, which routes through proc service's _PROC_EXIT
     * message handler with ctp->info.pid == roottask's pid; the handler then
     * asks the kernel to tear down all of roottask's threads, which is
     * catastrophic. Block the request here.
     */
    if (prp && prp->pid == ROOTTASK_PID) {
        return;
    }
    /* First pass: destroy what we can */
    for (tid = 0; tid < prp->threads.nentries; ++tid) {
        if ((thp = exit_pass_thread(prp, tid, keep, &creating))) {
            atomic_or(&thp->flags, RTMUX_FLG_THR_DETACHED);
            thread_destroy(thp);
            destroyed++;
        }
    }

    /* A stopped thread (held by a job-control stop) runs nothing, so the
     * KILLSELF the first pass set never takes effect: force_ready reports
     * STATE_STOPPED as runnable without readying it. Ready each one so it
     * self-reaps. One still on its way into the stop is not parked yet: ask
     * roottask to call again (EAGAIN) rather than leave it stopped for good. A
     * SIGKILLed stopped process used to keep its held threads, and so itself,
     * alive.
     */
    for (tid = 0; tid < prp->threads.nentries; ++tid) {
        if ((thp = exit_pass_thread(prp, tid, keep, &creating)) &&
            thp->state == STATE_STOPPED && tthread_pin(thp) == EOK) {
            unparked |= exit_ready_stopped(thp);
            tthread_unpin(thp);
        }
    }
    if (unparked) {
        kcall_err(act, EAGAIN);
        return;
    }

    /* Second pass: thread_destroy can't handle STATE_REPLY/SEND threads
     * (force_ready returns NULL for these states).
     *
     * We must unlink the thread from whatever queue it's on before setting
     * STATE_DEAD, otherwise thread_destroy skips the unlink and leaves a
     * dangling pointer in the reply queue.
     *
     * chp->reply_queue is a LINK2 doubly-linked list (next.thread /
     * prev.thread, **NOT** a priority-ordered pril list): threads are put there
     * via LINKPRIL_BEG in fastmsg.c / message.c. Removing via pril_rem()
     * corrupts the list — pril_rem walks with FLAG_HEAD/FLAG_TAIL semantics
     * that reply_queue entries never acquire — so we unlink inline here.
     *
     * A prior pass may have already unlinked the thread (channel/ connection
     * destroy). A still-linked LINK2 element always has prev set (the unlink
     * below NULLs both next and prev); next is legitimately NULL for the
     * TAIL/sole element of the list. Test prev alone — requiring next too would
     * skip the tail element and leave a destroyed thread dangling on
     * chp->reply_queue; the LINK2_REM below handles a missing next pointer.
     */
    for (tid = 0; tid < prp->threads.nentries; ++tid) {
        if ((thp = exit_pass_thread(prp, tid, keep, &creating))) {
            int reply_send;
            int stamped_dead = 0;

        retry_claimed:
            reply_send = THR_IN_IPC_WAIT(thp);

            if (reply_send) {
                connect_t *cop;
                channel_t *chp;

                /* A sender is linked on send/reply_queue and has state set
                 * before block() has restored blocked_on; WAIT_PENDING covers
                 * that window. Read the state and blocked_on only once it is
                 * clear, or a NULL blocked_on from the window reads as "not
                 * queued" and the thread would be stamped dead while linked.
                 */
                while (thp->internal_flags & RTMUX_ITF_WAIT_PENDING)
                    __asm__ volatile("" ::: "memory");
                cpu_smp_mb();
                cop = (connect_t *) thp->blocked_on;

                /* The state read above is stale by now: a thread that moved on
                 * to STATE_RECEIVE has a channel_t in blocked_on, not a
                 * connect_t.
                 */
                if (cop && TYPE_MASK(cop->type) != TYPE_CONNECTION)
                    cop = NULL;
                chp = cop ? cop->channel : NULL;

                /* The queues and the server's thp->client link are shared with
                 * the channel's live servers and senders on other harts, which
                 * change them under chp->lock. Unlink under that lock, as
                 * force_ready does, and recheck there: a replier or force_ready
                 * that completed the exchange cleared blocked_on, and a thread
                 * claimed with MSG_DELIVERY is unlinked by its claimer (it is
                 * then left to thread_destroy -> force_ready below).
                 */
                if (chp && thp->prev.pril) {
                    while (thp->internal_flags & RTMUX_ITF_WAIT_PENDING)
                        __asm__ volatile("" ::: "memory");
                    cpu_smp_mb();
                    kspinlock_lock(&chp->lock);
                    if (THR_IN_IPC_WAIT(thp) && thp->blocked_on == cop &&
                        thp->prev.pril && cop->channel == chp &&
                        !(thp->internal_flags & RTMUX_ITF_MSG_DELIVERY)) {
                        thread_t *srv = thp->args.ms.server;

                        if (thp->state == STATE_SEND) {
                            channel_send_rem_locked(chp, thp);
                        } else {
                            LINKPRIL_REM(thp);

                            /* The server's next receive does
                             * client->args.ms.server = 0; do not leave it a
                             * pointer to this soon-freed thread.
                             */
                            if (srv) {
                                if (srv->client == thp)
                                    srv->client = NULL;
                                thp->args.ms.server = NULL;
                            }
                        }
                        thp->next.thread = NULL;
                        thp->prev.thread = NULL;
                        thp->blocked_on = NULL;
                        IPC_BLK(thp);

                        /* Stamp the thread dead in the same lock window that
                         * verified it is REPLY/SEND and unlinked it. A stamp
                         * outside the lock acts on the stale state read above:
                         * it can kill a thread that has since moved on (and is
                         * linked on a receive queue), leaving a dead thread on
                         * a queue.
                         */
                        thp->state = STATE_DEAD;
                        stamped_dead = 1;
                        kspinlock_unlock(&chp->lock);

                        /* Drop this dying thread's send/reply reference as a
                         * client drop: when a sibling already closed the coid
                         * it is the last one, which clears the connection's
                         * client (no reference of this process is left, in an
                         * exit or an exec) and sends the disconnect notice the
                         * channel asks for. Teardown of the connection itself
                         * stays with the server's detach and channel destroy,
                         * unless the channel is gone and this drop won the free
                         * (connect_client_drop).
                         */
                        if (connect_client_drop(cop, prp->terming_priority))
                            connect_soul_free(cop->process, cop);
                    } else if (THR_IN_IPC_WAIT(thp) && thp->blocked_on == cop &&
                               thp->prev.pril && cop->channel == chp) {
                        /* Transiently claimed: only MSG_DELIVERY made the
                         * unlink test above fail. The claimer may be a plain
                         * reader that unlinks nothing.
                         *
                         * Do not fall through to thread_destroy: force_ready's
                         * unblock notification may already be consumed by the
                         * claiming server, so nobody would reap the thread and
                         * the process would never finish exiting.
                         *
                         * Drop chp->lock (the claimer's release needs it), wait
                         * out the claim (it spans one transfer), and look
                         * again: the claimer woke the thread, or it is still
                         * ours to unlink. A claim that outlasts a short wait
                         * may be held by a claimer queued on this hart, which
                         * cannot run while this kcall spins: return EAGAIN so
                         * roottask sleeps and calls again. Every pass is safe
                         * to repeat, and no thread is destroyed under a claim.
                         */
                        unsigned spins = 0;

                        /* thp stays valid across the unlocked wait even if the
                         * claimer wakes it and it self-reaps: the reaper frees
                         * a thread only after rcu_sched_synchronize, and this
                         * kcall is no quiescent state until it returns.
                         */
                        kspinlock_unlock(&chp->lock);
                        while ((thp->internal_flags & RTMUX_ITF_MSG_DELIVERY) &&
                               ++spins < EXIT_CLAIM_SPIN)
                            __asm__ volatile("" ::: "memory");
                        cpu_smp_mb();
                        if (thp->internal_flags & RTMUX_ITF_MSG_DELIVERY) {
                            kcall_err(act, EAGAIN);
                            return;
                        }
                        goto retry_claimed;
                    } else {
                        kspinlock_unlock(&chp->lock);
                        reply_send = 0;
                    }
                }
            }

            /* Only stamp STATE_DEAD directly for REPLY/SEND — those are the
             * states thread_destroy can't handle (force_ready bails for them)
             * and whose dangling LINK2 pointer we just unlinked inline above.
             *
             * For ALL OTHER states (notably STATE_CONDVAR / SEM / MUTEX left
             * behind by an IPI-deferred destroy in the first pass — see
             * thread_destroy's KILLSELF-deferred return), we MUST go through
             * thread_destroy → force_ready, which does the per-state pril_rem
             * from the sync waitlist. Bypassing force_ready (by pre-stamping
             * STATE_DEAD) leaks the pril entry: the next thread soul allocated
             * at this address is born "still on" a sync waitlist and trips
             * CV_WAIT REENTRY when it next calls cv_wait on that syp.
             */
            if (stamped_dead) {
                /* Stamped dead while a ConnectDetach of it is unfinished (its
                 * code changed between two passes), it never returns to the
                 * special return that would finish the detach, so finish it
                 * here: the process cannot be freed with the descriptor still
                 * counted.
                 */
                if (thp->detach_cop)
                    connect_detach_complete(thp);

                /* thread_destroy only reaps a STATE_DEAD thread, so make its
                 * exit hand-over here: it leaves the active count and lookups,
                 * and valid_thp and its timers pass to a thread that stays (the
                 * exec caller, when an exec keeps one) or are dropped.
                 */
                thread_exit_handover(prp, thp);
                atomic_or(&thp->flags, RTMUX_FLG_THR_DETACHED);

                /* A thread stamped dead here skips thread_destroy's teardown
                 * (including its sync cleanup), yet may hold a mutex: hand
                 * those on now. Its interrupt attachments go too, or they would
                 * outlive it naming the freed thread; once it was the last
                 * active thread, every attachment of the process goes.
                 */
                sync_thread_cleanup(thp);

                /* thread_destroy skips its flush for a STATE_DEAD thread: drain
                 * any timer or interrupt handler on another hart that loaded
                 * thp before the hand-overs, as thread_destroy does. A detach
                 * that released or moved an entry has drained them itself.
                 */
                if (!(prp->flags & RTMUX_FLG_PROC_CHECK_INTR) ||
                    !interrupt_detach_owned(prp, thp))
                    intrevent_flush();
            }
            thread_destroy(thp);
        }
    }

    LOGF_T("proc_exit: pid=%d destroyed %d threads\n", prp->pid, destroyed);
    if (creating) {
        kcall_err(act, EAGAIN);
        return;
    }
    SETKSTATUS(act, EOK);
}

/* kext_exit_destroy_threads — tear down every thread in a dying process.
 *
 * Called from roottask's process_threads_destroy via syscall_priv. Parameters:
 *   arg : process_t * for the dying process
 */
void kext_exit_destroy_threads(void *arg)
{
    process_t *prp = arg;
    thread_t *act = get_active_thread(get_cpunum());
    exit_destroy_threads(prp, NULL);

    /* A running sibling can pass its return-to-user KILLSELF check and enter a
     * blocking call as another hart asks it to die. The reschedule IPI then
     * sees a blocked thread. Retry from roottask until every sibling has
     * self-reaped, including one that just joined a receive or sync queue.
     */
    if (prp->pid != ROOTTASK_PID && (int) KSTATUS(act) == EOK &&
        (__atomic_load_n(&prp->num_active_threads, __ATOMIC_ACQUIRE) != 0 ||
         inject_exit_destroy_held(prp)))
        kcall_err(act, EAGAIN);
}

/* kext_exit_thread_info — describe the first thread of a dying process at or
 * after slot index, for roottask's report of an exit that is slow to destroy
 * its threads. The debug thread-info call refuses a terminating process; this
 * one serves only that diagnostic. The slot is read under vec_slock, and the
 * thread stays valid until the call returns (a reap waits for an RCU-sched
 * grace period); its fields are read as the snapshot a report needs. Called by
 * roottask with the process lock held, which keeps prp. Parameters:
 *   arg : struct kcall_args_exit_thread_info *; ESRCH when no slot is left
 */
void kext_exit_thread_info(void *arg)
{
    struct kcall_args_exit_thread_info *kap = arg;
    thread_t *act = get_active_thread(get_cpunum());
    process_t *prp = kap->prp;
    thread_t *thp = NULL;
    unsigned i;

    kspinlock_lock(&prp->vec_slock);
    for (i = kap->index; i < prp->threads.nentries; i++) {
        if ((thp = vector_lookup2(&prp->threads, i)))
            break;
    }
    if (thp) {
        kap->index = i;
        kap->tid = thp->tid + 1;
        kap->state = __atomic_load_n(&thp->state, __ATOMIC_RELAXED);
        kap->syscall = __atomic_load_n(&thp->syscall, __ATOMIC_RELAXED);
        kap->flags = __atomic_load_n(&thp->flags, __ATOMIC_RELAXED);
        kap->internal_flags =
            __atomic_load_n(&thp->internal_flags, __ATOMIC_RELAXED);
        kap->blocked_on =
            (uintptr_t) __atomic_load_n(&thp->blocked_on, __ATOMIC_RELAXED);
        kap->sync_key =
            atomic_load_explicit(&thp->sync_wait_key, memory_order_relaxed);
    }
    kspinlock_unlock(&prp->vec_slock);
    if (!thp) {
        kcall_err(act, ESRCH);
        return;
    }
    SETKSTATUS(act, EOK);
}

/* Per-process resource teardown bodies.
 *
 * Called from roottask's process_timer_destroy / process_connect_detach via
 * syscall_priv. struct kext_destroy_args lives on the roottask side in
 * proc/kcalls.c and must match the definition here.
 */
struct kext_destroy_args {
    process_t *prp;
    int id;
    int result;
};

/* kext_timer_destroy — destroy one timer on a process by id. Parameters:
 *   arg : struct kext_destroy_args * (prp, id); result returned in result
 */
void kext_timer_destroy(void *arg)
{
    struct kext_destroy_args *kap = arg;
    kap->result = _timer_destroy(kap->prp, kap->id);
}

/* kext_connect_detach — detach one connection on a process by coid. Parameters:
 *   arg : struct kext_destroy_args * (prp, id); result returned in result
 */
void kext_connect_detach(void *arg)
{
    struct kext_destroy_args *kap = arg;
    kap->result = _connect_detach(kap->prp, kap->id);
}

/* kext_proc_destroy_chancons — bulk teardown of chancons entries on a process,
 * filtered by type (TYPE_CHANNEL or TYPE_CONNECTION).
 *
 * Replaces roottask's query_object-then-deref-chp->type loop in proc_exit; that
 * loop dereferenced the kernel-allocated channel_t pointer to read its type,
 * which page-faults under U-mode roottask with heap PTE_U=0. Doing the walk
 * inside the kernel keeps every deref in S-mode where the heap is mapped.
 */
struct kcall_args_proc_destroy_chancons {
    pid_t pid;
    int type_filter; /* TYPE_CHANNEL or TYPE_CONNECTION */
};

void kext_proc_destroy_chancons(void *data)
{
    struct kcall_args_proc_destroy_chancons *kap = data;
    thread_t *act = get_active_thread(get_cpunum());
    process_t *prp;
    int status;
    unsigned i;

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

    /* prp->chancons is a vector indexed by chid (or scoid for the connection
     * side, with RTMUX_SIDE_CHANNEL OR'd in). Walk every slot; for matching
     * entries, dispatch to the existing per-entry destroy helpers. Tolerates
     * intermediate NULLs (sparse vector).
     */
    for (i = 0; i < prp->chancons.nentries; ++i) {
        channel_t *chp = vector_lookup2(&prp->chancons, i);
        if (!chp)
            continue;
        if (chp->type != kap->type_filter)
            continue;
        if (kap->type_filter == TYPE_CHANNEL) {
            int rc = _channel_destroy(prp, (int) i);
            if (rc == EBUSY) {
                process_unpin(prp);
                kcall_err(act, rc);
                return;
            }
            if (rc == EAGAIN) {
                process_unpin(prp);
                KCALL_RESTART(act);
                return;
            }
        } else {
            (void) _connect_detach(prp, (int) (RTMUX_SIDE_CHANNEL | i));
        }
    }
    process_unpin(prp);
    SETKSTATUS(act, EOK);
}

/* kext_proc_destroy_fdcons — bulk teardown of fdcons entries on a process.
 *
 * fdcons is sparse and _connect_detach removes slots as it goes, so walking it
 * in-kernel avoids roottask's query-object-then-detach race during exit.
 */
struct kcall_args_proc_destroy_fdcons {
    pid_t pid;
};

void kext_proc_destroy_fdcons(void *data)
{
    struct kcall_args_proc_destroy_fdcons *kap = data;
    thread_t *act = get_active_thread(get_cpunum());
    process_t *prp;
    int status;
    unsigned i;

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

    for (i = 0; i < prp->fdcons.nentries; ++i) {
        connect_t *cop = vector_lookup2(&prp->fdcons, i);

        if (!cop || cop->type != TYPE_CONNECTION)
            continue;
        (void) _connect_detach(prp, (int) i);
    }
    process_unpin(prp);
    SETKSTATUS(act, EOK);
}

/* Notification-based process management.
 *
 * Kernel signals are gone in RTMux (see doc/md/rtmux_signal_removal.md); these
 * are the notification-based replacements for the signal_kill_process(SIGCHLD)
 * / (SIGKILL) call sites the rest of the kernel makes, kept next to the rest of
 * the process-exit plumbing.
 */

/* notification_notify_proc_terminated — notify a parent that a child terminated
 * (replaces signal_kill_process(SIGCHLD)).
 *
 * Called from kext_process_shutdown when a process exits; delivers
 * _NOTIFICATION_CODE_PROC_TERMINATED on the parent's system channel so the
 * parent's two-thread system listener wakes any waitpid() blocker. Parameters:
 *   parent : the parent process to notify (may have no system channel)
 *   prp    : the terminating child process
 */
void notification_notify_proc_terminated(process_t *parent, process_t *prp)
{
    channel_t *chp;

    if (!parent || !prp)
        return;

    rcu_read_lock(&connobj_rcu);
    chp = parent->sys_chp;
    /* Parent has no system channel (e.g. pid 1 during early boot). */
    if (!chp) {
        rcu_read_unlock(&connobj_rcu);
        return;
    }

    notification_deliver(
        chp, prp->terming_priority ? prp->terming_priority : 10,
        _NOTIFICATION_CODE_PROC_TERMINATED, (uintptr_t) prp->pid, -1, 0, NULL);
    rcu_read_unlock(&connobj_rcu);
}
