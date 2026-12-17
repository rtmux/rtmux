/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Sv39 walks and leaf arithmetic (L0 4 KiB, L1 2 MiB, L2 1 GiB), header-only so
 * the host unit test runs the kernel's own code. Tables are read through
 * PA_TO_VA; a host test defines its own.
 */

#ifndef _RISCV_SV39_LOOKUP_H
#define _RISCV_SV39_LOOKUP_H

#include <errno.h>
#include <stddef.h>
#include <stdint.h>
#include <cpu-paging.h>
#include "pte-op.h"

/* CONFIG_DEBUG_POISON_FREE fills a freed table with PTE_POISON; every walker
 * checks each entry, so a walk through a freed table crashes naming it.
 */
#define PTE_POISON 0x6b6b6b6b6b6b6b6bUL
#if defined(CONFIG_DEBUG_POISON_FREE) && defined(KERNEL_INTERNAL)
#define SV39_POISON_CHECKS 1
#endif
#ifdef SV39_POISON_CHECKS
void __attribute__((noreturn)) sv39_poison_hit(const pte_t *slot);
#define SV39_POISON_CHECK(slot, e)      \
    do {                                \
        if ((e) == PTE_POISON)          \
            sv39_poison_hit(slot);      \
    } while (0)
#else
#define SV39_POISON_CHECK(slot, e) ((void) 0)
#endif

static inline uint64_t sv39_leaf_size(int level)
{
    return (uint64_t) 1 << PXSHIFT(level);
}

static inline int sv39_is_leaf(pte_t e)
{
    return (e & (PTE_R | PTE_W | PTE_X)) != 0;
}

/* The hardware faults on W without R and on a misaligned superpage PPN. */
static inline int sv39_leaf_ok(pte_t e, int level)
{
    return (e & (PTE_R | PTE_W)) != PTE_W &&
           !(PTE2PA(e) & (sv39_leaf_size(level) - 1));
}

/* PA of va under leaf pte at level; *lenp gets the bytes to the leaf's end. */
static inline uint64_t sv39_leaf_paddr(pte_t pte,
                                       int level,
                                       uintptr_t va,
                                       size_t *lenp)
{
    uint64_t size = sv39_leaf_size(level);
    uint64_t off = va & (size - 1);

    if (lenp)
        *lenp = (size_t) (size - off);
    return PTE2PA(pte) | off;
}

/* Read-only walk: the leaf mapping va, or NULL if none or one the hardware
 * faults on; *levelp and *ep get its level and value. The entry can change
 * after the walk, so act on *ep, not a reread.
 */
