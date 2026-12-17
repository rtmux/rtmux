/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <core/globals.h>
#include <user-slice.h>
#include <sys/procmsg.h>

/* Revoke every endpoint-cap-table slot naming "object", across every process
 * table, before the object's soul is recycled. A cap over an object can be
 * IPC-transferred to a process other than the owner (a server minting a cap on
 * a client's connection at message receipt, for example), so revoking only the
 * owner's table would leave a live cap that a later object_alloc could resolve
 * to a reused soul. Matches on the raw object pointer, so it serves any
 * cap-bearing object class (connections here, and process teardown reuses it).
 *
 * Pin one process at a time under process_vector_slock, then drop the lock
 * before scanning that process's cap table. rtmux_cap_revoke_object is O(nslots
 * squared) worst case (a process holding many caps over one object in distinct
 * revocation groups), and holding process_vector_slock, a kspinlock, across it
 * would put that scan in the interrupt-off window. The pin blocks the process
 * soul-free: kext_process_destroy does vector_rem then process_wait_unpinned
 * before object_free, so a pin taken while prp is still in the vector keeps
 * prp->endpoint_caps valid across the unlocked scan. process_vector removal
 * leaves a freelist-tagged hole that VECP treats as empty and never shifts
 * indices, so index iteration across the drop covers exactly the set a
 * single-lock walk would. Only the interrupt-off window shrinks, to the O(1)
 * pin.
 *
 * The tables are revoked one at a time, so a transfer of a cap naming "object"
 * is refused for the length of the walk (rtmux_cap_sweep_begin): without that a
 * cap could be copied from a table still to come into one already done. The
 * walk has no preemption point, so this hart is its sweeper throughout.
 *
 * A non-EOK process_pin only skips a slot that cannot name a live object: a
 * dying process past pid clear (ESRCH), or a process still being created
 * (published into the vector at kext_process_create before its pid is assigned,
 * also ESRCH) whose endpoint table was just zeroed. EAGAIN needs UINT_MAX live
 * pins and is unreachable. Callers must guarantee no new cap over "object" can
 * be minted during the walk (the object is already unpublished).
 */
void cap_revoke_object_all_tables(const void *object)
{
    unsigned sweeper = get_cpunum();
    unsigned i;

    if (rtmux_cap_sweep_begin(sweeper, object) != EOK)
        crash();
    for (i = 1;; i++) {
        process_t *prp;

        kspinlock_lock(&process_vector_slock);
        if (i >= process_vector.nentries) {
            kspinlock_unlock(&process_vector_slock);
            break;
        }
        prp = VECP(prp, &process_vector, i);
        if (prp && process_pin(prp) != EOK)
            prp = NULL;
        kspinlock_unlock(&process_vector_slock);

        if (prp) {
            (void) rtmux_cap_revoke_object(&prp->endpoint_caps, object);
            process_unpin(prp);
            inject_cap_sweep_window(prp);
        }
    }
    rtmux_cap_sweep_end(sweeper);
}

/* Fan out a connection's endpoint-cap revocation before its soul frees. Guard
 * on cop alone, not cop->process: the DISCONNECT path in connect_detach nulls
 * cop->process while keeping the soul alive, and a later free still has to
 * revoke by object pointer. The normal teardown callers have already
 * unpublished cop; the connect_attach NETCON reject caller holds a fresh cop
 * with cap 0 under both participant vec_slocks, so it too is unobservable to a
 * minter. Declared in decls.h so connect_detach in connect-core.c can reach it.
 */
void endpoint_cap_revoke_if_present(connect_t *cop)
{
    if (!cop)
        return;
    cap_revoke_object_all_tables(cop);
    cop->cap = 0;
}

/* Release the notification soul reserved for cop's disconnect notice, if it
 * still holds one. Safe to repeat, and safe to race: the client's detach
 * releases it once the notice is delivered, and the server may receive that
 * notice, detach and reach the final free on another hart before the client's
 * release. Only the caller that clears nresv releases the soul. Once the notice
 * is delivered the reservation is no longer needed (it was popped, or the
 * notice merged with a queued one or went straight to a receiver), so either
 * caller may be the one.
 */
void connect_unreserve(connect_t *cop)
{
    if (cop && __atomic_exchange_n(&cop->nresv, 0, __ATOMIC_ACQ_REL))
        object_unreserve(&notification_souls);
}

/* Recycle a connection soul that has been unpublished from every vector it was
 * reachable through. The three steps must always run together and in this
 * order, so route every post-publication free of a connect_t through here:
 *
 *   1. Drain RCU so any in-flight connobj_rcu reader still holding a stale cop
 *      pointer exits before the memory is reused (closes the cop->channel deref
 *      UAF a concurrent notification_deliver could otherwise hit).
 *   2. Revoke every endpoint capability naming this connection across all
 *      process tables (see endpoint_cap_revoke_if_present for why the fan-out
 *      covers the owner plus any transferee).
 *   3. Return the soul to the pool.
 *
 * Centralizing the sequence keeps a future teardown path from freeing a soul
 * while a transferred cap still names it. Only the connect_attach allocation
 * error paths free a fresh, never-published cop directly, and they need none of
 * these steps.
 */
/* The steps of connect_soul_free after its grace period, which a caller that
 * frees a batch waits out once.
 */
static void connect_soul_finish(process_t *prp, connect_t *cop)
{
    connect_unreserve(cop);
    endpoint_cap_revoke_if_present(cop);
    object_free(prp, &connect_souls, cop);
}

void connect_soul_free(process_t *prp, connect_t *cop)
{
    /* After the drain: a client detach still inside its read section may be
     * about to deliver with the reservation.
     */
    rcu_sched_synchronize();
    connect_soul_finish(prp, cop);
}

/* Reap the connections of server prps whose last client has gone, on local
 * channels that asked for no disconnect notice: nobody else detaches them until
 * the channel is destroyed, so a client that attaches and detaches in a loop
 * would fill the server's chancons and the connection pool. A drop only counts
 * itself in prps->reclaim_gen; the next attach to the server reaps up to
 * CONNECT_RECLAIM_MAX connections, looking at CONNECT_RECLAIM_SCAN slots from
 * where the last scan stopped. It goes on from there at each attach until a
 * pass over every slot, begun after the latest drop it knew of, has found no
 * more, so a drop is never lost to a scan that stops short or began before it.
 * A close and a process exit wait for none of this. A slot is taken only while
 * it still names a connection with no client reference, as the reply-side drop
 * does (connect_detach): a destroy or a server detach that took it first frees
 * it instead, and connect_reap_claim settles the rest.
 *
 * The souls are freed after a later grace period (rcu_sched_defer) and, once
 * CONNECT_RECLAIM_SYNC are waiting for one, by a grace period this attach waits
 * for: a held hart delays at most that attach in a few, and a loop that
 * attaches and detaches leaves a few connections, not one.
 *
 * A server that wants a connection's end by its scoid asks for the notice: a
 * reaped scoid is free for the next attach, and a notification the client
 * queued before its last detach may still carry it.
 */
#define CONNECT_RECLAIM_MAX 8
#define CONNECT_RECLAIM_SCAN 64
#define CONNECT_RECLAIM_SYNC 4

static unsigned connect_reclaim_waiting; /* deferred, not yet freed */

/* The deferred end of a reap: the soul is already off the limits it was taken
 * off at the claim, and the server may be gone by now.
 */
static void connect_reclaim_free(struct rcu_head *head)
{
    connect_t *cop = (connect_t *) ((char *) head - offsetof(connect_t, rcu));

    connect_soul_finish(NULL, cop);
    __atomic_sub_fetch(&connect_reclaim_waiting, 1, __ATOMIC_RELEASE);
}

