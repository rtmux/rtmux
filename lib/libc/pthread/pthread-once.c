/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <pthread.h>
#include <stdbool.h>

/* The once word holds ONCE_DONE in bit 0, ONCE_GONE in bit 1, and above them
 * the number of callers inside the slow path. Every caller there counts itself
 * in before it touches the mutex and out after it is finished with it, and the
 * mutex is destroyed only when the count falls to zero with the routine done: a
 * destroy with a caller still queued on the mutex would strand that caller,
 * since the kernel wakes no waiter when it marks a mutex destroyed. The count
 * and the bits share one word, so a caller that counts itself in after the
 * routine finished sees ONCE_DONE in the value it replaced and never reaches
 * the mutex. ONCE_GONE is the claim to destroy the mutex, taken before the
 * destroy, so one caller only destroys it.
 */
#define ONCE_DONE 1
#define ONCE_GONE 2
#define ONCE_CALLER 4

static void once_leave(pthread_once_t *once_control)
{
    int done = ONCE_DONE;

    if (__atomic_sub_fetch(&once_control->once, ONCE_CALLER,
                           __ATOMIC_ACQ_REL) == ONCE_DONE &&
        __atomic_compare_exchange_n(&once_control->once, &done,
                                    ONCE_DONE | ONCE_GONE, false,
                                    __ATOMIC_ACQ_REL, __ATOMIC_RELAXED))
        (void) pthread_mutex_destroy(&once_control->mutex);
}

/* The routine was cancelled: POSIX treats it as never called, so the done bit
 * stays clear and the mutex is kept for the next caller.
 */
static void pthread_once_cancel(void *data)
{
    pthread_once_t *once_control = data;

    pthread_mutex_unlock(&once_control->mutex);

    /* Another caller can run the routine and leave while this one is still
     * counted: the count may then end here, with the routine done.
     */
    once_leave(once_control);
}

static int pthread_once_slow(pthread_once_t *once_control,
                             void (*init_routine)(void))
{
    pthread_mutex_t *mutex = &once_control->mutex;
    int ret;

    if (__atomic_fetch_add(&once_control->once, ONCE_CALLER, __ATOMIC_ACQ_REL) &
        ONCE_DONE) {
        once_leave(once_control);
        return EOK;
    }

    if ((ret = pthread_mutex_lock(mutex)) != EOK) {
        int done =
            __atomic_load_n(&once_control->once, __ATOMIC_ACQUIRE) & ONCE_DONE;

        once_leave(once_control);
        return done ? EOK : ret;
    }

    if (!(__atomic_load_n(&once_control->once, __ATOMIC_RELAXED) & ONCE_DONE)) {
        pthread_cleanup_push(pthread_once_cancel, once_control);
        init_routine();
        pthread_cleanup_pop(0);
        __atomic_fetch_or(&once_control->once, ONCE_DONE, __ATOMIC_RELEASE);
    }

    pthread_mutex_unlock(mutex);
    once_leave(once_control);
    return EOK;
}

int pthread_once(pthread_once_t *once_control, void (*init_routine)(void))
{
    if (!(__atomic_load_n(&once_control->once, __ATOMIC_ACQUIRE) & ONCE_DONE))
        return pthread_once_slow(once_control, init_routine);
    return EOK;
}
