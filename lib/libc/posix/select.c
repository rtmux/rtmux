/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * (c) 2026 RTMux contributors
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <limits.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdlib.h>
#include <time.h>
#include <sys/poll.h>
#include <sys/select.h>
#include <sys/time.h>

#include <posix.h>

/* The longest single poll wait, in ms. A longer timeout is waited in pieces
 * against a monotonic deadline. A host test lowers it to reach the boundary.
 */
#ifndef SELECT_WAIT_MAX_MS
#define SELECT_WAIT_MAX_MS INT_MAX
#endif

/* sec seconds and nsec nanoseconds in ms, rounding a sub-millisecond remainder
 * up so a tiny timeout never truncates to a busy 0. Anything past
 * SELECT_WAIT_MAX_MS comes back as SELECT_WAIT_MAX_MS + 1.
 */
static long long select_ms(time_t sec, long nsec)
{
    long long ms;

    if (sec > SELECT_WAIT_MAX_MS / 1000)
        return SELECT_WAIT_MAX_MS + 1LL;
    ms = (long long) sec * 1000 + (nsec + 999999L) / 1000000L;
    return ms > SELECT_WAIT_MAX_MS ? SELECT_WAIT_MAX_MS + 1LL : ms;
}

/* Whether revents answers a descriptor that asked poll for events: poll reports
 * POLLHUP and POLLERR whatever was asked, so each counts only for the set that
 * takes it. Both answer a read or a write request: a read or a write there
 * returns at once (end of file, or EPIPE or EIO), and that is what select means
 * by ready. Only an exceptions-only request ignores them. POLLNVAL always
 * counts, to fail the call.
 */
static int select_wanted(short events, short revents)
{
    return (revents & POLLNVAL) ||
           ((events & POLLIN) && (revents & (POLLIN | POLLHUP | POLLERR))) ||
           ((events & POLLOUT) && (revents & (POLLOUT | POLLHUP | POLLERR))) ||
           ((events & POLLPRI) && (revents & POLLPRI));
}

/* The end of a select wait: a monotonic deadline, or none. */
struct select_end {
    int timed;
    struct timespec at;
};

/* After a wait: end it on a condition select reports, else wait on for what is
 * left of the timeout. A descriptor poll answered only with a condition its
 * sets do not take (a hangup on one selected only for exceptions) would answer
 * every later wait the same way at once, so it sits out the rest.
 */
static int select_more(struct pollfd *pfds,
                       nfds_t n,
                       int ready,
                       void *arg,
                       int *timeout_ms)
{
    const struct select_end *end = arg;
    struct timespec now;
    time_t sec;
    long nsec;
    long long ms;

    if (ready > 0) {
        for (nfds_t i = 0; i < n; i++)
            if (select_wanted(pfds[i].events, pfds[i].revents))
                return 0;
        for (nfds_t i = 0; i < n; i++) {
            if (pfds[i].revents) {
                pfds[i].fd = -1;
                pfds[i].revents = 0;
            }
        }
    }
    if (!end->timed) {
        *timeout_ms = -1;
        return 1;
    }
    if (clock_gettime(CLOCK_MONOTONIC, &now) == -1)
        return -1;
    sec = end->at.tv_sec - now.tv_sec;
    nsec = end->at.tv_nsec - now.tv_nsec;
    if (nsec < 0) {
        nsec += 1000000000L;
        sec--;
    }
    if (sec < 0 || (sec == 0 && nsec == 0))
        return 0;
    ms = select_ms(sec, nsec);
    *timeout_ms = ms > SELECT_WAIT_MAX_MS ? SELECT_WAIT_MAX_MS : (int) ms;
    return 1;
}

/* Wait in poll for timeout (NULL: no limit) until a condition select reports. A
 * timeout longer than one poll wait is waited in pieces until a monotonic
 * deadline, and so is what is left of one after a wait that only reported
 * conditions select does not take, all in one __poll_pselect, so pselect's
 * signal mask is in place for the whole wait.
 */
static int select_wait(struct pollfd *pfds,
                       nfds_t n,
                       const struct timespec *timeout,
                       const sigset_t *sigmask)
{
    struct select_end end = {.timed = timeout != NULL};
    long long ms;

    if (!timeout)
        return __poll_pselect(pfds, n, -1, sigmask, select_more, &end);
    ms = select_ms(timeout->tv_sec, timeout->tv_nsec);
    if (ms == 0)
        return __poll_pselect(pfds, n, 0, sigmask, NULL, NULL);

    if (clock_gettime(CLOCK_MONOTONIC, &end.at) == -1)
        return -1;
    end.at.tv_nsec += timeout->tv_nsec;
    if (end.at.tv_nsec >= 1000000000L) {
        end.at.tv_nsec -= 1000000000L;
        end.at.tv_sec++;
    }
    if (timeout->tv_sec > (time_t) INT64_MAX - end.at.tv_sec)
        end.at.tv_sec = (time_t) INT64_MAX; /* past any reachable time */
    else
        end.at.tv_sec += timeout->tv_sec;
    return __poll_pselect(
        pfds, n, ms > SELECT_WAIT_MAX_MS ? SELECT_WAIT_MAX_MS : (int) ms,
        sigmask, select_more, &end);
}

/* Cancellation cleanup of the wait, also run by a jump past it (setjmp.c): the
 * array would otherwise leak. Declared here too: signal-state.h has it, which
 * the host test of this file does without.
 */
void __libc_select_cancel(void *pfds) __attribute__((visibility("hidden")));

