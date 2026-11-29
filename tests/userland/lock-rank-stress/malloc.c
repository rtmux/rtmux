/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * malloc.c - the allocator's backing store under several threads: how often it
 * asks for memory, and that it asks with its lock released.
 *
 * The program replaces libc's weak __crt_morecore and __crt_lesscore (libc.so
 * calls them through its GOT, so the definitions here win). Each call, which
 * the default backing makes as an mmap or munmap request to the memory server
 * and so may block, first checks that the allocator lock is free: a helper
 * thread frees and reallocates a block, which takes that lock, and the hook
 * waits for it with a deadline. If the calling thread held the lock across the
 * call, the helper cannot finish and the hook records the failure.
 *
 * The workload is MALLOC_THREADS threads each holding MALLOC_PER_THREAD small
 * blocks of 16 to 2048 bytes and then freeing them, and MALLOC_LARGE mapped
 * blocks. Small blocks are cut from chunks, so the backing requests they cause
 * must stay at or below allocations / MALLOC_K (see docs/rt-budgets.md); each
 * mapped block is one request to map and one to unmap.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <sys/mallocstats.h>
#include <sys/mman.h>
#include <sys/rtmux-core.h>

#define MALLOC_THREADS 4
#define MALLOC_PER_THREAD 2048
#define MALLOC_ALLOCS (MALLOC_THREADS * MALLOC_PER_THREAD)
#define MALLOC_LARGE 8
#define MALLOC_LARGE_SIZE (256 * 1024)
#define MALLOC_K 192 /* allocations per backing request, at least */
#define PROBE_SIZE 48
#define PROBE_DEADLINE_NS 2000000000ULL

static atomic_bool probing;    /* hooks check the lock only in the workload */
static atomic_bool probe_busy; /* a check in flight; stays set on timeout */
static atomic_bool helper_stop;
static atomic_uint probe_req, probe_ack;
static atomic_uint probes, held;
static atomic_ulong hook_more, hook_less;
static atomic_int ready, go, bad;
static pthread_t helper_tid;
static void *spare;

/* Answers a check once a free has taken and released the allocator lock; a
 * free of a small block never asks for backing, so nothing else can hold it
 * up. The malloc that replaces the block comes after the answer, and when it
 * refills, the hook skips the check on this thread.
 */
static void *helper(void *unused)
{
    unsigned seen = 0;

    (void) unused;
    for (;;) {
        unsigned req;

        while ((req = atomic_load(&probe_req)) == seen) {
            if (atomic_load(&helper_stop))
                return NULL;
            (void) __sched_yield();
        }
        seen = req;
        free(spare);
        atomic_store(&probe_ack, req);
        if (!(spare = malloc(PROBE_SIZE)))
            atomic_store(&bad, 1);
    }
}

static uint64_t now_ns(void)
{
    struct timespec ts;

    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t) ts.tv_sec * 1000000000ULL + (uint64_t) ts.tv_nsec;
}

/* Fail if the calling thread holds the allocator lock. A call that finds
 * another check in flight waits for it rather than skip its own: if the caller
 * holds the lock, that check is the one that times out.
 */
static void check_lock_free(void)
{
    unsigned req;
    uint64_t start;

    if (!atomic_load(&probing) || pthread_equal(pthread_self(), helper_tid))
        return;
    while (atomic_exchange(&probe_busy, 1)) {
        if (atomic_load(&held))
            return;
        (void) __sched_yield();
    }
    req = atomic_fetch_add(&probe_req, 1) + 1;
    start = now_ns();
    while (atomic_load(&probe_ack) != req) {
        if (now_ns() - start > PROBE_DEADLINE_NS) {
            atomic_fetch_add(&held, 1);
            return; /* the helper is stuck: no more checks */
        }
        (void) __sched_yield();
    }
    atomic_fetch_add(&probes, 1);
    atomic_store(&probe_busy, 0);
}

void *__crt_morecore(size_t n)
{
    void *p;

    atomic_fetch_add(&hook_more, 1);
    check_lock_free();
    p = mmap(NULL, n, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    return p == MAP_FAILED ? NULL : p;
}

void __crt_lesscore(void *p, size_t n)
{
    atomic_fetch_add(&hook_less, 1);
    check_lock_free();
    (void) munmap(p, n);
}


static void *blocks[MALLOC_THREADS][MALLOC_PER_THREAD];

static void *worker(void *arg)
{
    void **v = blocks[(uintptr_t) arg];

    atomic_fetch_add(&ready, 1);
    while (!atomic_load(&go))
        (void) __sched_yield();
    for (int i = 0; i < MALLOC_PER_THREAD; i++) {
        size_t sz = (size_t) 16 << (i % 8);

        if (!(v[i] = malloc(sz))) {
            atomic_store(&bad, 1);
            break;
        }
        memset(v[i], 0xa5, sz);
        if ((i & 63) == 0)
            (void) __sched_yield();
    }
    for (int i = 0; i < MALLOC_PER_THREAD; i++)
        free(v[i]);
    return NULL;
}

int malloc_stress(void)
{
    pthread_t tids[MALLOC_THREADS];
    unsigned long long m0, m1, m2;
    unsigned long more0, more1, less0, large_more, large_less;
    void *big[MALLOC_LARGE];
    int created = 0, ok;

    spare = malloc(PROBE_SIZE);
    if (!spare || pthread_create(&helper_tid, NULL, helper, NULL)) {
        fprintf(stderr, "lock-rank-stress: malloc probe setup failed\n");
        return 1;
    }
    while (created < MALLOC_THREADS &&
           !pthread_create(&tids[created], NULL, worker,
                           (void *) (uintptr_t) created))
        created++;
    /* A thread's start-up may map memory: let it finish before the count. */
    while (atomic_load(&ready) < created)
        (void) __sched_yield();

    m0 = __rtmux_mallocstats_morecore();
    more0 = atomic_load(&hook_more);
    atomic_store(&probing, 1);
    atomic_store(&go, 1);
    for (int i = 0; i < created; i++)
        pthread_join(tids[i], NULL);
    m1 = __rtmux_mallocstats_morecore();

    more1 = atomic_load(&hook_more);
    less0 = atomic_load(&hook_less);
    for (int i = 0; i < MALLOC_LARGE; i++)
        big[i] = malloc(MALLOC_LARGE_SIZE);
    for (int i = 0; i < MALLOC_LARGE; i++)
        free(big[i]);
    atomic_store(&probing, 0);
    m2 = __rtmux_mallocstats_morecore();
    large_more = atomic_load(&hook_more) - more1;
    large_less = atomic_load(&hook_less) - less0;

    atomic_store(&helper_stop, 1);
    if (!atomic_load(&held))
        pthread_join(helper_tid, NULL);

    ok = created == MALLOC_THREADS && !atomic_load(&bad) && m1 - m0 > 0 &&
         m1 - m0 <= MALLOC_ALLOCS / MALLOC_K &&
         m2 - m0 == atomic_load(&hook_more) - more0 &&
         large_more == MALLOC_LARGE && large_less == MALLOC_LARGE &&
         atomic_load(&probes) > 0 && !atomic_load(&held);
    printf(
        "lock-rank-stress: malloc threads=%d allocs=%d morecore=%llu bound=%d "
        "large=%lu/%lu probes=%u held=%u %s\n",
        created, MALLOC_ALLOCS, m1 - m0, MALLOC_ALLOCS / MALLOC_K, large_more,
        large_less, atomic_load(&probes), atomic_load(&held),
        ok ? "ok" : "FAIL");
    return !ok;
}
