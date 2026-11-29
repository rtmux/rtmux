/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <limits.h>
#ifndef KERNEL_ALLOC_HOST_TEST
#include <core/globals.h>
#include <rt-heap.h>
#endif

#define ALIGN(x) \
    ((size_t) ((((size_t) (x)) + (_MALLOC_ALIGN - 1)) & ~(_MALLOC_ALIGN - 1)))
#define PTRDIFF(x, y) (((paddr_t) (x)) - ((paddr_t) (y)))
#define PTRADD(x, y) ((void *) ((char *) (x) + (y)))

struct free_entry {
    struct free_entry *next;
    size_t size;
};

/* The kernel maintains two free lists, both protected by alloc_slock:
 *   - ksys_free_list:  regular allocations.
 *   - ksys_crit_list:  pre-reserved critical pool used as a last-resort
 *                     fall-back when the main list runs out (governed
 *                     by "alloc_critical").  We always start on the
 *                     regular list and bump up to the critical list
 *                     only when alloc() fails there.  Memory freed from
 *                     the critical region (detected by IS_CRIT() —
 *                     the region was carved as one contiguous blob at
 *                     init time, so any pointer in [crit_start,crit_end]
 *                     came from the critical list) goes back to it
 *                     directly, preventing a slow leak of critical
 *                     memory into the main list.
 *
 * One-list-per-CPU was rejected for the usual coalescing reason: a chunk freed
 * onto a different list than it was allocated from creates holes that can never
 * be merged back.
 *
 * The kernel allocator is single-heap (modulo the critical sub-list): U-mode
 * roottask runs its own libc malloc with its own arena, and the kernel never
 * allocates "on behalf of roottask".
 */

struct free_entry *ksys_free_list;
struct free_entry *ksys_crit_list;
uintptr_t crit_start = ~0UL; /* to make initial IS_CRIT() fail */
uintptr_t crit_end = 0;

#define IS_CRIT(p) \
    (((uintptr_t) (p) >= crit_start) && ((uintptr_t) (p) <= crit_end))

/* The size of the block _sreallocfunc uses for a request of n bytes. */
static inline size_t heap_block(size_t n)
{
    return n <= sizeof(struct free_entry) ? sizeof(struct free_entry)
                                          : ALIGN(n);
}

/* Add d (modular: a release adds its negation) to the bytes held in heap
 * blocks, /sys/kstats kheap.used_bytes (kheap_used_bytes below). Called with
 * alloc_slock held, in the same critical section as the free-list change it
 * accounts, so the count is exact at every point of that lock's order: a block
 * freed is no longer counted when another hart can take it again.
 */
#ifndef kheap_held_locked
#define kheap_held_locked(d) \
    atomic_fetch_add_explicit(&kheap_used_bytes, (d), memory_order_relaxed)
#endif

/* _sreallocfunc — the heart of the kernel allocator.
 *
 * Heap choice is an explicit caller-supplied argument: HEAP_KER for the regular
 * kernel free list, HEAP_KER_CRIT to start directly on the critical sub-list.
 * alloc_slock — a leaf kspinlock under LOCK_CLASS_MEMPART — guards both lists;
 * it is dropped across the alloc() callback (vm_ops->mmap is far too long to
 * hold under a spinlock) and re-taken on return. Every exit path drops the
 * lock.
 *
 * Parameters:
 *   data     : existing allocation for realloc/free, or NULL for a fresh malloc
 *   old_size : size of the existing allocation (0 for a fresh malloc)
 *   new_size : requested new size (0 to free)
 *   alloc    : callback that obtains more memory from VM
 *   heap     : which free list to start on (HEAP_KER or HEAP_KER_CRIT)
 * Return value: pointer to the (re)allocated block, or NULL.
 */
void *_sreallocfunc(void *data,
                    size_t old_size,
                    size_t new_size,
                    size_t (*alloc)(size_t size, void **addr),
                    enum heap_choice heap)
{
    struct free_entry *p, *prev, *new, **pp, **fit, *add;
    uint64_t held; /* the change in held bytes if the call succeeds */
    int heap_tier, freeing = !new_size;

