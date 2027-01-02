/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <pthread.h>
#include "pthread-key.h"
#include "cpucfg.h"

/* A value stored under an earlier generation of the key's index belongs to a
 * deleted key: it reads as NULL (pthread_setspecific).
 */
#undef pthread_getspecific
void *pthread_getspecific(pthread_key_t key)
{
    struct _thread_local_storage *tls = LIBC_TLS();
    void **block = tls->__keydata;
    unsigned n = tls->__numkeys;

    if ((unsigned) key >= n ||
        _key_gens(block, n)[key] !=
            __atomic_load_n(&_key_gen[key], __ATOMIC_ACQUIRE))
        return NULL;
    return block[key];
}
