/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "as.h"
#include "pa-pq.h"
#include "root-process.h"


/* The page-aligned object range a resize added or removed: [lo, hi). */
struct resize_span {
    uint64_t lo;
    uint64_t hi;
};

/* The part of mapping mm that maps span, as the VAs [*startp, *endp]; 0 when
 * the mapping does not reach the span.
 */
static int span_vaddrs(const struct mm_map *mm,
                       const struct resize_span *span,
                       uintptr_t *startp,
                       uintptr_t *endp)
{
    uint64_t first = (uint64_t) mm->offset;
    uint64_t lo = max(span->lo, first);
    uint64_t hi = min(span->hi, first + (mm->end - mm->start) + 1);

    if (lo >= hi)
        return 0;
    *startp = mm->start + (uintptr_t) (lo - first);
    *endp = mm->start + (uintptr_t) (hi - 1 - first);
    return 1;
}


/* Map [start, end], pages of a shared file mapping, one region of a page table
 * at a time, so that no failure has entries of an earlier region to take back,
 * which a process may have stored through. In a region that cannot be mapped
 * whole the pages go one by one: a page the file's server does not give stays
 * marked, and the others do not stay with it. The first page that takes too
 * long (or the end of the process) ends it, as the server would hold up every
 * other one as long, and so do GROWN_BAD_RUN pages in a row that fail: a server
 * that answers every read with an error would be asked for each page of the
 * growth, with the locks held.
 *
 * Return value: ETIMEDOUT if the server is not to be asked again, else EOK.
 */
#define GROWN_BAD_RUN 16
static int map_file_pages(struct mm_map **mmp,
                          uintptr_t start,
                          uintptr_t end,
                          unsigned flags)
{
    uintptr_t last;
    unsigned bad = 0; /* the pages in a row that failed, up to here */

    for (uintptr_t va = ADDR_PAGE(start); va <= end; va = last + 1) {
        last = min(end, va | (PTE_CHUNK - 1));
        if (memory_reference(mmp, va, last, flags, NULL) == EOK) {
            bad = 0;
            continue;
        }
        for (; va <= last; va += __PAGESIZE) {
            int r = memory_reference(mmp, va, va, flags, NULL);

            if (r == ESRCH)
                return EOK;
            if (r == ETIMEDOUT)
                return r;
            bad = r == EOK ? 0 : bad + 1;
            if (bad == GROWN_BAD_RUN)
                return ETIMEDOUT;
        }
    }
    return EOK;
}


/* Map the pages of process pid's mappings of obp in span, with pid's address
 * space and the object locked, as mmap's setup_mappings does: a writable
 * MAP_PRIVATE mapping is privatized here, which changes pid's map list. Pages
 * past the object's current end (it may have shrunk again since the growth) are
 * marked instead (MR_TRUNC). What cannot be mapped stays marked, so touching it
 * is SIGBUS: the whole range, or pages of it (map_file_pages).
 *
 * *slow is set once the server of a mapped file has taken too long for a page,
 * or has failed a run of them (map_file_pages). From then on only the pages the
 * object holds already are mapped, and a writable MAP_PRIVATE mapping, which
 * needs all of its range, stays marked: each mapping would else wait as long
 * again, with the locks held and the caller's client (or the parent of a
 * process that exits) waiting for all.
 */
static void map_grown_in(pid_t pid,
                         path_object_t *obp,
                         const struct resize_span *grown,
                         bool *slow)
{
    root_process_t *tmp = root_proc(pid);
    struct resize_span span = *grown;
    struct mm_map *mm;

    (void) proc_wlock_adp(pid);
    proc_lock_owner_mark(pid);
    memobj_lock(obp);
    span.hi = min(span.hi, (uint64_t) ROUNDUP(atomic_load(&obp->mem.mm.size),
                                              __PAGESIZE));
    mm = tmp->map.head;
    while (mm) {
        uintptr_t start;
        uintptr_t end;
        unsigned flags;
        int r;

        if (!mm->obj_ref || mm->obj_ref->obp != obp ||
            mm->obj_ref->adp != tmp->adp ||
            !span_vaddrs(mm, &span, &start, &end)) {
            mm = mm->next;
            continue;
        }
        flags = (mm->mmap_flags & PROT_WRITE) ? MR_WRITE | MR_TRUNC : MR_TRUNC;
        if (*slow) {
            if ((flags & MR_WRITE) &&
                (mm->mmap_flags & MAP_TYPE) == MAP_PRIVATE) {
                mm = mm->next;
                continue;
            }
            flags |= MR_NOINIT;
        }

        /* memory_reference() may replace mm; carry on after what it left. */
        if (obp->hdr.type == OBJECT_MEM_FD &&
            (mm->mmap_flags & MAP_TYPE) == MAP_SHARED)
            r = map_file_pages(&mm, start, end, flags);
        else
            r = memory_reference(&mm, start, end, flags, NULL);
        if (r == ETIMEDOUT)
            *slow = true;
        mm = mm->next;
    }
    memobj_unlock(obp);
    proc_unlock_adp(pid);
}

