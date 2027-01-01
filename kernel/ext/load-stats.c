/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * Per-load TLB and fence.i accounting (the tlb.load_* kstats).
 *
 * Shootdowns and fence.i broadcasts for an address space being loaded count
 * toward the load, folded into the totals at its settle (mm_load_settle). A
 * broadcast joins before it is sent and is counted after, so a settle can run
 * in between: every in-load broadcast and the settle are participants
 * (adp->load_inflight, under as_slock), the settle ends the load, and the last
 * participant to leave folds the complete counts. Nobody waits.
 *
 * Also built into tests/host/test-load-stats.c (LOAD_STATS_HOST_TEST).
 */

#ifndef LOAD_STATS_HOST_TEST
#include <core/globals.h>
#include "as.h"
#include <stdatomic.h>
#include <private/kstats.h>
#include <load-stats.h>
#include <page-refresh.h>
#endif

static _Atomic uint64_t load_starts;
static _Atomic uint64_t load_windows;
static _Atomic uint64_t load_shootdowns;
static _Atomic uint64_t load_icache;
static _Atomic unsigned load_full_flushes_max;
static _Atomic unsigned load_icache_max;
static _Atomic uint64_t load_over_half;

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

void load_leave(address_t *adp,
                unsigned targeted,
                unsigned full,
                unsigned icache)
{
    unsigned windows = 0, shootdowns = 0;
    bool fold;

    kspinlock_lock(&as_slock);
    adp->load_shootdowns += targeted + full;
    adp->load_full_flushes += full;
    adp->load_icache_syncs += icache;
    fold = --adp->load_inflight == 0 && adp->load_settling;
    if (fold) {
        adp->load_settling = 0;
        windows = adp->load_windows;
        shootdowns = adp->load_shootdowns;
        full = adp->load_full_flushes;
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
    load_max_raise(&load_full_flushes_max, full);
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
    out->load_full_flushes_max =
        atomic_load_explicit(&load_full_flushes_max, memory_order_relaxed);
    out->load_icache = atomic_load_explicit(&load_icache, memory_order_relaxed);
    out->load_icache_max =
        atomic_load_explicit(&load_icache_max, memory_order_relaxed);
    out->remote_extra_targets =
        atomic_load_explicit(&tlb_remote_extra_targets, memory_order_relaxed);
    out->refresh_breaks =
        atomic_load_explicit(&page_refresh_breaks, memory_order_relaxed);
    out->refresh_xfer_marked =
        atomic_load_explicit(&page_refresh_xfer_marked, memory_order_relaxed);
    out->refresh_flush_timeouts = atomic_load_explicit(
        &page_refresh_flush_timeouts, memory_order_relaxed);
    out->refresh_drain_timeouts = atomic_load_explicit(
        &page_refresh_drain_timeouts, memory_order_relaxed);
}
#endif
