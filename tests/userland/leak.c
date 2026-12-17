/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * leak.c — resource-leak gate: spawn/SIGKILL/reap rounds that must return the
 * kernel object gauges in /sys/kstats to baseline, and the between-lap gauge
 * comparison used by `syscall_testing --laps N`.
 *
 * `syscall_testing --killspawn --slow-reap MS` (debug-inject kernels) is the
 * gate's negative control: the debug fault injection holds one round's reap
 * for MS milliseconds, and the reap-time check must then fail.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <spawn.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <sys/dispatch.h>
#include <sys/mallocstats.h>
#include <sys/rtmux-core.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include "test.h"

enum {
    KS_BUF = 4096,           /* one /sys/kstats snapshot */
    KS_POOLS = 32,           /* soul.<pool>.used gauges tracked across laps */
    KS_SETTLE_MS = 2000,     /* a gauge must reach baseline within this */
    KS_LATE_MS = 8000,       /* extra wait after a failure, to classify it */
    KS_POLL_MS = 10,
    KS_BASE_SAMPLES = 5,     /* equal samples, KS_BASE_GAP_MS apart, for a baseline */
    KS_BASE_GAP_MS = 100,
    LAP_BASELINE = 2,        /* lap whose end records the baseline; lap 1 warms pools */
    KILLSPAWN_WARMUP = 10,
    KILLSPAWN_ROUNDS = 1000,
};

/* killspawn */

static const char *const gauges[] = {"thread", "connect", "channel", "process"};
#define NGAUGE (sizeof gauges / sizeof gauges[0])
_Static_assert(NGAUGE == LEAK_GAUGES, "test.h LEAK_GAUGES names these gauges");

static void *killspawn_idle(void *arg)
{
    atomic_store((atomic_int *) arg, 1);
    for (;;)
        sleep_ms(1000);
    return NULL;
}

/* Child: hold a file, a second thread that has started running, and a
 * connection to the parent's channel, tell the parent through the inherited
 * pipe, then wait to be killed. Waiting for the thread to run keeps the round
 * about teardown of a live process: a kill landing on a thread still being
 * created has occasionally left soul.thread.used one high.
 */
int killspawn_child(const char *fd_arg)
{
    static atomic_int started;
    pthread_t th;
    int pfd = atoi(fd_arg);
    int file = open("/bin/true", O_RDONLY);
    int conn = name_open("killspawn", 0);

    if (file == -1 || conn == -1 || pthread_create(&th, NULL, killspawn_idle, &started) != 0)
        return EXIT_FAILURE;
    while (!atomic_load(&started))
        sleep_ms(1);
    if (write(pfd, "x", 1) != 1)
        return EXIT_FAILURE;
    for (;;)
        sleep_ms(1000);
}

/* Server dispatch pools (roottask, the pipe server) add a thread when requests
 * overlap and drop one only past their high-water mark, so soul.thread.used can
 * rise by a few for good without any thread being leaked (Q64: every thread of
 * the killed children was freed; the extra soul was a pool thread created while
 * a child spawned). Gate the thread gauge on the souls no live process owns:
 * soul.thread.used minus thread.live (threads in some process's thread vector).
 */
static long pool_adjust(const char *snap, const char *name, long used)
{
    /* Every live thread holds a timeout timer (allocated with the thread, or on
     * the first timed wait of a thread made at boot), so the timers follow the
     * live threads: subtract them (timeout.live) and keep the timers nobody
     * owns. The FP pool follows them too: thread_create gives each thread an FP
     * save area, and a thread made at boot holds one only once it has used FP,
     * a fixed offset the lap baseline absorbs.
     */
    long live = kstats_get(snap, !strcmp(name, "soul.timer.used") ? "timeout.live"
                                                                  : "thread.live");

    if (strcmp(name, "soul.thread.used") && strcmp(name, "soul.timer.used") &&
        strcmp(name, "soul.fpu.used"))
        return used;
    return live < 0 ? used : used - live;
}

static int gauge_sample(int fd, long *out)
{
    char snap[KS_BUF], key[48];

    if (kstats_read(fd, snap, sizeof snap) <= 0)
        return -1;
    for (size_t i = 0; i < NGAUGE; i++) {
        snprintf(key, sizeof key, "soul.%s.used", gauges[i]);
        if ((out[i] = kstats_get(snap, key)) < 0)
            return -1;
        out[i] = pool_adjust(snap, key, out[i]);
    }
    return 0;
}

/* One ack pipe serves every round, and the child inherits its write end, so the
 * rounds exercise the kill/reap path rather than pipe() setup and teardown
 * (test_pipe_gauge covers that).
 */
enum { ACK_TIMEOUT_MS = 10000 };

/* Spawn the child, wait for its ack, SIGKILL it and reap it. NULL on success.
 * The child's pid goes to *pidp once it is spawned.
 */
static const char *killspawn_round(const int *pfd, pid_t *pidp)
{
    char fdarg[16], byte;
    char *argv[] = {"syscall_testing", "--killspawn-child", fdarg, NULL};
    const char *why = NULL;
    pid_t pid;
    int status, waited;

    snprintf(fdarg, sizeof fdarg, "%d", pfd[1]);
    if (posix_spawn(&pid, "/bin/syscall_testing", NULL, NULL, argv, NULL) != 0)
        return "spawn";
    *pidp = pid;
    for (waited = 0; read(pfd[0], &byte, 1) != 1; waited += KS_POLL_MS) {
        if (waited >= ACK_TIMEOUT_MS) {
            why = "child did not acknowledge";
            break;
        }
        sleep_ms(KS_POLL_MS);
    }
    if (kill(pid, SIGKILL) != 0)
        why = why ? why : "kill";
    if (waitpid(pid, &status, 0) != pid || !WIFSIGNALED(status) ||
        WTERMSIG(status) != SIGKILL)
        why = why ? why : "child was not reaped as SIGKILLed";
    return why;
}

enum { GAUGES_UNREADABLE = -2 };

/* Poll until every gauge equals base; on timeout report the first that differs
 * and return its index, else -1. A failed sample is GAUGES_UNREADABLE, not a
 * gauge.
 */
static int gauges_settle(int fd, const long *base, long *now)
{
    for (int waited = 0;; waited += KS_POLL_MS) {
        int bad = -1;

        if (gauge_sample(fd, now) != 0)
            return GAUGES_UNREADABLE;
        for (size_t i = 0; i < NGAUGE && bad < 0; i++)
            if (now[i] != base[i])
                bad = (int) i;
        if (bad < 0 || waited >= KS_SETTLE_MS)
            return bad;
        sleep_ms(KS_POLL_MS);
    }
}

/* The killspawn gauges for another storm (crash-storm): sample them into base
 * (at least LEAK_GAUGES longs), then wait for them to return to it. The settle
 * returns NULL, or the name of the first gauge still off with its values in
 * *was and *now.
 */
int leak_gauges_sample(int fd, long *base)
{
    return gauge_sample(fd, base);
}

const char *leak_gauges_settle(int fd, const long *base, long *was, long *now)
{
    long cur[NGAUGE];
    int bad = gauges_settle(fd, base, cur);

    if (bad == GAUGES_UNREADABLE) {
        *was = *now = -1;
        return "unreadable";
    }
    if (bad < 0)
        return NULL;
    *was = base[bad];
    *now = cur[bad];
    return gauges[bad];
}

/* name_attach() makes a CHF_DISCONNECT channel: the server side of each client
 * connection lives until the owner receives the disconnect notice and detaches
 * its scoid. The parent has no dispatch loop, so this thread plays that part.
 */
