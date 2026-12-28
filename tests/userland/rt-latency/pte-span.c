/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * pte-span [rounds]: verify lock holds and FIFO timer wakes while roottask
 * builds and tears down an eagerly populated 64 MiB anonymous mapping.
 */
#include <errno.h>
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/rtmux-core.h>
#include <time.h>
#include <unistd.h>

#define SPAN_LEN ((size_t) 64 << 20)
#define CHUNK_LEN ((uint64_t) 2 << 20) /* the most one call may cover */
#define DEFAULT_ROUNDS 5
#define MAX_ROUNDS 32
#define WAKE_PRIO 40
#define WAKE_NS 1000000 /* the waker's period */

#define WAKE_BUDGET_NS 30000000ULL
#define MAX_WAKES 32768

struct wake {
    uint64_t due, now, before_tick, after_tick;
};

static struct {
    atomic_int run, started;
    atomic_ullong horizon; /* a deadline past this must be seen before exit */
    unsigned count;
    int error;
    struct wake samples[MAX_WAKES];
} waker;

static uint64_t ts_ns(const struct timespec *t)
{
    return (uint64_t) t->tv_sec * 1000000000ULL + (uint64_t) t->tv_nsec;
}

static uint64_t ticks(void)
{
    uint64_t t;
#ifdef __aarch64__
    __asm__ volatile("mrs %0, cntvct_el0" : "=r"(t)::"memory");
#else
    __asm__ volatile("rdtime %0" : "=r"(t)::"memory");
#endif
    return t;
}

static void *wake_loop(void *unused)
{
    struct timespec next, now;
    (void) unused;
    struct sched_param sp;
    int policy = __sched_get(0, 0, &sp);
    if (policy != SCHED_FIFO || sp.sched_curpriority != WAKE_PRIO)
        waker.error = EINVAL;
    else if (clock_gettime(CLOCK_MONOTONIC, &next))
        waker.error = errno;
    while (!waker.error) {
        uint64_t due = ts_ns(&next) + WAKE_NS;
        next.tv_sec = (time_t) (due / 1000000000ULL);
        next.tv_nsec = (long) (due % 1000000000ULL);
        do {
            waker.error =
                clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &next, NULL);
        } while (waker.error == EINTR);
        if (waker.error)
            break;
        uint64_t before = ticks();
        if (clock_gettime(CLOCK_MONOTONIC, &now))
            waker.error = errno;
        uint64_t after = ticks();
        if (waker.error)
            break;
        if (waker.count == MAX_WAKES) {
            waker.error = EOVERFLOW;
            break;
        }
        waker.samples[waker.count++] =
            (struct wake){due, ts_ns(&now), before, after};
        if (ts_ns(&now) > due + WAKE_NS)
            next = now;
        /* The mapping starts once the waker has completed a cycle. */
        atomic_store(&waker.started, 1);

        /* Leave only after seeing a deadline beyond the measured phases, so
         * that none which fell inside them goes unrecorded.
         */
        if (!atomic_load(&waker.run) && due > atomic_load(&waker.horizon))
            break;
    }
    atomic_store(&waker.started, 1);
    return NULL;
}

struct wake_stats {
    unsigned due, inside;
    uint64_t max_ns, inside_max_ns;
    const struct wake *worst;
};

static int observed_inside(const struct wake *w, const struct _pte_range_op *op)
{
    return op->calls && w->before_tick >= op->first_tick &&
           w->after_tick <= op->last_tick;
}

/* Charge every deadline whose overdue interval overlaps the syscall. Also
 * require a completed wake within the overall span of the kernel MAP calls,
 * from the first one's start to the last one's end. It shows the waker ran
 * during the mapping, possibly beside a call on another hart; a sleep submitted
 * past its deadline returns at once and counts too.
 */
static struct wake_stats phase_wakes(const struct _pte_range_op *op,
                                     uint64_t start,
                                     uint64_t end)
{
    struct wake_stats s = {0};
    for (unsigned i = 0; i < waker.count; i++) {
        const struct wake *w = &waker.samples[i];
        if (w->now < start || w->due > end)
            continue;
        s.due++;
        uint64_t late = w->now > w->due ? w->now - w->due : 0;
        if (!s.worst || late > s.max_ns) {
            s.worst = w;
            s.max_ns = late;
        }
        if (observed_inside(w, op)) {
            s.inside++;
            if (late > s.inside_max_ns)
                s.inside_max_ns = late;
        }
    }
    return s;
}

