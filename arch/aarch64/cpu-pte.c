/* SPDX-License-Identifier: Apache-2.0 */
#include <core/globals.h>
#include "as.h"
#include "mm-xboundary.h"
#include <cpu-inline.h>
#include <cpu-pgtable.h>
#include <pte-walk.h>
#include <stdatomic.h>

#define restrict_proc (*kext_restrict_proc_pp)
#define pgtbl_list (*kext_pgtbl_list_pp)

static bool pte_dirty_window(uintptr_t start, uintptr_t end)
{
    return end >= start && end != UINTPTR_MAX &&
           (end - start) / PGSIZE < PTE_DIRTY_PAGES;
}

static uint64_t prot_to_pte_bits(unsigned prot, bool track)
{
    unsigned flags = PTE_U;
    pte_t bits;

    if (prot & PROT_READ)
        flags |= PTE_R;
    if (prot & PROT_WRITE)
        flags |= PTE_R | PTE_W;
    if (prot & PROT_EXEC)
        flags |= PTE_X;
    bits = aarch64_page_attrs(flags) & ~(7UL << 2);
    if (!(prot & (PROT_READ | PROT_WRITE | PROT_EXEC)))
        bits = (bits & ~PTE_V) | PTE_SW_NONE;
    if (track) {
        bits |= PTE_SW_TRK;
        if (prot & PROT_WRITE)
            bits |= PTE_SW_WRITE | (1UL << 7);
    }
    return bits;
}

/* Remote shootdowns since boot: tlb_flush_harts calls (cpu_tlb_flush_complete
 * and cpu_tlb_flush_as) that sent the flush to at least one other hart (kstat
 * tlb.remote_shootdowns).
 */
_Atomic uint64_t tlb_remote_shootdowns;

/* The other harts those shootdowns went to beyond the first of each (kstat
 * tlb.remote_extra_targets): one counter, so a sample cannot pair one
 * shootdown's count with another's harts.
 */
_Atomic uint64_t tlb_remote_extra_targets;

#if defined(CONFIG_INSTRUMENTATION)
/* Per sending hart, for RTMUX_TCTL_SHOOTDOWN_SPAN: the remote shootdowns it
 * sent, and the longest wait it saw out for their answers, in counter ticks.
 */
uint64_t tlb_ack_calls[PROCESSORS_MAX], tlb_ack_max[PROCESSORS_MAX];
#endif

#if defined(CONFIG_INSTRUMENTATION) && CONFIG_PROCESSORS_MAX > 1
static void tlb_ack_note(unsigned self, uint64_t ticks)
{
    uint64_t cur = __atomic_load_n(&tlb_ack_max[self], __ATOMIC_RELAXED);

    while (ticks > cur &&
           !__atomic_compare_exchange_n(&tlb_ack_max[self], &cur, ticks, 0,
                                        __ATOMIC_RELAXED, __ATOMIC_RELAXED))
        ;
}
#endif

/* How a wait in tlb_flush_harts may end early, or speak. With has_deadline it
 * ends at deadline (r_time) with late set, the harts not yet seen to flush
 * answering later. With what, a hart that has not answered in TLB_ACK_REPORT_MS
 * is reported once, naming the wrapper what and its caller from, and the wait
 * goes on.
 */
struct tlb_wait {
    uint64_t deadline;
    bool has_deadline, late;
    const char *what;
    const void *from;
#ifdef CONFIG_DEBUG_INJECT
    /* INJECT_OP_TLB_FLUSH_HELD: with probe, the ticket posted probe_cpu and
     * when (r_time; 0 if none).
     */
    bool probe;
    unsigned probe_cpu, probe_ticket;
    uint64_t probe_posted_at;
#endif
};

#if CONFIG_PROCESSORS_MAX > 1
/* Report, never give up: nothing the old entries name is reused before the
 * answer, so waiting is safe, and a guest cannot tell a dead hart from one its
 * host has not run (docs/smp-contract.md). Legitimate answers have taken 42 ms
 * on a loaded QEMU TCG host (docs/rt-budgets.md).
 */
