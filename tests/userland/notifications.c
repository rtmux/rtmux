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
#include <stdalign.h>
#include <unistd.h>
#include <sys/mman.h>
#include <sys/procfs.h>
#include <sys/procmsg.h>
#include <sys/rtmux-core.h>

#include "test.h"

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
#define DISC_PID_NONE "2147483647"

static int disc_fd = -1;

/* The gauges a round must return to. */
static const char *const disc_keys[] = {
    "soul.connect.used",
    "soul.notification.reserved",
    "soul.notification.used",
};
#define DISC_KEYS (sizeof disc_keys / sizeof disc_keys[0])

/* Run /bin/inject to completion with up to four arguments (NULL ends the
 * list): its exit status, or -1 if it did not run.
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
    if (waited != pid || !WIFEXITED(st))
        return -1;
    return WEXITSTATUS(st);
}

int inject_run(const char *a1, const char *a2, const char *a3)
{
    return inject_run4(a1, a2, a3, NULL);
}

/* Wait, for three seconds at most, until thread tid of this process is blocked
 * in state: the way to know which side of an exchange is already waiting.
 */
int test_thread_blocked(pthread_t tid, int state)
{
    char path[32];
    int found = 0, fd;

    snprintf(path, sizeof path, "/proc/%d", (int) getpid());
    fd = open(path, O_RDONLY);
    if (fd < 0)
        return 0;
    for (int i = 0; i < 300 && !found; i++) {
        procfs_status st = {.tid = tid};

        if (devctl(fd, DEVCTL_PROC_TIDSTATUS, &st, sizeof st, NULL) != EOK ||
            st.tid != tid)
            break;
        found = st.state == state;
        if (!found)
            sleep_ms(10);
    }
    close(fd);
    return found;
}

/* A channel of this process and a side-channel connection to it. Returns
 * nonzero when both exist.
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
int test_window_arm(unsigned where, unsigned ms)
{
    struct _proc_jobctl msg;

    memset(&msg, 0, sizeof msg);
    msg.type = _PROC_JOBCTL;
    msg.subtype = _PROC_JOBCTL_DEBUG;
    msg.arg = (int32_t) where;
    msg.arg2 = (int32_t) ms;
    return msg_sendnc(ROOTTASK_COID, &msg, sizeof msg, 0, 0) == 0;
}

/* Wait, for ms milliseconds at most, until *flag is at least want. Returns
 * nonzero when it is.
 */
int test_wait_flag(atomic_int *flag, int want, int ms)
{
    for (int i = 0; i < ms && atomic_load(flag) < want; i++)
        sleep_ms(1);
    return atomic_load(flag) >= want;
}

/* A caught signal interrupts a blocking reap without consuming the child, so
 * the wait is retried until it returns pid or another error.
 */
pid_t test_waitpid(pid_t pid, int *status)
{
    pid_t got;

    do
        got = waitpid(pid, status, 0);
    while (got == -1 && errno == EINTR);
    return got;
}

/* Arm a timeout for the calling thread's next receive. */
void test_receive_within(uint64_t ns)
{
    (void) __timer_timeout(CLOCK_MONOTONIC, RTMUX_TIMEOUT_RECEIVE, NULL, &ns,
                           NULL);
}

uint64_t test_mono_ns(void)
{
    struct timespec ts;

    (void) clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t) ts.tv_sec * 1000000000ULL + (uint64_t) ts.tv_nsec;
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
    ssize_t n, total = 0;

    if (lseek(fd, 0, SEEK_SET) != 0)
        return -1;
    while (total < (ssize_t) cap - 1 && (n = read(fd, buf + total, cap - 1 - (size_t) total)) > 0)
        total += n;
    buf[total < 0 ? 0 : total] = '\0';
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
 * /sys/kstats could not be read or a key is missing.
 */
static int kstats_sample(int fd, const char *const *keys, long *out, int n)
{
    char buf[8192];
    int len, own = fd < 0, bad = 0;

    if (own)
        fd = open("/sys/kstats", O_RDONLY | O_CLOEXEC);
    len = fd >= 0 ? kstats_read(fd, buf, sizeof buf) : -1;
    if (own && fd >= 0)
        (void) close(fd);
    for (int i = 0; i < n; i++)
        bad |= (out[i] = len > 0 ? kstats_get(buf, keys[i]) : -1) < 0;
    return bad ? -1 : 0;
}