static void connect_reclaim_dead(process_t *prps)
{
    connect_t *dead[CONNECT_RECLAIM_MAX], *cop;
    channel_t *chp;
    unsigned n = 0, seen = 0, i, nent, covered;

    /* Nothing counted since a pass that found no more. */
    if (__atomic_load_n(&prps->reclaim_gen, __ATOMIC_ACQUIRE) ==
        __atomic_load_n(&prps->reclaim_idle, __ATOMIC_RELAXED))
        return;
    kspinlock_lock(&prps->vec_slock);
    if (!prps->reclaim_cover)
        prps->reclaim_pass =
            __atomic_load_n(&prps->reclaim_gen, __ATOMIC_ACQUIRE);
    nent = prps->chancons.nentries;
    i = nent ? prps->reclaim_at % nent : 0;
    for (;
         seen < nent && seen < CONNECT_RECLAIM_SCAN && n < CONNECT_RECLAIM_MAX;
         seen++, i = i + 1 == nent ? 0 : i + 1) {
        cop = VECP2(cop, &prps->chancons, i);
        if (!cop || cop->type != TYPE_CONNECTION || cop->scoid != i ||
            __atomic_load_n(&cop->links, __ATOMIC_ACQUIRE))
            continue;
        chp = __atomic_load_n(&cop->channel, __ATOMIC_ACQUIRE);
        if (!chp || !connect_reclaimable(cop, chp))
            continue;
        vector_rem(&prps->chancons, i);
        dead[n++] = cop;
    }
    covered = prps->reclaim_cover + seen;
    prps->reclaim_at = i;
    prps->reclaim_cover = covered < nent ? covered : 0;

    /* A pass over every slot, begun after the drops up to reclaim_pass, found
     * no more: a drop since is counted past it and starts the next.
     */
    if (covered >= nent && n < CONNECT_RECLAIM_MAX)
        __atomic_store_n(&prps->reclaim_idle, prps->reclaim_pass,
                         __ATOMIC_RELAXED);
    kspinlock_unlock(&prps->vec_slock);

    for (i = 0; i < n; i++)
        if (connect_reap_claim(dead[i])) {
            /* As channel destroy frees it: off the server's limits. */
            object_uncharge(prps, &connect_souls);
            __atomic_add_fetch(&connect_reclaim_waiting, 1, __ATOMIC_RELAXED);
            rcu_sched_defer(&dead[i]->rcu, connect_reclaim_free);
        }
    if (n && __atomic_load_n(&connect_reclaim_waiting, __ATOMIC_ACQUIRE) >=
                 CONNECT_RECLAIM_SYNC)
        rcu_sched_synchronize();
}

static void endpoint_cap_revoke_coid(connect_t *cop, uint64_t coid)
{
    /* Read once: a client's last drop clears it concurrently. The process
     * outlives this kernel call (an RCU-sched read section) once seen.
     */
    process_t *client =
        cop ? __atomic_load_n(&cop->process, __ATOMIC_ACQUIRE) : NULL;

    if (client)
        (void) rtmux_cap_revoke_object_context(&client->endpoint_caps, cop,
                                               coid);
}

static int endpoint_cap_pin_context(process_t *prp,
                                    uint64_t handle,
                                    uint64_t *contextp,
                                    connect_t **copp,
                                    int *pinnedp);

static int endpoint_cap_pin_context(process_t *prp,
                                    uint64_t handle,
                                    uint64_t *contextp,
                                    connect_t **copp,
                                    int *pinnedp)
{
    void *object = NULL;
    uint64_t context = handle;
    int r;

    if (pinnedp)
        *pinnedp = 0;
    if (rtmux_cap_generation((rtmux_cap_t) handle) == 0) {
        if (contextp)
            *contextp = context;
        if (copp)
            *copp = NULL;
        return EOK;
    }

    r = rtmux_cap_lookup_pin_context(&prp->endpoint_caps, (rtmux_cap_t) handle,
                                     RTMUX_CAP_ENDPOINT_SEND, &object,
                                     &context);
    if (r != EOK)
        return r;
    if (contextp)
        *contextp = context;
    if (copp)
        *copp = object;
    if (pinnedp)
        *pinnedp = 1;
    return EOK;
}

/* Two-process vec_slock helpers. Acquire in pointer order to avoid AB/BA
 * deadlock between two simultaneous attaches with swapped client/server roles.
 * Same-class (PROCESS) distinct-instance acquires rely on the lock_debug
 * relaxation that permits them.
 */
static inline void vec_slocks_lock(process_t *a, process_t *b)
{
    if (a == b) {
        kspinlock_lock(&a->vec_slock);
    } else if ((uintptr_t) &a->vec_slock < (uintptr_t) &b->vec_slock) {
        kspinlock_lock(&a->vec_slock);
        kspinlock_lock(&b->vec_slock);
    } else {
        kspinlock_lock(&b->vec_slock);
        kspinlock_lock(&a->vec_slock);
    }
}

static inline void vec_slocks_unlock(process_t *a, process_t *b)
{
    if (a == b) {
        kspinlock_unlock(&a->vec_slock);
    } else if ((uintptr_t) &a->vec_slock < (uintptr_t) &b->vec_slock) {
        kspinlock_unlock(&b->vec_slock);
        kspinlock_unlock(&a->vec_slock);
    } else {
        kspinlock_unlock(&a->vec_slock);
        kspinlock_unlock(&b->vec_slock);
    }
}

/* Charged client slots and their count change together under vec_slock. */
static void process_nfds_dec_locked(process_t *prp)
{
    CRASHCHECK(prp->nfds == 0);
    prp->nfds--;
}

/* Attach a connection to a channel (connect_attach kcall).
 *
 * Resolves the target process and channel, reuses an existing shareable
 * connection where possible, otherwise allocates a new connect_t and publishes
 * it into the client's fd/side-channel vector and the server's channel vector.
 * Parameters:
 *   act : the calling (active) thread
 *   kap : kcall args (target pid/chid/nd, flags, requested index)
 * Return value: ENOERROR on success (coid in KSTATUS); an errno on failure.
 */
int kdecl ksys_connect_attach(thread_t *act,
                              struct kcall_args_connect_attach *kap)
{
    process_t *prpc, *prps;
    channel_t *chp = NULL;
    connect_t *cop, *cop_master = NULL;
    vector_t *vec = NULL;
    vector_t *newvec;
    int i, coid, scoid, special;
    unsigned chid = 0;
    unsigned status;
    int chid_is_global = 0;
    int prps_pinned = 0;
    int remote = 0;
    connect_t *spare = NULL; /* a new connection's soul, taken unlocked */
    int spare_resv = 0;      /* and its disconnect notice's reservation */
    int short_once = 0;      /* an alloc failed once: search again */

    /* A soul taken but not published goes back as it came: never seen by
     * another hart, it needs none of connect_soul_free's steps.
     */
#define CONNECT_ATTACH_RETURN(rc)                     \
    do {                                              \
        if (spare)                                    \
            object_free(prpc, &connect_souls, spare); \
        if (spare_resv)                               \
            object_unreserve(&notification_souls);    \
        if (prps_pinned)                              \
            process_unpin(prps);                      \
        return (rc);                                  \
    } while (0)

    /* A vector the add found full is grown with every lock dropped
     * (vector_grow), and a new connection's soul and notice reservation are
     * taken the same way (no allocation runs under the vec_slocks); then the
     * attach is made again from the channel lookup on: the channel may have
     * gone while no lock was held, so it is looked up (and a global one's
     * capability checked) again, the connection limit checked again, and the
     * reuse search starts over. The server process stays pinned; a remote
     * attach gives up if the remote service has changed.
     */
#define CONNECT_ATTACH_AGAIN()                                   \
    do {                                                         \
        cop_master = NULL;                                       \
        if (remote) {                                            \
            if (remote_ipc.prp != prps || remote_ipc.chp != chp) \
                CONNECT_ATTACH_RETURN(EAGAIN);                   \
            goto common;                                         \
        }                                                        \
        chp = NULL;                                              \
        goto local_again;                                        \
    } while (0)
#define CONNECT_ATTACH_REGROW(gvec, idx, lk)       \
    do {                                           \
        if (vector_grow((gvec), (idx), (lk)) != 0) \
            CONNECT_ATTACH_RETURN(EAGAIN);         \
        CONNECT_ATTACH_AGAIN();                    \
    } while (0)

    /* Locking participants:
     *   - prpc->vec_slock + prps->vec_slock via vec_slocks_lock()
     *     for fdcons/chancons mutations.
     *   - global_channel_slock for the global_channel_vector lookup on the
     *     RTMUX_GLOBAL_CHANNEL path; held only across the lookup,
     *     released before vec_slocks_lock so the rank ordering of
     *     two PROCVEC-class instances stays unambiguous.
     *   - cop_master->lock (CONNECT) for the VCONNECT chain
     *     insertion.
     *   - a global channel's lock (CHANNEL) around the insertion into its cons
     *     list, with ->destroying tested under it: a destroy that began after
     *     the lookup either walks the list after the insertion or is seen. The
     *     RCU-sched section this call is keeps chp allocated meanwhile.
     */

    prpc = act->process;

