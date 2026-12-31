/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * timers.c — __timer_create / __timer_destroy conformance tests.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <devctl.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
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
#include <sys/mman.h>
#include <sys/procfs.h>
#include <sys/resource.h>
#include <sys/rtmux-core.h>
#include <sys/siginfo.h>
#include <sys/states.h>
#include <sys/syspage.h>
#include <sys/wait.h>

#include "test.h"

/* Helper: build a SIGEV_NOTIFICATION event using the process's system channel.
 * The (void *)(uintptr_t) dance avoids a -Wint-to-pointer-cast warning from the
 * SIGEV_NOTIFICATION_INIT macro's sival_ptr assignment.
 */
static void make_notification_event(struct sigevent *ev,
                                    int code,
                                    uintptr_t value)
{
    SIGEV_NOTIFICATION_INIT(ev, ROOTTASK_COID, 10, code, (void *) value);
}

/* Wrapper: __timer_create returns int, __timer_destroy takes timer_t. This
 * avoids -Wsign-conversion on every call site.
 */
static int destroy_timer(int tid)
{
    return __timer_destroy((timer_t) tid);
}

static int delete_timer(timer_t tid)
{
    return timer_delete(tid);
}

static void test_posix_timer_create_delete(void)
{
    struct sigevent ev;
    timer_t tid = 0;
    int rc;
    char detail[96];

    make_notification_event(&ev, 40, 0);
    errno = 0;
    rc = timer_create(CLOCK_REALTIME, &ev, &tid);
    snprintf(detail, sizeof detail, "rc=%d tid=%llu errno=%d", rc,
             (unsigned long long) tid, errno);
    check(rc == 0, "timer_create(CLOCK_REALTIME) succeeds", detail);

    if (rc == 0) {
        rc = delete_timer(tid);
        snprintf(detail, sizeof detail, "rc=%d errno=%d", rc, errno);
        check(rc == 0, "timer_delete(valid timer)", detail);
    }
}

static void test_posix_timer_create_invalid_args(void)
{
    struct sigevent ev;
    timer_t tid;
    int rc;
    char detail[96];

    make_notification_event(&ev, 41, 0);
    errno = 0;
    rc = timer_create(CLOCK_REALTIME, &ev, NULL);
    snprintf(detail, sizeof detail, "rc=%d errno=%d", rc, errno);
    check(rc == -1 && errno == EINVAL, "timer_create(NULL timerid)", detail);

    errno = 0;
    rc = timer_create(CLOCK_REALTIME, NULL, &tid);
    snprintf(detail, sizeof detail, "rc=%d errno=%d", rc, errno);
    check(rc == -1 && errno == EINVAL, "timer_create(NULL event)", detail);
}

static void test_posix_timer_settime_gettime(void)
{
    struct sigevent ev;
    struct itimerspec set = {
        .it_value = {.tv_sec = 1, .tv_nsec = 0},
        .it_interval = {.tv_sec = 0, .tv_nsec = 1000000},
    };
    struct itimerspec got;
    timer_t tid;
    int rc;
    char detail[128];

    make_notification_event(&ev, 42, 0);
    if (timer_create(CLOCK_REALTIME, &ev, &tid) != 0) {
        test_fail("timer_settime/gettime setup", strerror(errno));
        return;
    }

    errno = 0;
    rc = timer_settime(tid, 0, &set, NULL);
    snprintf(detail, sizeof detail, "rc=%d errno=%d", rc, errno);
    check(rc == 0, "timer_settime(relative)", detail);

    errno = 0;
    rc = timer_gettime(tid, &got);
    snprintf(detail, sizeof detail,
             "rc=%d errno=%d value=%lld.%09lld interval=%lld.%09lld", rc, errno,
             (long long) got.it_value.tv_sec, (long long) got.it_value.tv_nsec,
             (long long) got.it_interval.tv_sec,
             (long long) got.it_interval.tv_nsec);
    check(rc == 0, "timer_gettime(active timer)", detail);
    check(got.it_interval.tv_sec == 0 && got.it_interval.tv_nsec == 1000000,
          "timer_gettime reports interval", detail);

    delete_timer(tid);
}

static void test_posix_timer_settime_invalid(void)
{
    struct sigevent ev;
    struct itimerspec bad = {
        .it_value = {.tv_sec = 0, .tv_nsec = 1000000000},
        .it_interval = {.tv_sec = 0, .tv_nsec = 0},
    };
    timer_t tid;
    int rc;
    char detail[96];

    make_notification_event(&ev, 43, 0);
    if (timer_create(CLOCK_REALTIME, &ev, &tid) != 0) {
        test_fail("timer_settime invalid setup", strerror(errno));
        return;
    }

    errno = 0;
    rc = timer_settime(tid, 0, NULL, NULL);
    snprintf(detail, sizeof detail, "rc=%d errno=%d", rc, errno);
    check(rc == -1 && errno == EINVAL, "timer_settime(NULL value)", detail);

    errno = 0;
    rc = timer_settime(tid, 0, &bad, NULL);
    snprintf(detail, sizeof detail, "rc=%d errno=%d", rc, errno);
    check(rc == -1 && errno == EINVAL, "timer_settime(invalid nsec)", detail);

    errno = 0;
    bad.it_value.tv_nsec = 0;
    rc = timer_settime(tid, 1, &bad, NULL);
    snprintf(detail, sizeof detail, "rc=%d errno=%d", rc, errno);
    check(rc == -1 && errno == EINVAL, "timer_settime(invalid flags)", detail);

    delete_timer(tid);
}

static void test_posix_timer_getoverrun(void)
{
    struct sigevent ev;
    timer_t tid;
    int overrun;
    char detail[96];

    make_notification_event(&ev, 44, 0);
    if (timer_create(CLOCK_REALTIME, &ev, &tid) != 0) {
        test_fail("timer_getoverrun setup", strerror(errno));
        return;
    }

    errno = 0;
    overrun = timer_getoverrun(tid);
    snprintf(detail, sizeof detail, "overrun=%d errno=%d", overrun, errno);
    check(overrun == 0, "timer_getoverrun(new timer)", detail);

    delete_timer(tid);
}

static void test_posix_clock_edges(void)
{
    struct timespec zero = {.tv_sec = 0, .tv_nsec = 0};
    struct timespec ts, rem;
    clockid_t clock_id;
    int rc;
    char detail[96];

    errno = 0;
    rc = clock_getres(CLOCK_REALTIME, &ts);
    snprintf(detail, sizeof detail, "rc=%d errno=%d res=%lld.%09lld", rc, errno,
             (long long) ts.tv_sec, (long long) ts.tv_nsec);
    check(rc == 0, "clock_getres(CLOCK_REALTIME)", detail);

    errno = 0;
    rc = clock_getres(CLOCK_MONOTONIC, NULL);
    snprintf(detail, sizeof detail, "rc=%d errno=%d", rc, errno);
    check(rc == 0, "clock_getres(CLOCK_MONOTONIC, NULL)", detail);

    errno = 0;
    rc = clock_getres((clockid_t) -1, &ts);
    snprintf(detail, sizeof detail, "rc=%d errno=%d", rc, errno);
    check(rc == -1 && errno == EINVAL, "clock_getres(invalid clock)", detail);

    /* CPU-time clocks have a resolution too: the two fixed IDs, the ID
     * pthread_getcpuclockid makes, and not an ID naming a thread that does not
     * exist. It is at most one tick, the resolution of CLOCK_MONOTONIC.
     */
    {
        static const clockid_t fixed[] = {CLOCK_THREAD_CPUTIME_ID,
                                          CLOCK_PROCESS_CPUTIME_ID};
        struct timespec tick = {0, 0}, cpu = {-1, -1};
        clockid_t self = 0;
        int ok = clock_getres(CLOCK_MONOTONIC, &tick) == 0;

        for (size_t i = 0; i < sizeof fixed / sizeof fixed[0]; i++) {
            cpu = (struct timespec) {-1, -1};
            errno = 0;
            rc = clock_getres(fixed[i], &cpu);
            ok = ok && rc == 0 && cpu.tv_sec == 0 && cpu.tv_nsec > 0 &&
                 cpu.tv_nsec <= tick.tv_nsec &&
                 clock_getres(fixed[i], NULL) == 0;
        }
        snprintf(detail, sizeof detail, "rc=%d errno=%d res=%lld.%09lld", rc,
                 errno, (long long) cpu.tv_sec, (long long) cpu.tv_nsec);
        check(ok, "clock_getres(CPU-time clocks)", detail);

        cpu = (struct timespec) {-1, -1};
        errno = 0;
        rc = pthread_getcpuclockid(pthread_self(), &self);
        if (rc == 0)
            rc = clock_getres(self, &cpu);
        snprintf(detail, sizeof detail, "rc=%d errno=%d res=%lld.%09lld", rc,
                 errno, (long long) cpu.tv_sec, (long long) cpu.tv_nsec);
        check(rc == 0 && cpu.tv_sec == 0 && cpu.tv_nsec > 0 &&
                  cpu.tv_nsec <= tick.tv_nsec,
              "clock_getres(pthread_getcpuclockid clock)", detail);

        /* The same ID with a thread number no thread of this process has. */
        errno = 0;
        rc = clock_getres(self | 0xffffU, &cpu) == -1 ? errno : 0;
        snprintf(detail, sizeof detail, "id=%llx rc=%d",
                 (unsigned long long) (self | 0xffffU), rc);
        check(rc == EINVAL, "clock_getres(CPU clock of no thread)", detail);
    }

    ts.tv_sec = 0;
    ts.tv_nsec = 1000000000L;
    errno = 0;
    rc = clock_settime(CLOCK_REALTIME, &ts);
    snprintf(detail, sizeof detail, "rc=%d errno=%d", rc, errno);
    check(rc == -1 && errno == EINVAL, "clock_settime(invalid nsec)", detail);

    rc = clock_getcpuclockid(getpid(), &clock_id);
    snprintf(detail, sizeof detail, "rc=%d clock=%d", rc, (int) clock_id);
    check(rc == 0, "clock_getcpuclockid(getpid)", detail);

    rc = clock_getcpuclockid(getpid(), NULL);
    snprintf(detail, sizeof detail, "rc=%d", rc);
    check(rc == EINVAL, "clock_getcpuclockid(NULL)", detail);

    rc = pthread_getcpuclockid(pthread_self(), &clock_id);
    snprintf(detail, sizeof detail, "rc=%d clock=%d", rc, (int) clock_id);
    check(rc == 0, "pthread_getcpuclockid(self)", detail);

    rc = pthread_getcpuclockid(pthread_self(), NULL);
    snprintf(detail, sizeof detail, "rc=%d", rc);
    check(rc == EINVAL, "pthread_getcpuclockid(NULL)", detail);

    errno = 0x5a;
    rc = clock_nanosleep(CLOCK_MONOTONIC, 0, &zero, NULL);
    snprintf(detail, sizeof detail, "rc=%d errno=%d", rc, errno);
    check(rc == 0 && errno == 0x5a, "clock_nanosleep(relative zero)", detail);

    rc = clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &zero, NULL);
    snprintf(detail, sizeof detail, "rc=%d", rc);
    check(rc == 0, "clock_nanosleep(absolute zero)", detail);

    rc = clock_nanosleep(CLOCK_MONOTONIC, 1, &zero, NULL);
    snprintf(detail, sizeof detail, "rc=%d", rc);
    check(rc == EINVAL, "clock_nanosleep(invalid flags)", detail);

    rc = clock_nanosleep(CLOCK_MONOTONIC, 0, NULL, NULL);
    snprintf(detail, sizeof detail, "rc=%d", rc);
    check(rc == EINVAL, "clock_nanosleep(NULL rqtp)", detail);

    zero.tv_nsec = 1000000000L;
    rc = clock_nanosleep(CLOCK_MONOTONIC, 0, &zero, NULL);
    snprintf(detail, sizeof detail, "rc=%d", rc);
    check(rc == EINVAL, "clock_nanosleep(invalid nsec)", detail);

    zero.tv_sec = -1;
    zero.tv_nsec = 0;
    rc = clock_nanosleep(CLOCK_MONOTONIC, 0, &zero, NULL);
    snprintf(detail, sizeof detail, "rc=%d", rc);
    check(rc == EINVAL, "clock_nanosleep(negative sec)", detail);

    errno = 0;
    rc = nanosleep(&zero, NULL);
    snprintf(detail, sizeof detail, "rc=%d errno=%d", rc, errno);
    check(rc == -1 && errno == EINVAL, "nanosleep(negative sec)", detail);

    zero = (struct timespec){.tv_sec = 1};
    rem = (struct timespec){.tv_sec = 77, .tv_nsec = 77};
    rc = clock_nanosleep(99, 0, &zero, &rem);
    snprintf(detail, sizeof detail, "rc=%d", rc);
    check(rc == EINVAL && rem.tv_sec == 77 && rem.tv_nsec == 77,
          "clock_nanosleep on an unknown clock is EINVAL, rmtp unchanged",
          detail);
}

/* __timer_create — success cases */

static void test_timer_create_realtime(void)
{
    struct sigevent ev;
    int tid;

    make_notification_event(&ev, 42, 0);
    errno = 0;
    tid = __timer_create(CLOCK_REALTIME, &ev);
    check(tid >= 0, "__timer_create(CLOCK_REALTIME, notification)",
          "expected valid timer ID");

    if (tid >= 0) {
        /* Verify we can destroy it */
        int rc = destroy_timer(tid);
        check(rc == 0, "__timer_destroy after CLOCK_REALTIME create",
              "expected 0");
    }
}

static void test_timer_create_monotonic(void)
{
    struct sigevent ev;
    int tid;

    make_notification_event(&ev, 43, 0);
    errno = 0;
    tid = __timer_create(CLOCK_MONOTONIC, &ev);
    check(tid >= 0, "__timer_create(CLOCK_MONOTONIC, notification)",
          "expected valid timer ID");

    if (tid >= 0)
        destroy_timer(tid);
}

static void test_timer_create_softtime(void)
{
    struct sigevent ev;
    int tid;

    make_notification_event(&ev, 44, 0);
    errno = 0;
    tid = __timer_create(CLOCK_SOFTTIME, &ev);
    check(tid >= 0, "__timer_create(CLOCK_SOFTTIME, notification)",
          "expected valid timer ID (equiv to CLOCK_REALTIME)");

    if (tid >= 0)
        destroy_timer(tid);
}

static void test_timer_create_unique_ids(void)
{
    struct sigevent ev;
    int t1, t2, t3;

    make_notification_event(&ev, 45, 0);
    t1 = __timer_create(CLOCK_REALTIME, &ev);
    t2 = __timer_create(CLOCK_REALTIME, &ev);
    t3 = __timer_create(CLOCK_REALTIME, &ev);

    check(t1 >= 0 && t2 >= 0 && t3 >= 0, "__timer_create x3 all succeed",
          "expected three valid timer IDs");

    check(t1 != t2 && t2 != t3 && t1 != t3, "__timer_create returns unique IDs",
          "timer IDs must be distinct");

    if (t1 >= 0)
        destroy_timer(t1);
    if (t2 >= 0)
        destroy_timer(t2);
    if (t3 >= 0)
        destroy_timer(t3);
}

/* __timer_create — error cases */

static void test_timer_create_invalid_clock(void)
{
    struct sigevent ev;
    int tid;
    char detail[128];

    make_notification_event(&ev, 50, 0);
    errno = 0;
    tid = __timer_create(999, &ev);
    snprintf(detail, sizeof detail, "tid=%d errno=%d (%s)", tid, errno,
             strerror(errno));
    check(tid == -1 && errno == EINVAL, "__timer_create(999) -> EINVAL",
          detail);
}

static void test_timer_create_negative_clock(void)
{
    struct sigevent ev;
    int tid;
    char detail[128];

    make_notification_event(&ev, 51, 0);
    errno = 0;
    tid = __timer_create((clockid_t) -1, &ev);
    snprintf(detail, sizeof detail, "tid=%d errno=%d (%s)", tid, errno,
             strerror(errno));
    check(tid == -1 && errno == EINVAL, "__timer_create(-1) -> EINVAL", detail);
}

static void test_timer_create_null_event(void)
{
    int tid;
    char detail[128];

    errno = 0;
    tid = __timer_create(CLOCK_REALTIME, NULL);
    snprintf(detail, sizeof detail, "tid=%d errno=%d (%s)", tid, errno,
             strerror(errno));
    check(tid == -1 && errno == EINVAL, "__timer_create(NULL event) -> EINVAL",
          detail);
}

static void test_timer_create_unknown_notify_bits(void)
{
    _Static_assert((SIGEV_TYPE_MASK | SIGEV_FLAG_CRITICAL) == 0x1ff,
                   "update the timer notify-bit test");
    char detail[96] = "";
    long timer_before = kstats_value("soul.timer.used");
    int bad = 0;

    for (unsigned bit = 0; bit < 32; bit++) {
        unsigned flag = 1u << bit;
        struct sigevent ev = {0};
        int tid;

        if (flag & (SIGEV_TYPE_MASK | SIGEV_FLAG_CRITICAL))
            continue;
        make_notification_event(&ev, 51, 0);
        ev.sigev_notify = (int) ((unsigned) ev.sigev_notify | flag);
        errno = 0;
        tid = __timer_create(CLOCK_REALTIME, &ev);
        if (tid != -1 || errno != EINVAL) {
            if (bad++ == 0)
                snprintf(detail, sizeof detail, "bit %u: tid=%d errno=%d", bit,
                         tid, errno);
        }
        if (tid != -1)
            (void) destroy_timer(tid);
    }
    for (unsigned kind = 0; kind <= SIGEV_TYPE_MASK; kind++) {
        struct sigevent ev = {0};
        int tid;

        if (kind == SIGEV_NONE || kind == SIGEV_SIGNAL ||
            kind == SIGEV_SIGNAL_THREAD || kind == SIGEV_NOTIFICATION ||
            kind == SIGEV_UNBLOCK || kind == SIGEV_INTR || kind == SIGEV_THREAD)
            continue;
        ev.sigev_notify = (int) kind;
        errno = 0;
        tid = __timer_create(CLOCK_REALTIME, &ev);
        if (tid != -1 || errno != EINVAL) {
            if (bad++ == 0)
                snprintf(detail, sizeof detail, "type %u: tid=%d errno=%d", kind,
                         tid, errno);
        }
        if (tid != -1)
            (void) destroy_timer(tid);
    }
    check(bad == 0, "timer create rejects undefined event notify bits", detail);
    long timer_after = kstats_value("soul.timer.used");
    snprintf(detail, sizeof detail, "timer pool %ld -> %ld", timer_before,
             timer_after);
    check(timer_before >= 0 && timer_after == timer_before,
          "invalid timer events leave timer count unchanged", detail);

    struct sigevent ev = {0};
    make_notification_event(&ev, 51, 0);
    SIGEV_MAKE_CRITICAL(&ev);
    int tid = __timer_create(CLOCK_REALTIME, &ev);
    check(tid != -1, "timer create accepts critical event", strerror(errno));
    if (tid != -1)
        (void) destroy_timer(tid);
    ev.sigev_notify |= 0x200;
    errno = 0;
    tid = __timer_create(CLOCK_REALTIME, &ev);
    check(tid == -1 && errno == EINVAL,
          "timer create rejects undefined bit with critical flag",
          "expected EINVAL");
    if (tid != -1)
        (void) destroy_timer(tid);
    const int supported[] = {SIGEV_NONE, SIGEV_UNBLOCK};
    for (unsigned i = 0; i < sizeof supported / sizeof supported[0]; i++) {
        memset(&ev, 0, sizeof ev);
        ev.sigev_notify = supported[i];
        errno = 0;
        tid = __timer_create(CLOCK_REALTIME, &ev);
        snprintf(detail, sizeof detail, "type %d: tid=%d errno=%d",
                 supported[i], tid, errno);
        check(tid != -1, "timer create accepts supported event type", detail);
        if (tid != -1)
            (void) destroy_timer(tid);
    }
}