/* Objects with a growth whose mappings are not made yet (MM_MEM_GROW_PENDING):
 * as_resize queues one, under its object lock, and vm_grow_drain makes the
 * mappings once the caller holds no lock. Each queue entry holds a clone of the
 * object, which the drain drops, and counts in mm.grow_busy until its mappings
 * are made, so that the thread that grew an object can wait for them whichever
 * thread makes them. grow_mutex guards the queue, grow_busy and grow_tid, and
 * is held only to change or wait on them, with no other lock taken under it.
 *
 * Any thread takes the growth of a shared memory object, but that of a file
 * only the thread that queued it (grow_tid) or one whose client waits for that
 * object (grow_take). A write-back queues it with the object lock held and then
 * waits for the file's server without a limit, and the mapping itself reads
 * from that server: any other request that took it would wait for both, and if
 * it is the server's own (an mmap() for its heap), neither would ever end.
 */
static pthread_mutex_t grow_mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t grow_done = PTHREAD_COND_INITIALIZER;
static path_object_t *grow_queue;
/* The growths queued or being mapped, of all objects. */
static _Atomic unsigned grow_total;

/* Record that obp grew from oldsize bytes (page aligned) and needs its existing
 * mappings made over the new pages. Called with the object locked, by as_resize
 * and for a mapped file that has grown (take_size); only an object some mapping
 * marked past its end needs it.
 */
void grow_pending(path_object_t *obp, uint64_t oldsize)
{
    if (!(obp->mem.mm.flags & MM_MEM_HAS_BAD_PAGE) || !obp->mem.mm.refs)
        return;
    if (obp->mem.mm.flags & MM_MEM_GROW_PENDING) {
        obp->mem.mm.grow_from = min(obp->mem.mm.grow_from, (off64_t) oldsize);
        return;
    }
    obp->mem.mm.flags |= MM_MEM_GROW_PENDING;
    obp->mem.mm.grow_from = (off64_t) oldsize;
    (void) path_object_clone(obp);
    pthread_mutex_lock(&grow_mutex);
    obp->mem.mm.grow_next = grow_queue;
    obp->mem.mm.grow_tid = (int) pthread_self();
    __atomic_add_fetch(&obp->mem.mm.grow_busy, 1, __ATOMIC_RELAXED);
    atomic_fetch_add(&grow_total, 1);
    __atomic_store_n(&grow_queue, obp, __ATOMIC_RELEASE);
    pthread_mutex_unlock(&grow_mutex);
}

/* The lowest pid above after that has a mapping of obp, or 0 when none has. */
static pid_t next_mapper(path_object_t *obp, pid_t after)
{
    struct mm_object_ref * or ;
    pid_t next = 0;

    for (or = obp->mem.mm.refs; or ; or = or->next) {
        if (or->pid > after && (!next || or->pid < next))
            next = or->pid;
    }
    return next;
}

/* Map the pending growth of one object into every existing mapping of it, so
 * that a mapping made while those pages were past the end (marked by
 * memory_reference with MR_TRUNC, or by a shrink) reaches them without a remap,
 * as POSIX expects once the object covers the page. The mapping processes are
 * visited one at a time in pid order, each found under the object lock and then
 * mapped with its own address-space lock taken first (mmap's order); the order
 * makes the walk end however the mappings change meanwhile, and it needs no
 * memory.
 */
