/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * A connection's last detach racing its channel's destroy. Needs a
 * CONFIG_DEBUG_INJECT kernel (mode debug-inject) to hold the destroy in its
 * window.
 */

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <spawn.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/calls.h>
#include <sys/mman.h>
#include <sys/rtmux-core.h>
#include <sys/siginfo.h>

#include "test.h"

static const char *const used_key = "soul.connect.used";

/* --conn-teardown-window: a connection whose client detaches while its channel
 * is being destroyed is freed.
 *
 * This process makes a CHF_DISCONNECT channel and attaches to it. A
 * CONFIG_DEBUG_INJECT kernel holds a second thread's ChannelDestroy once it has
 * taken the server connection out of chancons and seen it still linked, before
 * it clears the connection's channel (STALL_CHAN_DESTROY); this thread detaches
 * the coid inside the hold. The detach drops the last link and still sees the
 * channel, so it sends the disconnect notice and leaves the connection to the
 * destroy. A destroy that decided on the links it read before the hold then
 * cleared the channel and freed nothing, and the connection leaked:
 * soul.connect.used stayed one above where it began. The site's status is asked
 * through an inject helper started beforehand: a process spawned or reaped
 * while the hold spins would wait it out.
 * Return value: TC_EXIT_SKIP without two harts and fault injection, else 0.
 */
#define CONN_TEARDOWN_HOLD_MS "2000"
#define CONN_TEARDOWN_MAIN_MASK 1U    /* this thread's hart */
#define CONN_TEARDOWN_HELD_MASK 2U    /* the destroying thread's */

struct conn_teardown {
    int chid;
    int rc, err;
    atomic_int unpinned;
};

static void *conn_teardown_destroy(void *arg)
{
    struct conn_teardown *t = arg;

    if (test_pin_mask(CONN_TEARDOWN_HELD_MASK) != 0)
        atomic_store(&t->unpinned, 1);
    errno = 0;
    t->rc = channel_destroy(t->chid);
    t->err = errno;
    return NULL;
}

int conn_teardown_window(void)
{
    struct inject_serve srv = {.pid = -1, .to = -1, .from = -1};
    struct conn_teardown t = {.chid = -1, .rc = -1};
    char pidarg[16], detail[192];
    pthread_t destroyer;
    long before = -1, attached = -1, after = -1;
    int coid = -1, held = 0, detach_rc = -1, detach_err = 0;
    bool have_destroyer = false, detached = false;

    if (sysconf(_SC_NPROCESSORS_ONLN) < 2 ||
        inject_run("alloc-status", NULL, NULL) != 0)
        return TC_EXIT_SKIP;
    snprintf(pidarg, sizeof pidarg, "%d", (int) getpid());
    /* Started first, so its own connections are in the baseline. */
    if (inject_serve_start(&srv) != 0) {
        test_fail("conn teardown window fixture",
                  "the inject helper did not start");
        return 0;
    }
    if (test_pin_mask(CONN_TEARDOWN_MAIN_MASK) != 0) {
        test_fail("conn teardown window fixture",
                  "this thread could not be pinned");
        goto out;
    }
    if (kstats_quiet(-1, &used_key, &before, 1) != 0) {
        test_fail("conn teardown window fixture", "no kstats sample");
        goto out;
    }
    if (!test_chan_open(RTMUX_FLG_CHF_DISCONNECT, &t.chid, &coid)) {
        test_fail("conn teardown window fixture", strerror(errno));
        goto out;
    }
    (void) kstats_quiet(-1, &used_key, &attached, 1);
    if (inject_run("stall-chan-destroy", pidarg, CONN_TEARDOWN_HOLD_MS) != 0) {
        test_fail("conn teardown window fixture", "arm failed");
        goto out;
    }
    if (pthread_create(&destroyer, NULL, conn_teardown_destroy, &t) != 0) {
        test_fail("conn teardown window fixture", "pthread_create failed");
        goto out;
    }
    have_destroyer = true;

    /* Detach only once the destroy is seen held: a detach before it would leave
     * links zero for the destroy, which frees at once.
     */
    held = inject_serve_cmd(&srv, "site-wait chan-destroy") == 0;
    if (held) {
        errno = 0;
        detach_rc = __connect_detach((uint64_t) coid);
        detach_err = errno;
        detached = detach_rc == 0;
    }
    (void) inject_serve_cmd(&srv, "site-release chan-destroy");
    (void) pthread_join(destroyer, NULL);
    have_destroyer = false;
    if (t.rc == 0)
        t.chid = -1;
    if (!detached)
        detached = __connect_detach((uint64_t) coid) == 0;
    if (atomic_load(&t.unpinned)) {
        test_fail("conn teardown window fixture",
                  "the destroying thread could not be pinned");
        goto out;
    }
    /* The free may trail the calls' return: wait for the count to settle. */
    (void) kstats_wait(-1, used_key, before, 0, &after);
    snprintf(detail, sizeof detail,
             "%s %ld before, %ld attached, %ld after; hold taken %d, "
             "detach rc %d errno %d, destroy rc %d errno %d",
             used_key, before, attached, after, held, detach_rc, detach_err,
             t.rc, t.err);
    printf("  INFO  conn teardown window: %s\n", detail);
    if (!held) {
        test_fail("conn teardown window fixture",
                  "the channel destroy was not held");
        goto out;
    }
    check(detach_rc == 0 && t.rc == 0 && after == before,
          "a connection closed while its channel is destroyed is freed",
          detail);
out:
    if (have_destroyer) {
        (void) inject_serve_cmd(&srv, "site-release chan-destroy");
        (void) pthread_join(destroyer, NULL);
        if (t.rc == 0)
            t.chid = -1;
    }
    inject_serve_stop(&srv);
    (void) inject_run("stall-chan-destroy", "2147483647", "1"); /* disarm */
    if (!detached && coid != -1)
        (void) __connect_detach((uint64_t) coid);
    if (t.chid != -1)
        (void) channel_destroy(t.chid);
    (void) test_pin_mask(~0U);
    return 0;
}

/* --event-window: msg_deliver_event and msg_verify_event use the event they
 * copied on entry.
 *
 * Each call names an rcvid of a live client with no thread at its index. Only
 * the event's type then says whether the client's first thread stands in for it
 * (SIGEV_UNBLOCK names one thread and gets ESRCH). A CONFIG_DEBUG_INJECT kernel
 * holds the call once it has copied the event (STALL_EVENT_COPIED), and this
 * thread changes the event inside the hold or has a second thread unmap it: a
 * kernel that read the type again took the changed one, or faulted on the
 * unmapped page. The unmap takes the page's table entry out at once but returns
 * only when the held hart has flushed its TLB, after the hold, so the entry is
 * what is waited for (/bin/inject pte-probe).
 * Return value: TC_EXIT_SKIP without three harts and fault injection, else 0.
 */
#define EVENT_WINDOW_HOLD_MS 8000
#define EVENT_WINDOW_NO_THREAD 0x7000 /* an index past any thread of ours */

struct event_call {
    const struct sigevent *ev;
    int rcvid;
    bool deliver;
    int rc, err;
    atomic_int unpinned;
};

static void *event_caller(void *arg)
{
    struct event_call *c = arg;

    if (test_pin_mask(CONN_TEARDOWN_HELD_MASK) != 0)
        atomic_store(&c->unpinned, 1);
    errno = 0;
    c->rc = c->deliver ? msg_deliver_event(c->rcvid, c->ev)
                       : msg_verify_event(c->rcvid, c->ev);
    c->err = c->rc == -1 ? errno : 0;
    return NULL;
}

struct event_page {
    void *va;
    size_t len;
    int rc;
};

static void *event_unmapper(void *arg)
{
    struct event_page *p = arg;

    p->rc = munmap(p->va, p->len);
    return NULL;
}

/* Wait for pid's page table to have no entry for va, until the hold runs out. */
static bool event_page_gone(struct inject_serve *srv,
                            const void *va,
                            const struct timespec *armed)
{
    while (ms_since(armed) < EVENT_WINDOW_HOLD_MS) {
        if (inject_serve_cmd(srv, "pte-probe %d %#lx", (int) getpid(),
                             (unsigned long) (uintptr_t) va) == 0)
            return true;
        (void) sched_yield();
    }
    return false;
}

static void event_window_case(struct inject_serve *srv,
                              int rcvid,
                              bool deliver,
                              bool unmap)
{
    struct event_call c = {.rcvid = rcvid, .deliver = deliver, .rc = -2};
    size_t len = (size_t) sysconf(_SC_PAGESIZE);
    char name[112], detail[160];
    struct timespec armed;
    struct sigevent *ev;
    bool held, done = false, inside;
    struct event_page page = {.len = len, .rc = -1};
    bool unmapping = false;
    pthread_t t, u;

    snprintf(name, sizeof name, "%s uses the event it copied (%s)",
             deliver ? "msg_deliver_event" : "msg_verify_event",
             unmap ? "unmapped since" : "changed since");
    ev = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (ev == MAP_FAILED) {
        test_fail(name, "mmap failed");
        return;
    }
    ev->sigev_notify = unmap ? SIGEV_UNBLOCK : SIGEV_NONE;
    c.ev = ev;
    (void) clock_gettime(CLOCK_MONOTONIC, &armed);
    if (inject_serve_cmd(srv, "stall-event-copied %d %d", (int) getpid(),
                         EVENT_WINDOW_HOLD_MS) != 0 ||
        pthread_create(&t, NULL, event_caller, &c) != 0) {
        test_fail(name, "arm or pthread_create failed");
        (void) munmap(ev, len);
        return;
    }
    held = inject_serve_cmd(srv, "site-wait event-copied") == 0;
    if (held) {
        if (unmap) {
            page.va = ev;
            unmapping = pthread_create(&u, NULL, event_unmapper, &page) == 0;
            done = unmapping && event_page_gone(srv, ev, &armed);
        } else {
            ev->sigev_notify = SIGEV_UNBLOCK;
            done = true;
        }
    }
    /* Still inside the hold, or the event changed too late to matter. */
    inside = ms_since(&armed) < EVENT_WINDOW_HOLD_MS;
    (void) inject_serve_cmd(srv, "site-release event-copied");
    (void) pthread_join(t, NULL);
    if (unmapping)
        (void) pthread_join(u, NULL);
    snprintf(detail, sizeof detail,
             "hold taken %d, pinned %d, event %s %d inside the hold %d; rc=%d "
             "errno=%d",
             held, !atomic_load(&c.unpinned), unmap ? "unmapped" : "changed",
             done, inside, c.rc, c.err);
    printf("  INFO  event window: %s\n", detail);
    check(held && done && inside && !atomic_load(&c.unpinned) &&
              (unmap ? c.rc == -1 && c.err == ESRCH : c.rc == 0),
          name, detail);
    if (page.rc != 0)
        (void) munmap(ev, len);
}