static void test_timer_create_signal_event_rejected(void)
{
    struct sigevent ev;
    int tid;
    char detail[128];

    /* SIGEV_SIGNAL — rejected because signals are removed */
    memset(&ev, 0, sizeof ev);
    ev.sigev_notify = SIGEV_SIGNAL;
    ev.sigev_signo = 14; /* SIGALRM */
    errno = 0;
    tid = __timer_create(CLOCK_REALTIME, &ev);
    snprintf(detail, sizeof detail, "tid=%d errno=%d (%s)", tid, errno,
             strerror(errno));
    check(tid == -1 && errno == EINVAL,
          "__timer_create(SIGEV_SIGNAL) -> EINVAL", detail);

    /* SIGEV_SIGNAL_THREAD — also rejected */
    memset(&ev, 0, sizeof ev);
    ev.sigev_notify = SIGEV_SIGNAL_THREAD;
    ev.sigev_signo = 14;
    errno = 0;
    tid = __timer_create(CLOCK_REALTIME, &ev);
    snprintf(detail, sizeof detail, "tid=%d errno=%d (%s)", tid, errno,
             strerror(errno));
    check(tid == -1 && errno == EINVAL,
          "__timer_create(SIGEV_SIGNAL_THREAD) -> EINVAL", detail);

    /* SIGEV_INTR — not an event kind the kernel delivers */
    memset(&ev, 0, sizeof ev);
    ev.sigev_notify = SIGEV_INTR;
    errno = 0;
    tid = __timer_create(CLOCK_REALTIME, &ev);
    snprintf(detail, sizeof detail, "tid=%d errno=%d (%s)", tid, errno,
             strerror(errno));
    check(tid == -1 && errno == EINVAL, "__timer_create(SIGEV_INTR) -> EINVAL",
          detail);
    if (tid != -1)
        (void) destroy_timer(tid);

    memset(&ev, 0, sizeof ev);
    ev.sigev_notify = SIGEV_THREAD;
    errno = 0;
    tid = __timer_create(CLOCK_REALTIME, &ev);
    check(tid == -1 && errno == EINVAL, "__timer_create(SIGEV_THREAD) -> EINVAL",
          "expected EINVAL");
    if (tid != -1)
        (void) destroy_timer(tid);
}

/* A timeout whose event timer expiry cannot deliver is refused, as timer
 * creation refuses it: armed, it would succeed and the event never arrive.
 */
static void test_timer_timeout_undeliverable_event(void)
{
    uint64_t ns = 10000000000ULL;
    char detail[96] = "";
    int bad = 0;

    (void) __timer_timeout(CLOCK_MONOTONIC, 0, NULL, NULL, NULL);
    for (int kind = 0; kind <= SIGEV_TYPE_MASK; kind++) {
        struct sigevent ev = {.sigev_notify = kind};
        int rc, err;

        if (kind == SIGEV_NONE || kind == SIGEV_NOTIFICATION ||
            kind == SIGEV_UNBLOCK)
            continue;
        errno = 0;
        rc = __timer_timeout(CLOCK_MONOTONIC, RTMUX_TIMEOUT_RECEIVE, &ev, &ns,
                             NULL);
        err = errno;
        if (rc != -1) /* armed: clear it before the next try */
            (void) __timer_timeout(CLOCK_MONOTONIC, 0, NULL, NULL, NULL);
        if ((rc != -1 || err != EINVAL) && bad++ == 0)
            snprintf(detail, sizeof detail, "type %d: rc=%d errno=%d", kind,
                     rc, err);
    }
    check(bad == 0, "timer timeout rejects event types expiry cannot deliver",
          detail);
}

/* A relative time of UINT64_MAX saturates in the kernel. Wrapped, now plus
 * UINT64_MAX is now minus one: a timer armed with it fires at once and a timed
 * receive times out at once. The settime leg expects no expiry within a
 * second, nor any afterwards once its timer is gone; the timeout leg arms the
 * RECEIVE timeout at UINT64_MAX and expects a 1 s timer notification, not
 * ETIMEDOUT, to end the wait. That leg has a timer and a code of its own, so
 * nothing the first leg queued can answer it, and a 10 s watchdog thread with a
 * third code ends the wait if the 1 s timer never fires.
 */
struct saturate_watchdog {
    int coid;
    atomic_bool stop;
};

/* Post code 46 on coid after 10 s unless told to stop first. A thread rather
 * than a second timer: the soak census counts timer objects (timer.unowned)
 * within one of their baseline, and the case already holds one.
 */
static void *saturate_watchdog_main(void *arg)
{
    struct saturate_watchdog *w = arg;

    for (int i = 0; i < 200 && !atomic_load(&w->stop); i++)
        sleep_ms(50);
    if (!atomic_load(&w->stop))
        (void) msg_send_notification(w->coid, 10, 46, 0);
    return NULL;
}

static void test_timer_relative_max_saturates(void)
{
    struct _itimer it = {.nsec = UINT64_MAX};
    struct _notification notice;
    struct sigevent ev;
    struct saturate_watchdog wd = {.coid = -1};
    pthread_t wd_thread;
    bool wd_running = false;
    uint64_t ns = 1000000000ULL;
    int chid, coid, tid, rc, err, stale;
    char detail[96];

    if (!test_chan_open(0, &chid, &coid)) {
        test_fail("relative UINT64_MAX timeout fixture", strerror(errno));
        return;
    }
    SIGEV_NOTIFICATION_INIT(&ev, coid, 10, 47, NULL);
    tid = __timer_create(CLOCK_MONOTONIC, &ev);
    if (tid == -1) {
        test_fail("relative UINT64_MAX timeout fixture", strerror(errno));
        goto out;
    }

    rc = __timer_settime((timer_t) tid, 0, &it, NULL);
    if (rc == 0) {
        /* Over 2^63 ns left: a signed difference would read it as expired. */
        struct _timer_info info;

        memset(&info, 0, sizeof info);
        err = __timer_info(0, (timer_t) tid, 0, &info) == -1 ? errno : 0;
        snprintf(detail, sizeof detail, "errno=%d left=%llu", err,
                 (unsigned long long) info.otime.nsec);
        check(err == 0 && info.otime.nsec > (1ULL << 63),
              "timer_gettime reports a deadline 2^63 ns away as armed", detail);
    }
    if (rc == 0 &&
        __timer_timeout(CLOCK_MONOTONIC, RTMUX_TIMEOUT_RECEIVE, NULL, &ns, NULL) != -1) {
        errno = 0;
        rc = msg_receive_notification(chid, &notice, sizeof notice, NULL);
        err = errno;
        snprintf(detail, sizeof detail, "rc=%d errno=%d", rc, err);
        check(rc == -1 && err == ETIMEDOUT,
              "timer_settime relative UINT64_MAX does not fire within 1 s", detail);
    } else {
        snprintf(detail, sizeof detail, "arm errno=%d", errno);
        test_fail("timer_settime relative UINT64_MAX does not fire within 1 s", detail);
    }

    /* Gone, the first timer can queue nothing more: what it queued late is
     * drained here, and is an expiry the saturated deadline should never have
     * reached. */
    (void) destroy_timer(tid);
    stale = test_drain_notifications(chid, 1000000ULL, NULL);
    snprintf(detail, sizeof detail, "%d notifications queued after the 1 s wait", stale);
    check(stale == 0, "timer_settime relative UINT64_MAX never fires", detail);

    SIGEV_NOTIFICATION_INIT(&ev, coid, 10, 49, NULL);
    tid = __timer_create(CLOCK_MONOTONIC, &ev);
    wd.coid = coid;
    if (tid == -1 ||
        pthread_create(&wd_thread, NULL, saturate_watchdog_main, &wd) != 0) {
        test_fail("relative UINT64_MAX timeout fixture", strerror(errno));
        goto out;
    }
    wd_running = true;
    it.nsec = 1000000000ULL;
    ns = UINT64_MAX;
    rc = __timer_settime((timer_t) tid, 0, &it, NULL);
    if (rc == 0 &&
        __timer_timeout(CLOCK_MONOTONIC, RTMUX_TIMEOUT_RECEIVE, NULL, &ns, NULL) != -1) {
        errno = 0;
        rc = msg_receive_notification(chid, &notice, sizeof notice, NULL);
        err = errno;
        snprintf(detail, sizeof detail, "rc=%d errno=%d code=%d%s", rc, err,
                 rc == 0 ? notice.code : -1,
                 rc == 0 && notice.code == 46 ? " (no 1 s expiry within 10 s)" : "");
        check(rc == 0 && notice.code == 49,
              "timer_timeout relative UINT64_MAX outlives a 1 s timer", detail);
    } else {
        snprintf(detail, sizeof detail, "arm errno=%d", errno);
        test_fail("timer_timeout relative UINT64_MAX outlives a 1 s timer", detail);
    }
out:
    if (wd_running) {
        atomic_store(&wd.stop, true);
        (void) pthread_join(wd_thread, NULL);
    }
    if (tid != -1)
        (void) destroy_timer(tid);
    (void) __connect_detach((uint64_t) coid);
    (void) channel_destroy(chid);
}

/* 18446744074 s is past what 64-bit nanoseconds hold, wrapping to 290448384 ns
 * after the epoch; a value kept rather than wrapped stays above FAR_KEPT_SEC.
 */
#define FAR_SEC ((time_t) 18446744074LL)
#define FAR_KEPT_SEC ((time_t) (1LL << 33))

/* A relative timer value, or an interval, past 64-bit nanoseconds is kept as
 * far as the clock goes, not wrapped to a fraction of a second.
 */
static void test_timer_far_value(void)
{
    static const char name[] = "timer_settime past 64-bit ns stays armed far ahead";
    struct sigevent ev = {.sigev_notify = SIGEV_NONE};
    struct itimerspec set = {.it_value = {.tv_sec = FAR_SEC},
                             .it_interval = {.tv_sec = FAR_SEC}};
    struct itimerspec got;
    char detail[96];
    timer_t tm;

    if (timer_create(CLOCK_MONOTONIC, &ev, &tm) != 0) {
        test_fail(name, strerror(errno));
        return;
    }
    if (timer_settime(tm, 0, &set, NULL) != 0 || timer_gettime(tm, &got) != 0) {
        test_fail(name, strerror(errno));
    } else {
        snprintf(detail, sizeof detail, "remaining %lld s, interval %lld s",
                 (long long) got.it_value.tv_sec,
                 (long long) got.it_interval.tv_sec);
        check(got.it_value.tv_sec > FAR_KEPT_SEC &&
                  got.it_interval.tv_sec > FAR_KEPT_SEC,
              name, detail);
    }
    (void) timer_delete(tm);
}

/* clock_settime refuses a time the clock cannot hold. A call that wrongly
 * succeeds is undone at once, to the saved time plus what the monotonic clock
 * says has passed, so the cases after it keep their clock.
 */
static void test_clock_settime_out_of_range(void)
{
    static const time_t secs[] = {-1, FAR_SEC, (time_t) INT64_MAX};
    char name[96], detail[64];
    struct timespec saved;
    uint64_t mono0 = test_mono_ns();

    if (clock_gettime(CLOCK_REALTIME, &saved) != 0) {
        test_fail("clock_settime out of range prerequisite", strerror(errno));
        return;
    }
    for (size_t i = 0; i < sizeof secs / sizeof secs[0]; i++) {
        struct timespec ts = {.tv_sec = secs[i]};
        int rc, err;

        errno = 0;
        rc = clock_settime(CLOCK_REALTIME, &ts);
        err = errno;
        if (rc == 0) {
            struct timespec back = saved;
            uint64_t ns = test_mono_ns() - mono0 + (uint64_t) saved.tv_nsec;

            back.tv_sec += (time_t) (ns / 1000000000ULL);
            back.tv_nsec = (long) (ns % 1000000000ULL);
            if (clock_settime(CLOCK_REALTIME, &back) != 0)
                test_fail("clock_settime out of range: restoring the clock",
                          strerror(errno));
        }
        snprintf(name, sizeof name, "clock_settime(tv_sec %lld) is EINVAL",
                 (long long) secs[i]);
        snprintf(detail, sizeof detail, "rc=%d errno=%d", rc, err);
        check(rc == -1 && err == EINVAL, name, detail);
    }
}

static volatile sig_atomic_t far_sleep_caught;

static void far_sleep_handler(int signo)
{
    (void) signo;
    far_sleep_caught++;
}

struct far_sleep {
    struct timespec rem;
    int rc;
    int err;
    atomic_int done;
};

static void *far_sleeper(void *arg)
{
    struct far_sleep *fs = arg;
    struct timespec ts = {.tv_sec = (time_t) (1LL << 35)};

    errno = 0;
    fs->rc = nanosleep(&ts, &fs->rem);
    fs->err = errno;
    atomic_store(&fs->done, 1);
    return NULL;
}

/* nanosleep of 2^35 s sleeps (as far as 64-bit nanoseconds go, some 292 years)
 * until a signal ends it with a remainder that large.
 */
static void test_nanosleep_far(void)
{
    static const char name[] = "nanosleep of 2^35 s sleeps until a signal";
    struct sigaction sa = {.sa_handler = far_sleep_handler}, old;
    static struct far_sleep fs; /* a sleeper left running still points here */
    pthread_t t;
    char detail[128];
    bool early;

    sigemptyset(&sa.sa_mask);
    if (sigaction(SIGUSR1, &sa, &old) != 0) {
        test_fail(name, strerror(errno));
        return;
    }
    far_sleep_caught = 0;
    fs = (struct far_sleep){.rc = 0};
    if (pthread_create(&t, NULL, far_sleeper, &fs) != 0) {
        test_fail(name, "pthread_create failed");
        (void) sigaction(SIGUSR1, &old, NULL);
        return;
    }
    early = test_wait_flag(&fs.done, 1, 100);
    for (int i = 0; i < 200 && !atomic_load(&fs.done); i++) {
        if (pthread_kill(t, SIGUSR1) != 0)
            break;
        (void) test_wait_flag(&fs.done, 1, 10);
    }
    if (!atomic_load(&fs.done)) {
        test_fail(name, "the sleeper did not wake on a signal; left running");
        (void) pthread_detach(t);
        return; /* the handler stays: the sleeper may still take a signal */
    }
    (void) pthread_join(t, NULL);
    (void) sigaction(SIGUSR1, &old, NULL);
    snprintf(detail, sizeof detail, "rc=%d errno=%d rem=%lld s caught=%d %s",
             fs.rc, fs.err, (long long) fs.rem.tv_sec, (int) far_sleep_caught,
             early ? "returned early" : "slept");
    check(!early && fs.rc == -1 && fs.err == EINTR && far_sleep_caught >= 1 &&
              fs.rem.tv_sec > FAR_KEPT_SEC,
          name, detail);
}

/* A period near UINT64_MAX saturates the rearmed deadline too. Wrapped, the
 * second deadline lands just before the first and the timer refires at once,
 * every expiry.
 */
static void test_timer_period_max_saturates(void)
{
    struct _itimer it = {.nsec = 10000000ULL, .interval_nsec = UINT64_MAX - 1000};
    struct _notification notice;
    struct sigevent ev;
    uint64_t ns = 1000000000ULL;
    int chid, coid, tid, rc, rc2 = 0, err = 0;
    char detail[96];

    if (!test_chan_open(0, &chid, &coid)) {
        test_fail("period UINT64_MAX fixture", strerror(errno));
        return;
    }
    SIGEV_NOTIFICATION_INIT(&ev, coid, 10, 48, NULL);
    tid = __timer_create(CLOCK_MONOTONIC, &ev);
    if (tid == -1 || __timer_settime((timer_t) tid, 0, &it, NULL) == -1) {
        test_fail("period UINT64_MAX fixture", strerror(errno));
        goto out;
    }
    rc = -1;
    if (__timer_timeout(CLOCK_MONOTONIC, RTMUX_TIMEOUT_RECEIVE, NULL, &ns, NULL) != -1)
        rc = msg_receive_notification(chid, &notice, sizeof notice, NULL);
    ns = 200000000ULL;
    if (rc == 0 &&
        __timer_timeout(CLOCK_MONOTONIC, RTMUX_TIMEOUT_RECEIVE, NULL, &ns, NULL) != -1) {
        errno = 0;
        rc2 = msg_receive_notification(chid, &notice, sizeof notice, NULL);
        err = errno;
    }
    snprintf(detail, sizeof detail, "first=%d second=%d errno=%d", rc, rc2, err);
    check(rc == 0 && rc2 == -1 && err == ETIMEDOUT,
          "timer period near UINT64_MAX fires once", detail);
out:
    if (tid != -1)
        (void) destroy_timer(tid);
    (void) __connect_detach((uint64_t) coid);
    (void) channel_destroy(chid);
}

static void test_timer_create_notification_bad_coid(void)
{
    struct sigevent ev;
    int tid;
    char detail[128];

    /* SIGEV_NOTIFICATION with an invalid connection ID */
    SIGEV_NOTIFICATION_INIT(&ev, 0x7FFFFFFF, 10, 99, 0);
    errno = 0;
    tid = __timer_create(CLOCK_REALTIME, &ev);
    snprintf(detail, sizeof detail, "tid=%d errno=%d (%s)", tid, errno,
             strerror(errno));
    check(tid == -1 && errno == EBADF,
          "__timer_create(notification, bad coid) -> EBADF", detail);
}

/* __timer_destroy — success cases */

static void test_timer_destroy_valid(void)
{
    struct sigevent ev;
    int tid, rc;
    char detail[64];

    make_notification_event(&ev, 70, 0);
    tid = __timer_create(CLOCK_REALTIME, &ev);
    if (tid < 0) {
        test_fail("__timer_destroy(valid) — setup failed", strerror(errno));
        return;
    }

    errno = 0;
    rc = destroy_timer(tid);
    snprintf(detail, sizeof detail, "rc=%d errno=%d", rc, errno);
    check(rc == 0, "__timer_destroy(valid timer)", detail);
}

/* __timer_destroy — error cases */

static void test_timer_destroy_invalid_id(void)
{
    int rc;
    char detail[64];

    errno = 0;
    rc = __timer_destroy((timer_t) 99999);
    snprintf(detail, sizeof detail, "rc=%d errno=%d (%s)", rc, errno,
             strerror(errno));
    check(rc == -1 && errno == EINVAL, "__timer_destroy(99999) -> EINVAL",
          detail);
}

static void test_timer_destroy_negative_id(void)
{
    int rc;
    char detail[64];

    errno = 0;
    rc = __timer_destroy((timer_t) -1);
    snprintf(detail, sizeof detail, "rc=%d errno=%d (%s)", rc, errno,
             strerror(errno));
    check(rc == -1 && errno == EINVAL, "__timer_destroy(-1) -> EINVAL", detail);
}

static void test_timer_destroy_double(void)
{
    struct sigevent ev;
    int tid, rc;
    char detail[64];

    make_notification_event(&ev, 71, 0);
    tid = __timer_create(CLOCK_REALTIME, &ev);
    if (tid < 0) {
        test_fail("__timer_destroy(double) — setup failed", strerror(errno));
        return;
    }

    destroy_timer(tid);

    /* Second destroy should fail */
    errno = 0;
    rc = destroy_timer(tid);
    snprintf(detail, sizeof detail, "rc=%d errno=%d (%s)", rc, errno,
             strerror(errno));
    check(rc == -1 && errno == EINVAL,
          "__timer_destroy(already destroyed) -> EINVAL", detail);
}

