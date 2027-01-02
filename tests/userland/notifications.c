/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * notifications.c — async notification syscall regressions.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <devctl.h>
#include <devctl/proc.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <spawn.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <time.h>
#include <sys/wait.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sched.h>
#include <semaphore.h>
#include <stdalign.h>
#include <unistd.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/procfs.h>
#include <sys/procmsg.h>
#include <sys/rtmux-core.h>
#include <sys/states.h>

#include "inject-reap.h"
#include "test-util.h"

_Static_assert(sizeof(struct _notification) == 24,
               "struct _notification ABI size changed");
_Static_assert(alignof(struct _notification) == 8,
               "struct _notification ABI alignment changed");
_Static_assert(offsetof(struct _notification, type) == 0,
               "struct _notification type offset changed");
_Static_assert(offsetof(struct _notification, subtype) == 2,
               "struct _notification subtype offset changed");
_Static_assert(offsetof(struct _notification, code) == 4,
               "struct _notification code offset changed");
_Static_assert(offsetof(struct _notification, value) == 8,
               "struct _notification value offset changed");
_Static_assert(offsetof(struct _notification, scoid) == 16,
               "struct _notification scoid offset changed");

static int recv_notification(int chid, int code, int value, const char *name)
{
    struct _notification notification;
    char detail[128];
    int rc;

    memset(&notification, 0xa5, sizeof notification);
    errno = 0;
    rc = msg_receive_notification(chid, &notification, sizeof notification,
                                  NULL);
    snprintf(detail, sizeof detail, "rc=%d errno=%d code=%d value=%d", rc,
             errno, notification.code, notification.value.sival_int);
    check(rc == 0 && notification.type == _NOTIFICATION_TYPE &&
              notification.subtype == _NOTIFICATION_SUBTYPE &&
              notification.code == code &&
              notification.value.sival_int == value && notification.scoid != 0,
          name, detail);

    return rc;
}

struct notification_wait_sender {
    int coid;
    atomic_int started;
    int result;
};

static void *notification_wait_sender(void *arg)
{
    struct notification_wait_sender *sender = arg;
    int message = 42;

    atomic_store(&sender->started, 1);
    sender->result = msg_send(sender->coid, &message, sizeof message, NULL, 0);
    return NULL;
}

/* A receive that must find the channel empty of notifications. */
static void expect_no_notification(int chid, const char *name)
{
    struct _notification notification;
    char detail[96];
    int rc, err;

    /* Every send before this has queued or been received: nothing is still on
     * its way, so the receive need not wait.
     */
    test_receive_within(1);
    errno = 0;
    rc = msg_receive_notification(chid, &notification, sizeof notification,
                                  NULL);
    err = errno;
    snprintf(detail, sizeof detail, "rc=%d errno=%d code=%d value=%d", rc,
             err, rc == 0 ? notification.code : 0,
             rc == 0 ? notification.value.sival_int : 0);
    check(rc == -1 && err == ETIMEDOUT, name, detail);
}

/* recv_notification with a receive timeout, so a lost notification fails the
 * check instead of hanging the suite.
 */
static int recv_notification_within(int chid, int code, int value,
                                    const char *name)
{
    test_receive_within(2000000000ULL);
    return recv_notification(chid, code, value, name);
}

struct unique_receiver {
    int chid;
    atomic_int received;
    int rc[2];
    int value[2];
};

static void *unique_receiver_main(void *arg)
{
    struct unique_receiver *r = arg;

    for (int i = 0; i < 2; ++i) {
        struct _notification notification;

        memset(&notification, 0, sizeof notification);
        test_receive_within(2000000000ULL);
        r->rc[i] = msg_receive_notification(r->chid, &notification,
                                            sizeof notification, NULL);
        r->value[i] = notification.code == 61 ? notification.value.sival_int
                                              : -1;
        atomic_store(&r->received, i + 1);
    }
    return NULL;
}

/* IF_UNIQUE drops a direct send only while an identical notification (same
 * priority, code, value and connection) waits unreceived on the channel.
 */
static void test_notification_if_unique(void)
{
    const int u = RTMUX_NOTIFICATION_IF_UNIQUE;
    const int r = RTMUX_NOTIFICATION_REPLACE;
    int chid, coid, create_error;
    bool ok;

    chid = channel_create(0);
    if (chid == -1) {
        test_fail("if_unique channel_create", strerror(errno));
        return;
    }
    coid = connect_attach(0, getpid(), chid, RTMUX_SIDE_CHANNEL, 0);
    if (coid == -1) {
        test_fail("if_unique connect_attach", strerror(errno));
        (void) channel_destroy(chid);
        return;
    }

    /* Queued receiver: a duplicate is dropped, distinct values, codes and
     * priorities are not, and a plain send still coalesces as before.
     */
    ok = msg_send_notification(coid, 5 | u, 50, 500) == EOK;
    ok &= msg_send_notification(coid, 5 | u, 50, 500) == EOK;
    ok &= msg_send_notification(coid, 5 | u, 50, 501) == EOK;
    ok &= msg_send_notification(coid, 5 | u, 50, 500) == EOK;
    ok &= msg_send_notification(coid, 5 | u, 51, 500) == EOK;
    ok &= msg_send_notification(coid, 4 | u, 50, 500) == EOK;
    check(ok, "if_unique queued sends succeed",
          "a dropped or queued IF_UNIQUE send failed");
    (void) recv_notification_within(chid, 50, 500, "if_unique keeps the first");
    (void) recv_notification_within(chid, 50, 501,
                                    "if_unique queues a distinct value");
    (void) recv_notification_within(chid, 51, 500,
                                    "if_unique queues a distinct code");
    (void) recv_notification_within(chid, 50, 500,
                                    "if_unique queues a distinct priority");
    expect_no_notification(chid, "if_unique dropped the queued duplicates");

    /* Repeated sends: once the first is received, the same send queues again,
     * and a burst still leaves one.
     */
    ok = true;
    for (int i = 0; i < 8; ++i)
        ok &= msg_send_notification(coid, 5 | u, 52, 520) == EOK;
    check(ok, "if_unique repeated sends succeed", "a repeated send failed");
    (void) recv_notification_within(chid, 52, 520, "if_unique burst leaves one");
    expect_no_notification(chid, "if_unique burst queued only one");
    check(msg_send_notification(coid, 5 | u, 52, 520) == EOK,
          "if_unique send after receive succeeds", "send failed");
    (void) recv_notification_within(chid, 52, 520,
                                    "if_unique queues again after receive");
    expect_no_notification(chid, "if_unique second round queued only one");

    /* Waiting receiver: each send reaches it; nothing is held unreceived, so
     * neither send is dropped.
     */
    {
        struct unique_receiver rcv = {.chid = chid, .rc = {-1, -1},
                                      .value = {-1, -1}};
        pthread_t thread;
        char detail[96];

        create_error = pthread_create(&thread, NULL, unique_receiver_main, &rcv);
        if (create_error != 0) {
            test_fail("if_unique receiver thread", strerror(create_error));
        } else {
            bool waited = test_thread_blocked(thread, STATE_RECEIVE);

            ok = msg_send_notification(coid, 5 | u, 61, 610) == EOK;
            waited &= test_wait_flag(&rcv.received, 1, 2000) &&
                      test_thread_blocked(thread, STATE_RECEIVE);
            ok &= msg_send_notification(coid, 5 | u, 61, 610) == EOK;
            (void) pthread_join(thread, NULL);
            snprintf(detail, sizeof detail,
                     "waited=%d send=%d rc=%d/%d value=%d/%d", waited, ok,
                     rcv.rc[0], rcv.rc[1], rcv.value[0], rcv.value[1]);
            check(waited && ok && rcv.rc[0] == 0 && rcv.rc[1] == 0 &&
                      rcv.value[0] == 610 && rcv.value[1] == 610,
                  "if_unique waiting receiver gets each send", detail);
            expect_no_notification(chid, "if_unique waiting receiver left none");
        }
    }

    /* REPLACE wins: a different value overwrites the queued one instead of
     * queuing beside it, and an equal value leaves the one entry.
     */
    ok = msg_send_notification(coid, 7 | r | u, 70, 700) == EOK;
    ok &= msg_send_notification(coid, 7 | r | u, 70, 701) == EOK;
    ok &= msg_send_notification(coid, 7 | r | u, 70, 701) == EOK;
    check(ok, "if_unique with replace sends succeed", "a send failed");
    (void) recv_notification_within(chid, 70, 701,
                                    "if_unique with replace takes the new value");
    expect_no_notification(chid, "if_unique with replace leaves one entry");

    /* Sigevent delivery ignores the options: two identical events with
     * IF_UNIQUE both arrive, and a high priority bit (an internal boost on the
     * kernel side) does not put a priority 5 event ahead of a priority 9 send.
     */
    {
        struct notification_wait_sender sender = {.coid = coid, .result = -1};
        struct sigevent ev;
        pthread_t thread;
        int message = 0, rcvid;

        create_error =
            pthread_create(&thread, NULL, notification_wait_sender, &sender);
        if (create_error != 0) {
            test_fail("if_unique event sender thread", strerror(create_error));
        } else {
            while (!atomic_load(&sender.started))
                sched_yield();
            test_receive_within(2000000000ULL);
            rcvid = msg_receive(chid, &message, sizeof message, NULL);
            check(rcvid > 0 && message == 42, "if_unique event request",
                  "expected the sender's message");
            if (rcvid > 0) {
                SIGEV_NOTIFICATION_INIT(&ev, coid, 5 | u, 80, 800);
                ok = msg_deliver_event(rcvid, &ev) == EOK;
                ok &= msg_deliver_event(rcvid, &ev) == EOK;
                SIGEV_NOTIFICATION_INIT(&ev, coid, 5 | 0x4000, 81, 810);
                ok &= msg_deliver_event(rcvid, &ev) == EOK;
                ok &= msg_send_notification(coid, 9, 82, 820) == EOK;
                check(ok, "if_unique event deliveries succeed",
                      "msg_deliver_event or send failed");
                (void) msg_reply(rcvid, EOK, NULL, 0);
            } else {
                (void) channel_destroy(chid);
                chid = -1;
            }
            (void) pthread_join(thread, NULL);
            if (chid != -1) {
                (void) recv_notification_within(
                    chid, 82, 820, "sigevent high bits do not boost an event");
                (void) recv_notification_within(chid, 80, 800,
                                                "sigevent if_unique first");
                (void) recv_notification_within(
                    chid, 80, 800, "sigevent ignores if_unique");
                (void) recv_notification_within(chid, 81, 810,
                                                "sigevent high-bit event arrives");
                expect_no_notification(chid, "sigevent path left no extra");
            }
        }
    }

    (void) __connect_detach((uint64_t) coid);
    if (chid != -1)
        (void) channel_destroy(chid);
}

/* An ordinary queued sender must not make a notification-only receive spin; the
 * receive must time out and leave that sender for a normal receive.
 */
static void test_notification_with_queued_sender(void)
{
    struct notification_wait_sender sender = {.coid = -1, .result = -1};
    struct _notification notification;
    struct timespec settle = {.tv_nsec = 100000000L};
    uint64_t timeout_ns = 100000000ULL;
    pthread_t thread;
    int chid, rcvid, message = 0, rc, saved_errno, create_error;

    chid = channel_create(0);
    if (chid < 0) {
        test_fail("notification queued sender channel", strerror(errno));
        return;
    }
    sender.coid = connect_attach(0, getpid(), chid, RTMUX_SIDE_CHANNEL, 0);
    if (sender.coid < 0) {
        test_fail("notification queued sender connect", strerror(errno));
        (void) channel_destroy(chid);
        return;
    }
    create_error = pthread_create(&thread, NULL, notification_wait_sender, &sender);
    if (create_error != 0) {
        test_fail("notification queued sender thread", strerror(create_error));
        (void) __connect_detach((uint64_t) sender.coid);
        (void) channel_destroy(chid);
        return;
    }
    while (!atomic_load(&sender.started))
        sched_yield();

    /* There is no queue-state query here; allow the sender time to enter the
     * kernel. The pre-fix run must hang to confirm this setup hit the race.
     */
    (void) nanosleep(&settle, NULL);
    (void) __timer_timeout(CLOCK_MONOTONIC, RTMUX_TIMEOUT_RECEIVE, NULL, &timeout_ns, NULL);
    errno = 0;
    rc = msg_receive_notification(chid, &notification, sizeof notification, NULL);
    saved_errno = errno;
    check(rc == -1 && saved_errno == ETIMEDOUT,
          "notification receive ignores queued sender", "expected receive timeout");
    check(msg_send_notification(sender.coid, 5, 77, 1) == EOK,
          "notification queued behind sender setup", "notification send failed");
    (void) __timer_timeout(CLOCK_MONOTONIC, RTMUX_TIMEOUT_RECEIVE, NULL, &timeout_ns, NULL);
    (void) recv_notification(chid, 77, 1, "notification received with sender queued");
    (void) __timer_timeout(CLOCK_MONOTONIC, RTMUX_TIMEOUT_RECEIVE, NULL, &timeout_ns, NULL);
    rcvid = msg_receive(chid, &message, sizeof message, NULL);
    check(rcvid > 0 && message == 42, "queued sender remains receivable",
          "expected the original message");
    if (rcvid > 0)
        (void) msg_reply(rcvid, EOK, NULL, 0);
    else {
        /* Unblock the sender before joining it on a failed receive. */
        (void) channel_destroy(chid);
        chid = -1;
    }
    (void) pthread_join(thread, NULL);
    check(sender.result == EOK, "queued sender receives reply", "send failed");
    (void) __connect_detach((uint64_t) sender.coid);
    if (chid >= 0)
        (void) channel_destroy(chid);
}

/* Per-connection send-right revocation: revoking a live connection's send right
 * blocks subsequent notification sends without tearing the connection down.
 */
static void test_connection_send_revoke(void)
{
    int chid, coid, rc;

    chid = channel_create(0);
    if (chid == -1) {
        test_fail("send-revoke channel_create", strerror(errno));
        return;
    }
    coid = connect_attach(0, getpid(), chid, RTMUX_SIDE_CHANNEL, 0);
    if (coid == -1) {
        test_fail("send-revoke connect_attach", strerror(errno));
        (void) channel_destroy(chid);
        return;
    }

    /* A notification send succeeds while the send right is held. It also queues
     * one notification that the still-live check below drains.
     */
    check(msg_send_notification(coid, 5, 10, 100) == EOK,
          "send-revoke send before revoke",
          "notification send must succeed while the send right is held");

    rc = connect_flags(0, (uint64_t) coid, RTMUX_FLG_COF_REVOKE_SEND,
                       RTMUX_FLG_COF_REVOKE_SEND);
    check(rc != -1, "send-revoke connect_flags revoke",
          "connect_flags RTMUX_FLG_COF_REVOKE_SEND must succeed");

    /* A send on the now-revoked connection is refused. */
    {
        char detail[64];
        int sr = msg_send_notification(coid, 5, 10, 100);
        snprintf(detail, sizeof detail, "send returned %d, expected refusal", sr);
        check(sr != EOK, "send-revoke blocks notification", detail);
    }

    /* The connection is still live: the notification queued before the revoke
     * is still receivable, so the revoke stripped the send right without
     * tearing the connection down.
     */
    (void) recv_notification(chid, 10, 100, "send-revoke connection still live");

    (void) __connect_detach((uint64_t) coid);
    (void) channel_destroy(chid);
}

/* disconnect_under_alloc_failure: a client's disconnect notice must reach the
 * server even when the server's ordinary notification allocation is failing.
 *
 * The server is this process: it owns a CHF_DISCONNECT channel, a child makes
 * DISC_CONNS connections to it, and the child is SIGKILLed with a one-shot
 * allocation failure armed against this pid. Each lost notice would show as a
 * missing queued notification, so the check never blocks on a receive. Needs
 * the debug fault-injection call (/bin/inject, installed only on a
 * CONFIG_DEBUG_INJECT kernel); without it the case is skipped.
 */
#define DISC_CONNS 16
#define DISC_ROUNDS 100

static int disc_fd = -1;

/* The first three gauges must return to baseline. Process use is diagnostic. */
static const char *const disc_keys[] = {
    "soul.connect.used",
    "soul.notification.reserved",
    "soul.notification.used",
    "soul.process.used",
};
#define DISC_KEYS (sizeof disc_keys / sizeof disc_keys[0])
#define DISC_VERDICT_KEYS 3

/* Run /bin/inject to completion, its teardown included, with up to four
 * arguments (NULL ends the list): its exit status, or -1 if it did not run or is
 * not gone in time.
 */
int inject_run4(const char *a1, const char *a2, const char *a3, const char *a4)
{
    char *argv[] = {"inject",     (char *) a1, (char *) a2,
                    (char *) a3, (char *) a4, NULL};
    pid_t pid, waited;
    int st;

    if (posix_spawn(&pid, "/bin/inject", NULL, NULL, argv, NULL) != 0)
        return -1;
    do {
        waited = waitpid(pid, &st, 0);
    } while (waited < 0 && errno == EINTR);
    if (waited != pid)
        return -1;
    if (!inject_wait_reaped(pid))
        return -1;
    return WIFEXITED(st) ? WEXITSTATUS(st) : -1;
}

int inject_run(const char *a1, const char *a2, const char *a3)
{
    return inject_run4(a1, a2, a3, NULL);
}

/* The RCU-sched waits on hart that found a hart held in an injected stall
 * (INJECT_OP_RCU_STALL_WAITS), at most 254, or -1 on an error; reset clears the
 * count after reading. Spawns a helper, so never call it while a hart is held.
 */
int inject_rcu_stall_waits(int hart, bool reset)
{
    char arg[12];
    int n;

    snprintf(arg, sizeof arg, "%d", hart);
    n = inject_run("rcu-stall-waits", arg, reset ? "reset" : NULL);
    return n < 0 || n == 255 ? -1 : n;
}

/* RCU-sched waits, summed over every online hart, that had to wait for a hart
 * held in an injected stall; reset clears the counts after reading. -1 on an
 * error. Spawns a helper per hart, so never call it while a hart is held.
 */
int inject_rcu_stall_waits_all(bool reset)
{
    long harts = sysconf(_SC_NPROCESSORS_ONLN);
    int sum = 0;

    for (int h = 0; h < harts; h++) {
        int n = inject_rcu_stall_waits(h, reset);

        if (n < 0)
            return -1;
        sum += n;
    }
    return sum;
}

/* A channel of this process and a side-channel connection to it.
 *
 * Returns nonzero when both exist.
 */
int test_chan_open(unsigned flags, int *chid, int *coid)
{
    *coid = -1;
    *chid = channel_create(flags);
    if (*chid != -1)
        *coid = connect_attach(0, getpid(), *chid, RTMUX_SIDE_CHANNEL, 0);
    return *coid != -1;
}

/* Arm a roottask debug window; see test.h. */
int test_jobctl_debug(unsigned arg, int arg2)
{
    struct _proc_jobctl msg;
    long rc;

    memset(&msg, 0, sizeof msg);
    msg.type = _PROC_JOBCTL;
    msg.subtype = _PROC_JOBCTL_DEBUG;
    msg.arg = (int32_t) arg;
    msg.arg2 = (int32_t) arg2;
    rc = msg_sendnc(ROOTTASK_COID, &msg, sizeof msg, 0, 0);
    return rc == 0 ? EOK : rc == -1 ? errno : EPROTO;
}

/* Poll a debug call while it answers EBUSY, for up to ms; see test.h. */
int test_jobctl_debug_until(unsigned arg, int arg2, int ms)
{
    int err = EBUSY;

    for (int i = 0; (err = test_jobctl_debug(arg, arg2)) == EBUSY && i < ms / 10;
         i++)
        sleep_ms(10);
    return err;
}

