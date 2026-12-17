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

/* Two free lists, both under alloc_slock: ksys_free_list for regular
 * allocations and ksys_crit_list, a contiguous reserve used only when the main
 * list fails and alloc_critical is set. A pointer in [crit_start, crit_end]
 * (IS_CRIT) is freed back to the critical list so the reserve never leaks into
 * the main list. Not per-CPU: a chunk freed onto a different list than its
 * origin could never coalesce back.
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

/* Add d (modular) to kheap_used_bytes. Called under alloc_slock in the same
 * critical section as the free-list change, so a freed block is uncounted
 * before another hart can take it.
 */
#ifndef kheap_held_locked
#define kheap_held_locked(d) \
    atomic_fetch_add_explicit(&kheap_used_bytes, (d), memory_order_relaxed)
#endif

/* Malloc (data NULL), realloc, or free (new_size 0) on the list heap selects.
 * alloc_slock (leaf, LOCK_CLASS_MEMPART) is dropped across the alloc()
 * callback, since vm_ops->mmap is too long to run under a spinlock.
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

    /* Tier 1 is the main list, 2 the critical one; IS_CRIT(data) and the
     * alloc-failed fallback both bump 1 to 2.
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
        old_size = old_size < sizeof *p ? sizeof *p : ALIGN(old_size);

        if (new_size == old_size) {
            kspinlock_unlock(&alloc_slock);
            return data;
        }
        if (new_size && new_size + sizeof *p <= old_size) {
            /* Shrink: free the tail, return the head */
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
                /* double free */
                crash();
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

            /* A moving realloc cannot keep the old block's insertion point
             * across the unlocked VM callback: allocate anew, then free the old
             * block by a fresh search. On failure the caller keeps it.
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

            if (alloc) {
                /* vm_ops->mmap may re-enter the heap */
                kspinlock_unlock(&alloc_slock);

                if (heap_tier == 2) {
                    /* the main list already failed to grow */
                    size = 0;
                } else {
                    size = alloc(new_size + sizeof *new, (void **) &new);
                }
                if (size) {
                    kspinlock_lock(&alloc_slock);
                    if ((size -= new_size)) {
                        add = PTRADD(new, new_size);
                        add->size = size;
                    }
                } else {
                    if ((heap_tier == 1) && alloc_critical) {
                        heap_tier = 2;
                        goto addmem;
                    }
                    /* failed: skip the free below */
                    new = 0;
                    data = 0;
                    kspinlock_lock(&alloc_slock);
                }
            }
        }
        if (data && new) {
            memcpy(new, data, min(new_size, old_size));
        }
    }
    if (data) {
#ifndef NDEBUG
        /* poison with a value that usually faults as an address */
        memset(data, 0x6d, old_size);
#endif

        /* Free and coalesce with both neighbours */
        if (prev && PTRADD(prev, prev->size) == data) {
            prev->size += old_size;
        } else {
            prev = data;
            prev->next = *pp;
            prev->size = old_size;
            *pp = prev;
        }
        if (PTRADD(prev, prev->size) == (p = prev->next)) {
            prev->next = p->next;
            prev->size += p->size;
        }
    }

    /* Free the surplus of a grown mapping by a second pass */
    if (add) {
        if (alloc) {
            data = add;
            old_size = add->size;
            new_size = 0;
            add = new;
            alloc = 0;
            kspinlock_unlock(&alloc_slock);
            goto addmem;
        }
        new = add;
    }

    if ((uintptr_t) new &(_MALLOC_ALIGN - 1))
        crash();

    /* A moving realloc returned above, accounted by its two calls */
    if (freeing || new)
        kheap_held_locked(held);
    kspinlock_unlock(&alloc_slock);

    return new;
}

#ifndef KERNEL_ALLOC_HOST_TEST
static void *pregrow_start;
static size_t pregrow_size;

