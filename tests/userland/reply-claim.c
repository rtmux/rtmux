/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * reply-claim — a reply's claim on its client, at the two points where it
 * used to go wrong.
 *
 * - A channel destroy on another hart detaches the connection between the
 *   reply's rcvid lookup and its read of the connection's channel. The reply
 *   must fail with ESRCH; it used to lock through the cleared pointer.
 * - A reply that removes a queued unblock notification and is then preempted
 *   restarts. The restart must give the claim up, or the restarted call finds
 *   its own stale claim and reports the client gone.
 * - A wake finds a receiver claimed by a notification delivery. The delivery
 *   completes the receive: its status must stand, and nothing of the wake may
 *   stay on the thread to end a later wait. A kill or a cancel must still be
 *   acted on. The same holds for a wake that comes once the receiver is off
 *   its queue and unclaimed, with the delivery yet to ready it.
 * - A force_ready reads a thread as ready, and the thread is parked in a
 *   receive with a deferred wake marked on it before the flags are looked at.
 *   It must stay parked; it used to be made ready while still on the queue.
 *   The same call must not stop a timeout the thread armed for its next wait,
 *   begin again the copy of a transfer the thread has blocked in meanwhile, or
 *   queue the thread once it was killed and reaped.
 * - A send finds only a receiver that waits for notifications, which it may
 *   not claim, and that receiver is woken before the send looks at it again.
 *   The send must queue; it used to take the thread for a receiver it had
 *   claimed and deliver to it, and make it ready, a second time.
 * - A client's REPLY timeout finds it unclaimed and goes on to queue its
 *   unblock notification while a reply claims it and looks for one. The
 *   client must leave with no notification marked queued: a stale mark kept
 *   the kernel from asking for the unblock of the client's next request, which
 *   a server that parks requests then held for good.
 * - A past-deadline timeout captured while a wait is set up is delivered
 *   afterwards. A wait that ended meanwhile must not hand that fire to the
 *   thread's next wait.
 * - The hart that blocks a thread with a cancel posted looks at it once more
 *   on its way out of the kernel. If that look is delayed until the thread has
 *   been woken and waits again, it must leave the new wait alone even when a
 *   later cancel has been posted for it: that cancel ends the wait itself. A
 *   cancel whose wait something else ended first must not cancel the thread
 *   where it returns or runs on.
 * - A receive that bounces a sender with an immediate REPLY timeout pins it
 *   across the unlocked bounce. It must give the pin back on every path: when
 *   the pin cannot be taken (the receive fails with EAGAIN), after a normal
 *   bounce, and when the sender's send ends and the thread exits while the
 *   bounce is held. A pin kept back leaves the thread's soul unfreed, which
 *   /sys/kstats shows.
 * - A send claims the only parked receiver and gives the claim up without a
 *   delivery, while a long send (beyond the kernel's short buffer) queues
 *   behind it. The long send must still reach the receiver: no receive comes
 *   to take it, so the kernel's msg copier copies it, in steps, while both
 *   wait. Destroyed part way, both must be woken.
 * - The hart that blocks a thread on a mutex lets the mutex's lock go before
 *   it is done with the block. If the thread is woken on another hart and
 *   queued as a sender meanwhile, what the blocking hart does next must leave
 *   that send alone: clearing the sender's connection left it on the queue
 *   where no receive could take it.
 *
 * These windows are a few instructions wide, so the cases hold them open with
 * the debug fault-injection call (/bin/inject, CONFIG_DEBUG_INJECT kernels
 * only) and are skipped without it.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <devctl.h>
#include <devctl/proc.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <semaphore.h>
#include <sched.h>
#include <spawn.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/mman.h>
#include <sys/procfs.h>
#include <sys/rtmux-core.h>
#include <sys/states.h>
#include <sys/storage.h>
#include <sys/wait.h>

#include "test.h"
#include "../../kernel/include/private/inject.h"

#define WAIT_MS 5000    /* the longest any wait in a case may take */
#define STALL_MS "3000" /* the stall's own limit, if no destroy ends it */
#define UNBLOCK_MS 20
#define REPLY_STATUS 77
#define HOLD_MS "3000" /* reply_unblock_race's hold on each side */
#define IMTO_HOLD_MS "10000"
/* Tries of a case that a grace-period wait on a held hart can spoil. */
#define RACE_ATTEMPTS 3
#define SPIN_MS 500 /* and when its reply goes out */

struct call {
    int id;              /* the coid to send on, or the rcvid to reply to */
    int status;          /* the reply's status */
    unsigned pin_mask;   /* the replier's harts; 0 for wherever it is */
    unsigned timeout_ms; /* the send's REPLY timeout; 0 for none */
    atomic_int *go;      /* if set, the replier spins until it is nonzero */
    atomic_int done;
    int rc, err;
};

static void *client_main(void *raw)
{
    struct call *c = raw;
    char req = 0, rep[REPLY_STATUS]; /* room for the status not to be capped */

    if (c->timeout_ms) { /* makes the kernel ask the server for an unblock */
        uint64_t ns = c->timeout_ms * 1000000ULL;

        (void) __timer_timeout(CLOCK_MONOTONIC, RTMUX_TIMEOUT_REPLY, NULL, &ns,
                               NULL);
    }
    c->rc = msg_send(c->id, &req, 1, rep, sizeof rep);
    c->err = errno;
    atomic_store(&c->done, 1);
    return NULL;
}

static void *replier_main(void *raw)
{
    struct call *c = raw;
    char rep = 0;

    if (c->pin_mask)
        (void) test_pin_mask(c->pin_mask);
    while (c->go && !atomic_load(c->go))
        ; /* no kernel call of its own before the reply */
    c->rc = msg_reply(c->id, c->status, &rep, 1);
    c->err = errno;
    atomic_store(&c->done, 1);
    return NULL;
}

static bool wait_done(struct call *c)
{
    return test_wait_flag(&c->done, 1, WAIT_MS);
}

static void reply_detached_connection(const char *pid)
{
    static const char name[] = "reply_detached_connection";
    /* The replier runs off the destroyer's hart: the stall keeps its own. */
    static struct call client,
        replier; /* a timed-out peer may still use them */
    struct stall_watch watch = {.pid = -1};
    pthread_t tc, tr;
    int chid = -1, coid = -1;
    char buf[1], detail[96];
    bool entered, have_tc = false, have_tr = false, armed = false;

    client = (struct call) {0};
    replier = (struct call) {.pin_mask = 2};

    if (sysconf(_SC_NPROCESSORS_ONLN) < 2) {
        test_skip(name, "needs two harts");
        return;
    }
    if (test_pin_mask(1) != 0 || !test_chan_open(0, &chid, &coid)) {
        test_fail(name, "pin or channel setup failed");
        goto out;
    }
    client.id = coid;
    if (pthread_create(&tc, NULL, client_main, &client) != 0) {
        test_fail(name, "client thread");
        goto out;
    }
    have_tc = true;
    test_receive_within((uint64_t) WAIT_MS * 1000000ULL);
    replier.id = msg_receive(chid, buf, sizeof buf, NULL);
    if (replier.id == -1) {
        test_fail(name, "receive failed");
        goto out;
    }
    /* A failed helper wait can follow a successful arm. */
    armed = true;
    if (inject_run("stall-reply-claim", pid, STALL_MS) != 0) {
        test_fail(name, "arm failed");
        goto out;
    }
    if (stall_watch_start(&watch, "reply-claim") != 0 ||
        pthread_create(&tr, NULL, replier_main, &replier) != 0) {
        test_fail(name, "watch or replier thread failed");
        goto out;
    }
    have_tr = true;

    /* The replier is now inside its kcall, past the lookup. The destroy
     * drains the client, unpublishes the connection and clears its channel,
     * which is what ends the stall.
     */
    entered = stall_watch_entered(&watch);
    (void) channel_destroy(chid);
    chid = -1;
    stall_watch_finish(&watch);
    check(entered, "reply_detached_connection stall taken",
          "the reply never reached the injected window");
    if (!wait_done(&replier) || !wait_done(&client)) {
        test_fail(name, "reply or send did not return");
        goto out;
    }
    (void) pthread_join(tr, NULL);
    have_tr = false;
    (void) pthread_join(tc, NULL);
    have_tc = false;
    check(inject_run("site-wait", "reply-detached", NULL) == 0,
          "reply_detached_connection detach seen in the window",
          "the stall timed out before the destroy cleared the channel");
    /* Neither invalid duration nor a PID that cannot fit in the kernel's
     * stored PID may clear the result of the preceding stall. */
    check(inject_run("expect-invalid-reply-claim", pid, "0") == 0,
          "reply_detached_connection invalid duration", "expected EINVAL");
    check(inject_run("site-status", "reply-claim", NULL) == 0 &&
              inject_run("site-status", "reply-detached", NULL) == 0,
          "reply_detached_connection invalid duration preserves status",
          "taken or detached status was cleared");
    check(inject_run("expect-invalid-reply-claim", "2147483648", STALL_MS) == 0,
          "reply_detached_connection invalid pid", "expected EINVAL");
    check(inject_run("site-status", "reply-claim", NULL) == 0 &&
              inject_run("site-status", "reply-detached", NULL) == 0,
          "reply_detached_connection invalid pid preserves status",
          "taken or detached status was cleared");
    check(inject_run("expect-invalid-reply-claim", pid, "10001") == 0,
          "reply_detached_connection excessive duration", "expected EINVAL");
    check(inject_run("site-status", "reply-claim", NULL) == 0 &&
              inject_run("site-status", "reply-detached", NULL) == 0,
          "reply_detached_connection excessive duration preserves status",
          "taken or detached status was cleared");
    check(
        inject_run("stall-reply-claim", "-18446744073709551615", "1") == 2 &&
            inject_run("stall-reply-claim", pid, "-18446744073709551615") ==
                2 &&
            inject_run("stall-reply-claim", "1junk", "1") == 2 &&
            inject_run("stall-reply-claim", pid, "1junk") == 2 &&
            inject_run("stall-reply-claim", "18446744073709551616", "1") == 2 &&
            inject_run("stall-reply-claim", pid, "18446744073709551616") == 2 &&
            inject_run("site-status", "reply-claim", NULL) == 0 &&
            inject_run("site-status", "reply-detached", NULL) == 0,
        "reply_detached_connection malformed arms preserve status",
        "malformed argument accepted or status cleared");
    check(inject_run("stall-reply-claim", "2147483647", "1") == 0 &&
              inject_run("site-status", "reply-claim", NULL) == 3 &&
              inject_run("site-status", "reply-detached", NULL) == 3,
          "reply_detached_connection valid rearm resets status",
          "valid arm failed or did not reset both statuses");
    snprintf(detail, sizeof detail, "reply rc=%d errno=%d, send rc=%d errno=%d",
             replier.rc, replier.err, client.rc, client.err);
    check(replier.rc == -1 && replier.err == ESRCH && client.rc == -1, name,
          detail);
out:
    if (chid != -1)
        (void) channel_destroy(chid);
    stall_watch_finish(&watch);
    if (have_tc && wait_done(&client)) {
        (void) pthread_join(tc, NULL);
        have_tc = false;
    }
    if (have_tr && wait_done(&replier)) {
        (void) pthread_join(tr, NULL);
        have_tr = false;
    }
    if (have_tc || have_tr)
        test_fail(name, "cleanup left a thread running");
    else if (armed)
        (void) inject_run("stall-reply-claim", "2147483647", "1");
    if (coid != -1)
        (void) __connect_detach((uint64_t) coid);
    (void) test_pin_mask(~0U);
}

static void reply_unblock_restart(const char *pid)
{
    static const char name[] = "reply_unblock_restart";
    struct call client = {.timeout_ms = UNBLOCK_MS}, replier = {0};
    pthread_t tc, tr;
    int chid, coid, rcvid;
    char buf[1], detail[96];

    if (!test_chan_open(RTMUX_FLG_CHF_UNBLOCK, &chid, &coid)) {
        test_fail(name, "channel setup failed");
        return;
    }
    client.id = coid;
    if (pthread_create(&tc, NULL, client_main, &client) != 0) {
        test_fail(name, "client thread");
        return;
    }
    rcvid = msg_receive(chid, buf, sizeof buf, NULL);

    /* Let the client's REPLY timeout expire: on this channel the kernel then
     * queues an unblock notification and leaves the client blocked.
     */
    sleep_ms(10 * UNBLOCK_MS);
    if (rcvid == -1 || atomic_load(&client.done) ||
        inject_run("preempt-reply-unblock", pid, NULL) != 0) {
        test_fail(name, "receive or arm failed, or the client left early");
        return;
    }
    /* From a worker, so that a reply which never returns fails the case. */
    replier.id = rcvid;
    replier.status = REPLY_STATUS;
    if (pthread_create(&tr, NULL, replier_main, &replier) != 0 ||
        !wait_done(&replier)) {
        test_fail(name, "the reply did not return");
        return;
    }
    (void) pthread_join(tr, NULL);
    snprintf(detail, sizeof detail, "reply rc=%d errno=%d", replier.rc,
             replier.rc ? replier.err : 0);
    check(replier.rc == 0, "reply_unblock_restart reply completes", detail);
    check(inject_run("site-wait", "reply-unblock", NULL) == 0,
          "reply_unblock_restart restart taken",
          "the reply did not remove an unblock notification");
    if (!wait_done(&client)) {
        test_fail(name, "the client stayed reply-blocked");
        return;
    }
    (void) pthread_join(tc, NULL);
    snprintf(detail, sizeof detail, "send rc=%d errno=%d", client.rc,
             client.err);
    check(client.rc == REPLY_STATUS, name, detail);
    (void) __connect_detach((uint64_t) coid);
    (void) channel_destroy(chid);
}

static void *reader_main(void *raw)
{
    struct call *c = raw;
    char buf[1];

    if (c->pin_mask)
        (void) test_pin_mask(c->pin_mask);
    c->rc = msg_read(c->id, buf, sizeof buf, 0);
    c->err = errno;
    atomic_store(&c->done, 1);
    return NULL;
}

/* A wake that finds the client claimed is handed to the claimer, which
 * delivers it when it gives the claim up. The hand-over and the giving up
 * must exclude each other: here a MsgRead holds its claim while the client's
 * REPLY timeout fires, and is let go at the moment the timeout has seen the
 * claim and not yet left its wake behind. The client must time out.
 */
static void claim_release_keeps_wake(const char *pid)
{
    static const char name[] = "claim_release_keeps_wake";
    struct call client = {.timeout_ms = 300};
    struct call reader = {.pin_mask = 2}; /* off the hart the timeout is on */
    pthread_t tc, tr;
    int chid, coid, rcvid;
    char buf[1], rep = 0, detail[96];

    if (sysconf(_SC_NPROCESSORS_ONLN) < 2) {
        test_skip(name, "needs two harts");
        return;
    }
    if (test_pin_mask(1) != 0 || !test_chan_open(0, &chid, &coid)) {
        test_fail(name, "pin or channel setup failed");
        return;
    }
    client.id = coid;
    if (inject_run("stall-claim-held", pid, "5000") != 0 ||
        inject_run("stall-force-claimed", pid, "50") != 0 ||
        pthread_create(&tc, NULL, client_main, &client) != 0) {
        test_fail(name, "arm or client thread failed");
        return;
    }
    rcvid = msg_receive(chid, buf, sizeof buf, NULL);
    reader.id = rcvid;
    if (rcvid == -1 || pthread_create(&tr, NULL, reader_main, &reader) != 0) {
        test_fail(name, "receive or reader thread failed");
        return;
    }
    (void) wait_done(&reader); /* held until the timeout's force_ready */
    check(inject_run("site-wait", "force-claimed", NULL) == 0,
          "claim_release_keeps_wake timeout met the claim",
          "the timeout did not find the client claimed");
    if (!wait_done(&client)) {
        /* The wake was lost; a reply still ends the exchange. */
        (void) msg_reply(rcvid, 0, &rep, 1);
        (void) wait_done(&client);
        test_fail(name, "the client's timeout was lost");
    } else {
        snprintf(detail, sizeof detail, "send rc=%d errno=%d", client.rc,
                 client.err);
        check(client.rc == -1 && client.err == ETIMEDOUT, name, detail);
    }
    (void) pthread_join(tr, NULL);
    (void) pthread_join(tc, NULL);
    (void) __connect_detach((uint64_t) coid);
    (void) channel_destroy(chid);
    (void) test_pin_mask(~0U);
}

struct pick {
    int chid, coid;
    atomic_int go, done, stop;
    int rc, err;
    struct _notification got;
};

/* Waits for a notification and nothing else, then stays out of the way. */
static void *pick_drain(void *raw)
{
    struct pick *p = raw;

    (void) test_pin_mask(1);
    p->rc = msg_receive_notification(p->chid, &p->got, sizeof p->got, NULL);
    p->err = errno;
    atomic_store(&p->done, 1);
    while (!atomic_load(&p->stop)) /* awake, as a thread taken twice is */
        sleep_ms(1);
    return NULL;
}

static void *pick_sender(void *raw)
{
    struct pick *p = raw;
    char req = 'm', rep = 0;

    (void) test_pin_mask(2); /* the stall keeps this hart */
    while (!atomic_load(&p->go))
        sleep_ms(1);
    p->rc = msg_send(p->coid, &req, 1, &rep, 1);
    p->err = errno;
    atomic_store(&p->done, 1);
    return NULL;
}

/* The only waiting receiver takes notifications only. A send sees it, may not
 * claim it, and is held right after it dropped the channel lock; a
 * notification then wakes the receiver. Let go, the send must queue for a
 * real receive and not deliver to the thread it saw.
 */
static void send_skips_woken_notification_receiver(const char *pid)
{
    static const char name[] = "send_skips_woken_notification_receiver";
    static struct pick drain, sender; /* a peer left behind still uses them */
    struct stall_watch watch = {.pid = -1};
    pthread_t td, ts;
    char tid[24], buf = 0, detail[128];
    int chid, coid, rcvid, entered;

    if (sysconf(_SC_NPROCESSORS_ONLN) < 2) {
        test_skip(name, "needs two harts");
        return;
    }
    if (test_pin_mask(1) != 0 || !test_chan_open(0, &chid, &coid)) {
        test_fail(name, "pin or channel setup failed");
        return;
    }
    drain = (struct pick) {.chid = chid};
    sender = (struct pick) {.coid = coid};
    if (pthread_create(&td, NULL, pick_drain, &drain) != 0) {
        test_fail(name, "thread setup failed");
        goto out;
    }
    if (pthread_create(&ts, NULL, pick_sender, &sender) != 0) {
        test_fail(name, "thread setup failed");
        goto out_drain;
    }
    snprintf(tid, sizeof tid, "%u", (unsigned) ts);
    if (!test_thread_blocked(td, STATE_RECEIVE) ||
        inject_run("stall-send-pick", pid, tid) != 0 ||
        stall_watch_start(&watch, "send-pick") != 0) {
        test_fail(name, "the drain did not wait, or inject refused to arm");
        /* Neither peer is joined: the destroy ends the drain's wait and
         * fails the send.
         */
        atomic_store(&sender.go, 1);
        goto out_drain;
    }
    atomic_store(&sender.go, 1);
    entered = stall_watch_entered(&watch);
    check(entered, "send_skips_woken_notification_receiver window taken",
          "the send never reached the injected window");

    /* The send has seen the drain. Wake the drain behind its back. */
    (void) msg_send_notification(coid, 10, _NOTIFICATION_CODE_MINAVAIL, 7);
    check(test_wait_flag(&drain.done, 1, WAIT_MS) && drain.rc == 0 &&
              drain.got.value.sival_int == 7,
          "send_skips_woken_notification_receiver drain woken",
          "the notification did not reach the drain");
    stall_watch_finish(&watch);

    /* The message is for a receiver that takes messages, and waits for one. */
    test_receive_within(2000000000ULL);
    rcvid = msg_receive(chid, &buf, 1, NULL);
    snprintf(detail, sizeof detail, "receive=%d byte=%d, drain value=%d", rcvid,
             buf, drain.got.value.sival_int);
    check(rcvid > 0 && buf == 'm' && drain.got.value.sival_int == 7, name,
          detail);
    if (rcvid > 0)
        (void) msg_reply(rcvid, 0, &buf, 1);
    if (test_wait_flag(&sender.done, 1, WAIT_MS)) {
        snprintf(detail, sizeof detail, "send rc=%d errno=%d", sender.rc,
                 sender.rc == -1 ? sender.err : 0);
        check(sender.rc == 0, "send_skips_woken_notification_receiver replied",
              detail);
        (void) pthread_join(ts, NULL);
    } else {
        test_fail(name, "the send did not return");
    }
    if (atomic_load(&drain.done)) {
        atomic_store(&drain.stop, 1);
        (void) pthread_join(td, NULL);
    }
out_drain:
    atomic_store(&drain.stop, 1);
out:
    (void) __connect_detach((uint64_t) coid);
    (void) channel_destroy(chid);
    (void) test_pin_mask(~0U);
}

/* The wake sent to a receiver while a notification delivery has it claimed. */
enum claim_wake { CLAIM_INTERRUPT, CLAIM_CANCEL, CLAIM_KILL };

#define KILLED_STATUS ((void *) 0x4b11)

struct claimed {
    int chid, coid;
    enum claim_wake wake;
    bool disconnect; /* the notification is the channel's disconnect notice */
    void *hole;      /* if set, the unmapped buffer the receive names */
    atomic_int go, sent, received, done;
    atomic_int over; /* the case is over and may destroy the channel */
    int rc, err, send_rc, send_err, detach_rc;
    struct _notification got;
};

static void *claimed_receiver(void *raw)
{
    struct claimed *c = raw;
    char req = 'q', rep[REPLY_STATUS]; /* the status is capped to it */
    int coid;

    if (c->hole) /* the failed copy has a timeout to stop */
        test_receive_within((uint64_t) WAIT_MS * 1000000ULL);
    c->rc = msg_receive(c->chid, c->hole ? c->hole : &c->got, sizeof c->got,
                        NULL);
    c->err = errno;
    atomic_store(&c->received, 1);
    if (c->wake == CLAIM_CANCEL) {
        pthread_testcancel();
    } else if (c->wake == CLAIM_INTERRUPT && !atomic_load(&c->over)) {
        /* A new wait, with a claim of its own on this thread (msg_read). Not
         * once the case is over: a later channel may get this id.
         */
        coid = connect_attach(0, getpid(), c->chid, RTMUX_SIDE_CHANNEL, 0);
        c->send_rc = msg_send(coid, &req, 1, rep, sizeof rep);
        c->send_err = errno;
        (void) __connect_detach((uint64_t) coid);
    }
    atomic_store(&c->done, 1);
    return NULL;
}

/* Delivers the notification: directly from msg_send_notification, or through
 * notification_deliver() for the disconnect notice of the detach.
 */
static void *claimed_sender(void *raw)
{
    struct claimed *c = raw;

    (void) test_pin_mask(2); /* the stall keeps this hart */
    while (!atomic_load(&c->go))
        sleep_ms(1);
    if (c->disconnect)
        c->detach_rc = __connect_detach((uint64_t) c->coid);
    else
        (void) msg_send_notification(c->coid, 10, _NOTIFICATION_CODE_MINAVAIL,
                                     7);
    atomic_store(&c->sent, 1);
    return NULL;
}

/* The request the interrupted receiver sends next: read it, which claims the
 * sender and gives the claim up, then answer it.
 */
static void claimed_next_wait(struct claimed *c, const char *name)
{
    char buf[sizeof(struct _notification)], rep = 0, detail[128];
    int rcvid, read_rc = -1, reply_rc = -1;

    do { /* past the notice the first connection's end may leave */
        test_receive_within((uint64_t) WAIT_MS * 1000000ULL);
        rcvid = msg_receive(c->chid, buf, sizeof buf, NULL);
    } while (rcvid == 0);
    if (rcvid > 0) {
        read_rc = (int) msg_read(rcvid, buf, 1, 0);
        reply_rc = msg_reply(rcvid, REPLY_STATUS, &rep, 1);
    }
    (void) test_wait_flag(&c->done, 1, WAIT_MS);
    snprintf(detail, sizeof detail,
             "receive=%d read=%d reply=%d send rc=%d errno=%d", rcvid, read_rc,
             reply_rc, c->send_rc, c->send_rc == -1 ? c->send_err : 0);
    check(rcvid > 0 && read_rc == 1 && reply_rc == 0 &&
              atomic_load(&c->done) && c->send_rc == REPLY_STATUS,
          name, detail);
}

/* pthread_join() that gives up after WAIT_MS: a lost wake must fail its case,
 * not hang the suite. Any error leaves the thread unjoined, perhaps running.
 */
static int join_within(pthread_t t, void **status)
{
    uint64_t ns = (uint64_t) WAIT_MS * 1000000ULL;

    if (__timer_timeout(CLOCK_MONOTONIC, RTMUX_TIMEOUT_JOIN, NULL, &ns, NULL) ==
        -1)
        return errno;
    return pthread_join(t, status);
}

/* The delivery is held with the receiver claimed or, if taken, once it is off
 * its queue with the claim dropped and its status not yet stored. A wake that
 * comes then has nothing to end: the thread is the delivery's to ready.
 */
static void notification_claim_wake(const char *pid,
                                    enum claim_wake wake,
                                    bool disconnect,
                                    void *hole,
                                    bool taken)
{
    static const char *const wakes[] = {"interrupt", "cancel", "kill"};
    static const struct claim_window {
        const char *name, *arm, *site, *met, *noun, *why;
    } windows[] = {
        {"claimed", "stall-notify-claim", "notify-claim", "notify-claim-woken",
         "claim", "the wake did not find the receiver claimed"},
        {"unqueued", "stall-notify-status", "notify-status",
         "notify-status-released", "window",
         "the wake did not come within the hold"},
    };
    /* One for each case: a peer left behind still uses its own. */
    static struct claimed cases[2][2][3][2];
    struct claimed *c = &cases[taken][hole != NULL][wake][disconnect];
    const struct claim_window *win = &windows[taken];
    struct stall_watch watch = {.pid = -1};
    pthread_t tr, ts;
    bool have_tr = false, have_ts = false;
    void *status = NULL;
    char name[96], label[128], detail[128];
    int chid, coid, rc, code;

    snprintf(name, sizeof name, "%s %s%s %s", win->name,
             hole ? "faulting " : "",
             disconnect ? "disconnect notice" : "notification", wakes[wake]);
    if (sysconf(_SC_NPROCESSORS_ONLN) < 2) {
        test_skip(name, "needs two harts");
        return;
    }
    if (test_pin_mask(1) != 0 ||
        !test_chan_open(disconnect ? RTMUX_FLG_CHF_DISCONNECT : 0, &chid,
                        &coid)) {
        test_fail(name, "pin or channel setup failed");
        return;
    }
    *c = (struct claimed) {.chid = chid,
                           .coid = coid,
                           .wake = wake,
                           .disconnect = disconnect,
                           .hole = hole};
    code = disconnect ? _NOTIFICATION_CODE_DISCONNECT
                      : _NOTIFICATION_CODE_MINAVAIL;
    have_tr = pthread_create(&tr, NULL, claimed_receiver, c) == 0;
    have_ts = have_tr && pthread_create(&ts, NULL, claimed_sender, c) == 0;
    if (!have_ts || !test_thread_blocked(tr, STATE_RECEIVE) ||
        inject_run(win->arm, pid, "5000") != 0 ||
        stall_watch_start(&watch, win->site) != 0) {
        test_fail(name, "thread setup or arm failed");
        stall_watch_finish(&watch);
        goto out;
    }
    atomic_store(&c->go, 1);
    if (!stall_watch_entered(&watch)) {
        stall_watch_finish(&watch);
        test_fail(name, "the delivery never reached the injected window");
        goto out;
    }
    if (wake == CLAIM_INTERRUPT)
        rc = thread_ctl_r(RTMUX_TCTL_INTERRUPT, (void *) (uintptr_t) tr);
    else if (wake == CLAIM_CANCEL)
        rc = pthread_cancel(tr);
    else
        rc = thread_destroy_r((int) tr, -1, KILLED_STATUS);
    stall_watch_finish(&watch);
    snprintf(label, sizeof label, "%s met the %s", name, win->noun);
    check(rc == EOK && inject_run("site-wait", win->met, NULL) == 0, label,
          win->why);
    if (!test_wait_flag(&c->sent, 1, WAIT_MS)) {
        test_fail(name, "the delivery did not return");
        goto out;
    }
    have_ts = join_within(ts, NULL) != EOK;
    if (have_ts) {
        test_fail(name, "the thread that delivered did not end");
        goto out;
    }
    if (disconnect && c->detach_rc != 0)
        test_fail(name, "the detach that delivers the notice failed");

    if (wake != CLAIM_KILL) {
        snprintf(label, sizeof label, "%s keeps the delivery", name);
        if (!test_wait_flag(&c->received, 1, WAIT_MS)) {
            test_fail(label, "the receive did not return");
            goto out;
        }
        snprintf(detail, sizeof detail, "receive=%d errno=%d code=%d", c->rc,
                 c->rc == -1 ? c->err : 0, c->got.code);
        check(hole ? c->rc == -1 && c->err == EFAULT
                   : c->rc == 0 && c->got.code == code,
              label, detail);
    }
    if (wake == CLAIM_INTERRUPT) {
        snprintf(label, sizeof label, "%s leaves the next wait", name);
        claimed_next_wait(c, label);
    } else {
        void *want = wake == CLAIM_CANCEL ? PTHREAD_CANCELED : KILLED_STATUS;

        rc = join_within(tr, &status);
        have_tr = rc != EOK;
        snprintf(label, sizeof label, "%s is acted on", name);
        snprintf(detail, sizeof detail, "join=%d status=%p ran on=%d", rc,
                 status, atomic_load(&c->done));
        check(rc == EOK && status == want && !atomic_load(&c->done) &&
                  (wake != CLAIM_KILL || !atomic_load(&c->received)),
              label, detail);
    }
out:
    /* A sender left behind keeps coid and the channel: it still uses the one,
     * and a destroy would wait for the receiver its delivery has claimed.
     * Otherwise detach coid, unless the disconnect sender has, and destroy the
     * channel. A receiver uses its id too, so it is joined first; only one seen
     * waiting on the channel needs the destroy, to end that wait.
     */
    atomic_store(&c->over, 1);
    atomic_store(&c->go, 1);
    if (have_ts)
        have_ts = join_within(ts, NULL) != EOK;
    if (!have_ts && !(disconnect && atomic_load(&c->sent)))
        (void) __connect_detach((uint64_t) coid);
    if (have_tr)
        have_tr = join_within(tr, NULL) != EOK;
    if (!have_ts &&
        (!have_tr ||
         (atomic_load(&c->received) ? test_thread_blocked(tr, STATE_SEND) ||
                                          test_thread_blocked(tr, STATE_REPLY)
                                    : test_thread_blocked(tr, STATE_RECEIVE))))
        (void) channel_destroy(chid);
    if (have_tr)
        (void) join_within(tr, NULL);
    (void) test_pin_mask(~0U);
}

/* What a thread that force_ready() has read as ready does next. */
enum seen_ready_wait {
    SEEN_RECEIVE, /* waits in a receive */
    SEEN_TIMED,   /* waits in a receive, with a timeout armed before */
    SEEN_KILLED,  /* nothing: it is killed */
    SEEN_SEND,    /* waits for a long send to be received */
    SEEN_LONG,    /* waits in a receive that a long send fills */
    SEEN_REPLY,   /* waits for a long reply */
    SEEN_WAITS
};

#define SEEN_BYTES (4 * 1024 * 1024) /* the copy takes many steps */
#define SEEN_STACK (64 * 1024)
#define SEEN_TIMEOUT_MS 300

struct seen_ready {
    enum seen_ready_wait wait;
    int chid, coid;
    pthread_t tid, hog;
    bool have_tid, have_hog, poking;
    atomic_int started, go, hogging, returned;
    atomic_int over; /* the case is over and may destroy the channel */
    int rc, err;
    unsigned char *buf; /* the target's side of a long copy */
    unsigned char *stack; /* the target's */
    struct _notification got;
};

/* The helpers of the seen_ready cases, started before any hart is held: ending
 * a process takes a grace period, which spins until the hold is over on a hart
 * a case needs. The call the hold is in is poke's, so it has a hart of its own.
 */
static struct inject_serve seen_ready_poke, seen_ready_ctl;

static void *seen_ready_target(void *raw)
{
    struct seen_ready *s = raw;
    char byte = 0;

    (void) test_pin_mask(2);
    if (s->wait == SEEN_TIMED)
        test_receive_within(SEEN_TIMEOUT_MS * 1000000ULL);
    atomic_store(&s->started, 1);
    while (!atomic_load(&s->go))
        ; /* ready, not waiting, while the hog has the hart */
    if (atomic_load(&s->over))
        return NULL; /* a later channel may get the ids */
    switch (s->wait) {
    case SEEN_SEND:
        s->rc = msg_send(s->coid, s->buf, SEEN_BYTES, &byte, 1);
        break;
    case SEEN_LONG:
        s->rc = msg_receive(s->chid, s->buf, SEEN_BYTES, NULL);
        if (s->rc > 0)
            (void) msg_reply(s->rc, 0, NULL, 0);
        break;
    case SEEN_REPLY:
        s->rc = msg_send(s->coid, &byte, 1, s->buf, SEEN_BYTES);
        break;
    case SEEN_KILLED: /* not reached */
        break;
    default:
        s->rc = msg_receive(s->chid, &s->got, sizeof s->got, NULL);
        break;
    }
    s->err = errno;
    atomic_store(&s->returned, 1);
    return NULL;
}

static void *seen_ready_hog(void *raw)
{
    struct seen_ready *s = raw;
    uint64_t end;

    if (test_pin_mask(2) != 0)
        return NULL;
    end = test_mono_ns() + (uint64_t) WAIT_MS * 1000000ULL;
    atomic_store(&s->hogging, 1);
    while (!atomic_load(&s->go) && test_mono_ns() < end)
        ;

    /* Its exit would unmap its stack, and wait for the held hart with the
     * target's.
     */
    while (!atomic_load(&s->over))
        sleep_ms(1);
    return NULL;
}

/* Leave a target ready and not running, and a force_ready() of it held once it
 * has read that, until the target has got as far as until says (the injection's
 * name for it). The target does not go on before go is set. False, with
 * the failure reported, if any of it did not come about; seen_ready_end() is
 * due in either case, unless *sp is NULL.
 */
static bool seen_ready_begin(const char *name,
                             const char *pid,
                             enum seen_ready_wait wait,
                             const char *until,
                             unsigned char *buf,
                             struct seen_ready **sp)
{
    /* One for each case: a peer left behind still uses its own. */
    static struct seen_ready cases[SEEN_WAITS];
    struct seen_ready *s = &cases[wait];
    struct sched_param param;
    pthread_attr_t attr;
    char line[64];
    int policy;

    *sp = NULL;
    *s = (struct seen_ready) {.wait = wait, .buf = buf};
    if (test_pin_mask(1) != 0 || !test_chan_open(0, &s->chid, &s->coid)) {
        test_fail(name, "pin or channel setup failed");
        return false;
    }
    *sp = s;
    /* A stack of the kernel's would be unmapped as the target is reaped, which
     * waits for the held hart. Written now, as no page may be mapped then.
     */
    s->stack = mmap(NULL, SEEN_STACK, PROT_READ | PROT_WRITE,
                    MAP_PRIVATE | MAP_ANON, -1, 0);
    if (s->stack == MAP_FAILED) {
        s->stack = NULL;
    } else if (pthread_attr_init(&attr) == 0) {
        memset(s->stack, 0, SEEN_STACK);
        s->have_tid =
            pthread_attr_setstack(&attr, s->stack, SEEN_STACK) == 0 &&
            pthread_create(&s->tid, &attr, seen_ready_target, s) == 0;
        (void) pthread_attr_destroy(&attr);
    }
    /* The hog runs above the target, which it takes the hart from. */
    s->have_hog = s->have_tid && test_wait_flag(&s->started, 1, WAIT_MS) &&
                  pthread_getschedparam(pthread_self(), &policy, &param) ==
                      EOK &&
                  test_start_thread(&s->hog, policy, param.sched_priority + 1,
                                    seen_ready_hog, s) == EOK;
    if (!s->have_hog || !test_wait_flag(&s->hogging, 1, WAIT_MS) ||
        !test_thread_blocked(s->tid, STATE_READY)) {
        test_fail(name, "the target was not left ready");
        return false;
    }
    if (inject_serve_cmd(&seen_ready_ctl, "stall-seen-ready %s 5000 %s", pid,
                         until) != 0) {
        test_fail(name, "arm failed");
        return false;
    }
    snprintf(line, sizeof line, "poke %s %u unblock\n", pid, (unsigned) s->tid);
    inject_serve_send(&seen_ready_poke, line);
    s->poking = true;
    if (inject_serve_cmd(&seen_ready_ctl, "site-wait seen-ready") != 0) {
        test_fail(name, "force_ready never reached the injected window");
        return false;
    }
    return true;
}

/* Whether the target has got to its wait (a send nothing has received yet, or a
 * receive).
 */
static bool seen_ready_waits(struct seen_ready *s)
{
    return test_thread_blocked(
        s->tid, s->wait == SEEN_SEND || s->wait == SEEN_REPLY ? STATE_SEND
                                                              : STATE_RECEIVE);
}

/* The status of the poke that makes the force_ready() call, which returns once
 * the hold is over; -1 if it has been read before.
 */
static int seen_ready_poked(struct seen_ready *s)
{
    char line[64];

    if (!s->poking)
        return -1;
    s->poking = false;
    return inject_serve_line(&seen_ready_poke, line, sizeof line) ? atoi(line)
                                                                  : -1;
}

/* Whether the force_ready() went on because the target got where it was to. */
static bool seen_ready_met(struct seen_ready *s, const char *name)
{
    char label[96], detail[96];
    int poke_rc = seen_ready_poked(s);
    bool met = inject_serve_cmd(&seen_ready_ctl, "site-status seen-ready-done") ==
               0;

    snprintf(label, sizeof label, "%s window met", name);
    snprintf(detail, sizeof detail, "the target got there=%d, poke=%d", met,
             poke_rc);
    met = met && poke_rc == 0;
    check(met, label, detail);
    return met;
}

static void seen_ready_end(struct seen_ready *s)
{
    if (!s)
        return;
    atomic_store(&s->over, 1);
    atomic_store(&s->go, 1);
    (void) seen_ready_poked(s);
    if (s->have_hog)
        (void) join_within(s->hog, NULL);

    /* Both ids stay while the target may still use them. The destroy comes
     * first only for one seen waiting, whose wait it ends.
     */
    if (s->have_tid && !atomic_load(&s->returned) && s->wait != SEEN_KILLED &&
        seen_ready_waits(s)) {
        (void) channel_destroy(s->chid);
        s->chid = -1;
    }
    if (!s->have_tid || join_within(s->tid, NULL) == EOK) {
        if (s->chid != -1)
            (void) channel_destroy(s->chid);
        (void) __connect_detach((uint64_t) s->coid);
        if (s->stack)
            (void) munmap(s->stack, SEEN_STACK);
    }
    (void) test_pin_mask(~0U);
}

/* force_ready() reads a thread's state without a lock. A thread read as ready
 * may be waiting again, with a wake deferred to a claim on it, by the time its
 * flags are looked at: it must be left on its queue.
 */
static void seen_ready_thread_parks(const char *pid)
{
    static const char name[] = "seen_ready_thread_parks";
    struct seen_ready *s;
    char detail[96];

    if (!seen_ready_begin(name, pid, SEEN_RECEIVE, "parked", NULL, &s))
        goto out;
    atomic_store(&s->go, 1); /* the target runs on to its receive */
    if (!seen_ready_met(s, name))
        goto out;
    sleep_ms(100); /* a thread wrongly readied returns now */
    snprintf(detail, sizeof detail, "returned=%d rc=%d",
             atomic_load(&s->returned), s->rc);
    check(!atomic_load(&s->returned) &&
              test_thread_blocked(s->tid, STATE_RECEIVE),
          name, detail);
    (void) msg_send_notification(s->coid, -1, _NOTIFICATION_CODE_MINAVAIL, 7);
    (void) test_wait_flag(&s->returned, 1, WAIT_MS);
    snprintf(detail, sizeof detail, "returned=%d rc=%d code=%d",
             atomic_load(&s->returned), s->rc, s->got.code);
    check(atomic_load(&s->returned) && s->rc == 0 &&
              s->got.code == _NOTIFICATION_CODE_MINAVAIL,
          "seen_ready_thread_parks receives afterwards", detail);
out:
    seen_ready_end(s);
}

/* A thread armed a timeout for its receive and was preempted before it. A wake
 * that finds it ready must leave the timeout armed.
 */
static void seen_ready_keeps_timeout(const char *pid)
{
    static const char name[] = "seen_ready_keeps_timeout";
    struct seen_ready *s;
    char detail[96];

    if (!seen_ready_begin(name, pid, SEEN_TIMED, "now", NULL, &s) ||
        !seen_ready_met(s, name))
        goto out;
    atomic_store(&s->go, 1);
    (void) test_wait_flag(&s->returned, 1, WAIT_MS);
    snprintf(detail, sizeof detail, "returned=%d rc=%d errno=%d",
             atomic_load(&s->returned), s->rc, s->err);
    check(atomic_load(&s->returned) && s->rc == -1 && s->err == ETIMEDOUT, name,
          detail);
out:
    seen_ready_end(s);
}

/* A thread read as ready is killed, runs and reaps itself before its flags are
 * looked at. It must not be queued again: it would run on, reaped, in user
 * mode, and take a fault there that the kernel stops at.
 */
static void seen_ready_thread_reaped(const char *pid)
{
    static const char name[] = "seen_ready_thread_reaped";
    struct seen_ready *s;
    void *status = NULL;
    char detail[96];
    int rc;

    if (!seen_ready_begin(name, pid, SEEN_KILLED, "dead", NULL, &s))
        goto out;
    rc = thread_destroy_r((int) s->tid, -1, KILLED_STATUS);
    if (rc != EOK) {
        test_fail(name, "the kill failed");
        goto out;
    }
    atomic_store(&s->go, 1);
    if (!seen_ready_met(s, name))
        goto out;
    sleep_ms(100); /* a thread wrongly queued runs on now */
    rc = join_within(s->tid, &status);
    s->have_tid = rc != EOK;
    snprintf(detail, sizeof detail, "join=%d status=%p ran on=%d", rc, status,
             atomic_load(&s->returned));
    check(rc == EOK && status == KILLED_STATUS && !atomic_load(&s->returned),
          name, detail);
out:
    seen_ready_end(s);
}

/* A thread read as ready has blocked in a transfer whose copy has begun by the
 * time force_ready() goes on. The copy must go on from where it is.
 */
static void seen_ready_keeps_copy(const char *pid, enum seen_ready_wait wait)
{
    static const char *const names[SEEN_WAITS] = {
        [SEEN_SEND] = "seen_ready_keeps_copy send",
        [SEEN_LONG] = "seen_ready_keeps_copy receive",
        [SEEN_REPLY] = "seen_ready_keeps_copy reply",
    };
    const char *name = names[wait];
    struct seen_ready *s = NULL;
    unsigned char *theirs, *ours;
    int rcvid = 0, rc = -1, starts, yields;
    bool same;
    char detail[128], byte = 0;

    theirs = mmap(NULL, 2 * (size_t) SEEN_BYTES, PROT_READ | PROT_WRITE,
                  MAP_PRIVATE | MAP_ANON, -1, 0);
    if (theirs == MAP_FAILED) {
        test_fail(name, "could not map the buffers");
        return;
    }
    ours = theirs + SEEN_BYTES;

    /* Both sides are written before the hold: mapping a page during it may wait
     * for the held hart.
     */
    memset(theirs, 0, 2 * (size_t) SEEN_BYTES);
    for (size_t i = 0; i < SEEN_BYTES; i++)
        (wait == SEEN_SEND ? theirs : ours)[i] =
            (unsigned char) (i * 13 + (i >> 12) + 5);
    if (!seen_ready_begin(name, pid, wait, "copy", theirs, &s))
        goto out;
    if (inject_serve_cmd(&seen_ready_ctl, "xfer-trace %s", pid) != 0) {
        test_fail(name, "inject refused to count");
        goto out;
    }
    atomic_store(&s->go, 1);
    if (!seen_ready_waits(s)) { /* then this thread does the copy */
        test_fail(name, "the target did not come to its wait");
        goto out;
    }
    test_receive_within((uint64_t) WAIT_MS * 1000000ULL);
    if (wait == SEEN_SEND) {
        rcvid = msg_receive(s->chid, ours, SEEN_BYTES, NULL);
        if (rcvid > 0)
            rc = msg_reply(rcvid, 0, &byte, 1);
    } else if (wait == SEEN_REPLY) {
        rcvid = msg_receive(s->chid, &byte, 1, NULL);
        if (rcvid > 0)
            rc = msg_reply(rcvid, 0, ours, SEEN_BYTES);
    } else {
        uint64_t ns = (uint64_t) WAIT_MS * 1000000ULL;

        (void) __timer_timeout(CLOCK_MONOTONIC,
                               RTMUX_TIMEOUT_SEND | RTMUX_TIMEOUT_REPLY, NULL,
                               &ns, NULL);
        rc = msg_send(s->coid, ours, SEEN_BYTES, &byte, 1);
    }
    if (!seen_ready_met(s, name))
        goto out;
    starts = inject_serve_cmd(&seen_ready_ctl, "xfer-stats %u",
                              INJECT_XFER_STARTS);
    yields = inject_serve_cmd(&seen_ready_ctl, "xfer-stats %u",
                              INJECT_XFER_YIELDS);
    if (!test_wait_flag(&s->returned, 1, WAIT_MS)) {
        test_fail(name, "the target's call did not return");
        goto out;
    }
    same = memcmp(theirs, ours, SEEN_BYTES) == 0;
    snprintf(detail, sizeof detail,
             "rcvid=%d rc=%d target rc=%d starts=%d yields=%d same=%d", rcvid,
             rc, s->rc, starts, yields, same);
    printf("%s: %s\n", name, detail);
    check(rc == 0 && s->rc != -1 && same && yields >= 1 && yields <= 200 &&
              starts == 1,
          name, detail);
out:
    seen_ready_end(s);
    if (!s || !s->have_tid || atomic_load(&s->returned))
        (void) munmap(theirs, 2 * (size_t) SEEN_BYTES);
}

static void seen_ready_cases(const char *pid)
{
    int poke = -1, ctl = -1;

    if (sysconf(_SC_NPROCESSORS_ONLN) < 4) {
        test_skip("seen_ready", "needs four harts");
        return;
    }
    poke = inject_serve_start_on(&seen_ready_poke, 1U << 2);
    ctl = inject_serve_start_on(&seen_ready_ctl, 1U << 3);
    if (poke != 0 || ctl != 0) {
        test_fail("seen_ready", "the inject helpers did not start");
        goto out;
    }
    seen_ready_thread_parks(pid);
    seen_ready_keeps_timeout(pid);
    seen_ready_thread_reaped(pid);
    for (int by = SEEN_SEND; by <= SEEN_REPLY; by++)
        seen_ready_keeps_copy(pid, (enum seen_ready_wait) by);
out:
    if (poke == 0)
        inject_serve_stop(&seen_ready_poke);
    if (ctl == 0)
        inject_serve_stop(&seen_ready_ctl);
}

/* A long send queued behind a claim (long_send_behind_claim). */
#define LONG_SEND_BYTES (1024 * 1024)
#define LONG_SEND_TIMEOUT_NS 4000000000ULL /* the queued send gives up then */

/* How long the copier is held between two steps for the destroy case, at
 * most: the hold is meant to end sooner, when the destroy's drain gives the
 * held job up.
 */
#define COPIER_HOLD_MS "10000"

struct long_send {
    int chid, coid;
    unsigned char *src, *dst;
    atomic_int go, done[3]; /* the receiver, the claimer, the long sender */
    atomic_int send_go;     /* the long sender (a thread) may send */
    atomic_int pinned;      /* the claimer's pin: 1 done, -1 failed */
    int rc[3], err[3];
    struct _msg_info info;
    bool destroy;           /* the destroy case */
    bool cross;             /* the long send comes from a child process */
    atomic_int child;       /* that child's pid, once spawned */
    int gate;               /* a byte on it lets the child send; -1 */
    char pid[16];           /* this process's pid, for the child */
};

/* Parks first, and takes whatever send reaches it. */
static void *long_send_receiver(void *raw)
{
    struct long_send *l = raw;

    l->rc[0] = msg_receive(l->chid, l->dst, LONG_SEND_BYTES, &l->info);
    l->err[0] = errno;
    atomic_store(&l->done[0], 1);
    return NULL;
}

/* Whether the claimer reported it is pinned to its hart (within WAIT_MS). */
static bool long_send_claimer_pinned(struct long_send *l)
{
    for (int ms = 0; ms < WAIT_MS && !atomic_load(&l->pinned); ms++)
        sleep_ms(1);
    return atomic_load(&l->pinned) > 0;
}

/* Claims the parked receiver, is held there, then gives the claim up without a
 * delivery: an immediate REPLY timeout.
 */
static void *long_send_claimer(void *raw)
{
    struct long_send *l = raw;
    uint64_t immediate = 0;
    char req = 'a', rep = 0;

    /* The stall keeps this hart, the one the case is pinned off. A claimer
     * that could not move there does not claim: the case gives up.
     */
    atomic_store(&l->pinned, test_pin_mask(2) == 0 ? 1 : -1);
    if (atomic_load(&l->pinned) < 0) {
        atomic_store(&l->done[1], 1);
        return NULL;
    }
    while (!atomic_load(&l->go))
        sleep_ms(1);
    (void) __timer_timeout(CLOCK_MONOTONIC, RTMUX_TIMEOUT_REPLY, NULL,
                           &immediate, NULL);
    l->rc[1] = msg_send(l->coid, &req, 1, &rep, 1);
    l->err[1] = errno;
    atomic_store(&l->done[1], 1);
    return NULL;
}

/* Finds the receiver claimed and queues: a send far beyond the short buffer, so
 * only a stepped copy can deliver it.
 */
static void *long_send_sender(void *raw)
{
    struct long_send *l = raw;
    uint64_t ns = LONG_SEND_TIMEOUT_NS;
    char rep = 0;

    (void) test_pin_mask(~2U); /* off the claimer's hart */
    while (!atomic_load(&l->send_go))
        (void) sched_yield(); /* started early, sends once the claim is held */

    /* The delivery case bounds a send left stranded; the destroy case's own
     * wake is the destroy, which a timeout deferred meanwhile would beat.
     */
    if (!l->destroy)
        (void) __timer_timeout(CLOCK_MONOTONIC, RTMUX_TIMEOUT_SEND, NULL, &ns,
                               NULL);
    l->rc[2] = msg_send(l->coid, l->src, LONG_SEND_BYTES, &rep, 1);
    l->err[2] = errno;
    atomic_store(&l->done[2], 1);
    return NULL;
}

/* The long message, the same in the child that sends it and in the check. */
static void long_send_fill(unsigned char *p)
{
    for (size_t i = 0; i < LONG_SEND_BYTES; i++)
        p[i] = (unsigned char) (i * 31 + (i >> 12));
}

/* Child (--long-send-child PID CHID): the long send from another process, so
 * the copier maps its source from a foreign address space. Connected, it says so
 * on its stdout, sends once a byte arrives on its stdin, and exits 0 once the
 * send is replied to.
 */
int long_send_child(const char *pid_arg, const char *chid_arg)
{
    unsigned char *src = mmap(NULL, LONG_SEND_BYTES, PROT_READ | PROT_WRITE,
                              MAP_PRIVATE | MAP_ANON, -1, 0);
    char rep = 0;
    int coid;

    /* No timeout of its own: the parent's wait bounds the case, and its
     * cleanup's channel destroy ends a send left stranded.
     */
    if (src == MAP_FAILED)
        return 2;
    long_send_fill(src);
    coid = connect_attach(0, atoi(pid_arg), atoi(chid_arg), 0, 0);
    if (coid == -1)
        return 3;

    /* Ready (on stdout); the parent opens the gate (stdin) once the receiver
     * is claimed.
     */
    if (write(STDOUT_FILENO, "a", 1) != 1 || read(STDIN_FILENO, &rep, 1) != 1)
        return 4;
    return msg_send(coid, src, LONG_SEND_BYTES, &rep, 1) == 0 ? 0 : 1;
}

/* Start the child that sends the long message, and wait until it is connected
 * and held at its gate (l->gate).
 *
 * Returns whether it got there; a child that started is recorded either way,
 * for the cleanup to reap.
 */
static bool long_send_spawn(struct long_send *l)
{
    posix_spawn_file_actions_t actions;
    char chid[16], ready = 0;
    char *argv[] = {"syscall_testing", "--long-send-child", l->pid, chid,
                    NULL};
    int gate[2], ack[2], rc;
    pid_t child;

    snprintf(chid, sizeof chid, "%d", l->chid);
    if (pipe(gate) < 0)
        return false;
    if (pipe(ack) < 0) {
        close(gate[0]);
        close(gate[1]);
        return false;
    }
    rc = posix_spawn_file_actions_init(&actions);
    if (!rc) {
        rc = posix_spawn_file_actions_adddup2(&actions, gate[0], STDIN_FILENO);
        if (!rc)
            rc = posix_spawn_file_actions_adddup2(&actions, ack[1],
                                                  STDOUT_FILENO);
        if (!rc)
            rc = posix_spawn_file_actions_addclose(&actions, gate[1]);
        if (!rc)
            rc = posix_spawn_file_actions_addclose(&actions, ack[0]);
        if (!rc)
            rc = posix_spawn(&child, "/bin/syscall_testing", &actions, NULL,
                             argv, NULL);
        posix_spawn_file_actions_destroy(&actions);
    }
    close(gate[0]);
    close(ack[1]);
    if (rc) {
        close(gate[1]);
        close(ack[0]);
        return false;
    }
    l->gate = gate[1];
    atomic_store(&l->child, (int) child);
    while ((rc = (int) read(ack[0], &ready, 1)) < 0 && errno == EINTR)
        ;
    close(ack[0]);
    return rc == 1 && ready == 'a';
}

/* Waits for the child: its exit status stands for the send's result. */
static void *long_send_reaper(void *raw)
{
    struct long_send *l = raw;
    pid_t child = atomic_load(&l->child);
    int status = 0;

    if (test_waitpid(child, &status) != child) {
        l->rc[2] = -1;
        l->err[2] = errno;
    } else {
        l->rc[2] = WIFEXITED(status) && WEXITSTATUS(status) == 0 ? 0 : -1;
        l->err[2] = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
    }
    atomic_store(&l->done[2], 1);
    return NULL;
}

/* The receiver parks; a send claims it and is held in the window after its
 * pick; a long send then finds the receiver claimed and queues. The claim ends
 * without a delivery (the claimer's immediate REPLY timeout). Nothing else
 * comes: the long send must reach the parked receiver anyway, copied in steps
 * by the kernel's msg copier while both wait. With destroy set, the copier is
 * held between two steps of the job and the channel destroyed: both waits must
 * end with ESRCH, without another copier step.
 */
enum long_send_case { LONG_SEND_LOCAL, LONG_SEND_CROSS, LONG_SEND_DESTROY };

static void long_send_behind_claim(const char *pid, enum long_send_case which)
{
    const bool destroy = which == LONG_SEND_DESTROY;
    const bool cross = which == LONG_SEND_CROSS;
    const char *name = destroy ? "long_send_destroyed_midway"
                       : cross ? "long_send_behind_claim cross-process"
                               : "long_send_behind_claim";
    struct stall_watch watch = {.pid = -1}, held = {.pid = -1};
    struct timespec t0; /* the claim given up */
    struct long_send *l;
    pthread_t tr, ta, tb;
    bool started[3] = {false, false, false}, all_done = true;
    char tid[24], child[16], detail[224], detail2[96];
    bool cross_ready = false;
    int steps = -1;

    /* The claimer's hart is held by its stall: the case runs on the rest. */
    if (sysconf(_SC_NPROCESSORS_ONLN) < 2) {
        test_skip(name, "needs two harts");
        return;
    }

    /* One context per case, left allocated if a thread of it never returns:
     * that thread may still use it.
     */
    l = calloc(1, sizeof *l);
    if (!l) {
        test_fail(name, "no memory for the case");
        return;
    }
    l->chid = l->coid = l->gate = -1;
    l->destroy = destroy;
    l->cross = cross;
    snprintf(l->pid, sizeof l->pid, "%s", pid);
    l->src = mmap(NULL, LONG_SEND_BYTES, PROT_READ | PROT_WRITE,
                  MAP_PRIVATE | MAP_ANON, -1, 0);
    l->dst = mmap(NULL, LONG_SEND_BYTES, PROT_READ | PROT_WRITE,
                  MAP_PRIVATE | MAP_ANON, -1, 0);
    if (l->src == MAP_FAILED || l->dst == MAP_FAILED ||
        test_pin_mask(~2U) != 0 ||
        !test_chan_open(0, &l->chid, &l->coid)) {
        test_fail(name, "buffer, pin or channel setup failed");
        goto out;
    }
    long_send_fill(l->src);

    started[0] = pthread_create(&tr, NULL, long_send_receiver, l) == 0;
    started[1] =
        started[0] && pthread_create(&ta, NULL, long_send_claimer, l) == 0;
    if (started[1])
        snprintf(tid, sizeof tid, "%u", (unsigned) ta);
    /* To destroy the channel with the copy part way, hold the copier the first
     * time it puts the job back between two steps: armed before anything is
     * claimed (each inject call is a spawn, slower than the hold on the claim
     * that the job waits behind). While armed, it also ends each step of the job
     * at its first read of the clock, so the job is put back however fast the
     * hart copies.
     */
    if (destroy && inject_run("stall-copier", pid, COPIER_HOLD_MS) != 0) {
        test_fail(name, "inject refused to hold the copier");
        atomic_store(&l->go, 1);
        goto out;
    }
    if (destroy && stall_watch_start_spin(&held, "copier") != 0) {
        test_fail(name, "the copier hold could not be watched");
        (void) inject_run("site-release", "copier", NULL);
        atomic_store(&l->go, 1);
        goto out;
    }
    /* The child starts and connects now, held at its gate, so its copier steps
     * are counted (for its pid) before the claim is held.
     */
    if (cross) {
        cross_ready = long_send_spawn(l);
        if (atomic_load(&l->child) > 0) {
            started[2] =
                pthread_create(&tb, NULL, long_send_reaper, l) == 0;
            if (!started[2]) {
                int status;

                /* No reaper: let the child go and reap it here. */
                close(l->gate);
                l->gate = -1;
                (void) test_waitpid(atomic_load(&l->child), &status);
            }
        }
        snprintf(child, sizeof child, "%d", atomic_load(&l->child));
    }
    if (!started[1] || !long_send_claimer_pinned(l) ||
        (cross && !(cross_ready && started[2])) ||
        !test_thread_blocked(tr, STATE_RECEIVE) ||
        inject_run("xfer-trace", cross ? child : pid, NULL) != 0 ||
        inject_run("stall-send-pick", pid, tid) != 0) {
        test_fail(name, "the receiver did not park, or inject refused to arm");
        atomic_store(&l->go, 1);
        goto out;
    }

    /* The long sender (a thread) exists before the claim's bounded hold, and
     * its watcher, start: nothing the case does once the hold is on waits for
     * a new thread.
     */
    if (!cross &&
        !(started[2] = pthread_create(&tb, NULL, long_send_sender, l) == 0)) {
        test_fail(name, "the long sender could not be started");
        (void) inject_run("site-release", "send-pick", NULL);
        atomic_store(&l->go, 1);
        goto out;
    }
    if (stall_watch_start(&watch, "send-pick") != 0) {
        test_fail(name, "the claiming send's hold could not be watched");
        (void) inject_run("site-release", "send-pick", NULL);
        atomic_store(&l->go, 1);
        goto out;
    }
    atomic_store(&l->go, 1);
    if (!stall_watch_entered(&watch)) {
        test_fail(name, "the claiming send never reached the injected window");
        goto out;
    }

    /* The receiver is claimed: the long send queues behind the claim. */
    if (cross) {
        bool opened = write(l->gate, "g", 1) == 1;

        close(l->gate);
        l->gate = -1;
        if (!opened ||
            !test_child_blocked(atomic_load(&l->child), STATE_SEND, 3000)) {
            test_fail(name, "the child's long send did not queue");
            goto out;
        }
    } else {
        atomic_store(&l->send_go, 1);
        if (!test_thread_blocked(tb, STATE_SEND)) {
            test_fail(name, "the long send did not queue");
            goto out;
        }
    }

    /* The claim is given up now; its watcher is reaped at the end. The copier
     * hold's watcher, started long before, polls from here on, so its time is
     * the copier's to take the hold.
     */
    if (destroy && stall_watch_go(&held) != 0) {
        test_fail(name, "the copier hold watcher did not start");
        goto out;
    }
    (void) clock_gettime(CLOCK_MONOTONIC, &t0);
    stall_watch_release(&watch);

    if (destroy) {
        int later_steps, destroy_rc, destroy_err;
        long seen_ms, destroyed_ms, ended_ms = -1;
        bool ok, cancelled;

        if (!stall_watch_entered(&held)) {
            test_fail(name, "the copier never held the job between steps");
            goto out;
        }
        seen_ms = ms_since(&t0);

        /* The job sits between two steps with both ends claimed and no copier
         * step running. The destroy's drains must give it up and end both
         * waits.
         */
        destroy_rc = channel_destroy(l->chid);
        destroy_err = errno;
        destroyed_ms = ms_since(&t0);
        if (destroy_rc == 0)
            l->chid = -1;
        if (test_wait_flag(&l->done[0], 1, WAIT_MS) &&
            test_wait_flag(&l->done[2], 1, WAIT_MS)) {
            ended_ms = ms_since(&t0);
            snprintf(detail, sizeof detail,
                     "receive rc=%d errno=%d, long send rc=%d errno=%d",
                     l->rc[0], l->err[0], l->rc[2], l->err[2]);
            ok = l->rc[0] == -1 && l->err[0] == ESRCH && l->rc[2] == -1 &&
                 l->err[2] == ESRCH;
            check(ok, name, detail);
        } else {
            test_fail(name, "a thread stayed blocked after the destroy");
            ok = false;
        }
        stall_watch_finish(&held);

        /* The hold ended because the destroy gave the queued job up, not on
         * its time running out: the job was given up while the copier still
         * held it, between two steps.
         */
        cancelled = inject_run("site-wait", "copier-cancelled", NULL) == 0;
        check(cancelled, "long_send_destroyed_midway ended within the hold",
              "the copier hold ran out before the destroy gave the job up");
        snprintf(detail, sizeof detail, "destroy rc=%d errno=%d", destroy_rc,
                 destroy_err);
        check(destroy_rc == 0, "long_send_destroyed_midway destroyed", detail);

        /* The copier took the job up once, for the step it was held after,
         * and never again, however long the waits took: the destroy gave the
         * held job up. A job the destroy left queued would be taken up once
         * more when the hold ended, to find the destroy and give itself up
         * only then. (xfer-trace zeroed the count before the job.)
         */
        later_steps = inject_xfer_stat(INJECT_XFER_COPIER);
        snprintf(detail, sizeof detail,
                 "copier took the job up %d times; from the claim's release the "
                 "hold was seen at %ld ms, the destroy returned at %ld ms and "
                 "the waits ended at %ld ms (-1: not reached)",
                 later_steps, seen_ms, destroyed_ms, ended_ms);
        printf("  INFO  long_send_destroyed_midway: %s\n", detail);
        check(later_steps == 1,
              "long_send_destroyed_midway gave the held job up", detail);

        /* On a failure, the copier hold's own account. */
        if (!ok || !cancelled || destroy_rc != 0 || later_steps != 1)
            (void) inject_run("copier-hold-info", NULL, NULL);
        goto out;
    }

    /* A copy from another address space maps the source a page at a time. */
    if (!test_wait_flag(&l->done[0], 1, cross ? 4 * WAIT_MS : WAIT_MS)) {
        bool sent = atomic_load(&l->done[2]);

        steps = inject_xfer_stat(INJECT_XFER_COPIER);
        snprintf(detail, sizeof detail,
                 "the long send stayed queued beside the parked receiver "
                 "(copier steps %d, send %s rc %d err %d)",
                 steps, sent ? "ended" : "pending", sent ? l->rc[2] : 0,
                 sent ? l->err[2] : 0);
        test_fail(name, detail);
        goto out;
    }
    steps = inject_xfer_stat(INJECT_XFER_COPIER);
    snprintf(detail, sizeof detail,
             "receive rc=%d errno=%d msglen=%u srcmsglen=%u, copier steps=%d",
             l->rc[0], l->err[0], (unsigned) l->info.msglen,
             (unsigned) l->info.srcmsglen, steps);
    check(l->rc[0] > 0 && l->info.msglen == LONG_SEND_BYTES &&
              l->info.srcmsglen == LONG_SEND_BYTES &&
              memcmp(l->src, l->dst, LONG_SEND_BYTES) == 0,
          name, detail);
    /* Copied by the copier: at least one of its calls took the job up (the
     * lanes' 1 MiB takes many, a step being XFER_BUDGET_US of work).
     */
    snprintf(detail2, sizeof detail2, "%s copied by the copier", name);
    check(steps >= 1, detail2, detail);
    if (test_wait_flag(&l->done[1], 1, WAIT_MS)) {
        snprintf(detail, sizeof detail, "claimer rc=%d errno=%d", l->rc[1],
                 l->err[1]);
        snprintf(detail2, sizeof detail2, "%s claimer timed out", name);
        check(l->rc[1] == -1 && l->err[1] == ETIMEDOUT, detail2, detail);
    } else {
        test_fail(name, "the claiming send did not return");
    }
    if (l->rc[0] > 0)
        (void) msg_reply(l->rc[0], 0, NULL, 0);
    if (test_wait_flag(&l->done[2], 1, WAIT_MS)) {
        snprintf(detail, sizeof detail, "long send rc=%d errno=%d", l->rc[2],
                 l->rc[2] == -1 ? l->err[2] : 0);
        snprintf(detail2, sizeof detail2, "%s replied", name);
        check(l->rc[2] == 0, detail2, detail);
    } else {
        test_fail(name, "the long send did not return");
    }
out:
    /* Both watchers let their holds go before the channel is destroyed: a
     * destroy can wait for a grace period on the claimer's held hart.
     */
    stall_watch_release(&held);
    stall_watch_release(&watch);
    atomic_store(&l->send_go, 1); /* a sender held back sends, and fails */
    if (l->gate >= 0)
        close(l->gate); /* the child sees the end and exits */
    stall_watch_finish(&held); /* safe unstarted or finished */
    stall_watch_finish(&watch);
    if (l->chid >= 0)
        (void) channel_destroy(l->chid);
    if (l->coid >= 0)
        (void) __connect_detach((uint64_t) l->coid);
    for (unsigned i = 0; i < 3; i++) {
        if (!started[i])
            continue;
        if (!test_wait_flag(&l->done[i], 1, WAIT_MS)) {
            all_done = false;
            continue;
        }
        (void) pthread_join(i == 0 ? tr : i == 1 ? ta : tb, NULL);
    }
    if (all_done) {
        if (l->src != MAP_FAILED)
            (void) munmap(l->src, LONG_SEND_BYTES);
        if (l->dst != MAP_FAILED)
            (void) munmap(l->dst, LONG_SEND_BYTES);
        free(l);
    }
    (void) test_pin_mask(~0U);
}

struct two_sends {
    int coid;
    atomic_int stage; /* 0, 2: send now; 1, 3: that send returned */
    int rc[2], err[2];
};

static void *two_sends_main(void *raw)
{
    struct two_sends *t = raw;

    for (int i = 0; i < 2; i++) {
        uint64_t ns = UNBLOCK_MS * 1000000ULL;
        char req = (char) i, rep[REPLY_STATUS];

        (void) test_wait_flag(&t->stage, 2 * i, WAIT_MS);
        (void) __timer_timeout(CLOCK_MONOTONIC, RTMUX_TIMEOUT_REPLY, NULL, &ns,
                               NULL);
        t->rc[i] = msg_send(t->coid, &req, 1, rep, sizeof rep);
        t->err[i] = errno;
        atomic_store(&t->stage, 2 * i + 1);
    }
    return NULL;
}

/* Receive on chid for ms milliseconds at most: the rcvid, 0 for a
 * notification (in *n), or -1.
 */
static int receive_ms(int chid, unsigned ms, struct _notification *n)
{
    test_receive_within(ms * 1000000ULL);
    return msg_receive(chid, n, sizeof *n, NULL);
}

/* A REPLY timeout that found its client unclaimed is held until a reply
 * claims the client; the reply, past its look for a queued unblock
 * notification, is held until the timeout has marked one queued (or 3 s).
 * Whatever the timeout does in that window must not outlive the exchange: the
 * client's next request must still get its unblock notification when its own
 * timeout fires.
 */
static void reply_unblock_race(const char *pid)
{
    static const char name[] = "reply_unblock_race";
    static struct two_sends client; /* a client left behind still uses it */
    struct _notification n;
    pthread_t tc;
    struct timespec t0, t1;
    int chid, coid, rcvid, stale = 0, unblocked = 0;
    long reply_ms;
    char rep = 0, detail[160];

    if (sysconf(_SC_NPROCESSORS_ONLN) < 3) {
        test_skip(name, "needs three harts");
        return;
    }
    /* The client, and so the hart its timeout fires on, is hart 1; the
     * replier is hart 2.
     */
    if (test_pin_mask(2) != 0 ||
        !test_chan_open(RTMUX_FLG_CHF_UNBLOCK, &chid, &coid)) {
        test_fail(name, "pin or channel setup failed");
        return;
    }
    client = (struct two_sends) {.coid = coid};
    if (inject_run("stall-unblock-race", pid, HOLD_MS) != 0 ||
        pthread_create(&tc, NULL, two_sends_main, &client) != 0) {
        test_fail(name, "arm or client thread failed");
        goto out;
    }
    (void) test_pin_mask(4);
    rcvid = receive_ms(chid, WAIT_MS, &n);
    if (rcvid <= 0) {
        test_fail(name, "no first request");
        goto out;
    }
    /* Reply once the timeout is held in its window: SPIN_MS after the request,
     * far past its 20 ms deadline and well inside the hold. A spawn of
     * /bin/inject to ask first would take longer than the hold under TCG, and
     * the replier spins instead of sleeping because an idle hart may run the
     * timer expiry, and the hold would then keep it off its hart.
     */
    (void) clock_gettime(CLOCK_MONOTONIC, &t0);
    do
        (void) clock_gettime(CLOCK_MONOTONIC, &t1);
    while ((t1.tv_sec - t0.tv_sec) * 1000 +
               (t1.tv_nsec - t0.tv_nsec) / 1000000 <
           SPIN_MS);
    (void) clock_gettime(CLOCK_MONOTONIC, &t0);
    (void) msg_reply(rcvid, REPLY_STATUS, &rep, 1);
    (void) clock_gettime(CLOCK_MONOTONIC, &t1);
    reply_ms = (t1.tv_sec - t0.tv_sec) * 1000 +
               (t1.tv_nsec - t0.tv_nsec) / 1000000;
    check(inject_run("site-wait", "unblock-force", NULL) == 0,
          "reply_unblock_race timeout held in the window",
          "the client's timeout never reached the injected window");
    (void) test_wait_flag(&client.stage, 1, WAIT_MS);
    snprintf(detail, sizeof detail, "first send rc=%d errno=%d", client.rc[0],
             client.rc[0] == -1 ? client.err[0] : 0);
    check(client.rc[0] == REPLY_STATUS, "reply_unblock_race reply delivered",
          detail);
    check(inject_run("site-wait", "unblock-reply", NULL) == 0,
          "reply_unblock_race reply held in the window",
          "the reply never reached the injected window");

    /* A notification for the answered request is harmless; count it. */
    while (receive_ms(chid, 50, &n) == 0)
        if (n.code == _NOTIFICATION_CODE_UNBLOCK)
            stale++;

    atomic_store(&client.stage, 2);
    /* A stale notification that came after the drain above is not the
     * second request; count it and keep receiving.
     */
    while ((rcvid = receive_ms(chid, WAIT_MS, &n)) == 0)
        if (n.code == _NOTIFICATION_CODE_UNBLOCK)
            stale++;
    if (rcvid < 0) {
        test_fail(name, "no second request");
        goto out;
    }
    while (!unblocked && receive_ms(chid, 10 * UNBLOCK_MS + 500, &n) == 0)
        unblocked = n.code == _NOTIFICATION_CODE_UNBLOCK &&
                    n.value.sival_int == rcvid;
    (void) msg_error(rcvid, EINTR);
    (void) test_wait_flag(&client.stage, 3, WAIT_MS);
    snprintf(detail, sizeof detail,
             "second request unblocked=%d, stale notifications=%d, second "
             "send rc=%d errno=%d, first reply took %ld ms",
             unblocked, stale, client.rc[1], client.err[1], reply_ms);
    printf("reply_unblock_race: %s\n", detail);
    check(unblocked && client.rc[1] == -1 && client.err[1] == EINTR, name,
          detail);
    if (atomic_load(&client.stage) == 3)
        (void) pthread_join(tc, NULL);
out:
    (void) __connect_detach((uint64_t) coid);
    (void) channel_destroy(chid);
    (void) test_pin_mask(~0U);
}

struct imto_case {
    int chid, coid;
    atomic_int stage, go;
    int first_rc, first_errno, second_rc, second_errno;
    int receive_rc;
};

static void *imto_client(void *raw)
{
    struct imto_case *c = raw;
    uint64_t immediate = 0;
    char req = 'x', reply;

    (void) test_pin_mask(4);
    (void) __timer_timeout(CLOCK_MONOTONIC, RTMUX_TIMEOUT_REPLY, NULL,
                           &immediate, NULL);
    c->first_rc = msg_send(c->coid, &req, 1, &reply, 1);
    c->first_errno = errno;
    atomic_store(&c->stage, 1);
    while (!atomic_load(&c->go))
        sleep_ms(1);
    c->second_rc = msg_send(c->coid, &req, 1, &reply, 1);
    c->second_errno = errno;
    atomic_store(&c->stage, 2);
    return NULL;
}

static void *imto_held_receiver(void *raw)
{
    struct imto_case *c = raw;
    char req;

    (void) test_pin_mask(2);
    c->receive_rc = msg_receive(c->chid, &req, 1, NULL);
    if (c->receive_rc > 0)
        (void) msg_reply(c->receive_rc, 0, NULL, 0);
    return NULL;
}

static void *imto_other_receiver(void *raw)
{
    struct imto_case *c = raw;
    char req;

    (void) test_pin_mask(8);
    test_receive_within(100000000ULL);
    (void) msg_receive(c->chid, &req, 1, NULL);
    return NULL;
}

/* Hold a bounce after it selects an immediate-timeout sender. Another
 * receiver ends that wait; the sender then enters a fresh send on the same
 * channel before the held bounce resumes.
 */
static void imto_bounce_rewait(const char *pid, bool fail_watch)
{
    static struct imto_case c;
    struct stall_watch watch = {.pid = -1};
    pthread_t client, held, other;
    bool client_started = false, held_started = false, other_started = false;
    bool armed = false, attempted = false, entered = false, ready = false;
    bool watch_failed = false, pending = false, disarmed = false;
    char tid[24];
    struct timespec start, now;

    if (sysconf(_SC_NPROCESSORS_ONLN) < 4) {
        test_skip("IMTO bounce leaves later send alone", "needs four harts");
        return;
    }
    c = (struct imto_case) {.chid = -1, .coid = -1};
    if (test_pin_mask(1) != 0 || !test_chan_open(0, &c.chid, &c.coid)) {
        test_fail("IMTO bounce fixture", "channel or pin failed");
        if (c.coid != -1)
            (void) __connect_detach((uint64_t) c.coid);
        if (c.chid != -1)
            (void) channel_destroy(c.chid);
        (void) test_pin_mask(~0U);
        return;
    }
    client_started = pthread_create(&client, NULL, imto_client, &c) == 0;
    if (!client_started || !test_thread_blocked(client, STATE_SEND))
        goto out;
    snprintf(tid, sizeof tid, "%u", (unsigned) client);
    attempted = true; /* a failed wait may still leave the arm set */
    armed = inject_run4("stall-imto-bounce", pid, tid, IMTO_HOLD_MS) == 0;
    if (!armed)
        goto out;
    if (fail_watch)
        pending = inject_run("imto-arm-is", pid, NULL) == 0;
    watch_failed = stall_watch_start(&watch, fail_watch ? "no-such-site"
                                                        : "imto-disarm") != 0;
    if (watch_failed || fail_watch)
        goto out;
    (void) clock_gettime(CLOCK_MONOTONIC, &start);
    held_started = pthread_create(&held, NULL, imto_held_receiver, &c) == 0;
    entered = held_started && stall_watch_entered(&watch);
    if (!entered)
        goto out;
    other_started = pthread_create(&other, NULL, imto_other_receiver, &c) == 0;
    if (!other_started || !test_wait_flag(&c.stage, 1, WAIT_MS))
        goto out;
    (void) pthread_join(other, NULL);
    other_started = false;
    atomic_store(&c.go, 1);
    ready = test_thread_blocked(client, STATE_SEND);
    (void) clock_gettime(CLOCK_MONOTONIC, &now);
    if ((now.tv_sec - start.tv_sec) * 1000L +
            (now.tv_nsec - start.tv_nsec) / 1000000L >=
        9000)
        ready = false; /* the bounded stall may have expired */
    stall_watch_release(&watch);
    if (ready)
        (void) test_wait_flag(&c.stage, 2, WAIT_MS);
out:
    if (!fail_watch)
        check(armed && entered && ready, "IMTO bounce race fixture",
              "could not hold bounce across two sends");
    if (ready)
        check(c.first_rc == -1 && c.first_errno == ETIMEDOUT &&
                  atomic_load(&c.stage) == 2 && c.second_rc == 0,
              "IMTO bounce leaves later send alone",
              "stale bounce interrupted the second send");
    stall_watch_release(&watch);
    if (attempted) {
        disarmed = inject_run("disarm-imto", NULL, NULL) == 0;
        if (fail_watch)
            disarmed = disarmed && inject_run("imto-disarmed", NULL, NULL) == 0;
    }
    if (fail_watch)
        check(armed && pending && watch_failed && disarmed,
              "IMTO failed watch disarms pending hold",
              "arm, watch failure, or disarm state was incorrect");
    else if (attempted && !disarmed)
        test_fail("IMTO bounce cleanup", "disarm failed");
    atomic_store(&c.go, 1);
    (void) __connect_detach((uint64_t) c.coid);
    (void) channel_destroy(c.chid);
    if (other_started)
        (void) pthread_join(other, NULL);
    if (held_started)
        (void) pthread_join(held, NULL);
    if (!fail_watch && entered)
        check(inject_run("site-status", "imto-released", NULL) == 0,
              "IMTO disarm releases claimed hold",
              "hold ended without observing disarm release");
    if (client_started)
        (void) pthread_join(client, NULL);
    stall_watch_finish(&watch);
    (void) test_pin_mask(~0U);
}

long ms_since(const struct timespec *start)
{
    struct timespec now;

    (void) clock_gettime(CLOCK_MONOTONIC, &now);
    return (now.tv_sec - start->tv_sec) * 1000L +
           (now.tv_nsec - start->tv_nsec) / 1000000L;
}

/* Thread souls that no process's thread vector holds, from one /sys/kstats
 * snapshot: a reap in flight, or a thread kept by a pin that was never given
 * back. LONG_MIN if the snapshot cannot be read. The cases that use it start
 * only once it is 0, so a thread kept back by a pin cannot hide behind a reap
 * that settles meanwhile.
 */
static long unowned_threads(void)
{
    static char buf[8192];
    long used = -1, live = -1;
    int fd = open("/sys/kstats", O_RDONLY);
    size_t len = 0;
    ssize_t n = 0;

    if (fd < 0)
        return LONG_MIN;
    while (len < sizeof buf - 1 &&
           (n = read(fd, buf + len, sizeof buf - 1 - len)) > 0)
        len += (size_t) n;
    (void) close(fd);
    if (n < 0 || len == 0)
        return LONG_MIN;
    buf[len] = '\0';
    for (char *p = buf; p; p = strchr(p, '\n'), p = p ? p + 1 : NULL) {
        if (!strncmp(p, "soul.thread.used=", 17))
            used = strtol(p + 17, NULL, 10);
        else if (!strncmp(p, "thread.live=", 12))
            live = strtol(p + 12, NULL, 10);
    }
    return used < 0 || live < 0 ? LONG_MIN : used - live;
}

/* Whether the unowned thread count comes back to want within WAIT_MS and stays
 * there for three samples: the kernel counts the two gauges apart, so one
 * snapshot can be off by a thread created or reaped between them.
 */
static bool unowned_threads_settle(long want, long *last)
{
    int hits = 0;

    for (int i = 0; i < WAIT_MS / 10 && hits < 3; i++) {
        hits = (*last = unowned_threads()) == want ? hits + 1 : 0;
        if (hits < 3)
            sleep_ms(10);
    }
    return hits == 3;
}

struct pin_case {
    int coid;
    pthread_t self;
    atomic_int stage, done;
    int send_rc, send_err;
    struct timespec back_at; /* when the send returned, once stage is 1 */
};

/* One send with an immediate REPLY timeout, so a receiver bounces it. It stays
 * until done is set unless done starts at -1, when it exits at once.
 */
static void *pin_sender(void *raw)
{
    struct pin_case *c = raw;
    uint64_t immediate = 0;
    char req = 'p', reply;

    (void) test_pin_mask(4);
    (void) __timer_timeout(CLOCK_MONOTONIC, RTMUX_TIMEOUT_REPLY, NULL,
                           &immediate, NULL);
    c->send_rc = msg_send(c->coid, &req, 1, &reply, 1);
    c->send_err = errno;
    (void) clock_gettime(CLOCK_MONOTONIC, &c->back_at);
    atomic_store(&c->stage, 1);
    while (atomic_load(&c->done) == 0)
        sleep_ms(1);
    return NULL;
}

/* A bounce that cannot pin its immediate-timeout sender takes nothing: the
 * receive fails with EAGAIN and the sender stays queued with its pin count
 * untouched. Once the count is back, the bounce pins it, ends its send and
 * gives the pin back. While the count is at its ceiling nothing may look at
 * the sender through a call that pins it, /proc thread status among them.
 */
static void imto_pin_saturated(const char *pid)
{
    static const char name[] = "IMTO bounce gives back the sender pin";
    static struct pin_case c;
    bool started = false, attempted = false, saturated = false;
    bool restored = false, queued = false, refused = false, idle = false;
    bool bounced = false, settled = false;
    int rc0 = 0, err0 = 0, rc1 = 0, err1 = 0;
    long before = LONG_MIN, after = LONG_MIN;
    int chid = -1;
    char tid[24], buf[1], detail[160];

    if (sysconf(_SC_NPROCESSORS_ONLN) < 3) {
        test_skip(name, "needs three harts");
        return;
    }
    c = (struct pin_case) {.coid = -1};
    if (!unowned_threads_settle(0, &before) || test_pin_mask(1) != 0 ||
        !test_chan_open(0, &chid, &c.coid)) {
        test_fail(name, "kstats, pin or channel setup failed");
        goto out;
    }
    started = pthread_create(&c.self, NULL, pin_sender, &c) == 0;
    if (!started || !test_thread_blocked(c.self, STATE_SEND))
        goto out;
    snprintf(tid, sizeof tid, "%u", (unsigned) c.self);
    attempted = true; /* a helper that failed may still have moved it */
    saturated = inject_run4("pin", pid, tid, "saturate") == 0;
    if (!saturated)
        goto out;
    test_receive_within(100000000ULL);
    rc0 = msg_receive(chid, buf, sizeof buf, NULL);
    err0 = errno;
    refused = rc0 == -1 && err0 == EAGAIN && atomic_load(&c.stage) == 0;
    /* The count must be exactly where it was set: no pin or unpin landed. */
    restored = inject_run4("pin", pid, tid, "restore") == 0;
    if (!restored)
        goto out;
    queued = test_thread_blocked(c.self, STATE_SEND);
    test_receive_within(100000000ULL);
    rc1 = msg_receive(chid, buf, sizeof buf, NULL);
    err1 = errno;
    /* The bounce ends the send, then the receive finds nothing and times out. */
    bounced = rc1 == -1 && err1 == ETIMEDOUT &&
              test_wait_flag(&c.stage, 1, WAIT_MS) && c.send_rc == -1 &&
              c.send_err == ETIMEDOUT;
    idle = inject_run4("pin", pid, tid, "idle") == 0;
out:
    if (attempted && !restored)
        restored = inject_run4("pin", pid, tid, "restore") == 0;
    snprintf(detail, sizeof detail,
             "saturated %d, first receive rc=%d errno=%d, restored %d, "
             "queued %d, second receive rc=%d errno=%d, bounced %d, idle %d",
             saturated, rc0, err0, restored, queued, rc1, err1, bounced, idle);
    printf("imto_pin_saturated: %s\n", detail);
    check(saturated && refused && restored && queued,
          "IMTO pin saturation refuses bounce", detail);
    check(bounced && idle, name, detail);
    /* A thread whose count is not back at 0 cannot be reaped: its reap spins
     * until the count is 0. Leave it blocked so the later cases still run and
     * report; this process's exit will then hang on that reap.
     */
    if (started &&
        (!attempted || idle || inject_run4("pin", pid, tid, "idle") == 0)) {
        atomic_store(&c.done, 1);
        (void) __connect_detach((uint64_t) c.coid);
        (void) channel_destroy(chid); /* ends a send that was never taken */
        (void) pthread_join(c.self, NULL);
        settled = unowned_threads_settle(before, &after);
        snprintf(detail, sizeof detail, "unowned threads %ld -> %ld", before,
                 after);
        check(settled, "IMTO bounced sender is reaped", detail);
    } else if (started) {
        test_fail("IMTO pin cleanup", "count not shown 0: sender left unreaped");
    } else {
        if (c.coid != -1)
            (void) __connect_detach((uint64_t) c.coid);
        if (chid != -1)
            (void) channel_destroy(chid);
    }
    (void) test_pin_mask(~0U);
}

/* The harts whose grace-period waits imto_sender_exits reports. */
#define RCU_WAIT_HARTS 8

struct exit_case {
    int chid;
    atomic_int go_held, go_other, done;
    int other_rc, other_err;
    struct timespec t0;
    atomic_long woke_ms, back_ms; /* the other receiver's, from t0; -1 unset */
};

static void *exit_held_receiver(void *raw)
{
    struct exit_case *c = raw;
    char req;

    (void) test_pin_mask(2);
    while (!atomic_load(&c->go_held))
        sleep_ms(1);
    (void) msg_receive(c->chid, &req, 1, NULL); /* ends with the channel */
    return NULL;
}

static void *exit_other_receiver(void *raw)
{
    struct exit_case *c = raw;
    char req;

    (void) test_pin_mask(8);
    while (!atomic_load(&c->go_other))
        sleep_ms(1);
    atomic_store(&c->woke_ms, ms_since(&c->t0));
    test_receive_within(100000000ULL);
    c->other_rc = msg_receive(c->chid, &req, 1, NULL);
    c->other_err = errno;
    atomic_store(&c->back_ms, ms_since(&c->t0));
    while (!atomic_load(&c->done))
        sleep_ms(1);
    return NULL;
}

/* Hold a bounce after it pins its immediate-timeout sender, end that send from
 * another receiver and let the sender thread start its exit while the hold
 * lasts (its reap may then wait for the held hart). The released bounce must
 * leave the exiting sender alone and give its pin back, so the thread's reap
 * finishes and its soul is freed. Every thread and the
 * inject helper start before the hold, and the helper takes the arm, waits
 * and releases.
 *
 * Returns true, judging nothing, if retry is allowed and an RCU-sched
 * grace-period wait on the held hart kept the fixture from running within the
 * hold.
 */
static bool imto_sender_exits_try(const char *pid,
                                  struct pin_case *s,
                                  bool retry)
{
    static const char name[] = "IMTO bounce frees a sender that exits";
    static struct exit_case c;
    struct inject_serve srv = {.pid = -1, .to = -1, .from = -1};
    pthread_t held, other;
    pthread_attr_t attr;
    bool serving = false, held_started = false, other_started = false;
    bool armed = false, entered = false, pinned = false, ended = false;
    bool gone = false, released = false, settled = false, hold_over;
    bool cleanup_released = false, late, missed, overran, spoiled;
    long before = LONG_MIN, after = LONG_MIN, gone_ms = -1, release_ms = -1;
    long ended_ms = -1;
    int coid = -1, release_rc = -9, wait_rc = -9;
    int rcu_waits[RCU_WAIT_HARTS]; /* -1 not read, -2 not reset */
    int waited_on = 0;
    long ncpu = sysconf(_SC_NPROCESSORS_ONLN);
    int harts = ncpu > RCU_WAIT_HARTS ? RCU_WAIT_HARTS : (int) ncpu;
    char waits[RCU_WAIT_HARTS * 5 + 8] = "";
    struct timespec held_at;
    char detail[360];

    if (ncpu < 4) {
        test_skip(name, "needs four harts");
        return false;
    }
    c = (struct exit_case) {.chid = -1, .woke_ms = -1, .back_ms = -1};
    *s = (struct pin_case) {.done = -1};
    /* Count, per hart, the grace-period waits that find the held hart from
     * here on: a hart spinning in one cannot run the thread pinned to it.
     * Before the settle below, so these helpers' exits are not counted.
     */
    for (int hart = 0; hart < harts; hart++)
        rcu_waits[hart] = inject_rcu_stall_waits(hart, true) < 0 ? -2 : -1;
    serving = inject_serve_start(&srv) == 0;
    if (!serving || !unowned_threads_settle(0, &before) ||
        test_pin_mask(1) != 0 ||
        !test_chan_open(0, &c.chid, &coid)) {
        test_fail(name, "helper, kstats, pin or channel setup failed");
        goto out;
    }
    s->coid = coid;
    held_started = pthread_create(&held, NULL, exit_held_receiver, &c) == 0;
    other_started = held_started &&
                    pthread_create(&other, NULL, exit_other_receiver, &c) == 0;
    if (!other_started || pthread_attr_init(&attr) != 0)
        goto out;
    if (pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED) != 0 ||
        pthread_create(&s->self, &attr, pin_sender, s) != 0) {
        (void) pthread_attr_destroy(&attr);
        goto out;
    }
    (void) pthread_attr_destroy(&attr);
    if (!test_thread_blocked(s->self, STATE_SEND))
        goto out;
    armed = true; /* a failed arm may still leave it set */
    if (inject_serve_cmd(&srv, "stall-imto-bounce %s %u %s", pid,
                         (unsigned) s->self, IMTO_HOLD_MS) != 0)
        goto out;
    atomic_store(&c.go_held, 1);
    entered = inject_serve_cmd(&srv, "site-wait imto-bounce") == 0;
    if (!entered)
        goto out;
    (void) clock_gettime(CLOCK_MONOTONIC, &held_at);
    /* The held bounce has the sender pinned: its count is not 0 (4). */
    pinned = inject_serve_cmd(&srv, "pin %s %u idle", pid,
                              (unsigned) s->self) == 4;
    /* When the other receiver woke and its receive came back, read when the
     * detail is written and set against the release time, tell on a send that
     * did not end a receiver that never ran during the hold (its hart was
     * taken) from one that ran and missed the sender.
     */
    c.t0 = held_at;
    atomic_store(&c.go_other, 1);
    ended = test_wait_flag(&s->stage, 1, WAIT_MS) && s->send_rc == -1 &&
            s->send_err == ETIMEDOUT;
    /* Release while the sender exits. No inject query runs before the
     * release: the sender's reap can sit under its process's vec_slock
     * waiting for the held hart, and the query takes that lock.
     */
    sleep_ms(50);
    release_rc = inject_serve_cmd(&srv, "site-release imto-bounce");
    release_ms = ms_since(&held_at);
    if (release_rc == 0)
        released = (wait_rc = inject_serve_cmd(
                        &srv, "site-wait imto-released")) == 0;
    /* Sample the gauge only once the sender has left its vector (3): before
     * that its soul is owned, so a pin kept back would not show yet.
     */
    for (int i = 0; released && !gone && i < WAIT_MS / 10; i++) {
        gone = inject_serve_cmd(&srv, "pin %s %u idle", pid,
                                (unsigned) s->self) == 3;
        if (!gone)
            sleep_ms(10);
    }
    gone_ms = ms_since(&held_at);
    if (gone)
        settled = unowned_threads_settle(before, &after);
out:
    /* Disarm also releases a hold that is taken; wait for it to end before
     * the receivers are woken and reaped.
     */
    if (serving && armed && inject_serve_cmd(&srv, "disarm-imto") != 0)
        test_fail("IMTO sender exit cleanup", "disarm failed");
    /* The arm can be taken after site-wait gave up and before the disarm. */
    if (serving && armed && !released &&
        inject_serve_cmd(&srv, "site-status imto-bounce") == 0)
        cleanup_released = inject_serve_cmd(&srv, "site-wait imto-released") == 0;
    /* Spawn the helpers only once no hart is held: after the release, or once
     * a hold that ran out must have ended (it ends by itself at its length).
     */
    hold_over = entered && (released || cleanup_released ||
                            ms_since(&held_at) > atol(IMTO_HOLD_MS) + 1000);
    for (int hart = 0; hold_over && hart < harts; hart++)
        if (rcu_waits[hart] != -2)
            rcu_waits[hart] = inject_rcu_stall_waits(hart, false);
    if (entered && atomic_load(&s->stage))
        ended_ms = (s->back_at.tv_sec - held_at.tv_sec) * 1000L +
                   (s->back_at.tv_nsec - held_at.tv_nsec) / 1000000L;
    for (int hart = 0; hart < harts; hart++) {
        if (rcu_waits[hart] > 0)
            waited_on += rcu_waits[hart];
        snprintf(waits + strlen(waits), sizeof waits - strlen(waits), "%s%d",
                 hart ? "/" : "", rcu_waits[hart]);
    }
    if (ncpu > RCU_WAIT_HARTS)
        strcat(waits, "/..."); /* the harts past RCU_WAIT_HARTS are not read */
    /* A hart in such a wait runs nothing else until the hold ends, so a
     * thread of the fixture pinned there misses its window. Only two misses
     * are retried, both with the pin seen and the send's timeout returned in
     * the end: a send that was late with every later step seen, and a release
     * that got through only once the hold had run out, which the kernel then
     * does not confirm. Anything else is judged.
     */
    late = atomic_load(&s->stage) && s->send_rc == -1 &&
           s->send_err == ETIMEDOUT;
    missed = !ended && released && gone && settled;
    /* held_at is later than the hold's start: allow a second for that. */
    overran =
        release_rc == 0 && !released && release_ms >= atol(IMTO_HOLD_MS) - 1000;
    spoiled = retry && entered && pinned && late && (missed || overran) &&
              waited_on > 0;
    snprintf(detail, sizeof detail,
             "held %d, pinned %d, send ended %d (returned %ld ms; other woke %ld "
             "ms, back %ld ms), released %d (rc %d/%d at %ld ms), left vector "
             "%d (%ld ms), unowned %ld -> %ld, rcu waits on the hold by hart "
             "%s",
             entered, pinned, ended, ended_ms, atomic_load(&c.woke_ms),
             atomic_load(&c.back_ms), released, release_rc, wait_rc,
             release_ms, gone, gone_ms, before, after, waits);
    printf("imto_sender_exits: %s%s\n", detail, spoiled ? ", retried" : "");
    if (!spoiled) {
        check(entered && pinned && ended && released && gone,
              "IMTO sender exit fixture", detail);
        if (gone)
            check(settled, name, detail);
    }
    atomic_store(&c.go_held, 1);
    atomic_store(&c.go_other, 1);
    atomic_store(&c.done, 1);
    if (other_started) {
        (void) pthread_join(other, NULL);
        printf("imto_sender_exits: other receive rc=%d errno=%d\n",
               c.other_rc, c.other_err);
    }
    if (coid != -1)
        (void) __connect_detach((uint64_t) coid);
    if (c.chid != -1)
        (void) channel_destroy(c.chid);
    if (held_started)
        (void) pthread_join(held, NULL);
    if (srv.to >= 0)
        inject_serve_stop(&srv);
    (void) test_pin_mask(~0U);
    return spoiled;
}

