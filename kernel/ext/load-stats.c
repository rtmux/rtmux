/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * Per-load TLB and fence.i accounting: the tlb.load_* keys of /sys/kstats.
 *
 * While roottask loads a program, the remote TLB shootdowns and fence.i
 * broadcasts sent for its address space count toward that load, and the load's
 * settle (mm_load_settle, at its first thread's start) folds them into the
 * totals and the per-load maxima. A broadcast decides it belongs to the load
 * before it is sent and is counted after it returns, so a settle can run in
 * between. Every in-load broadcast and the settle itself are therefore
 * participants of the load (adp->load_inflight, under as_slock): the settle
 * ends the load, so no later broadcast joins it, and whichever participant
 * leaves last folds the counts, which are then complete. Nobody waits for
 * anyone.
 *
 * Built into the kernel and, with LOAD_STATS_HOST_TEST, into the host test
 * tests/host/test-load-stats.c, which supplies the kernel interfaces used here.
 */

#ifndef LOAD_STATS_HOST_TEST
#include <core/globals.h>
#include "as.h"
#include <stdatomic.h>
#include <private/kstats.h>
#include <load-stats.h>
#endif

/* Loads finished (a loaded process started), the TLB windows, remote shootdowns
 * and fence.i broadcasts of their address spaces while loading, and the most
 * shootdowns and fence.i broadcasts one load took.
 */
static _Atomic uint64_t load_starts;
static _Atomic uint64_t load_windows;
static _Atomic uint64_t load_shootdowns;
static _Atomic uint64_t load_icache;
static _Atomic unsigned load_shootdowns_max;
static _Atomic unsigned load_icache_max;
static _Atomic uint64_t load_over_half;

/* Raise *maxp to v if v is larger. */
static void load_max_raise(_Atomic unsigned *maxp, unsigned v)
{
    unsigned max = atomic_load_explicit(maxp, memory_order_relaxed);

    while (v > max &&
           !atomic_compare_exchange_weak_explicit(
               maxp, &max, v, memory_order_relaxed, memory_order_relaxed)) {
    }
}

bool load_join_locked(address_t *adp)
{
    if (!adp || !adp->load_prp)
        return false;
    adp->load_inflight++;
    return true;
}

bool load_join(address_t *adp)
{
    bool joined;

    if (!adp)
        return false;
    kspinlock_lock(&as_slock);
    joined = load_join_locked(adp);
    kspinlock_unlock(&as_slock);
    return joined;
}

void load_leave(address_t *adp, unsigned shootdowns, unsigned icache)
{
    unsigned windows = 0;
    bool fold;

    kspinlock_lock(&as_slock);
    adp->load_shootdowns += shootdowns;
    adp->load_icache_syncs += icache;
    fold = --adp->load_inflight == 0 && adp->load_settling;
    if (fold) {
        adp->load_settling = 0;
        windows = adp->load_windows;
        shootdowns = adp->load_shootdowns;
        icache = adp->load_icache_syncs;
    }
    kspinlock_unlock(&as_slock);
    if (!fold)
        return;

    atomic_fetch_add_explicit(&load_starts, 1, memory_order_relaxed);
    atomic_fetch_add_explicit(&load_windows, windows, memory_order_relaxed);
    atomic_fetch_add_explicit(&load_shootdowns, shootdowns,
                              memory_order_relaxed);
    atomic_fetch_add_explicit(&load_icache, icache, memory_order_relaxed);
    if (2 * (uint64_t) shootdowns > windows)
        atomic_fetch_add_explicit(&load_over_half, 1, memory_order_relaxed);
    load_max_raise(&load_shootdowns_max, shootdowns);
    load_max_raise(&load_icache_max, icache);
}

bool load_settle_begin(address_t *adp, bool *owed, bool *icache_owed)
{
    kspinlock_lock(&as_slock);
    if (!adp->load_prp) {
        kspinlock_unlock(&as_slock);
        return false;
    }
    adp->load_prp = NULL;
    *owed = adp->load_owed;
    adp->load_owed = 0;
    *icache_owed = adp->load_icache_owed;
    adp->load_icache_owed = 0;
    adp->load_settling = 1;
    adp->load_inflight++;
    kspinlock_unlock(&as_slock);
    return true;
}

#ifndef LOAD_STATS_HOST_TEST
void mm_load_stats(struct kstat_tlb *out)
{
    extern _Atomic uint64_t tlb_remote_shootdowns;    /* arch/riscv/cpu-pte.c */
    extern _Atomic uint64_t tlb_remote_extra_targets; /* arch/riscv/cpu-pte.c */
    extern _Atomic uint64_t icache_remote_syncs; /* arch/riscv/cpu-misc.c */

    out->remote_shootdowns =
        atomic_load_explicit(&tlb_remote_shootdowns, memory_order_relaxed);
    out->load_starts = atomic_load_explicit(&load_starts, memory_order_relaxed);
    out->load_windows =
        atomic_load_explicit(&load_windows, memory_order_relaxed);
    out->load_shootdowns =
        atomic_load_explicit(&load_shootdowns, memory_order_relaxed);
    out->load_over_half =
        atomic_load_explicit(&load_over_half, memory_order_relaxed);
    out->icache_remote_syncs =
        atomic_load_explicit(&icache_remote_syncs, memory_order_relaxed);
    out->load_shootdowns_max =
        atomic_load_explicit(&load_shootdowns_max, memory_order_relaxed);
    out->load_icache = atomic_load_explicit(&load_icache, memory_order_relaxed);
    out->load_icache_max =
        atomic_load_explicit(&load_icache_max, memory_order_relaxed);
    out->remote_extra_targets =
        atomic_load_explicit(&tlb_remote_extra_targets, memory_order_relaxed);
}
#endif
