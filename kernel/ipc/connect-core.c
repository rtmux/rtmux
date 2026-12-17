/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <core/globals.h>

/* The alias chain changes under the master's lock in constant time. The channel
 * destroy walks it lock-free (chancon_release), so links are stored atomically;
 * an unchained alias keeps its next, and its free waits the walk.
 */
void rdecl connect_alias_chain(connect_t *master, connect_t *cop)
{
    kspinlock_lock(&master->lock);
    cop->flags |= COF_VCONNECT;
    cop->un.lcl.cop = master;
    if ((cop->next = master->next))
        cop->next->prev = &cop->next;
    cop->prev = &master->next;
    __atomic_store_n(&master->next, cop, __ATOMIC_RELEASE);
    kspinlock_unlock(&master->lock);
}

static void connect_alias_unchain(connect_t *cop)
{
    connect_t *master = cop->un.lcl.cop;

    kspinlock_lock(&master->lock);
    __atomic_store_n(cop->prev, cop->next, __ATOMIC_RELEASE);
    if (cop->next)
        cop->next->prev = cop->prev;
    kspinlock_unlock(&master->lock);
}

void rdecl connect_detach(connect_t *cop, unsigned prio)
{
    channel_t *chp;
    /* Read once: a client's last drop clears it concurrently. */
    process_t *client = __atomic_load_n(&cop->process, __ATOMIC_ACQUIRE);

    if (client && cop->cap != 0) {
        (void) rtmux_cap_revoke(&client->endpoint_caps, cop->cap, NULL);
        cop->cap = 0;
    }

    if ((cop->flags & COF_VCONNECT) == 0) {
        /* Fenced against channel teardown: see connect_reap_claim. */
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
        chp = __atomic_load_n(&cop->channel, __ATOMIC_ACQUIRE);
        if (chp) {
            if (chp->flags & RTMUX_FLG_CHF_DISCONNECT) {
                /* Clear process before queuing the notice, so a server holding
                 * it finds lookup_rcvid() and ConnectClientInfo() failing.
                 */
                __atomic_store_n(&cop->process, NULL, __ATOMIC_RELEASE);

                _TRACE_COMM_EMIT_SNOTIFICATION_DIS(
                    cop, cop->scoid | RTMUX_SIDE_CHANNEL,
                    prio | _NOTIFICATION_PRIO_BOOST);
                notification_deliver(
                    chp, prio | _NOTIFICATION_PRIO_BOOST,
                    _NOTIFICATION_CODE_DISCONNECT, 0,
                    cop->scoid | (int) RTMUX_SIDE_CHANNEL,
                    __atomic_load_n(&cop->nresv, __ATOMIC_ACQUIRE)
                        ? NOTIFICATION_DELIVER_RESERVED_FLAG
                        : 0,
                    NULL);

                connect_unreserve(cop);
                return;
            } else {
                /* Serialize with connect_attach's vec_slocks: a concurrent
                 * vector growth could otherwise copy this stale slot. The slot
                 * is ours only while it still names cop; a teardown or server
                 * detach that removed it first frees cop itself.
                 */
                process_t *srv = chp->process;

                kspinlock_lock(&srv->vec_slock);
                if (vector_lookup2(&srv->chancons, cop->scoid) != cop) {
                    kspinlock_unlock(&srv->vec_slock);
                    return;
                }
                vector_rem(&srv->chancons, cop->scoid);
                kspinlock_unlock(&srv->vec_slock);
            }
        }
    } else {
        connect_alias_unchain(cop);
        if (connect_links_drop(cop->un.lcl.cop)) {
            connect_detach(cop->un.lcl.cop, prio);
        }
    }

    /* cop is unpublished. connect_soul_free's revoke fan-out also catches caps
     * IPC-transferred to other processes, which the owner revoke above misses.
     * A teardown that re-read links as 0 may free it instead: the claim decides
     * (docs/smp-contract.md, "Who frees a server connection").
     */
    if (connect_reap_claim(cop))
        connect_soul_free(cop->process, cop);
}



/* Drop a client reference (an fd slot, or a send that did not block).
 *
 * links counts fd slots plus one per blocked or in-flight sender (taken with
 * connect_link_get() before the sender is published), so connect_links_drop()
 * is true for exactly one party: this call or the reply-side connect_detach().
 * The last drop:
 * - channel destroyed (cop->channel NULL): return 1, the caller frees the soul
 *    outside any read section, unless channel_destroy won connect_reap_claim;
 * - CHF_DISCONNECT: send the notice; the server's ConnectDetach frees the soul;
 * - an alias: unchain it and drop its master reference here; the caller frees
 *    the alias;
 * - otherwise: nothing. channel_destroy, process exit, or the next attach
 *    (connect_reclaim_dead, via reclaim_gen) reaps it; a vector_rem from a live
 *    client is unsafe, and a free here would make every close wait a grace
 *    period.
 * Every last drop clears cop->process first so lookup_rcvid() and
 * ConnectClientInfo() never name a freed client. The read section keeps chp and
 * cop valid across the notice (the server may free cop once it is queued).
 * channel_destroy writes cop->channel and reads cop->next with no preemption
 * point between, so a reaped cop is never freed under that walk.
 */