    if (new_size) {
        new_size = new_size <= sizeof *p ? sizeof *p : ALIGN(new_size);
    }
    held = (uint64_t) new_size -
           (data && old_size ? (uint64_t) heap_block(old_size) : 0);

    if ((uintptr_t) data & (_MALLOC_ALIGN - 1))
        crash();

    add = 0;

    /* Map heap_choice to the heap tier:
     *   heap_tier = 1: kernel main heap
     *   heap_tier = 2: kernel critical heap
     * The IS_CRIT(data) check below may bump tier 1 to 2 when freeing a pointer
     * that originated from the critical region; the alloc-failed fallback may
     * also bump 1 to 2 via "goto addmem".
     */
    heap_tier = (heap == HEAP_KER_CRIT) ? 2 : 1;
addmem:
    kspinlock_lock(&alloc_slock);
    if ((heap_tier == 1) && !IS_CRIT(data)) {
        fit = &ksys_free_list;
    } else {
        heap_tier = 2;
        fit = &ksys_crit_list;
    }
    pp = fit;

    p = prev = new = 0;
    if (data && old_size) {
        /* realloc and free */
        old_size = old_size < sizeof *p ? sizeof *p : ALIGN(old_size);

        if (new_size == old_size) {
            /* If no size change, we are done */
            kspinlock_unlock(&alloc_slock);
            return data;
        }
        if (new_size && new_size + sizeof *p <= old_size) {
            /* If shrinking, change to a free, but keep "new" to return */
            new = data;
            data = PTRADD(data, new_size);
            old_size -= new_size;
            new_size = 0;
        }

        for (pp = fit, fit = 0, prev = 0; (p = *pp); pp = &(prev = p)->next) {
            if (new_size && (p->size == new_size ||
                             (!fit && p->size >= new_size + sizeof *p))) {
                fit = pp;
            }

            if (data && ((uintptr_t) data >= (uintptr_t) p &&
                         (uintptr_t) data < ((uintptr_t) p + p->size))) {
                /* freed an already freed area */
                crash();

                /* NOTREACHED */
                kspinlock_unlock(&alloc_slock);
                return 0;
            }

            if (data && (uintptr_t) p > (uintptr_t) data) {
                break;
            }
        }
    }

