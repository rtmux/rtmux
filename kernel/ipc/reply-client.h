/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RTMUX_REPLY_CLIENT_H
#define RTMUX_REPLY_CLIENT_H

/* The client can be blocked on the received connection or on its virtual
 * connection. Snapshot blocked_on once because cancellation can clear it. The
 * caller retains its state, queue and delivery-claim checks.
 */
static inline connect_t *reply_client_connection(thread_t *client,
                                                 connect_t *received)
{
    connect_t *bound = __atomic_load_n(&client->blocked_on, __ATOMIC_ACQUIRE);
    if (bound == received)
        return bound;
    return bound && (bound->flags & COF_VCONNECT) &&
                   bound->un.lcl.cop == received
               ? bound
               : NULL;
}

/* The claim on a reply-blocked client (message-core.c). */
connect_t *reply_client_lock(connect_t *received,
                             thread_t *client,
                             channel_t **chpp);
bool reply_client_claim_locked(thread_t *client);
int reply_client_claim(thread_t *act,
                       connect_t **copp,
                       thread_t *client,
                       channel_t **chpp);
void msg_claim_release(channel_t *chp, thread_t *peer);

/* Send and receive claims (fastmsg.c): give one up with a rematch, and match
 * after publishing an endpoint on a channel queue.
 */
void msg_claim_abandon(channel_t *chp, thread_t *peer);
void msg_channel_match(channel_t *chp);

/* Request identity: an rcvid is a thread number and a connection slot, and both
 * are reused, so it names whichever request is blocked under it now. The kernel
 * remembers which request a server thread's last receive gave it the rcvid for
 * and refuses that thread's later use of the rcvid on another one.
 */
void msg_request_begin(thread_t *sender);
void msg_request_received(thread_t *server,
                          const thread_t *client,
                          const connect_t *cop);
void msg_notification_received(thread_t *server,
                               int code,
                               int rcvid,
                               uint64_t gen);
void msg_request_answered(thread_t *replier,
                          const thread_t *client,
                          const connect_t *cop);

/* A notification forwarded over the remote IPC service (remote_ipc_notify)
 * waits in its sending thread (STATE_NET_SEND, then STATE_NET_REPLY) and lends
 * the server that takes it the notification's priority, kept at the head of its
 * buffer, as a local notification lends its own. It lends the same priority
 * while queued, in delivery order by its sending thread's priority.
 *
 * Return it, or 0 for any other client, which lends its own. Read it while the
 * request is still the client's (under the lock that hands it over): once the
 * wait can end, the buffer is the client's next call's.
 */
static inline unsigned msg_client_notify_prio(const thread_t *client)
{
    unsigned state = client->state, prio;

    if ((state != STATE_NET_SEND && state != STATE_NET_REPLY) ||
        client->args.msbuff.dstmsglen != __KSYS_MSG_SEND_NOTIFICATION)
        return 0;
    prio = *(const unsigned *) (const void *) client->args.msbuff.buff;
    return prio < NUM_PRI ? prio : NUM_PRI - 1;
}

/* Called after publishing the new client and dropping the channel/connection
 * lock. Each caller applies the critical-thread policy for its receive path.
 * notify_prio is msg_client_notify_prio(client), read under that lock; any
 * other client's priority is read here, after the publication, so a REPLY
 * propagation that raced it fails against the generation this lend starts.
 */
static inline void reply_client_priority(thread_t *server,
                                         thread_t *client,
                                         unsigned notify_prio,
                                         kdispatch_t *dispatch)
{
    if (client) {
        thread_lend_msg(
            server,
            notify_prio ? notify_prio
                        : __atomic_load_n(&client->priority, __ATOMIC_ACQUIRE),
            true);
        (void) thread_end_orphan_loan(server);
        (void) thread_prio_update_dpp(server, dispatch, 1);
    } else {
        thread_lend_msg(server, 0, false);
        thread_prio_update(server);
    }
}
#endif