#define TLB_ACK_REPORT_MS 250u

/* Whether hart cpu has answered ticket. */
static bool tlb_acked(unsigned cpu, unsigned ticket)
{
    return (int) (atomic_load_explicit(&pcpu_array[cpu].pc_tlb_flush_done,
                                       memory_order_acquire) -
                  ticket) >= 0;
}

static unsigned long tlb_us(uint64_t ticks)
{
    return (unsigned long) (cycles_to_ns(ticks, qtimeptr->cycles_per_sec) /
                            1000U);
}
#endif

/* Flush this hart's TLB and those of the other online harts, all of them when
 * only and only_adp are NULL, else those whose current address space is the
 * process only or the address space only_adp, and wait for them.
 *
 * Return value: the number of other harts sent the flush.
 */
static unsigned tlb_flush_harts(const process_t *only,
                                const void *only_adp,
                                struct tlb_wait *w)
{
    unsigned sent = 0;

    cpu_tlb_flush();

#if CONFIG_PROCESSORS_MAX > 1
    if (num_processors <= 1)
        return 0;

    unsigned self = get_cpunum();
    uint64_t online = cpu_online_snapshot();
    unsigned ticket[PROCESSORS_MAX];
    bool wait[PROCESSORS_MAX];

    atomic_thread_fence(memory_order_seq_cst);
    for (int hi = 0; hi < num_processors; hi++) {
        unsigned cpu = (unsigned) hi;

        /* Skip ourselves and any CPU not yet online (cpu_online() false). A
         * not-yet-online hart cannot service an IPI to ack, so waiting on it
         * would hang early boot — a TLB flush from cpiofs_init (roottask
         * bring-up) races secondary-hart start. Mirrors the cpu_online gate in
         * smp_icache_sync().
         *
         * Coherence: a hart is skippable here because it holds no TLB entry the
         * caller's page-table store could stale. It runs only
         * _smpstart/cpu_idle on the boot kernel pgdir until pc_alive, and
         * discards everything it cached during bring-up with an TLBI
         * immediately before publishing pc_alive (see cpu_idle). So once it is
         * alive its TLB is clean, and while it is not alive it has not touched
         * the flushed VAs.
         */
        if (cpu == self || !cpu_in_mask(online, cpu)) {
            wait[hi] = false;
            continue;
        }

        /* A hart on another address space holds no translation of only's: it
         * flushed its whole TLB when it last switched (as_switch), and flushes
         * it again before it runs there. One switching to it now has stored
         * pc_as_next before its fence and TTBR0 write, and the fence above
         * orders this hart's PTE stores before the load: either the hart is
         * seen here, or its walks after the switch see the new PTEs.
         */
        if (only &&
            __atomic_load_n(&pcpu_array[cpu].pc_as_prp, __ATOMIC_RELAXED) !=
                only &&
            __atomic_load_n(&pcpu_array[cpu].pc_as_next, __ATOMIC_RELAXED) !=
                only) {
            wait[hi] = false;
            continue;
        }
        if (only_adp &&
            __atomic_load_n(&pcpu_array[cpu].pc_as_adp, __ATOMIC_RELAXED) !=
                only_adp &&
            __atomic_load_n(&pcpu_array[cpu].pc_as_adp_next,
                            __ATOMIC_RELAXED) != only_adp) {
            wait[hi] = false;
            continue;
        }

        /* Claim a ticket the target must reach with a TLBI that causally
         * follows this hart's page-table store. A bare completion counter is
         * not enough: an unrelated flusher's TLBI could bump it without having
         * observed our store, satisfying our wait against a stale TLB. The
         * handler acks by snapshotting pc_tlb_flush_req before its TLBI, so
         * reaching our ticket proves a covering TLBI ran. Track the wait
         * decision in wait[] — the ticket itself can legitimately be 0 on the
         * 2^32nd request (fetch_add wrap), so it cannot double as a sentinel.
         */
        wait[hi] = true;
        ticket[hi] =
            atomic_fetch_add_explicit(&pcpu_array[cpu].pc_tlb_flush_req, 1,
                                      memory_order_release) +
            1;
#ifdef CONFIG_DEBUG_INJECT
        if (w->probe && cpu == w->probe_cpu) {
            w->probe_ticket = ticket[hi];
            w->probe_posted_at = r_time();
        }
#endif
        SENDIPI(cpu, IPI_TLB_FLUSH);
        sent++;
    }
    if (!sent)
        return 0;
    atomic_fetch_add_explicit(&tlb_remote_shootdowns, 1, memory_order_relaxed);
    atomic_fetch_add_explicit(&tlb_remote_extra_targets, sent - 1,
                              memory_order_relaxed);
#if defined(CONFIG_INSTRUMENTATION)
    __atomic_fetch_add(&tlb_ack_calls[self], 1, __ATOMIC_RELAXED);
#endif