int test_window_arm(unsigned where, unsigned ms)
{
    return test_jobctl_debug(where, (int) ms) == EOK;
}

bool test_window_held(unsigned where, int tries)
{
    for (int i = 0; i < tries; i++) {
        if (test_window_arm(PGRP_WINDOW_ACTIVE, where))
            return true;
        sleep_ms(5);
    }
    return false;
}

/* Arm a timeout for the calling thread's next receive. */
void test_receive_within(uint64_t ns)
{
    (void) __timer_timeout(CLOCK_MONOTONIC, RTMUX_TIMEOUT_RECEIVE, NULL, &ns,
                           NULL);
}

void *test_shm_page(const char *name, int create)
{
    static const char zero[__PAGESIZE];
    int fd;
    void *p;

    if (create)
        (void) shm_unlink(name);
    fd = shm_open(name, O_RDWR | (create ? O_CREAT | O_EXCL : 0), 0600);
    if (fd < 0)
        return NULL;
    if (create && pwrite(fd, zero, sizeof zero, 0) != (ssize_t) sizeof zero) {
        (void) close(fd);
        return NULL;
    }
    p = mmap(NULL, __PAGESIZE, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    (void) close(fd);
    return p == MAP_FAILED ? NULL : p;
}

int test_start_thread(pthread_t *tid, int policy, int prio, void *(*fn)(void *), void *arg)
{
    pthread_attr_t attr;
    struct sched_param sp = {.sched_priority = prio};
    int rc;

    rc = pthread_attr_init(&attr);
    if (rc == EOK)
        rc = pthread_attr_setinheritsched(&attr, PTHREAD_EXPLICIT_SCHED);
    if (rc == EOK)
        rc = pthread_attr_setschedpolicy(&attr, policy);
    if (rc == EOK)
        rc = pthread_attr_setschedparam(&attr, &sp);
    if (rc == EOK)
        rc = pthread_create(tid, &attr, fn, arg);
    (void) pthread_attr_destroy(&attr);
    return rc;
}

int kstats_read(int fd, char *buf, size_t cap)
{
    ssize_t n = 0, total = 0;

    if (cap == 0) {
        errno = EINVAL;
        return -1;
    }
    buf[0] = '\0';
    if (lseek(fd, 0, SEEK_SET) != 0)
        return -1;
    while (total < (ssize_t) cap - 1) {
        n = read(fd, buf + total, cap - 1 - (size_t) total);
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0)
            break;
        total += n;
    }
    if (n < 0) {
        buf[0] = '\0';
        return -1;
    }
    buf[total] = '\0';
    return (int) total;
}

long kstats_get(const char *snap, const char *key)
{
    size_t klen = strlen(key);

    for (const char *p = snap; p && *p; p = strchr(p, '\n') ? strchr(p, '\n') + 1 : NULL)
        if (!strncmp(p, key, klen) && p[klen] == '=')
            return strtol(p + klen + 1, NULL, 10);
    return -1;
}

long kstats_lookup(const char *key, char *buf, size_t cap)
{
    int fd = open("/sys/kstats", O_RDONLY | O_CLOEXEC), n;

    if (fd < 0)
        return -1;
    n = kstats_read(fd, buf, cap);
    (void) close(fd);
    return n > 0 ? kstats_get(buf, key) : -1;
}

long kstats_value(const char *key)
{
    static char buf[8192];

    return kstats_lookup(key, buf, sizeof buf);
}

enum {
    KSTATS_QUIET_GIVEUP_MS = 10000, /* well above docs/kstats.md's census.ns ceiling */
    KSTATS_WAIT_MS = 5000,
    KSTATS_POLL_MS = 20,
};

/* One snapshot of keys into out, on fd or (fd < 0) a fresh open: 0, or -1 when
 * /sys/kstats could not be read or one of the first required keys is missing.
 */
static int kstats_sample_keys(int fd, const char *const *keys, long *out, int n, int required)
{
    char buf[8192];
    int len, own = fd < 0, bad = 0;

    if (own)
        fd = open("/sys/kstats", O_RDONLY | O_CLOEXEC);
    len = fd >= 0 ? kstats_read(fd, buf, sizeof buf) : -1;
    if (own && fd >= 0)
        (void) close(fd);
    for (int i = 0; i < n; i++) {
        out[i] = len > 0 ? kstats_get(buf, keys[i]) : -1;
        bad |= i < required && out[i] < 0;
    }
    return bad ? -1 : 0;
}

int kstats_sample(int fd, const char *const *keys, long *out, int n)
{
    return kstats_sample_keys(fd, keys, out, n, n);
}

int kstats_sample_valid(int fd, const char *const *keys, long *out, int n,
                        int valid_a, int valid_b)
{
    /* A writer may be preempted while its sequence is odd. Keep the retry
     * bounded, but allow a loaded guest time to schedule it again.
     */
    for (unsigned i = 0; i < 2000; i++) {
        if (kstats_sample(fd, keys, out, n) != 0)
            return -1;
        if (out[valid_a] == 1 && out[valid_b] == 1)
            return 0;
        sleep_ms(1);
    }
    return -1;
}

static int kstats_quiet_until(int fd, const char *const *keys, long *out, int n,
                              int required, uint64_t give_up)
{
    const _Atomic uint64_t *seq = soak_census_seq();
    uint64_t s0;

    if (!seq)
        return kstats_sample_keys(fd, keys, out, n, required);
    for (;;) {
        s0 = atomic_load(seq);
        if ((s0 & 1) && soak_census_stale(seq))
            return kstats_sample_keys(fd, keys, out, n, required);
        if (!(s0 & 1)) {
            if (kstats_sample_keys(fd, keys, out, n, required) != 0)
                return -1;
            if (atomic_load(seq) == s0)
                return 0;
        }
        if (test_mono_ns() >= give_up)
            return -1;
        sleep_ms(KSTATS_POLL_MS);
    }
}

int kstats_quiet(int fd, const char *const *keys, long *out, int n)
{
    uint64_t give_up = test_mono_ns() + (uint64_t) KSTATS_QUIET_GIVEUP_MS * 1000000ULL;

    return kstats_quiet_until(fd, keys, out, n, n, give_up);
}

int kstats_wait(int fd, const char *key, long want, int at_least, long *v)
{
    uint64_t give_up = test_mono_ns() + (uint64_t) KSTATS_WAIT_MS * 1000000ULL;

    for (;;) {
        if (kstats_quiet(fd, &key, v, 1) == 0 && (at_least ? *v >= want : *v == want))
            return 0;
        if (test_mono_ns() >= give_up)
            return -1;
        sleep_ms(KSTATS_POLL_MS);
    }
}

/* Keep the observer alive through the injected window: reaping it can wait for
 * an RCU grace period on the stalled hart.
 */
static int stall_watch_start_cmd(struct stall_watch *watch,
                                 const char *cmd,
                                 const char *site)
{
    int events[2], commands[2];
    watch->pid = watch->last_pid = -1;
    watch->events = watch->release = -1;
    if (pipe(events) < 0)
        return -1;
    if (pipe(commands) < 0) {
        close(events[0]);
        close(events[1]);
        return -1;
    }
    /* A later monitor must not keep this one's release pipe open. */
    if (fcntl(commands[1], F_SETFD, FD_CLOEXEC) == -1 ||
        fcntl(events[0], F_SETFD, FD_CLOEXEC) == -1) {
        close(events[0]);
        close(events[1]);
        close(commands[0]);
        close(commands[1]);
        return -1;
    }
    posix_spawn_file_actions_t actions;
    int rc = posix_spawn_file_actions_init(&actions);
    if (!rc) {
        rc = posix_spawn_file_actions_adddup2(&actions, commands[0], 0);
        if (!rc)
            rc = posix_spawn_file_actions_adddup2(&actions, events[1], 1);
        if (!rc)
            rc = posix_spawn_file_actions_addclose(&actions, commands[1]);
        if (!rc) {
            char *argv[] = {"inject", (char *) cmd, (char *) site, NULL};
            rc = posix_spawn(&watch->pid, "/bin/inject", &actions, NULL, argv,
                             NULL);
        }
        posix_spawn_file_actions_destroy(&actions);
    }
    close(commands[0]);
    close(events[1]);
    if (rc) {
        watch->pid = -1;
        close(events[0]);
        close(commands[1]);
        return -1;
    }
    watch->last_pid = watch->pid;
    watch->events = events[0];
    watch->release = commands[1];
    char ready;
    ssize_t n;
    do {
        n = read(watch->events, &ready, 1);
    } while (n < 0 && errno == EINTR);
    if (n != 1 || ready != 'R') {
        stall_watch_finish(watch);
        return -1;
    }
    return 0;
}

int stall_watch_start(struct stall_watch *watch, const char *site)
{
    return stall_watch_start_cmd(watch, "site-watch", site);
}

/* As stall_watch_start, polling without sleeping: for a hold that may be on the
 * hart that expires timers, which would stretch every sleep until it ends. The
 * watcher waits for stall_watch_go before it polls and its time starts.
 */
int stall_watch_start_spin(struct stall_watch *watch, const char *site)
{
    return stall_watch_start_cmd(watch, "site-watch-spin", site);
}

/* Start the polling of a watcher started by stall_watch_start_spin. */
int stall_watch_go(struct stall_watch *w)
{
    ssize_t n = -1;

    if (w->pid > 0 && w->release >= 0)
        while ((n = write(w->release, "g", 1)) < 0 && errno == EINTR)
            ;
    return n == 1 ? 0 : -1;
}

void stall_watch_release(struct stall_watch *w)
{
    if (w->pid > 0 && w->release >= 0) {
        close(w->release);
        w->release = -1;
    }
}

void stall_watch_finish(struct stall_watch *w)
{
    if (w->pid > 0) {
        stall_watch_release(w);
        while (waitpid(w->pid, NULL, 0) < 0 && errno == EINTR)
            ;
        close(w->events);
        w->events = -1;
        w->pid = -1;
    }
}

/* Send a watcher whose site is held the command byte cmd; whether it answered
 * want (see watch_command in the toolbox).
 */
static bool stall_watch_ask(struct stall_watch *w, char cmd, char want)
{
    char answer;
    ssize_t n = -1;

    if (w->pid > 0 && w->release >= 0)
        while ((n = write(w->release, &cmd, 1)) < 0 && errno == EINTR)
            ;
    if (n != 1)
        return false;
    while ((n = read(w->events, &answer, 1)) < 0 && errno == EINTR)
        ;
    return n == 1 && answer == want;
}

bool stall_watch_rcu_reset(struct stall_watch *w)
{
    return stall_watch_ask(w, 'z', 'Z');
}

bool stall_watch_rcu_waited(struct stall_watch *w)
{
    return stall_watch_ask(w, 'w', 'W');
}

int stall_watch_entered(struct stall_watch *w)
{
    char event;
    ssize_t n;
    do {
        n = read(w->events, &event, 1);
    } while (n < 0 && errno == EINTR);
    return n == 1 && event == 'Y';
}

/* Child: connect to the parent's channel DISC_CONNS times, then park. */
int disconnect_child(const char *pid_arg, const char *chid_arg)
{
    int pid = atoi(pid_arg), chid = atoi(chid_arg);

    for (int i = 0; i < DISC_CONNS; i++)
        if (connect_attach(0, pid, chid, 0, RTMUX_FLG_COF_NOSHARE) == -1)
            _exit(2);
    for (;;)
        (void) sleep(1000);
}

static void disc_kill(pid_t pid)
{
    int st;

    (void) kill(pid, SIGKILL);
    (void) waitpid(pid, &st, 0);
}

/* Wait for one quiet snapshot matching the campaign baseline. A failed read
 * (including a census overlap) cannot replace the last valid sample.
 */
static const char *disc_wait_restore(const long *base, int got, char *detail, size_t dsz)
{
    uint64_t start = test_mono_ns();
    uint64_t deadline = start + (uint64_t) KSTATS_WAIT_MS * 1000000ULL;
    uint64_t now = start;
    long sample[DISC_KEYS], last[DISC_KEYS];
    int valid = 0;

    do {
        int rc = kstats_quiet_until(disc_fd, disc_keys, sample, DISC_KEYS,
                                    DISC_VERDICT_KEYS, deadline);
        now = test_mono_ns();
        if (rc == 0 && now <= deadline) {
            memcpy(last, sample, sizeof last);
            valid = 1;
            if (!memcmp(last, base, DISC_VERDICT_KEYS * sizeof *base)) {
                if (got == DISC_CONNS)
                    return NULL;
                break;
            }
        }
        if (now >= deadline)
            break;
        sleep_ms(KSTATS_POLL_MS);
        now = test_mono_ns();
    } while (now < deadline);

    unsigned long ms = (unsigned long) ((now - start) / 1000000ULL);
    if (valid)
        snprintf(detail, dsz,
                 "received %d, %lu ms, connect.used %ld->%ld notification.reserved %ld->%ld "
                 "notification.used %ld->%ld process.used %ld->%ld",
                 got, ms, base[0], last[0], base[1], last[1],
                 base[2], last[2], base[3], last[3]);
    else
        snprintf(detail, dsz, "received %d, %lu ms, no valid final snapshot by deadline", got, ms);
    return got == DISC_CONNS ? "gauges did not return to baseline" : "missing disconnect notice";
}

/* The baseline of disc_keys into base: a sample that has held for DISC_STILL
 * samples with no more processes than procs, the count before the case spawned
 * anything. A helper that waitpid has already returned can still hold its
 * process soul and a reserved notification, which a baseline must not count. -1
 * if no such sample came by the deadline.
 */
#define DISC_STILL 25 /* half a second of unchanged samples */

static int disc_baseline(long procs, long *base)
{
    uint64_t deadline = test_mono_ns() + (uint64_t) KSTATS_QUIET_GIVEUP_MS * 1000000ULL;
    long sample[DISC_KEYS];
    int still = 0, valid = 0;

    if (procs < 0) /* unread: no sample could qualify */
        return -1;
    do {
        if (kstats_quiet_until(disc_fd, disc_keys, sample, DISC_KEYS,
                               DISC_KEYS, deadline) == 0) {
            still = valid && !memcmp(sample, base, sizeof sample) ? still + 1 : 0;
            memcpy(base, sample, sizeof sample);
            valid = 1;
            /* A read that waited out a census can end past the deadline. */
            if (still >= DISC_STILL && sample[DISC_VERDICT_KEYS] <= procs &&
                test_mono_ns() <= deadline)
                return 0;
        }
        sleep_ms(KSTATS_POLL_MS);
    } while (test_mono_ns() < deadline);
    return -1;
}

/* One round from the gauges baseline (disc_keys); returns NULL on success, else
 * a static failure description.
 */
static const char *disc_round(int chid,
                              const char *pidarg,
                              const long *base,
                              char *detail,
                              size_t dsz)
{
    char chidarg[16];
    char *cargv[] = {"syscall_testing", "--disconnect-child", (char *) pidarg,
                     chidarg, NULL};
    long conn0 = base[0], res0 = base[1], nused0 = base[2];
    long conn1 = -1, res1 = -1, nused1 = -1;
    int got = 0;
    pid_t pid;

    snprintf(chidarg, sizeof chidarg, "%d", chid);
    if (posix_spawn(&pid, "/bin/syscall_testing", NULL, NULL, cargv, NULL) != 0)
        return "spawn failed";
    /* The child has made its connections, all it makes before it parks. */
    if (kstats_wait(disc_fd, "soul.connect.used", conn0 + DISC_CONNS, 1, &conn1) != 0 ||
        kstats_wait(disc_fd, "soul.notification.reserved", res0 + DISC_CONNS, 1, &res1) != 0) {
        snprintf(detail, dsz, "reserved %ld -> %ld, connect.used %ld -> %ld",
                 res0, res1, conn0, conn1);
        disc_kill(pid);
        return "attach did not reserve a notice per connection";
    }
    if (inject_run("fail-alloc", "notification", pidarg) != 0) {
        disc_kill(pid);
        return "inject refused to arm";
    }

    disc_kill(pid);
    if (kstats_wait(disc_fd, "soul.notification.used", nused0 + DISC_CONNS, 0, &nused1) != 0) {
        snprintf(detail, dsz, "%ld of %d notices queued", nused1 - nused0,
                 DISC_CONNS);
        return "disconnect notice lost";
    }

    /* All of them should be queued; the timeout turns a notice that is queued
     * but unreceivable into a failure instead of a hang.
     */
    for (int i = 0; i < DISC_CONNS; i++) {
        struct _notification n;
        uint64_t timeout_ns = 500000000ULL;

        (void) __timer_timeout(CLOCK_MONOTONIC, RTMUX_TIMEOUT_RECEIVE, NULL,
                               &timeout_ns, NULL);
        if (msg_receive_notification(chid, &n, sizeof n, NULL) != 0)
            break;
        if (n.code == _NOTIFICATION_CODE_DISCONNECT) {
            got++;
            (void) __connect_detach((uint64_t) n.scoid);
        }
    }
    return disc_wait_restore(base, got, detail, dsz);
}

/* Returns 0 when it ran (the verdict goes through check), or TC_EXIT_SKIP when
 * fault injection is not available.
 */
int disconnect_under_alloc_failure(void)
{
    char pidarg[16], detail[320] = "";
    const char *why = NULL;
    long base[DISC_KEYS];
    long procs;
    int chid, round;

    if (kstats_quiet(-1, &disc_keys[DISC_VERDICT_KEYS], &procs, 1) != 0)
        procs = -1; /* reported by the baseline, once the case runs */
    if (inject_run("alloc-status", NULL, NULL) != 0)
        return TC_EXIT_SKIP;
    disc_fd = open("/sys/kstats", O_RDONLY);
    chid = channel_create(RTMUX_FLG_CHF_DISCONNECT);
    if (disc_fd < 0 || chid == -1) {
        test_fail("disconnect_under_alloc_failure fixture", strerror(errno));
        if (disc_fd >= 0)
            (void) close(disc_fd);
        if (chid != -1)
            (void) channel_destroy(chid);
        return 0;
    }
    snprintf(pidarg, sizeof pidarg, "%d", (int) getpid());

    /* Every round returns the gauges to one baseline, read outside a soak
     * census, whose connections and notices would otherwise land in it.
     */
    if (disc_baseline(procs, base) != 0) {
        test_fail("disconnect_under_alloc_failure baseline",
                  "/sys/kstats unreadable, or its gauges did not settle");
        (void) channel_destroy(chid);
        (void) close(disc_fd);
        return 0;
    }
    for (round = 0; round < DISC_ROUNDS && !why; round++)
        why = disc_round(chid, pidarg, base, detail, sizeof detail);
    if (why) {
        char msg[sizeof detail + 96];

        snprintf(msg, sizeof msg, "round %d: %s (%s)", round - 1, why, detail);
        test_fail("disconnect_under_alloc_failure", msg);
    } else {
        test_ok("disconnect_under_alloc_failure no notice lost in 100 rounds");
    }

    /* Leave no failure armed against this process. */
    (void) inject_run("fail-alloc", "notification", INJECT_PID_NONE);
    (void) channel_destroy(chid);
    (void) close(disc_fd);
    return 0;
}

static int set_self_fifo(int prio)
{
    struct sched_param sp = {.sched_priority = prio};

    return __sched_set(0, 0, SCHED_FIFO, &sp);
}

static int cur_prio_of(pthread_t t)
{
    struct sched_param sp;

    if (__sched_get(0, (int) t, &sp) == -1)
        return -1;
    return sp.sched_curpriority;
}

#define DISC_CLIENT_PRIO 5
#define DISC_LOAN_PRIO 40

/* Exits while a notification lends it DISC_LOAN_PRIO, which must not become the
 * process's termination priority.
 */
static void *disc_loan_sender(void *arg)
{
    /* A notification lends no more than its sender runs at. */
    if (set_self_fifo(DISC_LOAN_PRIO) == EOK)
        (void) msg_send_notification(*(int *) arg, DISC_LOAN_PRIO, 1, 0);
    return NULL;
}

