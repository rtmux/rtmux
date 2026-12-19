/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * Base and effective thread priority.
 *
 * The base priority (thread_t.real_priority) changes only by SchedSet and the
 * sporadic drop and return; pi_loan, msg_loan and pend_loan are what other
 * threads lend (see the thread_t field comments), and thread_t.priority caches
 * the maximum of the four. Nothing outside this header and kernel/sync/wait.c
 * writes them (scripts/check-prio-writes.sh). See docs/pi-pc-design.md "Base
 * and Effective Priority".
 *
 * msg_loan packs the priority (bits 0-7), a request flag (bit 8: lent by a
 * client in REPLY, as opposed to a notification) and a generation (bits 9-63)
 * that every new loan bumps. REPLY propagation updates the priority only with a
 * compare-and-swap on the generation it saw while the client was still the
 * server's client, so a late update can never overwrite a newer client's loan.
 *
 * pend_loan packs the loan (bits 0-7) with the channel it was lent for, the
 * channel the thread last received on, stored plus one (bits 32-63) so that an
 * all-zero word is no channel and no loan. A receive on another channel swaps
 * in the new channel with no loan in one store, and a raise is a
 * compare-and-swap that also checks the channel, so a loan lent for one channel
 * never lands on a thread that has moved on to another.
 */

#ifndef _KERNEL_THREAD_PRIO_H
#define _KERNEL_THREAD_PRIO_H

#ifdef KERNEL_INTERNAL

#define MSG_LOAN_PRIO_MASK 0xffULL
#define MSG_LOAN_REQUEST (1ULL << 8)
#define MSG_LOAN_GEN_ONE (1ULL << 9)

static inline unsigned msg_loan_prio(uint64_t word)
{
    return (unsigned) (word & MSG_LOAN_PRIO_MASK);
}

#define PEND_LOAN_PRIO_MASK 0xffULL
#define PEND_LOAN_CHID_SHIFT 32

static inline uint64_t pend_loan_word(int32_t chid, unsigned prio)
{
    return ((uint64_t) ((uint32_t) chid + 1U) << PEND_LOAN_CHID_SHIFT) |
           (prio & PEND_LOAN_PRIO_MASK);
}

static inline int32_t pend_loan_chid(uint64_t word)
{
    return (int32_t) ((uint32_t) (word >> PEND_LOAN_CHID_SHIFT) - 1U);
}

static inline unsigned pend_loan_prio(uint64_t word)
{
    return (unsigned) (word & PEND_LOAN_PRIO_MASK);
}

/* The pending loan word of thp; a vthread, which ends before it, has none. */
static inline uint64_t thread_pend_word(const thread_t *thp)
{
    if (TYPE_MASK(thp->type) != TYPE_THREAD)
        return 0;
    return __atomic_load_n(&thp->pend_loan, __ATOMIC_ACQUIRE);
}

/* The channel thp last received on (-1 if none), and its queued loan. */
static inline int32_t thread_last_chid(const thread_t *thp)
{
    return pend_loan_chid(thread_pend_word(thp));
}
static inline unsigned thread_pend_prio(const thread_t *thp)
{
    return pend_loan_prio(thread_pend_word(thp));
}

static inline unsigned thread_base_prio(const thread_t *thp)
{
    return thp->real_priority;
}

/* The largest priority lent to thp; a vthread carries no loans. */
static inline unsigned thread_loan_prio(const thread_t *thp)
{
    unsigned loan, v;

    if (TYPE_MASK(thp->type) != TYPE_THREAD)
        return 0;
    loan = msg_loan_prio(__atomic_load_n(&thp->msg_loan, __ATOMIC_ACQUIRE));
    v = thread_pend_prio(thp);
    if (loan < v)
        loan = v;
    v = __atomic_load_n(&thp->pi_loan, __ATOMIC_ACQUIRE);
    return loan > v ? loan : v;
}

/* The priority thp should be running at: max(base, loans). */
static inline unsigned thread_effective_prio(const thread_t *thp)
{
    unsigned base = __atomic_load_n(&thp->real_priority, __ATOMIC_ACQUIRE);
    unsigned loan = thread_loan_prio(thp);

    return base > loan ? base : loan;
}

/* The base a thread created by thp starts with: its client's priority while thp
 * serves a request (POSIX inheritance from the spawner), else thp's base. PI
 * and pending-send loans are never inherited.
 */