    /* Before kernel init sets qtimeptr no other hart is online to wait for. */
    uint64_t start = r_time();
    bool report = w->what && qtimeptr, reported = false, last_offline = false;
    uint64_t report_at =
        report ? start + ms_to_cycles_min(TLB_ACK_REPORT_MS,
                                          qtimeptr->cycles_per_sec)
               : 0;
    unsigned last_cpu = 0; /* the last hart waited for, if any */
    uint64_t last_end = start;

    for (int hi = 0; hi < num_processors; hi++) {
        unsigned cpu = (unsigned) hi;
        unsigned spins = 0;

        /* A hart that has answered by now needs no wait, and answered before
         * every hart this one still waits for after it.
         */
        if (!wait[hi] || tlb_acked(cpu, ticket[hi]))
            continue;
        while (!tlb_acked(cpu, ticket[hi])) {
            interrupt_enable();
            interrupt_disable();
            if ((spins & 0x3f) == 0) {
                uint64_t now = r_time();

                if (w->has_deadline && (int64_t) (now - w->deadline) >= 0) {
                    w->late = true;
                    return sent;
                }
                /* Read the ticket again, in case this hart was away. The line
                 * is written only if the console lock is free, else parked
                 * (kprintf_bounded) and written at a later look that finds it
                 * free: this hart may be asked for a shootdown meanwhile, and
                 * must not spin behind another hart's print.
                 */
                if (reported)
                    kprintf_flush_parked(0);
                else if (report && (int64_t) (now - report_at) >= 0 &&
                         !tlb_acked(cpu, ticket[hi])) {
                    reported = true;
                    kprintf_bounded(0,
                                    "TLB shootdown: hart %u has not "
                                    "acknowledged in %u ms (%lu us), by %s "
                                    "from %lx; still waiting\n",
                                    cpu, TLB_ACK_REPORT_MS, tlb_us(now - start),
                                    w->what,
                                    (unsigned long) (uintptr_t) w->from);
                }
            }
            if ((++spins & 0x3ff) == 0) {
                if (!cpu_online(cpu))
                    break;
                SENDIPI(cpu, IPI_TLB_FLUSH);
            }
        }

        /* The last hart waited for is the last to answer. */
        last_cpu = cpu;
        last_end = r_time();
        last_offline = !tlb_acked(cpu, ticket[hi]);
    }
#if defined(CONFIG_INSTRUMENTATION)
    tlb_ack_note(self, r_time() - start);
#endif
    if (reported)
        kprintf_bounded(0,
                        "TLB shootdown: the last hart to answer, hart %u, %s "
                        "after %lu us, by %s\n",
                        last_cpu,
                        last_offline ? "went offline" : "acknowledged",
                        tlb_us(last_end - start), w->what);
#endif
    (void) only;
    (void) only_adp;
    (void) w;
    return sent;
}