static inline pte_t *sv39_lookup_leaf(pagetable_t pgdir,
                                      uintptr_t va,
                                      int *levelp,
                                      pte_t *ep)
{
    for (int level = 2; level >= 0; level--) {
        pte_t *pte = &pgdir[PX(level, va)];
        pte_t e = *pte; /* one load: the checks and the descent agree */

        SV39_POISON_CHECK(pte, e);
        if (!(e & PTE_V))
            return NULL;
        if (sv39_is_leaf(e)) {
            if (!sv39_leaf_ok(e, level))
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

/* An invalid entry marked PTE_SW_BUS: past the end of its object (SIGBUS). */
static inline int sv39_is_mark(pte_t e)
{
    return (e & (PTE_V | PTE_SW_BUS)) == PTE_SW_BUS;
}

/* The PTE linking a new zeroed table, or 0 when none can be had. */
typedef pte_t (*sv39_alloc_fn)(void);

/* The (possibly invalid) entry at level target (1 or 0) for va, or NULL with
 * *errp: ENOENT for a missing table with no alloc, ENOMEM when alloc fails,
 * EEXIST at a covering superpage. A table created under a PTE_SW_BUS mark
 * starts fully marked, so splitting keeps the mark on untouched pages.
 */
static inline pte_t *sv39_walk_to(pagetable_t pgdir,
                                  uintptr_t va,
                                  int target,
                                  sv39_alloc_fn alloc,
                                  int *errp)
{
    for (int level = 2; level > target; level--) {
        pte_t *pte = &pgdir[PX(level, va)];
        pte_t e = *pte; /* one load: the checks and the descent agree */

        SV39_POISON_CHECK(pte, e);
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
             * (sv39_past_end) that sees the link must see them.
             */
            __atomic_store_n(pte, t, __ATOMIC_RELEASE);
            e = t;
        } else if (sv39_is_leaf(e)) {
            if (errp)
                *errp = EEXIST;
            return NULL;
        }
        pgdir = (pagetable_t) PA_TO_VA(PTE2PA(e));
    }
    pte_t *slot = &pgdir[PX(target, va)];

    SV39_POISON_CHECK(slot, *slot);
    return slot;
}

static inline pte_t *sv39_walk_slot(pagetable_t pgdir,
                                    uintptr_t va,
                                    sv39_alloc_fn alloc,
                                    int *errp)
{
    return sv39_walk_to(pgdir, va, 0, alloc, errp);
}

/* Apply op to the 4 KiB pages starting in [*startp, end). MAP, PREALLOC and BAD
 * create tables (ENOMEM; EEXIST over a superpage); UNMAP and PROT skip a
 * missing table but report EEXIST, as neither can act on part of a superpage.
 * PROT keeps the PPN and attribute bits and replaces bits 0..9. BAD writes the
 * PTE_SW_BUS mark (a whole empty 2 MiB region at level one); UNMAP clears it at
 * either level, splitting a level-one mark covered in part, as SPLITMARK alone
 * does; PROT leaves it.
 *
 * *startp (and *paddrp for MAP) track progress, so on error a caller can undo
 * [first, *startp). *changedp gets SV39_CHANGED_VALID when a valid translation
 * was replaced (a hart may cache it), SV39_CHANGED_FILLED when a MAP filled an
 * invalid one.
 */
#define SV39_CHANGED_VALID 1
#define SV39_CHANGED_FILLED 2
static inline int sv39_manip_pages(pagetable_t pgdir,
                                   enum pte_op op,
                                   uintptr_t *startp,
                                   uintptr_t end,
                                   uint64_t *paddrp,
                                   uint64_t bits,
                                   sv39_alloc_fn alloc,
                                   int *changedp)
{
    int create = op == PTE_OP_MAP || op == PTE_OP_BAD || op == PTE_OP_PREALLOC;

    const uintptr_t mib2 = (uintptr_t) sv39_leaf_size(1);
    const uintptr_t va0 = *startp;
    uintptr_t va = va0;
    /* va >= va0: a step past the top of the address space wraps to 0. */
    while (va < end && va >= va0) {
        /* Whole whether end is one past the range or its last byte. */
        int whole = !(va & (mib2 - 1)) && end - va > mib2 - PGSIZE;
        int err = 0;
        pte_t *pte;

        if (op == PTE_OP_SPLITMARK) {
            pte_t *l1 = sv39_walk_to(pgdir, va, 1, NULL, NULL);

            if (!whole && l1 && sv39_is_mark(*l1) &&
                !sv39_walk_slot(pgdir, va, alloc, &err))
                return err;
            va = (va | (mib2 - 1)) + 1;
            *startp = va;
            continue;
        }

        /* BAD over a whole empty 2 MiB region: one level-one mark, no table. */
        if (op == PTE_OP_BAD && whole) {
            pte = sv39_walk_to(pgdir, va, 1, alloc, &err);
            if (!pte)
                return err;
            if (!(*pte & PTE_V)) {
                *pte = PTE_SW_BUS;
                va += mib2;
                *startp = va;
                continue;
            }
            if (sv39_is_leaf(*pte))
                return EEXIST;
        } else if (op == PTE_OP_BAD) {
            /* Already covered by a level-one mark. */
            pte = sv39_walk_to(pgdir, va, 1, NULL, NULL);
            if (pte && sv39_is_mark(*pte)) {
                va = (va | (mib2 - 1)) + 1;
                *startp = va;
                continue;
            }
        }
        pte = sv39_walk_slot(pgdir, va, create ? alloc : NULL, &err);
        if (!pte && err == ENOENT && op == PTE_OP_UNMAP) {
            /* A level-one mark: clear it whole, or split it into a table of
             * marks (ENOMEM leaves it, so the region still faults SIGBUS).
             */
            pte_t *l1 = sv39_walk_to(pgdir, va, 1, NULL, NULL);

            if (l1 && sv39_is_mark(*l1)) {
                if (whole) {
                    *l1 = 0;
                    va = (va | (mib2 - 1)) + 1;
                    *startp = va;
                    continue;
                }
                pte = sv39_walk_slot(pgdir, va, alloc, &err);
                if (!pte)
                    return err;
            }
        }
        if (!pte && (create || err == EEXIST))
            return err;
        size_t pages = (end - va - 1) / PGSIZE + 1;
        size_t slots = PXMASK + 1 - PX(0, va);
        if (pages > slots)
            pages = slots;
        if (pte && op != PTE_OP_PREALLOC) {
            for (size_t i = 0; i < pages; i++) {
                SV39_POISON_CHECK(&pte[i], pte[i]);
                if (op == PTE_OP_MAP) {
                    pte_t old = __atomic_load_n(&pte[i], __ATOMIC_RELAXED);
                    pte_t new;

                    new = PA2PTE(*paddrp) | bits;
                    if (!(bits & PTE_SW_TRK)) {
                        pte[i] = new;
                    } else {
                        /* A tracked page mapped again keeps its PTE_D, which
                         * the fault handler may set meanwhile: CAS.
                         */
                        do {
                            new = PA2PTE(*paddrp) | bits;
                            if ((old & PTE_V) && PTE2PA(old) == *paddrp)
                                new |= old & PTE_D;
                        } while (!__atomic_compare_exchange_n(
                            &pte[i], &old, new, 0, __ATOMIC_ACQ_REL,
                            __ATOMIC_RELAXED));
                    }
                    *paddrp += PGSIZE;
                    *changedp |= !(old & PTE_V)  ? SV39_CHANGED_FILLED
                                 : old != new ? SV39_CHANGED_VALID
                                                 : 0;
                    continue;
                } else if (op == PTE_OP_BAD || op == PTE_OP_UNMAP) {
                    /* An invalid entry rewritten needs no TLB flush. */
                    pte_t old = pte[i];

                    pte[i] = op == PTE_OP_BAD ? PTE_SW_BUS : 0;
                    if (!(old & PTE_V))
                        continue;
                } else if (pte[i] & PTE_V) {
                    /* A tracked entry keeps PTE_D, set concurrently: CAS. */
                    pte_t cur = __atomic_load_n(&pte[i], __ATOMIC_RELAXED);

                    if (bits & PTE_SW_TRK) {
                        while (!__atomic_compare_exchange_n(
                            &pte[i], &cur, (cur & ~PTE_FLAG_BITS) | bits |
                                               (cur & PTE_D),
                            0, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED))
                            ;
                    } else {
                        pte[i] = (cur & ~PTE_FLAG_BITS) | bits;
                    }
                } else {
                    continue;
                }
                *changedp |= SV39_CHANGED_VALID;
            }
        }
        va += pages * PGSIZE;
        *startp = va;
    }
    return 0;
}

/* Tables taken before a manipulation's lock for its walk to install. One
 * covers at most one 2 MiB region (PTE_OP_PREEMPT): a level-one and a
 * level-zero table.
 */
#define PTE_RESERVE_MAX 2
struct pte_reserve {
    pte_t table[PTE_RESERVE_MAX];
    unsigned n;
};

/* An upper bound on the tables sv39_manip_pages would create for op over
 * [start, end) as the tables stand: reserving this many means alloc never
 * fails. UNMAP and SPLITMARK need one only to split a mark covered in part.
 */
static inline unsigned sv39_tables_needed(pagetable_t pgdir,
                                          enum pte_op op,
                                          uintptr_t start,
                                          uintptr_t end)
{
    const uintptr_t mib2 = (uintptr_t) sv39_leaf_size(1);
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
            if (sv39_is_leaf(l2))
                break; /* the walk stops there with EEXIST */
            l1 = ((pagetable_t) PA_TO_VA(PTE2PA(l2)))[PX(1, va)];
        } else if (create && (!(va & (sv39_leaf_size(2) - 1)) || va == va0)) {
            n++; /* a level-one table for this 1 GiB region */
        }
        if (create) {
            if (!(l1 & PTE_V) &&
                !(op == PTE_OP_BAD && (whole || sv39_is_mark(l1))))
                n++;
        } else if (!whole && sv39_is_mark(l1)) {
            n++;
        }
        va = (va | (mib2 - 1)) + 1;
    }
    return n;
}

