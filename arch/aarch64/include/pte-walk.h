/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * AArch64 three-level page-table walks and mutations.
 *
 * Software levels count upward from the leaf: L0 maps 4 KiB, L1 maps 2 MiB, and
 * L2 maps 1 GiB. The physical address of a VA is the leaf's base plus the VA's
 * offset within that leaf, so the offset mask depends on the level the walk
 * stopped at. Kept header-only so the host unit test runs the same walk and
 * arithmetic the kernel does.
 *
 * The walkers read a table through PA_TO_VA(pa), the kernel's direct map from
 * cpu-paging.h; a host test defines its own before including this header.
 */

#ifndef RTMUX_AARCH64_PTE_WALK_H
#define RTMUX_AARCH64_PTE_WALK_H

#include <errno.h>
#include <stddef.h>
#include <stdint.h>
#include <cpu-paging.h>
#include "pte-op.h"

/* CONFIG_DEBUG_POISON_FREE fills a freed page table with PTE_POISON
 * (kernel/debug/poison-free.c); every walker checks each entry it reads, so a
 * walk through a freed table crashes naming the entry instead of following it.
 * A host test defines PTE_WALK_POISON_CHECKS and its own sv39_poison_hit.
 */
#define PTE_POISON 0x6b6b6b6b6b6b6b6bUL
#if defined(CONFIG_DEBUG_POISON_FREE) && defined(KERNEL_INTERNAL)
#define PTE_WALK_POISON_CHECKS 1
#endif
#ifdef PTE_WALK_POISON_CHECKS
void __attribute__((noreturn)) sv39_poison_hit(const pte_t *slot);
#define PTE_WALK_POISON_CHECK(slot, e) \
    do {                               \
        if ((e) == PTE_POISON)         \
            sv39_poison_hit(slot);     \
    } while (0)
#else
#define PTE_WALK_POISON_CHECK(slot, e) ((void) 0)
#endif

/* pte_walk_leaf_size — bytes mapped by a leaf PTE at level (0, 1 or 2). */
static inline uint64_t pte_walk_leaf_size(int level)
{
    return (uint64_t) 1 << PXSHIFT(level);
}

/* pte_walk_is_leaf — whether a valid entry is a block/page descriptor rather
 * than a pointer to the next table.
 */
static inline int pte_walk_is_leaf(pte_t e, int level)
{
    return cpu_pte_leaf(e, level);
}

static inline int pte_walk_leaf_ok(pte_t e, int level)
{
    return !(PTE2PA(e) & (pte_walk_leaf_size(level) - 1)) &&
           (level != 0 || (e & 2));
}

/* pte_walk_leaf_paddr — physical address of va under leaf PTE value pte at
 * level.
 *
 * The leaf's base supplies the bits above the leaf size and the VA the bits
 * below it; pte must be a leaf pte_walk_lookup_leaf accepted at level. When
 * lenp is non-NULL it receives the bytes from va to the end of the leaf.
 */
static inline uint64_t pte_walk_leaf_paddr(pte_t pte,
                                           int level,
                                           uintptr_t va,
                                           size_t *lenp)
{
    uint64_t size = pte_walk_leaf_size(level);
    uint64_t off = va & (size - 1);

    if (lenp)
        *lenp = (size_t) (size - off);
    return PTE2PA(pte) | off;
}

/* pte_walk_lookup_leaf — read-only walk of pgdir for va.
 *
 * Returns a pointer to the valid leaf PTE that maps va, or NULL if va is not
 * mapped or the leaf is one the hardware would fault on. When levelp is
 * non-NULL and a leaf is found, *levelp receives the level that leaf sits at: 2
 * for a 1 GiB page, 1 for 2 MiB, 0 for 4 KiB. When ep is non-NULL it receives
 * the entry's value as the walk read and checked it.
 *
 * The entry can change once the walk returns, so a caller that acts on it uses
 * *ep rather than reading the returned pointer again.
 */
