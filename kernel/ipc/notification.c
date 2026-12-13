/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <core/globals.h>
#include <rt-heap.h>
#include "reply-client.h"


/* The identity of the request an unblock notification is being made for
 * (force_ready names it for the length of its notification_deliver call), or 0
 * for any other notification. An unblock notification names an rcvid, which the
 * client's next request has too: the identity goes with the notification to the
 * server thread that takes it, and two notifications for different requests are
 * not folded into one.
 */
static uint64_t notification_request(int code)
{
    return code == _NOTIFICATION_CODE_UNBLOCK
               ? pcpu_array[get_cpunum()].pc_unblock_gen
               : 0;
}

/* The send queue contains both threads and notifications. A kernel terminal
 * signal carries a priority loan that ordinary notifications cannot borrow.
 */
static bool notification_matches(const notification_t *pup,
                                 bool terminal_signal,
                                 int code,
                                 intptr_t id)
{
    if (!pup)
        return false;
    unsigned type = TYPE_MASK(pup->type);
    return type == TYPE_NOTIFICATION &&
           pup->terminal_signal == terminal_signal &&
           pup->code == (int8_t) code && pup->id == id;
}

/* Add (or compress/replace) a notification on chp's send queue. The caller
 * holds chp->lock.
 *
 * For _NOTIFICATION_PRIO_REPLACE, overwrites a matching notification's value;
 * for _NOTIFICATION_PRIO_UNIQUE, leaves the queue as it is when the priority
 * already holds an identical notification; otherwise coalesces into an
 * identical adjacent notification by bumping its count, or allocates and
 * enqueues a new notification. The REPLACE and UNIQUE scan visits every entry
 * of the send's priority; CHANNEL_FOREIGN_NOTIFICATIONS_MAX bounds how many of
 * them other processes can have queued. Parameters:
 *   chp      : destination channel; its process is billed for a new soul
 *   priority : notification priority, OR'd with _NOTIFICATION_PRIO_* control
 *              bits
 *   code     : notification code
 *   value    : notification value
 *   id       : notification id (the source scoid)
 *   origin   : receive info for one forwarded operation, which never folds
 *   foreign  : the send is another process's: a new entry is counted, and
 *              refused at the cap
 *   fresh    : set to whether a new entry was queued (false when the send
 *              folded into, replaced or matched a queued one)
 * Return value: the added/updated notification (the queued duplicate for a
 * dropped send), or NULL on allocation failure or at the cap.
 */