/* Stress: create many timers, exhaust pool */

static void test_timer_create_exhaust(void)
{
    struct sigevent ev;
    int ids[256];
    int count = 0;
    int got_eagain = 0;
    char detail[128];

    make_notification_event(&ev, 90, 0);

    /* Create timers until we get EAGAIN or hit our array limit */
    for (count = 0; count < 256; count++) {
        errno = 0;
        ids[count] = __timer_create(CLOCK_REALTIME, &ev);
        if (ids[count] == -1) {
            if (errno == EAGAIN)
                got_eagain = 1;
            break;
        }
    }

    snprintf(detail, sizeof detail, "created %d timers before EAGAIN", count);
    check(got_eagain || count == 256,
          "__timer_create exhaustion returns EAGAIN", detail);

    check(count > 0, "__timer_create created at least one timer", detail);

    /* Clean up all created timers */
    for (int i = 0; i < count; i++)
        destroy_timer(ids[i]);
}

/* ID reuse: after destroy, the ID can be reused */

static void test_timer_id_reuse(void)
{
    struct sigevent ev;
    int t1, t2;
    char detail[64];

    make_notification_event(&ev, 91, 0);
    t1 = __timer_create(CLOCK_REALTIME, &ev);
    if (t1 < 0) {
        test_fail("timer ID reuse — setup failed", strerror(errno));
        return;
    }

    destroy_timer(t1);

    /* Create again — may get the same ID */
    t2 = __timer_create(CLOCK_REALTIME, &ev);
    snprintf(detail, sizeof detail, "t1=%d t2=%d", t1, t2);
    check(t2 >= 0, "__timer_create after destroy succeeds", detail);

    if (t2 >= 0)
        destroy_timer(t2);
}

/* Q25: CLOCK_THREAD_CPUTIME_ID is billed at switch time, so a thread that runs
 * short bursts and blocks between ticks is charged for what it ran.
 *
 * 10^4 bursts of 10 us separated by 100 us sleeps, as 50 blocks of 100 bursts.
 * The CPU clock also bills the kernel work of every nanosleep call (trap, timer
 * arm, block, wake, return), which no user-space MONOTONIC bracket can see, so
 * that fixed per-burst cost is calibrated away: each block is paired with a
 * control block of 100 zero-spin bursts (same clock reads and sleeps) run right
 * before it. Per pair, (CPU delta of the spin block - control block) is
 * compared with (sum of the spin bursts' bracketing CLOCK_MONOTONIC intervals -
 * the control's). The median pair error scaled to all 50 pairs is checked
 * against max(1% of the bracketed spin time, 2 x clock resolution); the median
 * keeps a host stall that inflates one block (QEMU descheduled under load) from
 * deciding the result. With tick billing the sleeping bursts were never charged
 * and the spin blocks would show no CPU growth over the controls.
 */
static uint64_t ts_ns(const struct timespec *ts)
{
    return (uint64_t) ts->tv_sec * 1000000000ULL + (uint64_t) ts->tv_nsec;
}

static uint64_t clock_ns(clockid_t id)
{
    struct timespec ts;

    if (clock_gettime(id, &ts) != 0)
        return 0;
    return ts_ns(&ts);
}

/* Threads that rearm one timer at once: the settime calls contend for the
 * timer's own lock and must all succeed and leave the timer usable. The window
 * the lock closes is a few instructions wide, so this rarely meets it; the
 * debug-inject stage --timer-settime-window holds a call inside it.
 */
#define SETTIME_RACE_THREADS 8
#define SETTIME_RACE_NS 500000000ULL

struct settime_race {
    timer_t tid;
    _Atomic uint64_t *end; /* 0 until every worker exists */
    unsigned calls;
    int failed_errno; /* first failure, 0 if none */
};

static void *settime_race_worker(void *arg)
{
    struct settime_race *r = arg;
    struct itimerspec set = {.it_value = {.tv_sec = 5}}, old, off = {{0}};

    while (!atomic_load(r->end))
        sched_yield();
    for (uint64_t now; (now = clock_ns(CLOCK_MONOTONIC)) != 0 && now < atomic_load(r->end);) {
        for (int i = 0; i < 64; i++) {
            const struct itimerspec *v = (i & 7) == 7 ? &off : &set;

            if (timer_settime(r->tid, 0, v, (i & 1) ? &old : NULL) != 0) {
                if (!r->failed_errno)
                    r->failed_errno = errno;
            }
            r->calls++;
        }
    }
    return NULL;
}

static void test_posix_timer_settime_concurrent(void)
{
    struct settime_race r[SETTIME_RACE_THREADS];
    pthread_t t[SETTIME_RACE_THREADS];
    struct sigevent ev = {.sigev_notify = SIGEV_NONE};
    struct itimerspec set = {.it_value = {.tv_sec = 5}}, got;
    long ncpu = sysconf(_SC_NPROCESSORS_ONLN);
    int n, made = 0, bad = 0, busy = 0;
    unsigned calls = 0;
    timer_t tid;
    _Atomic uint64_t end = 0;
    char detail[160];

    n = ncpu < 2 ? 2 : ncpu > SETTIME_RACE_THREADS ? SETTIME_RACE_THREADS : (int) ncpu;
    if (timer_create(CLOCK_MONOTONIC, &ev, &tid) != 0) {
        test_fail("timer_settime concurrent setup", strerror(errno));
        return;
    }
    for (int i = 0; i < n; i++) {
        r[i] = (struct settime_race) {.tid = tid, .end = &end};
        if (pthread_create(&t[i], NULL, settime_race_worker, &r[i]) != 0)
            break;
        made++;
    }
    atomic_store(&end, clock_ns(CLOCK_MONOTONIC) + SETTIME_RACE_NS);
    for (int i = 0; i < made; i++) {
        pthread_join(t[i], NULL);
        calls += r[i].calls;
        busy += r[i].calls > 0;
        if (r[i].failed_errno && !bad)
            bad = r[i].failed_errno;
    }
    /* The wheel must still take the timer: arm it once more and read it back. */
    got.it_value.tv_sec = got.it_value.tv_nsec = 0;
    if (timer_settime(tid, 0, &set, NULL) != 0 || timer_gettime(tid, &got) != 0)
        bad = bad ? bad : errno;
    snprintf(detail, sizeof detail, "%d threads (%d calling), %u calls, errno %d, left %lld.%09lld",
             made, busy, calls, bad, (long long) got.it_value.tv_sec,
             (long long) got.it_value.tv_nsec);
    check(busy >= 2 && !bad && got.it_value.tv_sec >= 4 && got.it_value.tv_sec <= 5,
          "timer_settime from many threads on one timer", detail);
    delete_timer(tid);
}

/* Run n bursts of spin_ns busy time, each followed by a 100 us sleep.
 *
 * Returns the CPU-clock delta and adds the bracketing intervals to *busy.
 */
static uint64_t cputime_block(int n,
                              uint64_t spin_ns,
                              uint64_t *busy,
                              uint64_t *wall)
{
    const struct timespec nap = {.tv_sec = 0, .tv_nsec = 100000};
    uint64_t cpu0 = clock_ns(CLOCK_THREAD_CPUTIME_ID);
    uint64_t wall0 = clock_ns(CLOCK_MONOTONIC);

    for (int i = 0; i < n; i++) {
        uint64_t t0 = clock_ns(CLOCK_MONOTONIC), t1;

        /* At least one closing read in both block kinds, so the trap entry and
         * exit cost outside the bracket is identical and cancels.
         */
        do {
            t1 = clock_ns(CLOCK_MONOTONIC);
        } while (t1 - t0 < spin_ns);
        *busy += t1 - t0;
        (void) nanosleep(&nap, NULL);
    }
    *wall += clock_ns(CLOCK_MONOTONIC) - wall0;
    return clock_ns(CLOCK_THREAD_CPUTIME_ID) - cpu0;
}

static int64_t median_i64(int64_t *v, int n)
{
    for (int i = 1; i < n; i++) { /* insertion sort */
        int64_t x = v[i];
        int j = i - 1;

        while (j >= 0 && v[j] > x) {
            v[j + 1] = v[j];
            j--;
        }
        v[j + 1] = x;
    }
    return v[n / 2];
}

/* One measurement round: PAIRS (control, spin) block pairs. Fills the medians
 * and totals the caller judges. A host stall that lands inside a block inflates
 * that block only; the medians ignore a minority of such pairs, and the caller
 * repeats a whole round if a stall hit enough pairs to move the median.
 */
#define CPUTIME_MAX_PAIRS 50
#define CPUTIME_SPIN_NS 10000 /* one short burst */

struct cputime_round {
    int64_t med_err, med_dcpu, med_dbusy;

    /* The spread of the per-pair errors, for the failure detail: a small bias
     * in every pair and a few large outliers have different causes.
     */
    int64_t err_min, err_q1, err_q3, err_max;
    uint64_t dbusy_total, spin_cpu, spin_busy, spin_wall;
    uint64_t ctl_cpu, ctl_wall;
};

static void cputime_round_run(struct cputime_round *r, int pairs, int per_block)
{
    int64_t err[CPUTIME_MAX_PAIRS], dcpu_v[CPUTIME_MAX_PAIRS];
    int64_t dbusy_v[CPUTIME_MAX_PAIRS];

    if (pairs > CPUTIME_MAX_PAIRS)
        pairs = CPUTIME_MAX_PAIRS;
    memset(r, 0, sizeof *r);
    for (int i = 0; i < pairs; i++) {
        uint64_t cb = 0, sb = 0, cw = 0;
        uint64_t cc = cputime_block(per_block, 0, &cb, &cw);
        uint64_t sc =
            cputime_block(per_block, CPUTIME_SPIN_NS, &sb, &r->spin_wall);
        int64_t dcpu = (int64_t) sc - (int64_t) cc;
        int64_t dbusy = (int64_t) sb - (int64_t) cb;

        err[i] = dcpu - dbusy;
        dcpu_v[i] = dcpu;
        dbusy_v[i] = dbusy;
        r->spin_cpu += sc;
        r->spin_busy += sb;
        r->ctl_cpu += cc;
        r->ctl_wall += cw;
        r->dbusy_total += (uint64_t) (dbusy > 0 ? dbusy : 0);
    }
    r->med_err = median_i64(err, pairs); /* sorts err */
    r->err_min = err[0];
    r->err_q1 = err[pairs / 4];
    r->err_q3 = err[pairs * 3 / 4];
    r->err_max = err[pairs - 1];
    r->med_dcpu = median_i64(dcpu_v, pairs);
    r->med_dbusy = median_i64(dbusy_v, pairs);
}

/* Read the first line of a /sys entry into buf; false if it cannot be read. */
static bool sys_file_line(const char *file, char *buf, size_t len)
{
    FILE *f = fopen(file, "r");
    bool got;

    if (!f)
        return false;
    got = fgets(buf, (int) len, f) != NULL;
    fclose(f);
    return got;
}

/* Whether the kernel command line carries rtmux.icount=<shift> as a token. */
static bool cmdline_has_icount(void)
{
    static const char key[] = "rtmux.icount=";
    const size_t klen = sizeof key - 1;
    char buf[512];
    const char *p = buf;

    if (!sys_file_line("/sys/cmdline", buf, sizeof buf))
        return false;
    while ((p = strstr(p, key)) != NULL) {
        if ((p == buf || p[-1] == ' ') && p[klen] >= '0' && p[klen] <= '9')
            return true;
        p += klen;
    }
    return false;
}

/* Whether this guest's clock can resolve a 10 us burst against a 1% bound.
 * Hardware can, and so can QEMU on its instruction-count clock (EMU_ICOUNT,
 * which puts rtmux.icount= on the command line). QEMU on the host's wall clock
 * cannot: a CLOCK_MONOTONIC read there costs more than the burst, so a spin
 * burst and a control burst both bracket one read and differ by ~0 ns, and host
 * scheduling moves the unbracketed kernel time of a pair by milliseconds. A
 * board that cannot be read or is unknown counts as QEMU's.
 */
static bool cputime_clock_resolves_bursts(void)
{
    char board[128];

    if (cmdline_has_icount())
        return true;
    return sys_file_line("/sys/board", board, sizeof board) &&
           strcmp(board, "unknown\n") != 0 && !strstr(board, "riscv-virtio");
}

static void test_cputime_short_bursts(void)
{
    enum { PAIRS = 50, PER_BLOCK = 100, ROUNDS = 3 }; /* 10^4 spin bursts */
    struct timespec res;
    struct cputime_round r;
    uint64_t res_ns = 0, tol = 0, c0, c1;
    int64_t noise = 0, limit = 0;
    int round, ok_pair = 0, ok_totals = 0, ok_dcpu = 0, ok_ctl = 0;
    bool resolves = cputime_clock_resolves_bursts();
    char detail[400], hist[100] = "";

    if (clock_getres(CLOCK_MONOTONIC, &res) == 0)
        res_ns = ts_ns(&res);

    /* A single long sleep accrues (almost) nothing. */
    {
        const struct timespec nap20 = {.tv_sec = 0, .tv_nsec = 20000000};
        uint64_t t = 2 * res_ns > 1000000 ? 2 * res_ns : 1000000;

        c0 = clock_ns(CLOCK_THREAD_CPUTIME_ID);
        (void) nanosleep(&nap20, NULL);
        c1 = clock_ns(CLOCK_THREAD_CPUTIME_ID);
        snprintf(detail, sizeof detail,
                 "cpu delta over 20ms sleep=%llu ns tol=%llu",
                 (unsigned long long) (c1 - c0), (unsigned long long) t);
        check(c0 != 0 && c1 - c0 <= t, "cputime: sleeping accrues nothing",
              detail);
    }

    /* Up to ROUNDS attempts: the tolerance is the 1% bound (2 x resolution or 1
     * ms floor), widened below to what a noisy round can resolve, and it must
     * hold for a whole round. Only a round that fails is repeated, so a
     * persistent billing error still fails all three; a transient host stall
     * (QEMU descheduled under load) does not decide the result. The detail line
     * reports the attempt number.
     */
    for (round = 1; round <= ROUNDS; round++) {
        int64_t med;

        cputime_round_run(&r, PAIRS, PER_BLOCK);
        tol = 2 * res_ns > 1000000 ? 2 * res_ns : 1000000;
        if (r.dbusy_total / 100 > tol)
            tol = r.dbusy_total / 100;
        med = r.med_err;
        snprintf(hist + strlen(hist), sizeof hist - strlen(hist), " %lld",
                 (long long) med);

        /* The 1% bound is tol / PAIRS a pair, 40 us at a 1 ms resolution, and a
         * virtual host cannot always resolve that: the work a burst is billed
         * for outside its bracket (the sleep call, the wake, the timer re-arm)
         * varies with the host, and the pairs of one round then spread over
         * hundreds of microseconds. So a round also passes when its median is
         * within what its own spread can tell from zero, three standard errors
         * of a median, about 0.4 of the interquartile range for 50 pairs. That
         * allowance is capped at a quarter of the median bracketed time, so a
         * thread billed a quarter more or less than it ran still fails however
         * noisy the host is, and a quiet host is still held to 1%.
         */
        noise = (r.err_q3 - r.err_q1) * 2 / 5;
        if (noise > r.med_dbusy / 4)
            noise = r.med_dbusy / 4;
        limit = (int64_t) tol / PAIRS;
        if (limit < noise)
            limit = noise;
        ok_pair = c0 != 0 && r.dbusy_total != 0 &&
                  (med < 0 ? -med : med) <= limit;

        /* Totals: the spin blocks' CPU covers what the brackets prove ran and
         * cannot exceed their wall time (a sleeper is never charged).
         */
        ok_totals = r.spin_cpu + 2 * res_ns >= r.spin_busy - r.spin_busy / 100 &&
                    r.spin_cpu <= r.spin_wall + 2 * res_ns;

        /* Median per-pair CPU delta within 50%..200% of the median bracketed
         * delta (outlier-robust, unlike a sum of positive deltas).
         */
        ok_dcpu = r.med_dbusy > 0 && r.med_dcpu >= r.med_dbusy / 2 &&
                  r.med_dcpu <= r.med_dbusy * 2;

        /* The control blocks are the fixed per-burst kernel cost the pair
         * method cancels, so check it directly: billed (nonzero: the trap,
         * timer and wake work is charged) and never more than the wall time.
         */
        ok_ctl = r.ctl_cpu != 0 && r.ctl_cpu <= r.ctl_wall + 2 * res_ns;
        if ((!resolves || (ok_pair && ok_dcpu)) && ok_totals && ok_ctl)
            break;
    }
    if (round > ROUNDS)
        round = ROUNDS;
    snprintf(detail, sizeof detail,
             "attempt %d: median pair err=%lld ns (limit %lld; x%d=%lld) tol=%llu "
             "med dcpu=%lld dbusy=%lld dbusy_total=%llu res=%llu ns errs:%s "
             "pair err min=%lld q1=%lld q3=%lld max=%lld",
             round, (long long) r.med_err, (long long) limit, PAIRS,
             (long long) r.med_err * PAIRS, (unsigned long long) tol,
             (long long) r.med_dcpu, (long long) r.med_dbusy,
             (unsigned long long) r.dbusy_total, (unsigned long long) res_ns,
             hist, (long long) r.err_min, (long long) r.err_q1,
             (long long) r.err_q3, (long long) r.err_max);
    if (resolves) {
        check(ok_pair, "cputime_short_bursts", detail);
    } else {
        /* The per-pair checks need a clock that resolves the burst (see
         * cputime_clock_resolves_bursts); the totals and the fixed cost below
         * hold on any clock.
         */
        snprintf(
            detail, sizeof detail,
            "QEMU wall clock cannot resolve a 10 us burst (median per-pair "
            "bracketed delta %lld ns for a nominal %d ns); run with "
            "EMU_ICOUNT=1 or on hardware",
            (long long) r.med_dbusy, PER_BLOCK * CPUTIME_SPIN_NS);
        test_skip("cputime_short_bursts", detail);
        test_skip("cputime_short_bursts dcpu_total sanity", detail);
    }
    snprintf(detail, sizeof detail,
             "attempt %d: spin cpu=%llu busy=%llu wall=%llu", round,
             (unsigned long long) r.spin_cpu, (unsigned long long) r.spin_busy,
             (unsigned long long) r.spin_wall);
    check(ok_totals, "cputime_short_bursts totals bound busy <= cpu <= wall",
          detail);
    if (resolves) {
        snprintf(detail, sizeof detail,
                 "attempt %d: median dcpu=%lld dbusy=%lld", round,
                 (long long) r.med_dcpu, (long long) r.med_dbusy);
        check(ok_dcpu, "cputime_short_bursts dcpu_total sanity", detail);
    }
    snprintf(detail, sizeof detail,
             "attempt %d: control cpu=%llu wall=%llu (fixed cost billed, "
             "sleeps not)", round, (unsigned long long) r.ctl_cpu,
             (unsigned long long) r.ctl_wall);
    check(ok_ctl, "cputime_short_bursts fixed cost billed", detail);
}

/* Independent joinable workers return normally, including on partial setup. */
struct cputime_sample {
    uint64_t self;
    uint64_t before_read;
};