/* The level-0 entry for va if valid, user and PTE_SW_TRK (any R/W/X: a
 * PROT_NONE page still holds its dirty bit), else NULL.
 */
static inline pte_t *sv39_track_slot(pagetable_t pgdir, uintptr_t va, pte_t *ep)
{
    const pte_t want = PTE_V | PTE_U | PTE_SW_TRK;
    pte_t *pte = sv39_walk_slot(pgdir, va, NULL, NULL);
    pte_t e;

    if (!pte)
        return NULL;
    e = *pte;
    SV39_POISON_CHECK(pte, e);
    if ((e & want) != want)
        return NULL;
    *ep = e;
    return pte;
}

/* As sv39_clean_pages, leaving the entries alone. */
static inline void sv39_peek_pages(pagetable_t pgdir,
                                   uintptr_t start,
                                   uintptr_t end,
                                   uint64_t *dirtyp)
{
    *dirtyp = 0;
    for (uintptr_t va = start; va < end && va >= start; va += PGSIZE) {
        pte_t e;
        pte_t *pte = sv39_track_slot(pgdir, va, &e);

        if (pte && (e & PTE_D))
            *dirtyp |= 1UL << ((va - start) / PGSIZE);
    }
}

/* Clear PTE_D of the tracked leaves of [start, end) (at most 64 pages), setting
 * bit n of *dirtyp for page n that had it. Returns 1 if a flush is needed.
 */
