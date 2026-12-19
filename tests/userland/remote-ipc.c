/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * remote-ipc — the kernel's remote IPC paths, from a process that registers
 * as the remote IPC service.
 *
 * No such service exists in the system, and a started process cannot become
 * one: it takes the IPC capability. The debug fault-injection call grants it
 * to this process (/bin/inject grant-cap PID ipc, CONFIG_DEBUG_INJECT kernels
 * only), which then walks the paths a service reaches:
 *
 * - registering the service channel, once;
 * - a COF_NETCON connection, a send on it (which acts for a virtual thread,
 *   and none exists), and an rcvid that names it, without remote credentials
 *   and with them (/bin/inject net-cred PID COID installs some): the rcvid
 *   then names a virtual thread that does not exist;
 * - a receive of the service's own send on its service channel, whose
 *   receive info is filled by the remote branch;
 * - virtual threads (/bin/inject net-vthread PID VTID) sending to a local
 *   server, which answers them through the service, and a local thread's
 *   notification on the service channel (ri_vthread_paths);
 * - the service's receive info for a client in another process, and for an
 *   operation a server in another process forwards;
 * - a REPLY timeout on a notification the service holds;
 * - the priority such a notification lends a busy service thread before
 *   receive and the thread that takes it;
 * - a send for a virtual thread whose receiver, readied, blocks in a timed
 *   send of its own before the hand-off returns: the hand-off must not arm a
 *   timeout of the receiver;
 * - a ChannelDestroy waiting on the service for a virtual thread's send, which
 *   the service answers with MsgReply (refused) and then MsgError;
 * - a reply to a virtual thread's send while its hand-off is held after the
 *   receiver was readied;
 * - two replies, and a reply and a ChannelDestroy, racing to end one virtual
 *   thread's send, each held before it ends it while the other runs;
 * - a ChannelDestroy that meets a virtual thread's send while a hand-off to a
 *   waiting receiver is held before the send names its connection;
 * - a ConnectDetach of a network connection restarted midway through the
 *   wakes of its virtual threads;
 * - a send for a virtual thread held past the wakes of a ConnectDetach of its
 *   network connection;
 * - an rcvid lookup and a ConnectDetach of a network connection to a global
 *   channel, which has no server process;
 * - all of it again after the service channel is destroyed under the
 *   connections: every call must fail, and none may fault.
 *
 * The hand-off and claimed-receiver cases use /bin/inject to hold a window
 * open. Each exchange completes before the next one starts.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <pthread.h>
#include <semaphore.h>
#include <signal.h>
#include <spawn.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/calls.h>
#include <sys/node.h>
#include <sys/rtmux-core.h>
#include <sys/states.h>
#include <sys/wait.h>

#include "test.h"

struct ri_send {
    int coid;
    atomic_int done;
};

static void *ri_sender(void *raw)
{
    struct ri_send *s = raw;
    char req = 'r', rep = 0;

    (void) msg_send(s->coid, &req, 1, &rep, 1);
    atomic_store(&s->done, 1);
    return NULL;
}

/* A send on the NETCON connection, as the service makes for virtual thread 1:
 * its reply arguments are the thread's number and its description.
 */
static int ri_netcon_send(int ncoid)
{
    struct _vtid_info vt;
    char req = 'n';
    iov_t siov;

    memset(&vt, 0, sizeof vt);
    SETIOV(&siov, &req, 1);
    return msg_sendv(ncoid, &siov, 1, (iov_t *) (void *) &vt, 1) == -1 ? errno
                                                                       : 0;
}

/* What the calls that take an rcvid make of one that names the NETCON
 * connection: errno of msg_info, msg_error and msg_reply, in that order.
 */
static void ri_rcvid_calls(int rcvid, int err[3])
{
    struct _msg_info info;
    char rep = 0;

    err[0] = msg_info(rcvid, &info) == -1 ? errno : 0;
    err[1] = msg_error(rcvid, EINTR) == -1 ? errno : 0;
    err[2] = msg_reply(rcvid, 0, &rep, 1) == -1 ? errno : 0;
}

/* A thread of the local server or of a client of the remote IPC service: one
 * call, its result and errno, and whether it returned.
 */
struct ri_call {
    int op; /* RI_* */
    int id; /* chid or rcvid or coid */
    int rc, err;
    char buf[8];
    struct _msg_info info;
    atomic_int done;
    atomic_int send_go; /* claimed forward starts after the send-pick watch */
};

/* The held hand-off keeps its hart, and the destroy that waits for it keeps
 * another busy. Nothing else the test waits for runs on either.
 */
#define RI_HANDOFF_HELD_MASK 2U
#define RI_HANDOFF_DESTROY_MASK 4U
#define RI_HANDOFF_MAIN_MASK (~(RI_HANDOFF_HELD_MASK | RI_HANDOFF_DESTROY_MASK))

enum {
    RI_RECEIVE,
    RI_READ,
    RI_DELIVER, /* ri_event */
    RI_REPLY,
    RI_ERROR,
    RI_NOTIFY,
    RI_NOTIFY_TIMED,
    RI_NOTIFY_PRIO,
    RI_DESTROY,
    RI_DESTROY_PINNED, /* on the hand-off test's hart for the destroy */
    RI_SERVE_PINNED    /* there too: receive one send and reply to it */
};

static struct sigevent ri_event;

static void *ri_call_run(void *raw)
{
    struct ri_call *c = raw;
    char ok[2] = {'o', 'k'};

    switch (c->op) {
    case RI_RECEIVE:
        test_receive_within(5000000000ULL);
        c->rc = msg_receive(c->id, c->buf, sizeof c->buf, &c->info);
        break;
    case RI_READ:
        c->rc = msg_read(c->id, c->buf, sizeof c->buf, 0);
        break;
    case RI_DELIVER:
        c->rc = msg_deliver_event(c->id, &ri_event);
        break;
    case RI_REPLY:
        c->rc = msg_reply(c->id, 0, ok, sizeof ok);
        break;
    case RI_ERROR:
        c->rc = msg_error(c->id, EIO);
        break;
    case RI_NOTIFY_TIMED: {
        uint64_t ns = 200000000ULL;

        (void) __timer_timeout(CLOCK_MONOTONIC, RTMUX_TIMEOUT_REPLY, NULL, &ns,
                               NULL);
        c->rc = msg_send_notification(c->id, 10, 1, 2);
        break;
    }
    case RI_NOTIFY_PRIO:
        c->rc = msg_send_notification(c->id, 30, 1, 2);
        break;
    case RI_DESTROY:
        c->rc = channel_destroy(c->id);
        break;
    case RI_DESTROY_PINNED:
        c->rc = test_pin_mask(RI_HANDOFF_DESTROY_MASK) == 0
                    ? channel_destroy(c->id)
                    : -1;
        break;
    case RI_SERVE_PINNED:
        c->rc = test_pin_mask(RI_HANDOFF_DESTROY_MASK);
        if (c->rc == 0) {
            test_receive_within(20000000000ULL);
            c->rc = msg_receive(c->id, c->buf, sizeof c->buf, &c->info);
        }
        if (c->rc > 0)
            c->rc = msg_reply(c->rc, 0, ok, sizeof ok);
        break;
    default:
        c->rc = msg_send_notification(c->id, 10, 1, 2);
        break;
    }
    c->err = c->rc == -1 ? errno : 0;
    atomic_store(&c->done, 1);
    return NULL;
}

static void *ri_claimed_forward(void *raw)
{
    struct ri_call *op = raw;

    if (!test_wait_flag(&op->send_go, 1, 10000)) {
        op->rc = -1;
        atomic_store(&op->done, 1);
        return NULL;
    }
    return ri_call_run(op);
}

static bool ri_call_start(pthread_t *t, struct ri_call *c, int op, int id)
{
    memset(c, 0, sizeof *c);
    c->op = op;
    c->id = id;
    return pthread_create(t, NULL, ri_call_run, c) == 0;
}

/* Wait ms at most for c's call to return: joined then, and its result may be
 * read; detached otherwise, still writing it (c is static for that reason).
 */
static bool ri_call_end(pthread_t t, struct ri_call *c, int ms)
{
    if (!test_wait_flag(&c->done, 1, ms)) {
        (void) pthread_detach(t);
        return false;
    }
    (void) pthread_join(t, NULL);
    return true;
}

/* The coid the remote thread is described with: not the network connection's,
 * which the kernel goes by.
 */
#define RI_REMOTE_COID 77

/* The service's send for virtual thread vtid on the network connection ncoid:
 * one byte, and the description of the remote thread, whose coid is remote.
 */
static int ri_vthread_send_as(int ncoid, int vtid, char byte, int remote)
{
    struct _vtid_info vt;
    iov_t siov;

    memset(&vt, 0, sizeof vt);
    vt.coid = (uint32_t) remote;
    vt.priority = 12;
    vt.srcmsglen = 1;
    vt.dstmsglen = 2;
    SETIOV(&siov, &byte, 1);
    return msg_sendv(ncoid, &siov, 1, (iov_t *) (void *) &vt, vtid);
}

static int ri_vthread_send(int ncoid, int vtid, char byte)
{
    return ri_vthread_send_as(ncoid, vtid, byte, RI_REMOTE_COID);
}

/* The service takes what its service channel holds for it: a request from a
 * local thread blocked on one of its network connections (a notification
 * whose value is the rcvid), reads the payload and answers it.
 * Returns the bytes read, or -1.
 *
 * A ChannelDestroy that has to tell the service about a virtual thread's send
 * is completed by MsgError, not by a reply; left unanswered it never returns.
 */
static int ri_service_receive(int svc,
                              char *out,
                              int capacity,
                              struct _notification *n,
                              struct _msg_info *info)
{
    int rc;
    test_receive_within(5000000000ULL);
    rc = msg_receive(svc, n, sizeof *n, info);
    if (rc != 0)
        return -1;
    rc = msg_read(n->value.sival_int, out, capacity, 0);
    if (msg_reply(n->value.sival_int, 0, NULL, 0) == -1 && errno == EINVAL)
        (void) msg_error(n->value.sival_int, EOK); /* a ChannelDestroy */
    return rc;
}

static int ri_service_answer(int svc, char out[2])
{
    struct _notification n;
    struct _msg_info info;

    return ri_service_receive(svc, out, 2, &n, &info);
}

struct ri_forward {
    int svc, coid, count;
    int claim_rc, claim_err;
    atomic_int go;
    struct _notification note;
    struct _msg_info info;
    char bytes[sizeof(int)];
};

static void *ri_forward_receiver(void *raw)
{
    struct ri_forward *f = raw;

    f->count = ri_service_receive(f->svc, f->bytes, sizeof f->bytes, &f->note,
                                  &f->info);
    return NULL;
}

static void *ri_forward_claimer(void *raw)
{
    struct ri_forward *f = raw;
    uint64_t immediate = 0;
    char req = 'c';

    f->claim_rc = test_pin_mask(2);
    if (f->claim_rc || !test_wait_flag(&f->go, 1, 10000))
        return NULL;
    if (__timer_timeout(CLOCK_MONOTONIC,
                        RTMUX_TIMEOUT_SEND | RTMUX_TIMEOUT_REPLY, NULL,
                        &immediate, NULL) == -1)
        return NULL;
    f->claim_rc = msg_send(f->coid, &req, 1, NULL, 0);
    f->claim_err = errno;
    return NULL;
}

enum ri_delivery { RI_QUEUED, RI_DIRECT, RI_CLAIMED };

/* A positive pending loan proves the notification was enqueued before the
 * claiming send is released or the arriving receiver enters its receive.
 */
static void ri_forward_info(int svc,
                            int coid,
                            int lch,
                            int ncoid,
                            int rcvid,
                            enum ri_delivery path,
                            const char *pid)
{
    static struct ri_call operations[3];
    struct ri_call *op = &operations[path];
    struct ri_forward f = {.svc = svc, .coid = coid, .count = -1};
    struct stall_watch watch = {.pid = -1};
    pthread_t receiver, claimer, sender;
    bool receiving = false, claiming = false, sending = false;
    bool queued = false, answered = false;
    int vtid = rcvid >> 16;
    bool reply = path != RI_DIRECT;
    char tid[24], detail[200];
    const char *name = path == RI_QUEUED   ? "remote_ipc queued reply origin"
                       : path == RI_DIRECT ? "remote_ipc parked error origin"
                                           : "remote_ipc matched reply origin";

    if (path == RI_CLAIMED && test_pin_mask(~2U) != 0)
        goto out;
    if (path == RI_QUEUED) {
        struct _notification unused;
        test_receive_within(1000000ULL);
        if (msg_receive_r(svc, &unused, sizeof unused, NULL) != -ETIMEDOUT)
            goto out;
        receiver = pthread_self();
    } else {
        receiving = test_start_thread(&receiver, SCHED_FIFO, 10,
                                      ri_forward_receiver, &f) == 0;
        if (!receiving || !test_thread_blocked(receiver, STATE_RECEIVE))
            goto out;
    }
    if (path != RI_DIRECT) {
        struct sched_param sp;
        if (__sched_get(0, (int) receiver, &sp) == -1 ||
            sp.sched_curpriority >= 23)
            goto out;
    }
    /* Create the forwarding thread before holding a hart in send-pick. */
    op->id = rcvid;
    op->op = reply ? RI_REPLY : RI_ERROR;
    sending =
        test_start_thread(&sender, SCHED_FIFO, 23,
                          path == RI_CLAIMED ? ri_claimed_forward : ri_call_run,
                          op) == 0;
    if (!sending)
        goto out;
    if (path == RI_CLAIMED) {
        claiming = pthread_create(&claimer, NULL, ri_forward_claimer, &f) == 0;
        if (!claiming)
            goto out;
        snprintf(tid, sizeof tid, "%u", (unsigned) claimer);
        if (inject_run("stall-send-pick", pid, tid) != 0 ||
            stall_watch_start(&watch, "send-pick") != 0)
            goto out;
        atomic_store(&f.go, 1);
        if (!stall_watch_entered(&watch))
            goto out;
    }
    atomic_store(&op->send_go, 1);
    if (path != RI_DIRECT) {
        struct sched_param sp;
        for (int i = 0; i < 200; ++i) {
            if (__sched_get(0, (int) receiver, &sp) != -1 &&
                sp.sched_curpriority == 23) {
                queued = true;
                break;
            }
            sleep_ms(5);
        }
        if (path == RI_QUEUED)
            ri_forward_receiver(&f);
    }
out:
    atomic_store(&op->send_go, 1);
    if (claiming)
        atomic_store(&f.go, 1);
    stall_watch_finish(&watch);
    if (claiming)
        (void) pthread_join(claimer, NULL);
    if (receiving)
        (void) pthread_join(receiver, NULL);
    /* A missed match times out the original receive. Drain only for cleanup
     * so the service can finish its later rounds. f.count records the miss.
     */
    if (sending && f.count < 0 && test_thread_blocked(sender, STATE_REPLY)) {
        char unused[2];
        (void) ri_service_answer(svc, unused);
    }
    if (sending)
        answered = ri_call_end(sender, op, 3000) && op->rc == 0;
    if (path == RI_CLAIMED)
        (void) test_pin_mask(~0U);
    snprintf(detail, sizeof detail,
             "read=%d code=%d nd=%#x srcnd=%#x pid=%d tid=%d chid=%d "
             "scoid=%#x coid=%d priority=%d lengths=%u/%u/%u queued=%d "
             "claim errno=%d answered=%d",
             f.count, f.note.code, (unsigned) f.info.nd,
             (unsigned) f.info.srcnd, (int) f.info.pid, f.info.tid, f.info.chid,
             f.info.scoid, f.info.coid, f.info.priority, f.info.msglen,
             f.info.srcmsglen, f.info.dstmsglen, queued, f.claim_err, answered);
    int error = 0;
    if (!reply)
        memcpy(&error, f.bytes, sizeof f.bytes);
    check(answered && f.count == (reply ? 2 : (int) sizeof error) &&
              (reply ? memcmp(f.bytes, "ok", 2) == 0 : error == EIO) &&
              f.note.code == (reply ? __KSYS_MSG_REPLYV : __KSYS_MSG_ERROR) &&
              f.note.value.sival_int ==
                  (int) (((unsigned) (sender - 1) << 16) | (ncoid & 0xffff)) &&
              f.info.nd == RTMUX_LOCAL_NODE &&
              f.info.srcnd == RTMUX_LOCAL_NODE && f.info.pid == getpid() &&
              f.info.tid == (int) sender &&
              f.info.chid == lch && f.info.coid == vtid &&
              f.info.scoid == ((rcvid & 0xffff) | RTMUX_SIDE_CHANNEL) &&
              f.info.priority == 23 &&
              f.info.msglen == (reply ? 0 : sizeof(int)) &&
              f.info.srcmsglen == (reply ? 2 : sizeof(int)) &&
              f.info.dstmsglen == 0 &&
              f.info.endpoint_rights == RTMUX_CAP_ENDPOINT_ALL &&
              f.info.endpoint_cap && (path == RI_DIRECT || queued) &&
              (path != RI_CLAIMED ||
               (f.claim_rc == -1 && f.claim_err == ETIMEDOUT)),
          name, detail);
}

