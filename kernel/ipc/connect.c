/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <core/globals.h>
#include <user-slice.h>
#include <sys/procmsg.h>

/* Revoke every cap naming "object" in every process table before its soul is
 * recycled: a cap may have been IPC-transferred away from the owner.
 *
 * Each process is pinned under process_vector_slock and scanned unlocked, so
 * the O(nslots^2) revoke runs with interrupts on. The pin holds off
 * kext_process_destroy's free (process_wait_unpinned), and removal leaves a
 * hole without shifting indices, so the walk covers what a locked walk would.
 *
 * rtmux_cap_sweep_begin refuses transfers of such a cap for the walk, else one
 * could move from a table still to come into one already done; the walk has no
 * preemption point, so this hart stays the sweeper. A failed pin only skips a
 * process with no live caps (dying past pid clear, or not yet created; EAGAIN
 * is unreachable). Callers guarantee no new cap can be minted (object
 * unpublished).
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

/* Guard on cop, not cop->process: the DISCONNECT path clears cop->process while
 * the soul lives on, and its free must still revoke by object pointer. Callers
 * have unpublished cop, so no minter can observe it.
 */
void endpoint_cap_revoke_if_present(connect_t *cop)
{
    if (!cop)
        return;
    cap_revoke_object_all_tables(cop);
    cop->cap = 0;
}

/* Release cop's disconnect-notice reservation. The client's post-delivery
 * release races the server's final free; only the caller clearing nresv
 * releases the soul.
 */
void connect_unreserve(connect_t *cop)
{
    if (cop && __atomic_exchange_n(&cop->nresv, 0, __ATOMIC_ACQ_REL))
        object_unreserve(&notification_souls);
}

/* Every post-publication free of a connect_t goes through connect_soul_free:
 * drain connobj_rcu readers, revoke every cap naming it in every table, then
 * free. Only a never-published cop from connect_attach is freed directly.
 * connect_soul_finish is the part after the grace period, for batch callers.
 */
static void connect_soul_finish(process_t *prp, connect_t *cop)
{
    connect_unreserve(cop);
    endpoint_cap_revoke_if_present(cop);
    object_free(prp, &connect_souls, cop);
}

void connect_soul_free(process_t *prp, connect_t *cop)
{
    /* The drain also covers a client detach about to deliver with nresv. */
    rcu_sched_synchronize();
    connect_soul_finish(prp, cop);
}

/* Reap dead connections of server prps on local channels with no disconnect
 * notice, which nobody else detaches before channel destroy (an attach/detach
 * loop would fill chancons). A drop only bumps reclaim_gen; each attach reaps
 * up to CONNECT_RECLAIM_MAX in CONNECT_RECLAIM_SCAN slots from where the last
 * stopped, until a full pass begun after the latest known drop finds none, so
 * no drop is lost. A slot is taken only while it names a connection with no
 * client reference; connect_reap_claim settles races with destroy and detach.
 *
 * Souls are freed after a deferred grace period. Once CONNECT_RECLAIM_SYNC are
 * pending this pass starts one and waits for it up to CONNECT_RECLAIM_WAIT_NS
 * (an attach that restarts makes another pass, with a budget of its own): a
 * hart held in a long kernel call would otherwise hold the attach of every
 * client of every server. Past that the souls wait for any later grace-period
 * wait, which on an idle system may be long in coming, unless
 * CONNECT_RECLAIM_BACKLOG are waiting, when the attach waits out the grace
 * period it started. That threshold is advisory, not a bound: it is checked
 * after the claim, so attaches on several harts at once each add their batch
 * past it, and the wait frees only what its take found on the list, which
 * another hart's wait may have taken first and then given back. A reaped scoid
 * is reused at once, so a server that tracks connections by scoid must ask for
 * the notice.
 */
#define CONNECT_RECLAIM_MAX 8
#define CONNECT_RECLAIM_SCAN 64
#define CONNECT_RECLAIM_SYNC 4
#define CONNECT_RECLAIM_BACKLOG 64
#define CONNECT_RECLAIM_WAIT_NS 50000ULL

static unsigned connect_reclaim_waiting; /* deferred, not yet freed */

/* Already uncharged at the claim; the server may be gone by now. */
static void connect_reclaim_free(struct rcu_head *head)
{
    connect_t *cop = (connect_t *) ((char *) head - offsetof(connect_t, rcu));

    connect_soul_finish(NULL, cop);
    __atomic_sub_fetch(&connect_reclaim_waiting, 1, __ATOMIC_RELEASE);
}

/* Free the souls waiting for a grace period if one ends within
 * CONNECT_RECLAIM_WAIT_NS; else they go back to wait for a later one. With
 * CONNECT_RECLAIM_BACKLOG waiting this attach waits out the grace period it
 * started, and frees the records its take found on the list.
 */
