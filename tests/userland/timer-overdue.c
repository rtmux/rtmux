/* SPDX-License-Identifier: Apache-2.0 */

/*
 * A 1 ms sleep on the boot hart wakes on time beside a thread of the same
 * priority that creates and joins threads in a loop. Each create and join
 * passes through the idle path, which rearms the clock; once thread stacks are
 * cached that happens more than once per tick, and a rearm that finds the
 * sleeper's deadline already past must expire it, not push it out by a tick.
 * Run on one hart, where the spinner and the sleeper share the boot hart.
 *
 * With two harts or more, short sleeps on another hart instead wake on time
 * while the boot hart, which owns the timer, runs a thread in user mode. Each
 * sleep kicks the boot hart with an IPI to reprogram its timer; one that
 * arrives after the deadline must expire it soon, not push it out by a tick.
 */

#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include <unistd.h>

#include "test.h"

#define OVERDUE_SAMPLES 200
#define OVERDUE_MAX_NS 10000000ULL /* one sleep may take at most 10 ms */
#define OVERDUE_TOTAL_NS 2000000000ULL
#define LLU(x) ((unsigned long long) (x))

#define KICK_SAMPLES 101 /* odd, so the median is one sample */
#define KICK_FAST (KICK_SAMPLES / 4) /* the 25th percentile */
#define KICK_SLEEP_NS 1000L
#define KICK_PIN_WAIT_NS (5ULL * 1000000000ULL) /* for the spinner to start */

static atomic_int overdue_stop;
static atomic_int overdue_cycles;
static atomic_int overdue_errors;

static void *overdue_nop(void *arg)
{
    return arg;
}

static void *overdue_spinner(void *arg)
{
    pthread_t th;

    (void) arg;
    while (!atomic_load(&overdue_stop)) {
        if (pthread_create(&th, NULL, overdue_nop, NULL) != 0 ||
            pthread_join(th, NULL) != 0) {
            atomic_fetch_add(&overdue_errors, 1);
            break;
        }
        atomic_fetch_add(&overdue_cycles, 1);
    }
    return NULL;
}

static int overdue_churn(void)
{
    pthread_t sp;
    uint64_t worst = 0, total, start;
    int late = 0;

    if (pthread_create(&sp, NULL, overdue_spinner, NULL) != 0) {
        fprintf(stderr, "timer_overdue: spinner not started\n");
        return EXIT_FAILURE;
    }
    start = test_mono_ns();
    for (int i = 0; i < OVERDUE_SAMPLES; i++) {
        uint64_t t0 = test_mono_ns(), took;

        sleep_ms(1);
        took = test_mono_ns() - t0;
        if (took > worst)
            worst = took;
        if (took > OVERDUE_MAX_NS)
            late++;
        /* A stalled wake costs seconds each: give up before the boot times out. */
        if (test_mono_ns() - start > OVERDUE_TOTAL_NS)
            break;
    }
    total = test_mono_ns() - start;
    atomic_store(&overdue_stop, 1);
    (void) pthread_join(sp, NULL);
    printf("timer_overdue: worst=%llu us total=%llu ms late=%d cycles=%d\n", LLU(worst / 1000),
           LLU(total / 1000000), late, atomic_load(&overdue_cycles));
    if (atomic_load(&overdue_errors) || atomic_load(&overdue_cycles) == 0) {
        fprintf(stderr, "timer_overdue: the spinner did not create and join threads\n");
        return EXIT_FAILURE;
    }
    if (late || total > OVERDUE_TOTAL_NS) {
        fprintf(stderr, "timer_overdue: a 1 ms sleep was held past %llu ms\n",
                LLU(OVERDUE_MAX_NS / 1000000));
        return EXIT_FAILURE;
    }
    return EXIT_SUCCESS;
}

static atomic_int kick_stop;
static atomic_int kick_pinned;

/* Keep the boot hart in user mode, with no kernel calls. */
static void *kick_spinner(void *arg)
{
    (void) arg;
    atomic_store(&kick_pinned, test_pin_mask(1U) == 0 ? 1 : -1);
    while (!atomic_load(&kick_stop))
        ;
    return NULL;
}

