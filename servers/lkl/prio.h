/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef RTMUX_LKL_PRIO_H
#define RTMUX_LKL_PRIO_H

#include <pthread.h>
#include <time.h>

/* The LKL domain's priority floor (prio.c): the highest priority among the
 * clients it is serving, which the threads it waits on run at.
 */
struct rtmux_lkl_prio_stats {
    int high;                 /* the highest it reached, as clamped */
    unsigned long long moves; /* changes of the floor */
    /* thread priorities that could not be set, and threads left out of it for
     * want of memory
     */
    unsigned long long set_failures;
};

/* A mutex that inherits priority, or a plain one if that cannot be had: the
 * result of the init that was used.
 */
int rtmux_lkl_pi_mutex_init(pthread_mutex_t *m);

/* The same over a mutex made by PTHREAD_MUTEX_INITIALIZER, destroyed first: the
 * kernel knows a mutex by its address. Before any other thread uses it. A lock
 * that cannot be made aborts, as a failed lock does, before the server starts.
 */
void rtmux_lkl_pi_mutex_reinit(pthread_mutex_t *m);

/* Lock m, waiting out EAGAIN, which a mutex that inherits can return while the
 * kernel finds the memory to lend through it; abort on any other failure. The
 * condition waits do the same, reporting EAGAIN as a wakeup, always with m
 * held.
 */
void rtmux_lkl_lock(pthread_mutex_t *m);
int rtmux_lkl_cond_wait(pthread_cond_t *c, pthread_mutex_t *m);
int rtmux_lkl_cond_timedwait(pthread_cond_t *c,
                             pthread_mutex_t *m,
                             const struct timespec *abstime);

/* Make the floor's lock and note the base priority, the calling thread's, and
 * the highest priority the server may set: once, before the server makes any
 * other thread (rtmux_lkl_domain_init).
 */
void rtmux_lkl_prio_init(void);

/* The priority of the server's main thread, which LKL's threads run at with no
 * client holding the floor: a thread LKL makes may be made by one serving a
 * client, or raised to the floor, so each sets its base from this.
 */
int rtmux_lkl_prio_base(void);

/* Hold the floor at prio or above for a client being served, until the drop. */
void rtmux_lkl_prio_hold(int prio);
void rtmux_lkl_prio_drop(int prio);

/* Make a thread that runs at the floor: a slot is kept for it (ENOMEM, and no
 * thread, when the table cannot grow), and its first step is the join, which
 * then cannot fail. It runs at the higher of base (its own priority when 0) and
 * the floor until it leaves, or is forgotten before it is cancelled, which
 * skips its own leave.
 */
int rtmux_lkl_prio_create(pthread_t *tid,
                          const pthread_attr_t *attr,
                          void *(*fn)(void *),
                          void *arg);
void rtmux_lkl_prio_join(int base);
void rtmux_lkl_prio_leave(void);
void rtmux_lkl_prio_forget(pthread_t tid);

/* Serve one message at the floor, the priority the calling dispatch thread runs
 * at (its client's, by a message's or a notification's loan) held for it, until
 * rtmux_lkl_prio_served with what serve returned sets it back to its own.
 */
int rtmux_lkl_prio_serve(void);
void rtmux_lkl_prio_served(int prio);

void rtmux_lkl_prio_stats(struct rtmux_lkl_prio_stats *out);

#endif