enum { DRAIN_POLL_NS = 100000000 };

struct drain {
    int chid;
    atomic_int stop;
};

static void *killspawn_drain(void *arg)
{
    struct drain *d = arg;

    while (!atomic_load(&d->stop)) {
        struct _notification n;
        uint64_t timeout_ns = DRAIN_POLL_NS;

        (void) __timer_timeout(CLOCK_MONOTONIC, RTMUX_TIMEOUT_RECEIVE, NULL, &timeout_ns, NULL);
        if (msg_receive_notification(d->chid, &n, sizeof n, NULL) == 0 &&
            n.code == _NOTIFICATION_CODE_DISCONNECT)
            (void) __connect_detach((uint64_t) n.scoid);
    }
    return NULL;
}

/* The negative control's reap hold in ms, or 0 (--killspawn --slow-reap MS). */
unsigned killspawn_slow_reap_ms;

static void test_killspawn(void)
{
    long base[NGAUGE], prev[NGAUGE], now[NGAUGE];
    name_attach_t *attach;
    const char *why = NULL;
    char msg[160];
    int pfd[2] = {-1, -1};
    struct drain drain = {.chid = -1};
    pthread_t drain_th;
    int draining = 0;
    int fd, round, bad = -1, stable = 0;
    long slow0 = -1, slow1 = -1;
    pid_t last = -1;

    fd = open("/sys/kstats", O_RDONLY);
    attach = name_attach(NULL, "killspawn", 0);
    if (fd < 0 || !attach || pipe(pfd) != 0 || fcntl(pfd[0], F_SETFL, O_NONBLOCK) != 0) {
        test_fail("killspawn fixture", strerror(errno));
        goto out;
    }

    drain.chid = attach->chid;
    if (pthread_create(&drain_th, NULL, killspawn_drain, &drain) != 0) {
        test_fail("killspawn fixture", "drain thread");
        goto out;
    }
    draining = 1;

    for (round = 0; round < KILLSPAWN_WARMUP && !why; round++)
        why = killspawn_round(pfd, &last);
    /* Baseline: KS_BASE_SAMPLES equal samples KS_BASE_GAP_MS apart, once the
     * last warm-up child is gone. Reaped is not gone, and a process that boot
     * left still ending dropped the process gauge below a baseline taken over
     * a few tens of ms, which every round was then measured against.
     */
    for (int waited = 0; !why && last > 0 && !kb_process_gone(last); waited += KS_POLL_MS) {
        if (waited >= KS_LATE_MS) {
            why = "last warm-up child not gone";
            break;
        }
        sleep_ms(KS_POLL_MS);
    }
    memset(prev, -1, sizeof prev);
    for (int i = 0; i < KS_LATE_MS / KS_BASE_GAP_MS && stable < KS_BASE_SAMPLES - 1 && !why;
         i++) {
        if (gauge_sample(fd, base) != 0) {
            why = "kstats unreadable";
            break;
        }
        stable = memcmp(base, prev, sizeof base) ? 0 : stable + 1;
        memcpy(prev, base, sizeof prev);
        if (stable < KS_BASE_SAMPLES - 1)
            sleep_ms(KS_BASE_GAP_MS);
    }
    if (!why && stable < KS_BASE_SAMPLES - 1)
        why = "gauges did not settle after warm-up";
    if (why) {
        test_fail("killspawn warm-up", why);
        goto out;
    }

    /* No kill of the rounds may take roottask over 100 ms to reap. */
    slow0 = kstats_value("exit.reap_over_100ms");
    if (killspawn_slow_reap_ms) {
        char ppid[16], ms[16];

        snprintf(ppid, sizeof ppid, "%d", (int) getpid());
        snprintf(ms, sizeof ms, "%u", killspawn_slow_reap_ms);
        if (inject_run("slow-reap", ppid, ms) != 0) {
            test_fail("killspawn fixture", "slow-reap arm failed");
            goto out;
        }
        printf("killspawn: negative control: one reap held %s ms\n", ms);
    }
    for (round = 0; round < KILLSPAWN_ROUNDS; round++) {
        if ((why = killspawn_round(pfd, &last)))
            break;
        bad = gauges_settle(fd, base, now);
        if (bad == GAUGES_UNREADABLE) {
            why = "kstats unreadable";
            break;
        }
        if (bad >= 0) {
            printf("killspawn: gauge %s base=%ld now=%ld round=%d\n", gauges[bad],
                   base[bad], now[bad], round);
            /* Tell a slow teardown from a leak: wait longer, report both. */
            for (int w = 0; w < KS_LATE_MS && gauge_sample(fd, now) == 0 && now[bad] != base[bad];
                 w += KS_POLL_MS)
                sleep_ms(KS_POLL_MS);
            printf("killspawn: gauge %s %s after a further %d ms (now=%ld)\n", gauges[bad],
                   now[bad] == base[bad] ? "recovered" : "still diverged", KS_LATE_MS,
                   now[bad]);
            break;
        }
    }
    if (why) {
        snprintf(msg, sizeof msg, "round %d: %s", round, why);
        test_fail("killspawn", msg);
    } else if (bad >= 0) {
        test_fail("killspawn", "gauge did not return to baseline");
    } else if ((slow1 = kstats_value("exit.reap_over_100ms")) != slow0 || slow0 < 0) {
        snprintf(msg, sizeof msg, "exit.reap_over_100ms %ld -> %ld, exit.reap_max_ns %ld",
                 slow0, slow1, kstats_value("exit.reap_max_ns"));
        test_fail("killspawn reap time", msg);
    } else {
        test_ok("killspawn 1000 rounds return thread/connect/channel/process to baseline");
    }
out:
    if (draining) {
        atomic_store(&drain.stop, 1);
        (void) pthread_join(drain_th, NULL);
    }
    if (pfd[0] >= 0) {
        (void) close(pfd[0]);
        (void) close(pfd[1]);
    }
    if (attach)
        (void) name_detach(attach, 0);
    if (fd >= 0)
        (void) close(fd);
}

static void test_census_reports_unreadable_proc(void);

void test_leak(void)
{
    test_killspawn();
    test_shared_text();
    test_census_reports_unreadable_proc();
}

/* per-operation gauge regressions */

enum { GAUGE_PAIRS = 100, GAUGE_CHILDREN = 10, GAUGE_FAILED_SPAWNS = 8 };

/* A gauge as the checks compare it. soul.timer.used counts the timeout timer
 * every live thread holds: a roottask or pipe-server pool thread added during a
 * batch adds one that belongs to a live thread, and the raw count then stays
 * one above its baseline although nothing leaked. Compare the timers no live
 * thread owns (pool_adjust); a leaked timer is one of those.
 */
static long gauge_value(const char *snap, const char *key)
{
    long v = kstats_get(snap, key);

    if (v < 0 || strcmp(key, "soul.timer.used"))
        return v;
    return kstats_get(snap, "timeout.live") < 0 ? -1 : pool_adjust(snap, key, v);
}

/* Value of "key" once it equals base, or the last value seen after
 * KS_SETTLE_MS: process, thread and connection teardown is asynchronous.
 */
static long gauge_settle(int fd, const char *key, long base)
{
    char snap[KS_BUF];
    long v = -1;

    for (int waited = 0; waited <= KS_SETTLE_MS; waited += KS_POLL_MS) {
        if (kstats_read(fd, snap, sizeof snap) <= 0)
            return -1;
        if ((v = gauge_value(snap, key)) == base)
            break;
        sleep_ms(KS_POLL_MS);
    }
    return v;
}

