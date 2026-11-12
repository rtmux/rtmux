/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * KPAGE_REFRESH: give a cached file page the file's bytes in place with write
 * access taken from every tracked entry of it for the length of the call, so
 * that no store through one is made between the look at the entries' dirty bits
 * and the new bytes unless it breaks the call, which then merges nothing
 * (page-refresh.h).
 */

#include <core/globals.h>
#include "as.h"
#include <cpu-inline.h>
#include <page-merge-cas.h>
#include <page-refresh.h>
#include <pte-walk.h>

extern bool cpu_tlb_flush_adp_by(const void *adp, uint64_t deadline);
extern int pa_sysram_contains(paddr_t start, paddr_t len);


/* kstat tlb.refresh_breaks: marks a writer broke (page_refresh_break). */
_Atomic uint64_t page_refresh_breaks;

/* kstat tlb.refresh_xfer_marked: parts a transfer translated through a marked
 * entry and noted for its copy to break (mm_map_xfer).
 */
_Atomic uint64_t page_refresh_xfer_marked;

/* kstats tlb.refresh_flush_timeouts and tlb.refresh_drain_timeouts: refreshes
 * that gave the access back unmerged as a hart had not answered their TLB
 * shootdown, or had not ended a transfer step (refresh_grace), in time.
 */
_Atomic uint64_t page_refresh_flush_timeouts;
_Atomic uint64_t page_refresh_drain_timeouts;

/* The entry keeps the mark, so that the refresh's restore finds it, and takes
 * the bits asked for: PTE_W alone fails the check, and is all a transfer takes
 * before its copy (xferiov_walk), as its PTE_D comes with the bytes it records
 * (mm_xfer_stored); a writer that stores at once takes PTE_D too, which stands
 * for the store. PTE_W, which no collection takes away, fails the check even if
 * a collection has cleared PTE_D by then. Under as_slock nothing else changes
 * the entry but the first-store fault and the hardware, which set only PTE_D,
 * and only on an entry with PTE_W: the compare fails at most once. Only the one
 * that gives PTE_W back counts as a break.
 */
uint64_t page_refresh_break(uint64_t *pte, uint64_t bits)
{
    pte_t e = __atomic_load_n(pte, __ATOMIC_RELAXED);

    /* A clean tracked Arm64 page traps its first store. Its write permission
     * lives in the software bit until the store sets PTE_D.
     */
    bits = PTE_TRACK_WRITE | (bits & PTE_D);
    while (pte_refresh_marked(e) && (e & bits) != bits) {
        if (__atomic_compare_exchange_n(pte, &e, e | bits, 0, __ATOMIC_ACQ_REL,
                                        __ATOMIC_RELAXED)) {
            if (!(e & PTE_TRACK_WRITE))
                atomic_fetch_add_explicit(&page_refresh_breaks, 1,
                                          memory_order_relaxed);
            e |= bits;
            break;
        }
    }
    return e;
}

/* The level-0 leaf of va in prp, or NULL; *ep its value. Caller holds as_slock.
 */
static pte_t *refresh_user_leaf(process_t *prp, uintptr_t va, pte_t *ep)
{
    address_t *adp;
    pte_t *pte;
    int level;

    if (!prp || !(adp = prp->memory) || va >= KERNEL_VIRT_BASE)
        return NULL;
    pte = pte_walk_lookup_leaf(
        (pagetable_t) ((uintptr_t) adp->cpu.ptroot_paddr + KERNEL_VIRT_BASE),
        va, &level, ep);
    return pte && level == 0 ? pte : NULL;
}

bool mm_refresh_holds(process_t *prp, uintptr_t va)
{
    pte_t e;

    return refresh_user_leaf(prp, va, &e) && pte_refresh_marked(e) &&
           !(e & PTE_TRACK_WRITE);
}

void mm_refresh_break(process_t *prp, uintptr_t va, uint64_t bits)
{
    pte_t *pte;
    pte_t e;

    kspinlock_lock(&as_slock);
    pte = refresh_user_leaf(prp, va, &e);
    if (pte)
        (void) page_refresh_break(pte, bits);
    kspinlock_unlock(&as_slock);
}

/* The mark is made before the entry is read again, and the fence orders the
 * two: a refresh takes the access with a compare-and-swap and then fences
 * before it reads the marks (refresh_grace), so of the two, one sees the other.
 */
void xfer_write_step_begin(void)
{
    atomic_uint *step = &pcpu_array[get_cpunum()].pc_xfer_step;
    unsigned v = atomic_load_explicit(step, memory_order_relaxed);

    if (v & 1)
        return;
    atomic_store_explicit(step, v + 1, memory_order_relaxed);
    atomic_thread_fence(memory_order_seq_cst);
}

