/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * prio-loan — a thread's own (base) priority versus priority lent to it.
 *
 * The kernel keeps each thread's base priority (what SchedSet sets) apart from
 * what other threads lend it: a PI-mutex waiter, a PRIO_PROTECT ceiling, the
 * client whose request it serves, or a send queued on its channel. It runs at
 * the maximum, and a loan ending returns it to its base, not to whatever
 * priority it ran at before. See docs/pi-pc-design.md "Base and Effective
 * Priority".
 *
 * Each case reads the priorities of sibling threads with __sched_get(pid 0,
 * tid): sched_priority is the base, sched_curpriority the effective priority.
 * The main thread runs at OBSERVER_PRIO while it polls so it can always look.
 * Every wait is bounded by POLL_MS, so a regression fails a case instead of
 * hanging the suite.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <devctl.h>
#include <devctl/proc.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <semaphore.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/poll.h>
#include <time.h>
#include <unistd.h>
#include <sys/rtmux-core.h>
#include <sys/states.h>
#include <sys/syspage.h>

#include "test-util.h"
#include "test.h"

#define OBSERVER_PRIO 62
#define POLL_MS 3000 /* the longest any wait in a case may take */
#define DEPTH_MAX 64 /* the Kconfig range of CONFIG_PRIO_REPLY_DEPTH */

static int set_fifo(int prio)
{
    struct sched_param sp = {.sched_priority = prio};

    return __sched_set(0, 0, SCHED_FIFO, &sp);
}

/* Effective priority of sibling thread t (base in *base); -1 on error. */
static int prio_of(pthread_t t, int *base)
{
    struct sched_param sp;

    if (__sched_get(0, (int) t, &sp) == -1)
        return -1;
    if (base)
        *base = sp.sched_priority;
    return sp.sched_curpriority;
}

static int self_prio(int *base)
{
    return prio_of(pthread_self(), base);
}

/* Poll t for up to tries ms until its effective priority equals want; returns
 * the last value.
 */
static int wait_prio_n(pthread_t t, int want, int tries)
{
    int cur = -1;

    for (int i = 0; i < tries; i++) {
        cur = prio_of(t, NULL);
        if (cur == want)
            break;
        sleep_ms(1);
    }
    return cur;
}

static int wait_prio(pthread_t t, int want)
{
    return wait_prio_n(t, want, POLL_MS);
}

/* Wait at most POLL_MS for flag; returns whether it was set. */
static bool wait_flag(atomic_int *flag)
{
    for (int i = 0; i < POLL_MS; i++) {
        if (atomic_load_explicit(flag, memory_order_acquire))
            return true;
        sleep_ms(1);
    }
    return atomic_load_explicit(flag, memory_order_acquire) != 0;
}

static void set_flag(atomic_int *flag)
{
    atomic_store_explicit(flag, 1, memory_order_release);
}

static void abs_deadline(struct timespec *ts, long ms)
{
    clock_gettime(CLOCK_REALTIME, ts);
    ts->tv_sec += ms / 1000;
    ts->tv_nsec += (ms % 1000) * 1000000L;
    if (ts->tv_nsec >= 1000000000L) {
        ts->tv_sec++;
        ts->tv_nsec -= 1000000000L;
    }
}

static int pi_mutex_init(pthread_mutex_t *m)
{
    pthread_mutexattr_t attr;

    if (pthread_mutexattr_init(&attr) != EOK ||
        pthread_mutexattr_setprotocol(&attr, PTHREAD_PRIO_INHERIT) != EOK)
        return -1;
    return pthread_mutex_init(m, &attr) == EOK ? 0 : -1;
}

/* A channel and a connection to it in this process. */
static int chan_open(int *chid, int *coid)
{
    *coid = -1;
    *chid = channel_create(0);
    if (*chid == -1)
        return -1;
    *coid = connect_attach(0, getpid(), *chid, RTMUX_SIDE_CHANNEL, 0);
    return *coid == -1 ? -1 : 0;
}

static void chan_close(int chid, int coid)
{
    if (coid != -1)
        (void) __connect_detach((uint64_t) coid);
    if (chid != -1)
        (void) channel_destroy(chid);
}

/* pthread_create, reporting a failure against the case. */
static bool spawn(pthread_t *t, void *(*fn)(void *), void *arg, const char *what)
{
    int rc = pthread_create(t, NULL, fn, arg);

    if (rc != EOK)
        test_fail(what, strerror(rc));
    return rc == EOK;
}

/* A thread that locks a PI mutex at a priority with a timeout (POLL_MS when
 * none is given), records the result, and unlocks.
 */
struct locker {
    pthread_mutex_t *m;
    int prio;
    long timeout_ms;
    atomic_int done;
    int rc;
};

static void *locker_main(void *raw)
{
    struct locker *l = raw;
    struct timespec dl;

    (void) set_fifo(l->prio);
    abs_deadline(&dl, l->timeout_ms ? l->timeout_ms : POLL_MS);
    l->rc = pthread_mutex_timedlock(l->m, &dl);
    if (l->rc == EOK)
        (void) pthread_mutex_unlock(l->m);
    set_flag(&l->done);
    return NULL;
}

/* A client that sends one empty message at a priority, optionally holding a
 * PI mutex across the send, optionally with a REPLY timeout.
 */
struct client {
    int coid;
    int prio;
    pthread_mutex_t *hold; /* NULL: hold nothing */
    long reply_timeout_ms; /* 0: none */
    long send_timeout_ms;  /* 0: none; leaves the send queue when it expires */
    atomic_int done;
    int rc, err;
};

static void *client_main(void *raw)
{
    struct client *c = raw;
    char req = 0, rep = 0;

    (void) set_fifo(c->prio);
    if (c->hold)
        (void) pthread_mutex_lock(c->hold);
    if (c->reply_timeout_ms) {
        uint64_t ns = (uint64_t) c->reply_timeout_ms * 1000000ULL;

        (void) __timer_timeout(CLOCK_MONOTONIC, RTMUX_TIMEOUT_REPLY, NULL, &ns,
                               NULL);
    } else if (c->send_timeout_ms) {
        uint64_t ns = (uint64_t) c->send_timeout_ms * 1000000ULL;

        (void) __timer_timeout(CLOCK_MONOTONIC, RTMUX_TIMEOUT_SEND, NULL, &ns,
                               NULL);
    }
    c->rc = msg_send(c->coid, &req, 1, &rep, 1);
    c->err = errno;
    if (c->hold)
        (void) pthread_mutex_unlock(c->hold);
    set_flag(&c->done);
    return NULL;
}

/* A server that receives one message, flags it, waits for `go`, replies, and
 * records its priorities just after receiving and after the reply.
 */
struct server {
    int chid;
    int base;
    pthread_mutex_t *hold; /* held from before the receive until `go` */
    atomic_int ready, received, go;
    int rcvid, current_rc;
    int prio_recv, prio_unlocked, prio_after, base_after, reply_rc;
};

static void *server_main(void *raw)
{
    struct server *k = raw;
    char buf[1], z = 0;

    (void) set_fifo(k->base);
    if (k->hold)
        (void) pthread_mutex_lock(k->hold);
    set_flag(&k->ready);
    k->rcvid = msg_receive(k->chid, buf, sizeof buf, NULL);
    k->prio_recv = self_prio(NULL);
    set_flag(&k->received);
    (void) wait_flag(&k->go);
    if (k->hold)
        (void) pthread_mutex_unlock(k->hold);
    k->prio_unlocked = self_prio(NULL);
    k->reply_rc = k->rcvid == -1 ? -1 : msg_reply(k->rcvid, 0, &z, 1);
    k->prio_after = self_prio(&k->base_after);
    return NULL;
}

/* Case 1: a server that holds a PI mutex wanted at 50 receives a message at
 * 10. Before the split, the receive overwrote the PI boost with the client's
 * 10. It must stay at >= 50, and after unlock and reply be back at its base.
 */
#define C1_BASE 15

static void test_loan_mutex_and_message(void)
{
    static struct server k;
    pthread_mutex_t m;
    struct locker w = {.m = &m, .prio = 50};
    struct client c = {.prio = 10};
    pthread_t ts, tw, tc;
    int coid = -1;
    char detail[160];

    memset(&k, 0, sizeof k);
    if (pi_mutex_init(&m) != 0 || chan_open(&k.chid, &coid) != 0) {
        test_fail("prio loan: mutex + message setup", strerror(errno));
        return;
    }
    k.base = C1_BASE;
    k.hold = &m;
    c.coid = coid;
    if (!spawn(&ts, server_main, &k, "prio loan: mutex + message server"))
        return;
    (void) wait_flag(&k.ready);
    if (!spawn(&tw, locker_main, &w, "prio loan: mutex + message waiter"))
        return;
    snprintf(detail, sizeof detail, "server at %d, want 50 from the waiter",
             wait_prio(ts, 50));
    check(prio_of(ts, NULL) == 50, "prio loan: PI waiter boosts the server",
          detail);
    if (!spawn(&tc, client_main, &c, "prio loan: mutex + message client"))
        return;
    (void) wait_flag(&k.received);
    snprintf(detail, sizeof detail,
             "server ran at %d after receiving a priority-10 message", k.prio_recv);
    check(k.prio_recv >= 50,
          "prio loan: a message loan does not displace a PI loan", detail);
    set_flag(&k.go);
    (void) pthread_join(ts, NULL);
    (void) pthread_join(tw, NULL);
    (void) pthread_join(tc, NULL);
    snprintf(detail, sizeof detail,
             "after unlock %d (want %d); after reply %d base %d (want %d)",
             k.prio_unlocked, C1_BASE, k.prio_after, k.base_after, C1_BASE);
    check(k.prio_unlocked == C1_BASE && k.prio_after == C1_BASE &&
              k.base_after == C1_BASE,
          "prio loan: server returns to its base after unlock and reply", detail);
    chan_close(k.chid, coid);
    (void) pthread_mutex_destroy(&m);
}

/* Case 2: a priority-60 waiter on a mutex whose owner is REPLY-blocked on a
 * priority-10 server makes that server run at 60. The waiter uses a timeout:
 * when it gives up, the loan leaves the chain and the server falls back to the
 * 20 its client lends, and after the reply to its base.
 */
#define C2_BASE 10

static void test_loan_through_reply(void)
{
    static struct server k;
    pthread_mutex_t m;
    struct client o = {.prio = 20};
    /* The waiter gives up only after the longest the boost check may poll,
     * so a slow host cannot see the timeout before the boost.
     */
    struct locker h = {.m = &m, .prio = 60, .timeout_ms = POLL_MS};
    pthread_t tv, to, th;
    int coid = -1, cur;
    char detail[160];

    memset(&k, 0, sizeof k);
    if (pi_mutex_init(&m) != 0 || chan_open(&k.chid, &coid) != 0) {
        test_fail("prio loan: REPLY propagation setup", strerror(errno));
        return;
    }
    k.base = C2_BASE;
    o.coid = coid;
    o.hold = &m;
    if (!spawn(&tv, server_main, &k, "prio loan: REPLY propagation server"))
        return;
    (void) wait_flag(&k.ready);
    if (!spawn(&to, client_main, &o, "prio loan: REPLY propagation client"))
        return;
    (void) wait_flag(&k.received);
    cur = wait_prio(tv, 20);
    snprintf(detail, sizeof detail, "server at %d, want 20 from its client", cur);
    check(cur == 20, "prio loan: server runs at its client's priority", detail);

    if (!spawn(&th, locker_main, &h, "prio loan: REPLY propagation waiter"))
        return;
    cur = wait_prio(tv, 60);
    snprintf(detail, sizeof detail,
             "server at %d, want 60 from the waiter on its client's mutex", cur);
    check(cur == 60, "prio loan: PI boost propagates through REPLY", detail);

    (void) wait_flag(&h.done);
    cur = wait_prio(tv, 20);
    snprintf(detail, sizeof detail,
             "server at %d after the waiter timed out (rc %d), want 20", cur, h.rc);
    check(cur == 20 && h.rc == ETIMEDOUT,
          "prio loan: a timed-out waiter's loan leaves the REPLY chain", detail);

    set_flag(&k.go);
    (void) pthread_join(to, NULL);
    (void) pthread_join(tv, NULL);
    (void) pthread_join(th, NULL);
    snprintf(detail, sizeof detail, "after the reply %d base %d, want %d",
             k.prio_after, k.base_after, C2_BASE);
    check(k.prio_after == C2_BASE && k.base_after == C2_BASE,
          "prio loan: the reply ends the client's loan", detail);
    chan_close(k.chid, coid);
    (void) pthread_mutex_destroy(&m);
}

/* Case 3: SchedSet on a boosted thread lowers its base but keeps the effective
 * priority until the loan ends.
 */
struct case3 {
    pthread_mutex_t m;
    atomic_int locked, boosted;
    int base_mid, cur_mid, base_end, cur_end;
};

static void *case3_owner(void *raw)
{
    struct case3 *k = raw;

    (void) set_fifo(30);
    (void) pthread_mutex_lock(&k->m);
    set_flag(&k->locked);
    (void) wait_flag(&k->boosted);
    (void) set_fifo(5);
    k->cur_mid = self_prio(&k->base_mid);
    (void) pthread_mutex_unlock(&k->m);
    k->cur_end = self_prio(&k->base_end);
    return NULL;
}

static void test_schedset_keeps_loan(void)
{
    static struct case3 k;
    struct locker w = {.prio = 50};
    pthread_t to, tw;
    char detail[160];

    memset(&k, 0, sizeof k);
    if (pi_mutex_init(&k.m) != 0) {
        test_fail("prio loan: SchedSet setup", "mutex init");
        return;
    }
    w.m = &k.m;
    if (!spawn(&to, case3_owner, &k, "prio loan: SchedSet owner"))
        return;
    (void) wait_flag(&k.locked);
    if (!spawn(&tw, locker_main, &w, "prio loan: SchedSet waiter"))
        return;
    (void) wait_prio(to, 50);
    set_flag(&k.boosted);
    (void) pthread_join(to, NULL);
    (void) pthread_join(tw, NULL);
    snprintf(detail, sizeof detail,
             "boosted: base %d cur %d (want 5, 50); after unlock: base %d cur %d "
             "(want 5, 5)",
             k.base_mid, k.cur_mid, k.base_end, k.cur_end);
    check(k.base_mid == 5 && k.cur_mid == 50 && k.base_end == 5 && k.cur_end == 5,
          "prio loan: SchedSet lowers the base, the loan holds until it ends",
          detail);
    (void) pthread_mutex_destroy(&k.m);
}