static void *disc_exit_on_loan(void *arg)
{
    struct _notification n;
    pthread_t sender;
    int chid, coid;
    bool lent;

    if (!test_chan_open(0, &chid, &coid) ||
        pthread_create(&sender, NULL, disc_loan_sender, &coid) != EOK)
        return NULL;
    test_receive_within(5000000000ULL);
    lent = msg_receive_notification(chid, &n, sizeof n, NULL) == 0 &&
           cur_prio_of(pthread_self()) == DISC_LOAN_PRIO;
    (void) pthread_join(sender, NULL);
    *(bool *) arg = lent;
    return NULL;
}

/* Exits naming a termination priority above this process's ceiling. */
static void *disc_exit_above_ceiling(void *arg)
{
    (void) arg;
    (void) __thread_destroy(0, sched_get_priority_max(SCHED_FIFO) + 1, NULL);
    return NULL;
}

/* Child: connect to the parent's channel, send it one message, then park until
 * killed.
 */
int client_info_child(const char *pid_arg, const char *chid_arg)
{
    char rep = 0;
    int coid = connect_attach(0, atoi(pid_arg), atoi(chid_arg), 0, 0);

    if (coid == -1)
        return 2;
    if (msg_send(coid, "c", 1, &rep, 1) != 0)
        return 3;
    for (;;)
        (void) sleep(1000);
}

/* --exec-held-child: a second thread sends 'h' and is held by the server, then
 * the process execs into client_info_child, whose 'c' tells the server the exec
 * is done.
 */
static int exec_held_coid;

static void *exec_held_send(void *arg)
{
    char rep = 0;

    (void) arg;
    (void) msg_send(exec_held_coid, "h", 1, &rep, 1); /* ended by the exec */
    return NULL;
}

int exec_held_child(const char *pid_arg, const char *chid_arg)
{
    char *argv[] = {"syscall_testing", "--client-info-child", (char *) pid_arg,
                    (char *) chid_arg, NULL};
    pthread_t t;

    exec_held_coid = connect_attach(0, atoi(pid_arg), atoi(chid_arg), 0, 0);
    if (exec_held_coid == -1)
        return 2;
    if (pthread_create(&t, NULL, exec_held_send, NULL) != 0)
        return 3;
    if (!test_thread_blocked(t, STATE_REPLY))
        return 4;
    (void) execv("/bin/syscall_testing", argv);
    return 5;
}

/* client_info_child, after one of its threads has exited on a loan. */
int client_loan_child(const char *pid_arg, const char *chid_arg)
{
    pthread_t t;
    bool lent = false;

    if (pthread_create(&t, NULL, disc_exit_on_loan, &lent) != EOK ||
        pthread_join(t, NULL) != EOK || !lent)
        return 4;
    return client_info_child(pid_arg, chid_arg);
}

/* The receive ID of the message the last disc_spawn_client got, for a test that
 * tries a key call on it once the client is gone.
 */
static int disc_client_rcvid;

/* Spawn this binary as mode, a child that connects to chid and sends one
 * message, and reply to it. info describes the message.
 *
 * Returns the child, or -1 with name failed and the child gone.
 */
static pid_t disc_spawn_client(const char *name, char *mode, int chid, struct _msg_info *info)
{
    char pidarg[16], chidarg[16], detail[128];
    char *argv[] = {"syscall_testing", mode, pidarg, chidarg, NULL};
    char buf = 0;
    pid_t pid;
    int rc, rcvid;

    snprintf(pidarg, sizeof pidarg, "%d", (int) getpid());
    snprintf(chidarg, sizeof chidarg, "%d", chid);
    rc = posix_spawn(&pid, "/bin/syscall_testing", NULL, NULL, argv, NULL);
    if (rc != 0) {
        snprintf(detail, sizeof detail, "spawn: %s", strerror(rc));
        test_fail(name, detail);
        return -1;
    }
    test_receive_within(5000000000ULL);
    memset(info, 0, sizeof *info);
    rcvid = msg_receive(chid, &buf, sizeof buf, info);
    if (rcvid <= 0 || info->pid != pid) {
        snprintf(detail, sizeof detail, "rcvid=%d errno=%d pid=%d want %d", rcvid, errno,
                 (int) info->pid, (int) pid);
        test_fail(name, detail);
        disc_kill(pid);
        return -1;
    }
    disc_client_rcvid = rcvid;
    (void) msg_reply(rcvid, 0, &buf, 1);
    return pid;
}

/* client_info_child, after two thread destroys whose priorities must not become
 * the termination priority: one above the ceiling of a caller without the
 * scheduling capability, then one naming no thread.
 */
int client_destroy_child(const char *pid_arg, const char *chid_arg)
{
    pthread_t t;

    /* A caller that may name any priority has no ceiling to be refused at. */
    if (sched_get_priority_max(SCHED_FIFO) >= UINT8_MAX)
        return 5;
    if (pthread_create(&t, NULL, disc_exit_above_ceiling, NULL) != EOK ||
        pthread_join(t, NULL) != EOK)
        return 6;
    if (__thread_destroy(INT16_MAX, DISC_LOAN_PRIO, NULL) != -1 || errno != ESRCH)
        return 7;
    return client_info_child(pid_arg, chid_arg);
}

/* An exec destroys a thread whose request the server holds on a channel that
 * asks for unblock notices: its first pass queues the notice, and its second
 * ends the wait without the server's answer. The notice must go with the
 * request: received later, its rcvid names whatever request a thread of the new
 * image that reuses the number has blocked under it.
 */
static void test_exec_drops_queued_unblock(void)
{
    static const char name[] =
        "exec: a held sender's queued unblock notice goes with its request";
    char pidarg[16], chidarg[16], detail[160];
    char *argv[] = {"syscall_testing", "--exec-held-child", pidarg, chidarg,
                    NULL};
    int chid, rcvid, held = -1, unblocks = 0, status = -1;
    bool done = false, sent = false;
    pid_t pid = -1;
    union {
        char c;
        struct _notification n;
    } m;

    chid = channel_create(RTMUX_FLG_CHF_UNBLOCK);
    if (chid == -1) {
        test_fail(name, strerror(errno));
        return;
    }
    snprintf(pidarg, sizeof pidarg, "%d", (int) getpid());
    snprintf(chidarg, sizeof chidarg, "%d", chid);
    if (posix_spawn(&pid, "/bin/syscall_testing", NULL, NULL, argv, NULL) !=
        0) {
        test_fail(name, "posix_spawn failed");
        (void) channel_destroy(chid);
        return;
    }

    /* 'h' is held unanswered, and nothing is received until the new image's 'c'
     * waits to be: a receive waiting while the exec makes the notice would be
     * handed it at once, while the request still stood. Then every message
     * queued is taken.
     */
    test_receive_within(5000000000LL);
    rcvid = msg_receive(chid, &m, sizeof m, NULL);
    if (rcvid > 0 && m.c == 'h')
        held = rcvid;
    /* Still so 100 ms on: not the old image's exec request, sent to roottask
     * for a moment.
     */
    sent = held > 0 && test_child_blocked(pid, STATE_SEND, 5000);
    if (sent) {
        sleep_ms(100);
        sent = test_child_blocked(pid, STATE_SEND, 1);
    }
    for (int i = 0; sent && i < 16; i++) {
        test_receive_within(done ? 200000000LL : 5000000000LL);
        rcvid = msg_receive(chid, &m, sizeof m, NULL);
        if (rcvid < 0)
            break;
        if (rcvid == 0) {
            unblocks += m.n.code == _NOTIFICATION_CODE_UNBLOCK;
            continue;
        }
        if (m.c == 'c') {
            (void) msg_reply(rcvid, 0, &m.c, 1);
            done = true;
        }
    }
    (void) test_kill_reap_ms(pid, &status, 5000);
    (void) channel_destroy(chid);
    snprintf(detail, sizeof detail,
             "held %d, new image waits to send %d, sent %d, %d unblock notices "
             "received, child status %#x",
             held > 0, sent, done, unblocks, (unsigned) status);
    check(held > 0 && done && unblocks == 0, name, detail);
}

/* A CHF_DISCONNECT server asks ConnectClientInfo about a scoid whose client was
 * killed: after the disconnect notice and before the server detaches the scoid,
 * the connection names no client, and the call fails with ESRCH instead of
 * reading through the cleared client pointer.
 */
static void test_client_info_after_disconnect(void)
{
    char detail[128];
    struct _msg_info info;
    struct _client_info ci;
    struct _notification n;
    int chid, rc, err, rc2, err2, got;
    pid_t pid;

    chid = channel_create(RTMUX_FLG_CHF_DISCONNECT);
    if (chid == -1) {
        test_fail("client_info_after_disconnect channel_create",
                  strerror(errno));
        return;
    }
    pid = disc_spawn_client("client_info_after_disconnect client", "--client-info-child",
                            chid, &info);
    if (pid == -1) {
        (void) channel_destroy(chid);
        return;
    }

    memset(&ci, 0, sizeof ci);
    rc = connect_client_info(info.scoid, &ci, 0);
    snprintf(detail, sizeof detail, "rc=%d errno=%d pid=%d want %d", rc,
             rc ? errno : 0, (int) ci.pid, (int) pid);
    check(rc == 0 && ci.pid == pid,
          "client_info_after_disconnect live client described", detail);

    /* The reap comes after the exit's connection teardown, which clears the
     * connection's client before queueing the notice.
     */
    if (kill(pid, SIGKILL) != 0 || test_waitpid(pid, NULL) != pid) {
        test_fail("client_info_after_disconnect kill", strerror(errno));
        disc_kill(pid);
        (void) __connect_detach((uint64_t) info.scoid);
        (void) channel_destroy(chid);
        return;
    }

    test_receive_within(5000000000ULL);
    memset(&n, 0, sizeof n);
    got = msg_receive_notification(chid, &n, sizeof n, NULL) == 0 &&
          n.code == _NOTIFICATION_CODE_DISCONNECT && n.scoid == info.scoid;
    snprintf(detail, sizeof detail, "code=%d scoid=%#x want %#x", n.code,
             (unsigned) n.scoid, (unsigned) info.scoid);
    check(got, "client_info_after_disconnect disconnect notice", detail);

    if (got) {
        errno = 0;
        rc = connect_client_info(info.scoid, &ci, 0);
        err = errno;
        errno = 0;
        rc2 = connect_client_info(info.scoid, NULL, 0);
        err2 = errno;
        snprintf(detail, sizeof detail, "rc=%d errno=%d, no buffer rc=%d errno=%d",
                 rc, err, rc2, err2);
        check(rc == -1 && err == ESRCH && rc2 == -1 && err2 == ESRCH,
              "client_info_after_disconnect gone client gives ESRCH", detail);

        /* The rcvid of the client's message names no client either: a key call
         * on it fails as the other rcvid calls do.
         */
        {
            uint32_t out = 0xdeadbeef;

            errno = 0;
            rc = msg_key_data(disc_client_rcvid, RTMUX_KEYDATA_VERIFY, 0, &out, NULL, 0);
            err = errno;
            snprintf(detail, sizeof detail, "rc=%d errno=%d out=%#x", rc, err,
                     (unsigned) out);
            check(rc == -1 && err == ESRCH && out == 0xdeadbeef,
                  "client_info_after_disconnect key call on the gone client's "
                  "rcvid gives ESRCH",
                  detail);
        }
    }

    (void) __connect_detach((uint64_t) info.scoid);
    (void) channel_destroy(chid);
}

/* The priority a killed client's disconnect notice carries is its process's
 * termination priority. A client spawned below roottask's base inherits the
 * spawner's, and so must the notice: not the priority of the roottask worker
 * that spawned it, nor of a loan a thread of the client held as it exited. The
 * receiver's base is lower still, so the loan the notice makes shows exactly.
 */
#define DISC_RECV_PRIO 1

static void test_disconnect_notice_prio(const char *name, char *mode)
{
    char detail[128];
    struct sched_param saved;
    struct _msg_info info;
    struct _notification n;
    int policy = __sched_get(0, 0, &saved);
    int chid, cur;
    bool got;
    pid_t pid;

    chid = channel_create(RTMUX_FLG_CHF_DISCONNECT);
    if (chid == -1 || policy == -1 || set_self_fifo(DISC_CLIENT_PRIO) != EOK) {
        test_fail(name, "fixture");
        goto out;
    }
    if ((pid = disc_spawn_client(name, mode, chid, &info)) == -1)
        goto out;
    if (kill(pid, SIGKILL) != 0 || test_waitpid(pid, NULL) != pid) {
        test_fail(name, strerror(errno));
        disc_kill(pid);
        goto detach;
    }
    if (set_self_fifo(DISC_RECV_PRIO) != EOK) {
        test_fail(name, "cannot lower the receiver");
        goto detach;
    }
    test_receive_within(5000000000ULL);
    got = msg_receive_notification(chid, &n, sizeof n, NULL) == 0 &&
          n.code == _NOTIFICATION_CODE_DISCONNECT;
    /* A notice's priority is lent to its receiver until its next receive. */
    cur = cur_prio_of(pthread_self());
    snprintf(detail, sizeof detail, "notice %d, receiver runs at %d, want %d", got, cur,
             DISC_CLIENT_PRIO);
    check(got && cur == DISC_CLIENT_PRIO, name, detail);
detach:
    (void) __connect_detach((uint64_t) info.scoid);
out:
    if (chid != -1)
        (void) channel_destroy(chid);
    if (policy != -1)
        (void) __sched_set(0, 0, policy, &saved);
}

/* Two connect attaches racing for the last connection RLIMIT_NOFILE allows: one
 * gets it and the other EMFILE, and the count is back where it was once the
 * winner closes. The limit was checked on entry, before the client's vec_slock,
 * so both could pass it and both publish, leaving the process one connection
 * over its limit. The child reads its limit, fills its table with side-channel
 * connections to its own channel until EMFILE, closes one, and races two
 * threads on separate harts for it.
 *
 * In side mode it does that NFDS_RACE_ROUNDS times with side channels. In grow
 * mode it races once for descriptors at the two highest indices the limit
 * allows: a fresh process holds only its few low descriptors, so the fd vector
 * is short of both and each attach has to grow it, drop every lock and attach
 * again. A grown vector stays grown, so every grow round is a fresh child.
 * Exits 0, NFDS_RACE_SKIP when the descriptor limit is out of the range it
 * handles, or 1 after printing what went wrong.
 */
#define NFDS_RACE_ROUNDS 48
#define NFDS_RACE_GROW_ROUNDS 16
#define NFDS_RACE_SKIP 2 /* the child's exit: a limit this test cannot use */

struct nfds_racer {
    int chid, index, coid, err, pin_err;
    unsigned mask;
};

/* Counts the racers at the start line; NFDS_RACE_ABORT sends one back. */
static atomic_int nfds_race_gate;
#define NFDS_RACE_ABORT (-100)

static void *nfds_racer_run(void *arg)
{
    struct nfds_racer *r = arg;

    r->coid = -1;
    r->pin_err = test_pin_mask(r->mask) != 0 ? (errno ? errno : -1) : 0;
    (void) atomic_fetch_add(&nfds_race_gate, 1);
    while (atomic_load(&nfds_race_gate) >= 0 &&
           atomic_load(&nfds_race_gate) < 2)
        ;
    if (atomic_load(&nfds_race_gate) < 0)
        return NULL;
    errno = 0;
    r->coid = connect_attach(0, getpid(), r->chid, (unsigned) r->index, 0);
    r->err = r->coid == -1 ? errno : 0;
    return NULL;
}

int nfds_race_child(bool grow)
{
    struct nfds_racer r[2];
    struct rlimit rl;
    pthread_t t[2];
    int *coids = NULL;
    int chid = -1, n = 0, max, extra, ret = 1, round, wins, emfiles;
    int rounds = grow ? 1 : NFDS_RACE_ROUNDS;

    if (getrlimit(RLIMIT_NOFILE, &rl) != 0) {
        printf("nfds race: getrlimit failed (errno %d)\n", errno);
        return 1;
    }
    if (rl.rlim_cur < 16 || rl.rlim_cur > 4096) {
        printf("nfds race: RLIMIT_NOFILE %llu out of range\n",
               (unsigned long long) rl.rlim_cur);
        return NFDS_RACE_SKIP;
    }
    max = (int) rl.rlim_cur + 16;
    if (!(coids = malloc((size_t) max * sizeof *coids)) ||
        (chid = channel_create(0)) == -1)
        goto out;
    while (n < max && (coids[n] = connect_attach(0, getpid(), chid,
                                                 RTMUX_SIDE_CHANNEL, 0)) != -1)
        n++;
    if (n == max || errno != EMFILE || n == 0) {
        printf("nfds race: fill to a limit of %d stopped at %d errno %d\n",
               (int) rl.rlim_cur, n, errno);
        goto out;
    }
    (void) __connect_detach((uint64_t) coids[--n]); /* one left */
    if (grow && (fcntl((int) rl.rlim_cur - 1, F_GETFD) != -1 ||
                 fcntl((int) rl.rlim_cur - 2, F_GETFD) != -1)) {
        printf("nfds race: descriptors %d and %d already open\n",
               (int) rl.rlim_cur - 2, (int) rl.rlim_cur - 1);
        goto out;
    }

    for (round = 0; round < rounds; round++) {
        atomic_store(&nfds_race_gate, 0);
        for (int i = 0; i < 2; i++) {
            r[i] = (struct nfds_racer) {
                .chid = chid,
                .index = grow ? (int) rl.rlim_cur - 1 - i
                              : (int) RTMUX_SIDE_CHANNEL,
                .mask = 2U << i,
            };
            if (pthread_create(&t[i], NULL, nfds_racer_run, &r[i]) != 0) {
                printf("nfds race: pthread_create failed\n");
                if (i) {
                    atomic_store(&nfds_race_gate, NFDS_RACE_ABORT);
                    (void) pthread_join(t[0], NULL);
                }
                goto out;
            }
        }
        wins = emfiles = 0;
        for (int i = 0; i < 2; i++) {
            (void) pthread_join(t[i], NULL);
            wins += r[i].coid != -1;
            emfiles += r[i].coid == -1 && r[i].err == EMFILE;
        }
        for (int i = 0; i < 2; i++)
            if (r[i].coid != -1)
                (void) __connect_detach((uint64_t) r[i].coid);
        if (r[0].pin_err || r[1].pin_err) {
            /* Not on harts of their own, they may not race at all. */
            printf("nfds race: pinning the racers failed (errno %d/%d)\n",
                   r[0].pin_err, r[1].pin_err);
            goto out;
        }
        if (wins != 1 || emfiles != 1) {
            printf("nfds race: round %d (%s): coids %d/%d errno %d/%d\n",
                   round, grow ? "growing the fd vector" : "side channels",
                   r[0].coid, r[1].coid, r[0].err, r[1].err);
            goto out;
        }
    }

    /* The count is where it was: one more fits, and no other. */
    extra = connect_attach(0, getpid(), chid, RTMUX_SIDE_CHANNEL, 0);
    errno = 0;
    coids[n] = connect_attach(0, getpid(), chid, RTMUX_SIDE_CHANNEL, 0);
    if (extra == -1 || coids[n] != -1 || errno != EMFILE) {
        printf("nfds race: after the rounds, attaches gave %d then %d (errno "
               "%d)\n",
               extra, coids[n], errno);
        if (coids[n] != -1)
            n++;
    } else {
        ret = 0;
    }
    if (extra != -1)
        (void) __connect_detach((uint64_t) extra);
out:
    while (n)
        (void) __connect_detach((uint64_t) coids[--n]);
    if (chid != -1)
        (void) channel_destroy(chid);
    free(coids);
    return ret;
}