/* After the copy and its marks (mm_xfer_stored): the release makes them seen by
 * the refresh that reads the end.
 */
void xfer_write_step_end(void)
{
    atomic_uint *step = &pcpu_array[get_cpunum()].pc_xfer_step;
    unsigned v = atomic_load_explicit(step, memory_order_relaxed);

    if (v & 1)
        atomic_store_explicit(step, v + 1, memory_order_release);
}

#define KREFRESH_PIECE 256u
#define KREFRESH_TRIES (2 * KREFRESH_PIECE / 8)

/* How long the call waits, from the access taken, for the other harts' flushes
 * and transfer steps: past it, it gives the access back with no merge (EAGAIN).
 */
#define KREFRESH_WAIT_US 2000u

struct refresh_entry {
    process_t *prp; /* pinned, or NULL */
    void *adp;      /* the address space marked, for the TLB flush */
    uintptr_t va;
    bool marked;
};

/* The tracked leaf of paddr at va in prp, or NULL. Caller holds as_slock. */
static pte_t *refresh_leaf(process_t *prp,
                           uintptr_t va,
                           paddr_t paddr,
                           pte_t *ep)
{
    const pte_t want = PTE_V | PTE_SW_TRK;
    pte_t *pte = refresh_user_leaf(prp, va, ep); /* NULL once torn down */

    if (!pte || (*ep & want) != want || !(cpu_pte_prot(*ep) & PTE_U) ||
        PTE2PA(*ep) != paddr)
        return NULL;
    return pte;
}

/* Give back the access of the entries still marked, keeping PTE_D, and PTE_W
 * where a writer broke the mark (page_refresh_break). Caller holds as_slock. No
 * flush: an entry that gains PTE_W faults at most once more (user_fault_stale).
 */
static void refresh_restore(struct refresh_entry *ent,
                            unsigned n,
                            paddr_t paddr)
{
    for (unsigned i = 0; i < n; ++i) {
        pte_t e;
        pte_t *pte;

        if (!ent[i].marked)
            continue;
        ent[i].marked = false;
        pte = refresh_leaf(ent[i].prp, ent[i].va, paddr, &e);
        while (pte && (e & PTE_SW_WP) &&
               !__atomic_compare_exchange_n(
                   pte, &e, (e & ~PTE_SW_WP) | PTE_TRACK_WRITE, 0,
                   __ATOMIC_ACQ_REL, __ATOMIC_RELAXED))
            ;
    }
}

/* Take the access of every writable entry: EOK, or EBUSY if one has a store not
 * collected (PTE_D) or another refresh holds it. Caller holds as_slock.
 */
