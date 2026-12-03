/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <core/globals.h>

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
        /* Inform the server that the connection has been dropped via a
         * notification. Fenced against channel teardown: see
         * connect_reap_claim.
         */
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
        chp = __atomic_load_n(&cop->channel, __ATOMIC_ACQUIRE);
        if (chp) {
            if (chp->flags & RTMUX_FLG_CHF_DISCONNECT) {
                /* The client is no longer associated with the connection. Clear
                 * process before the notice is queued, so a server that has the
                 * notice finds lookup_rcvid() and ConnectClientInfo() failing
                 * on the rcvid instead of naming the old client.
                 */
                __atomic_store_n(&cop->process, NULL, __ATOMIC_RELEASE);

                /* Tell the server. */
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

                /* The notice is delivered: it popped the reserved soul, merged
                 * with a queued notice, or went straight to a receiver (or the
                 * server is gone). The reservation has done its job.
                 */
                connect_unreserve(cop);
                return;
            } else {
                /* A reply can drop the last reference while another CPU
                 * attaches a new connection to this server. Serialize the
                 * slot/free-list update with connect_attach's vec_slocks;
                 * otherwise a vector growth can copy the soon-to-be-removed
                 * slot, leaving a stale connection in the replacement table.
                 * The slot is this drop's only while it still names cop: a
                 * channel teardown or the server's own detach that removed it
                 * first frees cop itself, and the slot may name another
                 * connection by now.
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
        LINK1_REM(cop->un.lcl.cop->next, cop, connect_t);
        if (connect_links_drop(cop->un.lcl.cop)) {
            connect_detach(cop->un.lcl.cop, prio);
        }
    }

    /* cop is unpublished above (vector_rem from chancons in the non-VCONNECT
     * path, or LINK1_REM from the vconnect chain); drain RCU, revoke every cap
     * naming it, and recycle the soul. The owner-only revoke at the top of this
     * function misses a cap that was IPC-transferred to another process, so the
     * fan-out inside connect_soul_free is what actually closes that hole. A
     * channel teardown that re-read links as 0 may free it instead: the claim
     * decides (docs/smp-contract.md, "Who frees a server connection").
     */
    if (connect_reap_claim(cop))
        connect_soul_free(cop->process, cop);
}



/* Drop a client reference to a connection: the fd slot of ksys_connect_detach,
 * or the reference of a send that did not block.
 *
 * links counts the fd slots and one reference per blocked or in-flight sender
 * (ksys_msg_sendv takes its reference with connect_link_get() before it
 * publishes the sender, so a running sibling's send either holds a reference or
 * sees links == 0 and fails). connect_links_drop() is therefore true for
 * exactly one party: this call, or the reply-side drop of the last blocked
 * sender, which runs connect_detach(). What the last drop does:
 * - channel already destroyed (cop->channel NULL): channel_destroy unpublished
 *    the server side and nothing else names cop, so return 1 and the caller
 *    frees the soul (connect_soul_free synchronizes, so not inside a read
 *    section), unless channel_destroy's re-read of links won connect_reap_claim
 *    first;
 * - CHF_DISCONNECT channel: send the disconnect notice; the server's
 *    ConnectDetach of its scoid then frees the soul (links == 0);
 * - anything else (no notice wanted, shared VCONNECT or remote connection):
 *    nothing, as before; channel_destroy / process exit reap it.
 *    connect_detach's vector_rem on the server's chancons is not safe from a
 *    live client.
 * Every last drop also clears cop->process first: once no client reference is
 * left, the client may exit and its process be freed while the server still
 * holds the connection, and lookup_rcvid() and ConnectClientInfo() must find no
 * client rather than the freed one. A dying sender's reference dropped by the
 * process exit (exit_destroy_threads) comes through here too. The read section
 * keeps chp and cop valid across the notice: the server may free cop as soon as
 * the notice is queued, and that free waits for readers. channel_destroy writes
 * cop->channel and reads cop->next with no preemption point between, so a
 * reaped cop is never freed under that walk.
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

    if (!(cop->flags & (COF_VCONNECT | COF_NETCON))) {
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
        chp = __atomic_load_n(&cop->channel, __ATOMIC_ACQUIRE);
        if (!chp)
            reap = connect_reap_claim(cop);
    }

    /* No longer associated with the client: lookup_rcvid() must fail by the
     * time the server can see a notice, and once the client's process is gone.
     * A connection this drop frees is unpublished already and keeps its client
     * for the caller's connect_soul_free (the limits it was charged to).
     */
    if (!reap)
        __atomic_store_n(&cop->process, NULL, __ATOMIC_RELEASE);
    if (chp) { /* only a plain connection's is read */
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