static void imto_sender_exits(const char *pid)
{
    /* One per try: a detached sender may still be reading its own. */
    static struct pin_case senders[RACE_ATTEMPTS];

    for (int i = 1; imto_sender_exits_try(pid, &senders[i - 1],
                                          i < RACE_ATTEMPTS);
         i++)
        ;
}

/* Receive one message on hart 1 into c->rc; c->id is the channel. */
static void *arm_receiver(void *raw)
{
    struct call *c = raw;
    char req;

    (void) test_pin_mask(2);
    c->rc = msg_receive(c->id, &req, 1, NULL);
    c->err = errno;
    atomic_store(&c->done, 1);
    return NULL;
}

static atomic_int reply_go; /* releases timeout_start_wake_race's reply */

/* The sender of timeout_start_wake_race: one untimed send whose rcvid the
 * replier reuses, then a send with a long REPLY timeout that blocks before any
 * receiver waits, then, once the held arm is over, a new timeout. It runs
 * alone on hart 2.
 */
struct arm_case {
    int coid;
    atomic_int stage, go;
    int send_rc, send_err, timeout_rc, timeout_err;
};

#define ARM_REPLY_TIMEOUT_NS 20000000000ULL /* never meant to fire */
#define ARM_REPLY_WINDOW_MS 2000 /* how long the held arm waits for the reply */

