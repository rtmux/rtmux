/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/* pte-span - how long does a large mapping keep interrupts off?
 *
 * Roottask changes page tables through __KSYS_PRIV_MANIPULATE, which holds the
 * global as_slock with interrupts off. It hands the kernel at most one 2 MiB
 * region per call, so a 64 MiB mapping is many short holds rather than one
 * long one. A kernel built with CONFIG_INSTRUMENTATION times each hold and
 * reports them through RTMUX_TCTL_PTE_SPAN; this probe maps and locks
 * (mmap maps every page, there being no demand paging) 64 MiB of anonymous
 * memory, then unmaps it,
 * ROUNDS times, and checks that no call covered more than 2 MiB and that the
 * map phase covered the whole 64 MiB. A thread above the probe sleeps 1 ms at
 * a time meanwhile and records how late it wakes.
 *
 *   pte-span [rounds]   (default 5)
 *
 * Each phase prints one line; the verdict line carries the totals that
 * scripts/rt-trace-budget.py --pte-span-log turns into rt-budget blocks. On a
 * kernel without the counters it prints a SKIP line and exits 0.
 */

#include <errno.h>
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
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

struct waker {
    atomic_int run;
    atomic_int started;
    atomic_ullong late_max; /* ns past the deadline, the worst wake */
    atomic_uint wakes;
};

static int span_read(struct _pte_span_stats *s, int reset)
{
    memset(s, 0, sizeof(*s));
    s->reset = reset ? 1U : 0U;
    return thread_ctl(RTMUX_TCTL_PTE_SPAN, s);
}

static uint64_t ts_ns(const struct timespec *t)
{
    return (uint64_t) t->tv_sec * 1000000000ULL + (uint64_t) t->tv_nsec;
}

static void *wake_loop(void *raw)
{
    struct waker *w = raw;
    struct timespec next, now;

    clock_gettime(CLOCK_MONOTONIC, &next);
    atomic_store(&w->started, 1);
    while (atomic_load(&w->run)) {
        uint64_t due = ts_ns(&next) + WAKE_NS;

        next.tv_sec = (time_t) (due / 1000000000ULL);
        next.tv_nsec = (long) (due % 1000000000ULL);
        if (clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &next, NULL) != 0)
            continue;
        clock_gettime(CLOCK_MONOTONIC, &now);
        uint64_t late = ts_ns(&now) > due ? ts_ns(&now) - due : 0;
        unsigned long long cur = atomic_load(&w->late_max);

        while (late > cur &&
               !atomic_compare_exchange_weak(&w->late_max, &cur, late))
            ;
        atomic_fetch_add(&w->wakes, 1);
        /* A late wake must not make the next deadlines past already. */
        if (late > WAKE_NS)
            next = now;
    }
    return NULL;
}

/* Start the waker above the probe. Returns 0 or the pthread error number. */
static int start_waker(pthread_t *th, struct waker *w)
{
    struct sched_param sp = {.sched_priority = WAKE_PRIO};
    pthread_attr_t attr;
    int err = pthread_attr_init(&attr);

    if (err != 0)
        return err;
    err = pthread_attr_setinheritsched(&attr, PTHREAD_EXPLICIT_SCHED);
    if (err == 0)
        err = pthread_attr_setschedpolicy(&attr, SCHED_FIFO);
    if (err == 0)
        err = pthread_attr_setschedparam(&attr, &sp);
    if (err == 0)
        err = pthread_create(th, &attr, wake_loop, w);
    (void) pthread_attr_destroy(&attr);
    return err;
}

static void print_phase(const char *phase, int round,
                        const struct _pte_span_stats *s, uint64_t late,
                        unsigned wakes)
{
    printf("pte-span: phase=%s round=%d calls=%llu bytes=%llu map_bytes=%llu "
           "longest_len=%llu max_ns=%llu max_op=%u max_len=%llu "
           "prealloc_calls=%llu prealloc_max_ns=%llu wakes=%u "
           "wake_late_max_ns=%llu\n",
           phase, round, (unsigned long long) s->count,
           (unsigned long long) s->bytes, (unsigned long long) s->map_bytes,
           (unsigned long long) s->longest_len,
           (unsigned long long) s->max_ns, s->max_op,
           (unsigned long long) s->max_len,
           (unsigned long long) s->op_count[_PTE_SPAN_PREALLOC],
           (unsigned long long) s->op_max_ns[_PTE_SPAN_PREALLOC], wakes,
           (unsigned long long) late);
}

