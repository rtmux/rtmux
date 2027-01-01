/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RTMUX_REQUEST_CURRENT_H
#define RTMUX_REQUEST_CURRENT_H

static inline int msg_request_rcvid(const thread_t *client,
                                    const connect_t *cop)
{
    return (int) ((client->tid << 16) | cop->scoid);
}

/* The whole rcvid, sign bit included: a thread index from 0x8000 up sets it. */
static inline uint64_t msg_key(int rcvid, uint64_t gen)
{
    return gen << 32 | (uint32_t) rcvid;
}

static inline int msg_key_rcvid(uint64_t key)
{
    return (int) (uint32_t) key;
}

/* Whether the active thread's own last receive gave it client's rcvid for an
 * earlier request than the one now blocked under it. Under the channel lock.
 */
static inline bool msg_request_stale(const thread_t *act,
                                     const thread_t *client,
                                     const connect_t *bound)
{
    uint64_t key;
    int rcvid;

    if (TYPE_MASK(client->type) == TYPE_VTHREAD || (bound->flags & COF_NETCON))
        return false;
    rcvid = msg_request_rcvid(client, bound);
    key = __atomic_load_n(&act->rcv_key, __ATOMIC_ACQUIRE);
    return msg_key_rcvid(key) == rcvid &&
           key != msg_key(rcvid, client->req_gen) && key >> 32;
}

/* The saved argument holding the flags of a reply (msg_replyv) and an error
 * (msg_error): their place in kcall_args_t, asserted in message.c.
 */
#define MSG_REPLYV_FLAGS_ARG 4
#define MSG_ERROR_FLAGS_ARG 2

/* Whether act's reply or error asked to be dropped when its own last receive
 * names the rcvid for another request (RTMUX_REPLY_OWN, read from the call's
 * saved arguments: its flags slot).
 */
static inline bool msg_reply_own(const thread_t *act, unsigned call)
{
    switch (call) {
    case __KSYS_MSG_REPLYV:
        return act->kcall_c_args[MSG_REPLYV_FLAGS_ARG] == RTMUX_REPLY_OWN;
    case __KSYS_MSG_ERROR:
        return act->kcall_c_args[MSG_ERROR_FLAGS_ARG] == RTMUX_REPLY_OWN;
    default:
        return false;
    }
}

/* Whether the active thread may act on client's request under its rcvid: not
 * when it holds that rcvid for another request and somebody else is serving
 * this one, or when it asked for its own request only (msg_reply_own).
 */
static inline bool msg_request_current(const thread_t *act,
                                       const thread_t *client,
                                       const connect_t *bound,
                                       uint64_t *refusals)
{
    const thread_t *server;
    unsigned call;
    uint64_t key;
    int rcvid;

    /* msg_request_stale's test, written out: as !msg_request_stale() it costs
     * every reply path instructions (docs/rt-budgets.md).
     */
    if (TYPE_MASK(client->type) == TYPE_VTHREAD || (bound->flags & COF_NETCON))
        return true;
    rcvid = msg_request_rcvid(client, bound);
    key = __atomic_load_n(&act->rcv_key, __ATOMIC_ACQUIRE);
    if (msg_key_rcvid(key) != rcvid || key == msg_key(rcvid, client->req_gen))
        return true;

    /* A stale record: refused while another thread serves the request. A
     * released one (identity 0: another thread answered the request it
     * received) has no request left to serve. Either way an own-only answer is
     * refused.
     */
    call = _TRACE_GETSYSCALL(act->syscall);
    if (key >> 32) {
        server = __atomic_load_n(&client->args.ms.server, __ATOMIC_ACQUIRE);
        if (server && server != act)
            goto refuse;
    }
    if (!msg_reply_own(act, call))
        return true;
refuse:
    if (call == __KSYS_MSG_REPLYV)
        __atomic_fetch_add(refusals, 1, __ATOMIC_RELAXED);
    return false;
}

#endif
