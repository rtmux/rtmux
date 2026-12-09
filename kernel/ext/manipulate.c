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
#include <load-stats.h>
#include <sv39-lookup.h> /* SV39_CHANGED_* */

/* arch/riscv/cpu-pte.c */
unsigned cpu_tlb_flush_as(const process_t *prp);
unsigned cpu_tlb_flush_adp(const void *adp);
bool cpu_pte_reserve_fill(struct pte_reserve *rs, unsigned want);
void cpu_pte_reserve_drain(struct pte_reserve *rs);
void cpu_pte_reserve_use(struct pte_reserve *rs);
unsigned cpu_pte_tables_needed(const struct mm_pte_manipulate *data);

/* How long each call held as_slock, under CONFIG_INSTRUMENTATION: read and
 * reset through RTMUX_TCTL_PTE_SPAN. The counters are global to every address
 * space and updated atomically; the snapshot takes as_slock so that one call's
 * count, bytes and time land together.
 */
#if defined(CONFIG_INSTRUMENTATION)
static uint64_t span_count, span_bytes, span_map_bytes, span_longest;
static uint64_t span_max, span_max_len;
static uint64_t span_op_count[_PTE_SPAN_KINDS], span_op_max[_PTE_SPAN_KINDS];
static unsigned span_max_op;

static void span_raise(uint64_t *max, uint64_t v)
{
    uint64_t cur = __atomic_load_n(max, __ATOMIC_RELAXED);

    while (v > cur && !__atomic_compare_exchange_n(
                          max, &cur, v, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED))
        ;
}

static inline uint64_t pte_span_begin(void)
{
    return cpu_clock_ticks();
}

static unsigned span_kind(unsigned op)
{
    return (op & PTE_OP_MAP)        ? _PTE_SPAN_MAP
           : (op & PTE_OP_UNMAP)    ? _PTE_SPAN_UNMAP
           : (op & PTE_OP_PREALLOC) ? _PTE_SPAN_PREALLOC
           : (op & PTE_OP_CLEAN)    ? _PTE_SPAN_CLEAN
           : (op & PTE_OP_PEEK)     ? _PTE_SPAN_PEEK
                                    : _PTE_SPAN_OTHER;
}

/* One hold of as_slock by a call of op over len bytes: the maxima only. */
static void pte_span_hold(uint64_t t0, unsigned op, uint64_t len)
{
    uint64_t ticks = cpu_clock_ticks() - t0;

    span_raise(&span_op_max[span_kind(op)], ticks);
    if (ticks > __atomic_load_n(&span_max, __ATOMIC_RELAXED)) {
        span_raise(&span_max, ticks);
        __atomic_store_n(&span_max_op, op, __ATOMIC_RELAXED);
        __atomic_store_n(&span_max_len, len, __ATOMIC_RELAXED);
    }
}

/* The last hold of a call, which counts the call. */
static void pte_span_note(uint64_t t0,
                          unsigned op,
                          uintptr_t start,
                          uintptr_t end)
{
    uint64_t len = end >= start ? end - start + 1 : 0;

    pte_span_hold(t0, op, len);
    __atomic_fetch_add(&span_op_count[span_kind(op)], 1, __ATOMIC_RELAXED);
    if (op & PTE_OP_MAP)
        __atomic_fetch_add(&span_map_bytes, len, __ATOMIC_RELAXED);
    span_raise(&span_longest, len);
    __atomic_fetch_add(&span_bytes, len, __ATOMIC_RELAXED);
    __atomic_fetch_add(&span_count, 1, __ATOMIC_RELEASE);
}

/* Called under as_slock, after the hold's end sample: the system-wide hold
 * maxima omit this bookkeeping. began is when the call started, before its
 * first hold; t0 is the start of this hold. Only complete, successful, in-order
 * calls advance coverage. A gap, overlap or partial call invalidates the
 * frontier. No page walk or allocation here. The end time is read after the
 * bookkeeping, so a recorded hold omits only its own maximum update and the
 * unlock.
 */
static void pte_range_note(address_t *adp,
                           uintptr_t start,
                           uintptr_t end,
                           unsigned op,
                           uint64_t began,
                           uint64_t t0,
                           bool reserve,
                           bool complete)
{
    if (!adp || end < start)
        return;
    struct _pte_range_stats *s = &adp->pte_range;
    if (!s->length || end < s->start || start >= s->start + s->length)
        return;

    /* Began at or before the arm tick (the clock is coarse): leave it out, so
     * the frontier stops at the gap and a later in-order call cannot revive it.
     */
    if (began <= s->arm_tick) {
        if (op & PTE_OP_MAP)
            s->map.next = 0;
        else if (op & PTE_OP_UNMAP)
            s->unmap.next = 0;
        return;
    }

    uint64_t len = end - start + 1;
    if (len > s->longest_len)
        s->longest_len = len;
    if (!(op & (PTE_OP_MAP | PTE_OP_UNMAP)))
        return;
    struct _pte_range_op *sample = op & PTE_OP_MAP ? &s->map : &s->unmap;
    if (start < s->start || end >= s->start + s->length) {
        sample->next = 0;
        return;
    }
    if (reserve) {
        if (!(op & PTE_OP_MAP))
            return;
        s->reserve_holds++;
        if (len > s->reserve_max_len)
            s->reserve_max_len = len;
        uint64_t ticks = cpu_clock_ticks() - t0;
        if (ticks > s->reserve_max_ns)
            s->reserve_max_ns = ticks;
        return;
    }
    if (!complete) {
        sample->next = 0;
        return;
    }
    if (sample->calls++ == 0)
        sample->first_tick = t0;
    if (start == sample->next)
        sample->next = end + 1;
    else
        sample->next = 0; /* sticky gap, overlap or failure */
    sample->last_tick = cpu_clock_ticks();
    if (sample->last_tick - t0 > sample->max_ns)
        sample->max_ns = sample->last_tick - t0;
}

