/*
 * RTMux libc-internal: hold off cancellation across an internal wait.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef _RTMUX_LIBC_CANCEL_HOLD_H
#define _RTMUX_LIBC_CANCEL_HOLD_H

#include <pthread.h>
#include "cpucfg.h"

/* A call that is not a cancellation point but waits on a condition variable
 * inside (rwlock locks, barrier waits) must not act on a cancel there: the
 * condition wait would end the thread holding the object's internal mutex, with
 * its waiter count raised, and every later caller would block. Hold
 * cancellation across the wait, and restore the caller's state once the
 * internal mutex is released. A deferred cancel that came meanwhile stays
 * pending for the next cancellation point. If the restore enables cancellation
 * again and the type is asynchronous, it is acted on at the restore, inside the
 * call, after the object's state is updated and its internal mutex released.
 */
static inline unsigned __cancel_hold(void)
{
    return atomic_or_value(&LIBC_TLS()->__flags, PTHREAD_CANCEL_DISABLE) &
           PTHREAD_CANCEL_DISABLE;
}

static inline void __cancel_restore(unsigned held)
{
    unsigned flags;

    if (held)
        return;
    flags = atomic_clr_value(&LIBC_TLS()->__flags, PTHREAD_CANCEL_DISABLE);
    if ((flags & PTHREAD_CTYPE_MASK) == PTHREAD_CANCEL_ASYNCHRONOUS &&
        (flags & PTHREAD_CANCEL_PENDING))
        pthread_testcancel();
}

#endif
