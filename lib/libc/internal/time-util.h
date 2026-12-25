/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef LIBC_TIME_UTIL_H
#define LIBC_TIME_UTIL_H

#include <stdint.h>
#include <time.h>

static inline void __rtmux_nsec2timespec(struct timespec *ts, uint64_t nsec)
{
    ts->tv_sec = (time_t) (nsec / 1000000000ULL);
    ts->tv_nsec = (long) (nsec % 1000000000ULL);
}

/* A valid timespec in nanoseconds, saturating at INT64_MAX (some 292 years)
 * rather than wrap a long sleep into a short one. The bound leaves the kernel
 * room to add the current time to a relative timeout. A negative tv_sec is 0:
 * an absolute deadline before the epoch has passed, and must not read as a huge
 * unsigned one.
 */
static inline uint64_t __rtmux_timespec2nsec(const struct timespec *ts)
{
    if (ts->tv_sec < 0)
        return 0;
    if ((uint64_t) ts->tv_sec >
        ((uint64_t) INT64_MAX - (uint64_t) ts->tv_nsec) / 1000000000ULL)
        return (uint64_t) INT64_MAX;
    return (uint64_t) ts->tv_sec * 1000000000ULL + (uint64_t) ts->tv_nsec;
}

#endif
