/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * Deferred priority settle of a server whose client departed.
 *
 * force_ready ends the REPLY loan of a client that leaves by timeout, signal or
 * channel destroy (thread_client_departed), but it runs from timer and event
 * delivery under caller locks, so it may not take the PI lock or walk the wait
 * chain the server is blocked in. It queues the server on the running hart's
 * list instead, unless a hart's list already holds it; kernel_exit on the hart
 * holding it settles that list in thread context, where both are allowed,
 * before the hart resumes a thread or idles. A sporadic drop made under the
 * dispatch lock (ss_drop_locked) queues its own thread the same way. On SMP the
 * idle loop also settles it before it sleeps (idle_settle_deferred), which
 * handles departures queued by interrupts taken in the idle loop's wake window.
 * A server woken while its settle is still queued, or being made on another
 * hart, is marked by the wake (thread_note_wakeup, RTMUX_ATF_PRIO_SETTLE) and
 * settles itself at its own kernel exit (thread_prio_settle_own), so it does
 * not return to user mode above the priority the departure left it. A departure
 * not ordered before the wake is settled by the hart that queued it, as before.
 *
 * Memory ordering: the loan-end store precedes the list lock's release, and the
 * settle pops the server under the same lock, so its recomputation reads that
 * store (thread_prio_update fences first as well). A departure that finds the
 * server already queued adds nothing: the settle has not popped it yet, so it
 * too reads the store. One that finds it popped queues it again.
 *
 * Lifetime: only a server destroyed before a queued settle ran could be hurt,
 * and thread_destroy takes it off the list (thread_prio_defer_cancel) once the
 * RCU drain has ended every departure that could still queue it. A settle that
 * popped it earlier holds a pin from inside the list lock, which the destroy
 * waits out.
 */

#include <core/globals.h>

/* One lock guards every hart's list and each queued thread's link fields: a
 * server's departures come from any hart, and a lock per hart would let two of
 * them queue the same server on two lists. Departures that queue are rare.
 */
static kspinlock_t prio_defer_slock;
static thread_t *prio_defer_head[CONFIG_PROCESSORS_MAX];
_Atomic unsigned prio_defer_pending[CONFIG_PROCESSORS_MAX];

/* prio_defer_owed counts the settles of a server queued or being made, and a
 * wake reads it without the lock (thread_note_wakeup): changed by atomic adds,
 * so a settle that has finished drops it without the lock. It drops only once a
 * settle has finished or been taken off its list, so a wake that comes before
 * then has the thread settle itself. The drop is a release and each read an
 * acquire: one that reads the lower count also sees the priority the finished
 * settle stored.
 */
static inline void prio_defer_owe(thread_t *thp, int d)
{
    __atomic_fetch_add(&thp->prio_defer_owed, (unsigned) d, __ATOMIC_RELEASE);
}

void prio_defer_init(void)
{
    kspinlock_init(&prio_defer_slock, LOCK_CLASS_PRIO_DEFER,
                   "prio_defer_slock");
}

void rdecl thread_prio_defer_settle(thread_t *srv)
{
    unsigned cpu = get_cpunum();
    unsigned long flags;

    if (TYPE_MASK(srv->type) != TYPE_THREAD)
        return;
    flags = kspinlock_lock_irqsave(&prio_defer_slock);
    if (!srv->prio_defer_pprev) {
        prio_defer_owe(srv, 1);
        srv->prio_defer_next = prio_defer_head[cpu];
        srv->prio_defer_pprev = &prio_defer_head[cpu];
        if (srv->prio_defer_next)
            srv->prio_defer_next->prio_defer_pprev = &srv->prio_defer_next;
        prio_defer_head[cpu] = srv;
        inject_busy_queued(srv);
        atomic_store_explicit(&prio_defer_pending[cpu], 1,
                              memory_order_relaxed);
    }
    kspinlock_unlock_irqrestore(&prio_defer_slock, flags);
}

void rdecl thread_prio_run_deferred(void)
{
    unsigned cpu = get_cpunum();

    for (;;) {
        thread_t *srv;
        unsigned long flags = kspinlock_lock_irqsave(&prio_defer_slock);
        bool pinned = false;

        srv = prio_defer_head[cpu];
        if (srv) {
            prio_defer_head[cpu] = srv->prio_defer_next;
            if (srv->prio_defer_next)
                srv->prio_defer_next->prio_defer_pprev = &prio_defer_head[cpu];
            srv->prio_defer_next = NULL;
            srv->prio_defer_pprev = NULL;
            pinned = tthread_pin(srv) == EOK;
            if (!pinned)
                prio_defer_owe(srv, -1);
        }
        if (!prio_defer_head[cpu])
            atomic_store_explicit(&prio_defer_pending[cpu], 0,
                                  memory_order_relaxed);
        kspinlock_unlock_irqrestore(&prio_defer_slock, flags);
        if (!srv)
            return;
        if (pinned) {
            inject_prio_settle_stall(srv);
            inject_note_prio_deferred_run();
            thread_prio_update(srv);
            inject_busy_settled(srv);
            prio_defer_owe(srv, -1);
            tthread_unpin(srv);
        }
    }
}

/* Take thp off the hart list it is queued on, if any; with prio_defer_slock
 * held. Through its back link, in constant time: a thread's own kernel exit
 * comes here with interrupts off, and another hart's list grows with the
 * servers queued on it.
 *
 * Returns whether it was queued or being settled. One being settled keeps its
 * count, which the settle drops once it has finished; thread_prio_settle_own
 * still runs thread_prio_update for it itself, and sync_pi_slock serializes the
 * two recomputations.
 */
static bool prio_defer_unlink(thread_t *thp)
{
    if (!thp->prio_defer_pprev)
        return __atomic_load_n(&thp->prio_defer_owed, __ATOMIC_ACQUIRE) != 0;
    *thp->prio_defer_pprev = thp->prio_defer_next;
    if (thp->prio_defer_next)
        thp->prio_defer_next->prio_defer_pprev = thp->prio_defer_pprev;
    thp->prio_defer_next = NULL;
    thp->prio_defer_pprev = NULL;
    prio_defer_owe(thp, -1);
    return true;
}

void rdecl thread_prio_defer_cancel(thread_t *thp)
{
    unsigned long flags = kspinlock_lock_irqsave(&prio_defer_slock);

    /* No unlocked early return: a settle pops the server (clearing the link)
     * and pins it inside this lock, and a cancel that read the cleared link
     * without the lock could reach the pin wait before the pin was taken.
     */
    (void) prio_defer_unlink(thp);
    kspinlock_unlock_irqrestore(&prio_defer_slock, flags);
}

void rdecl thread_prio_settle_own(thread_t *thp)
{
    unsigned long flags;
    bool queued;

    flags = kspinlock_lock_irqsave(&prio_defer_slock);
    queued = prio_defer_unlink(thp);
    kspinlock_unlock_irqrestore(&prio_defer_slock, flags);
    if (queued) {
        thread_prio_update(thp);
        inject_busy_settled(thp);
    }
}