int kstats_quiet(int fd, const char *const *keys, long *out, int n)
{
    const _Atomic uint64_t *seq = soak_census_seq();
    uint64_t give_up = test_mono_ns() + (uint64_t) KSTATS_QUIET_GIVEUP_MS * 1000000ULL, s0;

    if (!seq)
        return kstats_sample(fd, keys, out, n);
    for (;;) {
        s0 = atomic_load(seq);
        if (!(s0 & 1)) {
            if (kstats_sample(fd, keys, out, n) != 0)
                return -1;
            if (atomic_load(seq) == s0)
                return 0;
        }
        if (test_mono_ns() >= give_up)
            return -1;
        sleep_ms(KSTATS_POLL_MS);
    }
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

/* Keep the observer alive through the injected window: reaping it can wait
 * for an RCU grace period on the stalled hart. */
int stall_watch_start(struct stall_watch *watch, const char *site)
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
            char *argv[] = {"inject", "site-watch", (char *) site, NULL};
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
    int got = 0, back;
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
    back = kstats_wait(disc_fd, "soul.connect.used", conn0, 0, &conn1) == 0;
    back &= kstats_wait(disc_fd, "soul.notification.reserved", res0, 0, &res1) == 0;
    back &= kstats_wait(disc_fd, "soul.notification.used", nused0, 0, &nused1) == 0;
    if (got != DISC_CONNS || !back) {
        snprintf(detail, dsz,
                 "received %d, connect.used %+ld reserved %+ld notification.used %+ld",
                 got, conn1 - conn0, res1 - res0, nused1 - nused0);
        return "gauges did not return to baseline";
    }
    return NULL;
}

/* Returns 0 when it ran (the verdict goes through check), or TC_EXIT_SKIP when
 * fault injection is not available.
 */
int disconnect_under_alloc_failure(void)
{
    char pidarg[16], detail[160] = "";
    const char *why = NULL;
    long base[DISC_KEYS];
    int chid, round;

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
    if (kstats_quiet(disc_fd, disc_keys, base, (int) DISC_KEYS) != 0) {
        test_fail("disconnect_under_alloc_failure baseline", "/sys/kstats unreadable");
        (void) channel_destroy(chid);
        (void) close(disc_fd);
        return 0;
    }
    for (round = 0; round < DISC_ROUNDS && !why; round++)
        why = disc_round(chid, pidarg, base, detail, sizeof detail);
    if (why) {
        char msg[256];

        snprintf(msg, sizeof msg, "round %d: %s (%s)", round - 1, why, detail);
        test_fail("disconnect_under_alloc_failure", msg);
    } else {
        test_ok("disconnect_under_alloc_failure no notice lost in 100 rounds");
    }

    /* Leave no failure armed against this process. */
    (void) inject_run("fail-alloc", "notification", DISC_PID_NONE);
    (void) channel_destroy(chid);
    (void) close(disc_fd);
    return 0;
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

    check(msg_send_notification(coid, 5, 10, 100) == EOK &&
              msg_send_notification(coid, 5, 10, 100) == EOK &&
              msg_send_notification(coid, 12, 20, 200) == EOK &&
              msg_send_notification(coid, 7 | RTMUX_NOTIFICATION_REPLACE, 30,
                                    300) == EOK &&
              msg_send_notification(coid, 7 | RTMUX_NOTIFICATION_REPLACE, 30,
                                    301) == EOK,
          "notification send queue setup",
          "expected all queued notification sends to succeed");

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

    test_connection_send_revoke();
    test_notification_with_queued_sender();
    if (disconnect_under_alloc_failure() == TC_EXIT_SKIP)
        test_skip("disconnect_under_alloc_failure", "fault injection unavailable");
}

/* A persistent "inject serve" helper: inject commands for a test that holds a
 * hart, while no process may be spawned or reaped. On failure k holds no pipe
 * and no helper.
 */
int inject_serve_start(struct inject_serve *k)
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
        if (!rc)
            rc = posix_spawn(&k->pid, "/bin/inject", &fa, NULL, argv, NULL);
        posix_spawn_file_actions_destroy(&fa);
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
    return inject_serve_line(k, line, sizeof line) ? atoi(line) : -1;
}

void inject_serve_stop(struct inject_serve *k)
{
    close(k->to);
    close(k->from);
    if (k->pid > 0)
        (void) waitpid(k->pid, NULL, 0);
}