int event_window(void)
{
    struct inject_serve srv = {.pid = -1, .to = -1, .from = -1};
    struct _server_info si = {0};
    int chid = -1, coid = -1, rcvid;

    if (sysconf(_SC_NPROCESSORS_ONLN) < 3 ||
        inject_run("alloc-status", NULL, NULL) != 0)
        return TC_EXIT_SKIP;
    if (inject_serve_start(&srv) != 0) {
        test_fail("event window fixture", "the inject helper did not start");
        return 0;
    }
    if (test_pin_mask(~CONN_TEARDOWN_HELD_MASK) != 0 ||
        !test_chan_open(0, &chid, &coid) ||
        connect_server_info(0, (uint64_t) coid, &si) != coid) {
        test_fail("event window fixture", strerror(errno));
        goto out;
    }
    rcvid = EVENT_WINDOW_NO_THREAD << 16 |
            (int) ((unsigned) si.scoid & ~RTMUX_SIDE_CHANNEL);
    for (int deliver = 0; deliver < 2; deliver++)
        event_window_case(&srv, rcvid, deliver != 0, false);
    for (int deliver = 0; deliver < 2; deliver++)
        event_window_case(&srv, rcvid, deliver != 0, true);
out:
    inject_serve_stop(&srv);
    (void) inject_run("stall-event-copied", "2147483647", "1"); /* disarm */
    if (coid != -1)
        (void) __connect_detach((uint64_t) coid);
    if (chid != -1)
        (void) channel_destroy(chid);
    (void) test_pin_mask(~0U);
    return 0;
}

/* --detach-window: a ConnectDetach that is preempted while it wakes the threads
 * blocked on its coid finishes its own work, and only that.
 *
 * The call takes the coid out of sight, wakes those threads by coid with a
 * checkpoint after each, then drops its reference. A CONFIG_DEBUG_INJECT kernel
 * holds it after the first step (STALL_DETACH), and restarts it there as well
 * (STALL_DETACH_PREEMPT). When the first step freed the coid, the call made
 * again found no connection and returned EINVAL with its reference leaked, or
 * detached the connection a sibling had attached under that coid meanwhile; and
 * without a restart it woke the threads blocked on that one with EBADF.
 * Return value: TC_EXIT_SKIP without two harts and fault injection, else 0.
 */
#define DETACH_WINDOW_HOLD_MS 8000
#define DETACH_WINDOW_WAIT_NS 5000000000ULL

struct detach_send {
    int coid;
    int rc, err;
    atomic_int done;
};

struct detach_call {
    int coid;
    int rc, err;
    atomic_int unpinned;
    struct detach_send *sender; /* waited for by detach_cancelled */
    bool sender_woken;
};

/* Cancellation cleanup: the detach ended its sends before the cancel. */
static void detach_cancelled(void *arg)
{
    struct detach_call *c = arg;

    if (c->sender)
        c->sender_woken = test_wait_flag(&c->sender->done, 1, 1000);
}

static void *detach_caller(void *arg)
{
    struct detach_call *c = arg;
    int old;

    if (test_pin_mask(CONN_TEARDOWN_HELD_MASK) != 0)
        atomic_store(&c->unpinned, 1);
    errno = 0;
    pthread_cleanup_push(detach_cancelled, c);
    (void) pthread_setcanceltype(PTHREAD_CANCEL_ASYNCHRONOUS, &old);
    c->rc = __connect_detach((uint64_t) c->coid);
    (void) pthread_setcanceltype(old, NULL);
    pthread_cleanup_pop(0);
    c->err = c->rc == -1 ? errno : 0;
    return NULL;
}

static void *detach_sender(void *arg)
{
    struct detach_send *s = arg;
    char req = 's', rep = 0;

    errno = 0;
    s->rc = (int) msg_send(s->coid, &req, 1, &rep, 1);
    s->err = s->rc == -1 ? errno : 0;
    atomic_store(&s->done, 1);
    return NULL;
}

/* One detach, held at site. With attach, this thread attaches a second
 * connection inside the hold and a thread of ours blocks sending on it; else
 * that thread blocks on the detached one beforehand, and gets EBADF.
 */
static void detach_window_case(struct inject_serve *srv,
                               const char *site,
                               const char *how,
                               bool attach)
{
    struct detach_call c = {.coid = -1, .rc = -2};
    struct detach_send s = {.coid = -1, .rc = -2};
    struct _server_info si;
    char name[128], detail[320];
    struct timespec armed;
    long before = -1, after = -1;
    int chid = -1, coid2 = -1, again = -2, again_err = 0, kept = -2, rcvid = -1;
    bool held = false, inside = false, blocked = false, sender = false;
    bool undisturbed = false, settled;
    pthread_t ct, st;
    char m;

    snprintf(name, sizeof name, "connect_detach %s %s", how,
             attach ? "leaves a sibling's new connection alone"
                    : "completes and frees its connection");
    if (kstats_quiet(-1, &used_key, &before, 1) != 0 ||
        !test_chan_open(0, &chid, &c.coid)) {
        test_fail(name, "no kstats sample or no channel");
        goto out;
    }
    if (!attach) {
        s.coid = c.coid;
        sender = pthread_create(&st, NULL, detach_sender, &s) == 0;
        blocked = sender && test_thread_blocked(st, STATE_SEND);
    }
    (void) clock_gettime(CLOCK_MONOTONIC, &armed);
    if (inject_serve_cmd(srv, "stall-%s %d %d", site, (int) getpid(),
                         DETACH_WINDOW_HOLD_MS) != 0 ||
        pthread_create(&ct, NULL, detach_caller, &c) != 0) {
        test_fail(name, "arm or pthread_create failed");
        goto out;
    }
    held = inject_serve_cmd(srv, "site-wait %s", site) == 0;
    if (held) {
        /* The coid is gone for everyone else from here on. */
        errno = 0;
        again = __connect_detach((uint64_t) c.coid);
        again_err = again == -1 ? errno : 0;
        if (attach) {
            coid2 = connect_attach(0, getpid(), chid, RTMUX_SIDE_CHANNEL, 0);
            s.coid = coid2;
            sender = coid2 != -1 &&
                     pthread_create(&st, NULL, detach_sender, &s) == 0;
            blocked = sender && test_thread_blocked(st, STATE_SEND);
        }
    }
    inside = ms_since(&armed) < DETACH_WINDOW_HOLD_MS;
    (void) inject_serve_cmd(srv, "site-release %s", site);
    (void) pthread_join(ct, NULL);

    if (attach && sender) {
        /* Still there, and still carrying the sender's message. */
        undisturbed = !atomic_load(&s.done);
        kept = connect_server_info(0, (uint64_t) coid2, &si);
        test_receive_within(DETACH_WINDOW_WAIT_NS);
        rcvid = msg_receive(chid, &m, sizeof m, NULL);
        if (rcvid > 0)
            (void) msg_reply(rcvid, 0, &m, 1);
    }
    if (attach && coid2 != -1 && kept == coid2)
        (void) __connect_detach((uint64_t) coid2);
    /* Wakes a sender the detach left blocked, and leaves only a connection
     * whose reference was lost.
     */
    if (!attach && sender)
        (void) test_wait_flag(&s.done, 1, 1000);
    (void) channel_destroy(chid);
    chid = -1;
    if (sender)
        (void) pthread_join(st, NULL);
    sender = false;
    settled = kstats_wait(-1, used_key, before, 0, &after) == 0;
    snprintf(detail, sizeof detail,
             "hold taken %d, pinned %d, inside %d; coid %#x rc=%d errno=%d, "
             "second detach rc=%d errno=%d; sender on %#x blocked %d "
             "undisturbed %d rc=%d errno=%d; %s %ld before %ld after",
             held, !atomic_load(&c.unpinned), inside, (unsigned) c.coid, c.rc,
             c.err, again, again_err, (unsigned) s.coid, blocked, undisturbed,
             s.rc, s.err, used_key, before, after);
    printf("  INFO  detach window: %s\n", detail);
    check(held && inside && blocked && !atomic_load(&c.unpinned) && c.rc == 0 &&
              again == -1 && again_err == EINVAL && settled &&
              after == before &&
              (attach ? undisturbed && coid2 != c.coid && kept == coid2 &&
                            s.rc == 0
                      : s.rc == -1 && s.err == EBADF),
          name, detail);
out:
    if (chid != -1)
        (void) channel_destroy(chid);
    if (sender)
        (void) pthread_join(st, NULL);
}

/* A thread killed, or cancelled, inside a detach finishes it: its sibling
 * blocked on the coid gets EBADF (before the cancel's cleanup runs), and the
 * connection is freed.
 */
static void detach_window_killed(struct inject_serve *srv, bool cancel)
{
    const char *const name = cancel
        ? "a thread cancelled in connect_detach finishes it first"
        : "a thread killed in connect_detach finishes it";
    void *const want = cancel ? PTHREAD_CANCELED : (void *) 42;
    struct detach_call c = {.coid = -1, .rc = -2};
    struct detach_send s = {.coid = -1, .rc = -2};
    struct timespec armed;
    char detail[256];
    long before = -1, after = -1;
    int chid = -1, killed = -1;
    bool held, inside, blocked, settled;
    void *status = NULL;
    pthread_t ct, st;

    if (kstats_quiet(-1, &used_key, &before, 1) != 0 ||
        !test_chan_open(0, &chid, &c.coid)) {
        test_fail(name, "no kstats sample or no channel");
        goto out;
    }
    s.coid = c.coid;
    c.sender = &s;
    if (pthread_create(&st, NULL, detach_sender, &s) != 0) {
        test_fail(name, "pthread_create failed");
        goto out;
    }
    blocked = test_thread_blocked(st, STATE_SEND);
    (void) clock_gettime(CLOCK_MONOTONIC, &armed);
    if (inject_serve_cmd(srv, "stall-detach-preempt %d %d", (int) getpid(),
                         DETACH_WINDOW_HOLD_MS) != 0 ||
        pthread_create(&ct, NULL, detach_caller, &c) != 0) {
        test_fail(name, "arm or pthread_create failed");
        (void) channel_destroy(chid);
        chid = -1;
        (void) pthread_join(st, NULL);
        goto out;
    }
    held = inject_serve_cmd(srv, "site-wait detach-preempt") == 0;
    if (held)
        killed = cancel ? pthread_cancel(ct)
                        : __thread_destroy((int) ct, 0, (void *) 42);
    inside = ms_since(&armed) < DETACH_WINDOW_HOLD_MS;
    (void) inject_serve_cmd(srv, "site-release detach-preempt");
    (void) pthread_join(ct, &status);
    (void) test_wait_flag(&s.done, 1, 1000);
    (void) channel_destroy(chid);
    chid = -1;
    (void) pthread_join(st, NULL);
    settled = kstats_wait(-1, used_key, before, 0, &after) == 0;
    snprintf(detail, sizeof detail,
             "hold taken %d, pinned %d, %s rc=%d inside %d, exit status %ld; "
             "sender blocked %d woken for the cleanup %d rc=%d errno=%d; %s %ld before %ld after",
             held, !atomic_load(&c.unpinned), cancel ? "cancel" : "kill",
             killed, inside,
             (long) (intptr_t) status, blocked, c.sender_woken, s.rc, s.err, used_key,
             before, after);
    printf("  INFO  detach window: %s\n", detail);
    check(held && killed == 0 && inside && !atomic_load(&c.unpinned) &&
              status == want && c.sender_woken == cancel && c.rc == -2 && blocked && s.rc == -1 &&
              s.err == EBADF && settled && after == before,
          name, detail);
out:
    if (chid != -1)
        (void) channel_destroy(chid);
}

/* A preemption part of the way through the wakes (STALL_DETACH_WOKE). Senders
 * of a higher priority than the detaching thread wait on the coid, on its hart.
 * The call restarts once it has woken the first, which runs then: an attach it
 * makes is not given the coid. The wakes go on after it and reach the others.
 * With ordinary, no preemption is left pending: the wake of the first sender
 * alone is to have the call restart, as it asks for the hart.
 */
#define DETACH_SENDERS 3
#define DETACH_SENDER_PRIO 20

struct detach_probe {
    struct detach_send send;
    int chid;
    int coid; /* of the attach made as soon as the send ended */
    atomic_int unpinned;
};

