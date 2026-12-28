/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * test-util.c — the fixture helpers every suite file shares: sleeping and
 * timing, reaping children with a bound, reading a handshake with a bound, and
 * waiting for a thread to reach a state through /proc. A case that needs one
 * of these calls it here instead of keeping its own copy.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <devctl.h>
#include <devctl/proc.h>
#include <errno.h>
#include <fcntl.h>
#include <sys/poll.h>
#include <signal.h>
#include <stdio.h>
#include <time.h>
#include <unistd.h>
#include <sys/rtmux-core.h>
#include <sys/states.h>
#include <sys/wait.h>

#include "test-util.h"

void sleep_ms(long ms)
{
    struct timespec ts = {.tv_sec = ms / 1000, .tv_nsec = (ms % 1000) * 1000000L};

    nanosleep(&ts, NULL);
}

uint64_t test_mono_ns(void)
{
    struct timespec ts;

    (void) clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t) ts.tv_sec * 1000000000ULL + (uint64_t) ts.tv_nsec;
}

void test_nap_ns(uint64_t ns)
{
    (void) __timer_timeout_r(CLOCK_MONOTONIC, RTMUX_TIMEOUT_NANOSLEEP, NULL,
                             &ns, NULL);
}

long ms_since(const struct timespec *start)
{
    struct timespec now;

    (void) clock_gettime(CLOCK_MONOTONIC, &now);
    return (now.tv_sec - start->tv_sec) * 1000L + (now.tv_nsec - start->tv_nsec) / 1000000L;
}

/* The monotonic time ms milliseconds from now. The bounded waits below poll
 * until it has passed rather than count their sleeps: a sleep that a loaded
 * host stretches would otherwise stretch the bound with it.
 */
static uint64_t deadline_ms(int ms)
{
    uint64_t span = (uint64_t) (ms > 0 ? ms : 0) * 1000000U;

    return test_mono_ns() + span;
}

/* Wait, for ms milliseconds at most, until *flag is at least want. Returns
 * nonzero when it is.
 */
int test_wait_flag(atomic_int *flag, int want, int ms)
{
    uint64_t end = deadline_ms(ms);

    while (atomic_load(flag) < want && test_mono_ns() < end)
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

bool test_waitpid_ms(pid_t pid, int *status, int ms)
{
    uint64_t end = deadline_ms(ms);

    for (;;) {
        bool late = test_mono_ns() >= end;
        pid_t got = waitpid(pid, status, WNOHANG);

        if (got == pid)
            return true;
        if ((got == -1 && errno != EINTR) || late)
            return false;
        sleep_ms(1);
    }
}

bool test_kill_reap_ms(pid_t pid, int *status, int ms)
{
    (void) kill(pid, SIGKILL);
    return test_waitpid_ms(pid, status, ms);
}

bool test_read_full(int fd, void *buf, size_t len, int timeout_ms)
{
    struct pollfd pfd = {.fd = fd, .events = POLLIN};

    for (size_t done = 0; done < len;) {
        ssize_t n;

        if (poll(&pfd, 1, timeout_ms) != 1 || !(pfd.revents & POLLIN))
            return false;
        if ((n = read(fd, (char *) buf + done, len - done)) <= 0)
            return false;
        done += (size_t) n;
    }
    return true;
}

int test_drain_notifications(int chid, uint64_t timeout_ns, int *first)
{
    struct _notification n;
    int got = 0;

    for (;;) {
        uint64_t ns = timeout_ns;

        if (__timer_timeout(CLOCK_MONOTONIC, RTMUX_TIMEOUT_RECEIVE, NULL, &ns,
                            NULL) == -1)
            return got;
        if (msg_receive_notification(chid, &n, sizeof n, NULL) != 0) {
            if (errno == EINTR)
                continue;
            return got;
        }
        if (got++ == 0 && first)
            *first = n.value.sival_int;
    }
}

int test_proc_open(pid_t pid)
{
    char path[32];

    snprintf(path, sizeof path, "/proc/%d", (int) pid);
    return open(path, O_RDONLY);
}

int test_tid_status(int fd, int tid, procfs_status *st)
{
    int rc;

    *st = (procfs_status) {.tid = tid};
    rc = devctl(fd, DEVCTL_PROC_TIDSTATUS, st, sizeof *st, NULL);
    if (rc != EOK)
        return rc;
    return st->tid == tid ? EOK : ESRCH;
}

int test_tid_state(int fd, int tid)
{
    procfs_status st;

    return test_tid_status(fd, tid, &st) == EOK ? st.state : -1;
}

bool test_tid_wait(int fd, int tid, int ms, test_tid_match_fn *match, const void *arg)
{
    uint64_t end = deadline_ms(ms);

    for (;;) {
        bool late = test_mono_ns() >= end;
        procfs_status st;
        int m;

        if (test_tid_status(fd, tid, &st) != EOK || (m = match(&st, arg)) < 0)
            return false;
        if (m > 0)
            return true;
        if (late)
            return false;
        sleep_ms(10);
    }
}

static int match_state(const procfs_status *st, const void *arg)
{
    return st->state == *(const int *) arg;
}

bool test_tid_wait_state(int fd, int tid, int state, int ms)
{
    return test_tid_wait(fd, tid, ms, match_state, &state);
}

struct coid_want {
    int state, coid;
};

static int match_coid(const procfs_status *st, const void *arg)
{
    const struct coid_want *w = arg;
    bool state = w->state == -1 ? st->state == STATE_SEND || st->state == STATE_REPLY
                                : st->state == w->state;

    return state && st->blocked.connect.coid == w->coid;
}

bool test_tid_wait_coid(int fd, int tid, int state, int coid, int ms)
{
    struct coid_want w = {state, coid};

    return test_tid_wait(fd, tid, ms, match_coid, &w);
}

/* test_tid_wait_state on a thread of pid, the /proc entry opened for the wait. */
static bool pid_tid_wait_state(pid_t pid, int tid, int state, int ms)
{
    int fd = test_proc_open(pid);
    bool found;

    if (fd < 0)
        return false;
    found = test_tid_wait_state(fd, tid, state, ms);
    (void) close(fd);
    return found;
}

/* Wait, for three seconds at most, until thread tid of this process is blocked
 * in state: the way to know which side of an exchange is already waiting.
 */
int test_thread_blocked(pthread_t tid, int state)
{
    return pid_tid_wait_state(getpid(), (int) tid, state, 3000);
}

/* Wait, for ms milliseconds at most, until the main thread of process pid is
 * blocked in state.
 */
bool test_child_blocked(pid_t pid, int state, int ms)
{
    return pid_tid_wait_state(pid, 1, state, ms);
}

bool test_thread_sent(pthread_t tid, int coid)
{
    int fd = test_proc_open(getpid());
    bool seen;

    if (fd < 0)
        return false;
    seen = test_tid_wait_coid(fd, (int) tid, -1, coid, 3000);
    (void) close(fd);
    return seen;
}

/* Read through /proc/<pid>/as, a descriptor that attaches no debugger. */
bool thread_blocks_on(pid_t pid, int coid)
{
    char path[48];
    bool seen;
    int fd;

    snprintf(path, sizeof path, "/proc/%d/as", (int) pid);
    if ((fd = open(path, O_RDONLY)) < 0)
        return false;
    seen = test_tid_wait_coid(fd, 1, STATE_REPLY, coid, 5000);
    (void) close(fd);
    return seen;
}
