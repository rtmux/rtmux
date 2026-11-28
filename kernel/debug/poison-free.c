/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * Freed-memory poisoning (CONFIG_DEBUG_POISON_FREE).
 *
 * A page-table page that cpu_pgdir_free gives up, and a thread soul that
 * object_free gives up, is filled with POISON_FREE_BYTE and held in a FIFO
 * quarantine instead of going back to its allocator. It stays in the kernel's
 * direct map, so a late use of it does not land on another owner's data:
 *
 *   - a pointer loaded from a poisoned thread soul is 0x6b6b6b6b6b6b6b6b, a
 *     non-canonical Sv39 address, so the fault report names the poison;
 *   - a software page-table walk that reads a poisoned entry crashes in
 *     sv39_poison_hit, naming the entry (SV39_POISON_CHECK in sv39-lookup.h);
 *     a hardware walk finds a leaf with reserved bits set and page-faults;
 *   - a store into a quarantined page or soul is found when it leaves the
 *     quarantine: the bytes are checked before the memory is freed for real,
 *     and a changed byte crashes, naming the object and the offset.
 *
 * Limits. The quarantine holds the last POISON_PAGES page-table pages and the
 * last POISON_SOULS thread souls; an older one goes back to its allocator and
 * can be handed out again, after which a stale use reads its new owner's data
 * and is not caught. A store is only found when the page or soul leaves the
 * quarantine, not when it happens, and one that writes the poison byte itself
 * is missed. A root page keeps its kernel half (L2 entries 256..511) so a hart
 * still on that satp can take traps: only the user half is poisoned and
 * checked. Other kernel objects and the address_t (poisoned in mm_mdestroy, but
 * freed at once) are not held.
 */

#include <core/globals.h>
#include <cpu-paging.h>
#include <sv39-lookup.h>
#include <cpu-pgtable.h>
#include "as.h"

#ifdef CONFIG_DEBUG_POISON_FREE

_Static_assert(PTE_POISON == 0x0101010101010101UL * POISON_FREE_BYTE,
               "PTE_POISON must be POISON_FREE_BYTE in every byte");

/* The kernel heap is a fixed pregrow (8 MiB by default), and a heap page-table
 * page costs two pages of it (_scalloc_page alignment slack), so the holds stay
 * well under it: a deeper hold starved thread and process creation.
 */
#define POISON_PAGES 256
#define POISON_SOULS 128

struct poison_page {
    void *va;
    uint8_t kind;
};

/* The page-table quarantine: a ring of the last POISON_PAGES pages retired,
 * guarded by poison_slock, a leaf: the evicted page is checked and freed after
 * it is dropped.
 */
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

/* Offset of the first byte in [p, p + len) that is not POISON_FREE_BYTE, or len
 * when all are.
 */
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

/* Retire a page-table page: poison it and hold it, freeing the oldest held page
 * once the ring is full. kind says which allocator it came from and whether it
 * is a root (POISON_PGTABLE_*). Parameters:
 *   va   : the page, through the direct map
 *   kind : POISON_PGTABLE_ROOT, _HEAP (both _scalloc_page) or _PA (pa_alloc)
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

/* Retire a thread soul with soul_slock held: poison it and hold it; the oldest
 * held soul is checked and returned to the heap (_sfree, which also takes back
 * a critical-pool block). The caller has already counted the soul out of the
 * list (used and total), as for a heap return.
 *
 * Returns whether a held soul went back to the heap. Parameters:
 *   ptr  : the soul's unaligned base
 *   size : its size, alignment slack included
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
    return (e & PTE_V) && !sv39_is_leaf(e) ? PHYS_TO_PTR(PTE2PA(e)) : NULL;
}

/* Check the option on the real paths once, when the first address space is made
 * (pa is up by then): build a page table whose level-zero tables come from both
 * allocators (cpu_map_pages takes the heap, cpu_pte_manipulate takes pa), free
 * it with cpu_pgdir_free, and free a thread soul with object_free. Each freed
 * page and the soul must be poisoned and held, the allocators must not hand
 * them out again, and a byte changed in a held page must be found.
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