int main(int argc, char *argv[])
{
    struct _pte_span_stats s, map_all = {0}, unmap_all = {0};
    struct waker w = {0};
    pthread_t th;
    uint64_t late_all = 0;
    unsigned wakes_all = 0;
    int rounds = DEFAULT_ROUNDS;
    int rc = 1, err;

    if (argc > 1)
        rounds = atoi(argv[1]);
    if (rounds < 1 || rounds > MAX_ROUNDS) {
        fprintf(stderr, "usage: pte-span [rounds 1..%d]\n", MAX_ROUNDS);
        return 2;
    }
    if (span_read(&s, 1) == -1) {
        if (errno == ENOTSUP) {
            printf("pte-span: SKIP kernel built without "
                   "CONFIG_INSTRUMENTATION\n");
            return 0;
        }
        fprintf(stderr, "pte-span: thread_ctl: %s\n", strerror(errno));
        return 1;
    }

    atomic_store(&w.run, 1);
    err = start_waker(&th, &w);
    if (err != 0) {
        fprintf(stderr, "pte-span: cannot start the waker: %s\n",
                strerror(err));
        return 1;
    }
    while (!atomic_load(&w.started))
        sched_yield();

    for (int r = 0; r < rounds; r++) {
        char *m = MAP_FAILED;
        uint64_t late;
        unsigned wakes;

        /* With no demand paging the mmap maps every page; the mlock only
         * holds them. Both are in the sample.
         */
        atomic_store(&w.late_max, 0);
        atomic_store(&w.wakes, 0);
        if (span_read(&s, 1) == -1 ||
            (m = mmap(NULL, SPAN_LEN, PROT_READ | PROT_WRITE,
                      MAP_PRIVATE | MAP_ANON, -1, 0)) == MAP_FAILED ||
            mlock(m, SPAN_LEN) != 0 || span_read(&s, 1) == -1) {
            fprintf(stderr, "pte-span: mmap and mlock: %s\n", strerror(errno));
            if (m != MAP_FAILED)
                (void) munmap(m, SPAN_LEN);
            goto out;
        }
        late = atomic_load(&w.late_max);
        wakes = atomic_load(&w.wakes);
        print_phase("map", r, &s, late, wakes);
        /* A sample whose MAP calls did not cover the whole range measured
         * something else. Other processes' maps count too, so this rejects a
         * short sample rather than proving the whole range was in it.
         */
        if (s.map_bytes < SPAN_LEN) {
            fprintf(stderr, "pte-span: FAIL the map covered %llu bytes, "
                    "not the %zu mapped\n", (unsigned long long) s.map_bytes,
                    SPAN_LEN);
            (void) munmap(m, SPAN_LEN);
            goto out;
        }
        map_all.count += s.count;
        map_all.map_bytes += s.map_bytes;
        map_all.longest_len = s.longest_len > map_all.longest_len
                                  ? s.longest_len
                                  : map_all.longest_len;
        if (s.max_ns > map_all.max_ns) {
            map_all.max_ns = s.max_ns;
            map_all.max_op = s.max_op;
            map_all.max_len = s.max_len;
        }
        for (int k = 0; k < _PTE_SPAN_KINDS; k++) {
            map_all.op_count[k] += s.op_count[k];
            if (s.op_max_ns[k] > map_all.op_max_ns[k])
                map_all.op_max_ns[k] = s.op_max_ns[k];
        }
        late_all = late > late_all ? late : late_all;
        wakes_all += wakes;

        atomic_store(&w.late_max, 0);
        atomic_store(&w.wakes, 0);
        if (span_read(&s, 1) == -1 || munmap(m, SPAN_LEN) != 0 ||
            span_read(&s, 1) == -1) {
            fprintf(stderr, "pte-span: munmap: %s\n", strerror(errno));
            goto out;
        }
        late = atomic_load(&w.late_max);
        wakes = atomic_load(&w.wakes);
        print_phase("unmap", r, &s, late, wakes);
        late_all = late > late_all ? late : late_all;
        wakes_all += wakes;
        unmap_all.count += s.count;
        unmap_all.op_count[_PTE_SPAN_UNMAP] += s.op_count[_PTE_SPAN_UNMAP];
        if (s.op_max_ns[_PTE_SPAN_UNMAP] > unmap_all.op_max_ns[_PTE_SPAN_UNMAP])
            unmap_all.op_max_ns[_PTE_SPAN_UNMAP] =
                s.op_max_ns[_PTE_SPAN_UNMAP];
        unmap_all.longest_len = s.longest_len > unmap_all.longest_len
                                    ? s.longest_len
                                    : unmap_all.longest_len;
        if (s.max_ns > unmap_all.max_ns)
            unmap_all.max_ns = s.max_ns;
    }

    printf("pte-span: rounds=%d map_calls=%llu map_bytes=%llu "
           "map_max_ns=%llu unmap_calls=%llu unmap_max_ns=%llu "
           "prealloc_calls=%llu prealloc_max_ns=%llu longest_len=%llu "
           "limit_len=%llu wakes=%u wake_late_max_ns=%llu\n",
           rounds, (unsigned long long) map_all.op_count[_PTE_SPAN_MAP],
           (unsigned long long) map_all.map_bytes,
           (unsigned long long) map_all.op_max_ns[_PTE_SPAN_MAP],
           (unsigned long long) unmap_all.op_count[_PTE_SPAN_UNMAP],
           (unsigned long long) unmap_all.op_max_ns[_PTE_SPAN_UNMAP],
           (unsigned long long) map_all.op_count[_PTE_SPAN_PREALLOC],
           (unsigned long long) map_all.op_max_ns[_PTE_SPAN_PREALLOC],
           (unsigned long long) (map_all.longest_len > unmap_all.longest_len
                                     ? map_all.longest_len
                                     : unmap_all.longest_len),
           (unsigned long long) CHUNK_LEN, wakes_all,
           (unsigned long long) late_all);
    if (map_all.longest_len > CHUNK_LEN || unmap_all.longest_len > CHUNK_LEN) {
        printf("pte-span: FAIL a call covered more than 2 MiB\n");
    } else if (unmap_all.op_count[_PTE_SPAN_UNMAP] == 0 || wakes_all == 0) {
        printf("pte-span: FAIL no UNMAP call or no wake was measured\n");
    } else {
        printf("pte-span: PASS\n");
        rc = 0;
    }

out:
    atomic_store(&w.run, 0);
    (void) pthread_join(th, NULL);
    return rc;
}