/* Case 4: a cycle through IPC. X holds M and is REPLY-blocked on Y; Y then
 * locks M. Y can never be granted M, and the walk that would boost X comes
 * back to Y through X's REPLY. The walk reads the IPC links without a common
 * lock, so it cannot tell this cycle from one already gone: Y stays queued
 * and its own timeout ends the wait.
 */
struct case4 {
    pthread_mutex_t *m;
    int chid;
    atomic_int ready;
    int rc;
};

static void *case4_server(void *raw)
{
    struct case4 *k = raw;
    char buf[1], z = 0;
    struct timespec dl;
    int rcvid;

    (void) set_fifo(15);
    set_flag(&k->ready);
    rcvid = msg_receive(k->chid, buf, sizeof buf, NULL);
    abs_deadline(&dl, 1000);
    k->rc = pthread_mutex_timedlock(k->m, &dl);
    if (k->rc == EOK)
        (void) pthread_mutex_unlock(k->m);
    if (rcvid != -1)
        (void) msg_reply(rcvid, 0, &z, 1);
    return NULL;
}

static void test_reply_cycle_deadlock(void)
{
    static struct case4 k;
    pthread_mutex_t m;
    struct client x = {.prio = 20};
    pthread_t ty, tx;
    int coid = -1;
    char detail[96];

    memset(&k, 0, sizeof k);
    if (pi_mutex_init(&m) != 0 || chan_open(&k.chid, &coid) != 0) {
        test_fail("prio loan: REPLY cycle setup", strerror(errno));
        return;
    }
    k.m = &m;
    x.coid = coid;
    x.hold = &m;
    if (!spawn(&ty, case4_server, &k, "prio loan: REPLY cycle server"))
        return;
    (void) wait_flag(&k.ready);
    if (!spawn(&tx, client_main, &x, "prio loan: REPLY cycle client"))
        return;
    (void) pthread_join(ty, NULL);
    (void) pthread_join(tx, NULL);
    snprintf(detail, sizeof detail, "lock returned %d, want ETIMEDOUT (%d)",
             k.rc, ETIMEDOUT);
    check(k.rc == ETIMEDOUT,
          "prio loan: a mutex/REPLY cycle waits until the lock times out",
          detail);
    chan_close(k.chid, coid);
    (void) pthread_mutex_destroy(&m);
}

/* Case 4b: a cycle of mutexes alone. O holds M0 and waits on M1; the caller
 * holds M1 and locks M0. The cycle holds when the walk looks again under the
 * lock its links are written under, so the lock fails with EDEADLK.
 */
struct case4b {
    pthread_mutex_t m0, m1;
    atomic_int holds_m0;
    int rc;
};

static void *case4b_owner(void *raw)
{
    struct case4b *k = raw;
    struct timespec dl;

    if (pthread_mutex_lock(&k->m0) != EOK)
        return NULL;
    set_flag(&k->holds_m0);
    abs_deadline(&dl, 10 * POLL_MS); /* outlasts a slow host's setup */
    k->rc = pthread_mutex_timedlock(&k->m1, &dl);
    if (k->rc == EOK)
        (void) pthread_mutex_unlock(&k->m1);
    (void) pthread_mutex_unlock(&k->m0);
    return NULL;
}

static void test_mutex_cycle_deadlock(void)
{
    static struct case4b k;
    pthread_t to;
    struct timespec dl;
    int rc;
    char detail[96];

    memset(&k, 0, sizeof k);
    k.rc = -1;
    if (pi_mutex_init(&k.m0) != 0 || pi_mutex_init(&k.m1) != 0 ||
        pthread_mutex_lock(&k.m1) != EOK) {
        test_fail("prio loan: mutex cycle setup", "PI mutex init or lock");
        return;
    }
    if (!spawn(&to, case4b_owner, &k, "prio loan: mutex cycle owner")) {
        (void) pthread_mutex_unlock(&k.m1);
        return;
    }
    (void) wait_flag(&k.holds_m0);
    if (!test_thread_blocked(to, STATE_MUTEX)) {
        test_fail("prio loan: mutex cycle setup", "owner did not wait on M1");
        rc = -1;
    } else {
        /* Timed, so a regression fails the case instead of hanging the suite. */
        abs_deadline(&dl, POLL_MS);
        rc = pthread_mutex_timedlock(&k.m0, &dl);
        if (rc == EOK)
            (void) pthread_mutex_unlock(&k.m0);
    }
    (void) pthread_mutex_unlock(&k.m1);
    (void) pthread_join(to, NULL);
    snprintf(detail, sizeof detail,
             "lock returned %d, want EDEADLK (%d); owner's lock %d", rc,
             EDEADLK, k.rc);
    check(rc == EDEADLK && k.rc == EOK,
          "prio loan: a cycle of mutexes alone returns EDEADLK", detail);
    (void) pthread_mutex_destroy(&k.m0);
    (void) pthread_mutex_destroy(&k.m1);
}

/* Case 5: the REPLY depth bound. A client holding M sends down a chain of
 * depth + 1 servers (depth = CONFIG_PRIO_REPLY_DEPTH, from /sys/kstats). A
 * waiter on M reaches the first `depth` of them; the last keeps the priority
 * it had, and the walk is counted in /sys/kstats.
 */
#define C5_BASE 5

struct case5 {
    int n;
    int chid[DEPTH_MAX + 1];
    int coid[DEPTH_MAX + 1];
    pthread_t tid[DEPTH_MAX + 1];
    atomic_int idx;
    atomic_int last_received, go;
};

static void *case5_server(void *raw)
{
    struct case5 *k = raw;
    int i = atomic_fetch_add(&k->idx, 1);
    char buf[1], z = 0, rep = 0;
    int rcvid;

    (void) set_fifo(C5_BASE);
    rcvid = msg_receive(k->chid[i], buf, sizeof buf, NULL);
    if (i + 1 < k->n) {
        (void) msg_send(k->coid[i + 1], &z, 1, &rep, 1);
    } else {
        set_flag(&k->last_received);
        (void) wait_flag(&k->go);
    }
    if (rcvid != -1)
        (void) msg_reply(rcvid, 0, &z, 1);
    return NULL;
}

static void test_reply_depth_bound(void)
{
    static struct case5 k;
    pthread_mutex_t m;
    struct client c0 = {.prio = 10};
    /* Waits out both polls below (boost, then overflow count). */
    struct locker h = {.m = &m, .prio = 60, .timeout_ms = 2 * POLL_MS};
    pthread_t th0, th;
    long depth = kstats_value("prio.reply_depth");
    long before, after;
    int reached = 0, last = -1, started = 0;
    bool in_receive = true, client = false;
    char detail[224];

    memset(&k, 0, sizeof k);
    if (depth < 1 || depth > DEPTH_MAX) {
        test_fail("prio loan: REPLY depth setup", "no prio.reply_depth in /sys/kstats");
        return;
    }
    k.n = (int) depth + 1;
    if (pi_mutex_init(&m) != 0) {
        test_fail("prio loan: REPLY depth setup", "mutex init");
        return;
    }
    for (int i = 0; i < k.n; i++) {
        if (chan_open(&k.chid[i], &k.coid[i]) != 0) {
            test_fail("prio loan: REPLY depth setup", strerror(errno));
            return;
        }
    }
    for (int i = 0; i < k.n; i++) {
        /* One at a time, so server i is the thread created i-th. */
        if (!spawn(&k.tid[i], case5_server, &k, "prio loan: REPLY depth server"))
            break;
        started++;
        for (int t = 0; t < POLL_MS && atomic_load(&k.idx) <= i; t++)
            sleep_ms(1);
        /* In its receive, so the chain's sends find it there. */
        if (!test_thread_blocked(k.tid[i], STATE_RECEIVE)) {
            in_receive = false;
            break;
        }
    }
    c0.coid = k.coid[0];
    c0.hold = &m;
    if (started == k.n && in_receive)
        client = spawn(&th0, client_main, &c0, "prio loan: REPLY depth client");
    if (client && wait_flag(&k.last_received)) {
        before = kstats_value("prio.reply_depth_overflow");
        if (spawn(&th, locker_main, &h, "prio loan: REPLY depth waiter")) {
            bool waiting;

            (void) wait_prio(k.tid[depth - 1], 60);
            /* The walk counts the overflow where it stops: once the count
             * rose, nothing more is lent down the chain.
             */
            after = kstats_value("prio.reply_depth_overflow");
            for (int t = 0; t < POLL_MS && before >= 0 && after <= before; t++) {
                sleep_ms(1);
                after = kstats_value("prio.reply_depth_overflow");
            }
            for (int i = 0; i < depth; i++) {
                if (prio_of(k.tid[i], NULL) == 60)
                    reached++;
            }
            last = prio_of(k.tid[k.n - 1], NULL);
            waiting = !atomic_load(&h.done);
            snprintf(detail, sizeof detail,
                     "%d of %ld servers within the bound at 60; server %d at %d "
                     "(want 10); overflows %ld -> %ld; waiter %s",
                     reached, depth, k.n, last, before, after,
                     waiting ? "waiting" : "gone before the reads");
            check(waiting && reached == depth && last == 10 && before >= 0 &&
                      after > before,
                  "prio loan: REPLY propagation stops at CONFIG_PRIO_REPLY_DEPTH",
                  detail);
            /* The chain's end lets the client unlock: the waiter takes M. */
            set_flag(&k.go);
            (void) wait_flag(&h.done);
            (void) pthread_join(th, NULL);
        }
        set_flag(&k.go);
        (void) pthread_join(th0, NULL);
    } else {
        test_fail("prio loan: REPLY depth chain", "the chain did not form");
        set_flag(&k.go);
        /* Servers still in their receive, and the client or a server still in
         * its send, wait on a channel: destroying them fails those with ESRCH.
         */
        for (int i = 0; i < k.n; i++) {
            chan_close(k.chid[i], k.coid[i]);
            k.chid[i] = k.coid[i] = -1;
        }
        if (client)
            (void) pthread_join(th0, NULL);
    }
    for (int i = 0; i < started; i++)
        (void) pthread_join(k.tid[i], NULL);
    for (int i = 0; i < k.n; i++)
        chan_close(k.chid[i], k.coid[i]);
    (void) pthread_mutex_destroy(&m);
}

/* Case 6: a client that leaves REPLY by timeout. Its loan ends with its
 * departure: the unblock path drops the server's REPLY loan, so the server is
 * back at its base within a tick, not at its next reply or receive; that reply
 * then fails with ESRCH.
 */
#define C6_BASE 5

static void test_loan_after_client_timeout(void)
{
    static struct server k;
    struct client c = {.prio = 40, .reply_timeout_ms = 100};
    pthread_t ts, tc;
    int coid = -1, during = -1;
    char detail[192];

    memset(&k, 0, sizeof k);
    if (chan_open(&k.chid, &coid) != 0) {
        test_fail("prio loan: client timeout setup", strerror(errno));
        return;
    }
    k.base = C6_BASE;
    c.coid = coid;
    if (!spawn(&ts, server_main, &k, "prio loan: client timeout server"))
        return;
    (void) wait_flag(&k.ready);
    if (!spawn(&tc, client_main, &c, "prio loan: client timeout client"))
        return;
    (void) wait_flag(&k.received);
    (void) wait_flag(&c.done);
    /* Within a tick of the timeout; a few more for another hart's IPI. */
    during = wait_prio_n(ts, C6_BASE, 5);
    set_flag(&k.go);
    (void) pthread_join(ts, NULL);
    (void) pthread_join(tc, NULL);
    snprintf(detail, sizeof detail,
             "received at %d (want 40); client rc %d errno %d (want ETIMEDOUT); "
             "server %d within 5 ms of the timeout (want %d), reply rc %d, then "
             "%d base %d",
             k.prio_recv, c.rc, c.err, during, C6_BASE, k.reply_rc,
             k.prio_after, k.base_after);
    check(k.prio_recv == 40 && c.rc == -1 && c.err == ETIMEDOUT &&
              during == C6_BASE && k.reply_rc == -1 &&
              k.prio_after == C6_BASE && k.base_after == C6_BASE,
          "prio loan: a timed-out client's loan ends with the timeout", detail);
    chan_close(k.chid, coid);
}

/* Case 7: a server that names no current client with msg_current(0) has no
 * request to serve, so the loan its client lent ends at once.
 */
static void *case7_server(void *raw)
{
    struct server *k = raw;
    char buf[1], z = 0;

    (void) set_fifo(k->base);
    set_flag(&k->ready);
    k->rcvid = msg_receive(k->chid, buf, sizeof buf, NULL);
    k->prio_recv = self_prio(NULL);
    set_flag(&k->received);
    k->current_rc = msg_current(0);
    k->prio_unlocked = self_prio(NULL);
    set_flag(&k->go);
    k->reply_rc = k->rcvid == -1 ? -1 : msg_reply(k->rcvid, 0, &z, 1);
    k->prio_after = self_prio(&k->base_after);
    return NULL;
}

#define C7_BASE 5

static void test_loan_ends_at_msg_current_zero(void)
{
    static struct server k;
    struct client c = {.prio = 40, .reply_timeout_ms = POLL_MS};
    pthread_t ts, tc;
    int coid = -1;
    char detail[160];

    memset(&k, 0, sizeof k);
    if (chan_open(&k.chid, &coid) != 0) {
        test_fail("prio loan: msg_current(0) setup", strerror(errno));
        return;
    }
    k.base = C7_BASE;
    c.coid = coid;
    if (!spawn(&ts, case7_server, &k, "prio loan: msg_current(0) server"))
        return;
    (void) wait_flag(&k.ready);
    if (!spawn(&tc, client_main, &c, "prio loan: msg_current(0) client"))
        return;
    (void) wait_flag(&k.go);
    (void) pthread_join(ts, NULL);
    (void) pthread_join(tc, NULL);
    snprintf(detail, sizeof detail,
             "received at %d (want 40), %d after msg_current(0) (want %d), "
             "reply rc %d",
             k.prio_recv, k.prio_unlocked, C7_BASE, k.reply_rc);
    check(k.current_rc == 0 && k.prio_recv == 40 && k.prio_unlocked == C7_BASE,
          "prio loan: msg_current(0) ends the client's loan", detail);
    chan_close(k.chid, coid);
}