static void map_grown(path_object_t *obp)
{
    struct resize_span grown;
    bool slow = false;
    pid_t pid = 0;

    memobj_lock(obp);
    obp->mem.mm.flags &= ~(unsigned) MM_MEM_GROW_PENDING;
    grown.lo = (uint64_t) obp->mem.mm.grow_from;
    grown.hi = (uint64_t) ROUNDUP(atomic_load(&obp->mem.mm.size), __PAGESIZE);
    while (grown.lo < grown.hi && (pid = next_mapper(obp, pid))) {
        memobj_unlock(obp);
        map_grown_in(pid, obp, &grown, &slow);
        memobj_lock(obp);
    }
    memobj_unlock(obp);
}

/* Take the first queued growth this thread may map out of the queue, or NULL:
 * one of a shared memory object, one this thread queued, or one of grown. The
 * caller holds grow_mutex.
 */
static path_object_t *grow_take(const path_object_t *grown)
{
    path_object_t **owner = &grow_queue;
    path_object_t *obp;

    for (; (obp = *owner); owner = &obp->mem.mm.grow_next) {
        if (obp->hdr.type != OBJECT_MEM_FD || obp == grown ||
            obp->mem.mm.grow_tid == (int) pthread_self()) {
            __atomic_store_n(owner, obp->mem.mm.grow_next, __ATOMIC_RELAXED);
            break;
        }
    }
    return obp;
}

/* vm_grow_drain — make the mappings of the pending growths (see grow_pending),
 * but for those of files that other threads have queued and are to make. When
 * grown is not NULL, also wait until grown has no growth left whose mappings
 * another drain is still making, so the caller that grew it can answer its
 * client knowing every mapping reaches the new pages. The caller holds no
 * object or address-space lock; every path that resizes with such a lock held
 * drains once it has dropped them, and keeps a reference on grown.
 */
void vm_grow_drain(path_object_t *grown)
{
    /* Most calls find nothing to do: skip the mutex then. A growth queued after
     * this check is drained by the thread that queued it.
     */
    if (!__atomic_load_n(&grow_queue, __ATOMIC_ACQUIRE) &&
        (!grown ||
         !__atomic_load_n(&grown->mem.mm.grow_busy, __ATOMIC_ACQUIRE)))
        return;
    pthread_mutex_lock(&grow_mutex);
    for (;;) {
        path_object_t *obp = grow_take(grown);

        if (!obp) {
            if (!grown || !grown->mem.mm.grow_busy)
                break;
            pthread_cond_wait(&grow_done, &grow_mutex);
            continue;
        }
        pthread_mutex_unlock(&grow_mutex);
        map_grown(obp);
        pthread_mutex_lock(&grow_mutex);
        if (__atomic_sub_fetch(&obp->mem.mm.grow_busy, 1, __ATOMIC_RELEASE) ==
            0)
            pthread_cond_broadcast(&grow_done);
        atomic_fetch_sub(&grow_total, 1);
        pthread_mutex_unlock(&grow_mutex);
        path_object_done(obp);
        pthread_mutex_lock(&grow_mutex);
    }
    pthread_mutex_unlock(&grow_mutex);
}


/* vm_grow_drain_range — wait until the files mapped in [vaddr, vaddr + len) of
 * process pid have no growth left whose mappings are still being made, so that
 * an msync() which found one answers knowing the new pages are there, whichever
 * thread maps them. Called with no lock held; a process whose image is no
 * longer generation gen has nobody to answer.
 */
void vm_grow_drain_range(pid_t pid, uint32_t gen, uintptr_t vaddr, size_t len)
{
    uintptr_t last = vaddr + len - 1;

    while (atomic_load(&grow_total) && vaddr <= last) {
        path_object_t *grown = NULL;
        struct mm_map *mm;

        if (proc_wlock_adp_of(pid, gen) != EOK)
            return;
        for (mm = root_proc(pid)->map.head; mm && mm->start <= last;
             mm = mm->next) {
            if (mm->end >= vaddr && mm->obj_ref &&
                __atomic_load_n(&mm->obj_ref->obp->mem.mm.grow_busy,
                                __ATOMIC_ACQUIRE)) {
                grown = path_object_clone(mm->obj_ref->obp);
                vaddr = mm->end + 1;
                break;
            }
        }
        proc_unlock_adp(pid);
        if (!grown)
            return;
        vm_grow_drain(grown);
        path_object_done(grown);
    }
}


