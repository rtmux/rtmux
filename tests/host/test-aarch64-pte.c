/* SPDX-License-Identifier: Apache-2.0 */
/*
 * Native descriptor encoding, partial MAP progress and tracked permissions. The
 * TLBI stand-in checks the old descriptor is invalid before publication. QEMU
 * tests exercise the actual fault and translation-flush paths.
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define PA_TO_VA(pa) ((void *) (uintptr_t) (pa))
#include <pte-walk.h>

#define CHECK(c)                                                         \
    do {                                                                 \
        if (!(c)) {                                                      \
            fprintf(stderr, "aarch64-pte: line %d: %s\n", __LINE__, #c); \
            exit(1);                                                     \
        }                                                                \
    } while (0)

static unsigned syncs;
static uintptr_t pages[2];
static int budget;

void aarch64_pte_test_sync(const pte_t *slot, uintptr_t page)
{
    CHECK(*slot == 0);
    CHECK(syncs < 2);
    pages[syncs++] = page;
}

static pagetable_t new_table(void)
{
    pagetable_t t = aligned_alloc(PGSIZE, PGSIZE);
    CHECK(t);
    memset(t, 0, PGSIZE);
    return t;
}

static pte_t alloc_table(void)
{
    return budget-- > 0 ? PA2PTE((uintptr_t) new_table()) | 3 : 0;
}

static pte_t *slot(pagetable_t root, uintptr_t va)
{
    return pte_walk_walk_slot(root, va, NULL, NULL);
}

static int map(pagetable_t root,
               enum pte_op op,
               uintptr_t *va,
               uintptr_t end,
               uint64_t *pa,
               pte_t bits,
               int *changed)
{
    return pte_walk_manip_pages(root, op, va, end, pa, bits, alloc_table,
                                changed);
}

static void change(pagetable_t root, enum pte_op op, uintptr_t va, pte_t bits)
{
    uint64_t pa = 0;
    int changed = 0;
    CHECK(map(root, op, &va, va + PGSIZE, &pa, bits, &changed) == 0);
}

static void resident_none(void)
{
    pagetable_t root = new_table();
    uintptr_t va = 0x10000000, at = va;
    uint64_t pa = 0x20000000;
    pte_t rw = aarch64_page_attrs(PTE_R | PTE_W | PTE_U);
    pte_t none = (rw & ~PTE_V) | PTE_SW_NONE;
    int changed = 0;

    budget = 2;
    CHECK(map(root, PTE_OP_MAP, &at, va + PGSIZE, &pa, rw, &changed) == 0);
    change(root, PTE_OP_PROT, va, none);
    CHECK(!(*slot(root, va) & PTE_V));
    CHECK(!pte_walk_past_end(root, va));
    CHECK(PTE2PA(*slot(root, va)) == 0x20000000);
    change(root, PTE_OP_PROT, va, rw);
    CHECK(*slot(root, va) == (PA2PTE(0x20000000) | rw));
    change(root, PTE_OP_PROT, va, none);
    change(root, PTE_OP_UNMAP, va, 0);
    CHECK(*slot(root, va) == 0);
}

static void permissions(void)
{
    pagetable_t root = new_table();
    uintptr_t va = 0x10000000, at = va;
    uint64_t pa = 0x20000000, dirty;
    pte_t rw = aarch64_page_attrs(PTE_R | PTE_W | PTE_U);
    pte_t tracked = rw | PTE_SW_TRK | PTE_SW_WRITE | (1UL << 7);
    pte_t none =
        (aarch64_page_attrs(PTE_U) & ~PTE_V) | PTE_SW_NONE | PTE_SW_TRK;
    int changed = 0, level = -1;
    pte_t e, *p;

    budget = 2;
    CHECK(map(root, PTE_OP_MAP, &at, va + PGSIZE, &pa, tracked, &changed) == 0);
    CHECK(at == va + PGSIZE && pa == 0x20001000);
    CHECK(changed == PTE_CHANGED_FILLED);
    p = pte_walk_lookup_leaf(root, va, &level, &e);
    CHECK(p && level == 0 && PTE2PA(e) == 0x20000000);
    CHECK(pte_walk_is_user_page(e));
    CHECK((cpu_pte_prot(e) & (PTE_R | PTE_W | PTE_U)) ==
          (PTE_R | PTE_W | PTE_U));
    CHECK(!(cpu_pte_prot(e) & PTE_X));
    /* The first-store fault records the store and allows subsequent writes. */
    *p = (*p | PTE_D) & ~(1UL << 7);
    change(root, PTE_OP_PROT, va, none);
    CHECK(!pte_walk_lookup_leaf(root, va, NULL, NULL));
    pte_walk_peek_pages(root, va, va + PGSIZE, &dirty);
    CHECK(dirty == 1);
    change(root, PTE_OP_PROT, va, tracked);
    CHECK((*p & PTE_D) && !(*p & (1UL << 7)));
    /* Changing the memory type breaks the mapping before installing it. */
    at = va;
    pa = 0x20000000;
    syncs = 0;
    CHECK(map(root, PTE_OP_MAP, &at, va + PGSIZE, &pa, tracked & ~(7UL << 2),
              &changed) == 0);
    CHECK(syncs == 1 && (*p & PTE_D) && !(*p & (1UL << 7)));
    CHECK(pages[0] == (va >> PGSHIFT));
    at = va;
    pa = 0x20000000;
    CHECK(map(root, PTE_OP_MAP, &at, va + PGSIZE, &pa, tracked, &changed) == 0);
    CHECK(pte_walk_clean_pages(root, va, va + PGSIZE, &dirty));
    CHECK(dirty == 1 && !(*p & PTE_D) && (*p & (1UL << 7)));
    CHECK(!pte_walk_clean_pages(root, va, va + PGSIZE, &dirty));
    CHECK(dirty == 0);
    /* A direct-map store may still need marking after mprotect(PROT_NONE). */
    change(root, PTE_OP_PROT, va, none);
    CHECK(pte_walk_track_slot(root, va, &e) == p);
    CHECK(pte_walk_is_user_page(e));
    CHECK(!pte_walk_is_user_page(e & ~PTE_SW_NONE));
    CHECK(!pte_walk_is_user_page(e & ~(1UL << 6)));
    /* An untracked read-only mapping must not acquire logical write access. */
    change(root, PTE_OP_PROT, va, aarch64_page_attrs(PTE_R | PTE_U));
    CHECK(!(cpu_pte_prot(*p) & PTE_W));
    CHECK(PTE2PA(*p) == 0x20000000 && (*p & (7UL << 2)) == (1UL << 2));
    at = va;
    pa = 0x21000000;
    changed = 0;
    syncs = 0;
    CHECK(map(root, PTE_OP_MAP, &at, va + PGSIZE, &pa, rw, &changed) == 0);
    CHECK(syncs == 1 && changed == PTE_CHANGED_VALID);
    CHECK(PTE2PA(*p) == 0x21000000);
    change(root, PTE_OP_BAD, va, 0);
    CHECK(pte_walk_past_end(root, va));
    change(root, PTE_OP_UNMAP, va, 0);
    CHECK(!pte_walk_past_end(root, va) && *p == 0);
}