static void *detach_probe_sender(void *arg)
{
    struct detach_probe *p = arg;

    if (test_pin_mask(CONN_TEARDOWN_HELD_MASK) != 0)
        atomic_store(&p->unpinned, 1);
    (void) detach_sender(&p->send);
    p->coid = connect_attach(0, getpid(), p->chid, RTMUX_SIDE_CHANNEL, 0);
    if (p->coid != -1)
        (void) __connect_detach((uint64_t) p->coid);
    return NULL;
}

static void detach_window_midway(struct inject_serve *srv, bool ordinary)
{
    const char *const name =
        ordinary ? "connect_detach restarted by its own wake ends every send"
                 : "connect_detach restarted midway ends every send";
    struct detach_probe p[DETACH_SENDERS];
    struct detach_call c = {.coid = -1, .rc = -2};
    pthread_t st[DETACH_SENDERS], ct;
    long before = -1, after = -1;
    int chid = -1, started = 0, blocked = 0, woken = 0, during = 0;
    char detail[224];
    bool settled, pinned = true;

    if (kstats_quiet(-1, &used_key, &before, 1) != 0 ||
        !test_chan_open(0, &chid, &c.coid)) {
        test_fail(name, "no kstats sample or no channel");
        goto out;
    }
    for (; started < DETACH_SENDERS; started++) {
        p[started] = (struct detach_probe) {.send = {.coid = c.coid, .rc = -2},
                                            .chid = chid,
                                            .coid = -1};
        if (test_start_thread(&st[started], SCHED_FIFO, DETACH_SENDER_PRIO,
                              detach_probe_sender, &p[started]) != 0)
            break;
        blocked += test_thread_blocked(st[started], STATE_SEND) != 0;
    }
    if ((ordinary ||
         inject_serve_cmd(srv, "stall-detach-woke %d 1", (int) getpid()) == 0) &&
        pthread_create(&ct, NULL, detach_caller, &c) == 0)
        (void) pthread_join(ct, NULL);
    for (int i = 0; i < started; i++)
        woken += test_wait_flag(&p[i].send.done, 1, 1000) &&
                 p[i].send.rc == -1 && p[i].send.err == EBADF;
out:
    /* Wakes the senders a detach that lost its way left blocked. */
    if (chid != -1)
        (void) channel_destroy(chid);
    for (int i = 0; i < started; i++) {
        (void) pthread_join(st[i], NULL);
        pinned = pinned && !atomic_load(&p[i].unpinned);
        during += p[i].coid != -1 && p[i].coid != c.coid;
    }
    if (chid == -1)
        return;
    settled = kstats_wait(-1, used_key, before, 0, &after) == 0;
    snprintf(detail, sizeof detail,
             "%d senders, %d blocked, pinned %d; detach rc=%d errno=%d, %d "
             "ended with EBADF, %d of them inside the detach; %s %ld before "
             "%ld after",
             started, blocked, pinned && !atomic_load(&c.unpinned), c.rc, c.err,
             woken, during, used_key, before, after);
    printf("  INFO  detach window: %s\n", detail);
    check(started == DETACH_SENDERS && blocked == started && pinned &&
              !atomic_load(&c.unpinned) && c.rc == 0 && woken == started &&
              during >= 1 && settled && after == before,
          name, detail);
}

/* A thread killed, or cancelled, inside a detach finishes it with the same
 * checkpoints. Held as detach_window_killed is, with senders of a higher
 * priority on its hart as detach_window_midway has; the finish is preempted
 * once it has woken the first (STALL_DETACH_WOKE), which runs then: an attach
 * it makes is not given the coid. The finish goes on after it and reaches the
 * others. A finish with no checkpoint woke them all before any ran. With
 * ordinary, STALL_DETACH_WOKE is not armed and leaves no preemption pending:
 * the wake of the first sender alone is to stop the finish, as it asks for the
 * hart, and a finish that looked only for a pending preemption woke them all.
 */
static void detach_window_killed_midway(struct inject_serve *srv,
                                        bool cancel,
                                        bool ordinary)
{
    static const char *const names[2][2] = {
        {"a killed connect_detach is preempted as it finishes",
         "a cancelled connect_detach is preempted as it finishes"},
        {"a killed connect_detach is preempted by its own wake as it finishes",
         "a cancelled connect_detach is preempted by its own wake as it "
         "finishes"},
    };
    const char *const name = names[ordinary][cancel];
    void *const want = cancel ? PTHREAD_CANCELED : (void *) 42;
    struct detach_probe p[DETACH_SENDERS];
    struct detach_call c = {.coid = -1, .rc = -2};
    pthread_t st[DETACH_SENDERS], ct;
    long before = -1, after = -1;
    int chid = -1, started = 0, blocked = 0, woken = 0, during = 0;
    int killed = -1;
    char detail[288];
    bool held = false, inside = false, joined = false, settled;
    bool pinned = true;
    struct timespec armed;
    void *status = NULL;

    if (kstats_quiet(-1, &used_key, &before, 1) != 0 ||
        !test_chan_open(0, &chid, &c.coid)) {
        test_fail(name, "no kstats sample or no channel");
        goto out;
    }
    for (; started < DETACH_SENDERS; started++) {
        p[started] = (struct detach_probe) {.send = {.coid = c.coid, .rc = -2},
                                            .chid = chid,
                                            .coid = -1};
        if (test_start_thread(&st[started], SCHED_FIFO, DETACH_SENDER_PRIO,
                              detach_probe_sender, &p[started]) != 0)
            break;
        blocked += test_thread_blocked(st[started], STATE_SEND) != 0;
    }
    if (started == DETACH_SENDERS)
        c.sender = &p[DETACH_SENDERS - 1].send;
    (void) clock_gettime(CLOCK_MONOTONIC, &armed);
    if (started == DETACH_SENDERS &&
        (ordinary ||
         inject_serve_cmd(srv, "stall-detach-woke %d 1", (int) getpid()) == 0) &&
        inject_serve_cmd(srv, "stall-detach-preempt %d %d", (int) getpid(),
                         DETACH_WINDOW_HOLD_MS) == 0 &&
        pthread_create(&ct, NULL, detach_caller, &c) == 0) {
        held = inject_serve_cmd(srv, "site-wait detach-preempt") == 0;
        if (held)
            killed = cancel ? pthread_cancel(ct)
                            : __thread_destroy((int) ct, 0, (void *) 42);
        inside = ms_since(&armed) < DETACH_WINDOW_HOLD_MS;
        (void) inject_serve_cmd(srv, "site-release detach-preempt");
        joined = pthread_join(ct, &status) == 0;
    }
    for (int i = 0; i < started; i++)
        woken += test_wait_flag(&p[i].send.done, 1, 1000) &&
                 p[i].send.rc == -1 && p[i].send.err == EBADF;
out:
    /* Disarms a site the finish did not reach. */
    (void) inject_serve_cmd(srv, "stall-detach-woke 2147483647 1");
    /* Wakes the senders a detach that lost its way left blocked. */
    if (chid != -1)
        (void) channel_destroy(chid);
    for (int i = 0; i < started; i++) {
        (void) pthread_join(st[i], NULL);
        pinned = pinned && !atomic_load(&p[i].unpinned);
        during += p[i].coid != -1 && p[i].coid != c.coid;
    }
    if (chid == -1)
        return;
    settled = kstats_wait(-1, used_key, before, 0, &after) == 0;
    snprintf(detail, sizeof detail,
             "%d senders, %d blocked, pinned %d; hold taken %d, %s rc=%d "
             "inside %d, joined %d exit status %ld; %d ended with EBADF, %d of "
             "them inside the detach, woken for the cleanup %d; %s %ld before "
             "%ld after",
             started, blocked, pinned && !atomic_load(&c.unpinned), held,
             cancel ? "cancel" : "kill", killed, inside, joined,
             (long) (intptr_t) status, woken, during, c.sender_woken, used_key,
             before, after);
    printf("  INFO  detach window: %s\n", detail);
    check(started == DETACH_SENDERS && blocked == started && pinned &&
              !atomic_load(&c.unpinned) && held && killed == 0 && inside &&
              joined && status == want && c.rc == -2 &&
              c.sender_woken == cancel && woken == started && during >= 1 &&
              settled && after == before,
          name, detail);
}

/* A send that looked its coid up before a detach of it took the coid out of
 * sight, and is published only after the detach's wakes have passed it, ends
 * with EBADF as the wakes would have ended it. The send is held once it has
 * looked the connection up and found no receiver (STALL_SEND_PICK) while this
 * thread detaches the coid. Without a recheck it waited on the queue for a
 * receive that never came. With reattach, the connection has a second coid, and
 * this thread attaches the channel again once the detach is done, which shares
 * the connection and gives the same coid back: the send still ends, as one made
 * on the attach that is gone; a recheck that looked the coid up again found the
 * same connection and left it waiting. With unblock, the channel asks for
 * unblock pulses and a receiver waits on it, so the held send is handed over
 * and is in its reply wait when it ends itself: as for a wait the wakes see,
 * the server gets the pulse and the send waits for its answer.
 */
struct detach_late {
    struct detach_send send;
    atomic_int go;
    atomic_int unpinned;
};

static void *detach_late_sender(void *arg)
{
    struct detach_late *l = arg;

    if (test_pin_mask(CONN_TEARDOWN_HELD_MASK) != 0)
        atomic_store(&l->unpinned, 1);
    (void) test_wait_flag(&l->go, 1, 10000);
    return detach_sender(&l->send);
}

/* The receiver of detach_window_missed's unblock case: one receive. */
struct detach_receiver {
    int chid, rcvid;
    atomic_int done;
};

static void *detach_receiver_run(void *arg)
{
    struct detach_receiver *r = arg;
    char m;

    test_receive_within(DETACH_WINDOW_WAIT_NS);
    r->rcvid = msg_receive(r->chid, &m, sizeof m, NULL);
    atomic_store(&r->done, 1);
    return NULL;
}