static uint64_t maximum(uint64_t a, uint64_t b)
{
    return a > b ? a : b;
}

struct totals {
    uint64_t map_calls, map_bytes, map_max, unmap_calls, unmap_max;
    uint64_t reserves, reserve_max, reserve_len, longest;
    unsigned wakes, inside;
    uint64_t wake_max;
};

/* Returns 0 for a round that passed, -1 for one that failed, and 1 when only
 * the waker's lateness was over its budget and may_retry is set: a descheduled
 * host can delay a wake by far more than any hold here lasts, so such a round
 * is run once more, without printing the first.
 */
static int run_round(int round,
                     pthread_attr_t *attr,
                     struct totals *t,
                     bool may_retry)
{
    /* Five untouched, aligned ranges in the default run. Use a hint so an
     * unexpected collision cannot replace part of the probe itself.
     */
    uintptr_t base =
        0x08000000UL + (unsigned) (round % DEFAULT_ROUNDS) * SPAN_LEN;
    struct _pte_range_stats map = {.arm = 1, .start = base, .length = SPAN_LEN};
    struct _pte_range_stats unmap = {0};
    struct timespec a, b, c, d;
    pthread_t th;
    char *m = MAP_FAILED;
    int ok = 0, saved_errno;

    if (thread_ctl(RTMUX_TCTL_PTE_RANGE, &map) == -1)
        return -1;
    waker.count = 0;
    atomic_store(&waker.started, 0);
    atomic_store(&waker.run, 1);
    int err = pthread_create(&th, attr, wake_loop, NULL);
    if (err != 0) {
        fprintf(stderr, "pte-span: cannot start the waker: %s\n",
                strerror(err));
        return -1;
    }
    while (!atomic_load(&waker.started))
        sched_yield();

    if (clock_gettime(CLOCK_MONOTONIC, &a))
        goto done;
    m = mmap((void *) base, SPAN_LEN, PROT_READ | PROT_WRITE,
             MAP_PRIVATE | MAP_ANON, -1, 0);
    if (clock_gettime(CLOCK_MONOTONIC, &b) || m == MAP_FAILED)
        goto done;
    if ((uintptr_t) m != base) {
        errno = EADDRINUSE;
        goto done;
    }
    map.arm = 0;
    if (thread_ctl(RTMUX_TCTL_PTE_RANGE, &map) == -1 || mlock(m, SPAN_LEN))
        goto done;
    /* Outside both timed phases: every page must be usable, or this faults. */
    for (size_t i = 0; i < SPAN_LEN; i += __PAGESIZE)
        ((volatile char *) m)[i] = 1;
    if (clock_gettime(CLOCK_MONOTONIC, &c) || munmap(m, SPAN_LEN))
        goto done;
    m = MAP_FAILED;
    if (clock_gettime(CLOCK_MONOTONIC, &d) ||
        thread_ctl(RTMUX_TCTL_PTE_RANGE, &unmap) == -1)
        goto done;
    ok = 1;
done:
    saved_errno = ok ? 0 : errno;
    atomic_store(&waker.horizon, ok ? ts_ns(&d) : 0);
    atomic_store(&waker.run, 0);
    if (pthread_join(th, NULL) != 0)
        return -1;
    if (m != MAP_FAILED)
        munmap(m, SPAN_LEN);
    if (!ok || waker.error) {
        fprintf(stderr,
                "pte-span: round=%d workload failed errno=%d waker=%d\n", round,
                saved_errno, waker.error);
        return -1;
    }
    struct wake_stats mw = phase_wakes(&map.map, ts_ns(&a), ts_ns(&b));
    struct wake_stats uw = phase_wakes(&unmap.unmap, ts_ns(&c), ts_ns(&d));
    if (may_retry && mw.max_ns > WAKE_BUDGET_NS &&
        map.map.next == base + SPAN_LEN &&
        unmap.unmap.next == base + SPAN_LEN && unmap.longest_len <= CHUNK_LEN) {
        printf("pte-retry: round=%d map_wake_max_ns=%llu\n", round,
               (unsigned long long) mw.max_ns);
        return 1;
    }
    printf(
        "pte-span: round=%d start=%llu map_next=%llu unmap_next=%llu "
        "map_calls=%llu map_max_ns=%llu unmap_calls=%llu unmap_max_ns=%llu "
        "reserve_holds=%llu reserve_max_ns=%llu reserve_max_len=%llu "
        "longest_len=%llu map_deadlines=%u map_wakes_inside=%u "
        "map_wake_max_ns=%llu unmap_deadlines=%u unmap_wake_max_ns=%llu\n",
        round, (unsigned long long) base, (unsigned long long) map.map.next,
        (unsigned long long) unmap.unmap.next,
        (unsigned long long) map.map.calls, (unsigned long long) map.map.max_ns,
        (unsigned long long) unmap.unmap.calls,
        (unsigned long long) unmap.unmap.max_ns,
        (unsigned long long) map.reserve_holds,
        (unsigned long long) map.reserve_max_ns,
        (unsigned long long) map.reserve_max_len,
        (unsigned long long) unmap.longest_len, mw.due, mw.inside,
        (unsigned long long) mw.max_ns, uw.due, (unsigned long long) uw.max_ns);
    /* Locate the observation, not the cause of a delayed wake. */
    const char *phase = "unobserved";
    if (mw.worst && map.map.calls) {
        if (mw.worst->after_tick < map.map.first_tick)
            phase = "before";
        else if (mw.worst->before_tick > map.map.last_tick)
            phase = "after";
        else if (observed_inside(mw.worst, &map.map))
            phase = "inside";
        else
            phase = "boundary";
    }
    printf("pte-wake: round=%d worst_observation=%s inside_max_ns=%llu\n",
           round, phase, (unsigned long long) mw.inside_max_ns);
    if (map.map.next != base + SPAN_LEN ||
        unmap.unmap.next != base + SPAN_LEN ||
        mw.max_ns > WAKE_BUDGET_NS || unmap.longest_len > CHUNK_LEN)
        return -1;

    t->map_calls += map.map.calls;
    t->map_bytes += map.map.next - base;
    t->unmap_calls += unmap.unmap.calls;
    t->map_max = maximum(t->map_max, map.map.max_ns);
    t->unmap_max = maximum(t->unmap_max, unmap.unmap.max_ns);
    t->reserves += map.reserve_holds;
    t->reserve_max = maximum(t->reserve_max, map.reserve_max_ns);
    t->reserve_len = maximum(t->reserve_len, map.reserve_max_len);
    t->longest = maximum(t->longest, unmap.longest_len);
    t->wakes += mw.due;
    t->inside += mw.inside;
    t->wake_max = maximum(t->wake_max, mw.max_ns);
    return 0;
}