static inline int sv39_clean_pages(pagetable_t pgdir,
                                   uintptr_t start,
                                   uintptr_t end,
                                   uint64_t *dirtyp)
{
    int changed = 0;

    *dirtyp = 0;
    for (uintptr_t va = start; va < end && va >= start; va += PGSIZE) {
        pte_t e;
        pte_t *pte = sv39_track_slot(pgdir, va, &e);

        if (!pte || !(e & PTE_D))
            continue;
        __atomic_fetch_and(pte, ~PTE_D, __ATOMIC_ACQ_REL);
        *dirtyp |= 1UL << ((va - start) / PGSIZE);
        changed = 1;
    }
    return changed;
}

/* Remove the tracked leaves of [start, end), recording PTE_D as clean_pages. */
static inline int sv39_harvest_pages(pagetable_t pgdir,
                                     uintptr_t start,
                                     uintptr_t end,
                                     uint64_t *dirtyp)
{
    int changed = 0;

    *dirtyp = 0;
    for (uintptr_t va = start; va < end && va >= start; va += PGSIZE) {
        pte_t e;
        pte_t *pte = sv39_track_slot(pgdir, va, &e);

        if (!pte)
            continue;
        e = __atomic_exchange_n(pte, (pte_t) 0, __ATOMIC_ACQ_REL);
        if (e & PTE_D)
            *dirtyp |= 1UL << ((va - start) / PGSIZE);
        changed = 1;
    }
    return changed;
}

/* Whether va's walk ends at a PTE_SW_BUS mark (level zero or one). */
static inline int sv39_past_end(pagetable_t pgdir, uintptr_t va)
{
    for (int level = 2; level >= 0; level--) {
        pte_t e = pgdir[PX(level, va)];

        SV39_POISON_CHECK(&pgdir[PX(level, va)], e);
        if (!(e & PTE_V))
            return (e & PTE_SW_BUS) != 0;
        if (sv39_is_leaf(e))
            return 0;
        pgdir = (pagetable_t) PA_TO_VA(PTE2PA(e));
    }
    return 0;
}

pte_t *cpu_pte_lookup(pagetable_t pgdir,
                      uintptr_t vaddr,
                      int *levelp,
                      pte_t *ep);

#endif /* _RISCV_SV39_LOOKUP_H */