void __libc_select_cancel(void *pfds)
{
    free(pfds);
}

/* select() over poll(): translate the three descriptor sets into a pollfd
 * array, wait with poll(), then translate the returned events back. A
 * descriptor is read-ready on POLLIN/POLLHUP/POLLERR, write-ready on
 * POLLOUT/POLLHUP/POLLERR, and exception-ready on POLLPRI, each only in a set
 * it was requested in; an invalid descriptor (POLLNVAL) fails the whole call
 * with EBADF, as POSIX requires. A valid descriptor whose service cannot report
 * readiness comes back from poll() as POLLERR and so selects ready rather than
 * failing: POSIX reserves EBADF for an invalid descriptor, and leaves select()
 * on file types other than regular files, terminals, FIFOs, pipes and sockets
 * unspecified. A service that runs out of memory recording a wait makes poll(),
 * and so select(), fail with EAGAIN, an additional error POSIX permits (XSH
 * 2.3) rather than a false readiness. The return value is the total number of
 * ready (descriptor, condition) pairs, so a descriptor ready for two conditions
 * counts twice.
 */
static int select_poll(int nfds,
                       fd_set *readfds,
                       fd_set *writefds,
                       fd_set *exceptfds,
                       const struct timespec *timeout,
                       const sigset_t *sigmask)
{
    struct pollfd *pfds;
    int count, n, i, ready, fd, rc;

    if (nfds < 0 || nfds > FD_SETSIZE) {
        errno = EINVAL;
        return -1;
    }

    count = 0;
    for (fd = 0; fd < nfds; fd++) {
        if ((readfds && FD_ISSET(fd, readfds)) ||
            (writefds && FD_ISSET(fd, writefds)) ||
            (exceptfds && FD_ISSET(fd, exceptfds)))
            count++;
    }

    pfds = count ? malloc((size_t) count * sizeof *pfds) : NULL;
    if (count && !pfds) {
        errno = ENOMEM;
        return -1;
    }

    n = 0;
    for (fd = 0; fd < nfds; fd++) {
        short events = 0;

        if (readfds && FD_ISSET(fd, readfds))
            events |= POLLIN;
        if (writefds && FD_ISSET(fd, writefds))
            events |= POLLOUT;
        if (exceptfds && FD_ISSET(fd, exceptfds))
            events |= POLLPRI;
        if (!events)
            continue;
        pfds[n].fd = fd;
        pfds[n].events = events;
        pfds[n].revents = 0;
        n++;
    }

    /* The wait is a cancellation point: a thread cancelled in it must not leak
     * the array.
     */
    pthread_cleanup_push(__libc_select_cancel, pfds);
    rc = select_wait(pfds, (nfds_t) n, timeout, sigmask);
    pthread_cleanup_pop(0);
    if (rc == -1) {
        free(pfds);
        return -1;
    }

    /* Verify validity of descriptors before altering user-supplied fd_sets */
    for (i = 0; i < n; i++) {
        if (pfds[i].revents & POLLNVAL) {
            free(pfds);
            errno = EBADF;
            return -1;
        }
    }

    if (readfds)
        FD_ZERO(readfds);
    if (writefds)
        FD_ZERO(writefds);
    if (exceptfds)
        FD_ZERO(exceptfds);

    /* poll reports POLLHUP and POLLERR whatever was asked, so gate each set by
     * its own request: a descriptor selected only for writing must not come
     * back in readfds.
     */
    ready = 0;
    for (i = 0; i < n; i++) {
        short re = pfds[i].revents;
        short ev = pfds[i].events;
        fd = pfds[i].fd;
        if ((ev & POLLIN) && (re & (POLLIN | POLLHUP | POLLERR))) {
            FD_SET(fd, readfds);
            ready++;
        }
        if ((ev & POLLOUT) && (re & (POLLOUT | POLLHUP | POLLERR))) {
            FD_SET(fd, writefds);
            ready++;
        }
        if ((ev & POLLPRI) && (re & POLLPRI)) {
            FD_SET(fd, exceptfds);
            ready++;
        }
    }

    free(pfds);
    return ready;
}

int select(int nfds,
           fd_set *readfds,
           fd_set *writefds,
           fd_set *exceptfds,
           struct timeval *timeout)
{
    struct timespec ts;

    if (!timeout) /* no timeout: block indefinitely */
        return select_poll(nfds, readfds, writefds, exceptfds, NULL, NULL);
    if (timeout->tv_sec < 0 || timeout->tv_usec < 0 ||
        timeout->tv_usec >= 1000000) {
        errno = EINVAL;
        return -1;
    }
    ts.tv_sec = timeout->tv_sec;
    ts.tv_nsec = (long) timeout->tv_usec * 1000L;
    return select_poll(nfds, readfds, writefds, exceptfds, &ts, NULL);
}

/* pselect(): select() with a nanosecond-input timeout and an atomic temporary
 * process-wide signal-mask swap around the poll-backed wait.
 */
int pselect(int nfds,
            fd_set *readfds,
            fd_set *writefds,
            fd_set *exceptfds,
            const struct timespec *timeout,
            const sigset_t *sigmask)
{
    if (timeout && (timeout->tv_sec < 0 || timeout->tv_nsec < 0 ||
                    timeout->tv_nsec >= 1000000000L)) {
        errno = EINVAL;
        return -1;
    }

    return select_poll(nfds, readfds, writefds, exceptfds, timeout, sigmask);
}
