/* SPDX-License-Identifier: Apache-2.0 */

/*
 * A 1 ms sleep on the boot hart wakes on time beside a thread of the same
 * priority that creates and joins threads in a loop. Each create and join
 * passes through the idle path, which rearms the clock; once thread stacks are
 * cached that happens more than once per tick, and a rearm that finds the
 * sleeper's deadline already past must expire it, not push it out by a tick.
 * Run on one hart, where the spinner and the sleeper share the boot hart.
 */

#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

#include "test.h"

#define OVERDUE_SAMPLES 200
#define OVERDUE_MAX_NS 10000000ULL /* one sleep may take at most 10 ms */
#define OVERDUE_TOTAL_NS 2000000000ULL
#define LLU(x) ((unsigned long long) (x))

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

int timer_overdue(void)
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
