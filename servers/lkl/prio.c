/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * The LKL domain's priority floor.
 *
 * A client's request into an LKL server waits on threads other than the one
 * that serves it: LKL runs its network and block stacks in its own kernel
 * threads and timer workers, a device's interrupt thread feeds it, and lkl-netd
 * finishes a parked request, and wakes a poll, from its watcher and parker.
 * Those threads run at a priority of their own, so a client above them would
 * wait for as long as any thread between the two ran. Each such thread
 * therefore runs at the higher of its base priority and the floor: the highest
 * priority among the clients the domain is serving. A client holds the floor
 * (rtmux_lkl_prio_hold) for as long as its request waits on the domain, and
 * drops it when answered; the registered threads are set again whenever the
 * floor moves, so a client with nothing above the base sets no thread.
 *
 * The threads join and leave before they exit, or are forgotten before they are
 * cancelled, under the floor's lock, so it never sets a thread that is gone; a
 * thread is made into a slot kept for it, so that its join cannot fail. A
 * dispatch thread serves each message at the floor (rtmux_lkl_prio_serve), with
 * the priority it runs at, a loan included, held as a demand for as long as the
 * message runs: the floor never falls below the thread's own loan while it is
 * set, so a set, which ends a notification's loan, never lowers it, and a
 * disconnect's closes and detach keep its client's priority. The demand is the
 * client's priority when its request came in or was parked: a priority the
 * client is lent later is not followed. Setting a thread sets its base priority
 * (RTMUX_SCHED_SETPRIO): a priority it inherits from a mutex or a message stays
 * on top of it. A demand is clamped to the highest priority the server may set,
 * so that one the kernel would refuse does not leave the floor where no thread
 * runs; a set that fails anyway is tried again on the next hold or drop.
 *
 * Every lock the domain's threads share inherits priority, and is taken through
 * rtmux_lkl_lock: taking one can fail with EAGAIN while the kernel finds the
 * memory to lend a priority through it. Any other failure is a broken lock, and
 * aborts, as libc's own such locks do. The floor's own lock is the innermost:
 * it is taken under the others (a timer's, LKL's), and none is taken under it.
 */

#include <errno.h>
#include <pthread.h>
#include <sched.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/rtmux-core.h>
#include <time.h>

#include "prio.h"

#define LKL_PRIO_LEVELS 256
#define LKL_PRIO_THREADS 32 /* the table's first size; it doubles when full */

struct lkl_prio_thread {
    pthread_t tid;
    int base;
    int now;
    bool joined;  /* for its life */
    bool serving; /* a message; neither: to be set back to base, retried */
    bool moved;   /* serving: the floor set it, so its end sets base again */
};

static pthread_mutex_t lkl_prio_lock = PTHREAD_MUTEX_INITIALIZER;
static int lkl_prio_base;
static int lkl_prio_max;
static struct lkl_prio_thread *lkl_prio_threads;
static int lkl_prio_cap;
static int lkl_prio_reserved; /* slots kept for threads not yet joined */
static int lkl_prio_nthreads;
static unsigned lkl_prio_demand[LKL_PRIO_LEVELS];
static int lkl_prio_floor;
static bool lkl_prio_stale; /* a set failed: try the threads again */
static struct rtmux_lkl_prio_stats lkl_prio_stats;

int rtmux_lkl_pi_mutex_init(pthread_mutex_t *m)
{
    pthread_mutexattr_t attr;
    int err;

    if (pthread_mutexattr_init(&attr) == EOK) {
        err = pthread_mutexattr_setprotocol(&attr, PTHREAD_PRIO_INHERIT);
        if (err == EOK)
            err = pthread_mutex_init(m, &attr);
        (void) pthread_mutexattr_destroy(&attr);
        if (err == EOK)
            return EOK;
    }
    return pthread_mutex_init(m, NULL);
}