static int nfds_race_spawn(char *mode)
{
    char *argv[] = {"syscall_testing", "--nfds-race-child", mode, NULL};
    int status = -1, rc;
    pid_t pid;

    rc = posix_spawn(&pid, "/bin/syscall_testing", NULL, NULL, argv, NULL);
    if (rc != 0)
        return -1;
    if (test_waitpid(pid, &status) != pid)
        status = -1;
    return status;
}

static void test_nfds_race(void)
{
    char detail[64];
    int status, round;

    if (sysconf(_SC_NPROCESSORS_ONLN) < 3) {
        test_skip("nfds race", "three harts required");
        return;
    }
    status = nfds_race_spawn("side");
    if (status != -1 && WIFEXITED(status) &&
        WEXITSTATUS(status) == NFDS_RACE_SKIP) {
        test_skip("nfds race", "RLIMIT_NOFILE outside 16..4096");
        return;
    }
    snprintf(detail, sizeof detail, "status %#x", status);
    check(status != -1 && WIFEXITED(status) && WEXITSTATUS(status) == 0,
          "two attaches racing for the last connection: one EMFILE", detail);
    for (round = 0; round < NFDS_RACE_GROW_ROUNDS; round++) {
        status = nfds_race_spawn("grow");
        if (status == -1 || !WIFEXITED(status) || WEXITSTATUS(status) != 0)
            break;
    }
    snprintf(detail, sizeof detail, "round %d of %d, status %#x", round,
             NFDS_RACE_GROW_ROUNDS, status);
    check(round == NFDS_RACE_GROW_ROUNDS,
          "attaches racing to grow the fd vector for the last connection: "
          "one EMFILE",
          detail);
}

/* A global channel has no owning process and takes no receive, so a
 * notification sent over a connection to one has nowhere to go: it is refused
 * as the message send is, instead of being queued for a process that is not
 * there.
 */
static void test_notification_global_channel(void)
{
    char detail[64];
    int chid, coid, rc, err;

    chid = channel_create(RTMUX_FLG_CHF_GLOBAL);
    if (chid == -1) {
        test_fail("global notification channel_create", strerror(errno));
        return;
    }
    coid = connect_attach(0, getpid(), chid, RTMUX_SIDE_CHANNEL, 0);
    if (coid == -1) {
        test_fail("global notification connect_attach", strerror(errno));
        (void) channel_destroy(chid);
        return;
    }
    errno = 0;
    rc = msg_send_notification(coid, 10, 1, 1);
    err = errno;
    snprintf(detail, sizeof detail, "rc=%d errno=%d", rc, err);
    check(rc == -1 && err == ENOSYS,
          "notification to a global channel is refused with ENOSYS", detail);

    /* A timer or timeout event to it could never be delivered, so both are
     * refused when they are set up rather than dropped when they fire.
     */
    {
        struct sigevent ev;
        uint64_t ns = 10000000000ULL;
        timer_t tid;

        SIGEV_NOTIFICATION_INIT(&ev, coid, -1, 2, 2);
        errno = 0;
        rc = timer_create(CLOCK_MONOTONIC, &ev, &tid);
        err = errno;
        if (rc == 0)
            (void) timer_delete(tid);
        snprintf(detail, sizeof detail, "rc=%d errno=%d", rc, err);
        check(rc == -1 && err == EINVAL,
              "timer event to a global channel is refused with EINVAL", detail);

        /* A refused timeout must leave the one already armed alone: arm a reply
         * timeout, try the global one, then read the flags back.
         */
        int prev;

        (void) __timer_timeout(CLOCK_MONOTONIC, RTMUX_TIMEOUT_REPLY, NULL, &ns,
                               NULL);
        errno = 0;
        rc = __timer_timeout(CLOCK_MONOTONIC, RTMUX_TIMEOUT_RECEIVE, &ev, &ns,
                             NULL);
        err = errno;
        prev = __timer_timeout(CLOCK_MONOTONIC, 0, NULL, NULL, NULL);
        snprintf(detail, sizeof detail, "rc=%d errno=%d armed=%#x", rc, err,
                 (unsigned) prev);
        check(rc == -1 && err == EINVAL && prev == RTMUX_TIMEOUT_REPLY,
              "timeout event to a global channel is refused with EINVAL",
              detail);

        /* The same event on an ordinary channel is accepted, so the refusals
         * above are the global channel's and not every notification's.
         */
        {
            int lchid = channel_create(0), lcoid = -1;

            if (lchid != -1)
                lcoid = connect_attach(0, getpid(), lchid, RTMUX_SIDE_CHANNEL,
                                       0);
            if (lcoid == -1) {
                test_fail("local notification channel fixture",
                          strerror(errno));
            } else {
                ev.sigev_coid = lcoid;
                rc = timer_create(CLOCK_MONOTONIC, &ev, &tid);
                err = errno;
                if (rc == 0)
                    (void) timer_delete(tid);
                snprintf(detail, sizeof detail, "rc=%d errno=%d", rc, err);
                check(rc == 0, "timer event to an ordinary channel is accepted",
                      detail);
                rc = __timer_timeout(CLOCK_MONOTONIC, RTMUX_TIMEOUT_RECEIVE,
                                     &ev, &ns, NULL);
                err = errno;
                prev = __timer_timeout(CLOCK_MONOTONIC, 0, NULL, NULL, NULL);
                snprintf(detail, sizeof detail, "rc=%d errno=%d armed=%#x", rc,
                         err, (unsigned) prev);
                check(rc != -1 && prev == RTMUX_TIMEOUT_RECEIVE,
                      "timeout event to an ordinary channel is accepted",
                      detail);
                (void) __connect_detach((uint64_t) lcoid);
            }
            if (lchid != -1)
                (void) channel_destroy(lchid);
        }
    }
    (void) __connect_detach((uint64_t) coid);
    (void) channel_destroy(chid);
}

struct zero_receiver {
    int chid;
    int rc, code;
};

static void *zero_receiver_main(void *arg)
{
    struct zero_receiver *r = arg;
    struct _notification notification;

    memset(&notification, 0, sizeof notification);
    test_receive_within(3000000000ULL);
    r->rc = msg_receive_notification(r->chid, &notification,
                                     sizeof notification, NULL);
    r->code = notification.code;
    return NULL;
}

/* Priority 0 is refused for a notification whether it would be queued or handed
 * straight to a receiver that is waiting.
 */
static void test_notification_priority_zero(void)
{
    struct zero_receiver rcv = {.rc = -1, .code = -1};
    pthread_t thread;
    char detail[128];
    int chid, coid, rc, err, queued_rc, queued_err;
    bool waited;

    if (!test_chan_open(0, &chid, &coid)) {
        test_fail("priority 0 notification setup", strerror(errno));
        if (chid != -1)
            (void) channel_destroy(chid);
        return;
    }
    errno = 0;
    queued_rc = msg_send_notification(coid, 0, 40, 400);
    queued_err = errno;
    rcv.chid = chid;
    if (pthread_create(&thread, NULL, zero_receiver_main, &rcv) != 0) {
        test_fail("priority 0 notification receiver", "pthread_create failed");
    } else {
        waited = test_thread_blocked(thread, STATE_RECEIVE);
        errno = 0;
        rc = msg_send_notification(coid, 0, 41, 410);
        err = errno;
        /* The receiver still waits, and takes the next send. */
        (void) msg_send_notification(coid, 5, 42, 420);
        (void) pthread_join(thread, NULL);
        snprintf(detail, sizeof detail,
                 "queued rc=%d errno=%d; waited=%d direct rc=%d errno=%d; "
                 "receiver rc=%d code=%d (want 42)",
                 queued_rc, queued_err, waited, rc, err, rcv.rc, rcv.code);
        check(queued_rc == -1 && queued_err == EINVAL && waited && rc == -1 &&
                  err == EINVAL && rcv.rc == 0 && rcv.code == 42,
              "priority 0 notification is refused, queued or direct", detail);
    }
    (void) __connect_detach((uint64_t) coid);
    (void) channel_destroy(chid);
}

/* How many notifications another process's sends may keep queued on one channel
 * (CHANNEL_FOREIGN_NOTIFICATIONS_MAX in the kernel).
 */
#define FLOOD_CAP 256
#define FLOOD_PRIO 10
#define FLOOD_CODE 60
#define FLOOD_TIMED 200 /* sends timed for each row of the walk measurement */

/* Whether a send of value at prio is refused with EAGAIN. */
static bool flood_refused(int coid, int prio, int value)
{
    errno = 0;
    return msg_send_notification(coid, prio, FLOOD_CODE, value) == -1 &&
           errno == EAGAIN;
}

/* Mean ns of FLOOD_TIMED IF_UNIQUE sends of fresh values at prio, each of which
 * the cap refuses with EAGAIN after the walk; 0 if one did otherwise.
 */
static uint64_t flood_time_refused(int coid, int prio)
{
    uint64_t t0 = test_mono_ns(), t1;

    for (int i = 0; i < FLOOD_TIMED; i++)
        if (!flood_refused(coid, prio | RTMUX_NOTIFICATION_IF_UNIQUE,
                           100000 + i))
            return 0;
    t1 = test_mono_ns();
    return t0 && t1 > t0 ? (t1 - t0) / FLOOD_TIMED : 0;
}

/* The client side of a self-served message, for the event check below. */
static void *event_code_client(void *arg)
{
    int coid = *(int *) arg;
    char req = 1, rep;
    uint64_t bound = 5000000000ULL;

    (void) __timer_timeout(CLOCK_MONOTONIC,
                           RTMUX_TIMEOUT_SEND | RTMUX_TIMEOUT_REPLY, NULL,
                           &bound, NULL);
    (void) msg_send(coid, &req, 1, &rep, 1);
    return NULL;
}

/* --notification-flood event: a sigevent over coid, a connection to another
 * process's channel, may not carry a code outside the user range, whether it is
 * registered with timer_create or timer_timeout, checked with msg_verify_event
 * or delivered with msg_deliver_event; the user range's top and a negative code
 * to the child's own channel are accepted.
 *
 * Returns 0, or 30 plus a bitmask of the checks that failed.
 */
static int flood_event_codes(int coid)
{
    struct sigevent bad, good, own;
    uint64_t later = 1000000000ULL;
    pthread_t client;
    int own_chid, own_coid, t, rcvid, failed = 0;
    char buf[8], z = 0;

    SIGEV_NOTIFICATION_INIT(&bad, coid, FLOOD_PRIO, _NOTIFICATION_CODE_UNBLOCK,
                            0);
    SIGEV_NOTIFICATION_INIT(&good, coid, FLOOD_PRIO, _NOTIFICATION_CODE_MAXAVAIL,
                            4);
    errno = 0;
    if ((t = __timer_create(CLOCK_MONOTONIC, &bad)) != -1 || errno != EINVAL)
        failed |= 1;
    if (t != -1)
        (void) __timer_destroy((timer_t) t);
    errno = 0;
    if ((t = __timer_timeout(CLOCK_MONOTONIC, RTMUX_TIMEOUT_SEND, &bad, &later,
                             NULL)) != -1 ||
        errno != EINVAL)
        failed |= 2;
    (void) __timer_timeout(CLOCK_MONOTONIC, 0, NULL, NULL, NULL);
    errno = 0;
    if (msg_verify_event(0, &bad) != -1 || errno != EINVAL)
        failed |= 4;
    if (!test_chan_open(0, &own_chid, &own_coid))
        return 2;
    SIGEV_NOTIFICATION_INIT(&own, own_coid, FLOOD_PRIO,
                            _NOTIFICATION_CODE_UNBLOCK, 0);
    if ((t = __timer_create(CLOCK_MONOTONIC, &own)) == -1)
        failed |= 8;
    else
        (void) __timer_destroy((timer_t) t);
    if ((t = __timer_create(CLOCK_MONOTONIC, &good)) == -1)
        failed |= 16;
    else
        (void) __timer_destroy((timer_t) t);
    if (pthread_create(&client, NULL, event_code_client, &own_coid) != 0)
        return 2;
    test_receive_within(5000000000ULL);
    rcvid = msg_receive(own_chid, buf, sizeof buf, NULL);
    if (rcvid <= 0) {
        failed |= 32 | 64; /* neither delivery could be checked */
    } else {
        errno = 0;
        if (msg_deliver_event(rcvid, &bad) != -1 || errno != EINVAL)
            failed |= 32;
        if (msg_deliver_event(rcvid, &good) != EOK)
            failed |= 64;
        (void) msg_reply(rcvid, 0, &z, 1);
    }
    (void) pthread_join(client, NULL);
    (void) __connect_detach((uint64_t) own_coid);
    (void) channel_destroy(own_chid);
    return failed ? 30 + failed : 0;
}

/* Child: connect to the parent's channel and send. "fill" queues FLOOD_CAP
 * distinct IF_UNIQUE notifications, checks the cap refuses one more and lets
 * the sends that queue nothing new through, and times the refused walk; "one"
 * expects room for exactly one more; "code" checks codes outside the user range
 * are refused and queues the two at its ends. The exit status names the first
 * step that failed.
 */
int notification_flood_child(const char *mode, const char *pid_arg,
                              const char *chid_arg)
{
    const int u = RTMUX_NOTIFICATION_IF_UNIQUE;
    int coid = connect_attach(0, atoi(pid_arg), atoi(chid_arg),
                              RTMUX_SIDE_CHANNEL, 0);
    uint64_t full, empty;

    if (coid == -1)
        return 2;
    if (!strcmp(mode, "code")) {
        /* Outside the user range, each code is refused before anything is
         * queued or handed over; the range's ends go through.
         */
        static const int bad[] = {_NOTIFICATION_CODE_UNBLOCK,
                                  _NOTIFICATION_CODE_SIGNAL, -1, SI_MINAVAIL,
                                  _NOTIFICATION_CODE_MAXAVAIL + 1, 224};

        for (unsigned i = 0; i < sizeof bad / sizeof bad[0]; i++) {
            errno = 0;
            if (msg_send_notification(coid, FLOOD_PRIO, bad[i], 1) != -1 ||
                errno != EINVAL)
                return 20 + (int) i;
        }
        if (msg_send_notification(coid, FLOOD_PRIO, _NOTIFICATION_CODE_MINAVAIL,
                                  2) != EOK ||
            msg_send_notification(coid, FLOOD_PRIO, _NOTIFICATION_CODE_MAXAVAIL,
                                  3) != EOK)
            return 3;
        return 0;
    }
    if (!strcmp(mode, "event"))
        return flood_event_codes(coid);
    if (!strcmp(mode, "one")) {
        if (msg_send_notification(coid, FLOOD_PRIO | u, FLOOD_CODE, 50000) != EOK)
            return 3;
        if (!flood_refused(coid, FLOOD_PRIO | u, 50001))
            return 4;
        return 0;
    }
    for (int i = 0; i < FLOOD_CAP; i++)
        if (msg_send_notification(coid, FLOOD_PRIO | u, FLOOD_CODE, i) != EOK)
            return 5;
    if (!flood_refused(coid, FLOOD_PRIO | u, FLOOD_CAP))
        return 6;
    if (!flood_refused(coid, FLOOD_PRIO - 1, 0))
        return 7;

    /* At the cap: a duplicate is dropped, a REPLACE overwrites the first entry,
     * and a plain send equal to the last entry folds into it.
     */
    if (msg_send_notification(coid, FLOOD_PRIO | u, FLOOD_CODE, 7) != EOK)
        return 8;
    if (msg_send_notification(coid, FLOOD_PRIO | RTMUX_NOTIFICATION_REPLACE,
                              FLOOD_CODE, -1) != EOK)
        return 9;
    if (msg_send_notification(coid, FLOOD_PRIO, FLOOD_CODE, FLOOD_CAP - 1) != EOK)
        return 10;
    full = flood_time_refused(coid, FLOOD_PRIO);
    empty = flood_time_refused(coid, FLOOD_PRIO - 1);
    if (!full || !empty)
        return 11;
    printf("  INFO  notification walk: refused IF_UNIQUE send %llu ns with %d "
           "entries at its priority, %llu ns with none (%d sends each)\n",
           (unsigned long long) full, FLOOD_CAP, (unsigned long long) empty,
           FLOOD_TIMED);
    return 0;
}

static int flood_run(const char *mode, int chid)
{
    char pidarg[16], chidarg[16];
    char *argv[] = {"syscall_testing", "--notification-flood", (char *) mode,
                    pidarg, chidarg, NULL};
    pid_t pid;
    int st;

    snprintf(pidarg, sizeof pidarg, "%d", (int) getpid());
    snprintf(chidarg, sizeof chidarg, "%d", chid);
    if (posix_spawn(&pid, "/bin/syscall_testing", NULL, NULL, argv, NULL) != 0)
        return 1;
    while (waitpid(pid, &st, 0) == -1)
        if (errno != EINTR)
            return 1;
    return WIFEXITED(st) ? WEXITSTATUS(st) : 1;
}

/* Another process may send only codes in the user range: the negative ones are
 * the kernel's (unblock, signal, ...) and the channel owner's, and a code past
 * the range would wrap into them in the 8 bits a notification keeps. The owner
 * itself may still send a negative code, as libc's dispatch unblock and
 * roottask's process events do.
 */
static void test_notification_foreign_code(void)
{
    char detail[64];
    int chid, coid, child, own;

    if (!test_chan_open(0, &chid, &coid)) {
        test_fail("notification foreign code setup", strerror(errno));
        if (chid != -1)
            (void) channel_destroy(chid);
        return;
    }
    child = flood_run("code", chid);
    own = msg_send_notification(coid, FLOOD_PRIO, _NOTIFICATION_CODE_UNBLOCK,
                                0) == EOK;
    snprintf(detail, sizeof detail, "child exit %d, owner send %d", child, own);
    check(child == 0 && own,
          "another process cannot send a kernel notification code", detail);
    (void) recv_notification_within(chid, _NOTIFICATION_CODE_MINAVAIL, 2,
                                    "foreign send of the lowest user code");
    (void) recv_notification_within(chid, _NOTIFICATION_CODE_MAXAVAIL, 3,
                                    "foreign send of the highest user code");
    (void) recv_notification_within(chid, _NOTIFICATION_CODE_UNBLOCK, 0,
                                    "owner send of a kernel code");
    expect_no_notification(chid, "refused foreign codes queue nothing");
    (void) __connect_detach((uint64_t) coid);
    (void) channel_destroy(chid);
}

/* A sigevent another process registers over a connection to this channel is
 * held to the same user range: the child's refused events queue nothing here,
 * and the one it delivers in range arrives.
 */
static void test_sigevent_foreign_code(void)
{
    char detail[64];
    int chid, coid, child;

    if (!test_chan_open(0, &chid, &coid)) {
        test_fail("sigevent foreign code setup", strerror(errno));
        if (chid != -1)
            (void) channel_destroy(chid);
        return;
    }
    child = flood_run("event", chid);
    snprintf(detail, sizeof detail, "child exit %d (want 0)", child);
    check(child == 0,
          "another process's sigevent cannot carry a kernel notification code",
          detail);
    (void) recv_notification_within(chid, _NOTIFICATION_CODE_MAXAVAIL, 4,
                                    "foreign sigevent of the highest user code");
    expect_no_notification(chid, "refused foreign sigevents queue nothing");
    (void) __connect_detach((uint64_t) coid);
    (void) channel_destroy(chid);
}

/* Another process's sends may keep at most FLOOD_CAP notifications queued on a
 * channel: a send that would queue one more fails with EAGAIN, a receive gives
 * the place back, and the channel's own process is not held to it. The cap is
 * what bounds the walk a REPLACE or IF_UNIQUE send makes over its priority with
 * the channel lock held.
 */
