/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <time.h>
#include <errno.h>
#include <sys/rtmux-core.h>
#include "time-util.h"
#include "signal-state.h"

/* A timed sleep registered as an interruptible wait: flags as for
 * __timer_timeout_r (TIMER_ABSTIME or 0), any as for __libc_wait_enter_any (any
 * caught signal ends it) or not (a handler with SA_RESTART spares it). When a
 * signal ends it and remaining is not NULL, *remaining gets the time left.
 *
 * Returns EOK, or a positive errno: EINTR for a signal.
 */
int __libc_sleep(clockid_t clock_id,
                 int flags,
                 uint64_t ns,
                 uint64_t *remaining,
                 int any)
{
    uint64_t left;
    libc_waiter_t w;
    int r;

    if (any)
        __libc_wait_enter_any(&w);
    else
        __libc_wait_enter(&w);
    r = __timer_timeout_r(clock_id, flags | RTMUX_TIMEOUT_NANOSLEEP, NULL, &ns,
                          remaining ? &left : NULL);
    __libc_wait_exit(&w);
    if (r == EOK)
        return EOK;
    r = r < 0 ? -r : r;

    /* Only an interrupted sleep has a remainder: a failure before the wait
     * leaves left unwritten.
     */
    if (remaining && r == EINTR)
        *remaining = left;
    return r;
}

int nanosleep(const struct timespec *rqtp, struct timespec *rmtp)
{
    uint64_t left;
    int r;

    if (!rqtp || !TIMESPEC_VALID(rqtp) || rqtp->tv_sec < 0) {
        errno = EINVAL;
        return -1;
    }
    r = __libc_sleep(CLOCK_REALTIME, 0, __rtmux_timespec2nsec(rqtp),
                     rmtp ? &left : NULL, 0);
    if (r != EOK) {
        if (rmtp && r == EINTR)
            __rtmux_nsec2timespec(rmtp, left);
        errno = r;
        return -1;
    }
    return 0;
}

int clock_nanosleep(clockid_t clock_id,
                    int flags,
                    const struct timespec *rqtp,
                    struct timespec *rmtp)
{
    uint64_t left;
    int ret;

    if ((flags & ~TIMER_ABSTIME) || !rqtp || !TIMESPEC_VALID(rqtp) ||
        rqtp->tv_sec < 0)
        return EINVAL;

    ret = __libc_sleep(clock_id, flags, __rtmux_timespec2nsec(rqtp),
                       rmtp ? &left : NULL, 0);

    /* As for nanosleep(): only an interrupted relative sleep has a remainder.
     */
    if (rmtp && ret == EINTR && !(flags & TIMER_ABSTIME))
        __rtmux_nsec2timespec(rmtp, left);
    return ret;
}