static void detach_window_missed(struct inject_serve *srv,
                                 bool reattach,
                                 bool unblock)
{
    const char *const name =
        unblock    ? "a send held past a detach's wakes into its reply wait "
                     "pulses the server and waits for its answer"
        : reattach ? "a send held past a detach's wakes ends with EBADF though "
                     "its coid is attached again"
                   : "a send held past a detach's wakes ends with EBADF";
    struct detach_late l = {.send = {.coid = -1, .rc = -2}};
    struct detach_receiver r = {.chid = -1, .rcvid = -2};
    union {
        char c;
        struct _notification n;
    } pm = {0};
    int reply_rc = -2, pulse = -2;
    bool receiving = false, early = false;
    pthread_t rt;
    char detail[384], tid[16];
    long before = -1, after = -1;
    int chid = -1, coid = -1, detach_rc = -2, detach_err = 0;
    int alias = -1, again = -1;
    bool started = false, held = false, ended = false, settled;
    pthread_t st;

    if (kstats_quiet(-1, &used_key, &before, 1) != 0 ||
        !test_chan_open(unblock ? RTMUX_FLG_CHF_UNBLOCK : 0, &chid, &coid) ||
        (reattach && (alias = connect_attach(0, getpid(), chid,
                                             RTMUX_SIDE_CHANNEL, 0)) == -1)) {
        test_fail(name, "no kstats sample, channel or second coid");
        goto out;
    }
    l.send.coid = coid;
    r.chid = chid;
    if (unblock &&
        (!(receiving = pthread_create(&rt, NULL, detach_receiver_run, &r) ==
                       0) ||
         !test_thread_blocked(rt, STATE_RECEIVE))) {
        test_fail(name, "no receiver");
        goto out;
    }
    if (!(started = pthread_create(&st, NULL, detach_late_sender, &l) == 0)) {
        test_fail(name, "pthread_create failed");
        goto out;
    }
    snprintf(tid, sizeof tid, "%d", (int) st);
    if (inject_serve_cmd(srv, "stall-send-pick %d %s", (int) getpid(), tid) !=
        0) {
        test_fail(name, "arm failed");
        atomic_store(&l.go, 1);
        goto out;
    }
    atomic_store(&l.go, 1);
    held = inject_serve_cmd(srv, "site-wait send-pick") == 0;
    if (held) {
        errno = 0;
        detach_rc = __connect_detach((uint64_t) coid);
        detach_err = detach_rc == -1 ? errno : 0;
        if (reattach && detach_rc == 0)
            again = connect_attach(0, getpid(), chid, RTMUX_SIDE_CHANNEL, 0);
    }
    (void) inject_serve_cmd(srv, "site-release send-pick");
    if (receiving && test_wait_flag(&r.done, 1, 2000) && r.rcvid > 0) {
        /* The server is told, and the send stays until it answers. */
        test_receive_within(DETACH_WINDOW_WAIT_NS);
        pulse = msg_receive(chid, &pm, sizeof pm, NULL);
        early = atomic_load(&l.send.done) != 0;
        reply_rc = msg_reply(r.rcvid, 0, &pm.c, 1);
    }
    ended = test_wait_flag(&l.send.done, 1, 2000);
out:
    /* Wakes a sender left waiting, which then ends with ESRCH. */
    if (chid != -1)
        (void) channel_destroy(chid);
    if (started)
        (void) pthread_join(st, NULL);
    if (receiving)
        (void) pthread_join(rt, NULL);
    if (again != -1)
        (void) __connect_detach((uint64_t) again);
    if (alias != -1)
        (void) __connect_detach((uint64_t) alias);
    if (chid == -1)
        return;
    settled = kstats_wait(-1, used_key, before, 0, &after) == 0;
    snprintf(detail, sizeof detail,
             "pinned %d, hold taken %d; detach of %#x rc=%d errno=%d, "
             "attached again as %#x; send ended before the destroy %d rc=%d "
             "errno=%d; receiver rcvid %d, pulse %d code %d, ended before "
             "the reply %d, reply rc=%d; %s %ld before %ld after",
             !atomic_load(&l.unpinned), held, (unsigned) coid, detach_rc,
             detach_err, (unsigned) again, ended, l.send.rc, l.send.err,
             r.rcvid, pulse, pm.n.code, early, reply_rc, used_key, before,
             after);
    printf("  INFO  detach window: %s\n", detail);
    check(!atomic_load(&l.unpinned) && held && detach_rc == 0 &&
              (!reattach || again == coid) && ended &&
              (unblock ? r.rcvid > 0 && pulse == 0 &&
                             pm.n.code == _NOTIFICATION_CODE_UNBLOCK &&
                             !early && reply_rc == 0 && l.send.rc == 0
                       : l.send.rc == -1 && l.send.err == EBADF) &&
              settled && after == before,
          name, detail);
}

/* A thread whose code is changed between two passes of its ConnectDetach goes
 * on to a send instead of making the call again. Killed while that send is
 * reply-blocked on a CHF_UNBLOCK channel, which the kill does not end, it never
 * returns to finish the detach: the exit has to, or the process is freed with a
 * descriptor still counted, which is a kernel crash.
 *
 * The child's thread makes the call from a page of its own, and the child
 * replaces the trap once the coid is hidden. Messages on b: 'r' ready
 * for the hold, 'p' patched, then 'd' from the thread (never answered), or 'n'
 * if its call was made again after all.
 */
static struct detach_divert {
    int a, b;
    long (*call)(long, long, long, long, long, long, long, long);
} divert;

static void *detach_divert_thread(void *arg)
{
    char rep = 0, req;
    long r;

    (void) arg;
    if (test_pin_mask(CONN_TEARDOWN_HELD_MASK) != 0)
        _exit(20);
    r = divert.call(divert.a, 0, 0, 0, 0, 0, 0, __KSYS_CONNECT_DETACH);
    req = r == divert.a ? 'd' : 'n';
    (void) msg_send(divert.b, &req, 1, &rep, 1); /* killed while it waits */
    return NULL;
}

int detach_divert_child(const char *pid_arg, const char *chid_arg)
{
#ifdef __aarch64__
    /* Move the eighth argument to the syscall register before svc #0. */
    static const uint32_t code[] = {0xaa0703e8, 0xd4000001, 0xd65f03c0};
#else
    static const uint32_t code[] = {0x00000073, 0x00008067}; /* ecall; ret */
#endif
    pid_t srv = (pid_t) atoi(pid_arg);
    int chid = atoi(chid_arg);
    size_t len = (size_t) sysconf(_SC_PAGESIZE);
    char req = 'r', rep = 0;
    struct _server_info si;
    uint32_t *page;
    pthread_t t;

    if (test_pin_mask(~CONN_TEARDOWN_HELD_MASK) != 0)
        return 2;
    page = mmap(NULL, len, PROT_READ | PROT_WRITE | PROT_EXEC,
                MAP_PRIVATE | MAP_ANON, -1, 0);
    if (page == MAP_FAILED)
        return 3;
    memcpy(page, code, sizeof code);
#ifdef __aarch64__
    /* Use the loader's write-to-execute transition to sync all CPUs. */
    if (mprotect(page, len, PROT_READ | PROT_EXEC) != 0)
        return 3;
#else
    __asm__ volatile("fence.i");
#endif
    divert.call = (long (*)(long, long, long, long, long, long, long,
                            long)) (uintptr_t) page;
    divert.b = connect_attach(0, srv, chid, 0, RTMUX_FLG_COF_NOSHARE);
    divert.a = connect_attach(0, srv, chid, 0, RTMUX_FLG_COF_NOSHARE);
    if (divert.a == -1 || divert.b == -1 || divert.a < divert.b)
        return 4;
    if (msg_send(divert.b, &req, 1, &rep, 1) != 0 ||
        pthread_create(&t, NULL, detach_divert_thread, NULL) != 0)
        return 5;
    for (int i = 0;
         connect_server_info(0, (uint64_t) divert.a, &si) == divert.a; i++) {
        if (i == 5000)
            return 6;
        sleep_ms(1);
    }
#ifdef __aarch64__
    if (mprotect(page, len, PROT_READ | PROT_WRITE | PROT_EXEC) != 0)
        return 7;
    __atomic_store_n(page + 1, 0xd503201f, __ATOMIC_SEQ_CST); /* nop */
    if (mprotect(page, len, PROT_READ | PROT_EXEC) != 0)
        return 7;
#else
    __atomic_store_n(page, 0x00000013, __ATOMIC_SEQ_CST); /* nop */
    __asm__ volatile("fence.i");
#endif
    req = 'p';
    if (msg_send(divert.b, &req, 1, &rep, 1) != 0)
        return 7;
    for (;;)
        (void) pause();
}

static void detach_window_diverted(struct inject_serve *srv)
{
    const char *const name =
        "a thread taken out of connect_detach and killed has it finished";
    char pidarg[16], chidarg[16], detail[224];
    char *argv[] = {"syscall_testing", "--detach-divert-child", pidarg, chidarg,
                    NULL};
    long before = -1, after = -1;
    int chid = -1, status = -1, rcvid;
    bool held = false, diverted = false, reaped = false, settled;
    pid_t pid = -1;
    char m = 0;

    if (kstats_quiet(-1, &used_key, &before, 1) != 0 ||
        (chid = channel_create(RTMUX_FLG_CHF_UNBLOCK)) == -1) {
        test_fail(name, "no kstats sample or no channel");
        return;
    }
    snprintf(pidarg, sizeof pidarg, "%d", (int) getpid());
    snprintf(chidarg, sizeof chidarg, "%d", chid);
    if (posix_spawn(&pid, "/bin/syscall_testing", NULL, NULL, argv, NULL) !=
        0) {
        test_fail(name, "posix_spawn failed");
        pid = -1;
        goto out;
    }
    while (!diverted) {
        test_receive_within(DETACH_WINDOW_WAIT_NS);
        rcvid = msg_receive(chid, &m, sizeof m, NULL);
        if (rcvid <= 0 || m == 'n')
            break;
        if (m == 'r' && inject_serve_cmd(srv, "stall-detach-preempt %d %d",
                                         (int) pid, DETACH_WINDOW_HOLD_MS) != 0)
            break;
        if (m == 'p') {
            held = inject_serve_cmd(srv, "site-wait detach-preempt") == 0;
            (void) inject_serve_cmd(srv, "site-release detach-preempt");
        }
        diverted = m == 'd'; /* left reply-blocked */
        if (!diverted)
            (void) msg_reply(rcvid, 0, &m, 1);
    }
out:
    if (pid > 0) {
        (void) kill(pid, SIGKILL);
        reaped = test_waitpid(pid, &status) == pid;
    }
    (void) channel_destroy(chid);
    settled = kstats_wait(-1, used_key, before, 0, &after) == 0;
    snprintf(detail, sizeof detail,
             "hold taken %d, diverted %d (last message %d), child reaped %d "
             "status %#x; %s %ld before %ld after",
             held, diverted, m, reaped, (unsigned) status, used_key, before,
             after);
    printf("  INFO  detach window: %s\n", detail);
    check(held && diverted && reaped && settled && after == before, name,
          detail);
}

/* A sibling reply-blocked on the coid, on a channel that asks for unblock
 * pulses: the detach does not end its wait. The server gets the pulse, and the
 * wait ends with the server's answer, as for any other unblock of it.
 */
static void detach_reply_unblock(void)
{
    static const char name[] =
        "connect_detach leaves a reply wait on an unblock channel to the server";
    struct detach_send s = {.coid = -1, .rc = -2};
    char detail[288], m;
    union {
        char c;
        struct _notification n;
    } pm = {0};
    long before = -1, after = -1;
    int chid = -1, rcvid = -1, detach_rc = -2, reply_rc = -2, pulse = -2;
    bool sender = false, early = false, ended = false, settled;
    pthread_t st;

    if (kstats_quiet(-1, &used_key, &before, 1) != 0 ||
        !test_chan_open(RTMUX_FLG_CHF_UNBLOCK, &chid, &s.coid)) {
        test_fail(name, "no kstats sample or no channel");
        return;
    }
    sender = pthread_create(&st, NULL, detach_sender, &s) == 0;
    if (sender) {
        test_receive_within(DETACH_WINDOW_WAIT_NS);
        rcvid = msg_receive(chid, &m, sizeof m, NULL);
    }
    if (rcvid > 0 && test_thread_blocked(st, STATE_REPLY)) {
        detach_rc = __connect_detach((uint64_t) s.coid);
        test_receive_within(DETACH_WINDOW_WAIT_NS);
        pulse = msg_receive(chid, &pm, sizeof pm, NULL);
        early = atomic_load(&s.done) != 0;
        reply_rc = msg_reply(rcvid, 0, &m, 1);
        ended = test_wait_flag(&s.done, 1, 1000) == 1;
    } else if (rcvid > 0) {
        (void) msg_reply(rcvid, 0, &m, 1);
    }
    (void) channel_destroy(chid);
    if (sender)
        (void) pthread_join(st, NULL);
    settled = kstats_wait(-1, used_key, before, 0, &after) == 0;
    snprintf(detail, sizeof detail,
             "rcvid %d, detach rc=%d, pulse %d code %d, ended before the "
             "reply %d, reply rc=%d, ended %d send rc=%d errno=%d; %s %ld "
             "before %ld after",
             rcvid, detach_rc, pulse, pm.n.code, early, reply_rc, ended, s.rc,
             s.err, used_key, before, after);
    printf("  INFO  detach window: %s\n", detail);
    check(rcvid > 0 && detach_rc == 0 && pulse == 0 &&
              pm.n.code == _NOTIFICATION_CODE_UNBLOCK && !early &&
              reply_rc == 0 && ended && s.rc == 0 && settled &&
              after == before,
          name, detail);
}