#define BUSY_SPIN_PRIO 55

/* A thread that takes another server's request over with msg_current. The
 * handoff queues the previous server's settle on the caller's hart, and the
 * msg_current return must run it: the next call, which returns the same way,
 * already finds the previous server back at its base.
 */
struct taker {
    struct server *from;
    pthread_t previous;
    int rc, prio_at_return, reply_rc;
};

static void *taker_main(void *raw)
{
    struct taker *t = raw;
    char z = 0;

    /* Above the client, so the loan taken over leaves this priority alone. */
    (void) set_fifo(BUSY_SPIN_PRIO);
    t->rc = msg_current(t->from->rcvid);
    t->prio_at_return = prio_of(t->previous, NULL);
    t->reply_rc = msg_reply(t->from->rcvid, 0, &z, 1);
    return NULL;
}

static void test_loan_handoff_settles_at_return(void)
{
    static struct server s;
    struct taker t = {
        .from = &s, .rc = -1, .prio_at_return = -1, .reply_rc = -1};
    struct client c = {.prio = 40};
    pthread_t ts, tt, tc;
    bool have_server, have_client = false;
    int coid = -1;
    char detail[160];

    memset(&s, 0, sizeof s);
    s.base = 10;
    if (chan_open(&s.chid, &coid) != 0) {
        test_fail("prio loan: handoff settle setup", strerror(errno));
        chan_close(s.chid, coid);
        return;
    }
    c.coid = coid;
    have_server = spawn(&ts, server_main, &s, "handoff server");
    if (have_server && wait_flag(&s.ready))
        have_client = spawn(&tc, client_main, &c, "handoff client");
    if (have_client && wait_flag(&s.received)) {
        t.previous = ts;
        if (spawn(&tt, taker_main, &t, "handoff taker"))
            (void) pthread_join(tt, NULL);
    }
    /* A client no taker answered, and a server still waiting in receive, are
     * released by the channel destroy. The server may still be reading s.chid.
     */
    bool destroyed = t.reply_rc != 0;
    if (destroyed)
        (void) channel_destroy(s.chid);
    if (have_client)
        (void) pthread_join(tc, NULL);
    set_flag(&s.go);
    if (have_server)
        (void) pthread_join(ts, NULL);
    snprintf(detail, sizeof detail,
             "received at %d (want 40), %d right after msg_current (want %d), "
             "msg_current %d, reply %d",
             s.prio_recv, t.prio_at_return, s.base, t.rc, t.reply_rc);
    check(
        t.rc == 0 && t.reply_rc == 0 && s.prio_recv == c.prio &&
            t.prio_at_return == s.base,
        "prio loan: msg_current settles the previous server before it returns",
        detail);
    chan_close(destroyed ? -1 : s.chid, coid);
}

/* Wait for flag without entering the kernel, spinning on the time counter, so
 * the caller keeps its hart from anything below its priority. Returns false
 * after five seconds without the flag, a watchdog.
 */
static bool busy_wait(atomic_int *flag)
{
    uint64_t start, now;
    uint64_t limit = 5 * SYSPAGE_ENTRY(qtime)->cycles_per_sec;

    __asm__ volatile("rdtime %0" : "=r"(start));
    do {
        if (atomic_load_explicit(flag, memory_order_acquire))
            return true;
        __asm__ volatile("rdtime %0" : "=r"(now));
    } while (now - start < limit);
    return false;
}

/* Case 9: a server whose msg_current names a rcvid that is no client fails, but
 * it has still given up the client it served before: the loan that client lent
 * ends with the failed call (K29). The server replies to the old rcvid
 * afterwards, which still reaches the client.
 */
#define C9_BASE 5
#define C9_BAD_RCVID 0x7ffffff

struct c9 {
    struct server k;
    int rc, err;
};

static void *case9_server(void *raw)
{
    struct c9 *c = raw;
    struct server *k = &c->k;
    char buf[1], z = 0;

    (void) set_fifo(k->base);
    set_flag(&k->ready);
    k->rcvid = msg_receive(k->chid, buf, sizeof buf, NULL);
    k->prio_recv = self_prio(NULL);
    set_flag(&k->received);
    c->rc = msg_current(C9_BAD_RCVID);
    c->err = errno;
    k->prio_unlocked = self_prio(NULL);
    k->reply_rc = k->rcvid == -1 ? -1 : msg_reply(k->rcvid, 0, &z, 1);
    set_flag(&k->go);
    return NULL;
}

static void test_loan_ends_at_failed_msg_current(void)
{
    static struct c9 c9;
    struct client c = {.prio = 40, .reply_timeout_ms = POLL_MS};
    pthread_t ts, tc;
    int coid = -1;
    char detail[192];

    memset(&c9, 0, sizeof c9);
    if (chan_open(&c9.k.chid, &coid) != 0) {
        test_fail("prio loan: failed msg_current setup", strerror(errno));
        return;
    }
    c9.k.base = C9_BASE;
    c.coid = coid;
    if (!spawn(&ts, case9_server, &c9, "prio loan: failed msg_current server"))
        return;
    (void) wait_flag(&c9.k.ready);
    if (!spawn(&tc, client_main, &c, "prio loan: failed msg_current client"))
        return;
    (void) wait_flag(&c9.k.go);
    (void) pthread_join(ts, NULL);
    (void) pthread_join(tc, NULL);
    snprintf(detail, sizeof detail,
             "received at %d (want 40), %d after the failed msg_current "
             "(want %d), call rc %d errno %d, reply rc %d, client rc %d",
             c9.k.prio_recv, c9.k.prio_unlocked, C9_BASE, c9.rc, c9.err,
             c9.k.reply_rc, c.rc);
    check(c9.k.prio_recv == 40 && c9.rc == -1 && c9.k.prio_unlocked == C9_BASE &&
              c9.k.reply_rc == 0 && c.rc == 0,
          "prio loan: a failed msg_current ends the old client's loan", detail);
    chan_close(c9.k.chid, coid);
}

/* Case 8: a client that leaves REPLY by timeout while its server is itself
 * REPLY-blocked on a second server. The first server, not running, falls back
 * to its base, and the second one, which was lent the first one's priority, to
 * what the first one now has: the departed client's settle follows the chain
 * (K29). With a fault-injection kernel it also checks where that work ran:
 * deferred settles in thread context, none inside the departure that runs in
 * timer context.
 */
#define C8_BASE_A 10
#define C8_BASE_B 5

struct c8 {
    struct server a, b;
    int coid_b;
    atomic_int a_sent;
};

static void *c8_server_a(void *raw)
{
    struct c8 *k = raw;
    char buf[1], req = 0, rep = 0, z = 0;

    (void) set_fifo(k->a.base);
    set_flag(&k->a.ready);
    k->a.rcvid = msg_receive(k->a.chid, buf, sizeof buf, NULL);
    k->a.prio_recv = self_prio(NULL);
    set_flag(&k->a.received);
    set_flag(&k->a_sent);
    k->a.reply_rc = msg_send(k->coid_b, &req, 1, &rep, 1);
    if (k->a.rcvid != -1)
        (void) msg_reply(k->a.rcvid, 0, &z, 1);
    return NULL;
}

/* With hold_boot, the case's threads keep off the boot hart, where every timer
 * expires, and an idle hold keeps that hart in its idle loop, dispatching
 * nothing, once the timeout has queued the settle there: only the idle loop's
 * own settle can then end the loan in time. Returns false when such a round
 * proved nothing (the timeout came while the boot hart ran a thread, so no
 * hold began) and checked nothing.
 */
static bool run_loan_ends_for_blocked_server(bool need_inject, bool hold_boot)
{
    static struct c8 k;
    struct client c = {.prio = 40, .reply_timeout_ms = 300};
    pthread_t ta, tb, tc;
    int coid_a = -1, coid_b = -1, during = -1, during_b = -1;
    bool inject = inject_run("prio-settle-reset", NULL, NULL) == 0;
    bool proved = !hold_boot, in_hold = true;
    const char *name =
        hold_boot ? "prio loan: a timed-out client's loan ends while the "
                    "timer's hart stays idle"
                  : "prio loan: a timed-out client's loan ends along a "
                    "blocked chain";
    char detail[256];

    if (need_inject && !inject) {
        test_skip("prio loan: settle context", "fault injection unavailable");
        return proved;
    }
    memset(&k, 0, sizeof k);
    if (chan_open(&k.a.chid, &coid_a) != 0 ||
        chan_open(&k.b.chid, &coid_b) != 0) {
        test_fail("prio loan: chained timeout setup", strerror(errno));
        return proved;
    }
    if (hold_boot)
        c.reply_timeout_ms = 1000; /* room for the arm below */
    if (hold_boot && test_pin_mask(~1U) != 0) {
        test_fail(name, "cannot keep off the boot hart");
        goto out;
    }
    k.a.base = C8_BASE_A;
    k.b.base = C8_BASE_B;
    k.coid_b = coid_b;
    c.coid = coid_a;
    if (!spawn(&tb, server_main, &k.b, "prio loan: chained timeout server B"))
        goto out;
    (void) wait_flag(&k.b.ready);
    if (!spawn(&ta, c8_server_a, &k, "prio loan: chained timeout server A"))
        goto out;
    (void) wait_flag(&k.a.ready);
    if (!spawn(&tc, client_main, &c, "prio loan: chained timeout client"))
        goto out;
    (void) wait_flag(&k.b.received);
    /* Armed once the chain has formed, so that only the client's timeout, not
     * a departure during the setup, can begin the hold.
     */
    if (hold_boot && inject_run("prio-settle-hold", "300", NULL) != 0)
        test_fail(name, "the idle hold did not arm");
    (void) wait_flag(&c.done);
    during = wait_prio_n(ta, C8_BASE_A, 5);
    during_b = wait_prio_n(tb, C8_BASE_A, 5);
    set_flag(&k.b.go);
    (void) pthread_join(tb, NULL);
    (void) pthread_join(ta, NULL);
    (void) pthread_join(tc, NULL);
    /* In a hold the settle must have run there, in the idle loop, before the
     * hold ended: once the hold is over a later dispatch would settle it anyway.
     */
    if (hold_boot) {
        proved = inject_run("prio-settle-held", "1", NULL) == 0;
        in_hold = inject_run("prio-settle-hold-settles", "1", NULL) == 0;
    }
    snprintf(detail, sizeof detail,
             "server B at %d while the client waited (want 40); server A %d "
             "within 5 ms of the timeout (want %d); server B then %d (want %d); "
             "client rc %d errno %d%s",
             k.b.prio_recv, during, C8_BASE_A, during_b, C8_BASE_A, c.rc,
             c.err, in_hold ? "" : "; no settle ran during the idle hold");
    if (proved)
        check(k.b.prio_recv == 40 && c.rc == -1 && c.err == ETIMEDOUT &&
                  during == C8_BASE_A && during_b == C8_BASE_A && in_hold,
              name, detail);
    if (inject && !hold_boot) {
        check(inject_run("prio-settle-thread", "1", NULL) == 0,
              "prio loan: the settle after a timeout ran in thread context",
              "no deferred settle ran");
        check(inject_run("prio-settle-departure", "0", NULL) == 0,
              "prio loan: no priority work ran in the departure itself",
              "a priority recomputation ran inside force_ready");
    }
out:
    if (hold_boot) {
        (void) test_pin_mask(~0U);
        (void) inject_run("prio-settle-reset", NULL, NULL); /* disarms it */
    }
    chan_close(k.a.chid, coid_a);
    chan_close(k.b.chid, coid_b);
    return proved;
}

static void test_loan_ends_for_blocked_server(void)
{
    (void) run_loan_ends_for_blocked_server(false, false);
}

/* Case 10: a send queued behind the request a server is serving lends its
 * priority to that server (the pending-send loan). The loan is dropped lazily:
 * a sender that leaves the queue by timeout does not take it back at once, and
 * the server keeps it until its next reply or receive reads the queue head
 * again (docs/pi-pc-design.md "Not followed"). This pins that bound: the loan
 * is there while the send is queued, and it is gone once the server has
 * replied to the request it held. The priority seen between the timeout and
 * the reply is reported, not checked.
 */
#define C10_BASE 5
#define C10_QUEUED_MS 1000 /* long enough to see the loan on a loaded host */

static void test_pending_loan_after_sender_timeout(void)
{
    static struct server k;
    struct client held = {.prio = 10};
    struct client queued = {.prio = 40, .send_timeout_ms = C10_QUEUED_MS};
    pthread_t ts, th, tq;
    int coid = -1, lent = -1, stale = -1;
    char detail[224];

    memset(&k, 0, sizeof k);
    if (chan_open(&k.chid, &coid) != 0) {
        test_fail("prio loan: queued sender timeout setup", strerror(errno));
        return;
    }
    k.base = C10_BASE;
    held.coid = coid;
    queued.coid = coid;
    if (!spawn(&ts, server_main, &k, "prio loan: queued sender server"))
        return;
    (void) wait_flag(&k.ready);
    if (!spawn(&th, client_main, &held, "prio loan: queued sender held client")) {
        set_flag(&k.go);
        return;
    }
    if (!wait_flag(&k.received)) {
        test_fail("prio loan: queued sender setup",
                  "the server did not receive the held request");
    } else if (spawn(&tq, client_main, &queued,
                     "prio loan: queued sender client")) {
        lent = wait_prio_n(ts, 40, C10_QUEUED_MS - 100);
        (void) wait_flag(&queued.done);
        stale = wait_prio_n(ts, 10, 5);
        (void) pthread_join(tq, NULL);
    }
    set_flag(&k.go);
    (void) pthread_join(ts, NULL);
    (void) pthread_join(th, NULL);
    snprintf(detail, sizeof detail,
             "received at %d (want 10); with the send queued %d (want 40); "
             "sender rc %d errno %d (want ETIMEDOUT); %d within 5 ms of the "
             "timeout (10 if dropped at once); after the reply %d base %d "
             "(want %d)",
             k.prio_recv, lent, queued.rc, queued.err, stale, k.prio_after,
             k.base_after, C10_BASE);
    printf("prio loan: pending-send loan %d ms after its sender timed out: %d\n",
           5, stale);
    check(k.prio_recv == 10 && lent == 40 && queued.rc == -1 &&
              queued.err == ETIMEDOUT && k.reply_rc == 0 &&
              k.prio_after == C10_BASE &&
              k.base_after == C10_BASE,
          "prio loan: a timed-out queued send lends no later than the reply",
          detail);
    chan_close(k.chid, coid);
}