static int kick_cmp(const void *a, const void *b)
{
    uint64_t x = *(const uint64_t *) a, y = *(const uint64_t *) b;

    return (x > y) - (x < y);
}

/* Sort the lateness of KICK_SAMPLES sleeps of KICK_SLEEP_NS into late[]; -1 if a
 * sleep failed.
 */
static int kick_sample(uint64_t late[KICK_SAMPLES])
{
    struct timespec ts = {0, KICK_SLEEP_NS};

    for (int i = 0; i < KICK_SAMPLES; i++) {
        uint64_t t0 = test_mono_ns(), took;

        if (nanosleep(&ts, NULL) != 0)
            return -1;
        took = test_mono_ns() - t0;
        late[i] = took > (uint64_t) KICK_SLEEP_NS ? took - (uint64_t) KICK_SLEEP_NS : 0;
    }
    qsort(late, KICK_SAMPLES, sizeof late[0], kick_cmp);
    return 0;
}

/* Short sleeps on hart 1, with the boot hart idle and then busy in user mode.
 * A kick that pushes an overdue deadline out a tick holds nearly every busy
 * sleep at least a tick, so the busy 25th percentile then exceeds the idle
 * median by more than half a tick. Host noise only adds lateness: a host short
 * of cores for the spinning hart can hold some busy sleeps a tick even when
 * the kick is handled, but not three in four of them.
 */
static int overdue_kick(void)
{
    static uint64_t idle_late[KICK_SAMPLES], busy_late[KICK_SAMPLES];
    struct timespec res;
    uint64_t idle, busy;
    int idle_rc, busy_rc = -1;
    pthread_t sp;

    if (clock_getres(CLOCK_MONOTONIC, &res) != 0 || res.tv_sec != 0 || res.tv_nsec <= 0 ||
        test_pin_mask(2U) != 0) {
        fprintf(stderr, "timer_overdue: no clock resolution or hart 1\n");
        return EXIT_FAILURE;
    }
    idle_rc = kick_sample(idle_late);
    if (pthread_create(&sp, NULL, kick_spinner, NULL) != 0) {
        fprintf(stderr, "timer_overdue: boot hart spinner not started\n");
        return EXIT_FAILURE;
    }
    /* Bounded, so a spinner that never runs fails the mode, not the run. */
    for (uint64_t t0 = test_mono_ns();
         !atomic_load(&kick_pinned) && test_mono_ns() - t0 < KICK_PIN_WAIT_NS;)
        sched_yield();
    if (atomic_load(&kick_pinned) > 0)
        busy_rc = kick_sample(busy_late);
    atomic_store(&kick_stop, 1);
    if (atomic_load(&kick_pinned) != 0)
        (void) pthread_join(sp, NULL);
    else
        (void) pthread_detach(sp); /* it never ran; it stops when it does */
    if (atomic_load(&kick_pinned) <= 0 || idle_rc != 0 || busy_rc != 0) {
        fprintf(stderr, "timer_overdue: no spinner on the boot hart, or a sleep failed\n");
        return EXIT_FAILURE;
    }
    idle = idle_late[KICK_SAMPLES / 2];
    busy = busy_late[KICK_FAST];
    printf("timer_overdue: kick late idle p50=%llu us busy p25=%llu p50=%llu us tick=%llu us\n",
           LLU(idle / 1000), LLU(busy / 1000), LLU(busy_late[KICK_SAMPLES / 2] / 1000),
           LLU((uint64_t) res.tv_nsec / 1000));
    if (busy > idle + (uint64_t) res.tv_nsec / 2) {
        fprintf(stderr, "timer_overdue: sleeps beside a busy boot hart were held a tick\n");
        return EXIT_FAILURE;
    }
    return EXIT_SUCCESS;
}

int timer_overdue(void)
{
    return sysconf(_SC_NPROCESSORS_ONLN) >= 2 ? overdue_kick() : overdue_churn();
}
