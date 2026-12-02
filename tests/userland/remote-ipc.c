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
 * - the service's receive info for a client in another process;
 * - a REPLY timeout on a notification the service holds;
 * - the priority such a notification lends the service thread that takes
 *   it;
 * - all of it again after the service channel is destroyed under the
 *   connections: every call must fail, and none may fault.
 *
 * This runs the paths that can be reached. It is not a race test: nothing
 * here overlaps a destroy, and each exchange is made one at a time.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <pthread.h>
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
};

enum { RI_RECEIVE, RI_REPLY, RI_ERROR, RI_NOTIFY, RI_NOTIFY_TIMED, RI_NOTIFY_PRIO };

static void *ri_call_run(void *raw)
{
    struct ri_call *c = raw;
    char ok[2] = {'o', 'k'};

    switch (c->op) {
    case RI_RECEIVE:
        test_receive_within(5000000000ULL);
        c->rc = msg_receive(c->id, c->buf, sizeof c->buf, &c->info);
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
    default:
        c->rc = msg_send_notification(c->id, 10, 1, 2);
        break;
    }
    c->err = c->rc == -1 ? errno : 0;
    atomic_store(&c->done, 1);
    return NULL;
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

/* The service's send for virtual thread vtid on the network connection
 * ncoid: one byte, and the description of the remote thread.
 */
static int ri_vthread_send(int ncoid, int vtid, char byte)
{
    struct _vtid_info vt;
    iov_t siov;

    memset(&vt, 0, sizeof vt);
    vt.coid = 77;
    vt.priority = 12;
    vt.srcmsglen = 1;
    vt.dstmsglen = 2;
    SETIOV(&siov, &byte, 1);
    return msg_sendv(ncoid, &siov, 1, (iov_t *) (void *) &vt, vtid);
}

/* The service takes what its service channel holds for it: a request from a
 * local thread blocked on one of its network connections (a notification
 * whose value is the rcvid), reads the request's two bytes and answers it.
 * Returns the bytes read, or -1.
 */
static int ri_service_answer(int svc, char out[2])
{
    struct _notification n;
    struct _msg_info info;
    int rc;

    memset(&n, 0, sizeof n);
    test_receive_within(5000000000ULL);
    rc = msg_receive(svc, &n, sizeof n, &info);
    if (rc != 0)
        return -1;
    rc = msg_read(n.value.sival_int, out, 2, 0);
    (void) msg_reply(n.value.sival_int, 0, NULL, 0);
    return rc;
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
static void ri_vthread_paths(int svc, int coid, const char *pid)
{
    /* A caller left waiting is detached and outlives us: one record each. */
    static struct ri_call srv, cli5, cli6, note;
    pthread_t ts, tc, tn;
    char cbuf[16], detail[200], got[2] = {0, 0};
    struct _msg_info info;
    int lch, ncoid, rc, rcv5 = -1, rcv6 = -1, n;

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
              srv.info.coid == 77,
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
    check(rc == 0 && info.coid == 77 && info.priority == 12,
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
    {
        struct iovec piov[1];

        rc = msg_readiov(rcv5, piov, 1, 0, 0, NULL);
        snprintf(detail, sizeof detail, "rc=%d errno=%d", rc,
                 rc == -1 ? errno : 0);
        check(rc == -1 && errno == EREMOTE,
              "remote_ipc msg_readiov of a virtual thread's rcvid", detail);
    }

    /* The local server's reply and error go to the service, which reads the
     * reply's bytes and answers each.
     */
    if (rcv5 > 0 && ri_call_start(&tc, &cli5, RI_REPLY, rcv5)) {
        bool done;

        n = ri_service_answer(svc, got);
        done = ri_call_end(tc, &cli5, 5000);
        snprintf(detail, sizeof detail,
                 "service read %d bytes '%c%c'; reply %s rc=%d errno=%d", n,
                 got[0] ? got[0] : '-', got[1] ? got[1] : '-',
                 done ? "returned" : "did not return", done ? cli5.rc : 0,
                 done ? cli5.err : 0);
        check(n == 2 && got[0] == 'o' && got[1] == 'k' && done &&
                  cli5.rc == 0,
              "remote_ipc reply to a virtual thread reaches the service",
              detail);
    }
    if (rcv6 > 0 && ri_call_start(&tc, &cli6, RI_ERROR, rcv6)) {
        bool done;

        n = ri_service_answer(svc, got);
        done = ri_call_end(tc, &cli6, 5000);
        snprintf(detail, sizeof detail, "service read %d; error %s rc=%d errno=%d",
                 n, done ? "returned" : "did not return", done ? cli6.rc : 0,
                 done ? cli6.err : 0);
        check(done && cli6.rc == 0,
              "remote_ipc error to a virtual thread reaches the service",
              detail);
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
        if (rcv5 > 0) {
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

struct ri_prio {
    int svc;
    int rc, cur;
};

/* A service thread that receives once on the service channel and records its
 * effective priority while it holds what it received.
 */
static void *ri_prio_receiver(void *raw)
{
    struct ri_prio *p = raw;
    struct _notification n;
    struct sched_param sp;

    test_receive_within(5000000000ULL);
    p->rc = msg_receive_r(p->svc, &n, sizeof n, NULL);
    p->cur = __sched_get(0, 0, &sp) == -1 ? -1 : sp.sched_curpriority;
    if (p->rc < -0xffff)
        (void) msg_reply(-p->rc, 0, NULL, 0);
    return NULL;
}

/* A notification of priority 30 that a priority 15 thread sends on the
 * service channel lends 30 to the service thread that takes it, the
 * priority it lent while queued: once to a receiver that waits (the
 * matcher), once to one that comes for it (the receive path).
 */
static void ri_notify_lent_priority(int svc, int coid)
{
    /* A thread left waiting is detached and outlives us: a record per round. */
    static struct ri_call notes[2];
    static struct ri_prio ps[2];
    pthread_t tr, tn;
    char detail[160];
    bool done;

    for (int parked = 1; parked >= 0; --parked) {
        struct ri_call *n = &notes[parked];
        struct ri_prio *pp = &ps[parked];

        memset(pp, 0, sizeof *pp);
        memset(n, 0, sizeof *n);
        pp->svc = svc;
        n->op = RI_NOTIFY_PRIO;
        n->id = coid;
        if (parked) {
            if (test_start_thread(&tr, SCHED_FIFO, 10, ri_prio_receiver, pp) !=
                0) {
                test_fail("remote_ipc lent priority", "receiver");
                return;
            }
            if (!test_thread_blocked(tr, STATE_RECEIVE))
                test_fail("remote_ipc lent priority",
                          "the receiver did not wait in time");
        }
        if (test_start_thread(&tn, SCHED_FIFO, 15, ri_call_run, n) != 0) {
            test_fail("remote_ipc lent priority", "sender");
            return;
        }
        if (!parked) {
            if (!test_thread_blocked(tn, STATE_NET_SEND))
                test_fail("remote_ipc lent priority",
                          "the notification was not queued in time");
            if (test_start_thread(&tr, SCHED_FIFO, 10, ri_prio_receiver, pp) !=
                0) {
                test_fail("remote_ipc lent priority", "receiver");
                return;
            }
        }
        (void) pthread_join(tr, NULL);
        done = ri_call_end(tn, n, 3000);
        snprintf(detail, sizeof detail,
                 "%s receiver: rc=%d effective priority %d (want 30); "
                 "notify %s rc=%d errno=%d",
                 parked ? "waiting" : "arriving", pp->rc, pp->cur,
                 done ? "returned" : "did not return", done ? n->rc : 0,
                 done ? n->err : 0);
        check(pp->rc < -0xffff && pp->cur == 30 && done,
              parked ? "remote_ipc matched notification lends its priority"
                     : "remote_ipc received notification lends its priority",
              detail);
    }
}

int test_remote_ipc(void)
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
    ri_vthread_paths(svc, coid, pid);
    ri_foreign_client_info(svc, false);
    ri_foreign_client_info(svc, true);
    ri_notify_reply_timeout(svc, coid);
    ri_notify_lent_priority(svc, coid);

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
    svc = channel_create(RTMUX_FLG_CHF_NET_MSG);
    serr = errno;
    snprintf(detail, sizeof detail, "chid=%d errno=%d", svc,
             svc == -1 ? serr : 0);
    check(svc != -1,
          "remote_ipc service registers again after its channel went", detail);
    if (svc != -1)
        (void) channel_destroy(svc);
    (void) __connect_detach((uint64_t) ncoid);
    (void) __connect_detach((uint64_t) coid);
    return 0;
}
