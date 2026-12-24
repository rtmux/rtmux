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
    /* Passing a NULL for event is the same as notify = SIGEV_UNBLOCK */
    ret = __timer_timeout_r(cond->owner == RTMUX_SYNC_INITIALIZER
                                ? CLOCK_REALTIME
                                : (clockid_t) cond->count,
                            TIMER_ABSTIME | RTMUX_TIMEOUT_CONDVAR, 0, &t, 0);

    /* A positive return is the previous timeout state, which the arm replaced:
     * only a negative one is an error.
     */
    if (ret < 0) {
        __libc_wait_exit(&w);
        return -ret;
    }

    ret = __rtmux_pthread_ret(
        sync_condvar_wait_r((sync_t *) cond, (sync_t *) mutex));
    __libc_wait_exit(&w);
    if (ret == EINTR) {
        ret = EOK;
    } else if (ret != EOK && ret != ETIMEDOUT) {
        /* Some errors return before the wait blocks, with the timeout armed. */
        (void) __timer_timeout_r(CLOCK_REALTIME, 0, NULL, NULL, NULL);
    }
    return ret;
}
