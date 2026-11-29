/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * PTE-manipulation state machine + the PRIV entry that drives it.
 *
 * Roottask calls __KSYS_PRIV_MANIPULATE; the dispatcher hands the kcall_args
 * blob to do_manipulation, which steps through SPLIT_START / SPLIT_END /
 * MANIPULATE / MERGE invoking the cpu_pte_* helpers in arch/riscv/cpu-pte.c
 * directly. No cross-binary callbacks remain.
 */

#include <core/globals.h>
#include "as.h"
#include <stdatomic.h>
#include <private/kstats.h>
#include <sv39-lookup.h> /* SV39_CHANGED_* */

unsigned cpu_tlb_flush_as(const process_t *prp); /* arch/riscv/cpu-pte.c */

#define MSTATE_SPLIT_START 0
#define MSTATE_SPLIT_END 1
#define MSTATE_MANIPULATE 2
#define MSTATE_MERGE 3

struct pte_manip {
    struct mm_pte_manipulate data;
    unsigned state;
    uintptr_t mapped;
};


/* Drive the PTE-manipulation state machine over one address space.
 *
 * On systems with variable page sizes (and MM_FLAG_VPS set) it walks the
 * SPLIT_START / SPLIT_END / MANIPULATE / MERGE states, splitting large pages at
 * the edges of the range, applying the operation, then re-merging as allowed by
 * the op flags. Otherwise it just calls cpu_pte_manipulate once. The reached
 * extent is recorded in manip->mapped. Parameters:
 *   manip : in/out manipulation state (range, op, paddr, prot, current state)
 * Return value: EOK on success, otherwise an errno from the cpu_pte_* helpers.
 */
static int do_manipulation(struct pte_manip *manip)
{
    int r;

    if (CPU_SYSTEM_HAVE_MULTIPLE_PAGESIZES != VPS_NONE) {
        if (mm_flags & MM_FLAG_VPS) {
            r = EOK;
            switch (manip->state) {
            case MSTATE_SPLIT_START:
                if (!(manip->data.op & PTE_OP_PREALLOC)) {
                    r = cpu_pte_split(manip->data.start, &manip->data);
                    if (r != EOK)
                        return r;
                    manip->data.start = manip->data.first;
                }
                manip->state = MSTATE_SPLIT_END;
                /* fall through */
            case MSTATE_SPLIT_END:
                if (!(manip->data.op & PTE_OP_PREALLOC)) {
                    r = cpu_pte_split(ADDR_PAGE(manip->data.end + 1),
                                      &manip->data);
                    if (r != EOK)
                        return r;
                    manip->data.start = manip->data.first;
                }
                manip->state = MSTATE_MANIPULATE;
                /* fall through */
            case MSTATE_MANIPULATE:
                r = cpu_pte_manipulate(&manip->data);
                manip->mapped = manip->data.start;
                if (r != EOK)
                    return r;
                manip->data.start = manip->data.first;
                manip->state = MSTATE_MERGE;
                /* fall through */
            case MSTATE_MERGE:
                if (manip->data.op &
                    (PTE_OP_MAP | PTE_OP_PROT | PTE_OP_FORCEMERGE)) {
                    r = cpu_pte_merge(&manip->data);
                } else if (manip->data.split_end > manip->data.end) {
                    manip->data.start = manip->data.end + 1;
                    r = cpu_pte_merge(&manip->data);
                    manip->data.start = manip->data.first;
                }
                break;
            default:
                crash();
                break;
            }
            return r;
        }
    }

    r = cpu_pte_manipulate(&manip->data);
    manip->mapped = manip->data.start;
    return r;
}


/* Whether a PTE change to an address space being loaded may leave the other
 * harts' flush to the start (mm_load_settle). The loader is the only thread
 * there, and a hart that is not running in the address space has no translation
 * of it (as_switch flushes the whole TLB), so flushing the harts that are
 * (cpu_tlb_flush_as) covers every translation a thread could use until the
 * start. That is not enough where a page is freed after the call: an UNMAP,
 * BAD, or a MAP over a valid entry flushes every hart now, and so does a
 * refused call, whatever it left behind. A hart switching into the address
 * space meanwhile, the loader's or a kernel copy's, is covered too (pc_as_next
 * in as_switch). Parameters:
 *   op      : the manipulation's PTE_OP_* bits
 *   changed : the SV39_CHANGED_* bits of the PTEs it wrote
 *   r       : its status
 */
static bool load_flush_deferrable(unsigned op, unsigned changed, int r)
{
    if (r != EOK || (op & (PTE_OP_UNMAP | PTE_OP_BAD)))
        return false;
    if (op & PTE_OP_MAP)
        return !(changed & SV39_CHANGED_VALID);
    return (op & PTE_OP_PROT) != 0;
}

/* Run the PTE-manipulation state machine for a PRIV call (kernel extension
 * body).
 *
 * Invokes do_manipulation on the supplied kcall_args blob and returns its
 * status. do_manipulation walks the VPS / split / manipulate / merge state
 * machine on a single address_t (data->adp), and multi-step PTE manipulation
 * must be atomic from any other CPU's view of the same as, otherwise the PTE
 * state machine can be corrupted into NULL+offset stores in cpu_pte_*. The
 * global as_slock (LOCK_CLASS_MEMPART) is the minimum sufficient guard; a
 * per-as lock would be finer. The same lock would be needed in
 * cpu_pte_manipulate / cpu_pte_split / cpu_pte_merge if they ever became
 * reachable from paths that don't go through ksys_manipulate. Parameters:
 *   data : pointer to a struct pte_manip (manipulation state blob)
 */
