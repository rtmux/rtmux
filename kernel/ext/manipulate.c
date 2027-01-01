/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * PTE manipulation for roottask (__KSYS_PRIV_MANIPULATE).
 */

#include <core/globals.h>
#include "as.h"
#include <stdatomic.h>
#include <private/kstats.h>
#include <load-stats.h>
#include <sv39-lookup.h> /* SV39_CHANGED_* */
#include <private/priv-args.h>

unsigned cpu_tlb_flush_as(const process_t *prp);
unsigned cpu_tlb_flush_adp(const void *adp);
bool cpu_pte_reserve_fill(struct pte_reserve *rs, unsigned want);
void cpu_pte_reserve_drain(struct pte_reserve *rs);
void cpu_pte_reserve_use(struct pte_reserve *rs);
unsigned cpu_pte_tables_needed(const struct mm_pte_manipulate *data);

/* How long each call held as_slock (RTMUX_TCTL_PTE_SPAN). Global counters,
 * updated atomically; the snapshot takes as_slock so one call's count, bytes
 * and time land together.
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

/* Called under as_slock, after the hold's end sample. began is when the call
 * started, t0 this hold's start. Only complete, successful, in-order calls
 * advance coverage; a gap, overlap or partial call invalidates the frontier. No
 * page walk or allocation here.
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

/* The longest as_slock hold of a call that then shot down other harts' TLBs,
 * per hart, for RTMUX_TCTL_SHOOTDOWN_SPAN; the waits themselves are timed in
 * arch/riscv/cpu-pte.c.
 */
static uint64_t shootdown_hold_max[PROCESSORS_MAX];
extern uint64_t tlb_ack_calls[PROCESSORS_MAX], tlb_ack_max[PROCESSORS_MAX];

static void shootdown_hold_note(unsigned sent, uint64_t ticks)
{
    if (sent)
        span_raise(&shootdown_hold_max[get_cpunum()], ticks);
}

