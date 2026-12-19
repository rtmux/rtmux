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
#include <time.h>

#ifdef RTMUX_SYNC_INITIALIZER
#include "cpucfg.h"

#define LIBC_PI_MUTEX_INITIALIZER \
    {RTMUX_SYNC_NONRECURSIVE | RTMUX_SYNC_PRIOINHERIT, RTMUX_SYNC_INITIALIZER}

/* Whether to try lock m again after it returned err. Callers have no way on
 * without the lock, so a contended inheriting lock keeps waiting where a plain
 * one would have blocked:
 *   EAGAIN : the kernel had no turnstile to give.
 *   EDEADLK: its priority walk met a cycle, unless the caller owns m itself.
 *            The walk reads each owner and wait in turn, unlocked, so the
 *            cycle can be one that is already gone.
 * Sleep, letting a lower-priority owner run and release it, as roottask's
 * root_mutex_lock does, keeping the caller's errno. Any other error, or a
 * re-lock by the owner, would leave the caller going on unlocked: trap.
 */
static inline bool __libc_pi_lock_again(int err, const pthread_mutex_t *m)
{
    if (err == EAGAIN || (err == EDEADLK && (m->owner & ~RTMUX_SYNC_WAITING) !=
                                                LIBC_TLS()->__owner)) {
        struct timespec delay = {.tv_nsec = 1000000};
        int saved = errno;

        (void) nanosleep(&delay, NULL);
        errno = saved;
        return true;
    }
    if (err)
        __builtin_trap();
    return false;
}

/* Take m, an inheriting lock, as __libc_pi_lock_again says. */
static inline void __libc_pi_lock(pthread_mutex_t *m)
{
    while (__libc_pi_lock_again(pthread_mutex_lock(m), m))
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