static void test_notification_foreign_cap(void)
{
    struct _notification n;
    char detail[160];
    int chid, coid, fill, one, own, got, first = 0, rc;

    if (!test_chan_open(0, &chid, &coid)) {
        test_fail("notification cap setup", strerror(errno));
        if (chid != -1)
            (void) channel_destroy(chid);
        return;
    }
    fill = flood_run("fill", chid);
    /* The owner's own sends are not counted. */
    own = msg_send_notification(coid, FLOOD_PRIO, FLOOD_CODE + 1, 1) == EOK;
    test_receive_within(500000000ULL);
    rc = msg_receive_notification(chid, &n, sizeof n, NULL);
    one = flood_run("one", chid);
    got = test_drain_notifications(chid, 500000000ULL, &first);
    snprintf(detail, sizeof detail,
             "fill exit %d, owner send %d, receive rc %d value %d, one exit %d, "
             "then %d queued (want %d) first %d",
             fill, own, rc, rc == 0 ? n.value.sival_int : 0, one, got,
             FLOOD_CAP + 2, first);

    /* Left: FLOOD_CAP - 1 entries of the fill, the last of them folded twice,
     * the owner's and the second child's.
     */
    check(fill == 0 && own && rc == 0 && n.value.sival_int == -1 && one == 0 &&
              got == FLOOD_CAP + 2,
          "another process's queued notifications stop at the channel's cap",
          detail);
    (void) __connect_detach((uint64_t) coid);
    (void) channel_destroy(chid);
}

/* --notification-lend-window: a send whose notification is received before it
 * lends must not lend its priority after the lock is dropped, whether it only
 * overwrote a queued notification (REPLACE) or queued a new one.
 *
 * A CONFIG_DEBUG_INJECT kernel holds the send between its unlock and its lend
 * (STALL_NOTIFICATION_LEND). Inside the hold the server thread takes the
 * notification and waits again, and a SchedSet on a second thread that received
 * on the channel before (the bystander) reads its pending loan from the now
 * empty queue again. A lend made after that raises the bystander to the
 * notification's priority with nothing queued, and nothing but its own next
 * receive or SchedSet ends it. (The server itself keeps the notification's loan
 * until its next receive either way, so it shows nothing.) The hold spins in
 * the kernel, so the test does not spawn while it lasts: the sender times its
 * own call, which shows it was held, and the server is seen waiting again well
 * before the hold can end.
 * Return value: TC_EXIT_SKIP without three harts and fault injection, else 0.
 */
#define LEND_WINDOW_MS 1500
#define LEND_WINDOW_MARGIN_MS 200
#define LEND_WINDOW_TRIES 3
#define LEND_BASE 10
#define LEND_PRIO 20
#define LEND_CODE 91
#define LEND_OBSERVER_PRIO 40
#define LEND_SENDER_PRIO 45

/* Harts for the case: the held send spins on its own, so that the server it
 * must not lend to, and the observer, can still run during the hold.
 */
#define LEND_OBSERVER_MASK 1U
#define LEND_SERVER_MASK 2U
#define LEND_SENDER_MASK 4U

struct lend_window {
    int chid, coid;
    pthread_t server, bystander;
    struct stall_watch *watch;
    atomic_int primed, go, took, done;
    atomic_int reply;    /* the send lend case: the server may reply */
    atomic_int unpinned; /* a thread of the case could not take its hart */
    int take_rc, take_value;
    int send_rc, send_err;
    bool replace; /* the held send replaces a queued one, or queues anew */
    uint64_t send_start_ns, send_end_ns;
};

static void *lend_server(void *arg)
{
    struct lend_window *w = arg;
    struct _notification n;

    if (test_pin_mask(LEND_SERVER_MASK) != 0)
        atomic_store(&w->unpinned, 1);
    (void) set_self_fifo(LEND_BASE);
    /* A receive that times out makes this the channel's server thread. */
    test_receive_within(1000000ULL);
    (void) msg_receive_notification(w->chid, &n, sizeof n, NULL);
    atomic_fetch_add(&w->primed, 1);
    (void) test_wait_flag(&w->go, 1, 10000);
    test_receive_within(2000000000ULL);
    w->take_rc = msg_receive_notification(w->chid, &n, sizeof n, NULL);
    w->take_value = w->take_rc == 0 ? n.value.sival_int : -1;
    atomic_store(&w->took, 1);
    memset(&n, 0, sizeof n);
    test_receive_within(5000000000ULL);
    (void) msg_receive_notification(w->chid, &n, sizeof n, NULL);
    return NULL;
}

/* Receives on the channel once, then sleeps until the try is done. */
static void *lend_bystander(void *arg)
{
    struct lend_window *w = arg;
    struct _notification n;

    if (test_pin_mask(LEND_SERVER_MASK) != 0)
        atomic_store(&w->unpinned, 1);
    (void) set_self_fifo(LEND_BASE);
    test_receive_within(1000000ULL);
    (void) msg_receive_notification(w->chid, &n, sizeof n, NULL);
    atomic_fetch_add(&w->primed, 1);
    (void) test_wait_flag(&w->done, 1, 20000);
    return NULL;
}

static void *lend_sender(void *arg)
{
    struct lend_window *w = arg;

    if (test_pin_mask(LEND_SENDER_MASK) != 0) {
        atomic_store(&w->unpinned, 1);
        if (w->watch)
            stall_watch_release(w->watch);
        return NULL; /* send_rc stays -1 and no hold is taken */
    }
    (void) set_self_fifo(LEND_SENDER_PRIO);
    /* Start the bounded poll once the sender is ready to enter the syscall. */
    if (w->watch && stall_watch_go(w->watch) != 0) {
        stall_watch_release(w->watch);
        return NULL;
    }
    w->send_start_ns = test_mono_ns();
    errno = 0;
    w->send_rc = msg_send_notification(
        w->coid, LEND_PRIO | (w->replace ? RTMUX_NOTIFICATION_REPLACE : 0),
        LEND_CODE, 2);
    w->send_err = errno;
    w->send_end_ns = test_mono_ns();
    return NULL;
}

/* When, polling the /proc descriptor fd for up to three seconds, thread t is
 * first seen in STATE_RECEIVE, or 0 if it is not. The descriptor is opened and
 * closed outside the hold, so no grace period it might wait for is held up.
 */
static uint64_t lend_seen_receiving(int fd, pthread_t t)
{
    return test_tid_wait_state(fd, (int) t, STATE_RECEIVE, 3000) ? test_mono_ns() : 0;
}

/* One try: 1 when the take came inside the hold (and was checked), 0 when it
 * missed it, -1 on a fixture failure.
 */
static int lend_window_try(const char *pidarg, bool replace)
{
    struct stall_watch watch = {.pid = -1};
    struct lend_window w;
    char msarg[16], detail[320];
    pthread_t sender;
    int fd;
    struct sched_param base = {.sched_priority = LEND_BASE};
    bool have_server = false, have_sender = false, took = false;
    bool have_bystander = false;
    int reset = -1, lent = -1;
    bool held = false;
    uint64_t waiting_ns = 0, reset_ns = 0;
    int stale = -1, ret = -1;

    memset(&w, 0, sizeof w);
    w.take_rc = w.send_rc = -1;
    w.chid = w.coid = -1;
    w.replace = replace;
    w.watch = &watch;
    fd = test_proc_open(getpid());
    if (fd < 0 || !test_chan_open(0, &w.chid, &w.coid)) {
        test_fail("notification lend window fixture", strerror(errno));
        goto out;
    }
    if (pthread_create(&w.server, NULL, lend_server, &w) != 0) {
        test_fail("notification lend window fixture", "pthread_create failed");
        goto out;
    }
    have_server = true;
    if (pthread_create(&w.bystander, NULL, lend_bystander, &w) != 0) {
        test_fail("notification lend window fixture", "pthread_create failed");
        goto out;
    }
    have_bystander = true;
    if (!test_wait_flag(&w.primed, 2, 5000)) {
        test_fail("notification lend window fixture", "the server did not start");
        goto out;
    }
    if (atomic_load(&w.unpinned)) {
        test_fail("notification lend window fixture", "a thread could not be pinned");
        goto out;
    }

    /* Queued with nobody receiving: it lends LEND_PRIO to both threads, and the
     * held send replaces it. A held send that queues anew finds the queue empty
     * instead, and nothing lent.
     */
    if (replace) {
        if (msg_send_notification(w.coid, LEND_PRIO, LEND_CODE, 1) != EOK) {
            test_fail("notification lend window fixture",
                      "the first send failed");
            goto out;
        }
        for (int i = 0; i < 200 && lent != LEND_PRIO; i++) {
            lent = cur_prio_of(w.bystander);
            if (lent != LEND_PRIO)
                sleep_ms(1);
        }
    }
    snprintf(msarg, sizeof msarg, "%d", LEND_WINDOW_MS);
    if (inject_run("stall-notification-lend", pidarg, msarg) != 0 ||
        stall_watch_start_spin(&watch, "notification-lend") != 0) {
        test_fail("notification lend window fixture", "arm or watch failed");
        goto out;
    }
    if (pthread_create(&sender, NULL, lend_sender, &w) != 0) {
        test_fail("notification lend window fixture", "pthread_create failed");
        goto out;
    }
    have_sender = true;

    /* The send is in its hold before the server may take: a try whose send
     * never got there missed the window.
     */
    if (!stall_watch_entered(&watch)) {
        ret = 0;
        goto out;
    }
    atomic_store(&w.go, 1);

    /* The server has taken the notification and waits again, both while the
     * send is still held: only a lend made after that can raise it.
     */
    took = test_wait_flag(&w.took, 1, 3000);
    waiting_ns = took ? lend_seen_receiving(fd, w.server) : 0;
    if (__sched_set(0, (int) w.bystander, SCHED_FIFO, &base) == EOK) {
        reset = cur_prio_of(w.bystander);
        reset_ns = test_mono_ns();
    }
    (void) pthread_join(sender, NULL);
    have_sender = false;
    held = inject_run("site-status", "notification-lend", NULL) == 0;
    if (atomic_load(&w.unpinned)) {
        test_fail("notification lend window fixture", "the sender could not be pinned");
        goto out;
    }
    if (!took) {
        test_fail("notification lend window fixture",
                  "the server did not take the notification");
        goto out;
    }
    /* Nothing is queued: the bystander stays at its base. */
    for (int i = 0; i < 200; i++) {
        stale = cur_prio_of(w.bystander);
        if (stale == LEND_BASE)
            break;
        sleep_ms(1);
    }
    snprintf(detail, sizeof detail,
             "send rc %d errno %d held %d, %llu ms; take rc %d value %d (want 2); "
             "server waiting again %d, %lld ms before the send returned; "
             "bystander lent %d (want %d), reset to %d, then at %d (want %d)",
             w.send_rc, w.send_err, held,
             (unsigned long long) ((w.send_end_ns - w.send_start_ns) / 1000000ULL),
             w.take_rc, w.take_value, waiting_ns != 0,
             ((long long) w.send_end_ns - (long long) waiting_ns) / 1000000LL,
             lent, replace ? LEND_PRIO : -1, reset, stale, LEND_BASE);
    printf("  INFO  notification lend window (%s): %s\n",
           replace ? "replace" : "new entry", detail);

    /* The hold was taken, and the server was seen waiting again and the
     * bystander reset before it could end: nothing releases it early, and it
     * ends LEND_WINDOW_MS after the call entered the kernel, which is after
     * send_start_ns. A reset after the hold reads the queue past any late lend
     * and would pass whatever the lend did. A take of the first value means the
     * REPLACE came after it, as a new entry: that try missed too.
     */
    if (!held || (w.take_rc == 0 && w.take_value == 1) || !waiting_ns || !reset_ns || !w.send_start_ns ||
        !w.send_end_ns ||
        w.send_end_ns - w.send_start_ns < LEND_WINDOW_MS * 1000000ULL / 2 ||
        waiting_ns + LEND_WINDOW_MARGIN_MS * 1000000ULL >
            w.send_start_ns + LEND_WINDOW_MS * 1000000ULL ||
        reset_ns + LEND_WINDOW_MARGIN_MS * 1000000ULL >
            w.send_start_ns + LEND_WINDOW_MS * 1000000ULL) {
        ret = 0;
        goto out;
    }
    check(w.send_rc == EOK && w.take_rc == 0 && w.take_value == 2 &&
              (!replace || lent == LEND_PRIO) && reset == LEND_BASE &&
              stale == LEND_BASE,
          replace ? "a REPLACE send lends nothing after its notification is taken"
                  : "a send lends nothing after its new notification is taken",
          detail);
    ret = 1;
out:
    if (have_sender)
        (void) pthread_join(sender, NULL);
    stall_watch_finish(&watch); /* the hold is over: its release is moot */
    (void) inject_run("site-release", "notification-lend", NULL);
    (void) inject_run("stall-notification-lend", "2147483647", "1"); /* disarm */
    if (have_server) {
        atomic_store(&w.go, 1);
        (void) msg_send_notification(w.coid, 5, LEND_CODE + 1, 0);
        (void) pthread_join(w.server, NULL);
    }
    if (have_bystander) {
        atomic_store(&w.done, 1);
        (void) pthread_join(w.bystander, NULL);
    }
    if (w.coid != -1)
        (void) __connect_detach((uint64_t) w.coid);
    if (w.chid != -1)
        (void) channel_destroy(w.chid);
    if (fd >= 0)
        (void) close(fd);
    return ret;
}

int notification_lend_window(void)
{
    struct sched_param before;
    char pidarg[16];
    int policy, r = 0;

    if (sysconf(_SC_NPROCESSORS_ONLN) < 3 ||
        inject_run("alloc-status", NULL, NULL) != 0)
        return TC_EXIT_SKIP;
    policy = __sched_get(0, 0, &before);
    (void) set_self_fifo(LEND_OBSERVER_PRIO);
    if (test_pin_mask(LEND_OBSERVER_MASK) != 0) {
        test_fail("notification lend window fixture", "the observer could not be pinned");
        r = -1;
    }
    snprintf(pidarg, sizeof pidarg, "%d", (int) getpid());
    for (int mode = 0; mode < 2 && r >= 0; mode++) {
        r = 0;
        for (int i = 0; i < LEND_WINDOW_TRIES && r == 0; i++)
            r = lend_window_try(pidarg, mode == 0);
        if (r == 0)
            test_fail("notification lend window fixture",
                      "no try took the notification inside the hold");
    }
    (void) test_pin_mask(~0U);
    if (policy != -1)
        (void) __sched_set(0, 0, policy, &before);
    return 0;
}

/* --send-handoff-window: a message handed to a waiting server must not wipe the
 * pending loan of a notification queued on the channel meanwhile.
 *
 * A CONFIG_DEBUG_INJECT kernel holds the send once it has taken the server off
 * the receive queue and dropped the channel lock, before the server runs
 * (STALL_SEND_HANDOFF). Inside the hold the observer queues a notification at
 * LEND_PRIO, which lends that priority to the server as the thread that last
 * received on the channel. A send that cleared the server's pending loan after
 * the hold left it serving the request at the client's priority with the
 * notification still queued. As in the lend window case, nothing spawns while
 * the hold spins: the watch on the hold is started before the client, which
 * times its own call.
 *
 * The hand-off has two branches: with no timeout on either side the send stores
 * the server's priority itself, otherwise it settles it through the scheduler.
 * A try takes each: the timed one bounds both calls, and the untimed one ends a
 * send or receive left waiting by destroying the channel. A try whose send did
 * not reach the hold missed the fixture, and is made again, up to
 * LEND_WINDOW_TRIES times; with none that reached it the fixture failed.
 * Return value: TC_EXIT_SKIP without three harts and fault injection, else 0.
 */
#define HANDOFF_CLIENT_PRIO 15
#define HANDOFF_CODE 93

struct handoff_window {
    int chid, coid;
    bool timed; /* timeouts on the send and the receive */
    atomic_int took, done, returned;
    atomic_int unpinned, ready;
    int rcvid, send_rc;
    uint64_t send_start_ns, send_end_ns;
    struct stall_watch *watch;
};

static void *handoff_server(void *arg)
{
    struct handoff_window *w = arg;
    char buf[8];
    char z = 0;

    if (test_pin_mask(LEND_SERVER_MASK) != 0)
        atomic_store(&w->unpinned, 1);
    (void) set_self_fifo(LEND_BASE);
    if (w->timed)
        test_receive_within(5000000000ULL);
    w->rcvid = msg_receive(w->chid, buf, sizeof buf, NULL);
    atomic_store(&w->took, 1);
    (void) test_wait_flag(&w->done, 1, 10000);
    if (w->rcvid > 0)
        (void) msg_reply(w->rcvid, 0, &z, 1);
    return NULL;
}

static void *handoff_client(void *arg)
{
    struct handoff_window *w = arg;
    char req = 1, rep;
    uint64_t bound = 10000000000ULL;

    if (test_pin_mask(LEND_SENDER_MASK) != 0) {
        atomic_store(&w->unpinned, 1);
        atomic_store(&w->returned, 1);
        return NULL; /* send_rc stays -1 and no hold is taken */
    }
    (void) set_self_fifo(HANDOFF_CLIENT_PRIO);
    atomic_store(&w->ready, 1);

    /* Bounded, so a send that missed the server (the notification took its
     * receive) fails the fixture instead of hanging the stage.
     */
    if (w->timed)
        (void) __timer_timeout(CLOCK_MONOTONIC,
                               RTMUX_TIMEOUT_SEND | RTMUX_TIMEOUT_REPLY, NULL,
                               &bound, NULL);
    w->send_start_ns = test_mono_ns();
    w->send_rc = msg_send(w->coid, &req, 1, &rep, 1);
    w->send_end_ns = test_mono_ns();
    atomic_store(&w->returned, 1);
    return NULL;
}

/* One try of the hand-off on one branch.
 *
 * Returns 0 when the send did not reach the hold (a miss of the fixture, which
 * may be tried again), else 1: the try was judged, or its failure reported.
 */
