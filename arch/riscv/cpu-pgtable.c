/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/* Sv39 page tables for user address spaces. Allocator pointers are high VA;
 * PTEs hold physical addresses (PTR_TO_PHYS / PHYS_TO_PTR).
 */

#include <core/globals.h>
#include <cpu-pgtable.h>
#include "as.h" /* address_t = struct mm_as */
#include <paging.h>
#include <sv39-lookup.h>

/* A user root page table sharing L2[1] (syspage) and L2[256..511] (kernel)
 * with the boot page table; the other user slots start empty. NULL on failure.
 */
pagetable_t cpu_pgdir_create(void)
{
    pagetable_t pgdir = (pagetable_t) _scalloc_page();
    if (!pgdir)
        return NULL;

    uint64_t satp = r_satp();
    paddr_t kern_ptroot_pa = (satp & 0xFFFFFFFFFFFUL) << PGSHIFT;
    pagetable_t kern_pgdir = (pagetable_t) PHYS_TO_PTR(kern_ptroot_pa);

    /* init_mmu's prealloc_kernel_l2 gives every kernel L2 slot an L1 page, so
     * the copy shares those L1 pages and later kernel mappings show here too.
     * An empty slot means a fresh L1 was made after startup; a trap save
     * touching it under this satp would store-page-fault (the "romfs hang").
     */
    for (int i = 256; i < 512; i++) {
        if ((kern_pgdir[i] & PTE_V) == 0)
            crash_halt(
                "cpu_pgdir_create: kernel L2[%d] is empty — "
                "init_mmu prealloc missed it or a runtime "
                "kernel map populated a fresh slot\n",
                i);
    }

    memcpy(&pgdir[256], &kern_pgdir[256], 256 * sizeof(pte_t));

    /* L2[1]: syspage, cpupage and kcall trampoline (RTMUX_SYSPAGE_UADDR). */
    pgdir[1] = kern_pgdir[1];

    return pgdir;
}

/* Returns the linking PTE of a zeroed heap table, or 0 when the heap is out. */
static pte_t walk_new_table(void)
{
    void *table = _scalloc_page();

    return table ? PA2PTE(PTR_TO_PHYS(table)) | PTE_V : 0;
}

/* The L0 PTE for va, or NULL if missing (and !alloc), under a superpage leaf,
 * or out of memory.
 */
static pte_t *walk(pagetable_t pgdir, uintptr_t va, int alloc)
{
    if (va >= MAXVA)
        return NULL;
    return sv39_walk_slot(pgdir, va, alloc ? walk_new_table : NULL, NULL);
}

/* Map [va, va+size) to [pa, pa+size) in 4 KiB pages; 0 or -1. */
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

    uint64_t attr;
    if (cpu_pte_attr(pa, last - a + PGSIZE, &attr)) {
        kprintf("cpu_map_pages: pa=%lx size=%lx is part RAM\n",
                (unsigned long) pa, (unsigned long) size);
        return -1;
    }
    pte_flags |= attr;

    for (;;) {
        pte_t *pte = walk(pgdir, a, 1);
        if (!pte)
            return -1;
        if (*pte & PTE_V) {
            kprintf("cpu_map_pages: remap at va=%lx\n", (unsigned long) a);
            return -1;
        }
        *pte = PA2PTE(pa) | pte_flags;
        if (a == last)
            break;
        a += PGSIZE;
        pa += PGSIZE;
    }
    return 0;
}

extern void pa_free_paddr(paddr_t p, paddr_t s, paddr_t resv_size);
extern unsigned cpu_tlb_flush_complete(void);

/* Give a page-table page back to the allocator that made it: sv39_new_table
 * takes tables from pa_alloc (PTE_SW_PA, kind POISON_PGTABLE_PA); walk() and
 * cpu_pgdir_create take them from _scalloc_page. Also called by poison-free.c.
 */
void cpu_pgtable_page_release(void *va, unsigned kind)
{
    if (kind == POISON_PGTABLE_PA)
        pa_free_paddr((paddr_t) PTR_TO_PHYS(va), PGSIZE, 0);
    else
        _sfree_page(va);
}