/* Baseline: the first value that two samples in a row agree on. */
static long gauge_stable(int fd, const char *key)
{
    char snap[KS_BUF];
    long prev = -1, v = -1;

    for (int waited = 0; waited <= KS_SETTLE_MS; waited += KS_POLL_MS) {
        if (kstats_read(fd, snap, sizeof snap) <= 0)
            return -1;
        v = gauge_value(snap, key);
        if (v == prev)
            break;
        prev = v;
        sleep_ms(KS_POLL_MS);
    }
    return v;
}

static void gauge_check(int fd, const char *what, const char *key, long base)
{
    char name[64], detail[96];
    long now = gauge_settle(fd, key, base);

    snprintf(name, sizeof name, "%s keeps %s at baseline", what, key);
    snprintf(detail, sizeof detail, "base=%ld now=%ld%s", base, now,
             strcmp(key, "soul.timer.used") ? "" : " (timers no live thread owns)");
    check(base >= 0 && now == base, name, detail);
}

/* GAUGE_PAIRS pipe()/close() pairs. Every pair used to leave one connect to the
 * pipe server behind: closing the last descriptor of a connection never told
 * the server, which therefore never detached its end. The pipe server's worker
 * pool grows on demand, so soul.thread.used is deliberately not compared.
 */
static void test_pipe_gauge(int fd)
{
    int pfd[2], made = 0;
    long connect0, channel0, process0;

    for (int i = 0; i < 8 && pipe(pfd) == 0; i++) { /* let the server pool settle */
        (void) close(pfd[0]);
        (void) close(pfd[1]);
    }
    connect0 = gauge_stable(fd, "soul.connect.used");
    channel0 = gauge_stable(fd, "soul.channel.used");
    process0 = gauge_stable(fd, "soul.process.used");
    while (made < GAUGE_PAIRS && pipe(pfd) == 0) {
        made++;
        (void) close(pfd[0]);
        (void) close(pfd[1]);
    }
    check(made == GAUGE_PAIRS, "pipe-gauge pipe() pairs", strerror(errno));
    gauge_check(fd, "100 pipe()/close() pairs", "soul.connect.used", connect0);
    gauge_check(fd, "100 pipe()/close() pairs", "soul.channel.used", channel0);
    gauge_check(fd, "100 pipe()/close() pairs", "soul.process.used", process0);
}

/* Children that sleep once and exit, reaped with waitpid, and spawns that fail
 * to load: none may leave a process or a per-thread timeout timer behind. A
 * failed spawn used to stay a zombie, a waitpid that won the race against the
 * last thread's exit left the reaped child pinned, and a thread that exited
 * after sleeping never freed its timeout timer. One batch: spawn, wait and reap
 * GAUGE_CHILDREN children, then try a spawn and an exec of a missing binary
 * GAUGE_FAILED_SPAWNS times. *ok counts children that exited 0, *failed the
 * attempts that failed as they must.
 */
static void spawn_batch(int *ok, int *failed)
{
    char *nap_argv[] = {"syscall_testing", "--gauge-nap", NULL};
    char *bad_argv[] = {"x", NULL};

    *ok = *failed = 0;
    for (int i = 0; i < GAUGE_CHILDREN; i++) {
        pid_t pid;
        int status;

        if (posix_spawn(&pid, "/bin/syscall_testing", NULL, NULL, nap_argv, NULL) == 0 &&
            waitpid(pid, &status, 0) == pid && WIFEXITED(status) && !WEXITSTATUS(status))
            (*ok)++;
    }
    for (int i = 0; i < GAUGE_FAILED_SPAWNS; i++) {
        pid_t pid;

        if (i & 1 ? posix_spawn(&pid, "/rtmux-no-such-binary", NULL, NULL, bad_argv, NULL) != 0
                  : execv("/rtmux-no-such-binary", bad_argv) == -1)
            (*failed)++;
    }
}

static void test_spawn_gauge(int fd)
{
    long process0, timer0;
    int ok, failed;

    char snap[KS_BUF];
    long pa0 = -1, pa1 = -1;

    spawn_batch(&ok, &failed); /* warm up */
    process0 = gauge_stable(fd, "soul.process.used");
    timer0 = gauge_stable(fd, "soul.timer.used");
    if (kstats_read(fd, snap, sizeof snap) > 0)
        pa0 = kstats_get(snap, "pa.free_bytes");
    spawn_batch(&ok, &failed);
    if (kstats_read(fd, snap, sizeof snap) > 0)
        pa1 = kstats_get(snap, "pa.free_bytes");
    /* Physical memory is not a soul pool: report what a batch kept. */
    printf("spawn-gauge: pa.free_bytes %ld -> %ld (%ld bytes per child)\n", pa0, pa1,
           (pa0 - pa1) / GAUGE_CHILDREN);
    check(ok == GAUGE_CHILDREN, "spawn-gauge nap children exit 0", "child failed or was not reaped");
    check(failed == GAUGE_FAILED_SPAWNS, "spawn-gauge missing binary fails",
          "spawn or exec of a missing binary must fail");
    gauge_check(fd, "spawn, nap, exit, reap", "soul.process.used", process0);
    gauge_check(fd, "spawn, nap, exit, reap", "soul.timer.used", timer0);
}

/* fixtures for the gauge regressions */

struct dr_state {
    atomic_int coid;
    atomic_int stop;
};

static void *dr_sender(void *arg)
{
    struct dr_state *d = arg;
    char out[8] = "ping", in[8];

    while (!atomic_load(&d->stop)) {
        int c = atomic_load(&d->coid);

        if (c >= 0)
            (void) msg_send(c, out, sizeof out, in, sizeof in);
        else
            sched_yield();
    }
    return NULL;
}

enum { DR_SENDERS = 3, DR_ITERS = 100, LINGER_THREADS = 6 };

/* Sibling threads MsgSend on a coid while the main thread detaches it (the last
 * reference, so the server gets its disconnect notice) and attaches a fresh
 * one.
 */
static int detach_race_child(pid_t server, int chid)
{
    static struct dr_state d;
    pthread_t th[DR_SENDERS];
    int started = 0, rc = EXIT_SUCCESS;

    atomic_store(&d.coid, -1);
    for (; started < DR_SENDERS; started++)
        if (pthread_create(&th[started], NULL, dr_sender, &d) != 0)
            return EXIT_FAILURE;
    for (int i = 0; i < DR_ITERS; i++) {
        int c = connect_attach(0, server, chid, 0, 0), old;

        if (c < 0) {
            rc = EXIT_FAILURE;
            break;
        }
        atomic_store(&d.coid, c);
        if (i % 5 == 0)
        for (int y = 0; y < 20; y++)
            sched_yield();

        /* Drop the only reference from under senders that already loaded the
         * number: the race the last-drop notice has to survive.
         */
        old = atomic_exchange(&d.coid, -1);
        (void) __connect_detach((uint64_t) old);
    }
    atomic_store(&d.stop, 1);
    for (int i = 0; i < started; i++)
        (void) pthread_join(th[i], NULL);
    return rc;
}

/* A timed MsgSend whose reply the parent withholds: the child is killed with
 * its reply timeout armed.
 */
static int timed_send_child(pid_t server, int chid)
{
    uint64_t ns = 60ULL * 1000000000ULL;
    char out[8] = "ping", in[8];
    int c = connect_attach(0, server, chid, 0, 0);

    if (c < 0)
        return EXIT_FAILURE;
    if (__timer_timeout(CLOCK_MONOTONIC, RTMUX_TIMEOUT_REPLY, NULL, &ns, NULL) == -1)
        return EXIT_FAILURE;
    (void) msg_send(c, out, sizeof out, in, sizeof in);
    return EXIT_SUCCESS;
}

