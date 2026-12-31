/* SPDX-License-Identifier: Apache-2.0 */
/* Synthetic request records for the local reply guard. */
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/calls.h>

typedef struct thread {
    unsigned tid, type, syscall;
    uint64_t rcv_key, req_gen;
    uint64_t kcall_c_args[6];
    struct {
        struct {
            struct thread *server;
        } ms;
    } args;
} thread_t;

typedef struct {
    unsigned scoid, flags;
} connect_t;

#define TYPE_MASK(t) ((t) & 0xf)
#define TYPE_VTHREAD 3
#define COF_NETCON 1
#define _TRACE_GETSYSCALL(c) (c)
#define RTMUX_REPLY_OWN 0x4f574e52U /* internal/include/sys/rtmux-core.h */
#include "../../kernel/ipc/request-current.h"

int main(void)
{
    thread_t act = {0}, other = {0};
    thread_t client = {.tid = 1, .req_gen = 8};
    connect_t bound = {.scoid = 1};
    const int id = msg_request_rcvid(&client, &bound);
    /* A thread index from 0x8000 up sets the sign bit of its rcvid. */
    thread_t high = {.tid = 0x8000, .req_gen = 8};
    const int high_id = msg_request_rcvid(&high, &bound);
    uint64_t count = 0;
    const struct {
        int call, saved_id;
        uint64_t saved_gen;
        thread_t *server;
        unsigned type, flags;
        bool allowed;
        uint64_t total;
    } cases[] = {
        {__KSYS_MSG_REPLYV, id, 7, &other, 0, 0, false, 1},
        {__KSYS_MSG_ERROR,  id, 7, &other, 0, 0, false, 1},
        {__KSYS_MSG_READV,  id, 7, &other, 0, 0, false, 1},
        {__KSYS_MSG_WRITEV, id, 7, &other, 0, 0, false, 1},
        {__KSYS_MSG_INFO,   id, 7, &other, 0, 0, false, 1},
        {__KSYS_MSG_REPLYV, id, 8, &other, 0, 0, true, 1},
        {__KSYS_MSG_REPLYV, id + 1, 7, &other, 0, 0, true, 1},
        {__KSYS_MSG_REPLYV, 0, 0, &other, 0, 0, true, 1},
        {__KSYS_MSG_REPLYV, id, 7, NULL, 0, 0, true, 1},
        {__KSYS_MSG_REPLYV, id, 7, &act, 0, 0, true, 1},
        {__KSYS_MSG_REPLYV, id, 7, &other, TYPE_VTHREAD, 0, true, 1},
        {__KSYS_MSG_REPLYV, id, 7, &other, 0, COF_NETCON, true, 1},
        {__KSYS_MSG_REPLYV, id, 8 + (1ULL << 32), &other, 0, 0, true, 1},
        {__KSYS_MSG_REPLYV, id, 8 + (1ULL << 31), &other, 0, 0, false, 2},
    };

    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        act.syscall = cases[i].call;
        act.rcv_key = msg_key(cases[i].saved_id, cases[i].saved_gen);
        client.args.ms.server = cases[i].server;
        client.type = cases[i].type;
        bound.flags = cases[i].flags;
        assert(msg_request_current(&act, &client, &bound, &count) ==
               cases[i].allowed);
        assert(count == cases[i].total);
    }

    /* A stale record is refused under such an rcvid too, and the identity one
     * above the stale one does not read as the same record.
     */
    assert(high_id < 0);
    assert(msg_key_rcvid(msg_key(high_id, 7)) == high_id);
    assert(msg_key(high_id, 8) != msg_key(high_id, 9));
    act.syscall = __KSYS_MSG_REPLYV;
    bound.flags = 0;
    high.args.ms.server = &other;
    act.rcv_key = msg_key(high_id, 7);
    assert(!msg_request_current(&act, &high, &bound, &count));
    assert(count == 3);
    act.rcv_key = msg_key(high_id, 8);
    assert(msg_request_current(&act, &high, &bound, &count));
    assert(count == 3);

    /* RTMUX_REPLY_OWN: a stale record refuses the reply or error even with no
     * other server (a parked request) or this thread as the server; a current
     * record, another rcvid, or a call that has no such flag goes on.
     */
    client.type = 0;
    act.rcv_key = msg_key(id, 7);
    act.syscall = __KSYS_MSG_REPLYV;
    act.kcall_c_args[4] = RTMUX_REPLY_OWN;
    client.args.ms.server = NULL;
    assert(!msg_request_current(&act, &client, &bound, &count));
    client.args.ms.server = &act;
    assert(!msg_request_current(&act, &client, &bound, &count));
    act.rcv_key = msg_key(id, 8);
    assert(msg_request_current(&act, &client, &bound, &count));
    act.rcv_key = msg_key(id + 1, 7);
    assert(msg_request_current(&act, &client, &bound, &count));
    act.kcall_c_args[4] = 0;
    act.syscall = __KSYS_MSG_ERROR;
    act.kcall_c_args[2] = RTMUX_REPLY_OWN;
    act.rcv_key = msg_key(id, 7);
    client.args.ms.server = NULL;
    assert(!msg_request_current(&act, &client, &bound, &count));
    act.syscall = __KSYS_MSG_READV;
    assert(msg_request_current(&act, &client, &bound, &count));
    act.syscall = __KSYS_MSG_ERROR;
    act.kcall_c_args[2] = 0;
    assert(msg_request_current(&act, &client, &bound, &count));
    act.kcall_c_args[2] = 1; /* a stray value is not the flag */
    assert(msg_request_current(&act, &client, &bound, &count));
    act.kcall_c_args[2] = 0;

    /* A released record (the rcvid, identity 0): a plain answer goes on even
     * with another server, an own one is refused; msg_info does not call it
     * stale.
     */
    act.rcv_key = msg_key(id, 0);
    client.args.ms.server = &other;
    act.syscall = __KSYS_MSG_REPLYV;
    assert(msg_request_current(&act, &client, &bound, &count));
    act.kcall_c_args[4] = RTMUX_REPLY_OWN;
    assert(!msg_request_current(&act, &client, &bound, &count));
    act.kcall_c_args[4] = 0;
    assert(!msg_request_stale(&act, &client, &bound));
    act.rcv_key = msg_key(id, 7);
    assert(msg_request_stale(&act, &client, &bound));
    puts("request-current: passed");
    return 0;
}