/* Measure the fence used by thread_end_orphan_loan against the same loop
 * with only a compiler barrier. Batching amortizes both timer reads. */
static uint64_t loan_fence_batch(bool fence)
{
    struct timespec start, end;
    clock_gettime(CLOCK_MONOTONIC, &start);
    if (fence) {
        for (unsigned i = 0; i < 1000000; ++i)
            __asm__ volatile("fence rw, rw" ::: "memory");
    } else {
        for (unsigned i = 0; i < 1000000; ++i)
            __asm__ volatile("" ::: "memory");
    }
    clock_gettime(CLOCK_MONOTONIC, &end);
    /* A monotonic interval: never negative. */
    return (uint64_t) ((end.tv_sec - start.tv_sec) * 1000000000LL +
                       end.tv_nsec - start.tv_nsec);
}

struct busy_spinner {
    atomic_int start, ready, stop;
    bool watchdog;
};

static void *busy_spinner_main(void *raw)
{
    struct busy_spinner *spin = raw;

    if (test_pin_mask(1U) == 0 && set_fifo(BUSY_SPIN_PRIO) == 0 &&
        wait_flag(&spin->start)) {
        set_flag(&spin->ready);
        spin->watchdog = !busy_wait(&spin->stop);
    }
    return NULL;
}

/* A client leaves REPLY by timeout while a spinner runs on the boot hart, which
 * expires the timeout and queues the server there. The injected sample leaves
 * the preemption sentinel out of the decision for the return of the interrupt
 * that finds the settle queued as the spinner's frame, as after an interrupt
 * that woke nothing: that return reaches the dispatcher only through the queued
 * settle, and without it the server keeps the client's priority while the
 * spinner runs. The kernel prints the delay from the queue to the settle.
 */
void loan_busy_return(void)
{
    static struct server s;
    struct busy_spinner spin = {0};
    struct client c = {.prio = 40, .reply_timeout_ms = 500};
    pthread_t spinner, server, client;
    bool have_spinner = false, have_server = false, have_client = false;
    bool armed = false, destroyed = false, received = false, done = false;
    int coid = -1, during = -1;
    char pid[16], spinner_tid[16], server_tid[16], detail[192];
    struct sched_param saved;
    int policy = __sched_get(0, 0, &saved);

    if (sysconf(_SC_NPROCESSORS_ONLN) < 4) {
        test_skip("prio loan: busy return", "needs four harts");
        return;
    }
    if (policy == -1 || set_fifo(OBSERVER_PRIO) == -1) {
        test_skip("prio loan: busy return",
                  "cannot run the observer at SCHED_FIFO 62");
        return;
    }
    memset(&s, 0, sizeof s);
    s.base = 10;
    if (chan_open(&s.chid, &coid) != 0 || test_pin_mask(4U) != 0) {
        test_fail("prio loan: busy return setup", strerror(errno));
        goto out;
    }
    have_spinner = spawn(&spinner, busy_spinner_main, &spin, "busy spinner");
    if (have_spinner)
        have_server = spawn(&server, server_main, &s, "busy return server");
    if (!have_server)
        goto join;
    if (!wait_flag(&s.ready)) {
        test_fail("prio loan: busy return setup", "the server did not start");
        goto join;
    }
    snprintf(pid, sizeof pid, "%d", (int) getpid());
    snprintf(spinner_tid, sizeof spinner_tid, "%u", (unsigned) spinner);
    snprintf(server_tid, sizeof server_tid, "%u", (unsigned) server);
    armed = inject_run4("busy-settle-arm", pid, spinner_tid, server_tid) == 0;
    if (!armed) {
        test_skip("prio loan: busy return", "fault injection unavailable");
        goto join;
    }
    set_flag(&spin.start);
    if (!wait_flag(&spin.ready))
        goto join;
    c.coid = coid;
    /* The client runs on a hart the observer does not spin on. */
    if (test_pin_mask(8U) != 0)
        goto join;
    have_client = spawn(&client, client_main, &c, "busy return client");
    if (have_client && test_pin_mask(4U) == 0)
        received = wait_flag(&s.received);
    if (received)
        done = busy_wait(&c.done);
    if (done)
        during = wait_prio_n(server, s.base, 20);
join:
    set_flag(&spin.start);
    set_flag(&spin.stop);
    if (have_spinner)
        (void) pthread_join(spinner, NULL);
    if (armed)
        check(inject_run("busy-settle-report", NULL, NULL) == 0,
              "prio loan: a queued settle sends a busy user return to the "
              "dispatcher",
              "no sample, a direct return, or no settle");
    /* A server still waiting in receive is released by the channel destroy.
     * It may still be reading s.chid.
     */
    destroyed = have_server && !atomic_load(&s.received);
    if (destroyed)
        (void) channel_destroy(s.chid);
    set_flag(&s.go);
    if (have_server)
        (void) pthread_join(server, NULL);
    if (have_client)
        (void) pthread_join(client, NULL);
    if (armed) {
        snprintf(detail, sizeof detail,
                 "received at %d, %d with the spinner running (want %d), "
                 "client errno %d, receipt seen %d, client done seen %d, "
                 "spinner watchdog %d",
                 s.prio_recv, during, s.base, c.err, received, done,
                 spin.watchdog);
        check(!spin.watchdog && c.rc == -1 && c.err == ETIMEDOUT &&
                  s.prio_recv == c.prio && during == s.base,
              "prio loan: a REPLY timeout under a busy thread ends the loan",
              detail);
    }
out:
    chan_close(destroyed ? -1 : s.chid, coid);
    (void) test_pin_mask(~0U);
    (void) __sched_set(0, 0, policy, &saved);
}

int loan_settle_context(void)
{
    unsigned idle_rounds = 0;
    if (inject_run("prio-settle-reset", NULL, NULL) != 0) {
        test_skip("prio loan: settle context", "fault injection unavailable");
        return 0;
    }
    for (int i = 0; i < 8; i++) {
        (void) run_loan_ends_for_blocked_server(true, false);
        idle_rounds += inject_run("prio-settle-idle", "1", NULL) == 0;
    }
    check(idle_rounds != 0,
          "prio loan: idle hart drained a deferred settle with interrupts off",
          "no timeout exercised the idle-hart drain");
    /* The boot hart kept idle after the timeout queued the settle there: a
     * timeout taken while it ran some other thread starts no hold; try again.
     */
    if (sysconf(_SC_NPROCESSORS_ONLN) >= 2) {
        int held = 0;

        for (int i = 0; i < 10 && held < 3; i++)
            held += run_loan_ends_for_blocked_server(true, true);
        check(held > 0, "prio loan: an idle hold of the boot hart began",
              "every timeout found the boot hart running a thread");
    }
    for (int i = 0; i < 5; i++) {
        uint64_t first = loan_fence_batch(i & 1);
        uint64_t second = loan_fence_batch(!(i & 1));
        printf("loan departure fence: 1000000 iterations, control %llu ns, fenced %llu ns\n",
               (unsigned long long) ((i & 1) ? second : first),
               (unsigned long long) ((i & 1) ? first : second));
    }
    test_loan_ends_at_msg_current_zero();
    test_loan_ends_at_failed_msg_current();
    return 0;
}

/* K19 and K30: a kcall that lowers the caller below a ready thread and then
 * fails. The status is stored after the body returns, so the caller must not be
 * switched out, or exposed to another hart, before then. A debug-inject kernel
 * fails the next K19_ROUNDS lowering SchedSet calls of this process after they
 * have applied the change, and holds each in the call for a short window with
 * the other harts kicked.
 *
 * Pinned (K19): the caller and a competitor share one hart, so the competitor
 * really runs before the caller returns. Migrating (K30): the competitor is
 * confined to the caller's hart, but the caller may run on every hart; a
 * kernel that put the caller on that hart's ready queue inside the call would
 * let an idle hart resume it with the status unwritten.
 */
#define K19_ROUNDS 1000
#define K19_HIGH 40
#define K19_MID 30
#define K19_LOW 10

static atomic_int k19_ran;

static void *k19_competitor(void *raw)
{
    (void) raw;
    atomic_store_explicit(&k19_ran, 1, memory_order_release);
    return NULL;
}

/* Returns 0 when it ran (the verdict goes through check), or TC_EXIT_SKIP when
 * fault injection or the harts it needs are not available.
 */
static int sched_set_error_run(bool migrate)
{
    struct sched_param saved, low = {.sched_priority = K19_LOW};
    char pidarg[16], count[16], detail[160];
    const char *name = migrate ? "sched_set_error_while_migrating"
                               : "sched_set_error_after_lowering";
    int policy, bad = 0, not_switched = 0, setup = 0;
    long harts = sysconf(_SC_NPROCESSORS_ONLN);
    unsigned mask = 0, all = 0;

    if (inject_run("sched-set-status", NULL, NULL) != 0)
        return TC_EXIT_SKIP;
    if (migrate) {
        if (harts < 2 || harts > 31)
            return TC_EXIT_SKIP;
        all = (1U << harts) - 1U;
    }
    policy = __sched_get(0, 0, &saved);
    RMSK_SET(0, &mask);
    if (policy == -1 || test_pin_mask(mask) == -1 || set_fifo(K19_HIGH) == -1 ||
        (migrate && thread_ctl(RTMUX_TCTL_RUNMASK_GET_AND_SET, &all) == -1)) {
        test_fail(name, strerror(errno));
        return 0;
    }
    snprintf(pidarg, sizeof pidarg, "%d", (int) getpid());
    snprintf(count, sizeof count, "%d", K19_ROUNDS);
    if (inject_run("fail-sched-set", pidarg, count) != 0) {
        test_fail(name, "inject refused to arm");
        goto out;
    }

    for (int i = 0; i < K19_ROUNDS; i++) {
        pthread_t t;
        int rc, err, ran;

        atomic_store_explicit(&k19_ran, 0, memory_order_relaxed);
        if (!condloan_create(&t, K19_MID, k19_competitor, NULL)) {
            setup++;
            break;
        }
        rc = __sched_set(0, 0, RTMUX_SCHED_SETPRIO, &low);
        err = errno;
        ran = atomic_load_explicit(&k19_ran, memory_order_acquire);
        (void) set_fifo(K19_HIGH);
        (void) pthread_join(t, NULL);
        /* The migrating competitor may run on a hart the caller never sees
         * in time; only the pinned run requires that it did.
         */
        if (!ran && !migrate)
            not_switched++;
        if (rc != -1 || err != EINVAL)
            bad++;
    }

    /* The competitor running proves a switch, not that it came before the
     * status write: the trap handler counts each error return that found its
     * caller switched out or its switch still owed.
     */
    if (!migrate && inject_run("sched-set-displaced", count, NULL) != 0)
        not_switched++;
    snprintf(detail, sizeof detail,
             "%d of %d calls lost the error status (%d never switched out, "
             "%d not started)",
             bad, K19_ROUNDS, not_switched, setup);
    check(bad == 0 && not_switched == 0 && setup == 0, name, detail);

out:
    /* Leave no failure armed against this process. */
    (void) inject_run("fail-sched-set", pidarg, "0");
    (void) test_pin_mask(~0U);
    (void) __sched_set(0, 0, policy, &saved);
    return 0;
}

/* mutex_handoff_loan: a PI waiter that has lent its priority to the owner but
 * is not yet queued must still count when the owner hands the mutex on. H holds
 * the mutex and W queues behind it; B then locks at a higher priority, lends it
 * to H, and is held by the debug injection call before it takes the chain lock
 * again. H unlocks meanwhile and W takes the mutex. B then queues, and W must
 * run at B's priority: the loan went to H, which no longer owns the mutex.
 * Needs /bin/inject and four harts; otherwise the case is skipped.
 */
#define MHL_STALL_MS 10000L /* watchdog if the observer exits before release \
                             */
#define MHL_PRIO_H 20
#define MHL_PRIO_W 30
#define MHL_PRIO_B 50

static pthread_mutex_t mhl_mutex;
static atomic_int mhl_h_has;
static atomic_int mhl_h_release;
static atomic_int mhl_w_has;
static atomic_int mhl_w_release;
static atomic_int mhl_b_has;

static void *mhl_owner(void *raw)
{
    bool is_h = raw != NULL;

    (void) test_pin_mask(is_h ? 2U : 8U);
    (void) set_fifo(is_h ? MHL_PRIO_H : MHL_PRIO_W);
    pthread_mutex_lock(&mhl_mutex);
    set_flag(is_h ? &mhl_h_has : &mhl_w_has);
    while (!atomic_load_explicit(is_h ? &mhl_h_release : &mhl_w_release,
                                 memory_order_acquire))
        sleep_ms(1);
    pthread_mutex_unlock(&mhl_mutex);
    return NULL;
}

static void *mhl_late(void *raw)
{
    (void) raw;
    (void) test_pin_mask(4U);
    (void) set_fifo(MHL_PRIO_B);
    pthread_mutex_lock(&mhl_mutex);
    set_flag(&mhl_b_has);
    pthread_mutex_unlock(&mhl_mutex);
    return NULL;
}

struct bound_worker {
    atomic_int go, acquired, done;
    unsigned mask;
    int priority;
};