void rtmux_lkl_pi_mutex_reinit(pthread_mutex_t *m)
{
    (void) pthread_mutex_destroy(m);
    if (rtmux_lkl_pi_mutex_init(m) != EOK)
        abort();
}

/* A 1 ms sleep that is neither a cancellation point nor ended by a signal: it
 * may be taken with another lock held.
 */
static void lkl_prio_nap(void)
{
    uint64_t ns = 1000000;

    (void) __timer_timeout_r(CLOCK_MONOTONIC, RTMUX_TIMEOUT_NANOSLEEP, NULL,
                             &ns, NULL);
}

void rtmux_lkl_lock(pthread_mutex_t *m)
{
    int err;

    while ((err = pthread_mutex_lock(m)) == EAGAIN)
        lkl_prio_nap();
    if (err != EOK)
        abort();
}

/* EAGAIN comes back with m still held and nothing waited for: let the kernel
 * find its memory with m free, and report a wakeup, which every caller checks.
 */
static int lkl_prio_again(int err, pthread_mutex_t *m)
{
    if (err != EAGAIN)
        return err;
    pthread_mutex_unlock(m);
    lkl_prio_nap();
    rtmux_lkl_lock(m);
    return EOK;
}

int rtmux_lkl_cond_wait(pthread_cond_t *c, pthread_mutex_t *m)
{
    return lkl_prio_again(pthread_cond_wait(c, m), m);
}

int rtmux_lkl_cond_timedwait(pthread_cond_t *c,
                             pthread_mutex_t *m,
                             const struct timespec *abstime)
{
    return lkl_prio_again(pthread_cond_timedwait(c, m, abstime), m);
}

/* tid's own priority and, in *cur, the one it runs at, a loan included; 0 when
 * it cannot be read.
 */
static int lkl_prio_sched(pthread_t tid, int *cur)
{
    struct sched_param sp;
    int policy;

    if (pthread_getschedparam(tid, &policy, &sp) != EOK)
        sp.sched_priority = sp.sched_curpriority = 0;
    if (cur)
        *cur = sp.sched_curpriority;
    return sp.sched_priority;
}

void rtmux_lkl_prio_init(void)
{
    lkl_prio_base = lkl_prio_sched(pthread_self(), NULL);
    lkl_prio_max = sched_get_priority_max(SCHED_FIFO);
    if (lkl_prio_max <= 0 || lkl_prio_max >= LKL_PRIO_LEVELS)
        lkl_prio_max = LKL_PRIO_LEVELS - 1;
    rtmux_lkl_pi_mutex_reinit(&lkl_prio_lock);
}

int rtmux_lkl_prio_base(void)
{
    return lkl_prio_base;
}

static int lkl_prio_clamp(int prio)
{
    if (prio <= 0)
        return 0;
    return prio < lkl_prio_max ? prio : lkl_prio_max;
}

/* Set t to the higher of its base and the floor. lkl_prio_lock held. */
static void lkl_prio_apply(struct lkl_prio_thread *t)
{
    int want = t->base;

    if ((t->joined || t->serving) && lkl_prio_floor > want)
        want = lkl_prio_floor;
    if (want == t->now)
        return;
    t->moved = true;
    if (pthread_setschedprio(t->tid, want) == EOK) {
        t->now = want;
    } else {
        /* A failed set may still have moved it: its priority is unknown, and
         * the retry sets it whatever the floor is then.
         */
        lkl_prio_stats.set_failures++;
        lkl_prio_stale = true;
        t->now = -1;
    }
}

/* Move the floor to floor, or retry the sets that failed. The caller last, so
 * that one lowering the floor keeps the old priority until the others are set.
 */
