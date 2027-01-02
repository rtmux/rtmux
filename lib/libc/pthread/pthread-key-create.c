/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <stdlib.h>
#include <limits.h>
#include <errno.h>
#include <pthread.h>
#include "pthread-key.h"

int pthread_key_create(pthread_key_t *key, void (*destructor)(void *))
{
    int ret;
    pthread_key_t k;

    /* is destructor valid? */
    if (destructor == _KEY_NONE)
        return EINVAL;
    if ((ret = _key_lock(&_key_mutex, _KEY_TEST_KEY_MUTEX)) != EOK) {
        return ret;
    }

    /* The destructor table is allocated at the first create, so that a program
     * without TSD does not carry it. It is read only for a live key.
     */
    if (!_key_destructor && !(_key_destructor = malloc(sizeof *_key_destructor *
                                                       PTHREAD_KEYS_MAX))) {
        pthread_mutex_unlock(&_key_mutex);
        return ENOMEM;
    }
    /* find the first free index; a retired one is never reused */
    for (k = 0; k < PTHREAD_KEYS_MAX; k++) {
        if (!(_key_gen[k] & 1) && _key_gen[k] != _KEY_GEN_RETIRED)
            break;
    }
    if (k >= PTHREAD_KEYS_MAX) {
        pthread_mutex_unlock(&_key_mutex);
        return EAGAIN;
    }

    /* The destructor first, then the live generation: pthread_exit reads the
     * pair under _key_mutex, and a setter that sees the generation (acquire)
     * sees a key whose destructor is in place.
     */
    _key_destructor[k] = destructor;
    __atomic_store_n(&_key_gen[k], _key_gen[k] + 1, __ATOMIC_RELEASE);
    *key = k;

    pthread_mutex_unlock(&_key_mutex);
    return EOK;
}