int detach_window(void)
{
    struct inject_serve srv = {.pid = -1, .to = -1, .from = -1};

    if (sysconf(_SC_NPROCESSORS_ONLN) < 2 ||
        inject_run("alloc-status", NULL, NULL) != 0)
        return TC_EXIT_SKIP;
    if (inject_serve_start(&srv) != 0) {
        test_fail("detach window fixture", "the inject helper did not start");
        return 0;
    }
    if (test_pin_mask(~CONN_TEARDOWN_HELD_MASK) != 0) {
        test_fail("detach window fixture", "this thread could not be pinned");
        goto out;
    }
    detach_window_case(&srv, "detach-preempt", "restarted", false);
    detach_window_case(&srv, "detach-preempt", "restarted", true);
    detach_window_case(&srv, "detach", "held", false);
    detach_window_case(&srv, "detach", "held", true);
    detach_window_midway(&srv, false);
    detach_window_midway(&srv, true);
    detach_window_killed(&srv, false);
    detach_window_killed(&srv, true);
    detach_window_killed_midway(&srv, false, false);
    detach_window_killed_midway(&srv, true, false);
    detach_window_killed_midway(&srv, false, true);
    detach_window_killed_midway(&srv, true, true);
    detach_window_missed(&srv, false, false);
    detach_window_missed(&srv, true, false);
    detach_window_missed(&srv, false, true);
    detach_reply_unblock();
    detach_window_diverted(&srv);
out:
    inject_serve_stop(&srv);
    (void) inject_run("stall-detach", "2147483647", "1"); /* disarm */
    (void) inject_run("stall-detach-preempt", "2147483647", "1");
    (void) inject_run("stall-detach-woke", "2147483647", "1");
    (void) inject_run("stall-send-pick", "2147483647", "0");
    (void) test_pin_mask(~0U);
    return 0;
}

/* A connection whose client process is gone. The server is this process; a
 * child is its client. The last client reference goes without a disconnect
 * notice (the channel has no CHF_DISCONNECT), so the connection stays in this
 * process's chancons, named by the scoid and the rcvids of its messages, after
 * the child's process is freed. A CONFIG_DEBUG_INJECT kernel poisons the
 * freed process soul and holds it (POISON_PROCESS): a ConnectClientInfo or an
 * rcvid lookup that still went through the connection's client pointer then
 * loads poison, and a write into it is found when the soul is released.
 */
#define CLIENT_GONE_WAIT_NS 5000000000ULL
#define CLIENT_GONE_POISON_MS 10000

/* Child for --client-gone. mode "close": one message, then close the
 * connection and exit. mode "sender": a thread's message on connection A stays
 * unanswered while the main thread, on connection B, first waits for a reply,
 * then closes A and sends again, so A's only reference is the blocked
 * thread's when the parent kills this process.
 */
struct client_gone_send {
    int coid;
    char byte;
};

static void *client_gone_sender(void *arg)
{
    struct client_gone_send *s = arg;
    char rep = 0;

    (void) msg_send(s->coid, &s->byte, 1, &rep, 1);
    return NULL;
}

int client_gone_child(const char *pid_arg, const char *chid_arg,
                      const char *mode)
{
    pid_t srv = (pid_t) atoi(pid_arg);
    int chid = atoi(chid_arg);
    char rep = 0, req;
    int a = connect_attach(0, srv, chid, 0, RTMUX_FLG_COF_NOSHARE);
    static struct client_gone_send s;
    pthread_t t;

    if (a == -1)
        return 2;
    if (!strcmp(mode, "close")) {
        req = 'c';
        if (msg_send(a, &req, 1, &rep, 1) != 0)
            return 3;
        return __connect_detach((uint64_t) a) == 0 ? 0 : 4;
    }

    int b = connect_attach(0, srv, chid, 0, RTMUX_FLG_COF_NOSHARE);

    if (b == -1)
        return 2;
    s.coid = a;
    s.byte = '1';
    if (pthread_create(&t, NULL, client_gone_sender, &s) != 0)
        return 5;
    req = '2';
    if (msg_send(b, &req, 1, &rep, 1) != 0)
        return 3;
    if (__connect_detach((uint64_t) a) != 0)
        return 4;
    req = '3';
    (void) msg_send(b, &req, 1, &rep, 1); /* killed while it waits */
    return 6;
}

/* Wait for the poisoned soul of the child to be held: its process freed. */
static bool client_gone_freed(void)
{
    for (int i = 0; i < CLIENT_GONE_POISON_MS / 50; i++) {
        if (inject_run("poison-status", NULL, NULL) == 0)
            return true;
        sleep_ms(50);
    }
    return false;
}

static void client_gone_case(const char *mode)
{
    char pidarg[16], chidarg[16], modearg[16], detail[224], name[96];
    char *argv[] = {"syscall_testing", "--client-gone-child", pidarg, chidarg,
                    modearg, NULL};
    struct _msg_info info, kept = {0};
    struct _client_info ci;
    int chid, rcvid, kept_rcvid = -1, second = -1, rc, err, irc, ierr;
    int got = 0, status = -1;
    bool killed = false, exited, freed;
    pid_t pid = -1;
    union {
        char c;
        struct _notification n;
    } m;
    bool sender = strcmp(mode, "close") != 0;

    snprintf(name, sizeof name, "client gone (%s)", mode);
    /* sender: CHF_UNBLOCK keeps the thread on A reply-blocked when the child
     * closes A (the server is sent an unblock notice instead), so A's last
     * reference is that thread's until the child is killed.
     */
    chid = channel_create(sender ? RTMUX_FLG_CHF_UNBLOCK : 0);
    if (chid == -1) {
        test_fail(name, strerror(errno));
        return;
    }
    snprintf(pidarg, sizeof pidarg, "%d", (int) getpid());
    snprintf(chidarg, sizeof chidarg, "%d", chid);
    snprintf(modearg, sizeof modearg, "%s", mode);
    rc = posix_spawn(&pid, "/bin/syscall_testing", NULL, NULL, argv, NULL);
    if (rc != 0) {
        test_fail(name, strerror(rc));
        (void) channel_destroy(chid);
        return;
    }
    snprintf(pidarg, sizeof pidarg, "%d", (int) pid);
    if (inject_run("poison-process", pidarg, NULL) != 0) {
        snprintf(detail, sizeof detail, "%s: poison arm refused", name);
        test_fail(detail, "inject poison-process");
        goto out;
    }

    /* close: one message. sender: '1' and '2' in either order, '2' answered
     * only once '1' is in (the child closes A when '2' returns), then '3'.
     */
    while (got < (sender ? 3 : 1)) {
        test_receive_within(CLIENT_GONE_WAIT_NS);
        memset(&info, 0, sizeof info);
        rcvid = msg_receive(chid, &m, sizeof m, &info);
        if (rcvid == 0)
            continue; /* the unblock notice for A: left unanswered */
        if (rcvid < 0 || info.pid != pid) {
            snprintf(detail, sizeof detail, "rcvid=%d errno=%d pid=%d want %d",
                     rcvid, errno, (int) info.pid, (int) pid);
            test_fail(name, detail);
            goto out;
        }
        got++;
        if (m.c == 'c') {
            (void) msg_reply(rcvid, 0, &m.c, 1);
            kept = info;
            kept_rcvid = rcvid;
        } else if (m.c == '1') {
            kept = info; /* left reply-blocked on connection A */
            kept_rcvid = rcvid;
        } else if (m.c == '2') {
            second = rcvid;
        }
        if (second > 0 && kept_rcvid > 0) {
            (void) msg_reply(second, 0, &m.c, 1);
            second = -1;
        }
    }
    if (kept_rcvid <= 0) {
        test_fail(name, "the client's message on its first connection never "
                        "came");
        goto out;
    }

    /* sender: '3' came after the close of A, so A's last reference is the
     * blocked thread's: its message still names a live client. Kill it there,
     * so the exit drops that reference.
     */
    if (sender) {
        struct _msg_info still;

        if (msg_info(kept_rcvid, &still) != 0) {
            snprintf(detail, sizeof detail,
                     "%s: the thread on the closed connection is not blocked "
                     "on it (errno %d)",
                     name, errno);
            test_fail(detail, "msg_info");
            goto out;
        }
        if (kill(pid, SIGKILL) != 0) {
            test_fail(name, strerror(errno));
            goto out;
        }
    }
    killed = test_waitpid(pid, &status) == pid;
    /* close: the child closes A and exits 0; anything else is its failure. */
    exited = sender || (WIFEXITED(status) && WEXITSTATUS(status) == 0);
    freed = killed && exited && client_gone_freed();
    if (!freed) {
        snprintf(detail, sizeof detail,
                 "%s: the client's process was not freed (reaped %d, status "
                 "%#x)",
                 name, killed, status);
        test_fail(detail, exited ? "no poisoned soul held"
                                 : "the client did not exit cleanly");
        goto out;
    }

    /* The connection is still the server's, with no client. */
    errno = 0;
    rc = connect_client_info(kept.scoid, &ci, 0);
    err = errno;
    errno = 0;
    irc = msg_info(kept_rcvid, &info);
    ierr = errno;
    snprintf(detail, sizeof detail,
             "ConnectClientInfo rc=%d errno=%d, msg_info rc=%d errno=%d", rc,
             err, irc, ierr);
    snprintf(name, sizeof name,
             "client gone (%s): the connection names no client", mode);
    check(rc == -1 && err == ESRCH && irc == -1 && ierr == ESRCH, name, detail);

    /* Nothing wrote to the freed process. */
    snprintf(name, sizeof name, "client gone (%s): freed process unwritten",
             mode);
    check(inject_run("poison-release", NULL, NULL) == 0, name,
          "no poisoned soul was held");
out:
    if (pid > 0 && !killed) {
        (void) kill(pid, SIGKILL);
        (void) test_waitpid(pid, NULL);
    }
    (void) inject_run("poison-release", NULL, NULL);
    if (kept.scoid)
        (void) __connect_detach((uint64_t) kept.scoid);
    (void) channel_destroy(chid);
}

/* --client-gone: the two last drops that leave no notice, (a) a live client's
 * close and (b) a dying sender's reference after a sibling's close.
 * Return value: TC_EXIT_SKIP without fault injection, else 0.
 */
int client_gone(void)
{
    if (inject_run("alloc-status", NULL, NULL) != 0)
        return TC_EXIT_SKIP;
    client_gone_case("close");
    client_gone_case("sender");
    return 0;
}

/* --remote-pin: a connect attach to a remote node reads the remote IPC
 * service's process and pins it. A CONFIG_DEBUG_INJECT kernel holds the
 * attach between the read and the pin (STALL_REMOTE_PIN) while the service, a
 * child, is killed and reaped; the hold ends early if the service's soul is
 * freed (POISON_PROCESS holds it poisoned). The attach's kernel call is an
 * RCU-sched read section all that time, and the exit and the destroy wait out
 * grace periods before they free the process: the grace-period waits must
 * find the held hart (RCU_STALL_WAITS), the soul must still be allocated when
 * the hold ends, and nothing may write to it after it is freed. The waits are
 * counted on every hart, so a wait in the exit's thread or channel teardown
 * counts as well as the destroy's: the test shows that the process outlives
 * the attach, not which grace period keeps it.
 */