static inline unsigned thread_inherit_prio(const thread_t *thp)
{
    uint64_t loan;

    if (TYPE_MASK(thp->type) != TYPE_THREAD)
        return thp->real_priority;
    loan = __atomic_load_n(&thp->msg_loan, __ATOMIC_ACQUIRE);
    if ((loan & MSG_LOAN_REQUEST) && thp->client)
        return msg_loan_prio(loan);
    return thp->real_priority;
}

/* The caller then applies the new effective priority (thread_prio_update). */
static inline void thread_set_base_prio(thread_t *thp, unsigned prio)
{
    __atomic_store_n(&thp->real_priority, (uint8_t) prio, __ATOMIC_RELEASE);
}

/* Initialise a full thread_t (never a vthread) that is on no queue yet: base
 * and effective priority prio, no loans. Its type may not be set yet.
 */
static inline void thread_init_prio(thread_t *thp, unsigned prio)
{
    thp->real_priority = (uint8_t) prio;
    thp->priority = (uint8_t) prio;
    thp->msg_loan = 0;
    thp->pend_loan = 0;
    thp->pi_loan = 0;
}

/* A vthread ends at SIZEOF_VTHREAD, before the loan words. */
static inline void vthread_init_prio(thread_t *vthp, unsigned prio)
{
    vthp->real_priority = (uint8_t) prio;
    vthp->priority = (uint8_t) prio;
}

/* Start a new message loan (a new generation): prio lent by a client in REPLY
 * (request) or by a notification, or none (prio 0). The caller sets the
 * server's client link first, so a REPLY propagation that saw the old client
 * also sees an older generation and its compare-and-swap fails.
 */
static inline void thread_lend_msg(thread_t *thp, unsigned prio, bool request)
{
    uint64_t old, next;

    if (TYPE_MASK(thp->type) != TYPE_THREAD)
        return;
    old = __atomic_load_n(&thp->msg_loan, __ATOMIC_RELAXED);

    /* No loan to replace and none to start: a new generation fences off
     * nothing, since only a request loan can be relent.
     */
    if (prio == 0 && !(old & (MSG_LOAN_REQUEST | MSG_LOAN_PRIO_MASK)))
        return;
    do {
        next = ((old & ~(MSG_LOAN_GEN_ONE - 1)) + MSG_LOAN_GEN_ONE) |
               (request && prio ? MSG_LOAN_REQUEST : 0) |
               (prio & MSG_LOAN_PRIO_MASK);
    } while (!__atomic_compare_exchange_n(&thp->msg_loan, &old, next, false,
                                          __ATOMIC_RELEASE, __ATOMIC_RELAXED));
}

/* End a notification loan (a SchedSet replaces it). A request, PI or ceiling
 * loan stays. The caller then applies the new effective priority.
 */
static inline void thread_end_notification_loan(thread_t *thp)
{
    uint64_t old, next;

    if (TYPE_MASK(thp->type) != TYPE_THREAD)
        return;
    old = __atomic_load_n(&thp->msg_loan, __ATOMIC_RELAXED);
    do {
        if ((old & MSG_LOAN_REQUEST) || !(old & MSG_LOAN_PRIO_MASK))
            return;
        next = (old & ~(MSG_LOAN_GEN_ONE - 1)) + MSG_LOAN_GEN_ONE;
    } while (!__atomic_compare_exchange_n(&thp->msg_loan, &old, next, false,
                                          __ATOMIC_RELEASE, __ATOMIC_RELAXED));
}

/* The loan word, for a later thread_relend_msg(). */
static inline uint64_t thread_msg_loan_word(const thread_t *thp)
{
    return __atomic_load_n(&thp->msg_loan, __ATOMIC_ACQUIRE);
}

/* Change the priority of the request loan `seen` unless a newer one replaced
 * it; returns whether it did.
 */
static inline bool thread_relend_msg(thread_t *thp,
                                     uint64_t seen,
                                     unsigned prio)
{
    uint64_t next = (seen & ~MSG_LOAN_PRIO_MASK) | (prio & MSG_LOAN_PRIO_MASK);

    if (!(seen & MSG_LOAN_REQUEST))
        return false;
    return __atomic_compare_exchange_n(&thp->msg_loan, &seen, next, false,
                                       __ATOMIC_RELEASE, __ATOMIC_RELAXED);
}

/* End the request loan of generation `seen` unless a newer loan replaced it (a
 * priority-only change does not stop it); returns whether it did. The caller
 * then applies the new effective priority.
 */