static void *cputime_spinner(void *arg)
{
    struct cputime_sample *sample = arg;
    uint64_t start = clock_ns(CLOCK_MONOTONIC), now;

    do {
        now = clock_ns(CLOCK_MONOTONIC);
        if (!start || now < start)
            return NULL;
    } while (now - start < 200000000ULL);
    sample->before_read = now;
    sample->self = clock_ns(CLOCK_THREAD_CPUTIME_ID);
    return sample;
}

static int cputime_wait_deaths(int chid, const pthread_t tid[2], int count,
                               unsigned *seen)
{
    uint64_t now = clock_ns(CLOCK_MONOTONIC);
    uint64_t deadline = now + 3000000000ULL;

    while (*seen != (1U << count) - 1) {
        struct _notification n;

        if (!now)
            return EIO;
        if (now >= deadline)
            return ETIMEDOUT;
        if (__timer_timeout(CLOCK_MONOTONIC, TIMER_ABSTIME | RTMUX_TIMEOUT_RECEIVE,
                            NULL, &deadline, NULL) == -1)
            return errno;
        if (msg_receive_notification(chid, &n, sizeof n, NULL) == -1) {
            if (errno != EINTR)
                return errno;
        } else if (n.type == _NOTIFICATION_TYPE && n.subtype == _NOTIFICATION_SUBTYPE &&
                   n.code == _NOTIFICATION_CODE_THREADDEATH && n.scoid == -1) {
            for (int i = 0; i < count; i++)
                if (n.value.sival_int == tid[i])
                    *seen |= 1U << i;
        }
        now = clock_ns(CLOCK_MONOTONIC);
    }
    return 0;
}

static void test_cputime_two_threads(void)
{
    pthread_t tid[2];
    struct cputime_sample sample[2] = {0};
    uint64_t cpu[2] = {0}, deaths_observed;
    uint64_t p0, p1, m0, m1, outer0, outer1, w0, w1, inner, outer, tol, pd;
    __int128 workers, residual;
    long ncpu = sysconf(_SC_NPROCESSORS_ONLN);
    char path[32], detail[200] = "";
    int chid = -1, fd, count = 0, rc;
    unsigned seen = 0;

    snprintf(path, sizeof path, "/proc/%d", (int) getpid());
    fd = open(path, O_RDONLY);
    if (fd != -1)
        chid = channel_create(RTMUX_FLG_CHF_THREAD_DEATH);
    if (chid == -1) {
        snprintf(detail, sizeof detail, "fixture fd=%d chid=%d errno=%d", fd, chid, errno);
        goto invalid;
    }
    w0 = clock_ns(CLOCK_MONOTONIC);
    outer0 = clock_ns(CLOCK_THREAD_CPUTIME_ID);
    p0 = clock_ns(CLOCK_PROCESS_CPUTIME_ID);
    m0 = clock_ns(CLOCK_THREAD_CPUTIME_ID);
    for (; count < 2; count++) {
        rc = pthread_create(&tid[count], NULL, cputime_spinner, &sample[count]);
        if (rc) {
            snprintf(detail, sizeof detail, "create worker %d rc=%d", count, rc);
            break;
        }
    }
    rc = cputime_wait_deaths(chid, tid, count, &seen);
    if (rc) {
        size_t used = strlen(detail); /* keeps a create failure */

        snprintf(detail + used, sizeof detail - used,
                 " death notices workers=%d seen=%u rc=%d", count, seen, rc);
        test_fail("cputime two threads", detail);
        _exit(EXIT_FAILURE); /* A join could wait on the stuck worker. */
    }
    deaths_observed = clock_ns(CLOCK_MONOTONIC);
    /* Exit handover flags the vector slot. TIDSTATUS can still search it
     * until join reaps it, but a search can also return the next TID.
     */
    for (int i = 0; i < count && !detail[0]; i++) {
        procfs_status st = {.tid = tid[i]};
        int ret = -1;

        rc = devctl(fd, DEVCTL_PROC_TIDSTATUS, &st, sizeof st, &ret);
        if (rc || ret || st.tid != tid[i] || st.state != STATE_DEAD || !st.sutime)
            snprintf(detail, sizeof detail, "status tid=%d got=%d state=%u sutime=%llu rc=%d ret=%d",
                     tid[i], st.tid, (unsigned) st.state, (unsigned long long) st.sutime, rc, ret);
        cpu[i] = st.sutime;
    }
    for (int i = 0; i < count; i++) {
        void *result = NULL;

        rc = pthread_join(tid[i], &result);
        if (rc) {
            size_t used = strlen(detail); /* keeps an earlier failure */

            snprintf(detail + used, sizeof detail - used, " join tid=%d rc=%d",
                     tid[i], rc);
            test_fail("cputime two threads", detail);
            _exit(EXIT_FAILURE); /* A worker may still hold its sample pointer. */
        }
        if (result != &sample[i] && !detail[0])
            snprintf(detail, sizeof detail, "join tid=%d rc=%d result=%p", tid[i], rc, result);
    }
    m1 = clock_ns(CLOCK_THREAD_CPUTIME_ID);
    p1 = clock_ns(CLOCK_PROCESS_CPUTIME_ID);
    outer1 = clock_ns(CLOCK_THREAD_CPUTIME_ID);
    w1 = clock_ns(CLOCK_MONOTONIC);
    if (!detail[0] && (!w0 || !outer0 || !p0 || deaths_observed < w0 || w1 < deaths_observed || p1 <= p0 ||
                       m0 < outer0 || m1 < m0 || outer1 < m1))
        snprintf(detail, sizeof detail, "invalid clock samples wall=%llu..%llu main=%llu..%llu proc=%llu..%llu",
                 (unsigned long long) w0, (unsigned long long) w1,
                 (unsigned long long) m0, (unsigned long long) m1,
                 (unsigned long long) p0, (unsigned long long) p1);
    if (detail[0])
        goto invalid;

    if (ncpu < 1)
        ncpu = 1;
    inner = m1 - m0;
    outer = outer1 - outer0;
    pd = p1 - p0;
    tol = pd / 100 > 2000000 ? pd / 100 : 2000000;
    /* Widen before adding. Under-accounting can make the residual negative. */
    workers = (__int128) cpu[0] + cpu[1];
    residual = (__int128) pd - workers;
    snprintf(detail, sizeof detail,
             "self=%llu,%llu final=%llu,%llu main=%llu..%llu proc=%llu wall=%llu ncpu=%ld tol=%llu",
             (unsigned long long) sample[0].self, (unsigned long long) sample[1].self,
             (unsigned long long) cpu[0], (unsigned long long) cpu[1],
             (unsigned long long) inner, (unsigned long long) outer, (unsigned long long) pd,
             (unsigned long long) (w1 - w0), ncpu, (unsigned long long) tol);
    /* A worker runs on at most one hart between its final self-read and
     * its death. CPU charged in that tail fits inside the elapsed wall time. */
    for (int i = 0; i < 2; i++) {
        __int128 tail = (__int128) cpu[i] - sample[i].self;
        check(sample[i].self && w0 <= sample[i].before_read &&
                  sample[i].before_read <= deaths_observed && tail >= -(__int128) tol &&
                  tail <= (__int128) deaths_observed - sample[i].before_read + tol,
              i ? "cputime two threads: second worker self clock" :
                  "cputime two threads: first worker self clock", detail);
    }
    check(residual >= (__int128) inner - tol && residual <= (__int128) outer + tol,
          "cputime two threads: sum of thread clocks == process clock", detail);
    check(workers <= (__int128) (w1 - w0) * ncpu + tol,
          "cputime two threads: no more CPU than wall x harts", detail);
    goto cleanup;

invalid:
    test_fail("cputime two threads", detail);

cleanup:
    if (chid != -1)
        channel_destroy(chid);
    if (fd != -1)
        close(fd);
}

/* CLOCK_PROCESS_CPUTIME_ID never goes backwards: not for one thread reading it
 * in a loop (the tick bills the reader between two reads), and not across
 * threads (a read may not return less than a value another thread's read had
 * already returned before this one began). Each reader takes the largest value
 * published so far, reads the clock, and then publishes its own; a value below
 * the one taken first is a step backwards.
 */
struct cpumono {
    atomic_uint_fast64_t *seen;
    atomic_int *stop;
    uint64_t reads, back, worst;
    clockid_t clk;
};

static void cpumono_step(struct cpumono *m)
{
    uint64_t floor = atomic_load(m->seen);
    uint64_t v = clock_ns(m->clk);

    if (v < floor) {
        m->back++;
        if (floor - v > m->worst)
            m->worst = floor - v;
    }
    while (v > floor && !atomic_compare_exchange_weak(m->seen, &floor, v))
        ;
    m->reads++;
}

static void *cpumono_reader(void *arg)
{
    while (!atomic_load_explicit(((struct cpumono *) arg)->stop,
                                 memory_order_relaxed))
        cpumono_step(arg);
    return NULL;
}

static void test_cputime_process_monotonic(void)
{
    atomic_uint_fast64_t seen;
    atomic_int stop;
    struct cpumono solo = {&seen, &stop, 0, 0, 0, CLOCK_PROCESS_CPUTIME_ID};
    struct cpumono pair[2] = {
        {&seen, &stop, 0, 0, 0, CLOCK_PROCESS_CPUTIME_ID},
        {&seen, &stop, 0, 0, 0, CLOCK_PROCESS_CPUTIME_ID}};
    pthread_t t[2];
    uint64_t end, prev, back = 0, worst = 0, reads = 0;
    int made = 0;
    char detail[200];

    /* One reader, 300 ms: every read at least the one before. */
    prev = clock_ns(CLOCK_PROCESS_CPUTIME_ID);
    end = clock_ns(CLOCK_MONOTONIC) + 300000000ULL;
    do {
        for (int i = 0; i < 64; i++) {
            uint64_t v = clock_ns(CLOCK_PROCESS_CPUTIME_ID);

            if (v < prev) {
                back++;
                if (prev - v > worst)
                    worst = prev - v;
            }
            prev = v;
            reads++;
        }
    } while (clock_ns(CLOCK_MONOTONIC) < end);
    snprintf(detail, sizeof detail, "reads=%llu backwards=%llu worst=%llu ns",
             (unsigned long long) reads, (unsigned long long) back,
             (unsigned long long) worst);
    check(prev != 0 && back == 0,
          "cputime: process clock is monotonic for one reader", detail);

    /* Three readers (two threads and this one), 300 ms. */
    atomic_init(&seen, 0);
    atomic_init(&stop, 0);
    for (; made < 2; made++)
        if (pthread_create(&t[made], NULL, cpumono_reader, &pair[made]) != 0)
            break;
    end = clock_ns(CLOCK_MONOTONIC) + 300000000ULL;
    do {
        for (int i = 0; i < 64; i++)
            cpumono_step(&solo);
    } while (clock_ns(CLOCK_MONOTONIC) < end);
    atomic_store(&stop, 1);
    for (int i = 0; i < made; i++)
        (void) pthread_join(t[i], NULL);
    back = solo.back + pair[0].back + pair[1].back;
    reads = solo.reads + pair[0].reads + pair[1].reads;
    worst = solo.worst;
    for (int i = 0; i < 2; i++)
        if (pair[i].worst > worst)
            worst = pair[i].worst;
    snprintf(detail, sizeof detail,
             "threads=%d reads=%llu backwards=%llu worst=%llu ns", made,
             (unsigned long long) reads, (unsigned long long) back,
             (unsigned long long) worst);
    check(made == 2 && pair[0].reads > 0 && pair[1].reads > 0 && back == 0,
          "cputime: process clock is monotonic across threads", detail);
}

/* A thread's CPU clock read from other harts never goes backwards. The target
 * and its siblings yield in a tight loop, so many reads land while the
 * target's hart is switching away from it. The switch bills the target before
 * the hart stops showing it as current, and a read in between used to add the
 * next stretch to it as well, then lose it once the switch completed.
 */
enum { REMOTE_READERS = 2, REMOTE_MAX_YIELDERS = 8 };

static void *cpuremote_yielder(void *arg)
{
    atomic_int *stop = arg;
    const struct timespec nap = {.tv_sec = 0, .tv_nsec = 50000};

    for (unsigned i = 0; !atomic_load_explicit(stop, memory_order_relaxed);
         i++) {
        if ((i & 255) == 255)
            (void) nanosleep(&nap, NULL);
        else
            (void) sched_yield();
    }
    return NULL;
}

static void test_cputime_remote_monotonic(void)
{
    atomic_uint_fast64_t seen;
    atomic_int stop, ystop; /* readers stop first: the target must outlive them */
    pthread_t yt[REMOTE_MAX_YIELDERS], rt[REMOTE_READERS];
    struct cpumono r[REMOTE_READERS];
    long ncpu = sysconf(_SC_NPROCESSORS_ONLN);
    int ny = 0, nr = 0, want;
    uint64_t reads = 0, back = 0, worst = 0;
    clockid_t cid;
    char detail[200];

    want = ncpu < 2 ? 2
                    : (ncpu > REMOTE_MAX_YIELDERS ? REMOTE_MAX_YIELDERS
                                                  : (int) ncpu);
    atomic_init(&seen, 0);
    atomic_init(&stop, 0);
    atomic_init(&ystop, 0);
    for (; ny < want; ny++)
        if (pthread_create(&yt[ny], NULL, cpuremote_yielder, &ystop) != 0)
            break;
    if (ny > 0 && pthread_getcpuclockid(yt[0], &cid) == 0) {
        for (; nr < REMOTE_READERS; nr++) {
            r[nr] = (struct cpumono) {&seen, &stop, 0, 0, 0, cid};
            if (pthread_create(&rt[nr], NULL, cpumono_reader, &r[nr]) != 0)
                break;
        }
    }
    sleep_ms(300);
    atomic_store(&stop, 1);
    for (int i = 0; i < nr; i++) {
        (void) pthread_join(rt[i], NULL);
        reads += r[i].reads;
        back += r[i].back;
        if (r[i].worst > worst)
            worst = r[i].worst;
    }
    atomic_store(&ystop, 1);
    for (int i = 0; i < ny; i++)
        (void) pthread_join(yt[i], NULL);
    snprintf(
        detail, sizeof detail,
        "yielders=%d/%d readers=%d reads=%llu backwards=%llu worst=%llu ns", ny,
        want, nr, (unsigned long long) reads, (unsigned long long) back,
        (unsigned long long) worst);
    check(ny == want && nr == REMOTE_READERS && reads > 0 && back == 0,
          "cputime: another thread's clock is monotonic across its switches",
          detail);
}

/* Q63(c): yield/steal stress for the Q25 switch-time billing. N = 2 x harts
 * threads call sched_yield() in a tight loop (every 256th round they nap 50 us
 * instead, so a hart can go idle and steal another's just-yielded thread) for
 * 400 ms. yield_default and resched_default enqueue the yielder READY and bill
 * it first (sched_account_expose); a second hart may steal it at once, and a
 * stretch billed from both harts would inflate the sum. The threads stay
 * runnable almost always, so the harts are busy: the per-thread CPU sum must be
 * <= wall x harts (never over-billed) and, since busy harts bill nearly
 * everything, the workers' own billing must be >= half of the span in which
 * every worker ran x harts (nothing lost); the process clock must equal the
 * sum of its threads' clocks. The workers start together once all are
 * created, and the floor is not half of wall x harts: creating the workers
 * and waiting for them to park take a part of the wall that a loaded host
 * stretches, with the harts not all busy. At CPUS=1 it is a plain yield-rotation check.
 *
 * Both exact checks compare clocks over the same interval. A worker's own
 * check runs from its first clock read, not from its creation, so thread
 * start-up the host stalled is not counted against its lifetime. The workers
 * then park before they exit, and the sum takes each parked worker's clock
 * from this thread once the worker has blocked: a worker's exit path used to
 * be billed to the process
 * after the worker's last read of its own clock, and a host stall in eight
 * exit paths made the process clock tens of milliseconds larger than the sum.
 */
enum { STRESS_MAX_THREADS = 16 };

struct yield_stress {
    _Atomic uint64_t *end; /* 0 until every worker is created */
    uint64_t cpu;  /* CPU time from the worker's first clock read to its last */
    uint64_t life; /* wall time over at least that stretch */
    uint64_t b0, b1; /* CLOCK_MONOTONIC inside the stretch cpu covers */
    sem_t *parked, *release;
};

static void *yield_stress_worker(void *arg)
{
    struct yield_stress *ys = arg;
    const struct timespec nap = {.tv_sec = 0, .tv_nsec = 50000};
    uint64_t end, t0, c0, t1;

    /* Wait until the parent has created every worker it could. */
    while (!(end = atomic_load(ys->end)))
        (void) sched_yield();
    t0 = clock_ns(CLOCK_MONOTONIC);
    c0 = clock_ns(CLOCK_THREAD_CPUTIME_ID);
    ys->b0 = clock_ns(CLOCK_MONOTONIC);
    for (unsigned i = 0; clock_ns(CLOCK_MONOTONIC) < end; i++) {
        if ((i & 255) == 255)
            (void) nanosleep(&nap, NULL);
        else
            (void) sched_yield();
    }
    ys->b1 = clock_ns(CLOCK_MONOTONIC);
    ys->cpu = clock_ns(CLOCK_THREAD_CPUTIME_ID) - c0;
    t1 = clock_ns(CLOCK_MONOTONIC);
    ys->life = t1 - t0;
    (void) sem_post(ys->parked);
    (void) sem_wait(ys->release);
    return NULL;
}

/* Sum the CPU clocks of n parked workers once each is blocked on its
 * semaphore, so none still accrues. Returns false when one does not block or
 * its clock cannot be read.
 */
static bool yield_stress_parked_sum(const pthread_t *tid, int n, uint64_t *sum)
{
    uint64_t total = 0;

    for (int i = 0; i < n; i++) {
        clockid_t cid;
        struct timespec ts;

        if (!test_thread_blocked(tid[i], STATE_SEM) ||
            pthread_getcpuclockid(tid[i], &cid) != 0 ||
            clock_gettime(cid, &ts) != 0)
            return false;
        total += ts_ns(&ts);
    }
    *sum = total;
    return true;
}

