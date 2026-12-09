/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * yield-steal: a thread that yields runs a ready peer of its priority queued on
 * another hart.
 *
 * A peer runs on hart 1, allowed on harts 0 and 1, and is preempted there by a
 * higher-priority thread pinned to hart 1 that then spins for HOLD_MS. The peer
 * goes back on hart 1's queue. Hart 0 runs a thread spinning on sched_yield,
 * and every other hart a thread spinning without one, so that no hart is idle
 * and none takes the peer when its tick comes. The yield must take it: the peer
 * runs again within a few ticks, not after the hold. Checked with the yielding
 * thread in SCHED_FIFO and in SCHED_RR.
 *
 * A third case has no yields: hart 0 spins in SCHED_FIFO one priority below the
 * peer. The hart that displaced the peer must tell hart 0 to take it.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <pthread.h>
#include <sched.h>
#include <semaphore.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <unistd.h>

#include "test.h"

extern int cpuid(void); /* libc: this thread's hart, from its cpupage */

#define HOLD_MS 300
#define GAP_LIMIT_MS 50 /* many ticks, and well short of the hold */
#define MAX_HARTS 32

struct yield_steal {
    int harts;
    bool lower;               /* hart 0 does not yield, and runs below the peer */
    sem_t go;                 /* posted by the peer to start the hold */
    atomic_int ready;         /* spinners and the peer, pinned and running */
    atomic_int held;          /* the preemptor has started its hold */
    atomic_int stop;          /* the hold is over */
    atomic_int before;        /* the peer's hart when it woke the preemptor */
    _Atomic uint64_t resumed; /* when the peer first ran in the hold */
    uint64_t gap;             /* how long the peer waited to run again */
    atomic_ulong yields;
};

struct spinner_arg {
    struct yield_steal *s;
    int hart;
};

/* Spins on its hart until the hold is over: on sched_yield on hart 0 (not in the
 * lower-priority case), without one on the others, which only keeps them from
 * going idle.
 */
static void *spinner(void *raw)
{
    struct spinner_arg *a = raw;
    struct yield_steal *s = a->s;

    if (test_pin_mask(1u << a->hart) != 0)
        return NULL;
    (void) sched_yield();
    atomic_fetch_add(&s->ready, 1);
    while (!atomic_load(&s->stop)) {
        if (a->hart == 0 && !s->lower) {
            (void) sched_yield();
            atomic_fetch_add(&s->yields, 1);
        }
    }
    return NULL;
}

/* Starts on hart 1, then may also run on hart 0. Notes on which hart it was
 * when it woke the preemptor, and when it first runs after the hold began: the
 * flag is read before the clock, and only the preemptor, running on hart 1
 * while the peer cannot, sets it, so the reading is one taken after the
 * preemption.
 *
 * Once every spinner runs, it wakes the preemptor, which has waited on hart 1
 * without running there: a preemptor that woke on its own (a sleep's timer)
 * would preempt the peer early, and the yield under test would then take the
 * peer to hart 0 before the hold.
 */
static void *peer(void *raw)
{
    struct yield_steal *s = raw;

    if (test_pin_mask(2u) != 0)
        return NULL;
    for (int i = 0; cpuid() != 1 && i < 1000; i++)
        (void) sched_yield();
    if (test_pin_mask(3u) != 0)
        return NULL;
    atomic_fetch_add(&s->ready, 1);
    while (atomic_load(&s->ready) < s->harts && !atomic_load(&s->stop))
        ;
    atomic_store(&s->before, cpuid());
    (void) sem_post(&s->go);
    while (!atomic_load(&s->stop)) {
        if (!atomic_load(&s->resumed) && atomic_load(&s->held))
            atomic_store(&s->resumed, test_mono_ns());
    }
    return NULL;
}

/* Waits on hart 1 for the peer's word, then preempts it and holds the hart.
 * Started first, so it blocks before the peer reaches hart 1.
 */
static void *preemptor(void *raw)
{
    struct yield_steal *s = raw;
    struct timespec until;
    uint64_t start, resumed;
    int rc = -1;

    if (test_pin_mask(2u) == 0 && clock_gettime(CLOCK_REALTIME, &until) == 0) {
        until.tv_sec += 2; /* a thread that could not pin itself */
        while ((rc = sem_timedwait(&s->go, &until)) != 0 && errno == EINTR)
            ;
    }
    if (rc != 0) {
        atomic_store(&s->stop, 1);
        return NULL;
    }
    start = test_mono_ns();
    atomic_store(&s->held, 1);
    while (test_mono_ns() - start < (uint64_t) HOLD_MS * 1000000)
        ;
    resumed = atomic_load(&s->resumed);
    s->gap = resumed ? resumed - start : (uint64_t) HOLD_MS * 1000000;
    atomic_store(&s->stop, 1);
    return NULL;
}