int pte_range_snapshot(process_t *prp, struct _pte_range_stats *out)
{
    if (out->arm && (!out->start || out->start > UINTPTR_MAX || !out->length ||
                     out->length > UINTPTR_MAX - out->start))
        return EINVAL;
    kspinlock_lock(&as_slock);
    address_t *adp = prp->memory;
    if (!adp) {
        kspinlock_unlock(&as_slock);
        return EINVAL;
    }
    if (out->arm) {
        adp->pte_range = (struct _pte_range_stats) {
            .start = out->start,
            .length = out->length,
            .arm_tick = cpu_clock_ticks(),
            .map.next = out->start,
            .unmap.next = out->start,
        };
    }
    *out = adp->pte_range;
    kspinlock_unlock(&as_slock);
    uint64_t cps = qtimeptr->cycles_per_sec;
    if (!cps)
        return EINVAL;
    out->map.max_ns = cycles_to_ns(out->map.max_ns, cps);
    out->unmap.max_ns = cycles_to_ns(out->unmap.max_ns, cps);
    out->reserve_max_ns = cycles_to_ns(out->reserve_max_ns, cps);
    return EOK;
}

static uint64_t span_take(uint64_t *v, int reset)
{
    return reset ? __atomic_exchange_n(v, 0, __ATOMIC_ACQ_REL)
                 : __atomic_load_n(v, __ATOMIC_ACQUIRE);
}

int pte_span_snapshot(struct _pte_span_stats *out, int reset)
{
    uint64_t cps = qtimeptr->cycles_per_sec ? qtimeptr->cycles_per_sec : 1;

    /* Every hold is recorded under as_slock, so taking it makes the sample one
     * set: a call's count, bytes and time land in the same one.
     */
    kspinlock_lock(&as_slock);
    out->count = span_take(&span_count, reset);
    out->bytes = span_take(&span_bytes, reset);
    out->map_bytes = span_take(&span_map_bytes, reset);
    out->longest_len = span_take(&span_longest, reset);
    out->max_ns = cycles_to_ns(span_take(&span_max, reset), cps);
    out->max_len = span_take(&span_max_len, reset);
    out->max_op = reset ? __atomic_exchange_n(&span_max_op, 0, __ATOMIC_RELAXED)
                        : __atomic_load_n(&span_max_op, __ATOMIC_RELAXED);
    for (unsigned k = 0; k < _PTE_SPAN_KINDS; k++) {
        out->op_count[k] = span_take(&span_op_count[k], reset);
        out->op_max_ns[k] =
            cycles_to_ns(span_take(&span_op_max[k], reset), cps);
    }
    kspinlock_unlock(&as_slock);
    return EOK;
}
#else
#define pte_range_note(adp, start, end, op, began, t0, reserve, complete) \
    ((void) (began))

int pte_range_snapshot(process_t *prp, struct _pte_range_stats *out)
{
    (void) prp;
    (void) out;
    return ENOTSUP;
}

static inline uint64_t pte_span_begin(void)
{
    return 0;
}

static inline void pte_span_hold(uint64_t t0, unsigned op, uint64_t len)
{
    (void) t0;
    (void) op;
    (void) len;
}

static inline void pte_span_note(uint64_t t0,
                                 unsigned op,
                                 uintptr_t start,
                                 uintptr_t end)
{
    (void) t0;
    (void) op;
    (void) start;
    (void) end;
}

