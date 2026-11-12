/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * Freed-memory poisoning (CONFIG_DEBUG_POISON_FREE).
 *
 * Page-table pages freed by cpu_pgdir_free and thread souls freed by
 * object_free are filled with POISON_FREE_BYTE and held in a FIFO quarantine
 * instead of going back to their allocator:
 *   - a pointer loaded from a poisoned soul is non-canonical, so it faults;
 *   - a software walk reading a poisoned PTE crashes in sv39_poison_hit; a
 *     hardware walk sees reserved bits set and page-faults;
 *   - a store into a held object is found when it leaves the quarantine.
 *
 * Limits: only the last POISON_PAGES / POISON_SOULS are held; a store is found
 * late, and one writing the poison byte is missed. A root keeps its kernel half
 * (L2 256..511) so a hart still on that satp can take traps.
 */

#include <core/globals.h>
#include <cpu-paging.h>
#include <pte-walk.h>
#include <cpu-pgtable.h>
#include "as.h"

#ifdef CONFIG_DEBUG_POISON_FREE

_Static_assert(PTE_POISON == 0x0101010101010101UL * POISON_FREE_BYTE,
               "PTE_POISON must be POISON_FREE_BYTE in every byte");

/* A heap page-table page costs two pages of the fixed pregrow heap, so the
 * holds stay well under it: a deeper hold starves thread and process creation.
 */
#define POISON_PAGES 256
#define POISON_SOULS 128

struct poison_page {
    void *va;
    uint8_t kind;
};

/* poison_slock is a leaf: the evicted page is checked and freed after it. */
static kspinlock_t poison_slock = {
    .spin.name = "poison_slock",
    .class_id = LOCK_CLASS_DEBUG,
    .owner_hart = 0xFF,
};
static struct poison_page page_ring[POISON_PAGES];
static unsigned page_next;

/* The thread-soul quarantine, guarded by soul_slock (the caller holds it). */
static struct {
    void *ptr;
    size_t size;
} soul_ring[POISON_SOULS];
static unsigned soul_next;

/* Offset of the first non-poison byte in [p, p + len), or len. */
size_t poison_free_find(const void *p, size_t len)
{
    const uint64_t *w = p;
    size_t i;

    for (i = 0; i < len / sizeof *w; i++) {
        uint64_t v = w[i]; /* one load: a racing store cannot move the hit */

        if (v != PTE_POISON) {
            const uint8_t *b = (const uint8_t *) &v;
            size_t j = 0;

            for (; j < sizeof v - 1 && b[j] == POISON_FREE_BYTE; j++)
                ;
            return i * sizeof *w + j;
        }
    }
    for (i *= sizeof *w; i < len; i++)
        if (((const uint8_t *) p)[i] != POISON_FREE_BYTE)
            return i;
    return len;
}

/* Bytes of a retired page that are poisoned and checked. */
static size_t page_span(unsigned kind)
{
    return kind == POISON_PGTABLE_ROOT ? 256 * sizeof(pte_t) : __PAGESIZE;
}

static void page_check(const struct poison_page *pp)
{
    size_t span = page_span(pp->kind);
    size_t off = poison_free_find(pp->va, span);

    if (off != span)
        crash_halt(
            "poison: freed page table %p (kind %u) written after free at "
            "offset %#lx: %#lx\n",
            pp->va, pp->kind, (unsigned long) off,
            (unsigned long) ((const uint64_t *) pp->va)[off / 8]);
}

/* Poison and hold a page-table page, freeing the oldest once the ring is full.
 * kind: POISON_PGTABLE_ROOT, _HEAP (both _scalloc_page) or _PA (pa_alloc).
 */
void poison_free_pgtable(void *va, unsigned kind)
{
    struct poison_page old;

    memset(va, POISON_FREE_BYTE, page_span(kind));
    kspinlock_lock(&poison_slock);
    old = page_ring[page_next];
    page_ring[page_next].va = va;
    page_ring[page_next].kind = (uint8_t) kind;
    page_next = (page_next + 1) % POISON_PAGES;
    kspinlock_unlock(&poison_slock);
    if (old.va) {
        page_check(&old);
        cpu_pgtable_page_release(old.va, old.kind);
    }
}

/* Poison and hold a thread soul (soul_slock held; already counted out of the
 * list); returns whether the oldest held soul was checked and _sfree'd. ptr is
 * the unaligned base, size includes alignment slack.
 */
bool poison_free_soul(void *ptr, size_t size)
{
    void *old = soul_ring[soul_next].ptr;
    size_t old_size = soul_ring[soul_next].size;

    memset(ptr, POISON_FREE_BYTE, size);
    soul_ring[soul_next].ptr = ptr;
    soul_ring[soul_next].size = size;
    soul_next = (soul_next + 1) % POISON_SOULS;
    if (!old)
        return false;

    size_t off = poison_free_find(old, old_size);

    if (off != old_size)
        crash_halt(
            "poison: freed thread %p written after free at offset "
            "%#lx (thread_t is %lu bytes)\n",
            old, (unsigned long) off, (unsigned long) sizeof(thread_t));
    _sfree(old, old_size);
    return true;
}

