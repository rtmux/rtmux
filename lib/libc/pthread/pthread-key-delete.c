/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <limits.h>
#include <pthread.h>
#include "pthread-key.h"

/* O(1): publishing the dead generation is what retires every thread's value of
 * the key; no thread's slot is visited (see _KEY_GEN_RETIRED).
 */
int pthread_key_delete(pthread_key_t key)
{
    uint64_t gen;

    if (key < 0 || (unsigned) key >= PTHREAD_KEYS_MAX)
        return EINVAL;

    if (_key_lock(&_key_mutex, _KEY_TEST_KEY_MUTEX) != EOK)
        return EINVAL;
    gen = _key_gen[key];
    if (!(gen & 1)) {
        pthread_mutex_unlock(&_key_mutex);
        return EINVAL;
    }
    __atomic_store_n(&_key_gen[key], gen + 1, __ATOMIC_RELEASE);
    _key_destructor[key] = NULL;
    pthread_mutex_unlock(&_key_mutex);
    return EOK;
}