static void *arm_sender(void *raw)
{
    struct arm_case *c = raw;
    uint64_t ns = ARM_REPLY_TIMEOUT_NS;
    char req = 0, rep;

    (void) test_pin_mask(4);
    (void) msg_send(c->coid, &req, 1, &rep, 1);
    atomic_store(&c->stage, 1);
    (void) __timer_timeout(CLOCK_MONOTONIC, RTMUX_TIMEOUT_REPLY, NULL, &ns,
                           NULL);
    c->send_rc = msg_send(c->coid, &req, 1, &rep, 1);
    c->send_err = c->send_rc == -1 ? errno : 0;
    atomic_store(&c->stage, 2);
    /* Spin, not sleep: a nanosleep would arm this thread's own timeout and so
     * hide one the held arm leaves active.
     */
    while (!atomic_load(&c->go))
        ;
    /* A timeout timer left active by the ended wait stops the kernel here. */
    c->timeout_rc = __timer_timeout(CLOCK_MONOTONIC, RTMUX_TIMEOUT_REPLY, NULL,
                                    &ns, NULL);
    c->timeout_err = errno;
    (void) __timer_timeout(CLOCK_MONOTONIC, 0, NULL, NULL, NULL);
    atomic_store(&c->stage, 3);
    return NULL;
}