    if (new_size) {
        if (data && PTRADD(data, old_size) == p) {
            if (new_size == old_size + p->size) {
                *pp = p->next;
                kheap_held_locked(held);
                kspinlock_unlock(&alloc_slock);
                return data;
            } else if (new_size + sizeof *p <= old_size + p->size) {
                /* We must save "*p" as prev may overlap */
                struct free_entry save = *p;

                prev = PTRADD(data, new_size);
                prev->size = (old_size + save.size) - new_size;
                prev->next = save.next;
                *pp = prev;

                kheap_held_locked(held);
                kspinlock_unlock(&alloc_slock);
                return data;
            }
        }

        for (fit = fit ? fit : pp; (new = *fit); fit = &new->next) {
            if (new->size == new_size) {
                *fit = new->next;
                if (prev == new) {
                    pp = fit;
                    prev = 0;
                }
                break;
            }
            if (new->size >= new_size + sizeof *new) {
                p = PTRADD(new, new_size);
                p->size = new->size - new_size;
                p->next = new->next;
                *fit = p;
                if (prev == new) {
                    pp = &p->next;
                    prev = p;
                }
                break;
            }
        }

        if (!new) {
            size_t size;

            /* A moving realloc cannot retain the old block's insertion position
             * across an unlocked VM callback. Finish the new allocation
             * independently, then return the old block through a fresh, locked
             * search of its own heap tier. On failure the caller continues to
             * own the old block.
             */
            if (data) {
                kspinlock_unlock(&alloc_slock);
                new = _sreallocfunc(NULL, 0, new_size, alloc,
                                    heap_tier == 2 ? HEAP_KER_CRIT : HEAP_KER);
                if (new) {
                    memcpy(new, data, min(new_size, old_size));
                    _sreallocfunc(data, old_size, 0, NULL, heap);
                }
                return new;
            }

            /* when allocating make sure there is enough room of a new free
             * entry
             */
            if (alloc) {
                /* Drop the heap lock across the alloc() callback — vm_ops->mmap
                 * is unsafe under a spinlock and may itself take other heap
                 * locks recursively.
                 */
                kspinlock_unlock(&alloc_slock);

                if (heap_tier == 2) {
                    /* If we're working the critical list, we know there's no
                     * memory available from the vm_ops.
                     */
                    size = 0;
                } else {
                    size = alloc(new_size + sizeof *new, (void **) &new);
                }
                if (size) {
                    /* Re-take alloc_slock before mutating the kernel free list
                     * below.
                     */
                    kspinlock_lock(&alloc_slock);
                    if ((size -= new_size)) {
                        add = PTRADD(new, new_size);
                        add->size = size;
                    }
                } else {
                    /* NYI: Before going to the critical list or failing the
                     * allocation, we should tell all the soul_t lists to free
                     * any unneeded entries.
                     */
                    if ((heap_tier == 1) && alloc_critical) {
                        /* alloc failed and it's critical. Try again from the
                         * critical list (addmem will re-acquire alloc_slock).
                         */
                        heap_tier = 2;
                        goto addmem;
                    }
                    /* alloc failed, make sure we don't do a free */
                    new = 0;
                    data = 0;

                    /* Re-take the lock so the single exit point at function end
                     * has matching state.
                     */
                    kspinlock_lock(&alloc_slock);
                }
            }
        }
        if (data && new) {
            /* realloc to new area, so copy old data over */
            memcpy(new, data, min(new_size, old_size));
        }
    }
    if (data) {
#ifndef NDEBUG

        /* Erase data currently there - we pick something that will usually
         * generate an illegal address
         */
        memset(data, 0x6d, old_size);
#endif

        /* Free old entry, and coalesce if possible */
        if (prev && PTRADD(prev, prev->size) == data) {
            /* Previous free entry connects to this entry so join them */
            prev->size += old_size;
        } else {
            /* Make a new free entry for this data */
            prev = data;
            prev->next = *pp;
            prev->size = old_size;
            *pp = prev;
        }
        if (PTRADD(prev, prev->size) == (p = prev->next)) {
            /* Join this area with the free entry following this one */
            prev->next = p->next;
            prev->size += p->size;
        }
    }

    /* When allocating memory, extra was allocated, so add it to the free list
     */
    if (add) {
        if (alloc) {
            data = add;
            old_size = add->size;
            new_size = 0;
            add = new;
            alloc = 0;

            /* alloc_slock is currently held — drop it before goto so addmem's
             * re-acquire doesn't deadlock against ourselves.
             */
            kspinlock_unlock(&alloc_slock);
            goto addmem;
        }
        new = add;
    }

    if ((uintptr_t) new &(_MALLOC_ALIGN - 1))
        crash();

    /* A moving realloc returned above, its two halves accounted on their own;
     * here a free always succeeds and an allocation when it found a block.
     */
    if (freeing || new)
        kheap_held_locked(held);
    kspinlock_unlock(&alloc_slock);

    return new;
}

#ifndef KERNEL_ALLOC_HOST_TEST
static void *pregrow_start;
static size_t pregrow_size;

/* Kernel heap allocation requests since the boot hart entered its idle loop;
 * /sys/kstats kheap.allocs. See kernel/include/rt-heap.h.
 */
_Atomic uint64_t kheap_postboot_allocs;