static void *bound_locker(void *arg)
{
    struct bound_worker *w = arg;
    (void) test_pin_mask(w->mask);
    (void) set_fifo(w->priority);
    while (!atomic_load(&w->go))
        sleep_ms(1);
    pthread_mutex_lock(&mhl_mutex);
    set_flag(&w->acquired);
    while (!atomic_load(&w->done))
        sleep_ms(1);
    pthread_mutex_unlock(&mhl_mutex);
    return NULL;
}

/* How many RCU-sched waits on hart 1, where the threads these cases need to run
 * are pinned, have waited for a hart held in an injected stall, or -1. */
static int rcu_stall_waits(bool reset)
{
    return inject_rcu_stall_waits(1, reset);
}

/* Release the mutex with both waiters bound but neither on the wait queue.
 * The lower-priority waiter takes the free word first and must inherit the
 * other waiter's loan before that waiter resumes its walk. */
static bool mutex_bound_acquire(bool last)
{
    bool spoiled = false;
    struct bound_worker first = {.mask = 2, .priority = MHL_PRIO_W};
    struct bound_worker late = {.mask = 4, .priority = MHL_PRIO_B};
    struct stall_watch a = {.pid = -1}, b = {.pid = -1};
    pthread_t wa, wb;
    bool ha, hb, held = true;
    char pid[16];
    snprintf(pid, sizeof pid, "%d", (int) getpid());
    (void) rcu_stall_waits(true);
    pthread_mutex_lock(&mhl_mutex);
    ha = spawn(&wa, bound_locker, &first, "bound acquire first worker");
    hb = spawn(&wb, bound_locker, &late, "bound acquire late worker");
    if (!ha || !hb || inject_run("stall-lock", pid, "10000") != 0 ||
        inject_run("stall-lock-propagated", pid, "10000") != 0 ||
        stall_watch_start(&a, "lock") != 0 ||
        stall_watch_start(&b, "propagated") != 0)
        goto failed;
    set_flag(&first.go);
    if (!stall_watch_entered(&a)) {
        test_fail("first waiter bound", "lock stall timed out");
        goto out;
    }
    set_flag(&late.go);
    if (!stall_watch_entered(&b)) {
        test_fail("late waiter bound", "propagated stall timed out");
        goto out;
    }
    pthread_mutex_unlock(&mhl_mutex);
    held = false;
    stall_watch_release(&a);
    if (!wait_flag(&first.acquired)) {
        /* Its hart held by a grace-period wait on the stalled one. */
        spoiled = rcu_stall_waits(false) > 0;
        if (!spoiled || last)
            test_fail("first bound waiter acquired",
                      spoiled ? "did not return from mutex lock (a grace-period "
                                "wait held its hart, every try)"
                              : "did not return from mutex lock");
        goto out;
    }
    check(
        wait_prio(wa, MHL_PRIO_B) == MHL_PRIO_B && !atomic_load(&late.acquired),
        "bound acquirer inherits from the remaining bound waiter",
        "new owner did not inherit before the waiter queued");
    goto out;
failed:
    test_fail("bound acquire setup", "did not reach both injection windows");
out:
    set_flag(&first.go);
    set_flag(&late.go);
    set_flag(&first.done);
    set_flag(&late.done);
    stall_watch_release(&a);
    stall_watch_release(&b);
    if (held)
        pthread_mutex_unlock(&mhl_mutex);
    if (ha)
        (void) pthread_join(wa, NULL);
    if (hb)
        (void) pthread_join(wb, NULL);
    stall_watch_finish(&a);
    stall_watch_finish(&b);
    return spoiled && !last; /* try again */
}

/* A grace-period wait spins its hart until every other hart is out of its
 * kernel call, so a hart held seconds in an injected stall holds every hart
 * that waits for a grace period meanwhile: a connection or channel freed
 * anywhere in a busy system. (A thread's teardown gives its wait up after a
 * moment and finishes later, so it does not.) A test thread pinned to such a
 * hart cannot run, and the setups below, which need one running during a stall,
 * failed at random that way. They are retried when the count of those waits
 * rose; check here that it does. */
#define RCU_PROBE_MAX_MS 12000 /* inside the stall, and the wait for the probe */

struct rcu_probe {
    atomic_int ready, go, done;
    /* Channels destroyed and the longest destroy of one. Atomic: a timed-out
     * wait reads them while the probe may still run.
     */
    atomic_int tried;
    _Atomic long long ns;
};

static long long rcu_probe_now(void)
{
    struct timespec t;

    clock_gettime(CLOCK_MONOTONIC, &t);
    return (long long) t.tv_sec * 1000000000LL + t.tv_nsec;
}

/* Pinned to hart 1. Once told to go, create and destroy a channel (the destroy
 * waits for a grace period) until one destroy is held for more than a second:
 * its wait overlapped the stall. Nothing here talks to another process, which
 * a stall can hold up until it ends.
 */
static void *rcu_probe_run(void *arg)
{
    struct rcu_probe *s = arg;
    long long begin, longest = 0;
    int tried = 0;

    if (test_pin_mask(2) == 0)
        set_flag(&s->ready);
    while (!atomic_load(&s->go))
        sleep_ms(1);
    begin = rcu_probe_now();
    while (longest <= 1000000000LL &&
           rcu_probe_now() - begin < RCU_PROBE_MAX_MS * 1000000LL) {
        long long t0 = rcu_probe_now(), ns;
        int chid = channel_create(0);

        if (chid == -1)
            break;
        (void) channel_destroy(chid);
        ns = rcu_probe_now() - t0;
        if (ns > longest)
            longest = ns;
        tried++;
        atomic_store(&s->ns, longest);
        atomic_store(&s->tried, tried);
        sleep_ms(1);
    }
    set_flag(&s->done);
    return NULL;
}

/* Wait at most ms for flag; returns whether it was set. */
static bool rcu_probe_wait(atomic_int *flag, long ms)
{
    for (; ms > 0 && !atomic_load_explicit(flag, memory_order_acquire); ms--)
        sleep_ms(1);
    return atomic_load_explicit(flag, memory_order_acquire) != 0;
}

/* Hold hart 2 in a stall, let a thread on hart 1 wait for a grace period, and
 * see the count rise. Each phase waits for what it needs, bounded, and names
 * itself on failure. While hart 2 is held, anything that goes through another
 * process (a spawn, the stall watch's pipe) can be held until the stall ends,
 * so the handshake that the wait overlapped the stall stays in this process:
 * the probe sees one of its destroys held. The count only rises while a hart is
 * held, so a read after the stall still proves the wait was counted.
 */
static void mutex_stall_rcu_waits(void)
{
    static const char name[] = "a grace-period wait on a hart held in a stall is counted";
    struct bound_worker waiter = {.mask = 4, .priority = MHL_PRIO_B};
    struct rcu_probe *s = calloc(1, sizeof *s);
    struct stall_watch watch = {.pid = -1};
    struct pollfd pfd;
    pthread_t tw, ts;
    bool hw = false, hs = false;
    int n0 = -1, n1 = -1;
    long long end;
    char pid[16], why[192];
    const char *phase = NULL;

    if (!s) {
        test_fail(name, "out of memory");
        return;
    }
    snprintf(pid, sizeof pid, "%d", (int) getpid());
    pthread_mutex_lock(&mhl_mutex);
    /* Phase 1: the probe that will wait sits on hart 1 before any stall. */
    hs = spawn(&ts, rcu_probe_run, s, "rcu wait probe");
    if (!hs || !rcu_probe_wait(&s->ready, 5000)) {
        phase = "probe: the probe did not pin itself to hart 1 within 5 s";
        goto out;
    }
    n0 = rcu_stall_waits(true); /* hart 1 counts from 0, before the stall */
    if (n0 < 0) {
        phase = "reset: the count could not be read";
        goto out;
    }

    /* Phase 2: arm a 10 s stall of hart 2 and its watch, then let the waiter
     * lock and the probe start its destroys at the same time.
     */
    hw = spawn(&tw, bound_locker, &waiter, "rcu wait waiter");
    if (!hw || inject_run("stall-lock-propagated", pid, "10000") ||
        stall_watch_start(&watch, "propagated")) {
        phase = "hold: the propagated stall did not arm";
        goto out;
    }
    set_flag(&waiter.go);
    set_flag(&s->go);
    /* Phase 3: a channel destroy on hart 1 is held by hart 2. */
    if (!rcu_probe_wait(&s->done, 20000)) {
        phase = "wait: the probe did not finish within 20 s";
        goto out;
    }
    if (atomic_load(&s->ns) <= 1000000000LL) {
        phase = "wait: no channel destroy was held by the stall";
        goto out;
    }

    /* Phase 4: the count rose. A read may return only once the stall ends, so
     * the bound covers the whole stall and more.
     */
    end = rcu_probe_now() + 20000000000LL;
    while ((n1 = rcu_stall_waits(false)) <= 0 && rcu_probe_now() < end)
        sleep_ms(10);
    if (n1 <= 0) {
        phase = "observe: hart 1 count did not rise within 20 s";
        goto out;
    }
    /* Phase 5: the watch saw the waiter take the stall; release it. */
    pfd = (struct pollfd){.fd = watch.events, .events = POLLIN};
    if (poll(&pfd, 1, 15000) != 1 || !stall_watch_entered(&watch))
        phase = "release: the watch did not see the stall taken within 15 s";
    stall_watch_release(&watch);
out:
    if (phase)
        snprintf(why, sizeof why,
                 "%s; hart 1 count %d (was %d before the reset), %d destroy(s), longest %lld ns",
                 phase, n1, n0, atomic_load(&s->tried), atomic_load(&s->ns));
    check(!phase, name, phase ? why : "");
    stall_watch_release(&watch);
    set_flag(&s->go);
    set_flag(&waiter.go);
    set_flag(&waiter.done);
    pthread_mutex_unlock(&mhl_mutex);
    if (hw)
        (void) pthread_join(tw, NULL);
    if (hs)
        (void) pthread_join(ts, NULL);
    stall_watch_finish(&watch);
    free(s);
}

/* The new owner takes a free word in user space while the only waiter
 * is paused after lending to the original owner. No handoff can supply
 * the loan: the waiter must reread the word when its walk resumes. */
static bool mutex_changed_owner(bool last)
{
    bool spoiled = false;
    struct bound_worker waiter = {.mask = 4, .priority = MHL_PRIO_B};
    struct bound_worker owner = {.mask = 2, .priority = MHL_PRIO_W};
    struct stall_watch watch = {.pid = -1};
    pthread_t tw, to;
    bool hw, ho, held = true;
    char pid[16];
    snprintf(pid, sizeof pid, "%d", (int) getpid());
    const char *why = NULL;
    char detail[96];
    int got;

    (void) rcu_stall_waits(true);
    pthread_mutex_lock(&mhl_mutex);
    hw = spawn(&tw, bound_locker, &waiter, "owner-change waiter");
    ho = spawn(&to, bound_locker, &owner, "owner-change replacement");
    /* Each step names itself on failure: the case is rare to fail, and the
     * one message it had covered every step. */
    if (!hw || !ho)
        why = "a worker did not start";
    else if (inject_run("stall-lock-propagated", pid, "10000") ||
             stall_watch_start(&watch, "propagated"))
        why = "the propagated stall did not arm";
    if (why)
        goto failed;
    set_flag(&waiter.go);
    if (!stall_watch_entered(&watch)) {
        why = "the waiter did not reach the propagated stall";
        goto failed;
    }
    pthread_mutex_unlock(&mhl_mutex);
    held = false;
    set_flag(&owner.go);
    if (!wait_flag(&owner.acquired)) {
        /* Its hart held by a grace-period wait on the stalled one. */
        spoiled = rcu_stall_waits(false) > 0;
        if (spoiled && !last)
            goto out;
        why = spoiled ? "replacement did not acquire during the stall (a "
                        "grace-period wait held its hart, every try)"
                      : "replacement did not acquire during the stall";
        goto failed;
    }
    if ((got = prio_of(to, NULL)) != MHL_PRIO_W) {
        snprintf(detail, sizeof detail,
                 "replacement ran at %d before the waiter resumed, not %d", got,
                 MHL_PRIO_W);
        why = detail;
        goto failed;
    }
    stall_watch_release(&watch);
    check(wait_prio(to, MHL_PRIO_B) == MHL_PRIO_B,
          "waiter lends to the owner that replaced its original owner",
          "new owner did not inherit when the waiter resumed");
    goto out;
failed:
    test_fail("changed owner setup", why);
out:
    stall_watch_release(&watch);
    set_flag(&waiter.go);
    set_flag(&owner.go);
    set_flag(&waiter.done);
    set_flag(&owner.done);
    if (held)
        pthread_mutex_unlock(&mhl_mutex);
    if (hw)
        (void) pthread_join(tw, NULL);
    if (ho)
        (void) pthread_join(to, NULL);
    stall_watch_finish(&watch);
    return spoiled && !last; /* try again */
}