struct orphan {
    int coid;
};

static void *orphan_sender(void *arg)
{
    struct orphan *o = arg;
    char out[8] = "ping", in[8];

    (void) msg_send(o->coid, out, sizeof out, in, sizeof in);
    return NULL;
}

/* One thread blocks in MsgSend; the main thread then closes the only descriptor
 * and waits to be killed. The sender's reference is then the last one, so the
 * dying thread's drop must finish the connection (Q65 b).
 */
static int orphan_send_child(pid_t server, int chid)
{
    static struct orphan o;
    pthread_t th;

    o.coid = connect_attach(0, server, chid, 0, 0);
    if (o.coid < 0 || pthread_create(&th, NULL, orphan_sender, &o) != 0)
        return EXIT_FAILURE;
    sleep_ms(100); /* the parent sees the message arrive; this only orders the close after it */
    (void) __connect_detach((uint64_t) o.coid);
    for (;;)
        sleep_ms(1000);
}

static void *linger_thread(void *arg)
{
    (void) arg;
    sleep_ms(1000);
    return NULL;
}

/* Many sleeping threads, so the process takes a while to lose its last one
 * after exit() has already posted its status.
 */
static int linger_child(void)
{
    pthread_t th;

    for (int i = 0; i < LINGER_THREADS; i++)
        if (pthread_create(&th, NULL, linger_thread, NULL) != 0)
            return EXIT_FAILURE;
    return EXIT_SUCCESS;
}

/* Detach from the parent (NOZOMBIE), then exit a moment later. */
static int detach_exit_child(void)
{
    if (rtmux_detach(EXIT_SUCCESS) == -1)
        return EXIT_FAILURE;
    sleep_ms(20);
    return EXIT_SUCCESS;
}

/* ATTACH_CHURN attaches and detaches of one connection each, against a
 * channel in another process that asked for no disconnect notice.
 */
#define ATTACH_CHURN 16384

static int attach_churn_child(pid_t server, int chid)
{
    for (int i = 0; i < ATTACH_CHURN; i++) {
        int coid = connect_attach(0, server, chid, 0, RTMUX_FLG_COF_NOSHARE);

        if (coid == -1) {
            printf("attach churn: attach %d failed: %s\n", i, strerror(errno));
            return EXIT_FAILURE;
        }
        if (__connect_detach((uint64_t) coid) != 0) {
            printf("attach churn: detach %d failed: %s\n", i, strerror(errno));
            return EXIT_FAILURE;
        }
    }
    return EXIT_SUCCESS;
}

int gauge_child(int argc, char **argv)
{
    pid_t server = argc > 3 ? (pid_t) atoi(argv[2]) : 0;
    int chid = argc > 3 ? atoi(argv[3]) : -1;

    if (!strcmp(argv[1], "--gauge-nap")) { /* sleep once: arms this thread's timeout timer */
        sleep_ms(5);
        return EXIT_SUCCESS;
    }
    if (!strcmp(argv[1], "--gauge-detach-race"))
        return detach_race_child(server, chid);
    if (!strcmp(argv[1], "--gauge-attach-churn"))
        return attach_churn_child(server, chid);
    if (!strcmp(argv[1], "--gauge-timed-send"))
        return timed_send_child(server, chid);
    if (!strcmp(argv[1], "--gauge-orphan-send"))
        return orphan_send_child(server, chid);
    if (!strcmp(argv[1], "--gauge-linger"))
        return linger_child();
    if (!strcmp(argv[1], "--gauge-detach-exit"))
        return detach_exit_child();
    return EXIT_FAILURE;
}

/* A server thread: answer every message at once until the channel is destroyed.
 * With held set, answer none: park the first rcvid in *held and fail it once
 * stop is raised, or acknowledge its UNBLOCK notification when requested.
 */
struct srv {
    int chid;
    atomic_int *held;
    atomic_int stop;
    int unblock, unblocked;
};

static void *srv_thread(void *arg)
{
    struct srv *sv = arg;
    union {
        char msg[16];
        struct _notification n;
    } buf;

    for (;;) {
        int rcvid = msg_receive(sv->chid, &buf, sizeof buf, NULL);

        if (rcvid < 0)
            return NULL;
        if (rcvid == 0) { /* a notification may be delivered here too */
            if (buf.n.code == _NOTIFICATION_CODE_DISCONNECT)
                (void) __connect_detach((uint64_t) buf.n.scoid);
            continue;
        }
        if (sv->held) {
            atomic_store(sv->held, rcvid);
            if (sv->unblock) {
                struct _notification n;
                uint64_t ns = (uint64_t) ACK_TIMEOUT_MS * 1000000;

                if (__timer_timeout(CLOCK_MONOTONIC, RTMUX_TIMEOUT_RECEIVE,
                                    NULL, &ns, NULL) == -1) {
                    sv->unblocked = -1;
                } else {
                    sv->unblocked = msg_receive_notification(sv->chid, &n, sizeof n,
                                                             NULL) == 0 &&
                                    n.code == _NOTIFICATION_CODE_UNBLOCK &&
                                    n.value.sival_int == rcvid;
                    if (__timer_timeout(CLOCK_MONOTONIC, 0, NULL, NULL, NULL) == -1)
                        sv->unblocked = -1;
                }
            } else {
                while (!atomic_load(&sv->stop))
                    sleep_ms(1);
            }
            (void) msg_error(rcvid, EINTR);
            return NULL;
        }
        (void) msg_reply(rcvid, 0, NULL, 0);
    }
}

/* The disconnect notices of a CHF_DISCONNECT channel: detach each scoid. */
static void *srv_drain(void *arg)
{
    struct srv *sv = arg;

    while (!atomic_load(&sv->stop)) {
        struct _notification n;
        uint64_t timeout_ns = 50000000ULL;

        (void) __timer_timeout(CLOCK_MONOTONIC, RTMUX_TIMEOUT_RECEIVE, NULL, &timeout_ns, NULL);
        if (msg_receive_notification(sv->chid, &n, sizeof n, NULL) == 0 &&
            n.code == _NOTIFICATION_CODE_DISCONNECT)
            (void) __connect_detach((uint64_t) n.scoid);
    }
    return NULL;
}

static pid_t gauge_spawn(const char *flag, int chid)
{
    char pidarg[16], chidarg[16];
    char *argv[] = {"syscall_testing", (char *) flag, pidarg, chidarg, NULL};
    pid_t pid;

    snprintf(pidarg, sizeof pidarg, "%d", (int) getpid());
    snprintf(chidarg, sizeof chidarg, "%d", chid);
    return posix_spawn(&pid, "/bin/syscall_testing", NULL, NULL, argv, NULL) == 0 ? pid : -1;
}

static int reaped_clean(pid_t pid)
{
    int status;

    return pid > 0 && waitpid(pid, &status, 0) == pid && WIFEXITED(status) &&
           WEXITSTATUS(status) == EXIT_SUCCESS;
}

static pid_t waitpid_bounded(pid_t pid, int *status)
{
    uint64_t ns = (uint64_t) ACK_TIMEOUT_MS * 1000000;
    pid_t got;
    int saved;

    if (__timer_timeout(CLOCK_MONOTONIC, RTMUX_TIMEOUT_SEND | RTMUX_TIMEOUT_REPLY,
                        NULL, &ns, NULL) == -1)
        return -1;
    got = waitpid(pid, status, 0);
    saved = errno;
    if (__timer_timeout(CLOCK_MONOTONIC, 0, NULL, NULL, NULL) == -1)
        test_fail("waitpid fixture", "could not clear timeout");
    errno = saved;
    return got;
}