static int handoff_window_try(const char *pidarg, bool timed)
{
    struct stall_watch watch = {.pid = -1};
    struct handoff_window w;
    const char *branch = timed ? "with timeouts" : "inline";
    char msarg[16], detail[256], name[96];
    pthread_t server, client;
    bool have_server = false, have_client = false, held = false;
    bool destroyed = false, missed = false;
    int notify_rc = -1, served_prio = -1;
    uint64_t notify_ns = 0;

    memset(&w, 0, sizeof w);
    w.rcvid = w.send_rc = -1;
    w.chid = w.coid = -1;
    w.timed = timed;
    w.watch = &watch;
    if (!test_chan_open(0, &w.chid, &w.coid)) {
        test_fail("send handoff window fixture", "channel failed");
        goto out;
    }
    if (pthread_create(&server, NULL, handoff_server, &w) != 0) {
        test_fail("send handoff window fixture", "pthread_create failed");
        goto out;
    }
    have_server = true;
    if (!test_thread_blocked(server, STATE_RECEIVE)) {
        test_fail("send handoff window fixture", "the server did not wait");
        goto out;
    }
    snprintf(msarg, sizeof msarg, "%d", LEND_WINDOW_MS);
    if (inject_run("stall-send-handoff", pidarg, msarg) != 0 ||
        stall_watch_start_spin(&watch, "send-handoff") != 0) {
        test_fail("send handoff window fixture", "arm failed");
        goto out;
    }
    if (pthread_create(&client, NULL, handoff_client, &w) != 0) {
        test_fail("send handoff window fixture", "pthread_create failed");
        goto out;
    }
    have_client = true;

    /* The send is in its hold, so the server's receive is already taken: a
     * pause timed from the client's start let a client that a loaded host held
     * off find the notification first, or come after the hold.
     *
     * The watcher's poll spins at this thread's priority on this hart, and
     * keeps off it, until the poll ends, whatever else needs the hart: the
     * client, until it has moved to its own hart, and the pipe server that
     * carries the go byte. A client that wrote that byte itself, or that was
     * still here when the poll started, sent only once the poll had given up.
     * So the poll starts from here once the client is on its hart at its
     * priority, from where its send needs nothing of this hart; the hold that
     * send takes is recorded until the next arm, so a send before the poll
     * starts is still seen.
     */
    for (int ms = 0; ms < 10000 && !atomic_load(&w.ready) && !atomic_load(&w.returned); ms++)
        sleep_ms(1);
    if (!atomic_load(&w.ready) || stall_watch_go(&watch) != 0 ||
        !stall_watch_entered(&watch)) {
        printf("  INFO  send handoff window (%s): the send did not reach the hold\n",
               branch);
        missed = true;
        goto out;
    }
    /* No receiver waits while the send is held, so this is queued. */
    notify_rc = msg_send_notification(w.coid, LEND_PRIO, HANDOFF_CODE, 1);
    notify_ns = test_mono_ns();
    if (test_wait_flag(&w.took, 1, 5000))
        served_prio = cur_prio_of(server);
    atomic_store(&w.done, 1);
    if (!test_wait_flag(&w.returned, 1, 5000)) {
        test_fail("send handoff window fixture", "the send did not return");
        goto out;
    }
    (void) pthread_join(client, NULL);
    have_client = false;
    held = inject_run("site-status", "send-handoff", NULL) == 0;
    snprintf(detail, sizeof detail,
             "send rc %d held %d, %llu ms; notification rc %d, %lld ms into "
             "the send; server rcvid %d served at %d (want %d)",
             w.send_rc, held,
             (unsigned long long) ((w.send_end_ns - w.send_start_ns) /
                                   1000000ULL),
             notify_rc,
             ((long long) notify_ns - (long long) w.send_start_ns) / 1000000LL,
             served_prio != -1 ? w.rcvid : -1, served_prio, LEND_PRIO);
    printf("  INFO  send handoff window (%s): %s\n", branch, detail);
    if (atomic_load(&w.unpinned)) {
        test_fail("send handoff window fixture", "a thread could not be pinned");
        goto out;
    }
    /* The notification counts only if it went in well inside the hold. */
    if (!held || !w.send_start_ns || !w.send_end_ns || !notify_ns ||
        w.send_end_ns - w.send_start_ns < LEND_WINDOW_MS * 1000000ULL / 2 ||
        notify_ns + LEND_WINDOW_MARGIN_MS * 1000000ULL >
            w.send_start_ns + LEND_WINDOW_MS * 1000000ULL) {
        test_fail("send handoff window fixture",
                  "the notification was not queued inside the hold");
        goto out;
    }
    snprintf(name, sizeof name,
             "a message handoff (%s) keeps the loan of a notification queued "
             "meanwhile",
             branch);
    check(w.send_rc == 0 && notify_rc == EOK && w.rcvid > 0 &&
              served_prio == LEND_PRIO,
          name, detail);
    (void) recv_notification_within(w.chid, HANDOFF_CODE, 1,
                                    "the notification queued in the handoff");
out:
    atomic_store(&w.done, 1);

    /* Without timeouts a send or receive that missed the other side waits for
     * good: the destroy ends it.
     */
    if (!timed && w.chid != -1 &&
        ((have_client && !test_wait_flag(&w.returned, 1, 3000)) ||
         (have_server && !atomic_load(&w.took)))) {
        (void) channel_destroy(w.chid);
        destroyed = true;
    }
    if (have_client)
        (void) pthread_join(client, NULL);
    stall_watch_finish(&watch);
    (void) inject_run("site-release", "send-handoff", NULL);
    (void) inject_run("stall-send-handoff", INJECT_PID_NONE, "1"); /* disarm */
    if (have_server)
        (void) pthread_join(server, NULL);
    if (w.coid != -1)
        (void) __connect_detach((uint64_t) w.coid);
    if (w.chid != -1 && !destroyed)
        (void) channel_destroy(w.chid);
    return missed ? 0 : 1;
}

int send_handoff_window(void)
{
    struct sched_param before;
    char pidarg[16];
    int policy;

    if (sysconf(_SC_NPROCESSORS_ONLN) < 3 ||
        inject_run("alloc-status", NULL, NULL) != 0)
        return TC_EXIT_SKIP;
    policy = __sched_get(0, 0, &before);
    (void) set_self_fifo(LEND_OBSERVER_PRIO);
    if (test_pin_mask(LEND_OBSERVER_MASK) != 0) {
        test_fail("send handoff window fixture", "the observer could not be pinned");
    } else {
        snprintf(pidarg, sizeof pidarg, "%d", (int) getpid());
        for (int timed = 1; timed >= 0; timed--) {
            int r = 0;

            for (int i = 0; i < LEND_WINDOW_TRIES && r == 0; i++)
                r = handoff_window_try(pidarg, timed);
            if (r == 0)
                test_fail("send handoff window fixture",
                          timed ? "no try with timeouts reached the hold"
                                : "no inline try reached the hold");
        }
    }
    (void) test_pin_mask(~0U);
    if (policy != -1)
        (void) __sched_set(0, 0, policy, &before);
    return 0;
}

/* --send-lend-window: a message send whose queued request is received before it
 * lends must not lend its priority after that.
 *
 * A send that finds no receiver queues itself, blocks, and then raises the
 * pending loan of the threads that last received on the channel. A
 * CONFIG_DEBUG_INJECT kernel holds it between the two (STALL_SEND_LEND). Inside
 * the hold the server takes the request, and the bystander, a second thread
 * that received on the channel before, is seen at its base priority (the
 * SchedSet to the same parameters only reads it; nothing has been lent yet). A
 * lend made after that raises the bystander to the client's priority with
 * nothing queued, and nothing but its own next receive ends it. The server
 * replies only once the hold is over, so the client is not made ready while its
 * call still spins. As in the lend window case, nothing spawns while the hold
 * spins.
 * Return value: TC_EXIT_SKIP without three harts and fault injection, else 0.
 */
#define SEND_LEND_CLIENT_PRIO 20

static void *send_lend_server(void *arg)
{
    struct lend_window *w = arg;
    struct _notification n;
    char buf[8];
    char z = 0;

    if (test_pin_mask(LEND_SERVER_MASK) != 0)
        atomic_store(&w->unpinned, 1);
    (void) set_self_fifo(LEND_BASE);
    /* A receive that times out makes this a thread serving the channel. */
    test_receive_within(1000000ULL);
    (void) msg_receive_notification(w->chid, &n, sizeof n, NULL);
    atomic_fetch_add(&w->primed, 1);
    (void) test_wait_flag(&w->go, 1, 10000);
    test_receive_within(2000000000ULL);
    w->take_rc = msg_receive(w->chid, buf, sizeof buf, NULL);
    atomic_store(&w->took, 1);
    (void) test_wait_flag(&w->reply, 1, 10000);
    if (w->take_rc > 0)
        (void) msg_reply(w->take_rc, 0, &z, 1);
    return NULL;
}

static void *send_lend_client(void *arg)
{
    struct lend_window *w = arg;
    char req = 1, rep;
    uint64_t bound = 10000000000ULL;

    if (test_pin_mask(LEND_SENDER_MASK) != 0) {
        atomic_store(&w->unpinned, 1);
        if (w->watch)
            stall_watch_release(w->watch);
        return NULL; /* send_rc stays -1 and no hold is taken */
    }
    (void) set_self_fifo(SEND_LEND_CLIENT_PRIO);
    /* Start the bounded poll once the client is ready to enter the syscall. */
    if (w->watch && stall_watch_go(w->watch) != 0) {
        stall_watch_release(w->watch);
        return NULL;
    }
    (void) __timer_timeout(CLOCK_MONOTONIC,
                           RTMUX_TIMEOUT_SEND | RTMUX_TIMEOUT_REPLY, NULL,
                           &bound, NULL);
    w->send_start_ns = test_mono_ns();
    errno = 0;
    w->send_rc = msg_send(w->coid, &req, 1, &rep, 1);
    w->send_err = errno;
    w->send_end_ns = test_mono_ns();
    return NULL;
}

/* One try: 1 when the take came inside the hold (and was checked), 0 when it
 * missed it, -1 on a fixture failure.
 */
static int send_lend_try(const char *pidarg)
{
    struct stall_watch watch = {.pid = -1};
    struct lend_window w;
    struct sched_param base = {.sched_priority = LEND_BASE};
    char msarg[16], detail[256];
    pthread_t client;
    bool have_server = false, have_bystander = false, have_client = false;
    bool held = false, took;
    uint64_t reset_ns = 0;
    int reset = -1, stale = -1, ret = -1;

    memset(&w, 0, sizeof w);
    w.take_rc = w.send_rc = -1;
    w.chid = w.coid = -1;
    w.watch = &watch;
    if (!test_chan_open(0, &w.chid, &w.coid)) {
        test_fail("send lend window fixture", strerror(errno));
        goto out;
    }
    if (pthread_create(&w.server, NULL, send_lend_server, &w) != 0) {
        test_fail("send lend window fixture", "pthread_create failed");
        goto out;
    }
    have_server = true;
    if (pthread_create(&w.bystander, NULL, lend_bystander, &w) != 0) {
        test_fail("send lend window fixture", "pthread_create failed");
        goto out;
    }
    have_bystander = true;
    if (!test_wait_flag(&w.primed, 2, 5000) || atomic_load(&w.unpinned)) {
        test_fail("send lend window fixture", "the threads did not start");
        goto out;
    }
    snprintf(msarg, sizeof msarg, "%d", LEND_WINDOW_MS);
    if (inject_run("stall-send-lend", pidarg, msarg) != 0 ||
        stall_watch_start_spin(&watch, "send-lend") != 0) {
        test_fail("send lend window fixture", "arm or watch failed");
        goto out;
    }
    if (pthread_create(&client, NULL, send_lend_client, &w) != 0) {
        test_fail("send lend window fixture", "pthread_create failed");
        goto out;
    }
    have_client = true;

    /* The send is in its hold before the server may take: a try whose send
     * never got there missed the window.
     */
    if (!stall_watch_entered(&watch)) {
        ret = 0;
        goto out;
    }
    atomic_store(&w.go, 1);

    /* The server has taken the request while the send is still held: only a
     * lend made after that can raise the bystander.
     */
    took = test_wait_flag(&w.took, 1, 3000);
    if (took && __sched_set(0, (int) w.bystander, SCHED_FIFO, &base) == EOK) {
        reset = cur_prio_of(w.bystander);
        reset_ns = test_mono_ns();
    }

    /* The take shows the send was queued, so the hold began before it: reply
     * only once the hold has surely ended.
     */
    if (took)
        sleep_ms(LEND_WINDOW_MS + LEND_WINDOW_MARGIN_MS);
    atomic_store(&w.reply, 1);
    (void) pthread_join(client, NULL);
    have_client = false;
    held = inject_run("site-status", "send-lend", NULL) == 0;
    if (atomic_load(&w.unpinned)) {
        test_fail("send lend window fixture", "the client could not be pinned");
        goto out;
    }
    for (int i = 0; i < 200; i++) {
        stale = cur_prio_of(w.bystander);
        if (stale == LEND_BASE)
            break;
        sleep_ms(1);
    }
    snprintf(detail, sizeof detail,
             "send rc %d errno %d held %d; take rcvid %d, bystander reset "
             "to %d %lld ms into the send, then at %d (want %d)",
             w.send_rc, w.send_err, held, took ? w.take_rc : -1, reset,
             reset_ns ? ((long long) reset_ns - (long long) w.send_start_ns) /
                            1000000LL
                      : -1LL,
             stale, LEND_BASE);
    printf("  INFO  send lend window: %s\n", detail);

    /* The take and the reset count only well inside the hold, which ends
     * LEND_WINDOW_MS after the call entered the kernel.
     */
    if (!held || !took || w.take_rc <= 0 || !reset_ns || !w.send_start_ns ||
        reset_ns + LEND_WINDOW_MARGIN_MS * 1000000ULL >
            w.send_start_ns + LEND_WINDOW_MS * 1000000ULL) {
        ret = 0;
        goto out;
    }
    check(w.send_rc == 0 && reset == LEND_BASE && stale == LEND_BASE,
          "a message send lends nothing after its request is taken", detail);
    ret = 1;
out:
    atomic_store(&w.go, 1);
    atomic_store(&w.reply, 1);
    atomic_store(&w.done, 1);
    if (have_client)
        (void) pthread_join(client, NULL);
    stall_watch_finish(&watch); /* the hold is over: its release is moot */
    (void) inject_run("site-release", "send-lend", NULL);
    (void) inject_run("stall-send-lend", INJECT_PID_NONE, "1"); /* disarm */
    if (have_server)
        (void) pthread_join(w.server, NULL);
    if (have_bystander)
        (void) pthread_join(w.bystander, NULL);
    if (w.coid != -1)
        (void) __connect_detach((uint64_t) w.coid);
    if (w.chid != -1)
        (void) channel_destroy(w.chid);
    return ret;
}

int send_lend_window(void)
{
    struct sched_param before;
    char pidarg[16];
    int policy, r = 0;

    if (sysconf(_SC_NPROCESSORS_ONLN) < 3 ||
        inject_run("alloc-status", NULL, NULL) != 0)
        return TC_EXIT_SKIP;
    policy = __sched_get(0, 0, &before);
    (void) set_self_fifo(LEND_OBSERVER_PRIO);
    if (test_pin_mask(LEND_OBSERVER_MASK) != 0) {
        test_fail("send lend window fixture", "the observer could not be pinned");
        r = -1;
    }
    snprintf(pidarg, sizeof pidarg, "%d", (int) getpid());
    for (int i = 0; i < LEND_WINDOW_TRIES && r == 0; i++)
        r = send_lend_try(pidarg);
    if (r == 0)
        test_fail("send lend window fixture",
                  "no try took the request inside the hold");
    (void) test_pin_mask(~0U);
    if (policy != -1)
        (void) __sched_set(0, 0, policy, &before);
    return 0;
}

/* A pending loan belongs to the channel it was lent for. The thread serves A (a
 * timed-out receive names it), a notification queued there lends it its
 * priority, and a receive on B, which times out with nothing queued, must end
 * that loan: B's queue is empty, so nothing is left to lend.
 */
#define MOVE_BASE 10
#define MOVE_PRIO 20

static int move_curprio(void)
{
    struct sched_param sp;

    return __sched_get(0, 0, &sp) == -1 ? -1 : sp.sched_curpriority;
}

/* A notification above this thread's priority comes from a thread of that
 * priority, started before anything is held and told when to send.
 */
struct move_send {
    int coid, prio, code, value, rc;
    atomic_int go, done;
    pthread_t thread;
    bool started;
};

static void *move_send_main(void *arg)
{
    struct move_send *s = arg;

    if (test_wait_flag(&s->go, 1, 30000))
        s->rc = msg_send_notification(s->coid, s->prio, s->code, s->value);
    atomic_store(&s->done, 1);
    return NULL;
}

static bool move_send_start(struct move_send *s)
{
    s->rc = -1;
    s->started = test_start_thread(&s->thread, SCHED_FIFO, s->prio,
                                   move_send_main, s) == EOK;
    return s->started;
}

/* Whether the notification was sent. */
static bool move_send_go(struct move_send *s)
{
    atomic_store(&s->go, 1);
    return test_wait_flag(&s->done, 1, 5000) && s->rc == EOK;
}

static void move_send_end(struct move_send *s)
{
    if (!s->started)
        return;
    atomic_store(&s->go, 1);
    (void) pthread_join(s->thread, NULL);
}

static bool move_to_empty(int chid)
{
    struct _notification n;
    test_receive_within(1000000ULL);
    return msg_receive_notification(chid, &n, sizeof n, NULL) == -1 &&
           errno == ETIMEDOUT;
}

void held_loan_move(void)
{
    enum { C_PRIO = 14 };
    struct stall_watch watch = {.pid = -1};
    struct lend_window w = {.chid = -1, .coid = -1, .send_rc = -1, .watch = &watch};
    struct sched_param before;
    char pid[24], chid[16], why[160];
    int b = -1, c = -1, coid_c = -1, during = -1, after = -1;
    int policy = __sched_get(0, 0, &before);
    struct move_send high = {.prio = C_PRIO, .code = LEND_CODE, .value = 3};
    pthread_t sender;
    bool entered = false, moved = false;
    uint64_t moved_at = 0;

    snprintf(pid, sizeof pid, "%d", (int) getpid());
    if (policy < 0 || test_pin_mask(LEND_SERVER_MASK) ||
        set_self_fifo(MOVE_BASE) != EOK ||
        !test_chan_open(0, &w.chid, &w.coid) ||
        (b = channel_create(0)) == -1 || !test_chan_open(0, &c, &coid_c) ||
        !move_to_empty(w.chid)) {
        test_fail("held loan move fixture", "could not serve A");
        goto out;
    }
    snprintf(chid, sizeof chid, "%d", w.chid);
    high.coid = coid_c;
    if (!move_send_start(&high) ||
        inject_run("stall-loan-match", pid, chid) != 0 ||
        stall_watch_start_spin(&watch, "loan-match") != 0 ||
        pthread_create(&sender, NULL, lend_sender, &w) != 0) {
        test_fail("held loan move fixture", "could not start sender or watcher");
        goto out;
    }
    entered = stall_watch_entered(&watch);
    moved = entered && move_to_empty(b) && move_to_empty(c) &&
            move_send_go(&high);
    during = move_curprio();
    moved_at = test_mono_ns();
    if (entered)
        stall_watch_release(&watch);
    (void) pthread_join(sender, NULL);
    after = move_curprio();
    bool released = inject_run("site-status", "loan-match-released", NULL) == 0;
    snprintf(why, sizeof why, "held %d, released %d, moved %d, A send %d, C priority %d -> %d",
             entered, released, moved, w.send_rc, during, after);
    printf("  INFO  held loan move: %s\n", why);
    if (!entered)
        printf("  INFO  loan-match post-send site-status rc %d (0 taken, 3 untaken)\n",
               inject_run("site-status", "loan-match", NULL));
    check(moved && w.send_rc == EOK && during == C_PRIO && after == C_PRIO &&
              released && w.send_start_ns <= moved_at && moved_at <= w.send_end_ns,
          "a held raise for A preserves C's pending priority", why);
out:
    stall_watch_finish(&watch);
    (void) inject_run("stall-loan-match", INJECT_PID_NONE, "1");
    move_send_end(&high);
    if (w.coid != -1)
        (void) __connect_detach((uint64_t) w.coid);
    if (coid_c != -1)
        (void) __connect_detach((uint64_t) coid_c);
    if (w.chid != -1)
        (void) channel_destroy(w.chid);
    if (b != -1)
        (void) channel_destroy(b);
    if (c != -1)
        (void) channel_destroy(c);
    if (policy >= 0)
        (void) __sched_set(0, 0, policy, &before);
    (void) test_pin_mask(~0U);
}