int mutex_handoff_loan(void)
{
    struct stall_watch watch = {.pid = -1};
    struct sched_param saved;
    pthread_t h, w, b;
    char pid[16], ms[16], detail[96];
    int policy = __sched_get(0, 0, &saved);
    int cur;
    bool have_h, have_w = false, have_b = false;

    if (sysconf(_SC_NPROCESSORS_ONLN) < 4 ||
        inject_run("alloc-status", NULL, NULL) != 0)
        return TC_EXIT_SKIP;
    snprintf(pid, sizeof pid, "%d", (int) getpid());
    snprintf(ms, sizeof ms, "%ld", MHL_STALL_MS);
    atomic_store(&mhl_h_has, 0);
    atomic_store(&mhl_h_release, 0);
    atomic_store(&mhl_w_has, 0);
    atomic_store(&mhl_w_release, 0);
    atomic_store(&mhl_b_has, 0);
    if (policy == -1 || set_fifo(OBSERVER_PRIO) == -1 ||
        test_pin_mask(1U) == -1 || pi_mutex_init(&mhl_mutex) != 0) {
        test_fail("mutex_handoff_loan fixture", "setup");
        return 0;
    }
    have_h = spawn(&h, mhl_owner, &h, "mutex_handoff_loan owner");
    if (!have_h || !wait_flag(&mhl_h_has)) {
        test_fail("mutex_handoff_loan fixture", "owner did not lock");
        goto out;
    }
    have_w = spawn(&w, mhl_owner, NULL, "mutex_handoff_loan waiter");
    if (!have_w || wait_prio(h, MHL_PRIO_W) != MHL_PRIO_W) {
        test_fail("mutex_handoff_loan fixture", "waiter did not queue");
        goto out;
    }
    /* W has left its own walk and queued: it must not eat the stall. Its loan
     * shows the walk reached H, not that W is done; a fixed pause alone let a
     * W that a loaded host held off take the stall meant for B. The kernel
     * stamps STATE_MUTEX only as W blocks, after the propagated site, so W
     * seen blocked has passed the site and no pause is needed after it.
     */
    if (!test_thread_blocked(w, STATE_MUTEX)) {
        test_fail("mutex_handoff_loan fixture", "waiter did not block");
        goto out;
    }
    if (inject_run("stall-lock-propagated", pid, ms) != 0 ||
        stall_watch_start(&watch, "propagated") != 0) {
        test_fail("mutex_handoff_loan fixture", "inject refused");
        goto out;
    }
    have_b = spawn(&b, mhl_late, NULL, "mutex_handoff_loan late waiter");

    /* B's walk has reached H: it is in, or just about to enter, its stall. */
    if (!have_b || !stall_watch_entered(&watch) ||
        wait_prio(h, MHL_PRIO_B) != MHL_PRIO_B) {
        test_fail("mutex_handoff_loan fixture", "late waiter did not lend");
        goto out;
    }

    /* B has lent H its priority and is held, not yet queued: hand the mutex to
     * W at once, so that the stall has not run out first (B queued would win
     * the handoff, being the highest, and the case would prove nothing).
     */
    set_flag(&mhl_h_release);
    if (!wait_flag(&mhl_w_has)) {
        test_fail("mutex_handoff_loan fixture", "waiter did not take it");
        goto out;
    }
    if (atomic_load(&mhl_b_has)) {
        test_fail("mutex_handoff_loan fixture",
                  "the stall ran out before the handoff");
        goto out;
    }
    struct sched_param raised = {.sched_priority = MHL_PRIO_B + 1};
    check(__sched_set(0, b, SCHED_FIFO, &raised) == 0 &&
              wait_prio(w, MHL_PRIO_B + 1) == MHL_PRIO_B + 1,
          "bound waiter's changed priority reaches the new mutex owner",
          "owner retained the previous turnstile maximum");
    raised.sched_priority = MHL_PRIO_B;
    check(__sched_set(0, b, SCHED_FIFO, &raised) == 0 &&
              wait_prio(w, MHL_PRIO_B) == MHL_PRIO_B,
          "bound waiter withdrawing a priority level updates its owner",
          "owner retained the higher turnstile maximum");
    cur = wait_prio_n(w, MHL_PRIO_B, (int) MHL_STALL_MS + POLL_MS);
    snprintf(detail, sizeof detail, "owner runs at %d, want %d", cur,
             MHL_PRIO_B);
    check(cur == MHL_PRIO_B,
          "PI waiter not yet queued still lends to the next owner", detail);

out:
    stall_watch_finish(&watch);
    set_flag(&mhl_h_release);
    set_flag(&mhl_w_release);
    if (have_h)
        (void) pthread_join(h, NULL);
    if (have_w)
        (void) pthread_join(w, NULL);
    if (have_b)
        (void) pthread_join(b, NULL);
    mutex_stall_rcu_waits();
    /* Each tried up to three times when a grace-period wait spoiled it. */
    for (int i = 0; i < 3 && mutex_bound_acquire(i == 2); i++)
        ;
    for (int i = 0; i < 3 && mutex_changed_owner(i == 2); i++)
        ;
    pthread_mutex_destroy(&mhl_mutex);
    (void) test_pin_mask(~0U);
    (void) __sched_set(0, 0, policy, &saved);
    return 0;
}

int sched_set_error_after_lowering(void)
{
    return sched_set_error_run(false);
}

int sched_set_error_while_migrating(void)
{
    return sched_set_error_run(true);
}

/* pthread_create blocks its caller until the new thread first runs, so the new
 * thread runs at the caller's priority until then, not at the priority it
 * inherits. A thread of base 1 running at CS_LOAN on a notification creates a
 * thread while a CS_SPIN spinner shares its one hart: started at the inherited
 * 1, the new thread waited out the spinner, and so did pthread_create, as
 * roottask's mapped-file cleaner once waited out a spawn storm for its spare
 * worker.
 */
#define CS_BASE 1
#define CS_SPIN 20
#define CS_EXPLICIT ((CS_BASE + CS_SPIN) / 2)
#define CS_LOAN 30
#define CS_ABOVE (CS_LOAN + 10)
#define CS_SPIN_MS 1500 /* how long the spinner holds the hart at most */

_Static_assert(CS_BASE < CS_EXPLICIT && CS_EXPLICIT < CS_SPIN &&
                   CS_LOAN < CS_ABOVE && CS_ABOVE < OBSERVER_PRIO,
               "explicit priorities must stay in their test ranges");

struct create_start {
    int chid;
    int rc;
    const pthread_attr_t *attr;
    long create_ms;
    int child_prio, child_base; /* what the new thread runs at once started */
    int child_policy;
    atomic_int stop;
};

static long ms_between(const struct timespec *a, const struct timespec *b)
{
    return (b->tv_sec - a->tv_sec) * 1000L +
           (b->tv_nsec - a->tv_nsec) / 1000000L;
}

static void *cs_spinner(void *raw)
{
    struct create_start *k = raw;
    struct timespec a, b;

    clock_gettime(CLOCK_MONOTONIC, &a);
    do
        clock_gettime(CLOCK_MONOTONIC, &b);
    while (!atomic_load_explicit(&k->stop, memory_order_acquire) &&
           ms_between(&a, &b) < CS_SPIN_MS);
    return NULL;
}

/* The loan ends before user code, leaving the inherited or explicit base. */
static void *cs_child(void *raw)
{
    struct create_start *k = raw;
    struct sched_param sp;

    k->child_policy = __sched_get(0, 0, &sp);
    if (k->child_policy != -1) {
        k->child_prio = sp.sched_curpriority;
        k->child_base = sp.sched_priority;
    }
    return NULL;
}

static void *cs_creator(void *raw)
{
    struct create_start *k = raw;
    struct timespec a, b;
    char buf[64];
    pthread_t c;

    k->rc = -1;
    if (msg_receive(k->chid, buf, sizeof buf, NULL) != 0)
        return NULL; /* not the notification */
    clock_gettime(CLOCK_MONOTONIC, &a);
    k->rc = pthread_create(&c, k->attr, cs_child, k);
    clock_gettime(CLOCK_MONOTONIC, &b);
    k->create_ms = ms_between(&a, &b);
    set_flag(&k->stop);
    if (k->rc == EOK)
        (void) pthread_join(c, NULL);
    return NULL;
}

/* Zero inherits the base, so only the creation-loan teardown ends the loan.
 * A nonzero priority requests explicit RR: sched_thread() sets that base
 * before the teardown, and the child must reach user code at it with no loan
 * left. Which of the two ends the loan is not observable from here.
 *
 * CS_LOAN checks the base write when the requested priority equals the
 * loan. The explicit policy lands only after the creator is woken, so the
 * timing check still needs the loan, but a leftover loan at the same value
 * is invisible: the lower-priority cases check loan removal.
 * CS_ABOVE checks that the child's effective priority can rise above the
 * loan at user entry.
 */
static void test_create_starts_at_creator_prio(int priority)
{
    struct create_start k = {.chid = -1,
                             .rc = -1,
                             .create_ms = -1,
                             .child_prio = -1,
                             .child_policy = -1};
    pthread_t creator, spinner;
    pthread_attr_t attr;
    struct sched_param sp = {.sched_priority = priority};
    int coid = -1, created = 0, sent = -1;
    int want = priority ? priority : CS_BASE;
    int want_policy = priority ? SCHED_RR : SCHED_FIFO;
    char detail[96];

    if (pthread_attr_init(&attr) != EOK) {
        test_fail("create_start fixture", "pthread_attr_init");
        return;
    }
    if (priority) {
        if (pthread_attr_setinheritsched(&attr, PTHREAD_EXPLICIT_SCHED) !=
                EOK ||
            pthread_attr_setschedpolicy(&attr, SCHED_RR) != EOK ||
            pthread_attr_setschedparam(&attr, &sp) != EOK) {
            test_fail("create_start fixture", "explicit RR attributes");
            goto out;
        }
        k.attr = &attr;
    }
    if (test_pin_mask(1U) == -1 || chan_open(&k.chid, &coid) == -1) {
        test_fail("create_start fixture", strerror(errno));
        goto out;
    }
    /* The observer runs above all three on the one hart: the creator reaches
     * its receive while the observer naps, and the spinner starts only once
     * the observer waits, after the notification has made the creator the
     * higher of the two.
     */
    if (!condloan_create(&creator, CS_BASE, cs_creator, &k)) {
        test_fail("create_start fixture", "creator");
        goto out;
    }
    created = 1;
    if (!test_thread_blocked(creator, STATE_RECEIVE)) {
        test_fail("create_start fixture", "creator did not reach its receive");
        goto out;
    }
    if (!condloan_create(&spinner, CS_SPIN, cs_spinner, &k)) {
        test_fail("create_start fixture", "spinner");
        goto out;
    }
    created = 2;
    sent = msg_send_notification(coid, CS_LOAN, 1, 0);
out:
    if (created && sent != 0) {
        /* No notification: unblock the creator's receive and the spinner. */
        set_flag(&k.stop);
        chan_close(k.chid, coid);
        k.chid = coid = -1;
    }
    if (created)
        (void) pthread_join(creator, NULL);
    if (created == 2)
        (void) pthread_join(spinner, NULL);
    if (created == 2) {
        snprintf(detail, sizeof detail,
                 "pthread_create took %ld ms beside a %d ms spinner "
                 "(want %d, rc %d, sent %d)",
                 k.create_ms, CS_SPIN_MS, want, k.rc, sent);
        check(sent == 0 && k.rc == EOK && k.create_ms >= 0 &&
                  k.create_ms < CS_SPIN_MS / 2,
              "create_start: a new thread runs at its blocked creator's "
              "priority until it starts",
              detail);
        snprintf(detail, sizeof detail,
                 "new thread at %d, base %d, policy %d; want %d, policy %d",
                 k.child_prio, k.child_base, k.child_policy, want, want_policy);
        check(
            k.rc == EOK && k.child_prio == want && k.child_base == want &&
                k.child_policy == want_policy,
            "create_start: the child uses its inherited or explicit scheduling",
            detail);
    }
    chan_close(k.chid, coid);
    (void) pthread_attr_destroy(&attr);
    (void) test_pin_mask(~0U);
}

/* Case 11: a server with a send queued behind the request it serves runs at
 * that send's priority. A receive the kernel refuses (no such channel, a
 * receive buffer outside the caller's space, tried on a second channel with a
 * send queued) takes nothing and leaves the server serving the same channel,
 * so the loan stays and a later send still raises it.
 */
#define C11_BASE 5

struct refused_server {
    int chid, other; /* the channel served, and a second one */
    atomic_int ready, received, go, tried, finish;
    int err_chid, err_buf, prio_held, prio_buf, prio_chid, prio_after, replies;
    int other_rc, other_err; /* the send waiting on the second, received */
};

static void *refused_server_main(void *raw)
{
    struct refused_server *k = raw;
    char buf[1], z = 0;
    int rcvid;

    (void) set_fifo(C11_BASE);
    set_flag(&k->ready);
    rcvid = msg_receive(k->chid, buf, sizeof buf, NULL);
    set_flag(&k->received);
    if (rcvid == -1)
        return NULL;
    (void) wait_flag(&k->go);
    k->prio_held = self_prio(NULL);
    /* A bad buffer on another channel: on the served one, a receive that
     * changed the served channel before its checks would change nothing.
     */
    k->err_buf =
        msg_receive(k->other, (void *) -16L, sizeof buf, NULL) == -1 ? errno
                                                                     : 0;
    k->prio_buf = self_prio(NULL);
    k->err_chid = msg_receive(0x7fff, buf, sizeof buf, NULL) == -1 ? errno : 0;
    k->prio_chid = self_prio(NULL);
    set_flag(&k->tried);
    (void) wait_flag(&k->finish);
    /* The held request, then the two sends queued behind it. */
    for (int i = 0; i < 3 && rcvid != -1; i++) {
        k->replies += msg_reply(rcvid, 0, &z, 1) == 0;
        if (i < 2) {
            uint64_t ns = POLL_MS * 1000000ULL;

            (void) __timer_timeout(CLOCK_MONOTONIC, RTMUX_TIMEOUT_RECEIVE, NULL,
                                   &ns, NULL);
            rcvid = msg_receive(k->chid, buf, sizeof buf, NULL);
        }
    }
    k->prio_after = self_prio(NULL);
    /* The refused receive on the second channel left its send queued. */
    {
        uint64_t ns = POLL_MS * 1000000ULL;

        (void) __timer_timeout(CLOCK_MONOTONIC, RTMUX_TIMEOUT_RECEIVE, NULL,
                               &ns, NULL);
        rcvid = msg_receive(k->other, buf, sizeof buf, NULL);
        k->other_err = rcvid == -1 ? errno : 0;
        k->other_rc = rcvid > 0 ? msg_reply(rcvid, 0, &z, 1) : -1;
    }
    return NULL;
}