/* A bounded wait failed. Reap the helper before checking the process count. */
static int reap_inject(pid_t pid)
{
    int status;

    (void) kill(pid, SIGKILL);
    if (waitpid_bounded(pid, &status) == pid)
        return 1;
    test_fail("exit-unblock cleanup", strerror(errno));
    return 0;
}

/* CONFIG_DEBUG_INJECT holds the child's _PROC_EXIT transfer claim until the
 * second teardown pass defers it. Reaping must finish once the claim is gone.
 * The status query makes an ordinary (uninjected) exit fail this fixture.
 */
static void test_deferred_exit(int fd)
{
    char pidarg[16];
    char *argv[] = {"inject", "defer-exit", NULL};
    char *query[] = {"inject", "exit-status", pidarg, NULL};
    pid_t pid, got = -1;
    int status = 0, wait_error = 0;
    long process0;

    if (access("/bin/inject", X_OK) != 0) {
        test_skip("exit-unblock", "needs CONFIG_DEBUG_INJECT");
        return;
    }
    process0 = gauge_stable(fd, "soul.process.used");
    if (posix_spawn(&pid, "/bin/inject", NULL, NULL, argv, NULL) != 0) {
        test_fail("exit-unblock fixture", "spawn inject");
        return;
    }
    got = waitpid_bounded(pid, &status);
    wait_error = errno;
    if (got == pid && WIFEXITED(status) && WEXITSTATUS(status) == 77) {
        test_skip("exit-unblock", "needs SMP_MSGOPT");
        return;
    }
    if (got == pid && WIFEXITED(status) && WEXITSTATUS(status) == 78) {
        test_fail("exit-unblock fixture", "system thread retirement timed out");
    } else if (got == pid && WIFEXITED(status) && WEXITSTATUS(status) == 79) {
        test_fail("exit-unblock fixture",
                  "an earlier exit hold is still outstanding");
    } else {
        check(got == pid && WIFEXITED(status) && WEXITSTATUS(status) == EXIT_SUCCESS,
              "waitpid after deferred _PROC_EXIT",
              got == -1 ? strerror(wait_error) : "unexpected child status");
        if (got != pid && !reap_inject(pid))
            return;
        snprintf(pidarg, sizeof pidarg, "%d", (int) pid);
        if (posix_spawn(&pid, "/bin/inject", NULL, NULL, query, NULL) != 0) {
            test_fail("exit-unblock fixture", "spawn exit-status");
            goto out;
        }
        got = waitpid_bounded(pid, &status);
        if (got != pid && !reap_inject(pid))
            return;
        int rc = got == pid && WIFEXITED(status) ? WEXITSTATUS(status) : -1;

        if (rc < 0 || rc == 3) {
            test_fail("exit-unblock fixture", "exit status query failed");
        } else if (rc == 2) {
            test_fail("exit-unblock fixture", "hold precondition not met");
        } else {
            check(rc == 0, "exit-unblock second pass deferred",
                  "transfer claim did not defer teardown");
        }
    }
out:
    gauge_check(fd, "exit after deferred second pass", "soul.process.used",
                process0);
}

/* A multi-thread client detaches and re-attaches a coid while its siblings
 * MsgSend on it, against a CHF_DISCONNECT server and a plain one. The last
 * detach of a coid sends the disconnect notice (CHF_DISCONNECT) while a sibling
 * may be between looking the connection up and publishing itself as a sender:
 * ksys_msg_sendv takes its connection reference before publishing, so that send
 * either holds the last reference (and is replied to or swept) or fails with
 * EBADF. The test pins that this stays crash-free (no links underflow), strands
 * no sender, reaps the child, and leaves every gauge at baseline once the
 * channel is gone. Only an SMP run can interleave the detach with a send; at
 * CPUS=1 it still covers the single-hart orderings.
 */
static void test_detach_race(int fd)
{
    static const unsigned flags[2] = {RTMUX_FLG_CHF_DISCONNECT, 0};
    static const char *const names[2] = {"detach-race CHF_DISCONNECT", "detach-race plain"};

    for (int k = 0; k < 2; k++) {
        long connect0 = gauge_stable(fd, "soul.connect.used");
        long channel0 = gauge_stable(fd, "soul.channel.used");
        long process0 = gauge_stable(fd, "soul.process.used");
        struct srv sv = {.chid = channel_create(flags[k])};
        pthread_t tsrv[2];
        int nsrv = 0;
        pid_t pid;

        if (sv.chid < 0) {
            test_fail("detach-race channel_create", strerror(errno));
            return;
        }
        for (int i = 0; i < 2; i++)
            if (pthread_create(&tsrv[nsrv], NULL, i ? srv_drain : srv_thread, &sv) == 0)
                nsrv++;
        pid = gauge_spawn("--gauge-detach-race", sv.chid);
        check(reaped_clean(pid), names[k], "multi-thread client crashed or was not reaped");
        atomic_store(&sv.stop, 1);
        (void) channel_destroy(sv.chid);
        for (int i = 0; i < nsrv; i++)
            (void) pthread_join(tsrv[i], NULL);
        gauge_check(fd, names[k], "soul.connect.used", connect0);
        gauge_check(fd, names[k], "soul.channel.used", channel0);
        gauge_check(fd, names[k], "soul.process.used", process0);
    }
}

/* A client in another process attaches and detaches ATTACH_CHURN times against
 * a channel that asked for no disconnect notice, and the server never detaches
 * a scoid (it is told of none). Each last detach used to leave the server's
 * side published until the channel was destroyed: one chancons slot and one
 * connect soul each, so the count grew with every cycle and the attach failed
 * (EAGAIN) after about 12900. The gauge is read before the destroy, which
 * would reap them. Now the next attach reaps the last one's predecessors, so
 * a few connections are left (the last, and those awaiting a grace period).
 */
static void test_attach_churn(int fd)
{
    long connect0 = gauge_stable(fd, "soul.connect.used"), now;
    int chid = channel_create(0);
    char detail[64];
    pid_t pid;

    if (chid < 0) {
        test_fail("attach churn channel_create", strerror(errno));
        return;
    }
    pid = gauge_spawn("--gauge-attach-churn", chid);
    check(reaped_clean(pid), "attach churn: the client's attaches all succeed",
          "an attach or detach failed, or the client was not reaped");
    /* The last client's connection waits for the next attach to its server, and
     * a few reaped ones for the grace period their free waits for.
     */
    now = gauge_settle(fd, "soul.connect.used", connect0);
    snprintf(detail, sizeof detail, "base=%ld now=%ld", connect0, now);
    check(connect0 >= 0 && now >= connect0 && now - connect0 <= 8,
          "attach churn on a plain channel leaves a few connections", detail);
    (void) channel_destroy(chid);
}

/* A process killed while its thread waits in a timed MsgSend (reply timeout
 * armed) must free that timer, not crash or leak it. A live CHF_UNBLOCK
 * server must still receive the request's UNBLOCK notification during teardown.
 */
