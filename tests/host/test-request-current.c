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
    puts("request-current: passed");
    return 0;
}