#define REMOTE_PIN_HOLD_MS "3000"
#define REMOTE_PIN_HART 2
#define REMOTE_PIN_NODE 1

/* Child for --remote-pin and --attach-races: register as the remote IPC
 * service, then tell the parent with a message. --remote-pin never answers it;
 * --attach-races does, and the child destroys the service channel and reports
 * the result in a second message, which is never answered.
 */
int remote_pin_service_child(const char *pid_arg, const char *chid_arg)
{
    char pidarg[16], req = 'r', rep = 0;
    int coid, svc;

    snprintf(pidarg, sizeof pidarg, "%d", (int) getpid());
    if (inject_run("grant-cap", pidarg, "ipc") != 0)
        return 2;
    if ((svc = channel_create(RTMUX_FLG_CHF_NET_MSG)) == -1)
        return 3;
    coid = connect_attach(0, (pid_t) atoi(pid_arg), atoi(chid_arg), 0, 0);
    if (coid == -1)
        return 4;
    if (msg_send(coid, &req, 1, &rep, 1) != 0) /* killed while it waits */
        return 5;
    req = channel_destroy(svc) == 0 ? 'd' : 'f';
    (void) msg_send(coid, &req, 1, &rep, 1);
    return 5;
}

/* An attach for a thread held inside it: attach (nd, pid, chid, index). */
struct held_attach {
    uint32_t nd;
    pid_t pid;
    int chid;
    unsigned index;
    int coid, err;
    atomic_int done;
};

static void *held_attacher(void *arg)
{
    struct held_attach *a = arg;

    /* Held on its own hart, away from this process's other threads. */
    if (test_pin_mask(1u << REMOTE_PIN_HART) != 0) {
        a->coid = -1;
        a->err = errno;
        atomic_store(&a->done, 1);
        return NULL;
    }
    errno = 0;
    a->coid = connect_attach(a->nd, a->pid, a->chid, a->index, 0);
    a->err = a->coid == -1 ? errno : 0;
    atomic_store(&a->done, 1);
    return NULL;
}

int remote_pin_window(void)
{
    static struct held_attach a;
    char pidarg[16], chidarg[16], detail[224];
    char *argv[] = {"syscall_testing", "--remote-pin-service", pidarg, chidarg,
                    NULL};
    struct stall_watch w = {.pid = -1, .events = -1, .release = -1};
    struct _msg_info info;
    pthread_t t;
    bool have_attacher = false, have_watch = false, held = false;
    bool killed = false, reaped = false;
    int chid, rcvid, rc, seen = -1, waits = -1;
    pid_t pid = -1;
    char buf = 0;

    if (sysconf(_SC_NPROCESSORS_ONLN) <= REMOTE_PIN_HART ||
        inject_run("alloc-status", NULL, NULL) != 0)
        return TC_EXIT_SKIP;
    /* Everything but the held attach runs on hart 0, so nothing this test
     * waits for is queued behind the hold.
     */
    if (test_pin_mask(1u) != 0 || (chid = channel_create(0)) == -1) {
        test_fail("remote pin window fixture", strerror(errno));
        return 0;
    }
    snprintf(pidarg, sizeof pidarg, "%d", (int) getpid());
    snprintf(chidarg, sizeof chidarg, "%d", chid);
    if ((rc = posix_spawn(&pid, "/bin/syscall_testing", NULL, NULL, argv,
                          NULL)) != 0) {
        test_fail("remote pin window spawn", strerror(rc));
        pid = -1;
        goto out;
    }
    test_receive_within(CLIENT_GONE_WAIT_NS);
    memset(&info, 0, sizeof info);
    rcvid = msg_receive(chid, &buf, sizeof buf, &info);
    if (rcvid <= 0 || info.pid != pid || buf != 'r') {
        snprintf(detail, sizeof detail, "rcvid=%d errno=%d pid=%d want %d",
                 rcvid, errno, (int) info.pid, (int) pid);
        test_fail("remote pin window service registered", detail);
        goto out;
    }
    snprintf(detail, sizeof detail, "%d", (int) pid);
    if (inject_run("poison-process", detail, NULL) != 0 ||
        inject_run("stall-remote-pin", pidarg, REMOTE_PIN_HOLD_MS) != 0 ||
        inject_rcu_stall_waits_all(true) < 0) {
        test_fail("remote pin window fixture", "arm failed");
        goto out;
    }
    /* Watched with a spin: the hold may be on the hart that expires timers,
     * so nothing may sleep until it is seen.
     */
    if (stall_watch_start_spin(&w, "remote-pin") != 0) {
        test_fail("remote pin window fixture", "the site watch did not start");
        goto out;
    }
    have_watch = true;
    a = (struct held_attach) {.nd = REMOTE_PIN_NODE, .pid = pid, .chid = 1};
    if (pthread_create(&t, NULL, held_attacher, &a) != 0) {
        test_fail("remote pin window fixture", "pthread_create failed");
        goto out;
    }
    have_attacher = true;

    /* Inside the hold: kill the service and reap it. Its exit and destroy
     * wait for the held attach before they free it, so these return once the
     * hold has ended.
     */
    held = stall_watch_go(&w) == 0 && stall_watch_entered(&w);
    /* The attach still held as the kill goes: the teardown overlaps it. The
     * kill itself returns only after the hold, as the service's exit waits
     * for a grace period.
     */
    if (held && !atomic_load(&a.done) && kill(pid, SIGKILL) == 0) {
        killed = true;
        reaped = test_waitpid(pid, NULL) == pid;
    }
    stall_watch_release(&w);
    (void) pthread_join(t, NULL);
    have_attacher = false;
    stall_watch_finish(&w);
    have_watch = false;
    if (a.coid != -1)
        (void) __connect_detach((uint64_t) a.coid);
    seen = inject_run("remote-pin-seen", NULL, NULL);
    waits = inject_rcu_stall_waits_all(false);
    snprintf(detail, sizeof detail,
             "hold taken %d, killed in the hold %d, reaped %d, grace-period "
             "waits that "
             "found the hold %d, attach coid %d errno %d, service process at "
             "the hold's end: %s",
             held, killed, reaped, waits, a.coid, a.err,
             seen == 1 ? "allocated" : seen == 2 ? "freed" : "not seen");
    printf("  INFO  remote pin window: %s\n", detail);
    check(held && killed && reaped && waits > 0 && seen == 1,
          "a remote attach held before its pin keeps the service process",
          detail);
    check(reaped && client_gone_freed() &&
              inject_run("poison-release", NULL, NULL) == 0,
          "the service process freed after the remote attach is unwritten",
          "no poisoned soul held, or the service was not reaped");
    if (reaped)
        pid = -1;
out:
    if (have_watch)
        stall_watch_release(&w);
    if (have_attacher) {
        (void) pthread_join(t, NULL);
        if (a.coid != -1)
            (void) __connect_detach((uint64_t) a.coid);
    }
    if (have_watch)
        stall_watch_finish(&w);
    (void) inject_run("stall-remote-pin", "2147483647", "1"); /* disarm */
    if (pid > 0) {
        (void) kill(pid, SIGKILL);
        (void) test_waitpid(pid, NULL);
    }
    (void) inject_run("poison-release", NULL, NULL);
    (void) channel_destroy(chid);
    return 0;
}

/* --attach-races: connect attaches racing a destroy of their channel, and the
 * release of a virtual connection's hold on its master.
 *
 * A CONFIG_DEBUG_INJECT kernel holds an attach to a global channel, and one to
 * a remote node, after the channel was found and before the locks it publishes
 * its connection under (STALL_ATTACH_PUBLISH), while the channel is destroyed.
 * Either destroy gets as far as its grace period, which waits for the held
 * attach; the attach must then fail and leave no connection.
 */
#define ATTACH_RACE_HOLD_MS "1000"

/* Another quality of service: the same node as RTMUX_LOCAL_NODE to
 * RTMUX_NODE_CMP, which compares the low 16 bits.
 */
#define ATTACH_RACE_QOS_NODE 0x10000U


static void attach_global_destroy(void)
{
    static const char *const name =
        "an attach held while its global channel is destroyed fails";
    static struct held_attach a;
    struct stall_watch w = {.pid = -1, .events = -1, .release = -1};
    char pidarg[16], detail[224];
    long before = -1, after = -1;
    int gch, held = 0, rc = -1, err = 0, waits, settled;
    pthread_t t;

    snprintf(pidarg, sizeof pidarg, "%d", (int) getpid());
    if (kstats_quiet(-1, &used_key, &before, 1) != 0 ||
        (gch = channel_create(RTMUX_FLG_CHF_GLOBAL)) == -1) {
        test_fail(name, "no kstats sample or no global channel");
        return;
    }
    a = (struct held_attach) {
        .pid = getpid(), .chid = gch, .index = RTMUX_SIDE_CHANNEL, .coid = -1};
    if (inject_rcu_stall_waits_all(true) < 0 ||
        inject_run("stall-attach-publish", pidarg, ATTACH_RACE_HOLD_MS) != 0 ||
        stall_watch_start_spin(&w, "attach-publish") != 0 ||
        pthread_create(&t, NULL, held_attacher, &a) != 0) {
        test_fail(name, "arm, watch or attacher failed");
        stall_watch_finish(&w);
        (void) inject_run("stall-attach-publish", "2147483647",
                          "1"); /* disarm */
        (void) channel_destroy(gch);
        return;
    }

    /* The destroy returns once the hold has run out: it waits for the held
     * attach before it frees the channel.
     */
    held = stall_watch_go(&w) == 0 && stall_watch_entered(&w);
    errno = 0;
    rc = channel_destroy(gch);
    err = rc == -1 ? errno : 0;
    (void) pthread_join(t, NULL);
    stall_watch_finish(&w);
    waits = inject_rcu_stall_waits_all(false);
    if (a.coid != -1)
        (void) __connect_detach((uint64_t) a.coid);
    settled = kstats_wait(-1, used_key, before, 0, &after);
    snprintf(detail, sizeof detail,
             "hold taken %d, destroy rc %d errno %d, grace-period waits that "
             "found the hold %d, attach coid %d errno %d; %s %ld before, %ld "
             "after",
             held, rc, err, waits, a.coid, a.err, used_key, before,
             after);
    check(held && rc == 0 && waits > 0 && a.coid == -1 && a.err == ESRCH &&
              settled == 0 && after == before,
          name, detail);
}