static void test_pending_loan_moves_with_channel(void)
{
    struct sched_param before, base = {.sched_priority = MOVE_BASE};
    struct _notification n;
    int policy, chid_a = -1, coid_a = -1, chid_b = -1;
    int lent = -1, after = -1, rc_a, rc_b, err_b;
    struct move_send high = {.prio = MOVE_PRIO, .code = 11, .value = 1};
    char detail[128];

    policy = __sched_get(0, 0, &before);
    if (policy == -1 || __sched_set(0, 0, SCHED_FIFO, &base) != EOK) {
        test_fail("pending loan move fixture", strerror(errno));
        return;
    }
    if (!test_chan_open(0, &chid_a, &coid_a) ||
        (chid_b = channel_create(0)) == -1) {
        test_fail("pending loan move fixture", strerror(errno));
        goto out;
    }
    high.coid = coid_a;
    if (!move_send_start(&high)) {
        test_fail("pending loan move fixture", "could not start the sender");
        goto out;
    }
    test_receive_within(1000000ULL);
    rc_a = msg_receive_notification(chid_a, &n, sizeof n, NULL);
    if (rc_a != -1 || !move_send_go(&high)) {
        test_fail("pending loan move fixture", "could not serve A");
        goto out;
    }
    lent = move_curprio();
    test_receive_within(1000000ULL);
    errno = 0;
    rc_b = msg_receive_notification(chid_b, &n, sizeof n, NULL);
    err_b = errno;
    after = move_curprio();
    snprintf(detail, sizeof detail,
             "lent %d (want %d), receive on B rc %d errno %d, then at %d (want %d)",
             lent, MOVE_PRIO, rc_b, err_b, after, MOVE_BASE);
    check(lent == MOVE_PRIO && rc_b == -1 && err_b == ETIMEDOUT &&
              after == MOVE_BASE,
          "a receive on another channel ends the pending loan", detail);
out:
    move_send_end(&high);
    if (coid_a != -1)
        (void) __connect_detach((uint64_t) coid_a);
    if (chid_a != -1)
        (void) channel_destroy(chid_a);
    if (chid_b != -1)
        (void) channel_destroy(chid_b);
    (void) __sched_set(0, 0, policy, &before);
}

/* --pending-loan-held: the receive on another channel of
 * test_pending_loan_moves_with_channel ends the pending loan as the thread
 * blocks, and the settle of its priority is left to the hart it blocked on.
 * That settle is held here (STALL_PRIO_SETTLE) once it has taken the thread off
 * the list, until this thread has looked at its priority and released it. The
 * thread blocks on hart 2, which goes on to a spinner and so holds with
 * interrupts on; the receive times out meanwhile and the thread, which may also
 * run on hart 1, is woken there, where a lower spinner runs: a wake from a hart
 * it may not run on goes to the lowest one it may, and one from a hart it may
 * run on to the one running the lowest priority. It must not come back from the
 * receive at the lent priority: it settles itself before it returns. A try
 * counts only if the release ended a hold already in progress, so the priority
 * was read before the held settle could set it; up to PL_TRIES. Nothing is
 * spawned between the arm and the release: the hold keeps a grace period
 * waiting, and a release that waited on a process start could come only after
 * the hold had ended on its time. An inject helper started before the tries,
 * off the two harts, arms, releases and reports instead.
 */
enum {
    PL_HOLD_MS = 1000, /* the bound of a hold the release does not end */
    PL_TRIES = 5,
    PL_HOLD_HART = 2,  /* the thread blocks here */
    PL_WAKE_HART = 1,  /* and is woken here */
    PL_HOLD_SPIN = 3,  /* what PL_HOLD_HART runs meanwhile */
    PL_WAKE_SPIN = 2,  /* and PL_WAKE_HART, below it */
    PL_OTHER_MASK = ~((1U << PL_HOLD_HART) | (1U << PL_WAKE_HART)),
};

struct pl_spin {
    atomic_int *stop;
    pthread_t thread;
    bool started;
};

static void *pl_spin_main(void *arg)
{
    atomic_int *stop = arg;

    while (!atomic_load_explicit(stop, memory_order_relaxed))
        ;
    return NULL;
}

/* A FIFO spinner of priority prio on hart cpu, until *stop. */
static bool pl_spin_start(struct pl_spin *sp, atomic_int *stop, unsigned cpu, int prio)
{
    sp->stop = stop;
    sp->started = test_pin_mask(1U << cpu) == 0 &&
                  test_start_thread(&sp->thread, SCHED_FIFO, prio, pl_spin_main,
                                    stop) == EOK;
    return sp->started;
}

static void pl_spin_end(struct pl_spin *sp)
{
    if (!sp->started)
        return;
    atomic_store(sp->stop, 1);
    (void) pthread_join(sp->thread, NULL);
}

int pending_loan_held(void)
{
    struct sched_param before, base = {.sched_priority = MOVE_BASE};
    struct _notification n;
    struct pl_spin hold_spin = {0}, wake_spin = {0};
    struct inject_serve serve = {.pid = -1, .to = -1, .from = -1};
    atomic_int stop = 0;
    char detail[160] = "";
    long ncpu = sysconf(_SC_NPROCESSORS_ONLN);
    unsigned serve_mask;
    int policy, held = 0, bad = 0;

    /* Checked before the shift: a failed sysconf reads -1. */
    if (ncpu < 4 || inject_run("alloc-status", NULL, NULL) != 0)
        return TC_EXIT_SKIP;
    serve_mask = PL_OTHER_MASK & (ncpu < 32 ? (1U << ncpu) - 1 : ~0U);
    policy = __sched_get(0, 0, &before);
    if (policy == -1 || __sched_set(0, 0, SCHED_FIFO, &base) != EOK ||
        inject_serve_start_on(&serve, serve_mask) != 0 ||
        !pl_spin_start(&hold_spin, &stop, PL_HOLD_HART, PL_HOLD_SPIN) ||
        !pl_spin_start(&wake_spin, &stop, PL_WAKE_HART, PL_WAKE_SPIN)) {
        test_fail("pending loan held fixture", strerror(errno));
        bad = 1;
        goto out;
    }
    for (int i = 0; i < PL_TRIES && !held; i++) {
        struct move_send high = {.prio = MOVE_PRIO, .code = 11, .value = 1};
        int chid_a = -1, coid_a = -1, chid_b = -1, lent, after, rc_b, err_b;
        bool armed = false, released;
        uint64_t t0, waited;

        /* The sender runs off both harts; this thread on the holding one. */
        if (test_pin_mask(PL_OTHER_MASK) != 0 ||
            !test_chan_open(0, &chid_a, &coid_a) ||
            (chid_b = channel_create(0)) == -1) {
            test_fail("pending loan held fixture", strerror(errno));
            bad = 1;
            goto next;
        }
        high.coid = coid_a;
        if (!move_send_start(&high) || test_pin_mask(1U << PL_HOLD_HART) != 0) {
            test_fail("pending loan held fixture", "could not start the sender");
            bad = 1;
            goto next;
        }
        test_receive_within(1000000ULL);
        if (msg_receive_notification(chid_a, &n, sizeof n, NULL) != -1 ||
            !move_send_go(&high)) {
            test_fail("pending loan held fixture", "could not serve A");
            bad = 1;
            goto next;
        }
        lent = move_curprio();
        if (inject_serve_cmd(&serve, "stall-prio-settle %d %d %d",
                             (int) getpid(), (int) pthread_self(),
                             PL_HOLD_MS) != 0) {
            test_fail("pending loan held fixture", "could not arm the hold");
            bad = 1;
            goto next;
        }
        armed =
            test_pin_mask((1U << PL_HOLD_HART) | (1U << PL_WAKE_HART)) == 0;
        test_receive_within(1000000ULL);
        errno = 0;
        t0 = test_mono_ns();
        rc_b = msg_receive_notification(chid_b, &n, sizeof n, NULL);
        err_b = errno;
        after = move_curprio();
        waited = test_mono_ns() - t0;

        /* Counted: the settle was deferred and held, and the hold lasted until
         * the release made after the look above. A settle that reached the hold
         * only after the release is not counted (site-ended prio-settle).
         */
        released = armed && inject_serve_release_ended(&serve, "prio-settle",
                                                       2 * PL_HOLD_MS);
        held = released &&
               inject_serve_cmd(&serve, "site-status prio-settle") == 0;
        snprintf(detail, sizeof detail,
                 "lent %d (want %d), receive on B rc %d errno %d, then at %d "
                 "(want %d), try %d, %llu us",
                 lent, MOVE_PRIO, rc_b, err_b, after, MOVE_BASE, i + 1,
                 (unsigned long long) (waited / 1000));
        printf("  INFO  pending loan held: armed %d released %d held %d: %s\n",
               armed, released, held, detail);
        if (held && !(lent == MOVE_PRIO && rc_b == -1 && err_b == ETIMEDOUT &&
                      after == MOVE_BASE))
            bad = 1;

        /* A hold the release did not end came late, never came or ended on its
         * time: a miss of the timing, and the next try goes on. The disarm
         * below waits for such a hold to end, so it cannot spill into that try;
         * only a failure of it, or of the helper, stops the tries.
         */
    next:
        if (inject_serve_cmd(&serve,
                             "stall-prio-settle " INJECT_PID_NONE " 1 1") != 0 &&
            !bad) {
            test_fail("pending loan held fixture", "could not disarm the hold");
            bad = 1;
        }
        move_send_end(&high);
        if (coid_a != -1)
            (void) __connect_detach((uint64_t) coid_a);
        if (chid_a != -1)
            (void) channel_destroy(chid_a);
        if (chid_b != -1)
            (void) channel_destroy(chid_b);
        if (bad)
            break;
    }
    check(held && !bad, "a held settle of an ended loan does not outlast the wait",
          held || bad ? detail
                      : "fixture: no settle was held until the release");
out:
    pl_spin_end(&hold_spin);
    pl_spin_end(&wake_spin);
    if (serve.pid > 0)
        inject_serve_stop(&serve);
    (void) test_pin_mask(~0U);
    if (policy != -1)
        (void) __sched_set(0, 0, policy, &before);
    return 0;
}

/* The priority clamp: the child runs at CLAMP_SENDER and the receiver below
 * both it and CLAMP_LOW, so the receiver's current priority after a receive is
 * the priority the notification was queued at. The receiver's process priority
 * is CLAMP_PROCESS, which an event of priority -1 asks for.
 */
enum {
    CLAMP_RECEIVER = 4,
    CLAMP_LOW = 8,
    CLAMP_BOOST = 11, /* inherited by the second client, from a waiter */
    CLAMP_SENDER = 12,
    CLAMP_PROCESS = 40,
    CLAMP_ASKED = 255,
    CLAMP_SEND = 60, /* msg_send_notification above the sender's priority */
    CLAMP_BELOW,     /* and one below it, which is kept */
    CLAMP_TIMER,     /* timer_create */
    CLAMP_DELIVER,   /* msg_deliver_event */
    CLAMP_TIMEOUT,   /* timer_timeout */
    CLAMP_TIMER_DEF, /* the same three, of priority -1 */
    CLAMP_DELIVER_DEF,
    CLAMP_TIMEOUT_DEF,
    CLAMP_FROM_LOW, /* an event of priority -1 delivered by a lower thread */
    CLAMP_PRIVILEGED,
    CLAMP_SERVER_CHID,
    CLAMP_FOR_CLIENT, /* a privileged server delivering a client's event */
    CLAMP_FOR_CLIENT_DEF,
    CLAMP_FOR_BOOSTED, /* the same for a client that inherited a priority */
    CLAMP_END,
};

struct clamp_call {
    int chid, coid, rc;
};

static void *clamp_call_main(void *arg)
{
    struct clamp_call *c = arg;
    int msg = 0;

    c->rc = msg_send(c->coid, &msg, sizeof msg, NULL, 0) == -1 ? errno : 0;
    return NULL;
}

static void *clamp_late_send(void *arg)
{
    sleep_ms(100);
    return clamp_call_main(arg);
}

/* A timer, a delivered event and a timeout over coid, each of priority asked,
 * with the codes first and the two after it. c names the child's own channel.
 */
static int clamp_arm(int coid, struct clamp_call *c, short asked, int first)
{
    struct itimerspec spec = {.it_value.tv_nsec = 1000000};
    struct sigevent ev;
    uint64_t ns = 1000000;
    timer_t timer;
    pthread_t th;
    int msg, rcvid;

    SIGEV_NOTIFICATION_INIT(&ev, coid, asked, first, 0);
    if (timer_create(CLOCK_MONOTONIC, &ev, &timer) != 0 ||
        timer_settime(timer, 0, &spec, NULL) != 0)
        return 4;

    if (pthread_create(&th, NULL, clamp_call_main, c) != 0)
        return 5;
    test_receive_within(2000000000ULL);
    rcvid = msg_receive(c->chid, &msg, sizeof msg, NULL);
    SIGEV_NOTIFICATION_INIT(&ev, coid, asked, first + 1, 0);
    if (rcvid <= 0 || msg_deliver_event(rcvid, &ev) != EOK ||
        msg_reply(rcvid, 0, NULL, 0) != 0 || pthread_join(th, NULL) != 0)
        return 6;

    /* The timeout expires while this thread waits for a later request. */
    if (pthread_create(&th, NULL, clamp_late_send, c) != 0)
        return 7;
    SIGEV_NOTIFICATION_INIT(&ev, coid, asked, first + 2, 0);
    if (__timer_timeout(CLOCK_MONOTONIC, RTMUX_TIMEOUT_RECEIVE, &ev, &ns,
                        NULL) == -1)
        return 8;
    rcvid = msg_receive(c->chid, &msg, sizeof msg, NULL);
    if (rcvid <= 0 || msg_reply(rcvid, 0, NULL, 0) != 0 ||
        pthread_join(th, NULL) != 0)
        return 9;
    /* The timer's notification is queued before its owner goes. */
    sleep_ms(50);
    return 0;
}

static int clamp_thread(pthread_t *th,
                        int priority,
                        void *(*fn)(void *),
                        void *arg);

struct clamp_deliver {
    int rcvid, coid, rc;
};

static void *clamp_deliver_main(void *arg)
{
    struct clamp_deliver *d = arg;
    struct sigevent ev;

    SIGEV_NOTIFICATION_INIT(&ev, d->coid, -1, CLAMP_FROM_LOW, 0);
    d->rc = msg_deliver_event(d->rcvid, &ev);
    return NULL;
}

/* An event of priority -1 that a thread of CLAMP_LOW delivers for a client at
 * CLAMP_SENDER: it resolves to the process priority, and the server's own
 * priority holds it, not only the client's.
 */
static int clamp_deliver_low(int coid, struct clamp_call *c)
{
    struct clamp_deliver d = {.coid = coid};
    pthread_t client, low;
    int msg;

    if (pthread_create(&client, NULL, clamp_call_main, c) != 0)
        return 10;
    test_receive_within(2000000000ULL);
    d.rcvid = msg_receive(c->chid, &msg, sizeof msg, NULL);
    if (d.rcvid <= 0 ||
        clamp_thread(&low, CLAMP_LOW, clamp_deliver_main, &d) != 0 ||
        pthread_join(low, NULL) != 0 || d.rc != EOK ||
        msg_reply(d.rcvid, 0, NULL, 0) != 0 || pthread_join(client, NULL) != 0)
        return 11;
    sleep_ms(50);
    return 0;
}

/* The errno of setting the process priority, which an unprivileged process may
 * set only below the privileged band.
 */
static int clamp_process_priority(int priority)
{
    struct sched_param sp = {.sched_priority = priority};

    return __sched_set(0, -1, RTMUX_SCHED_NOCHANGE, &sp) == -1 ? errno : EOK;
}

/* Every way an unprivileged process hands the kernel a notification priority,
 * each asking for CLAMP_ASKED over coid, and then for -1.
 */
static int clamp_send_unprivileged(int coid)
{
    struct clamp_call c = {.rc = -1};
    int rc;

    if (msg_send_notification(coid, CLAMP_ASKED, CLAMP_SEND, 0) != EOK ||
        msg_send_notification(coid, CLAMP_LOW, CLAMP_BELOW, 0) != EOK)
        return 3;

    if ((c.chid = channel_create(0)) == -1 ||
        (c.coid = connect_attach(0, getpid(), c.chid, RTMUX_SIDE_CHANNEL,
                                 0)) == -1)
        return 5;
    if ((rc = clamp_arm(coid, &c, CLAMP_ASKED, CLAMP_TIMER)) != 0 ||
        (rc = clamp_arm(coid, &c, -1, CLAMP_TIMER_DEF)) != 0 ||
        (rc = clamp_deliver_low(coid, &c)) != 0)
        return rc;

    if (clamp_process_priority(CLAMP_ASKED) != EPERM)
        return 20;
    if (clamp_process_priority(0) != EINVAL ||
        clamp_process_priority(256) != EINVAL)
        return 21;
    if (clamp_process_priority(CLAMP_PROCESS) != EOK)
        return 22;
    return 0;
}

/* With RTMUX_PRIV_CAP_SCHED the child's own priority is delivered, and as the
 * server of the parent, which lacks it, an event it delivers for the parent is
 * held to the priority of the client that asked.
 */
static int clamp_send_privileged(int coid)
{
    struct sigevent ev;
    char pidarg[16];
    int chid, msg_coid, rcvid;

    snprintf(pidarg, sizeof pidarg, "%d", (int) getpid());
    if (inject_run("grant-cap", pidarg, "sched") != 0)
        return 3;
    if (msg_send_notification(coid, CLAMP_ASKED, CLAMP_PRIVILEGED, 0) != EOK)
        return 4;
    if ((chid = channel_create(0)) == -1 ||
        msg_send_notification(coid, CLAMP_SENDER, CLAMP_SERVER_CHID, chid) !=
            EOK)
        return 5;
    for (int i = 0; i < 2; i++) {
        test_receive_within(5000000000ULL);
        rcvid = msg_receive(chid, &msg_coid, sizeof msg_coid, NULL);
        if (rcvid <= 0)
            return 6;
        SIGEV_NOTIFICATION_INIT(&ev, msg_coid, CLAMP_ASKED,
                                i ? CLAMP_FOR_BOOSTED : CLAMP_FOR_CLIENT, 0);
        if (msg_deliver_event(rcvid, &ev) != EOK)
            return 7;
        SIGEV_NOTIFICATION_INIT(&ev, msg_coid, -1, CLAMP_FOR_CLIENT_DEF, 0);
        if ((!i && msg_deliver_event(rcvid, &ev) != EOK) ||
            msg_reply(rcvid, 0, NULL, 0) != 0)
            return 8;
    }
    return 0;
}

int notification_clamp_child(const char *mode,
                             const char *pid_arg,
                             const char *chid_arg)
{
    struct sched_param sp = {.sched_priority = CLAMP_SENDER};
    int coid = connect_attach(0, atoi(pid_arg), atoi(chid_arg),
                              RTMUX_SIDE_CHANNEL, 0);

    if (coid == -1 || __sched_set(0, 0, SCHED_FIFO, &sp) == -1)
        return 2;
    return strcmp(mode, "privileged") ? clamp_send_unprivileged(coid)
                                      : clamp_send_privileged(coid);
}

static pid_t clamp_spawn(const char *mode, int chid)
{
    char pidarg[16], chidarg[16];
    char *argv[] = {"syscall_testing",
                    "--notification-clamp",
                    (char *) mode,
                    pidarg,
                    chidarg,
                    NULL};
    pid_t pid;

    snprintf(pidarg, sizeof pidarg, "%d", (int) getpid());
    snprintf(chidarg, sizeof chidarg, "%d", chid);
    return posix_spawn(&pid, "/bin/syscall_testing", NULL, NULL, argv, NULL)
               ? -1
               : pid;
}

static int clamp_wait(pid_t pid)
{
    int st;

    while (waitpid(pid, &st, 0) == -1)
        if (errno != EINTR)
            return -1;
    return WIFEXITED(st) ? WEXITSTATUS(st) : -1;
}

/* Receive one notification, recording by code the priority it ran this thread
 * at in seen[].
 *
 * Returns its value, or -1 when none came.
 */
static int clamp_take(int chid, int *seen)
{
    struct _notification n;
    struct sched_param sp;

    test_receive_within(5000000000ULL);
    if (msg_receive_notification(chid, &n, sizeof n, NULL) != 0 ||
        __sched_get(0, 0, &sp) == -1)
        return -1;
    if (n.code >= CLAMP_SEND && n.code < CLAMP_END)
        seen[n.code - CLAMP_SEND] = sp.sched_curpriority;
    return n.value.sival_int;
}

#define CLAMP_SEEN(code) seen[(code) -CLAMP_SEND]

/* A client of the privileged server, at CLAMP_LOW. With a mutex it holds that
 * while it sends, and sends once a waiter's priority is its own.
 */