static inline pte_t *pte_walk_lookup_leaf(pagetable_t pgdir,
                                          uintptr_t va,
                                          int *levelp,
                                          pte_t *ep)
{
    for (int level = 2; level >= 0; level--) {
        pte_t *pte = &pgdir[PX(level, va)];
        pte_t e = *pte; /* one load: the checks and the descent agree */

        PTE_WALK_POISON_CHECK(pte, e);
        if (!(e & PTE_V))
            return NULL;
        if (pte_walk_is_leaf(e, level)) {
            if (!pte_walk_leaf_ok(e, level))
                return NULL;
            if (levelp)
                *levelp = level;
            if (ep)
                *ep = e;
            return pte;
        }
        pgdir = (pagetable_t) PA_TO_VA(PTE2PA(e));
    }
    return NULL;
}

/* pte_walk_is_mark — whether e is an invalid entry carrying the PTE_SW_BUS mark
 * (pages past the end of their object: SIGBUS).
 */
static inline int pte_walk_is_mark(pte_t e)
{
    return (e & (PTE_V | PTE_SW_BUS)) == PTE_SW_BUS;
}

/* pte_walk_alloc_fn — returns the PTE value that links a new, zeroed table
 * (valid bit, the table's PPN and any caller flags), or 0 when none can be had.
 */
typedef pte_t (*pte_walk_alloc_fn)(void);

/* pte_walk_walk_to — walk pgdir down to the entry at level target (1 or 0) for
 * va.
 *
 * Returns a pointer to that entry, which may itself be invalid, or NULL with
 * *errp (when non-NULL) set. A missing interior table is created through alloc
 * when it is non-NULL, otherwise the walk ends with ENOENT. A table created
 * under an invalid entry that carries the PTE_SW_BUS mark (a whole 2 MiB past
 * the end of its object) starts with every entry marked, so splitting the mark
 * keeps it on the pages the caller does not change. A superpage leaf above
 * target already covers va, and its PPN names mapped memory, not a table, so
 * the walk stops there instead of descending, with EEXIST whether or not alloc
 * is set, so a caller that unmaps or re-protects tells a covering superpage
 * apart from a missing table (ENOENT). ENOMEM when alloc returns 0.
 */
static inline pte_t *pte_walk_walk_to(pagetable_t pgdir,
                                      uintptr_t va,
                                      int target,
                                      pte_walk_alloc_fn alloc,
                                      int *errp)
{
    for (int level = 2; level > target; level--) {
        pte_t *pte = &pgdir[PX(level, va)];
        pte_t e = *pte; /* one load: the checks and the descent agree */

        PTE_WALK_POISON_CHECK(pte, e);
        if (!(e & PTE_V)) {
            pte_t t;

            if (!alloc) {
                if (errp)
                    *errp = ENOENT;
                return NULL;
            }
            t = alloc();
            if (!t) {
                if (errp)
                    *errp = ENOMEM;
                return NULL;
            }
            if (e & PTE_SW_BUS) {
                pagetable_t table = (pagetable_t) PA_TO_VA(PTE2PA(t));

                for (int i = 0; i <= PXMASK; i++)
                    table[i] = PTE_SW_BUS;
            }

            /* Publish the table only once its marks are in: a lockless walk
             * (pte_walk_past_end) that sees the link must see them.
             */
            __atomic_store_n(pte, t, __ATOMIC_RELEASE);
            e = t;
        } else if (pte_walk_is_leaf(e, level)) {
            if (errp)
                *errp = EEXIST;
            return NULL;
        }
        pgdir = (pagetable_t) PA_TO_VA(PTE2PA(e));
    }
    pte_t *slot = &pgdir[PX(target, va)];

    PTE_WALK_POISON_CHECK(slot, *slot);
    return slot;
}

/* pte_walk_walk_slot — pte_walk_walk_to the level-zero slot for va. */
static inline pte_t *pte_walk_walk_slot(pagetable_t pgdir,
                                        uintptr_t va,
                                        pte_walk_alloc_fn alloc,
                                        int *errp)
{
    return pte_walk_walk_to(pgdir, va, 0, alloc, errp);
}

/* Break before changing a valid descriptor's output address or memory type. The
 * caller holds as_slock; a concurrent dirty fault can only change AP/D.
 */