/* msg_key_data over one buffer; the raw status (0 or minus an errno). */
static int ri_keydata(int rcvid,
                      int op,
                      uint32_t key,
                      uint32_t *out,
                      const void *msg,
                      size_t len)
{
    iov_t iov;

    SETIOV(&iov, (void *) msg, len);
    return msg_key_data_r(rcvid, op, key, out, &iov, 1);
}

/* The remote IPC sites the fixture drives (enum inject_remote_site). */
static const char *const ri_sites[] = {
    "lookup_rcvid: the service names a local thread",
    "lookup_rcvid: an rcvid names a virtual thread",
    "remote_ipc_unqueue: the virtual thread's channel",
    "remote_ipc_send: a reply or error ends the virtual thread's wait",
    "remote_ipc_send: the caller waits on the service",
    "remote_ipc_msg: a notification queued on the service channel",
    "msg_sendv: a virtual thread's send taken by a receiver",
    "msg_sendv: a virtual thread's send queued",
    "msg_info: a virtual thread's receive info",
};

/* An event delivered to virtual thread rcvid goes to the service as the caller
 * gave it: the caller's copy changes while the call is held, once the kernel
 * has copied it and before it forwards it (STALL_EVENT_COPIED).
 */
static void ri_deliver_event(int svc, int rcvid, const char *pid)
{
    static const char *const name =
        "remote_ipc forwards the event that was copied";
    static struct ri_call deliver;
    struct inject_serve serve = {.pid = -1, .to = -1, .from = -1};
    struct _notification n = {0};
    struct _msg_info info;
    struct sigevent got;
    struct timespec armed;
    bool held, inside, ended;
    char detail[160];
    pthread_t t;
    int count;

    memset(&ri_event, 0, sizeof ri_event);
    memset(&got, 0, sizeof got);
    SIGEV_NOTIFICATION_INIT(&ri_event, 1, 10, 1, 1111);
    if (inject_serve_start(&serve) != 0) {
        test_fail(name, "the inject helper did not start");
        return;
    }
    (void) clock_gettime(CLOCK_MONOTONIC, &armed);
    if (inject_serve_cmd(&serve, "stall-event-copied %s 5000", pid) != 0 ||
        !ri_call_start(&t, &deliver, RI_DELIVER, rcvid)) {
        test_fail(name, "arm or pthread_create failed");
        inject_serve_stop(&serve);
        (void) inject_run("stall-event-copied", "2147483647", "1");
        return;
    }
    held = inject_serve_cmd(&serve, "site-wait event-copied") == 0;
    ri_event.sigev_value.sival_int = 2222;
    inside = ms_since(&armed) < 5000;
    (void) inject_serve_cmd(&serve, "site-release event-copied");
    count = ri_service_receive(svc, (char *) &got, sizeof got, &n, &info);
    ended = ri_call_end(t, &deliver, 5000);
    inject_serve_stop(&serve);
    snprintf(detail, sizeof detail,
             "hold taken %d, changed inside it %d, service code=%d read=%d "
             "value=%d; deliver %s rc=%d errno=%d",
             held, inside, n.code, count, got.sigev_value.sival_int,
             ended ? "returned" : "did not return", ended ? deliver.rc : 0,
             ended ? deliver.err : 0);
    check(held && inside && n.code == __KSYS_MSG_DELIVER_EVENT &&
              count == (int) sizeof got && got.sigev_value.sival_int == 1111 &&
              ended && deliver.rc == 0,
          name, detail);
}

/* The paths a remote client's requests take, all in this process: svc is the
 * service channel, coid a plain connection to it. A second channel stands
 * for a local server; the service's network connection to it carries
 * remote credentials and two virtual threads (/bin/inject net-cred and
 * net-vthread). Each virtual thread sends to the local server, once to a
 * receiver that waits and once queued; the local server answers one with a
 * reply and one with an error, which the kernel forwards to the service,
 * and the service reads and answers them as it would. A local thread's
 * notification on the service channel waits there for the service.
 */
static void ri_vthread_paths(int svc, int coid, const char *pid, bool ordinary)
{
    /* A caller left waiting is detached and outlives us: one record each. */
    static struct ri_call srv, note;
    pthread_t ts, tn;
    char cbuf[16], detail[200], got[2] = {0, 0};
    struct _msg_info info;
    int lch, ncoid, rc, rcv5 = -1, rcv6 = -1;

    lch = channel_create(0);
    ncoid = lch == -1 ? -1
                      : connect_attach(0, getpid(), lch, RTMUX_SIDE_CHANNEL,
                                       RTMUX_FLG_COF_NETCON);
    snprintf(cbuf, sizeof cbuf, "%d", ncoid);
    if (ncoid == -1 || inject_run("net-cred", pid, cbuf) != 0 ||
        inject_run("net-vthread", pid, "5") != 0 ||
        inject_run("net-vthread", pid, "6") != 0 ||
        inject_run("remote-reach", "0", "reset") != 0) {
        test_fail("remote_ipc virtual thread fixture", strerror(errno));
        goto out;
    }

    /* Virtual thread 5 sends to a receiver that waits. */
    if (!ri_call_start(&ts, &srv, RI_RECEIVE, lch)) {
        test_fail("remote_ipc local server", strerror(errno));
        goto out;
    }
    (void) test_thread_blocked(ts, STATE_RECEIVE);
    rc = ri_vthread_send(ncoid, 5, 'a');
    (void) pthread_join(ts, NULL);
    rcv5 = srv.rc;
    snprintf(detail, sizeof detail,
             "send rc=%d; rcvid=%#x errno=%d byte=%c info coid=%d prio=%d", rc,
             rcv5, srv.err, srv.buf[0], (int) srv.info.coid,
             (int) srv.info.priority);
    check(rc == 1 && rcv5 > 0 && (rcv5 >> 16) == 5 && srv.buf[0] == 'a' &&
              srv.info.coid == RI_REMOTE_COID,
          "remote_ipc virtual thread sends to a waiting receiver", detail);

    /* Virtual thread 6 sends with no receiver: queued, then received. */
    rc = ri_vthread_send(ncoid, 6, 'b');
    if (!ri_call_start(&ts, &srv, RI_RECEIVE, lch)) {
        test_fail("remote_ipc local server", strerror(errno));
        goto out;
    }
    (void) pthread_join(ts, NULL);
    rcv6 = srv.rc;
    snprintf(detail, sizeof detail, "send rc=%d; rcvid=%#x errno=%d byte=%c",
             rc, rcv6, srv.err, srv.buf[0]);
    check(rc == 1 && rcv6 > 0 && (rcv6 >> 16) == 6 && srv.buf[0] == 'b',
          "remote_ipc virtual thread send queued, then received", detail);

    memset(&info, 0, sizeof info);
    rc = msg_info(rcv5, &info);
    snprintf(detail, sizeof detail, "rc=%d errno=%d coid=%d prio=%d", rc,
             rc == -1 ? errno : 0, (int) info.coid, (int) info.priority);
    check(rc == 0 && info.coid == RI_REMOTE_COID && info.priority == 12,
          "remote_ipc msg_info of a virtual thread's rcvid", detail);

    /* A message key for a network connection's rcvid is made here, from the
     * connection, not its virtual thread: CALCULATE on one rcvid mints the
     * connection's secret, and VERIFY accepts it on another of its rcvids.
     */
    {
        static const char msg[] = "remote-key";
        uint32_t k = 0, ok = ~0u;
        int rc2;

        rc = ri_keydata(rcv5, RTMUX_KEYDATA_CALCULATE, 0, &k, msg, sizeof msg);
        rc2 = rcv6 > 0 ? ri_keydata(rcv6, RTMUX_KEYDATA_VERIFY, k, &ok, msg,
                                    sizeof msg)
                       : -1;
        snprintf(detail, sizeof detail,
                 "calculate on rcvid %#x rc=%d, verify on rcvid %#x rc=%d "
                 "out=%#x",
                 rcv5, rc, rcv6, rc2, (unsigned) ok);
        check(rc == 0 && rc2 == 0 && ok == 0,
              "remote_ipc msg_key_data on a network connection's rcvids",
              detail);
    }

    /* msg_readiov names the client's pages: a remote client has none here. */
    if (!ordinary) {
        struct iovec piov[1];

        rc = msg_readiov(rcv5, piov, 1, 0, 0, NULL);
        snprintf(detail, sizeof detail, "rc=%d errno=%d", rc,
                 rc == -1 ? errno : 0);
        check(rc == -1 && errno == EREMOTE,
              "remote_ipc msg_readiov of a virtual thread's rcvid", detail);
    }

    /* A forwarded read supplies a destination even when the service returns
     * fewer bytes than fit. Check both the advertised capacity and the copy.
     */
    if (rcv5 > 0) {
        static struct ri_call read;
        struct _notification request;
        bool answered = false;
        if (ri_call_start(&ts, &read, RI_READ, rcv5)) {
            test_receive_within(5000000000ULL);
            if (msg_receive(svc, &request, sizeof request, &info) == 0)
                answered = msg_reply(request.value.sival_int, 2, "ok", 2) == 0;
            answered = ri_call_end(ts, &read, 5000) && answered;
        }
        snprintf(detail, sizeof detail, "answered=%d read=%d capacity=%u",
                 answered, answered ? read.rc : -1, info.dstmsglen);
        check(answered && request.code == __KSYS_MSG_READV &&
                  info.dstmsglen == sizeof read.buf && read.rc == 2 &&
                  memcmp(read.buf, "ok", 2) == 0,
              "remote_ipc forwarded read destination capacity", detail);
    }

    if (!ordinary && rcv5 > 0)
        ri_deliver_event(svc, rcv5, pid);

    /* The local server's reply and error go to the service, which reads the
     * reply's bytes and answers each.
     */
    if (rcv5 > 0)
        ri_forward_info(svc, coid, lch, ncoid, rcv5, RI_QUEUED, pid);
    if (rcv6 > 0)
        ri_forward_info(svc, coid, lch, ncoid, rcv6, RI_DIRECT, pid);
    if (ordinary)
        goto out;
    if (sysconf(_SC_NPROCESSORS_ONLN) < 2) {
        test_skip("remote_ipc matched reply origin", "needs two harts");
    } else if (ri_vthread_send(ncoid, 5, 'c') == 1) {
        test_receive_within(2000000000ULL);
        rc = msg_receive(lch, got, sizeof got, NULL);
        if (rc > 0)
            ri_forward_info(svc, coid, lch, ncoid, rc, RI_CLAIMED, pid);
        else
            test_fail("remote_ipc matched reply origin", "missing request");
    } else {
        test_fail("remote_ipc matched reply origin", "virtual send failed");
    }

    /* A local thread's notification on the service channel waits there for
     * the service, which takes it and answers it.
     */
    if (ri_call_start(&tn, &note, RI_NOTIFY, coid)) {
        struct _notification nb;
        bool done;

        (void) test_thread_blocked(tn, STATE_NET_SEND);
        test_receive_within(5000000000ULL);
        rc = msg_receive_r(svc, &nb, sizeof nb, NULL);
        if (rc < -0xffff)
            (void) msg_reply(-rc, 0, NULL, 0);
        done = ri_call_end(tn, &note, 5000);
        snprintf(detail, sizeof detail,
                 "service receive rc=%d; notify %s rc=%d errno=%d", rc,
                 done ? "returned" : "did not return", done ? note.rc : 0,
                 done ? note.err : 0);
        check(rc < -0xffff && done && note.rc == 0,
              "remote_ipc notification on the service channel is answered",
              detail);
    }

    for (unsigned i = 0; i < sizeof ri_sites / sizeof ri_sites[0]; ++i) {
        char mask[16];
        snprintf(mask, sizeof mask, "%#x", 1U << i);
        snprintf(detail, sizeof detail, "remote_ipc reaches %s", ri_sites[i]);
        check(inject_run("remote-reach", mask, NULL) == 0, detail, mask);
    }
out:
    if (ncoid != -1) {
        (void) __connect_detach((uint64_t) ncoid);

        /* The service's last reference is gone: the rcvid names no client. */
        if (!ordinary && rcv5 > 0) {
            uint32_t ok = 0;

            rc = ri_keydata(rcv5, RTMUX_KEYDATA_VERIFY, 0, &ok, "x", 1);
            snprintf(detail, sizeof detail, "rc=%d out=%#x", rc,
                     (unsigned) ok);
            check(rc == -ESRCH,
                  "remote_ipc msg_key_data on a detached network connection's "
                  "rcvid",
                  detail);
        }
    }
    if (lch != -1)
        (void) channel_destroy(lch);
}

/* ri_netcon_rearm: the receiver R of virtual thread sends, which then sends
 * with a REPLY timeout of its own to a second server S; the virtual thread's
 * sender V; and how far each round has got.
 */