static void test_cputime_yield_steal_stress(void)
{
    struct yield_stress ys[STRESS_MAX_THREADS] = {{0}};
    pthread_t tid[STRESS_MAX_THREADS];
    long ncpu = sysconf(_SC_NPROCESSORS_ONLN);
    int n, created = 0;
    sem_t parked, release;
    int nparked = 0;
    bool settled = false;
    uint64_t p0, p1, m0, m1, w0, w1, sum = 0, run = 0, pd, wall, tol;
    uint64_t over = 0;
    uint64_t first_start = UINT64_MAX, last_start = 0, first_stop = UINT64_MAX, last_stop = 0;
    uint64_t busy;
    _Atomic uint64_t end = 0;
    char detail[240];

    if (ncpu < 1)
        ncpu = 1;
    n = ncpu * 2 > STRESS_MAX_THREADS ? STRESS_MAX_THREADS : (int) ncpu * 2;
    if (n < 2)
        n = 2;
    if (sem_init(&parked, 0, 0) != 0 || sem_init(&release, 0, 0) != 0) {
        test_fail("cputime yield stress: threads created", "sem_init failed");
        return;
    }

    p0 = clock_ns(CLOCK_PROCESS_CPUTIME_ID);
    m0 = clock_ns(CLOCK_THREAD_CPUTIME_ID);
    w0 = clock_ns(CLOCK_MONOTONIC);
    for (int i = 0; i < n; i++) {
        ys[i].end = &end;
        ys[i].parked = &parked;
        ys[i].release = &release;
        if (pthread_create(&tid[i], NULL, yield_stress_worker, &ys[i]) != 0)
            break;
        created++;
    }
    atomic_store(&end, clock_ns(CLOCK_MONOTONIC) + 400000000ULL);
    /* The workers run for 400 ms; give up well past that rather than hang. */
    {
        struct timespec dl;

        clock_gettime(CLOCK_REALTIME, &dl);
        dl.tv_sec += 30;
        while (nparked < created) {
            if (sem_timedwait(&parked, &dl) == 0)
                nparked++;
            else if (errno != EINTR)
                break;
        }
    }
    w1 = clock_ns(CLOCK_MONOTONIC);
    settled = nparked == created && yield_stress_parked_sum(tid, created, &sum);
    m1 = clock_ns(CLOCK_THREAD_CPUTIME_ID);
    p1 = clock_ns(CLOCK_PROCESS_CPUTIME_ID);
    for (int i = 0; i < created; i++)
        (void) sem_post(&release);
    for (int i = 0; i < created; i++)
        pthread_join(tid[i], NULL);
    (void) sem_destroy(&parked);
    (void) sem_destroy(&release);

    for (int i = 0; i < created; i++) {
        run += ys[i].cpu;

        /* A thread runs on one hart at a time, so its clock cannot advance
         * faster than the wall clock; a stolen stretch billed from both harts
         * would show here even when the all-thread sum stays under wall x
         * harts.
         */
        if (ys[i].cpu > ys[i].life && ys[i].cpu - ys[i].life > over)
            over = ys[i].cpu - ys[i].life;
        if (ys[i].b0 < first_start)
            first_start = ys[i].b0;
        if (ys[i].b0 > last_start)
            last_start = ys[i].b0;
        if (ys[i].b1 < first_stop)
            first_stop = ys[i].b1;
        if (ys[i].b1 > last_stop)
            last_stop = ys[i].b1;
    }
    sum += m1 - m0;
    pd = p1 - p0;
    wall = w1 - w0;
    tol = wall / 100 > 2000000 ? wall / 100 : 2000000;
    snprintf(detail, sizeof detail,
             "threads=%d/%d settled=%d sum=%llu run=%llu proc=%llu wall=%llu "
             "ncpu=%ld tol=%llu over=%llu",
             created, n, settled, (unsigned long long) sum,
             (unsigned long long) run, (unsigned long long) pd,
             (unsigned long long) wall, ncpu, (unsigned long long) tol,
             (unsigned long long) over);
    /* Where the wall went, in microseconds from the start: the workers' first
     * and last starts and stops. Harts are busy with workers only between the
     * last start and the first stop; the rest is creation and parking.
     */
    if (created > 0)
        printf("  INFO  cputime yield stress: %s; us from start: started %llu..%llu, "
               "stopped %llu..%llu; half of wall x harts %s\n",
               detail, (unsigned long long) (first_start - w0) / 1000,
               (unsigned long long) (last_start - w0) / 1000,
               (unsigned long long) (first_stop - w0) / 1000,
               (unsigned long long) (last_stop - w0) / 1000,
               sum >= wall * (uint64_t) ncpu / 2 ? "met" : "not met");
    check(created == n, "cputime yield stress: threads created", detail);
    check(sum <= wall * (uint64_t) ncpu + tol,
          "cputime yield stress: per-thread sum <= wall x harts", detail);
    check(over <= tol,
          "cputime yield stress: no thread clock exceeds its lifetime", detail);
    /* Every worker ran from the last start to the first stop; n >= ncpu of
     * them, so all harts were busy then, and run counts what each worker was
     * billed over a stretch that covers its own [b0, b1]. Without such a
     * shared stretch the check has nothing to measure, and fails.
     */
    if (first_stop > atomic_load(&end))
        first_stop = atomic_load(&end); /* a start past the end shares nothing */
    busy = created > 0 && first_stop > last_start ? first_stop - last_start : 0;
    check(busy > 0 && run >= busy * (uint64_t) ncpu / 2,
          "cputime yield stress: busy harts bill at least half of the all-busy span x harts",
          detail);
    check(settled && pd + tol >= sum && pd <= sum + tol + 5000000,
          "cputime yield stress: sum of thread clocks == process clock",
          detail);
}

/* Q63(b): RLIMIT_CPU must stop a process with nothing else to reschedule. The
 * child lowers its soft and hard limit to 1 s of CPU and spins; the parent is
 * asleep, so no other thread is ready on the child's hart and the tick's
 * reschedule branch never fires for it. The child's user time
 * (RUSAGE_CHILDREN, which includes its startup) must land within max(1%, 2 x
 * resolution) of the limit, and the parent kills the child at a deadline if the
 * limit is not enforced.
 */
#define RLIMIT_TEST_SECS 1

/* Negative paths that leave the process's limits untouched. */
static void test_rlimit_negative(void)
{
    struct rlimit rl = {RLIM_INFINITY, RLIM_INFINITY}, got = {0, 0};
    int rc, e;

    errno = 0;
    rc = setrlimit(-1, &rl);
    check(rc == -1 && errno == EINVAL, "setrlimit(-1) fails EINVAL", "");
    errno = 0;
    rc = setrlimit(RLIM_NLIMITS, &rl);
    check(rc == -1 && errno == EINVAL, "setrlimit(RLIM_NLIMITS) fails EINVAL",
          "");
    errno = 0;
    rc = setrlimit(RLIMIT_CPU, NULL);
    check(rc == -1 && errno == EFAULT, "setrlimit(NULL) rejects the pointer", "");
    errno = 0;
    rc = getrlimit(RLIM_NLIMITS, &got);
    check(rc == -1 && errno == EINVAL, "getrlimit(RLIM_NLIMITS) fails EINVAL",
          "");
    errno = 0;
    rc = getrlimit(RLIMIT_CPU, NULL);
    check(rc == -1 && errno == EFAULT, "getrlimit(NULL) rejects the pointer", "");
    errno = 0;
    rc = setrlimit(RLIMIT_NOFILE, &rl);
    e = errno;
    check(rc == -1 && e == ENOSYS, "setrlimit(RLIMIT_NOFILE) fails ENOSYS", "");
    rc = getrlimit(RLIMIT_CPU, &got);
    check(rc == 0 && got.rlim_cur == RLIM_INFINITY &&
              got.rlim_max == RLIM_INFINITY,
          "getrlimit(RLIMIT_CPU) reads back infinity", "");
}

int rlimit_cpu_child(void)
{
    struct rlimit rl = {RLIMIT_TEST_SECS, RLIMIT_TEST_SECS}, got = {0, 0};
    struct rlimit bad = {RLIMIT_TEST_SECS + 1, RLIMIT_TEST_SECS};
    struct rlimit raise = {RLIMIT_TEST_SECS, RLIM_INFINITY};

    if (setrlimit(RLIMIT_CPU, &bad) != -1 || errno != EINVAL)
        return 2;
    if (setrlimit(RLIMIT_CPU, &rl) != 0)
        return 4;
    if (setrlimit(RLIMIT_CPU, &raise) != -1 || errno != EPERM)
        return 3;
    if (getrlimit(RLIMIT_CPU, &got) != 0 || got.rlim_cur != RLIMIT_TEST_SECS ||
        got.rlim_max != RLIMIT_TEST_SECS)
        return 5;
    for (;;)
        ;
}

/* The spinning child, held until the parent lets it spin: it writes a byte to
 * descriptor ready once it runs, then waits for one on descriptor go.
 */
int rlimit_cpu_gated_child(const char *ready, const char *go)
{
    char c = 'r';

    if (write(atoi(ready), &c, 1) != 1 || read(atoi(go), &c, 1) != 1)
        return 6;
    return rlimit_cpu_child();
}

/* Inheritance: a limit set before posix_spawn applies to the new process, which
 * starts with its own CPU clock at 0 and is stopped by the inherited limit. The
 * middle process sets the limit and sleeps (so it is not itself at risk), the
 * grandchild checks the pair read back and spins until the limit stops it.
 */
int rlimit_inherit_grandchild(void)
{
    struct rlimit got = {0, 0};
    uint64_t end = clock_ns(CLOCK_MONOTONIC) + 15 * RLIMIT_TEST_SECS * 1000000000ULL;

    if (getrlimit(RLIMIT_CPU, &got) != 0 || got.rlim_cur != RLIMIT_TEST_SECS ||
        got.rlim_max != RLIMIT_TEST_SECS)
        return 6;

    /* Bounded, so a broken inheritance fails the test instead of leaving an
     * orphaned spinner on a hart for the rest of the run.
     */
    while (clock_ns(CLOCK_MONOTONIC) < end)
        ;
    return 9;
}

int rlimit_inherit_child(void)
{
    struct rlimit rl = {RLIMIT_TEST_SECS, RLIMIT_TEST_SECS};
    char *argv[] = {"syscall_testing", "--rlimit-inherit-grandchild", NULL};
    pid_t pid;
    int status = 0;

    if (setrlimit(RLIMIT_CPU, &rl) != 0)
        return 4;
    if (posix_spawn(&pid, "/bin/syscall_testing", NULL, NULL, argv, NULL) != EOK)
        return 5;
    if (waitpid(pid, &status, 0) != pid)
        return 7;

    /* Stopped by SIGXCPU (not a normal exit, so not the 6 of a bad readback).
     */
    return WIFEXITED(status) ? 8 : 0;
}

/* User and system CPU time of every child this process has reaped; false when
 * it cannot be read.
 */
static bool children_cpu_ns(uint64_t *user, uint64_t *sys)
{
    struct rusage ru;

    if (getrusage(RUSAGE_CHILDREN, &ru) != 0)
        return false;
    *user = (uint64_t) ru.ru_utime.tv_sec * 1000000000ULL +
            (uint64_t) ru.ru_utime.tv_usec * 1000ULL;
    *sys = (uint64_t) ru.ru_stime.tv_sec * 1000000000ULL +
           (uint64_t) ru.ru_stime.tv_usec * 1000ULL;
    return true;
}

/* How one spinning child ended: whether it was reaped, its status, and the
 * user and system time it was billed (RUSAGE_CHILDREN deltas).
 */
struct rlimit_stop {
    pid_t pid;
    bool reaped, measured;
    int status;
    uint64_t user, sys, wall;
};

/* Spawn the gated child, arm the force_ready stall for it while it waits, then
 * let it spin. The stall is meant for the kill, not for a force_ready in the
 * child's startup, so it is armed once the child has started; and the child has
 * used next to none of its limit then, however long arming takes.
 */
static bool rlimit_spawn_stalled(const char *stall_ms, pid_t *child)
{
    char ready_fd[12], go_fd[12], pid[12], c = 'g';
    char *argv[] = {"syscall_testing", "--rlimit-cpu-gated-child", ready_fd, go_fd, NULL};
    int ready[2], go[2], rc;
    bool ok = false;

    if (pipe(ready) != 0) {
        test_fail("rlimit_cpu kill stall", "pipe failed");
        return false;
    }
    if (pipe(go) != 0) {
        test_fail("rlimit_cpu kill stall", "pipe failed");
        goto out_ready;
    }
    snprintf(ready_fd, sizeof ready_fd, "%d", ready[1]);
    snprintf(go_fd, sizeof go_fd, "%d", go[0]);
    rc = posix_spawn(child, "/bin/syscall_testing", NULL, NULL, argv, NULL);
    /* Only the child writes ready now, so its death ends the wait below. */
    close(ready[1]);
    ready[1] = -1;
    if (rc != EOK) {
        test_fail("rlimit_cpu spawn", strerror(rc));
        goto out;
    }
    snprintf(pid, sizeof pid, "%d", (int) *child);
    if (!test_read_full(ready[0], &c, 1, 20 * RLIMIT_TEST_SECS * 1000))
        test_fail("rlimit_cpu kill stall", "the child did not start");
    else if (inject_run("stall-force-ready", pid, stall_ms) != 0)
        test_fail("rlimit_cpu kill stall", "cannot arm force-ready");
    else if (write(go[1], &c, 1) != 1)
        test_fail("rlimit_cpu kill stall", "cannot release the child");
    else
        ok = true;
    if (!ok) {
        (void) kill(*child, SIGKILL);
        (void) waitpid(*child, NULL, 0);
    }
out:
    close(go[0]);
    close(go[1]);
out_ready:
    close(ready[0]);
    if (ready[1] != -1)
        close(ready[1]);
    return ok;
}

/* Spawn the spinning child, wait for its limit to stop it (killing it at a
 * deadline otherwise) and fill *st; false if it could not be started. When
 * stall_ms is set, waking the child's blocked thread in the kill takes that
 * long.
 */
static bool rlimit_cpu_run(const char *stall_ms, struct rlimit_stop *st)
{
    char *argv[] = {"syscall_testing", "--rlimit-cpu-child", NULL};
    struct timespec nap = {.tv_sec = 0, .tv_nsec = 10000000};
    uint64_t limit = RLIMIT_TEST_SECS * 1000000000ULL;
    uint64_t user0 = 0, sys0 = 0, user1 = 0, sys1 = 0, w0, deadline;
    pid_t r = 0;
    int rc;

    memset(st, 0, sizeof *st);
    if (stall_ms) {
        if (!rlimit_spawn_stalled(stall_ms, &st->pid))
            return false;
    } else {
        rc = posix_spawn(&st->pid, "/bin/syscall_testing", NULL, NULL, argv, NULL);
        if (rc != EOK) {
            test_fail("rlimit_cpu spawn", strerror(rc));
            return false;
        }
    }
    /* RUSAGE_CHILDREN accumulates every child this process ever reaped (an
     * earlier lap's spinner and the arming helper included), so measure this
     * child, not reaped yet, as a delta.
     */
    st->measured = children_cpu_ns(&user0, &sys0);
    w0 = clock_ns(CLOCK_MONOTONIC);
    deadline = w0 + 20 * limit;
    while ((r = waitpid(st->pid, &st->status, WNOHANG)) == 0 &&
           clock_ns(CLOCK_MONOTONIC) < deadline)
        (void) nanosleep(&nap, NULL);
    if (r == 0) {
        kill(st->pid, SIGKILL);
        (void) waitpid(st->pid, &st->status, 0);
    }
    st->wall = clock_ns(CLOCK_MONOTONIC) - w0;
    st->reaped = r == st->pid;
    st->measured = st->measured && children_cpu_ns(&user1, &sys1) &&
                   user1 >= user0 && sys1 >= sys0;
    if (st->measured) {
        st->user = user1 - user0;
        st->sys = sys1 - sys0;
    }
    return true;
}

/* The limit is checked by the tick against the whole charge, so the stop is
 * never early, and the thread that sees it past the limit takes the kill
 * without returning to user mode: its user time lands within max(1%, 2 x
 * resolution) past the limit. The kill's own cost is system time
 * (docs/rt-budgets.md, "RLIMIT_CPU stop").
 */
static void rlimit_cpu_check(const struct rlimit_stop *st,
                             uint64_t min_sys,
                             const char *what)
{
    struct timespec res;
    uint64_t res_ns = 0, tol, limit = RLIMIT_TEST_SECS * 1000000000ULL;
    bool stopped;
    char detail[240], name[120];

    if (clock_getres(CLOCK_MONOTONIC, &res) == 0)
        res_ns = ts_ns(&res);
    tol = limit / 100 > 2 * res_ns ? limit / 100 : 2 * res_ns;
    snprintf(detail, sizeof detail,
             "reaped=%d status=0x%x measured=%d user=%llu sys=%llu limit=%llu "
             "tol=%llu wall=%llu res=%llu",
             st->reaped, st->status, st->measured,
             (unsigned long long) st->user, (unsigned long long) st->sys,
             (unsigned long long) limit, (unsigned long long) tol,
             (unsigned long long) st->wall, (unsigned long long) res_ns);
    stopped = st->reaped && WIFSIGNALED(st->status) &&
              WTERMSIG(st->status) == SIGXCPU;
    snprintf(name, sizeof name, "rlimit_cpu%s: spinning child is stopped by "
             "SIGXCPU", what);
    check(stopped, name, detail);
    snprintf(name, sizeof name, "rlimit_cpu%s: the stop is not early by more "
             "than max(1%%, 2 x resolution)", what);
    check(stopped && st->measured && st->user + st->sys + tol >= limit, name,
          detail);
    snprintf(name, sizeof name, "rlimit_cpu%s: user time stops within max(1%%, "
             "2 x resolution) past the limit", what);
    check(stopped && st->measured && st->user <= limit + tol, name, detail);
    snprintf(name, sizeof name, "rlimit_cpu%s: the kill is billed as system "
             "time", what);
    check(stopped && st->measured && st->sys >= min_sys, name, detail);
}

static void test_rlimit_cpu_kill(void)
{
    struct rlimit_stop st;

    if (rlimit_cpu_run(NULL, &st))
        rlimit_cpu_check(&st, 1, "");
}

/* The kill's cost must not count against the limit however long it takes:
 * hold the force_ready that wakes the child's blocked thread in the kill for
 * 50 ms, and the child's user time must still land in the bound, with the
 * stall in its system time. Needs a debug-inject kernel.
 */
void test_rlimit_cpu_kill_stall(void)
{
    struct rlimit_stop st;

    if (inject_run("alloc-status", NULL, NULL) != 0) {
        test_skip("rlimit_cpu kill stall", "needs a debug-inject kernel");
        return;
    }
    if (!rlimit_cpu_run("50", &st))
        return;
    check(inject_run("site-status", "force-ready", NULL) == 0,
          "rlimit_cpu kill stall: the kill took the force_ready stall", "");
    rlimit_cpu_check(&st, 50000000ULL, " kill stall");
}

static void test_rlimit_inherit(void)
{
    char *argv[] = {"syscall_testing", "--rlimit-inherit-child", NULL};
    struct timespec nap = {.tv_sec = 0, .tv_nsec = 10000000};
    uint64_t deadline = clock_ns(CLOCK_MONOTONIC) +
                        20 * RLIMIT_TEST_SECS * 1000000000ULL;
    pid_t pid, r = 0;
    int status = 0, rc;
    char detail[100];

    rc = posix_spawn(&pid, "/bin/syscall_testing", NULL, NULL, argv, NULL);
    if (rc != EOK) {
        test_fail("rlimit inherit spawn", strerror(rc));
        return;
    }
    while ((r = waitpid(pid, &status, WNOHANG)) == 0 &&
           clock_ns(CLOCK_MONOTONIC) < deadline)
        (void) nanosleep(&nap, NULL);
    if (r == 0) {
        kill(pid, SIGKILL);
        (void) waitpid(pid, &status, 0);
    }
    snprintf(detail, sizeof detail, "reaped=%d status=0x%x", r == pid, status);
    check(r == pid && WIFEXITED(status) && WEXITSTATUS(status) == 0,
          "rlimit_cpu: spawned child inherits the limit and is stopped by it",
          detail);
}

/* K11: RLIMIT_AS and RLIMIT_DATA are enforced when a mapping is created. Only
 * the soft limit is lowered, so the hard limit stays RLIM_INFINITY and each
 * case restores the process's limits when it is done.
 *
 * The process's usage is not exported, so rlm_usage finds it: with the soft
 * limit at L bytes a one-page private anonymous mapping fits exactly when usage
 * + page <= L, so a binary search over L recovers usage to the page. The cases
 * then set the limit to usage plus RLM_N chunks and check where mapping stops.
 */
#define RLM_PAGE 4096UL
#define RLM_CHUNK (64UL * 1024)
#define RLM_N 8
#define RLM_MAX_PAGES (1UL << 28) /* 1 TiB, above any usage here */
#define RLM_FAILED ((size_t) -1)
#define RLM_MALLOC (256UL * 1024) /* above malloc's direct-map threshold */

