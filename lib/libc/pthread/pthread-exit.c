/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <stdlib.h>
#include <limits.h>
#include <pthread.h>
#include <atomic.h>
#include <sys/rtmux-core.h>
#include "pthread-key.h"
#include "pthread-ulock-debug.h"
#include "cpucfg.h"
#include "signal-state.h"

/* Call the thread_specific_data destructor functions. The loop is bounded by
 * this thread's own slots; a destructor that stores past them grows the block,
 * and the next pass reads the new count. Out of line, so that a thread that
 * never used TSD does not pay for it in pthread_exit.
 */
static __attribute__((__noinline__)) void key_run_destructors(
    volatile struct _thread_local_storage *tls)
{
    int loop, again;

    for (loop = 0, again = 1; again && loop < PTHREAD_DESTRUCTOR_ITERATIONS;
         loop++) {
        again = 0;
        for (unsigned i = 0; i < tls->__numkeys; i++) {
            void **block = tls->__keydata;
            uint64_t *gens = _key_gens(block, tls->__numkeys);
            void *data = block[i];
            void (*destructor)(void *) = NULL;

            /* An empty slot has no destructor to run. A slot stored under an
             * earlier generation of index i belongs to a deleted key: it never
             * matches again (generations only advance), so it is cleared
             * without the lock and no destructor receives it. Only this thread
             * writes its slots.
             */
            if (!data)
                continue;
            if (gens[i] != __atomic_load_n(&_key_gen[i], __ATOMIC_ACQUIRE)) {
                block[i] = NULL;
                continue;
            }

            /* Under _key_mutex the generation and the destructor are a pair: a
             * slot still of the key's generation takes the key's destructor. A
             * live value whose key has no destructor stays, for other
             * destructors to read. The lock never spans the call, which is user
             * code that may re-enter the key API. A one-shot mutex timeout the
             * thread left armed ends the first try; a slot whose lock cannot be
             * had keeps its value and runs no destructor.
             */
            if (_key_lock(&_key_mutex, _KEY_TEST_KEY_MUTEX) != EOK &&
                _key_lock(&_key_mutex, _KEY_TEST_KEY_MUTEX) != EOK)
                continue;
            if (gens[i] == _key_gen[i] &&
                (destructor = _key_destructor[i]) != NULL)
                block[i] = NULL; /* clear before running, under the lock */
            pthread_mutex_unlock(&_key_mutex);

            if (destructor) {
                destructor(data);
                again = 1;
            }
        }
    }
}

void pthread_exit(void *value_ptr)
{
    struct __cleanup_handler *handler;
    volatile struct _thread_local_storage *tls = LIBC_TLS();

    /* Disable pthread_cancel and set cancel type to deferred */
    atomic_or(&tls->__flags, PTHREAD_CANCEL_DISABLE);
    atomic_clr(&tls->__flags, PTHREAD_CANCEL_ASYNCHRONOUS); /* make defered */

    /* A cancelled thread never returns through the blocking wrapper it was in;
     * drop its wait registration before anything can run on its stack.
     */
    __libc_wait_purge((int) pthread_self());

    /* A thread leaving a handler or a pselect delivers no signal from here on
     * (thread_exit_mark).
     */
    __libc_signal_thread_exit_begin();

    /* call the cleanup handlers */
    while ((handler = tls->__cleanup)) {
        tls->__cleanup = handler->__next;
        handler->__routine(handler->__save);
    }

    if (tls->__numkeys)
        key_run_destructors(tls);

    __libc_signal_thread_exit();
    __ulock_debug_thread_exit();
    (void) thread_destroy_r(0, -1, value_ptr);
#ifdef __GNUC__
    for (;;)
        ; /* Get gcc to shut up about a noreturn function returning */
#endif
}
