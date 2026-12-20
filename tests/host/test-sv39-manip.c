/*
 * Host-side tests for sv39_manip_pages, the loop behind cpu_pte_manipulate.
 *
 * Checks the error each operation reports (EEXIST over a superpage, ENOENT
 * swallowed for UNMAP and PROT, ENOMEM from the table allocator) and, for a
 * call that fails half way, that the progress it leaves is exact: the first
 * page not done and the frame it would have got. That progress is what lets
 * roottask's pte_map undo the pages a failed MAP already mapped. Table
 * "physical addresses" are host pointers, so PA_TO_VA is the identity.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>

#define PA_TO_VA(pa) ((void *) (uintptr_t) (pa))
#include <sv39-lookup.h>

#define MIB2 sv39_leaf_size(1)
#define LEAF_RW (PTE_V | PTE_R | PTE_W | PTE_A | PTE_D)
#define USER_RW (LEAF_RW | PTE_U)
#define PBMT_NC (1UL << 61) /* Svpbmt attribute bits, above the PPN */

#define CHECK(cond)                                                       \
    do {                                                                  \
        if (!(cond)) {                                                    \
            fprintf(stderr, "sv39-manip: %s:%d: %s\n", __func__, __LINE__, \
                    #cond);                                               \
            exit(1);                                                      \
        }                                                                 \
    } while (0)

static int allocs;
static int alloc_budget; /* tables test_alloc still hands out */

/* Allocator for the engine: a zeroed host table linked as the kernel links its
 * own, or 0 once the budget is spent (ENOMEM).
 */
static pte_t test_alloc(void)
{
    pagetable_t t;

    if (alloc_budget-- <= 0)
        return 0;
    t = aligned_alloc(PGSIZE, PGSIZE);
    CHECK(t);
    memset(t, 0, PGSIZE);
    allocs++;
    return PA2PTE((uintptr_t) t) | PTE_V;
}

static pagetable_t new_root(void)
{
    pagetable_t root = aligned_alloc(PGSIZE, PGSIZE);

    CHECK(root);
    memset(root, 0, PGSIZE);
    return root;
}

/* One engine call over pages [start, end), with the progress it leaves. */
struct run {
    uintptr_t start;
    uint64_t paddr;
    int changed;
    int err;
};

static struct run manip(pagetable_t root,
                        enum pte_op op,
                        uintptr_t start,
                        uintptr_t end,
                        uint64_t paddr,
                        uint64_t bits)
{
    struct run r = {.start = start, .paddr = paddr};

    r.err = sv39_manip_pages(root, op, &r.start, end, &r.paddr, bits,
                             test_alloc, &r.changed);
    return r;
}

static pte_t *slot(pagetable_t root, uintptr_t va)
{
    int err;

    return sv39_walk_slot(root, va, NULL, &err);
}

/* Make the L1 slot covering va a 2 MiB leaf; the tables above it must exist. */
static void plant_megapage(pagetable_t root, uintptr_t va)
{
    pagetable_t l1 = PA_TO_VA(PTE2PA(root[PX(2, va)]));

    l1[PX(1, va)] = PA2PTE(0x200000000UL) | LEAF_RW;
}

/* MAP with room for every table: the range is mapped and the progress is the
 * whole range.
 */
static void check_map_ok(void)
{
    pagetable_t root = new_root();
    uintptr_t va = 0x10000000UL;
    struct run r;

    alloc_budget = 8;
    r = manip(root, PTE_OP_MAP, va, va + 3 * PGSIZE, 0x80000000UL,
              USER_RW);
    CHECK(r.err == 0 && r.changed);
    CHECK(r.start == va + 3 * PGSIZE && r.paddr == 0x80003000UL);
    CHECK(*slot(root, va) == (PA2PTE(0x80000000UL) | USER_RW));
    CHECK(*slot(root, va + 2 * PGSIZE) == (PA2PTE(0x80002000UL) | USER_RW));
}

/* A MAP that runs into a 2 MiB leaf after two pages reports EEXIST and leaves
 * the progress at the leaf's first page, with those two pages mapped.
 */
static void check_map_over_superpage(void)
{
    pagetable_t root = new_root();
    uintptr_t leaf = 0x40600000UL;
    struct run r;
    int before;
    int err;

    alloc_budget = 8;
    /* The tables for the region below the leaf, then the leaf in the next L1
     * slot of the same L1 table.
     */
    r = manip(root, PTE_OP_PREALLOC, leaf - MIB2, leaf - MIB2 + PGSIZE, 0,
              0);
    CHECK(r.err == 0 && PX(2, leaf) == PX(2, leaf - MIB2));
    plant_megapage(root, leaf);
    CHECK(!sv39_walk_slot(root, leaf, NULL, &err) && err == EEXIST);

    before = allocs;
    r = manip(root, PTE_OP_MAP, leaf - 2 * PGSIZE, leaf + 2 * PGSIZE,
              0x80000000UL, USER_RW);
    CHECK(r.err == EEXIST);
    CHECK(r.start == leaf && r.paddr == 0x80002000UL && r.changed);
    CHECK(*slot(root, leaf - 2 * PGSIZE) == (PA2PTE(0x80000000UL) | USER_RW));
    CHECK(*slot(root, leaf - PGSIZE) == (PA2PTE(0x80001000UL) | USER_RW));
    CHECK(allocs == before); /* the leaf was never read as a table */

    /* Starting on the leaf itself: nothing done, nothing changed. */
    r = manip(root, PTE_OP_MAP, leaf, leaf + PGSIZE, 0x90000000UL,
              USER_RW);
    CHECK(r.err == EEXIST && r.start == leaf && r.paddr == 0x90000000UL);
    CHECK(!r.changed);
}

/* A 1 GiB leaf is reported the same way as a 2 MiB one. */
static void check_map_over_gigapage(void)
{
    pagetable_t root = new_root();
    struct run r;

    root[2] = PA2PTE(0x140000000UL) | LEAF_RW;
    alloc_budget = 8;
    r = manip(root, PTE_OP_MAP, 0x80001000UL, 0x80003000UL, 0x1000UL,
              USER_RW);
    CHECK(r.err == EEXIST && r.start == 0x80001000UL && !r.changed);
}

/* The allocator runs dry on the second 2 MiB region: ENOMEM, with every page of
 * the first region mapped and the progress at the first page of the second.
 */
static void check_map_enomem_midway(void)
{
    pagetable_t root = new_root();
    uintptr_t edge = 0x20200000UL;
    struct run r;

    alloc_budget = 2; /* L1 and the L0 below the edge, none for the next L0 */
    r = manip(root, PTE_OP_MAP, edge - 2 * PGSIZE, edge + 2 * PGSIZE,
              0x80000000UL, USER_RW);
    CHECK(r.err == ENOMEM);
    CHECK(r.start == edge && r.paddr == 0x80002000UL && r.changed);
    CHECK(*slot(root, edge - PGSIZE) == (PA2PTE(0x80001000UL) | USER_RW));
    CHECK(!slot(root, edge)); /* no table: the walk ends with ENOENT */

    /* No table at all for the first page: ENOMEM with no progress. */
    alloc_budget = 0;
    r = manip(root, PTE_OP_MAP, 0x50000000UL, 0x50001000UL, 0x1000UL,
              USER_RW);
    CHECK(r.err == ENOMEM && r.start == 0x50000000UL && r.paddr == 0x1000UL);
    CHECK(!r.changed);
}

/* PREALLOC reports what the walk does and writes no leaf. */
static void check_prealloc(void)
{
    pagetable_t root = new_root();
    uintptr_t va = 0x30000000UL;
    struct run r;

    alloc_budget = 1; /* L1 only: the L0 for the first page fails */
    r = manip(root, PTE_OP_PREALLOC, va, va + PGSIZE, 0, 0);
    CHECK(r.err == ENOMEM && r.start == va && !r.changed);
    alloc_budget = 4;
    r = manip(root, PTE_OP_PREALLOC, va, va + 2 * PGSIZE, 0, 0);
    CHECK(r.err == 0 && r.start == va + 2 * PGSIZE && !r.changed);
    CHECK(slot(root, va) && !*slot(root, va));
}

/* What a write reports: a MAP into empty slots only SV39_CHANGED_FILLED (no
 * hart can hold a translation to flush), a MAP over a mapped page and a PROT of
 * one SV39_CHANGED_VALID.
 */
static void check_changed_kinds(void)
{
    pagetable_t root = new_root();
    uintptr_t va = 0x10000000UL;
    struct run r;

    alloc_budget = 8;
    r = manip(root, PTE_OP_MAP, va, va + 2 * PGSIZE, 0x80000000UL, USER_RW);
    CHECK(r.err == 0 && r.changed == SV39_CHANGED_FILLED);
    r = manip(root, PTE_OP_MAP, va + PGSIZE, va + 3 * PGSIZE, 0x80004000UL,
              USER_RW);
    CHECK(r.err == 0 &&
          r.changed == (SV39_CHANGED_VALID | SV39_CHANGED_FILLED));
    r = manip(root, PTE_OP_PROT, va, va + PGSIZE, 0,
              PTE_V | PTE_A | PTE_R | PTE_U);
    CHECK(r.err == 0 && r.changed == SV39_CHANGED_VALID);
}

/* UNMAP and PROT: a missing table is not an error, a valid leaf is changed, an
 * invalid one is left alone, and a superpage is EEXIST.
 */
static void check_unmap_prot(void)
{
    pagetable_t root = new_root();
    uintptr_t va = 0x10000000UL;
    uintptr_t leaf = 0x40400000UL;
    struct run r;
    pte_t *p;
    int before;

    alloc_budget = 8;
    (void) manip(root, PTE_OP_MAP, va, va + 2 * PGSIZE, 0x80000000UL,
                 USER_RW);
    before = allocs;

    /* Over a hole (no table): success, nothing changed, nothing allocated. */
    r = manip(root, PTE_OP_UNMAP, 0x70000000UL, 0x70003000UL, 0, 0);
    CHECK(r.err == 0 && r.start == 0x70003000UL && !r.changed);
    r = manip(root, PTE_OP_PROT, 0x70000000UL, 0x70003000UL, 0, USER_RW);
    CHECK(r.err == 0 && !r.changed && allocs == before);

    /* PROT keeps the frame and the Svpbmt bits, swaps the flag bits. */
    p = slot(root, va);
    *p |= PBMT_NC;
    r = manip(root, PTE_OP_PROT, va, va + PGSIZE, 0,
              PTE_V | PTE_A | PTE_R | PTE_U);
    CHECK(r.err == 0 && r.changed);
    CHECK(*p == (PA2PTE(0x80000000UL) | PBMT_NC | PTE_V | PTE_A | PTE_R |
                 PTE_U));
    CHECK(PTE2PA(*p) == 0x80000000UL);

    /* UNMAP clears both pages; the second pass finds them invalid. */
    r = manip(root, PTE_OP_UNMAP, va, va + 2 * PGSIZE, 0, 0);
    CHECK(r.err == 0 && r.changed && !*slot(root, va) &&
          !*slot(root, va + PGSIZE));
    r = manip(root, PTE_OP_UNMAP, va, va + 2 * PGSIZE, 0, 0);
    CHECK(r.err == 0 && !r.changed);

    /* Over a 2 MiB leaf: EEXIST at its first page, the page before it done. */
    (void) manip(root, PTE_OP_MAP, leaf - PGSIZE, leaf, 0x80000000UL,
                 USER_RW);
    plant_megapage(root, leaf);
    r = manip(root, PTE_OP_UNMAP, leaf - PGSIZE, leaf + PGSIZE, 0, 0);
    CHECK(r.err == EEXIST && r.start == leaf && r.changed);
    CHECK(!*slot(root, leaf - PGSIZE));
    r = manip(root, PTE_OP_PROT, leaf, leaf + PGSIZE, 0, USER_RW);
    CHECK(r.err == EEXIST && r.start == leaf && !r.changed);
}

/* BAD marks pages past the end of their object: it writes the invalid
 * PTE_SW_BUS mark over an empty slot or a valid leaf, creating tables like MAP.
 * sv39_past_end sees only that mark; PROT leaves it as it is, UNMAP and a later
 * MAP replace it.
 */
static void check_bad_mark(void)
{
    pagetable_t root = new_root();
    uintptr_t va = 0x20000000UL;
    struct run r;

    alloc_budget = 8;
    r = manip(root, PTE_OP_MAP, va, va + PGSIZE, 0x80000000UL, USER_RW);
    CHECK(r.err == 0);
    CHECK(!sv39_past_end(root, va) && !sv39_past_end(root, va + PGSIZE));

    /* Over the mapped page and the empty one after it. */
    r = manip(root, PTE_OP_BAD, va, va + 2 * PGSIZE, 0, 0);
    CHECK(r.err == 0 && r.changed && r.start == va + 2 * PGSIZE);
    CHECK(*slot(root, va) == PTE_SW_BUS && *slot(root, va + PGSIZE) == PTE_SW_BUS);
    CHECK(sv39_past_end(root, va) && sv39_past_end(root, va + PGSIZE + 8));
    CHECK(!sv39_lookup_leaf(root, va, NULL, NULL));
    CHECK(!sv39_past_end(root, va + 2 * PGSIZE)); /* empty slot */
    CHECK(!sv39_past_end(root, 0x60000000UL));    /* no table */

    /* PROT does not make a marked page valid. */
    r = manip(root, PTE_OP_PROT, va, va + 2 * PGSIZE, 0, USER_RW);
    CHECK(r.err == 0 && !r.changed && *slot(root, va) == PTE_SW_BUS);

    /* MAP over the mark: an ordinary page again. */
    r = manip(root, PTE_OP_MAP, va + PGSIZE, va + 2 * PGSIZE, 0x90000000UL, USER_RW);
    CHECK(r.err == 0 && *slot(root, va + PGSIZE) == (PA2PTE(0x90000000UL) | USER_RW));
    CHECK(!sv39_past_end(root, va + PGSIZE));

    /* UNMAP clears the mark: an unmapped page is SIGSEGV, not SIGBUS. */
    r = manip(root, PTE_OP_UNMAP, va, va + 2 * PGSIZE, 0, 0);
    CHECK(r.err == 0 && r.changed && !*slot(root, va) && !*slot(root, va + PGSIZE));
    CHECK(!sv39_past_end(root, va));

    /* Marking or clearing an invalid slot changes no translation: no flush. */
    r = manip(root, PTE_OP_BAD, va, va + PGSIZE, 0, 0);
    CHECK(r.err == 0 && !r.changed && sv39_past_end(root, va));
    r = manip(root, PTE_OP_UNMAP, va, va + PGSIZE, 0, 0);
    CHECK(r.err == 0 && !r.changed && !*slot(root, va));

    /* With no table, BAD has to make one, and reports ENOMEM if it cannot. */
    alloc_budget = 0;
    r = manip(root, PTE_OP_BAD, 0x50000000UL, 0x50001000UL, 0, 0);
    CHECK(r.err == ENOMEM && !r.changed);
}

/* BAD over whole 2 MiB regions marks their level-one slots and makes no
 * level-zero table: at most one table per 2 MiB. Every other operation keeps
 * the mark on the pages it does not touch.
 */
static void check_bad_mark_coarse(void)
{
    pagetable_t root = new_root();
    uintptr_t gib = 0x80000000UL; /* L2 slot 2 */
    uintptr_t va = 0x40000000UL;  /* L2 slot 1 */
    pagetable_t l1;
    struct run r;
    int before;

    /* A whole gigabyte: one level-one table, no level-zero table. */
    alloc_budget = 8;
    before = allocs;
    r = manip(root, PTE_OP_BAD, gib, gib + sv39_leaf_size(2), 0, 0);
    CHECK(r.err == 0 && !r.changed && allocs == before + 1);
    CHECK(sv39_past_end(root, gib) && sv39_past_end(root, gib + sv39_leaf_size(2) - 1));
    CHECK(!sv39_lookup_leaf(root, gib + 12345, NULL, NULL));

    /* 2 MiB and two pages: the level-one table, and one level-zero table for
     * the two pages past the whole region.
     */
    before = allocs;
    r = manip(root, PTE_OP_BAD, va, va + MIB2 + 2 * PGSIZE, 0, 0);
    CHECK(r.err == 0 && r.start == va + MIB2 + 2 * PGSIZE && allocs == before + 2);
    l1 = PA_TO_VA(PTE2PA(root[PX(2, va)]));
    CHECK(l1[PX(1, va)] == PTE_SW_BUS);
    CHECK(sv39_past_end(root, va) && sv39_past_end(root, va + MIB2 - 1) &&
          sv39_past_end(root, va + MIB2 + PGSIZE) && !sv39_past_end(root, va + MIB2 + 2 * PGSIZE));

    /* BAD over part of a marked region changes nothing and makes no table. */
    before = allocs;
    r = manip(root, PTE_OP_BAD, va + 3 * PGSIZE, va + 9 * PGSIZE, 0, 0);
    CHECK(r.err == 0 && !r.changed && allocs == before && l1[PX(1, va)] == PTE_SW_BUS);

    /* PROT does nothing to a mark. */
    r = manip(root, PTE_OP_PROT, va, va + MIB2, 0, USER_RW);
    CHECK(r.err == 0 && !r.changed && l1[PX(1, va)] == PTE_SW_BUS);

    /* MAP one page inside the marked region: the mark is split into a table
     * of marks, and only that page changes.
     */
    before = allocs;
    r = manip(root, PTE_OP_MAP, va + 5 * PGSIZE, va + 6 * PGSIZE, 0x90000000UL, USER_RW);
    CHECK(r.err == 0 && allocs == before + 1 && (l1[PX(1, va)] & PTE_V));
    CHECK(*slot(root, va + 5 * PGSIZE) == (PA2PTE(0x90000000UL) | USER_RW));
    CHECK(sv39_past_end(root, va + 4 * PGSIZE) && sv39_past_end(root, va + 6 * PGSIZE) &&
          sv39_past_end(root, va + MIB2 - PGSIZE));

    /* UNMAP of a whole marked region clears its level-one mark. */
    r = manip(root, PTE_OP_UNMAP, gib, gib + MIB2, 0, 0);
    l1 = PA_TO_VA(PTE2PA(root[PX(2, gib)]));
    CHECK(r.err == 0 && !l1[PX(1, gib)] && !sv39_past_end(root, gib) &&
          sv39_past_end(root, gib + MIB2));

    /* UNMAP of part of one splits it: the page goes, its neighbours keep the
     * mark.
     */
    before = allocs;
    r = manip(root, PTE_OP_UNMAP, gib + MIB2 + PGSIZE, gib + MIB2 + 2 * PGSIZE, 0, 0);
    CHECK(r.err == 0 && allocs == before + 1);
    CHECK(!sv39_past_end(root, gib + MIB2 + PGSIZE) && !*slot(root, gib + MIB2 + PGSIZE));
    CHECK(sv39_past_end(root, gib + MIB2) && sv39_past_end(root, gib + MIB2 + 2 * PGSIZE));

    /* The split needs one table, and an unmap of a whole marked region none. */
    CHECK(sv39_tables_needed(root, PTE_OP_UNMAP, gib + 2 * MIB2 + PGSIZE,
                             gib + 2 * MIB2 + 2 * PGSIZE) == 1);
    CHECK(sv39_tables_needed(root, PTE_OP_UNMAP, gib + 2 * MIB2,
                             gib + 3 * MIB2) == 0);
    CHECK(sv39_tables_needed(root, PTE_OP_PROT, gib + 2 * MIB2 + PGSIZE,
                             gib + 2 * MIB2 + 2 * PGSIZE) == 0);

    /* With no table for the split, the unmap fails and the mark stays: the
     * page it named still faults SIGBUS, and nothing was done.
     */
    alloc_budget = 0;
    r = manip(root, PTE_OP_UNMAP, gib + 2 * MIB2 + PGSIZE, gib + 2 * MIB2 + 2 * PGSIZE, 0, 0);
    CHECK(r.err == ENOMEM && r.start == gib + 2 * MIB2 + PGSIZE && !r.changed);
    CHECK(l1[PX(1, gib + 2 * MIB2)] == PTE_SW_BUS &&
          sv39_past_end(root, gib + 2 * MIB2 + PGSIZE));
    CHECK(sv39_past_end(root, gib + 3 * MIB2));
}

/* sv39_tables_needed counts what a creating call allocates: run each op with an
 * unlimited allocator and compare.
 */
static void check_tables_needed(void)
{
    pagetable_t root = new_root();
    uintptr_t gib = (uintptr_t) sv39_leaf_size(2);
    uintptr_t va = 3 * gib - MIB2 - 2 * PGSIZE; /* across a 1 GiB boundary */
    unsigned want;
    int before;
    struct run r;

    alloc_budget = 1 << 20;
    want = sv39_tables_needed(root, PTE_OP_PREALLOC, va, va + MIB2 + 4 * PGSIZE);
    before = allocs;
    r = manip(root, PTE_OP_PREALLOC, va, va + MIB2 + 4 * PGSIZE, 0, 0);
    CHECK(r.err == 0 && want == (unsigned) (allocs - before) && want == 5);
    CHECK(sv39_tables_needed(root, PTE_OP_MAP, va, va + MIB2 + 4 * PGSIZE) == 0);

    /* BAD over a whole empty region marks it at level one. */
    va = 4 * gib;
    want = sv39_tables_needed(root, PTE_OP_BAD, va, va + 2 * MIB2);
    before = allocs;
    r = manip(root, PTE_OP_BAD, va, va + 2 * MIB2, 0, 0);
    CHECK(r.err == 0 && want == (unsigned) (allocs - before) && want == 1);
    CHECK(sv39_tables_needed(root, PTE_OP_BAD, va + PGSIZE, va + 2 * PGSIZE) == 0);
    CHECK(sv39_tables_needed(root, PTE_OP_MAP, va + PGSIZE, va + 2 * PGSIZE) == 1);
}

/* Tracked entries: a store is the entry's PTE_D. PROT and a second MAP over
 * the frame keep the bit; clean takes it from tracked entries only and reports
 * the pages that had it; harvest takes the entries out and reports the same.
 */
static void check_tracked(void)
{
    const uint64_t trk = USER_RW & ~PTE_D;
    pagetable_t root = new_root();
    uintptr_t va = 0x10000000UL;
    uint64_t dirty = 1;
    pte_t *p;
    struct run r;

    alloc_budget = 8;
    (void) manip(root, PTE_OP_MAP, va, va + 4 * PGSIZE, 0x80000000UL,
                 trk | PTE_SW_TRK);
    /* An untracked neighbour with D set is not reported. */
    (void) manip(root, PTE_OP_MAP, va + 4 * PGSIZE, va + 5 * PGSIZE,
                 0x80004000UL, USER_RW);
    CHECK(sv39_clean_pages(root, va, va + 5 * PGSIZE, &dirty) == 0 && !dirty);

    /* A store (hardware or the fault handler) sets D on pages 1 and 3. */
    *slot(root, va + PGSIZE) |= PTE_D;
    *slot(root, va + 3 * PGSIZE) |= PTE_D;
    r = manip(root, PTE_OP_PROT, va, va + 4 * PGSIZE, 0,
              trk | PTE_SW_TRK | PTE_U);
    CHECK(r.err == 0);
    CHECK(*slot(root, va + PGSIZE) & PTE_D);
    CHECK(!(*slot(root, va) & PTE_D));
    r = manip(root, PTE_OP_MAP, va + 3 * PGSIZE, va + 4 * PGSIZE, 0x80003000UL,
              trk | PTE_SW_TRK);
    CHECK(*slot(root, va + 3 * PGSIZE) & PTE_D);
    /* An untracked entry takes the bits it is given. */
    r = manip(root, PTE_OP_PROT, va + 4 * PGSIZE, va + 5 * PGSIZE, 0, USER_RW);
    CHECK(*slot(root, va + 4 * PGSIZE) & PTE_D);

    CHECK(sv39_clean_pages(root, va, va + 5 * PGSIZE, &dirty) == 1);
    CHECK(dirty == ((1UL << 1) | (1UL << 3)));
    CHECK(!(*slot(root, va + PGSIZE) & PTE_D));
    CHECK(*slot(root, va + 4 * PGSIZE) & PTE_D); /* untracked: left alone */
    CHECK(sv39_clean_pages(root, va, va + 5 * PGSIZE, &dirty) == 0 && !dirty);

    /* A PROT_NONE page has no R, W or X but keeps its record. */
    *slot(root, va + 2 * PGSIZE) &= ~(PTE_R | PTE_W);
    *slot(root, va + 2 * PGSIZE) |= PTE_D;
    CHECK(sv39_clean_pages(root, va + 2 * PGSIZE, va + 3 * PGSIZE, &dirty) ==
              1 &&
          dirty == 1);
    *slot(root, va + 2 * PGSIZE) |= PTE_D;
    CHECK(sv39_harvest_pages(root, va, va + 5 * PGSIZE, &dirty) == 1);
    CHECK(dirty == (1UL << 2));
    p = slot(root, va);
    CHECK(p && !*p && !*slot(root, va + 3 * PGSIZE));
    CHECK(*slot(root, va + 4 * PGSIZE)); /* untracked: left for unmap */
    free(root);
}

/* PTE_OP_PEEK reports what clean would, and changes nothing. */
static void check_peek(void)
{
    const uint64_t trk = USER_RW & ~PTE_D;
    pagetable_t root = new_root();
    uintptr_t va = 0x10000000UL;
    uint64_t dirty = 0;

    alloc_budget = 8;
    (void) manip(root, PTE_OP_MAP, va, va + 3 * PGSIZE, 0x80000000UL,
                 trk | PTE_SW_TRK);
    *slot(root, va + PGSIZE) |= PTE_D;
    sv39_peek_pages(root, va, va + 3 * PGSIZE, &dirty);
    CHECK(dirty == 1UL << 1);
    CHECK(*slot(root, va + PGSIZE) & PTE_D); /* still set */
    CHECK(sv39_clean_pages(root, va, va + 3 * PGSIZE, &dirty) == 1 &&
          dirty == 1UL << 1);
    sv39_peek_pages(root, va, va + 3 * PGSIZE, &dirty);
    CHECK(dirty == 0);
}

/* A store on another hart sets PTE_D at any moment: a PROT or a second MAP of
 * the same frame must carry the bit it finds, not the one it read first.
 */
static pte_t *race_slot;
static int race_set;
static int race_stop;

static void *race_storer(void *arg)
{
    (void) arg;
    while (!__atomic_load_n(&race_stop, __ATOMIC_ACQUIRE)) {
        pte_t e = __atomic_load_n(race_slot, __ATOMIC_ACQUIRE);

        if ((e & PTE_V) && !(e & PTE_D) &&
            __atomic_compare_exchange_n(race_slot, &e, e | PTE_D, 0,
                                        __ATOMIC_ACQ_REL, __ATOMIC_RELAXED))
            __atomic_store_n(&race_set, 1, __ATOMIC_RELEASE);
    }
    return NULL;
}

static void check_tracked_race(void)
{
    const uint64_t trk = USER_RW & ~PTE_D;
    pagetable_t root = new_root();
    uintptr_t va = 0x10000000UL;
    pthread_t th;
    int lost = 0;

    alloc_budget = 8;
    (void) manip(root, PTE_OP_MAP, va, va + PGSIZE, 0x80000000UL,
                 trk | PTE_SW_TRK);
    race_slot = slot(root, va);
    CHECK(pthread_create(&th, NULL, race_storer, NULL) == 0);
    for (int i = 0; i < 400000 && !lost; ++i) {
        if (i & 1)
            (void) manip(root, PTE_OP_PROT, va, va + PGSIZE, 0,
                         trk | PTE_SW_TRK | PTE_U);
        else
            (void) manip(root, PTE_OP_MAP, va, va + PGSIZE, 0x80000000UL,
                         trk | PTE_SW_TRK);
        if (__atomic_load_n(&race_set, __ATOMIC_ACQUIRE)) {
            if (!(__atomic_load_n(race_slot, __ATOMIC_ACQUIRE) & PTE_D))
                lost = 1;
            __atomic_store_n(&race_set, 0, __ATOMIC_RELEASE);
            __atomic_fetch_and(race_slot, ~(pte_t) PTE_D, __ATOMIC_ACQ_REL);
        }
    }
    __atomic_store_n(&race_stop, 1, __ATOMIC_RELEASE);
    pthread_join(th, NULL);
    CHECK(!lost);
}

/* A frame at or past 2^56 aliases a low one in its PTE, so cpu_pte_manipulate
 * refuses a MAP whose frames pte_pa_range_ok rejects: one past the limit, one
 * straddling it, or a size that wrapped.
 */
static void check_pa_range(void)
{
    const uint64_t lim = PTE_PA_LIMIT;

    CHECK(lim == 1ULL << 56);
    CHECK(PA2PTE(lim + 0x10000000) == PA2PTE(0x10000000)); /* the alias */
    CHECK(pte_pa_range_ok(0x80000000, PGSIZE));
    CHECK(pte_pa_range_ok(lim - PGSIZE, PGSIZE));
    CHECK(pte_pa_range_ok(0, lim));
    CHECK(!pte_pa_range_ok(lim, PGSIZE));
    CHECK(!pte_pa_range_ok(lim + 0x10000000, PGSIZE));
    CHECK(!pte_pa_range_ok(lim - PGSIZE, 2 * PGSIZE));
    CHECK(!pte_pa_range_ok(UINT64_MAX - PGSIZE + 1, PGSIZE));
    CHECK(!pte_pa_range_ok(PGSIZE, UINT64_MAX - PGSIZE + 1));
    CHECK(!pte_pa_range_ok(0x80000000, 0));
}

int main(void)
{
    check_map_ok();
    check_map_over_superpage();
    check_map_over_gigapage();
    check_map_enomem_midway();
    check_prealloc();
    check_changed_kinds();
    check_unmap_prot();
    check_bad_mark();
    check_bad_mark_coarse();
    check_tables_needed();
    check_tracked();
    check_peek();
    check_tracked_race();
    check_pa_range();
    puts("sv39-manip: PASS");
    return 0;
}
