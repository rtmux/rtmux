/*
 * Host-side tests for the select()/pselect() timeout split in
 * lib/libc/posix/select.c.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <assert.h>
#include <errno.h>
#include <limits.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <sys/poll.h>
#include <sys/select.h>
#include <sys/time.h>

/* One poll wait is at most 100 ms here, so the boundary is cheap to reach. */
#define SELECT_WAIT_MAX_MS 100

/* select.c's <posix.h>: only __poll_pselect is used, declared below. */
#define _RTMUX_LIBC_POSIX_H
typedef int (*__poll_more_t)(struct pollfd *fds,
                             nfds_t nfds,
                             int ready,
                             void *arg,
                             int *timeout_ms);
int __poll_pselect(struct pollfd *fds,
                   nfds_t nfds,
                   int timeout_ms,
                   const sigset_t *sigmask,
                   __poll_more_t more,
                   void *arg);

static struct timespec fake_now = {.tv_sec = 1000};
static int waits[16];
static int nwaits;
static int ready_on; /* the wait (1-based) that reports readiness, 0: none */
static short ready_revents;
static int calls;                 /* __poll_pselect calls */
static const sigset_t *last_mask; /* the mask the last one was given */

static int fake_clock_gettime(clockid_t id, struct timespec *ts)
{
    assert(id == CLOCK_MONOTONIC);
    *ts = fake_now;
    return 0;
}

/* Each wait records its timeout and lets that much fake time pass; more decides
 * whether another follows, all under the one mask.
 */
static int fake_wait(struct pollfd *fds, nfds_t nfds, int timeout_ms)
{
    assert(timeout_ms >= -1 && timeout_ms <= SELECT_WAIT_MAX_MS);
    assert(nwaits < (int) (sizeof waits / sizeof waits[0]));
    waits[nwaits++] = timeout_ms;
    if (nwaits == ready_on) {
        fds[0].revents = ready_revents;
        return 1;
    }
    for (nfds_t i = 0; i < nfds; i++)
        fds[i].revents = 0;
    fake_now.tv_nsec += (long) timeout_ms * 1000000L;
    while (fake_now.tv_nsec >= 1000000000L) {
        fake_now.tv_nsec -= 1000000000L;
        fake_now.tv_sec++;
    }
    return 0;
}

int __poll_pselect(struct pollfd *fds,
                   nfds_t nfds,
                   int timeout_ms,
                   const sigset_t *sigmask,
                   __poll_more_t more,
                   void *arg)
{
    int ready, rc;

    calls++;
    last_mask = sigmask;
    for (;;) {
        ready = fake_wait(fds, nfds, timeout_ms);
        if (!more)
            return ready;
        if ((rc = more(fds, nfds, ready, arg, &timeout_ms)) <= 0)
            return rc < 0 ? -1 : ready;
    }
}

#define clock_gettime fake_clock_gettime
#define select test_select
#define pselect test_pselect
#include "../../lib/libc/posix/select.c"
#undef select
#undef pselect
#undef clock_gettime

static void reset(int ready, short revents)
{
    nwaits = 0;
    calls = 0;
    ready_on = ready;
    ready_revents = revents;
}

static void expect_waits(const char *what, const int *want, int n)
{
    if (nwaits != n || memcmp(waits, want, (size_t) n * sizeof *want) != 0) {
        fprintf(stderr, "select-deadline: %s: %d waits:", what, nwaits);
        for (int i = 0; i < nwaits; i++)
            fprintf(stderr, " %d", waits[i]);
        fprintf(stderr, "\n");
        exit(1);
    }
}