static inline bool thread_end_msg_loan(thread_t *thp, uint64_t seen)
{
    uint64_t want = seen & ~MSG_LOAN_PRIO_MASK; /* flag and generation */

    if (!(seen & MSG_LOAN_REQUEST))
        return false;
    for (;;) {
        uint64_t next = (want & ~(MSG_LOAN_GEN_ONE - 1)) + MSG_LOAN_GEN_ONE;

        if (__atomic_compare_exchange_n(&thp->msg_loan, &seen, next, false,
                                        __ATOMIC_RELEASE, __ATOMIC_RELAXED))
            return true;

        /* Retry only if just the priority changed. */
        if ((seen & ~MSG_LOAN_PRIO_MASK) != want)
            return false;
    }
}

/* End the request loan of a server with no client left: a receive installs the
 * loan after publishing the client link, so a client that left in between found
 * none to end.
 *
 * Returns whether it ended one.
 *
 * The fence pairs with thread_client_departed's: one side stores the link then
 * loads the loan, the other stores the loan then loads the link, so one of them
 * ends a loan installed after the client left. The generation cannot do this,
 * since notification lends and REPLY propagation also bump it.
 */
static inline bool thread_end_orphan_loan(thread_t *srv)
{
    uint64_t now;

    cpu_smp_mb();
    now = thread_msg_loan_word(srv);
    if (__atomic_load_n(&srv->client, __ATOMIC_ACQUIRE) != NULL)
        return false;
    return thread_end_msg_loan(srv, now);
}

/* The one way a server stops serving `client` (every departure): take the
 * client link, then end its loan. Atomics only, so safe in timer and event
 * context.
 *
 * Returns whether the priority must be reapplied (thread_prio_update, or
 * thread_prio_defer_settle where that is not allowed).
 */
static inline bool thread_client_departed(thread_t *srv, thread_t *client)
{
    thread_t *expect = client;
    uint64_t seen;
    bool ended;

    /* Read the loan before the client link: a receive sets the new client
     * before it bumps the generation.
     */
    seen = TYPE_MASK(srv->type) == TYPE_THREAD ? thread_msg_loan_word(srv) : 0;
    if (!__atomic_compare_exchange_n(&srv->client, &expect, NULL, false,
                                     __ATOMIC_ACQ_REL, __ATOMIC_RELAXED) ||
        TYPE_MASK(srv->type) != TYPE_THREAD)
        return false;
    ended = thread_end_msg_loan(srv, seen);
    ended |= thread_end_orphan_loan(srv);
    return ended;
}

/* Whether thp's message loan came from a client rather than a notification. */
static inline bool thread_msg_loan_is_request(const thread_t *thp)
{
    return (thread_msg_loan_word(thp) & MSG_LOAN_REQUEST) != 0;
}

/* thp starts a receive on chid: a new channel ends the old one's loan.
 *
 * Returns whether a loan ended, so the caller settles thp's priority.
 */
static inline bool thread_serve_channel(thread_t *thp, int32_t chid)
{
    uint64_t old = __atomic_load_n(&thp->pend_loan, __ATOMIC_RELAXED);

    while (pend_loan_chid(old) != chid)
        if (__atomic_compare_exchange_n(&thp->pend_loan, &old,
                                        pend_loan_word(chid, 0), false,
                                        __ATOMIC_ACQ_REL, __ATOMIC_RELAXED))
            return pend_loan_prio(old) != 0;
    return false;
}

/* Set the pending-send loan (the queue head, read under its lock) while thp
 * still serves chid.
 */
static inline void thread_set_pend_loan_on(thread_t *thp,
                                           int32_t chid,
                                           unsigned prio)
{
    uint64_t old;

    if (TYPE_MASK(thp->type) != TYPE_THREAD)
        return;
    old = __atomic_load_n(&thp->pend_loan, __ATOMIC_RELAXED);
    while (pend_loan_chid(old) == chid &&
           !__atomic_compare_exchange_n(&thp->pend_loan, &old,
                                        pend_loan_word(chid, prio), false,
                                        __ATOMIC_RELEASE, __ATOMIC_RELAXED))
        ;
}

static inline void thread_set_pend_loan(thread_t *thp, unsigned prio)
{
    thread_set_pend_loan_on(thp, thread_last_chid(thp), prio);
}

/* Raise the pending-send loan to at least prio while thp still serves chid;
 * returns whether it rose.
 */
