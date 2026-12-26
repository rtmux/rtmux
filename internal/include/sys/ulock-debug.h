/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef _SYS_ULOCK_DEBUG_H
#define _SYS_ULOCK_DEBUG_H

/* Tell CONFIG_ULOCK_DEBUG that the lock at lock is another lock from now on (a
 * pooled lock given to a new owner), so it inherits none of the old one's
 * order; pthread_mutex_destroy and pthread_mutex_init do the same. Nothing
 * without the checker. Defined in libc for static links (roottask), not
 * exported by libc.so.
 */
#ifdef CONFIG_ULOCK_DEBUG
void __ulock_debug_forget(const void *__lock);
#else
#define __ulock_debug_forget(lock) ((void) 0)
#endif

#endif
