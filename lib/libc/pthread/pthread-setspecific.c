/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <limits.h>
#include <errno.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h> /* for memset */
#include <pthread.h>
#include "pthread-key.h"
#include "cpucfg.h"

/* struct _thread_local_storage is public (sys/storage.h) and laid out by the
 * kernel too: keep it where it is.
 */
_Static_assert(sizeof(struct _thread_local_storage) == 104,
               "the thread local storage layout is ABI");
_Static_assert(offsetof(struct _thread_local_storage, __keydata) == 64,
               "the thread local storage layout is ABI");

/* The TSD block each tid last used, handed to the next thread of that tid.
 * Blocks are never freed.
 */
static struct keyinfo {
    unsigned numkeys;
    void **keydata;
} *keyarray;
static unsigned keysize;
static pthread_mutex_t keymutex = PTHREAD_MUTEX_INITIALIZER;

/* Give this thread a block of at least key + 1 slots: take over the one its tid
 * used last, values and generations zeroed, and grow it. keymutex guards
 * keyarray; the block itself is only ever touched by its own thread.
 */
static int key_block_grow(struct _thread_local_storage *tls, pthread_key_t key)
{
    unsigned tid_index = (unsigned) tls->__tid - 1;
    unsigned n, want = (unsigned) key + 1;
    void **block;
    int status;

    if ((status = _key_lock(&keymutex, _KEY_TEST_KEYMUTEX)) != EOK)
        return status;

    if (!tls->__keydata) {
        /* this is the first pthread_setspecific for this thread */
        if (tid_index >= keysize) {
            /* the largest tid in the process to use pthread_setspecific: grow
             * the array to remember its block
             */
            struct keyinfo *tmp;

            if (!(tmp =
                      realloc(keyarray, (unsigned) tls->__tid * sizeof *tmp))) {
                pthread_mutex_unlock(&keymutex);
                return ENOMEM;
            }
            keyarray = tmp;
            memset(&keyarray[keysize], 0,
                   sizeof *tmp * ((unsigned) tls->__tid - keysize));
            keysize = (unsigned) tls->__tid;
        }

        /* The tid was used before: re-use its block, but zero it. A zeroed
         * generation is even, so it never matches a live key.
         */
        tls->__keydata = keyarray[tid_index].keydata;
        tls->__numkeys = keyarray[tid_index].numkeys;
        if (tls->__keydata)
            memset(tls->__keydata, 0, _key_block_size(tls->__numkeys));
    }

    n = tls->__numkeys;
    if (want > n) {
        uint64_t *gens;

        if (!(block = realloc(tls->__keydata, _key_block_size(want)))) {
            pthread_mutex_unlock(&keymutex);
            return ENOMEM;
        }

        /* Move the generations past the new values, then zero the new slots of
         * both.
         */
        gens = _key_gens(block, want);
        memmove(gens, _key_gens(block, n), n * sizeof *gens);
        memset(&block[n], 0, (size_t) (want - n) * sizeof *block);
        memset(&gens[n], 0, (size_t) (want - n) * sizeof *gens);
        keyarray[tid_index].keydata = tls->__keydata = block;
        keyarray[tid_index].numkeys = tls->__numkeys = want;
    }
    pthread_mutex_unlock(&keymutex);
    return EOK;
}

/* Grow this thread's block to hold key, then store. Out of line, so that the
 * store into an existing slot needs no stack frame.
 */
static __attribute__((__noinline__)) int key_set_grow(pthread_key_t key,
                                                      const void *value,
                                                      uint64_t gen)
{
    struct _thread_local_storage *tls = LIBC_TLS();
    int status = key_block_grow(tls, key);

    if (status == EOK) {
        tls->__keydata[key] = (void *) value;
        _key_gens(tls->__keydata, tls->__numkeys)[key] = gen;
    }
    return status;
}

/* No lock once this thread's slot exists: the key is live when its generation
 * is odd, and the slot keeps the value with that generation, so a delete and a
 * create at the same index, even between the load and the stores, leave a value
 * that matches no key (pthread_getspecific, pthread_exit). Only this thread
 * writes its own block.
 */
int pthread_setspecific(pthread_key_t key, const void *value)
{
    struct _thread_local_storage *tls = LIBC_TLS();
    void **block = tls->__keydata;
    unsigned n = tls->__numkeys;
    uint64_t gen;

    if (key < 0 || (unsigned) key >= PTHREAD_KEYS_MAX)
        return EINVAL;
    gen = __atomic_load_n(&_key_gen[key], __ATOMIC_ACQUIRE);
    if (!(gen & 1))
        return EINVAL;
    if ((unsigned) key >= n)
        return key_set_grow(key, value, gen);

    block[key] = (void *) value;
    _key_gens(block, n)[key] = gen;
    return EOK;
}