static inline bool thread_raise_pend_loan(thread_t *thp,
                                          int32_t chid,
                                          unsigned prio)
{
    uint64_t old;

    if (TYPE_MASK(thp->type) != TYPE_THREAD)
        return false;
    old = __atomic_load_n(&thp->pend_loan, __ATOMIC_RELAXED);
    while (pend_loan_chid(old) == chid && pend_loan_prio(old) < prio)
        if (__atomic_compare_exchange_n(&thp->pend_loan, &old,
                                        pend_loan_word(chid, prio), false,
                                        __ATOMIC_RELEASE, __ATOMIC_RELAXED))
            return true;
    return false;
}

static inline bool channel_tracks_loans(const channel_t *chp)
{
    return (chp->flags &
            (RTMUX_FLG_CHF_NET_MSG | RTMUX_FLG_CHF_FIXED_PRIORITY)) ==
           RTMUX_FLG_CHF_NET_MSG;
}

void rdecl thread_send_publish(thread_t *thp, channel_t *chp);

/* Send queue mutation and pending loan lookup. Caller holds chp->lock. */
void rdecl channel_send_add_locked(channel_t *chp, void *entry);
void rdecl channel_send_rem_locked(channel_t *chp, void *entry);

/* The first ordinary entry includes boosted controls in delivery order.
 * Forwarded entries lend the notification priority recorded at enqueue.
 */
static inline unsigned channel_pending_loan_locked(channel_t *chp)
{
    if (chp->flags & RTMUX_FLG_CHF_FIXED_PRIORITY)
        return 0;
    pril_t *head = pril_first(&chp->send_queue);
    pril_t *forwarded = pril_first(&chp->forwarded_loans);
    if (!forwarded)
        return head ? head->priority : 0;
    pril_t *ordinary = pril_first(&chp->ordinary_loans);
    return ordinary && ordinary->priority > forwarded->priority
               ? ordinary->priority
               : forwarded->priority;
}

/* Raise the pending-send loan to `pending` on every thread of chp's process
 * that last received on chp and reapply; with `walk`, also along what each is
 * blocked in. The raise is capped under chp->lock by the pending loan then.
 * Reads at most 32 thread slots per vec_slock hold. The caller holds no
 * spinlock.
 */
void rdecl channel_lend_pending(channel_t *chp, unsigned pending, bool walk);

/* Reset thp's pending-send loan from its last channel's queue (nothing if the
 * channel is gone), so a stale loan does not outlive its send. The caller holds
 * no spinlock and then applies the new effective priority.
 */
void rdecl thread_pend_loan_resettle(thread_t *thp);

/* Bring thp->priority to thread_effective_prio(thp), then carry the change
 * along the chain thp is blocked in (PI mutex, REPLY server, SEND channel
 * servers) up to CONFIG_PRIO_REPLY_DEPTH IPC hops. The caller holds no
 * spinlock.
 *
 * Returns whether thp->priority changed.
 */
bool rdecl thread_prio_update_dpp(thread_t *thp,
                                  kdispatch_t *dpp,
                                  int priority_inherit);

static inline void thread_prio_update(thread_t *thp)
{
    (void) thread_prio_update_dpp(thp, thp->dpp, 1);
}

/* Queue srv, whose loan ended where no PI lock or chain walk is allowed
 * (force_ready), on this hart's stale-priority list unless already queued. The
 * hart settles it, chain included, at its next kernel exit or in the idle loop
 * (idle_settle_deferred). Takes only LOCK_CLASS_PRIO_DEFER.
 */
void rdecl thread_prio_defer_settle(thread_t *srv);

/* Settle this hart's queued servers; thread context, no spinlock held. */
void rdecl thread_prio_run_deferred(void);

/* Dequeue thp before it is freed: after the RCU drain, before the pin wait. */
void rdecl thread_prio_defer_cancel(thread_t *thp);

/* Settle thp, the thread about to resume on this hart, if a settle of it is
 * still queued on any hart, taking it off that list first; in thread context
 * with no spinlock held.
 */
void rdecl thread_prio_settle_own(thread_t *thp);

/* Servers queued on each hart, for the kernel exit's cheap test. */
extern _Atomic unsigned prio_defer_pending[CONFIG_PROCESSORS_MAX];

/* After the IPC fast path stores thp->priority directly: reapply if a
 * concurrent loan change raced the store.
 */
void rdecl thread_prio_settle(thread_t *thp);

/* REPLY walks that stopped at CONFIG_PRIO_REPLY_DEPTH (/sys/kstats). */
extern _Atomic uint64_t prio_reply_depth_overflow;

#endif /* KERNEL_INTERNAL */

#endif /* _KERNEL_THREAD_PRIO_H */