static notification_t *notification_add(channel_t *chp,
                                        unsigned priority,
                                        int code,
                                        uintptr_t value,
                                        intptr_t id,
                                        const struct _msg_info *origin,
                                        bool foreign,
                                        bool *fresh)
{
    pril_head_t *queue = &chp->send_queue;
    notification_t *pup;
    bool terminal_signal = (priority & _NOTIFICATION_PRIO_SIGNAL) != 0;

    *fresh = false;

    if (priority & (_NOTIFICATION_PRIO_REPLACE | _NOTIFICATION_PRIO_UNIQUE)) {
        pup = pril_find_insertion(queue, priority | _NOTIFICATION_PRIO_HEAD);

        /* Scan this priority's notifications: REPLACE overwrites the first with
         * the same code and source; UNIQUE drops the send if one also has the
         * same value. UNIQUE comes from user sends only, so it ignores the
         * request generation a kernel unblock notification carries.
         */
        while ((pup) && (pup->priority == (uint8_t) priority)) {
            if (notification_matches(pup, terminal_signal, code, id)) {
                if (priority & _NOTIFICATION_PRIO_REPLACE) {
                    pup->value = value;
                    pup->gen = notification_request(code);
                    overrun = 1;
                    return pup;
                }
                if (pup->value == value)
                    return pup;
            }
            pup = pril_next(pup);
        }
    } else if (!origin) {
        pup = pril_find_insertion(queue, (unsigned) priority);
        if (notification_matches(pup, terminal_signal, code, id) &&
            (pup->value == value) && pup->gen == notification_request(code) &&
            (pup->count < _NOTIFICATION_COUNT_MAX)) {
            /* We can compress this notification */
            ++pup->count;
            return pup;
        }
    }

    /* Allocate a notification entry. */
    if (foreign &&
        chp->foreign_notifications >= CHANNEL_FOREIGN_NOTIFICATIONS_MAX)
        return NULL;

    /* Another process's new entry may grow the pool, as an allowed exception
     * (docs/kstats.md): its count is bounded per channel by the cap above, and
     * a realtime source reserves its soul instead.
     */
    unsigned cpu = foreign ? get_cpunum() : 0;
    uint8_t heap_ctx = foreign ? rt_heap_ctx_enter(cpu, RT_HEAP_CTX_EXEMPT) : 0;

    pup = object_alloc(chp->process, &notification_souls);
    if (foreign)
        rt_heap_ctx_leave(cpu, heap_ctx);
    if (!pup) {
        return NULL;
    }
    pup->foreign = foreign;
    if (foreign)
        ++chp->foreign_notifications;
    /* Initialize it. */
    if (origin) {
        pup->origin = *origin;
        pup->type = TYPE_VNOTIFICATION;
    } else {
        pup->type = TYPE_NOTIFICATION;
    }
    if ((unsigned) priority & _NOTIFICATION_PRIO_BOOST) {
        pup->type |= TYPE_FLAG_FIRST;
    }
    pup->terminal_signal = terminal_signal;
    pup->count = 1;
    pup->priority = (uint8_t) priority;
    pup->code = (int8_t) code;
    pup->value = value;
    pup->id = id;
    pup->gen = notification_request(code);

    /* Enqueue it. */

    /* FUTURE: pril_find_insertion() could have returned some information about
     * the PRIL state that would have made it possible to call a different
     * routine from pril_add() making use of the info and doing the insertion
     * faster. Something for another day....
     */
    channel_send_add_locked(chp, pup);
    *fresh = true;

    return pup;
}


/* Add a notification for an allocation-free realtime source (IRQ/timer).
 *
 * Unlike notification_add, this scans the whole queue for the source's queued
 * entry instead of only the priority-bucket tail, so a source that is queued
 * behind a same-priority peer still coalesces into one entry rather than
 * allocating a second. That one-entry-per-source guarantee is what makes the
 * single reservation each source took at attach/create sufficient, so a queued
 * fire never allocates. Any allocation it does perform draws from the reserve
 * (object_alloc_reserved), which object_reserve pre-grew, so the fire path is
 * allocation-free even under memory pressure.
 *
 * A source keeps its (code,value,id) identity across fires, but its resolved
 * priority can change (SIGEV priority -1 tracks the process priority), so a
 * priority change reinserts the queued entry rather than allocating. At the
 * count ceiling the entry saturates: the fire is folded (deterministic
 * queue-full), never dropped and never a second allocation. Parameters mirror
 * notification_add.
 *
 * *fresh is set to whether the entry is new or moved to another priority, the
 * cases whose priority is not lent yet.
 *
 * Return value: the added/updated notification, or NULL only if the reserve is
 * unexpectedly exhausted.
 *
 * The scan is O(send_queue length) under chp->lock, so delivery is allocation-
 * free but not O(1); it is bounded by that channel's queued-sender-plus-
 * notification depth. If a future hard-RT bound needs O(1), give each source a
 * back-pointer to its queued notification instead of scanning.
 */