    /* The nfds/rlimit exemption is a privileged-system authority, not a
     * property of the literal roottask pid: a process holding
     * RTMUX_PRIV_CAP_SYSTEM (roottask, and any server the bootstrap manifest
     * grants it) may exceed RLIMIT_NOFILE for connections. Capability-derived,
     * so it survives a roottask replacement. A started child runs with
     * priv_caps 0 and stays bounded. A child is transiently granted every cap
     * while RTMUX_FLG_PROC_LOADING so its roottask loader thread can set it up,
     * so exclude that window to match the former roottask-only semantics.
     */
    special = (prpc->priv_caps & RTMUX_PRIV_CAP_SYSTEM) != 0 &&
              !(prpc->flags & RTMUX_FLG_PROC_LOADING) && !kap->flags;

    if ((uint32_t) kap->flags & ~RTMUX_CONNECT_ATTACH_FLAGS_ALL) {
        /* invalid flags specified */
        CONNECT_ATTACH_RETURN(EINVAL);
    }

    /* Don't let them pick an index for side channels. They always get first
     * avail, so a side-channel index carries no other bit: one would have been
     * dropped without effect (a flag passed in the wrong argument).
     */
    if (kap->index & RTMUX_SIDE_CHANNEL) {
        if (kap->index != RTMUX_SIDE_CHANNEL)
            CONNECT_ATTACH_RETURN(EINVAL);
    } else if (kap->index >= prpc->rlimit_vals_soft[RLIMIT_NOFILE]) {
        /* Make sure they don't pick one beyond their limits. */
        CONNECT_ATTACH_RETURN(EINVAL);
    }

    /* Make sure they are allowed more connections. Note: use '>' instead of
     * '>=' to take into account the proc channel that is created for each
     * process. This allows a process to open RLIMIT_NOFILE connections, even
     * though the proc channel is accounted for in prpc->nfds
     */
    if (!special && prpc->nfds > prpc->rlimit_vals_soft[RLIMIT_NOFILE]) {
        CONNECT_ATTACH_RETURN(EMFILE);
    }
    /* Check for a remote node. */
    if (RTMUX_NODE_CMP(kap->nd, RTMUX_LOCAL_NODE) != 0) {
        /* Read once. The service's process stays allocated up to the pin: this
         * kernel call is an RCU-sched read section (it has no preemption point
         * before the pin), and kext_process_destroy waits out a grace period
         * after it unpublished the process and before it clears the pid and
         * frees the soul. A service that died since keeps no pin: process_pin
         * refuses a cleared pid.
         */
        prps = __atomic_load_n(&remote_ipc.prp, __ATOMIC_ACQUIRE);
        if (!prps || (chp = remote_ipc.chp) == 0) {
            CONNECT_ATTACH_RETURN(EREMOTE);
        }
        inject_remote_pin_window(prpc, prps);

        /* Pinned like a local server: a full vector of it is grown with no lock
         * held (CONNECT_ATTACH_REGROW).
         */
        if (process_pin(prps) != EOK)
            CONNECT_ATTACH_RETURN(EREMOTE);
        prps_pinned = 1;
        remote = 1;
        goto common;
    }
    if (kap->pid == prpc->pid) {
        prps = prpc;
    } else if (kap->pid) {
        prps = lookup_pid_rcu(kap->pid);
        if (prps && process_pin(prps) == EOK) {
            prps_pinned = 1;
        } else {
            prps = NULL;
        }
        rcu_read_unlock(&process_rcu);
    } else {
        prps = prpc;
    }
    /* Make sure process is valid. */
    if (!prps) {
        CONNECT_ATTACH_RETURN(ESRCH);
    }

    kap->pid = prps->pid;

local_again:
    vec = &prps->chancons;
    chid = kap->chid;
    chid_is_global = (chid & RTMUX_GLOBAL_CHANNEL) != 0;
    if (chid_is_global) {
        vec = &global_channel_vector;
        chid &= ~RTMUX_GLOBAL_CHANNEL;

        /* Global path: global_channel_slock around the global_channel_vector
         * lookup. Per-process path: lookup is deferred to inside the
         * vec_slocks_lock window further down so the lookup + vector_add are
         * atomic against destroy.
         */
        kspinlock_lock(&global_channel_slock);
        chp = vector_lookup(vec, chid);
        if (!chp || chp->type != TYPE_CHANNEL) {
            kspinlock_unlock(&global_channel_slock);
            CONNECT_ATTACH_RETURN(ESRCH);
        }

        /* Capability gate: a non-public global channel (required_cap != 0)
         * admits a connect only if the caller holds a live cap naming this
         * channel object, delegated by the registering server. Public channels
         * (required_cap == 0) stay open by chid. Object-identity match, not cap
         * id: an IPC-transferred cap has a receiver-local id but the same
         * object. Connect-time only, off the message hot path. The scan is
         * bounded by the fixed per-process endpoint-cap slot count, so holding
         * global_channel_slock across it adds a bounded, connect-only cost.
         */
        if (((global_channel_t *) chp)->required_cap != 0 &&
            !rtmux_cap_has_object(&prpc->endpoint_caps, chp,
                                  RTMUX_CAP_ENDPOINT_SEND)) {
            kspinlock_unlock(&global_channel_slock);
            CONNECT_ATTACH_RETURN(EPERM);
        }
        kspinlock_unlock(&global_channel_slock);
    }

    /* On the per-process path chp stays NULL here and is resolved below under
     * vec_slocks_lock. On the remote IPC goto-common path chp was already set
     * to remote_ipc.chp before the goto.
     */

common:
    if (prps->flags & (RTMUX_FLG_PROC_TERMING | RTMUX_FLG_PROC_ZOMBIE |
                       RTMUX_FLG_PROC_COREDUMP)) {
        CONNECT_ATTACH_RETURN(ENXIO);
    }

    /* A server that gets no notice of a client's last detach is cleaned up
     * after by whoever attaches next. Not under the vec_slocks below: it waits
     * for a grace period.
     */
    if (!remote && !chid_is_global)
        connect_reclaim_dead(prps);

    newvec =
        (kap->index & RTMUX_SIDE_CHANNEL) ? &prpc->chancons : &prpc->fdcons;

    /* The pass that holds its connection's soul is the one that publishes. */
    if (spare && (remote || chid_is_global))
        inject_attach_publish_window(prpc);

    /* Per-process vec_slock(s) for the entire vec-touching region: the reuse
     * search, the new-cop publication into prpc, and the server-side vector_add
     * into prps->chancons. Acquired in pointer order so two concurrent
     * connect_attach calls with swapped client/server roles can't deadlock. The
     * wide critical section is what makes the search-and-publish atomic.
     */
    vec_slocks_lock(prpc, prps);

    /* Remote attach also uses this directory lock. A destroy flags its slot
     * before releasing the lock, even while the queue identity remains
     * published for existing reply waiters.
     */
    if (remote &&
        (remote_ipc.prp != prps || remote_ipc.chp != chp ||
         vector_lookup(&prps->chancons, (unsigned) chp->chid) != chp)) {
        vec_slocks_unlock(prpc, prps);
        CONNECT_ATTACH_RETURN(EAGAIN);
    }

    if (((uint32_t) kap->flags & RTMUX_FLG_COF_NETCON) &&
        (prpc != remote_ipc.prp || !remote_ipc.chp ||
         __atomic_load_n(&remote_ipc.chp->destroying, __ATOMIC_ACQUIRE) ||
         (kap->index & RTMUX_SIDE_CHANNEL) == 0)) {
        vec_slocks_unlock(prpc, prps);
        CONNECT_ATTACH_RETURN(EINVAL);
    }

    /* The connection limit, under the client's vec_slock that every counted
     * publication below (and the detach's count) holds, so two attaches cannot
     * both take the last free one. '>' rather than '>=' leaves room for the
     * proc channel connection, as the check on entry does.
     */
    if (!special && prpc->nfds > prpc->rlimit_vals_soft[RLIMIT_NOFILE]) {
        vec_slocks_unlock(prpc, prps);
        CONNECT_ATTACH_RETURN(EMFILE);
    }

    /* Per-process chp lookup happens inside the vec_slocks_lock window so it's
     * atomic with the subsequent search/publish steps. Skip when we already
     * resolved chp via the global_channel_slock path above, or via the remote
     * IPC goto-common path (where chp = remote_ipc.chp).
     */
    if (!chp) {
        chp = vector_lookup(vec, chid);
        if (!chp || chp->type != TYPE_CHANNEL) {
            vec_slocks_unlock(prpc, prps);
            CONNECT_ATTACH_RETURN(ESRCH);
        }
    }