/* Answer the TLB flush requests made of this hart so far, as its IPI handler
 * does, for a hart that waits with interrupts off for one who may be waiting
 * for its answer (refresh_grace, which another refresh's shootdown may wait
 * for). Interrupts are off around it, so that the handler does not answer a
 * later ticket in between and have this store an older one over it.
 */
void cpu_tlb_flush_poll(void)
{
#if CONFIG_PROCESSORS_MAX > 1
    unsigned cpu = get_cpunum();
    unsigned long enabled = interrupt_save();
    unsigned req = atomic_load_explicit(&pcpu_array[cpu].pc_tlb_flush_req,
                                        memory_order_acquire);

    if (req != atomic_load_explicit(&pcpu_array[cpu].pc_tlb_flush_done,
                                    memory_order_relaxed)) {
        cpu_tlb_flush();
        atomic_store_explicit(&pcpu_array[cpu].pc_tlb_flush_done, req,
                              memory_order_release);
    }
    interrupt_restore(enabled);
#endif
}

/* Flush this hart's TLB and every other online hart's, and wait for them.
 * Return value: the number of other harts sent the flush (0 when this hart is
 * the only one online).
 */
unsigned cpu_tlb_flush_complete(void)
{
    struct tlb_wait w = {.what = __func__, .from = __builtin_return_address(0)};

    return tlb_flush_harts(NULL, NULL, &w);
}

/* Flush this hart's TLB and those of the harts now running in prp's address
 * space, and wait for them.
 *
 * Return value: the number of other harts sent the flush.
 */
unsigned cpu_tlb_flush_as(const process_t *prp)
{
    struct tlb_wait w = {.what = __func__, .from = __builtin_return_address(0)};

    return tlb_flush_harts(prp, NULL, &w);
}

/* Flush this hart's TLB and those of the harts whose TTBR0 holds the address
 * space adp, or is about to (pc_as_adp_next), and wait for them. A hart in
 * another address space holds no translation of adp's, since as_switch flushes
 * the whole TLB, so once this returns no hart can use an entry the caller
 * changed in adp, and a page it unmapped may be reused.
 *
 * Return value: the number of other harts sent the flush.
 */
unsigned cpu_tlb_flush_adp(const void *adp)
{
    struct tlb_wait w = {.what = __func__, .from = __builtin_return_address(0)};

    return tlb_flush_harts(NULL, adp, &w);
}

#ifdef CONFIG_DEBUG_INJECT
/* cpu_tlb_flush_complete that also gives the ticket it posted hart and when
 * (r_time, 0 if none), for INJECT_OP_TLB_FLUSH_HELD.
 */
unsigned cpu_tlb_flush_complete_probe(unsigned hart,
                                      unsigned *ticket,
                                      uint64_t *posted_at)
{
    struct tlb_wait w = {.what = __func__,
                         .from = __builtin_return_address(0),
                         .probe = true,
                         .probe_cpu = hart};
    unsigned sent = tlb_flush_harts(NULL, NULL, &w);

    *ticket = w.probe_ticket;
    *posted_at = w.probe_posted_at;
    return sent;
}
#endif

/* As cpu_tlb_flush_adp, waiting until deadline (r_time) at most, with no
 * report: false if a hart had not flushed by then, and may still use the old
 * entries.
 */
bool cpu_tlb_flush_adp_by(const void *adp, uint64_t deadline)
{
    struct tlb_wait w = {.deadline = deadline, .has_deadline = true};

    (void) tlb_flush_harts(NULL, adp, &w);
    return !w.late;
}

/* pte_walk_new_table — zeroed intermediate table for pte_walk_walk_slot.
 *
 * Comes from pa_alloc() (the vm_ops physical allocator), reached through
 * PA_TO_VA, and is marked as pa_alloc'd so cpu_pgdir_free gives it back to pa
 * rather than the kernel heap.
 *
 * Returns the linking PTE, or 0 on failure.
 */