notification_t *rdecl notification_add_reserved(channel_t *chp,
                                                unsigned priority,
                                                int code,
                                                uintptr_t value,
                                                intptr_t id,
                                                bool *fresh)
{
    pril_head_t *queue = &chp->send_queue;
    notification_t *pup;
    bool terminal_signal = (priority & _NOTIFICATION_PRIO_SIGNAL) != 0;

    *fresh = false;
    for (pup = pril_first(queue); pup; pup = pril_next(pup)) {
        if (notification_matches(pup, terminal_signal, code, id) &&
            pup->value == value && pup->gen == notification_request(code)) {
            if (pup->priority != (uint8_t) priority) {
                channel_send_rem_locked(chp, pup);
                pup->priority = (uint8_t) priority;
                channel_send_add_locked(chp, pup);
                *fresh = true;
            }
            if (pup->count < _NOTIFICATION_COUNT_MAX)
                ++pup->count;
            return pup;
        }
    }

    pup = object_alloc_reserved(chp->process, &notification_souls);
    if (!pup)
        return NULL;
    pup->type = TYPE_NOTIFICATION;
    if ((unsigned) priority & _NOTIFICATION_PRIO_BOOST)
        pup->type |= TYPE_FLAG_FIRST;
    pup->terminal_signal = terminal_signal;
    pup->foreign = false;
    pup->count = 1;
    pup->priority = (uint8_t) priority;
    pup->code = (int8_t) code;
    pup->value = value;
    pup->id = id;
    pup->gen = notification_request(code);
    channel_send_add_locked(chp, pup);
    *fresh = true;
    return pup;
}


/* Stage a parked receive for fault-guarded copyout in its own address space. A
 * plain notification supplies only its payload. No origin pointer survives the
 * handoff.
 */
void notification_stage(thread_t *rcv,
                        int code,
                        uintptr_t value,
                        intptr_t id,
                        const struct _msg_info *origin)
{
    if (origin && rcv->args.ri.info)
        rcv->args.ri.origin = *origin;
    else
        rcv->args.ri.info = NULL;
    rcv->args.ri.code = (int8_t) code;
    rcv->args.ri.value = value;
    rcv->args.ri.id = id;
    atomic_or(&rcv->flags, RTMUX_FLG_THR_NOTIFICATION);
}

/* Ends the receive of thp, which a delivery has claimed on chp's receive queue
 * and copied or staged to: takes it off the queue and stores its status, EFAULT
 * if status is set. The caller then lends to it and readies it.
 *
 * The MSG_DELIVERY claim stays set across LINKPRIL_REM, so that a force_ready
 * racing us in its STATE_RECEIVE arm defers. The delivery completes the receive
 * and so supersedes a wake deferred to the claim: MSG_FORCE_RDY is dropped with
 * the claim. A deferred kill or cancel stands on its own (KILLSELF, the pending
 * cancel) and is acted on once thp runs.
 *
 * The status is stored after the unlock. Until then a deferred wake may write
 * its own over it; afterwards none can, as thp has neither flag and names no
 * channel. kcall_err() also stops the receive timeout, under the timer lock,
 * which ranks below the channel lock.
 */
void rdecl notification_receive_done(channel_t *chp, thread_t *thp, int status)
{
    inject_notification_claim_window(thp);

    kspinlock_lock(&chp->lock);
    LINKPRIL_REM(thp);
    RECEIVER_TAKEN(thp);
    ITF_CLR(thp, RTMUX_ITF_MSG_DELIVERY | RTMUX_ITF_MSG_FORCE_RDY);
    kspinlock_unlock(&chp->lock);
    inject_notification_status_window(thp);
    if (status)
        kcall_err(thp, EFAULT);
    else
        SETKSTATUS(thp, 0);
}

/* Deliver a notification to a channel.
 *
 * If a receiver is waiting, transfers the notification data (inline or
 * buffered) and readies it; otherwise queues the notification on the channel
 * send_queue and boosts the server's threads to avoid priority inversion.
 *
 * notification_deliver brackets each chp->{receive,send}_queue access in the
 * per-channel lock. The lock is dropped around xfernotification (can fault on
 * user pages), around the inner ready() call (lock-rank SCHED < CHANNEL), and
 * around the priority-inheritance walk (does not touch channel queues). Callers
 * MUST NOT hold channel_slock on entry.
 *
 * A tthread_rcu section spans the receive-thread branch: channel_slock is
 * dropped between the chp->receive_queue read and the LINKPRIL_REM that unlinks
 * thp, and in that window a concurrent thread_destroy could force_ready thp,
 * vector_rem it, rcu_sched_synchronize() and object_free, which memsets the
 * soul, zeroing thp->prev. Holding the RCU section open blocks the writer's
 * rcu_sched_synchronize until we are done. Under RCU-sched, nested helper
 * sections are harmless compiler barriers and writer-side waiting is bounded by
 * peer kcall quiescence. Parameters:
 *   chp         : destination channel
 *   priority    : notification priority (low byte), OR'd with
 * _NOTIFICATION_PRIO_* bits code : notification code value : notification value
 * id : scalar notification id
 *   origin : optional forwarding caller snapshot
 *   notification_flags : NOTIFICATION_DELIVER_*_FLAG bits
 * Return value: EOK/EFAULT on delivery to a waiter, EOK when queued, or an
 *               errno: EINVAL (bad priority), ENOSYS (global channel), ESRCH
 *               (channel being destroyed), ENXIO (process dying), EAGAIN (no
 *               notification soul, or a foreign send at the channel's cap).
 */