#define RI_REARM_TRIES 1000 /* rounds that must test the hand-off */
#define RI_REARM_ATTEMPTS (RI_REARM_TRIES + RI_REARM_TRIES / 10)
#define RI_REARM_REPLY_NS 8000000000ULL /* R's own REPLY timeout */

struct ri_rearm {
    int lch, l2coid, l2ch, ncoid, svc;
    atomic_int round;       /* main: the round V may send in */
    atomic_int received;    /* R: the round it received */
    atomic_int s_received;  /* S: the round whose send it holds */
    atomic_int s_go;        /* main: the round S may reply in */
    atomic_int own_done;    /* R: the round whose own send returned */
    atomic_int own_ok;      /* R: the round whose own send was answered */
    atomic_int sent;        /* V: the round whose send returned */
    atomic_int drain;       /* main: answer the service until cleared */
    atomic_int stop;
    atomic_int r_err, own_err; /* R's, read unjoined if need be */
    atomic_int v_rc;
};

/* R, on hart 1: receive a virtual thread's send, send to S with a REPLY
 * timeout, then answer the virtual thread (through the service). A receive
 * that ends otherwise ends the loop, its errno kept; so does an own send that
 * fails other than by timing out, or is not timed (own_err), after the answer.
 */
static void *ri_rearm_receiver(void *raw)
{
    struct ri_rearm *x = raw;
    char buf[2], ok = 'k', rep;

    (void) test_pin_mask(2);
    for (int i = 1; !atomic_load(&x->stop); i++) {
        int rcvid = msg_receive(x->lch, buf, sizeof buf, NULL);
        uint64_t ns = RI_REARM_REPLY_NS;

        if (rcvid <= 0) {
            atomic_store(&x->r_err, rcvid == -1 ? errno : -1);
            break;
        }
        atomic_store(&x->received, i);
        if (__timer_timeout(CLOCK_MONOTONIC, RTMUX_TIMEOUT_REPLY, NULL, &ns,
                            NULL) == -1)
            atomic_store(&x->own_err, errno ? errno : -1);
        else if (msg_send(x->l2coid, &ok, 1, &rep, 1) == 0)
            atomic_store(&x->own_ok, i);
        else if (errno != ETIMEDOUT)
            atomic_store(&x->own_err, errno ? errno : -1);
        atomic_store(&x->own_done, i);
        (void) msg_reply(rcvid, 0, &ok, 1);
        if (atomic_load(&x->own_err))
            break;
    }
    return NULL;
}

/* S, on hart 2: hold each of R's sends until main lets it reply. */
static void *ri_rearm_server(void *raw)
{
    struct ri_rearm *x = raw;
    char buf, ok = 'k';

    (void) test_pin_mask(4);
    for (int i = 1;; i++) {
        test_receive_within(30000000000ULL);
        int rcvid = msg_receive(x->l2ch, &buf, 1, NULL);

        if (rcvid <= 0)
            break;
        atomic_store(&x->s_received, i);
        while (atomic_load(&x->s_go) < i && !atomic_load(&x->stop))
            sleep_ms(1);
        (void) msg_reply(rcvid, 0, &ok, 1);
    }
    return NULL;
}

/* V, on hart 3: the service's send for virtual thread 7, once per round. */
static void *ri_rearm_sender(void *raw)
{
    struct ri_rearm *x = raw;

    (void) test_pin_mask(8);
    for (int i = 1; !atomic_load(&x->stop); i++) {
        while (atomic_load(&x->round) < i && !atomic_load(&x->stop))
            sleep_ms(1);
        if (atomic_load(&x->stop))
            break;
        atomic_store(&x->v_rc, ri_vthread_send(x->ncoid, 7, 'x'));
        atomic_store(&x->sent, i);
    }
    return NULL;
}

/* At cleanup, R's answer to a virtual thread waits on the service, and so may
 * the destroy of R's channel: answer whenever either gets there, until every
 * thread is joined.
 */
static void *ri_rearm_drainer(void *raw)
{
    struct ri_rearm *x = raw;
    char got[2];

    while (atomic_load(&x->drain))
        (void) ri_service_answer(x->svc, got);
    return NULL;
}

/* A send for a virtual thread that hands its message to a waiting receiver
 * readies the receiver, which can then run on another hart and block in a send
 * of its own with a REPLY timeout before the hand-off returns. Hold the
 * hand-off there until the receiver is reply-blocked, then let it go with an
 * arm of the receiver's timeout held (timeout-start) and the receiver's own
 * send answered meanwhile. The hand-off has no wait of the receiver's to time:
 * it must not reach that arm. One that does binds the receiver's timer to a
 * wait that ended, and the timer ends the receiver's next receive.
 */
static void ri_netcon_rearm(int svc, const char *pid)
{
    static struct ri_rearm x;
    struct inject_serve srv = {.pid = -1, .to = -1, .from = -1};
    pthread_t tr, ts, tv, td;
    bool have_r = false, have_s = false, have_v = false, serving = false;
    bool drainer;
    int tries, rounds = 0, slow = 0, misbound = 0, lost = 0, n;
    char cbuf[16], tid[24], got[2], detail[200];

    if (sysconf(_SC_NPROCESSORS_ONLN) < 4) {
        test_skip("remote_ipc hand-off arms no receiver timeout",
                  "needs four harts");
        return;
    }
    memset(&x, 0, sizeof x);
    x.l2ch = x.l2coid = -1;
    /* This thread and the inject helper on hart 0, off V's held hart 3. */
    (void) test_pin_mask(1);
    x.lch = channel_create(0);
    x.ncoid = x.lch == -1 ? -1
                          : connect_attach(0, getpid(), x.lch,
                                           RTMUX_SIDE_CHANNEL,
                                           RTMUX_FLG_COF_NETCON);
    snprintf(cbuf, sizeof cbuf, "%d", x.ncoid);
    if (x.ncoid == -1 || !test_chan_open(0, &x.l2ch, &x.l2coid) ||
        inject_run("net-cred", pid, cbuf) != 0 ||
        inject_run("net-vthread", pid, "7") != 0 ||
        inject_serve_start(&srv) != 0) {
        test_fail("remote_ipc hand-off arm fixture", strerror(errno));
        goto out;
    }
    serving = true;
    have_r = pthread_create(&tr, NULL, ri_rearm_receiver, &x) == 0;
    have_s = have_r && pthread_create(&ts, NULL, ri_rearm_server, &x) == 0;
    have_v = have_s && pthread_create(&tv, NULL, ri_rearm_sender, &x) == 0;
    if (!have_v)
        goto out;
    snprintf(tid, sizeof tid, "%u", (unsigned) tr);
    for (tries = 1; tries <= RI_REARM_ATTEMPTS && rounds < RI_REARM_TRIES;
         tries++) {
        bool armed, taken = false, passed = false;

        if (!test_thread_blocked(tr, STATE_RECEIVE) ||
            inject_serve_cmd(&srv, "stall-netcon-ready %s 10000", pid) != 0)
            break;
        atomic_store(&x.round, tries);
        if (inject_serve_cmd(&srv, "site-wait netcon-ready") != 0)
            break;
        /* R received and is blocked in its own send. Its hart arms R's own
         * timer as it switches away, microseconds after the state seen here;
         * only then may an arm of R's timeout hold, so R's does not. A round
         * that finds R past that wait already (this thread was held off
         * longer than R's timeout) tests nothing.
         */
        armed = test_wait_flag(&x.s_received, tries, 5000) &&
                test_thread_blocked(tr, STATE_REPLY);
        if (armed) {
            sleep_ms(2);
            armed = inject_serve_cmd(&srv, "stall-timeout-start %s %s 2000",
                                     pid, tid) == 0;
        }
        (void) inject_serve_cmd(&srv, "site-release netcon-ready");
        /* The hand-off gets past the old arm's place, or holds in an arm. */
        for (int ms = 0; armed && ms < 10000; ms++) {
            if (inject_serve_cmd(&srv, "site-status timeout-start") == 0) {
                taken = true;
                break;
            }
            if (inject_serve_cmd(&srv, "site-status netcon-passed") == 0) {
                passed = true;
                break;
            }
            sleep_ms(1);
        }
        /* The hold the probe takes is sticky: a stray arm that held and
         * expired while this thread was held off reads as passed too.
         */
        if (passed && inject_serve_cmd(&srv, "site-status timeout-start") == 0)
            taken = true;
        /* Disarmed before R runs on, unless a stray arm is held: R's own send
         * is then answered under it.
         */
        if (armed && !taken)
            (void) inject_serve_cmd(&srv, "stall-timeout-start 2147483647 1 1");
        atomic_store(&x.s_go, tries);
        if (!test_wait_flag(&x.own_done, tries, 10000) ||
            atomic_load(&x.own_err))
            lost++; /* R's own send hung, failed or was not timed */
        if (taken) {
            misbound++;
            (void) inject_serve_cmd(&srv, "site-release timeout-start");
            (void) inject_serve_cmd(&srv,
                                    "stall-timeout-start 2147483647 1 1");
        }
        n = ri_service_answer(svc, got);
        /* V's send returns 1 once handed off. */
        if (n != 1 || !test_wait_flag(&x.sent, tries, 5000) ||
            atomic_load(&x.v_rc) != 1)
            lost++;
        if (lost) {
            printf("ri_netcon_rearm: round %d lost: armed %d, taken %d, passed "
                   "%d, own done %d ok %d err %d, answer %d, sent %d rc %d\n",
                   tries, armed, taken, passed, atomic_load(&x.own_done),
                   atomic_load(&x.own_ok), atomic_load(&x.own_err), n,
                   atomic_load(&x.sent), atomic_load(&x.v_rc));
            break;
        }
        /* A round tested nothing if its netcon hold expired before its release
         * or R's own timer ended R's wait first (this thread was held off that
         * long): it is slow, not lost.
         */
        if (taken || (passed && atomic_load(&x.own_ok) == tries))
            rounds++;
        else
            slow++;
        if (taken) {
            /* The stray timer, if any, ends R's next receive. */
            sleep_ms((long) (RI_REARM_REPLY_NS / 1000000) + 500);
            break;
        }
    }
out:
    atomic_store(&x.stop, 1);
    atomic_store(&x.round, INT32_MAX);
    atomic_store(&x.s_go, INT32_MAX);
    if (serving) {
        (void) inject_serve_cmd(&srv, "stall-netcon-ready 2147483647 1");
        (void) inject_serve_cmd(&srv, "site-release netcon-ready");
        (void) inject_serve_cmd(&srv, "site-release timeout-start");
        inject_serve_stop(&srv);
    }
    /* Destroying the channels ends R's receive and own send and S's receive;
     * the drainer answers what R and lch's destroy wait on the service for.
     */
    x.svc = svc;
    atomic_store(&x.drain, 1);
    drainer = pthread_create(&td, NULL, ri_rearm_drainer, &x) == 0;
    if (!drainer) {
        /* R, and lch's destroy, may wait on the service for good: leave lch
         * alone and the threads unjoined, R possibly blocked until exit.
         */
        test_fail("remote_ipc hand-off arm fixture", "no service drainer");
        have_r = have_s = have_v = false;
    }
    if (x.l2ch != -1)
        (void) channel_destroy(x.l2ch);
    /* Let that answer through: R then receives again, or ends. */
    if (have_r)
        (void) test_thread_blocked(tr, STATE_RECEIVE);
    if (x.lch != -1 && drainer)
        (void) channel_destroy(x.lch);
    if (have_v)
        (void) pthread_join(tv, NULL);
    if (have_s)
        (void) pthread_join(ts, NULL);
    if (have_r)
        (void) pthread_join(tr, NULL);
    /* The network connection last: the service can complete neither lch's
     * destroy of an unanswered virtual send nor an answer of R's still on its
     * way once the connection is detached.
     */
    if (x.ncoid != -1)
        (void) __connect_detach((uint64_t) x.ncoid);
    atomic_store(&x.drain, 0);
    if (drainer)
        (void) pthread_join(td, NULL);
    (void) test_pin_mask(~0U);
    snprintf(detail, sizeof detail,
             "%d of %d rounds, %d slow, %d reached the receiver's arm, %d "
             "lost; receiver's last receive errno %d, own send errno %d",
             rounds, RI_REARM_TRIES, slow, misbound, lost,
             atomic_load(&x.r_err), atomic_load(&x.own_err));
    printf("ri_netcon_rearm: %s\n", detail);

    /* Every wanted round complete, slow ones apart, or the last round the stray
     * arm ended.
     */
    check(have_v && lost == 0 && (rounds == RI_REARM_TRIES || misbound > 0),
          "remote_ipc hand-off arm fixture", detail);
    check(misbound == 0 && atomic_load(&x.r_err) != ETIMEDOUT,
          "remote_ipc hand-off arms no receiver timeout", detail);
    if (x.l2coid != -1)
        (void) __connect_detach((uint64_t) x.l2coid);
}

/* A ChannelDestroy that finds a virtual thread's send on the channel waits on
 * the service for it, under an rcvid of the network connection. Only MsgError
 * completes that wait: a MsgReply to it fails with EINVAL and leaves it, and
 * the connection is freed once the destroy has finished and the client has
 * detached. The send is destroyed while queued and, in a second round, after a
 * local server received it.
 */
