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
           key != msg_key(rcvid, client->req_gen);
}

/* Whether the active thread may act on client's request under its rcvid: not
 * when it holds that rcvid for another request and somebody else is serving
 * this one.
 */
static inline bool msg_request_current(const thread_t *act,
                                       const thread_t *client,
                                       const connect_t *bound,
                                       uint64_t *refusals)
{
    const thread_t *server;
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
    server = __atomic_load_n(&client->args.ms.server, __ATOMIC_ACQUIRE);
    if (!server || server == act)
        return true;
    if (_TRACE_GETSYSCALL(act->syscall) == __KSYS_MSG_REPLYV)
        __atomic_fetch_add(refusals, 1, __ATOMIC_RELAXED);
    return false;
}

#endif
