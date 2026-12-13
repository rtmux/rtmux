/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "as.h"
#include "root-process.h"


/* Whether mm, now writable, needs its private copy first: a private mapping of
 * an object other than anonymous memory maps the object's pages read-only until
 * it is first written, and mmap makes that copy for a mapping that is writable
 * from the start. A writable entry still on the object (one a failed copy left
 * so, or pages past the object's end) is copied again by the next mprotect,
 * even one that keeps its protection. Memory mapped directly (no MAP_SYSRAM) is
 * not copied.
 */
static int needs_private_copy(const struct mm_map *mm)
{
    return (mm->mmap_flags & PROT_WRITE) &&
           (mm->mmap_flags & MAP_TYPE) == MAP_PRIVATE &&
           (mm->mmap_flags & MAP_SYSRAM) &&
           mm->obj_ref->obp->hdr.type != OBJECT_MEM_ANON;
}

/* Undo a failed private_copy over [start, end]: give the mapping there, the
 * object's or a copy already made, its old protection old_prot again, and map
 * its pages with it, where privatize may have marked or unmapped them. The
 * range is split out again, since a coalesce on the way may have joined it to a
 * neighbour; if that split finds no map entry (ENOMEM) the protection stays,
 * only the pages of the range are mapped again, and the next mprotect of the
 * range makes the copy again (needs_private_copy). A failure here leaves those
 * pages faulting.
 */
static void private_copy_undo(root_process_t *tmp,
                              uintptr_t start,
                              uintptr_t end,
                              unsigned old_prot)
{
    struct map_set ms;
    struct mm_map *mm;
    struct mm_map_head *mh = &tmp->map;
    int split = 0;
#ifdef CONFIG_DEBUG_INJECT
    if (!__atomic_exchange_n(&tmp->fail_undo_split, 0, __ATOMIC_RELAXED))
#endif
        split = map_isolate(&ms, mh, start, (end - start) + 1, MI_SPLIT) == EOK;

    if (!split &&
        map_isolate(&ms, mh, start, (end - start) + 1, MI_NONE) != EOK)
        return;
    if (!ms.first)
        return;
    for (mm = ms.first;; mm = mm->next) {
        if (mm->obj_ref) {
            path_object_t *obp = mm->obj_ref->obp;
            uintptr_t lo = max(mm->start, start);
            uintptr_t hi = min(mm->end, end);

            if (split)
                mm->mmap_flags =
                    (mm->mmap_flags & ~(unsigned) PROT_MASK) | old_prot;

            /* A copy maps with its protection; the object's pages without
             * write, since MR_WRITE would copy them.
             */
            unsigned mr = (obp->hdr.type == OBJECT_MEM_ANON &&
                           (mm->mmap_flags & PROT_WRITE))
                              ? MR_WRITE | MR_TRUNC
                              : MR_TRUNC;

            memobj_lock(obp);
            (void) memory_reference(&mm, lo, hi, mr, &ms);
            memobj_unlock(obp);
        }
        if (mm->end >= end)
            break;
    }
    map_coalese(&ms);
}

/* Make the private copy of mm (now writable, before it was old_prot) and map
 * it, as mmap does for a writable private mapping (privatize, through
 * memory_reference). The pages are the object's own, mapped read-only, and
 * would otherwise take a store into the object. The copy replaces *mmp, and a
 * coalesce, made by privatize also when it fails, may free another entry of ms,
 * so ms is found again for the request [vaddr, vaddr + len).
 */
static int private_copy(root_process_t *tmp,
                        struct map_set *ms,
                        struct mm_map **mmp,
                        unsigned old_prot,
                        uintptr_t vaddr,
                        size_t len)
{
    struct mm_map *mm = *mmp;
    path_object_t *obp = mm->obj_ref->obp;
    uintptr_t start = mm->start;
    uintptr_t end = mm->end;
    int r;

    memobj_lock(obp);
    r = memory_reference(mmp, start, end, MR_WRITE | MR_TRUNC, ms);
#ifdef CONFIG_DEBUG_INJECT
    /* The lock owns the last object reference until the unlock below. */
    if (r == EOK && obp->hdr.type == OBJECT_MEM_SHARED && obp->hdr.refs == 1 &&
        !obp->mem.mm.refs && obp->mem.mm.pmem)
        obp->shmem.private_copy_pid = tmp->pid;
#endif
    memobj_unlock(obp);
    if (r != EOK)
        private_copy_undo(tmp, start, end, old_prot);
    if (map_isolate(ms, &tmp->map, vaddr, len, MI_NONE) == EOK && ms->first) {
        ms->flags = MI_SPLIT; /* coalesce the result at the end */
        return r;
    }

    /* The range was not found again: ms may still name entries a coalesce
     * freed. Leave it out of the final coalesce, and stop the mprotect, which
     * may fail with part of the range already changed.
     */
    ms->flags = MI_NONE;
    return r != EOK ? r : EAGAIN;
}