static pte_t pte_walk_new_table(void)
{
    struct pa_quantum *pq;
    memsize_t resv = 0;
    paddr_t paddr;

    pq = pa_alloc(__PAGESIZE, __PAGESIZE, PAQ_COLOUR_NONE, 0, NULL,
                  restrict_proc, resv);
    if (!pq)
        return 0;
    pq->flags |= PAQ_FLAG_SYSTEM;

    paddr = pa_quantum_to_paddr(pq);
    CPU_ZERO_PAGE((pagetable_t) PA_TO_VA(paddr), __PAGESIZE, 0);
    return PA2PTE(paddr) | 3 | PTE_SW_PA;
}

/* The tables reserved for the manipulation running under as_slock, or NULL: set
 * and cleared under that lock (cpu_pte_reserve_use), so only that manipulation
 * takes from it.
 */
static struct pte_reserve *pte_reserve_active;

/* pte_walk_alloc_fn handing out the reserved tables, or 0 once they are gone.
 */
static pte_t pte_walk_reserved_table(void)
{
    struct pte_reserve *rs = pte_reserve_active;

    return rs->n ? rs->table[--rs->n] : 0;
}

/* Fill rs, with no lock held, up to want zeroed tables.
 *
 * Returns false when the allocator runs dry or want is more than a reserve
 * holds; what was taken stays in rs for cpu_pte_reserve_drain.
 */
bool cpu_pte_reserve_fill(struct pte_reserve *rs, unsigned want)
{
    while (rs->n < want) {
        pte_t t;

        if (rs->n >= PTE_RESERVE_MAX || !(t = pte_walk_new_table()))
            return false;
        rs->table[rs->n++] = t;
    }
    return true;
}

/* Give the tables a manipulation left unused back to pa, with no lock held. */
void cpu_pte_reserve_drain(struct pte_reserve *rs)
{
    while (rs->n)
        cpu_pgtable_page_release(PHYS_TO_PTR(PTE2PA(rs->table[--rs->n])),
                                 POISON_PGTABLE_PA);
}

/* Under as_slock: have cpu_pte_manipulate take its tables from rs, or with NULL
 * from pa again.
 */
void cpu_pte_reserve_use(struct pte_reserve *rs)
{
    pte_reserve_active = rs;
}

/* The engine op for a PTE_OP_* set, or -1 for none. */
static int pte_mop(unsigned op)
{
    if (op & PTE_OP_SPLITMARK)
        return PTE_OP_SPLITMARK;
    if (op & PTE_OP_MAP)
        return PTE_OP_MAP;
    if (op & PTE_OP_BAD)
        return PTE_OP_BAD;
    if (op & PTE_OP_UNMAP)
        return PTE_OP_UNMAP;
    if (op & PTE_OP_PROT)
        return PTE_OP_PROT;
    if (op & PTE_OP_CLEAN)
        return PTE_OP_CLEAN;
    if (op & PTE_OP_PEEK)
        return PTE_OP_PEEK;
    if (op & PTE_OP_PREALLOC)
        return PTE_OP_PREALLOC;
    return -1;
}

/* Under as_slock: how many tables cpu_pte_manipulate would create for data as
 * the tables stand (pte_walk_tables_needed).
 */
unsigned cpu_pte_tables_needed(const struct mm_pte_manipulate *data)
{
    pagetable_t pgdir = data->adp ? data->adp->cpu.pgdir : pgtbl_list->pgdir;
    int mop = pte_mop(data->op);

    if (!pgdir || mop < 0)
        return 0;
    return pte_walk_tables_needed(pgdir, (enum pte_op) mop, data->start,
                                  data->end);
}

