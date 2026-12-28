/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <pthread.h>
#include <inttypes.h>
#include <sys/rtmux-core.h>
#include "cpucfg.h"
#include "signal-state.h"
#include "pthread-ulock-debug.h"
#include "timeout-arm.h"
#include "time-util.h"

int pthread_cond_timedwait(pthread_cond_t *cond,
                           pthread_mutex_t *mutex,
                           const struct timespec *abstime)
{
    libc_waiter_t w;
    int ret;
    uint64_t t;

    if ((mutex->owner & ~RTMUX_SYNC_WAITING) != LIBC_TLS()->__owner) {
        return EPERM;
    }

    if (!TIMESPEC_VALID(abstime)) {
        return EINVAL;
    }

    pthread_testcancel();
    t = __rtmux_timespec2nsec(abstime); /* saturate: never wrap into the past */

    /* Register before arming (see signal-state.h). */
    __libc_wait_enter(&w);
    ret = __libc_timeout_arm(cond->owner == RTMUX_SYNC_INITIALIZER
                                 ? CLOCK_REALTIME
                                 : (clockid_t) cond->count,
                             RTMUX_TIMEOUT_CONDVAR, t);
    if (ret != EOK) {
        __libc_wait_exit(&w);
        return ret;
    }

    ret = __rtmux_pthread_ret(
        sync_condvar_wait_r((sync_t *) cond, (sync_t *) mutex));
    __ulock_debug_cond_return(mutex, ret); /* before a tracked lock is taken */
    __libc_wait_exit(&w);

    if (ret == EINTR)
        ret = EOK;
    return ret;
}