int rdecl connect_client_drop(connect_t *cop, unsigned prio)
{
    channel_t *chp = NULL;
    int reap = 0;

    rcu_read_lock(&connobj_rcu);
    if (!connect_links_drop(cop)) {
        rcu_read_unlock(&connobj_rcu);
        return 0;
    }

    if (cop->flags & COF_VCONNECT) {
        connect_t *master = cop->un.lcl.cop;

        connect_alias_unchain(cop);
        reap = connect_reap_claim(cop);
        rcu_read_unlock(&connobj_rcu);
        /* Outside the read section: the master's free waits for readers. */
        if (connect_client_drop(master, prio))
            connect_soul_free(master->process, master);
        return reap;
    }

    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    chp = __atomic_load_n(&cop->channel, __ATOMIC_ACQUIRE);
    if (!chp)
        reap = connect_reap_claim(cop);

    /* A connection this drop frees keeps its client for connect_soul_free's
     * limit accounting.
     */
    if (!reap)
        __atomic_store_n(&cop->process, NULL, __ATOMIC_RELEASE);
    if (chp && !reap && connect_reclaimable(cop, chp))
        __atomic_add_fetch(&chp->process->reclaim_gen, 1, __ATOMIC_RELEASE);
    if (chp && !(cop->flags & COF_NETCON)) {
        if ((chp->flags & RTMUX_FLG_CHF_DISCONNECT) &&
            !(chp->flags & RTMUX_FLG_CHF_GLOBAL)) {
            _TRACE_COMM_EMIT_SNOTIFICATION_DIS(cop,
                                               cop->scoid | RTMUX_SIDE_CHANNEL,
                                               prio | _NOTIFICATION_PRIO_BOOST);
            notification_deliver(chp, prio | _NOTIFICATION_PRIO_BOOST,
                                 _NOTIFICATION_CODE_DISCONNECT, 0,
                                 cop->scoid | (int) RTMUX_SIDE_CHANNEL,
                                 __atomic_load_n(&cop->nresv, __ATOMIC_ACQUIRE)
                                     ? NOTIFICATION_DELIVER_RESERVED_FLAG
                                     : 0,
                                 NULL);
            connect_unreserve(cop);
        }
    }
    rcu_read_unlock(&connobj_rcu);
    return reap;
}

/* Drop a global-channel connection reference; the last takes it off the cons
 * list under chp->lock (ordered against the destroy walk) and the caller frees
 * the soul.
 */
int rdecl connect_global_drop(connect_t *cop)
{
    channel_t *chp;
    int last;

    rcu_read_lock(&connobj_rcu);
    chp = __atomic_load_n(&cop->channel, __ATOMIC_ACQUIRE);
    if (chp)
        kspinlock_lock(&chp->lock);
    last = connect_links_drop(cop);
    /* Still set under the lock: the destroy walk has not taken cop off. */
    if (last && chp && __atomic_load_n(&cop->channel, __ATOMIC_RELAXED) == chp)
        LINK2_REM(cop);
    if (chp)
        kspinlock_unlock(&chp->lock);
    rcu_read_unlock(&connobj_rcu);
    return last;
}



void rdecl connect_coid_disconnect(connect_t *cop,
                                   channel_t *chp,
                                   unsigned prio)
{
    unsigned i, flag = 0;
    connect_t *cop2;
    vector_t *vec;

    if ((chp->flags & RTMUX_FLG_CHF_COID_DISCONNECT) == 0)
        return;

    for (vec = &chp->process->fdcons;;) {
        for (i = 0; i < vec->nentries; ++i) {
            if (VECP2(cop2, vec, i) == cop) {
                _TRACE_COMM_EMIT_SNOTIFICATION_DEA(cop, (-1), prio);
                notification_deliver(chp, prio, _NOTIFICATION_CODE_COIDDEATH,
                                     (unsigned) i | (unsigned) flag, -1, 0,
                                     NULL);
            }
        }

        if (vec == &chp->process->chancons)
            break;

        vec = &chp->process->chancons;
        flag = RTMUX_SIDE_CHANNEL;
    }
}