static void test_pending_loan_after_refused_receive(void)
{
    static struct refused_server k;
    struct client held = {.prio = 10};
    struct client first = {.prio = 40};
    struct client later = {.prio = 45};
    /* Below the loans, so that it changes none of the priorities read. */
    struct client waiting = {.prio = 8};
    pthread_t ts, th, tf, tl, tw;
    bool have_held = false, have_first = false, have_later = false;
    bool have_waiting = false, queued = false, tried = false, kept = false;
    int coid = -1, lent = -1, raised = -1;
    char detail[448];

    memset(&k, 0, sizeof k);
    k.other = -1;
    if (chan_open(&k.chid, &coid) != 0 ||
        (k.other = channel_create(0)) == -1) {
        test_fail("prio loan: refused receive setup", strerror(errno));
        chan_close(k.chid, coid);
        return;
    }
    held.coid = first.coid = later.coid = coid;
    waiting.coid =
        connect_attach(0, getpid(), k.other, RTMUX_SIDE_CHANNEL, 0);
    if (!spawn(&ts, refused_server_main, &k, "prio loan: refused server")) {
        (void) channel_destroy(k.other);
        chan_close(k.chid, coid);
        return;
    }
    (void) wait_flag(&k.ready);
    have_waiting = waiting.coid != -1 &&
                   spawn(&tw, client_main, &waiting,
                         "prio loan: refused waiting client");
    queued = have_waiting && test_thread_blocked(tw, STATE_SEND);
    have_held = spawn(&th, client_main, &held, "prio loan: refused held client");
    if (have_held && wait_flag(&k.received))
        have_first =
            spawn(&tf, client_main, &first, "prio loan: refused queued client");
    if (have_first)
        lent = wait_prio(ts, 40);
    set_flag(&k.go);
    tried = have_first && wait_flag(&k.tried);
    if (tried)
        kept = queued && !atomic_load(&waiting.done) &&
               test_thread_blocked(tw, STATE_SEND);
    if (tried)
        have_later =
            spawn(&tl, client_main, &later, "prio loan: refused later client");
    if (have_later)
        raised = wait_prio_n(ts, 45, 500);
    set_flag(&k.finish);
    (void) pthread_join(ts, NULL);
    /* Releases any client the server did not answer. */
    (void) channel_destroy(k.chid);
    (void) channel_destroy(k.other);
    if (have_held)
        (void) pthread_join(th, NULL);
    if (have_first)
        (void) pthread_join(tf, NULL);
    if (have_later)
        (void) pthread_join(tl, NULL);
    if (have_waiting)
        (void) pthread_join(tw, NULL);
    if (waiting.coid != -1)
        (void) __connect_detach((uint64_t) waiting.coid);
    snprintf(detail, sizeof detail,
             "queued %d (want 40), before the refused receives %d, bad buffer "
             "errno %d (want EFAULT) then %d (want 40), bad channel errno %d "
             "(want ESRCH) then %d (want 40), with a later send %d (want 45), "
             "replies %d, at the end %d (want %d); send on the second channel "
             "queued %d, kept %d, then received and answered rc %d errno %d, "
             "send rc %d",
             lent, k.prio_held, k.err_buf, k.prio_buf, k.err_chid, k.prio_chid,
             raised, k.replies, k.prio_after, C11_BASE, queued, kept,
             k.other_rc, k.other_err, waiting.rc);
    check(lent == 40 && k.prio_held == 40 && k.err_buf == EFAULT &&
              k.prio_buf == 40 && k.err_chid == ESRCH && k.prio_chid == 40 &&
              raised == 45 &&
              k.replies == 3 && k.prio_after == C11_BASE && kept &&
              k.other_rc == 0 && waiting.rc == 0,
          "prio loan: a refused receive keeps the pending-send loan", detail);
    chan_close(-1, coid);
}

/* A named semaphore's post that wakes a waiter answers two clients from one
 * roottask worker. The worker runs on the poster's loan until it answers the
 * poster, then on its own base, RTMUX_PRIO_SERVER for a worker of the pool's
 * initial set, below SG_PRIO. In each case the waiter's one blocking read
 * (sem_wait sends no trywait first) is queued in the service before the post,
 * and time serves only as a watchdog.
 *
 * Unstranded: the poster spins once its post returns, sharing hart 0 with the
 * waiter, the other harts held at SG_PRIO by spinners until the poster is done
 * so that nothing below runs there either. The waiter's request must be
 * answered (the waiter leaves STATE_REPLY) while the poster still spins, for a
 * waiter at the poster's priority and one below it; the poster spins until the
 * observer has seen that. Whether the waiter then runs is a matter of the two
 * priorities.
 *
 * Order: on one hart, at equal SCHED_FIFO priority, sem_post must return to the
 * poster before the waiter wakes, as a running FIFO thread keeps its hart when
 * it makes an equal one ready.
 */
#define SG_PRIO 20
#define SG_WATCHDOG_MS 10000 /* the poster's longest spin, above any host stall */

static struct sem_gap {
    sem_t *sem;
    atomic_int stop, observed, poster_done, waiter_done, released, seq;
    int wait_rc, post_rc, post_seq, wake_seq;
} sg;

/* A thread whose semaphore call never returned: left detached, it still touches
 * sg once its call returns, so no later case reuses sg.
 */
static bool sg_abandoned;

static void *sg_spinner(void *raw)
{
    uint64_t end = test_mono_ns() + 2 * SG_WATCHDOG_MS * 1000000ULL;

    (void) raw;
    while (!atomic_load_explicit(&sg.stop, memory_order_acquire) &&
           !atomic_load_explicit(&sg.poster_done, memory_order_acquire) &&
           test_mono_ns() < end)
        ;
    return NULL;
}

static void *sg_waiter(void *raw)
{
    (void) raw;
    sg.wait_rc = sem_wait(sg.sem) == 0 ? 0 : errno;
    sg.wake_seq = atomic_fetch_add_explicit(&sg.seq, 1, memory_order_acq_rel) + 1;
    set_flag(&sg.waiter_done);
    return NULL;
}

/* Post; with raw set, then spin without blocking until the observer has seen
 * the waiter answered, the case stops, or SG_WATCHDOG_MS passes.
 */
static void *sg_poster(void *raw)
{
    uint64_t end;

    sg.post_rc = sem_post(sg.sem) == 0 ? 0 : errno;
    sg.post_seq = atomic_fetch_add_explicit(&sg.seq, 1, memory_order_acq_rel) + 1;
    end = test_mono_ns() + SG_WATCHDOG_MS * 1000000ULL;
    while (raw && !atomic_load_explicit(&sg.stop, memory_order_acquire) &&
           !atomic_load_explicit(&sg.observed, memory_order_acquire) &&
           test_mono_ns() < end)
        ;
    set_flag(&sg.poster_done);
    return NULL;
}

/* The post that releases a waiter the case left blocked. */
static void *sg_release(void *raw)
{
    (void) raw;
    (void) sem_post(sg.sem);
    set_flag(&sg.released);
    return NULL;
}

static bool sg_open(const char *name, const char *what)
{
    if (sg_abandoned) {
        test_fail(what, "an earlier case left a semaphore call unanswered");
        return false;
    }
    memset(&sg, 0, sizeof sg);
    sg.wait_rc = sg.post_rc = -1;
    (void) sem_unlink(name);
    sg.sem = sem_open(name, O_CREAT | O_EXCL, 0600, 0);
    if (sg.sem == SEM_FAILED) {
        test_fail(what, strerror(errno));
        return false;
    }
    return true;
}

/* Join t once it has set done, waiting POLL_MS at most; otherwise leave it
 * detached, as nothing can end the call it is blocked in.
 */
static bool sg_join(pthread_t t, atomic_int *done)
{
    if (wait_flag(done)) {
        (void) pthread_join(t, NULL);
        return true;
    }
    (void) pthread_detach(t);
    sg_abandoned = true;
    return false;
}

/* Stop the case and reap its poster and waiter, naming any that does not
 * return. A waiter still blocked is released by one more post, made from a
 * helper thread so that a post that is never answered cannot hold the observer.
 *
 * Returns whether every thread was joined, after which, and only after which,
 * sg's results may be read.
 */
static bool sg_reap(pthread_t *waiter, pthread_t *poster, const char *what)
{
    bool ok = true;
    pthread_t rel;

    set_flag(&sg.stop);
    if (poster && !sg_join(*poster, &sg.poster_done)) {
        test_fail(what, "sem_post never returned to the poster");
        ok = false;
    }
    if (waiter) {
        if (!atomic_load_explicit(&sg.waiter_done, memory_order_acquire)) {
            if (pthread_create(&rel, NULL, sg_release, NULL) != 0) {
                test_fail(what, "cannot start the releasing post");
                ok = false;
            } else if (!sg_join(rel, &sg.released)) {
                test_fail(what, "the releasing sem_post never returned");
                ok = false;
            }
        }
        if (!sg_join(*waiter, &sg.waiter_done)) {
            test_fail(what, "the waiter never returned");
            ok = false;
        }
    }
    return ok;
}

static void sg_close(const char *name)
{
    if (!sg_abandoned)
        (void) sem_close(sg.sem);
    (void) sem_unlink(name);
}

#define SG_TIDS 1024 /* roottask thread ids the readiness check tracks */

/* Read into st the status of roottask's first thread at or after tid, and into
 * busy whether it is busy (ready, running or on a mutex) at prio or above but
 * below OBSERVER_PRIO, at or above which run the workers serving this
 * observer's lookups.
 *
 * Returns 1, 0 past the last thread, or -1 with the error in why.
 */
static int sg_root_thread(int fd, int tid, int prio, procfs_status *st, bool *busy, char *why,
                          size_t len)
{
    int rc;

    *st = (procfs_status) {.tid = tid};
    rc = devctl(fd, DEVCTL_PROC_TIDSTATUS, st, sizeof *st, NULL);
    if (rc == ESRCH)
        return 0;
    if (rc != EOK || st->tid < tid || st->tid >= SG_TIDS) {
        snprintf(why, len, "roottask thread lookup failed (%d, tid %d)", rc, st->tid);
        return -1;
    }
    *busy = (st->state == STATE_READY || st->state == STATE_RUNNING ||
             st->state == STATE_MUTEX) &&
            st->priority >= prio && st->priority < OBSERVER_PRIO;
    return 1;
}

/* Snapshot of the roottask threads already busy at the waiter's priority before
 * it sends, which sg_waiter_queued then ignores. A thread is taken as busy only
 * if it still is after a sleep: the worker that answered one lookup is still
 * ready, at its base, when the next is made at once, but is on its way back to
 * receive and may be the one to receive the waiter's read.
 */
static bool sg_root_before[SG_TIDS];

static bool sg_snapshot(int wprio, const char *what)
{
    char why[80] = "cannot open roottask in /proc";
    int fd = test_proc_open(ROOTTASK_PID), rc = -1;
    procfs_status st;
    bool busy;

    memset(sg_root_before, 0, sizeof sg_root_before);
    if (fd >= 0) {
        int tid = 1, again = 0; /* the busy thread to look up once more */

        while ((rc = sg_root_thread(fd, tid, wprio, &st, &busy, why, sizeof why)) > 0) {
            if (busy && again != st.tid) {
                tid = again = st.tid;
                sleep_ms(1);
                continue;
            }
            sg_root_before[st.tid] = busy;
            tid = st.tid + 1;
        }
        (void) close(fd);
    }
    if (rc < 0) {
        char detail[112];

        snprintf(detail, sizeof detail, "fixture: %s", why);
        test_fail(what, detail);
        return false;
    }
    return true;
}

/* Wait until the waiter's read is queued in the semaphore service. The kernel
 * shows the waiter in STATE_REPLY once a roottask worker has received the read,
 * and that worker, idle in receive at the snapshot, runs at the waiter's
 * priority or above until it has queued the read and gone back to wait for the
 * next request: so once the waiter is in STATE_REPLY, the read is queued when
 * each roottask thread idle at the snapshot has been seen not busy at that
 * priority once. A worker based at OBSERVER_PRIO or above is not seen, and if
 * one received the read the post may find it not yet queued.
 *
 * The threads need not all be idle at one time, and may never be seen so: a
 * worker the pool added for the waiter's read is based at the waiter's
 * priority, so it looks busy whenever it answered the lookup before (see
 * sg_root_before). So a busy thread is looked up again by itself, after a sleep
 * that lets such a worker go back to receive.
 */
static bool sg_waiter_queued(pthread_t waiter, int wprio, const char *what)
{
    char why[80] = "the waiter did not block";
    bool queued = false;
    int fd;

    if (test_thread_blocked(waiter, STATE_REPLY)) {
        snprintf(why, sizeof why, "cannot open roottask in /proc");
        if ((fd = test_proc_open(ROOTTASK_PID)) >= 0) {
            uint64_t end = test_mono_ns() + POLL_MS * 1000000ULL;
            procfs_status st;
            int tid = 1, rc;
            bool busy;

            while ((rc = sg_root_thread(fd, tid, wprio, &st, &busy, why, sizeof why)) > 0) {
                if (!busy || sg_root_before[st.tid]) {
                    tid = st.tid + 1;
                    continue;
                }
                snprintf(why, sizeof why, "roottask tid %d state %d at %d (base %d)", st.tid,
                         st.state, st.priority, st.real_priority);
                if (test_mono_ns() >= end)
                    break;
                sleep_ms(1);
            }
            queued = rc == 0;
            (void) close(fd);
        }
    }
    if (!queued) {
        char detail[112];

        snprintf(detail, sizeof detail, "fixture: the waiter's read was not seen queued: %s",
                 why);
        test_fail(what, detail);
    }
    return queued;
}

/* Watch the waiter while the poster spins: 1 when its request was answered (it
 * left STATE_REPLY) before the poster stopped, after which the poster is told
 * to stop; 0 when the poster stopped first or never posted in time; -1 on a
 * lookup error. The waiter's state is read before the poster's flag, so an
 * answer seen with the poster not yet done came while it spun.
 */
static int sg_watch(pthread_t waiter)
{
    uint64_t end = test_mono_ns() + (SG_WATCHDOG_MS + POLL_MS) * 1000000ULL;
    int fd = test_proc_open(getpid()), seen = 0;

    if (fd < 0)
        return -1;
    while (test_mono_ns() < end) {
        bool done = atomic_load_explicit(&sg.waiter_done, memory_order_acquire);
        int state = done ? -1 : test_tid_state(fd, (int) waiter);

        if (!done && state == -1) {
            if (!atomic_load_explicit(&sg.waiter_done, memory_order_acquire)) {
                seen = -1;
                break;
            }
            done = true;
        }
        if (atomic_load_explicit(&sg.poster_done, memory_order_acquire))
            break;
        if (done || state != STATE_REPLY) {
            set_flag(&sg.observed);
            seen = 1;
            break;
        }
        sleep_ms(1);
    }
    (void) close(fd);
    return seen;
}

