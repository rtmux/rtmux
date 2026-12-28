/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * Debug-only userspace lock-rank (lockdep-style) checker hooks.
 *
 * The mutex acquire/release fast paths call these to record a per-thread stack
 * of held locks and a global graph of "held-before" edges keyed by lock
 * address; a reverse edge is an AB/BA deadlock and aborts. With
 * CONFIG_ULOCK_DEBUG unset the hooks are no-op macros, so a normal build pays
 * no code-size or runtime cost.
 */

#ifndef __PTHREAD_ULOCK_DEBUG_H_INCLUDED
#define __PTHREAD_ULOCK_DEBUG_H_INCLUDED

#include <sys/ulock-debug.h> /* __ulock_debug_forget */

#ifdef CONFIG_ULOCK_DEBUG

void __ulock_debug_acquire(const void *lock, const void *pc);
void __ulock_debug_acquire_try(const void *lock, const void *pc);
void __ulock_debug_release(const void *lock);
void __ulock_debug_thread_exit(void);

/* After a condition wait on mutex m that returned err (an errno or 0): a wait
 * can return without m (an inconsistent robust mutex comes back
 * ENOTRECOVERABLE, released), and the checker must not keep it held. EFAULT can
 * mean m was unmapped during the wait, so m is not read; it can also mean the
 * condvar was invalid and m is still held, which reading m cannot tell apart
 * without faulting. Both are uses of an invalid object, and the checker drops m
 * in either case.
 */
#define __ulock_debug_cond_return(m, err)                              \
    do {                                                               \
        if ((err) == EFAULT ||                                         \
            ((m)->owner & ~RTMUX_SYNC_WAITING) != LIBC_TLS()->__owner) \
            __ulock_debug_release(m);                                  \
    } while (0)

#else

#define __ulock_debug_cond_return(m, err) ((void) 0)
#define __ulock_debug_acquire(lock, pc) ((void) 0)
#define __ulock_debug_acquire_try(lock, pc) ((void) 0)
#define __ulock_debug_release(lock) ((void) 0)
#define __ulock_debug_thread_exit() ((void) 0)

#endif /* CONFIG_ULOCK_DEBUG */

#endif /* __PTHREAD_ULOCK_DEBUG_H_INCLUDED */