    /* A global channel being destroyed takes no further reference, on a new
     * connection or on one already made.
     */
    if (chid_is_global && __atomic_load_n(&chp->destroying, __ATOMIC_ACQUIRE)) {
        vec_slocks_unlock(prpc, prps);
        CONNECT_ATTACH_RETURN(ESRCH);
    }

    /* The remote IPC service uses this to prevent connection sharing. */
    if (((uint32_t) kap->flags &
         (RTMUX_FLG_COF_NOSHARE | RTMUX_FLG_COF_NETCON)) == 0) {
        /* Scan for an existing connection in either channel vector. */
        for (vec = &prpc->fdcons;;) {
            for (i = 0; i < vec->nentries; ++i) {
                cop = VECP2(cop, vec, i);
                if (cop && cop->type == TYPE_CONNECTION &&
                    cop->process == prpc && cop->channel && cop->links &&
                    (cop->flags & COF_NETCON) == 0 &&
                    cop->un.lcl.pid == kap->pid &&
                    cop->un.lcl.chid == kap->chid &&
                    RTMUX_NODE_CMP(cop->un.lcl.nd, kap->nd) == 0) {
                    if (cop->un.lcl.nd != kap->nd) {
                        /* same connection, different quality of service */
                        if (!cop_master) {
                            cop_master = (cop->flags & COF_VCONNECT)
                                             ? cop->un.lcl.cop
                                             : cop;
                        }
                    } else {
                        if ((coid = vector_add(
                                 newvec, cop,
                                 kap->index & ~RTMUX_SIDE_CHANNEL)) == -1) {
                            vec_slocks_unlock(prpc, prps);
                            CONNECT_ATTACH_REGROW(
                                newvec, kap->index & ~RTMUX_SIDE_CHANNEL,
                                &prpc->vec_slock);
                        }
                        /* Check coid is allowed */
                        if ((kap->index & RTMUX_SIDE_CHANNEL) == 0 &&
                            !special &&
                            (unsigned) coid >=
                                prpc->rlimit_vals_soft[RLIMIT_NOFILE]) {
                            vector_rem(newvec, (unsigned) coid);
                            vec_slocks_unlock(prpc, prps);
                            CONNECT_ATTACH_RETURN(EMFILE);
                        }

                        /* Take the new slot's reference only while cop is still
                         * live. A client detach drops its reference after it
                         * leaves vec_slock, so the links seen in the scan above
                         * can reach 0 before this point: that last drop has
                         * already queued the disconnect notice, and the server
                         * detaches cop when it reads it. Sharing cop then would
                         * hand the caller a connection whose sends fail with
                         * ESRCH. Undo the slot and keep looking instead; with
                         * no live match a fresh connection is made below.
                         */
                        if (!connect_link_get(cop)) {
                            vector_rem(newvec, (unsigned) coid);
                            continue;
                        }

                        if ((uint32_t) kap->flags & RTMUX_FLG_COF_CLOEXEC) {
                            vector_flag(newvec, (unsigned) coid, 1);
                        }

                        status =
                            (unsigned) coid | (kap->index & RTMUX_SIDE_CHANNEL);
                        SETKSTATUS(act, status);
                        prpc->nfds++;

                        vec_slocks_unlock(prpc, prps);
                        CONNECT_ATTACH_RETURN(ENOERROR);
                    }
                }
            }

            if (vec == &prpc->chancons) {
                break;
            }

            vec = &prpc->chancons;
        }
    }

    /* A new connection. Its soul, and the soul connect_detach will need to tell
     * a CHF_DISCONNECT server this client is gone (so the notice cannot be lost
     * to an allocation failure at teardown), are taken with the vec_slocks
     * dropped: a pool that has to grow goes to the heap allocator, which must
     * not run in their interrupts-off window. Then the attach is made again
     * with them in hand.
     */
    bool need_resv = !(chp->flags & RTMUX_FLG_CHF_GLOBAL) && !cop_master &&
                     (chp->flags & RTMUX_FLG_CHF_DISCONNECT) != 0;

    if (!spare || (need_resv && !spare_resv)) {
        bool shareable = ((uint32_t) kap->flags &
                          (RTMUX_FLG_COF_NOSHARE | RTMUX_FLG_COF_NETCON)) == 0;

        vec_slocks_unlock(prpc, prps);

        /* What the allocation is short of may be held by another attach making
         * the very connection this one could share (a soul the client's
         * connection limit refuses, or the last notice reservation). Search
         * once more before giving up: that attach has what it needs and
         * publishes as soon as it has the locks, so it has usually done so by
         * then.
         */
        if (!spare && !(spare = object_alloc(prpc, &connect_souls))) {
            if (short_once || !shareable)
                CONNECT_ATTACH_RETURN(ENFILE);
            short_once = 1;
            CONNECT_ATTACH_AGAIN();
        }
        if (need_resv && !spare_resv) {
            if (!object_reserve(&notification_souls)) {
                if (short_once || !shareable)
                    CONNECT_ATTACH_RETURN(EAGAIN);
                short_once = 1;
                CONNECT_ATTACH_AGAIN();
            }
            spare_resv = 1;
        }
        CONNECT_ATTACH_AGAIN();
    }
    cop = spare;
    spare = NULL;

    /* Per-connection lock — initialized before vector_add publishes "cop" to
     * other CPUs, so any observer that finds it via vector_lookup sees a usable
     * lock. See objects.h for ordering.
     */
    kspinlock_init(&cop->lock, LOCK_CLASS_CONNECT, "connect_t.lock");
    cop->cap = 0;

    /* Add connect to the clients channel vector. */
    if ((coid = vector_add(newvec, cop, kap->index & ~RTMUX_SIDE_CHANNEL)) ==
        -1) {
        spare = cop; /* kept for the retry */
        vec_slocks_unlock(prpc, prps);
        CONNECT_ATTACH_REGROW(newvec, kap->index & ~RTMUX_SIDE_CHANNEL,
                              &prpc->vec_slock);
    }
    /* Check coid is allowed */
    if ((kap->index & RTMUX_SIDE_CHANNEL) == 0 && !special &&
        (unsigned) coid >= prpc->rlimit_vals_soft[RLIMIT_NOFILE]) {
        vector_rem(newvec, (unsigned) coid);
        spare = cop;
        vec_slocks_unlock(prpc, prps);
        CONNECT_ATTACH_RETURN(EMFILE);
    }
    /* Add connect to the servers channel vector. */
    scoid = 0;
    cop->nresv = 0;
    cop->reaped = 0;
    if (!(chp->flags & RTMUX_FLG_CHF_GLOBAL)) {
        if (cop_master) {
            /* same connection, different quality of service */
            scoid = cop_master->scoid;

            /* The alias's reference on its master, as the reuse path takes a
             * slot's: none can be added once the master's last drop has run
             * since the scan, and the next search passes it over.
             */
            if (!connect_link_get(cop_master)) {
                vector_rem(newvec, (unsigned) coid);
                spare = cop;
                vec_slocks_unlock(prpc, prps);
                CONNECT_ATTACH_AGAIN();
            }
            connect_alias_chain(cop_master, cop);
        } else {
            /* The reservation taken above for the disconnect notice. */
            if (need_resv) {
                cop->nresv = 1;
                spare_resv = 0;
            }
            if ((scoid = vector_add(&prps->chancons, cop, 1)) == -1) {
                /* Both kept for the retry (a reservation this channel did not
                 * need stays held too, until the attach returns).
                 */
                if (__atomic_exchange_n(&cop->nresv, 0, __ATOMIC_RELAXED))
                    spare_resv = 1;
                vector_rem(newvec, (unsigned) coid);
                spare = cop;

                unsigned grow_past = prps->chancons.nentries;

                vec_slocks_unlock(prpc, prps);

                /* A side channel to its own process took a slot of this vector
                 * too: make it grow past the size seen, or the slot freed above
                 * would count as room.
                 */
                CONNECT_ATTACH_REGROW(
                    &prps->chancons, newvec == &prps->chancons ? grow_past : 1u,
                    &prps->vec_slock);
            }
            cop->next = NULL;
        }
    } else {
        /* link the connection to the global channel queue; the lock is held
         * until cop is whole, so the destroy walk never meets half of it
         */
        kspinlock_lock(&chp->lock);
        if (__atomic_load_n(&chp->destroying, __ATOMIC_ACQUIRE)) {
            kspinlock_unlock(&chp->lock);
            vector_rem(newvec, (unsigned) coid);
            spare = cop;
            vec_slocks_unlock(prpc, prps);
            CONNECT_ATTACH_RETURN(ESRCH);
        }
        LINK2_BEG(((global_channel_t *) chp)->cons, cop, connect_t);
        cop->flags |= RTMUX_FLG_COF_GLOBAL;
    }