void ksys_manipulate(void *data)
{
    struct pte_manip *manip = data;
    address_t *adp = manip->data.adp;
    const process_t *loading = NULL;
    unsigned flush_pending;
    unsigned sent;
    bool defer = false;

    manip->data.tlb_flush_pending = 0;
    kspinlock_lock(&as_slock);
    int r = do_manipulation(manip);
    if (r != EOK && (manip->data.op & PTE_OP_MAP))
        inject_note_manip_failure(
            (unsigned) ((manip->mapped - manip->data.first) >> PGSHIFT));
    flush_pending = manip->data.tlb_flush_pending;
    if (adp && adp->load_prp && flush_pending) {
        loading = adp->load_prp;
        adp->load_windows++;
        defer = load_flush_deferrable(manip->data.op, flush_pending, r);
        if (defer) {
            adp->load_owed = 1;
            if (!(manip->data.op & PTE_OP_MAP) &&
                (manip->data.prot & PROT_EXEC))
                adp->load_icache_owed = 1;
        }
    }
    kspinlock_unlock(&as_slock);
    if (flush_pending) {
        sent = defer ? cpu_tlb_flush_as(loading) : cpu_tlb_flush_complete();
        if (sent && loading)
            __atomic_fetch_add(&adp->load_shootdowns, 1, __ATOMIC_RELAXED);
    }
    manip->data.tlb_flush_pending = defer ? TLB_FLUSH_LOAD_DEFERRED : 0;
    SETKSTATUS(get_active_thread(get_cpunum()), r);
}

/* Loads finished (a loaded process started), the TLB windows, remote shootdowns
 * and fence.i broadcasts of their address spaces while loading, and the most
 * shootdowns and fence.i broadcasts one load took: the tlb.load_* keys of
 * /sys/kstats.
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

/* kext_icache_sync_all — broadcast an I-cache fence (fence.i) to every hart on
 * roottask's behalf. Slot __KSYS_PRIV_ICACHE_SYNC.
 *
 * RISC-V does not keep the I-cache coherent with data stores, and it has no
 * user-mode fence.i for cross-hart scope. After roottask's loader writes a
 * program's text into freshly-allocated (recycled) pages, the hart that ends up
 * executing it must have fence.i'd those physical pages — otherwise it fetches
 * the previous tenant's stale instructions. Roottask runs U-mode and cannot
 * issue fence.i / SBI itself, so it routes the sync through this kernel
 * extension. Parameters:
 *   data : points to the address space whose pages were written, or to NULL;
 *          a broadcast for one still being loaded counts toward that load
 *          (tlb.load_icache)
 */
void kext_icache_sync_all(void *data)
{
    address_t *adp = *(address_t **) data;
    bool loading;

    kspinlock_lock(&as_slock);
    loading = adp && adp->load_prp;
    kspinlock_unlock(&as_slock);
    if (cpu_icache_sync_all() && loading)
        __atomic_fetch_add(&adp->load_icache_syncs, 1, __ATOMIC_RELAXED);
    SETKSTATUS(get_active_thread(get_cpunum()), EOK);
}

/* Mark a new process's address space as being loaded (kext_process_create). */
void mm_load_begin(process_t *prp)
{
    if (prp && prp->memory)
        prp->memory->load_prp = prp;
}

/* End the load of a process about to start its first thread
 * (kext_process_startup, and the exec image swap): pay the TLB flush and the
 * fence.i the load's PTE changes left owed, on every hart, and fold its window,
 * shootdown and fence.i counts into the load totals. Parameters:
 *   prp : the process; its address space is the one the loader filled
 */
void mm_load_settle(process_t *prp)
{
    address_t *adp = prp ? prp->memory : NULL;
    unsigned windows, shootdowns, icache, owed, icache_owed;

    if (!adp)
        return;
    kspinlock_lock(&as_slock);
    if (!adp->load_prp) {
        kspinlock_unlock(&as_slock);
        return;
    }
    adp->load_prp = NULL;
    owed = adp->load_owed;
    adp->load_owed = 0;
    icache_owed = adp->load_icache_owed;
    adp->load_icache_owed = 0;
    windows = adp->load_windows;
    kspinlock_unlock(&as_slock);
    shootdowns = __atomic_load_n(&adp->load_shootdowns, __ATOMIC_RELAXED);
    icache = __atomic_load_n(&adp->load_icache_syncs, __ATOMIC_RELAXED);
    if (owed && cpu_tlb_flush_complete())
        shootdowns++;
    if (icache_owed && cpu_icache_sync_all())
        icache++;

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

/* Fill the TLB counters of /sys/kstats (kext_soul_stats). */
void mm_load_stats(struct kstat_tlb *out)
{
    extern _Atomic uint64_t tlb_remote_shootdowns; /* arch/riscv/cpu-pte.c */
    extern _Atomic uint64_t icache_remote_syncs;   /* arch/riscv/cpu-misc.c */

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
}
