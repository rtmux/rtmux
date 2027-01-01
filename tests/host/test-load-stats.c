/* SPDX-License-Identifier: Apache-2.0 */
/*
 * Per-load TLB and fence.i accounting (kernel/ext/load-stats.c) over stubbed
 * kernel types. A broadcast decides it belongs to a load before it is sent and
 * is counted after; a settle that runs in between must still see it, in the
 * totals and in the per-load maxima. First the interleaving is forced: the old
 * order (read load_prp, broadcast, add) loses the broadcast and the protocol
 * does not. Then 10 000 rounds race several broadcasters against a settle.
 */
#define _POSIX_C_SOURCE 200809L
#include <assert.h>
#include <pthread.h>
#include <sched.h>
#include <semaphore.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define LOAD_STATS_HOST_TEST

typedef struct {
    pthread_mutex_t m;
} kspinlock_t;

static void kspinlock_lock(kspinlock_t *l)
{
    pthread_mutex_lock(&l->m);
}

static void kspinlock_unlock(kspinlock_t *l)
{
    pthread_mutex_unlock(&l->m);
}

static kspinlock_t as_slock = {PTHREAD_MUTEX_INITIALIZER};

/* The load fields of struct mm_as (servers/roottask/include/as.h). */
typedef struct mm_as {
    void *load_prp;
    unsigned load_owed;
    unsigned load_icache_owed;
    unsigned load_windows;
    unsigned load_shootdowns;
    unsigned load_full_flushes;
    unsigned load_icache_syncs;
    unsigned load_inflight;
    unsigned load_settling;
} address_t;

bool load_join_locked(address_t *adp);
bool load_join(address_t *adp);
void load_leave(address_t *adp, unsigned targeted, unsigned full, unsigned icache);
bool load_settle_begin(address_t *adp, bool *owed, bool *icache_owed);

#include "../../kernel/ext/load-stats.c"

#define ROUNDS 10000
#define BROADCASTERS 3

static int proc_tag;
static address_t as;

static void reset(void)
{
    memset(&as, 0, sizeof as);
    as.load_prp = &proc_tag;
    as.load_owed = 1;        /* the settle sends one TLB flush of its own */
    as.load_icache_owed = 1; /* and one fence.i */
    atomic_store(&load_starts, 0);
    atomic_store(&load_windows, 0);
    atomic_store(&load_shootdowns, 0);
    atomic_store(&load_icache, 0);
    atomic_store(&load_full_flushes_max, 0);
    atomic_store(&load_icache_max, 0);
    atomic_store(&load_over_half, 0);
}

/* The settle: end the load and pay the owed fence.i, which "is sent". */
static void settle(void)
{
    bool owed, icache_owed;

    if (load_settle_begin(&as, &owed, &icache_owed))
        load_leave(&as, 0, owed ? 1 : 0, icache_owed ? 1 : 0);
}

/* Forced interleaving: a settle between a broadcast's start and count. */

static sem_t started, settled;

/* The old kext_icache_sync_all order, with the old settle's fold. */
static unsigned old_syncs, old_total, old_max;

static void *old_broadcast(void *arg)
{
    bool loading;

    (void) arg;
    kspinlock_lock(&as_slock);
    loading = as.load_prp != NULL;
    kspinlock_unlock(&as_slock);
    sem_post(&started);
    sem_wait(&settled); /* the broadcast is in flight */
    if (loading)
        __atomic_fetch_add(&old_syncs, 1, __ATOMIC_RELAXED);
    return NULL;
}

static void old_settle(void)
{
    unsigned icache;

    kspinlock_lock(&as_slock);
    as.load_prp = NULL;
    kspinlock_unlock(&as_slock);
    icache = __atomic_load_n(&old_syncs, __ATOMIC_RELAXED) + 1; /* + owed */
    old_total += icache;
    if (icache > old_max)
        old_max = icache;
}

static void *new_broadcast(void *arg)
{
    bool joined = load_join(&as);

    (void) arg;
    sem_post(&started);
    sem_wait(&settled);
    if (joined)
        load_leave(&as, 0, 0, 1);
    return NULL;
}

