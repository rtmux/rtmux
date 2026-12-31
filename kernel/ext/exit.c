/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Process-exit PRIV callbacks, run in the kernel so roottask text needs no
 * PTE_U=0 pages for S-mode to fetch.
 */

#include <core/globals.h>
#include "ext-pid.h"
#include <private/priv-args.h>

#define THR_IN_IPC_WAIT(t) \
    ((t)->state == STATE_REPLY || (t)->state == STATE_SEND)

/* Spins to wait for a message-delivery claim before returning EAGAIN: a claim
 * that outlasts one transfer may belong to a claimer that needs this hart.
 */
#define EXIT_CLAIM_SPIN 4096U

extern int _channel_destroy(process_t *prp, int chid);
extern int global_channels_reap(process_t *prp);
extern int _timer_destroy(process_t *prp, int id);
extern int _connect_detach(process_t *prp, int coid);

/* Ready a parked stopped thread (pinned by the caller) so it self-reaps.
 *
 * KILLSELF is the lowest special-return bit, so a readied thread self-destructs
 * before any pending stop takes it again. STATE_STOPPED is also seen briefly on
 * a thread still running toward block(), which is reported for a retry. The
 * RTMUX_ITF_EXIT_READIED claim lets only one teardown path ready a thread:
 * ready_default drops a duplicate only while it is still READY.
 * Returns 1 if thp is stopped but not parked yet (call again), else 0.
 */