static void __attribute__((noinline, cold)) connect_reclaim_flush(void)
{
    struct rcu_sched_grace gp;

    if (rcu_sched_try_synchronize(CONNECT_RECLAIM_WAIT_NS, &gp))
        return;
    if (__atomic_load_n(&connect_reclaim_waiting, __ATOMIC_ACQUIRE) >=
        CONNECT_RECLAIM_BACKLOG)
        rcu_sched_finish(&gp);
    else
        rcu_sched_abandon(&gp);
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

    /* A full pass found no more; a later drop counts past reclaim_pass. */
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
        connect_reclaim_flush();
}

static void endpoint_cap_revoke_coid(connect_t *cop, uint64_t coid)
{
    /* Read once (a last drop clears it); it outlives this RCU-sched kcall. */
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

/* Pointer order avoids AB/BA between attaches with swapped roles; lock_debug
 * permits same-class distinct-instance nesting.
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

/* connect_attach kcall: reuse a shareable connection or publish a new one in
 * the client's vector and the server's chancons. coid in KSTATUS.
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
    uint32_t sgen = 0;       /* a network connection's: remote_ipc.gen */

    /* An unpublished soul needs none of connect_soul_free's steps. */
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

    /* Vector growth and soul/reservation allocation run with every lock
     * dropped; the attach then restarts from the channel lookup (checks and
     * reuse search redone). The server stays pinned; a remote attach gives up
     * if the service changed.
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

    /* Locks: vec_slocks_lock(prpc, prps) for fdcons/chancons;
     * global_channel_slock only across the global lookup, dropped before
     * vec_slocks_lock (no PROCVEC nesting); cop_master->lock for the alias
     * chain; a global chp->lock around the cons insertion, with ->destroying
     * tested under it (this RCU-sched kcall keeps chp allocated).
     */
    prpc = act->process;

    /* RTMUX_PRIV_CAP_SYSTEM exempts from RLIMIT_NOFILE; a loading child holds
     * every cap transiently, so exclude that window.
     */
    special = (prpc->priv_caps & RTMUX_PRIV_CAP_SYSTEM) != 0 &&
              !(prpc->flags & RTMUX_FLG_PROC_LOADING) && !kap->flags;

    if ((uint32_t) kap->flags & ~RTMUX_CONNECT_ATTACH_FLAGS_ALL) {
        CONNECT_ATTACH_RETURN(EINVAL);
    }

    /* Side channels always get the first free index: no other bit allowed. */
    if (kap->index & RTMUX_SIDE_CHANNEL) {
        if (kap->index != RTMUX_SIDE_CHANNEL)
            CONNECT_ATTACH_RETURN(EINVAL);
    } else if (kap->index >= prpc->rlimit_vals_soft[RLIMIT_NOFILE]) {
        CONNECT_ATTACH_RETURN(EINVAL);
    }

    /* '>' leaves room for the proc channel connection counted in nfds. */
    if (!special && prpc->nfds > prpc->rlimit_vals_soft[RLIMIT_NOFILE]) {
        CONNECT_ATTACH_RETURN(EMFILE);
    }
    if (RTMUX_NODE_CMP(kap->nd, RTMUX_LOCAL_NODE) != 0) {
        /* This kcall is an RCU-sched section up to the pin, and process destroy
         * waits a grace period before clearing the pid and freeing, so prps
         * stays allocated; process_pin refuses a cleared pid.
         */
        prps = __atomic_load_n(&remote_ipc.prp, __ATOMIC_ACQUIRE);
        if (!prps || (chp = remote_ipc.chp) == 0) {
            CONNECT_ATTACH_RETURN(EREMOTE);
        }
        inject_remote_pin_window(prpc, prps);

        /* Pinned, as its vector may be grown with no lock held. */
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

        /* A per-process lookup is deferred into the vec_slocks window. */
        kspinlock_lock(&global_channel_slock);
        chp = vector_lookup(vec, chid);
        if (!chp || chp->type != TYPE_CHANNEL) {
            kspinlock_unlock(&global_channel_slock);
            CONNECT_ATTACH_RETURN(ESRCH);
        }

        /* A gated channel admits only holders of a live cap over its object
         * (object match: a transferred cap has a receiver-local id). The scan
         * is bounded by the fixed endpoint-cap slot count.
         */
        if (((global_channel_t *) chp)->required_cap != 0 &&
            !rtmux_cap_has_object(&prpc->endpoint_caps, chp,
                                  RTMUX_CAP_ENDPOINT_SEND)) {
            kspinlock_unlock(&global_channel_slock);
            CONNECT_ATTACH_RETURN(EPERM);
        }
        kspinlock_unlock(&global_channel_slock);
    }

common:
    if (prps->flags & (RTMUX_FLG_PROC_TERMING | RTMUX_FLG_PROC_ZOMBIE |
                       RTMUX_FLG_PROC_COREDUMP)) {
        CONNECT_ATTACH_RETURN(ENXIO);
    }

    /* Outside the vec_slocks: it may wait for a grace period. */
    if (!remote && !chid_is_global)
        connect_reclaim_dead(prps);

    newvec =
        (kap->index & RTMUX_SIDE_CHANNEL) ? &prpc->chancons : &prpc->fdcons;

    /* The pass that holds its connection's soul is the one that publishes. */
    if (spare && (remote || chid_is_global))
        inject_attach_publish_window(prpc);

    /* Held over search and publish so they are atomic. */
    vec_slocks_lock(prpc, prps);

    /* A destroy flags the service slot under this lock even while the queue
     * identity stays published for reply waiters.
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

    /* The registration a network connection is attached under, read again under
     * the lock that registration and its end take: a service gone since the
     * check above leaves 0, which none matches. Read here, where only the
     * vec_slocks are held: a global channel's lock, taken below, ranks above
     * vthread_slock.
     */
    if ((uint32_t) kap->flags & RTMUX_FLG_COF_NETCON) {
        kspinlock_lock(&vthread_slock);
        sgen = remote_ipc.prp == prpc && remote_ipc.chp &&
                       !__atomic_load_n(&remote_ipc.chp->destroying,
                                        __ATOMIC_ACQUIRE)
                   ? remote_ipc.gen
                   : 0;
        kspinlock_unlock(&vthread_slock);
    }

    /* Authoritative check, under the vec_slock every nfds change holds. */
    if (!special && prpc->nfds > prpc->rlimit_vals_soft[RLIMIT_NOFILE]) {
        vec_slocks_unlock(prpc, prps);
        CONNECT_ATTACH_RETURN(EMFILE);
    }

    /* Per-process lookup; global and remote paths set chp already. */
    if (!chp) {
        chp = vector_lookup(vec, chid);
        if (!chp || chp->type != TYPE_CHANNEL) {
            vec_slocks_unlock(prpc, prps);
            CONNECT_ATTACH_RETURN(ESRCH);
        }
    }

    /* A dying global channel takes no new reference. */
    if (chid_is_global && __atomic_load_n(&chp->destroying, __ATOMIC_ACQUIRE)) {
        vec_slocks_unlock(prpc, prps);
        CONNECT_ATTACH_RETURN(ESRCH);
    }

    /* The remote IPC service uses this to prevent connection sharing. */
    if (((uint32_t) kap->flags &
         (RTMUX_FLG_COF_NOSHARE | RTMUX_FLG_COF_NETCON)) == 0) {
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
                        if ((kap->index & RTMUX_SIDE_CHANNEL) == 0 &&
                            !special &&
                            (unsigned) coid >=
                                prpc->rlimit_vals_soft[RLIMIT_NOFILE]) {
                            vector_rem(newvec, (unsigned) coid);
                            vec_slocks_unlock(prpc, prps);
                            CONNECT_ATTACH_RETURN(EMFILE);
                        }

                        /* links may have reached 0 since the scan (a detach
                         * drops after leaving vec_slock); sharing a dead cop
                         * would fail every send. Undo and keep looking.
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

    /* A new connection: its soul and, for CHF_DISCONNECT, the notice's soul (so
     * teardown cannot lose it to allocation failure) are taken with the
     * vec_slocks dropped (a growing pool must not run with interrupts off),
     * then the attach is redone.
     */
    bool need_resv = !(chp->flags & RTMUX_FLG_CHF_GLOBAL) && !cop_master &&
                     (chp->flags & RTMUX_FLG_CHF_DISCONNECT) != 0;

    if (!spare || (need_resv && !spare_resv)) {
        bool shareable = ((uint32_t) kap->flags &
                          (RTMUX_FLG_COF_NOSHARE | RTMUX_FLG_COF_NETCON)) == 0;

        vec_slocks_unlock(prpc, prps);

        /* What is short may be held by another attach making the very
         * connection this one could share: search once more before giving up.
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

    /* Initialized before vector_add publishes cop (see objects.h). */
    kspinlock_init(&cop->lock, LOCK_CLASS_CONNECT, "connect_t.lock");
    cop->cap = 0;

    if ((coid = vector_add(newvec, cop, kap->index & ~RTMUX_SIDE_CHANNEL)) ==
        -1) {
        spare = cop; /* kept for the retry */
        vec_slocks_unlock(prpc, prps);
        CONNECT_ATTACH_REGROW(newvec, kap->index & ~RTMUX_SIDE_CHANNEL,
                              &prpc->vec_slock);
    }
    if ((kap->index & RTMUX_SIDE_CHANNEL) == 0 && !special &&
        (unsigned) coid >= prpc->rlimit_vals_soft[RLIMIT_NOFILE]) {
        vector_rem(newvec, (unsigned) coid);
        spare = cop;
        vec_slocks_unlock(prpc, prps);
        CONNECT_ATTACH_RETURN(EMFILE);
    }
    scoid = 0;
    cop->nresv = 0;
    cop->reaped = 0;
    if (!(chp->flags & RTMUX_FLG_CHF_GLOBAL)) {
        if (cop_master) {
            /* same connection, different quality of service */
            scoid = cop_master->scoid;

            /* As in the reuse path: a master whose last drop ran is skipped. */
            if (!connect_link_get(cop_master)) {
                vector_rem(newvec, (unsigned) coid);
                spare = cop;
                vec_slocks_unlock(prpc, prps);
                CONNECT_ATTACH_AGAIN();
            }
            connect_alias_chain(cop_master, cop);
        } else {
            if (need_resv) {
                cop->nresv = 1;
                spare_resv = 0;
            }
            if ((scoid = vector_add(&prps->chancons, cop, 1)) == -1) {
                /* Both kept for the retry. */
                if (__atomic_exchange_n(&cop->nresv, 0, __ATOMIC_RELAXED))
                    spare_resv = 1;
                vector_rem(newvec, (unsigned) coid);
                spare = cop;

                unsigned grow_past = prps->chancons.nentries;

                vec_slocks_unlock(prpc, prps);

                /* A side channel to its own process freed a slot of this same
                 * vector above: grow past the size seen, not into that slot.
                 */
                CONNECT_ATTACH_REGROW(
                    &prps->chancons, newvec == &prps->chancons ? grow_past : 1u,
                    &prps->vec_slock);
            }
            cop->next = NULL;
        }
    } else {
        /* Held until cop is whole: the destroy walk never meets half of it. */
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
        cop->infoscoid = (int16_t) scoid;
    }
    if ((uint32_t) kap->flags & RTMUX_FLG_COF_NETCON) {
        cop->flags |= COF_NETCON;
        cop->un.remote.coid = (uint32_t) coid;
        cop->un.remote.sgen = sgen;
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


/* Internal variant for process teardown, once all its threads are dead. */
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

    /* A server slot goes only with its last client reference, or the client's
     * last drop would no longer free it.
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

/* Remove the slot act's detach hid and drop its reference (see
 * connect_client_drop). In-flight sends hold their own references.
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
        /* Global channels carry no sends, so the last drop frees the soul. */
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

/* How detach_run stops at a checkpoint, its position recorded: DETACH_RESTART
 * restarts the kernel call, DETACH_RETURN returns to a special return that
 * gives way as SPECRET_PREEMPT does, DETACH_THROUGH never stops.
 */
enum detach_stop {
    DETACH_RESTART,
    DETACH_RETURN,
    DETACH_THROUGH,
};

static int detach_run(thread_t *act, enum detach_stop stop);

/* connect_detach kcall. A server connection is freed here; a client slot is
 * hidden and left to detach_run, which a restart resumes. EINVAL for no
 * connection (or one being detached) or a server connection with clients.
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
            return detach_run(act, DETACH_RESTART);

        /* Not this call's: a debugger took act out of that one. Finish it
         * first, with checkpoints; this call is made again until it is done.
         */
        r = detach_run(act, DETACH_RESTART);
        if (act->detach_cop)
            return r;
    }

    rcu_read_lock(&connobj_rcu);
    r = endpoint_cap_pin_context(prp, handle, &coid_context, &cap_cop,
                                 &cap_pinned);
    if (r != EOK) {
        rcu_read_unlock(&connobj_rcu);
        return EINVAL;
    }
    vec = (coid_context & RTMUX_SIDE_CHANNEL) ? &prp->chancons : &prp->fdcons;
    coid = (unsigned) coid_context & ~RTMUX_SIDE_CHANNEL;

    /* Validate and claim in one vec_slock window so one detach wins. A client
     * slot is hidden, not removed, so the coid cannot name a sibling's new
     * connection until the restartable wakes are done. A server slot has no
     * clients and is removed at once.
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
        act->detach_drain = false;
        act->detach_cop = cop;
    }
    kspinlock_unlock(&prp->vec_slock);
    if (cap_pinned)
        (void) rtmux_cap_unpin(&prp->endpoint_caps, (rtmux_cap_t) handle);
    rcu_read_unlock(&connobj_rcu);

    if (server_side) {
        detach_revoke(prp, cop, handle, coid_context);
        connect_soul_free(prp, cop);
        SETKSTATUS(act, 0);
        return ENOERROR;
    }
    return detach_run(act, DETACH_RESTART);
}

/* End virtual thread slot i's send, as service prp's detach of cop does, if it
 * is blocked on cop in a send made on coid_context (un.remote.coid, not the
 * described remote coid) and, unless send_gen is 0, is that send. Removal from
 * the vector under vthread_slock makes this its one ender; EBADF retires it.
 * Return value: -1 if prp is not the live service (it owns its slots then), 1
 * if the slot held such a send, else 0.
 */
int detach_vthread_end(process_t *prp,
                       const connect_t *cop,
                       uint64_t coid_context,
                       unsigned i,
                       uint64_t send_gen)
{
    vthread_t *vthp;

    kspinlock_lock(&vthread_slock);
    if (!remote_ipc_live(prp)) {
        kspinlock_unlock(&vthread_slock);
        return -1;
    }
    vthp = vector_lookup(&vthread_vector, i);
    if (vthp && vthp->un.remote.coid == (uint32_t) coid_context &&
        (!send_gen || vthp->un.remote.send_gen == send_gen) &&
        (vthp->state == STATE_SEND || vthp->state == STATE_REPLY)) {
        connect_t *blocked = vthp->blocked_on;
        if (blocked == cop || (blocked && (blocked->flags & COF_VCONNECT) &&
                               blocked->un.lcl.cop == cop)) {
            vthp = vector_rem(&vthread_vector, i);
            ++service_retire_pins;
        } else
            vthp = NULL;
    } else {
        vthp = NULL;
    }
    kspinlock_unlock(&vthread_slock);
    if (!vthp)
        return 0;
    /* Removal transfers retirement to the completing wake or replay. */
    atomic_clr(&vthp->flags, RTMUX_FLG_THR_KILLSELF);
    force_ready(vthp, EBADF | _FORCE_RETIRE_VTHREAD | _FORCE_SET_ERROR);
    return 1;
}

/* Whether detach_run stops here, as stop says: for NEED_PREEMPT's preemption
 * (SPECRET_PREEMPT's in a special return), or for a reschedule posted on act,
 * as a wake on this hart of a higher-priority thread asks, the detach's own
 * included. The kernel exit takes that before it calls the special return.
 */
static inline bool detach_preempted(thread_t *act, enum detach_stop stop)
{
    switch (stop) {
    case DETACH_RESTART:
        if (__builtin_expect(!GIVE_WAY_DUE(act), 1))
            return false;
        KCALL_RESTART(act);
        return true;
    case DETACH_RETURN:
        return act->priority < get_pcpu()->pc_pending_preempt_prio ||
               RESCHED_POSTED(act);
    default:
        return false;
    }
}

/* detach_run's first phase: EBADF to siblings blocked on the coid (an scoid is
 * never in a send or reply queue). COF_NETCON keeps the local coid in
 * args.ms.coid.
 *
 * Returns whether it stopped at a checkpoint.
 */
static bool detach_wake_siblings(thread_t *act,
                                 enum detach_stop stop,
                                 process_t *prp,
                                 uint64_t coid_context,
                                 bool sites)
{
    if (prp->num_active_threads > 1) {
        const uint64_t want = SEND_COID_LOOKED | (uint32_t) coid_context;
        int tid;

        for (tid = act->detach_tid; tid < prp->threads.nentries; tid++) {
            thread_t *thp;
            connect_t *bcop;

            if (detach_preempted(act, stop)) {
                act->detach_tid = (uint16_t) tid;
                return true;
            }

            /* Snapshot blocked_on: thp may leave its wait concurrently, and a
             * thread in transition needs no force_ready.
             */
            if (!(thp = vector_lookup(&prp->threads, (unsigned) tid))) {
                continue;
            }

            /* A send that looked the coid up before the hide and has not yet
             * taken its mark back ends itself (send_detach_recheck); one that
             * has is published, and blocked below if still waiting.
             *
             * Under RVWMO a relaxed load orders nothing after it: it could read
             * the sender's exchange to 0 and the loads below still see
             * blocked_on and state from before its publication, and both sides
             * would miss. So the load is followed by an acquire fence, and the
             * CAS acquires when it fails: what they read is the exchange (a
             * release, after the fence that follows the publication) or a later
             * lookup's mark, a release store after that exchange, and either
             * way the publication is visible to the loads below.
             *
             * The wait looked at is named by its wake count, read with an
             * acquire after the mark and the CAS, before blocked_on and state:
             * read first, it could predate the wake the mark lets through, and
             * the wake would end nothing. One ended by a reply or a timeout
             * meanwhile is not followed into the next. A reply wait on a
             * channel that asks for unblock pulses stays, as for any other
             * unblock: the server is told and answers it.
             */
            uint64_t mark = __atomic_load_n(&thp->send_coid, __ATOMIC_RELAXED);
            __atomic_thread_fence(__ATOMIC_ACQUIRE);
            if (__builtin_expect(mark == want, 0))
                (void) __atomic_compare_exchange_n(
                    &thp->send_coid, &mark, want | SEND_COID_DETACHED, false,
                    __ATOMIC_SEQ_CST, __ATOMIC_ACQUIRE);
            uint32_t seq = thread_wake_seq(thp);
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
                (void) force_ready_wait(thp, EBADF, seq);
                if (sites)
                    inject_detach_window(prp, true);
            }
        }
    }
    return false;
}

/* detach_run's second phase, for a network connection: end the sends of its
 * virtual threads.
 *
 * Returns whether it stopped at a checkpoint.
 */
static bool detach_end_vthreads(thread_t *act,
                                enum detach_stop stop,
                                process_t *prp,
                                connect_t *cop,
                                uint64_t coid_context,
                                bool sites)
{
    int i;

    unsigned limit =
        __atomic_load_n(&vthread_vector.nentries, __ATOMIC_ACQUIRE);
    for (i = act->detach_vtid; (unsigned) i < limit; ++i) {
        if (detach_preempted(act, stop)) {
            act->detach_tid = UINT16_MAX; /* past every thread */
            act->detach_vtid = (uint16_t) i;
            return true;
        }
        int ended = detach_vthread_end(prp, cop, coid_context, (unsigned) i, 0);

        if (ended < 0)
            break; /* The destroying service owns its remaining slots. */
        if (ended && sites)
            inject_detach_window(prp, true);
    }
    return false;
}

/* detach_run's last phase, for a network connection: drain the server's reply
 * waiters on it and tell the service.
 *
 * Returns whether it stopped at a checkpoint.
 */
static bool detach_drain_service(thread_t *act,
                                 enum detach_stop stop,
                                 process_t *prp,
                                 connect_t *cop,
                                 uint64_t coid_context,
                                 unsigned coid,
                                 bool sites)
{
    int i;
    unsigned prio;
    thread_t *thp;
    channel_t *service = NULL;

    /* Read once per run (destroy clears it): a checkpoint returns before the
     * next use, and a run resumed reads it, and the service, again. Every run
     * goes on only with the registration cop was attached under
     * (un.remote.sgen): a service destroyed since drains its own queue, and one
     * created since is told nothing of the old one's connection.
     */
    channel_t *target = __atomic_load_n(&cop->channel, __ATOMIC_ACQUIRE);
    kspinlock_lock(&vthread_slock);
    if (remote_ipc_live(act->process) &&
        cop->un.remote.sgen == remote_ipc.gen &&
        ((target && target->process != act->process) || cop->scoid != coid)) {
        service = remote_ipc.chp;
        ++service_retire_pins;
    }
    kspinlock_unlock(&vthread_slock);

    /* Once admission closes, channel destroy drains the reply waiters. A
     * checkpoint at each server thread records it and the lowest priority ended
     * so far, and drops the service pin; the notification goes once the drain
     * is whole.
     */
    if (service) {
        if (!act->detach_drain) {
            /* Close forwarding on cop under the lock a forward queues itself
             * under (remote_ipc_send_on): one queued before is visible to the
             * walk, one after ends itself with ESRCH.
             */
            act->detach_drain = true;
            act->detach_rtid = 0;
            act->detach_prio = (uint8_t) act->priority;
            kspinlock_lock(&service->lock);
            __atomic_store_n(&cop->net_detached, 1, __ATOMIC_RELAXED);
            kspinlock_unlock(&service->lock);
        }
        prio = act->detach_prio;
        /* A global channel has no server process: no reply waiter. */
        if (target && target->process) {
            for (i = act->detach_rtid; i < target->process->threads.nentries;
                 ++i) {
                if (detach_preempted(act, stop)) {
                    act->detach_tid = UINT16_MAX;
                    act->detach_vtid = UINT16_MAX; /* past them all */
                    act->detach_rtid = (uint16_t) i;
                    act->detach_prio = (uint8_t) prio;
                    kspinlock_lock(&vthread_slock);
                    --service_retire_pins;
                    kspinlock_unlock(&vthread_slock);
                    return true;
                }
                thp = vector_lookup(&target->process->threads, (unsigned) i);
                if (!thp)
                    continue;

                /* The wait looked at, named by its wake count read first: one a
                 * reply or a timeout ended meanwhile is not followed into the
                 * next.
                 */
                uint32_t seq = thread_wake_seq(thp);
                if ((thp->state == STATE_REPLY) && (thp->blocked_on == cop)) {
                    if (prio > thp->priority) {
                        prio = thp->priority;
                    }
                    (void) force_ready_wait(thp, ESRCH | _FORCE_NO_UNBLOCK,
                                            seq);
                    if (sites)
                        inject_detach_window(prp, true);
                }
            }
        }
        notification_deliver(service, prio, _NOTIFICATION_CODE_NET_DETACH,
                             coid_context, 0, 0, NULL);
        kspinlock_lock(&vthread_slock);
        --service_retire_pins;
        kspinlock_unlock(&vthread_slock);
    }
    return false;
}

/* Wake the threads blocked on act's hidden coid, then free its slot. Unless
 * stop is DETACH_THROUGH, each thread and virtual thread looked at is a
 * checkpoint, where it stops as stop says with its slot recorded.
 */
static int detach_run(thread_t *act, enum detach_stop stop)
{
    process_t *prp = act->process;
    connect_t *cop = act->detach_cop;
    uint64_t coid_context = act->detach_coid;
    unsigned coid = act->detach_coid & ~RTMUX_SIDE_CHANNEL;
    bool sites = stop != DETACH_THROUGH;

    if (stop == DETACH_RESTART)
        inject_detach_window(prp, false);

    if (detach_wake_siblings(act, stop, prp, coid_context, sites))
        return ENOERROR;
    if (cop->flags & COF_NETCON) {
        if (detach_end_vthreads(act, stop, prp, cop, coid_context, sites))
            return ENOERROR;
        if (detach_drain_service(act, stop, prp, cop, coid_context, coid,
                                 sites))
            return ENOERROR;
    }

    detach_revoke(prp, cop, act->detach_handle, coid_context);
    detach_finish(act);

    SETKSTATUS(act, 0);

    return ENOERROR;
}

/* Finish a detach thp will not come back for; no lock held. Preemptible, from
 * thp's special return, it stops at a pending preemption and is called again;
 * from an exit that stamped thp dead it runs through.
 * Return value: whether the detach is done.
 */
bool connect_detach_complete(thread_t *thp, bool preemptible)
{
    (void) detach_run(thp, preemptible ? DETACH_RETURN : DETACH_THROUGH);
    return !thp->detach_cop;
}

/* connect_server_info kcall: the next client connection at or after coid (fd
 * then side-channel vector), with optional _server_info. coid in KSTATUS.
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
    uint64_t coid_context;
    int cap_pinned = 0;
    int err = EOK;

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

    /* Held for the search and snapshot; the user copy runs after release. */
    kspinlock_lock(&prp->vec_slock);

    vec = (coid_context & RTMUX_SIDE_CHANNEL) ? &prp->chancons : &prp->fdcons;
    coid = (unsigned) coid_context & ~RTMUX_SIDE_CHANNEL;

    if (exact_context) {
        cop = vector_lookup2(vec, coid);
        if (!cop || cap_cop != cop || cop->type != TYPE_CONNECTION) {
            err = EBADF;
            goto out;
        }
        chp = cop->channel;
        if ((chp && chp->process == prp && coid == cop->scoid &&
             vec == &prp->chancons) ||
            (!chp && !kap->info)) {
            err = EBADF;
            goto out;
        }
        goto found;
    }

    /* Next connection, skipping server connections. */
    chp = NULL;
    for (;;) {
        while ((cop = vector_search(vec, coid, &coid))) {
            if (cop->type == TYPE_CONNECTION &&
                !((chp = cop->channel) && chp->process == prp &&
                  coid == cop->scoid && vec == &prp->chancons) &&
                (chp || kap->info))
                break;
            coid++;
        }
        if (cop)
            break;
        if (vec != &prp->fdcons) {
            err = EINVAL;
            goto out;
        }
        vec = &prp->chancons;
        coid = 0;
    }

found:
    flags = VECAND(VEC(vec, coid), 2) ? RTMUX_FLG_COF_CLOEXEC : 0;
    if (!chp)
        flags |= RTMUX_FLG_COF_DEAD;
    if (vec == &prp->chancons)
        coid |= RTMUX_SIDE_CHANNEL;
    if (kap->info) {
        endpoint_cap = 0;
        if (rtmux_cap_get_or_alloc_context(&prp->endpoint_caps, cop,
                                           (uint64_t) coid, cop->rights,
                                           &endpoint_cap) != EOK) {
            err = ENOSPC;
            goto out;
        }
        if (cop->cap == 0)
            cop->cap = endpoint_cap;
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
        info.scoid = (int32_t) ((unsigned) ((cop->flags & COF_VCONNECT)
                                                ? cop->un.lcl.cop->infoscoid
                                                : cop->infoscoid) |
                                RTMUX_SIDE_CHANNEL);
        info.coid = (int32_t) coid;
        info.flags = (uint16_t) flags;
        info.endpoint_cap = endpoint_cap;
        info.endpoint_rights = cop->rights;
    }

out:
    kspinlock_unlock(&prp->vec_slock);
    if (cap_pinned)
        (void) rtmux_cap_unpin(&prp->endpoint_caps, (rtmux_cap_t) kap->coid);
    rcu_read_unlock(&connobj_rcu);
    if (prp_rcu)
        rcu_read_unlock(&process_rcu);
    if (err != EOK)
        return err;

    if (kap->info && user_slice_put(act, kap->info, &info, sizeof(info)))
        return EFAULT;

    SETKSTATUS(act, coid);
    return ENOERROR;
}



/* connect_client_info kcall: describe the client of side-channel scoid (or the
 * caller for scoid -1). ESRCH once the client's last reference has dropped.
 *
 * Lifetime: cop->process is read once under vec_slock and snapshotted (the
 * credential under cred_slock) before the read sections end, with no preemption
 * point between. connobj_rcu keeps cop alive against a concurrent detach. Every
 * last client drop clears cop->process before process_destroy unpublishes the
 * process and waits a grace period to free it, so a non-NULL read here is
 * covered. The user copy runs after the sections end.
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

    /* Probe before the read sections so no fault lands inside them. */
    if (kap->info && user_slice_init(act, kap->info, sizeof(ci), sizeof(ci),
                                     USER_SLICE_WR, &ci_slice))
        return EFAULT;

    rcu_read_lock(&connobj_rcu);
    rcu_read_lock(&process_rcu);

    if (kap->scoid != -1) {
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
        /* Sessions live in roottask: ask it (proc_get_session). */
        ci.nd = RTMUX_LOCAL_NODE;
        ci.pid = prp->pid;
        ci.sid = 0;
        ci.flags = 0;
        if (prp->flags & RTMUX_FLG_PROC_STOPPED) {
            ci.flags |= RTMUX_FLG_CI_STOPPED;
        }
    }

    /* cred_set frees a credential on last unlink with no grace period: snapshot
     * under cred_slock, as kext_cred_get does.
     */
    kspinlock_lock(&cred_slock);
    crp = netcon ? cop->un.remote.cred : prp->cred;
    if (!crp) {
        kspinlock_unlock(&cred_slock);
        err = EINVAL;
        goto out;
    }
    cip = &crp->info;
    ngroups = min_uint((unsigned) kap->ngroups, cip->ngroups);
    memcpy(&ci.cred, cip,
           offsetof(struct _cred_info, grouplist) +
               ngroups * sizeof(ci.cred.grouplist[0]));
    /* ngroups 0 asks for the count. */
    ci.cred.ngroups = (kap->ngroups) ? ngroups : cip->ngroups;
    kspinlock_unlock(&cred_slock);

out:
    rcu_read_unlock(&process_rcu);
    rcu_read_unlock(&connobj_rcu);
    if (err == EOK && kap->info && user_slice_copyout(&ci_slice, &ci))
        err = EFAULT;
    return err;
}


