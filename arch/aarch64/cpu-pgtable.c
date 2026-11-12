/* SPDX-License-Identifier: Apache-2.0 */

#include <core/globals.h>
#include <paging.h>
#include <pte-walk.h>
#include <cpu-pgtable.h>

pagetable_t cpu_pgdir_create(void)
{
    pagetable_t pgdir = (pagetable_t) _scalloc_page();
    if (!pgdir)
        return NULL;

    extern paddr_t page_directory;
    pagetable_t kern_pgdir = PHYS_TO_PTR(page_directory);

    for (int i = 256; i < 512; i++) {
        if ((kern_pgdir[i] & PTE_V) == 0)
            crash_halt(
                "cpu_pgdir_create: kernel L2[%d] is empty — "
                "init_mmu prealloc missed it or a runtime "
                "kernel map populated a fresh slot\n",
                i);
    }

    memcpy(&pgdir[256], &kern_pgdir[256], 256 * sizeof(pte_t));

    pgdir[1] = kern_pgdir[1];

    return pgdir;
}

static pte_t walk_new_table(void)
{
    void *table = _scalloc_page();
    return table ? PA2PTE(PTR_TO_PHYS(table)) | 3 : 0;
}

static pte_t *walk(pagetable_t pgdir, uintptr_t va, int alloc)
{
    if (va >= MAXVA)
        return NULL;
    return pte_walk_walk_slot(pgdir, va, alloc ? walk_new_table : NULL, NULL);
}

int cpu_map_pages(pagetable_t pgdir,
                  uintptr_t va,
                  paddr_t pa,
                  size_t size,
                  uint64_t pte_flags)
{
    if (size == 0) {
        kprintf("cpu_map_pages: size == 0\n");
        return -1;
    }

    uintptr_t a = PGROUNDDOWN(va);
    uintptr_t last = PGROUNDDOWN(va + size - 1);

    for (;;) {
        pte_t *pte = walk(pgdir, a, 1);
        if (!pte)
            return -1;
        if (*pte & PTE_V) {
            kprintf("cpu_map_pages: remap at va=%lx\n", (unsigned long) a);
            return -1;
        }
        *pte = PA2PTE(pa) | aarch64_page_attrs((unsigned) pte_flags);
        if (a == last)
            break;
        a += PGSIZE;
        pa += PGSIZE;
    }
    return 0;
}

extern void pa_free_paddr(paddr_t p, paddr_t s, paddr_t resv_size);
extern unsigned cpu_tlb_flush_complete(void);

/* Give a page-table page back to the allocator that made it: pte_walk_new_table
 * (cpu-pte.c) takes intermediate tables from pa_alloc and marks the PTE with
 * PTE_SW_PA; walk() above and cpu_pgdir_create take them from _scalloc_page.
 * Freeing a pa page into the kernel heap kept it from pa for good, a few pages
 * per exited process (and quietly refilled the heap that the pgdir's alignment
 * slack drained). Also called by debug/poison-free.c when a held page leaves
 * its quarantine. Parameters:
 *   va   : the page, through the direct map
 *   kind : POISON_PGTABLE_PA for a pa page, else a heap page
 */
void cpu_pgtable_page_release(void *va, unsigned kind)
{
    if (kind == POISON_PGTABLE_PA)
        pa_free_paddr((paddr_t) PTR_TO_PHYS(va), PGSIZE, 0);
    else
        _sfree_page(va);
}

/* Retire a page-table page: held back poisoned under CONFIG_DEBUG_POISON_FREE,
 * otherwise released at once.
 */
static void pgtable_retire(void *va, unsigned kind)
{
#ifdef CONFIG_DEBUG_POISON_FREE
    poison_free_pgtable(va, kind);
#else
    cpu_pgtable_page_release(va, kind);
#endif
}

/* Retire the table a non-leaf PTE points to. */
static void pgtable_page_free(pte_t entry)
{
    pgtable_retire(PHYS_TO_PTR(PTE2PA(entry)), (entry & PTE_SW_PA)
                                                   ? POISON_PGTABLE_PA
                                                   : POISON_PGTABLE_HEAP);
}

/* cpu_pgdir_free — free a page table tree (walk and free all levels).
 *
 * Frees the page table pages themselves, NOT the physical pages that were
 * mapped. Caller must free those separately if needed.
 */
void cpu_pgdir_free(pagetable_t pgdir)
{
    /* L2: only entry 0 (user VA range 0..0x3FFFFFFF) is per-process. Entries
     * 1..511 hold kernel-shared L1 pointers (the kernel-L2 prealloc copies them
     * from the boot pgdir into every user pgdir). Walking & freeing those would
     * corrupt every other process's page tables. Limit the walk to user-half.
     *
     * For the L1 pointed at by L2[0]: each L1 entry is either a leaf (2 MiB
     * megapage, no L0 to free) or points to an L0 table. Free the L0 in the
     * latter case, then the L1, then the pgdir itself.
     */
    pte_t l2_entry = pgdir[0];

    PTE_WALK_POISON_CHECK(&pgdir[0], l2_entry); /* freed twice */
    if ((l2_entry & PTE_V) && !pte_walk_is_leaf(l2_entry, 2)) {
        pagetable_t l1 = (pagetable_t) PHYS_TO_PTR(PTE2PA(l2_entry));

        /* A hart may still cache translations walked through these tables.
         * Flush every hart before they are freed: pa hands a page straight on
         * to its next user, and a stale walk through it then reads that user's
         * data as page-table entries.
         */
        cpu_tlb_flush_complete();
        for (int j = 0; j < 512; j++) {
            pte_t l1_entry = l1[j];

            PTE_WALK_POISON_CHECK(&l1[j], l1_entry);
            if ((l1_entry & PTE_V) && !pte_walk_is_leaf(l1_entry, 1)) {
                pgtable_page_free(l1_entry);
            }
        }
        pgtable_page_free(l2_entry);
    }
    pgtable_retire(pgdir, POISON_PGTABLE_ROOT);
}

/* cpu_va2pa — look up a VA in a page table, return PA (or 0 if unmapped). */
paddr_t cpu_va2pa(pagetable_t pgdir, uintptr_t va)
{
    if (va >= MAXVA)
        return 0;

    /* walk() would descend through a superpage leaf as if it were a table; the
     * leaf lookup stops there and reports its level.
     */
    int level;
    pte_t e;
    if (!cpu_pte_lookup(pgdir, va, &level, &e))
        return 0;
    return (paddr_t) pte_walk_leaf_paddr(e, level, va, NULL);
}

void kernel_guard_page(uintptr_t va)
{
    uint64_t root;
    __asm__ volatile("mrs %0,ttbr1_el1" : "=r"(root));
    pagetable_t table = PHYS_TO_PTR(root & 0x0000fffffffff000UL);
    for (int level = 2; level > 0; level--) {
        pte_t *p = &table[PX(level, va)];
        if (cpu_pte_leaf(*p, level)) {
            if (level != 1)
                crash("unexpected kernel block size");
            pagetable_t leaf = _scalloc_page();
            if (!leaf)
                crash("guard page allocation");
            pte_t old = *p;
            for (unsigned j = 0; j < 512; j++)
                leaf[j] = (PTE2PA(old) + j * 4096) |
                          (old & ~0x0000fffffffff000UL) | 2;
            *p = 0;
            cpu_tlb_flush();
            *p = PTR_TO_PHYS(leaf) | 3;
        }
        table = PHYS_TO_PTR(PTE2PA(*p));
    }
    table[PX(0, va)] = 0;
    cpu_tlb_flush();
}