static void test_timed_send_kill(int fd, int unblock)
{
    int chid = channel_create(unblock ? RTMUX_FLG_CHF_UNBLOCK : 0);
    struct srv sv = {.chid = chid, .unblock = unblock};
    atomic_int held = 0;
    pthread_t th;
    long timer0, process0;
    pid_t pid;
    int status, reaped, waited = 0;

    if (sv.chid < 0) {
        test_fail("timed-send channel_create", strerror(errno));
        return;
    }
    sv.held = &held;
    timer0 = gauge_stable(fd, "soul.timer.used");
    process0 = gauge_stable(fd, "soul.process.used");
    if (pthread_create(&th, NULL, srv_thread, &sv) != 0) {
        test_fail("timed-send server thread", strerror(errno));
        (void) channel_destroy(sv.chid);
        return;
    }
    pid = gauge_spawn("--gauge-timed-send", sv.chid);
    while (pid > 0 && !atomic_load(&held) && waited < ACK_TIMEOUT_MS) {
        sleep_ms(KS_POLL_MS);
        waited += KS_POLL_MS;
    }
    check(atomic_load(&held) != 0, "timed-send child reached the server", "no message arrived");
    if (pid > 0 && kill(pid, SIGKILL) != 0)
        test_fail("timed-send kill", strerror(errno));
    reaped = pid > 0 && waitpid_bounded(pid, &status) == pid;
    check(reaped && WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL,
          "timed-send child reaped", "child was not reaped as SIGKILLed");
    atomic_store(&sv.stop, 1);
    if (!atomic_load(&held)) {
        (void) channel_destroy(chid);
        chid = -1;
    }
    (void) pthread_join(th, NULL);
    if (unblock && atomic_load(&held)) {
        if (sv.unblocked < 0)
            test_fail("timed-send fixture", "could not set or clear receive timeout");
        else
            check(sv.unblocked, "SIGKILL delivers UNBLOCK to a live server",
                  "missing UNBLOCK notification for the blocked request");
    }
    if (chid != -1)
        (void) channel_destroy(chid);
    if (!reaped && pid > 0 && waitpid_bounded(pid, &status) == pid) {
        test_fail("timed-send child reaped", "only after the server answered");
        reaped = 1;
    }
    if (!reaped)
        return;
    gauge_check(fd, "SIGKILL in a timed MsgSend", "soul.timer.used", timer0);
    gauge_check(fd, "SIGKILL in a timed MsgSend", "soul.process.used", process0);
}

/* A process killed while a thread is blocked in MsgSend on a connection whose
 * descriptor a sibling already closed: the dying sender holds the last
 * reference. The soul must go back (the disconnect notice reaches the server,
 * which detaches its scoid) while the channel is still alive.
 *
 * Opt-in (`syscall_testing --orphan-send`), not in test_gauges(): on the dev
 * tree at CPUS=2 it hangs about 1 run in 3 after the gauge checks, with one
 * hart in rcu_sched_synchronize() under ksys_connect_detach() and the other
 * inside ksys_msg_receivev() (Q67). It passes with or without a change to
 * exit.c, so it does not pin the Q65 b drop; it is kept as a reproducer.
 */
void test_orphan_send_kill(void)
{
    int fd = open("/sys/kstats", O_RDONLY);

    struct srv sv = {.chid = channel_create(RTMUX_FLG_CHF_DISCONNECT)};
    struct srv drain = {.chid = sv.chid};
    atomic_int held = 0;
    pthread_t th, dth;
    long connect0, process0;
    pid_t pid;
    int status, waited = 0, nth = 0;

    if (fd < 0 || sv.chid < 0) {
        test_fail("orphan-send fixture", strerror(errno));
        if (fd >= 0)
            (void) close(fd);
        return;
    }
    sv.held = &held;
    connect0 = gauge_stable(fd, "soul.connect.used");
    process0 = gauge_stable(fd, "soul.process.used");
    nth += pthread_create(&th, NULL, srv_thread, &sv) == 0;
    nth += (pthread_create(&dth, NULL, srv_drain, &drain) == 0) << 1;
    pid = gauge_spawn("--gauge-orphan-send", sv.chid);
    while (pid > 0 && !atomic_load(&held) && waited < ACK_TIMEOUT_MS) {
        sleep_ms(KS_POLL_MS);
        waited += KS_POLL_MS;
    }
    check(atomic_load(&held) != 0, "orphan-send child reached the server", "no message arrived");
    sleep_ms(300); /* the child closes its descriptor 100 ms after sending */
    if (pid > 0)
        (void) kill(pid, SIGKILL);
    check(pid > 0 && waitpid(pid, &status, 0) == pid, "orphan-send child reaped",
          "child was not reaped after SIGKILL");
    gauge_check(fd, "SIGKILL with the last reference held by a blocked sender",
                "soul.connect.used", connect0);
    gauge_check(fd, "SIGKILL with the last reference held by a blocked sender",
                "soul.process.used", process0);
    atomic_store(&sv.stop, 1);
    atomic_store(&drain.stop, 1);
    if (nth & 1)
        (void) pthread_join(th, NULL);
    (void) channel_destroy(sv.chid);
    if (nth & 2)
        (void) pthread_join(dth, NULL);
    (void) close(fd);
}

/* The parent polls waitpid(WNOHANG) as fast as it can while the child sheds its
 * sleeping threads, so the status is usually collected after proc_exit posted
 * it but before the last thread is gone; a detached (NOZOMBIE) child is never
 * waited for at all. Neither may leave the process behind.
 */
static void test_reap_races(int fd)
{
    long process0 = gauge_stable(fd, "soul.process.used");
    int ok = 0;

    for (int i = 0; i < GAUGE_CHILDREN; i++) {
        pid_t pid = gauge_spawn("--gauge-linger", -1);
        int status;

        while (pid > 0) {
            pid_t r = waitpid(pid, &status, WNOHANG);

            if (r == pid) {
                ok += WIFEXITED(status);
                break;
            }
            if (r < 0)
                break;
        }
    }
    check(ok == GAUGE_CHILDREN, "reap-race children exit", "a child was lost");
    gauge_check(fd, "polling waitpid against a lingering last thread", "soul.process.used",
                process0);

    ok = 0;
    for (int i = 0; i < GAUGE_CHILDREN; i++)
        ok += reaped_clean(gauge_spawn("--gauge-detach-exit", -1));
    check(ok == GAUGE_CHILDREN, "detached children report at detach", "waitpid after detach");
    gauge_check(fd, "detached (NOZOMBIE) children", "soul.process.used", process0);
}

/* Opt-in reproducer: just the detach race, laps times over. */
void test_detach_race_laps(int laps)
{
    int fd = open("/sys/kstats", O_RDONLY);

    if (fd < 0) {
        test_fail("detach-race open /sys/kstats", strerror(errno));
        return;
    }
    for (int i = 0; i < laps; i++)
        test_detach_race(fd);
    (void) close(fd);
}

void test_exit_unblock(void)
{
    int fd = open("/sys/kstats", O_RDONLY);

    if (fd < 0) {
        test_fail("exit-unblock open /sys/kstats", strerror(errno));
        return;
    }
    test_deferred_exit(fd);
    test_timed_send_kill(fd, 1);
    (void) close(fd);
}

void test_gauges(void)
{
    int fd = open("/sys/kstats", O_RDONLY);

    if (fd < 0) {
        test_fail("gauges open /sys/kstats", strerror(errno));
        return;
    }
    test_deferred_exit(fd);
    test_pipe_gauge(fd);
    test_spawn_gauge(fd);
    test_reap_races(fd);
    test_timed_send_kill(fd, 0);
    test_timed_send_kill(fd, 1);
    test_detach_race(fd);
    test_attach_churn(fd);
    (void) close(fd);
}

/* lap gauge comparison */

struct pool_gauge {
    char name[48];
    long base;
};

static struct pool_gauge lap_base[KS_POOLS];
static int lap_npools;