/* Heap requests since boot finished; /sys/kstats kheap.allocs (rt-heap.h). */
_Atomic uint64_t kheap_postboot_allocs;

/* Bytes held in heap blocks (heap_block sizes), /sys/kstats kheap.used_bytes,
 * exact in alloc_slock order. Pages on page_free_list stay counted. Heap growth
 * (mm_pmem_add, _heap_alloc) is free space, subtracted by kheap_held_adjust
 * outside the lock, so a reader may be off by one in-flight growth per hart
 * (docs/kstats.md). Modular: a release adds its negation.
 */
_Atomic uint64_t kheap_used_bytes;

/* Adjust kheap_used_bytes outside _sreallocfunc (sign 1 or -1). */
void kheap_held_adjust(size_t size, int sign)
{
    uint64_t b = heap_block(size);

    atomic_fetch_add_explicit(&kheap_used_bytes,
                              sign > 0 ? b : (uint64_t) 0 - b,
                              memory_order_relaxed);
}

/* Count a post-boot request of size bytes (before any size header) from site,
 * charging it with CONFIG_RT_HEAP_PROFILE. Takes no lock and does not allocate.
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

/* Grow the heap by whole pages, from the heap_init() pregrow reserve first.
 * Returns the bytes obtained, or 0.
 */
static size_t _heap_alloc(size_t size, void **addr)
{
    size = ROUNDUP(size, __PAGESIZE);
    kspinlock_lock(&alloc_slock);
    if (size <= pregrow_size) {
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

void *_srealloc(void *data, size_t old_size, size_t new_size)
{
    if (new_size > old_size)
        heap_note(new_size, __builtin_return_address(0));
    return _sreallocfunc(data, old_size, new_size, _heap_alloc, HEAP_KER);
}

/* A misaligned block is trimmed to its aligned interior before freeing. */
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

/* Over-allocates by a page; the result cannot be freed. */
void *_scalloc_pgalign(size_t size)
{
    return scalloc_pgalign_at(size, __builtin_return_address(0));
}

/* Pages returned by _sfree_page, linked through their first word, under
 * alloc_slock.
 */
static void *page_free_list;

/* A zeroed page _sfree_page can take back. _scalloc_pgalign slack cannot be
 * freed, so pages that come and go (page tables) are recycled here and pay the
 * slack once per page ever allocated.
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

void _sfree_page(void *p)
{
    if (!p)
        return;
    kspinlock_lock(&alloc_slock);
    *(void **) p = page_free_list;
    page_free_list = p;
    kspinlock_unlock(&alloc_slock);
}

/* malloc/calloc/realloc keep the block size in a size_t header _MALLOC_ALIGN
 * bytes below the returned pointer.
 */
void free(void *data)
{
    size_t *p = data;

    if (p) {
        p = TOPTR(((char *) p - _MALLOC_ALIGN));
        _sreallocfunc(p, *p, 0, _heap_alloc, HEAP_KER);
    }
}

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

/* Boot CPU only: set up alloc_slock before the first heap operation, pregrow
 * the heap, and carve the contiguous critical reserve.
 */
void heap_init(size_t pregrow)
{
    kspinlock_init(&alloc_slock, LOCK_CLASS_MEMPART, "alloc_slock");

    if (pregrow != 0) {
        pregrow_size = _heap_alloc(pregrow, &pregrow_start);
    }

    ksys_crit_list = _smalloc(CRIT_SIZE);
    ksys_crit_list->next = NULL;
    ksys_crit_list->size = CRIT_SIZE;
    crit_start = (uintptr_t) ksys_crit_list;
    crit_end = crit_start + (CRIT_SIZE - 1);
}


/* Free p at once if it came from the critical reserve; returns 1 if so. */
int crit_sfree(void *p, size_t size)
{
    if (IS_CRIT(p)) {
        _sfree(p, size);
        return 1;
    }
    return 0;
}

#endif /* KERNEL_ALLOC_HOST_TEST */