static void test_sem_post_unstranded(int wprio, const char *name)
{
    static const char sem_name[] = "/prio-loan-sem-gap";
    long harts = sysconf(_SC_NPROCESSORS_ONLN);
    pthread_t spinner[31], waiter, poster;
    int nspin = 0, seen = 0;
    bool have_waiter = false, have_poster = false;
    char detail[96];

    if (harts < 1 || harts > 32) {
        test_skip(name, "unexpected hart count");
        return;
    }
    if (!sg_open(sem_name, name))
        return;
    if (!sg_snapshot(wprio, name))
        goto out;
    if (test_pin_mask(1U) == -1 ||
        !condloan_create(&waiter, wprio, sg_waiter, NULL)) {
        test_fail(name, "fixture: waiter");
        goto out;
    }
    have_waiter = true;
    if (!sg_waiter_queued(waiter, wprio, name)) {
        goto out;
    }
    for (long h = 1; h < harts; h++) {
        if (test_pin_mask(1U << h) == -1 ||
            !condloan_create(&spinner[nspin], SG_PRIO, sg_spinner, NULL)) {
            test_fail(name, "fixture: spinner");
            goto out;
        }
        nspin++;
    }
    if (test_pin_mask(1U) == -1 ||
        !condloan_create(&poster, SG_PRIO, sg_poster, &sg)) {
        test_fail(name, "fixture: poster");
        goto out;
    }
    have_poster = true;
    seen = sg_watch(waiter);
    have_waiter = have_poster = false;
    if (!sg_reap(&waiter, &poster, name))
        goto out;
    if (seen < 0) {
        test_fail(name, "the waiter's state could not be read");
        goto out;
    }
    snprintf(detail, sizeof detail,
             "post rc %d, wait rc %d, answered while the poster spun %d",
             sg.post_rc, sg.wait_rc, seen);
    check(sg.post_rc == 0 && sg.wait_rc == 0 && seen == 1, name, detail);
out:
    if (have_waiter || have_poster)
        (void) sg_reap(have_waiter ? &waiter : NULL,
                       have_poster ? &poster : NULL, name);
    set_flag(&sg.stop);
    for (int i = 0; i < nspin; i++)
        (void) pthread_join(spinner[i], NULL);
    (void) test_pin_mask(~0U);
    sg_close(sem_name);
}

static void test_sem_post_keeps_poster_first(void)
{
    static const char name[] = "prio loan: at equal FIFO priority on one hart, sem_post "
                               "returns before the waiter wakes";
    static const char sem_name[] = "/prio-loan-sem-order";
    pthread_t waiter, poster;
    bool have_waiter = false, have_poster = false;
    char detail[96];

    if (!sg_open(sem_name, name))
        return;
    if (!sg_snapshot(SG_PRIO, name))
        goto out;
    if (test_pin_mask(1U) == -1 ||
        !condloan_create(&waiter, SG_PRIO, sg_waiter, NULL)) {
        test_fail(name, "fixture: waiter");
        goto out;
    }
    have_waiter = true;
    if (!sg_waiter_queued(waiter, SG_PRIO, name)) {
        goto out;
    }
    if (!condloan_create(&poster, SG_PRIO, sg_poster, NULL)) {
        test_fail(name, "fixture: poster");
        goto out;
    }
    have_waiter = false;
    if (!sg_reap(&waiter, &poster, name))
        goto out;
    snprintf(detail, sizeof detail, "post rc %d (step %d), wait rc %d (step %d)", sg.post_rc,
             sg.post_seq, sg.wait_rc, sg.wake_seq);
    check(sg.post_rc == 0 && sg.wait_rc == 0 && sg.post_seq == 1 && sg.wake_seq == 2, name,
          detail);
out:
    if (have_waiter || have_poster)
        (void) sg_reap(have_waiter ? &waiter : NULL,
                       have_poster ? &poster : NULL, name);
    (void) test_pin_mask(~0U);
    sg_close(sem_name);
}

void test_prio_loan(void)
{
    struct sched_param saved;
    int policy = __sched_get(0, 0, &saved);

    if (policy == -1 || set_fifo(OBSERVER_PRIO) == -1) {
        test_skip("prio loan", "cannot run the observer at SCHED_FIFO 62");
        return;
    }
    test_loan_mutex_and_message();
    test_loan_through_reply();
    test_schedset_keeps_loan();
    test_reply_cycle_deadlock();
    test_mutex_cycle_deadlock();
    test_reply_depth_bound();
    test_loan_after_client_timeout();
    test_loan_ends_at_msg_current_zero();
    test_loan_handoff_settles_at_return();
    test_loan_ends_for_blocked_server();
    test_loan_ends_at_failed_msg_current();
    test_pending_loan_after_sender_timeout();
    test_pending_loan_after_refused_receive();
    test_create_starts_at_creator_prio(0);
    test_create_starts_at_creator_prio(CS_EXPLICIT);
    test_create_starts_at_creator_prio(CS_LOAN);
    test_create_starts_at_creator_prio(CS_ABOVE);
    test_sem_post_unstranded(SG_PRIO, "prio loan: a semaphore post answers an "
                                      "equal-priority waiter while the poster spins");
    test_sem_post_unstranded(SG_PRIO - 1, "prio loan: a semaphore post answers a "
                                          "lower-priority waiter while the poster spins");
    test_sem_post_keeps_poster_first();
    (void) __sched_set(0, 0, policy, &saved);
}

/* pi_stale_cycle and pi_gone_cycle: a contended PI lock's priority walk reads
 * each link of the wait-for chain at its own moment, so the chain it reads may
 * not hold by the time it acts on it. W holds M1 and locks M0, which O holds;
 * the walk is held at a stall site while O changes the chain, and W must then
 * take M0, not fail with EDEADLK.
 *
 * stale: the walk is held once it has read M0's owner, O; meanwhile O releases
 * M0 and blocks on M1, which W holds. Read on from O, the chain would come back
 * to W, though M0 is already free. The walk must see that M0 no longer names O
 * and stop there, lending O nothing.
 *
 * gone: O waits on M1 with a short timeout first, so W's walk reads a cycle
 * that holds. The walk is held before it checks the cycle again, while O's wait
 * times out and O releases M0. Checked then, the cycle is gone.
 *
 * A try counts only if the release made after O's move ended the hold
 * (site-ended). Needs /bin/inject and two harts; otherwise the case is skipped.
 */
#define PIC_STALL_MS 10000L
#define PIC_O_WAIT_MS POLL_MS /* gone: O's timed lock of M1, inside the stall */
#define PIC_LOW 10
#define PIC_HIGH 30

static struct {
    pthread_mutex_t m0, m1;
    pthread_t o;
    bool gone;
    atomic_int o_holds, o_go, o_done, w_holds, w_go;
    int o_rc, w_rc, o_prio; /* O's priority as W's lock of M0 returns */
} pic;

static void *pic_owner(void *raw)
{
    struct timespec dl;

    (void) raw;
    if (test_pin_mask(1U) == -1 || set_fifo(PIC_LOW) == -1 ||
        (pic.o_rc = pthread_mutex_lock(&pic.m0)) != EOK)
        return NULL;
    set_flag(&pic.o_holds);
    while (!atomic_load(&pic.o_go))
        sleep_ms(1);
    if (!pic.gone)
        (void) pthread_mutex_unlock(&pic.m0);
    abs_deadline(&dl, pic.gone ? PIC_O_WAIT_MS : PIC_STALL_MS + POLL_MS);
    pic.o_rc = pthread_mutex_timedlock(&pic.m1, &dl);
    if (pic.o_rc == EOK)
        (void) pthread_mutex_unlock(&pic.m1);
    if (pic.gone)
        (void) pthread_mutex_unlock(&pic.m0);
    set_flag(&pic.o_done);
    return NULL;
}

static void *pic_waiter(void *raw)
{
    (void) raw;
    if (test_pin_mask(2U) == -1 || set_fifo(PIC_HIGH) == -1 ||
        (pic.w_rc = pthread_mutex_lock(&pic.m1)) != EOK)
        return NULL;
    set_flag(&pic.w_holds);
    while (!atomic_load(&pic.w_go))
        sleep_ms(1);
    pic.w_rc = pthread_mutex_lock(&pic.m0);
    pic.o_prio = prio_of(pic.o, NULL);
    if (pic.w_rc == EOK)
        (void) pthread_mutex_unlock(&pic.m0);
    (void) pthread_mutex_unlock(&pic.m1);
    return NULL;
}

/* O changes the chain while W's walk is held: stale, O frees M0 and blocks on
 * M1; gone, O's wait on M1 times out and O frees M0.
 */
static bool pic_move_owner(const char *name)
{
    if (pic.gone) {
        if (wait_flag(&pic.o_done))
            return true;
        test_fail(name, "O's timed lock did not end");
        return false;
    }
    set_flag(&pic.o_go);
    if (test_thread_blocked(pic.o, STATE_MUTEX))
        return true;
    test_fail(name, "O did not block on M1");
    return false;
}

static int pi_cycle_run(bool gone, const char *site)
{
    const char *name = gone ? "pi_gone_cycle fixture" : "pi_stale_cycle fixture";
    struct stall_watch watch = {.pid = -1};
    struct sched_param saved;
    pthread_t w;
    bool have_o = false, have_w = false, ended = false;
    char arm[48], pid[16], ms[16], detail[128];
    int policy = __sched_get(0, 0, &saved);

    if (sysconf(_SC_NPROCESSORS_ONLN) < 2 ||
        inject_run("alloc-status", NULL, NULL) != 0)
        return TC_EXIT_SKIP;
    snprintf(arm, sizeof arm, "stall-%s", site);
    snprintf(pid, sizeof pid, "%d", (int) getpid());
    snprintf(ms, sizeof ms, "%ld", PIC_STALL_MS);
    memset(&pic, 0, sizeof pic);
    pic.gone = gone;
    pic.o_rc = pic.w_rc = pic.o_prio = -1;
    if (policy == -1 || set_fifo(OBSERVER_PRIO) == -1 ||
        test_pin_mask(1U) == -1 || pi_mutex_init(&pic.m0) != 0) {
        test_fail(name, "setup");
        goto restore;
    }
    if (pi_mutex_init(&pic.m1) != 0) {
        test_fail(name, "setup");
        goto destroy_m0;
    }
    have_o = spawn(&pic.o, pic_owner, NULL, "pi_cycle owner");
    have_w = have_o && spawn(&w, pic_waiter, NULL, "pi_cycle waiter");
    if (!have_w || !wait_flag(&pic.o_holds) || !wait_flag(&pic.w_holds)) {
        test_fail(name, "O or W did not take its mutex");
        goto out;
    }
    /* Armed once O and W hold their mutexes, so only W's lock of M0 can take
     * the stall: in stale no other lock contends, and in gone O's lock of M1
     * reads no cycle, W waiting on nothing yet. Gone arms before O's short
     * timed wait starts, so that wait cannot end during the arming.
     */
    if (inject_run(arm, pid, ms) != 0 || stall_watch_start(&watch, site) != 0) {
        (void) inject_run(arm, INJECT_PID_NONE, "1");
        test_fail(name, "inject refused");
        goto out;
    }
    if (gone) { /* O waits on M1, which W holds: the cycle holds */
        set_flag(&pic.o_go);
        if (!test_thread_blocked(pic.o, STATE_MUTEX)) {
            (void) inject_run(arm, INJECT_PID_NONE, "1");
            test_fail(name, "O did not block on M1");
            goto out;
        }
    }
    set_flag(&pic.w_go);
    if (!stall_watch_entered(&watch)) { /* blocks until the watcher reports */
        (void) inject_run(arm, INJECT_PID_NONE, "1");
        test_fail(name, "the walk stall was not taken");
        goto out;
    }
    if (!pic_move_owner(name))
        goto out;
    stall_watch_release(&watch);
    (void) pthread_join(w, NULL);
    have_w = false;
    ended = inject_run("site-ended", site, NULL) == 0;
    if (!ended) {
        test_fail(name, "the hold ended before its release");
        goto out;
    }
    snprintf(detail, sizeof detail,
             "W's lock of M0 returned %d; O at %d as it returned (want %d)",
             pic.w_rc, pic.o_prio, PIC_LOW);
    check(pic.w_rc == EOK,
          gone ? "a PI lock whose cycle is gone when checked again takes the "
                 "mutex"
               : "a PI lock whose walk read a cycle that is gone takes the "
                 "mutex",
          detail);
    if (!gone)
        check(pic.o_prio == PIC_LOW,
              "a walk lends nothing to an owner that released the mutex",
              detail);
out:
    set_flag(&pic.w_go);
    set_flag(&pic.o_go);
    stall_watch_finish(&watch);
    if (have_w)
        (void) pthread_join(w, NULL);
    if (have_o) {
        (void) pthread_join(pic.o, NULL);
        if (ended) {
            int want = gone ? ETIMEDOUT : EOK;

            snprintf(detail, sizeof detail,
                     "O's lock of M1 returned %d (want %d)", pic.o_rc, want);
            check(pic.o_rc == want,
                  gone ? "O's timed lock of M1 times out"
                       : "O takes M1 once W is done",
                  detail);
        }
    }
    (void) pthread_mutex_destroy(&pic.m1);
destroy_m0:
    (void) pthread_mutex_destroy(&pic.m0);
restore:
    (void) test_pin_mask(~0U);
    (void) __sched_set(0, 0, policy, &saved);
    return 0;
}

int pi_stale_cycle(void)
{
    return pi_cycle_run(false, "pi-walk-owner");
}

int pi_gone_cycle(void)
{
    return pi_cycle_run(true, "pi-cycle-confirm");
}
