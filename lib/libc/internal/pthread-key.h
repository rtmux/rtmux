/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef _PTHREAD_KEY_INCLUDED
#define _PTHREAD_KEY_INCLUDED

#include <limits.h>
#include <pthread.h>
#include <stdint.h>
#include <sys/cdefs.h>

#define _KEY_NONE ((_key_destructor_t) - 1)

typedef void (*_key_destructor_t)(void *);

/* Each key index has a generation: odd while a key lives there, advanced at
 * create and at delete, and read without a lock by pthread_setspecific and
 * pthread_getspecific (acquire), written under _key_mutex (release). A thread
 * slot remembers the generation it was stored under, so a value left by a
 * deleted key never matches a key created later at the same index, and a delete
 * needs to visit no thread. An index whose generation is _KEY_GEN_RETIRED is
 * never reused: its next delete would wrap to 0.
 */
#define _KEY_GEN_RETIRED (UINT64_MAX - 1)

extern _key_destructor_t *_key_destructor __hidden;
extern uint64_t _key_gen[PTHREAD_KEYS_MAX] __hidden;
extern pthread_mutex_t _key_mutex __hidden;

/* A thread's TSD block, at tls->__keydata: __numkeys values, then the
 * generation each was stored under. A block that grows moves its generations
 * with it.
 */
static __inline__ size_t _key_gens_offset(unsigned n)
{
    size_t align = _Alignof(uint64_t);

    return (n * sizeof(void *) + align - 1) & ~(align - 1);
}

static __inline__ uint64_t *_key_gens(void **block, unsigned n)
{
    return (uint64_t *) (void *) ((char *) block + _key_gens_offset(n));
}

static __inline__ size_t _key_block_size(unsigned n)
{
    return _key_gens_offset(n) + n * sizeof(uint64_t);
}

/* Test hook: the syscall-testing fixture defines it to count, per calling
 * thread, the acquisitions of the two TSD locks (_KEY_TEST_KEY_MUTEX,
 * _KEY_TEST_KEYMUTEX, n 1). It runs once the lock is held, so the fixture can
 * also keep the lock held for a while. A program without the hook pays one test
 * per lock.
 */
enum {
    _KEY_TEST_KEY_MUTEX = 1,
    _KEY_TEST_KEYMUTEX = 2,
};
extern void __rtmux_test_key_lock(int what, unsigned n) __attribute__((weak));

static __inline__ int _key_lock(pthread_mutex_t *m, int what)
{
    int ret = pthread_mutex_lock(m);

    if (ret == 0 && __rtmux_test_key_lock)
        __rtmux_test_key_lock(what, 1);
    return ret;
}

#endif