/* Every soul.<pool>.used value in a snapshot, in file order. */
static int pools_parse(const char *snap, struct pool_gauge *out)
{
    int n = 0;

    for (const char *p = snap; p && *p && n < KS_POOLS;
         p = strchr(p, '\n') ? strchr(p, '\n') + 1 : NULL) {
        const char *eq = strchr(p, '=');
        size_t len = eq ? (size_t) (eq - p) : 0;

        if (len > 10 && len < sizeof out[0].name && !strncmp(p, "soul.", 5) &&
            !strncmp(p + len - 5, ".used", 5)) {
            memcpy(out[n].name, p, len);
            out[n].name[len] = '\0';
            out[n].base = strtol(eq + 1, NULL, 10);
            out[n].base = pool_adjust(snap, out[n].name, out[n].base);
            n++;
        }
    }
    return n;
}

/* Sample the live counts between laps. Lap 1 is a warm-up (lazily created
 * per-thread timers and pool threads reach their steady state there and in lap
 * 2), so nothing is sampled; the end of lap LAP_BASELINE records the baseline;
 * later laps report every pool above it, after up to KS_SETTLE_MS for
 * asynchronous teardown.
 *
 * Returns the number that grew.
 */
static int lap_check_fd(int lap, int fd)
{
    struct pool_gauge cur[KS_POOLS], prev[KS_POOLS];
    char snap[KS_BUF];
    int grown = 0, n = 0, prev_n = -1;

    if (lap < LAP_BASELINE)
        return 0;
    for (int waited = 0; waited <= KS_SETTLE_MS; waited += KS_POLL_MS) {
        if (kstats_read(fd, snap, sizeof snap) <= 0) {
            printf("lap=%d kstats: unreadable: %s\n", lap, strerror(errno));
            return 1;
        }
        n = pools_parse(snap, cur);
        if (!lap_npools) { /* baseline: first sample that matches its predecessor */
            int same = prev_n == n;

            for (int i = 0; same && i < n; i++)
                same = cur[i].base == prev[i].base;
            if (same || waited >= KS_SETTLE_MS) {
                memcpy(lap_base, cur, sizeof cur);
                lap_npools = n;
                return 0;
            }
            memcpy(prev, cur, sizeof cur);
            prev_n = n;
            sleep_ms(KS_POLL_MS);
            continue;
        }
        grown = 0;
        for (int i = 0; i < n && i < lap_npools; i++)
            grown += cur[i].base > lap_base[i].base;
        if (!grown || n != lap_npools)
            break;
        sleep_ms(KS_POLL_MS);
    }
    if (n != lap_npools) {
        printf("lap=%d kstats: pool set changed (%d -> %d)\n", lap, lap_npools, n);
        return 1;
    }
    for (int i = 0; i < n; i++)
        if (cur[i].base > lap_base[i].base)
            printf("lap=%d gauge %s base=%ld now=%ld\n", lap, cur[i].name,
                   lap_base[i].base, cur[i].base);
    return grown;
}

/* A fresh descriptor per call: a suite may close descriptors it did not open,
 * and the open/close pair leaves the connection count where it was.
 */
int leak_lap_check(int lap)
{
    int fd = open("/sys/kstats", O_RDONLY), grown;

    if (fd < 0) {
        printf("lap=%d kstats: open failed: %s\n", lap, strerror(errno));
        return 1;
    }
    grown = lap_check_fd(lap, fd);
    (void) close(fd);
    return grown;
}

/* Name every live process ("pid:name"), so a suite that leaves one behind says
 * which. Parameters:
 *   lap, suite : for the line prefix
 */
static void print_procs(int lap, const char *suite)
{
    DIR *d = opendir("/proc");
    struct dirent *de;

    if (!d)
        return;
    printf("lap=%d suite=%s procs:", lap, suite);
    while ((de = readdir(d))) {
        char path[64], name[48];
        int fd;
        ssize_t len;

        if (de->d_name[0] < '0' || de->d_name[0] > '9')
            continue;
        snprintf(path, sizeof path, "/proc/%s/name", de->d_name);
        name[0] = '\0';
        if ((fd = open(path, O_RDONLY)) >= 0) {
            if ((len = read(fd, name, sizeof name - 1)) > 0)
                name[len - (name[len - 1] == '\n')] = '\0';
            (void) close(fd);
        }
        printf(" %s:%s", de->d_name, name);
    }
    printf("\n");
    (void) closedir(d);
}

/* Per-suite attribution for --laps: after each suite, print every pool whose
 * settled live count differs from the count after the previous suite ("lap=<n>
 * suite=<name> gauge <pool> <before> -> <after>"). Settled means two samples 50
 * ms apart agree on pool names, values and thread.live. Read, format or settle
 * failures fail the lap and invalidate the baseline. Lap 1 only records, so a
 * pool value that changes only in lap 1 (lazy pool growth) stays silent.
 */
void leak_suite_delta(int lap, const char *suite)
{
    static struct pool_gauge before[KS_POOLS];
    static int before_n;
    static int have_before;
    static long live_before;
    long live, live_cur;
    struct __rtmux_mallocstats ms;
    struct pool_gauge cur[KS_POOLS], again[KS_POOLS];
    char snap[KS_BUF];
    int fd = open("/sys/kstats", O_RDONLY), n = 0, read_rc, settled = 0;

    if (fd < 0) {
        have_before = 0;
        test_fail("leak settle kstats open", strerror(errno));
        return;
    }
    for (int tries = 0; tries < 20; tries++) {
        read_rc = kstats_read(fd, snap, sizeof snap);
        if (read_rc <= 0 || (size_t) read_rc >= sizeof snap - 1)
            goto read_failed;
        n = pools_parse(snap, cur);
        if (!n || n == KS_POOLS)
            goto invalid_snapshot;
        live_cur = kstats_get(snap, "thread.live");
        if (live_cur < 0)
            goto invalid_snapshot;
        sleep_ms(50);
        read_rc = kstats_read(fd, snap, sizeof snap);
        if (read_rc <= 0 || (size_t) read_rc >= sizeof snap - 1)
            goto read_failed;
        int again_n = pools_parse(snap, again);
        live = kstats_get(snap, "thread.live");
        if (!again_n || again_n == KS_POOLS || live < 0)
            goto invalid_snapshot;
        if (again_n == n) {
            int same = live_cur == live;

            for (int i = 0; same && i < n; i++)
                same = cur[i].base == again[i].base &&
                       !strcmp(cur[i].name, again[i].name);
            if (same) {
                settled = 1;
                break;
            }
        }
    }
    (void) close(fd);
    if (!settled) {
        have_before = 0;
        test_fail("leak settle kstats", "did not settle after 20 tries");
        return;
    }

    /* Sample system-wide free physical bytes, roottask's heap, the kernel
     * heap and this process's live malloc payload at the same suite
     * boundary. A change in free physical bytes identifies the interval but
     * leaves ownership unknown. In the focused RV64 run, retained setenv
     * strings accounted for 464 bytes per warmed lap (time 248, strftime
     * 112, getopt 24, VFS 80). One full-suite lap retained another 8 bytes
     * during VFS, making 472 bytes the largest step observed after lap 3.
     * Live malloc growth from the end of lap 3 to the end of lap 10 is
     * allowed up to 4 KiB. See docs/kstats.md for measurements and
     * attribution.
     */
    if (__rtmux_mallocstats(&ms) != 0)
        ms.bytes_in_use = 0;
    printf(
        "lap=%d suite=%s pa.free_bytes=%ld roottask.heap_used=%ld "
        "heap.bytes_in_use=%llu kheap.used_bytes=%ld\n",
        lap, suite, kstats_get(snap, "pa.free_bytes"),
        kstats_get(snap, "roottask.heap_used"), ms.bytes_in_use,
        kstats_get(snap, "kheap.used_bytes"));
    if (have_before) {
        int same_names = n == before_n;

        for (int i = 0; same_names && i < n; i++)
            same_names = !strcmp(cur[i].name, before[i].name);
        if (!same_names) {
            test_fail("leak settle kstats",
                      "pool list changed; baseline reset");
            have_before = 0;
        }
    }
    if (lap > 1 && have_before && live != live_before)
        printf("lap=%d suite=%s gauge thread.live %ld -> %ld\n", lap, suite,
               live_before, live);
    live_before = live;
    for (int i = 0; lap > 1 && have_before && i < n; i++)
        if (cur[i].base != before[i].base) {
            printf("lap=%d suite=%s gauge %s %ld -> %ld\n", lap, suite,
                   cur[i].name, before[i].base, cur[i].base);
            if (!strcmp(cur[i].name, "soul.process.used") &&
                cur[i].base > before[i].base)
                print_procs(lap, suite);
        }
    memcpy(before, cur, sizeof cur[0] * (size_t) n);
    before_n = n;
    have_before = 1;
    return;

read_failed:
    have_before = 0;
    test_fail("leak settle kstats read", read_rc < 0    ? strerror(errno)
                                         : read_rc == 0 ? "empty snapshot"
                                                        : "snapshot truncated");
    (void) close(fd);
    return;
invalid_snapshot:
    have_before = 0;
    test_fail("leak settle kstats read", "invalid pool or thread.live gauges");
    (void) close(fd);
}