static inline pte_t pte_walk_prepare(pte_t *slot, pte_t next, uintptr_t va)
{
    pte_t old = __atomic_load_n(slot, __ATOMIC_RELAXED);

    if ((old & PTE_V) && ((old ^ next) & (PTE_PADDR_BITS | (7UL << 2)))) {
        /* VAAE1IS takes VA[55:12], including for kernel addresses. */
        uintptr_t page = (va >> PGSHIFT) & ((1UL << 44) - 1);

        old = __atomic_exchange_n(slot, 0, __ATOMIC_ACQ_REL);
#ifdef RTMUX_HOST_TEST
        extern void aarch64_pte_test_sync(const pte_t *slot, uintptr_t page);
        aarch64_pte_test_sync(slot, page);
#else
        __asm__ volatile("dsb ishst; tlbi vaae1is, %0; dsb ish; isb" ::"r"(page)
                         : "memory");
#endif
    }
    return old;
}

/* Carry a tracked page's record into its new permissions. Writable clean pages
 * use AP read-only until the first store fault records PTE_D.
 */
static inline pte_t pte_walk_keep_dirty(pte_t next, pte_t old)
{
    next |= old & PTE_D;
    if ((next & (PTE_SW_WRITE | PTE_D)) == (PTE_SW_WRITE | PTE_D))
        next &= ~(1UL << 7);
    return next;
}

/* pte_walk_manip_pages — apply op to the 4 KiB pages in pgdir that start
 * between *startp and end, end excluded when it is page aligned.
 *
 * The one loop behind cpu_pte_manipulate, header-only so the host test runs the
 * kernel's own error mapping. MAP and PREALLOC create tables through alloc and
 * report what pte_walk_walk_slot did: ENOMEM, or EEXIST over a superpage. UNMAP
 * and PROT never create a table: a missing one holds nothing to change, so it
 * is skipped, but EEXIST over a superpage is reported, since neither can act on
 * part of one. PROT keeps the physical address and memory type, and replaces
 * the mapping permissions with bits. BAD creates tables like MAP and writes the
 * invalid PTE_SW_BUS mark over whatever each slot held, or, for a whole empty 2
 * MiB region, into its level-one slot; UNMAP clears the mark at either level
 * (splitting a level-one mark it covers in part), and PROT leaves it as it is.
 * SPLITMARK only splits a level-one mark covered in part, as an UNMAP of the
 * range would.
 *
 * Progress is kept in the caller's variables after each level-zero table run or
 * level-one mark: *startp is the first page not done and, for MAP, *paddrp the
 * frame it gets, so on an error they name what was done and a caller can undo
 * [first, *startp) or resume. Once a PTE has been written, *changedp has
 * PTE_CHANGED_VALID or'ed in if it held a valid translation (a hart may cache
 * the old one), or PTE_CHANGED_FILLED if a MAP made an invalid one valid; the
 * caller starts it at 0.
 */
