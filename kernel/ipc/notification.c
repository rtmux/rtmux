/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <core/globals.h>
#include <rt-heap.h>
#include "reply-client.h"


/* The request an unblock notification is made for (force_ready names it for its
 * notification_deliver call), or 0. The rcvid alone is shared with the client's
 * next request, so this keeps notifications for different requests unfolded.
 */
static uint64_t notification_request(int code)
{
    return code == _NOTIFICATION_CODE_UNBLOCK
               ? pcpu_array[get_cpunum()].pc_unblock_gen
               : 0;
}

/* The send queue holds threads too. A kernel terminal signal carries a priority
 * loan that ordinary notifications cannot borrow.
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

/* Fill in a new entry's fields past its type and queue it; *fresh is set. */
static inline void notification_queue_new(channel_t *chp,
                                          notification_t *pup,
                                          unsigned priority,
                                          int code,
                                          uintptr_t value,
                                          intptr_t id,
                                          bool *fresh)
{
    pup->terminal_signal = (priority & _NOTIFICATION_PRIO_SIGNAL) != 0;
    pup->count = 1;
    pup->priority = (uint8_t) priority;
    pup->code = (int8_t) code;
    pup->value = value;
    pup->id = id;
    pup->gen = notification_request(code);
    channel_send_add_locked(chp, pup);
    *fresh = true;
}

/* Add, coalesce or replace a notification on chp's send queue; caller holds
 * chp->lock. The REPLACE/UNIQUE scan visits every entry of the send's priority;
 * CHANNEL_FOREIGN_NOTIFICATIONS_MAX bounds how many of them other processes
 * queued. A forwarded send (origin) never folds. A foreign send's new entry is
 * counted against that cap. *fresh says whether a new entry was queued.
 *
 * Returns the queued entry, or NULL on allocation failure or at the cap.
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
            ++pup->count;
            return pup;
        }
    }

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
    if (origin) {
        pup->origin = *origin;
        pup->type = TYPE_VNOTIFICATION;
    } else {
        pup->type = TYPE_NOTIFICATION;
    }
    if ((unsigned) priority & _NOTIFICATION_PRIO_BOOST) {
        pup->type |= TYPE_FLAG_FIRST;
    }
    notification_queue_new(chp, pup, priority, code, value, id, fresh);
    return pup;
}


/* Add a notification for an allocation-free realtime source (IRQ/timer).
 *
 * Scans the whole queue, not only the priority tail, so a source keeps one
 * queued entry even behind a same-priority peer; that is why the single
 * reservation each source took at attach/create suffices and a fire never
 * allocates beyond the object_reserve pool. The resolved priority can change
 * (SIGEV priority -1 tracks the process), so a change reinserts the entry. At
 * the count ceiling the fire folds, never drops. *fresh is set when the entry
 * is new or moved, the cases whose priority is not lent yet. NULL only if the
 * reserve is unexpectedly exhausted.
 *
 * The scan is O(send_queue length) under chp->lock: allocation-free, not O(1).
 * A thread's unblock (its create's reserve) skips it.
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

    /* A thread's unblock never folds: one is queued per request at most
     * (UNBLOCK_QUEUED), so it skips the walk, which would make each unblock
     * cost as many steps as the send queue is long.
     */
    for (pup = code == _NOTIFICATION_CODE_UNBLOCK ? NULL : pril_first(queue);
         pup; pup = pril_next(pup)) {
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
    pup->foreign = false;
    notification_queue_new(chp, pup, priority, code, value, id, fresh);
    return pup;
}


/* Stage a parked receive for fault-guarded copyout in its own address space. No
 * origin pointer survives the handoff.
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

/* End the receive of thp, claimed by a delivery and copied or staged to:
 * unqueue it and store its status (EFAULT if status is set). The caller lends
 * and readies it.
 *
 * The MSG_DELIVERY claim stays set across LINKPRIL_REM, so a racing force_ready
 * in its STATE_RECEIVE arm defers. The delivery supersedes a wake deferred to
 * the claim, so MSG_FORCE_RDY is dropped with it; a deferred kill or cancel
 * stands on its own and is acted on once thp runs.
 *
 * The status is stored after the unlock: before it a deferred wake may
 * overwrite it, after it none can. kcall_err() stops the receive timeout under
 * the timer lock, which ranks below the channel lock.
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

/* Deliver a notification to a channel: hand it to a waiting receiver and ready
 * it, or queue it on send_queue and lend its priority to the serving threads.
 *
 * The notification is staged for the receiver's special return, which copies it
 * out. chp->lock brackets each queue access and is dropped around ready()
 * (lock-rank SCHED < CHANNEL) and the priority-inheritance walk. Callers MUST
 * NOT hold chp->lock on entry.
 *
 * A tthread_rcu section spans the receiver branch: chp->lock is dropped between
 * the receive_queue read and the LINKPRIL_REM, and in that window a concurrent
 * thread_destroy could force_ready thp and object_free it (zeroing thp->prev);
 * the open section holds off its rcu_sched_synchronize.
 *
 * Returns EOK on delivery to a waiter or when queued, or EINVAL (bad priority),
 * ENOSYS (global channel), ESRCH (channel being destroyed), ENXIO (process
 * dying), EAGAIN (no soul, or a foreign send at the channel's cap).
 */