static void attach_remote_destroy(void)
{
    static const char *const name =
        "a remote attach held while the service channel is destroyed fails";
    static struct held_attach a;
    struct stall_watch w = {.pid = -1, .events = -1, .release = -1};
    char pidarg[16], chidarg[16], detail[224];
    char *argv[] = {"syscall_testing", "--remote-pin-service", pidarg, chidarg,
                    NULL};
    int chid, rcvid, held = 0, replied = -1, waits, again = -1;
    bool gp_waited = false;
    char buf = 0, report = 0;
    struct _msg_info info;
    pid_t pid = -1;
    pthread_t t;

    if ((chid = channel_create(0)) == -1) {
        test_fail(name, strerror(errno));
        return;
    }
    snprintf(pidarg, sizeof pidarg, "%d", (int) getpid());
    snprintf(chidarg, sizeof chidarg, "%d", chid);
    if (posix_spawn(&pid, "/bin/syscall_testing", NULL, NULL, argv, NULL) !=
        0) {
        test_fail(name, "the service did not start");
        pid = -1;
        goto out;
    }
    test_receive_within(CLIENT_GONE_WAIT_NS);
    rcvid = msg_receive(chid, &buf, sizeof buf, &info);
    if (rcvid <= 0 || buf != 'r') {
        test_fail(name, "the service did not register");
        goto out;
    }
    a = (struct held_attach) {
        .nd = REMOTE_PIN_NODE, .pid = pid, .chid = 1, .coid = -1};
    if (inject_rcu_stall_waits_all(true) < 0 ||
        inject_run("stall-attach-publish", pidarg, ATTACH_RACE_HOLD_MS) != 0 ||
        stall_watch_start_spin(&w, "attach-publish") != 0 ||
        pthread_create(&t, NULL, held_attacher, &a) != 0) {
        test_fail(name, "arm, watch or attacher failed");
        stall_watch_finish(&w);
        goto out;
    }
    held = stall_watch_go(&w) == 0 && stall_watch_entered(&w);

    /* The service destroys its channel. Once the destroy has unpublished it,
     * its grace period waits for the held attach: the watcher, already
     * running, says when a grace-period wait has found the hold, counted from
     * the reply on. Then let the attach go on. A fixed 400 ms stood in for
     * this, which a loaded host could pass before the destroy got there.
     */
    held = held && stall_watch_rcu_reset(&w);
    replied = msg_reply(rcvid, 0, NULL, 0);
    gp_waited = held && replied == 0 && stall_watch_rcu_waited(&w);
    stall_watch_release(&w);
    (void) pthread_join(t, NULL);
    stall_watch_finish(&w);
    test_receive_within(CLIENT_GONE_WAIT_NS);
    again = msg_receive(chid, &report, sizeof report, NULL);
    waits = inject_rcu_stall_waits_all(false);
    if (a.coid != -1)
        (void) __connect_detach((uint64_t) a.coid);
    snprintf(detail, sizeof detail,
             "hold taken %d, reply %d, seen in its grace period %d, destroy "
             "report %c, grace-period waits that found the hold %d, attach "
             "coid %d errno %d",
             held, replied, gp_waited, again > 0 ? report : '-', waits, a.coid,
             a.err);
    check(held && replied == 0 && gp_waited && again > 0 && report == 'd' &&
              waits > 0 && a.coid == -1 &&
              (a.err == EAGAIN || a.err == EREMOTE),
          name, detail);
out:
    (void) inject_run("stall-attach-publish", "2147483647", "1"); /* disarm */
    if (pid > 0) {
        (void) kill(pid, SIGKILL);
        (void) test_waitpid(pid, NULL);
    }
    (void) channel_destroy(chid);
}

/* An alias (a second quality of service of one connection) gives up its hold on
 * the master with its own last detach, whichever of the two closes first and
 * whether or not the channel is still there.
 */
enum { ALIAS_FIRST, ALIAS_AFTER_DESTROY, ALIAS_NOTICE, ALIAS_CASES };

static void attach_alias_release(int which)
{
    static const char *const names[ALIAS_CASES] = {
        "closing a virtual connection and then its master frees both",
        "virtual connections of a destroyed channel are freed as they close",
        "the last close of a virtual connection tells a disconnect channel"};
    const char *name = names[which];
    struct _notification n;
    struct _msg_info info;
    long before = -1, after = -1;
    int chid, m = -1, alias = -1, first = -1, second = -1, rc = 0;
    int notice = -1, early = 0, settled, made;
    struct _server_info mi = {0}, ai = {0};
    long both = -1;
    char detail[192];

    if (kstats_quiet(-1, &used_key, &before, 1) != 0 ||
        (chid = channel_create(which == ALIAS_NOTICE ? RTMUX_FLG_CHF_DISCONNECT
                                                     : 0)) == -1) {
        test_fail(name, "no kstats sample or no channel");
        return;
    }
    m = connect_attach(0, getpid(), chid, RTMUX_SIDE_CHANNEL, 0);
    alias = connect_attach(ATTACH_RACE_QOS_NODE, getpid(), chid,
                           RTMUX_SIDE_CHANNEL, 0);
    if (m == -1 || alias == -1 || alias == m) {
        test_fail(name, "attach failed or shared the master's slot");
        goto out;
    }

    /* Two connections that share one server connection id: the second is a
     * virtual connection of the first, not another reference to it.
     */
    made = kstats_wait(-1, used_key, before + 2, 0, &both) == 0 &&
           connect_server_info(0, (uint64_t) m, &mi) == m &&
           connect_server_info(0, (uint64_t) alias, &ai) == alias &&
           mi.scoid == ai.scoid;
    if (which == ALIAS_AFTER_DESTROY) {
        rc = channel_destroy(chid);
        chid = -1;
    }
    first = __connect_detach((uint64_t) (which == ALIAS_FIRST ? alias : m));
    if (which == ALIAS_NOTICE) {
        /* The alias still holds the master: no notice yet. */
        test_receive_within(100000000ULL);
        early = msg_receive(chid, &n, sizeof n, &info) == 0;
    }
    second = __connect_detach((uint64_t) (which == ALIAS_FIRST ? m : alias));
    m = alias = -1;
    if (which == ALIAS_NOTICE) {
        test_receive_within(CLIENT_GONE_WAIT_NS);
        notice = msg_receive(chid, &n, sizeof n, &info) == 0 &&
                 n.code == _NOTIFICATION_CODE_DISCONNECT;
        if (notice == 1)
            (void) __connect_detach((uint64_t) (unsigned) n.scoid);
    }
    if (chid != -1) {
        rc = channel_destroy(chid);
        chid = -1;
    }
    settled = kstats_wait(-1, used_key, before, 0, &after);
    snprintf(detail, sizeof detail,
             "virtual %d (%ld attached), detach %d %d, destroy %d, early "
             "notice %d, notice %d; %s %ld before, %ld after",
             made, both, first, second, rc, early, notice, used_key,
             before, after);
    check(made && first == 0 && second == 0 && rc == 0 && !early &&
              (which != ALIAS_NOTICE || notice == 1) && settled == 0 &&
              after == before,
          name, detail);
out:
    if (alias != -1 && alias != m)
        (void) __connect_detach((uint64_t) alias);
    if (m != -1)
        (void) __connect_detach((uint64_t) m);
    if (chid != -1)
        (void) channel_destroy(chid);
}

int attach_races(void)
{
    if (sysconf(_SC_NPROCESSORS_ONLN) <= REMOTE_PIN_HART ||
        inject_run("alloc-status", NULL, NULL) != 0)
        return TC_EXIT_SKIP;
    for (int which = 0; which < ALIAS_CASES; which++)
        attach_alias_release(which);
    if (test_pin_mask(1u) != 0) {
        test_fail("attach races fixture", strerror(errno));
        return 0;
    }
    attach_global_destroy();
    attach_remote_destroy();
    (void) test_pin_mask(~0U);
    return 0;
}

/* --attach-souls: a new connection's soul, and a new channel's, are taken
 * before the vector locks. A CONFIG_DEBUG_INJECT kernel makes the next
 * allocation from the pool grow it first and reports how many kspinlocks the
 * grow ran under (SOUL_GROW_CHECK): none. A failed allocation instead
 * (FAIL_NEXT_ALLOC) gives the error and leaves the slots and the pool's count
 * as they were: the next attach or create takes the slot it would have.
 * Return value: TC_EXIT_SKIP without fault injection, else 0.
 */
/* A side channel: a descriptor would be inherited by the inject helpers
 * spawned meanwhile, whose start-up would then wait on this channel.
 */
static int attach_souls_new(bool is_channel, int chid)
{
    return is_channel ? channel_create(0)
                      : connect_attach(0, getpid(), chid, RTMUX_SIDE_CHANNEL,
                                       RTMUX_FLG_COF_NOSHARE);
}

/* Undo attach_souls_new; nothing for -1. */
static void attach_souls_drop(bool is_channel, int id)
{
    if (id != -1)
        (void) (is_channel ? channel_destroy(id)
                           : __connect_detach((uint64_t) id));
}

static void attach_souls_pool(const char *pool, bool is_channel, int chid)
{
    char pidarg[16], key[48], detail[224], name[96];
    const char *keyp = key;
    long before = -1, after = -1;
    int id, probe = -1, rc, err = 0, again = -1, st = -1, kst = -1, kfd;
    bool ok = false;

    snprintf(pidarg, sizeof pidarg, "%d", (int) getpid());
    snprintf(key, sizeof key, "soul.%s.used", pool);

    /* The grow, with the pool made to look empty. */
    rc = inject_run("soul-grow", pool, pidarg);
    id = rc == 0 ? attach_souls_new(is_channel, chid) : -1;
    st = inject_run("soul-grow-status", NULL, NULL);
    snprintf(detail, sizeof detail, "arm %d, id %d, status %d (0: no lock, "
             "4: under a lock, 5: no memory)", rc, id, st);
    snprintf(name, sizeof name, "%s soul grows outside the vector locks",
             pool);
    check(id != -1 && st == 0, name, detail);
    attach_souls_drop(is_channel, id);
    id = -1;

    /* The failure: where the next one goes, before and after. The pool's
     * count is system-wide, so another process's allocation between the two
     * readings shows as a change: up to three tries, each armed before its
     * first reading (the arm's own helper process comes and goes first).
     * The stats file is open beforehand: opening it there would take the
     * failing connection itself.
     */
    kfd = open("/sys/kstats", O_RDONLY | O_CLOEXEC);
    for (int tries = 0; kfd >= 0 && tries < 3; tries++) {
        attach_souls_drop(is_channel, again); /* a retry's; id is -1 */
        probe = attach_souls_new(is_channel, chid);
        attach_souls_drop(is_channel, probe);
        rc = inject_run("fail-alloc", pool, pidarg);
        kst = kstats_quiet(kfd, &keyp, &before, 1);
        errno = 0;
        id = attach_souls_new(is_channel, chid);
        err = errno;
        kst |= kstats_quiet(kfd, &keyp, &after, 1);
        st = inject_run("alloc-status", "consumed", NULL);
        again = attach_souls_new(is_channel, chid);
        /* The failed attach may have reaped the probe's connection, which no
         * notice left for the next attach to the server (connect_reclaim_dead),
         * or some it deferred earlier: the count may fall, never rise.
         */
        ok = rc == 0 && id == -1 && err == (is_channel ? EAGAIN : ENFILE) &&
             st == 0 && kst == 0 && after <= before &&
             before - after <= (is_channel ? 0 : 8) && probe != -1 &&
             again == probe;
        if (ok || rc != 0 || id != -1 || st != 0)
            break;
    }
    snprintf(detail, sizeof detail,
             "arm %d, failed id %d errno %d (consumed %d), %s %ld before and "
             "%ld after (read %d), next id %d then %d",
             rc, id, err, st == 0, key, before, after, kst == 0, probe, again);
    snprintf(name, sizeof name,
             "%s alloc failure leaves the slots and count from growing", pool);
    check(ok, name, detail);
    if (kfd >= 0)
        (void) close(kfd);
    attach_souls_drop(is_channel, id);
    attach_souls_drop(is_channel, again);
}

int attach_souls(void)
{
    int chid;

    if (inject_run("alloc-status", NULL, NULL) != 0)
        return TC_EXIT_SKIP;
    if ((chid = channel_create(0)) == -1) {
        test_fail("attach souls fixture", strerror(errno));
        return 0;
    }
    attach_souls_pool("connect", false, chid);
    attach_souls_pool("channel", true, chid);
    (void) channel_destroy(chid);
    return 0;
}