static int rlm_set(int res, rlim_t cur)
{
    struct rlimit rl = {cur, RLIM_INFINITY};

    return setrlimit(res, &rl);
}

static void *rlm_map(size_t len)
{
    return mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1,
                0);
}

/* errno of a mapping of len with flags, or 0 if it fit (it is undone). */
static int rlm_try_mapf(size_t len, int flags)
{
    void *p;

    errno = 0;
    p = mmap(NULL, len, PROT_READ | PROT_WRITE, flags, -1, 0);
    if (p == MAP_FAILED)
        return errno ? errno : -1;
    (void) munmap(p, len);
    return 0;
}

static int rlm_try_map(size_t len)
{
    return rlm_try_mapf(len, MAP_PRIVATE | MAP_ANON);
}

/* Bytes of res in use, or RLM_FAILED. Leaves the soft limit at RLIM_INFINITY.
 */
static size_t rlm_usage(int res)
{
    size_t lo = 0, hi = RLM_MAX_PAGES;

    while (hi - lo > 1) {
        size_t mid = lo + (hi - lo) / 2;

        if (rlm_set(res, mid * RLM_PAGE) != 0)
            break;
        if (rlm_try_map(RLM_PAGE) == 0)
            hi = mid;
        else
            lo = mid;
    }
    if (rlm_set(res, RLIM_INFINITY) != 0 || hi - lo > 1 || hi == RLM_MAX_PAGES)
        return RLM_FAILED;
    return (hi - 1) * RLM_PAGE;
}

/* Map RLM_CHUNK pieces into v[] until one fails or max are held.
 *
 * Returns the count; *err is the failing errno, or 0 if none failed.
 */
static int rlm_fill(void **v, int max, int *err)
{
    int n = 0;

    *err = 0;
    while (n < max) {
        void *p = rlm_map(RLM_CHUNK);

        if (p == MAP_FAILED) {
            *err = errno;
            break;
        }
        v[n++] = p;
    }
    return n;
}

static void rlm_unmap(void **v, int n)
{
    for (int i = 0; i < n; i++)
        (void) munmap(v[i], RLM_CHUNK);
}

static void test_rlimit_as(void)
{
    void *v[RLM_N + 1], *p;
    struct rlimit got = {0, 0};
    size_t use, use2, lim;
    int n, err, fixed_ok = 1;
    char detail[160];

    use = rlm_usage(RLIMIT_AS);
    if (use == RLM_FAILED) {
        test_fail("rlimit_as: usage probe", strerror(errno));
        return;
    }
    lim = use + RLM_N * RLM_CHUNK;
    if (rlm_set(RLIMIT_AS, lim) != 0) {
        test_fail("rlimit_as: setrlimit", strerror(errno));
        return;
    }
    check(getrlimit(RLIMIT_AS, &got) == 0 && got.rlim_cur == lim &&
              got.rlim_max == RLIM_INFINITY,
          "rlimit_as: getrlimit reads back the soft limit", "");

    err = rlm_try_map(RLM_N * RLM_CHUNK + RLM_PAGE);
    check(err == ENOMEM, "rlimit_as: mmap past the limit fails ENOMEM",
          strerror(err));

    n = rlm_fill(v, RLM_N + 1, &err);
    snprintf(detail, sizeof detail, "mapped=%d of %d errno=%d", n, RLM_N, err);
    check(n == RLM_N && err == ENOMEM,
          "rlimit_as: mapping stops exactly at the limit", detail);

    /* At the limit, a MAP_FIXED remap of a held chunk is net zero. */
    for (int i = 0; n > 0 && i < 16; i++) {
        p = mmap(v[0], RLM_CHUNK, PROT_READ | PROT_WRITE,
                 MAP_PRIVATE | MAP_ANON | MAP_FIXED, -1, 0);
        if (p != v[0]) {
            fixed_ok = 0;
            break;
        }
    }
    check(n > 0 && fixed_ok,
          "rlimit_as: MAP_FIXED replacement at the limit is charged net", "");
    err = rlm_try_map(RLM_PAGE);
    check(err == ENOMEM, "rlimit_as: limit still full after the replacements",
          strerror(err));

    /* A growing malloc needs a fresh mapping, so it fails at the limit too. */
    errno = 0;
    p = malloc(RLM_MALLOC);
    err = errno;
    free(p);
    check(!p && err == ENOMEM, "rlimit_as: a growing malloc fails ENOMEM",
          strerror(err));

    rlm_unmap(v, n);
    (void) rlm_set(RLIMIT_AS, RLIM_INFINITY);
    p = malloc(RLM_MALLOC);
    check(p != NULL, "rlimit_as: malloc succeeds after raising the limit", "");
    free(p);
    err = rlm_try_map(RLM_N * RLM_CHUNK + RLM_PAGE);
    check(err == 0, "rlimit_as: raising the limit lets the mapping succeed",
          strerror(err));

    use2 = rlm_usage(RLIMIT_AS);
    snprintf(detail, sizeof detail, "before=%zu after=%zu", use, use2);
    check(use2 == use, "rlimit_as: munmap uncharges exactly (no drift)",
          detail);
}

/* Two threads map concurrently against one limit. A thread's stack is mapped
 * when it first runs and unmapped after it exits, so the probe waits until
 * both have checked in, and neither exits until both fills are over: the
 * probe then counts both stacks, and the limit leaves room for exactly RLM_N
 * chunks in total.
 */
static _Atomic int rlm_start; /* 1 = limit set, go; -1 = abort */
static _Atomic int rlm_ready, rlm_done, rlm_racers;

struct rlm_racer {
    void *v[RLM_N + 1];
    int n, err;
};

static void *rlm_race(void *arg)
{
    struct rlm_racer *r = arg;
    int go;

    atomic_fetch_add(&rlm_ready, 1);
    while ((go = atomic_load(&rlm_start)) == 0)
        sched_yield();
    if (go > 0)
        r->n = rlm_fill(r->v, RLM_N + 1, &r->err);
    atomic_fetch_add(&rlm_done, 1);
    while (atomic_load(&rlm_done) < atomic_load(&rlm_racers))
        sched_yield();
    return NULL;
}

static void test_rlimit_as_concurrent(void)
{
    struct rlm_racer r[2];
    pthread_t t[2];
    size_t use = RLM_FAILED;
    int made = 0;
    char detail[160];

    memset(r, 0, sizeof r);
    atomic_store(&rlm_start, 0);
    atomic_store(&rlm_ready, 0);
    atomic_store(&rlm_done, 0);
    while (made < 2 && pthread_create(&t[made], NULL, rlm_race, &r[made]) == 0)
        made++;
    atomic_store(&rlm_racers, made);
    while (atomic_load(&rlm_ready) < made)
        sched_yield();
    if (made == 2)
        use = rlm_usage(RLIMIT_AS);
    if (use != RLM_FAILED && rlm_set(RLIMIT_AS, use + RLM_N * RLM_CHUNK) != 0)
        use = RLM_FAILED;
    atomic_store(&rlm_start, use != RLM_FAILED ? 1 : -1);
    for (int i = 0; i < made; i++)
        (void) pthread_join(t[i], NULL);
    (void) rlm_set(RLIMIT_AS, RLIM_INFINITY);

    snprintf(detail, sizeof detail, "threads=%d use=%zu got=%d+%d errno=%d,%d",
             made, use, r[0].n, r[1].n, r[0].err, r[1].err);
    check(made == 2 && use != RLM_FAILED && r[0].n + r[1].n == RLM_N &&
              r[0].err == ENOMEM && r[1].err == ENOMEM,
          "rlimit_as: two concurrent mappers share the limit exactly", detail);
    rlm_unmap(r[0].v, r[0].n);
    rlm_unmap(r[1].v, r[1].n);
}

/* A MAP_STACK mapping with a guard is charged as data for its stack part
 * only, which is what its munmap takes back: charging the guard as well left
 * the guard's size counted for good after each such mapping went away.
 */
static void test_rlimit_data_stack_guard(void)
{
    const size_t guard = RLM_MALLOC, len = guard + RLM_PAGE;
    size_t use0, use1;
    char detail[96];
    int failed = 0;

    use0 = rlm_usage(RLIMIT_DATA);
    for (int i = 0; i < RLM_N; i++) {
        void *p = mmap(NULL, len, PROT_READ | PROT_WRITE,
                       MAP_PRIVATE | MAP_ANON | MAP_STACK, -1, (off_t) guard);

        if (p == MAP_FAILED) {
            failed = errno ? errno : -1;
            break;
        }
        (void) munmap(p, len);
    }
    use1 = rlm_usage(RLIMIT_DATA);
    snprintf(detail, sizeof detail, "map errno %d, usage %zu before, %zu after",
             failed, use0, use1);
    check(!failed && use0 != RLM_FAILED && use1 == use0,
          "rlimit_data: a stack's guard is not left charged", detail);
}

/* RLIMIT_DATA caps private anonymous memory, which is what malloc grows
 * through: a growing malloc fails ENOMEM at the limit and succeeds once the
 * limit is raised. A shared mapping is not data and still fits.
 */
#define RLM_MALLOC_MAX 64

static void test_rlimit_data(void)
{
    const size_t big = 4 * RLM_MALLOC + RLM_PAGE;
    void *blk[RLM_MALLOC_MAX], *p;
    size_t use, lim;
    int n = 0, err = 0;
    char detail[160];

    use = rlm_usage(RLIMIT_DATA);
    if (use == RLM_FAILED) {
        test_fail("rlimit_data: usage probe", strerror(errno));
        return;
    }
    lim = use + 4 * RLM_MALLOC;
    if (rlm_set(RLIMIT_DATA, lim) != 0) {
        test_fail("rlimit_data: setrlimit", strerror(errno));
        return;
    }

    err = rlm_try_map(big);
    check(err == ENOMEM, "rlimit_data: private mmap past the limit fails ENOMEM",
          strerror(err));

    /* MAP_ELF and MAP_STACK are not a way out: anonymous private memory is data
     * either way.
     */
    err = rlm_try_mapf(big, MAP_PRIVATE | MAP_ANON | MAP_ELF);
    check(err == ENOMEM, "rlimit_data: MAP_ELF anonymous mmap is charged as data",
          strerror(err));
    err = rlm_try_mapf(big, MAP_PRIVATE | MAP_ANON | MAP_STACK);
    check(err == ENOMEM, "rlimit_data: MAP_STACK anonymous mmap is charged as data",
          strerror(err));

    err = rlm_try_mapf(big, MAP_SHARED | MAP_ANON);
    check(err == 0, "rlimit_data: a shared mapping is not charged as data",
          strerror(err));

    errno = 0;
    while (n < RLM_MALLOC_MAX && (blk[n] = malloc(RLM_MALLOC)) != NULL) {
        memset(blk[n], 0xa5, RLM_MALLOC);
        n++;
    }
    err = errno;
    snprintf(detail, sizeof detail, "allocated=%d errno=%d", n, err);
    check(n <= 4 && err == ENOMEM,
          "rlimit_data: a growing malloc fails ENOMEM at the limit", detail);

    (void) rlm_set(RLIMIT_DATA, RLIM_INFINITY);
    p = malloc(RLM_MALLOC);
    check(p != NULL, "rlimit_data: malloc succeeds after raising the limit", "");
    free(p);
    while (n > 0)
        free(blk[--n]);
}

/* Q34: 1 ns nanosleep storm on a tickless hart. The sleeper is pinned to hart 1
 * and a watchdog counter to hart 2; the sleeper checks the watchdog advances in
 * every 100 ms window, i.e. that a storm of sub-tick timer deadlines does not
 * wedge or starve another hart. With fewer than three online harts there is no
 * hart for the watchdog: the sleeper runs alone on the last hart and only the
 * completion, monotonic-time and interrupt checks apply.
 *
 * Each sleep is woken across harts (the boot hart owns the timer wheel), so a
 * wakeup lost on the way to an idle sleeper hart costs an IDLE_MAX_SLEEP_NS
 * backstop; a few thousand of those exhaust the deadline.
 */
enum { STORM_CALLS = 100000, STORM_WINDOW_NS = 100000000 };
/* A relative 1 ns sleep whose deadline has passed fires at the next timer
 * expiry. With the boot hart busy that can be a whole 1 ms tick, so the worst
 * case for STORM_CALLS is 100 s: a deadline of exactly that has no margin.
 * Half as much again covers a loaded host; a run that needs more than one tick
 * per call on average still fails.
 */
#define STORM_DEADLINE_NS 150000000000ULL /* 150 s */
#define STORM_INTR_SLACK 64

struct storm_ctx {
    _Atomic uint64_t counter;
    _Atomic int stop;
    _Atomic int pinned; /* 1 = watchdog pinned, -1 = pin failed */
    int sleeper_cpu, watchdog_cpu;
    uint64_t elapsed_ns, last_sample_ns;
    unsigned long eintr_retries;
    long backward, nanosleep_errors, stalled_windows, windows;
    int first_errno;
    int clock_rc, clock_errno;
    bool sleeper_pin_failed;
    bool deadline;
    bool clock_before_start;
    long done; /* calls completed before the loop ended */
    long intr_before, intr_after;
};

static int storm_pin(unsigned cpu)
{
    size_t bytes = sizeof(struct _thread_runmask) + 2U * sizeof(unsigned);
    struct _thread_runmask *m = calloc(1U, bytes);
    unsigned *runmask;
    unsigned mask = 0;
    int rc;

    if (!m)
        return -1;
    RMSK_SET(cpu, &mask);
    m->size = 1U;
    runmask = (unsigned *) (m + 1);
    runmask[0] = mask; /* run mask */
    runmask[1] = 0; /* inherit mask: 0 leaves the process default alone */
    rc = thread_ctl(RTMUX_TCTL_RUNMASK_GET_AND_SET_INHERIT, m);
    free(m);
    return rc;
}

/* "timer.<hart>.intr" from /sys/kstats, or -1 if the key is unreadable. */
static long storm_intr(int cpu)
{
    char key[32], buf[8192];
    ssize_t n;
    size_t klen;
    char *p;
    int fd = open("/sys/kstats", O_RDONLY);

    if (fd < 0)
        return -1;
    n = read(fd, buf, sizeof buf - 1);
    (void) close(fd);
    if (n <= 0)
        return -1;
    buf[n] = '\0';
    klen = (size_t) snprintf(key, sizeof key, "timer.%d.intr=", cpu);
    p = strstr(buf, key);
    if (!p || (p != buf && p[-1] != '\n'))
        return -1;
    return strtol(p + klen, NULL, 10);
}

static void *storm_watchdog(void *arg)
{
    struct storm_ctx *c = arg;

    atomic_store(&c->pinned, storm_pin((unsigned) c->watchdog_cpu) == 0 ? 1 : -1);
    while (!atomic_load(&c->stop))
        atomic_fetch_add_explicit(&c->counter, 1, memory_order_relaxed);
    return NULL;
}

static void *storm_sleeper(void *arg)
{
    struct storm_ctx *c = arg;
    struct timespec quiet = {.tv_sec = 0, .tv_nsec = STORM_WINDOW_NS};
    struct timespec sample;
    uint64_t t0, win_start, win_count;

    if (storm_pin((unsigned) c->sleeper_cpu) != 0) {
        c->sleeper_pin_failed = true;
        return NULL;
    }
    (void) nanosleep(&quiet, NULL); /* quiet interval: hart goes tickless */
    c->intr_before = storm_intr(c->sleeper_cpu);
    if ((c->clock_rc = clock_gettime(CLOCK_MONOTONIC, &sample)) != 0) {
        c->clock_errno = errno;
        return NULL;
    }
    t0 = c->last_sample_ns = win_start = ts_ns(&sample);
    win_count = atomic_load(&c->counter);
    for (int i = 0; i < STORM_CALLS; i++) {
        struct timespec req = {.tv_sec = 0, .tv_nsec = 1}, rem;
        uint64_t now;

        while (nanosleep(&req, &rem) != 0) {
            int err = errno;
            if (err != EINTR) {
                if (!c->nanosleep_errors)
                    c->first_errno = err;
                c->nanosleep_errors++;
                break;
            }
            c->eintr_retries++;
            req = rem;
        }
        c->done = i + 1;
        if ((c->clock_rc = clock_gettime(CLOCK_MONOTONIC, &sample)) != 0) {
            c->clock_errno = errno;
            break;
        }
        now = ts_ns(&sample);
        if (now < c->last_sample_ns)
            c->backward++;
        c->last_sample_ns = now;
        if (now < t0) {
            c->clock_before_start = true;
            break;
        }
        c->elapsed_ns = now - t0;
        c->deadline = c->elapsed_ns > STORM_DEADLINE_NS;
        if (c->deadline)
            break;
        if (c->watchdog_cpu >= 0 && now >= win_start &&
            now - win_start >= STORM_WINDOW_NS) {
            uint64_t cnt = atomic_load(&c->counter);

            c->windows++;
            if (cnt == win_count)
                c->stalled_windows++;
            win_count = cnt;
            win_start = now;
        }
    }
    c->intr_after = storm_intr(c->sleeper_cpu);
    return NULL;
}

/* A thread that keeps hart 0, the boot hart, busy until told to stop. */
struct storm_hog_ctx {
    atomic_int pinned; /* 0 = pending, 1 = pinned, -1 = failed */
    atomic_bool stop;
};

static void *storm_hog(void *arg)
{
    struct storm_hog_ctx *ctx = arg;
    bool pinned = storm_pin(0) == 0;

    atomic_store(&ctx->pinned, pinned ? 1 : -1);
    if (pinned)
        while (!atomic_load_explicit(&ctx->stop, memory_order_relaxed))
            ;
    return NULL;
}

/* A worker may still access its context if the join fails. */
static void storm_join(pthread_t worker, const char *label)
{
    int rc = pthread_join(worker, NULL);

    if (rc != 0) {
        test_fail(label, strerror(rc));
        _exit(EXIT_FAILURE);
    }
}

/* Exercise the one-tick fallback with the boot hart busy. */
void test_nanosleep_1ns_storm_hog(void)
{
    struct storm_hog_ctx ctx = {0};
    pthread_t hog;
    int pinned, rc;

    rc = pthread_create(&hog, NULL, storm_hog, &ctx);
    if (rc != 0) {
        test_fail("nanosleep_1ns_storm with the boot hart busy", strerror(rc));
        return;
    }
    while ((pinned = atomic_load(&ctx.pinned)) == 0)
        sched_yield();
    check(pinned == 1, "nanosleep_1ns_storm busy worker pinned to hart 0",
          "worker affinity setup failed");
    if (pinned == 1)
        test_nanosleep_1ns_storm();
    atomic_store(&ctx.stop, true);
    storm_join(hog, "nanosleep_1ns_storm busy worker join");
}

