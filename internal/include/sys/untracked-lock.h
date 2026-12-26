/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef _SYS_UNTRACKED_LOCK_H
#define _SYS_UNTRACKED_LOCK_H

#include <pthread.h>

/* Take and release a statically initialized, non-recursive priority-inheritance
 * mutex that CONFIG_ULOCK_DEBUG must not track: one taken inside malloc (the
 * allocator's own, a backing-store hook's: __crt_morecore, __crt_lesscore), as
 * the checker's acquire hook allocates and would take the allocator again, and
 * the checker's own lock. It otherwise behaves as pthread_mutex_lock on an
 * inheriting mutex, waiting out EAGAIN and a transient priority cycle, and
 * trapping on any other error. Defined in libc for static links (roottask), not
 * exported by libc.so.
 */
void __libc_untracked_lock(pthread_mutex_t *__m);
void __libc_untracked_unlock(pthread_mutex_t *__m);

#endif