/* --attach-held-grace: an attach that reaps dead connections must not wait for
 * a grace period a hart held with interrupts off keeps from ending.
 *
 * Detached connections of a plain channel stay in its server's slots until a
 * later attach reaps them (connect_reclaim_dead), and their souls are freed
 * after a grace period. This process attaches ATTACH_HELD_DROPS connections to
 * a channel of its own and detaches them, which leaves more of them to reap
 * than the kernel lets wait for a grace period, and has a helper hold
 * ATTACH_HELD_HART with interrupts off for ATTACH_HELD_MS. A thread there makes
 * kernel calls in a loop, so the hold mostly lands inside one, which no grace
 * period can then end before (one that lands in user mode holds none). The next
 * attach, from another hart, reaps them and is timed: an attach that waits for
 * the grace period takes the rest of the hold, which ATTACH_HELD_LIMIT_NS lies
 * far below. A trial counts when the loop on the held hart has stood still for
 * ATTACH_HELD_STILL_NS before the attach, at least ATTACH_HELD_LEFT_NS of the
 * hold is left when the attach starts (counted from the loop's last move, so a
 * thread descheduled until late in the hold cannot pass an attach that waits
 * out its end), and a grace-period wait on this thread's hart found the held
 * hart pending during the hold (the kernel's count of such waits,
 * INJECT_OP_RCU_STALL_WAITS): a hold that landed in user mode, or a loop that
 * only stood still as it was descheduled, holds up no grace period, and the
 * attach would be fast on any kernel. Once the hold is over, the reaped souls
 * and the slots must be given back within ATTACH_HELD_RECOVER_MS, as further
 * attaches reap. The helper is started beforehand and the hold asked of it
 * without waiting: a process spawned or reaped during the hold would wait it
 * out.
 * Return value: TC_EXIT_SKIP without four harts and fault injection, else 0.
 */
#define ATTACH_HELD_DROPS 16
#define ATTACH_HELD_HART 2
#define ATTACH_HELD_MS 50
#define ATTACH_HELD_TRIALS 6
#define ATTACH_HELD_LIMIT_NS 10000000L /* the attach's bound */
#define ATTACH_HELD_STILL_NS 2000000L /* a loop this still is held */
#define ATTACH_HELD_LEFT_NS 20000000L  /* hold left at the attach, at least */
#define ATTACH_HELD_RECOVER_MS 2000
#define ATTACH_HELD_MAIN_HART 1 /* this thread's hart */
#define ATTACH_HELD_HELPER_MASK 8U /* the inject helper's */

struct attach_held_loop {
    atomic_ulong count;
    atomic_int stop, unpinned;
};

static void *attach_held_spin(void *arg)
{
    struct attach_held_loop *l = arg;

    if (test_pin_mask(1U << ATTACH_HELD_HART) != 0)
        atomic_store(&l->unpinned, 1);
    while (!atomic_load_explicit(&l->stop, memory_order_relaxed)) {
        (void) sched_yield();
        atomic_fetch_add_explicit(&l->count, 1, memory_order_relaxed);
    }
    return NULL;
}

static long attach_held_now_ns(void)
{
    struct timespec ts;

    (void) clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000000000L + ts.tv_nsec;
}

/* Wait, up to limit_ns, until the loop's count stays put for
 * ATTACH_HELD_STILL_NS (still) or moves (!still); true if it did. With still,
 * *last is when the count last moved, at or before the hold began.
 */
static bool attach_held_wait(struct attach_held_loop *l, bool still,
                             long limit_ns, long *last)
{
    long start = attach_held_now_ns(), since = start, now;
    unsigned long seen = atomic_load(&l->count), c;

    while ((now = attach_held_now_ns()) - start < limit_ns) {
        c = atomic_load(&l->count);
        if (!still && c != seen)
            return true;
        if (c != seen) {
            seen = c;
            since = now;
        } else if (still && now - since >= ATTACH_HELD_STILL_NS) {
            *last = since;
            return true;
        }
    }
    return false;
}

static int attach_held_attach(int chid)
{
    return connect_attach(0, getpid(), chid, RTMUX_SIDE_CHANNEL,
                          RTMUX_FLG_COF_NOSHARE);
}

/* One trial: the attach's time in ns, -1 when the hold could not be set up, was
 * not seen before the attach, had less than ATTACH_HELD_LEFT_NS left at it or
 * held up no grace period on this hart, -2 on a failed attach (one of the
 * drops' included). moved says the held hart ran again before the attach
 * returned.
 */
static long attach_held_trial(struct inject_serve *srv,
                              struct attach_held_loop *l,
                              int chid,
                              bool *moved)
{
    char line[64], stat[48];
    int coids[ATTACH_HELD_DROPS], coid, n = 0, waits;
    unsigned long c0, c1;
    long t0, t1, start = 0, left = 0, rc = -1;

    *moved = false;
    for (; n < ATTACH_HELD_DROPS; n++)
        if ((coids[n] = attach_held_attach(chid)) == -1)
            break;
    for (int i = n; i > 0;)
        (void) __connect_detach((uint64_t) coids[--i]);
    /* Fewer drops may leave too few to reap for the grace period. */
    if (n < ATTACH_HELD_DROPS)
        return -2;
    if (!attach_held_wait(l, false, 1000000000L, NULL))
        return -1;
    snprintf(stat, sizeof stat, "rcu-stall-waits %d reset",
             ATTACH_HELD_MAIN_HART);
    if (inject_serve_stat(srv, stat, "rcu-stall-waits=") < 0)
        return -1;
    snprintf(line, sizeof line, "spin-irqoff %d %d\n", ATTACH_HELD_HART,
             ATTACH_HELD_MS);
    inject_serve_send(srv, line);
    if (attach_held_wait(l, true, ATTACH_HELD_MS * 1000000L / 2, &start)) {
        c0 = atomic_load(&l->count);
        t0 = attach_held_now_ns();
        /* The hold began at start or later, so it ends no earlier than this. */
        left = start + ATTACH_HELD_MS * 1000000L - t0;
        coid = attach_held_attach(chid);
        t1 = attach_held_now_ns();
        c1 = atomic_load(&l->count);
        if (coid == -1)
            rc = -2;
        else {
            (void) __connect_detach((uint64_t) coid);
            rc = left >= ATTACH_HELD_LEFT_NS ? t1 - t0 : -1;
            *moved = c0 != c1;
        }
    }
    /* The hold's status line, then the loop running again. */
    if (!inject_serve_line(srv, line, sizeof line) || atoi(line) != 0)
        rc = rc == -2 ? rc : -1;
    (void) attach_held_wait(l, false, 4L * ATTACH_HELD_MS * 1000000L, NULL);
    waits = inject_serve_stat(srv, stat, "rcu-stall-waits=");
    if (rc >= 0 && waits <= 0)
        rc = -1;
    return rc;
}

int attach_held_grace(void)
{
    const char *name = "an attach that reaps does not wait for a held hart";
    struct inject_serve srv = {.pid = -1, .to = -1, .from = -1};
    struct attach_held_loop l = {0};
    char detail[256];
    size_t len = 0;
    long before = -1, after = -1, ns, worst = -1;
    int chid = -1, coid = -1, kfd = -1, valid = 0, failed = 0, waited;
    bool measured = false;
    pthread_t spinner;
    bool have_spinner = false;

    if (sysconf(_SC_NPROCESSORS_ONLN) < 4 ||
        inject_run("alloc-status", NULL, NULL) != 0)
        return TC_EXIT_SKIP;
    if (inject_serve_start_on(&srv, ATTACH_HELD_HELPER_MASK) != 0) {
        test_fail("attach held grace fixture",
                  "the inject helper did not start");
        return 0;
    }
    if (test_pin_mask(1U << ATTACH_HELD_MAIN_HART) != 0) {
        test_fail("attach held grace fixture",
                  "this thread could not be pinned");
        goto out;
    }
    if ((chid = channel_create(0)) == -1) {
        test_fail("attach held grace fixture", strerror(errno));
        goto out;
    }
    /* Open once: each open would leave a connection of its own to reap. */
    kfd = open("/sys/kstats", O_RDONLY | O_CLOEXEC);
    if (kstats_quiet(kfd, &used_key, &before, 1) != 0) {
        test_fail("attach held grace fixture", "no kstats sample");
        goto out;
    }
    if (pthread_create(&spinner, NULL, attach_held_spin, &l) != 0) {
        test_fail("attach held grace fixture", "pthread_create failed");
        goto out;
    }
    have_spinner = true;
    if (!attach_held_wait(&l, false, 1000000000L, NULL) ||
        atomic_load(&l.unpinned)) {
        test_fail("attach held grace fixture",
                  "the loop on the held hart did not start there");
        goto out;
    }
    /* A first trial, not counted: under QEMU it also pays for translating the
     * paths it runs for the first time.
     */
    {
        bool moved;

        ns = attach_held_trial(&srv, &l, chid, &moved);
        failed += ns == -2;
        len = (size_t) snprintf(detail, sizeof detail, "(first %ld%s) ", ns,
                                moved ? "+" : "");
    }
    for (int i = 0; i < ATTACH_HELD_TRIALS; i++) {
        bool moved;

        ns = attach_held_trial(&srv, &l, chid, &moved);
        if (ns == -2)
            failed++;
        if (ns >= 0) {
            valid++;
            worst = ns > worst ? ns : worst;
        }
        if (len < sizeof detail)
            len += (size_t) snprintf(detail + len, sizeof detail - len,
                                     "%s%ld%s", i ? " " : "", ns,
                                     moved ? "+" : "");
    }
    printf("  INFO  attach held grace: attach ns per trial (-1: hold not "
           "seen or held up no grace period, +: the held hart ran again by "
           "its end) %s; hold %d ms on hart %d\n",
           detail, ATTACH_HELD_MS, ATTACH_HELD_HART);
    if (!valid) {
        test_fail(name, "no trial's hold held up a grace period");
        goto out;
    }
    snprintf(detail, sizeof detail,
             "%d of %d trials held up a grace period; slowest attach %ld ns (limit %ld), "
             "%d attaches failed",
             valid, ATTACH_HELD_TRIALS, worst, ATTACH_HELD_LIMIT_NS, failed);
    check(failed == 0 && worst < ATTACH_HELD_LIMIT_NS, name, detail);

    /* With the hold over, attaches reap the rest and the deferred souls are
     * freed: one connection left, the last attached.
     */
    for (waited = 0; waited <= ATTACH_HELD_RECOVER_MS; waited += 10) {
        if (coid != -1)
            (void) __connect_detach((uint64_t) coid);
        coid = attach_held_attach(chid);
        measured = kstats_quiet(kfd, &used_key, &after, 1) == 0;
        if (measured && after <= before + 1)
            break;
        sleep_ms(10);
    }
    snprintf(detail, sizeof detail,
             "%s %ld before, %ld after %d ms (one attached, read %d)",
             used_key, before, after, waited, measured);
    check(coid != -1 && measured && after <= before + 1,
          "the reaped connections are freed once the hold is over", detail);
out:
    if (have_spinner) {
        atomic_store(&l.stop, 1);
        (void) pthread_join(spinner, NULL);
    }
    if (coid != -1)
        (void) __connect_detach((uint64_t) coid);
    if (chid != -1)
        (void) channel_destroy(chid);
    if (kfd >= 0)
        (void) close(kfd);
    inject_serve_stop(&srv);
    (void) test_pin_mask(~0U);
    return 0;
}