void test_nanosleep_1ns_storm(void)
{
    static struct storm_ctx c;
    pthread_t wd, sl;
    char detail[512];
    long harts = sysconf(_SC_NPROCESSORS_ONLN);
    bool watchdog = harts >= 3;
    int rc;

    if (harts < 1) {
        test_fail("nanosleep_1ns_storm fixture", "no online harts");
        return;
    }
    /* Each call starts afresh: a stop flag left set by the last call ends the
     * watchdog at once, and the counts it left would add to these.
     */
    c = (struct storm_ctx) {0};
    c.sleeper_cpu = watchdog ? 1 : (int) harts - 1;
    c.watchdog_cpu = watchdog ? 2 : -1;
    c.intr_before = c.intr_after = -1;
    if (!watchdog) {
        atomic_store(&c.pinned, 1);
    } else {
        rc = pthread_create(&wd, NULL, storm_watchdog, &c);
        if (rc != 0) {
            test_fail("nanosleep_1ns_storm watchdog creation", strerror(rc));
            return;
        }
    }
    while (!atomic_load(&c.pinned))
        (void) sched_yield();
    rc = pthread_create(&sl, NULL, storm_sleeper, &c);
    if (rc != 0) {
        atomic_store(&c.stop, 1);
        test_fail("nanosleep_1ns_storm sleeper creation", strerror(rc));
        if (watchdog)
            storm_join(wd, "nanosleep_1ns_storm watchdog join");
        return;
    }
    storm_join(sl, "nanosleep_1ns_storm sleeper join");
    atomic_store(&c.stop, 1);
    if (watchdog)
        storm_join(wd, "nanosleep_1ns_storm watchdog join");

    /* Keep the historical failed= aggregate for log readers. */
    long failed = c.sleeper_pin_failed ? -1L :
        c.nanosleep_errors + c.deadline + (c.clock_rc != 0) + c.clock_before_start;
    bool completed = !c.sleeper_pin_failed && !c.nanosleep_errors && !c.clock_rc &&
                     !c.deadline && !c.backward && !c.clock_before_start &&
                     c.done == STORM_CALLS;

    snprintf(detail, sizeof detail,
             "calls=%ld/%d failed=%ld backward=%ld windows=%ld stalled=%ld "
             "elapsed_ns=%llu intr_delta=%ld deadline=%d nanosleep_errno=%d "
             "clock_before_start=%d sleeper_pin_failed=%d watchdog_pin_failed=%d clock_errno=%d "
             "nanosleep_errors=%ld clock_rc=%d last_sample_ns=%llu eintr_retries=%lu",
             c.done, STORM_CALLS, failed, c.backward, c.windows,
             c.stalled_windows, (unsigned long long) c.elapsed_ns,
             c.intr_before >= 0 && c.intr_after >= 0
                 ? c.intr_after - c.intr_before
                 : -1L,
             c.deadline, c.first_errno, c.clock_before_start,
             c.sleeper_pin_failed, atomic_load(&c.pinned) < 0, c.clock_errno,
             c.nanosleep_errors, c.clock_rc, (unsigned long long) c.last_sample_ns,
             c.eintr_retries);
    printf("  nanosleep_1ns_storm: %s\n", detail);
    if (watchdog)
        check(completed && atomic_load(&c.pinned) == 1 && c.windows > 0 && !c.stalled_windows,
              "nanosleep_1ns_storm completes, time monotonic, watchdog advances",
              detail);
    else
        check(completed,
              "nanosleep_1ns_storm completes, time monotonic (no watchdog hart)",
              detail);

    /* Upper bound on the sleeper hart's STIMER interrupts. Each 1 ns sleep arms
     * one deadline, and one deadline costs at most one interrupt (a sleep that
     * finds its deadline already past takes none), so the calls contribute <=
     * STORM_CALLS. On top of that the hart takes at most the periodic heartbeat
     * (one per tick of clock_getres) and at most one round-robin slice expiry
     * per tick, so 2 * (elapsed / tick + 1); STORM_INTR_SLACK covers the two
     * /sys/kstats reads (roottask IPC on this hart) and wakeups that predate
     * the first sample. An unbounded count means the interrupt path re-fires
     * without advancing (a livelock), which is what the bound is there to
     * catch; it deliberately has no lower bound, since a sleep may legitimately
     * finish without an interrupt.
     */
    {
        struct timespec res;
        uint64_t tick_ns = 0, bound;
        long delta;

        if (clock_getres(CLOCK_MONOTONIC, &res) == 0)
            tick_ns = (uint64_t) res.tv_sec * 1000000000ULL + (uint64_t) res.tv_nsec;
        if (tick_ns == 0)
            tick_ns = 1000000ULL; /* unreadable: assume a 1 ms tick */
        delta = c.intr_after - c.intr_before;
        bound = STORM_CALLS + 2 * (c.elapsed_ns / tick_ns + 1) + STORM_INTR_SLACK;
        snprintf(detail, sizeof detail,
                 "intr_delta=%ld bound=%llu tick_ns=%llu elapsed_ns=%llu", delta,
                 (unsigned long long) bound, (unsigned long long) tick_ns,
                 (unsigned long long) c.elapsed_ns);
        check(c.intr_before >= 0 && c.intr_after >= c.intr_before &&
                  (uint64_t) delta <= bound,
              "nanosleep_1ns_storm timer interrupt delta within bound", detail);
    }
}

/* CPU-time billing, also run alone by syscall_testing --cputime. */
void test_cputime(void)
{
    test_cputime_short_bursts();
    test_cputime_two_threads();
    test_cputime_process_monotonic();
    test_cputime_remote_monotonic();
    test_cputime_yield_steal_stress();
}

/* Entry point */

void test_timers(void)
{
    /* POSIX timer wrappers */
    test_posix_timer_create_delete();
    test_posix_timer_create_invalid_args();
    test_posix_timer_settime_gettime();
    test_posix_timer_settime_invalid();
    test_posix_timer_settime_concurrent();
    test_posix_timer_getoverrun();
    test_posix_clock_edges();

    /* __timer_create success */
    test_timer_create_realtime();
    test_timer_create_monotonic();
    test_timer_create_softtime();
    test_timer_create_unique_ids();

    /* __timer_create errors */
    test_timer_create_invalid_clock();
    test_timer_create_negative_clock();
    test_timer_create_null_event();
    test_timer_create_unknown_notify_bits();
    test_timer_create_signal_event_rejected();
    test_timer_timeout_undeliverable_event();
    test_timer_relative_max_saturates();
    test_timer_far_value();
    test_clock_settime_out_of_range();
    test_nanosleep_far();
    test_timer_period_max_saturates();
    test_timer_create_notification_bad_coid();

    /* __timer_destroy success */
    test_timer_destroy_valid();

    /* __timer_destroy errors */
    test_timer_destroy_invalid_id();
    test_timer_destroy_negative_id();
    test_timer_destroy_double();

    /* Stress / edge cases */
    test_timer_create_exhaust();
    test_timer_id_reuse();

    test_cputime();
    test_rlimit_negative();
    test_rlimit_cpu_kill();
    test_rlimit_inherit();
    test_rlimit_as();
    test_rlimit_as_concurrent();
    test_rlimit_data();
    test_rlimit_data_stack_guard();
    test_nanosleep_1ns_storm();
}

/* timer_fire_stale: the timer expiry records a due sleep's fire under the
 * wheel lock and delivers it once the lock is released. A sleep that ends by
 * another path in between leaves the recorded fire to reach whatever wait the
 * thread is in by then, and its next sleep must still run its full length.
 * The fixture holds the fire between the record and the delivery
 * (stall-timer-fire), interrupts the first sleep meanwhile, and starts a
 * second; the hold ends once the thread sleeps again. The expiry runs on the
 * boot hart, which the hold keeps with interrupts off, so the test runs on the
 * others and waits there by spinning on the clock and on semaphores, never by
 * a timed sleep. Needs /bin/inject and three harts.
 */
#define FIRE_STALE_FIRST_MS 20
#define FIRE_STALE_SECOND_MS 1000

struct fire_stale {
    sem_t go, again;
    atomic_int woken; /* the first sleep has returned */
    int first_rc, second_rc;
    long long second_ms;
};

static long long fire_stale_now_ms(void)
{
    return (long long) (clock_ns(CLOCK_MONOTONIC) / 1000000);
}

static void *fire_stale_sleeper(void *arg)
{
    struct fire_stale *f = arg;
    struct timespec first = {.tv_nsec = FIRE_STALE_FIRST_MS * 1000000L};
    struct timespec second = {.tv_sec = FIRE_STALE_SECOND_MS / 1000};
    long long t0;

    (void) sem_wait(&f->go);
    f->first_rc = clock_nanosleep(CLOCK_MONOTONIC, 0, &first, NULL);
    atomic_store(&f->woken, 1);
    (void) sem_wait(&f->again);
    t0 = fire_stale_now_ms();
    f->second_rc = clock_nanosleep(CLOCK_MONOTONIC, 0, &second, NULL);
    f->second_ms = fire_stale_now_ms() - t0;
    return NULL;
}

/* Arm the hold for thread tid of pid: /bin/inject's status. */
static int fire_stale_arm(int pid, pthread_t tid, int ms)
{
    char p[16], t[16], m[16];

    snprintf(p, sizeof p, "%d", pid);
    snprintf(t, sizeof t, "%d", (int) tid);
    snprintf(m, sizeof m, "%d", ms);
    return inject_run4("stall-timer-fire", p, t, m);
}

/* One attempt: 1 when the fire was held past the first sleep's end, 0 when
 * the window was missed, -1 when the fixture failed.
 */
static int fire_stale_try(void)
{
    struct fire_stale f = {.first_rc = -1, .second_rc = -1};
    pthread_t sleeper;
    long long t;
    int held = -1;
    char d[128];

    if (sem_init(&f.go, 0, 0) || sem_init(&f.again, 0, 0)) {
        test_fail("timer fire stale fixture", "sem_init");
        return -1;
    }
    if (pthread_create(&sleeper, NULL, fire_stale_sleeper, &f)) {
        test_fail("timer fire stale fixture", "pthread_create");
        goto out;
    }
    if (!test_thread_blocked(sleeper, STATE_SEM) ||
        fire_stale_arm((int) getpid(), sleeper, 3000) != 0) {
        test_fail("timer fire stale fixture", "cannot arm the hold");
        (void) sem_post(&f.go);
        (void) sem_post(&f.again);
        (void) pthread_join(sleeper, NULL);
        goto out;
    }

    /* Let the first sleep start, and give the boot hart time to fire it and
     * take the hold; then end the sleep, unless it has ended already.
     */
    (void) sem_post(&f.go);
    t = fire_stale_now_ms() + FIRE_STALE_FIRST_MS + 200;
    while (fire_stale_now_ms() < t && !atomic_load(&f.woken))
        ;
    if (!atomic_load(&f.woken))
        (void) thread_ctl(RTMUX_TCTL_INTERRUPT, (void *) (long) sleeper);
    t = fire_stale_now_ms() + 3000;
    while (fire_stale_now_ms() < t && !atomic_load(&f.woken))
        ;
    held = atomic_load(&f.woken) && f.first_rc == EINTR;
    if (!held) {
        /* The fire came first: move the hold to a pid that does not exist
         * before the second sleep can meet it.
         */
        (void) fire_stale_arm(INT32_MAX, 0, 1);
    }
    (void) sem_post(&f.again);
    (void) pthread_join(sleeper, NULL);

    /* An interrupt that came before the boot hart fired the first sleep left
     * the hold armed for the second sleep's own fire, which it then held for
     * its full length: the window was missed.
     */
    if (held && f.second_ms >= 2500)
        held = 0;
    if (held) {
        snprintf(d, sizeof d, "second sleep rc %d after %lld ms of %d",
                 f.second_rc, f.second_ms, FIRE_STALE_SECOND_MS);
        check(inject_run("site-wait", "timer-fire", NULL) == 0,
              "the first sleep's fire was held", "the hold was not taken");
        check(f.second_rc == 0 && f.second_ms >= FIRE_STALE_SECOND_MS,
              "a stale timer fire leaves the next sleep to run its length", d);
    }
out:
    (void) sem_destroy(&f.go);
    (void) sem_destroy(&f.again);
    return held;
}

int timer_fire_stale(void)
{
    int held = 0;

    if (sysconf(_SC_NPROCESSORS_ONLN) < 3 ||
        inject_run("alloc-status", NULL, NULL) != 0)
        return TC_EXIT_SKIP;
    (void) test_pin_mask(~1U);
    for (int i = 0; i < 5 && held == 0; i++)
        held = fire_stale_try();
    (void) test_pin_mask(~0U);
    if (held == 0)
        test_fail("timer fire stale fixture",
                  "no attempt held the first sleep's fire past its "
                  "interrupt");
    return 0;
}

/* timer_free_held: deleting a timer whose fire is recorded but not yet
 * delivered neither waits for that delivery nor gives its reservation back
 * before it. A timer with a SIGEV_NOTIFICATION event holds a reserved
 * notification soul, which its delivery draws on.
 *
 * A holder thread arms such a timer, so the fire names it, and waits for its
 * notification. The boot hart records the fire and is held, interrupts off, at
 * its delivery (stall-timer-fire on the holder). Meanwhile this thread, on
 * another hart, deletes the timer and reads soul.notification.reserved: the
 * delete must return within FREE_HELD_LIMIT_US, well short of the
 * FREE_HELD_HOLD_MS hold, and the reservation must still be counted; once the
 * fire is delivered it must be back. A free that gave the reservation back at
 * once fails the second check, and one that waited for the delivery the first.
 *
 * The hook stamps the hold's start and end with the time counter. An attempt
 * counts only if the hold began before the delete and ended after the read, or,
 * for a delete that took too long, began before it; otherwise it is a missed
 * window. The fixture spawns nothing while the hold lasts. Needs /bin/inject
 * and three harts.
 *
 * It covers one delete against one held batch. It does not cover a delete that
 * races the end of a batch or a second batch: the wheel lock orders the delete
 * against the batch's completion, and no hook holds a batch there.
 */
#define FREE_HELD_FIRE_MS 20
#define FREE_HELD_HOLD_MS 50
#define FREE_HELD_INTO_MS 10 /* the delete starts this long after the fire */
#define FREE_HELD_LIMIT_US 20000
#define FREE_HELD_TRIES 3

struct free_held {
    sem_t go;
    timer_t id;
    int chid, rc, got_rc;
};

static uint64_t free_held_ticks(void)
{
    uint64_t t;

    __asm__ volatile("rdtime %0" : "=r"(t));
    return t;
}

static uint64_t free_held_us(uint64_t ticks)
{
    return ticks * 1000000 / SYSPAGE_ENTRY(qtime)->cycles_per_sec;
}

/* Arm the timer from this thread, so its fire names it, then take the fire's
 * notification, waiting at most a second past the hold.
 */
static void *free_held_holder(void *arg)
{
    struct free_held *f = arg;
    struct itimerspec its = {.it_value.tv_nsec = FREE_HELD_FIRE_MS * 1000000L};
    uint64_t ns = (FREE_HELD_FIRE_MS + FREE_HELD_HOLD_MS + 1000) * 1000000ULL;
    struct _notification n;

    (void) sem_wait(&f->go);
    f->rc = timer_settime(f->id, 0, &its, NULL);
    if (f->rc == 0 &&
        __timer_timeout(CLOCK_MONOTONIC, RTMUX_TIMEOUT_RECEIVE, NULL, &ns,
                        NULL) != -1)
        f->got_rc = msg_receive_notification(f->chid, &n, sizeof n, NULL);
    return NULL;
}

/* Spin on the time counter for us microseconds. */
static void free_held_spin(uint64_t us)
{
    uint64_t from = free_held_ticks();

    while (free_held_us(free_held_ticks() - from) < us)
        ;
}

/* The last hold against time counter values from and to: inject's
 * timer-fire-hold status (0 it began by from and ended after to, 4 it ended by
 * to, 5 it began after from, 3 none ended).
 */
static int free_held_hold(uint64_t from, uint64_t to)
{
    char a[24], b[24];

    snprintf(a, sizeof a, "%llu", (unsigned long long) from);
    snprintf(b, sizeof b, "%llu", (unsigned long long) to);
    return inject_run("timer-fire-hold", a, b);
}

/* One attempt: 1 when the delete and the read ran inside the hold, 0 when the
 * window was missed, -1 when the fixture failed.
 */
static int free_held_try(int chid, int coid, long reserved0)
{
    struct free_held f = {.rc = -1, .got_rc = -1, .id = (timer_t) -1,
                          .chid = chid};
    struct sigevent ev;
    pthread_t holder;
    uint64_t t0 = 0, t2 = 0, took = 0;
    bool go_made = false;
    int held = -1, hold = -1, del_rc = -1, del_errno = 0;
    long armed = -1, during = -1, after = -1;
    char d[224];

    SIGEV_NOTIFICATION_INIT(&ev, coid, 10, 50, NULL);

    /* Delete one such timer first, so the delete timed below finds the call's
     * path warm (the library's first call of it binds the symbol).
     */
    f.id = (timer_t) __timer_create(CLOCK_MONOTONIC, &ev);
    if (f.id != (timer_t) -1)
        (void) timer_delete(f.id);
    f.id = (timer_t) __timer_create(CLOCK_MONOTONIC, &ev);
    if (f.id != (timer_t) -1)
        go_made = sem_init(&f.go, 0, 0) == 0;
    if (!go_made || pthread_create(&holder, NULL, free_held_holder, &f) != 0) {
        test_fail("timer free held fixture", strerror(errno));
        goto out;
    }
    if (!test_thread_blocked(holder, STATE_SEM) ||
        fire_stale_arm((int) getpid(), holder, FREE_HELD_HOLD_MS) != 0) {
        test_fail("timer free held fixture", "cannot arm the hold");
        goto join;
    }

    /* The timer's reservation and the holder's own (each thread reserves the
     * notice of its unblock), read before the delete: two above reserved0.
     */
    armed = kstats_value("soul.notification.reserved");

    /* The boot hart fires the timer FREE_HELD_FIRE_MS after the holder arms it
     * and takes the hold at its delivery; this thread acts inside it.
     */
    (void) sem_post(&f.go);
    free_held_spin((FREE_HELD_FIRE_MS + FREE_HELD_INTO_MS) * 1000);
    t0 = free_held_ticks();
    del_rc = timer_delete(f.id);
    took = free_held_us(free_held_ticks() - t0);
    del_errno = del_rc ? errno : 0;
    if (del_rc == 0)
        f.id = (timer_t) -1;
    during = kstats_value("soul.notification.reserved");
    t2 = free_held_ticks();
    held = 0;

join:
    (void) sem_post(&f.go);
    (void) pthread_join(holder, NULL);
    if (held == 0) {
        hold = free_held_hold(t0, t2);
        held = f.rc == 0 &&
               (hold == 0 || (hold == 4 && took >= FREE_HELD_LIMIT_US));
    }
    if (held != 1) {
        if (held == 0)
            printf("  timer free held: missed the window (settime %d, "
                   "notification %d, hold status %d)\n",
                   f.rc, f.got_rc, hold);

        /* The fire came early or late, or the hold ended before the read: move
         * the hold to a pid that does not exist.
         */
        (void) fire_stale_arm(INT32_MAX, 0, 1);
        goto out;
    }
    check(inject_run("site-wait", "timer-fire", NULL) == 0,
          "the boot hart was held in the timer's fire delivery",
          "the hold was not taken");
    snprintf(d, sizeof d, "timer_delete returned %d (errno %d) after %llu us",
             del_rc, del_errno, (unsigned long long) took);
    printf("  timer free held: %s\n", d);
    check(del_rc == 0 && took < FREE_HELD_LIMIT_US,
          "a timer delete does not wait for its own held fire", d);
    if (hold != 0)
        goto out; /* the read came after the hold */
    (void) kstats_wait(-1, "soul.notification.reserved", reserved0, 0, &after);
    snprintf(d, sizeof d,
             "notification.reserved %ld before the timer, %ld with it and its "
             "holder, %ld inside the hold after its delete, %ld after the hold",
             reserved0, armed, during, after);
    check(armed >= reserved0 + 2 && during == armed,
          "the deleted timer's reservation stays until its fire is delivered",
          d);
    check(after == reserved0,
          "the deleted timer's reservation is given back once it is delivered",
          d);
out:
    if (f.id != (timer_t) -1)
        (void) timer_delete(f.id);
    if (go_made)
        (void) sem_destroy(&f.go);
    return held;
}