struct pending_case {
    int chid;
    atomic_int go_receive, received;
    int rc, err, code;
};

static void *pending_receiver(void *raw)
{
    struct pending_case *c = raw;
    struct _notification note = {0};

    (void) test_pin_mask(2);
    while (!atomic_load(&c->go_receive))
        sleep_ms(1);
    test_receive_within(WAIT_MS * 1000000ULL);
    c->rc = msg_receive(c->chid, &note, sizeof note, NULL);
    c->err = c->rc == -1 ? errno : 0;
    c->code = note.code;
    atomic_store(&c->received, 1);
    return NULL;
}

static void *pending_sender(void *raw)
{
    struct pin_case *c = raw;
    uint64_t immediate = 0;
    char req = 'p', reply;

    (void) test_pin_mask(4);
    while (!atomic_load(&c->done))
        sleep_ms(1);
    (void) __timer_timeout(CLOCK_MONOTONIC, RTMUX_TIMEOUT_REPLY, NULL,
                           &immediate, NULL);
    c->send_rc = msg_send(c->coid, &req, 1, &reply, 1);
    c->send_err = errno;
    atomic_store(&c->stage, 1);
    return NULL;
}

/* A receive can meet a sender with an immediate REPLY timeout that is on the
 * send queue but not yet blocked. It must wait for the send to be complete
 * before it ends that wait. Hold the send there until the receive is seen to
 * wait: the send fails with ETIMEDOUT, and the receive goes on to what comes
 * next.
 */