    cop->type = TYPE_CONNECTION;
    cop->process = prpc;
    cop->links = 1;
    cop->channel = chp;
    __atomic_store_n(&cop->rights, RTMUX_CAP_ENDPOINT_ALL, __ATOMIC_RELAXED);
    cop->scoid = (uint16_t) scoid;
    cop->infoscoid = -1;
    if (RTMUX_NODE_CMP(kap->nd, RTMUX_LOCAL_NODE) == 0) {
        /* In the remote case we don't know this information at this time. */
        cop->infoscoid = (int16_t) scoid;
    }
    /* Remote IPC service allocates a place to hold remote process info. */
    if ((uint32_t) kap->flags & RTMUX_FLG_COF_NETCON) {
        cop->flags |= COF_NETCON;
        cop->un.remote.coid = (uint32_t) coid;
        cop->un.remote.key = 0; /* no msg_key_data secret yet */
        /* Remote credential fields are supplied by the remote IPC path. */
    } else {
        cop->un.lcl.nd = kap->nd;
        cop->un.lcl.pid = kap->pid;
        cop->un.lcl.chid = kap->chid;
        cop->un.lcl.coid = (uint32_t) coid;
    }
    if (chp->flags & RTMUX_FLG_CHF_GLOBAL)
        kspinlock_unlock(&chp->lock);

    if ((uint32_t) kap->flags & RTMUX_FLG_COF_CLOEXEC) {
        vector_flag(newvec, (unsigned) coid, 1);
    }

    status = (unsigned) coid | (kap->index & RTMUX_SIDE_CHANNEL);
    SETKSTATUS(act, status);

    prpc->nfds++;

    vec_slocks_unlock(prpc, prps);
    CONNECT_ATTACH_RETURN(ENOERROR);
#undef CONNECT_ATTACH_REGROW
#undef CONNECT_ATTACH_AGAIN
#undef CONNECT_ATTACH_RETURN
}


/* _connect_detach — internal variant with explicit process pointer. Used during
 * process teardown when all threads are already dead. Called under the kernel
 * lock (via syscall_priv).
 */
int _connect_detach(process_t *prp, int coid_arg)
{
    connect_t *cop;
    vector_t *vec;
    unsigned coid;
    int server_side;

    vec = ((unsigned) coid_arg & RTMUX_SIDE_CHANNEL) ? &prp->chancons
                                                     : &prp->fdcons;
    coid = (unsigned) coid_arg & ~RTMUX_SIDE_CHANNEL;
    kspinlock_lock(&prp->vec_slock);
    if (!(cop = vector_lookup2(vec, coid)) || cop->type != TYPE_CONNECTION) {
        kspinlock_unlock(&prp->vec_slock);
        return EINVAL;
    }
    server_side = vec == &prp->chancons &&
                  !(cop->flags & RTMUX_FLG_COF_GLOBAL) && cop->channel &&
                  cop->channel->process == prp && coid == cop->scoid;

    /* As ksys_connect_detach: the server's slot goes with its last client
     * reference, never before. Dropping a client's link from here would leave
     * the client holding a connection whose slot is gone, which its last drop
     * (connect_detach) no longer frees.
     */
    if (server_side && __atomic_load_n(&cop->links, __ATOMIC_RELAXED) != 0) {
        kspinlock_unlock(&prp->vec_slock);
        return EINVAL;
    }

    vector_rem(vec, coid);
    if (!server_side)
        process_nfds_dec_locked(prp);
    kspinlock_unlock(&prp->vec_slock);
    if (cop->links == 0) {
        connect_soul_free(prp, cop);
    } else {
        if (!(cop->flags & RTMUX_FLG_COF_GLOBAL)) {
            if (connect_links_drop(cop))
                connect_detach(cop, prp->terming_priority);
        } else if (connect_global_drop(cop)) {
            connect_soul_free(cop->process, cop);
        }
    }

    return EOK;
}

/* Take the slot act's ConnectDetach hid out of its vector, and drop its
 * reference: the last drop sends the disconnect notice (connect_client_drop)
 * or, when the channel is already gone, frees the soul. In-flight sends hold
 * their own references (ksys_msg_sendv).
 */
static void detach_finish(thread_t *act)
{
    process_t *prp = act->process;
    connect_t *cop = act->detach_cop;
    unsigned coid = act->detach_coid;

    kspinlock_lock(&prp->vec_slock);
    vector_rem((coid & RTMUX_SIDE_CHANNEL) ? &prp->chancons : &prp->fdcons,
               coid & ~RTMUX_SIDE_CHANNEL);
    process_nfds_dec_locked(prp);
    act->detach_cop = NULL;
    kspinlock_unlock(&prp->vec_slock);

    if (!(cop->flags & RTMUX_FLG_COF_GLOBAL)) {
        if (connect_client_drop(cop, act->real_priority))
            connect_soul_free(prp, cop);
    } else if (connect_global_drop(cop)) {
        /* Global channels carry no sends (ksys_msg_sendv: ENOSYS), so no
         * sender's reference outlives the fd's: the last drop frees the soul,
         * as the process-exit path (_connect_detach) does.
         */
        connect_soul_free(cop->process, cop);
    }
}

/* Revoke the capability a connection of prp was detached by, or every one
 * naming its coid when that was a plain coid.
 */
static void detach_revoke(process_t *prp,
                          connect_t *cop,
                          uint64_t handle,
                          uint64_t coid)
{
    if (rtmux_cap_generation((rtmux_cap_t) handle) != 0)
        (void) rtmux_cap_revoke(&prp->endpoint_caps, (rtmux_cap_t) handle,
                                NULL);
    else
        endpoint_cap_revoke_coid(cop, coid);
}

static int detach_run(thread_t *act, bool step);

/* Detach a connection id of the calling process (connect_detach kcall).
 *
 * A server's connection is freed here. A client's slot is hidden and the rest
 * left to detach_run, which a restarted call goes straight back to. Parameters:
 *   act : the calling (active) thread
 *   kap : kcall args (coid or endpoint capability)
 * Return value: ENOERROR on success, EINVAL for an id that names no connection
 * (one another thread is detaching included) or a server connection with
 * clients left.
 */
int kdecl ksys_connect_detach(thread_t *act,
                              struct kcall_args_connect_detach *kap)
{
    process_t *prp = act->process;
    connect_t *cop;
    connect_t *cap_cop;
    channel_t *chp;
    vector_t *vec;
    uint64_t coid_context;
    uint64_t handle = kap->coid;
    unsigned coid;
    int cap_pinned = 0;
    int r;

    if (act->detach_cop) {
        /* Made again after a checkpoint, whatever has become of the handle. */
        if (act->detach_handle == handle)
            return detach_run(act, true);
        /* Not this call's: a debugger took act out of that one. */
        (void) detach_run(act, false);
    }

    /* Make sure the connection is valid. */
    rcu_read_lock(&connobj_rcu);
    r = endpoint_cap_pin_context(prp, handle, &coid_context, &cap_cop,
                                 &cap_pinned);
    if (r != EOK) {
        rcu_read_unlock(&connobj_rcu);
        return EINVAL;
    }
    vec = (coid_context & RTMUX_SIDE_CHANNEL) ? &prp->chancons : &prp->fdcons;
    coid = (unsigned) coid_context & ~RTMUX_SIDE_CHANNEL;