struct clamp_client {
    int coid, event_coid, rc, inherited;
    pthread_mutex_t *mutex;
    sem_t held, go;
};

static void *clamp_client_main(void *arg)
{
    struct clamp_client *c = arg;
    struct sched_param sp = {0};

    if (c->mutex) {
        (void) pthread_mutex_lock(c->mutex);
        (void) sem_post(&c->held);
        (void) sem_wait(&c->go);
        for (int i = 0; i < 1000; i++) {
            if (__sched_get(0, 0, &sp) != -1 &&
                sp.sched_curpriority == CLAMP_BOOST)
                break;
            sleep_ms(1);
        }
        c->inherited = sp.sched_curpriority;
    }
    c->rc = msg_send(c->coid, &c->event_coid, sizeof c->event_coid, NULL, 0) ==
                    -1
                ? errno
                : EOK;
    if (c->mutex)
        (void) pthread_mutex_unlock(c->mutex);
    return NULL;
}

static void *clamp_waiter_main(void *arg)
{
    if (pthread_mutex_lock(arg) == 0)
        (void) pthread_mutex_unlock(arg);
    return NULL;
}

static int clamp_thread(pthread_t *th,
                        int priority,
                        void *(*fn)(void *),
                        void *arg)
{
    struct sched_param sp = {.sched_priority = priority};
    pthread_attr_t attr;
    int rc = pthread_attr_init(&attr);

    if (rc != 0)
        return rc;
    if ((rc = pthread_attr_setinheritsched(&attr, PTHREAD_EXPLICIT_SCHED)) ==
            0 &&
        (rc = pthread_attr_setschedpolicy(&attr, SCHED_FIFO)) == 0 &&
        (rc = pthread_attr_setschedparam(&attr, &sp)) == 0)
        rc = pthread_create(th, &attr, fn, arg);
    (void) pthread_attr_destroy(&attr);
    return rc;
}

/* The server's two requests: from a client at CLAMP_LOW, then from one that
 * runs at CLAMP_BOOST because it holds a mutex wanted at that priority.
 * Return value: whether both were answered and the second had inherited.
 */
static bool clamp_clients(int coid, int event_coid, int chid, int *seen)
{
    struct clamp_client c = {.coid = coid, .event_coid = event_coid};
    pthread_mutexattr_t attr;
    pthread_mutex_t mutex;
    pthread_t client, waiter;
    bool ok;

    if (clamp_thread(&client, CLAMP_LOW, clamp_client_main, &c) != 0 ||
        pthread_join(client, NULL) != 0 || c.rc != EOK)
        return false;
    (void) clamp_take(chid, seen);
    (void) clamp_take(chid, seen);

    if (pthread_mutexattr_init(&attr) != 0 ||
        pthread_mutexattr_setprotocol(&attr, PTHREAD_PRIO_INHERIT) != 0 ||
        pthread_mutex_init(&mutex, &attr) != 0 ||
        sem_init(&c.held, 0, 0) != 0 || sem_init(&c.go, 0, 0) != 0)
        return false;
    c.mutex = &mutex;
    if (clamp_thread(&client, CLAMP_LOW, clamp_client_main, &c) != 0)
        return false;
    (void) sem_wait(&c.held);
    ok = clamp_thread(&waiter, CLAMP_BOOST, clamp_waiter_main, &mutex) == 0;
    (void) sem_post(&c.go);
    (void) pthread_join(client, NULL);
    if (ok)
        (void) pthread_join(waiter, NULL);
    ok = ok && c.rc == EOK && c.inherited == CLAMP_BOOST;
    if (ok)
        (void) clamp_take(chid, seen);
    (void) sem_destroy(&c.held);
    (void) sem_destroy(&c.go);
    (void) pthread_mutex_destroy(&mutex);
    (void) pthread_mutexattr_destroy(&attr);
    return ok;
}

static void test_notification_priority_clamp(void)
{
    struct sched_param before, sp = {.sched_priority = CLAMP_RECEIVER};
    int seen[CLAMP_END - CLAMP_SEND] = {0};
    int chid, policy, status, server_chid, coid, event_coid;
    bool clients = false;
    char detail[128];
    pid_t pid;

    policy = __sched_get(0, 0, &before);
    if (policy == -1 || (chid = channel_create(0)) == -1) {
        test_fail("notification clamp setup", strerror(errno));
        return;
    }
    if (__sched_set(0, 0, SCHED_FIFO, &sp) == -1 ||
        clamp_process_priority(CLAMP_PROCESS) != EOK) {
        test_fail("notification clamp priority", strerror(errno));
        goto restore;
    }

    /* The child has exited, so all nine notifications are queued. */
    pid = clamp_spawn("unprivileged", chid);
    status = pid == -1 ? -1 : clamp_wait(pid);
    for (int i = 0; (status == 0 || status >= 20) && i < 9; i++)
        (void) clamp_take(chid, seen);
    check(status == 0,
          "an unprivileged process priority stays below the privileged band",
          status == 0 ? "" : "child status 20, 21 or 22");
    if (status >= 20)
        status = 0;
    snprintf(detail, sizeof detail, "status=%d send=%d below=%d", status,
             CLAMP_SEEN(CLAMP_SEND), CLAMP_SEEN(CLAMP_BELOW));
    check(status == 0 && CLAMP_SEEN(CLAMP_SEND) == CLAMP_SENDER &&
              CLAMP_SEEN(CLAMP_BELOW) == CLAMP_LOW,
          "a notification send is held to the sender's priority", detail);
    snprintf(detail, sizeof detail, "status=%d timer=%d deliver=%d timeout=%d",
             status, CLAMP_SEEN(CLAMP_TIMER), CLAMP_SEEN(CLAMP_DELIVER),
             CLAMP_SEEN(CLAMP_TIMEOUT));
    check(status == 0 && CLAMP_SEEN(CLAMP_TIMER) == CLAMP_SENDER &&
              CLAMP_SEEN(CLAMP_DELIVER) == CLAMP_SENDER &&
              CLAMP_SEEN(CLAMP_TIMEOUT) == CLAMP_SENDER,
          "an unprivileged sigevent is held to the arming priority", detail);
    snprintf(detail, sizeof detail, "status=%d timer=%d deliver=%d timeout=%d",
             status, CLAMP_SEEN(CLAMP_TIMER_DEF),
             CLAMP_SEEN(CLAMP_DELIVER_DEF), CLAMP_SEEN(CLAMP_TIMEOUT_DEF));
    check(status == 0 && CLAMP_SEEN(CLAMP_TIMER_DEF) == CLAMP_SENDER &&
              CLAMP_SEEN(CLAMP_DELIVER_DEF) == CLAMP_SENDER &&
              CLAMP_SEEN(CLAMP_TIMEOUT_DEF) == CLAMP_SENDER,
          "an unprivileged event of priority -1 is held to the arming priority",
          detail);

    snprintf(detail, sizeof detail, "status=%d from a lower thread=%d", status,
             CLAMP_SEEN(CLAMP_FROM_LOW));
    check(status == 0 && CLAMP_SEEN(CLAMP_FROM_LOW) == CLAMP_LOW,
          "an event of priority -1 is held to the priority of its server",
          detail);

    if (inject_run("alloc-status", NULL, NULL) != 0) {
        test_skip("a privileged sender keeps its notification priority",
                  "fault injection unavailable");
        goto restore;
    }
    pid = clamp_spawn("privileged", chid);
    status = -1;
    if (pid != -1) {
        (void) clamp_take(chid, seen);
        server_chid = clamp_take(chid, seen);
        coid = connect_attach(0, pid, server_chid, RTMUX_SIDE_CHANNEL, 0);
        /* The request carries the connection the events are to name. */
        event_coid = connect_attach(0, getpid(), chid, RTMUX_SIDE_CHANNEL, 0);
        if (coid != -1 && event_coid != -1)
            clients = clamp_clients(coid, event_coid, chid, seen);
        if (event_coid != -1)
            (void) __connect_detach((uint64_t) event_coid);
        if (coid != -1)
            (void) __connect_detach((uint64_t) coid);
        if (!clients)
            (void) kill(pid, SIGKILL);
        status = clamp_wait(pid);
    }
    snprintf(detail, sizeof detail, "status=%d send=%d", status,
             CLAMP_SEEN(CLAMP_PRIVILEGED));
    check(status == 0 && CLAMP_SEEN(CLAMP_PRIVILEGED) == CLAMP_ASKED,
          "a privileged sender keeps its notification priority", detail);
    snprintf(detail, sizeof detail, "status=%d explicit=%d default=%d", status,
             CLAMP_SEEN(CLAMP_FOR_CLIENT), CLAMP_SEEN(CLAMP_FOR_CLIENT_DEF));
    check(status == 0 && CLAMP_SEEN(CLAMP_FOR_CLIENT) == CLAMP_LOW &&
              CLAMP_SEEN(CLAMP_FOR_CLIENT_DEF) == CLAMP_LOW,
          "a privileged server delivers a client event at the client's "
          "priority",
          detail);
    snprintf(detail, sizeof detail, "status=%d boosted=%d", status,
             CLAMP_SEEN(CLAMP_FOR_BOOSTED));
    check(clients && CLAMP_SEEN(CLAMP_FOR_BOOSTED) == CLAMP_LOW,
          "an inherited priority does not raise a client event", detail);

restore:
    check(clamp_process_priority(before.sched_priority) == EOK &&
              __sched_set(0, 0, policy, &before) == 0,
          "notification clamp scheduling restore", strerror(errno));
    (void) channel_destroy(chid);
}

/* A census page left odd by a supervisor that died mid-sample must not stall
 * every gauge read: kstats_quiet treats it as absent at once, while a page with
 * a live owner still waits. Skipped when a real soak is running.
 */
static void test_kstats_stale_census(void)
{
    static const char *const key = "soul.process.used";
    char *argv[] = {"syscall_testing", "--soak-stale-census", NULL};
    long v = 0;
    uint64_t t0;
    pid_t pid;
    int st, rc;

    if (soak_census_seq()) {
        test_skip("a stale census page is treated as absent", "a soak is running");
        return;
    }
    /* A live owner (this process): the read waits out its give-up time. */
    check(soak_census_fixture(1) == 0, "stale census fixture (live owner)", strerror(errno));
    t0 = test_mono_ns();
    rc = kstats_quiet_until(-1, &key, &v, 1, 1, t0 + 200ULL * 1000000ULL);
    check(rc == -1 && test_mono_ns() - t0 >= 150ULL * 1000000ULL,
          "a census page with a live owner still waits", "returned early or succeeded");
    (void) soak_census_fixture(0);

    /* A dead owner: the page is dropped and the read returns at once. */
    if (posix_spawn(&pid, "/bin/syscall_testing", NULL, NULL, argv, test_initial_envp) != EOK ||
        test_waitpid(pid, &st) != pid || !WIFEXITED(st) || WEXITSTATUS(st) != 0) {
        test_fail("stale census fixture (dead owner)", "helper failed");
        return;
    }
    soak_census_reset();
    t0 = test_mono_ns();
    rc = kstats_quiet(-1, &key, &v, 1);
    check(rc == 0 && test_mono_ns() - t0 < 100ULL * 1000000ULL,
          "a census page with a dead owner reads at once", "slow or failed");
    check(soak_census_seq() == NULL && shm_open("/soak-ctl", O_RDWR, 0) < 0,
          "a stale census page is unlinked", "page still present");
    soak_census_reset();
}

void test_notifications(void)
{
    struct sched_param before;
    struct sched_param sp;
    int restore_sched = 0;
    int check_boost = 0;
    int boosted = 0;
    int before_policy;
    int receive_ok;
    int chid;
    int coid;

    memset(&before, 0, sizeof before);
    before_policy = __sched_get(0, 0, &before);
    if (before_policy != -1) {
        sp = before;
        sp.sched_priority = 4;
        if (__sched_set(0, 0, SCHED_FIFO, &sp) == EOK) {
            restore_sched = 1;
            check_boost = 1;
        }
    }
    if (!check_boost)
        test_fail("notification receiver priority boost setup", strerror(errno));

    chid = channel_create(0);
    if (chid == -1) {
        test_fail("notification channel_create", strerror(errno));
        if (restore_sched)
            check(__sched_set(0, 0, before_policy, &before) == EOK,
                  "notification scheduling restore", "could not restore policy");
        return;
    }
    coid = connect_attach(0, getpid(), chid, RTMUX_SIDE_CHANNEL, 0);
    if (coid == -1) {
        test_fail("notification connect_attach", strerror(errno));
        (void) channel_destroy(chid);
        if (restore_sched)
            check(__sched_set(0, 0, before_policy, &before) == EOK,
                  "notification scheduling restore", "could not restore policy");
        return;
    }

    /* A send is held to the sender's priority: send at the highest priority
     * queued, then receive below it.
     */
    if (check_boost) {
        sp.sched_priority = 12;
        check_boost = __sched_set(0, 0, SCHED_FIFO, &sp) == EOK;
    }
    check(msg_send_notification(coid, 5, 10, 100) == EOK &&
              msg_send_notification(coid, 5, 10, 100) == EOK &&
              msg_send_notification(coid, 12, 20, 200) == EOK &&
              msg_send_notification(coid, 7 | RTMUX_NOTIFICATION_REPLACE, 30,
                                    300) == EOK &&
              msg_send_notification(coid, 7 | RTMUX_NOTIFICATION_REPLACE, 30,
                                    301) == EOK,
          "notification send queue setup",
          "expected all queued notification sends to succeed");
    if (check_boost) {
        sp.sched_priority = 4;
        check_boost = __sched_set(0, 0, SCHED_FIFO, &sp) == EOK;
    }

    receive_ok = recv_notification(chid, 20, 200,
                                   "notification priority delivery order") == 0;
    if (receive_ok && check_boost && __sched_get(0, 0, &sp) != -1) {
        boosted = sp.sched_curpriority >= 12;
    }
    if (check_boost && receive_ok)
        check(boosted, "notification receiver priority boost",
              "expected receive to boost current priority to notification");

    (void) recv_notification(chid, 30, 301, "notification replace value");
    (void) recv_notification(chid, 10, 100, "notification coalesced first");
    (void) recv_notification(chid, 10, 100, "notification coalesced second");

    if (restore_sched)
        check(__sched_set(0, 0, before_policy, &before) == EOK,
              "notification scheduling restore", "could not restore policy");
    (void) __connect_detach((uint64_t) coid);
    (void) channel_destroy(chid);
    test_kstats_stale_census();

    test_notification_if_unique();
    test_connection_send_revoke();
    test_notification_with_queued_sender();
    test_notification_priority_zero();
    test_notification_priority_clamp();
    test_notification_foreign_cap();
    test_notification_foreign_code();
    test_sigevent_foreign_code();
    test_notification_global_channel();
    test_client_info_after_disconnect();
    test_exec_drops_queued_unblock();
    test_disconnect_notice_prio("disconnect notice carries the spawner's priority",
                                "--client-info-child");
    test_disconnect_notice_prio("disconnect notice after a thread exits on a loan",
                                "--client-loan-child");
    test_disconnect_notice_prio("disconnect notice after refused thread destroy priorities",
                                "--client-destroy-child");
    test_nfds_race();
    test_pending_loan_moves_with_channel();
    if (disconnect_under_alloc_failure() == TC_EXIT_SKIP)
        test_skip("disconnect_under_alloc_failure", "fault injection unavailable");
}

/* A persistent "inject serve" helper: inject commands for a test that holds a
 * hart, while no process may be spawned or reaped. On failure k holds no pipe
 * and no helper.
 */
int inject_serve_start(struct inject_serve *k)
{
    return inject_serve_start_on(k, 0);
}

int inject_serve_start_on(struct inject_serve *k, unsigned runmask)
{
    int in[2], out[2];
    posix_spawn_file_actions_t fa;
    char *argv[] = {"inject", "serve", NULL};
    int rc;

    k->pid = -1;
    k->to = k->from = -1;
    if (pipe(in))
        return -2;
    if (pipe(out)) {
        close(in[0]);
        close(in[1]);
        return -2;
    }
    (void) fcntl(in[1], F_SETFD, FD_CLOEXEC);
    (void) fcntl(out[0], F_SETFD, FD_CLOEXEC);
    rc = posix_spawn_file_actions_init(&fa);
    if (!rc) {
        rc = posix_spawn_file_actions_adddup2(&fa, in[0], 0);
        if (!rc)
            rc = posix_spawn_file_actions_adddup2(&fa, out[1], 1);
        if (!rc && !runmask)
            rc = posix_spawn(&k->pid, "/bin/inject", &fa, NULL, argv, NULL);
        posix_spawn_file_actions_destroy(&fa);
    }
    if (!rc && runmask) {
        /* posix_spawn has no attribute for a run mask. */
        struct inheritance inherit = {.flags = SPAWN_EXPLICIT_CPU,
                                      .runmask = runmask};
        int fd_map[] = {in[0], out[1], STDERR_FILENO};

        k->pid = rtmux_spawn("/bin/inject", 3, fd_map, &inherit, argv, NULL);
        rc = k->pid == -1 ? errno : 0;
    }
    close(in[0]);
    close(out[1]);
    if (rc) {
        close(in[1]);
        close(out[0]);
        k->pid = -1;
        return rc;
    }
    k->to = in[1];
    k->from = out[0];
    return 0;
}

/* Send one line to the helper. */
void inject_serve_send(struct inject_serve *k, const char *line)
{
    (void) write(k->to, line, strlen(line));
}

/* Read one reply line from the helper into buf. */
bool inject_serve_line(struct inject_serve *k, char *buf, size_t n)
{
    size_t i = 0;
    char c;

    while (i + 1 < n && read(k->from, &c, 1) == 1) {
        if (c == '\n') {
            buf[i] = '\0';
            return true;
        }
        buf[i++] = c;
    }
    buf[i] = '\0';
    return false;
}

/* Run one inject command line in the helper; its exit status. */
int inject_serve_cmd(struct inject_serve *k, const char *fmt, ...)
{
    char line[160];
    va_list ap;

    va_start(ap, fmt);
    vsnprintf(line, sizeof line - 1, fmt, ap);
    va_end(ap);
    strcat(line, "\n");
    inject_serve_send(k, line);
    /* A command may print lines of its own before its status. */
    while (inject_serve_line(k, line, sizeof line)) {
        char *end;
        long status = strtol(line, &end, 10);

        if (end != line && !*end)
            return (int) status;
    }
    return -1;
}

/* Run cmd, a statistics command that prints key=N and then its status, in the
 * helper; N, or -1 if it could not be read.
 */
int inject_serve_stat(struct inject_serve *k, const char *cmd, const char *key)
{
    char line[64];
    size_t len = strlen(key);
    int n = -1;

    snprintf(line, sizeof line, "%s\n", cmd);
    inject_serve_send(k, line);
    /* A failed read prints only the status line: do not wait for another. */
    if (inject_serve_line(k, line, sizeof line) && !strncmp(line, key, len)) {
        n = atoi(line + len);
        (void) inject_serve_line(k, line, sizeof line); /* the status line */
    }
    return n;
}

/* Release site's hold in the helper, and wait up to ms for it to report that
 * its last hold ended on that release (site-ended): whether it did.
 */
bool inject_serve_release_ended(struct inject_serve *k,
                                const char *site,
                                unsigned ms)
{
    uint64_t until;

    if (inject_serve_cmd(k, "site-release %s", site) != 0)
        return false;
    until = test_mono_ns() + (uint64_t) ms * 1000000ULL;
    while (inject_serve_cmd(k, "site-ended %s", site) != 0) {
        if (test_mono_ns() >= until)
            return false;
        (void) sched_yield();
    }
    return true;
}

void inject_serve_stop(struct inject_serve *k)
{
    close(k->to);
    close(k->from);
    if (k->pid > 0)
        (void) waitpid(k->pid, NULL, 0);
}