static void imto_pending_bounce(const char *pid)
{
    static const char name[] = "IMTO bounce waits for a queuing sender";
    static struct pending_case c;
    static struct pin_case s;
    struct inject_serve srv = {.pid = -1, .to = -1, .from = -1};
    pthread_t receiver, sender;
    bool have_receiver = false, have_sender = false, serving = false;
    bool entered = false, waited = false, sent = false, received = false;
    int coid = -1;
    char detail[160];

    if (sysconf(_SC_NPROCESSORS_ONLN) < 4) {
        test_skip(name, "needs four harts");
        return;
    }
    c = (struct pending_case) {.chid = -1, .rc = -2};
    s = (struct pin_case) {.send_rc = -2};
    if (test_pin_mask(1) != 0 || !test_chan_open(0, &c.chid, &coid)) {
        test_fail(name, "pin or channel setup failed");
        goto out;
    }
    s.coid = coid;
    serving = inject_serve_start(&srv) == 0;
    have_receiver =
        serving && pthread_create(&receiver, NULL, pending_receiver, &c) == 0;
    have_sender =
        have_receiver && pthread_create(&sender, NULL, pending_sender, &s) == 0;
    if (!have_sender || inject_serve_cmd(&srv, "stall-imto-pending %s %u 5000",
                                         pid, (unsigned) sender) != 0)
        goto out;
    atomic_store(&s.done, 1);
    entered = inject_serve_cmd(&srv, "site-wait imto-pending") == 0;
    if (!entered)
        goto out;
    atomic_store(&c.go_receive, 1);
    sent = test_wait_flag(&s.stage, 1, WAIT_MS);
    waited = inject_serve_cmd(&srv, "site-status imto-pending-seen") == 0;
    (void) msg_send_notification(coid, -1, _NOTIFICATION_CODE_MINAVAIL, 1);
    received = test_wait_flag(&c.received, 1, WAIT_MS);
out:
    if (serving) {
        (void) inject_serve_cmd(&srv, "stall-imto-pending 2147483647 1 1");
        (void) inject_serve_cmd(&srv, "site-release imto-pending");
    }
    atomic_store(&s.done, 1);
    atomic_store(&c.go_receive, 1);
    if (c.chid != -1) {
        if (coid != -1)
            (void) __connect_detach((uint64_t) coid);
        (void) channel_destroy(c.chid);
    }
    if (have_sender)
        (void) pthread_join(sender, NULL);
    if (have_receiver)
        (void) pthread_join(receiver, NULL);
    if (serving)
        inject_serve_stop(&srv);
    snprintf(detail, sizeof detail,
             "held %d, bounce waited %d, send ended %d rc %d errno %d, receive "
             "ended %d rc %d errno %d code %d",
             entered, waited, sent, s.send_rc, s.send_err, received, c.rc,
             c.err, c.code);
    printf("imto_pending_bounce: %s\n", detail);
    check(entered && waited && sent && s.send_rc == -1 &&
              s.send_err == ETIMEDOUT && received && c.rc == 0 &&
              c.code == _NOTIFICATION_CODE_MINAVAIL,
          name, detail);
    (void) test_pin_mask(~0U);
}