/* vm_grow — grow obp to at least size bytes and map what the growth made
 * reachable in existing mappings. The size check and the resize are one hold of
 * the object lock, so a concurrent change cannot turn the call into a shrink.
 * Called with no object or address-space lock held.
 *
 * Returns EOK or an errno from the resize.
 */
int vm_grow(path_object_t *obp, size_t size)
{
    int r = EOK;

    memobj_lock(obp);
    if (size > (uint64_t) obp->mem.mm.size)
        r = root_vm_ops.resize(obp, size);
    memobj_unlock(obp);

    /* Also when this call did not grow it: another growth may still be having
     * its mappings made, and the caller answers a client next.
     */
    vm_grow_drain(obp);
    return r;
}


/* The object shrank: mark the pages of this mapping that are now past its end,
 * replacing their PTEs before the memory behind them is freed, so a later
 * access is SIGBUS (POSIX mmap) and never reaches a freed page.
 */
static int shrink_ref(struct mm_object_ref * or, struct mm_map *mm, void *d)
{
    uintptr_t start;
    uintptr_t end;

    if (!span_vaddrs(mm, d, &start, &end))
        return EOK;
    if (pte_bad(or->adp, start, end) != EOK) {
        /* No table for the mark: drop the PTEs instead (SIGSEGV). */
        (void) pte_unmap(or->adp, start, end, or->obp);
    }
    return EOK;
}

/* memobj_pmem_walk callback for zero_tail: zero the quantum from *d's offset
 * within it to its end, if the quantum has been written. The zeroing goes
 * through kernel_page_zero on the physical page, so it needs no mapping and no
 * address-space lock and runs under the object lock.
 */
static int do_zero(path_object_t *obp,
                   off64_t off,
                   struct pa_quantum *pq,
                   size_t num,
                   void *d)
{
    size_t pg_off = *(size_t *) d & (QUANTUM_SIZE - 1);

    (void) obp;
    (void) off;
    (void) num;
    if (pa_pq_flags(pq) & PAQ_FLAG_MODIFIED)
        return kernel_page_zero(pa_quantum_to_paddr(pq) + pg_off,
                                QUANTUM_SIZE - pg_off);
    return EOK;
}


/* Zero the part of the last page past size, so that a later growth over it
 * reads zeros (a shrink to a size inside a page keeps that page). Called with
 * the object locked.
 */
static int zero_tail(path_object_t *obp, size_t size)
{
    off64_t pg = (off64_t) (size & ~(size_t) (QUANTUM_SIZE - 1));

    return memobj_pmem_walk(MPW_SYSRAM, obp, pg, pg, do_zero, &size);
}


/* Prepare backing without publishing EOF or queuing work for existing maps. The
 * caller holds the object lock. Both sizes are page aligned. Backing that finds
 * no memory is tried once more after the thread stacks processes keep for reuse
 * are given back (as_stack_cache_reclaim), as for a mapping.
 */
static int reserve_pages(path_object_t *obp, uint64_t oldsize, uint64_t newsize)
{
    unsigned flags;
    uintptr_t vaddr;
    int r;

    flags = MAP_ANON;
    switch (obp->hdr.type) {
    case OBJECT_MEM_SHARED:
        if (obp->mem.mm.flags & MM_SHMEM_SPECIAL) {
            switch (obp->mem.mm.flags & (SHMCTL_ANON | SHMCTL_PHYS)) {
            case 0:
            case SHMCTL_ANON:
                break;
            case SHMCTL_PHYS:
                flags = 0;
                break;
            case SHMCTL_ANON | SHMCTL_PHYS:
                flags |= MAP_PHYS;
                break;
            default:
                break;
            }
            if (obp->mem.mm.flags & SHMCTL_ISADMA) {
                flags |= MAP_ANON | MAP_PHYS;
            }
            if (obp->mem.mm.flags & SHMCTL_NOX64K) {
                flags |= MM_MAP_NOX64K;
            }
        }
        vaddr = obp->shmem.vaddr;
        break;
    case OBJECT_MEM_FD:
        vaddr = VA_INVALID;
        break;

        /* RUSH2: Explicitly listed here so we can find it if we decide to
         * RUSH2: make OBJECT_MEM_TYPED an OBJECT_MEM_SHARED with a MM_MEM_TYPED
         * RUSH2: flag bit. In that case we'll have to add gear to the
         * OBJECT_MEM_SHARED RUSH2: case above
         */
    case OBJECT_MEM_TYPED:
        /* fall through */
    default:
        return EINVAL;
    }

    if (newsize == oldsize)
        return EOK;
    if (vaddr != VA_INVALID)
        return ENOMEM;
    r = memobj_offset_check(obp, 0, newsize);
    if (r != EOK)
        return r;
    r = memobj_pmem_add(obp, (off64_t) oldsize, newsize - oldsize, (int) flags);
    if (r == ENOMEM && as_stack_cache_reclaim(0))
        r = memobj_pmem_add(obp, (off64_t) oldsize, newsize - oldsize,
                            (int) flags);
    return r;
}