static void test_forced(void)
{
    pthread_t t;

    sem_init(&started, 0, 0);
    sem_init(&settled, 0, 0);

    reset();
    old_syncs = old_total = old_max = 0;
    pthread_create(&t, NULL, old_broadcast, NULL);
    sem_wait(&started);
    old_settle();
    sem_post(&settled);
    pthread_join(t, NULL);
    /* Two fence.i belonged to the load; the old order folded one. */
    assert(old_total == 1 && old_max == 1);

    reset();
    pthread_create(&t, NULL, new_broadcast, NULL);
    sem_wait(&started);
    settle();
    /* The broadcast is still in flight, so the settle did not fold. */
    assert(atomic_load(&load_starts) == 0);
    sem_post(&settled);
    pthread_join(t, NULL);
    assert(atomic_load(&load_starts) == 1);
    assert(atomic_load(&load_icache) == 2);
    assert(atomic_load(&load_icache_max) == 2);
    assert(atomic_load(&load_shootdowns) == 1); /* the settle's owed flush */
    assert(as.load_inflight == 0 && as.load_settling == 0);

    /* A broadcast that starts after the settle is not the load's. */
    assert(!load_join(&as));

    sem_destroy(&started);
    sem_destroy(&settled);
    printf("load-stats: forced interleaving ok (old order folded 1 of 2)\n");
}

/* Random rounds: several broadcasters, TLB and fence.i, against a settle. */

static atomic_uint joined_icache, joined_tlb, joined_full;
static pthread_barrier_t round_start, round_end;

static void *broadcaster(void *arg)
{
    unsigned seed = (unsigned) (uintptr_t) arg;

    for (int r = 0; r < ROUNDS; r++) {
        pthread_barrier_wait(&round_start);
        seed = seed * 1103515245U + 12345U;
        if (seed & 0x100) {
            /* ksys_manipulate: join under as_slock with the window counted. */
            bool joined, full = seed & 0x200; /* of every hart, or targeted */

            kspinlock_lock(&as_slock);
            joined = load_join_locked(&as);
            if (joined)
                as.load_windows++;
            kspinlock_unlock(&as_slock);
            for (unsigned y = seed % 4; y; y--)
                sched_yield();
            if (joined) {
                atomic_fetch_add(&joined_tlb, 1);
                atomic_fetch_add(&joined_full, full);
                load_leave(&as, !full, full, 0);
            }
        } else {
            bool joined = load_join(&as);

            for (unsigned y = seed % 4; y; y--)
                sched_yield();
            if (joined) {
                atomic_fetch_add(&joined_icache, 1);
                load_leave(&as, 0, 0, 1);
            }
        }
        pthread_barrier_wait(&round_end);
    }
    return NULL;
}

static void test_rounds(void)
{
    pthread_t t[BROADCASTERS];
    unsigned late = 0;

    pthread_barrier_init(&round_start, NULL, BROADCASTERS + 1);
    pthread_barrier_init(&round_end, NULL, BROADCASTERS + 1);
    for (int i = 0; i < BROADCASTERS; i++)
        pthread_create(&t[i], NULL, broadcaster, (void *) (uintptr_t) (i * 7919 + 1));
    for (int r = 0; r < ROUNDS; r++) {
        reset();
        atomic_store(&joined_icache, 0);
        atomic_store(&joined_tlb, 0);
        atomic_store(&joined_full, 0);
        pthread_barrier_wait(&round_start);
        if (r & 1)
            sched_yield();
        settle();
        if (atomic_load(&load_starts) == 0)
            late++; /* a broadcast was in flight: it folds */
        pthread_barrier_wait(&round_end);

        unsigned icache = atomic_load(&joined_icache) + 1;
        unsigned windows = atomic_load(&joined_tlb);
        unsigned tlb = windows + 1; /* and the settle's owed flush */
        unsigned full = atomic_load(&joined_full) + 1;

        assert(atomic_load(&load_starts) == 1);
        assert(atomic_load(&load_icache) == icache);
        assert(atomic_load(&load_icache_max) == icache);
        assert(atomic_load(&load_shootdowns) == tlb);
        assert(atomic_load(&load_full_flushes_max) == full);
        assert(atomic_load(&load_windows) == windows);
        assert(as.load_inflight == 0 && as.load_settling == 0);
    }
    for (int i = 0; i < BROADCASTERS; i++)
        pthread_join(t[i], NULL);
    pthread_barrier_destroy(&round_start);
    pthread_barrier_destroy(&round_end);
    printf("load-stats: %d rounds ok, %u folded by a late broadcast\n", ROUNDS, late);
}

int main(void)
{
    test_forced();
    test_rounds();
    return 0;
}