int rdecl notification_deliver(channel_t *chp,
                               unsigned priority,
                               int code,
                               uintptr_t value,
                               intptr_t id,
                               unsigned notification_flags,
                               const struct _msg_info *origin)
{
    /* notification_flags are an or-ing of macros.h: NOTIFICATION_DELIVER_*_FLAG
     */
    thread_t *thp;
    unsigned prio = priority & 0xff;

    /* A global channel has no owning process to queue for and no receiver (a
     * receive on one is refused), as the send paths report it.
     */
    if (chp->flags & RTMUX_FLG_CHF_GLOBAL)
        return ENOSYS;
    if ((prio == 0) || (prio > NUM_PRI - 1)) {
        return EINVAL;
    }
    /* Was there was a waiting thread on the channel? */
    rcu_read_lock(&tthread_rcu);

    /* Claim MSG_DELIVERY on the chosen thp before releasing channel_slock.
     * Without this claim, a concurrent ksys_msg_sendv on another CPU can pick
     * the same thp, do LINKPRIL_REM, and zero its prev/next via inline
     * block_and_ready; we would then re-acquire channel_slock at LINKPRIL_REM
     * and dereference thp->prev=0 (store fault). Mirrors the claim discipline
     * in ksys_msg_sendv and ksys_msg_sendnotification.
     */
    kspinlock_lock(&chp->lock);
    thp = chp->receive_queue;
#if CONFIG_PROCESSORS_MAX > 1 && defined(CONFIG_SMP_MSGOPT)
    while ((thp) && (thp->internal_flags & RTMUX_ITF_MSG_DELIVERY)) {
        thp = thp->next.thread;
    }

    /* Claim the chosen thp unconditionally — notification-only receivers
     * (RTMUX_ITF_RCVNOTIFICATION) are valid targets too and still take the
     * unlocked copy/LINKPRIL_REM path below, so they need the same claim
     * against a concurrent delivery on another CPU.
     */
    if (thp) {
        ITF_SET(thp, RTMUX_ITF_MSG_DELIVERY);
    }
#endif

    if (thp) {
        kspinlock_unlock(&chp->lock);

        /* Spin-wait if thp is mid-transition into STATE_RECEIVE. Pairs with the
         * receiver's WAIT_PENDING set+clear in ksys_msg_recv, bridging the
         * LINKPRIL_BEG -> unready window. The trailing fence pairs with the
         * writer's smp_mb-before-clear.
         */
        while (thp->internal_flags & RTMUX_ITF_WAIT_PENDING)
            __asm__ volatile("" ::: "memory");
        cpu_smp_mb();
        int status = 0;

        ITF_CLR(thp, RTMUX_ITF_RCVNOTIFICATION);
        thp->restart = NULL;
        /* Yes. Transfer the data. */
        if (((get_inkernel() & (INKERNEL_LOCK | INKERNEL_NOW)) ==
             INKERNEL_NOW) &&
            thp->as_prp == pcpu_array[get_cpunum()].pc_as_prp) {
            status =
                xfernotification(thp, thp->args.ri.rmsg, thp->args.ri.rparts,
                                 (uint32_t) code, value, (int32_t) id);
            if (!status && origin && thp->args.ri.info)
                status =
                    xfer_memcpy(thp->args.ri.info, origin, sizeof(*origin));
        } else {
            notification_stage(thp, code, value, id, origin);
        }

        if (!status) {
            /* What thp holds now is this notification, unless the copy failed
             * and its receive with it. (A copy put off to its special return is
             * taken as made.)
             */
            msg_notification_received(thp, code, (int) value,
                                      notification_request(code));
        }

        notification_receive_done(chp, thp, status);

        /* By default the receiver runs with message driven priority: the
         * notification lends prio until thp next receives. A fixed-priority
         * channel lends nothing and drops a loan an earlier receive on another
         * channel left, as notification_lend does. thp is on no queue until
         * ready() below.
         */
        thread_lend_msg(thp,
                        (chp->flags & RTMUX_FLG_CHF_FIXED_PRIORITY) &&
                                !(priority & _NOTIFICATION_PRIO_SIGNAL)
                            ? 0
                            : prio,
                        false);
        thread_prio_settle(thp);

        if (notification_flags & NOTIFICATION_DELIVER_CRITICAL_FLAG) {
            CRITICAL_MARK_THREAD(thp);
        }
        ready(thp);
        rcu_read_unlock(&tthread_rcu);
        return status ? EFAULT : EOK;
    }

    /* No receiver. chp->lock is still held from the probe and stays held until
     * the notification is queued: ksys_msg_receivev re-probes send_queue under
     * it before it sleeps, so dropping it here would let a receiver sleep past
     * the notification.
     *
     * Refuse a dying process, and a channel being destroyed: channel_destroy
     * sets ->destroying under this lock before it drains send_queue.
     */
    if (chp->destroying ||
        (chp->process->flags & (RTMUX_FLG_PROC_TERMING | RTMUX_FLG_PROC_ZOMBIE |
                                RTMUX_FLG_PROC_COREDUMP))) {
        /* ESRCH for a destroyed channel, as the send paths report it. */
        int err = chp->destroying ? ESRCH : ENXIO;

        kspinlock_unlock(&chp->lock);
        rcu_read_unlock(&tthread_rcu);
        return err;
    }

    /* The critical-delivery state is lost here. notification_add does not take
     * the lock itself (parallel to pril_add).
     */
    bool fresh;
    notification_t *added =
        (notification_flags & NOTIFICATION_DELIVER_RESERVED_FLAG)
            ? notification_add_reserved(chp, priority, code, value, id, &fresh)
            : notification_add(
                  chp, priority, code, value, id, origin,
                  (notification_flags & NOTIFICATION_DELIVER_FOREIGN_FLAG) != 0,
                  &fresh);
    if (added) {
        kspinlock_unlock(&chp->lock);

        /* To prevent priority inversion, lend the pending notification to the
         * threads serving the channel until they next receive or reply;
         * critical-event state is not inherited. A send that folded into,
         * replaced or matched a queued entry at its priority lends nothing:
         * that entry lent the same priority when it was queued.
         */
        inject_notification_lend_window();
        if (fresh && (chp->flags & RTMUX_FLG_CHF_FIXED_PRIORITY) == 0)
            channel_lend_pending(chp, prio, true);

        rcu_read_unlock(&tthread_rcu);
        return EOK;
    }
    kspinlock_unlock(&chp->lock);

    rcu_read_unlock(&tthread_rcu);
    return EAGAIN;
}


/* Unlink a queued notification from chp's send queue and free it, giving back
 * its place under the foreign-send cap. The caller holds chp->lock.
 */
void rdecl notification_free(channel_t *chp, notification_t *pup)
{
    if (pup->foreign)
        --chp->foreign_notifications;
    channel_send_rem_locked(chp, pup);
    object_free(chp->process, &notification_souls, pup);
}

/* Consume one count of a notification queued on chp, freeing it when exhausted.
 * The caller holds chp->lock.
 */
void rdecl notification_remove(channel_t *chp, notification_t *pup)
{
    if (--pup->count == 0)
        notification_free(chp, pup);
}
