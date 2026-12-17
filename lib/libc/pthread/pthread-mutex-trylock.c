/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <pthread.h>
#include <sys/rtmux-core.h>
#include "cpucfg.h"
#include "pthread-ulock-debug.h"

/* Take the kernel path with a timeout that expires at once: a contended lock
 * queues and is woken with ETIMEDOUT straight away, reported as busy. The
 * kernel ends the timeout only when the call blocks: a lock taken at once, or
 * refused before blocking, leaves it armed, and it would then fire on this
 * thread's next blocking mutex lock, which must not fail with ETIMEDOUT. So it
 * is cleared here unless the call timed out.
 */
static int mutex_lock_immediate(pthread_mutex_t *mutex)
{
    int ret;

    /* Without the timeout the lock below could block: report busy instead. */
    if (__timer_timeout_r(CLOCK_REALTIME, RTMUX_TIMEOUT_MUTEX, NULL, NULL,
                          NULL) < 0)
        return EBUSY;
    ret = __rtmux_pthread_ret(sync_mutex_lock_r((sync_t *) mutex));
    if (ret != ETIMEDOUT)
        (void) __timer_timeout_r(CLOCK_REALTIME, 0, NULL, NULL, NULL);
    return ret;
}

int(pthread_mutex_trylock)(pthread_mutex_t *mutex)
{
    const void *__attribute__((__unused__)) __pc = __builtin_return_address(0);
    unsigned long owner, id = LIBC_TLS()->__owner;
    int ret;

    if ((mutex->count & RTMUX_SYNC_KERNEL_PATH) != 0) {
        unsigned long depth_mask = rtmux_sync_depth_mask(mutex->count);

        /* Re-lock by the owner: recurse in user space if the type allows (a
         * PRIO_PROTECT depth sits in the low 16 bits, clear of the ceiling),
         * else report busy without blocking, matching the plain trylock path.
         * Otherwise take the kernel path (ceiling check and boost, or the
         * robust holder record) with an immediate timeout.
         */
        if ((mutex->owner & ~RTMUX_SYNC_WAITING) == id) {
            if ((mutex->count & RTMUX_SYNC_NONRECURSIVE) != 0)
                return EBUSY;
            if (((unsigned long) mutex->count & depth_mask) == depth_mask)
                return EAGAIN;
            ++mutex->count;
            __ulock_debug_acquire(mutex, __pc);
            return EOK;
        }
        ret = mutex_lock_immediate(mutex);
        if (ret != EOK && ret != EOWNERDEAD)
            return (ret == ETIMEDOUT) ? EBUSY : ret;
        ++mutex->count;
        __ulock_debug_acquire(mutex, __pc);
        return ret;
    }

    /* Is it unlocked? */
    if ((owner = __mutex_smp_cmpxchg(&mutex->owner, 0, id)) == 0) {
        ++mutex->count;
        __ulock_debug_acquire(mutex, __pc);
        return EOK;
    }
    /* Is it recursive and locked by me? */
    if ((mutex->count & RTMUX_SYNC_NONRECURSIVE) == 0) {
        if ((owner & ~RTMUX_SYNC_WAITING) == id) {
            if ((mutex->count & RTMUX_SYNC_COUNTMASK) == RTMUX_SYNC_COUNTMASK)
                return EAGAIN; /* Unix 98 recursive-count saturation */
            ++mutex->count;
            __ulock_debug_acquire(mutex, __pc);
            return EOK;
        }
    }
    /* Statically initialized: the kernel creates the mutex. */
    if (owner == RTMUX_SYNC_INITIALIZER) {
        ret = mutex_lock_immediate(mutex);
        if (ret != EOK) {
            return (ret == ETIMEDOUT) ? EBUSY : ret;
        }

        ++mutex->count;
        __ulock_debug_acquire(mutex, __pc);
        return EOK;
    }

    if (mutex->owner == RTMUX_SYNC_DESTROYED) {
        return EINVAL;
    }
    /* Left so by an owner that died holding a mutex that is not robust. */
    if (mutex->owner == RTMUX_SYNC_NOTRECOVERABLE) {
        return ENOTRECOVERABLE;
    }

    return EBUSY;
}