#define PTE_CHANGED_VALID 1
#define PTE_CHANGED_FILLED 2
static inline int pte_walk_manip_pages(pagetable_t pgdir,
                                       enum pte_op op,
                                       uintptr_t *startp,
                                       uintptr_t end,
                                       uint64_t *paddrp,
                                       uint64_t bits,
                                       pte_walk_alloc_fn alloc,
                                       int *changedp)
{
    int create = op == PTE_OP_MAP || op == PTE_OP_BAD || op == PTE_OP_PREALLOC;

    const uintptr_t mib2 = (uintptr_t) pte_walk_leaf_size(1);
    const uintptr_t va0 = *startp;
    uintptr_t va = va0;
    /* va >= va0: a step past the top of the address space wraps to 0. */
    while (va < end && va >= va0) {
        /* A whole 2 MiB region: every page of it starts below end, whether end
         * is one past the range or its last byte.
         */
        int whole = !(va & (mib2 - 1)) && end - va > mib2 - PGSIZE;
        int err = 0;
        pte_t *pte;

        /* SPLITMARK: only a mark covered in part is split; nothing else. */
        if (op == PTE_OP_SPLITMARK) {
            pte_t *l1 = pte_walk_walk_to(pgdir, va, 1, NULL, NULL);

            if (!whole && l1 && pte_walk_is_mark(*l1) &&
                !pte_walk_walk_slot(pgdir, va, alloc, &err))
                return err;
            va = (va | (mib2 - 1)) + 1;
            *startp = va;
            continue;
        }

        /* BAD over a whole empty 2 MiB region: one mark in its level-one slot,
         * and no level-zero table, so marking costs at most one table per 2 MiB
         * (the partial regions at the ends). An invalid entry rewritten needs
         * no TLB flush.
         */
        if (op == PTE_OP_BAD && whole) {
            pte = pte_walk_walk_to(pgdir, va, 1, alloc, &err);
            if (!pte)
                return err;
            if (!(*pte & PTE_V)) {
                *pte = PTE_SW_BUS;
                va += mib2;
                *startp = va;
                continue;
            }
            if (pte_walk_is_leaf(*pte, 1))
                return EEXIST;
            /* A table is there: mark its entries below. */
        } else if (op == PTE_OP_BAD) {
            /* Part of a region its level-one mark covers already: nothing to
             * split, since the pages are marked.
             */
            pte = pte_walk_walk_to(pgdir, va, 1, NULL, NULL);
            if (pte && pte_walk_is_mark(*pte)) {
                va = (va | (mib2 - 1)) + 1;
                *startp = va;
                continue;
            }
        }
        pte = pte_walk_walk_slot(pgdir, va, create ? alloc : NULL, &err);
        if (!pte && err == ENOENT && op == PTE_OP_UNMAP) {
            /* No table, but a level-one mark may cover va: an unmap clears it,
             * whole when the range covers its region, else by splitting it into
             * a table of marks. With no table to be had the mark stays and the
             * unmap fails (ENOMEM) here, so the rest of its region still faults
             * SIGBUS.
             */
            pte_t *l1 = pte_walk_walk_to(pgdir, va, 1, NULL, NULL);

            if (l1 && pte_walk_is_mark(*l1)) {
                if (whole) {
                    *l1 = 0;
                    va = (va | (mib2 - 1)) + 1;
                    *startp = va;
                    continue;
                }
                pte = pte_walk_walk_slot(pgdir, va, alloc, &err);
                if (!pte)
                    return err;
            }
        }
        if (!pte && (create || err == EEXIST))
            return err;
        /* The remaining slots in this level-zero table are contiguous. */
        size_t pages = (end - va - 1) / PGSIZE + 1;
        size_t slots = PXMASK + 1 - PX(0, va);
        if (pages > slots)
            pages = slots;
        if (pte && op != PTE_OP_PREALLOC) {
            for (size_t i = 0; i < pages; i++) {
                PTE_WALK_POISON_CHECK(&pte[i], pte[i]);
                if (op == PTE_OP_MAP) {
                    pte_t new = PA2PTE(*paddrp) | bits;
                    pte_t before =
                        pte_walk_prepare(&pte[i], new, va + i * PGSIZE);
                    if (!(bits & PTE_SW_TRK)) {
                        pte[i] = new;
                    } else {
                        pte_t old = __atomic_load_n(&pte[i], __ATOMIC_RELAXED);

                        /* A tracked page mapped again keeps its record. The
                         * fault handler may set PTE_D meanwhile, so the entry
                         * is replaced by a compare-and-swap that carries the
                         * bit as it stands.
                         */
                        do {
                            /* A break left the slot empty. Use the entry
                             * taken by the exchange, including a racing store.
                             */
                            pte_t prev = old ? old : before;

                            new = PA2PTE(*paddrp) | bits;
                            if ((prev & (PTE_V | PTE_SW_TRK)) &&
                                PTE2PA(prev) == *paddrp)
                                new = pte_walk_keep_dirty(new, prev);
                        } while (!__atomic_compare_exchange_n(
                            &pte[i], &old, new, 0, __ATOMIC_ACQ_REL,
                            __ATOMIC_RELAXED));
                    }
                    *paddrp += PGSIZE;
                    /* The same entry again changes nothing a hart holds. */
                    *changedp |= !(before & PTE_V) ? PTE_CHANGED_FILLED
                                 : before != new   ? PTE_CHANGED_VALID
                                                   : 0;
                    continue;
                } else if (op == PTE_OP_BAD || op == PTE_OP_UNMAP) {
                    /* Rewriting an invalid entry needs no TLB flush: no hart
                     * can hold a translation for it.
                     */
                    pte_t old = pte[i];

                    pte[i] = op == PTE_OP_BAD ? PTE_SW_BUS : 0;
                    if (!(old & PTE_V))
                        continue;
                } else if (pte[i] & (PTE_V | PTE_SW_TRK | PTE_SW_NONE)) {
                    /* A tracked entry keeps the dirty bit it has when the new
                     * value goes in: the fault handler may set it meanwhile.
                     */
                    pte_t cur = __atomic_load_n(&pte[i], __ATOMIC_RELAXED);

                    if (bits & PTE_SW_TRK) {
                        while (!__atomic_compare_exchange_n(
                            &pte[i], &cur,
                            pte_walk_keep_dirty((cur & ~PTE_FLAG_BITS) | bits,
                                                cur),
                            0, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED))
                            ;
                    } else {
                        pte[i] = (cur & ~PTE_FLAG_BITS) | bits;
                    }
                } else {
                    continue;
                }
                *changedp |= PTE_CHANGED_VALID;
            }
        }
        va += pages * PGSIZE;
        *startp = va;
    }
    return 0;
}