int as_mprotect(pid_t pid,
                process_t *prp,
                uintptr_t vaddr,
                size_t len,
                int prot)
{
    address_t *as;
    int r;
    struct map_set ms;
    struct mm_map *mm;
    unsigned old;
    unsigned cache_flags;
    unsigned deferred;
    struct mm_object_ref * or ;
    path_object_t *obp;
    uintptr_t end_vaddr;
    root_process_t *tmp = (pid != 0) ? root_proc(pid) : NULL;

    if (!tmp)
        return EINVAL;
    as = tmp->adp;
    r = map_isolate(&ms, &tmp->map, vaddr, len, MI_SPLIT);
    if (r != EOK)
        goto fail1;

    /* START KLUDGE We need to check the vaddr for being page aligned, but only
     * if MAP_ELF isn't on. See vm-ctrl.c where it calls root_vm_ops.mprotect
     * for details.
     */
    if (!(ms.first->mmap_flags & MAP_ELF) &&
        (mm_flags & MM_FLAG_ENFORCE_ALIGNMENT)) {
        if (ADDR_OFFSET(vaddr) != 0) {
            r = EINVAL;
            goto fail2;
        }
    }
    /* END KLUDGE */

    proc_lock_owner_mark(pid);

    end_vaddr = ms.last->end;
    mm = ms.first;
    for (;;) {
        if ((mm->extra_flags & EXTRA_FLAG_RDONLY) && (prot & PROT_WRITE)) {
            r = EACCES;
            goto fail2;
        }
        or = mm->obj_ref;
        if (or) {
            obp = or->obp;
            old = mm->mmap_flags & PROT_MASK;
            mm->mmap_flags =
                (mm->mmap_flags & ~(unsigned) PROT_MASK) | (unsigned) prot;
            if (old != prot || needs_private_copy(mm)) {
                /* Asked now: a private copy may free the object. */
                bool file = obp->hdr.type == OBJECT_MEM_FD;

                if (needs_private_copy(mm)) {
                    /* No pte_prot to report a load deferral: the icache sync
                     * below is owed here.
                     */
                    deferred = 0;
                    r = private_copy(tmp, &ms, &mm, old, vaddr, len);

                    /* No memory for the copy is EAGAIN for mprotect: ENOMEM
                     * would say the range is not mapped.
                     */
                    if (r == ENOMEM)
                        r = EAGAIN;
                } else {
                    /* Permission-only change: pte_prot() issues PTE_OP_PROT,
                     * which keeps the physical address in each PTE and only
                     * updates permission bits. memory_reference() would issue
                     * PTE_OP_MAP with whatever paddr the walk data holds.
                     */
                    r = pte_prot(&deferred, as, mm->start, mm->end,
                                 mm->mmap_flags, obp);
                }
                if (r != EOK)
                    goto fail2;
                /* RUSH3: Can these be moved into memory_reference()? */
                cache_flags = 0;
                if (!(old & PROT_NOCACHE) && (prot & PROT_NOCACHE)) {
                    cache_flags |= MS_SYNC | MS_INVALIDATE;
                    if (old & PROT_EXEC) {
                        cache_flags |= MS_INVALIDATE_ICACHE;
                    }
                }
                if ((old & PROT_WRITE) && (prot & PROT_EXEC)) {
                    cache_flags |= MS_INVALIDATE_ICACHE;
                }

                /* A reload of a changed file writes into its pages in place and
                 * syncs only while a mapping can be executed (refresh in
                 * msync.c): one that becomes executable later does it here.
                 */
                if (file && !(old & PROT_EXEC) && (prot & PROT_EXEC)) {
                    cache_flags |= MS_INVALIDATE_ICACHE;
                }

                /* Writable->executable transition: this is how every loader
                 * finalizes freshly-written code (ELF loader and the dynamic
                 * linker both map a segment RWX, read the code in, then
                 * mprotect it down to R-X here). The bytes were written via
                 * ordinary data stores, so before the code can be fetched on
                 * ANY hart, fence.i must run there — otherwise a hart holding
                 * the recycled page's previous tenant's I-cache lines executes
                 * stale instructions (the residual FU740 fault: sepc lands on a
                 * non-store instruction yet takes a store page-fault).
                 * Broadcast fence.i to every hart now. See
                 * kernel_icache_sync_all / cpu_icache_sync_all. Unless the
                 * process is still being loaded: then the kernel owes the
                 * broadcast to its start, once for the whole load.
                 */
                if ((cache_flags & MS_INVALIDATE_ICACHE) &&
                    !(deferred && (prot & PROT_EXEC))) {
                    (void) kernel_icache_sync_all(as);
                }
            }
        }
        if (mm->end >= end_vaddr)
            break;
        mm = mm->next;
    }
fail2:
    map_coalese(&ms);
fail1:
    return r;
}