int pte_span_snapshot(struct _pte_span_stats *out, int reset)
{
    (void) out;
    (void) reset;
    return ENOTSUP;
}
#endif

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
    struct pte_reserve rs = {.n = 0};
    const uintptr_t mib2 = (uintptr_t) sv39_leaf_size(1);
    unsigned flush_pending, need;
    unsigned sent = 0;
    const uintptr_t start = manip->data.start;
    uint64_t t0, began;
    bool defer = false, joined = false;
    int r;

    manip->data.tlb_flush_pending = 0;

    /* Roottask hands over at most one 2 MiB region per call and comes back for
     * the next (PTE_OP_PREEMPT), so a call's interrupts-off span under as_slock
     * and its table reserve stay bounded.
     */
    if (!(manip->data.op & PTE_OP_PREEMPT) ||
        (manip->data.end >= manip->data.start &&
         (manip->data.start & ~(mib2 - 1)) !=
             (manip->data.end & ~(mib2 - 1)))) {
        SETKSTATUS(get_active_thread(get_cpunum()), EINVAL);
        return;
    }

    /* The tables the walk will create are taken here, with no lock held, and
     * only installed under as_slock. The count is made under the lock; when
     * another call changed the tables since, take more and count again.
     */
    began = pte_span_begin();
    for (;;) {
        /* Timed from before the lock: it turns interrupts off before it spins,
         * so the wait for it is off time too.
         */
        t0 = pte_span_begin();
        kspinlock_lock(&as_slock);
        need = cpu_pte_tables_needed(&manip->data);
        if (need <= rs.n)
            break;
        pte_span_hold(t0, manip->data.op, 0); /* the count's hold */
        pte_range_note(adp, start, manip->data.end, manip->data.op, began, t0,
                       true, false);
        kspinlock_unlock(&as_slock);
        if (inject_pte_table_fail(adp, manip->data.op) ||
            !cpu_pte_reserve_fill(&rs, need)) {
            cpu_pte_reserve_drain(&rs);
#if defined(CONFIG_INSTRUMENTATION)
            /* The call failed: it breaks any contiguous coverage. This hold is
             * a few stores on the already failing path, instrumentation only,
             * and is not timed.
             */
            kspinlock_lock(&as_slock);
            pte_range_note(adp, start, manip->data.end, manip->data.op, began,
                           t0, false, false);
            kspinlock_unlock(&as_slock);
#endif
            SETKSTATUS(get_active_thread(get_cpunum()), ENOMEM);
            return;
        }
    }
    cpu_pte_reserve_use(&rs);
    r = do_manipulation(manip);
    cpu_pte_reserve_use(NULL);
    if (r != EOK && (manip->data.op & PTE_OP_MAP))
        inject_note_manip_failure(
            (unsigned) ((manip->mapped - manip->data.first) >> PGSHIFT));
    flush_pending = manip->data.tlb_flush_pending;
    if (adp && adp->load_prp && flush_pending) {
        loading = adp->load_prp;
        adp->load_windows++;
        joined = load_join_locked(adp);
        defer = load_flush_deferrable(manip->data.op, flush_pending, r);
        if (defer) {
            adp->load_owed = 1;
            if (manip->data.prot & PROT_EXEC)
                adp->load_icache_owed = 1;
        }
    }
    pte_span_note(t0, manip->data.op, start, manip->data.end);
    pte_range_note(adp, start, manip->data.end, manip->data.op, began, t0,
                   false, r == EOK && manip->mapped == manip->data.end + 1);
    kspinlock_unlock(&as_slock);
    cpu_pte_reserve_drain(&rs);

    /* Outside a load, a MAP that only filled empty slots changed nothing a hart
     * could hold a translation of, and needs only this hart's fence. Any other
     * change flushes the harts in this address space before the call returns,
     * so a page it unmapped or replaced may be reused at once: a hart in
     * another address space holds none of its translations (as_switch). The
     * kernel's own tables, and a load's changes that cannot wait for its start,
     * still flush every hart.
     */
    if (defer) {
        sent = cpu_tlb_flush_as(loading);
    } else if (flush_pending) {
        if (!adp || loading)
            sent = cpu_tlb_flush_complete();
        else if (!(flush_pending & SV39_CHANGED_VALID) && r == EOK)
            sfence_vma();
        else
            sent = cpu_tlb_flush_adp(adp);
    }
    if (joined)
        load_leave(adp, sent ? 1 : 0, 0);
    manip->data.tlb_flush_pending = defer ? TLB_FLUSH_LOAD_DEFERRED : 0;
    SETKSTATUS(get_active_thread(get_cpunum()), r);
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
    bool joined = load_join(adp);
    bool sent = cpu_icache_sync_all();

    if (joined)
        load_leave(adp, 0, sent ? 1 : 0);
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
 * fence.i the load's PTE changes left owed, on every hart. Its window,
 * shootdown and fence.i counts are folded into the load totals by whichever of
 * this settle and the broadcasts still in flight for the load finishes last
 * (kernel/ext/load-stats.c). Parameters:
 *   prp : the process; its address space is the one the loader filled
 */
void mm_load_settle(process_t *prp)
{
    address_t *adp = prp ? prp->memory : NULL;
    bool owed, icache_owed;
    unsigned shootdowns = 0, icache = 0;

    if (!adp || !load_settle_begin(adp, &owed, &icache_owed))
        return;
    if (owed && cpu_tlb_flush_complete())
        shootdowns = 1;
    if (icache_owed && cpu_icache_sync_all())
        icache = 1;
    load_leave(adp, shootdowns, icache);
}