    /* Validate and claim under the same vec_slock window so only one detach can
     * claim this slot: later detach/lookup users cannot find this reference. A
     * client's slot is hidden rather than removed. The wakes below go by coid
     * and can restart this call, so the coid may not name a sibling's new
     * connection before they are done (detach_finish removes the slot). A
     * server's slot has no client reference left, so nobody is blocked on it
     * and it is removed at once.
     */
    kspinlock_lock(&prp->vec_slock);
    if (!(cop = vector_lookup2(vec, coid)) || cop->type != TYPE_CONNECTION ||
        (cap_cop && cap_cop != cop) ||
        ((chp = cop->channel) && chp->process == prp &&
         !(cop->flags & RTMUX_FLG_COF_GLOBAL) &&
         coid_context == (cop->scoid | RTMUX_SIDE_CHANNEL) &&
         cop->links != 0)) {
        kspinlock_unlock(&prp->vec_slock);
        if (cap_pinned)
            (void) rtmux_cap_unpin(&prp->endpoint_caps, (rtmux_cap_t) handle);
        rcu_read_unlock(&connobj_rcu);
        return EINVAL;
    }
    bool server_side = vec == &prp->chancons && chp && chp->process == prp &&
                       !(cop->flags & RTMUX_FLG_COF_GLOBAL) &&
                       coid == cop->scoid;
    if (server_side) {
        vector_rem(vec, (unsigned) coid);
    } else {
        vector_hide(vec, coid);
        act->detach_handle = handle;
        act->detach_coid = (uint32_t) coid_context;
        act->detach_tid = act->detach_vtid = 0;
        act->detach_cop = cop;
    }
    kspinlock_unlock(&prp->vec_slock);
    if (cap_pinned)
        (void) rtmux_cap_unpin(&prp->endpoint_caps, (rtmux_cap_t) handle);
    rcu_read_unlock(&connobj_rcu);

    if (server_side) {
        detach_revoke(prp, cop, handle, coid_context);
        /* Unpublished from prp's vec above; just recycle it. */
        connect_soul_free(prp, cop);
        SETKSTATUS(act, 0);
        return ENOERROR;
    }
    return detach_run(act, true);
}

/* Wake the threads blocked on the coid act has hidden, then free its slot and
 * reference. With step there is a checkpoint at each thread looked at; the call
 * made again goes on from there.
 */
static int detach_run(thread_t *act, bool step)
{
    process_t *prp = act->process;
    connect_t *cop = act->detach_cop;
    uint64_t coid_context = act->detach_coid;
    unsigned coid = act->detach_coid & ~RTMUX_SIDE_CHANNEL;

    if (step)
        inject_detach_window(prp, false);

    /* unblock any other threads that are blocked on the same connection with
     * EBADF we don't need to check for scoid because scoid can not be in
     * send/reply queues. COF_NETCON connections store the local coid in
     * args.ms.coid.
     */
    if (prp->num_active_threads > 1) {
        int tid;

        for (tid = act->detach_tid; tid < prp->threads.nentries; tid++) {
            thread_t *thp;
            connect_t *bcop;

            act->detach_tid = (uint16_t) tid;
            if (step) {
                KSYS_PREEMPT(act, ENOERROR);
            }

            /* Snapshot thp->blocked_on once and NULL-guard the dereferences
             * below. thp can transition out of STATE_SEND/REPLY/RECEIVE between
             * our state check and the blocked_on deref, which would otherwise
             * fault on a NULL blocked_on. Guarding the deref skips threads in
             * transitional states; force_ready'ing them isn't necessary anyway
             * (they'll see EBADF on their next kcall via the channel teardown
             * path).
             */
            if (!(thp = vector_lookup(&prp->threads, (unsigned) tid))) {
                continue;
            }
            bcop = thp->blocked_on;
            if (!bcop) {
                continue;
            }
            if (((thp->args.ms.coid == coid_context) &&
                 (thp->state == STATE_SEND || (thp->state == STATE_REPLY &&
                                               !(bcop->flags & COF_NETCON)))) ||
                (thp->state == STATE_RECEIVE &&
                 thp->args.ri.id == coid_context &&
                 bcop->type == TYPE_CONNECTION &&
                 (bcop->flags & RTMUX_FLG_COF_GLOBAL))) {
                force_ready(thp, EBADF);
                if (step)
                    inject_detach_window(prp, true);
            }
        }
        act->detach_tid = UINT16_MAX; /* past every thread */
    }
    if (cop->flags & COF_NETCON) {
        int i;
        unsigned prio;
        thread_t *thp;

        unsigned limit =
            __atomic_load_n(&vthread_vector.nentries, __ATOMIC_ACQUIRE);
        for (i = act->detach_vtid; (unsigned) i < limit; ++i) {
            vthread_t *vthp;

            act->detach_vtid = (uint16_t) i;
            if (step) {
                KSYS_PREEMPT(act, ENOERROR);
            }
            kspinlock_lock(&vthread_slock);
            if (remote_ipc.prp != act->process || !remote_ipc.chp ||
                __atomic_load_n(&remote_ipc.chp->destroying,
                                __ATOMIC_ACQUIRE)) {
                kspinlock_unlock(&vthread_slock);
                break; /* The destroying service owns its remaining slots. */
            }
            vthp = vector_lookup(&vthread_vector, (unsigned) i);
            if (vthp && vthp->args.ms.coid == coid_context &&
                (vthp->state == STATE_SEND || vthp->state == STATE_REPLY)) {
                connect_t *blocked = vthp->blocked_on;
                if (blocked == cop ||
                    (blocked && (blocked->flags & COF_VCONNECT) &&
                     blocked->un.lcl.cop == cop)) {
                    vthp = vector_rem(&vthread_vector, (unsigned) i);
                    ++service_retire_pins;
                } else
                    vthp = NULL;
            } else {
                vthp = NULL;
            }
            kspinlock_unlock(&vthread_slock);
            if (!vthp)
                continue;
            /* Removal transfers retirement to the completing wake or replay. */
            atomic_clr(&vthp->flags, RTMUX_FLG_THR_KILLSELF);
            force_ready(vthp, EBADF | _FORCE_RETIRE_VTHREAD | _FORCE_SET_ERROR);
        }

        /* Connect detach notification for the remote IPC service. */
        channel_t *service = NULL;

        /* A channel destroy clears cop->channel at any moment: read it once. No
         * checkpoint lies between here and the last use of target.
         */
        channel_t *target = __atomic_load_n(&cop->channel, __ATOMIC_ACQUIRE);
        kspinlock_lock(&vthread_slock);
        if (act->process == remote_ipc.prp && remote_ipc.chp &&
            !__atomic_load_n(&remote_ipc.chp->destroying, __ATOMIC_ACQUIRE) &&
            ((target && target->process != act->process) ||
             cop->scoid != coid)) {
            service = remote_ipc.chp;
            ++service_retire_pins;
        }
        kspinlock_unlock(&vthread_slock);

        /* Once admission closes, channel destruction drains the service's real
         * NETCON reply waiters while the queue identity is still live.
         */
        if (service) {
            prio = act->priority;
            /* A global channel has no server process: no reply waiter. */
            if (target && target->process) {
                for (i = 0; i < target->process->threads.nentries; ++i) {
                    thp =
                        vector_lookup(&target->process->threads, (unsigned) i);
                    if ((thp) && (thp->state == STATE_REPLY) &&
                        (thp->blocked_on == cop)) {
                        if (prio > thp->priority) {
                            prio = thp->priority;
                        }
                        force_ready(thp, ESRCH | _FORCE_NO_UNBLOCK);
                    }
                }
            }
            notification_deliver(service, prio, _NOTIFICATION_CODE_NET_DETACH,
                                 coid_context, 0, 0, NULL);
            kspinlock_lock(&vthread_slock);
            --service_retire_pins;
            kspinlock_unlock(&vthread_slock);
        }
    }

    detach_revoke(prp, cop, act->detach_handle, coid_context);
    detach_finish(act);

    SETKSTATUS(act, 0);

    return ENOERROR;
}

/* Finish the detach thp has begun and will not be back for, without a
 * checkpoint. Called with no lock held, by thp itself or by an exit or exec
 * that has stamped it dead (exit_destroy_threads).
 */
void connect_detach_complete(thread_t *thp)
{
    (void) detach_run(thp, false);
}

/* Report information about the next server connection (connect_server_info
 * kcall).
 *
 * Searches a process's fd then side-channel vectors from the given coid for a
 * connection, optionally filling a _server_info, and returns the coid it found.
 * Parameters:
 *   act : the calling (active) thread
 *   kap : kcall args (target pid, starting coid, optional info buffer)
 * Return value: ENOERROR on success (coid in KSTATUS); an errno on failure.
 */
int kdecl ksys_connect_server_info(thread_t *act,
                                   struct kcall_args_connect_server_info *kap)
{
    process_t *prp;
    vector_t *vec;
    connect_t *cop;
    connect_t *cap_cop;
    channel_t *chp;
    unsigned coid;
    rtmux_cap_t endpoint_cap;
    unsigned flags;
    struct _server_info info;
    bool prp_rcu; /* whether we hold a process_rcu section on prp */
    bool exact_context;
    bool exact_side_channel;
    uint64_t coid_context;
    int cap_pinned = 0;