/* soak census */

/* The /sys/kstats keys a census sample carries, in this order; docs/kstats.md
 * "Soak census" gives each series its tolerance.
 */
static const char *const census_keys[] = {
    "soul.thread.used",   "thread.live",       "soul.timer.used",
    "timeout.live",       "soul.sync.used",    "soul.notification.used",
    "soul.connect.used",  "soul.channel.used", "soul.process.used",
    "pa.free_bytes",      "pa.largest_free_run", "kheap.used_bytes",
    "kheap.allocs",       "kheap.rt_allocs",   "roottask.heap_used",
    "roottask.loader_context_bytes", "roottask.loader_context_failures",
    "cpiofs.ocbs",        "mmapfd.zombies",
};

/* What a walk of /proc found. */
struct census_walk {
    long procs;  /* processes listed whose fd directory was read */
    long fds;    /* the entries of those directories */
    long gone;   /* processes that exited during the walk */
    long errors; /* directories that could not be read, /proc included */
};

/* Entries of a directory that do not start with '.', or -1 with errno set if
 * it cannot be opened or read.
 */
static long census_dir_count(const char *dir)
{
    DIR *d = opendir(dir);
    struct dirent *de;
    long n = 0;
    int e;

    if (!d)
        return -1;
    for (errno = 0; (de = readdir(d)); errno = 0)
        n += de->d_name[0] != '.';
    e = errno;
    (void) closedir(d);
    errno = e;
    return e ? -1 : n;
}

/* Walk root (/proc): the processes it lists and the descriptors they hold
 * (root/<pid>/fd), the sampler's own included. A process whose fd directory
 * cannot be read exited during the walk if root/<pid> is gone too; otherwise
 * that is a read failure. root itself unreadable is a failure, and procs and
 * fds are then -1.
 */
static void census_procs(const char *root, struct census_walk *cw)
{
    DIR *d = opendir(root);
    struct dirent *de;

    *cw = (struct census_walk) {0};
    if (!d) {
        cw->procs = cw->fds = -1;
        cw->errors = 1;
        return;
    }
    for (errno = 0; (de = readdir(d)); errno = 0) {
        char path[96];
        struct stat st;
        long n;

        if (de->d_name[0] < '0' || de->d_name[0] > '9')
            continue;
        snprintf(path, sizeof path, "%s/%s/fd", root, de->d_name);
        if ((n = census_dir_count(path)) >= 0) {
            ++cw->procs;
            cw->fds += n;
            continue;
        }
        snprintf(path, sizeof path, "%s/%s", root, de->d_name);
        if (stat(path, &st) != 0 && (errno == ENOENT || errno == ESRCH))
            cw->gone++;
        else
            cw->errors++;
    }
    if (errno)
        cw->errors++;
    (void) closedir(d);
}

/* One census sample from the /sys/kstats snapshot on fd and a walk of
 * proc_root, appended to out as " key=value" pairs: every census key the
 * snapshot holds (one it lacks is left out, and the host checker reports it),
 * the counts leak tests gate on (thread.unowned is soul.thread.used -
 * thread.live, timer.unowned soul.timer.used - timeout.live), from the walk
 * proc.count, fd.total and proc.gone (processes that exited during it), and
 * last census.errors, the reads that failed: the snapshot (unreadable, or as
 * long as its buffer, so maybe cut short), the walk's directories, or a line
 * too long for out. Returns 0, or -1 if one failed.
 */
static int leak_census_at(int fd, const char *proc_root, char *out, size_t cap)
{
    enum { TAIL = 32 }; /* kept for census.errors */
    char snap[KS_BUF];
    size_t len = strlen(out), room = cap > TAIL ? cap - TAIL : 0;
    struct census_walk cw;
    long errors = 0;
    int n = kstats_read(fd, snap, sizeof snap), have = n > 0 && n < (int) sizeof snap - 1;

    if (!have) {
        snap[0] = '\0';
        errors++;
    }
    for (size_t i = 0; i < sizeof census_keys / sizeof census_keys[0] && len < room; i++) {
        long v = kstats_get(snap, census_keys[i]);

        if (v < 0)
            continue;
        n = snprintf(out + len, room - len, " %s=%ld", census_keys[i], v);
        len += n > 0 ? (size_t) n : 0;
    }
    census_procs(proc_root, &cw);
    errors += cw.errors;
    if (have && len < room) {
        n = snprintf(out + len, room - len, " thread.unowned=%ld timer.unowned=%ld",
                     pool_adjust(snap, "soul.thread.used", kstats_get(snap, "soul.thread.used")),
                     pool_adjust(snap, "soul.timer.used", kstats_get(snap, "soul.timer.used")));
        len += n > 0 ? (size_t) n : 0;
    }
    if (len < room) {
        n = snprintf(out + len, room - len, " proc.count=%ld fd.total=%ld proc.gone=%ld",
                     cw.procs, cw.fds, cw.gone);
        len += n > 0 ? (size_t) n : 0;
    }
    if (len >= room) { /* cut short */
        errors++;
        len = room ? room - 1 : 0;
    }
    if (len < cap)
        (void) snprintf(out + len, cap - len, " census.errors=%ld", errors);
    return errors ? -1 : 0;
}

int leak_census(int fd, char *out, size_t cap)
{
    return leak_census_at(fd, "/proc", out, cap);
}

/* A census that cannot read /proc says so: census.errors counts the failure,
 * proc.count and fd.total are -1, and the census fails, where one that skipped
 * the walk reported success.
 */
static void test_census_reports_unreadable_proc(void)
{
    char line[1536] = "census";
    const char *errs;
    char detail[96];
    int fd = open("/sys/kstats", O_RDONLY), rc;

    if (fd < 0) {
        test_fail("census unreadable /proc prerequisite", strerror(errno));
        return;
    }
    rc = leak_census_at(fd, "/proc/no-such-dir", line, sizeof line);
    (void) close(fd);
    errs = strstr(line, " census.errors=");
    snprintf(detail, sizeof detail, "rc=%d, %s", rc, errs ? errs + 1 : "no error count");
    check(rc == -1 && strstr(line, " proc.count=-1 fd.total=-1 ") && errs &&
              !strcmp(errs, " census.errors=1"),
          "census reports an unreadable /proc", detail);
}