/* Zeroed tables taken before a manipulation's lock, for its walk to install
 * under it (cpu_pte_reserve_fill, cpu_pte_reserve_use). A manipulation covers
 * at most one 2 MiB region (PTE_OP_PREEMPT), which needs at most a level-one
 * and a level-zero table.
 */
#define PTE_RESERVE_MAX 2
struct pte_reserve {
    pte_t table[PTE_RESERVE_MAX];
    unsigned n;
};

/* pte_walk_tables_needed — at most how many tables pte_walk_manip_pages would
 * create through alloc for op over the pages that start between start and end,
 * as the tables stand now: a level-one table for each 1 GiB region with none,
 * and a level-zero table for each 2 MiB region with none, except where BAD
 * marks a whole empty region at level one, or where UNMAP only clears a
 * level-one mark that covers its region whole. UNMAP and SPLITMARK need one
 * only to split a mark they cover in part; PROT never needs one. A caller that
 * hands alloc this many tables, reserved beforehand, never sees it fail. An
 * overestimate is harmless. BAD over part of a region its level-one mark covers
 * creates nothing, as the walk skips it.
 */
static inline unsigned pte_walk_tables_needed(pagetable_t pgdir,
                                              enum pte_op op,
                                              uintptr_t start,
                                              uintptr_t end)
{
    const uintptr_t mib2 = (uintptr_t) pte_walk_leaf_size(1);
    int create = op == PTE_OP_MAP || op == PTE_OP_BAD || op == PTE_OP_PREALLOC;
    unsigned n = 0;
    const uintptr_t va0 = start & ~(uintptr_t) (PGSIZE - 1);
    uintptr_t va = va0;

    if (!create && op != PTE_OP_UNMAP && op != PTE_OP_SPLITMARK)
        return 0;
    /* va >= va0: a step past the top of the address space wraps to 0. */
    while (va < end && va >= va0) {
        int whole = !(va & (mib2 - 1)) && end - va > mib2 - PGSIZE;
        pte_t l2 = pgdir[PX(2, va)];
        pte_t l1 = 0;

        if (l2 & PTE_V) {
            if (pte_walk_is_leaf(l2, 2))
                break; /* the walk stops there with EEXIST */
            l1 = ((pagetable_t) PA_TO_VA(PTE2PA(l2)))[PX(1, va)];
        } else if (create &&
                   (!(va & (pte_walk_leaf_size(2) - 1)) || va == va0)) {
            n++; /* a level-one table for this 1 GiB region */
        }
        if (create) {
            if (!(l1 & PTE_V) &&
                !(op == PTE_OP_BAD && (whole || pte_walk_is_mark(l1))))
                n++;
        } else if (!whole && pte_walk_is_mark(l1)) {
            n++;
        }
        va = (va | (mib2 - 1)) + 1;
    }
    return n;
}

/* PROT_NONE clears PTE_V but keeps the page and its EL0 access bit. */
static inline int pte_walk_is_user_page(pte_t e)
{
    return (e & (PTE_V | PTE_SW_NONE)) && (e & (1UL << 6));
}

/* pte_walk_track_slot — a tracked level-zero entry, including PROT_NONE.
 * PROT_NONE clears validity but keeps the physical address and dirty record.
 */