    if (kap->pid == act->process->pid) {
        prp = act->process;
        prp_rcu = false;
    } else if (kap->pid) {
        if (!(act->process->priv_caps & RTMUX_PRIV_CAP_PROCESS))
            return EPERM;
        prp = lookup_pid_rcu(kap->pid);
        prp_rcu = true;
        if (!prp) {
            rcu_read_unlock(&process_rcu);
            return EPERM;
        }
    } else {
        prp = act->process;
        prp_rcu = false;
    }
    exact_context = rtmux_cap_generation((rtmux_cap_t) kap->coid) != 0;
    rcu_read_lock(&connobj_rcu);
    if (endpoint_cap_pin_context(prp, kap->coid, &coid_context, &cap_cop,
                                 &cap_pinned) != EOK) {
        rcu_read_unlock(&connobj_rcu);
        if (prp_rcu)
            rcu_read_unlock(&process_rcu);
        return EBADF;
    }
    exact_side_channel = (coid_context & RTMUX_SIDE_CHANNEL) != 0;

    /* Hold prp->vec_slock for the search + flag/cop reads. Releases before the
     * user copy-out — once we've captured all _server_info scalar fields
     * locally, the vec ops are done. After release, the user copy may fault —
     * user_slice_put does that outside the lock.
     */
    kspinlock_lock(&prp->vec_slock);

    /* Get correct connection vector. */
    vec = (coid_context & RTMUX_SIDE_CHANNEL) ? &prp->chancons : &prp->fdcons;
    coid = (unsigned) coid_context & ~RTMUX_SIDE_CHANNEL;

    if (exact_context) {
        cop = vector_lookup2(vec, coid);
        if (!cop || cap_cop != cop || cop->type != TYPE_CONNECTION) {
            kspinlock_unlock(&prp->vec_slock);
            if (cap_pinned)
                (void) rtmux_cap_unpin(&prp->endpoint_caps,
                                       (rtmux_cap_t) kap->coid);
            rcu_read_unlock(&connobj_rcu);
            if (prp_rcu)
                rcu_read_unlock(&process_rcu);
            return EBADF;
        }
        chp = cop->channel;
        if ((chp && chp->process == prp && coid == cop->scoid &&
             vec == &prp->chancons) ||
            (!chp && !kap->info)) {
            kspinlock_unlock(&prp->vec_slock);
            if (cap_pinned)
                (void) rtmux_cap_unpin(&prp->endpoint_caps,
                                       (rtmux_cap_t) kap->coid);
            rcu_read_unlock(&connobj_rcu);
            if (prp_rcu)
                rcu_read_unlock(&process_rcu);
            return EBADF;
        }
        goto found;
    }

    /* Search for next connection (making sure to avoid server connections). */
    chp = NULL;
    for (;;) {
        while ((cop = vector_search(vec, coid, &coid))) {
            if (cop->type == TYPE_CONNECTION &&
                !((chp = cop->channel) && chp->process == prp &&
                  coid == cop->scoid && vec == &prp->chancons)) {
                /* Only report connection if channel is valid or info is
                 * requested
                 */
                if (chp || kap->info) {
                    break;
                }
            }
            coid++;
        }

        if (cop) {
            if (exact_context &&
                (coid != (((unsigned) coid_context) & ~RTMUX_SIDE_CHANNEL) ||
                 exact_side_channel != (vec == &prp->chancons) ||
                 (cap_cop && cap_cop != cop))) {
                kspinlock_unlock(&prp->vec_slock);
                if (cap_pinned)
                    (void) rtmux_cap_unpin(&prp->endpoint_caps,
                                           (rtmux_cap_t) kap->coid);
                rcu_read_unlock(&connobj_rcu);
                if (prp_rcu)
                    rcu_read_unlock(&process_rcu);
                return EBADF;
            }
            break;
        }

        if (vec == &prp->fdcons) {
            if (exact_context) {
                kspinlock_unlock(&prp->vec_slock);
                if (cap_pinned)
                    (void) rtmux_cap_unpin(&prp->endpoint_caps,
                                           (rtmux_cap_t) kap->coid);
                rcu_read_unlock(&connobj_rcu);
                if (prp_rcu)
                    rcu_read_unlock(&process_rcu);
                return EBADF;
            }
            vec = &prp->chancons;
            coid = 0;
        } else {
            /* No more connections found */
            kspinlock_unlock(&prp->vec_slock);
            if (cap_pinned)
                (void) rtmux_cap_unpin(&prp->endpoint_caps,
                                       (rtmux_cap_t) kap->coid);
            rcu_read_unlock(&connobj_rcu);
            if (prp_rcu)
                rcu_read_unlock(&process_rcu);
            return EINVAL;
        }
    }

found:
    /* save flags for later */
    flags = VECAND(VEC(vec, coid), 2) ? RTMUX_FLG_COF_CLOEXEC : 0;
    if (!chp) {
        flags |= RTMUX_FLG_COF_DEAD;
    }
    /* Was it from the side channel vector? */
    if (vec == &prp->chancons) {
        coid |= RTMUX_SIDE_CHANNEL;
    }
    endpoint_cap = 0;
    if (kap->info) {
        if (rtmux_cap_get_or_alloc_context(&prp->endpoint_caps, cop,
                                           (uint64_t) coid, cop->rights,
                                           &endpoint_cap) != EOK) {
            kspinlock_unlock(&prp->vec_slock);
            if (cap_pinned)
                (void) rtmux_cap_unpin(&prp->endpoint_caps,
                                       (rtmux_cap_t) kap->coid);
            rcu_read_unlock(&connobj_rcu);
            if (prp_rcu)
                rcu_read_unlock(&process_rcu);
            return ENOSPC;
        }
        if (cop->cap == 0)
            cop->cap = endpoint_cap;
    }
    if (kap->info) {
        memset(&info, 0, sizeof(info));
        if (cop->flags & COF_NETCON) {
            info.nd = cop->un.remote.nd;
            info.pid = cop->un.remote.pid;
            info.chid = -1;
        } else {
            info.nd = cop->un.lcl.nd;
            info.pid = cop->un.lcl.pid;
            info.chid = (int32_t) cop->un.lcl.chid;
        }
        if (cop->flags & COF_VCONNECT) {
            info.scoid = (int32_t) ((unsigned) cop->un.lcl.cop->infoscoid |
                                    RTMUX_SIDE_CHANNEL);
        } else {
            info.scoid =
                (int32_t) ((unsigned) cop->infoscoid | RTMUX_SIDE_CHANNEL);
        }
        info.coid = (int32_t) coid;
        info.flags = (uint16_t) flags;
        info.endpoint_cap = endpoint_cap;
        info.endpoint_rights = cop->rights;
    }

    kspinlock_unlock(&prp->vec_slock);
    if (cap_pinned)
        (void) rtmux_cap_unpin(&prp->endpoint_caps, (rtmux_cap_t) kap->coid);
    rcu_read_unlock(&connobj_rcu);
    if (prp_rcu)
        rcu_read_unlock(&process_rcu);

    if (kap->info && user_slice_put(act, kap->info, &info, sizeof(info)))
        return EFAULT;

    SETKSTATUS(act, coid);
    return ENOERROR;
}



/* Report credential/identity information about a connection's client
 * (connect_client_info kcall).
 *
 * With scoid == -1 the caller's own process is described; otherwise the
 * side-channel connection identified by scoid is looked up and its client
 * process is described. Fills the caller's _client_info including the
 * credential block (clamped to the requested ngroups). Parameters:
 *   act : the calling (active) thread
 *   kap : kcall args (scoid, info buffer, requested ngroups)
 * Return value: EOK on success; ESRCH when the connection's client is gone (its
 * last client reference was dropped, with or without a disconnect notice, and
 * the server has not detached the scoid yet); another errno on failure.
 *
 * Lifetime: cop->process is read once, under vec_slock, and the client's pid,
 * flags and credential are copied into a local _client_info before the read
 * sections end, with no preemption point between (the credential under
 * cred_slock). The connobj_rcu section keeps cop from being recycled by a
 * concurrent ConnectDetach of the scoid. The client is kept by its process exit
 * order: the exit clears cop->process (connect_detach, connect_client_drop)
 * before process_destroy unpublishes the process, and process_destroy waits for
 * an RCU-sched grace period before it drops the credential and frees the
 * process. A non-NULL cop->process read here was therefore read inside a
 * section that grace period waits for. The user copy runs only after the
 * sections end, from the local copy. Every client-side last drop clears
 * cop->process too (connect_client_drop), including a close on a channel
 * without CHF_DISCONNECT and the reference of a sender killed by process exit,
 * so a connection that outlives its client never names the freed process.
 */