int exit_ready_stopped(thread_t *thp)
{
    unsigned spins = 0;

    if (thp->state != STATE_STOPPED)
        return 0;

    /* It parks within microseconds; a roottask retry costs a 1 ms sleep. */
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

/* The thread in slot tid of prp that a destroy pass may act on, or NULL.
 *
 * vec_slock guards the slot against a growing vector_add. A thread still being
 * created (CREATING) is left to its creator, which holds nothing a pass waits
 * for: *creating asks for another pass. HOLD_EXIT_THREAD (debug) hides its
 * thread from an exit's passes. The thread returned stays valid for the pass
 * even if reaped: a reap waits for an RCU-sched grace period, and this kernel
 * call is no quiescent state.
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

/* Tear down the threads of prp, all but keep.
 *
 * keep is NULL for a dying process. An exec keeps its caller, reply-blocked in
 * roottask for the whole swap and the new image's first thread. EAGAIN is left
 * in the caller's kcall status. The passes run without vec_slock
 * (thread_destroy takes it).
 */
void exit_destroy_threads(process_t *prp, thread_t *keep)
{
    thread_t *act = get_active_thread(get_cpunum());
    int tid;
    thread_t *thp;
    int destroyed = 0;
    int unparked = 0;
    bool creating = false;

    /* A roottask loader thread's _exit() on spawn failure reaches here with
     * roottask's own pid: never tear roottask down.
     */
    if (prp && prp->pid == ROOTTASK_PID) {
        return;
    }
#ifdef CONFIG_DEBUG_INJECT
    if (!keep)
        inject_exit_hold(prp);
#endif
    /* First pass: destroy what we can */
    for (tid = 0; tid < prp->threads.nentries; ++tid) {
        if ((thp = exit_pass_thread(prp, tid, keep, &creating))) {
            atomic_or(&thp->flags, RTMUX_FLG_THR_DETACHED);
            thread_destroy(thp);
            destroyed++;
        }
    }

    /* A stopped thread never acts on the KILLSELF set above (force_ready treats
     * STATE_STOPPED as runnable without readying it): ready each one. One not
     * parked yet makes roottask call again (EAGAIN).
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

    /* Second pass: STATE_REPLY/SEND threads, which force_ready (and so
     * thread_destroy) cannot handle. Unlink each before stamping STATE_DEAD, or
     * a dangling pointer stays on the queue.
     *
     * chp->reply_queue is a LINK2 list, not a pril list: pril_rem() would
     * corrupt it (its entries never get FLAG_HEAD/FLAG_TAIL), so unlink inline.
     * A still-linked element always has prev set; next is NULL for the tail, so
     * test prev alone.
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

                /* WAIT_PENDING covers a sender linked with state set before
                 * block() restores blocked_on: a NULL read in that window would
                 * stamp a linked thread dead.
                 */
                while (thp->internal_flags & RTMUX_ITF_WAIT_PENDING)
                    __asm__ volatile("" ::: "memory");
                cpu_smp_mb();
                cop = (connect_t *) thp->blocked_on;

                /* A thread now in STATE_RECEIVE has a channel_t there. */
                if (cop && TYPE_MASK(cop->type) != TYPE_CONNECTION)
                    cop = NULL;
                chp = cop ? cop->channel : NULL;

                /* The queues and server->client links change under chp->lock on
                 * other harts: unlink under it and recheck. A completed
                 * exchange cleared blocked_on; a MSG_DELIVERY claimer unlinks
                 * the thread itself.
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

                            /* Leave the server no link to this thread. */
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

                        /* Stamp dead in the lock window that verified and
                         * unlinked it: outside it the state may be stale.
                         */
                        thp->state = STATE_DEAD;
                        stamped_dead = 1;
                        kspinlock_unlock(&chp->lock);

                        /* An exec's first pass queued the unblock of a reply
                         * wait, which this pass ends without the server.
                         */
                        msg_request_drop_unblock(thp, cop);

                        /* Drop the send/reply reference as a client drop: the
                         * last one clears the client and sends the disconnect
                         * notice. The connection itself goes with the server's
                         * detach, unless this drop won the free.
                         */
                        if (connect_client_drop(cop, prp->terming_priority))
                            connect_soul_free(cop->process, cop);
                    } else if (THR_IN_IPC_WAIT(thp) && thp->blocked_on == cop &&
                               thp->prev.pril && cop->channel == chp) {
                        /* Only MSG_DELIVERY failed the test. Not
                         * thread_destroy: the claimer may have consumed
                         * force_ready's unblock, leaving the thread unreaped.
                         * Drop chp->lock (the claimer's release needs it), wait
                         * out the claim and look again; a claim that outlasts
                         * the wait may need this hart, so return EAGAIN. Every
                         * pass is safe to repeat. thp stays valid (see
                         * exit_pass_thread).
                         */
                        unsigned spins = 0;

                        kspinlock_unlock(&chp->lock);
                        while ((thp->internal_flags & RTMUX_ITF_MSG_DELIVERY) &&
                               ++spins < EXIT_CLAIM_SPIN)
                            __asm__ volatile("" ::: "memory");
                        cpu_smp_mb();
                        if (thp->internal_flags & RTMUX_ITF_MSG_DELIVERY) {
#ifdef CONFIG_DEBUG_INJECT
                            inject_exit_take(thp, chp);
#endif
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

            /* Only REPLY/SEND are stamped dead here. Every other state (a sync
             * wait left by an IPI-deferred first-pass destroy) must go through
             * thread_destroy -> force_ready, whose pril_rem takes it off the
             * sync waitlist; a pre-stamp would leak that entry into the next
             * thread soul at this address (CV_WAIT REENTRY).
             *
             * A thread stamped dead skips thread_destroy's teardown, so do it
             * here: finish an unfinished ConnectDetach (it never reaches the
             * special return), hand over its exit (active count, valid_thp,
             * timers), pass on its mutexes and interrupt attachments, and drain
             * handlers on other harts that loaded thp. A detach that released
             * or moved an entry has drained them itself.
             */
            if (stamped_dead) {
                /* Runs through with no checkpoint: one walk of the threads, and
                 * of the virtual threads for a network connection.
                 */
                if (thp->detach_cop)
                    (void) connect_detach_complete(thp, false);

                thread_exit_handover(prp, thp);
                atomic_or(&thp->flags, RTMUX_FLG_THR_DETACHED);

                sync_thread_cleanup(thp);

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

/* Tear down every thread in a dying process (arg is its process_t *). */
void kext_exit_destroy_threads(void *arg)
{
    process_t *prp = arg;
    thread_t *act = get_active_thread(get_cpunum());
    exit_destroy_threads(prp, NULL);

    /* A sibling can pass its KILLSELF check and block as another hart asks it
     * to die: retry until every sibling has self-reaped.
     */
    if (prp->pid != ROOTTASK_PID && (int) KSTATUS(act) == EOK &&
        (__atomic_load_n(&prp->num_active_threads, __ATOMIC_ACQUIRE) != 0 ||
         inject_exit_destroy_held(prp)))
        kcall_err(act, EAGAIN);
}

/* Describe the first thread of a dying process at or after slot index, for
 * roottask's slow-exit report (the debug thread-info call refuses a terminating
 * process). Roottask's process lock keeps prp; ESRCH when no slot is left.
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

void kext_timer_destroy(void *arg)
{
    struct kext_destroy_args *kap = arg;
    kap->result = _timer_destroy(kap->prp, kap->id);
}

void kext_connect_detach(void *arg)
{
    struct kext_destroy_args *kap = arg;
    kap->result = _connect_detach(kap->prp, kap->id);
}

/* Bulk teardown of a process's chancons entries of one type. The walk is in the
 * kernel because U-mode roottask cannot read the PTE_U=0 kernel heap.
 */
void kext_proc_destroy_chancons(void *data)
{
    struct kcall_args_proc_destroy_chancons *kap = data;
    thread_t *act = get_active_thread(get_cpunum());
    process_t *prp;
    unsigned i;

    if (!(prp = kext_pin_pid(act, kap->pid)))
        return;

    /* Indexed by chid, or by scoid (with RTMUX_SIDE_CHANNEL) for connections.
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

    /* At exit (not exec, which keeps the process) its global channels go too:
     * they live in global_channel_vector, not in chancons. Every exit sets
     * TERMING (kext_proc_exit_mark) before roottask runs this sweep.
     */
    if (kap->type_filter == TYPE_CHANNEL &&
        (prp->flags & RTMUX_FLG_PROC_TERMING)) {
        int rc = global_channels_reap(prp);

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
    }
    process_unpin(prp);
    SETKSTATUS(act, EOK);
}

/* Bulk teardown of fdcons; walking in-kernel avoids roottask's
 * query-then-detach race as _connect_detach removes slots.
 */
void kext_proc_destroy_fdcons(void *data)
{
    struct kcall_args_proc_destroy_fdcons *kap = data;
    thread_t *act = get_active_thread(get_cpunum());
    process_t *prp;
    unsigned i;

    if (!(prp = kext_pin_pid(act, kap->pid)))
        return;

    for (i = 0; i < prp->fdcons.nentries; ++i) {
        connect_t *cop = vector_lookup2(&prp->fdcons, i);

        if (!cop || cop->type != TYPE_CONNECTION)
            continue;
        (void) _connect_detach(prp, (int) i);
    }
    process_unpin(prp);
    SETKSTATUS(act, EOK);
}

/* Tell parent, on its system channel, that child prp terminated, so its system
 * listener wakes any waitpid() blocker.
 */
void notification_notify_proc_terminated(process_t *parent, process_t *prp)
{
    channel_t *chp;

    if (!parent || !prp)
        return;

    rcu_read_lock(&connobj_rcu);
    chp = parent->sys_chp;
    if (!chp) {
        rcu_read_unlock(&connobj_rcu);
        return;
    }

    notification_deliver(
        chp, prp->terming_priority ? prp->terming_priority : 10,
        _NOTIFICATION_CODE_PROC_TERMINATED, (uintptr_t) prp->pid, -1, 0, NULL);
    rcu_read_unlock(&connobj_rcu);
}