/* A receive that takes a sender queued before it arms the sender's REPLY
 * timeout. Hold that arm after it has seen the sender reply-blocked, and reply
 * to the sender from another hart meanwhile. The reply ends the wait the arm
 * was for: once both are done no timer of the sender may be left running, so
 * its next __timer_timeout() must find the old timer stopped.
 */
static void timeout_start_wake_race(const char *pid)
{
    static const char name[] = "timeout_start_wake_race";
    static struct arm_case c;
    static struct call receiver, replier;
    struct stall_watch watch = {.pid = -1}, mark = {.pid = -1};
    pthread_t ts, tr, tp;
    bool have_ts = false, have_tr = false, have_tp = false, armed = false;
    bool early = false;
    int chid = -1, rcvid;
    char buf[1], tid[24], detail[128];
    struct timespec start, now;

    if (sysconf(_SC_NPROCESSORS_ONLN) < 4) {
        test_skip(name, "needs four harts");
        return;
    }
    c = (struct arm_case) {.coid = -1};
    receiver = (struct call) {0};
    replier = (struct call) {.pin_mask = 8, .go = &reply_go};
    atomic_store(&reply_go, 0);
    if (test_pin_mask(1) != 0 || !test_chan_open(0, &chid, &c.coid)) {
        test_fail(name, "pin or channel setup failed");
        goto out;
    }
    if (pthread_create(&ts, NULL, arm_sender, &c) != 0) {
        test_fail(name, "sender thread");
        goto out;
    }
    have_ts = true;
    test_receive_within((uint64_t) WAIT_MS * 1000000ULL);
    rcvid = msg_receive(chid, buf, sizeof buf, NULL);
    if (rcvid <= 0 || msg_reply(rcvid, 0, buf, 1) == -1 ||
        !test_wait_flag(&c.stage, 1, WAIT_MS) ||
        !test_thread_blocked(ts, STATE_SEND)) {
        test_fail(name, "first exchange or second send failed");
        goto out;
    }
    snprintf(tid, sizeof tid, "%u", (unsigned) ts);
    /* A spawn while the arm is held can wait for the held hart: start every
     * helper process and thread first. A 1 ms hold at the reply's client
     * lookup marks the reply as reached, just before it takes the channel
     * lock.
     */
    replier.id = rcvid; /* the same sender on the same connection */
    if (pthread_create(&tp, NULL, replier_main, &replier) != 0) {
        test_fail(name, "replier thread");
        goto out;
    }
    have_tp = true;
    armed = true; /* a failed watch can follow a successful arm */
    if (inject_run4("stall-timeout-start", pid, tid, IMTO_HOLD_MS) != 0 ||
        inject_run("stall-reply-claim", pid, "1") != 0 ||
        stall_watch_start(&watch, "timeout-start") != 0 ||
        stall_watch_start(&mark, "reply-claim") != 0) {
        test_fail(name, "arm or watch failed");
        goto out;
    }
    receiver.id = chid;
    (void) clock_gettime(CLOCK_MONOTONIC, &start); /* no later than the hold */
    if (pthread_create(&tr, NULL, arm_receiver, &receiver) != 0) {
        test_fail(name, "receiver thread");
        goto out;
    }
    have_tr = true;
    if (!stall_watch_entered(&watch)) {
        test_fail(name, "the receive never armed the sender's timeout");
        goto out;
    }
    atomic_store(&reply_go, 1);
    if (!stall_watch_entered(&mark)) {
        test_fail(name, "the reply never reached its client lookup");
        goto out;
    }
    /* Give the reply time to end the wait while the arm is held. */
    early = test_wait_flag(&replier.done, 1, ARM_REPLY_WINDOW_MS);
    (void) clock_gettime(CLOCK_MONOTONIC, &now);
    stall_watch_release(&watch);
    if ((now.tv_sec - start.tv_sec) * 1000L +
            (now.tv_nsec - start.tv_nsec) / 1000000L >=
        9000) {
        test_fail(name, "the held arm may have ended before the reply");
        goto out;
    }
    if (!wait_done(&receiver) || !wait_done(&replier) ||
        !test_wait_flag(&c.stage, 2, WAIT_MS)) {
        test_fail(name, "receive, reply or send did not return");
        goto out;
    }
    atomic_store(&c.go, 1);
    if (!test_wait_flag(&c.stage, 3, WAIT_MS)) {
        test_fail(name, "the sender's next timeout did not return");
        goto out;
    }
    printf("  INFO  %s reply %s the held arm\n", name,
           early ? "returned during" : "waited for");
    snprintf(detail, sizeof detail,
             "receive %d/%d reply %d/%d send %d/%d timeout %d/%d",
             receiver.rc, receiver.err, replier.rc, replier.err, c.send_rc,
             c.send_err, c.timeout_rc, c.timeout_err);
    check(receiver.rc == rcvid && replier.rc == 0 && c.send_rc == 0 &&
              c.timeout_rc != -1,
          name, detail);
out:
    atomic_store(&c.go, 1);
    atomic_store(&reply_go, 1);
    stall_watch_finish(&watch);
    stall_watch_finish(&mark);
    if (chid != -1)
        (void) channel_destroy(chid);
    if (have_tp && wait_done(&replier)) {
        (void) pthread_join(tp, NULL);
        have_tp = false;
    }
    if (have_tr && wait_done(&receiver)) {
        (void) pthread_join(tr, NULL);
        have_tr = false;
    }
    if (have_ts && test_wait_flag(&c.stage, 3, WAIT_MS)) {
        (void) pthread_join(ts, NULL);
        have_ts = false;
    }
    if (have_ts || have_tr || have_tp)
        test_fail(name, "cleanup left a thread running");
    else {
        if (armed) {
            (void) inject_run4("stall-timeout-start", "2147483647", "0", "1");
            (void) inject_run("stall-reply-claim", "2147483647", "1");
        }
    }
    if (c.coid != -1)
        (void) __connect_detach((uint64_t) c.coid);
    (void) test_pin_mask(~0U);
}