/* The longest remote TLB shootdown wait of each hart since boot, as its two
 * parts: the as_slock hold before it and the wait for the acknowledgements.
 */
static int shootdown_report(void)
{
    struct _shootdown_span_stats sd = {.reset = 0};

    if (thread_ctl(RTMUX_TCTL_SHOOTDOWN_SPAN, &sd) == -1) {
        perror("tlb-shootdown: FAIL snapshot");
        return 1;
    }
    for (unsigned c = 0; c < sd.harts; c++)
        printf("tlb-shootdown: hart=%u calls=%llu hold_max_ns=%llu "
               "ack_max_ns=%llu\n",
               c, (unsigned long long) sd.calls[c],
               (unsigned long long) sd.hold_max_ns[c],
               (unsigned long long) sd.ack_max_ns[c]);
    return 0;
}

int main(int argc, char *argv[])
{
    int rounds = argc > 1 ? atoi(argv[1]) : DEFAULT_ROUNDS;
    struct _pte_range_stats s = {0};
    struct totals t = {0};
    struct _pte_span_stats system = {.reset = 1};
    struct sched_param sp;
    pthread_attr_t attr;
    if (rounds < 1 || rounds > MAX_ROUNDS)
        return 2;
    if (thread_ctl(RTMUX_TCTL_PTE_RANGE, &s) == -1) {
        if (errno == ENOTSUP) {
            puts("pte-span: SKIP kernel built without CONFIG_INSTRUMENTATION");
            return 0;
        }
        perror("pte-span: FAIL thread_ctl");
        return 1;
    }
    if (__sched_get(0, 0, &sp) == -1 || sp.sched_curpriority >= WAKE_PRIO) {
        puts("pte-span: FAIL workload priority");
        return 1;
    }
    sp.sched_priority = WAKE_PRIO;
    int err = pthread_attr_init(&attr);
    if (err == 0)
        err = pthread_attr_setinheritsched(&attr, PTHREAD_EXPLICIT_SCHED);
    if (err == 0)
        err = pthread_attr_setschedpolicy(&attr, SCHED_FIFO);
    if (err == 0)
        err = pthread_attr_setschedparam(&attr, &sp);
    if (err != 0) {
        fprintf(stderr, "pte-span: FAIL waker attributes: %s\n",
                strerror(err));
        return 1;
    }
    if (thread_ctl(RTMUX_TCTL_PTE_SPAN, &system) == -1) {
        perror("pte-span: FAIL system snapshot");
        return 1;
    }
    for (int r = 0; r < rounds; r++) {
        int rc = run_round(r, &attr, &t, true);

        if (rc > 0)
            rc = run_round(r, &attr, &t, false);
        if (rc) {
            printf("pte-span: FAIL round=%d\n", r);
            (void) pthread_attr_destroy(&attr);
            return 1;
        }
    }
    (void) pthread_attr_destroy(&attr);
    system.reset = 0;
    if (thread_ctl(RTMUX_TCTL_PTE_SPAN, &system) == -1) {
        perror("pte-span: FAIL system snapshot");
        return 1;
    }
    printf(
        "pte-span: system_calls=%llu longest_len=%llu max_op=%u "
        "max_len=%llu max_ns=%llu explicit_prealloc_calls=%llu "
        "explicit_prealloc_max_ns=%llu\n",
        (unsigned long long) system.count,
        (unsigned long long) system.longest_len, system.max_op,
        (unsigned long long) system.max_len, (unsigned long long) system.max_ns,
        (unsigned long long) system.op_count[_PTE_SPAN_PREALLOC],
        (unsigned long long) system.op_max_ns[_PTE_SPAN_PREALLOC]);
    if (shootdown_report())
        return 1;
    if (system.longest_len > CHUNK_LEN) {
        puts("pte-span: FAIL system-wide call exceeded 2 MiB");
        return 1;
    }
    printf(
        "pte-span: rounds=%d map_calls=%llu map_bytes=%llu map_max_ns=%llu "
        "unmap_calls=%llu unmap_max_ns=%llu reserve_holds=%llu "
        "reserve_max_ns=%llu reserve_max_len=%llu longest_len=%llu "
        "limit_len=%llu "
        "map_deadlines=%u map_wakes_inside=%u map_wake_max_ns=%llu "
        "budget_ns=%llu\n",
        rounds, (unsigned long long) t.map_calls,
        (unsigned long long) t.map_bytes, (unsigned long long) t.map_max,
        (unsigned long long) t.unmap_calls, (unsigned long long) t.unmap_max,
        (unsigned long long) t.reserves, (unsigned long long) t.reserve_max,
        (unsigned long long) t.reserve_len, (unsigned long long) t.longest,
        (unsigned long long) CHUNK_LEN, t.wakes, t.inside,
        (unsigned long long) t.wake_max, WAKE_BUDGET_NS);
    if (!t.reserves || !t.reserve_len) {
        puts("pte-span: FAIL no timed table reserve hold");
        return 1;
    }
    /* A mapping can be over inside one period of the waker, so a round may see
     * no wake inside it; at least one wake must have fallen inside a mapping.
     */
    if (!t.inside) {
        puts("pte-span: FAIL no wake fell inside a mapping");
        return 1;
    }
    puts("pte-span: PASS");
    return 0;
}