int shootdown_span_snapshot(struct _shootdown_span_stats *out, int reset)
{
    uint64_t cps = qtimeptr->cycles_per_sec ? qtimeptr->cycles_per_sec : 1;
    unsigned harts = num_processors < _SHOOTDOWN_SPAN_HARTS
                         ? (unsigned) num_processors
                         : _SHOOTDOWN_SPAN_HARTS;

    out->harts = harts;
    for (unsigned c = 0; c < _SHOOTDOWN_SPAN_HARTS; c++) {
        if (c >= harts) {
            out->calls[c] = out->hold_max_ns[c] = out->ack_max_ns[c] = 0;
            continue;
        }
        out->calls[c] = span_take(&tlb_ack_calls[c], reset);
        out->hold_max_ns[c] =
            cycles_to_ns(span_take(&shootdown_hold_max[c], reset), cps);
        out->ack_max_ns[c] =
            cycles_to_ns(span_take(&tlb_ack_max[c], reset), cps);
    }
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

static inline void shootdown_hold_note(unsigned sent, uint64_t ticks)
{
    (void) sent;
    (void) ticks;
}

int shootdown_span_snapshot(struct _shootdown_span_stats *out, int reset)
{
    (void) out;
    (void) reset;
    return ENOTSUP;
}
#endif

/* Apply the manipulation and record the reached extent in manip->mapped. */
static int do_manipulation(struct pte_manip *manip)
{
    int r = cpu_pte_manipulate(&manip->data);

    manip->mapped = manip->data.start;
    return r;
}

/* Whether a PTE change to an address space being loaded may leave the other
 * harts' flush to the start (mm_load_settle). The loader is its only thread and
 * a hart not running in it has no translation of it (as_switch flushes the
 * whole TLB; pc_as_next covers one switching in), so cpu_tlb_flush_as suffices
 * until the start. Not where a page is freed after the call: an UNMAP, BAD, a
 * MAP over a valid entry, or a refused call flushes every hart now.
 */
static bool load_flush_deferrable(unsigned op, unsigned changed, int r)
{
    if (r != EOK || (op & (PTE_OP_UNMAP | PTE_OP_BAD)))
        return false;
    if (op & PTE_OP_MAP)
        return !(changed & SV39_CHANGED_VALID);
    return (op & PTE_OP_PROT) != 0;
}

/* Run a PTE manipulation for roottask.
 *
 * A manipulation must be atomic to every other CPU's view of the same as, or
 * the walk can be corrupted into NULL+offset stores in cpu_pte_*: the global
 * as_slock (LOCK_CLASS_MEMPART) guards it, and would be needed in
 * cpu_pte_manipulate if it were ever reached another way.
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
    uint64_t t0, began, held;
    bool defer = false, joined = false;
    int r;

    manip->data.tlb_flush_pending = 0;
#ifdef CONFIG_DEBUG_INJECT
    manip->data.injected = 0; /* only an injection sets it */
#endif

    /* At most one 2 MiB region per call (PTE_OP_PREEMPT) bounds the
     * interrupts-off span under as_slock and the table reserve.
     */
    if (!(manip->data.op & PTE_OP_PREEMPT) ||
        (manip->data.end >= manip->data.start &&
         (manip->data.start & ~(mib2 - 1)) !=
             (manip->data.end & ~(mib2 - 1)))) {
        SETKSTATUS(get_active_thread(get_cpunum()), EINVAL);
        return;
    }

    /* Tables are allocated unlocked and installed under as_slock; the count is
     * made under it, and repeated if another call changed the tables.
     */
    began = pte_span_begin();
    for (;;) {
        /* Timed from before the lock: its spin is interrupts-off too. */
        t0 = pte_span_begin();
        kspinlock_lock(&as_slock);
        need = cpu_pte_tables_needed(&manip->data);
        if (need <= rs.n)
            break;
        pte_span_hold(t0, manip->data.op, 0); /* the count's hold */
        pte_range_note(adp, start, manip->data.end, manip->data.op, began, t0,
                       true, false);
        kspinlock_unlock(&as_slock);
        bool injected = inject_pte_table_fail(adp, manip->data.op);

        if (injected || !cpu_pte_reserve_fill(&rs, need)) {
            cpu_pte_reserve_drain(&rs);
            if (injected)
                manip->data.injected = 1;
#if defined(CONFIG_INSTRUMENTATION)
            /* A failure breaks contiguous coverage (untimed hold). */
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
    /* The same interval as pte_span_note's, before the range probe's note. */
    held = pte_span_begin() - t0;
    pte_span_note(t0, manip->data.op, start, manip->data.end);
    pte_range_note(adp, start, manip->data.end, manip->data.op, began, t0,
                   false, r == EOK && manip->mapped == manip->data.end + 1);
    kspinlock_unlock(&as_slock);
    cpu_pte_reserve_drain(&rs);

    /* Outside a load, a MAP that only filled empty slots needs only this hart's
     * fence. Any other change flushes the harts in this address space before
     * returning, so a page it freed may be reused at once (a hart in another
     * one holds no translation of it). The kernel's own tables, and a load's
     * changes that cannot wait for its start, flush every hart.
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
    shootdown_hold_note(sent, held);
    if (joined)
        load_leave(adp, sent && defer, sent && !defer, 0);
    manip->data.tlb_flush_pending = defer ? TLB_FLUSH_LOAD_DEFERRED : 0;
    SETKSTATUS(get_active_thread(get_cpunum()), r);
}

/* Broadcast fence.i to every hart for roottask, whose loader wrote program text
 * into recycled pages: RISC-V has no cross-hart user-mode fence.i. *data names
 * the address space written, or NULL; a broadcast for one being loaded counts
 * toward that load (tlb.load_icache).
 */
void kext_icache_sync_all(void *data)
{
    address_t *adp = *(address_t **) data;
    bool joined = load_join(adp);
    bool sent = cpu_icache_sync_all();

    if (joined)
        load_leave(adp, 0, 0, sent ? 1 : 0);
    SETKSTATUS(get_active_thread(get_cpunum()), EOK);
}

/* Mark a new process's address space as being loaded (kext_process_create). */
void mm_load_begin(process_t *prp)
{
    if (prp && prp->memory)
        prp->memory->load_prp = prp;
}

/* End the load of a process about to start its first thread: pay the TLB flush
 * and fence.i its PTE changes left owed, on every hart. The last of this settle
 * and the load's in-flight broadcasts folds the counts into the load totals
 * (load-stats.c).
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
    load_leave(adp, 0, shootdowns, icache);
}