static void remap_kernel_pages(void)
{
    pagetable_t root = new_table();
    uintptr_t va = KERNEL_VIRT_BASE + PGSIZE, at = va;
    uint64_t pa = 0x22000000;
    pte_t bits = aarch64_page_attrs(PTE_R | PTE_W);
    int changed = 0;

    budget = 2;
    syncs = 0;
    CHECK(map(root, PTE_OP_MAP, &at, va + 2 * PGSIZE, &pa, bits, &changed) == 0);
    CHECK(!syncs);
    /* Remap both slots to the next pair of frames. */
    at = va;
    CHECK(map(root, PTE_OP_MAP, &at, va + 2 * PGSIZE, &pa, bits, &changed) == 0);
    CHECK(syncs == 2);
    CHECK(pages[0] == ((va & 0x00ffffffffffffffUL) >> PGSHIFT));
    CHECK(pages[1] == pages[0] + 1);
}

static void partial_map(void)
{
    pagetable_t root = new_table();
    uintptr_t va = (1UL << 21) - PGSIZE, at = va;
    uint64_t pa = 0x22000000;
    pte_t bits = aarch64_page_attrs(PTE_R | PTE_U);
    int changed = 0;

    budget = 2; /* next 2 MiB slot needs a third table */
    CHECK(map(root, PTE_OP_MAP, &at, va + 2 * PGSIZE, &pa, bits, &changed) ==
          ENOMEM);
    CHECK(at == va + PGSIZE && pa == 0x22001000);
    CHECK(PTE2PA(*slot(root, va)) == 0x22000000);
    CHECK(!slot(root, va + PGSIZE));
    pagetable_t l1 = PA_TO_VA(PTE2PA(root[0]));
    l1[1] = PA2PTE(0x24000000) | (bits & ~2UL);
    int level;
    pte_t e;
    CHECK(pte_walk_lookup_leaf(root, at + 123, &level, &e));
    CHECK(level == 1 &&
          pte_walk_leaf_paddr(e, level, at + 123, NULL) == 0x2400007b);
    CHECK(map(root, PTE_OP_MAP, &at, va + 2 * PGSIZE, &pa, bits, &changed) ==
          EEXIST);
    CHECK(at == va + PGSIZE && pa == 0x22001000);
}

int main(void)
{
    resident_none();
    permissions();
    remap_kernel_pages();
    partial_map();
    puts("aarch64-pte: PASS");
    return 0;
}