static void lkl_prio_move(int floor)
{
    pthread_t self = pthread_self();
    struct lkl_prio_thread *me = NULL;

    if (floor == lkl_prio_floor && !lkl_prio_stale)
        return;
    if (floor != lkl_prio_floor) {
        lkl_prio_floor = floor;
        lkl_prio_stats.moves++;
        if (floor > lkl_prio_stats.high)
            lkl_prio_stats.high = floor;
    }
    lkl_prio_stale = false;
    for (int i = 0; i < lkl_prio_nthreads; i++) {
        if (pthread_equal(lkl_prio_threads[i].tid, self))
            me = &lkl_prio_threads[i];
        else
            lkl_prio_apply(&lkl_prio_threads[i]);
    }
    if (me)
        lkl_prio_apply(me);

    /* A reset that failed and is now made: the entry has nothing left to do.
     * After the loop, as a removal moves the last entry into the slot.
     */
    for (int i = lkl_prio_nthreads - 1; i >= 0; i--) {
        const struct lkl_prio_thread *t = &lkl_prio_threads[i];

        if (!t->joined && !t->serving && t->now == t->base)
            lkl_prio_threads[i] = lkl_prio_threads[--lkl_prio_nthreads];
    }
}

/* Add or take away one demand at prio. lkl_prio_lock held. */
static void lkl_prio_demand_add(int prio)
{
    lkl_prio_demand[prio]++;
    lkl_prio_move(prio > lkl_prio_floor ? prio : lkl_prio_floor);
}

static void lkl_prio_demand_sub(int prio)
{
    int top;

    if (lkl_prio_demand[prio] > 0)
        lkl_prio_demand[prio]--;
    for (top = lkl_prio_floor; top > 0 && lkl_prio_demand[top] == 0; top--)
        ;
    lkl_prio_move(top);
}

void rtmux_lkl_prio_hold(int prio)
{
    if ((prio = lkl_prio_clamp(prio)) == 0)
        return;
    rtmux_lkl_lock(&lkl_prio_lock);
    lkl_prio_demand_add(prio);
    pthread_mutex_unlock(&lkl_prio_lock);
}

void rtmux_lkl_prio_drop(int prio)
{
    if ((prio = lkl_prio_clamp(prio)) == 0)
        return;
    rtmux_lkl_lock(&lkl_prio_lock);
    lkl_prio_demand_sub(prio);
    pthread_mutex_unlock(&lkl_prio_lock);
}

static struct lkl_prio_thread *lkl_prio_find(pthread_t tid)
{
    for (int i = 0; i < lkl_prio_nthreads; i++)
        if (pthread_equal(lkl_prio_threads[i].tid, tid))
            return &lkl_prio_threads[i];
    return NULL;
}

/* Room for one more entry beyond those taken and kept, the table grown if it
 * must; false, and counted, with no memory. lkl_prio_lock held.
 */
static bool lkl_prio_room(void)
{
    if (lkl_prio_nthreads + lkl_prio_reserved == lkl_prio_cap) {
        int cap = lkl_prio_cap ? 2 * lkl_prio_cap : LKL_PRIO_THREADS;
        struct lkl_prio_thread *grown =
            realloc(lkl_prio_threads, (size_t) cap * sizeof *grown);

        if (!grown) {
            lkl_prio_stats.set_failures++;
            return false;
        }
        lkl_prio_threads = grown;
        lkl_prio_cap = cap;
    }
    return true;
}

/* A new entry for tid, running at now, in a slot room was found or kept for.
 * lkl_prio_lock held.
 */
static struct lkl_prio_thread *lkl_prio_add(pthread_t tid, int base, int now)
{
    struct lkl_prio_thread *t = &lkl_prio_threads[lkl_prio_nthreads++];

    *t = (struct lkl_prio_thread) {.tid = tid, .base = base, .now = now};
    return t;
}

static void lkl_prio_remove(struct lkl_prio_thread *t)
{
    *t = lkl_prio_threads[--lkl_prio_nthreads];
}

