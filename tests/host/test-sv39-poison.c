/*
 * Host-side tests for the freed-page-table check in the Sv39 walkers
 * (SV39_POISON_CHECK, CONFIG_DEBUG_POISON_FREE in the kernel).
 *
 * Builds a two-level path to one 4 KiB leaf, then fills one table at a time
 * with PTE_POISON, the pattern a freed table holds, and checks that every
 * walker reports the entry it read there through sv39_poison_hit instead of
 * following or rewriting it. The same walks over the live tables, and the
 * existing sv39 tests built without the check, must report nothing.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <assert.h>
#include <setjmp.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define PA_TO_VA(pa) ((void *) (uintptr_t) (pa))
#define SV39_POISON_CHECKS 1
#include <sv39-lookup.h>

#define LEAF_RW (PTE_V | PTE_R | PTE_W | PTE_A | PTE_D)
#define VA 0x40201000UL /* L2[1], L1[1], L0[1] */

static jmp_buf hit_jmp;
static const pte_t *hit_slot;

void sv39_poison_hit(const pte_t *slot)
{
    hit_slot = slot;
    longjmp(hit_jmp, 1);
}

static pte_t alloc_table(void)
{
    pagetable_t t = aligned_alloc(PGSIZE, PGSIZE);

    assert(t);
    memset(t, 0, PGSIZE);
    return PA2PTE((uintptr_t) t) | PTE_V;
}

static pagetable_t root, l1, l0;

static void build(void)
{
    root = PA_TO_VA(PTE2PA(alloc_table()));
    pte_t e1 = alloc_table(), e0 = alloc_table();

    l1 = PA_TO_VA(PTE2PA(e1));
    l0 = PA_TO_VA(PTE2PA(e0));
    root[PX(2, VA)] = e1;
    l1[PX(1, VA)] = e0;
    l0[PX(0, VA)] = PA2PTE(0x80000000UL) | LEAF_RW;
}

static void destroy(void)
{
    free(l0);
    free(l1);
    free(root);
}

static void poison(pagetable_t t)
{
    for (int i = 0; i <= PXMASK; i++)
        t[i] = PTE_POISON;
}

enum walker { LOOKUP, WALK_ALLOC, UNMAP, MAP, PAST_END, NWALKERS };
static const char *const names[] = { "lookup", "walk", "unmap", "map",
                                     "past-end" };

static pte_t never_alloc(void)
{
    assert(!"a walk through a poisoned table must not allocate");
    return 0;
}

/* Run one walker over VA; return the entry it reported, or NULL. */
static const pte_t *run(enum walker w)
{
    uintptr_t start = VA;
    uint64_t paddr = 0x90000000UL;
    int changed = 0;

    hit_slot = NULL;
    if (setjmp(hit_jmp))
        return hit_slot;
    switch (w) {
    case LOOKUP:
        (void) sv39_lookup_leaf(root, VA, NULL, NULL);
        break;
    case WALK_ALLOC:
        (void) sv39_walk_slot(root, VA, never_alloc, NULL);
        break;
    case UNMAP:
        (void) sv39_manip_pages(root, PTE_OP_UNMAP, &start, VA + PGSIZE,
                                &paddr, 0, NULL, &changed);
        break;
    case MAP:
        (void) sv39_manip_pages(root, PTE_OP_MAP, &start, VA + PGSIZE, &paddr,
                                LEAF_RW, never_alloc, &changed);
        break;
    default:
        (void) sv39_past_end(root, VA);
        break;
    }
    return NULL;
}

int main(void)
{
    pagetable_t *levels[] = { &root, &l1, &l0 };
    int fails = 0;

    for (int w = 0; w < NWALKERS; w++) {
        build();
        if (run((enum walker) w)) {
            printf("FAIL sv39-poison: %s reported a live table\n", names[w]);
            fails++;
        }
        destroy();
        for (int lv = 0; lv < 3; lv++) {
            pagetable_t t;

            build();
            t = *levels[lv];
            poison(t);
            const pte_t *slot = run((enum walker) w);
            /* The walk reads exactly one entry per level, the one for VA. */
            const pte_t *want = &t[PX(2 - lv, VA)];

            if (slot != want) {
                printf("FAIL sv39-poison: %s over a freed level-%d table "
                       "reported %p, want %p\n",
                       names[w], 2 - lv, (const void *) slot,
                       (const void *) want);
                fails++;
            }
            destroy();
        }
    }
    if (fails)
        return 1;
    printf("sv39-poison: ok (%d walkers x 3 levels)\n", NWALKERS);
    return 0;
}