/* cpu_pte_manipulate — create, modify, or remove AArch64 page table entries.
 *
 * Handles PTE_OP_MAP, PTE_OP_BAD, PTE_OP_UNMAP, PTE_OP_PROT and PTE_OP_PREALLOC
 * operations. For MAP: creates PTEs mapping [start, end) to paddr with given
 * prot. For BAD: marks the pages of [start, end) PTE_SW_BUS, past the end of
 * their object. For UNMAP: clears PTEs in [start, end). For PROT: changes
 * protection bits on existing PTEs. end is the last byte of the range (as
 * pte_map passes it) or one past it (as the kernel's own callers pass it):
 * every page that starts below end is processed, so a page-aligned end names no
 * page. See pte_walk_manip_pages for the errors each can return.
 *
 * Intermediate page table pages are allocated via pa_alloc() and accessed
 * through PA_TO_VA() — never assumes PA == VA.
 *
 * Progress is kept in data after every page: data->start is the first page not
 * done and, for MAP, data->paddr the frame that page gets. A call that fails
 * leaves them naming exactly how far it got, which is what lets the caller roll
 * a failed MAP back over [first, start).
 */
int cpu_pte_manipulate(struct mm_pte_manipulate *data)
{
    address_t *adp = data->adp;
    pagetable_t pgdir = adp ? adp->cpu.pgdir : pgtbl_list->pgdir;
    unsigned op = data->op;
    /* Only a MAP or a PROT call sets data->prot. */
    uint64_t bits = op & (PTE_OP_MAP | PTE_OP_PROT)
                        ? prot_to_pte_bits(data->prot, (op & PTE_OP_TRACK) != 0)
                        : 0;
    uint64_t paddr = 0; /* only a MAP supplies one */
    uintptr_t start = data->start;
    uintptr_t end = data->end;
    int mop = pte_mop(op);
    int changed = 0;
    bool cut = false;
    int r;

    if (!pgdir) /* mm_mdestroy has taken the tables */
        return ESRCH;
    if (mop < 0)
        return EOK;
    if (mop == PTE_OP_MAP)
        paddr = data->paddr;
    if ((mop == PTE_OP_CLEAN || mop == PTE_OP_PEEK ||
         (mop == PTE_OP_UNMAP && (op & PTE_OP_TRACK))) &&
        !pte_dirty_window(data->start, data->end))
        return EINVAL;
    if (mop == PTE_OP_UNMAP && (op & PTE_OP_TRACK)) {
        /* Each tracked entry leaves with the dirty bit it had at that moment;
         * the plain unmap below finds the rest of the range, and any table, as
         * it would.
         */
        if (pte_walk_harvest_pages(pgdir, data->start, data->end + 1,
                                   &data->dirty))
            data->tlb_flush_pending |= PTE_CHANGED_VALID;
    }
    if (mop == PTE_OP_PEEK) {
        pte_walk_peek_pages(pgdir, data->start, data->end + 1, &data->dirty);
        data->start = data->end + 1;
        return EOK;
    }
    if (mop == PTE_OP_CLEAN) {
        /* Bounded by the width of the dirty map. */
        if (pte_walk_clean_pages(pgdir, data->start, data->end + 1,
                                 &data->dirty))
            data->tlb_flush_pending |= PTE_CHANGED_VALID;
        data->start = data->end + 1;
        return EOK;
    }

    if (mop == PTE_OP_MAP && (bits & (1UL << 6)) && start < KERNEL_VIRT_BASE) {
        extern char _text_start[], _end[];
        uintptr_t uend = end < KERNEL_VIRT_BASE ? end : KERNEL_VIRT_BASE;
        uint64_t len = uend > start ? uend - start : 0;

        /* Guard against mapping the kernel image into a user VA. Bound the
         * window with the actual linker image extent [_text_start, _end): a
         * fixed 16 MiB window above the image crashed on a legitimate user
         * allocation whose page landed in free RAM a few MiB up (a
         * memory-pressure false positive), and deriving the base by masking a
         * function address down to 1 MiB only holds while this code stays in
         * the first megabyte of the image. section 18. The physical address can
         * be one a process named, so this is a refused request, not a reason to
         * stop the system.
         */
        if (len && paddr < CPU_V2P((uintptr_t) _end) &&
            paddr + len > CPU_V2P((uintptr_t) _text_start))
            return EINVAL;
    }

    /* PROT keeps the type MAP gave the page. */
    if (mop == PTE_OP_MAP && end > start) {
        uint64_t attr;

        if (cpu_pte_attr(paddr, ROUNDUP(end - start, __PAGESIZE), &attr))
            return EINVAL;
        bits |= attr;
    }

    /* Debug builds can make a MAP run dry part of the way (ENOMEM). */
    if (mop == PTE_OP_MAP && (cut = inject_pte_map_stop(adp, start, &end)))
        data->injected = 1;
    r = pte_walk_manip_pages(
        pgdir, (enum pte_op) mop, &start, end, &paddr, bits,
        pte_reserve_active ? pte_walk_reserved_table : pte_walk_new_table,
        &changed);
    if (cut && r == EOK)
        r = ENOMEM;
    data->start = start;
    if (mop == PTE_OP_MAP)
        data->paddr = paddr;
    data->tlb_flush_pending |= (unsigned) changed;
    return r;
}

