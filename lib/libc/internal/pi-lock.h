/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * pi-lock.h — libc's own priority-inheritance locks.
 *
 * The kernel takes a mutex as inheriting only when RTMUX_SYNC_PRIOINHERIT is
 * set in its count, so a static lock that must inherit sets it here. Leaving
 * RTMUX_SYNC_PRIONONE clear is not enough.
 */

#ifndef _RTMUX_LIBC_PI_LOCK_H
#define _RTMUX_LIBC_PI_LOCK_H

#include <errno.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <time.h>

#ifdef RTMUX_SYNC_INITIALIZER
#include "cpucfg.h"

#define LIBC_PI_MUTEX_INITIALIZER \
    {RTMUX_SYNC_NONRECURSIVE | RTMUX_SYNC_PRIOINHERIT, RTMUX_SYNC_INITIALIZER}

/* Whether to try a lock again after it returned err. Callers have no way on
 * without the lock, so a contended inheriting lock keeps waiting where a plain
 * one would have blocked: EAGAIN means the kernel had no turnstile to give.
 * Sleep, letting a lower-priority owner run and release it, as roottask's
 * root_mutex_lock does. The nap is the raw timer, which leaves errno alone:
 * nanosleep() would register the caller in the signal state, under a mutex the
 * lock-order checker tracks, and these locks are taken inside it. Any other
 * error would leave the caller going on unlocked: trap. That includes EDEADLK,
 * a re-lock by the owner or a cycle of mutexes the kernel saw hold at once,
 * both bugs here.
 */
static inline bool __libc_pi_lock_again(int err)
{
    if (err == EAGAIN) {
        uint64_t ns = 1000000;

        (void) __timer_timeout_r(CLOCK_MONOTONIC, RTMUX_TIMEOUT_NANOSLEEP, NULL,
                                 &ns, NULL);
        return true;
    }
    if (err)
        __builtin_trap();
    return false;
}

/* Take m, an inheriting lock, as __libc_pi_lock_again says. */
static inline void __libc_pi_lock(pthread_mutex_t *m)
{
    while (__libc_pi_lock_again(pthread_mutex_lock(m)))
        ;
}
#else
/* Host test builds: a plain lock. */
static inline void __libc_pi_lock(pthread_mutex_t *m)
{
    if (pthread_mutex_lock(m))
        __builtin_trap();
}
#endif

#endif /* _RTMUX_LIBC_PI_LOCK_H */
