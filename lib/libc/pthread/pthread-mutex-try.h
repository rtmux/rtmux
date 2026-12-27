/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef __PTHREAD_MUTEX_TRY_H_INCLUDED
#define __PTHREAD_MUTEX_TRY_H_INCLUDED

#include <pthread.h>
#include <stdbool.h>

/* pthread_mutex_trylock for libc's own callers: pc is the caller's return
 * address for the lock-order checker, and ordered says to record the lock as
 * one taken by a blocking lock (pthread_mutex_timedlock's first try), with the
 * order it implies, rather than as a trylock, which orders nothing. Not
 * exported by libc.so.
 */
int __libc_mutex_trylock(pthread_mutex_t *mutex, const void *pc, bool ordered);

#endif /* __PTHREAD_MUTEX_TRY_H_INCLUDED */