/* cpu_pte_merge — merge adjacent 4 KiB PTEs into a 2 MiB megapage.
 *
 * Currently a no-op (RTMux never uses megapages); returns EOK so callers
 * proceed with 4 KiB mappings. TODO: implement for performance. Parameters:
 *   data : the manipulation descriptor (unused)
 * Return value: EOK.
 */
int cpu_pte_merge(struct mm_pte_manipulate *data)
{
    (void) data;
    return EOK;
}

/* cpu_pte_split — split a 2 MiB megapage covering vaddr into 4 KiB PTEs.
 *
 * Never reached because cpu_pte_merge never creates megapages; returns EOK as a
 * safe fallback. Parameters:
 *   vaddr : the address whose megapage would be split (unused)
 *   data  : the manipulation descriptor (unused)
 * Return value: EOK.
 */
int cpu_pte_split(uintptr_t vaddr, struct mm_pte_manipulate *data)
{
    (void) vaddr;
    (void) data;
    return EOK;
}

unsigned cpu_as_vaddrinfo(process_t *prp,
                          uintptr_t vaddr,
                          paddr_t *paddrp,
                          size_t *lenp)
{
    (void) prp;
    if (paddrp)
        *paddrp = VA_TO_PA(vaddr);
    if (lenp)
        *lenp = __PAGESIZE - (vaddr & (__PAGESIZE - 1));
    return PROT_READ | PROT_WRITE | PROT_EXEC;
}

pte_t *cpu_pte_lookup(pagetable_t pgdir, uintptr_t va, int *levelp, pte_t *ep)
{
    return pte_walk_lookup_leaf(pgdir, va, levelp, ep);
}

int cpu_uvaddr_to_paddr(uintptr_t vaddr, paddr_t *pa)
{
    pagetable_t pgdir = (pagetable_t) PA_TO_VA(cpu_page_table_root());

    if (vaddr >= MAXVA)
        return -1;

    for (int level = 2; level >= 0; level--) {
        pte_t *pte = &pgdir[PX(level, vaddr)];

        if (!(*pte & PTE_V))
            return -1;

        if (cpu_pte_leaf(*pte, level)) {
            uintptr_t pgmask = ((uintptr_t) 1 << PXSHIFT(level)) - 1;

            if (!(*pte & (1UL << 6)))
                return -1;
            *pa = (paddr_t) (PTE2PA(*pte) | (vaddr & pgmask));
            return 0;
        }
        pgdir = (pagetable_t) PA_TO_VA(PTE2PA(*pte));
    }
    return -1;
}

uintptr_t cpu_sysvaddr_find(uintptr_t start, size_t size)
{
    (void) size;
    return start;
}