int rdecl notification_deliver(channel_t *chp,
                               unsigned priority,
                               int code,
                               uintptr_t value,
                               intptr_t id,
                               unsigned notification_flags,
                               const struct _msg_info *origin)
{
    thread_t *thp;
    unsigned prio = priority & 0xff;

    /* A global channel has no owning process to queue for and no receiver. */
    if (chp->flags & RTMUX_FLG_CHF_GLOBAL)
        return ENOSYS;
    if ((prio == 0) || (prio > NUM_PRI - 1)) {
        return EINVAL;
    }
    rcu_read_lock(&tthread_rcu);

    /* Claim MSG_DELIVERY on thp before dropping chp->lock, or a concurrent
     * ksys_msg_sendv could pick the same thp and unlink it (zeroing prev/next)
     * before our LINKPRIL_REM. Same claim discipline as ksys_msg_sendv.
     */
    kspinlock_lock(&chp->lock);
    thp = chp->receive_queue;
#if CONFIG_PROCESSORS_MAX > 1 && defined(CONFIG_SMP_MSGOPT)
    while ((thp) && (thp->internal_flags & RTMUX_ITF_MSG_DELIVERY)) {
        thp = thp->next.thread;
    }

    /* Notification-only receivers (RTMUX_ITF_RCVNOTIFICATION) take the same
     * unlocked path below, so they need the claim too.
     */
    if (thp) {
        ITF_SET(thp, RTMUX_ITF_MSG_DELIVERY);
    }
#endif

    if (thp) {
        kspinlock_unlock(&chp->lock);

        /* Wait out thp's LINKPRIL_BEG -> unready window (its WAIT_PENDING
         * set+clear); the fence pairs with the writer's smp_mb-before-clear.
         */
        while (thp->internal_flags & RTMUX_ITF_WAIT_PENDING)
            __asm__ volatile("" ::: "memory");
        cpu_smp_mb();

        ITF_CLR(thp, RTMUX_ITF_RCVNOTIFICATION);
        thp->restart = NULL;
        notification_stage(thp, code, value, id, origin);

        /* A copy staged for its special return is taken as made. */
        msg_notification_received(thp, code, (int) value,
                                  notification_request(code));

        notification_receive_done(chp, thp, 0);

        /* The notification lends prio until thp next receives; a fixed-priority
         * channel lends nothing and drops an earlier loan. thp is on no queue
         * until ready() below.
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
        return EOK;
    }

    /* No receiver. chp->lock stays held until the notification is queued:
     * ksys_msg_receivev re-probes send_queue under it before it sleeps.
     * channel_destroy sets ->destroying under this lock before it drains
     * send_queue.
     */
    if (chp->destroying ||
        (chp->process->flags & (RTMUX_FLG_PROC_TERMING | RTMUX_FLG_PROC_ZOMBIE |
                                RTMUX_FLG_PROC_COREDUMP))) {
        int err = chp->destroying ? ESRCH : ENXIO;

        kspinlock_unlock(&chp->lock);
        rcu_read_unlock(&tthread_rcu);
        return err;
    }

    /* The critical-delivery state is lost here. */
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

        /* Lend the pending notification to the serving threads until they next
         * receive or reply. A send that folded into a queued entry lends
         * nothing: that entry lent the same priority when queued.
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


/* Unlink and free a queued notification; the caller holds chp->lock. */
void rdecl notification_free(channel_t *chp, notification_t *pup)
{
    if (pup->foreign)
        --chp->foreign_notifications;
    channel_send_rem_locked(chp, pup);
    object_free(chp->process, &notification_souls, pup);
}

/* Consume one count, freeing at zero; the caller holds chp->lock. */
void rdecl notification_remove(channel_t *chp, notification_t *pup)
{
    if (--pup->count == 0)
        notification_free(chp, pup);
}