int timer_free_held(void)
{
    int chid, coid, held = 0;
    long reserved0;

    if (sysconf(_SC_NPROCESSORS_ONLN) < 3 ||
        inject_run("alloc-status", NULL, NULL) != 0)
        return TC_EXIT_SKIP;
    if (!test_chan_open(0, &chid, &coid)) {
        test_fail("timer free held fixture", strerror(errno));
        return 0;
    }
    reserved0 = kstats_value("soul.notification.reserved");
    (void) test_pin_mask(~1U);
    for (int i = 0; i < FREE_HELD_TRIES && held == 0; i++)
        held = free_held_try(chid, coid, reserved0);
    (void) test_pin_mask(~0U);
    if (held == 0)
        test_fail("timer free held fixture",
                  "no attempt deleted the timer inside the hold");
    (void) __connect_detach((uint64_t) coid);
    (void) channel_destroy(chid);
    return 0;
}

/* --timer-settime-window: a settime of a timer that another thread's settime
 * has taken off the wheel, and not yet put back, waits for it.
 *
 * A CONFIG_DEBUG_INJECT kernel holds the first settime in that window
 * (STALL_TIMER_SETTIME) while this thread sets the same timer. Without the
 * timer's own lock the second call put the timer on the wheel, and the first
 * then put it on again: the kernel halted ("already queued").
 *
 * The hold spins with interrupts off, so a watch process may not run until it
 * ends; instead the first thread times its own call, which shows it was held,
 * and this thread makes its call well inside the hold.
 * Return value: TC_EXIT_SKIP without three harts and fault injection, else 0.
 */
#define SETTIME_WINDOW_MS 1500
#define SETTIME_WINDOW_INTO_MS 300
#define SETTIME_WINDOW_MARGIN_MS 200 /* the second call starts this far inside */
#define SETTIME_WINDOW_TRIES 3
/* The held call spins on its hart with interrupts off: keep the second caller
 * on another, or it cannot make its call until the hold is over.
 */
#define SETTIME_WINDOW_SECOND_MASK 1U
#define SETTIME_WINDOW_FIRST_MASK 4U

struct settime_window {
    timer_t tid;
    int rc, err;
    uint64_t start_ns, end_ns; /* the first settime's call */
    atomic_int started;        /* the first settime is about to be made */
    atomic_int unpinned;       /* the first thread could not take its hart */
};

static void *settime_window_first(void *arg)
{
    struct settime_window *w = arg;
    struct itimerspec set = {.it_value = {.tv_sec = 5}, .it_interval = {.tv_sec = 1}};

    if (test_pin_mask(SETTIME_WINDOW_FIRST_MASK) != 0) {
        atomic_store(&w->unpinned, 1);
        atomic_store(&w->started, 1);
        return NULL;
    }
    w->start_ns = clock_ns(CLOCK_MONOTONIC);
    atomic_store(&w->started, 1);
    w->rc = timer_settime(w->tid, 0, &set, NULL);
    w->err = errno;
    w->end_ns = clock_ns(CLOCK_MONOTONIC);
    return NULL;
}

/* Make the timer, arm the hold and start the first settime; name labels any
 * fixture failure. Return value: 0 once the first thread is about to make its
 * settime, -1 when the timer could not be made, -2 after another failure (the
 * timer, and the first thread when *have_first, still need cleaning up).
 */
static int settime_window_begin(struct settime_window *w, pthread_t *first, int *have_first,
                                const char *pidarg, const char *name)
{
    struct sigevent ev = {.sigev_notify = SIGEV_NONE};
    char msarg[16];

    if (timer_create(CLOCK_MONOTONIC, &ev, &w->tid) != 0) {
        test_fail(name, strerror(errno));
        return -1;
    }
    snprintf(msarg, sizeof msarg, "%d", SETTIME_WINDOW_MS);
    if (inject_run("stall-timer-settime", pidarg, msarg) != 0) {
        test_fail(name, "arm failed");
        return -2;
    }
    if (pthread_create(first, NULL, settime_window_first, w) != 0) {
        test_fail(name, "pthread_create failed");
        return -2;
    }
    *have_first = 1;
    if (!test_wait_flag(&w->started, 1, 5000)) {
        test_fail(name, "the first settime did not start");
        return -2;
    }
    if (atomic_load(&w->unpinned)) {
        test_fail(name, "the first thread could not be pinned");
        return -2;
    }
    return 0;
}

/* One try: 1 when the second call came inside the hold (and was checked), 0
 * when it missed it, -1 on a fixture failure.
 */
static int settime_window_try(const char *pidarg)
{
    struct settime_window w = {.rc = -1};
    struct itimerspec set = {.it_value = {.tv_sec = 4}, .it_interval = {.tv_sec = 2}};
    struct itimerspec got = {{0}};
    char detail[192];
    pthread_t first;
    int have_first = 0, rc = -1, err = 0, ret = -1;
    uint64_t t0 = 0, t1;

    switch (settime_window_begin(&w, &first, &have_first, pidarg, "timer settime window fixture")) {
    case -1:
        return -1;
    case -2:
        goto out;
    }
    /* Into the hold, then set the same timer. */
    sleep_ms(SETTIME_WINDOW_INTO_MS);
    t0 = clock_ns(CLOCK_MONOTONIC);
    rc = timer_settime(w.tid, 0, &set, NULL);
    err = errno;
    t1 = clock_ns(CLOCK_MONOTONIC);
    /* Read at once: with the lock the first call's rearm is done by now. */
    if (timer_gettime(w.tid, &got) != 0)
        got.it_value.tv_sec = -1;
    (void) pthread_join(first, NULL);
    have_first = 0;
    snprintf(detail, sizeof detail,
             "first rc %d errno %d after %llu ms, second rc %d errno %d after %llu ms "
             "(began %lld ms before the first returned), left %lld s",
             w.rc, w.err, (unsigned long long) ((w.end_ns - w.start_ns) / 1000000ULL), rc, err,
             (unsigned long long) ((t1 - t0) / 1000000ULL),
             ((long long) w.end_ns - (long long) t0) / 1000000LL,
             (long long) got.it_value.tv_sec);
    printf("  INFO  timer settime window: %s\n", detail);
    /* The first call was held, and the second began well before it ended
     * (clock_ns gives 0 when it cannot read the clock). A second call that is
     * preempted for the rest of the hold between its timestamp and its kernel
     * entry would still count; that is left as a residual.
     */
    if (!w.start_ns || !t0 || !w.end_ns ||
        w.end_ns - w.start_ns < SETTIME_WINDOW_MS * 1000000ULL / 2 ||
        t0 + SETTIME_WINDOW_MARGIN_MS * 1000000ULL > w.end_ns) {
        ret = 0;
        goto out;
    }
    /* The second call waited for the first: it returned about when the first
     * did, not at once, and its setting (interval 2 s) is the one left. A
     * kernel without the lock and without the halt on a double queueing gets
     * here with neither, so every try misses and the fixture fails. A first
     * thread descheduled after its call, or a second call that took the hold
     * itself, also misses; the next try repeats.
     */
    if (!t1 || t1 + SETTIME_WINDOW_MARGIN_MS * 1000000ULL / 2 < w.end_ns ||
        got.it_interval.tv_sec != 2 || got.it_interval.tv_nsec != 0) {
        ret = 0;
        goto out;
    }
    check(w.rc == 0 && rc == 0 && got.it_value.tv_sec >= 3 && got.it_value.tv_sec < 4,
          "a settime of a timer another settime holds off the wheel waits for it", detail);
    ret = 1;
out:
    if (have_first)
        (void) pthread_join(first, NULL);
    (void) inject_run("site-release", "timer-settime", NULL);
    (void) inject_run("stall-timer-settime", "2147483647", "1"); /* disarm */
    delete_timer(w.tid);
    return ret;
}

int timer_settime_window(void)
{
    char pidarg[16];
    int r = 0;

    if (sysconf(_SC_NPROCESSORS_ONLN) < 3 || inject_run("alloc-status", NULL, NULL) != 0)
        return TC_EXIT_SKIP;
    snprintf(pidarg, sizeof pidarg, "%d", (int) getpid());
    if (test_pin_mask(SETTIME_WINDOW_SECOND_MASK) != 0) {
        test_fail("timer settime window fixture", "this thread could not be pinned");
        return 0;
    }
    for (int i = 0; i < SETTIME_WINDOW_TRIES && r == 0; i++)
        r = settime_window_try(pidarg);
    if (r == 0)
        test_fail("timer settime window fixture", "no try had the second settime inside the hold");
    (void) test_pin_mask(~0U);
    return 0;
}

/* --timer-destroy-window: a timer deleted while another thread's settime of it
 * is held inside the timer's own lock must not be freed under that settime.
 *
 * A CONFIG_DEBUG_INJECT kernel holds the first settime in its locked window
 * (STALL_TIMER_SETTIME) while this thread deletes the timer. Before the timer
 * kept a reference for each call using it, the delete freed it there and the
 * settime then wrote the freed timer and put it on the wheel; a kernel built
 * with assertions halts on such a free ("freeing ... holds its lock"). Now the
 * delete returns at once, the settime finds the timer destroyed and fails with
 * EINVAL, and the last reference frees it off the wheel. Timers made after it
 * must still work. Pinning and timing are as for --timer-settime-window.
 * Return value: TC_EXIT_SKIP without three harts and fault injection, else 0.
 */
#define DESTROY_WINDOW_FIRE_MS 20
#define DESTROY_WINDOW_AFTER 4 /* timers made and fired after the delete */

/* A timer made after the delete fires and is deleted cleanly. */
static void destroy_window_after(void)
{
    struct sigevent ev = {.sigev_notify = SIGEV_NONE};
    struct itimerspec set = {.it_value = {.tv_nsec = DESTROY_WINDOW_FIRE_MS * 1000000L}};
    struct _timer_info info = {0};
    char detail[96];
    timer_t tid;
    int ok = 1;

    for (int i = 0; i < DESTROY_WINDOW_AFTER && ok; i++) {
        if (timer_create(CLOCK_MONOTONIC, &ev, &tid) != 0) {
            snprintf(detail, sizeof detail, "create %d: %s", i, strerror(errno));
            ok = 0;
            continue;
        }
        if (timer_settime(tid, 0, &set, NULL) != 0) {
            snprintf(detail, sizeof detail, "settime %d: %s", i, strerror(errno));
            ok = 0;
        } else {
            sleep_ms(DESTROY_WINDOW_FIRE_MS * 3);
            /* Fired: marked expired and off the wheel, not merely overdue. */
            if (__timer_info(0, tid, 0, &info) < 0 || !(info.flags & RTMUX_TI_EXPIRED) ||
                (info.flags & RTMUX_TI_ACTIVE)) {
                snprintf(detail, sizeof detail, "timer %d did not fire (flags 0x%x)", i,
                         (unsigned) info.flags);
                ok = 0;
            }
        }
        if (timer_delete(tid) != 0 && ok) {
            snprintf(detail, sizeof detail, "delete %d: %s", i, strerror(errno));
            ok = 0;
        }
    }
    check(ok, "timers made after a delete inside a held settime work",
          ok ? "fired and deleted" : detail);
}

/* One try: 1 when the delete came inside the hold (and was checked), 0 when it
 * missed it, -1 on a fixture failure.
 */
static int destroy_window_try(const char *pidarg, struct inject_serve *srv)
{
    struct settime_window w = {.rc = -1};
    struct itimerspec got;
    char detail[192];
    pthread_t first;
    int have_first = 0, deleted = 0, held, rc, err, grc, gerr, ret = -1;
    uint64_t t0, t1;

    switch (settime_window_begin(&w, &first, &have_first, pidarg, "timer destroy window fixture")) {
    case -1:
        return -1;
    case -2:
        goto out;
    }
    /* Into the hold, then delete the timer, once the settime is seen to have
     * reached the hold (a settime that had not yet looked the timer up would
     * also fail with EINVAL after the delete). Asked through the helper
     * started beforehand: a process spawned or reaped now would wait out the
     * hold.
     */
    sleep_ms(SETTIME_WINDOW_INTO_MS);
    held = inject_serve_cmd(srv, "site-status timer-settime");
    if (held < 0) {
        test_fail("timer destroy window fixture", "the inject helper did not answer");
        goto out;
    }
    if (held != 0) {
        ret = 0;
        goto out;
    }
    t0 = clock_ns(CLOCK_MONOTONIC);
    rc = timer_delete(w.tid);
    err = errno;
    t1 = clock_ns(CLOCK_MONOTONIC);
    deleted = rc == 0;
    grc = timer_gettime(w.tid, &got);
    gerr = errno;
    (void) pthread_join(first, NULL);
    have_first = 0;
    snprintf(detail, sizeof detail,
             "settime rc %d errno %d after %llu ms, delete rc %d errno %d after %llu ms "
             "(began %lld ms before the settime returned), gettime rc %d errno %d",
             w.rc, w.err, (unsigned long long) ((w.end_ns - w.start_ns) / 1000000ULL), rc, err,
             (unsigned long long) ((t1 - t0) / 1000000ULL),
             ((long long) w.end_ns - (long long) t0) / 1000000LL, grc, gerr);
    printf("  INFO  timer destroy window: %s\n", detail);
    /* The settime was held, and the delete began well before it ended. */
    if (!w.start_ns || !t0 || !w.end_ns ||
        w.end_ns - w.start_ns < SETTIME_WINDOW_MS * 1000000ULL / 2 ||
        t0 + SETTIME_WINDOW_MARGIN_MS * 1000000ULL > w.end_ns) {
        ret = 0;
        goto out;
    }
    /* The delete did not wait for the held settime: it returned well before
     * the settime did. A deleting thread descheduled before its second
     * timestamp also misses, and the next try repeats; a delete that waits
     * misses every try, and the fixture fails.
     */
    if (!t1 || t1 + SETTIME_WINDOW_MARGIN_MS * 1000000ULL > w.end_ns) {
        ret = 0;
        goto out;
    }
    /* The settime, resumed after the delete, found the timer gone. */
    check(rc == 0 && w.rc == -1 && w.err == EINVAL && grc == -1 && gerr == EINVAL,
          "a timer deleted inside a held settime is not set by it", detail);
    ret = 1;
out:
    if (have_first)
        (void) pthread_join(first, NULL);
    (void) inject_run("site-release", "timer-settime", NULL);
    (void) inject_run("stall-timer-settime", "2147483647", "1"); /* disarm */
    if (!deleted)
        delete_timer(w.tid);
    return ret;
}

int timer_destroy_window(void)
{
    struct inject_serve srv = {.pid = -1, .to = -1, .from = -1};
    char pidarg[16];
    int r = 0;

    if (sysconf(_SC_NPROCESSORS_ONLN) < 3 || inject_run("alloc-status", NULL, NULL) != 0)
        return TC_EXIT_SKIP;
    snprintf(pidarg, sizeof pidarg, "%d", (int) getpid());
    if (inject_serve_start(&srv) != 0) {
        test_fail("timer destroy window fixture", "the inject helper did not start");
        return 0;
    }
    if (test_pin_mask(SETTIME_WINDOW_SECOND_MASK) != 0) {
        test_fail("timer destroy window fixture", "this thread could not be pinned");
        inject_serve_stop(&srv);
        return 0;
    }
    for (int i = 0; i < SETTIME_WINDOW_TRIES && r == 0; i++)
        r = destroy_window_try(pidarg, &srv);
    inject_serve_stop(&srv);
    if (r == 0)
        test_fail("timer destroy window fixture", "no try had the delete inside the hold");
    if (r == 1)
        destroy_window_after();
    (void) test_pin_mask(~0U);
    return 0;
}

/* Each join brackets one worker's exit for the exit-scan cycle probe. */
struct target_lifecycle {
    timer_t tid;
    int chid;
    bool periodic;
    bool deleted;
    const char *step;
};

static bool target_notification(int chid)
{
    struct _notification notice;
    test_receive_within(2000000000ULL);
    return msg_receive_notification(chid, &notice, sizeof notice, NULL) == 0 &&
           notice.code == 46;
}

static void *timer_target_worker(void *arg)
{
    struct target_lifecycle *w = arg;
    struct itimerspec arm = {.it_value = {.tv_sec = 60}};
    const struct itimerspec disarm = {0};

    w->step = "pin worker";
    if (test_pin_mask(1U) != 0)
        return NULL;
    if (w->periodic) {
        arm.it_value.tv_sec = 0;
        arm.it_value.tv_nsec = arm.it_interval.tv_nsec = 50000000;
        w->step = "periodic expiry";
        if (timer_settime(w->tid, 0, &arm, NULL) || !target_notification(w->chid))
            return NULL;
    } else {
        w->step = "cross-thread rearm and disarm";
        if (timer_settime(w->tid, 0, &arm, NULL) ||
            timer_settime(w->tid, 0, &disarm, NULL))
            return NULL;
        arm.it_value.tv_sec = 0;
        arm.it_value.tv_nsec = 1;
        w->step = "past-deadline one-shot";
        if (timer_settime(w->tid, TIMER_ABSTIME, &arm, NULL) ||
            !target_notification(w->chid))
            return NULL;
        arm.it_value.tv_nsec = 5000000;
        w->step = "wheel-expired one-shot";
        if (timer_settime(w->tid, 0, &arm, NULL) || !target_notification(w->chid))
            return NULL;
        arm.it_value.tv_sec = 60;
        w->step = "delete armed timer";
        if (timer_settime(w->tid, 0, &arm, NULL) || timer_delete(w->tid))
            return NULL;
        w->deleted = true;
    }
    w->step = NULL;
    return NULL;
}

void test_timer_target_lifecycle(void)
{
    struct target_lifecycle w = {0};
    struct itimerspec arm = {.it_value = {.tv_sec = 60}};
    struct sigevent ev;
    int coid;

    if (!test_chan_open(0, &w.chid, &coid)) {
        test_fail("timer target lifecycle channel", strerror(errno));
        goto close_channel;
    }
    SIGEV_NOTIFICATION_INIT(&ev, coid, 10, 46, NULL);
    for (unsigned phase = 0; phase < 2; ++phase) {
        pthread_t worker;
        w.periodic = phase != 0;
        w.deleted = false;
        if (timer_create(CLOCK_MONOTONIC, &ev, &w.tid)) {
            test_fail("timer target lifecycle create", strerror(errno));
            break;
        }
        printf("timer target lifecycle %s begin\n", phase ? "one" : "zero");
        w.step = "initial arm or create worker";
        if (timer_settime(w.tid, 0, &arm, NULL) == 0 &&
            pthread_create(&worker, NULL, timer_target_worker, &w) == 0) {
            if (pthread_join(worker, NULL) != 0)
                abort();
            if (!w.step && w.periodic) {
                struct itimerspec remaining;
                if (timer_gettime(w.tid, &remaining) ||
                    remaining.it_interval.tv_nsec != 50000000 ||
                    !target_notification(w.chid))
                    w.step = "periodic timer after hand-over";
            }
        }
        check(!w.step, phase ? "periodic timer survives target exit" :
                               "disarm, one-shot expiry and delete on new target",
              w.step ? w.step : "");
        if (!w.deleted)
            (void) timer_delete(w.tid);
        if (w.step)
            break;
    }
    printf("timer target lifecycle end\n");
    (void) __connect_detach((uint64_t) coid);
close_channel:
    if (w.chid != -1)
        (void) channel_destroy(w.chid);
}