/* Bytes the kernel holds in heap blocks: what _sreallocfunc has handed out and
 * not taken back, in the block sizes it carves (heap_block), counted inside its
 * alloc_slock critical sections (kheap_held_locked) and so exact in that lock's
 * order; mm_mmap's anonymous mappings are such blocks until mm_munmap.
 * /sys/kstats kheap.used_bytes. Boot-time blocks count, the critical reserve
 * among them; a block served from that reserve counts again while it is held,
 * and a page kept on page_free_list for _scalloc_page stays counted. Memory
 * added to the heap (mm_pmem_add) and the mappings the heap grows by
 * (_heap_alloc) are free space, not blocks: kheap_held_adjust takes them back
 * out, outside the lock, so while a growth is in flight a reader can see its
 * mapping counted as a block, or its new block not yet counted: at most one
 * growth per hart, each its mapping's size (docs/kstats.md). Modular
 * arithmetic: a release subtracts by adding its negation.
 */
_Atomic uint64_t kheap_used_bytes;

/* Count size bytes as held (sign 1) or no longer held (sign -1) outside
 * _sreallocfunc: see kheap_used_bytes.
 */
void kheap_held_adjust(size_t size, int sign)
{
    uint64_t b = heap_block(size);

    atomic_fetch_add_explicit(&kheap_used_bytes,
                              sign > 0 ? b : (uint64_t) 0 - b,
                              memory_order_relaxed);
}

/* Count one allocation request of size bytes made at site (the caller of the
 * public entry point) once boot is over: the bytes the caller asked for, before
 * malloc, calloc or realloc add their size header, and with
 * CONFIG_RT_HEAP_PROFILE charge it to the path that made it. Called before the
 * allocator takes alloc_slock; neither step takes a lock or allocates.
 */
static inline void heap_note(size_t size, const void *site)
{
    if (!__atomic_load_n(&pcpu_array[boot_cpunum].pc_alive, __ATOMIC_RELAXED))
        return;
    atomic_fetch_add_explicit(&kheap_postboot_allocs, 1, memory_order_relaxed);
#ifdef CONFIG_RT_HEAP_PROFILE
    rt_heap_note(size, site);
#else
    (void) size;
    (void) site;
#endif
}

/* Obtain more memory from VM for the kernel heap.
 *
 * Rounds the request up to a page, satisfying it from the pre-grown reserve set
 * up by heap_init() when possible, otherwise mapping fresh anonymous pages via
 * vm_ops->mmap. Parameters:
 *   size : number of bytes requested
 *   addr : receives the base address of the obtained region
 * Return value: number of bytes actually obtained, or 0 on failure.
 */
static size_t _heap_alloc(size_t size, void **addr)
{
    size = ROUNDUP(size, __PAGESIZE);
    kspinlock_lock(&alloc_slock);
    if (size <= pregrow_size) {
        /* Can use the memory that was pre-allocated by heap_init() */
        *addr = pregrow_start;
        pregrow_size -= size;
        pregrow_start = (uint8_t *) pregrow_start + size;
        kspinlock_unlock(&alloc_slock);
        return size;
    }

    kspinlock_unlock(&alloc_slock);

    if (vm_ops->mmap(0, NULL, 0, size, PROT_READ | PROT_WRITE | PROT_EXEC,
                     MAP_ANON | MAP_PRIVATE, 0, 0, _MALLOC_ALIGN, 0, NOFD, addr,
                     &size) != EOK) {
        return 0;
    }
    /* The mapping becomes heap free space; the caller counts its block. */
    kheap_held_adjust(size, -1);
    return size;
}

/* Kernel-internal wrappers (_smalloc / _sfree / _scalloc / _srealloc). Single
 * heap (HEAP_KER, with HEAP_KER_CRIT as fall-back inside _sreallocfunc).
 */

/* Resize a kernel-heap allocation. Parameters:
 *   data     : existing block (NULL allocates)
 *   old_size : current size of the block
 *   new_size : requested new size
 * Return value: pointer to the resized block, or NULL.
 */
void *_srealloc(void *data, size_t old_size, size_t new_size)
{
    if (new_size > old_size)
        heap_note(new_size, __builtin_return_address(0));
    return _sreallocfunc(data, old_size, new_size, _heap_alloc, HEAP_KER);
}

/* Free a kernel-heap allocation.
 *
 * Re-aligns a misaligned pointer/size pair to the allocator's alignment before
 * returning the block to the free list. Parameters:
 *   data : block to free
 *   size : size of the block
 */
