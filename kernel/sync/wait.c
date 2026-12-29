/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * Synchronization-primitive kernel calls (slots 78..87 in
 * internal/include/sys/calls.h), modeled on FreeBSD's kern_umtx.c: waiters
 * queue on a fixed hash of per-chain spinlocks keyed by the user sync_t's
 * physical address; there is no per-primitive kernel object and no WAIT_PENDING
 * bridge bit (busy-spinning on it deadlocked cv_wait against cv_signal across
 * three CPUs).
 *
 * - The chain lock is held across the user lock-word re-check AND the
 *   wait-queue insert, which closes the cv_wait release-and-block gap: a
 *   cv_signal must take the same chain lock to observe waiters.
 * - cv_wait releases its mutex through the mutex_unlock primitive; there is
 *   no nested sync_wakeup inside the cv_wait body.
 * - Queue linkage reuses thread_t's next/prev slots, free in STATE_MUTEX /
 *   STATE_CONDVAR / STATE_SEM (send/reply use them only in STATE_SEND /
 *   STATE_REPLY). thp->blocked_on stays NULL for sync waits; mutex
 *   contenders publish blocked_on_turnstile for PI. thp->sync_wait_key holds
 *   the exact key, so wakers skip unrelated keys colliding in one chain.
 * - PRIO_INHERIT contention creates a per-key turnstile and applies bounded
 *   PI; PRIO_PROTECT and robust mutexes also take the kernel path (ceiling
 *   checks; holder records for EOWNERDEAD). sync_ctl is a stub (ENOSYS).
 *
 * Locking: the chain lock is LOCK_CLASS_TURNSTILE, below SCHED, so
 * unready_release/block_release take SCHED while the chain lock is held and
 * drop it once pc_curthread is updated (see the turnstile-block step in
 * ksys_sync_mutex_lock). Two-chain operations lock in address order.
 *
 * Invariant: the RUNNING -> STATE_* transition and the queue insert happen
 * under the chain lock, so a waker that finds a waiter queued sees state !=
 * RUNNING (ready_default's INVARIANT-2). The waiter calls unready after
 * dropping the chain lock.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <core/globals.h>
#include <user-slice.h>
#include <page-refresh.h>
#include <sync-word.h>

/* Chain hash table. */

#define SYNC_NCHAINS 128u
#define SYNC_CHAIN_MASK (SYNC_NCHAINS - 1u)
#define SYNC_PI_MAX_DEPTH 16u
_Atomic uint64_t prio_reply_depth_overflow;

struct sync_chain {
    kspinlock_t lock;
    thread_t *head; /* all waiters hashing to this chain, grouped by key */
    turnstile_t *turnstiles;
};

static struct sync_chain sync_chains[SYNC_NCHAINS];

/* Per chain: a deferred unref may have left an idle turnstile on it. Apart from
 * struct sync_chain so that the chain's layout, and the sync paths that index
 * it, do not change.
 */
static bool sync_chain_ts_idle[SYNC_NCHAINS];
static kspinlock_t sync_pi_slock;

static void sync_chain_requeue_waiter_locked(thread_t *thp,
                                             struct sync_chain *held,
                                             sync_key_t key);

struct turnstile_entry {
    sync_key_t key;
    struct turnstile_entry *next;
    thread_t *owner;
    pril_t owner_loan; /* indexed by the maximum waiter priority */
    unsigned long owner_word;
    int owner_tid;
    unsigned contenders;
    unsigned refs;
    thread_t *bound; /* waiters bound but not yet queued, chain lock */
};

extern int cpu_uvaddr_to_paddr(uintptr_t vaddr, paddr_t *pa);

/* The wait-queue key is the lock word's physical address, so a shared word
 * rendezvouses across processes. Runs in the caller's address space and before
 * any chain lock: as_slock covers only the page-table walk (vs munmap) and
 * never nests under LOCK_CLASS_TURNSTILE.
 *
 * Returns -1 if the mapping vanished; callers fail with EFAULT rather than fall
 * back to a virtual key, which could split one sync's waiters across two keys.
 */
static int sync_resolve_key(sync_t *sync, sync_key_t *key)
{
    paddr_t pa;
    int rc;

    kspinlock_lock(&as_slock);
    rc = cpu_uvaddr_to_paddr((uintptr_t) sync, &pa);
    kspinlock_unlock(&as_slock);
    if (rc != 0)
        return -1;
    *key = (sync_key_t) pa;
    return 0;
}

/* The low 4 key bits are zero (sync_t is 16 B aligned); the spread defeats
 * strides from arrays of mutexes.
 */
static inline unsigned sync_chain_idx(sync_key_t key)
{
    uintptr_t a = key;
    a >>= 4;
    a ^= a >> 9;
    return (unsigned) (a & SYNC_CHAIN_MASK);
}

static inline struct sync_chain *sync_chain_of(sync_key_t key)
{
    return &sync_chains[sync_chain_idx(key)];
}

/* Lock two chains in address order.
 *
 * Returns non-zero when they are the same chain (locked once). The lock_debug
 * allowance makes CONFIG_LOCK_DEBUG reject TURNSTILE same-class nesting
 * anywhere else.
 */
static int sync_lock_two(struct sync_chain *a, struct sync_chain *b)
{
    if (a == b) {
        kspinlock_lock(&a->lock);
        return 1;
    }
    if (a < b) {
        kspinlock_lock(&a->lock);
        lock_debug_allow_turnstile_pair();
        kspinlock_lock(&b->lock);
    } else {
        kspinlock_lock(&b->lock);
        lock_debug_allow_turnstile_pair();
        kspinlock_lock(&a->lock);
    }
    return 0;
}

void rdecl sync_init(void)
{
    kspinlock_init(&sync_pi_slock, LOCK_CLASS_TURNSTILE_OWNER, "sync_pi_slock");
    for (unsigned i = 0; i < SYNC_NCHAINS; i++) {
        kspinlock_init(&sync_chains[i].lock, LOCK_CLASS_TURNSTILE,
                       "sync_chain");
        sync_chains[i].head = NULL;
        sync_chains[i].turnstiles = NULL;
    }
}

/* Turnstile primitives.  Caller holds the owning chain lock unless noted. */

static turnstile_t *sync_turnstile_find_locked(struct sync_chain *c,
                                               sync_key_t key)
{
    for (turnstile_t *ts = c->turnstiles; ts; ts = ts->next) {
        if (ts->key == key)
            return ts;
    }
    return NULL;
}

static void sync_turnstile_remove_locked(struct sync_chain *c, turnstile_t *ts)
{
    turnstile_t **owner = &c->turnstiles;

    while (*owner) {
        if (*owner == ts) {
            *owner = ts->next;
            ts->next = NULL;
            return;
        }
        owner = &(*owner)->next;
    }
}

static void sync_turnstile_insert_locked(struct sync_chain *c,
                                         turnstile_t *ts,
                                         sync_key_t key)
{
    ts->key = key;
    ts->next = c->turnstiles;
    ts->owner = NULL;
    ts->owner_loan = (pril_t) {.type = TYPE_TURNSTILE};
    ts->owner_word = 0;
    ts->owner_tid = -1;
    ts->contenders = 0;
    ts->refs = 0;
    c->turnstiles = ts;
}

static void sync_turnstile_ref_pi_locked(turnstile_t *ts)
{
    if (ts)
        ts->refs++;
}

static void sync_turnstile_ref(turnstile_t *ts)
{
    if (!ts)
        return;
    kspinlock_lock(&sync_pi_slock);
    sync_turnstile_ref_pi_locked(ts);
    kspinlock_unlock(&sync_pi_slock);
}

/* The priority list skips between priority levels. Updating a loan visits at
 * most NUM_PRI levels regardless of how many mutexes an owner holds.
 */
static void sync_pi_loan_set_locked(turnstile_t *ts, unsigned priority)
{
    if (ts->owner_loan.priority == priority)
        return;
    if (ts->owner)
        pril_rem(&ts->owner->owned_turnstiles, &ts->owner_loan);
    ts->owner_loan.priority = (uint8_t) priority;
    if (ts->owner)
        pril_add(&ts->owner->owned_turnstiles, &ts->owner_loan);
}

/* The owner word holds only the low 15 pid bits (bit 31 is the waiting flag),
 * but generation-tagged pids exceed 0x7fff, so compare only those bits or large
 * pids look ownerless and PI/deadlock detection stops. The truncation is
 * ambiguous across pid generations of one slot; that only misplaces a PI boost
 * for a word left in shared memory by a dead owner.
 */
static thread_t *sync_lookup_owner_pin(unsigned long owner_word)
{
    process_t *prp;
    thread_t *thp = NULL;
    pid_t pid;
    int id;
    int tid;

    owner_word &= ~RTMUX_SYNC_WAITING;
    if (owner_word == 0)
        return NULL;

    pid = (pid_t) (owner_word >> RTMUX_SYNC_OWNER_PID_SHIFT);
    tid = (int) (owner_word & 0xffffU) - 1;
    id = SYNC_PINDEX(owner_word);

    rcu_read_lock(&process_rcu);
    rcu_read_lock(&tthread_rcu);
    if (id && (prp = vector_lookup(&process_vector, (unsigned) id)) &&
        (prp->pid & RTMUX_SYNC_OWNER_PID_MASK) == pid) {
        thp = vector_lookup(&prp->threads, (unsigned) tid);
        if (thp && (thp->tid != (uint32_t) tid || tthread_pin(thp) != EOK))
            thp = NULL;
    }
    rcu_read_unlock(&tthread_rcu);
    rcu_read_unlock(&process_rcu);
    return thp;
}

/* Caller holds sync_pi_slock. Refresh owner->pi_loan from its highest owned
 * turnstile waiter, held ceiling floor, and `floor` (a bound, not yet queued
 * waiter).
 *
 * Returns max(base, loans), so recompute is idempotent and never deboosts below
 * a held ceiling or a message being served.
 */
static unsigned sync_pi_target_locked(thread_t *owner, unsigned floor)
{
    unsigned loan = floor;

    const pril_t *highest = owner->owned_turnstiles.data;
    if (highest && loan < highest->priority)
        loan = highest->priority;
    if (owner->held_ceiling_n != 0 && loan < owner->held_ceiling_floor)
        loan = owner->held_ceiling_floor;
    __atomic_store_n(&owner->pi_loan, (uint8_t) loan, __ATOMIC_RELEASE);
    return thread_effective_prio(owner);
}

/* Chain membership is rechecked under the chain lock before using links. */
static inline sync_key_t sync_queued_key(const thread_t *thp)
{
    return atomic_load_explicit(&thp->sync_wait_key, memory_order_relaxed);
}

/* States published after enqueueing under the sync chain lock. */
static bool prio_on_sync_chain(const thread_t *thp)
{
    unsigned state = __atomic_load_n(&thp->state, __ATOMIC_ACQUIRE);

    return state == STATE_MUTEX || state == STATE_CONDVAR || state == STATE_SEM;
}

/* Ordinary adjustments hold sync_pi_slock. A sporadic budget drop while
 * blocking already holds the dispatch lock and cannot take sync_pi_slock.
 * Publish under both so either writer sees the marker for its entire store. A
 * steal can finish while we wait for the old dispatch lock.
 */
void rdecl thread_send_publish(thread_t *thp, channel_t *chp)
{
    for (;;) {
        kspinlock_lock(&sync_pi_slock);
        kdispatch_t *dpp = thp->dpp;
        SCHED_LOCK(dpp);
        bool current = thp->dpp == dpp;
        if (current) {
            if (chp)
                thp->send_loan.type = 0; /* not linked yet */
            thp->publishing_send = chp;
        }
        SCHED_UNLOCK(dpp);
        kspinlock_unlock(&sync_pi_slock);
        if (current)
            return;
    }
}

/* Bring thp->priority to thread_effective_prio(thp); returns if it changed.
 *
 * Input writers (base, loans) store without a common lock and then call this;
 * the read-and-adjust is serialized under sync_pi_slock, so the last caller
 * sees every earlier store. A writer skipping the lock on the unlocked peek
 * stored before it, so the lock holder's re-read after adjusting sees it.
 *
 * adjust_priority's dispatch/channel/sync locks rank above sync_pi_slock; the
 * sync-chain re-sort needs a chain lock, ranked below, so it runs after the
 * unlock and reads the priority under the chain lock.
 */
static bool prio_apply(thread_t *thp,
                       kdispatch_t *dpp,
                       int priority_inherit,
                       struct sync_chain *held)
{
    bool changed = false;

    cpu_smp_mb(); /* order the caller's input store before the peek */
    if (thp->priority == thread_effective_prio(thp))
        return false;

    kspinlock_lock(&sync_pi_slock);
    for (;;) {
        unsigned target = thread_effective_prio(thp);

        if (thp->priority == target)
            break;
        _TRACE_SYS_EMIT_PI_BOOST(thp, thp->priority, target);
        adjust_priority(thp, target, dpp, priority_inherit);
        changed = true;
        cpu_smp_mb();
    }

    /* A PI contender may still be running; copy the immutable key while the PI
     * lock protects the binding.
     */
    sync_key_t key = 0;
    if (changed && thp->blocked_on_turnstile)
        key = thp->blocked_on_turnstile->key;
    else if (changed && prio_on_sync_chain(thp))
        key = sync_queued_key(thp);
    kspinlock_unlock(&sync_pi_slock);

    if (key)
        sync_chain_requeue_waiter_locked(thp, held, key);

    /* A claimed thread may be an endpoint of a msg copier job, whose priority
     * follows its endpoints' (msg_copy_prio_changed takes only a leaf lock).
     */
    if (changed && (__atomic_load_n(&thp->internal_flags, __ATOMIC_ACQUIRE) &
                    RTMUX_ITF_MSG_DELIVERY))
        msg_copy_prio_changed(thp);
    return changed;
}

/* Where a blocked thread's priority is lent next over IPC. */
struct prio_ipc_hop {
    thread_t *srv;    /* REPLY: the server serving cur, pinned */
    uint64_t seen;    /* REPLY: srv->msg_loan while cur was its client */
    channel_t *chp;   /* SEND: the channel cur is queued on */
    unsigned pending; /* SEND: the pending loan on chp */
};

/* Find the IPC hop for cur (on no turnstile); false when there is none.
 *
 * STATE_SEND/REPLY are left only under chp->lock, so with it held and state and
 * blocked_on rechecked, args.ms is the live union member and args.ms.server is
 * NULL or not yet torn down (teardown clears the link before draining RCU; this
 * kcall is an RCU-sched reader). The loan generation is read before the client
 * check: a receive sets the client before bumping it, so the generation is
 * never newer than the client seen. WAIT_PENDING is not waited out; that
 * transition lends to the new server itself.
 */
static bool prio_ipc_hop_find(thread_t *cur, struct prio_ipc_hop *hop)
{
    connect_t *cop;
    channel_t *chp;
    unsigned state = __atomic_load_n(&cur->state, __ATOMIC_ACQUIRE);
    bool found = false;

    hop->srv = NULL;
    hop->chp = NULL;
    if (TYPE_MASK(cur->type) != TYPE_THREAD ||
        (state != STATE_REPLY && state != STATE_SEND) ||
        (cur->internal_flags & RTMUX_ITF_WAIT_PENDING))
        return false;
    cop = __atomic_load_n((connect_t **) &cur->blocked_on, __ATOMIC_ACQUIRE);
    if (!cop || (cop->flags & COF_NETCON) || !(chp = cop->channel))
        return false;

    kspinlock_lock(&chp->lock);
    if (cur->state != state || cur->blocked_on != cop ||
        (cur->internal_flags & RTMUX_ITF_WAIT_PENDING)) {
        /* moved on */
    } else if (state == STATE_SEND) {
        if ((chp->flags & RTMUX_FLG_CHF_FIXED_PRIORITY) == 0) {
            hop->chp = chp;
            hop->pending = channel_pending_loan_locked(chp);
            found = true;
        }
    } else {
        thread_t *srv = cur->args.ms.server;

        if (srv && TYPE_MASK(srv->type) == TYPE_THREAD) {
            /* Acquire: the client check below reads after the word. */
            hop->seen = thread_msg_loan_word(srv);
            if (__atomic_load_n(&srv->client, __ATOMIC_ACQUIRE) == cur &&
                tthread_pin(srv) == EOK) {
                hop->srv = srv;
                found = true;
            }
        }
    }
    kspinlock_unlock(&chp->lock);
    return found;
}

#define CHANNEL_SCAN_BATCH 32

/* Next thread of prp from slot *ip that last received on chid, or NULL at the
 * end. The result outlives vec_slock because the caller's kcall is an RCU-sched
 * reader and thread_destroy waits a grace period. CHANNEL_SCAN_BATCH bounds the
 * interrupts-off window per hold; the caller's raise rechecks the channel.
 */
static thread_t *channel_next_server(process_t *prp, int32_t chid, unsigned *ip)
{
    for (;;) {
        thread_t *thp = NULL;
        bool end = false;

        kspinlock_lock(&prp->vec_slock);
        for (unsigned n = 0; n < CHANNEL_SCAN_BATCH && !thp; ++n) {
            if (*ip >= prp->threads.nentries) {
                end = true;
                break;
            }
            thp = vector_lookup(&prp->threads, (*ip)++);
            if (thp && thread_last_chid(thp) != chid)
                thp = NULL;
        }
        kspinlock_unlock(&prp->vec_slock);
        if (thp || end)
            return thp;
    }
}

void rdecl channel_lend_pending(channel_t *chp, unsigned pending, bool walk)
{
    process_t *prp = chp->process;
    thread_t *thp;
    unsigned i = 0;

    if (!prp)
        return;
    while ((thp = channel_next_server(prp, chp->chid, &i))) {
        unsigned queued;
        bool raised;

        if (thread_pend_prio(thp) >= pending)
            continue;

        inject_loan_match_window(chp);

        /* A receive resets the loan under chp->lock, so raise under it and only
         * as far as the queue still asks. The raise checks the channel in the
         * same word, skipping a thread that moved to another channel.
         */
        kspinlock_lock(&chp->lock);
        queued = channel_pending_loan_locked(chp);
        if (queued > pending)
            queued = pending;
        raised = thread_raise_pend_loan(thp, chp->chid, queued);
        kspinlock_unlock(&chp->lock);
        if (!raised)
            continue;
        if (walk)
            (void) thread_prio_update_dpp(thp, thp->dpp, 1);
        else
            (void) prio_apply(thp, thp->dpp, 1, NULL);
    }
}

static turnstile_t *sync_thread_blocked_ts_ref(thread_t *thp);
static void sync_turnstile_unref_deferred(turnstile_t *ts);
static thread_t *sync_turnstile_owner_pin(turnstile_t *ts);

/* Whether the mutex-only chain a walk from `waiter` read, visited[0] to
 * visited[depth - 1] with the last owned by `waiter`, holds now. Each link,
 * thp->blocked_on_turnstile and ts->owner, is written under sync_pi_slock, so
 * one hold reads them all at a single instant; at most SYNC_PI_MAX_DEPTH steps.
 * The walk's references keep each turnstile, and each turnstile's pin its
 * owner, valid here.
 */
static bool prio_cycle_confirmed(const thread_t *waiter,
                                 turnstile_t *const *visited,
                                 unsigned depth)
{
    const thread_t *thp = waiter;
    bool cycle = true;

    kspinlock_lock(&sync_pi_slock);
    for (unsigned i = 0; i < depth && cycle; i++) {
        cycle = thp && thp->blocked_on_turnstile == visited[i];
        thp = cycle ? visited[i]->owner : NULL;
    }
    cycle = cycle && thp == waiter;
    kspinlock_unlock(&sync_pi_slock);
    return cycle;
}

/* Carry a priority change along the wait-for chain, starting at turnstile `ts`
 * that `waiter` binds to, or at pinned thread `cur` (the caller's reference or
 * pin is consumed). A turnstile boosts its owner and continues from what the
 * owner waits on; a REPLY-blocked thread re-lends its request loan to its
 * server and continues there unless a newer loan replaced it; a SEND-blocked
 * thread raises its channel's servers' pending loan and stops.
 *
 * Steps continue even when nothing changes, so a cycle back to `waiter` is
 * found. No spinlock is held across steps, so each link is read at its own
 * moment and the chain as read may never have existed at once: an owner may
 * release a mutex after its link was read and then block on one `waiter` holds.
 * Only a mutex-only cycle that prio_cycle_confirmed() still sees returns
 * EDEADLK. A revisit, SYNC_PI_MAX_DEPTH turnstiles, an IPC hop back to `waiter`
 * or an unconfirmed cycle stops the walk with EOK, which does not fail the
 * lock: the waiter goes on to take the mutex or queue for it, and a real cycle
 * through IPC ends only when a member's timeout, signal or exit breaks it. Past
 * CONFIG_PRIO_REPLY_DEPTH IPC hops the walk stops and counts
 * prio_reply_depth_overflow.
 */
static int prio_chain_walk(thread_t *waiter, turnstile_t *ts, thread_t *cur)
{
    turnstile_t *visited[SYNC_PI_MAX_DEPTH];
    unsigned floor = waiter ? waiter->priority : 0;
    unsigned depth = 0;
    unsigned hops = 0;
    int result = EOK;

    while (ts || cur) {
        struct prio_ipc_hop hop;
        unsigned prio;
        bool lent;

        if (ts) {
            thread_t *owner;
            bool owns;
            bool stop = depth == SYNC_PI_MAX_DEPTH;

            for (unsigned i = 0; i < depth && !stop; i++)
                stop = visited[i] == ts; /* revisit: not closed at waiter */
            if (stop) {
                sync_turnstile_unref_deferred(ts);
                break;
            }
            visited[depth++] = ts;

            owner = sync_turnstile_owner_pin(ts);
            ts = NULL;
            if (!owner)
                break;
            if (owner == waiter) {
                tthread_unpin(owner);
                if (hops == 0) { /* a chain of mutexes alone */
                    inject_pi_cycle_confirm_window(waiter);
                    if (prio_cycle_confirmed(waiter, visited, depth))
                        result = EDEADLK;
                }
                break;
            }
            if (waiter)
                inject_pi_walk_owner_window(waiter);

            /* Lend only while the turnstile still names owner: one that
             * released it since had its loan recomputed by that release, and
             * would keep a floor lent now.
             */
            kspinlock_lock(&sync_pi_slock);
            owns = visited[depth - 1]->owner == owner;
            if (owns)
                (void) sync_pi_target_locked(owner, floor);
            kspinlock_unlock(&sync_pi_slock);
            if (!owns) {
                tthread_unpin(owner);
                break;
            }
            (void) prio_apply(owner, owner->dpp, 1, NULL);

            ts = sync_thread_blocked_ts_ref(owner);
            if (ts) {
                tthread_unpin(owner);
                continue;
            }
            cur = owner;
        }

        /* cur is pinned and waits on no turnstile: follow its IPC wait. */
        if (!prio_ipc_hop_find(cur, &hop)) {
            tthread_unpin(cur);
            break;
        }
        if (++hops > CONFIG_PRIO_REPLY_DEPTH) {
            (void) atomic_fetch_add_explicit(&prio_reply_depth_overflow, 1,
                                             memory_order_relaxed);
            if (hop.srv)
                tthread_unpin(hop.srv);
            tthread_unpin(cur);
            break;
        }
        if (hop.chp) {
            /* channel_t outlives this kcall's RCU-sched section. */
            channel_lend_pending(hop.chp, hop.pending, false);
            tthread_unpin(cur);
            break;
        }
        if (hop.srv == waiter) {
            tthread_unpin(hop.srv);
            tthread_unpin(cur);
            break;
        }

        /* Re-lend cur's priority as srv's request loan. A failed swap with the
         * same generation lost to another walk for this client: retry with the
         * current priority. A new generation means srv moved on; keep its loan
         * and stop, or `floor` would leak to owners downstream of a server that
         * no longer serves this chain.
         */
        lent = false;
        for (;;) {
            uint64_t now;

            prio = __atomic_load_n(&cur->priority, __ATOMIC_ACQUIRE);
            if (thread_relend_msg(hop.srv, hop.seen, prio)) {
                (void) prio_apply(hop.srv, hop.srv->dpp, 1, NULL);
                lent = true;
                break;
            }
            now = thread_msg_loan_word(hop.srv);
            if (!(hop.seen & MSG_LOAN_REQUEST) ||
                ((now ^ hop.seen) & ~MSG_LOAN_PRIO_MASK))
                break;
            hop.seen = now;
        }
        tthread_unpin(cur);
        cur = NULL;
        if (!lent) {
            tthread_unpin(hop.srv);
            break;
        }

        ts = sync_thread_blocked_ts_ref(hop.srv);
        if (ts) {
            tthread_unpin(hop.srv);
            continue;
        }
        cur = hop.srv;
    }

    for (unsigned i = 0; i < depth; i++) {
        sync_turnstile_unref_deferred(visited[i]);
    }
    return result;
}

/* Follow thp's priority change into its PI turnstile or SEND/REPLY channel. The
 * unlocked peeks only filter; the walk revalidates under its locks.
 */
static void prio_chain_from(thread_t *thp)
{
    turnstile_t *ts = NULL;
    unsigned state;

    if (__atomic_load_n(&thp->blocked_on_turnstile, __ATOMIC_ACQUIRE))
        ts = sync_thread_blocked_ts_ref(thp);
    if (ts) {
        (void) prio_chain_walk(NULL, ts, NULL);
        return;
    }
    state = __atomic_load_n(&thp->state, __ATOMIC_ACQUIRE);
    if ((state == STATE_REPLY || state == STATE_SEND) &&
        tthread_pin(thp) == EOK)
        (void) prio_chain_walk(NULL, NULL, thp);
}

bool rdecl thread_prio_update_dpp(thread_t *thp,
                                  kdispatch_t *dpp,
                                  int priority_inherit)
{
    inject_note_prio_work();
    if (!prio_apply(thp, dpp, priority_inherit, NULL))
        return false;
    prio_chain_from(thp);
    return true;
}

void rdecl thread_prio_settle(thread_t *thp)
{
    inject_note_prio_work();
    (void) prio_apply(thp, thp->dpp, 1, NULL); /* fences first */
}

static void sync_pi_recompute_owner_held(thread_t *owner,
                                         struct sync_chain *held)
{
    if (!owner)
        return;

    kspinlock_lock(&sync_pi_slock);
    (void) sync_pi_target_locked(owner, 0);
    kspinlock_unlock(&sync_pi_slock);

    /* With a chain lock held (condvar wait leg) the owner is the caller or the
     * mutex handoff target, neither IPC-blocked nor on a foreign chain; walking
     * would nest chain locks out of order.
     */
    if (prio_apply(owner, owner->dpp, 1, held) && !held)
        prio_chain_from(owner);
}

static void sync_pi_recompute_owner(thread_t *owner)
{
    sync_pi_recompute_owner_held(owner, NULL);
}

/* After a failed contended lock the contender's floor may sit beyond the owner
 * even if the owner's priority is unchanged, so always re-walk the chain.
 */
static void sync_pi_recompute_chain(thread_t *owner)
{
    if (!owner)
        return;
    kspinlock_lock(&sync_pi_slock);
    (void) sync_pi_target_locked(owner, 0);
    kspinlock_unlock(&sync_pi_slock);
    (void) prio_apply(owner, owner->dpp, 1, NULL);
    prio_chain_from(owner);
}

/* The contending thread holds the chain lock while marking the owner. Exit
 * either finds a mark and waits on this chain, or closes registration first and
 * the contender handles a dead owner itself.
 */
enum { SYNC_OWNER_TRACKED = 1, SYNC_OWNER_CLOSED = 2 };

static bool sync_track_owner(thread_t *thp)
{
    unsigned old = atomic_fetch_or_explicit(
        &thp->sync_owner_flags, SYNC_OWNER_TRACKED, memory_order_acq_rel);
    return !(old & SYNC_OWNER_CLOSED);
}

static void sync_turnstile_set_owner_thread_locked(turnstile_t *ts,
                                                   thread_t *owner,
                                                   unsigned long owner_word,
                                                   int owner_pinned)
{
    thread_t *old_owner;
    int have_owner_pin = owner ? 1 : 0;

    owner_word &= ~RTMUX_SYNC_WAITING;
    if (owner && !owner_pinned && tthread_pin(owner) != EOK) {
        owner = NULL;
        have_owner_pin = 0;
    }

    kspinlock_lock(&sync_pi_slock);
    if (owner && !sync_track_owner(owner)) {
        tthread_unpin(owner);
        owner = NULL;
    }
    old_owner = ts->owner;
    if (old_owner != owner) {
        if (old_owner)
            pril_rem(&old_owner->owned_turnstiles, &ts->owner_loan);
        ts->owner = owner;
        if (owner)
            pril_add(&owner->owned_turnstiles, &ts->owner_loan);
    } else if (owner && have_owner_pin) {
        tthread_unpin(owner);
    }
    ts->owner_word = owner_word;
    ts->owner_tid = (int) (owner_word & 0xffffU) - 1;
    kspinlock_unlock(&sync_pi_slock);

    if (old_owner && old_owner != owner)
        tthread_unpin(old_owner);
}

static void sync_turnstile_record_owner(turnstile_t *ts, unsigned long owner)
{
    thread_t *owner_thp;
    int stale_owner = 0;

    owner &= ~RTMUX_SYNC_WAITING;

    /* Same owner word but the thread pointer was lost: the tid may have been
     * recycled, so leave the turnstile ownerless rather than boost a stranger.
     */
    kspinlock_lock(&sync_pi_slock);
    stale_owner = !ts->owner && ts->owner_word == owner && ts->owner_tid >= 0;
    kspinlock_unlock(&sync_pi_slock);
    if (stale_owner)
        return;

    owner_thp = sync_lookup_owner_pin(owner);
    sync_turnstile_set_owner_thread_locked(ts, owner_thp, owner, 1);
}

static thread_t *sync_turnstile_owner_pin_locked(turnstile_t *ts)
{
    thread_t *owner = ts ? ts->owner : NULL;
    return owner && tthread_pin(owner) == EOK ? owner : NULL;
}

static thread_t *sync_turnstile_owner_pin(turnstile_t *ts)
{
    if (!ts)
        return NULL;
    kspinlock_lock(&sync_pi_slock);
    thread_t *owner = sync_turnstile_owner_pin_locked(ts);
    kspinlock_unlock(&sync_pi_slock);
    return owner;
}

static void sync_turnstile_update_max_locked(struct sync_chain *c,
                                             turnstile_t *ts)
{
    unsigned max_prio = 0;

    for (thread_t *cur = c->head; cur; cur = cur->next.thread) {
        if (sync_queued_key(cur) == ts->key && max_prio < cur->priority)
            max_prio = cur->priority;
    }
    for (thread_t *cur = ts->bound; cur; cur = cur->ts_bound_next) {
        if (max_prio < cur->priority)
            max_prio = cur->priority;
    }

    kspinlock_lock(&sync_pi_slock);
    sync_pi_loan_set_locked(ts, max_prio);
    kspinlock_unlock(&sync_pi_slock);
}

/* Caller holds the chain lock. A PI locker binds, lends with the chain lock
 * dropped, then queues; the bound list keeps its loan counted in that window.
 */
static void sync_turnstile_bind_waiter(turnstile_t *ts, thread_t *thp)
{
    ts->contenders++;
    thp->ts_bound_next = ts->bound;
    ts->bound = thp;
    kspinlock_lock(&sync_pi_slock);
    thp->blocked_on_turnstile = ts;
    if (ts->owner_loan.priority < thp->priority)
        sync_pi_loan_set_locked(ts, thp->priority);
    kspinlock_unlock(&sync_pi_slock);
}

/* Chain lock held. A miss is normal: queued waiters are unbound. */
static void sync_turnstile_bound_remove_locked(turnstile_t *ts, thread_t *thp)
{
    for (thread_t **pp = &ts->bound; *pp; pp = &(*pp)->ts_bound_next) {
        if (*pp == thp) {
            *pp = thp->ts_bound_next;
            thp->ts_bound_next = NULL;
            return;
        }
    }
}

/* Caller holds c->lock, the chain thp is queued on or bound to.
 *
 * thp->blocked_on_turnstile is written only under that chain lock, so a NULL
 * read needs no other lock: non-PI waits never touch the global PI lock. The
 * clear stays under sync_pi_slock so sync_thread_blocked_ts_ref() can read and
 * reference it without the chain lock.
 */
static void sync_turnstile_unbind_waiter_locked(struct sync_chain *c,
                                                thread_t *thp)
{
    turnstile_t *ts = thp->blocked_on_turnstile;

    if (!ts)
        return;

    kspinlock_lock(&sync_pi_slock);
    thp->blocked_on_turnstile = NULL;
    kspinlock_unlock(&sync_pi_slock);

    if (ts->contenders == 0)
        crash();
    ts->contenders--;
    sync_turnstile_bound_remove_locked(ts, thp);
    sync_turnstile_update_max_locked(c, ts);
}

static void sync_turnstile_free_idle_locked(struct sync_chain *c,
                                            turnstile_t *ts)
{
    if (!ts || ts->contenders != 0)
        return;

    kspinlock_lock(&sync_pi_slock);
    if (ts->owner || ts->refs != 0) {
        kspinlock_unlock(&sync_pi_slock);
        return;
    }
    kspinlock_unlock(&sync_pi_slock);

    sync_turnstile_remove_locked(c, ts);
    _sfree(ts, sizeof(*ts));
}

/* Free every idle turnstile on chain c, which the caller holds locked. A PI
 * walk drops its references with no chain lock held (it may run under any
 * lock), so when the walk's is the last one, nothing frees the turnstile then:
 * it stays on its chain, idle, until its mutex is destroyed or locked again.
 * That unref marks the chain (sync_chain_ts_idle), and the next turnstile
 * inserted on a marked chain reclaims such leftovers first, so they last only
 * until the chain's next contended PI lock. One pass, unlinking in place; the
 * chain's turnstile list is what a lookup already walks.
 *
 * The mark is cleared before the walk. An unref the walk misses takes
 * sync_pi_slock after the walk's check of that turnstile, or after the
 * chain-locked check that drops its last contender, so its mark lands after the
 * clear and stays.
 */
static void sync_turnstile_reap_idle_locked(struct sync_chain *c)
{
    turnstile_t **pp = &c->turnstiles;
    turnstile_t *ts;

    __atomic_store_n(&sync_chain_ts_idle[c - sync_chains], false,
                     __ATOMIC_RELAXED);
    while ((ts = *pp)) {
        bool idle = false;

        if (ts->contenders == 0) {
            kspinlock_lock(&sync_pi_slock);
            idle = !ts->owner && ts->refs == 0;
            kspinlock_unlock(&sync_pi_slock);
        }
        if (!idle) {
            pp = &ts->next;
            continue;
        }
        *pp = ts->next;
        ts->next = NULL;
        _sfree(ts, sizeof(*ts));
    }
}

/* Drop a PI walk's reference. Reclaim of a turnstile left idle by it needs the
 * chain lock, which this may not take: the last reference marks the chain for
 * sync_turnstile_reap_idle_locked to do it later. The reference keeps ts, and
 * so its key, on that chain.
 */
static void sync_turnstile_unref_deferred(turnstile_t *ts)
{
    if (!ts)
        return;

    kspinlock_lock(&sync_pi_slock);
    if (ts->refs == 0)
        crash();
    if (--ts->refs == 0)
        __atomic_store_n(&sync_chain_ts_idle[sync_chain_idx(ts->key)], true,
                         __ATOMIC_RELAXED);
    kspinlock_unlock(&sync_pi_slock);
}

static turnstile_t *sync_thread_blocked_ts_ref(thread_t *thp)
{
    turnstile_t *ts;

    kspinlock_lock(&sync_pi_slock);
    ts = thp->blocked_on_turnstile;
    sync_turnstile_ref_pi_locked(ts);
    kspinlock_unlock(&sync_pi_slock);
    return ts;
}

static int sync_pi_propagate(thread_t *waiter, turnstile_t *start_ts)
{
    sync_turnstile_ref(start_ts);
    return prio_chain_walk(waiter, start_ts, NULL);
}

#ifdef CONFIG_DEBUG_INJECT
/* Debug builds: crash if thp, leaving a sync wait state or being freed, is
 * still linked on a chain (its next/prev links would be reused under it).
 */
void sync_chains_assert_not_queued(const thread_t *thp, const char *what)
{
    for (unsigned i = 0; i < SYNC_NCHAINS; i++) {
        struct sync_chain *c = &sync_chains[i];
        unsigned steps = 0;

        /* No chain lock: callers may hold one; thp cannot be enqueued now. */
        for (thread_t *cur = c->head; cur && steps < 4096;
             cur = cur->next.thread, steps++) {
            /* A wake clears prev; a non-NULL prev marks a real leak. */
            if (cur != thp || !thp->prev.thread)
                continue;
            kprintf(
                "sync chain %u still holds thread %p (%s): tid %d state %u "
                "wait_key %#lx prev %p next %p ra %p\n",
                i, (const void *) thp, what, thp->tid, (unsigned) thp->state,
                (unsigned long) thp->sync_wait_key, (void *) thp->prev.thread,
                (void *) thp->next.thread, __builtin_return_address(0));
            thr_trace_dump(thp);
            crash();
        }
    }
}

/* A thread readied out of a sync wait state must already be off its chain. */
void sync_chains_assert_readied(const thread_t *thp)
{
    if (thp->state == STATE_MUTEX || thp->state == STATE_CONDVAR ||
        thp->state == STATE_SEM)
        sync_chains_assert_not_queued(thp, "readied");
}

#endif

/* Wait queues on thread_t next/prev; all callers hold the chain lock. */

static void sync_enqueue(struct sync_chain *c, sync_key_t key, thread_t *thp)
{
    thread_t *cur = c->head;
    thread_t **insertp = &c->head;

    thp->blocked_on = NULL;
    IPC_BLK(thp);

    /* Insert before the first lower-priority waiter of the same key (FIFO among
     * equals); other keys sharing the chain are skipped by wakers.
     *
     * Safety net for a double enqueue, which would splice the chain into a
     * cycle that every walk then spins on: drop an existing copy of thp during
     * this walk. prev.thread is no membership flag; it aliases pril pointers
     * via PRIL_ENTRY_FIELDS.
     */
    while (cur) {
        if (cur == thp) {
            thread_t *nxt = (thp->next.thread == thp) ? NULL : thp->next.thread;
            *insertp = nxt;
            if (nxt)
                nxt->prev.thread = insertp;
            thp->next.thread = NULL;
            thp->prev.thread = NULL;
            cur = nxt;
            continue;
        }
        if (cur->next.thread == cur) /* bound a pre-existing 1-node self-loop */
            break;
        if (sync_queued_key(cur) == key && cur->priority < thp->priority)
            break;
        insertp = &cur->next.thread;
        cur = cur->next.thread;
    }

    thp->prev.thread = insertp;
    thp->next.thread = cur;
    if (cur)
        cur->prev.thread = &thp->next.thread;
    *insertp = thp;
    atomic_store_explicit(&thp->sync_wait_key, key, memory_order_release);
}

static void sync_unlink_waiter_only(thread_t *thp)
{
    if (!thp->prev.thread)
        return;
    *(thp->prev.thread) = thp->next.thread;
    if (thp->next.thread)
        thp->next.thread->prev.thread = thp->prev.thread;
    thp->next.thread = NULL;
    thp->prev.thread = NULL;
}

static void sync_chain_requeue_waiter_locked(thread_t *thp,
                                             struct sync_chain *held,
                                             sync_key_t key)
{
    struct sync_chain *c;
    turnstile_t *ts;

    if (!key)
        return;

    c = sync_chain_of(key);
    if (held != c)
        kspinlock_lock(&c->lock);

    /* Only enqueue and dequeue publish this key, under its chain lock. */
    if (sync_queued_key(thp) == key) {
        sync_unlink_waiter_only(thp);
        sync_enqueue(c, key, thp);
    }
    kspinlock_lock(&sync_pi_slock);
    ts = thp->blocked_on_turnstile;
    if (ts && ts->key != key)
        ts = NULL;
    kspinlock_unlock(&sync_pi_slock);
    if (ts)
        sync_turnstile_update_max_locked(c, ts);
    if (held != c)
        kspinlock_unlock(&c->lock);
}

static void sync_dequeue(struct sync_chain *c, thread_t *thp)
{
    if (!thp->prev.thread)
        return;
    sync_unlink_waiter_only(thp);
    atomic_store_explicit(&thp->sync_wait_key, 0, memory_order_release);
    sync_turnstile_unbind_waiter_locked(c, thp);
}

static int sync_has_waiter(struct sync_chain *c, sync_key_t key)
{
    for (thread_t *cur = c->head; cur; cur = cur->next.thread) {
        if (sync_queued_key(cur) == key)
            return 1;
    }
    return 0;
}

/* The WAITING bit owed to the mutex word at key: set when a thread other than
 * `except` (a queued waiter about to leave) waits. A PI waiter counts from its
 * bind, not its queueing, or a word rewritten between the two would strand it.
 * ts is the mutex's turnstile, NULL for a non-PI mutex.
 */
static unsigned long mutex_waiting_bit_locked(struct sync_chain *c,
                                              sync_key_t key,
                                              const turnstile_t *ts,
                                              const thread_t *except)
{
    if (ts)
        return ts->contenders > (except ? 1U : 0U) ? RTMUX_SYNC_WAITING : 0;
    for (thread_t *cur = c->head; cur; cur = cur->next.thread) {
        if (cur != except && sync_queued_key(cur) == key)
            return RTMUX_SYNC_WAITING;
    }
    return 0;
}

static thread_t *sync_dequeue_head(struct sync_chain *c, sync_key_t key)
{
    thread_t *best = NULL;

    for (thread_t *thp = c->head; thp; thp = thp->next.thread) {
        if (sync_queued_key(thp) == key &&
            (!best || best->priority < thp->priority)) {
            best = thp;
        }
    }
    if (best)
        sync_dequeue(c, best);
    return best;
}

/* Claim the wait under its chain lock; a zero key means a waker owns the
 * transition to READY. A re-wait on the same object has the same key, so a
 * caller naming one wait passes its wake count (force_ready_wait), checked
 * under the chain lock (wakers dequeue before ready() counts). NULL claims any.
 */
bool rdecl sync_chain_force_ready(thread_t *thp, const uint32_t *wake_seq)
{
    sync_key_t key =
        atomic_load_explicit(&thp->sync_wait_key, memory_order_acquire);
    struct sync_chain *c;
    turnstile_t *ts;
    thread_t *owner;

    if (!key)
        return false;

    c = sync_chain_of(key);
    kspinlock_lock(&c->lock);
    if (!prio_on_sync_chain(thp) || sync_queued_key(thp) != key ||
        (wake_seq && thread_wake_seq(thp) != *wake_seq)) {
        kspinlock_unlock(&c->lock);
        return false;
    }

    /* Stable under the chain lock (sync_turnstile_unbind_waiter_locked). */
    ts = thp->blocked_on_turnstile;
    owner = ts ? sync_turnstile_owner_pin(ts) : NULL;
    sync_dequeue(c, thp);
    if (ts && thp->state == STATE_MUTEX && !sync_has_waiter(c, key))
        sync_turnstile_free_idle_locked(c, ts);
    kspinlock_unlock(&c->lock);
    if (owner) {
        sync_pi_recompute_owner(owner);
        tthread_unpin(owner);
    }
    return true;
}

/* A straddling sync_t has two mappings and no single physical alias. */
static inline bool sync_straddles_page(uintptr_t va)
{
    return (va & (__PAGESIZE - 1)) > __PAGESIZE - sizeof(sync_t);
}

bool sync_word_fault(uintptr_t pc)
{
    extern const int32_t sync_word_begin[], sync_word_end[];

    for (const int32_t *p = sync_word_begin; p < sync_word_end; p++) {
        if ((uintptr_t) p + (uintptr_t) (intptr_t) *p == pc)
            return true;
    }
    return false;
}

/* For the paths of a dead owner: one copy, out of the way. */
static __attribute__((noinline, cold)) unsigned long
sync_word_cas_cold(sync_t *sync, unsigned long old, unsigned long new)
{
    return sync_word_cas(&sync->owner, old, new);
}

/* Validate the user pointer and fault in the sync_t; returns 0 or an errno. The
 * words may still be unmapped at any time after: use sync-word.h from here on.
 */
int sync_probe(thread_t *act, sync_t *sync)
{
    /* A misaligned amoor.w traps unrecoverably in S-mode, and the mutex paths
     * use lr.d/sc.d on whole longs, so require sync_t alignment.
     */
    if (!sync || ((uintptr_t) sync & (_Alignof(sync_t) - 1)) ||
        !WITHIN_BOUNDARY((uintptr_t) sync, (uintptr_t) (sync + 1),
                         act->process->boundary_addr)) {
        return EFAULT;
    }
    /* SMP-safe, fault-safe touch: OR-ing 0 probes without changing the word. */
    if (xfer_atomic_or_user((volatile unsigned *) &sync->count, 0))
        return EFAULT;

    /* Unless it straddles a page, owner shares count's page and rights. */
    if (sync_straddles_page((uintptr_t) sync) &&
        xfer_atomic_or_user((volatile unsigned *) &sync->owner, 0))
        return EFAULT;
    return 0;
}

/* MUTEX */

/* mutex_try_acquire() results: positive means owned; negative maps through
 * mutex_try_errno().
 */
#define MUTEX_TAKEN 1          /* acquired */
#define MUTEX_TAKEN_DEAD 2     /* acquired a robust mutex whose owner died */
#define MUTEX_RECURSED 3       /* re-acquired by its owner, depth counted */
#define MUTEX_BUSY 0           /* owned by another thread */
#define MUTEX_DESTROYED (-1)   /* EINVAL */
#define MUTEX_RELOCK (-2)      /* EDEADLK: non-recursive re-lock */
#define MUTEX_SATURATED (-4)   /* recursive depth limit reached */
#define MUTEX_UNRECOVERED (-3) /* ENOTRECOVERABLE */
#define MUTEX_GONE (-5)        /* EFAULT: unmapped since the probe */

static int mutex_try_errno(int rc)
{
    switch (rc) {
    case MUTEX_SATURATED:
        return EAGAIN;
    case MUTEX_RELOCK:
        return EDEADLK;
    case MUTEX_UNRECOVERED:
        return ENOTRECOVERABLE;
    case MUTEX_GONE:
        return EFAULT;
    default:
        return EINVAL;
    }
}

/* A count that is gone reads as robust: a record too many is harmless, while a
 * robust mutex taken without one would not be marked when its owner dies.
 */
static int mutex_robust(const sync_t *sync)
{
    return (sync_word_load(&sync->count, RTMUX_SYNC_ROBUST) &
            RTMUX_SYNC_ROBUST) != 0;
}

/* Which of the two a mutex_robust that held means, for the errno. */
static __attribute__((noinline, cold)) bool mutex_count_gone(const sync_t *sync)
{
    return sync_word_load(&sync->count, SYNC_WORD_GONE) == SYNC_WORD_GONE;
}

/* A relock: owner is the caller's id read from the word. Only the holder, here
 * inside this call, moves the id bits; another thread's store is a program bug
 * whose effect stays in its own word, since a relock files no robust record.
 * The depth is one compare-and-swap from a single read of count, so the checks
 * and the increment see the same value; a count changed in between is EAGAIN
 * and left as it is, never a lost update.
 */
static inline int mutex_try_relock(sync_t *sync)
{
    unsigned long count = sync_word_load(&sync->count, SYNC_WORD_GONE);

    if ((count & RTMUX_SYNC_NONRECURSIVE) != 0)
        return count == SYNC_WORD_GONE ? MUTEX_GONE : MUTEX_RELOCK;
    unsigned long depth_mask = rtmux_sync_depth_mask((long) count);
    if ((count & depth_mask) == depth_mask)
        return MUTEX_SATURATED;
    unsigned long found = sync_word_cas(&sync->count, count, count + 1);
    if (found != count) /* EAGAIN if changed, as for a full depth */
        return found == SYNC_WORD_GONE ? MUTEX_GONE : MUTEX_SATURATED;
    return MUTEX_RECURSED;
}

static int mutex_try_acquire(thread_t *act, sync_t *sync)
{
    unsigned long want = SYNC_OWNER(act);
    unsigned long owner = sync_word_load(&sync->owner, SYNC_WORD_GONE);

    if (owner == RTMUX_SYNC_INITIALIZER || owner == RTMUX_SYNC_MUTEX_FREE) {
        if (sync_word_cas(&sync->owner, owner, want) == owner) {
            return MUTEX_TAKEN;
        }
        return MUTEX_BUSY; /* race lost, fall through to slow path */
    }

    /* DEAD (take with EOWNERDEAD) exists only on robust mutexes; on any other
     * it reads as an owner. See ROBUST MUTEXES below.
     */
    if (owner == RTMUX_SYNC_NOTRECOVERABLE)
        return MUTEX_UNRECOVERED;
    if (owner == RTMUX_SYNC_DEAD && mutex_robust(sync))
        return sync_word_cas_cold(sync, owner, want) == owner ? MUTEX_TAKEN_DEAD
                                                              : MUTEX_BUSY;
    /* Owner non-zero: check for non-mutex types */
    if (owner == RTMUX_SYNC_DESTROYED)
        return MUTEX_DESTROYED;
    if (owner == SYNC_WORD_GONE)
        return MUTEX_GONE;
    if ((owner & ~RTMUX_SYNC_WAITING) == want)
        return mutex_try_relock(sync);
    return MUTEX_BUSY;
}

/* A dead owner's depth is gone and the state it protected is suspect: drop the
 * depth and flag the mutex inconsistent, until pthread_mutex_consistent.
 */
static void mutex_mark_inconsistent(sync_t *sync)
{
    unsigned long count = sync_word_load(&sync->count, 0);

    sync_word_store(&sync->count,
                    (count & ~rtmux_sync_depth_mask((long) count)) |
                        RTMUX_SYNC_INCONSISTENT);
}

/* Leave an inconsistent mutex for the next locker to take with EOWNERDEAD. */
static void mutex_set_dead(sync_t *sync)
{
    mutex_mark_inconsistent(sync);
    sync_word_store(&sync->owner, RTMUX_SYNC_DEAD);
}

static int mutex_pi_enabled(sync_t *sync)
{
    return (sync_word_load(&sync->count, 0) & RTMUX_SYNC_PRIOINHERIT) != 0;
}

/* The ceiling bits are disjoint from the depth, so they read the same at any
 * depth with no window against libc's user-space depth adjust.
 */
static unsigned mutex_prio_ceiling(sync_t *sync)
{
    unsigned long count = sync_word_load(&sync->count, 0);

    if ((count & RTMUX_SYNC_PRIOCEILING) == 0)
        return 0;
    return (unsigned) ((count & RTMUX_SYNC_CEIL_MASK) >> RTMUX_SYNC_CEIL_SHIFT);
}

static int mutex_prio_ceiling_check(thread_t *act, sync_t *sync)
{
    unsigned ceiling = mutex_prio_ceiling(sync);

    if (ceiling != 0 && act->real_priority > ceiling)
        return EINVAL;
    return EOK;
}

/* Caller must NOT hold sync_pi_slock. Past HELD_CEILING_MAX entries saturation
 * latches and only the running max is kept until the set drains.
 */
static void sync_ceiling_push(thread_t *t, unsigned ceiling)
{
    kspinlock_lock(&sync_pi_slock);
    if (!t->held_ceiling_saturated && t->held_ceiling_n < HELD_CEILING_MAX)
        t->held_ceilings[t->held_ceiling_n] = (uint8_t) ceiling;
    else
        t->held_ceiling_saturated = true;
    t->held_ceiling_n++;
    if (t->held_ceiling_floor < ceiling)
        t->held_ceiling_floor = (uint8_t) ceiling;
    kspinlock_unlock(&sync_pi_slock);
}

/* Drop one held ceiling and recompute the floor from what remains, so an
 * out-of-order release lowers the boost. Caller must NOT hold sync_pi_slock.
 * While saturated the floor is held until the count drains.
 */
static void sync_ceiling_pop(thread_t *t, unsigned ceiling)
{
    kspinlock_lock(&sync_pi_slock);
    if (t->held_ceiling_n == 0) {
        kspinlock_unlock(&sync_pi_slock);
        return;
    }

    if (t->held_ceiling_saturated) {
        if (--t->held_ceiling_n == 0) {
            t->held_ceiling_saturated = false;
            t->held_ceiling_floor = 0;
        }
        kspinlock_unlock(&sync_pi_slock);
        return;
    }

    unsigned n = t->held_ceiling_n;
    bool found = false;
    for (unsigned i = 0; i < n; i++) {
        if (t->held_ceilings[i] == ceiling) {
            t->held_ceilings[i] = t->held_ceilings[n - 1];
            found = true;
            break;
        }
    }
    t->held_ceiling_n = --n;

    /* Not found: user space changed a held mutex's ceiling (setprioceiling)
     * between push and pop. Never under-protect: keep the floor and latch
     * saturation until the set drains.
     */
    if (!found) {
        if (n == 0) {
            t->held_ceiling_saturated = false;
            t->held_ceiling_floor = 0;
        } else {
            t->held_ceiling_saturated = true;
        }
        kspinlock_unlock(&sync_pi_slock);
        return;
    }

    unsigned floor = 0;
    for (unsigned i = 0; i < n; i++) {
        if (t->held_ceilings[i] > floor)
            floor = t->held_ceilings[i];
    }
    t->held_ceiling_floor = (uint8_t) floor;
    kspinlock_unlock(&sync_pi_slock);
}

/* Ceiling boost/unboost go through the held set and the recompute, so they
 * compose with PI and other held ceilings instead of clobbering them.
 */
static void mutex_prio_ceiling_boost(thread_t *act, sync_t *sync)
{
    unsigned ceiling = mutex_prio_ceiling(sync);

    if (ceiling == 0)
        return;
    sync_ceiling_push(act, ceiling);
    sync_pi_recompute_owner(act);
}

static void mutex_prio_ceiling_unboost(thread_t *act, sync_t *sync)
{
    unsigned ceiling = mutex_prio_ceiling(sync);

    if (ceiling == 0)
        return;
    sync_ceiling_pop(act, ceiling);
    sync_pi_recompute_owner(act);
}

/* ROBUST MUTEXES
 *
 * Robust mutexes skip the user-space fast path, so every acquire and final
 * release runs here and the holder keeps a robust_hold per mutex. On the
 * holder's death robust_owner_died() hands each to its highest-priority waiter
 * (EOWNERDEAD, mutex held), or with no waiter stores RTMUX_SYNC_DEAD for the
 * next locker. Either way the depth drops and RTMUX_SYNC_INCONSISTENT is set
 * until pthread_mutex_consistent(); a release still finding it stores
 * NOTRECOVERABLE and fails all waiters and later lockers.
 *
 * Teardown runs outside the dead thread's address space, so the word is reached
 * through the direct map at its physical key, trusted only while a live mapping
 * still leads there (the new owner's args.mu.mutex, else rec->uva), checked and
 * stored under as_slock. Otherwise the mutex is left as is, and the next locker
 * finds its owner dead (mutex_try_acquire_locked). ROBUST_HELD_MAX bounds the
 * holds per thread; one more lock is EAGAIN.
 */
#define ROBUST_HELD_MAX 64u

struct robust_hold {
    struct robust_hold *next;
    sync_key_t key; /* the mutex's physical address */
    sync_t *uva;    /* the holder's virtual address of it */
};

static turnstile_t *sync_ts_alloc(thread_t *act)
{
#ifdef CONFIG_DEBUG_INJECT
    if (inject_should_fail_turnstile(act->process))
        return NULL;
#endif
    return _scalloc(sizeof(turnstile_t));
}

/* The thread's zeroed spare turnstile (see ts_spare in objects.h), or a new
 * one; NULL when out of memory.
 */
static turnstile_t *sync_ts_take(thread_t *act)
{
    turnstile_t *ts = act->ts_spare;

    if (ts) {
        act->ts_spare = NULL;
        return ts;
    }
    return sync_ts_alloc(act);
}

/* Return a never-queued turnstile to the spare slot, or free it. */
static void sync_ts_put(thread_t *act, turnstile_t *ts)
{
    if (!ts)
        return;
    if (!act->ts_spare)
        act->ts_spare = ts;
    else
        _sfree(ts, sizeof(*ts));
}

/* The caller has checked act is below ROBUST_HELD_MAX. */
static int robust_rec_get(thread_t *act,
                          sync_t *sync,
                          struct robust_hold **recp)
{
    struct robust_hold *rec = act->robust_spare;
    sync_key_t key;

    if (sync_resolve_key(sync, &key) != 0)
        return EFAULT;
    if (rec)
        act->robust_spare = NULL;
    else if (!(rec = _scalloc(sizeof(*rec))))
        return EAGAIN;
    rec->key = key;
    *recp = rec;
    return EOK;
}

/* Stash rec in act's spare slot (only act touches it, so no lock); returns rec
 * for the caller to free outside any chain lock if the slot is taken.
 */
static struct robust_hold *robust_rec_stash(thread_t *act,
                                            struct robust_hold *rec)
{
    if (!rec || act->robust_spare)
        return rec;
    act->robust_spare = rec;
    return NULL;
}

static void robust_rec_put(thread_t *act, struct robust_hold *rec)
{
    rec = robust_rec_stash(act, rec);
    if (rec)
        _sfree(rec, sizeof(*rec));
}

/* File rec on thp's list; fails if thp is being destroyed (its list is closed).
 * A hand-off files first under the mutex's chain lock, which the dying thread's
 * robust_hand_on also takes, so it sees the final state.
 */
static bool robust_attach(thread_t *thp, struct robust_hold *rec, sync_t *uva)
{
    bool ok;

    kspinlock_lock(&sync_pi_slock);
    ok = sync_track_owner(thp);
    if (ok) {
        rec->uva = uva;
        rec->next = thp->robust_held;
        thp->robust_held = rec;
        thp->robust_nheld++;
    }
    kspinlock_unlock(&sync_pi_slock);
    return ok;
}

/* Take thp's record for key off its list, or NULL. */
static struct robust_hold *robust_detach(thread_t *thp, sync_key_t key)
{
    struct robust_hold **pp;
    struct robust_hold *rec = NULL;

    kspinlock_lock(&sync_pi_slock);
    for (pp = &thp->robust_held; *pp; pp = &(*pp)->next) {
        if ((*pp)->key == key) {
            rec = *pp;
            *pp = rec->next;
            thp->robust_nheld--;
            break;
        }
    }
    kspinlock_unlock(&sync_pi_slock);
    return rec;
}

/* A release that found the owner word gone released nothing: act still holds
 * the mutex, and needs its record to release it through another mapping.
 */
static __attribute__((noinline, cold)) void robust_release_undo(
    thread_t *act,
    struct robust_hold *rec)
{
    if (rec && !robust_attach(act, rec, rec->uva))
        robust_rec_put(act, rec);
}

/* Only the recorded holder may release (else EPERM). *unrecoverable means it is
 * still inconsistent, so the release fails it instead; *recp is then gone.
 */
static int robust_release_begin(thread_t *act,
                                sync_t *sync,
                                sync_key_t key,
                                struct robust_hold **recp,
                                bool *unrecoverable)
{
    if (sync_word_load(&sync->owner, SYNC_WORD_GONE) == SYNC_WORD_GONE)
        return EFAULT;
    *recp = robust_detach(act, key);
    if (!*recp)
        return mutex_count_gone(sync) ? EFAULT : EPERM;
    *unrecoverable =
        (sync_word_load(&sync->count, 0) & RTMUX_SYNC_INCONSISTENT) != 0;
    if (*unrecoverable) {
        robust_rec_put(act, *recp);
        *recp = NULL;
    }
    return EOK;
}

static void mutex_clear_count(sync_t *sync)
{
    unsigned long count = sync_word_load(&sync->count, 0);

    sync_word_store(&sync->count,
                    count & ~(rtmux_sync_depth_mask((long) count) |
                              RTMUX_SYNC_INCONSISTENT));
}

static void mutex_store_unrecoverable(sync_t *sync)
{
    mutex_clear_count(sync);
    sync_word_store(&sync->owner, RTMUX_SYNC_NOTRECOVERABLE);
}

/* c->lock held; the word is NOTRECOVERABLE: the queue only drains. */
static void mutex_fail_waiters_locked(struct sync_chain *c, sync_key_t key)
{
    thread_t *thp;

    while ((thp = sync_dequeue_head(c, key))) {
        kcall_err(thp, ENOTRECOVERABLE);
        ready(thp);
    }
}

static void mutex_fail_all_locked(struct sync_chain *c, sync_key_t key)
{
    turnstile_t *ts;

    mutex_fail_waiters_locked(c, key);
    ts = sync_turnstile_find_locked(c, key);
    if (ts) {
        sync_turnstile_set_owner_thread_locked(ts, NULL, 0, 0);
        sync_turnstile_free_idle_locked(c, ts);
    }
}

static void mutex_make_unrecoverable(thread_t *act,
                                     sync_t *sync,
                                     sync_key_t key)
{
    struct sync_chain *c = sync_chain_of(key);
    unsigned long count = sync_word_load(&sync->count, 0);
    thread_t *old_owner;

    kspinlock_lock(&c->lock);
    old_owner = sync_turnstile_owner_pin(sync_turnstile_find_locked(c, key));
    mutex_store_unrecoverable(sync);
    mutex_fail_all_locked(c, key);
    kspinlock_unlock(&c->lock);
    sync_pi_recompute_owner(old_owner);
    if (old_owner)
        tthread_unpin(old_owner);
    if (count & RTMUX_SYNC_PRIOCEILING)
        mutex_prio_ceiling_unboost(act, sync);
}

/* Caller holds c->lock. Hand the mutex to the first waiter that can own it
 * (dying ones stay queued for their teardown); NULL means free it instead.
 */
static thread_t *robust_pick_owner(struct sync_chain *c,
                                   sync_key_t key,
                                   struct robust_hold *rec)
{
    for (thread_t *thp = c->head; thp; thp = thp->next.thread) {
        if (sync_queued_key(thp) != key)
            continue;
        if (robust_attach(thp, rec, thp->args.mu.mutex)) {
            sync_dequeue(c, thp);
            return thp;
        }
    }
    return NULL;
}

/* Caller holds as_slock. Kernel alias of prp's sync_t at uva if the mapping is
 * writable and still leads to key, else NULL. An entry whose write access a
 * page refresh holds counts as writable: the store the caller makes through the
 * alias, recorded under the same hold (robust_word_stored), breaks the refresh,
 * which then merges nothing (page-refresh.h), so nothing waits for it.
 */
static sync_t *robust_word_locked(process_t *prp, sync_t *uva, sync_key_t key)
{
    uintptr_t va = (uintptr_t) uva;
    paddr_t pa;

    if (!prp || !uva || sync_straddles_page(va))
        return NULL;
    if ((!(vm_ops->vaddrinfo(prp->pid, prp, va, &pa, NULL, VI_NORMAL) &
           PROT_WRITE) &&
         !mm_refresh_holds(prp, va)) ||
        (sync_key_t) pa != key)
        return NULL;
    return (sync_t *) CPU_P2V(pa);
}

/* As robust_word_locked, if still a robust mutex owned by dead_word: the record
 * can outlive pthread_mutex_destroy, after which the page may hold anything.
 */
static sync_t *robust_word_if_dead(process_t *prp,
                                   sync_t *uva,
                                   sync_key_t key,
                                   unsigned long dead_word)
{
    sync_t *ks = robust_word_locked(prp, uva, key);

    if (ks && mutex_robust(ks) &&
        (ks->owner & RTMUX_SYNC_OWNER_MASK) == dead_word)
        return ks;
    return NULL;
}

/* Caller holds as_slock. Account a direct-map store to a tracked shared file
 * page as a store through the mapping would have been: its PTE_D, and the write
 * access back if a page refresh holds it (mm_range_stored).
 */
static void robust_word_stored(process_t *prp, sync_t *uva, sync_t *ks)
{
    mm_range_stored(prp, uva, ks, sizeof(sync_t));
}

/* Hand on one robust mutex of a dead holder (ROBUST MUTEXES).
 *
 * Returns rec if no longer needed, NULL if it went to the new owner.
 */
static struct robust_hold *robust_hand_on(thread_t *dead,
                                          struct robust_hold *rec)
{
    sync_key_t key = rec->key;
    struct sync_chain *c = sync_chain_of(key);
    unsigned long dead_word = SYNC_OWNER(dead);
    sync_t *dead_uva = rec->uva;
    unsigned ceiling = 0;
    thread_t *head = NULL;
    turnstile_t *ts;
    sync_t *ks = NULL;

    kspinlock_lock(&c->lock);
    ts = sync_turnstile_find_locked(c, key);

    /* The record is filed before the word changes, so the new owner's own death
     * cannot find the word without it.
     */
    for (thread_t *cand = c->head; cand && !head; cand = cand->next.thread) {
        if (sync_queued_key(cand) != key ||
            !robust_attach(cand, rec, cand->args.mu.mutex))
            continue;

        kspinlock_lock(&as_slock);
        ks = robust_word_if_dead(cand->process, cand->args.mu.mutex, key,
                                 dead_word);
        if (ks) {
            ceiling = mutex_prio_ceiling(ks);
            mutex_mark_inconsistent(ks);
            sync_word_store(
                &ks->owner,
                SYNC_OWNER(cand) | mutex_waiting_bit_locked(c, key, ts, cand));
            robust_word_stored(cand->process, cand->args.mu.mutex, ks);
            head = cand;
        }
        kspinlock_unlock(&as_slock);
        if (!head) {
            /* Not the dead thread's mutex after all: take the record back. */
            rec = robust_detach(cand, key);
            break;
        }
    }

    /* No live waiter: leave it DEAD for the next locker. */
    if (!head && !ks && rec) {
        kspinlock_lock(&as_slock);
        ks = robust_word_if_dead(dead->process, dead_uva, key, dead_word);
        if (ks) {
            mutex_set_dead(ks);
            robust_word_stored(dead->process, dead_uva, ks);
        }
        kspinlock_unlock(&as_slock);
    }

    if (!ks || !head) {
        /* Free an idle PI turnstile (else sync_thread_cleanup clears it). */
        if (ks && ts) {
            sync_turnstile_set_owner_thread_locked(ts, NULL, 0, 0);
            sync_turnstile_free_idle_locked(c, ts);
        }
        kspinlock_unlock(&c->lock);
        return rec;
    }

    /* The new owner takes the turnstile and its loan, as an unlock would. */
    sync_dequeue(c, head);
    if (ts)
        sync_turnstile_set_owner_thread_locked(ts, head, SYNC_OWNER(head), 0);
    kspinlock_unlock(&c->lock);

    if (ceiling)
        sync_ceiling_push(head, ceiling);
    sync_pi_recompute_owner(head);
    kcall_err(head, EOWNERDEAD);
    ready(head);
    return NULL;
}

/* Hand on every robust mutex of a thread being destroyed. */
static void robust_owner_died(thread_t *thp)
{
    struct robust_hold *rec;
    struct robust_hold *next;

    /* Registration is closed; the lock orders any earlier attach. */
    kspinlock_lock(&sync_pi_slock);
    rec = thp->robust_held;
    thp->robust_held = NULL;
    kspinlock_unlock(&sync_pi_slock);

    for (; rec; rec = next) {
        next = rec->next;
        rec = robust_hand_on(thp, rec);
        if (rec)
            _sfree(rec, sizeof(*rec));
    }
}

/* OWNER DEATH
 *
 * A non-robust mutex has no holder record, so a dead owner would strand its
 * waiters. Two checks under the chain lock, against a thread stamped STATE_DEAD
 * before sync_thread_cleanup, close that: exit closes registration and scans
 * waiters if any owner state was registered; a locker publishes WAITING, then
 * registers the owner, treating a closed thread as dead. Whichever runs second
 * sees the other, and the mutex becomes NOTRECOVERABLE. Shared mutexes are
 * reached through the waiter's mapping; robust ones are left to their hand-off.
 *
 * Limits: an owner dying between its user-space release and the kernel hand-off
 * leaves only the waiting bit, unseen; a truncated owner id reused by a live
 * thread reads as alive.
 */

/* Special words (INITIALIZER, DESTROYED, type tags, DEAD, NOTRECOVERABLE) have
 * 0xffffff in bits 8..31: no owner, no waiting bit.
 */
static bool mutex_word_special(unsigned long word)
{
    return (word >> 8) == (RTMUX_SYNC_DEAD >> 8);
}

/* Caller holds the chain lock. Clear WAITING when no waiter (queued or bound)
 * remains; returns whether none does. Cleared atomically in place so a
 * concurrent user-space owner change survives; special words are left alone.
 */
static bool mutex_waiting_withdraw_locked(struct sync_chain *c,
                                          sync_key_t key,
                                          const turnstile_t *ts,
                                          sync_t *sync)
{
    if (mutex_waiting_bit_locked(c, key, ts, NULL))
        return false;
    if (!mutex_word_special(sync_word_load(&sync->owner, SYNC_WORD_GONE)))
        sync_word_clear(&sync->owner, RTMUX_SYNC_WAITING);
    return true;
}

/* Caller holds the chain lock. Whether the word's owner is dead or unfindable;
 * *owner is the owner id without the waiting bit.
 */
static bool mutex_owner_gone(sync_t *sync, unsigned long *owner)
{
    unsigned long word = sync_word_load(&sync->owner, SYNC_WORD_GONE);
    thread_t *thp;
    bool gone;

    if (mutex_word_special(word) || (word & RTMUX_SYNC_OWNER_MASK) == 0)
        return false;
    thp = sync_lookup_owner_pin(word);
    gone = !thp || !sync_track_owner(thp) ||
           __atomic_load_n(&thp->state, __ATOMIC_ACQUIRE) == STATE_DEAD;
    if (thp)
        tthread_unpin(thp);
    *owner = word & RTMUX_SYNC_OWNER_MASK;
    return gone;
}

/* Make sync unrecoverable if its word still names the gone owner. CAS, since a
 * user-space release/acquire is not serialized by the chain lock; WAITING is
 * the only bit a locker may add meanwhile.
 */
static bool mutex_fail_dead_owner(sync_t *sync, unsigned long owner)
{
    unsigned long word = sync_word_load(&sync->owner, SYNC_WORD_GONE);

    while ((word & RTMUX_SYNC_OWNER_MASK) == owner) {
        unsigned long seen =
            sync_word_cas_cold(sync, word, RTMUX_SYNC_NOTRECOVERABLE);

        if (seen == word) {
            mutex_clear_count(sync);
            return true;
        }
        word = seen;
    }
    return false;
}

/* mutex_try_acquire() under c->lock before queueing: busy because the owner is
 * gone makes a robust mutex DEAD, for act to take, and any other unrecoverable.
 */
static int mutex_try_acquire_locked(thread_t *act,
                                    sync_t *sync,
                                    struct sync_chain *c,
                                    sync_key_t key)
{
    for (;;) {
        unsigned long owner;
        int rc = mutex_try_acquire(act, sync);

        if (rc != MUTEX_BUSY)
            return rc;

        /* Once WAITING is visible a user unlock must enter this chain, so
         * register the owner only after publishing it (OWNER DEATH).
         */
        inject_mutex_lock_early(act->process);
        if (sync_word_or(&sync->owner, RTMUX_SYNC_WAITING) == SYNC_WORD_GONE)
            return MUTEX_GONE;
        if (!mutex_owner_gone(sync, &owner))
            return rc;
        if (mutex_robust(sync)) {
            if (mutex_count_gone(sync))
                return MUTEX_GONE;

            /* The dead owner's record hands the mutex to a queued waiter, or
             * marks it DEAD, but needs a mapping for that, and with no waiter
             * the owner's own may be gone. Mark it here, unless one is queued:
             * the owner's teardown is still to come for it.
             */
            if (mutex_waiting_bit_locked(c, key, NULL, act))
                return rc;
            (void) sync_word_cas_cold(sync, owner | RTMUX_SYNC_WAITING,
                                      RTMUX_SYNC_DEAD);
            continue;
        }
        if (mutex_fail_dead_owner(sync, owner)) {
            mutex_fail_all_locked(c, key);
            return MUTEX_UNRECOVERED;
        }
    }
}

/* Caller holds c->lock. Fail the mutexes dying thp holds that waiters on this
 * chain block on, each reached through the waiter's own mapping.
 */
static void mutex_owner_died_waiters(thread_t *thp, struct sync_chain *c)
{
    unsigned long dead_word = SYNC_OWNER(thp);
    bool failed;

    do {
        failed = false;
        for (thread_t *w = c->head; w; w = w->next.thread) {
            sync_key_t key = sync_queued_key(w);
            sync_t *ks;

            if (w->state != STATE_MUTEX)
                continue;
            kspinlock_lock(&as_slock);
            ks = robust_word_locked(w->process, w->args.mu.mutex, key);
            failed = ks && mutex_fail_dead_owner(ks, dead_word);
            if (failed)
                robust_word_stored(w->process, w->args.mu.mutex, ks);
            kspinlock_unlock(&as_slock);
            if (failed) {
                /* w is readied here: leave the walk and start over. */
                mutex_fail_all_locked(c, key);
                break;
            }
        }
    } while (failed);
}

void rdecl sync_thread_cleanup(thread_t *thp)
{
    unsigned old = atomic_fetch_or_explicit(
        &thp->sync_owner_flags, SYNC_OWNER_CLOSED, memory_order_acq_rel);
    if (old & SYNC_OWNER_TRACKED)
        robust_owner_died(thp);
    if (thp->robust_spare) {
        _sfree(thp->robust_spare, sizeof(*thp->robust_spare));
        thp->robust_spare = NULL;
    }
    if (thp->ts_spare) {
        _sfree(thp->ts_spare, sizeof(*thp->ts_spare));
        thp->ts_spare = NULL;
    }
    if (!(old & SYNC_OWNER_TRACKED))
        return;
    for (unsigned i = 0; i < SYNC_NCHAINS; i++) {
        struct sync_chain *c = &sync_chains[i];

        kspinlock_lock(&c->lock);
        mutex_owner_died_waiters(thp, c);
        for (turnstile_t *ts = c->turnstiles, *next; ts; ts = next) {
            next = ts->next;
            kspinlock_lock(&sync_pi_slock);
            int owned = ts->owner == thp;
            kspinlock_unlock(&sync_pi_slock);
            if (!owned)
                continue;

            /* Its contenders may all have left already (timed out): then thp
             * was what kept it, and no unlock will come to free it.
             */
            sync_turnstile_set_owner_thread_locked(ts, NULL, 0, 0);
            sync_turnstile_free_idle_locked(c, ts);
        }
        kspinlock_unlock(&c->lock);
    }
}

/* Finish a non-BUSY lock attempt. A recursive acquire already has its robust
 * record and ceiling boost (the final unlock pops it once).
 */
static void mutex_lock_done(thread_t *act,
                            sync_t *sync,
                            struct robust_hold **recp,
                            int rc)
{
    if (rc < 0) {
        kcall_err(act, mutex_try_errno(rc));
        return;
    }
    if (rc == MUTEX_TAKEN_DEAD) {
        mutex_mark_inconsistent(sync);
        kcall_err(act, EOWNERDEAD);
    }
    if (*recp && rc != MUTEX_RECURSED) {
        if (robust_attach(act, *recp, sync))
            *recp = NULL; /* else the caller frees it */
    }
    if (rc != MUTEX_RECURSED)
        mutex_prio_ceiling_boost(act, sync);
}

/* ksys_sync_mutex_lock after the probe. Whatever is left in *recp afterwards is
 * the caller's to release; the blocking path stashes it first. A lock that must
 * not wait (busy_err set: a trylock's EBUSY, or ETIMEDOUT for a lock whose
 * timeout has already passed) never queues: a busy mutex fails with busy_err,
 * with no waiter bound and no priority lent.
 *
 * Returns whether act blocked.
 */
static bool mutex_lock_body(thread_t *act,
                            sync_t *sync,
                            struct robust_hold **recp,
                            int busy_err)
{
    unsigned long want = SYNC_OWNER(act);
    turnstile_t *allocated_ts = NULL;
    turnstile_t *free_ts = NULL;
    struct robust_hold *free_rec = NULL;
    thread_t *changed_owner = NULL;
    int pi_enabled;
    int rc;

    /* A condvar reacquire skips the ceiling check: pthread_cond_wait has no
     * error for it, and the caller would then unlock a mutex it does not own.
     */
    rc = (act->flags & RTMUX_FLG_THR_ACQUIRE_MUTEX)
             ? EOK
             : mutex_prio_ceiling_check(act, sync);
    if (rc) {
        kcall_err(act, rc);
        return false;
    }

    rc = mutex_try_acquire(act, sync);
    if (rc != MUTEX_BUSY) {
        mutex_lock_done(act, sync, recp, rc);
        return false;
    }

    sync_key_t key;
    if (sync_resolve_key(sync, &key) != 0) {
        kcall_err(act, EFAULT);
        return false;
    }
    inject_sync_keyed_window(act);
    struct sync_chain *c = sync_chain_of(key);
retry_contended:
    kspinlock_lock(&c->lock);

    rc = mutex_try_acquire_locked(act, sync, c, key);
    if (rc != MUTEX_BUSY) {
        kspinlock_unlock(&c->lock);
        sync_ts_put(act, allocated_ts);
        mutex_lock_done(act, sync, recp, rc);
        return false;
    }

    /* A lock that must not wait stops here, under the chain lock its dead-owner
     * test ran under: it takes back the WAITING that test published, as a lock
     * that could not allocate does, and queues nothing.
     */
    if (busy_err) {
        (void) mutex_waiting_withdraw_locked(
            c, key, sync_turnstile_find_locked(c, key), sync);
        kspinlock_unlock(&c->lock);
        sync_ts_put(act, allocated_ts);
        kcall_err(act, busy_err);
        return false;
    }

    pi_enabled = mutex_pi_enabled(sync);
    turnstile_t *ts = NULL;
    if (pi_enabled) {
        ts = sync_turnstile_find_locked(c, key);
        if (!ts) {
            if (!allocated_ts) {
                kspinlock_unlock(&c->lock);
                allocated_ts = sync_ts_take(act);
                if (!allocated_ts) {
                    /* Take back the published WAITING, or a since-freed word
                     * reads busy to every trylock.
                     */
                    kspinlock_lock(&c->lock);
                    (void) mutex_waiting_withdraw_locked(
                        c, key, sync_turnstile_find_locked(c, key), sync);
                    kspinlock_unlock(&c->lock);
                    kcall_err(act, EAGAIN);
                    return false;
                }
                goto retry_contended;
            }
            ts = allocated_ts;
            allocated_ts = NULL;
            if (__atomic_load_n(&sync_chain_ts_idle[c - sync_chains],
                                __ATOMIC_RELAXED))
                sync_turnstile_reap_idle_locked(c);
            sync_turnstile_insert_locked(c, ts, key);
        } else if (allocated_ts) {
            free_ts = allocated_ts;
            allocated_ts = NULL;
        }
    }
    if (pi_enabled) {
        unsigned long lent_to = sync_word_load(&sync->owner, SYNC_WORD_GONE);

        sync_turnstile_record_owner(ts, lent_to);
        sync_turnstile_bind_waiter(ts, act);
        kspinlock_unlock(&c->lock);
        inject_mutex_lock_stall(act->process);
        rc = sync_pi_propagate(act, ts);
        inject_mutex_lock_propagated(act->process);
        kspinlock_lock(&c->lock);

        /* A condvar reacquire must regain its mutex, so it stays queued on a PI
         * cycle; a timeout or release elsewhere can break the cycle.
         */
        if (rc == EDEADLK && (act->flags & RTMUX_FLG_THR_ACQUIRE_MUTEX))
            rc = EOK;
        if (rc != EOK) {
            thread_t *owner = sync_turnstile_owner_pin(ts);

            sync_turnstile_unbind_waiter_locked(c, act);
            if (mutex_waiting_withdraw_locked(c, key, ts, sync)) {
                sync_turnstile_set_owner_thread_locked(ts, NULL, 0, 0);
                sync_turnstile_free_idle_locked(c, ts);
            }
            kspinlock_unlock(&c->lock);
            sync_pi_recompute_chain(owner);
            if (owner)
                tthread_unpin(owner);
            kcall_err(act, rc);
            sync_ts_put(act, free_ts);
            return false;
        }

        rc = mutex_try_acquire_locked(act, sync, c, key);
        if (rc != MUTEX_BUSY) {
            thread_t *old_owner = sync_turnstile_owner_pin(ts);
            sync_turnstile_unbind_waiter_locked(c, act);
            bool waiting = mutex_waiting_bit_locked(c, key, ts, NULL);
            if (waiting && rc > 0) {
                (void) sync_word_or(&sync->owner, RTMUX_SYNC_WAITING);
                sync_turnstile_set_owner_thread_locked(ts, act, want, 0);
            } else if (!waiting) {
                sync_turnstile_set_owner_thread_locked(ts, NULL, 0, 0);
                sync_turnstile_free_idle_locked(c, ts);
            }
            kspinlock_unlock(&c->lock);
            sync_pi_recompute_owner(old_owner);
            if (old_owner)
                tthread_unpin(old_owner);
            if (waiting && rc > 0)
                sync_pi_recompute_owner(act);
            sync_ts_put(act, free_ts);
            mutex_lock_done(act, sync, recp, rc);
            return false;
        }

        /* The owner may have changed while unlocked (user-space release and
         * retake); the walk lent to the old one, so the new owner's loan comes
         * from the turnstile maximum, which counts this bound waiter.
         */
        unsigned long now = sync_word_load(&sync->owner, SYNC_WORD_GONE);

        sync_turnstile_record_owner(ts, now);
        if ((now & ~RTMUX_SYNC_WAITING) != (lent_to & ~RTMUX_SYNC_WAITING))
            changed_owner = sync_turnstile_owner_pin(ts);
        sync_turnstile_bound_remove_locked(ts, act);
    }

    /* A handoff may make act an owner with waiters; register it now. */
    (void) sync_track_owner(act);
    act->debug_sync_mutex = (uintptr_t) sync;
    act->args.mu.mutex = sync;
    sync_enqueue(c, key, act);
    if (pi_enabled)
        sync_turnstile_update_max_locked(c, ts);

    /* Lost-wakeup guard (futex re-check). The user-space release (see
     * __mutex_release_owner in cpucfg.h) is not serialized by the chain lock
     * and enters the kernel only if it saw WAITING; a release before WAITING
     * was published skips the wake and would strand this waiter on a free slot.
     * Re-read under the chain lock: if free, take the mutex here, keeping
     * WAITING iff other waiters remain.
     */
    unsigned long ow = sync_word_load(&sync->owner, SYNC_WORD_GONE);
    if ((ow & RTMUX_SYNC_OWNER_MASK) == RTMUX_SYNC_MUTEX_FREE) {
        /* No block means no scheduler wake barrier: pair the releaser's
         * fence-then-store (__mutex_release_owner) with an acquire fence.
         */
        cpu_smp_mb();
        thread_t *old_owner = pi_enabled ? sync_turnstile_owner_pin(ts) : NULL;

        sync_dequeue(c, act);
        unsigned long waiting = mutex_waiting_bit_locked(c, key, ts, NULL);

        sync_word_store(&sync->owner, want | waiting);
        if (pi_enabled && waiting)
            sync_turnstile_set_owner_thread_locked(ts, act, want, 0);
        else if (pi_enabled) {
            sync_turnstile_set_owner_thread_locked(ts, NULL, 0, 0);
            sync_turnstile_free_idle_locked(c, ts);
        }
        kspinlock_unlock(&c->lock);
        sync_pi_recompute_owner(old_owner);
        if (old_owner)
            tthread_unpin(old_owner);
        if (changed_owner)
            tthread_unpin(changed_owner); /* old_owner was just recomputed */
        if (pi_enabled && waiting)
            sync_pi_recompute_owner(act);
        sync_ts_put(act, free_ts);
        mutex_lock_done(act, sync, recp, MUTEX_TAKEN);
        return false;
    }

    /* A robust waiter receives the releaser's record; stash its own now, since
     * after unready_release() act may own the mutex and run on another hart.
     */
    free_rec = robust_rec_stash(act, *recp);
    *recp = NULL;

    /* unready_release() stamps STATE_MUTEX, switches pc_curthread, and only
     * then drops c->lock, so a waker never sees act queued while it is still
     * pc_curthread (ready_default's dispatch-double-entry tripwire).
     */
    unready_release(act, STATE_MUTEX, &c->lock);

    /* changed_owner may be bound on another chain: refresh it unlocked. */
    if (changed_owner) {
        sync_pi_recompute_owner(changed_owner);
        tthread_unpin(changed_owner);
    }

    /* act's spare slot is off limits now: free outright. */
    if (free_ts)
        _sfree(free_ts, sizeof(*free_ts));
    if (free_rec)
        _sfree(free_rec, sizeof(*free_rec));
    /* On wake the unlocker has already made act the owner and dequeued it. */
    return true;
}

/* A robust lock at ROBUST_HELD_MAX (the bound on the list robust_detach walks
 * under sync_pi_slock) may only relock a mutex act holds, which files no record
 * (MUTEX_RECURSED or EDEADLK). It never takes the mutex, so a word changed
 * under it cannot turn into a hold without a record: anything else is EAGAIN.
 */
static __attribute__((noinline, cold)) void robust_relock_at_bound(
    thread_t *act,
    sync_t *sync)
{
    unsigned long owner = sync_word_load(&sync->owner, SYNC_WORD_GONE);
    struct robust_hold *rec = NULL;
    int rc;

    if ((owner & ~RTMUX_SYNC_WAITING) != SYNC_OWNER(act)) {
        kcall_err(act, owner == SYNC_WORD_GONE ? EFAULT : EAGAIN);
        return;
    }
    rc = (act->flags & RTMUX_FLG_THR_ACQUIRE_MUTEX)
             ? EOK
             : mutex_prio_ceiling_check(act, sync);
    if (rc) {
        kcall_err(act, rc);
        return;
    }
    mutex_lock_done(act, sync, &rec, mutex_try_relock(sync));
}

/* A mutex lock that did not block ends a timeout armed for it, as the IPC, join
 * and interrupt waits do: left armed, it would bound the thread's next mutex
 * wait instead. An error has ended it already (kcall_err stops any timeout); a
 * timeout armed for other states is left to its own wait.
 */
static void mutex_timeout_end(thread_t *act)
{
    if (act->timeout_flags & (1U << STATE_MUTEX))
        act->timeout_flags = 0;
}

/* SYNC_MUTEX_LOCK and SYNC_MUTEX_TRYLOCK. A robust mutex gets its holder record
 * first, so taking the mutex never fails on an allocation. A lock whose mutex
 * timeout has already passed (pthread_mutex_timedlock with a past deadline)
 * does not wait, as the IPC and join waits honour an immediate timeout: it
 * would otherwise queue, lend its priority and could fail EDEADLK on a priority
 * cycle before the timeout woke it. A condition wait's reacquire must regain
 * its mutex and is never bounded so. Errors go through kcall_err. It returns
 * ENOERROR for the two calls to end in a tail call, which noipa keeps GCC from
 * folding away with the constant.
 */
static __attribute__((noipa)) int mutex_lock_call(thread_t *act,
                                                  sync_t *sync,
                                                  bool try)
{
    struct robust_hold *rec = NULL;
    int busy_err = try ? EBUSY : 0;
    int rc;

    if (!try && IMTO(act, STATE_MUTEX) &&
        !(act->flags & RTMUX_FLG_THR_ACQUIRE_MUTEX))
        busy_err = ETIMEDOUT;

    rc = sync_probe(act, sync);
    if (rc == EOK)
        inject_sync_probed_window(act);
    if (rc == EOK && mutex_robust(sync)) {
        if (act->robust_nheld >= ROBUST_HELD_MAX) {
            robust_relock_at_bound(act, sync);
            mutex_timeout_end(act);
            return ENOERROR;
        }
        rc = robust_rec_get(act, sync, &rec);
    }
    if (rc != EOK) {
        kcall_err(act, rc);
        return ENOERROR;
    }
    if (!mutex_lock_body(act, sync, &rec, busy_err))
        mutex_timeout_end(act);
    robust_rec_put(act, rec);
    return ENOERROR;
}

int kdecl ksys_sync_mutex_lock(thread_t *act,
                               struct kcall_args_sync_mutex_lock *kap)
{
    return mutex_lock_call(act, kap->sync, false);
}

int kdecl ksys_sync_mutex_trylock(thread_t *act,
                                  struct kcall_args_sync_mutex_trylock *kap)
{
    return mutex_lock_call(act, kap->sync, true);
}

/* SYNC_MUTEX_UNLOCK: hand the mutex to the head waiter. Errors go through
 * kcall_err.
 */
int kdecl ksys_sync_mutex_unlock(thread_t *act,
                                 struct kcall_args_sync_mutex_unlock *kap)
{
    sync_t *sync = kap->sync;
    int rc;

    rc = sync_probe(act, sync);
    if (rc) {
        kcall_err(act, rc);
        return ENOERROR;
    }

    inject_sync_probed_window(act);

    /* User space has verified ownership, decremented count, and cleared the
     * owner id KEEPING WAITING (a plain xchg to 0 races a fast-path locker; see
     * __mutex_release_owner), entering only because it saw WAITING. Under the
     * chain lock the word is then the release sentinel, the caller's own id
     * (cv_wait's direct release), or a waiter that self-served in the futex
     * re-check window.
     */
    unsigned long want = SYNC_OWNER(act);
    struct robust_hold *rec = NULL;

    sync_key_t key;
    if (sync_resolve_key(sync, &key) != 0) {
        kcall_err(act, EFAULT);
        return ENOERROR;
    }
    inject_sync_keyed_window(act);

    if (mutex_robust(sync)) {
        bool unrecoverable;

        rc = robust_release_begin(act, sync, key, &rec, &unrecoverable);
        if (rc != EOK) {
            kcall_err(act, rc);
            return ENOERROR;
        }
        if (unrecoverable) {
            mutex_make_unrecoverable(act, sync, key);
            return ENOERROR;
        }
    }

    struct sync_chain *c = sync_chain_of(key);
    kspinlock_lock(&c->lock);
    turnstile_t *ts = sync_turnstile_find_locked(c, key);
    int pi_enabled = mutex_pi_enabled(sync);
    thread_t *old_owner = sync_turnstile_owner_pin(ts);
    int ceiling_enabled =
        ((sync_word_load(&sync->count, 0) & RTMUX_SYNC_PRIOCEILING) != 0);

    /* Another real owner self-served through the futex re-check and now owns
     * the wake duty; handing off again would create a second owner.
     * (Unreachable for PRIO_PROTECT: their unlock keeps owner == self here.)
     */
    unsigned long cur = sync_word_load(&sync->owner, SYNC_WORD_GONE);
    unsigned long cur_owner = cur & RTMUX_SYNC_OWNER_MASK;
    if (cur_owner != RTMUX_SYNC_MUTEX_FREE && cur_owner != want) {
        kspinlock_unlock(&c->lock);
        sync_pi_recompute_owner(old_owner);
        if (old_owner)
            tthread_unpin(old_owner);
        if (cur == SYNC_WORD_GONE) {
            robust_release_undo(act, rec);
            kcall_err(act, EFAULT);
        } else {
            robust_rec_put(act, rec);
        }
        return ENOERROR;
    }

    /* One owner transition under the chain lock, with no transient free slot. A
     * robust record is filed before the word names the new owner.
     */
    thread_t *next =
        rec ? robust_pick_owner(c, key, rec) : sync_dequeue_head(c, key);
    if (next) {
        unsigned long new_owner =
            SYNC_OWNER(next) | mutex_waiting_bit_locked(c, key, ts, NULL);
        sync_word_store(&sync->owner, new_owner);
        if (pi_enabled && ts)
            sync_turnstile_set_owner_thread_locked(ts, next, new_owner, 0);
        rec = NULL;
        kspinlock_unlock(&c->lock);
        sync_pi_recompute_owner(old_owner);

        /* PRIO_PROTECT excludes PRIO_INHERIT; the ceiling boost already
         * recomputes `next`, and a PI recompute after it would undo it.
         */
        if (ceiling_enabled) {
            mutex_prio_ceiling_unboost(act, sync);
            mutex_prio_ceiling_boost(next, sync);
        } else {
            sync_pi_recompute_owner(next);
        }
        if (old_owner)
            tthread_unpin(old_owner);
        ready(next);
    } else {
        if (pi_enabled && ts) {
            sync_turnstile_set_owner_thread_locked(ts, NULL, 0, 0);
            sync_turnstile_free_idle_locked(c, ts);
        }

        /* No waiter: free the sentinel or the releaser's id (a stuck sentinel
         * strands every locker). Never rewrite a bare 0: a fast-path CAS(0 ->
         * self), which skips the chain lock, may have just won. With the
         * sentinel or an id present no CAS can have won.
         */
        if (cur != RTMUX_SYNC_MUTEX_FREE)
            sync_word_store(&sync->owner, RTMUX_SYNC_MUTEX_FREE);
        kspinlock_unlock(&c->lock);
        sync_pi_recompute_owner(old_owner);
        if (ceiling_enabled)
            mutex_prio_ceiling_unboost(act, sync);
        if (old_owner)
            tthread_unpin(old_owner);
    }
    robust_rec_put(act, rec);
    return ENOERROR;
}

/* special-return.c calls this during ACQUIRE_MUTEX. */
void sync_mutex_lock(thread_t *act, sync_t *sync, int flags)
{
    (void) flags;
    struct kcall_args_sync_mutex_lock kap = {.sync = sync};
    ksys_sync_mutex_lock(act, &kap);
}

/* CONDITION VARIABLE */

/* The wake-side reacquire can report only the lock's result, so its allocations
 * (PI turnstile, robust record) are made before the mutex is released, while
 * EAGAIN can still reach the caller with it held.
 */
static bool condvar_reserve_reacquire(thread_t *act, sync_t *mutex)
{
    if (mutex_pi_enabled(mutex) && !act->ts_spare) {
        act->ts_spare = sync_ts_alloc(act);
        if (!act->ts_spare)
            return false;
    }
    if (mutex_robust(mutex) && !act->robust_spare) {
        act->robust_spare = _scalloc(sizeof(*act->robust_spare));
        if (!act->robust_spare)
            return false;
    }
    return true;
}

/* SYNC_CONDVAR_WAIT. The CV chain lock spans the cv-queue insert and the mutex
 * release so a cv_signal cannot slip between; on wake ACQUIRE_MUTEX makes
 * specialret reacquire the mutex. Errors go through kcall_err.
 */
int kdecl ksys_sync_condvar_wait(thread_t *act,
                                 struct kcall_args_sync_condvar_wait *kap)
{
    sync_t *cv = kap->sync;
    sync_t *mutex = kap->mutex;
    int rc;

    rc = sync_probe(act, cv);
    if (rc) {
        kcall_err(act, rc);
        return ENOERROR;
    }
    rc = sync_probe(act, mutex);
    if (rc) {
        kcall_err(act, rc);
        return ENOERROR;
    }

    inject_sync_probed_window(act);

    unsigned long want = SYNC_OWNER(act);
    unsigned long owner = sync_word_load(&mutex->owner, SYNC_WORD_GONE);

    if ((owner & RTMUX_SYNC_OWNER_MASK) != want) {
        kcall_err(act, owner == SYNC_WORD_GONE ? EFAULT : EPERM);
        return ENOERROR;
    }

    /* Both the cv and mutex chain locks span the release-and-enqueue, closing
     * the race against cv_signal (cv_c) and contended mutex_lock (mutex_c).
     * sync_lock_two orders them and takes a shared chain once (kspinlock_t is
     * not recursive).
     */
    sync_key_t cv_key, mutex_key;
    if (sync_resolve_key(cv, &cv_key) != 0 ||
        sync_resolve_key(mutex, &mutex_key) != 0) {
        kcall_err(act, EFAULT);
        return ENOERROR;
    }
    inject_sync_keyed_window(act);
    struct sync_chain *cv_c = sync_chain_of(cv_key);
    struct sync_chain *mutex_c = sync_chain_of(mutex_key);

    if (!condvar_reserve_reacquire(act, mutex)) {
        /* Not blocking: drop an armed timeout before the next wait sees it. */
        act->timeout_flags = 0;
        kcall_err(act, EAGAIN);
        return ENOERROR;
    }

    /* A robust mutex is released as in ksys_sync_mutex_unlock; an inconsistent
     * one still waits, and the reacquire fails with ENOTRECOVERABLE.
     */
    struct robust_hold *mutex_rec = NULL;
    bool mutex_unrecoverable = false;
    if (mutex_robust(mutex)) {
        rc = robust_release_begin(act, mutex, mutex_key, &mutex_rec,
                                  &mutex_unrecoverable);
        if (rc != EOK) {
            act->timeout_flags = 0; /* not blocking: drop an armed timeout */
            kcall_err(act, rc);
            return ENOERROR;
        }
    }

    int same_chain = sync_lock_two(cv_c, mutex_c);

    /* The mutex went since the probe: fail while act is still on no queue. If
     * it goes later, act waits, and its wake fails on it (specialret).
     */
    if (sync_word_load(&mutex->owner, SYNC_WORD_GONE) == SYNC_WORD_GONE) {
        if (!same_chain)
            kspinlock_unlock(&mutex_c->lock);
        kspinlock_unlock(&cv_c->lock);
        robust_release_undo(act, mutex_rec);
        act->timeout_flags = 0; /* not blocking: drop an armed timeout */
        kcall_err(act, EFAULT);
        return ENOERROR;
    }

    /* ACQUIRE_MUTEX makes specialret relock args.mu.mutex on wake and add back
     * args.mu.incr, the saved depth. Only the full depth is cleared; the type
     * flags stay, because the handoff owner must see the real mutex type.
     */
    atomic_or(&act->flags, RTMUX_FLG_THR_ACQUIRE_MUTEX);
    act->debug_sync_mutex = (uintptr_t) mutex;
    act->args.mu.mutex = mutex;
    long saved_mutex_count = (long) sync_word_load(&mutex->count, 0);
    int bound_mutex_pi = (saved_mutex_count & RTMUX_SYNC_PRIOINHERIT) != 0;
    int bound_mutex_ceiling = (saved_mutex_count & RTMUX_SYNC_PRIOCEILING) != 0;
    unsigned long depth_mask = rtmux_sync_depth_mask(saved_mutex_count);
    act->args.mu.incr = (long) ((unsigned long) saved_mutex_count & depth_mask);
    sync_word_store(&mutex->count,
                    (unsigned long) saved_mutex_count & ~depth_mask);

    sync_enqueue(cv_c, cv_key, act);

    /* ksys_sync_mutex_unlock's handoff, inlined because mutex_c is held. The
     * mutex is self-owned: verified at entry, and mutex_c held since.
     */
    turnstile_t *mutex_ts = sync_turnstile_find_locked(mutex_c, mutex_key);
    thread_t *old_mutex_owner = sync_turnstile_owner_pin(mutex_ts);

    /* Fail an inconsistent mutex only once act is on the cv queue, so no signal
     * slips between release and wait.
     */
    if (mutex_unrecoverable) {
        mutex_store_unrecoverable(mutex);
        mutex_fail_waiters_locked(mutex_c, mutex_key);
    }
    thread_t *mutex_next =
        mutex_rec ? robust_pick_owner(mutex_c, mutex_key, mutex_rec)
                  : sync_dequeue_head(mutex_c, mutex_key);
    if (mutex_next) {
        unsigned long new_owner =
            SYNC_OWNER(mutex_next) |
            mutex_waiting_bit_locked(mutex_c, mutex_key, mutex_ts, NULL);
        sync_word_store(&mutex->owner, new_owner);
        if (bound_mutex_pi && mutex_ts)
            sync_turnstile_set_owner_thread_locked(mutex_ts, mutex_next,
                                                   new_owner, 0);
        mutex_rec = NULL;
    } else {
        if (!mutex_unrecoverable)
            sync_word_store(&mutex->owner, RTMUX_SYNC_MUTEX_FREE);
        if (bound_mutex_pi && mutex_ts) {
            sync_turnstile_set_owner_thread_locked(mutex_ts, NULL, 0, 0);
            sync_turnstile_free_idle_locked(mutex_c, mutex_ts);
        }
    }

    /* cv_c stays held until unready_release. */
    if (!same_chain)
        kspinlock_unlock(&mutex_c->lock);

    sync_pi_recompute_owner_held(old_mutex_owner, cv_c);

    /* mutex_next and act are on no foreign chain, so recomputing under cv_c
     * takes no out-of-order lock.
     */
    if (mutex_next) {
        if (bound_mutex_ceiling)
            sync_ceiling_push(mutex_next, mutex_prio_ceiling(mutex));
        sync_pi_recompute_owner_held(mutex_next, cv_c);
    }

    /* specialret re-boosts on the reacquire. */
    if (bound_mutex_ceiling) {
        sync_ceiling_pop(act, mutex_prio_ceiling(mutex));
        sync_pi_recompute_owner_held(act, cv_c);
    }
    if (old_mutex_owner)
        tthread_unpin(old_mutex_owner);
    robust_rec_put(act, mutex_rec); /* act's own slot: it is still running */

    if (mutex_next)
        ready(mutex_next);

    /* Drops cv_c->lock once pc_curthread is updated (block_release()). */
    unready_release(act, STATE_CONDVAR, &cv_c->lock);
    return ENOERROR;
}

/* SYNC_CONDVAR_SIGNAL: dequeue one (or kap->all) waiters under the chain lock
 * and ready them after dropping it; they then reacquire via ACQUIRE_MUTEX.
 */
int kdecl ksys_sync_condvar_signal(thread_t *act,
                                   struct kcall_args_sync_condvar_signal *kap)
{
    sync_t *cv = kap->sync;
    int all = kap->all;
    int rc;

    rc = sync_probe(act, cv);
    if (rc) {
        kcall_err(act, rc);
        return ENOERROR;
    }

    sync_key_t key;
    if (sync_resolve_key(cv, &key) != 0) {
        kcall_err(act, EFAULT);
        return ENOERROR;
    }
    struct sync_chain *c = sync_chain_of(key);
    kspinlock_lock(&c->lock);

    thread_t *to_wake = NULL;
    do {
        thread_t *next = sync_dequeue_head(c, key);
        if (!next)
            break;

        /* next.thread is free after sync_dequeue. */
        next->next.thread = to_wake;
        to_wake = next;
    } while (all);

    kspinlock_unlock(&c->lock);

    /* Leave STATE_CONDVAR: ready_default's INVARIANT-3 forbids STATE_READY. */
    while (to_wake) {
        thread_t *thp = to_wake;
        to_wake = thp->next.thread;
        thp->next.thread = NULL;
        ready(thp);
    }
    return ENOERROR;
}

/* SEMAPHORE */

/* SYNC_SEM_WAIT: decrement if positive, else block (EAGAIN for kap->try). */
int kdecl ksys_sync_sem_wait(thread_t *act,
                             struct kcall_args_sync_sem_wait *kap)
{
    sync_t *sem = kap->sync;
    int try = kap->try;
    int rc;

    rc = sync_probe(act, sem);
    if (rc) {
        kcall_err(act, rc);
        return ENOERROR;
    }

    long c;
    do {
        c = (long) sync_word_load(&sem->count, SYNC_WORD_GONE);
        if (c <= 0)
            break;
    } while (sync_word_cas(&sem->count, (unsigned long) c,
                           (unsigned long) (c - 1)) != (unsigned long) c);
    if (c > 0)
        return ENOERROR;

    if (try) {
        kcall_err(act, c == (long) SYNC_WORD_GONE ? EFAULT : EAGAIN);
        return ENOERROR;
    }

    sync_key_t key;
    if (sync_resolve_key(sem, &key) != 0) {
        kcall_err(act, EFAULT);
        return ENOERROR;
    }
    inject_sync_keyed_window(act);
    struct sync_chain *ch = sync_chain_of(key);
    kspinlock_lock(&ch->lock);

    /* Re-check under the chain lock against a racing sem_post. */
    do {
        c = (long) sync_word_load(&sem->count, SYNC_WORD_GONE);
        if (c <= 0)
            break;
    } while (sync_word_cas(&sem->count, (unsigned long) c,
                           (unsigned long) (c - 1)) != (unsigned long) c);
    if (c > 0 || c == (long) SYNC_WORD_GONE) {
        kspinlock_unlock(&ch->lock);
        if (c <= 0)
            kcall_err(act, EFAULT);
        return ENOERROR;
    }

    sync_enqueue(ch, key, act);

    unready_release(act, STATE_SEM, &ch->lock);
    return ENOERROR;
}

/* SYNC_SEM_POST: hand the post to a queued waiter, else increment. */
int kdecl ksys_sync_sem_post(thread_t *act,
                             struct kcall_args_sync_sem_post *kap)
{
    sync_t *sem = kap->sync;
    int rc;

    rc = sync_probe(act, sem);
    if (rc) {
        kcall_err(act, rc);
        return ENOERROR;
    }

    sync_key_t key;
    if (sync_resolve_key(sem, &key) != 0) {
        kcall_err(act, EFAULT);
        return ENOERROR;
    }
    inject_sync_keyed_window(act);
    struct sync_chain *c = sync_chain_of(key);
    kspinlock_lock(&c->lock);

    thread_t *next = sync_dequeue_head(c, key);
    if (next) {
        /* Count stays put; ready_default moves it out of STATE_SEM. */
        kspinlock_unlock(&c->lock);
        inject_sync_waker_stall(next);
        ready(next);
    } else {
        /* Atomic add: the wait fast path decrements without this lock. */
        unsigned long old = sync_word_add(&sem->count, 1);

        kspinlock_unlock(&c->lock);
        if (old == SYNC_WORD_GONE)
            kcall_err(act, EFAULT);
    }
    return ENOERROR;
}

/* SYNC_CREATE: stamp the type into the user lock word after validating attr
 * (clock id for a cond, protocol for a mutex). No kernel object is allocated.
 */
int kdecl ksys_sync_create(thread_t *act, struct kcall_args_sync_create *kap)
{
    sync_t *sync = kap->sync;
    sync_attr_t *attr = kap->attr;
    sync_attr_t attr_copy = {0};
    unsigned type = kap->type;
    int rc;

    rc = sync_probe(act, sync);
    if (rc) {
        kcall_err(act, rc);
        return ENOERROR;
    }

    /* Only the first three fields exist unless the extension bit is set. */
    if (attr && (type == RTMUX_SYNC_COND || type == RTMUX_SYNC_MUTEX_FREE)) {
        if (user_slice_get(act, &attr_copy, attr,
                           offsetof(sync_attr_t, clockid))) {
            kcall_err(act, EFAULT);
            return ENOERROR;
        }
        if (attr_copy.flags & ~(unsigned) RTMUX_SYNC_ATTR_FLAGS_ALL) {
            kcall_err(act, EINVAL);
            return ENOERROR;
        }
        switch (attr_copy.flags & RTMUX_ATTR_MASK) {
        case RTMUX_ATTR_UNKNOWN:
        case RTMUX_ATTR_MUTEX:
        case RTMUX_ATTR_COND:
        case RTMUX_ATTR_RWLOCK:
        case RTMUX_ATTR_BARRIER:
            break;
        default:
            kcall_err(act, EINVAL);
            return ENOERROR;
        }
        attr_copy.clockid = CLOCK_REALTIME;
        if (type == RTMUX_SYNC_COND &&
            (attr_copy.flags & RTMUX_ATTR_EXTRA_FLAG) &&
            user_slice_get(act, &attr_copy.clockid,
                           (const void *) ((uintptr_t) attr +
                                           offsetof(sync_attr_t, clockid)),
                           sizeof attr_copy.clockid)) {
            kcall_err(act, EFAULT);
            return ENOERROR;
        }
        attr = &attr_copy;
    } else if (attr &&
               !WITHIN_BOUNDARY((uintptr_t) attr, (uintptr_t) (attr + 1),
                                act->process->boundary_addr)) {
        kcall_err(act, EFAULT);
        return ENOERROR;
    }

    switch (type) {
    case RTMUX_SYNC_COND: {
        int clockid = attr ? attr->clockid : CLOCK_REALTIME;
        switch (clockid) {
        case CLOCK_REALTIME:
        case CLOCK_MONOTONIC:
        case CLOCK_SOFTTIME:
            break;
        default:
            kcall_err(act, EINVAL);
            return ENOERROR;
        }
        sync_word_store(&sync->owner, RTMUX_SYNC_COND);
        sync_word_store(&sync->count, (unsigned long) clockid);
        break;
    }
    case RTMUX_SYNC_SEM:
        sync_word_store(&sync->owner, RTMUX_SYNC_SEM);
        /* the caller set count to the initial value */
        break;
    case RTMUX_SYNC_MUTEX_FREE:
        sync_word_store(&sync->count, RTMUX_SYNC_PRIONONE);
        if (attr) {
            int protocol = attr->protocol;

            /* The attribute kind is a 4-bit value, not a set of bits: an RWLOCK
             * kind shares the MUTEX bit and must not read as a mutex.
             */
            if (protocol == PTHREAD_PRIO_INHERIT &&
                (attr->flags & RTMUX_ATTR_MASK) != RTMUX_ATTR_MUTEX) {
                protocol = PTHREAD_PRIO_NONE;
            }

            /* Cross-process boosting is unsupported, so a shared mutex takes
             * only PRIO_NONE (libc refuses it too; this covers direct calls).
             */
            if ((attr->flags & PTHREAD_PROCESSSHARED_MASK) &&
                protocol != PTHREAD_PRIO_NONE) {
                kcall_err(act, ENOTSUP);
                return ENOERROR;
            }
            switch (protocol) {
            case PTHREAD_PRIO_INHERIT:
                sync_word_store(&sync->count, RTMUX_SYNC_PRIOINHERIT);
                break;
            case PTHREAD_PRIO_NONE:
                sync_word_store(&sync->count, RTMUX_SYNC_PRIONONE);
                break;
            case PTHREAD_PRIO_PROTECT:
                if (attr->prioceiling <= 0 ||
                    (unsigned long) attr->prioceiling >
                        (RTMUX_SYNC_CEIL_MASK >> RTMUX_SYNC_CEIL_SHIFT)) {
                    kcall_err(act, EINVAL);
                    return ENOERROR;
                }

                /* pthread_mutex_init() clears NONRECURSIVE for RECURSIVE. */
                sync_word_store(&sync->count,
                                RTMUX_SYNC_NONRECURSIVE |
                                    RTMUX_SYNC_PRIOCEILING |
                                    ((unsigned long) attr->prioceiling
                                     << RTMUX_SYNC_CEIL_SHIFT));
                break;
            default:
                kcall_err(act, EINVAL);
                return ENOERROR;
            }
        }
        sync_word_store(&sync->owner, RTMUX_SYNC_MUTEX_FREE);
        break;
    default:
        kcall_err(act, EINVAL);
        return ENOERROR;
    }
    return ENOERROR;
}

/* SYNC_DESTROY: stamp DESTROYED (later ops fail EINVAL). Waiters are not woken;
 * a well-behaved program drains them first.
 */
int kdecl ksys_sync_destroy(thread_t *act, struct kcall_args_sync_destroy *kap)
{
    sync_t *sync = kap->sync;
    int rc;

    rc = sync_probe(act, sync);
    if (rc) {
        kcall_err(act, rc);
        return ENOERROR;
    }

    sync_word_store(&sync->owner, RTMUX_SYNC_DESTROYED);
    sync_word_store(&sync->count, 0);
    {
        sync_key_t key;

        /* An unresolvable key means the page is gone: nothing to free. */
        if (sync_resolve_key(sync, &key) == 0) {
            struct sync_chain *c = sync_chain_of(key);
            turnstile_t *ts;

            kspinlock_lock(&c->lock);
            ts = sync_turnstile_find_locked(c, key);
            sync_turnstile_free_idle_locked(c, ts);
            kspinlock_unlock(&c->lock);
        }
    }
    return ENOERROR;
}

/* SYNC_CTL: ceiling get/set is unimplemented (ENOSYS). */
int kdecl ksys_sync_ctl(thread_t *act, struct kcall_args_sync_ctl *kap)
{
    (void) kap;
    kcall_err(act, ENOSYS);
    return ENOERROR;
}

/* SYNC_MUTEX_REVIVE: take an orphaned mutex with no holder record. A robust
 * mutex must use the lock path instead (EOWNERDEAD; see ROBUST MUTEXES).
 */
int kdecl ksys_sync_mutex_revive(thread_t *act,
                                 struct kcall_args_sync_mutex_revive *kap)
{
    sync_t *sync = kap->sync;
    int rc;

    rc = sync_probe(act, sync);
    if (rc) {
        kcall_err(act, rc);
        return ENOERROR;
    }

    if (mutex_robust(sync)) {
        kcall_err(act, mutex_count_gone(sync) ? EFAULT : EINVAL);
        return ENOERROR;
    }
    unsigned long owner = sync_word_load(&sync->owner, SYNC_WORD_GONE);

    if (owner == RTMUX_SYNC_DEAD || owner == RTMUX_SYNC_MUTEX_FREE ||
        owner == RTMUX_SYNC_INITIALIZER) {
        /* A stale DEAD word may have queued waiters: register the owner. */
        (void) sync_track_owner(act);
        sync_word_store(&sync->owner, SYNC_OWNER(act));
        sync_word_store(&sync->count, 0);
        return ENOERROR;
    }
    kcall_err(act, owner == SYNC_WORD_GONE ? EFAULT : EBUSY);
    return ENOERROR;
}