int main(void)
{
    struct timeval tv;
    struct timespec ts;
    fd_set rset, wset;

    /* Within one wait: a single poll, sub-millisecond rounded up. */
    reset(0, 0);
    ts = (struct timespec){.tv_sec = 0, .tv_nsec = 99000001L};
    assert(test_pselect(0, NULL, NULL, NULL, &ts, NULL) == 0);
    expect_waits("one wait", (const int[]){100}, 1);

    /* Past one wait: pieces until the whole timeout has passed. */
    reset(0, 0);
    tv = (struct timeval){.tv_sec = 0, .tv_usec = 250500};
    assert(test_select(0, NULL, NULL, NULL, &tv) == 0);
    expect_waits("split wait", (const int[]){100, 100, 51}, 3);

    /* A split pselect is one masked wait: the mask is never lifted between the
     * pieces.
     */
    {
        sigset_t mask;

        sigemptyset(&mask);
        reset(0, 0);
        ts = (struct timespec){.tv_sec = 0, .tv_nsec = 250500000L};
        assert(test_pselect(0, NULL, NULL, NULL, &ts, &mask) == 0);
        expect_waits("split pselect", (const int[]){100, 100, 51}, 3);
        assert(calls == 1 && last_mask == &mask);
    }

    /* Readiness in a later piece ends the wait and is reported. */
    reset(2, POLLIN);
    FD_ZERO(&rset);
    FD_SET(3, &rset);
    tv = (struct timeval){.tv_sec = 10};
    assert(test_select(4, &rset, NULL, NULL, &tv) == 1 && FD_ISSET(3, &rset));
    expect_waits("ready in a piece", (const int[]){100, 100}, 2);

    /* A deadline past any time does not wrap into the past. */
    reset(3, POLLIN);
    FD_ZERO(&rset);
    FD_SET(3, &rset);
    ts = (struct timespec){.tv_sec = (time_t) INT64_MAX, .tv_nsec = 999999999L};
    assert(test_pselect(4, &rset, NULL, NULL, &ts, NULL) == 1);
    expect_waits("saturated deadline", (const int[]){100, 100, 100}, 3);

    /* No timeout: one unbounded wait is not split. */
    reset(1, POLLOUT);
    FD_ZERO(&wset);
    FD_SET(3, &wset);
    assert(test_select(4, NULL, &wset, NULL, NULL) == 1 && FD_ISSET(3, &wset));

    /* An error on a write-only request is not reported readable. */
    reset(1, POLLERR);
    FD_ZERO(&rset);
    FD_ZERO(&wset);
    FD_SET(3, &wset);
    tv = (struct timeval){0};
    assert(test_select(4, &rset, &wset, NULL, &tv) == 1);
    assert(FD_ISSET(3, &wset) && !FD_ISSET(3, &rset));

    /* A hangup on a write-only request (a hung-up terminal reports POLLHUP and
     * never POLLOUT) is write-ready: a write there fails at once with EIO. It
     * must end an unbounded wait, not drop the descriptor from it.
     */
    reset(1, POLLHUP);
    FD_ZERO(&rset);
    FD_ZERO(&wset);
    FD_SET(3, &wset);
    assert(test_select(4, &rset, &wset, NULL, NULL) == 1);
    assert(FD_ISSET(3, &wset) && !FD_ISSET(3, &rset));
    expect_waits("hangup on a write request", (const int[]){-1}, 1);

    /* A hangup on a descriptor selected only for exceptions is no answer: the
     * wait goes on, without it, to the end of the timeout.
     */
    {
        fd_set xset;

        reset(1, POLLHUP);
        FD_ZERO(&xset);
        FD_SET(3, &xset);
        tv = (struct timeval){.tv_sec = 0, .tv_usec = 250500};
        assert(test_select(4, NULL, NULL, &xset, &tv) == 0 && !FD_ISSET(3, &xset));
        expect_waits("unasked hangup", (const int[]){100, 100, 100, 51}, 4);
    }

    /* Malformed timeouts. */
    tv = (struct timeval){.tv_sec = -1};
    errno = 0;
    assert(test_select(0, NULL, NULL, NULL, &tv) == -1 && errno == EINVAL);
    ts = (struct timespec){.tv_nsec = 1000000000L};
    errno = 0;
    assert(test_pselect(0, NULL, NULL, NULL, &ts, NULL) == -1 && errno == EINVAL);
    return 0;
}