void _sfree(void *data, size_t size)
{
    if ((uintptr_t) data & (_MALLOC_ALIGN - 1)) {
        size -= _MALLOC_ALIGN - ((uintptr_t) data & (_MALLOC_ALIGN - 1));
        size &= ~(_MALLOC_ALIGN - 1);
        data = (char *) data + _MALLOC_ALIGN -
               ((uintptr_t) data & (_MALLOC_ALIGN - 1));
    };
    _sreallocfunc(data, size, 0, _heap_alloc, HEAP_KER);
}

/* Allocate uninitialized memory from the kernel heap. Parameters:
 *   size : number of bytes
 * Return value: pointer to the allocation, or NULL.
 */
void *_smalloc(size_t size)
{
    heap_note(size, __builtin_return_address(0));
    return _sreallocfunc(0, 0, size, _heap_alloc, HEAP_KER);
}

/* _scalloc for the caller at site (counted by heap_note). */
static void *scalloc_at(size_t size, const void *site)
{
    void *p;

    heap_note(size, site);
    if ((p = _sreallocfunc(0, 0, size, _heap_alloc, HEAP_KER))) {
        memset(p, 0, size);
    }
    return p;
}

/* Allocate zeroed memory from the kernel heap. Parameters:
 *   size : number of bytes
 * Return value: pointer to the zeroed allocation, or NULL.
 */
void *_scalloc(size_t size)
{
    return scalloc_at(size, __builtin_return_address(0));
}

/* _scalloc_pgalign for the caller at site. */
static void *scalloc_pgalign_at(size_t size, const void *site)
{
    void *raw = scalloc_at(size + __PAGESIZE, site);
    if (!raw)
        return NULL;
    return (void *) (((uintptr_t) raw + __PAGESIZE - 1) & ~(__PAGESIZE - 1));
}

/* Allocate zeroed memory aligned to a page boundary. Over-allocates by one page
 * to guarantee alignment. The returned pointer cannot be individually freed.
 */
void *_scalloc_pgalign(size_t size)
{
    return scalloc_pgalign_at(size, __builtin_return_address(0));
}

/* Free pages handed back by _sfree_page, linked through their first word and
 * guarded by alloc_slock.
 */
static void *page_free_list;

/* Allocate one zeroed, page-aligned page that _sfree_page can take back. A
 * _scalloc_pgalign block cannot be freed exactly (its alignment slack is lost),
 * so pages that come and go, such as page tables, are recycled here instead:
 * the slack is paid once per page ever allocated, not once per allocation.
 * Return value: the page, or NULL.
 */
void *_scalloc_page(void)
{
    void *p;

    kspinlock_lock(&alloc_slock);
    if ((p = page_free_list))
        page_free_list = *(void **) p;
    kspinlock_unlock(&alloc_slock);
    if (!p)
        return scalloc_pgalign_at(__PAGESIZE, __builtin_return_address(0));
    memset(p, 0, __PAGESIZE);
    return p;
}

/* Return a page from _scalloc_page for reuse. Parameters:
 *   p : the page (NULL is a no-op)
 */
void _sfree_page(void *p)
{
    if (!p)
        return;
    kspinlock_lock(&alloc_slock);
    *(void **) p = page_free_list;
    page_free_list = p;
    kspinlock_unlock(&alloc_slock);
}

/* Free a block allocated by malloc/calloc/realloc.
 *
 * The block's size is recovered from the size_t header stored just below the
 * returned pointer. Parameters:
 *   data : block to free (NULL is a no-op)
 */
void free(void *data)
{
    size_t *p = data;

    if (p) {
        p = TOPTR(((char *) p - _MALLOC_ALIGN));
        _sreallocfunc(p, *p, 0, _heap_alloc, HEAP_KER);
    }
}

/* Allocate memory with a size header for later free()/realloc().
 *
 * Over-allocates by _MALLOC_ALIGN to stash the size below the returned pointer.
 * Parameters:
 *   size : number of bytes requested
 * Return value: pointer to the allocation, or NULL.
 */