#define DEFERRED_TRIES 1000
#define DEFERRED_ATTEMPTS (DEFERRED_TRIES + 100)

struct deferred_case {
    int chid;
    atomic_int round; /* main: the round the receiver may start */
    atomic_int first; /* receiver: the round whose first receive returned */
    atomic_int done;  /* receiver: the round whose second receive returned */
    atomic_int stop;
    int first_rc, first_code;
    int second_rc, second_err, second_code;
};

static unsigned long timebase(void)
{
    unsigned long t;

#ifdef __aarch64__
    __asm__ volatile("mrs %0, cntvct_el0" : "=r"(t));
#else
    __asm__ volatile("rdtime %0" : "=r"(t));
#endif
    return t;
}

/* The receiver, which blocks on hart 1 and may run on hart 2 once woken. It
 * arms a receive timeout whose deadline passes before it enters the receive, so
 * the receive captures the fire while it blocks and delivers it once it is
 * published. The second receive has no timeout.
 */
static void *deferred_receiver(void *raw)
{
    struct deferred_case *c = raw;
    struct _notification note;

    for (int i = 1;; i++) {
        uint64_t deadline;
        unsigned long t0;

        while (atomic_load(&c->round) < i && !atomic_load(&c->stop))
            sleep_ms(1);
        if (atomic_load(&c->stop))
            break;
        (void) test_pin_mask(2);
        (void) test_pin_mask(6);
        deadline = test_mono_ns() + 1000000ULL;
        t0 = timebase();
        (void) __timer_timeout(CLOCK_MONOTONIC,
                               RTMUX_TIMEOUT_RECEIVE | TIMER_ABSTIME, NULL,
                               &deadline, NULL);

        /* Past the deadline with no kernel call: 2 ms of the 10 MHz timebase of
         * QEMU virt.
         */
        while (timebase() - t0 < 20000UL)
            ;
        note.code = 0;
        c->first_rc =
            msg_receive_notification(c->chid, &note, sizeof note, NULL);
        c->first_code = note.code;
        atomic_store(&c->first, i);
        if (c->first_rc == 0) {
            note.code = 0;
            c->second_rc =
                msg_receive_notification(c->chid, &note, sizeof note, NULL);
            c->second_err = c->second_rc == -1 ? errno : 0;
            c->second_code = note.code;
        }
        atomic_store(&c->done, i);
    }
    return NULL;
}

/* Keeps hart 1 busy below the receiver's priority, so that the hart that blocks
 * the receiver is not idle while it is held and the wake goes to hart 2.
 */
static void *deferred_spinner(void *raw)
{
    struct deferred_case *c = raw;

    (void) test_pin_mask(2);
    while (!atomic_load(&c->stop))
        ;
    return NULL;
}

/* A past-deadline timeout is captured while its wait is set up and delivered
 * afterwards. Hold that delivery once it has found the timeout still armed, end
 * the wait with a notification from another hart, and let the receiver block in
 * a new receive. The late fire names the ended wait: the new receive must get
 * the next notification, not ETIMEDOUT.
 */
static void timeout_deferred_rewait(const char *pid)
{
    static const char name[] = "deferred timeout leaves a later receive alone";
    static struct deferred_case c;
    struct inject_serve srv = {.pid = -1, .to = -1, .from = -1};
    pthread_t receiver, spinner;
    bool have_receiver = false, have_spinner = false, serving = false;
    int coid = -1, tries = 0, valid = 0, misbound = 0, broken = 0;
    char tid[24], detail[200];
    struct sched_param sp;
    int policy;

    if (sysconf(_SC_NPROCESSORS_ONLN) < 4) {
        test_skip(name, "needs four harts");
        return;
    }
    c = (struct deferred_case) {.chid = -1};
    if (test_pin_mask(1) != 0 || !test_chan_open(0, &c.chid, &coid)) {
        test_fail(name, "pin or channel setup failed");
        goto out;
    }
    serving = inject_serve_start(&srv) == 0;
    if (!serving || pthread_getschedparam(pthread_self(), &policy, &sp) != 0)
        goto out;
    have_spinner = pthread_create(&spinner, NULL, deferred_spinner, &c) == 0;
    have_receiver =
        have_spinner &&
        test_start_thread(&receiver, SCHED_FIFO, sp.sched_priority + 1,
                          deferred_receiver, &c) == 0;
    if (!have_receiver)
        goto out;
    snprintf(tid, sizeof tid, "%u", (unsigned) receiver);
    while (valid < DEFERRED_TRIES && tries < DEFERRED_ATTEMPTS) {
        bool held, past = false;

        tries++;
        if (inject_serve_cmd(&srv, "stall-deferred-fire %s %s 2000", pid,
                             tid) != 0)
            break;
        atomic_store(&c.round, tries);
        held = inject_serve_cmd(&srv, "site-wait deferred-fire") == 0;
        if (!held)
            (void) inject_serve_cmd(&srv, "stall-deferred-fire 2147483647 1 1");
        /* Ends the held wait, or the receive of an attempt that missed. */
        (void) msg_send_notification(coid, -1, _NOTIFICATION_CODE_MINAVAIL, 1);
        if (!test_wait_flag(&c.first, tries, WAIT_MS)) {
            broken++;
            break;
        }
        if (c.first_rc != 0) {
            /* The fire ended the first receive: nothing was held. The
             * notification is still queued.
             */
            struct _notification note;

            if (!test_wait_flag(&c.done, tries, WAIT_MS) ||
                msg_receive_notification(c.chid, &note, sizeof note, NULL) !=
                    0) {
                broken++;
                break;
            }
            continue;
        }
        if (held)
            past = inject_serve_cmd(&srv, "deferred-fire-returned") == 0 &&
                   inject_serve_cmd(&srv, "site-wait deferred-fire-past") == 0;
        (void) msg_send_notification(coid, -1, _NOTIFICATION_CODE_MINAVAIL + 1,
                                     2);
        if (!test_wait_flag(&c.done, tries, WAIT_MS)) {
            broken++;
            break;
        }
        if (c.second_rc != 0 ||
            c.second_code != _NOTIFICATION_CODE_MINAVAIL + 1) {
            misbound++;
            break;
        }
        if (past)
            valid++;
    }
out:
    atomic_store(&c.stop, 1);
    if (serving) {
        (void) inject_serve_cmd(&srv, "stall-deferred-fire 2147483647 1 1");
        (void) inject_serve_cmd(&srv, "site-release deferred-fire");
    }
    if (c.chid != -1) {
        if (coid != -1)
            (void) __connect_detach((uint64_t) coid);
        (void) channel_destroy(c.chid);
    }
    if (have_receiver)
        (void) pthread_join(receiver, NULL);
    if (have_spinner)
        (void) pthread_join(spinner, NULL);
    if (serving)
        inject_serve_stop(&srv);
    snprintf(
        detail, sizeof detail,
        "%d attempts, %d held past the wait, %d mis-bound, %d broken; last "
        "receives %d (code %d), %d (errno %d, code %d)",
        tries, valid, misbound, broken, c.first_rc, c.first_code, c.second_rc,
        c.second_err, c.second_code);
    printf("timeout_deferred_rewait: %s\n", detail);
    check(valid == DEFERRED_TRIES && !misbound && !broken, name, detail);
    (void) test_pin_mask(~0U);
}

struct recheck_case {
    pthread_mutex_t first; /* the first wait, held by the waker */
    sem_t second;          /* the second wait */
    pthread_t target;
    atomic_int locked, unlock, spinning, ready, go, woken, fire, ended;
    atomic_int leave;     /* the target may return after its second wait */
    atomic_int cancelled; /* the second cancel has returned */
    int second_rc;
};

/* The second wait is over, by its return or by a cancel. */
static void recheck_ended(void *raw)
{
    atomic_store(&((struct recheck_case *) raw)->ended, 1);
}

/* The target, on hart 1 until it blocks. It takes the first cancel while
 * it runs, so only the hart that blocks it on the mutex can see that cancel.
 * It may then also run on hart 0, where the waker readies it: the held hart
 * cannot run it. Once woken it forgets the first cancel, whose word its next
 * kernel call clears, and waits on the semaphore with cancellation enabled.
 * If that wait returns, it spins until told to leave: no cancellation point,
 * so only a cancel word posted for it can still cancel it.
 */
static void *recheck_target(void *raw)
{
    struct recheck_case *c = raw;

    (void) test_pin_mask(2);
    atomic_store(&c->ready, 1);
    while (!atomic_load(&c->go))
        ; /* no kernel call, so no cancellation point */
    (void) test_pin_mask(3);
    (void) pthread_mutex_lock(&c->first);
    __atomic_fetch_and(&__tls()->__flags, ~(unsigned) PTHREAD_CANCEL_PENDING,
                       __ATOMIC_ACQ_REL);
    (void) pthread_mutex_unlock(&c->first);
    atomic_store(&c->woken, 1);
    pthread_cleanup_push(recheck_ended, c);
    c->second_rc = sem_wait(&c->second);
    pthread_cleanup_pop(1);
    while (!atomic_load(&c->leave))
        ;
    return NULL;
}

/* Holds the mutex on hart 0 until told to end the first wait, then stays
 * until the holds are over. It spins meanwhile: an idle hart 0 could take the
 * target from hart 1 before it blocks, and the hold would then stall the
 * waker's only hart.
 */
static void *recheck_waker(void *raw)
{
    struct recheck_case *c = raw;
    bool locked;

    (void) test_pin_mask(1);
    locked = pthread_mutex_lock(&c->first) == 0;
    atomic_store(&c->locked, locked ? 1 : -1);
    while (!atomic_load(&c->unlock))
        ;
    if (locked)
        (void) pthread_mutex_unlock(&c->first);
    while (atomic_load(&c->unlock) < 2)
        sleep_ms(1); /* exit only after the holds */
    return NULL;
}

/* Keeps hart 1 busy, so the hart that blocks the target goes on to run this
 * thread and holds the recheck with interrupts enabled. An idle hart holds it
 * with interrupts disabled, and the clock stops meanwhile.
 */
static void *recheck_spinner(void *raw)
{
    struct recheck_case *c = raw;

    (void) test_pin_mask(2);
    atomic_store(&c->spinning, 1);
    while (atomic_load(&c->unlock) < 2)
        ;
    return NULL;
}

/* The second canceller, on hart 3. */
static void *recheck_canceller(void *raw)
{
    struct recheck_case *c = raw;

    (void) test_pin_mask(8);
    while (!atomic_load(&c->fire))
        sleep_ms(1);
    if (atomic_load(&c->fire) > 0)
        (void) pthread_cancel(c->target);
    atomic_store(&c->cancelled, 1);
    return NULL;
}

/* Milliseconds from go to now, or -1 if go has not happened. */
static long recheck_ms(const struct timespec *go_at)
{
    return go_at->tv_sec || go_at->tv_nsec ? ms_since(go_at) : -1;
}

#define RECHECK_HARTS 4 /* the harts the block recheck cases run on */

/* Hart's count of grace-period waits on a held hart, read through the serve
 * helper, which prints it on a line of its own before the command's status; -1
 * if it cannot be read.
 */
static int serve_rcu_waits(struct inject_serve *k, int hart, bool reset)
{
    char line[80];
    int n = -1;

    snprintf(line, sizeof line, "rcu-stall-waits %d%s\n", hart,
             reset ? " reset" : "");
    inject_serve_send(k, line);
    if (inject_serve_line(k, line, sizeof line) &&
        !strncmp(line, "rcu-stall-waits=", 16)) {
        n = atoi(line + 16);
        (void) inject_serve_line(k, line, sizeof line);
    }
    return n;
}

/* Hold the block recheck of a thread that blocked on a mutex with a cancel
 * posted. Meanwhile the mutex is released, the thread waits on a semaphore, and
 * a second cancel is held after it has posted its word and read that wait. The
 * released recheck then finds a cancel posted and a cancellable wait, but not
 * the wait it saw: the thread must stay in it. Then either the held cancel ends
 * that wait, and the thread, resumed on another hart, exits canceled; or (lost)
 * a post ends it first, and neither cancel, both of which lost their wait, may
 * cancel the thread as it returns or runs on. Every thread and the inject
 * helper start before the first hold, and the helper takes all arms, queries
 * and releases: a thread or process created or reaped while a hart is held
 * waits for it.
 *
 * Returns true, judging nothing, if retry is allowed and an RCU-sched
 * grace-period wait on a held hart kept the fixture from running within its
 * holds.
 */
static bool block_recheck_try(const char *pid, bool lost, bool retry)
{
    static struct recheck_case c;
    struct inject_serve srv = {.pid = -1, .to = -1, .from = -1};
    pthread_t waker, spinner, canceller;
    bool target_started = false, waker_started = false, spinner_started = false;
    bool canceller_started = false, serving = false;
    bool recheck_armed = false, cancel_armed = false;
    bool entered = false, rewaited = false, cancel_entered = false;
    bool released = false, ready = false, timely = false, blocked = false;
    bool posted = false, cancel_returned = false, spoiled = false;
    bool early = false; /* the second wait ended with the later cancel held */
    bool counting = false;
    int rcu_waits[RECHECK_HARTS], waited_on = 0;
    long before, go_ms = -1, fire_ms = -1, end_ms = -1;
    /* Milliseconds after go: the recheck hold, the wake into the second
     * wait, the fire, the cancel hold, the recheck release and its end seen,
     * and the end of the second wait.
     */
    long t_held = -1, t_woken = -1, t_fire = -1, t_cancel = -1;
    long t_release = -1, t_released = -1, t_ended = -1;
    void *target_rc = NULL;
    const char *fixture = lost ? "block recheck lost-claim fixture"
                               : "block recheck race fixture";
    const char *intact = lost ? "stale block recheck leaves the new wait "
                                "intact (lost claim)"
                              : "stale block recheck leaves the new wait intact";
    char detail[160], waits[64] = "";
    struct timespec go_at = {0}, fire_at, release_at;

    if (sysconf(_SC_NPROCESSORS_ONLN) < 4) {
        test_skip(intact, "needs four harts");
        return false;
    }
    c = (struct recheck_case) {.second_rc = -2, .leave = !lost};
    for (int h = 0; h < RECHECK_HARTS; h++)
        rcu_waits[h] = -1; /* not read */
    if (test_pin_mask(4) != 0 || pthread_mutex_init(&c.first, NULL) != 0) {
        test_fail(fixture, "pin or mutex failed");
        (void) test_pin_mask(~0U);
        return false;
    }
    if (sem_init(&c.second, 0, 0) != 0) {
        test_fail(fixture, "sem_init failed");
        (void) pthread_mutex_destroy(&c.first);
        (void) test_pin_mask(~0U);
        return false;
    }
    /* Let earlier cases' threads be reaped: a reap waits for a grace period. */
    (void) unowned_threads_settle(0, &before);
    serving = inject_serve_start(&srv) == 0;
    if (!serving)
        goto out;
    waker_started = pthread_create(&waker, NULL, recheck_waker, &c) == 0;
    if (!waker_started || !test_wait_flag(&c.locked, 1, WAIT_MS))
        goto out;
    spinner_started = pthread_create(&spinner, NULL, recheck_spinner, &c) == 0;
    if (!spinner_started || !test_wait_flag(&c.spinning, 1, WAIT_MS))
        goto out;
    target_started = pthread_create(&c.target, NULL, recheck_target, &c) == 0;
    canceller_started =
        target_started &&
        pthread_create(&canceller, NULL, recheck_canceller, &c) == 0;
    if (!canceller_started || !test_wait_flag(&c.ready, 1, WAIT_MS))
        goto out;
    counting = true;
    for (int h = 0; h < RECHECK_HARTS; h++)
        counting = serve_rcu_waits(&srv, h, true) >= 0 && counting;
    /* The target runs, so this cancel only posts its word for the hart that
     * blocks the target.
     */
    if (pthread_cancel(c.target) != 0)
        goto out;
    cancel_armed = true; /* a failed arm may still leave it set */
    if (inject_serve_cmd(&srv, "stall-cancel %s 10000", pid) != 0)
        goto out;
    recheck_armed = true;
    if (inject_serve_cmd(&srv, "stall-block-recheck %s %u 10000", pid,
                         (unsigned) c.target) != 0)
        goto out;
    (void) clock_gettime(CLOCK_MONOTONIC, &go_at);
    atomic_store(&c.go, 1);
    entered = inject_serve_cmd(&srv, "site-wait block-recheck") == 0;
    t_held = recheck_ms(&go_at);
    if (!entered)
        goto out;
    atomic_store(&c.unlock, 1);
    rewaited = test_wait_flag(&c.woken, 1, WAIT_MS) &&
               test_thread_blocked(c.target, STATE_SEM);
    t_woken = recheck_ms(&go_at);
    if (!rewaited)
        goto out;
    (void) clock_gettime(CLOCK_MONOTONIC, &fire_at);
    t_fire = recheck_ms(&go_at);
    atomic_store(&c.fire, 1);
    cancel_entered = inject_serve_cmd(&srv, "site-wait cancel") == 0;
    t_cancel = recheck_ms(&go_at);
    /* Each hold ends on its own 10 s after it is taken, which is after go and
     * fire respectively.
     */
    go_ms = t_cancel;
    ready = cancel_entered && go_ms < 8000;
    if (ready && inject_serve_cmd(&srv, "site-release block-recheck") == 0) {
        /* Watch the wait first, in memory: the helper's replies can stall
         * behind the reap of a target that a stale recheck canceled.
         */
        (void) clock_gettime(CLOCK_MONOTONIC, &release_at);
        t_release = recheck_ms(&go_at);
        if (test_wait_flag(&c.ended, 1, 500)) {
            end_ms = ms_since(&release_at);
            t_ended = recheck_ms(&go_at);
            early = ms_since(&fire_at) < 9000;
        }
        released = inject_serve_cmd(&srv, "site-wait recheck-released") == 0;
        t_released = recheck_ms(&go_at);
    }
    if (released) {
        blocked = !atomic_load(&c.ended);
        fire_ms = ms_since(&fire_at);
        timely = fire_ms < 9000; /* the cancel hold has not ended on its own */
    }
    if (lost && released && timely && blocked) {
        /* End the second wait before the held cancel can, then let that
         * cancel go while the target runs on in user mode.
         */
        /* A post the hold outlasted: one late enough for the hold to have
         * expired lets the cancel win, and tests nothing.
         */
        posted = sem_post(&c.second) == 0 && ms_since(&fire_at) < 9000;
        posted = test_wait_flag(&c.ended, 1, WAIT_MS) && posted;
        t_ended = recheck_ms(&go_at);
    }
out:
    if (serving) {
        /* A hold that was never taken keeps its arm: point it elsewhere before
         * the releases, as an arm clears the release of a hold claimed
         * meanwhile.
         */
        if (recheck_armed && !entered)
            (void) inject_serve_cmd(&srv, "stall-block-recheck 2147483647 1 1");
        if (cancel_armed && !cancel_entered)
            (void) inject_serve_cmd(&srv, "stall-cancel 2147483647 1");
        (void) inject_serve_cmd(&srv, "site-release block-recheck");
        (void) inject_serve_cmd(&srv, "site-release cancel");
        /* Grace-period waits on a held hart, by the waiting hart. */
        for (int h = 0; counting && h < RECHECK_HARTS; h++)
            rcu_waits[h] = serve_rcu_waits(&srv, h, false);
    }
    for (int h = 0; h < RECHECK_HARTS; h++) {
        if (rcu_waits[h] > 0) /* -1: not read */
            waited_on += rcu_waits[h];
        snprintf(waits + strlen(waits), sizeof waits - strlen(waits), "%s%d",
                 h ? "/" : "", rcu_waits[h]);
    }

    /* A hart in such a wait runs nothing else until the hold ends. One that
     * leaves the timely window never open says nothing about the recheck,
     * unless the wait was already seen to end early.
     */
    spoiled =
        retry && counting && !early && !(released && timely) && waited_on > 0;
    printf(
        "block_recheck_rewait%s: ms after go: recheck held %ld, woken %ld, "
        "fire %ld, cancel held %ld, release %ld, wait ended %ld, released "
        "%ld; rcu waits on a hold by hart %s%s\n",
        lost ? " (lost)" : "", t_held, t_woken, t_fire, t_cancel, t_release,
        t_ended, t_released, waits, spoiled ? ", retried" : "");
    snprintf(detail, sizeof detail,
             "held %d, rewaited %d, cancel held %d after %ld ms, released %d, "
             "%ld ms after fire, posted %d",
             entered, rewaited, cancel_entered, go_ms, released, fire_ms,
             posted);
    /* The lost variant's assertion needs the post that ends the wait (a wait
     * that ended before it fails the intact check below).
     */
    if (!spoiled)
        check(entered && rewaited && released && timely &&
                  (posted || !lost || !blocked),
              fixture, detail);
    if (released && timely) {
        snprintf(detail, sizeof detail,
                 "second wait %s (%ld ms after release), %ld ms after go, "
                 "%ld ms after fire",
                 blocked ? "held" : "ended before the later cancel", end_ms,
                 go_ms, fire_ms);
        printf("block_recheck_rewait: %s\n", detail);
        check(blocked, intact, detail);
    }
    if (lost && posted) {
        /* The held cancel has returned; give its IPI time to land. */
        cancel_returned = test_wait_flag(&c.cancelled, 1, WAIT_MS);
        sleep_ms(100);
    }
    atomic_store(&c.leave, 1);
    atomic_store(&c.go, 1);
    atomic_store(&c.unlock, 2);
    if (canceller_started) {
        if (!atomic_load(&c.fire))
            atomic_store(&c.fire, -1);
        (void) pthread_join(canceller, NULL);
    }
    if (target_started) {
        if (!cancel_entered) {
            (void) test_wait_flag(&c.woken, 1, WAIT_MS);
            (void) sem_post(&c.second);
        }
        (void) pthread_join(c.target, &target_rc);
    }
    if (spinner_started)
        (void) pthread_join(spinner, NULL);
    if (waker_started)
        (void) pthread_join(waker, NULL);
    if (spoiled) {
        /* Nothing of this attempt is judged. */
    } else if (lost && posted) {
        snprintf(detail, sizeof detail,
                 "second wait returned %d, target %s, cancel returned %d",
                 c.second_rc,
                 target_rc == PTHREAD_CANCELED ? "canceled" : "returned",
                 cancel_returned);
        check(cancel_returned && c.second_rc == 0 &&
                  target_rc != PTHREAD_CANCELED,
              "lost cancel claims post no cancel", detail);
    } else if (released && !lost)
        check(target_rc == PTHREAD_CANCELED && c.second_rc == -2,
              "later cancel ends the new wait",
              "the target did not exit canceled from its second wait");
    if (srv.to >= 0)
        inject_serve_stop(&srv);
    (void) sem_destroy(&c.second);
    (void) pthread_mutex_destroy(&c.first);
    (void) test_pin_mask(~0U);
    return spoiled;
}

