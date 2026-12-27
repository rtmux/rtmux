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
#include "pthread-mutex-try.h"
#include "pthread-ulock-debug.h"

/* What the lock-order checker records for a lock this took: a trylock waited
 * for nothing and orders nothing; timedlock's first try stands for a lock that
 * would have waited, and orders it after the locks held.
 */
#define TRY_TAKEN()                               \
    (ordered ? __ulock_debug_acquire(mutex, __pc) \
             : __ulock_debug_acquire_try(mutex, __pc))

int __libc_mutex_trylock(pthread_mutex_t *mutex,
                         const void *__attribute__((__unused__)) __pc,
                         bool __attribute__((__unused__)) ordered)
{
    unsigned long owner, id = LIBC_TLS()->__owner;
    int ret;

    if ((mutex->count & RTMUX_SYNC_KERNEL_PATH) != 0) {
        unsigned long depth_mask = rtmux_sync_depth_mask(mutex->count);

        /* Re-lock by the owner: recurse in user space if the type allows (a
         * PRIO_PROTECT depth sits in the low 16 bits, clear of the ceiling),
         * else report busy without blocking, matching the plain trylock path.
         * Otherwise take the kernel path's try (ceiling check and boost, or the
         * robust holder record).
         */
        if ((mutex->owner & ~RTMUX_SYNC_WAITING) == id) {
            if ((mutex->count & RTMUX_SYNC_NONRECURSIVE) != 0)
                return EBUSY;
            if (((unsigned long) mutex->count & depth_mask) == depth_mask)
                return EAGAIN;
            ++mutex->count;
            TRY_TAKEN();
            return EOK;
        }
        ret = __rtmux_pthread_ret(sync_mutex_trylock_r((sync_t *) mutex));
        if (ret != EOK && ret != EOWNERDEAD)
            return ret;
        ++mutex->count;
        TRY_TAKEN();
        return ret;
    }

    /* Is it unlocked? */
    if ((owner = __mutex_smp_cmpxchg(&mutex->owner, 0, id)) == 0) {
        ++mutex->count;
        TRY_TAKEN();
        return EOK;
    }
    /* Is it recursive and locked by me? */
    if ((mutex->count & RTMUX_SYNC_NONRECURSIVE) == 0) {
        if ((owner & ~RTMUX_SYNC_WAITING) == id) {
            if ((mutex->count & RTMUX_SYNC_COUNTMASK) == RTMUX_SYNC_COUNTMASK)
                return EAGAIN; /* Unix 98 recursive-count saturation */
            ++mutex->count;
            TRY_TAKEN();
            return EOK;
        }
    }
    /* Statically initialized: the kernel creates the mutex. */
    if (owner == RTMUX_SYNC_INITIALIZER) {
        ret = __rtmux_pthread_ret(sync_mutex_trylock_r((sync_t *) mutex));
        if (ret != EOK) {
            return ret;
        }

        ++mutex->count;
        TRY_TAKEN();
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

int(pthread_mutex_trylock)(pthread_mutex_t *mutex)
{
    return __libc_mutex_trylock(mutex, __builtin_return_address(0), false);
}