int rtmux_lkl_prio_create(pthread_t *tid,
                          const pthread_attr_t *attr,
                          void *(*fn)(void *),
                          void *arg)
{
    bool room;
    int err;

    rtmux_lkl_lock(&lkl_prio_lock);
    if ((room = lkl_prio_room()))
        lkl_prio_reserved++;
    pthread_mutex_unlock(&lkl_prio_lock);
    if (!room)
        return ENOMEM;
    if ((err = pthread_create(tid, attr, fn, arg)) != EOK) {
        rtmux_lkl_lock(&lkl_prio_lock);
        lkl_prio_reserved--;
        pthread_mutex_unlock(&lkl_prio_lock);
    }
    return err;
}

void rtmux_lkl_prio_join(int base)
{
    pthread_t self = pthread_self();
    int own = lkl_prio_sched(self, NULL);
    struct lkl_prio_thread *t;

    rtmux_lkl_lock(&lkl_prio_lock);
    lkl_prio_reserved--; /* the slot kept for it by rtmux_lkl_prio_create */
    t = lkl_prio_add(self, base > 0 ? base : own, own);
    t->joined = true;
    lkl_prio_apply(t);
    pthread_mutex_unlock(&lkl_prio_lock);
}

int rtmux_lkl_prio_serve(void)
{
    pthread_t self = pthread_self();
    int cur, own = lkl_prio_sched(self, &cur), prio = lkl_prio_clamp(cur);
    struct lkl_prio_thread *t;

    if (own <= 0) /* no base to come back to: left as it is */
        return 0;
    rtmux_lkl_lock(&lkl_prio_lock);
    t = lkl_prio_find(self);
    if (t ? t->joined || t->serving : !lkl_prio_room()) {
        prio = 0;
    } else {
        /* Marked serving, then the demand: the floor never falls below what
         * this thread runs at, so it is set only to go above. An entry left
         * from a reset that failed keeps its base, which own may no longer be,
         * and counts as moved, so that this message's end tries it again.
         */
        bool reset = t != NULL;

        if (!t)
            t = lkl_prio_add(self, own, cur);
        t->now = cur;
        t->serving = true;
        t->moved = reset;
        if (prio)
            lkl_prio_demand_add(prio);
        lkl_prio_apply(lkl_prio_find(self)); /* the move may have moved it */
        prio = prio ? prio : -1;
    }
    pthread_mutex_unlock(&lkl_prio_lock);
    return prio;
}

void rtmux_lkl_prio_served(int prio)
{
    struct lkl_prio_thread *t;

    if (prio == 0)
        return;
    rtmux_lkl_lock(&lkl_prio_lock);
    if ((t = lkl_prio_find(pthread_self())) && t->serving) {
        /* Back to its own priority before its demand goes, so that the floor's
         * fall does not set it first. One that fails stays, at its base, for
         * the next move of the floor to try again.
         */
        t->serving = false;
        if (!t->moved || pthread_setschedprio(t->tid, t->base) == EOK) {
            lkl_prio_remove(t);
        } else {
            lkl_prio_stats.set_failures++;
            lkl_prio_stale = true;
            t->now = -1;
        }
    }
    if (prio > 0)
        lkl_prio_demand_sub(prio);
    pthread_mutex_unlock(&lkl_prio_lock);
}

void rtmux_lkl_prio_forget(pthread_t tid)
{
    struct lkl_prio_thread *t;

    rtmux_lkl_lock(&lkl_prio_lock);
    if ((t = lkl_prio_find(tid)))
        lkl_prio_remove(t);
    pthread_mutex_unlock(&lkl_prio_lock);
}

void rtmux_lkl_prio_leave(void)
{
    rtmux_lkl_prio_forget(pthread_self());
}

void rtmux_lkl_prio_stats(struct rtmux_lkl_prio_stats *out)
{
    rtmux_lkl_lock(&lkl_prio_lock);
    *out = lkl_prio_stats;
    pthread_mutex_unlock(&lkl_prio_lock);
}