static void ri_destroy_reply(int svc, const char *pid, bool received)
{
    static const char *const used_key = "soul.connect.used";
    /* A caller left waiting is detached and outlives us: one record each. */
    static struct ri_call srvs[2];
    static struct ri_call destroys[2];
    struct ri_call *srv = &srvs[received];
    struct ri_call *d = &destroys[received];
    const char *name = received
                           ? "remote_ipc reply to a destroy of a received send"
                           : "remote_ipc reply to a destroy of a queued send";
    const char *freed =
        received ? "remote_ipc destroy of a received send frees its connection"
                 : "remote_ipc destroy of a queued send frees its connection";
    const char *vtid = received ? "9" : "8";
    struct _notification n;
    struct _msg_info info;
    long before = -1, after = -1;
    int lch = -1, ncoid = -1, sent = -1, status = 0;
    int rrc = 0, rerr = 0, erc = -1, eerr = 0, early = -1;
    int settled;
    pthread_t ts, td;
    bool held = false, finished = false;
    char cbuf[16], detail[200];

    if (kstats_quiet(-1, &used_key, &before, 1) != 0)
        goto fixture;
    lch = channel_create(0);
    ncoid = lch == -1 ? -1
                      : connect_attach(0, getpid(), lch, RTMUX_SIDE_CHANNEL,
                                       RTMUX_FLG_COF_NETCON);
    snprintf(cbuf, sizeof cbuf, "%d", ncoid);
    if (ncoid == -1 || inject_run("net-cred", pid, cbuf) != 0 ||
        inject_run("net-vthread", pid, vtid) != 0)
        goto fixture;
    sent = ri_vthread_send(ncoid, atoi(vtid), 'q');
    if (sent != 1)
        goto fixture;
    if (received && (!ri_call_start(&ts, srv, RI_RECEIVE, lch) ||
                     !ri_call_end(ts, srv, 5000) || srv->rc <= 0))
        goto fixture;
    if (!ri_call_start(&td, d, RI_DESTROY, lch))
        goto fixture;

    /* Past the detach notices of earlier connections, to the destroy's wait. */
    for (int i = 0; i < 16 && !held; i++) {
        test_receive_within(5000000000ULL);
        if (msg_receive(svc, &n, sizeof n, &info) != 0)
            break;
        held = n.code == __KSYS_MSG_ERROR;
    }
    if (held) {
        if (msg_read(n.value.sival_int, &status, sizeof status, 0) !=
            sizeof status)
            status = -1;
        rrc = msg_reply(n.value.sival_int, 0, "x", 1);
        rerr = rrc == -1 ? errno : 0;
        early = test_wait_flag(&d->done, 1, 50);
        erc = msg_error(n.value.sival_int, EOK);
        eerr = erc == -1 ? errno : 0;
    }
    finished = ri_call_end(td, d, 5000);
    (void) __connect_detach((uint64_t) ncoid);
    settled = kstats_wait(-1, used_key, before, 0, &after);
    snprintf(detail, sizeof detail,
             "held=%d status=%d; reply rc=%d errno=%d, destroy done early=%d; "
             "error rc=%d errno=%d; destroy done=%d rc=%d errno=%d",
             held, status, rrc, rerr, early, erc, eerr, finished,
             finished ? d->rc : -1, finished ? d->err : 0);
    check(held && status == ESRCH && rrc == -1 && rerr == EINVAL &&
              early == 0 && erc == 0 && finished && d->rc == 0,
          name, detail);
    snprintf(detail, sizeof detail, "%s %ld before, %ld after", used_key,
             before, after);
    check(settled == 0 && after == before, freed, detail);
    return;
fixture:
    snprintf(detail, sizeof detail, "send=%d errno=%d", sent, errno);
    test_fail(name, detail);
    if (ncoid != -1)
        (void) __connect_detach((uint64_t) ncoid);
    /* With the send outstanding the destroy would wait for this thread's own
     * answer: the channel is left to process exit.
     */
    if (lch != -1 && sent != 1)
        (void) channel_destroy(lch);
}

/* /bin/inject remote-reach: ksys_channel_destroy passed over a virtual
 * thread's unpublished send (REMOTE_DESTROY_AWAIT, bit 9).
 */
#define RI_REACH_DESTROY_AWAIT 0x200