int vm_write_reserve(path_object_t *obp, size_t end)
{
    int r;

    if (obp->hdr.type != OBJECT_MEM_SHARED)
        return EINVAL;
    r = reserve_pages(
        obp, (uint64_t) ROUNDUP(atomic_load(&obp->mem.mm.size), __PAGESIZE),
        ROUNDUP(end, __PAGESIZE));
    if (r == EOK)
        obp->shmem.write_end = (off64_t) end;
    return r;
}

void vm_write_finish(path_object_t *obp, bool commit)
{
    off64_t end = obp->shmem.write_end;
    off64_t first = ROUNDUP(atomic_load(&obp->mem.mm.size), __PAGESIZE);

    obp->shmem.write_end = 0;
    if (commit) {
        if (end > first)
            grow_pending(obp, (uint64_t) first);
        obp->mem.mm.size = end;
    } else if (end > first) {
        /* Removing this suffix needs no split allocation. The old partial last
         * page was never written and retains its original contents.
         */
        (void) memobj_pmem_del_end(obp, first, ~(off64_t) 0);
    }
}

int as_resize(path_object_t *obp, size_t size)
{
    uint64_t newsize;
    uint64_t oldsize;
    struct resize_span span;
    int r;
    int has_lock;

    if (obp->hdr.type != OBJECT_MEM_SHARED && obp->hdr.type != OBJECT_MEM_FD)
        return EINVAL;

    /* Past the pages an object can index: a size within a page of the top would
     * also round up to 0 below and read as no change.
     */
    r = memobj_offset_check(obp, 0, size);
    if (r != EOK)
        return r;
    has_lock = proc_mux_haslock(&obp->mem.mm.mux, 0);
    if (!has_lock)
        memobj_lock(obp);
    if (((size & (QUANTUM_SIZE - 1)) != 0) &&
        ((off64_t) size < obp->mem.mm.size)) {
        /* non quantum aligned new size and we're shrinking. We need to zero the
         * piece of the last page (if it's already been initialized).
         */
        r = zero_tail(obp, size);
        if (r != EOK)
            goto fail2;
    }

    oldsize = (uint64_t) ROUNDUP(atomic_load(&obp->mem.mm.size), __PAGESIZE);
    newsize = ROUNDUP(size, __PAGESIZE);

    if (newsize > oldsize) {
        r = reserve_pages(obp, oldsize, newsize);
        if (r == EOK)
            grow_pending(obp, oldsize);
    } else if (newsize < oldsize || (newsize == 0 && obp->mem.mm.pmem)) {
        /* Shrinking, or emptying an object of size 0 that still has pages: a
         * file mapping takes pages over its whole range, also past the file's
         * end, and a file can be emptied under its mappings (take_size).
         */
        span.lo = newsize;
        span.hi = oldsize;
        memref_walk(obp, shrink_ref, &span);
        obp->mem.mm.flags |= MM_MEM_HAS_BAD_PAGE;
        r = memobj_pmem_del_end(obp, (off64_t) newsize, ~(off64_t) 0);
    } else {
        r = EOK;
    }
    if ((newsize == 0) && (obp->mem.mm.pmem))
        crash();
    if (r != EOK)
        goto fail2;

    obp->mem.mm.size = (off64_t) size;
    if (!has_lock)
        memobj_unlock(obp);
    return EOK;

fail2:
    if (!has_lock)
        memobj_unlock(obp);
    return r;
}