/* connect_flags kcall: old CLOEXEC in KSTATUS; sets CLOEXEC, revokes send. */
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

    if (((uint32_t) kap->mask | (uint32_t) kap->bits) &
        ~RTMUX_CONNECT_FLAGS_ALL)
        return EINVAL;

    if (kap->pid && kap->pid != act->process->pid)
        return EPERM;
    prp = act->process;

    rcu_read_lock(&connobj_rcu);
    if (endpoint_cap_pin_context(prp, kap->coid, &coid_context, &cap_cop,
                                 &cap_pinned) != EOK) {
        rcu_read_unlock(&connobj_rcu);
        return EBADF;
    }
    vec = (coid_context & RTMUX_SIDE_CHANNEL) ? &prp->chancons : &prp->fdcons;
    coid = (unsigned) coid_context & ~RTMUX_SIDE_CHANNEL;

    /* Slot read and flag write under vec_slock, against a concurrent detach. */
    kspinlock_lock(&prp->vec_slock);
    if (coid >= vec->nentries || VECAND(ptr = VEC(vec, coid), 1) ||
        !(cop = VECAND(ptr, ~3UL)) || (cap_cop && cap_cop != cop) ||
        cop->type != TYPE_CONNECTION) {
        kspinlock_unlock(&prp->vec_slock);
        if (cap_pinned)
            (void) rtmux_cap_unpin(&prp->endpoint_caps,
                                   (rtmux_cap_t) kap->coid);
        rcu_read_unlock(&connobj_rcu);
        return EBADF;
    }

    old = VECAND(ptr, 2) ? RTMUX_FLG_COF_CLOEXEC : 0;


    if ((uint32_t) kap->mask & RTMUX_FLG_COF_CLOEXEC) {
        vector_flag(vec, coid,
                    ((uint32_t) kap->bits & RTMUX_FLG_COF_CLOEXEC) ? 1 : 0);
    }
    if ((uint32_t) kap->mask & RTMUX_FLG_COF_REVOKE_SEND) {
        /* One-way; the send and sigevent paths read rights locklessly. */
        (void) __atomic_and_fetch(&cop->rights,
                                  ~(uint32_t) RTMUX_CAP_ENDPOINT_SEND,
                                  __ATOMIC_RELAXED);
    }
    kspinlock_unlock(&prp->vec_slock);
    if (cap_pinned)
        (void) rtmux_cap_unpin(&prp->endpoint_caps, (rtmux_cap_t) kap->coid);
    rcu_read_unlock(&connobj_rcu);

    SETKSTATUS(act, old);
    return ENOERROR;
}