int kdecl ksys_connect_client_info(thread_t *act,
                                   struct kcall_args_connect_client_info *kap)
{
    process_t *self = act->process;
    process_t *prp = self;
    connect_t *cop = NULL;
    channel_t *chp;
    client_info_t ci;
    credential_t *crp;
    struct _cred_info *cip;
    struct user_slice ci_slice;
    unsigned ngroups;
    unsigned scoid = (unsigned) kap->scoid & ~RTMUX_SIDE_CHANNEL;
    bool netcon;
    int err = EOK;

    /* Probe the buffer before the read sections: a fault there must not land
     * inside them.
     */
    if (kap->info && user_slice_init(act, kap->info, sizeof(ci), sizeof(ci),
                                     USER_SLICE_WR, &ci_slice))
        return EFAULT;

    rcu_read_lock(&connobj_rcu);
    rcu_read_lock(&process_rcu);

    /* If scoid is -1 it get info on calling process */
    if (kap->scoid != -1) {
        /* vector_lookup on chancons under vec_slock so the cop pointer can't be
         * vector_rem'd between lookup and the reads of its fields.
         */
        kspinlock_lock(&self->vec_slock);
        if (((unsigned) kap->scoid & RTMUX_SIDE_CHANNEL) == 0 ||
            !(cop = vector_lookup(&self->chancons, scoid)) ||
            (cop->type != TYPE_CONNECTION) || !(chp = cop->channel) ||
            chp->process != self || cop->scoid != scoid) {
            kspinlock_unlock(&self->vec_slock);
            err = EINVAL;
            goto out;
        }
        prp = __atomic_load_n(&cop->process, __ATOMIC_ACQUIRE);
        kspinlock_unlock(&self->vec_slock);
        if (!prp) {
            err = ESRCH;
            goto out;
        }
    }

    if (!kap->info)
        goto out;

    memset(&ci, 0, sizeof(ci));
    netcon = cop && (cop->flags & COF_NETCON) != 0;
    if (netcon) {
        ci.nd = cop->un.remote.nd;
        ci.pid = cop->un.remote.pid;
        ci.sid = 0; /* sid dropped — see comment below */
        ci.flags = cop->un.remote.flags;
    } else {
        /* RTMux no longer bundles POSIX session info into _client_info: the
         * kernel doesn't know about sessions any more (they live in
         * root_process_t, roottask side). Servers that genuinely need the
         * caller's session id should ask roottask directly via a
         * proc_get_session(client_pid) message — only tty drivers actually
         * care. See doc/md/rtmux_signal_removal.md for the matching argument
         * re: signal-related fields.
         */
        ci.nd = RTMUX_LOCAL_NODE;
        ci.pid = prp->pid;
        ci.sid = 0;
        ci.flags = 0;
        if (prp->flags & RTMUX_FLG_PROC_STOPPED) {
            ci.flags |= RTMUX_FLG_CI_STOPPED;
        }
    }

    /* cred_set frees a credential on its last unlink without a grace period, so
     * a client changing its ids would free the one being copied: snapshot it
     * under cred_slock, as kext_cred_get does.
     */
    kspinlock_lock(&cred_slock);
    crp = netcon ? cop->un.remote.cred : prp->cred;
    if (!crp) {
        /* Not a complete connection yet!! */
        kspinlock_unlock(&cred_slock);
        err = EINVAL;
        goto out;
    }
    cip = &crp->info;
    ngroups = min_uint((unsigned) kap->ngroups, cip->ngroups);
    memcpy(&ci.cred, cip,
           offsetof(struct _cred_info, grouplist) +
               ngroups * sizeof(ci.cred.grouplist[0]));
    /* If users passes 0 for number of groups, return the count */
    ci.cred.ngroups = (kap->ngroups) ? ngroups : cip->ngroups;
    kspinlock_unlock(&cred_slock);

out:
    rcu_read_unlock(&process_rcu);
    rcu_read_unlock(&connobj_rcu);
    if (err == EOK && kap->info && user_slice_copyout(&ci_slice, &ci))
        err = EFAULT;
    return err;
}


/* Get and optionally modify a connection's flags (connect_flags kcall).
 *
 * Returns the previous CLOEXEC state, updates it when selected and revokes the
 * send right when REVOKE_SEND is selected. Unknown flag bits give EINVAL.
 * Parameters:
 *   act : the calling (active) thread
 *   kap : kcall args (target pid, coid, mask, bits)
 * Return value: ENOERROR on success (old flags in KSTATUS); an errno on
 * failure.
 */
int kdecl ksys_connect_flags(thread_t *act,
                             struct kcall_args_connect_flags *kap)
{
    process_t *prp;
    vector_t *vec;
    void *ptr;
    connect_t *cap_cop;
    connect_t *cop;
    unsigned old;
    unsigned coid;
    uint64_t coid_context;
    int cap_pinned = 0;
    bool prp_rcu;

    if (((uint32_t) kap->mask | (uint32_t) kap->bits) &
        ~RTMUX_CONNECT_FLAGS_ALL)
        return EINVAL;

    if (kap->pid == act->process->pid) {
        prp = act->process;
        prp_rcu = false;
    } else if (kap->pid) {
        prp = lookup_pid_rcu(kap->pid);
        prp_rcu = true;
        if (!prp) {
            rcu_read_unlock(&process_rcu);
            return EPERM;
        }
        if (prp != act->process) {
            rcu_read_unlock(&process_rcu);
            return EPERM;
        }
    } else {
        prp = act->process;
        prp_rcu = false;
    }

    if (prp != act->process)
        return EPERM;

    rcu_read_lock(&connobj_rcu);
    if (endpoint_cap_pin_context(prp, kap->coid, &coid_context, &cap_cop,
                                 &cap_pinned) != EOK) {
        rcu_read_unlock(&connobj_rcu);
        if (prp_rcu)
            rcu_read_unlock(&process_rcu);
        return EBADF;
    }
    /* Lookup connect. */
    vec = (coid_context & RTMUX_SIDE_CHANNEL) ? &prp->chancons : &prp->fdcons;
    coid = (unsigned) coid_context & ~RTMUX_SIDE_CHANNEL;

    /* vec slot read + flag mutation under prp->vec_slock so a concurrent
     * ksys_connect_detach can't vector_rem the slot between our read and the
     * vector_flag write.
     */
    kspinlock_lock(&prp->vec_slock);
    if (coid >= vec->nentries || VECAND(ptr = VEC(vec, coid), 1) ||
        !(cop = VECAND(ptr, ~3UL)) || (cap_cop && cap_cop != cop) ||
        cop->type != TYPE_CONNECTION) {
        kspinlock_unlock(&prp->vec_slock);
        if (cap_pinned)
            (void) rtmux_cap_unpin(&prp->endpoint_caps,
                                   (rtmux_cap_t) kap->coid);
        rcu_read_unlock(&connobj_rcu);
        if (prp_rcu)
            rcu_read_unlock(&process_rcu);
        return EBADF;
    }

    old = VECAND(ptr, 2) ? RTMUX_FLG_COF_CLOEXEC : 0;


    if ((uint32_t) kap->mask & RTMUX_FLG_COF_CLOEXEC) {
        vector_flag(vec, coid,
                    ((uint32_t) kap->bits & RTMUX_FLG_COF_CLOEXEC) ? 1 : 0);
    }
    if ((uint32_t) kap->mask & RTMUX_FLG_COF_REVOKE_SEND) {
        /* One-way clear of the connection's send right (see
         * RTMUX_FLG_COF_REVOKE_SEND). The send hot path (fastmsg.c) and the
         * sigevent delivery path (event.c) read cop->rights locklessly, so
         * clear it with an atomic; cop is held live under prp->vec_slock here.
         */
        (void) __atomic_and_fetch(&cop->rights,
                                  ~(uint32_t) RTMUX_CAP_ENDPOINT_SEND,
                                  __ATOMIC_RELAXED);
    }
    kspinlock_unlock(&prp->vec_slock);
    if (cap_pinned)
        (void) rtmux_cap_unpin(&prp->endpoint_caps, (rtmux_cap_t) kap->coid);
    rcu_read_unlock(&connobj_rcu);
    if (prp_rcu)
        rcu_read_unlock(&process_rcu);

    SETKSTATUS(act, old);
    return ENOERROR;
}