static inline pte_t *pte_walk_track_slot(pagetable_t pgdir,
                                         uintptr_t va,
                                         pte_t *ep)
{
    const pte_t want = PTE_SW_TRK;
    pte_t *pte = pte_walk_walk_slot(pgdir, va, NULL, NULL);
    pte_t e;

    if (!pte)
        return NULL;
    e = *pte;
    PTE_WALK_POISON_CHECK(pte, e);
    if ((e & want) != want)
        return NULL;
    *ep = e;
    return pte;
}

/* pte_walk_peek_pages — as pte_walk_clean_pages, and leave the entries alone.
 */
static inline void pte_walk_peek_pages(pagetable_t pgdir,
                                       uintptr_t start,
                                       uintptr_t end,
                                       uint64_t *dirtyp)
{
    *dirtyp = 0;
    for (uintptr_t va = start; va < end && va >= start; va += PGSIZE) {
        pte_t e;
        pte_t *pte = pte_walk_track_slot(pgdir, va, &e);

        if (pte && (e & PTE_D))
            *dirtyp |= 1UL << ((va - start) / PGSIZE);
    }
}

/* pte_walk_clean_pages — clear PTE_D of the tracked leaves of [start, end) and
 * set, in *dirtyp, bit n for the page start + n * PGSIZE that had it set. The
 * range is at most 64 pages, the width of the map.
 *
 * Returns 1 if an entry was changed, so that a hart may hold the old one and
 * needs a flush, else 0.
 */
static inline int pte_walk_clean_pages(pagetable_t pgdir,
                                       uintptr_t start,
                                       uintptr_t end,
                                       uint64_t *dirtyp)
{
    int changed = 0;

    *dirtyp = 0;
    for (uintptr_t va = start; va < end && va >= start; va += PGSIZE) {
        pte_t e;
        pte_t *pte = pte_walk_track_slot(pgdir, va, &e);

        if (!pte || !(e & PTE_D))
            continue;
        pte_t old;
        do {
            old = e;
        } while (
            !__atomic_compare_exchange_n(pte, &e, (e & ~PTE_D) | (1UL << 7), 0,
                                         __ATOMIC_ACQ_REL, __ATOMIC_RELAXED));
        if (!(old & PTE_D))
            continue;
        *dirtyp |= 1UL << ((va - start) / PGSIZE);
        changed = 1;
    }
    return changed;
}

/* pte_walk_harvest_pages — remove the tracked leaves of [start, end) and set,
 * in *dirtyp, bit n for the page start + n * PGSIZE whose entry had PTE_D set
 * when it was taken out.
 *
 * Returns 1 if an entry was removed.
 */
static inline int pte_walk_harvest_pages(pagetable_t pgdir,
                                         uintptr_t start,
                                         uintptr_t end,
                                         uint64_t *dirtyp)
{
    int changed = 0;

    *dirtyp = 0;
    for (uintptr_t va = start; va < end && va >= start; va += PGSIZE) {
        pte_t e;
        pte_t *pte = pte_walk_track_slot(pgdir, va, &e);

        if (!pte)
            continue;
        e = __atomic_exchange_n(pte, (pte_t) 0, __ATOMIC_ACQ_REL);
        if (e & PTE_D)
            *dirtyp |= 1UL << ((va - start) / PGSIZE);
        changed = 1;
    }
    return changed;
}

/* pte_walk_past_end — whether va lies on a page marked PTE_SW_BUS: part of a
 * mapping, but past the end of the object it maps. The mark sits in the first
 * invalid entry of the walk, at level zero or, for a whole 2 MiB region, at
 * level one; a superpage or an unmarked invalid entry says no.
 */
static inline int pte_walk_past_end(pagetable_t pgdir, uintptr_t va)
{
    for (int level = 2; level >= 0; level--) {
        pte_t e = pgdir[PX(level, va)];

        PTE_WALK_POISON_CHECK(&pgdir[PX(level, va)], e);
        if (!(e & PTE_V))
            return (e & PTE_SW_BUS) != 0;
        if (pte_walk_is_leaf(e, level))
            return 0;
        pgdir = (pagetable_t) PA_TO_VA(PTE2PA(e));
    }
    return 0;
}

/* Kernel entry point for pte_walk_lookup_leaf (arch/riscv/cpu-pte.c). */
pte_t *cpu_pte_lookup(pagetable_t pgdir,
                      uintptr_t vaddr,
                      int *levelp,
                      pte_t *ep);

#endif /* RTMUX_AARCH64_PTE_WALK_H */