void *malloc(size_t size)
{
    size_t *p;

    heap_note(size, __builtin_return_address(0));
    size += _MALLOC_ALIGN;
    if ((p = _sreallocfunc(0, 0, size, _heap_alloc, HEAP_KER))) {
        *p = size;
        p = TOPTR(((char *) p + _MALLOC_ALIGN));
    }
    return p;
}

/* Allocate zeroed memory with a size header for later free()/realloc().
 * Parameters:
 *   size : size of each element
 *   num  : number of elements
 * Return value: pointer to the zeroed allocation, or NULL.
 */
void *calloc(size_t size, size_t num)
{
    size_t *p;

    size = size * num;
    heap_note(size, __builtin_return_address(0));
    size += _MALLOC_ALIGN;
    if ((p = _sreallocfunc(0, 0, size, _heap_alloc, HEAP_KER))) {
        memset(p, 0x00, size);
        *p = size;
        p = TOPTR(((char *) p + _MALLOC_ALIGN));
    }
    return p;
}

/* Resize a block allocated by malloc/calloc/realloc.
 *
 * Recovers the old size from the header below "data", then re-stamps the header
 * on the resized block. Parameters:
 *   data : existing block (NULL allocates)
 *   size : requested new size (0 frees and returns NULL)
 * Return value: pointer to the resized block, or NULL.
 */
void *realloc(void *data, size_t size)
{
    size_t *p, old_size;

    old_size = 0;
    if ((p = data)) {
        p = TOPTR(((char *) p - _MALLOC_ALIGN));
        old_size = *p;
    }
    if (size) {
        if (size + _MALLOC_ALIGN > old_size)
            heap_note(size, __builtin_return_address(0));
        size += _MALLOC_ALIGN;
    }
    if ((p = _sreallocfunc(p, old_size, size, _heap_alloc, HEAP_KER))) {
        if (size) {
            *p = size;
            p = TOPTR(((char *) p + _MALLOC_ALIGN));
        } else {
            p = 0;
        }
    }
    return p;
}

#define CRIT_SIZE (4 * __PAGESIZE)

/* Initialize the kernel heap.
 *
 * Sets up alloc_slock, optionally pre-grows the heap, and carves out the
 * contiguous critical-allocation reserve. Runs once at boot on the boot CPU
 * only, so it is uncontended. Parameters:
 *   pregrow : number of bytes to pre-allocate for the main heap (0 to skip)
 */
void heap_init(size_t pregrow)
{
    /* alloc_slock must be ready before the very first heap operation:
     * _heap_alloc / _smalloc below both go through _sreallocfunc which
     * unconditionally takes alloc_slock on the kernel-heap path. We are still
     * single-CPU here (boot CPU only), so the init itself is uncontended.
     */
    kspinlock_init(&alloc_slock, LOCK_CLASS_MEMPART, "alloc_slock");

    if (pregrow != 0) {
        /* Should I loop with smaller sizes if the alloc fails? */
        pregrow_size = _heap_alloc(pregrow, &pregrow_start);
    }

    /* Preallocate some pages of memory for critical allocations. We only dip
     * into these when the alloc_critical counter is non-zero
     */

    ksys_crit_list = _smalloc(CRIT_SIZE);
    ksys_crit_list->next = NULL;
    ksys_crit_list->size = CRIT_SIZE;
    crit_start = (uintptr_t) ksys_crit_list;
    crit_end = crit_start + (CRIT_SIZE - 1);
}


/* Free a block back to the critical reserve if it came from there. Parameters:
 *   p    : block to free
 *   size : size of the block
 * Return value: 1 if the block was from the critical area and freed, 0
 * otherwise.
 */
int crit_sfree(void *p, size_t size)
{
    /* If the pointer is from the critical area, we want to put it back in the
     * critical free list as soon as possible so that it's available for future
     * allocations.
     */
    if (IS_CRIT(p)) {
        _sfree(p, size);
        return 1;
    }
    return 0;
}

#endif /* KERNEL_ALLOC_HOST_TEST */