static long ri_clock_ms(void)
{
    struct timespec t;

    (void) clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

/* The service's send for virtual thread 10, on a thread of its own. */
struct ri_vsend {
    int ncoid, vtid, rc;
    atomic_int done;
};

static void *ri_vsend_run(void *raw)
{
    struct ri_vsend *v = raw;

    v->rc = test_pin_mask(RI_HANDOFF_HELD_MASK) == 0
                ? ri_vthread_send(v->ncoid, v->vtid, 'h')
                : -errno;
    atomic_store(&v->done, 1);
    return NULL;
}

/* /bin/inject remote-reach: a server's operation on a virtual thread's rcvid
 * waited for the send to be whole (REMOTE_REPLY_AWAIT, bit 10).
 */
#define RI_REACH_REPLY_AWAIT 0x400

/* /bin/inject remote-reach: the service was told of a virtual thread's send
 * that its sender had not finished (REMOTE_FORWARD_UNWHOLE, bit 11). The
 * kernel looks as it posts the notice, so none posted at any time before the
 * send is whole goes unseen.
 */
#define RI_REACH_FORWARD_UNWHOLE 0x800

/* A send handed to a waiting receiver readies it before the send is whole.
 * Hold the hand-off there and let the receiver, on another hart, reply at once:
 * the reply must wait for the send, then reach the service.
 */
static void ri_reply_handoff(int svc, const char *pid)
{
    /* A caller left waiting is detached and outlives us: static records. */
    static struct ri_call server, d;
    static struct ri_vsend v;
    static const char *const name =
        "remote_ipc reply waits for a virtual thread's hand-off";
    struct inject_serve srv = {.pid = -1, .to = -1, .from = -1};
    struct _notification n;
    pthread_t tr, ts, td;
    bool have_r = false, have_s = false, have_d = false;
    bool held = false, reached = false, unwhole = true, answered = false, finished = false;
    int lch, ncoid, early = -1;
    long end;
    char cbuf[16], detail[200];

    if (sysconf(_SC_NPROCESSORS_ONLN) < 4) {
        test_skip(name, "needs four harts");
        return;
    }
    lch = channel_create(0);
    ncoid = lch == -1 ? -1
                      : connect_attach(0, getpid(), lch, RTMUX_SIDE_CHANNEL,
                                       RTMUX_FLG_COF_NETCON);
    snprintf(cbuf, sizeof cbuf, "%d", ncoid);
    if (ncoid == -1 || inject_run("net-cred", pid, cbuf) != 0 ||
        inject_run("net-vthread", pid, "12") != 0 ||
        test_pin_mask(RI_HANDOFF_MAIN_MASK) != 0 ||
        inject_serve_start_on(&srv, RI_HANDOFF_MAIN_MASK) != 0 ||
        inject_serve_cmd(&srv, "remote-reach 0 reset") != 0)
        goto out;
    have_r = ri_call_start(&tr, &server, RI_SERVE_PINNED, lch);
    if (!have_r || !test_thread_blocked(tr, STATE_RECEIVE) ||
        inject_serve_cmd(&srv, "stall-netcon-ready %s 8000", pid) != 0)
        goto out;
    memset(&v, 0, sizeof v);
    v.ncoid = ncoid;
    v.vtid = 12;
    have_s = pthread_create(&ts, NULL, ri_vsend_run, &v) == 0;
    held = have_s && inject_serve_cmd(&srv, "site-wait netcon-ready") == 0;
    end = ri_clock_ms() + 2000;
    while (held && !reached && ri_clock_ms() < end) {
        sleep_ms(10);
        reached = inject_serve_cmd(&srv, "remote-reach %#x",
                                   RI_REACH_REPLY_AWAIT) == 0;
    }
    if (held)
        early = atomic_load(&server.done) || atomic_load(&v.done);
    (void) inject_serve_cmd(&srv, "site-release netcon-ready");

    /* Past the detach notices of earlier connections, to the forwarded reply. */
    for (int i = 0; i < 16 && held && !answered; i++) {
        test_receive_within(5000000000ULL);
        if (msg_receive(svc, &n, sizeof n, NULL) != 0)
            break;
        if (n.code == __KSYS_MSG_REPLYV)
            answered = msg_reply(n.value.sival_int, 0, NULL, 0) == 0;
    }
out:
    if (srv.pid != -1) {
        unwhole = inject_serve_cmd(&srv, "remote-reach %#x",
                                   RI_REACH_FORWARD_UNWHOLE) == 0;
        (void) inject_serve_cmd(&srv, "site-release netcon-ready");
        (void) inject_serve_cmd(&srv, "stall-netcon-ready 2147483647 1");
        inject_serve_stop(&srv);
    }
    if (have_s)
        (void) pthread_join(ts, NULL);
    if (have_r)
        finished = ri_call_end(tr, &server, 25000);
    /* A send the reply missed still waits: the destroy tells the service. */
    if (lch != -1)
        have_d = ri_call_start(&td, &d, RI_DESTROY, lch);
    for (int i = 0; i < 100 && have_d && !atomic_load(&d.done); i++) {
        test_receive_within(50000000ULL);
        if (msg_receive(svc, &n, sizeof n, NULL) == 0 &&
            n.code == __KSYS_MSG_ERROR)
            (void) msg_error(n.value.sival_int, EOK);
    }
    if (have_d)
        (void) ri_call_end(td, &d, 5000);
    snprintf(detail, sizeof detail,
             "held=%d reached=%d early=%d unwhole=%d answered=%d; reply done=%d rc=%d "
             "errno=%d; send rc=%d",
             held, reached, early, unwhole, answered, finished,
             finished ? server.rc : -1, finished ? server.err : 0, v.rc);
    check(held && reached && early == 0 && !unwhole && answered && finished &&
              server.rc == 0 && v.rc == 1,
          name, detail);
    (void) test_pin_mask(~0U);
    if (ncoid != -1)
        (void) __connect_detach((uint64_t) ncoid);
}

/* One of two paths that end a virtual thread's send: a reply to its rcvid, or
 * a destroy of its channel, on a hart of its own once told to go.
 */
struct ri_ender {
    int id, rc, err;
    unsigned mask;
    bool destroy;
    atomic_int ready, go, done;
};

static void *ri_ender_run(void *raw)
{
    struct ri_ender *e = raw;
    char ok[2] = {'o', 'k'};

    e->rc = test_pin_mask(e->mask);
    atomic_store(&e->ready, 1);
    if (e->rc == 0 && test_wait_flag(&e->go, 1, 20000)) {
        e->rc = e->destroy ? channel_destroy(e->id)
                           : msg_reply(e->id, 0, ok, sizeof ok);
        e->err = e->rc == -1 ? errno : 0;
    }
    atomic_store(&e->done, 1);
    return NULL;
}

/* What the service finds on its channel until both enders are done: the notices
 * of a reply and of a destroy, each answered as it asks. Past the detach
 * notices of earlier connections. With e == NULL, one look.
 */
static void ri_serve_enders(int svc,
                            struct ri_ender *a,
                            struct ri_ender *b,
                            int *replies,
                            int *errors)
{
    struct _notification n;
    long end = ri_clock_ms() + 5000;

    while (ri_clock_ms() < end) {
        bool done = atomic_load(&a->done) && atomic_load(&b->done);

        test_receive_within(20000000ULL);
        if (msg_receive(svc, &n, sizeof n, NULL) != 0) {
            if (done)
                return;
            continue;
        }
        if (n.code == __KSYS_MSG_REPLYV) {
            ++*replies;
            (void) msg_reply(n.value.sival_int, 0, NULL, 0);
        } else if (n.code == __KSYS_MSG_ERROR) {
            ++*errors;
            (void) msg_error(n.value.sival_int, EOK);
        }
    }
}

enum ri_race { RI_TWO_REPLIES, RI_REPLY_HELD, RI_DESTROY_HELD };

/* A virtual thread's received send, and two paths that end it: the first is
 * held where it is about to, the second ends it meanwhile and waits on the
 * service. Released, the first must find the send gone: a reply fails with
 * ESRCH, a destroy looks again and completes, and the service hears of the send
 * once.
 */
static void ri_end_race(int svc, const char *pid, enum ri_race race)
{
    /* A caller left waiting is detached and outlives us: static records. */
    static struct ri_ender es[3][2];
    static const char *const names[] = {
        "remote_ipc two replies end a virtual thread's send once",
        "remote_ipc a destroy ends a virtual thread's send under a reply",
        "remote_ipc a reply ends a virtual thread's send under a destroy",
    };
    struct ri_ender *first = &es[race][0], *second = &es[race][1];
    struct inject_serve srv = {.pid = -1, .to = -1, .from = -1};
    struct _msg_info info;
    pthread_t t1, t2;
    bool have1 = false, have2 = false, held = false, waiting = false;
    int lch, ncoid, rcvid = -1, vtid = 13 + (int) race;
    int replies = 0, errors = 0, early = -1;
    char cbuf[16], vbuf[16], buf[4], detail[220];
    long end;

    if (sysconf(_SC_NPROCESSORS_ONLN) < 4) {
        test_skip(names[race], "needs four harts");
        return;
    }
    lch = channel_create(0);
    ncoid = lch == -1 ? -1
                      : connect_attach(0, getpid(), lch, RTMUX_SIDE_CHANNEL,
                                       RTMUX_FLG_COF_NETCON);
    snprintf(cbuf, sizeof cbuf, "%d", ncoid);
    snprintf(vbuf, sizeof vbuf, "%d", vtid);
    if (ncoid != -1 && inject_run("net-cred", pid, cbuf) == 0 &&
        inject_run("net-vthread", pid, vbuf) == 0 &&
        ri_vthread_send(ncoid, vtid, 'e') == 1) {
        test_receive_within(2000000000ULL);
        rcvid = msg_receive(lch, buf, 1, &info);
    }
    memset(es[race], 0, sizeof es[race]);
    first->destroy = race == RI_DESTROY_HELD;
    first->id = first->destroy ? lch : rcvid;
    first->mask = RI_HANDOFF_HELD_MASK;
    second->destroy = race == RI_REPLY_HELD;
    second->id = second->destroy ? lch : rcvid;
    second->mask = RI_HANDOFF_DESTROY_MASK;
    if (rcvid <= 0 || test_pin_mask(RI_HANDOFF_MAIN_MASK) != 0 ||
        inject_serve_start_on(&srv, RI_HANDOFF_MAIN_MASK) != 0)
        goto out;
    /* Both threads exist before the hold: making one waits for every hart. */
    have1 = pthread_create(&t1, NULL, ri_ender_run, first) == 0;
    have2 = pthread_create(&t2, NULL, ri_ender_run, second) == 0;
    if (!have1 || !have2 || !test_wait_flag(&first->ready, 1, 5000) ||
        !test_wait_flag(&second->ready, 1, 5000) ||
        inject_serve_cmd(&srv, "stall-remote-end %s 8000", pid) != 0)
        goto out;
    atomic_store(&first->go, 1);
    held = inject_serve_cmd(&srv, "site-wait remote-end") == 0;
    if (!held)
        goto out;
    atomic_store(&second->go, 1);
    /* The second has ended the send once it waits on the service. */
    end = ri_clock_ms() + 2000;
    while (!waiting && ri_clock_ms() < end)
        waiting = test_thread_blocked(t2, STATE_REPLY);
    early = atomic_load(&first->done);
    /* A destroy that lost lets go of the connection the reply waits through:
     * answer the reply while the destroy is still held.
     */
    if (race == RI_DESTROY_HELD)
        ri_serve_enders(svc, second, second, &replies, &errors);
    (void) inject_serve_cmd(&srv, "site-release remote-end");
    /* The first is done, or waits on the service too, before it is answered. */
    end = ri_clock_ms() + 2000;
    while (!atomic_load(&first->done) && ri_clock_ms() < end)
        sleep_ms(10);
out:
    if (srv.pid != -1) {
        (void) inject_serve_cmd(&srv, "site-release remote-end");
        (void) inject_serve_cmd(&srv, "stall-remote-end 2147483647 1");
        inject_serve_stop(&srv);
    }
    atomic_store(&first->go, 1);
    atomic_store(&second->go, 1);
    if (have1 && have2)
        ri_serve_enders(svc, first, second, &replies, &errors);
    if (have1) {
        if (atomic_load(&first->done))
            (void) pthread_join(t1, NULL);
        else
            (void) pthread_detach(t1);
    }
    if (have2) {
        if (atomic_load(&second->done))
            (void) pthread_join(t2, NULL);
        else
            (void) pthread_detach(t2);
    }
    snprintf(detail, sizeof detail,
             "rcvid=%#x held=%d second waiting=%d first early=%d; first done=%d "
             "rc=%d errno=%d; second done=%d rc=%d errno=%d; notices: reply %d "
             "error %d",
             rcvid, held, waiting, early, atomic_load(&first->done), first->rc,
             first->err, atomic_load(&second->done), second->rc, second->err,
             replies, errors);
    check(held && waiting && early == 0 && atomic_load(&first->done) &&
              atomic_load(&second->done) && second->rc == 0 &&
              (first->destroy ? first->rc == 0
                              : first->rc == -1 && first->err == ESRCH) &&
              replies == (race != RI_REPLY_HELD) &&
              errors == (race == RI_REPLY_HELD),
          names[race], detail);
    (void) test_pin_mask(~0U);
    if (!first->destroy && !second->destroy && lch != -1)
        (void) channel_destroy(lch);
    if (ncoid != -1)
        (void) __connect_detach((uint64_t) ncoid);
}

/* A send handed to a waiting receiver is on the channel's reply queue before it
 * names the connection it is blocked on. Hold the hand-off between the two and
 * destroy the channel: the destroy must wait for the send to be whole before it
 * tells the service about it.
 */
static void ri_destroy_handoff(int svc, const char *pid)
{
    /* A caller left waiting is detached and outlives us: static records. */
    static struct ri_call rcv, d;
    static struct ri_vsend v;
    static const char *const name =
        "remote_ipc destroy waits for a virtual thread's hand-off";
    struct inject_serve srv = {.pid = -1, .to = -1, .from = -1};
    struct _notification n;
    struct _msg_info info;
    pthread_t tr, ts, td;
    bool have_r = false, have_s = false, have_d = false;
    bool held = false, reached = false, unwhole = true, told = false, finished = false;
    int lch, ncoid, early = -1, erc = -1;
    long end;
    char cbuf[16], detail[200];

    if (sysconf(_SC_NPROCESSORS_ONLN) < 4) {
        test_skip(name, "needs four harts");
        return;
    }
    lch = channel_create(0);
    ncoid = lch == -1 ? -1
                      : connect_attach(0, getpid(), lch, RTMUX_SIDE_CHANNEL,
                                       RTMUX_FLG_COF_NETCON);
    snprintf(cbuf, sizeof cbuf, "%d", ncoid);
    if (ncoid == -1 || inject_run("net-cred", pid, cbuf) != 0 ||
        inject_run("net-vthread", pid, "10") != 0 ||
        test_pin_mask(RI_HANDOFF_MAIN_MASK) != 0 ||
        inject_serve_start_on(&srv, RI_HANDOFF_MAIN_MASK) != 0 ||
        inject_serve_cmd(&srv, "remote-reach 0 reset") != 0)
        goto out;
    have_r = ri_call_start(&tr, &rcv, RI_RECEIVE, lch);
    if (!have_r || !test_thread_blocked(tr, STATE_RECEIVE) ||
        inject_serve_cmd(&srv, "stall-send-handoff %s 8000", pid) != 0)
        goto out;
    memset(&v, 0, sizeof v);
    v.ncoid = ncoid;
    v.vtid = 10;
    have_s = pthread_create(&ts, NULL, ri_vsend_run, &v) == 0;
    held = have_s && inject_serve_cmd(&srv, "site-wait send-handoff") == 0;
    /* The destroying thread moves itself to its hart. This thread, moved there
     * to create it with that mask, would not run again until the hold ended.
     */
    if (held) {
        have_d = ri_call_start(&td, &d, RI_DESTROY_PINNED, lch);
        /* The destroy must meet the send while it is held. */
        end = ri_clock_ms() + 2000;
        while (have_d && !reached && ri_clock_ms() < end) {
            sleep_ms(10);
            reached = inject_serve_cmd(&srv, "remote-reach %#x",
                                       RI_REACH_DESTROY_AWAIT) == 0;
        }
        early = atomic_load(&d.done) || atomic_load(&v.done);
    }
    (void) inject_serve_cmd(&srv, "site-release send-handoff");

    /* Past the detach notices of earlier connections, to the destroy's wait. */
    for (int i = 0; i < 16 && have_d && !told; i++) {
        test_receive_within(5000000000ULL);
        if (msg_receive(svc, &n, sizeof n, &info) != 0)
            break;
        told = n.code == __KSYS_MSG_ERROR;
    }
    if (told)
        erc = msg_error(n.value.sival_int, EOK);
    if (have_d)
        finished = ri_call_end(td, &d, 5000);
out:
    if (srv.pid != -1) {
        unwhole = inject_serve_cmd(&srv, "remote-reach %#x",
                                   RI_REACH_FORWARD_UNWHOLE) == 0;
        (void) inject_serve_cmd(&srv, "site-release send-handoff");
        (void) inject_serve_cmd(&srv, "stall-send-handoff 2147483647 1");
        inject_serve_stop(&srv);
    }
    if (have_s)
        (void) pthread_join(ts, NULL);
    /* The destroy, had it run, ends the receive too. */
    if (!have_d && lch != -1) {
        (void) channel_destroy(lch);
        lch = -1;
    }
    if (have_r)
        (void) ri_call_end(tr, &rcv, 5000);
    snprintf(detail, sizeof detail,
             "held=%d reached=%d early=%d unwhole=%d told=%d error rc=%d; destroy done=%d "
             "rc=%d; send rc=%d, receive rc=%#x byte=%c",
             held, reached, early, unwhole, told, erc, finished, finished ? d.rc : -1,
             v.rc, rcv.rc, rcv.rc > 0 ? rcv.buf[0] : '-');
    check(held && reached && early == 0 && !unwhole && told && erc == 0 && finished &&
              d.rc == 0 && v.rc == 1 && rcv.rc > 0 && rcv.buf[0] == 'h',
          name, detail);
    (void) test_pin_mask(~0U);
    if (ncoid != -1)
        (void) __connect_detach((uint64_t) ncoid);
}

/* ri_detach_restart: the detaching thread's call, and a thread of a higher
 * priority on its hart that attaches to the channel once it is let go. rc and
 * err are read only once done is seen, probe_coid once probed is.
 */
#define RI_DETACH_PROBE_PRIO 20

struct ri_detach {
    int lch, ncoid;
    int rc, err;
    int probe_coid; /* the probe's attach, -1 if none */
    atomic_int done, probed, unpinned;
    sem_t go;
};

static void *ri_detach_run(void *raw)
{
    struct ri_detach *d = raw;

    if (test_pin_mask(RI_HANDOFF_HELD_MASK) != 0)
        atomic_store(&d->unpinned, 1);
    errno = 0;
    d->rc = __connect_detach((uint64_t) d->ncoid);
    d->err = d->rc == -1 ? errno : 0;
    atomic_store(&d->done, 1);
    return NULL;
}

static void *ri_detach_probe(void *raw)
{
    struct ri_detach *d = raw;

    if (test_pin_mask(RI_HANDOFF_HELD_MASK) != 0)
        atomic_store(&d->unpinned, 1);
    while (sem_wait(&d->go) == -1 && errno == EINTR)
        ;
    d->probe_coid = connect_attach(0, getpid(), d->lch, RTMUX_SIDE_CHANNEL, 0);
    if (d->probe_coid != -1)
        (void) __connect_detach((uint64_t) d->probe_coid);
    atomic_store(&d->probed, 1);
    return NULL;
}

/* A ConnectDetach of a network connection restarted midway through the wakes of
 * its virtual threads: two virtual threads send on it, queued, and the detach
 * is held once it has woken the first (STALL_DETACH_WOKE), with a preemption
 * left pending. A thread of a higher priority on its hart is let go during the
 * hold, and runs when the detach stops at its next checkpoint: an attach it
 * makes then is not given the coid, which the detach still hides. The call made
 * again goes on from the next virtual thread: both sends end, and the
 * connection and both virtual threads go. The second is described with a coid
 * other than the network connection's, which the wakes do not go by.
 */
static void ri_detach_restart(const char *pid)
{
    static const char *const name =
        "remote_ipc a detach restarted midway ends every virtual thread's send";
    static const char *const keys[] = {"soul.connect.used",
                                       "soul.vthread.used"};
    /* A thread left waiting is detached and outlives us: a static record. */
    static struct ri_detach d;
    struct inject_serve srv = {.pid = -1, .to = -1, .from = -1};
    long before[2] = {-1, -1}, after[2] = {-1, -1};
    int sent = 0, settled = -1, left = -2, left_err = 0;
    bool held = false, joined = false, started = false, probing = false;
    bool probed = false, done = false;
    int rc = -2, err = 0, probe_coid = -1;
    char cbuf[16], buf[4], result[32], attached[32], detail[320];
    pthread_t t, tp;

    if (sysconf(_SC_NPROCESSORS_ONLN) < 2) {
        test_skip(name, "needs two harts");
        return;
    }
    memset(&d, 0, sizeof d);
    d.lch = d.ncoid = d.probe_coid = -1;
    d.rc = -2;
    if (sem_init(&d.go, 0, 0) != 0 || test_pin_mask(RI_HANDOFF_MAIN_MASK) != 0 ||
        kstats_quiet(-1, keys, before, 2) != 0 ||
        inject_serve_start_on(&srv, RI_HANDOFF_MAIN_MASK) != 0) {
        test_fail(name, "no pin, kstats sample or inject helper");
        before[0] = -1;
        goto out;
    }
    d.lch = channel_create(0);
    d.ncoid = d.lch == -1
                  ? -1
                  : connect_attach(0, getpid(), d.lch, RTMUX_SIDE_CHANNEL,
                                   RTMUX_FLG_COF_NETCON);
    snprintf(cbuf, sizeof cbuf, "%d", d.ncoid);
    if (d.ncoid == -1 || inject_run("net-cred", pid, cbuf) != 0 ||
        inject_run("net-vthread", pid, "16") != 0 ||
        inject_run("net-vthread", pid, "17") != 0) {
        test_fail(name, "no network connection or virtual threads");
        goto out;
    }
    sent = (ri_vthread_send_as(d.ncoid, 16, 'g', d.ncoid) == 1) +
           (ri_vthread_send(d.ncoid, 17, 'h') == 1);
    probing = sent == 2 && test_start_thread(&tp, SCHED_FIFO,
                                             RI_DETACH_PROBE_PRIO,
                                             ri_detach_probe, &d) == 0;
    if (probing && test_thread_blocked(tp, STATE_SEM) &&
        inject_serve_cmd(&srv, "stall-detach-woke %s 8000", pid) == 0 &&
        (started = pthread_create(&t, NULL, ri_detach_run, &d) == 0)) {
        held = inject_serve_cmd(&srv, "site-wait detach-woke") == 0;
        (void) sem_post(&d.go);
        (void) inject_serve_cmd(&srv, "site-release detach-woke");
        joined = test_wait_flag(&d.done, 1, 5000);
    }
    if (probing) {
        (void) sem_post(&d.go); /* once more, if it was never let go */
        probed = test_wait_flag(&d.probed, 1, 5000);
    }
    /* No send is left for a receiver. */
    test_receive_within(100000000ULL);
    left = msg_receive(d.lch, buf, sizeof buf, NULL);
    left_err = left == -1 ? errno : 0;
out:
    if (srv.pid != -1) {
        (void) inject_serve_cmd(&srv, "site-release detach-woke");
        (void) inject_serve_cmd(&srv, "stall-detach-woke 2147483647 1");
        inject_serve_stop(&srv);
    }
    if (started) {
        if ((done = atomic_load(&d.done))) {
            (void) pthread_join(t, NULL);
            rc = d.rc;
            err = d.err;
        } else {
            (void) pthread_detach(t);
        }
    }
    if (probing) {
        if ((probed = atomic_load(&d.probed))) {
            (void) pthread_join(tp, NULL);
            probe_coid = d.probe_coid;
        } else {
            (void) pthread_detach(tp);
        }
    }
    if (done)
        snprintf(result, sizeof result, "rc=%d errno=%d", rc, err);
    else
        snprintf(result, sizeof result, "not returned");
    if (probed)
        snprintf(attached, sizeof attached, "attached %#x",
                 (unsigned) probe_coid);
    else
        snprintf(attached, sizeof attached, "not done");
    if (d.ncoid != -1 && !done)
        (void) __connect_detach((uint64_t) d.ncoid);
    /* With a send left, an answer to it or the destroy would wait for this
     * thread's own answer as the service: the channel is left to process exit
     * then.
     */
    if (d.lch != -1 && (left == -1 || sent == 0))
        (void) channel_destroy(d.lch);
    (void) test_pin_mask(~0U);
    if (before[0] == -1)
        return;
    settled = kstats_wait(-1, keys[0], before[0], 0, &after[0]) |
              kstats_wait(-1, keys[1], before[1], 0, &after[1]);
    snprintf(detail, sizeof detail,
             "sends %d, pinned %d, hold taken %d, detach of %#x in time %d %s; "
             "probe %s; receive after rc=%d errno=%d; %s %ld before %ld after, "
             "%s %ld before %ld after",
             sent, !atomic_load(&d.unpinned), held, (unsigned) d.ncoid, joined,
             result, attached, left, left_err, keys[0], before[0], after[0],
             keys[1], before[1], after[1]);
    check(sent == 2 && !atomic_load(&d.unpinned) && held && joined && done &&
              rc == 0 && probed && probe_coid != -1 &&
              probe_coid != d.ncoid && left == -1 &&
              left_err == ETIMEDOUT && settled == 0 && after[0] == before[0] &&
              after[1] == before[1],
          name, detail);
}

/* ri_detach_missed: the service thread whose send for a virtual thread is held
 * after its lookup, and what came of it. rc is read only once done is seen.
 */
struct ri_late {
    int ncoid, vtid, remote, rc;
    atomic_int go, done, unpinned;
};

static void *ri_late_send(void *raw)
{
    struct ri_late *l = raw;

    if (test_pin_mask(RI_HANDOFF_HELD_MASK) != 0)
        atomic_store(&l->unpinned, 1);
    (void) test_wait_flag(&l->go, 1, 10000);
    l->rc = ri_vthread_send_as(l->ncoid, l->vtid, 'm', l->remote);
    atomic_store(&l->done, 1);
    return NULL;
}

/* A send for a virtual thread that looked the network connection up before a
 * ConnectDetach of it took the coid out of sight, and queued the virtual thread
 * only after the detach's wakes had passed it: held once it has looked the
 * connection up (STALL_SEND_PICK) while this thread detaches the coid. The
 * virtual thread's send must end, and the thread go, as the wakes would have
 * had them; without a recheck it stayed queued for a receive. With named, the
 * service describes the remote thread with the network connection's own coid;
 * otherwise with another one, which a recheck that went by the description
 * missed.
 */
static void ri_detach_missed(const char *pid, bool named)
{
    const char *const name =
        named ? "remote_ipc a virtual thread's send held past a detach's wakes "
                "ends"
              : "remote_ipc a virtual thread's send held past a detach's wakes "
                "ends whatever coid its description names";
    static const char *const keys[] = {"soul.connect.used",
                                       "soul.vthread.used"};
    /* A thread left waiting is detached and outlives us: a static record each.
     */
    static struct ri_late lates[2];
    struct ri_late *l = &lates[named];
    struct inject_serve srv = {.pid = -1, .to = -1, .from = -1};
    long before[2] = {-1, -1}, after[2] = {-1, -1};
    int lch = -1, settled = -1, left = -2, left_err = 0, detach_rc = -2;
    bool held = false, started = false, done = false;
    char cbuf[16], vbuf[16], tid[16], buf[4], result[32], detail[320];
    pthread_t t;

    if (sysconf(_SC_NPROCESSORS_ONLN) < 2) {
        test_skip(name, "needs two harts");
        return;
    }
    memset(l, 0, sizeof *l);
    l->ncoid = l->rc = -1;
    l->vtid = named ? 18 : 19;
    if (test_pin_mask(RI_HANDOFF_MAIN_MASK) != 0 ||
        kstats_quiet(-1, keys, before, 2) != 0 ||
        inject_serve_start_on(&srv, RI_HANDOFF_MAIN_MASK) != 0) {
        test_fail(name, "no pin, kstats sample or inject helper");
        before[0] = -1;
        goto out;
    }
    lch = channel_create(0);
    l->ncoid = lch == -1 ? -1
                         : connect_attach(0, getpid(), lch, RTMUX_SIDE_CHANNEL,
                                          RTMUX_FLG_COF_NETCON);
    l->remote = named ? l->ncoid : RI_REMOTE_COID;
    snprintf(cbuf, sizeof cbuf, "%d", l->ncoid);
    snprintf(vbuf, sizeof vbuf, "%d", l->vtid);
    if (l->ncoid == -1 || inject_run("net-cred", pid, cbuf) != 0 ||
        inject_run("net-vthread", pid, vbuf) != 0 ||
        !(started = pthread_create(&t, NULL, ri_late_send, l) == 0)) {
        test_fail(name, "no network connection, virtual thread or sender");
        atomic_store(&l->go, 1);
        goto out;
    }
    snprintf(tid, sizeof tid, "%d", (int) t);
    if (inject_serve_cmd(&srv, "stall-send-pick %s %s", pid, tid) == 0) {
        atomic_store(&l->go, 1);
        held = inject_serve_cmd(&srv, "site-wait send-pick") == 0;
        if (held)
            detach_rc = __connect_detach((uint64_t) l->ncoid);
    }
    atomic_store(&l->go, 1);
    (void) inject_serve_cmd(&srv, "site-release send-pick");
    (void) test_wait_flag(&l->done, 1, 5000);
    /* No send is left for a receiver. */
    test_receive_within(100000000ULL);
    left = msg_receive(lch, buf, sizeof buf, NULL);
    left_err = left == -1 ? errno : 0;
out:
    if (srv.pid != -1) {
        (void) inject_serve_cmd(&srv, "site-release send-pick");
        (void) inject_serve_cmd(&srv, "stall-send-pick 2147483647 0");
        inject_serve_stop(&srv);
    }
    if (started) {
        if ((done = atomic_load(&l->done)))
            (void) pthread_join(t, NULL);
        else
            (void) pthread_detach(t);
    }
    if (done)
        snprintf(result, sizeof result, "rc=%d", l->rc);
    else
        snprintf(result, sizeof result, "not returned");
    if (l->ncoid != -1 && detach_rc != 0)
        (void) __connect_detach((uint64_t) l->ncoid);
    /* With a send left, an answer to it or the destroy would wait for this
     * thread's own answer as the service: the channel is left to process exit
     * then. With no sender started, none can be left.
     */
    if (lch != -1 && (left == -1 || !started))
        (void) channel_destroy(lch);
    (void) test_pin_mask(~0U);
    if (before[0] == -1)
        return;
    settled = kstats_wait(-1, keys[0], before[0], 0, &after[0]) |
              kstats_wait(-1, keys[1], before[1], 0, &after[1]);
    snprintf(detail, sizeof detail,
             "pinned %d, hold taken %d, detach rc=%d; send for coid %#x "
             "described as %d %s; receive after rc=%d errno=%d; %s %ld before "
             "%ld after, %s %ld before %ld after",
             !atomic_load(&l->unpinned), held, detach_rc, (unsigned) l->ncoid,
             l->remote, result, left, left_err, keys[0], before[0], after[0],
             keys[1], before[1], after[1]);
    check(!atomic_load(&l->unpinned) && held && detach_rc == 0 && done &&
              l->rc == 1 && left == -1 && left_err == ETIMEDOUT &&
              settled == 0 && after[0] == before[0] && after[1] == before[1],
          name, detail);
}

/* A network connection of the service to a global channel, which has no
 * server process: an rcvid naming the connection finds no thread, and its
 * detach tells the service as any other does.
 */
static void ri_global_detach(const char *pid)
{
    static const char *const used_key = "soul.connect.used";
    long before = -1, after = -1;
    struct _msg_info info;
    int gch, ncoid, found, find_err, rc, err, settled;
    char cbuf[16], detail[192];

    if (kstats_quiet(-1, &used_key, &before, 1) != 0) {
        test_fail("remote_ipc detach from a global channel", "no kstats");
        return;
    }
    gch = channel_create(RTMUX_FLG_CHF_GLOBAL);
    ncoid = gch == -1 ? -1
                      : connect_attach(0, getpid(), gch, RTMUX_SIDE_CHANNEL,
                                       RTMUX_FLG_COF_NETCON);
    snprintf(cbuf, sizeof cbuf, "%d", ncoid);
    if (ncoid == -1 || inject_run("net-cred", pid, cbuf) != 0) {
        test_fail("remote_ipc detach from a global channel", strerror(errno));
        if (ncoid != -1)
            (void) __connect_detach((uint64_t) ncoid);
        if (gch != -1)
            (void) channel_destroy(gch);
        return;
    }
    found = msg_info(ncoid, &info);
    find_err = found == -1 ? errno : 0;
    rc = __connect_detach((uint64_t) ncoid);
    err = rc == -1 ? errno : 0;
    (void) channel_destroy(gch);
    settled = kstats_wait(-1, used_key, before, 0, &after);
    snprintf(detail, sizeof detail,
             "lookup rc=%d errno=%d; detach rc=%d errno=%d; %s %ld before, "
             "%ld after",
             found, find_err, rc, err, used_key, before, after);
    check(found == -1 && find_err == ESRCH && rc == 0 && settled == 0 &&
              after == before,
          "remote_ipc detach from a global channel", detail);
}

/* A local client of the remote IPC service, in a process of its own: one
 * send of one byte on a connection to the service channel. Exits 0 once the
 * service replied.
 */
int remote_ipc_child(const char *pidarg, const char *chidarg)
{
    char req = 'c', rep = 0;
    int coid = connect_attach(0, (pid_t) atoi(pidarg), atoi(chidarg), 0, 0);

    if (coid == -1)
        return 2;
    return msg_send(coid, &req, 1, &rep, 1) == 0 && rep == 'k' ? 0 : 1;
}

/* What a server child tells the service about itself. */
struct ri_hello {
    int chid, tid, svc_coid, rc;
};

static void *ri_server_run(void *raw)
{
    struct ri_hello *h = raw;
    struct _msg_info info;
    char req = 0;
    int rcvid;

    /* Off the hart the service's main thread keeps (ri_detach_service). */
    (void) test_pin_mask(RI_HANDOFF_HELD_MASK);
    h->tid = (int) pthread_self();
    h->rc = 2;
    if (msg_send(h->svc_coid, h, sizeof *h, NULL, 0))
        return NULL;
    test_receive_within(20000000000ULL);
    rcvid = msg_receive(h->chid, &req, 1, &info);
    h->rc = 3;
    if (rcvid > 0 && req == 'f')
        h->rc = msg_reply(rcvid, 0, "ok", 2) == 0 ? 0 : 1;
    return NULL;
}

/* A thread that only waits, after the one that serves: a drain of the server's
 * reply waits has a checkpoint past the server thread (ri_detach_service).
 */
static void *ri_server_idle(void *raw)
{
    (void) raw;
    for (;;)
        sleep_ms(1000);
    return NULL;
}

/* A local server of the remote IPC service's connections, in a process of its
 * own. A second thread names its channel and itself to the service, receives
 * one virtual thread's send and replies, and a third only waits. Exits 0 once
 * the reply returned, 1 if it failed.
 */
int remote_ipc_server_child(const char *pidarg, const char *chidarg)
{
    struct ri_hello h = {
        .chid = channel_create(0),
        .svc_coid =
            connect_attach(0, (pid_t) atoi(pidarg), atoi(chidarg), 0, 0),
    };
    pthread_t t, idle;

    if (h.chid == -1 || h.svc_coid == -1 ||
        pthread_create(&t, NULL, ri_server_run, &h) != 0 ||
        pthread_create(&idle, NULL, ri_server_idle, NULL) != 0)
        return 2;
    (void) pthread_join(t, NULL);
    return h.rc;
}

/* A service thread's one receive on the service channel, info and all. */
struct ri_foreign {
    int svc, rcvid, err;
    struct _msg_info info;
    char buf[8];
    atomic_int done;
};

static void *ri_foreign_receiver(void *raw)
{
    struct ri_foreign *f = raw;

    test_receive_within(40000000000ULL); /* a child can be slow to start */
    f->rcvid = msg_receive(f->svc, f->buf, sizeof f->buf, &f->info);
    f->err = f->rcvid == -1 ? errno : 0;
    atomic_store(&f->done, 1);
    return NULL;
}

/* ri_detach_service: the service's ConnectDetach of a network connection to the
 * channel of a server in another process (remote_ipc_server_child), whose reply
 * to a virtual thread's send is forwarded to the service. The server's third
 * thread comes after the one that serves, so the drain of the server's reply
 * waits has a checkpoint past it.
 *
 * - RI_SVC_FORWARD_HELD: the forward is held before it publishes its reply wait
 *   (STALL_REMOTE_FORWARD) while the detach drains: once let go it must end
 *   with ESRCH, and the service hears only of the detach. Without the gate the
 *   drain closes, the forward queued itself after the drain and waited for a
 *   service that had been told the connection was gone.
 * - RI_SVC_AGAIN_BEFORE: the service channel is destroyed and registered again
 *   after the attach; a send on the old connection for a virtual thread of the
 *   new one fails with EREMOTE, and the new service hears nothing of the
 *   detach. Recorded at the start of the drain, the registration was the new
 *   one's; and the old connection carried the send.
 * - RI_SVC_AGAIN_DURING: the drain ends the forwarded reply wait, is held there
 *   (STALL_DETACH_WOKE) and stops at its next checkpoint, where a thread of a
 *   higher priority on its hart destroys the service channel and registers it
 *   again; the detach that goes on must not tell the new one.
 */
enum ri_svc_case {
    RI_SVC_FORWARD_HELD,
    RI_SVC_AGAIN_BEFORE,
    RI_SVC_AGAIN_DURING,
};

/* The detaching thread and the thread that registers the service again. svc is
 * the new channel once probed is seen; rc and err once done is.
 */
struct ri_svc_again {
    int svc, ncoid, rc, err;
    atomic_int done, probed, unpinned;
    sem_t go;
};

static void *ri_svc_detach_run(void *raw)
{
    struct ri_svc_again *a = raw;

    if (test_pin_mask(RI_HANDOFF_HELD_MASK) != 0)
        atomic_store(&a->unpinned, 1);
    errno = 0;
    a->rc = __connect_detach((uint64_t) a->ncoid);
    a->err = a->rc == -1 ? errno : 0;
    atomic_store(&a->done, 1);
    return NULL;
}

static void *ri_svc_again_run(void *raw)
{
    struct ri_svc_again *a = raw;

    if (test_pin_mask(RI_HANDOFF_HELD_MASK) != 0)
        atomic_store(&a->unpinned, 1);
    while (sem_wait(&a->go) == -1 && errno == EINTR)
        ;
    (void) channel_destroy(a->svc);
    a->svc = channel_create(RTMUX_FLG_CHF_NET_MSG);
    atomic_store(&a->probed, 1);
    return NULL;
}

/* Wait ms at most for child to exit; kill it then. Its status, or -1. */
static int ri_child_exit(pid_t child, int ms, bool *in_time)
{
    int status = -1;

    *in_time = false;
    for (int i = 0; i < ms / 10; i++) {
        if (waitpid(child, &status, WNOHANG) == child) {
            *in_time = true;
            return status;
        }
        sleep_ms(10);
    }
    (void) kill(child, SIGKILL);
    (void) test_waitpid(child, &status);
    return status;
}

static void ri_detach_service(const char *pid, enum ri_svc_case mode)
{
    static const char *const names[] = {
        [RI_SVC_FORWARD_HELD] = "remote_ipc a forward queued after the detach's "
                                "drain ends with ESRCH",
        [RI_SVC_AGAIN_BEFORE] = "remote_ipc a service registered again after "
                                "the attach is not told of the detach, and "
                                "the old connection carries nothing",
        [RI_SVC_AGAIN_DURING] = "remote_ipc a service registered again during "
                                "a stopped drain is not told of the detach",
    };
    const char *name = names[mode];
    /* A thread left waiting outlives this call: a static record. */
    static struct ri_svc_again a;
    static struct ri_foreign f;
    struct inject_serve srv = {.pid = -1, .to = -1, .from = -1};
    char pidarg[16], chidarg[16], childarg[16], cbuf[16], detail[400];
    char *argv[] = {"syscall_testing", "--remote-ipc-server", pidarg, chidarg,
                    NULL};
    struct ri_hello hello = {.chid = -1};
    struct _notification note;
    pid_t child = -1;
    int lch = -1, sent = -1, notes = 0, detaches = 0, forwards = 0;
    int status = -1, after = -2, after_err = 0, old_send = -2, old_err = 0;
    bool held = false, started = false, probing = false, joined = false;
    bool exited = false, forwarded = false;
    pthread_t t, tp;

    if (sysconf(_SC_NPROCESSORS_ONLN) < 2) {
        test_skip(name, "needs two harts");
        return;
    }
    memset(&a, 0, sizeof a);
    a.ncoid = -1;
    a.rc = -2;
    a.svc = channel_create(RTMUX_FLG_CHF_NET_MSG);
    snprintf(pidarg, sizeof pidarg, "%d", (int) getpid());
    snprintf(chidarg, sizeof chidarg, "%d", a.svc);
    if (a.svc == -1 || sem_init(&a.go, 0, 0) != 0 ||
        test_pin_mask(RI_HANDOFF_MAIN_MASK) != 0 ||
        inject_serve_start_on(&srv, RI_HANDOFF_MAIN_MASK) != 0 ||
        posix_spawn(&child, "/bin/syscall_testing", NULL, NULL, argv, NULL)) {
        test_fail(name, "no service, pin, inject helper or server process");
        child = -1;
        goto out;
    }
    snprintf(childarg, sizeof childarg, "%d", (int) child);

    /* The server names its channel and the thread that serves it. */
    memset(&f, 0, sizeof f);
    f.svc = a.svc;
    ri_foreign_receiver(&f);
    if (f.rcvid > 0 && msg_read(f.rcvid, &hello, sizeof hello, 0) ==
                           (int) sizeof hello) {
        lch = hello.chid;
        (void) msg_reply(f.rcvid, 0, NULL, 0);
    }
    if (lch != -1)
        a.ncoid = connect_attach(0, child, lch, RTMUX_SIDE_CHANNEL,
                                 RTMUX_FLG_COF_NETCON);
    snprintf(cbuf, sizeof cbuf, "%d", a.ncoid);
    if (a.ncoid == -1 || inject_run("net-cred", pid, cbuf) != 0 ||
        inject_run("net-vthread", pid, "13") != 0) {
        test_fail(name, "no network connection or virtual thread");
        goto out;
    }

    switch (mode) {
    case RI_SVC_FORWARD_HELD:
        if (inject_serve_cmd(&srv, "stall-remote-forward %s 8000", childarg) !=
            0)
            break;
        sent = ri_vthread_send(a.ncoid, 13, 'f');
        held = sent == 1 &&
               inject_serve_cmd(&srv, "site-wait remote-forward") == 0;
        if (held) {
            errno = 0;
            a.rc = __connect_detach((uint64_t) a.ncoid);
            a.err = a.rc == -1 ? errno : 0;
            atomic_store(&a.done, 1);
        }
        (void) inject_serve_cmd(&srv, "site-release remote-forward");
        joined = atomic_load(&a.done);
        break;
    case RI_SVC_AGAIN_BEFORE:
        sent = 1;
        (void) channel_destroy(a.svc);
        a.svc = channel_create(RTMUX_FLG_CHF_NET_MSG);
        held = a.svc != -1;

        /* The old connection carries nothing for the new service's threads. */
        if (held && inject_run("net-vthread", pid, "14") == 0) {
            errno = 0;
            old_send = ri_vthread_send(a.ncoid, 14, 'g');
            old_err = old_send == -1 ? errno : 0;
        }
        if (held) {
            errno = 0;
            a.rc = __connect_detach((uint64_t) a.ncoid);
            a.err = a.rc == -1 ? errno : 0;
            atomic_store(&a.done, 1);
        }
        joined = atomic_load(&a.done);
        break;
    case RI_SVC_AGAIN_DURING:
        /* The forwarded reply waits on the service, unanswered. */
        sent = ri_vthread_send(a.ncoid, 13, 'f');
        if (sent == 1) {
            test_receive_within(5000000000ULL);
            forwarded = msg_receive(a.svc, &note, sizeof note, NULL) == 0 &&
                        note.code == __KSYS_MSG_REPLYV;
        }
        probing = forwarded &&
                  test_start_thread(&tp, SCHED_FIFO, RI_DETACH_PROBE_PRIO,
                                    ri_svc_again_run, &a) == 0;
        if (probing && test_thread_blocked(tp, STATE_SEM) &&
            inject_serve_cmd(&srv, "stall-detach-woke %s 8000", pid) == 0 &&
            (started = pthread_create(&t, NULL, ri_svc_detach_run, &a) == 0)) {
            held = inject_serve_cmd(&srv, "site-wait detach-woke") == 0;
            (void) sem_post(&a.go);
            (void) inject_serve_cmd(&srv, "site-release detach-woke");
            joined = test_wait_flag(&a.done, 1, 5000);
        }
        if (probing) {
            (void) sem_post(&a.go); /* once more, if it was never let go */
            (void) test_wait_flag(&a.probed, 1, 5000);
        }
        break;
    }

    /* What the service, the new one if registered again, hears now. */
    if (a.svc != -1) {
        for (;;) {
            test_receive_within(300000000ULL);
            after = msg_receive(a.svc, &note, sizeof note, NULL);
            if (after != 0)
                break;
            ++notes;
            detaches += note.code == _NOTIFICATION_CODE_NET_DETACH;
            forwards += note.code == __KSYS_MSG_REPLYV;
        }
        after_err = after == -1 ? errno : 0;
    }
    if (mode != RI_SVC_AGAIN_BEFORE)
        status = ri_child_exit(child, 3000, &exited);
out:
    if (srv.pid != -1) {
        (void) inject_serve_cmd(&srv, "site-release remote-forward");
        (void) inject_serve_cmd(&srv, "stall-remote-forward 2147483647 1");
        (void) inject_serve_cmd(&srv, "site-release detach-woke");
        (void) inject_serve_cmd(&srv, "stall-detach-woke 2147483647 1");
        inject_serve_stop(&srv);
    }
    if (started) {
        if (atomic_load(&a.done))
            (void) pthread_join(t, NULL);
        else
            (void) pthread_detach(t);
    }
    if (probing) {
        if (atomic_load(&a.probed))
            (void) pthread_join(tp, NULL);
        else
            (void) pthread_detach(tp);
    }
    if (child != -1 && (mode == RI_SVC_AGAIN_BEFORE || !exited))
        status = ri_child_exit(child, 0, &exited);
    if (a.ncoid != -1 && !atomic_load(&a.done))
        (void) __connect_detach((uint64_t) a.ncoid);
    if (a.svc != -1 && (!probing || atomic_load(&a.probed)))
        (void) channel_destroy(a.svc);
    (void) test_pin_mask(~0U);
    snprintf(detail, sizeof detail,
             "channel %d, connection %#x, sent %d, forwarded %d, hold taken "
             "%d; detach in time %d rc=%d errno=%d; service then: %d notes, "
             "%d detach, %d forward, receive rc=%d errno=%d; server exited "
             "%d status %#x; old connection's send rc=%d errno=%d",
             lch, (unsigned) a.ncoid, sent, forwarded, held, joined, a.rc,
             a.err, notes, detaches, forwards, after, after_err, exited,
             (unsigned) status, old_send, old_err);
    printf("  INFO  detach service: %s\n", detail);
    switch (mode) {
    case RI_SVC_FORWARD_HELD:
        /* The server's reply failed (ESRCH): its child exits 1. */
        check(held && joined && a.rc == 0 && detaches == 1 && forwards == 0 &&
                  after == -1 && after_err == ETIMEDOUT && exited &&
                  WIFEXITED(status) && WEXITSTATUS(status) == 1,
              name, detail);
        break;
    case RI_SVC_AGAIN_BEFORE:
        check(held && joined && a.rc == 0 && notes == 0 && after == -1 &&
                  after_err == ETIMEDOUT && old_send == -1 &&
                  old_err == EREMOTE,
              name, detail);
        break;
    case RI_SVC_AGAIN_DURING:
        check(forwarded && held && joined && a.rc == 0 &&
                  !atomic_load(&a.unpinned) && atomic_load(&a.probed) &&
                  notes == 0 && after == -1 && after_err == ETIMEDOUT &&
                  exited && WIFEXITED(status) && WEXITSTATUS(status) == 1,
              name, detail);
        break;
    }
}

/* The receive info the service gets for a send of a local client in another
 * process is the service's (get_rcvinfo_for): msglen 0, never the client's
 * own length. Once with the service waiting when the send comes (the send
 * path fills the info), once with the send queued first (the receive path).
 */
static void ri_foreign_client_info(int svc, bool queued)
{
    /* A receiver left waiting is detached and outlives us: one per case. */
    static struct ri_foreign fs[2];
    struct ri_foreign *f = &fs[queued];
    char pidarg[16], chidarg[16], detail[200], name[96], rep = 'k';
    char *argv[] = {"syscall_testing", "--remote-ipc-child", pidarg, chidarg,
                    NULL};
    struct _notification nb;
    pthread_t tr;
    pid_t child = -1;
    bool done;
    int status = -1, rc;

    snprintf(name, sizeof name,
             "remote_ipc service's receive info for a %s client in another "
             "process",
             queued ? "queued" : "waited-for");
    memset(f, 0, sizeof *f);
    f->svc = svc;

    /* Nothing else for the service on its channel: the detach notice of a
     * network connection closed above is queued there.
     */
    do {
        test_receive_within(10000000ULL);
        rc = msg_receive(svc, &nb, sizeof nb, NULL);
    } while (rc == 0);

    if (!queued) {
        if (pthread_create(&tr, NULL, ri_foreign_receiver, f) != 0) {
            test_fail(name, strerror(errno));
            return;
        }
        if (!test_thread_blocked(tr, STATE_RECEIVE))
            test_fail(name, "the service did not wait in time");
    }
    snprintf(pidarg, sizeof pidarg, "%d", (int) getpid());
    snprintf(chidarg, sizeof chidarg, "%d", svc);
    rc = posix_spawn(&child, "/bin/syscall_testing", NULL, NULL, argv, NULL);
    if (rc) {
        test_fail(name, strerror(rc));
        if (!queued)
            (void) pthread_detach(tr); /* its receive times out */
        return;
    }
    if (queued) {
        if (!test_child_blocked(child, STATE_SEND, 10000))
            test_fail(name, "the child's send was not queued in time");
        if (pthread_create(&tr, NULL, ri_foreign_receiver, f) != 0) {
            test_fail(name, strerror(errno));
            (void) kill(child, SIGKILL);
            (void) test_waitpid(child, &status);
            return;
        }
    }
    done = test_wait_flag(&f->done, 1, 45000);
    if (done) {
        (void) pthread_join(tr, NULL);
        if (f->rcvid > 0)
            (void) msg_reply(f->rcvid, 0, &rep, 1);
    } else {
        (void) pthread_detach(tr);
    }
    if (!done || f->rcvid <= 0)
        (void) kill(child, SIGKILL);
    (void) test_waitpid(child, &status);
    snprintf(detail, sizeof detail,
             "receive %s rcvid=%d errno=%d pid=%d (child %d) msglen=%u "
             "flags=%#x; child status=%#x",
             done ? "returned" : "did not return", done ? f->rcvid : 0,
             done ? f->err : 0, done ? (int) f->info.pid : 0, (int) child,
             done ? (unsigned) f->info.msglen : 0,
             done ? (unsigned) f->info.flags : 0, status);
    check(done && f->rcvid > 0 && f->info.pid == child && f->info.msglen == 0,
          name, detail);
}

/* An operation a local server in another process forwards to the service,
 * here its reply to a virtual thread, is sent by that process: the receive
 * info of the notice, and msg_info of its rcvid, name the server and its
 * thread, not the service whose connection carries it.
 */
static void ri_foreign_server_origin(int svc, const char *pid)
{
    static struct ri_foreign f;
    const char *name = "remote_ipc forwarded origin of a server in another "
                       "process";
    char pidarg[16], chidarg[16], cbuf[16], got[2] = {0, 0}, detail[200];
    char *argv[] = {"syscall_testing", "--remote-ipc-server", pidarg, chidarg,
                    NULL};
    struct _notification note, note2;
    struct _msg_info info, again;
    struct ri_hello hello = {.chid = -1};
    bool answered = false;
    pid_t child = -1;
    int lch = -1, ncoid = -1, sent = -1, rcvid = 0, status = -1, queried = -1;

    memset(&info, 0, sizeof info);
    memset(&again, 0, sizeof again);
    memset(&note, 0, sizeof note);
    snprintf(pidarg, sizeof pidarg, "%d", (int) getpid());
    snprintf(chidarg, sizeof chidarg, "%d", svc);
    if (posix_spawn(&child, "/bin/syscall_testing", NULL, NULL, argv, NULL)) {
        test_fail(name, "no server process");
        return;
    }

    /* The server names its channel and the thread that serves it. */
    memset(&f, 0, sizeof f);
    f.svc = svc;
    ri_foreign_receiver(&f);
    if (f.rcvid > 0 && msg_read(f.rcvid, &hello, sizeof hello, 0) ==
                           (int) sizeof hello) {
        lch = hello.chid;
        (void) msg_reply(f.rcvid, 0, NULL, 0);
    }
    if (lch != -1)
        ncoid = connect_attach(0, child, lch, RTMUX_SIDE_CHANNEL,
                               RTMUX_FLG_COF_NETCON);
    snprintf(cbuf, sizeof cbuf, "%d", ncoid);
    if (ncoid != -1 && inject_run("net-cred", pid, cbuf) == 0 &&
        inject_run("net-vthread", pid, "11") == 0)
        sent = ri_vthread_send(ncoid, 11, 'f');
    if (sent == 1) {
        test_receive_within(5000000000ULL);
        if (msg_receive(svc, &note, sizeof note, &info) == 0 &&
            note.code == __KSYS_MSG_REPLYV) {
            rcvid = note.value.sival_int;
            queried = msg_info(rcvid, &again);
            (void) msg_read(rcvid, got, sizeof got, 0);
            answered = msg_reply(rcvid, 0, NULL, 0) == 0;
        }
    }
    /* A server not answered stays blocked: end it, and answer what its
     * channel's destroy then asks of the service.
     */
    if (!answered) {
        (void) kill(child, SIGKILL);
        if (sent == 1)
            (void) ri_service_answer(svc, got);
    }
    (void) test_waitpid(child, &status);
    if (ncoid != -1)
        (void) __connect_detach((uint64_t) ncoid);
    /* Leave nothing on the service channel for the cases that follow. */
    do
        test_receive_within(10000000ULL);
    while (msg_receive(svc, &note2, sizeof note2, NULL) == 0);
    snprintf(detail, sizeof detail,
             "channel=%d connection=%d sent=%d code=%d pid=%d tid=%d; "
             "msg_info rc=%d pid=%d tid=%d (server %d, thread %d); "
             "status=%#x",
             lch, ncoid, sent, note.code, (int) info.pid, info.tid, queried,
             (int) again.pid, again.tid, (int) child, hello.tid, status);
    check(answered && memcmp(got, "ok", 2) == 0 && info.pid == child &&
              hello.tid > 1 && info.tid == hello.tid &&
              (rcvid >> 16) + 1 == hello.tid && queried == 0 &&
              again.pid == child && again.tid == info.tid && status == 0,
          name, detail);
}

/* A notification on the service channel waits there for the service, and
 * then for its answer: a REPLY timeout set before it bounds the second wait.
 * The service takes it and does not answer.
 */
static void ri_notify_reply_timeout(int svc, int coid)
{
    static struct ri_call note; /* a caller left waiting outlives us */
    struct _notification n;
    pthread_t tn;
    char detail[160];
    bool done;
    int rc;

    if (!ri_call_start(&tn, &note, RI_NOTIFY_TIMED, coid)) {
        test_fail("remote_ipc notification sender", strerror(errno));
        return;
    }
    test_receive_within(5000000000ULL);
    rc = msg_receive_r(svc, &n, sizeof n, NULL);
    done = test_wait_flag(&note.done, 1, 3000);
    if (!done && rc < -0xffff)
        (void) msg_reply(-rc, 0, NULL, 0); /* let it go */
    (void) ri_call_end(tn, &note, 2000);
    snprintf(detail, sizeof detail,
             "service receive rc=%d; notify %s rc=%d errno=%d", rc,
             done ? "ended by itself" : "did not end by itself",
             done ? note.rc : 0, done ? note.err : 0);
    check(rc < -0xffff && done && note.rc == -1 && note.err == ETIMEDOUT,
          "remote_ipc notification's REPLY timeout ends its wait", detail);
}

enum ri_prio_round { RI_PARKED, RI_BUSY, RI_CONTROL };

struct ri_prio {
    int svc;
    int rc, cur;
    enum ri_prio_round round;
    int control_rc, control_code;
    atomic_int primed, queued;
    int prime_rc, before, pending;
    struct _msg_info info;
};

static int ri_curpriority(void)
{
    struct sched_param sp;

    return __sched_get(0, 0, &sp) == -1 ? -1 : sp.sched_curpriority;
}

/* Sample the service thread's effective priority before it answers. In the
 * busy round, also sample it while the notification is waiting for receive.
 */
static void *ri_prio_receiver(void *raw)
{
    struct ri_prio *p = raw;
    struct _notification n;

    if (p->round != RI_PARKED) {
        /* A timed receive registers this thread as serving the channel. */
        test_receive_within(1000000ULL);
        p->prime_rc = msg_receive_r(p->svc, &n, sizeof n, NULL);
        p->before = ri_curpriority();
        if (p->round == RI_CONTROL) {
            /* Last drop at base priority 10 queues a boosted DISCONNECT. */
            int fd = connect_attach(0, getpid(), p->svc, RTMUX_SIDE_CHANNEL,
                                    RTMUX_FLG_COF_NOSHARE);
            if (fd >= 0)
                (void) __connect_detach((uint64_t) fd);
        }
        atomic_store(&p->primed, 1);
        if (!test_wait_flag(&p->queued, 1, 5000))
            return NULL;
        /* NET_SEND can become visible before the pending loan is applied. */
        for (int i = 0; i < 200; ++i) {
            p->pending = ri_curpriority();
            if (p->pending == 30)
                break;
            sleep_ms(5);
        }
    }
    test_receive_within(5000000000ULL);
    p->rc = msg_receive_r(p->svc, &n, sizeof n,
                          p->round == RI_PARKED ? &p->info : NULL);
    if (p->round == RI_CONTROL) {
        p->control_rc = p->rc;
        if (p->rc == 0) {
            p->control_code = n.code;
            if (n.code == _NOTIFICATION_CODE_DISCONNECT)
                (void) __connect_detach((uint64_t) n.scoid);
            test_receive_within(5000000000ULL);
            p->rc = msg_receive_r(p->svc, &n, sizeof n, NULL);
        }
    }
    p->cur = ri_curpriority();
    if (p->rc < -0xffff)
        (void) msg_reply(-p->rc, 0, NULL, 0);
    return NULL;
}

/* A notification of priority 30 that a priority 15 thread sends on the
 * service channel lends 30 to the service thread that takes it, the
 * priority it lent while queued: once to a receiver that waits (the
 * matcher), once to one that comes for it (the receive path).
 */
static void ri_notify_lent_priority(int svc, int coid, enum ri_prio_round round)
{
    /* A thread left waiting is detached and outlives us: a record per round. */
    static struct ri_call notes[3];
    static struct ri_prio ps[3];
    pthread_t tr, tn;
    char detail[160];
    bool done;
    bool parked = round == RI_PARKED;
    bool mixed = round == RI_CONTROL;
    struct ri_call *n = &notes[round];
    struct ri_prio *pp = &ps[round];

    memset(pp, 0, sizeof *pp);
    memset(n, 0, sizeof *n);
    pp->svc = svc;
    n->op = RI_NOTIFY_PRIO;
    n->id = coid;
    pp->round = round;
    if (test_start_thread(&tr, SCHED_FIFO, 10, ri_prio_receiver, pp) != 0) {
        test_fail("remote_ipc lent priority", "receiver");
        return;
    }
    if (parked ? !test_thread_blocked(tr, STATE_RECEIVE)
               : !test_wait_flag(&pp->primed, 1, 3000)) {
        test_fail("remote_ipc lent priority", "receiver did not start");
        (void) pthread_join(tr, NULL);
        return;
    }
    if (test_start_thread(&tn, SCHED_FIFO, 15, ri_call_run, n) != 0) {
        test_fail("remote_ipc lent priority", "sender");
        (void) pthread_join(tr, NULL);
        return;
    }
    if (!parked) {
        if (!test_thread_blocked(tn, STATE_NET_SEND))
            test_fail("remote_ipc lent priority",
                      "the notification was not queued in time");
        atomic_store(&pp->queued, 1);
    }
    (void) pthread_join(tr, NULL);
    done = ri_call_end(tn, n, 3000);
    if (parked) {
        snprintf(detail, sizeof detail, "pid=%d tid=%d coid=%d priority=%d",
                 (int) pp->info.pid, pp->info.tid, pp->info.coid,
                 pp->info.priority);
        check(pp->info.pid == getpid() && pp->info.tid == (int) tn &&
                  pp->info.coid == coid && pp->info.priority == 15,
              "remote_ipc parked receive reports buffered sender priority",
              detail);
    }
    if (!parked) {
        snprintf(detail, sizeof detail,
                 "priming receive rc=%d, before send %d, while queued %d",
                 pp->prime_rc, pp->before, pp->pending);
        if (mixed) {
            check(pp->control_rc == 0 &&
                      pp->control_code == _NOTIFICATION_CODE_DISCONNECT,
                  "remote_ipc boosted disconnect is delivered first",
                  "first receive must take the disconnect notification");
        }
        check(
            pp->prime_rc == -ETIMEDOUT && pp->before == 10 && pp->pending == 30,
            mixed ? "remote_ipc forwarded loan above queued control"
                  : "remote_ipc queued notification lends to busy receiver",
            detail);
    }
    snprintf(detail, sizeof detail,
             "%s receiver: rc=%d effective priority %d (want 30); "
             "notify %s rc=%d errno=%d",
             parked ? "waiting" : "arriving", pp->rc, pp->cur,
             done ? "returned" : "did not return", done ? n->rc : 0,
             done ? n->err : 0);
    check(pp->rc < -0xffff && pp->cur == 30 && done && n->rc == 0,
          mixed    ? "remote_ipc forwarded handoff after boosted disconnect"
          : parked ? "remote_ipc matched notification lends its priority"
                   : "remote_ipc received notification lends its priority",
          detail);
}

int test_remote_ipc(bool ordinary)
{
    struct ri_send snd;
    struct _server_info sinfo;
    struct _msg_info info;
    pthread_t ts;
    char pid[16], cbuf[16], detail[160], buf = 0, rep = 'k';
    int svc, again, ncoid, coid, rcvid, nrcvid, err[3], serr, plain;

    if (inject_run("alloc-status", NULL, NULL) != 0)
        return TC_EXIT_SKIP;
    snprintf(pid, sizeof pid, "%d", (int) getpid());

    svc = channel_create(RTMUX_FLG_CHF_NET_MSG);
    serr = errno;
    snprintf(detail, sizeof detail, "chid=%d errno=%d", svc,
             svc == -1 ? serr : 0);
    check(svc == -1 && serr == EPERM,
          "remote_ipc refused without the capability", detail);
    if (svc != -1)
        (void) channel_destroy(svc);
    if (inject_run("grant-cap", pid, "ipc") != 0) {
        test_fail("remote_ipc", "inject refused to grant the capability");
        return 0;
    }

    svc = channel_create(RTMUX_FLG_CHF_NET_MSG);
    if (ordinary) {
        coid = svc == -1
                   ? -1
                   : connect_attach(0, getpid(), svc, RTMUX_SIDE_CHANNEL, 0);
        if (coid == -1)
            test_fail("remote_ipc service setup", strerror(errno));
        else {
            ri_vthread_paths(svc, coid, pid, true);
            (void) __connect_detach((uint64_t) coid);
        }
        if (svc != -1)
            (void) channel_destroy(svc);
        return 0;
    }
    again = channel_create(RTMUX_FLG_CHF_NET_MSG);
    serr = errno;
    snprintf(detail, sizeof detail, "service chid=%d, second chid=%d errno=%d",
             svc, again, again == -1 ? serr : 0);
    check(svc != -1 && again == -1 && serr == EAGAIN,
          "remote_ipc service registers once", detail);
    if (again != -1)
        (void) channel_destroy(again);
    if (svc == -1)
        return 0;

    /* The service's own connection for remote clients, and an rcvid that
     * names it (thread 0 behind its slot in the service's table).
     */
    ncoid = connect_attach(0, getpid(), svc, RTMUX_SIDE_CHANNEL,
                           RTMUX_FLG_COF_NETCON);
    serr = errno;
    memset(&sinfo, 0, sizeof sinfo);
    again = ncoid == -1 ? -1 : connect_server_info(0, (uint64_t) ncoid, &sinfo);
    if (ncoid != -1 && again == -1)
        serr = errno;
    if (ncoid == -1 || again != ncoid) {
        /* errno is of the call that failed; a server info that names some
         * other connection set none.
         */
        test_fail("remote_ipc NETCON connection",
                  ncoid != -1 && again != -1
                      ? "server info names another connection"
                      : strerror(serr));
        if (ncoid != -1)
            (void) __connect_detach((uint64_t) ncoid);
        (void) channel_destroy(svc);
        return 0;
    }
    nrcvid =
        sinfo.scoid & (int) ~RTMUX_SIDE_CHANNEL; /* thread 0: the slot alone */
    serr = ri_netcon_send(ncoid);
    ri_rcvid_calls(nrcvid, err);
    snprintf(detail, sizeof detail,
             "send errno=%d; info=%d error=%d reply=%d (rcvid %#x)", serr,
             err[0], err[1], err[2], nrcvid);
    check(serr == EINVAL,
          "remote_ipc send for a virtual thread that does not exist", detail);
    check(err[0] == EBADF && err[1] == EBADF && err[2] == EBADF,
          "remote_ipc rcvid of a connection with no remote credentials",
          detail);

    /* With remote credentials the rcvid names virtual thread 0, and there is
     * none: each call must fail, not act for a thread that is not there.
     */
    snprintf(cbuf, sizeof cbuf, "%d", ncoid);
    if (inject_run("net-cred", pid, cbuf) != 0) {
        test_fail("remote_ipc", "inject refused the remote credentials");
    } else {
        ri_rcvid_calls(nrcvid, err);
        snprintf(detail, sizeof detail, "info=%d error=%d reply=%d (rcvid %#x)",
                 err[0], err[1], err[2], nrcvid);
        check(err[0] == ESRCH && err[1] == ESRCH && err[2] == ESRCH,
              "remote_ipc rcvid of a virtual thread that does not exist",
              detail);
    }

    /* The service sends on its own service channel: the receive info is
     * filled by the branch for the service's own requests.
     */
    coid = connect_attach(0, getpid(), svc, RTMUX_SIDE_CHANNEL, 0);
    snd = (struct ri_send) {.coid = coid};
    if (coid == -1 || pthread_create(&ts, NULL, ri_sender, &snd) != 0) {
        test_fail("remote_ipc sender", strerror(errno));
        if (coid != -1)
            (void) __connect_detach((uint64_t) coid);
        (void) __connect_detach((uint64_t) ncoid);
        (void) channel_destroy(svc);
        return 0;
    }
    memset(&info, 0, sizeof info);
    test_receive_within(2000000000ULL);
    rcvid = msg_receive(svc, &buf, 1, &info);
    snprintf(detail, sizeof detail, "rcvid=%d byte=%d info pid=%d chid=%d",
             rcvid, buf, (int) info.pid, info.chid);
    check(rcvid > 0 && buf == 'r' && info.pid == getpid() && info.chid == svc,
          "remote_ipc receive info of the service's own send", detail);
    if (rcvid > 0)
        (void) msg_reply(rcvid, 0, &rep, 1);
    if (!test_wait_flag(&snd.done, 1, 2000))
        test_fail("remote_ipc sender", "the send did not return");
    ri_vthread_paths(svc, coid, pid, false);
    ri_foreign_client_info(svc, false);
    ri_foreign_client_info(svc, true);
    ri_foreign_server_origin(svc, pid);
    ri_notify_reply_timeout(svc, coid);
    /* A notification above its sender's priority takes the scheduling
     * capability, which the lending rounds below send.
     */
    if (inject_run("grant-cap", pid, "sched") != 0)
        test_fail("remote_ipc", "inject refused the scheduling capability");
    ri_notify_lent_priority(svc, coid, RI_PARKED);
    ri_notify_lent_priority(svc, coid, RI_BUSY);
    ri_netcon_rearm(svc, pid);
    ri_destroy_reply(svc, pid, false);
    ri_destroy_reply(svc, pid, true);
    ri_destroy_handoff(svc, pid);
    ri_reply_handoff(svc, pid);
    ri_end_race(svc, pid, RI_TWO_REPLIES);
    ri_end_race(svc, pid, RI_REPLY_HELD);
    ri_end_race(svc, pid, RI_DESTROY_HELD);
    ri_detach_restart(pid);
    ri_detach_missed(pid, true);
    ri_detach_missed(pid, false);
    ri_global_detach(pid);

    /* The service channel goes, under both connections. The registration
     * goes with it, and every call above fails where it used to succeed or
     * fail: none may fault on the channel that is no longer there.
     */
    (void) channel_destroy(svc);
    (void) pthread_join(ts, NULL); /* the destroy ends a sender still waiting */
    serr = ri_netcon_send(ncoid);
    ri_rcvid_calls(nrcvid, err);
    plain = msg_send(coid, &buf, 1, &rep, 1);
    snprintf(
        detail, sizeof detail,
        "send errno=%d; info=%d error=%d reply=%d; plain send rc=%d errno=%d",
        serr, err[0], err[1], err[2], plain, plain == -1 ? errno : 0);
    check(serr != 0 && err[0] != 0 && err[1] != 0 && err[2] != 0 && plain == -1,
          "remote_ipc calls fail on a destroyed service channel", detail);
    svc = channel_create(RTMUX_FLG_CHF_NET_MSG | RTMUX_FLG_CHF_DISCONNECT);
    serr = errno;
    snprintf(detail, sizeof detail, "chid=%d errno=%d", svc,
             svc == -1 ? serr : 0);
    check(svc != -1,
          "remote_ipc service registers again after its channel went", detail);
    if (svc != -1) {
        int client = connect_attach(0, getpid(), svc, RTMUX_SIDE_CHANNEL, 0);
        if (client != -1)
            ri_notify_lent_priority(svc, client, RI_CONTROL);
        else
            test_fail("remote_ipc mixed priority", strerror(errno));
        (void) channel_destroy(svc);
        if (client != -1)
            (void) __connect_detach((uint64_t) client);
    }
    (void) __connect_detach((uint64_t) ncoid);
    (void) __connect_detach((uint64_t) coid);

    /* Each registers a service of its own, none being left now. */
    ri_detach_service(pid, RI_SVC_FORWARD_HELD);
    ri_detach_service(pid, RI_SVC_AGAIN_BEFORE);
    ri_detach_service(pid, RI_SVC_AGAIN_DURING);
    return 0;
}
