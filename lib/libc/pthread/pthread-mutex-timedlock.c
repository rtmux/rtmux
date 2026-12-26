/*
 * pthread_mutex_timedlock().
 *
 * SPDX-License-Identifier: Apache-2.0
 * Copyright (c) 2026 RTMux contributors
 */

#include <errno.h>
#include <pthread.h>
#include <time.h>
#include <sys/rtmux-core.h>
#include "cpucfg.h"
#include "pthread-mutex-try.h"
#include "timeout-arm.h"
#include "time-util.h"

/* timedlock never acquires the mutex itself: every success routes through the
 * trylock below or pthread_mutex_lock, both of which run the lock-order
 * checker's acquire hook. The trylock records the lock as a blocking one: a
 * timedlock waits when the mutex is busy, so a lock it takes at once is still
 * ordered after the locks held.
 */

int pthread_mutex_timedlock(pthread_mutex_t *mutex,
                            const struct timespec *abs_timeout)
{
    uint64_t timeout;
    int ret;

    ret = __libc_mutex_trylock(mutex, __builtin_return_address(0), true);
    if (ret != EBUSY)
        return ret;

    if (!abs_timeout || !TIMESPEC_VALID(abs_timeout))
        return EINVAL;

    timeout = __rtmux_timespec2nsec(abs_timeout); /* saturate, never wrap */

    ret = __libc_timeout_arm(CLOCK_REALTIME, RTMUX_TIMEOUT_MUTEX, timeout);
    if (ret != EOK)
        return ret;

    /* A lock taken in user space does not end the armed timeout: clear it, or
     * it would fire on this thread's next blocking mutex lock.
     */
    ret = pthread_mutex_lock(mutex);
    (void) __timer_timeout_r(CLOCK_REALTIME, 0, NULL, NULL, NULL);
    return ret;
}