static int refresh_protect(struct refresh_entry *ent, unsigned n, paddr_t paddr)
{
    for (unsigned i = 0; i < n; ++i) {
        pte_t e;
        pte_t *pte = refresh_leaf(ent[i].prp, ent[i].va, paddr, &e);

        while (pte) {
            if (e & (PTE_D | PTE_SW_WP))
                return EBUSY;
            if (!(e & PTE_TRACK_WRITE))
                break; /* nothing stores through it; refresh_check looks again
                        */
            if (__atomic_compare_exchange_n(
                    pte, &e, (e & ~PTE_TRACK_WRITE) | PTE_SW_WP, 0,
                    __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
                ent[i].marked = true;
                ent[i].adp = ent[i].prp->memory;
                break;
            }
        }
    }
    return EOK;
}

/* Wait for every other hart's transfer step that may have read a tracked entry
 * before its access was taken: its copy and its mark (mm_xfer_stored) are made
 * when it ends. At most one step each (XFER_STEP_BYTES, XFER_STEP_ENTRIES), and
 * until deadline (r_time): false if a step had not ended by then.
 */
static bool refresh_grace(uint64_t deadline)
{
#if CONFIG_PROCESSORS_MAX > 1
    unsigned self = get_cpunum();
    uint64_t online = cpu_online_snapshot();
    bool irqs_off = !intr_get(); /* as every pass of the wait leaves them */

    atomic_thread_fence(memory_order_seq_cst);
    for (int hi = 0; hi < num_processors; hi++) {
        unsigned cpu = (unsigned) hi;
        atomic_uint *step = &pcpu_array[cpu].pc_xfer_step;
        unsigned v;

        if (cpu == self || !cpu_in_mask(online, cpu))
            continue;
        v = atomic_load_explicit(step, memory_order_acquire);
        if (!(v & 1))
            continue;
        while (atomic_load_explicit(step, memory_order_acquire) == v &&
               cpu_online(cpu)) {
            if ((int64_t) (r_time() - deadline) >= 0) {
                atomic_fetch_add_explicit(&page_refresh_drain_timeouts, 1,
                                          memory_order_relaxed);
                return false;
            }
            cpu_tlb_flush_poll();
            if (irqs_off) {
                /* No lock held: let interrupts in, as tlb_flush_harts does, so
                 * a wait of up to KREFRESH_WAIT_US holds off none of them.
                 */
                interrupt_enable_unnested();
                interrupt_disable();
            }
            cpu_relax();
        }
    }
#endif
    (void) deadline;
    return true;
}

/* Whether the page may take the new bytes: every entry marked still is, with no
 * store, and none left alone has gained the access or a store meanwhile (a
 * change of protection drops the mark: page-refresh.h). A writer that broke a
 * mark left PTE_W and PTE_D on it (page_refresh_break). Caller holds as_slock,
 * and holds it on through the merge and the restore: a break comes before the
 * check or after the access is back.
 */
static bool refresh_check(struct refresh_entry *ent, unsigned n, paddr_t paddr)
{
    for (unsigned i = 0; i < n; ++i) {
        pte_t e;
        pte_t *pte = refresh_leaf(ent[i].prp, ent[i].va, paddr, &e);

        if (ent[i].marked) {
            if (!pte || !(e & PTE_SW_WP) || (e & (PTE_TRACK_WRITE | PTE_D)))
                return false;
        } else if (pte && (e & (PTE_TRACK_WRITE | PTE_D | PTE_SW_WP))) {
            return false;
        }
    }
    return true;
}

/* Release the pins of ent[0..n). */
static void refresh_unpin(struct refresh_entry *ent, unsigned n)
{
    for (unsigned i = 0; i < n; ++i) {
        if (ent[i].prp)
            process_unpin(ent[i].prp);
    }
}

/* Merge the new bytes in from the staged copies: how many of the len bytes have
 * changed, fewer when a store through an untracked mapping keeps a word from
 * changing. Caller holds as_slock.
 */
static size_t refresh_merge(paddr_t paddr,
                            const uint8_t *base,
                            const uint8_t *new,
                            size_t len)
{
    size_t off = 0;

    while (off < len) {
        size_t n = len - off < KREFRESH_PIECE ? len - off : KREFRESH_PIECE;
        size_t done =
            page_merge((void *) ((uintptr_t) (paddr + off) + KERNEL_VIRT_BASE),
                       base + off, new + off, n, KREFRESH_TRIES);

        off += done;
        if (done < n)
            break;
    }
    return off;
}

/* Take the entries to mark from alias[0..nalias): one per distinct (process,
 * address), its process pinned. EOK, or EAGAIN when a process cannot be pinned
 * now, every pin taken released: its entries cannot be left out.
 */
static int refresh_entries(const struct kpage_refresh_alias *alias,
                           unsigned nalias,
                           struct refresh_entry *ent,
                           unsigned *np)
{
    unsigned n = 0;

    for (unsigned i = 0; i < nalias; ++i) {
        process_t *prp;
        bool seen = false;
        int r;

        if (alias[i].va >= KERNEL_VIRT_BASE || (alias[i].va & (__PAGESIZE - 1)))
            continue;
        for (unsigned j = 0; j < i && !seen; ++j)
            seen = alias[j].pid == alias[i].pid && alias[j].va == alias[i].va;
        if (seen)
            continue;
        prp = lookup_pid_rcu(alias[i].pid);
        r = prp ? process_pin(prp) : ESRCH;
        rcu_read_unlock(&process_rcu);
        if (r == ESRCH)
            continue; /* gone, and its entries with it */
        if (r != EOK) {
            refresh_unpin(ent, n);
            return EAGAIN;
        }
        ent[n++] = (struct refresh_entry) {.prp = prp, .va = alias[i].va};
    }
    *np = n;
    return EOK;
}

/* Wait, with no lock held, until the harts that may still store through the
 * entries marked in ent[0..n) store no more: one TLB shootdown per address
 * space marked, then one transfer step of each other hart (refresh_grace), all
 * within KREFRESH_WAIT_US. True once they have answered; false, counted, when
 * one has not in time and may still store, for the access to go back with no
 * merge.
 */
static bool refresh_quiesce(const struct refresh_entry *ent, unsigned n)
{
    uint64_t deadline = r_time() + (uint64_t) KREFRESH_WAIT_US *
                                       (qtimeptr->cycles_per_sec / 1000000U);
    bool answered = true;

    /* A hart that has the entries in its TLB stores no more once it has
     * flushed, but by a fault that breaks the mark.
     */
    for (unsigned i = 0; i < n && answered; ++i) {
        bool flushed = false;

        if (!ent[i].marked)
            continue;
        for (unsigned j = 0; j < i && !flushed; ++j)
            flushed = ent[j].marked && ent[j].adp == ent[i].adp;
        if (!flushed)
            answered = cpu_tlb_flush_adp_by(ent[i].adp, deadline);
    }
    if (!answered) {
        atomic_fetch_add_explicit(&page_refresh_flush_timeouts, 1,
                                  memory_order_relaxed);
        return false;
    }
    return refresh_grace(deadline);
}

/* Status: EOK once the page has the new bytes; EBUSY if an entry has a store
 * not collected or changed meanwhile, the page left as it was; EAGAIN, the page
 * left as it was, when a mapping's process cannot be pinned or the other harts
 * have not answered within KREFRESH_WAIT_US: the call may be made again;
 * EINPROGRESS when a store through an untracked mapping keeps the merge from
 * finishing, the first merged bytes changed; E2BIG past PAGE_REFRESH_ALIAS_MAX
 * entries; ENOMEM, EFAULT or EINVAL for arguments that cannot be used, the page
 * left as it was; EIO, the page left as it was, for a refresh with zeros that a
 * test made fail (inject_kpage_zero_fail). The bytes are copied in before any
 * access is taken, so none of these leaves an entry marked.
 *
 * Bound: the walks of PAGE_REFRESH_ALIAS_MAX entries twice under as_slock with
 * interrupts off, then with no lock held the TLB shootdowns (one per address
 * space marked) and one transfer step of each other hart, cut at
 * KREFRESH_WAIT_US, and the merge of one page, again under as_slock. No writer
 * waits for it: one that finds an entry marked breaks the mark under as_slock
 * (page_refresh_break), and the call then fails with EBUSY.
 */
void kext_kpage_refresh(void *data)
{
    struct kcall_args_kpage_refresh *kap = data;
    struct kcall_args_kpage_refresh a = *kap; /* roottask memory: read once */
    thread_t *act = get_active_thread(get_cpunum());
    struct kpage_refresh_alias alias[PAGE_REFRESH_ALIAS_MAX];
    struct refresh_entry ent[PAGE_REFRESH_ALIAS_MAX];
    paddr_t page = a.paddr & ~(paddr_t) (__PAGESIZE - 1);
    unsigned n = 0;
    uint8_t *stage;
    size_t merged = 0;
    int r;

    if (a.nalias > PAGE_REFRESH_ALIAS_MAX) {
        SETKSTATUS(act, E2BIG);
        return;
    }
    if (a.len == 0 || a.len > __PAGESIZE - (a.paddr & (__PAGESIZE - 1)) ||
        !pa_sysram_contains(a.paddr, a.len) || !a.base ||
        (uintptr_t) a.base >= KERNEL_VIRT_BASE - __PAGESIZE ||
        (uintptr_t) a.new >= KERNEL_VIRT_BASE - __PAGESIZE) {
        SETKSTATUS(act, EINVAL);
        return;
    }

    /* A refresh with zeros is a zeroing, which a test can make fail, as it can
     * a merge with zeros (kext_kpage_merge).
     */
    if (!a.new && inject_kpage_zero_fail(act)) {
        SETKSTATUS(act, EIO);
        return;
    }

    /* What the merge reads under the lock is copied in before any access is
     * taken: a fault leaves the page and its entries as they were.
     */
    stage = _smalloc(2 * a.len);
    if (!stage) {
        SETKSTATUS(act, ENOMEM);
        return;
    }
    if (!a.new)
        memset(stage + a.len, 0, a.len);
    if ((a.new && xfer_memcpy(stage + a.len, a.new, a.len)) ||
        xfer_memcpy(stage, a.base, a.len) ||
        (a.nalias && xfer_memcpy(alias, a.alias, a.nalias * sizeof *alias)))
        r = EFAULT;
    else
        r = refresh_entries(alias, a.nalias, ent, &n);
    if (r != EOK) {
        _sfree(stage, 2 * a.len);
        SETKSTATUS(act, r);
        return;
    }

    kspinlock_lock(&as_slock);
    r = refresh_protect(ent, n, page);
    if (r != EOK)
        refresh_restore(ent, n, page);
    kspinlock_unlock(&as_slock);
    if (r == EOK) {
        /* A hart that has not answered in time may still store: the access goes
         * back with no merge.
         */
        bool answered = refresh_quiesce(ent, n);

        if (answered)
            inject_page_refresh_window(act);

        kspinlock_lock(&as_slock);
        if (!answered) {
            r = EAGAIN;
        } else if (!refresh_check(ent, n, page)) {
            r = EBUSY;
        } else {
            merged = refresh_merge(a.paddr, stage, stage + a.len, a.len);
            r = merged < a.len ? EINPROGRESS : EOK;
        }
        refresh_restore(ent, n, page);
        kspinlock_unlock(&as_slock);
    }
    refresh_unpin(ent, n);
    _sfree(stage, 2 * a.len);
    kap->merged = merged;
    SETKSTATUS(act, r);
}
