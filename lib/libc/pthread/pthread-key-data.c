/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <pthread.h>
#include "pthread-key.h"

_key_destructor_t *_key_destructor = NULL; /* allocated at first create */
uint64_t _key_gen[PTHREAD_KEYS_MAX];
pthread_mutex_t _key_mutex = PTHREAD_MUTEX_INITIALIZER;