/* A walker read a poisoned entry: it walked a page table after it was freed. */
void sv39_poison_hit(const pte_t *slot)
{
    crash_halt("poison: page-table walk read freed table %p (entry %p)\n",
               (void *) ((uintptr_t) slot & ~(uintptr_t) (__PAGESIZE - 1)),
               (const void *) slot);
}

static bool page_held(const void *va)
{
    bool held = false;

    kspinlock_lock(&poison_slock);
    for (unsigned i = 0; i < POISON_PAGES && !held; i++)
        held = page_ring[i].va == va;
    kspinlock_unlock(&poison_slock);
    return held;
}

/* Whether ptr is in the thread-soul quarantine. */
static bool soul_held(const void *ptr)
{
    unsigned long iflags = kspinlock_lock_irqsave(&soul_slock);
    bool held = false;

    for (unsigned i = 0; i < POISON_SOULS && !held; i++)
        held = soul_ring[i].ptr == ptr;
    kspinlock_unlock_irqrestore(&soul_slock, iflags);
    return held;
}

static void selftest_fail(const char *what, const void *p)
{
    crash_halt("poison: self-test failed: %s (%p)\n", what, p);
}

/* The table that entry links to, or NULL. */
static pagetable_t table_of(pte_t e)
{
    return (e & PTE_V) && !pte_walk_is_leaf(e, 1) ? PHYS_TO_PTR(PTE2PA(e))
                                                  : NULL;
}

/* Self-test on the real paths, once, at the first address space: free a page
 * table with level-zero tables from both allocators (cpu_map_pages takes the
 * heap, cpu_pte_manipulate takes pa) and a thread soul; each must be poisoned,
 * held, not handed out again, and a store into it must be found.
 */

void poison_free_selftest(void)
{
    static int done;
    address_t as = {0};
    struct mm_pte_manipulate data = {0};
    pagetable_t pgdir, l1, l0_heap, l0_pa;
    void *page;
    thread_t *thp, *next;
    size_t span;

    if (__atomic_exchange_n(&done, 1, __ATOMIC_ACQ_REL))
        return;

    if (!(pgdir = cpu_pgdir_create()))
        selftest_fail("no page directory", NULL);
    /* No access goes through these mappings: the frame is the root itself. */
    if (cpu_map_pages(pgdir, 0x1000, PTR_TO_PHYS(pgdir), __PAGESIZE,
                      PTE_V | PTE_R) != 0)
        selftest_fail("heap-table map", pgdir);
    as.cpu.pgdir = pgdir;
    data.adp = &as;
    data.start = 0x200000;
    data.end = 0x200000 + __PAGESIZE - 1;
    data.paddr = PTR_TO_PHYS(pgdir);
    data.prot = PROT_READ;
    data.op = PTE_OP_MAP;
    if (cpu_pte_manipulate(&data) != EOK)
        selftest_fail("pa-table map", pgdir);

    l1 = table_of(pgdir[0]);
    l0_heap = l1 ? table_of(l1[0]) : NULL;
    l0_pa = l1 ? table_of(l1[1]) : NULL;
    if (!l0_heap || (l1[0] & PTE_SW_PA))
        selftest_fail("no heap level-zero table", l1);
    if (!l0_pa || !(l1[1] & PTE_SW_PA))
        selftest_fail("no pa level-zero table", l1);

    cpu_pgdir_free(pgdir);

    const void *pages[] = {pgdir, l1, l0_heap, l0_pa};
    for (unsigned i = 0; i < sizeof pages / sizeof pages[0]; i++) {
        span = i == 0 ? page_span(POISON_PGTABLE_ROOT) : __PAGESIZE;
        if (poison_free_find(pages[i], span) != span)
            selftest_fail("freed table not poisoned", pages[i]);
        if (!page_held(pages[i]))
            selftest_fail("freed table not held", pages[i]);
    }
    if (pgdir[256] == PTE_POISON)
        selftest_fail("root kernel half poisoned", pgdir);
    if ((page = _scalloc_page())) {
        for (unsigned i = 0; i < sizeof pages / sizeof pages[0]; i++)
            if (page == pages[i])
                selftest_fail("held table handed out", page);
        _sfree_page(page);
    }

    /* A store into a held page is found, at its offset. */
    ((volatile uint8_t *) l0_pa)[100] = 0;
    if (poison_free_find(l0_pa, __PAGESIZE) != 100)
        selftest_fail("store into a held table missed", l0_pa);
    ((volatile uint8_t *) l0_pa)[100] = POISON_FREE_BYTE;

    if (!(thp = object_alloc(NULL, &thread_souls)))
        selftest_fail("no thread soul", NULL);
    thp->type = TYPE_THREAD;
    object_free(NULL, &thread_souls, thp);
    if (poison_free_find(thp, sizeof *thp) != sizeof *thp)
        selftest_fail("freed thread not poisoned", thp);
    if (!soul_held(thp))
        selftest_fail("freed thread not held", thp);
    if ((next = object_alloc(NULL, &thread_souls))) {
        if (next == thp)
            selftest_fail("held thread handed out", thp);
        next->type = TYPE_THREAD;
        object_free(NULL, &thread_souls, next);
    }

    kprintf(
        "poison: self-test passed (heap and pa page tables, thread "
        "soul)\n");
}

#endif /* CONFIG_DEBUG_POISON_FREE */