/* Runs the case once.
 *
 * Returns false when it could not be set up as described (the peer was not on
 * hart 1 when the hold began), with nothing reported.
 */
static bool yield_steal_case(int policy, int harts, int prio, bool lower, bool last)
{
    struct yield_steal s = {.harts = harts, .lower = lower};
    struct spinner_arg spin[MAX_HARTS];
    pthread_t tid[MAX_HARTS + 2];
    int n = 0, rc = 0;
    char name[64], detail[128];

    if (lower)
        snprintf(name, sizeof name, "a preempted peer is taken by a hart running a lower priority");
    else
        snprintf(name, sizeof name, "yield takes a peer queued on another hart (%s)",
                 policy == SCHED_FIFO ? "FIFO" : "RR");
    atomic_store(&s.before, -1);
    if (sem_init(&s.go, 0, 0) != 0) {
        test_fail(name, "sem_init");
        return true;
    }

    /* The preemptor, a spinner on each hart but 1, and the peer. */
    if (!(rc = test_start_thread(&tid[n], SCHED_FIFO, prio + 1, preemptor, &s)))
        n++;
    for (int h = 0; !rc && h < harts; h++) {
        if (h == 1)
            continue;
        spin[h] = (struct spinner_arg){.s = &s, .hart = h};
        if (!(rc = test_start_thread(&tid[n], h == 0 ? policy : SCHED_FIFO,
                                     h == 0 && lower ? prio - 1 : prio, spinner, &spin[h])))
            n++;
    }
    if (!rc && !(rc = test_start_thread(&tid[n], SCHED_FIFO, prio, peer, &s)))
        n++;
    if (rc) {
        atomic_store(&s.stop, 1);
        (void) sem_post(&s.go);
    }
    for (int i = 0; i < n; i++)
        (void) pthread_join(tid[i], NULL);
    (void) sem_destroy(&s.go);
    if (rc) {
        test_fail(name, "a thread could not be started");
        return true;
    }
    if (!atomic_load(&s.held)) {
        test_fail(name, "the preemptor did not run");
        return true;
    }
    if (atomic_load(&s.before) != 1) {
        snprintf(detail, sizeof detail, "the peer ran on hart %d, not 1, before the hold",
                 atomic_load(&s.before));
        if (last)
            test_fail(name, detail);
        else
            printf("  INFO  %s: retried, %s\n", name, detail);
        return last;
    }
    snprintf(detail, sizeof detail, "the peer waited %llu ms to run again (%lu yields)",
             (unsigned long long) (s.gap / 1000000), atomic_load(&s.yields));
    check(s.gap < (uint64_t) GAP_LIMIT_MS * 1000000, name, detail);
    return true;
}

void test_yield_steal(void)
{
    long harts = sysconf(_SC_NPROCESSORS_ONLN);
    struct sched_param sp, mine;
    int policy, prio;

    if (harts < 2 || harts > MAX_HARTS) {
        test_skip("yield_steal", "needs two to 32 harts");
        return;
    }
    if (pthread_getschedparam(pthread_self(), &policy, &mine) != 0) {
        test_fail("yield_steal", "cannot read this thread's priority");
        return;
    }

    /* The case's threads run above this one, and this one above them while it
     * starts them, so that none of them holds it off its hart meanwhile.
     */
    prio = mine.sched_priority + 1;
    if (prio + 2 > sched_get_priority_max(SCHED_FIFO)) {
        test_skip("yield_steal", "no priorities above this thread's");
        return;
    }
    sp.sched_priority = prio + 2;
    if (pthread_setschedparam(pthread_self(), SCHED_FIFO, &sp) != 0) {
        test_fail("yield_steal", "cannot raise this thread's priority");
        return;
    }
    for (int i = 0; !yield_steal_case(SCHED_FIFO, (int) harts, prio, false, i == 2); i++)
        ;
    for (int i = 0; !yield_steal_case(SCHED_RR, (int) harts, prio, false, i == 2); i++)
        ;
    for (int i = 0; !yield_steal_case(SCHED_FIFO, (int) harts, prio, true, i == 2); i++)
        ;
    (void) pthread_setschedparam(pthread_self(), policy, &mine);
}