static void pgtable_retire(void *va, unsigned kind)
{
#ifdef CONFIG_DEBUG_POISON_FREE
    poison_free_pgtable(va, kind);
#else
    cpu_pgtable_page_release(va, kind);
#endif
}

static void pgtable_page_free(pte_t entry)
{
    pgtable_retire(PHYS_TO_PTR(PTE2PA(entry)), (entry & PTE_SW_PA)
                                                   ? POISON_PGTABLE_PA
                                                   : POISON_PGTABLE_HEAP);
}

/* Roottask's image-slot entry as a child's loader borrows it
 * (kernel/mm/roottask-view.c), or 0 when pgdir is roottask's own table or
 * roottask has no table. Read under as_slock, which mm_mdestroy holds while it
 * unlinks roottask's tables and releases before freeing them, so the entry is
 * never read from a freed table. Roottask's tables go away only once it is
 * shut down, after its children's loaders, which are the only borrowers.
 */
static pte_t pgdir_borrowed_image_entry(pagetable_t pgdir)
{
    const unsigned slot = PX(2, RTMUX_ROOTTASK_UADDR_BASE);
    pagetable_t root = NULL;
    pte_t entry = 0;

    kspinlock_lock(&as_slock);
    if (roottask_prp && roottask_prp->memory)
        root = (pagetable_t) roottask_prp->memory->cpu.pgdir;
    if (root && root != pgdir)
        entry = root[slot];
    kspinlock_unlock(&as_slock);
    return entry;
}

/* User L2 slots whose L1 page pgdir shares rather than owns: the boot table's
 * syspage slot (cpu_pgdir_create), and roottask's image slot while a child's
 * loader borrows it, which then holds roottask's own entry. The image slot of
 * roottask's own table is owned, as is the one its boot load built before
 * roottask was up.
 */
static bool pgdir_slot_shared(pagetable_t pgdir, unsigned slot, pte_t borrowed)
{
    if (slot == PX(2, RTMUX_SYSPAGE_UADDR))
        return true;
    return slot == PX(2, RTMUX_ROOTTASK_UADDR_BASE) && borrowed &&
           pgdir[slot] == borrowed;
}

/* Frees the table pages only, not the pages they map. Roottask keeps a child's
 * mappings in L2[0], but every user slot the root owns is freed, so a mapping
 * elsewhere cannot leak its tables.
 */
void cpu_pgdir_free(pagetable_t pgdir)
{
    bool flushed = false;
    pte_t borrowed = pgdir_borrowed_image_entry(pgdir);

    for (unsigned i = 0; i < (unsigned) (MAXVA >> PXSHIFT(2)); i++) {
        pte_t l2_entry = pgdir[i];

        SV39_POISON_CHECK(&pgdir[i], l2_entry); /* freed twice */
        if (pgdir_slot_shared(pgdir, i, borrowed) || !(l2_entry & PTE_V) ||
            sv39_is_leaf(l2_entry))
            continue;

        pagetable_t l1 = (pagetable_t) PHYS_TO_PTR(PTE2PA(l2_entry));

        /* Flush every hart before freeing: pa hands a page straight on, and
         * a stale walk would read its next user's data as PTEs.
         */
        if (!flushed) {
            cpu_tlb_flush_complete();
            flushed = true;
        }
        for (int j = 0; j < 512; j++) {
            pte_t l1_entry = l1[j];

            SV39_POISON_CHECK(&l1[j], l1_entry);
            if ((l1_entry & PTE_V) && !sv39_is_leaf(l1_entry)) {
                pgtable_page_free(l1_entry);
            }
        }
        pgtable_page_free(l2_entry);
    }
    pgtable_retire(pgdir, POISON_PGTABLE_ROOT);
}

/* 0 if unmapped. */
paddr_t cpu_va2pa(pagetable_t pgdir, uintptr_t va)
{
    if (va >= MAXVA)
        return 0;

    /* Not walk(): the leaf lookup stops at a superpage leaf. */
    int level;
    pte_t e;
    if (!cpu_pte_lookup(pgdir, va, &level, &e))
        return 0;
    return (paddr_t) sv39_leaf_paddr(e, level, va, NULL);
}