static void block_recheck_rewait(const char *pid, bool lost)
{
    for (int i = 1; block_recheck_try(pid, lost, i < RACE_ATTEMPTS); i++)
        ;
}

struct release_case {
    pthread_mutex_t lock; /* the first wait, held by the waker */
    pthread_t target;
    int coid;
    atomic_int locked, unlock, spinning, ready, go, sent;
    int send_rc;
    _Atomic uint64_t unlocked_ns, woke_ns; /* when the waker let go, the target got it */
};

/* The target, on hart 1 until it blocks on the mutex. Woken by the waker on
 * hart 0, it runs there while hart 1 is held in the block, and sends on a
 * channel nobody receives on yet: it is a queued sender before the held hart
 * leaves its block of the mutex wait.
 */
static void *release_target(void *raw)
{
    struct release_case *c = raw;
    char req = 'b', rep = 0;

    (void) test_pin_mask(2);
    atomic_store(&c->ready, 1);
    while (!atomic_load(&c->go))
        ;
    (void) test_pin_mask(3);
    (void) pthread_mutex_lock(&c->lock);
    atomic_store(&c->woke_ns, test_mono_ns());
    (void) pthread_mutex_unlock(&c->lock);
    /* Bounded, so a fixture that never receives it cannot hang the join. */
    (void) __timer_timeout(CLOCK_MONOTONIC,
                           RTMUX_TIMEOUT_SEND | RTMUX_TIMEOUT_REPLY, NULL,
                           &(uint64_t) {10000000000ULL}, NULL);
    c->send_rc = msg_send(c->coid, &req, 1, &rep, 1);
    atomic_store(&c->sent, 1);
    return NULL;
}

/* Holds the mutex on hart 0 until told to end the target's wait, then sleeps
 * in steps so the woken target has hart 0 to itself.
 */
static void *release_waker(void *raw)
{
    struct release_case *c = raw;
    bool locked;

    (void) test_pin_mask(1);
    locked = pthread_mutex_lock(&c->lock) == 0;
    atomic_store(&c->locked, locked ? 1 : -1);
    while (!atomic_load(&c->unlock))
        ;
    if (locked)
        (void) pthread_mutex_unlock(&c->lock);
    atomic_store(&c->unlocked_ns, test_mono_ns());
    while (atomic_load(&c->unlock) < 2)
        sleep_ms(1);
    return NULL;
}

/* Keeps hart 1 busy, so the block of the target there switches to this thread
 * (the path that is held) and not to the idle loop.
 */
static void *release_spinner(void *raw)
{
    struct release_case *c = raw;

    (void) test_pin_mask(2);
    atomic_store(&c->spinning, 1);
    while (atomic_load(&c->unlock) < 2)
        ;
    return NULL;
}

/* Hold the hart that blocks a thread on a mutex once it has let the mutex's
 * chain lock go and before it is done with the block. Meanwhile the mutex is
 * released on another hart, and the thread wakes there and blocks as a sender
 * on a channel with no receiver. Once the held hart is done, the sender must
 * still be blocked on its connection: a queued sender with no connection is
 * one that no receive can take and no unblock can end. The inject helper is
 * started first and takes every arm and query.
 */
static void block_release_rewait(const char *pid)
{
    static struct release_case c;
    struct inject_serve srv = {.pid = -1, .to = -1, .from = -1};
    pthread_t waker, spinner;
    bool target_started = false, waker_started = false, spinner_started = false;
    bool serving = false, armed = false, entered = false, answered = false;
    int chid = -1, seen = -1, rcvid = -1;
    uint64_t go_ns = 0, unlocked, woke;
    char detail[192], buf = 0, rep = 'k';
    struct timespec at;

    if (sysconf(_SC_NPROCESSORS_ONLN) < 4) {
        test_skip("block release leaves the next send blocked",
                  "needs four harts");
        return;
    }
    c = (struct release_case) {.coid = -1, .send_rc = -2};
    if (test_pin_mask(4) != 0 || pthread_mutex_init(&c.lock, NULL) != 0) {
        test_fail("block release race fixture", "pin or mutex failed");
        (void) test_pin_mask(~0U);
        return;
    }
    if (!test_chan_open(0, &chid, &c.coid))
        goto out;
    serving = inject_serve_start(&srv) == 0;
    if (!serving)
        goto out;
    waker_started = pthread_create(&waker, NULL, release_waker, &c) == 0;
    if (!waker_started || !test_wait_flag(&c.locked, 1, WAIT_MS))
        goto out;
    spinner_started = pthread_create(&spinner, NULL, release_spinner, &c) == 0;
    if (!spinner_started || !test_wait_flag(&c.spinning, 1, WAIT_MS))
        goto out;
    target_started =
        pthread_create(&c.target, NULL, release_target, &c) == 0;
    if (!target_started || !test_wait_flag(&c.ready, 1, WAIT_MS))
        goto out;
    armed = true;
    if (inject_serve_cmd(&srv, "stall-block-release %s %u 5000", pid,
                         (unsigned) c.target) != 0)
        goto out;
    atomic_store(&c.go, 1);
    entered = inject_serve_cmd(&srv, "site-wait block-release") == 0;
    if (!entered)
        goto out;
    go_ns = test_mono_ns();
    atomic_store(&c.unlock, 1);

    /* The hold ends by itself once the target is queued; then ask what the
     * held block left it as, and put back a connection it lost, so the send
     * can be received below.
     */
    (void) clock_gettime(CLOCK_MONOTONIC, &at);
    do {
        seen = inject_serve_cmd(&srv, "block-release-sender %s %u repair", pid,
                                (unsigned) c.target);
        if (seen != 0)
            break;
        sleep_ms(1);
    } while (ms_since(&at) < 8000);
out:
    if (serving) {
        /* Point an arm no hold took elsewhere; one that was taken after
         * all is left to end by itself.
         */
        if (armed && !entered &&
            inject_serve_cmd(&srv, "site-status block-release") == 3)
            (void) inject_serve_cmd(&srv,
                                    "stall-block-release 2147483647 1 1");
        (void) inject_serve_cmd(&srv, "site-release block-release");
    }
    unlocked = atomic_load(&c.unlocked_ns);
    woke = atomic_load(&c.woke_ns);
    snprintf(detail, sizeof detail,
             "held %d, sender answer %d; the waker let go %lld ms and the target "
             "got the mutex %lld ms after the hold was seen",
             entered, seen,
             unlocked && go_ns ? (long long) (unlocked - go_ns) / 1000000 : -1LL,
             woke && go_ns ? (long long) (woke - go_ns) / 1000000 : -1LL);
    answered = seen == 1 || seen == 2;
    check(entered && answered, "block release race fixture",
          detail);
    if (answered) {
        printf("block_release_rewait: %s\n", detail);
        check(seen == 1, "block release leaves the next send blocked",
              "the queued sender's blocked_on was cleared");
    }
    atomic_store(&c.go, 1);
    atomic_store(&c.unlock, 2);
    if (target_started && seen >= 1 && seen <= 3) {
        /* The send has a connection again or has ended: take it, or time
         * out. Without an answer it is left to its own send timeout, as a
         * receive could restart for good on a sender with none.
         */
        test_receive_within(5000000000ULL);
        rcvid = msg_receive(chid, &buf, 1, NULL);
        if (rcvid > 0)
            (void) msg_reply(rcvid, 0, &rep, 1);
    }
    if (target_started)
        (void) pthread_join(c.target, NULL);
    if (spinner_started)
        (void) pthread_join(spinner, NULL);
    if (waker_started)
        (void) pthread_join(waker, NULL);
    if (answered)
        check(rcvid > 0 && buf == 'b' && c.send_rc == 0,
              "block release sender is received",
              "the queued send was not received and replied");
    if (srv.to >= 0)
        inject_serve_stop(&srv);
    if (c.coid != -1)
        (void) __connect_detach((uint64_t) c.coid);
    if (chid != -1)
        (void) channel_destroy(chid);
    (void) pthread_mutex_destroy(&c.lock);
    (void) test_pin_mask(~0U);
}

static void rejected_stall_arms(void)
{
    static const char *const sites[] = {
        "ready",         "switch",        "timer-fire",    "steal",
        "reprio",        "block",         "cap-peek",      "send-pick",
        "imto-bounce",   "block-recheck", "timeout-start", "block-release",
        "sched-set-free",
        "deferred-fire", "imto-pending",  "stop-park",     "stop-parked",
        "thread-cont",   "reprio-lock",   "ready-link",    "sched-set",
        "prio-settle",
    };
    char name[80];

    for (size_t i = 0; i < sizeof sites / sizeof sites[0]; i++) {
        snprintf(name, sizeof name, "rejected stall arm %s", sites[i]);
        check(inject_run("check-stall-arm", sites[i], NULL) == 0, name,
              "invalid arm changed state or valid rearm failed");
    }
    /* Out-of-range arguments are refused, and an arm racing another arm of the
     * same site is refused without touching the armed tid.
     */
    if (sysconf(_SC_NPROCESSORS_ONLN) < 2)
        test_skip("inject arm contract", "needs two harts");
    else
        check(inject_run("check-arm-contract", NULL, NULL) == 0,
              "inject arm contract",
              "an arg was accepted or a concurrent arm changed the armed tid");
}

/* Only long_send_destroyed_midway (--long-send-destroy). */
int test_long_send_destroy(void)
{
    char pid[16];

    if (inject_run("alloc-status", NULL, NULL) != 0)
        return TC_EXIT_SKIP;
    snprintf(pid, sizeof pid, "%d", (int) getpid());
    long_send_behind_claim(pid, LONG_SEND_DESTROY);
    return 0;
}

int test_reply_claim(void)
{
    char pid[16];
    struct stall_watch bad = {.pid = -1};

    if (inject_run("alloc-status", NULL, NULL) != 0)
        return TC_EXIT_SKIP;
    int unknown = inject_run("site-watch", "no-such-site", NULL);
    int holes[4];
    bool fd_ok = true;
    for (int fd = 0; fd < 3; fd++)
        if (fcntl(fd, F_GETFD) == -1)
            fd_ok = false;
    /* Reserve the four slots that the two pipes will take, then verify every
     * one of them was closed. A lowest-free-fd probe misses higher leaks. */
    for (unsigned i = 0; i < 4; i++) {
        holes[i] = fcntl(STDIN_FILENO, F_DUPFD, 3);
        if (holes[i] < 0)
            fd_ok = false;
    }
    for (unsigned i = 0; i < 4; i++)
        if (holes[i] >= 0)
            (void) close(holes[i]);
    int rc = stall_watch_start(&bad, "no-such-site");
    for (unsigned i = 0; i < 4; i++)
        if (holes[i] < 0 || fcntl(holes[i], F_GETFD) != -1 || errno != EBADF)
            fd_ok = false;
    int status;
    int no_children = bad.last_pid > 0 &&
                      waitpid(bad.last_pid, &status, WNOHANG) == -1 &&
                      errno == ECHILD;
    check(unknown == 2 && fd_ok && rc == -1 && bad.pid == -1 &&
              bad.events == -1 && bad.release == -1 && no_children,
          "stall watch failed start cleans up", "watcher or pipes leaked");
    stall_watch_finish(&bad); /* a failed start is safe to finish again */
    if (sysconf(_SC_NPROCESSORS_ONLN) < 2)
        test_skip("inject input snapshot", "needs two harts");
    else
        check(inject_run("check-snapshot", NULL, NULL) == 0,
              "inject input snapshot",
              "snapshot was changed or hold was not released");
    rejected_stall_arms();
    snprintf(pid, sizeof pid, "%d", (int) getpid());
    reply_unblock_restart(pid);
    reply_detached_connection(pid);
    claim_release_keeps_wake(pid);
    send_skips_woken_notification_receiver(pid);
    void *hole = test_unmapped_user_addr();

    if (!hole)
        test_fail("claimed faulting notification", "no unmapped buffer");
    for (int taken = 0; taken <= 1; taken++) {
        for (int wake = CLAIM_INTERRUPT; wake <= CLAIM_KILL; wake++) {
            notification_claim_wake(pid, (enum claim_wake) wake, false, NULL,
                                    taken);
            notification_claim_wake(pid, (enum claim_wake) wake, true, NULL,
                                    taken);
        }
        if (hole) {
            notification_claim_wake(pid, CLAIM_INTERRUPT, false, hole, taken);
            notification_claim_wake(pid, CLAIM_INTERRUPT, true, hole, taken);
        }
    }
    seen_ready_cases(pid);
    long_send_behind_claim(pid, LONG_SEND_LOCAL);
    long_send_behind_claim(pid, LONG_SEND_CROSS);
    long_send_behind_claim(pid, LONG_SEND_DESTROY);
    reply_unblock_race(pid);
    imto_pin_saturated(pid);
    imto_sender_exits(pid);
    imto_bounce_rewait(pid, true);
    imto_bounce_rewait(pid, false);
    imto_pending_bounce(pid);
    timeout_start_wake_race(pid);
    timeout_deferred_rewait(pid);
    block_recheck_rewait(pid, false);
    block_recheck_rewait(pid, true);
    block_release_rewait(pid);
    return 0;
}
