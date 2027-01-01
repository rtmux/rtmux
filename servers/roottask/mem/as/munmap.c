/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "as.h"
#include "pa-pq.h"
#include "root-process.h"


struct unmap_data {
    pid_t pid;
    process_t *prp;
    struct mm_map *mm;
    unsigned flags;
    unsigned unmap_flags;
    unsigned check_limit;
    off64_t start;
    off64_t end;
};

static int clean_pmem(path_object_t *obp,
                      off64_t off,
                      struct pa_quantum *pq,
                      size_t num,
                      void *d)
{
    struct unmap_data *data = d;
    paddr_t paddr;
    off64_t skip;
    paddr_t sync_off;
    struct mm_map *mm;
    uintptr_t vaddr;

    mm = data->mm;
    paddr = pa_quantum_to_paddr(pq);
    if (pa_pq_blk(pq) == PAQ_BLK_FAKE) {
        /* If we've never granted write permission to any pages in the mapping,
         * we can't possibly have a sync object in the region
         */
        if (pa_pq_flags(pq) & PAQ_FLAG_MODIFIED) {
            /* We only have a single pa_quantum_fake to cover the whole of the
             * run, so we need to adjust the paddr with the offset from the
             * start.
             */
            if (off < mm->offset) {
                skip = mm->offset - off;
                paddr += (paddr_t) skip;
                num -= LEN_TO_NQUANTUM(skip);
                off = mm->offset;
            }
            sync_off = PADDR_TO_SYNC_OFF(paddr);
            /* Match as_vaddr_to_memobj: sync hash is keyed by prp */
            memobj_destroyed(
                (path_object_t *) data->prp, sync_off,
                sync_off + ((paddr_t) num << QUANTUM_BITS) - 1, data->prp,
                (void *) (mm->start + (uintptr_t) (off - mm->offset)));
        }
        data->flags |= PAQ_FLAG_INITIALIZED | PAQ_FLAG_INUSE;
    } else {
        struct pa_pq_win w;
        size_t at;

        vaddr = mm->start + (uintptr_t) (off - mm->offset);
        pa_pq_win_init(&w, pq, num);
        for (at = 0; at < num; at++) {
            unsigned pq_flags = pa_pq_win_flags(&w, at);

            data->flags |= pq_flags | PAQ_FLAG_INUSE;
            if (pq_flags & PAQ_FLAG_HAS_SYNC) {
                process_t *prp = data->prp;

                sync_off = PADDR_TO_SYNC_OFF(paddr);
                /* Match as_vaddr_to_memobj: sync hash is keyed by prp */
                memobj_destroyed((path_object_t *) prp, sync_off,
                                 sync_off + (QUANTUM_SIZE - 1), prp,
                                 (void *) vaddr);
            }
            vaddr += QUANTUM_SIZE;
            paddr += QUANTUM_SIZE;
        }
        if (data->unmap_flags & MM_UNMAP_INIT_REQUIRED)
            pa_pq_modify_flags_all(pq, num, PAQ_FLAG_INIT_REQUIRED, 0, 0, 0);
    }
    return EOK;
}

static int check_last_ref(struct mm_object_ref * or, struct mm_map *mm, void *d)
{
    struct unmap_data *data = d;
    off64_t mm_start;
    off64_t mm_end;

    if (data->mm == mm)
        return EOK;
    if (--data->check_limit == 0) {
        /* We're taking too long, just bail out. */
        data->start = data->end + 1;
        return -1;
    }
    mm_start = mm->offset;
    mm_end = mm->offset + (off64_t) (mm->end - mm->start);
    /* RUSH3: These tests for overlapping offsets can be more sophisticated */
    if (mm_start > data->end)
        return EOK;
    if (mm_end < data->start)
        return EOK;
    if (mm_start < data->end)
        data->end = mm_start;
    if (mm_end > data->start)
        data->start = mm_end;
    if (data->start > data->end)
        return -1;
    return EOK;
}


int ms_unmap(pid_t pid,
             address_t *adp,
             struct map_set *ms,
             unsigned unmap_flags)
{
    struct mm_map *mm;
    struct mm_map *end_mm;
    struct mm_object_ref * or ;
    struct unmap_data data;
    path_object_t *obp;
    root_process_t *tmp = (pid != 0) ? root_proc(pid) : NULL;
    root_proc_info_t prp_info;
    int prp_info_valid = 0;
    int haslock;
    bool has_unmapped = false;
    bool stores_left; /* the write-back of a mapping failed to take its entries
                       */
    bool frees_obj_pages;

    CRASHCHECK(!adp);
    data.pid = pid;
    data.prp = NULL;
    if (pid != 0 && process_query_info(pid, &prp_info) == EOK)
        prp_info_valid = 1;

    proc_lock_owner_mark(pid);

    if (!(unmap_flags & ~(UNMAP_PRIVATIZE | UNMAP_NORLIMIT | UNMAP_KEEPNONE))) {
        unmap_flags |= (unsigned) munmap_flags_default;
    }
    data.unmap_flags = unmap_flags;
    end_mm = ms->last->next;
    for (mm = ms->first; mm != end_mm; mm = mm->next) {
        if (!(unmap_flags & UNMAP_KEEPNONE) &&
            map_unmap_keeps(mm, prp_info_valid ? prp_info.flags : 0)) {
            ms->flags |= MI_SKIP_SPECIAL;
            continue;
        }
        has_unmapped = true;
        if (!(data.unmap_flags & UNMAP_NORLIMIT)) {
            size_t size;

            /* Saturate: an undercount must not wrap into a huge usage figure
             * that refuses every later mapping.
             */
            size = (mm->end - mm->start) + 1;
            if (tmp) {
                tmp->rlimit.vmem = sat_sub(tmp->rlimit.vmem, size);
                if (mm->extra_flags & EXTRA_FLAG_RLIMIT_DATA) {
                    tmp->rlimit.data = sat_sub(tmp->rlimit.data, size);
                }
            }
        }
        or = mm->obj_ref;
        if (or) {
            obp = or->obp;
            haslock = memobj_cond_lock(obp);
            stores_left = false;

            /* FUTURE: If we start turning on MM_MEM_HAS_SYNC FUTURE: in
             * as_vaddr_to_memobj(), we can check FUTURE: it here and avoid the
             * individual page checks
             */

            /* FUTURE: If the map region has never had write permissions,
             * FUTURE: we can skip this check, since we obviously can't FUTURE:
             * own a mutex: can't just check PROT_WRITE, since FUTURE: we might
             * have gotten the mutex and then turned off FUTURE: PROT_WRITE with
             * mprotect() - silly, but possible. FUTURE: The loader threads will
             * need to say that even though FUTURE: they had PROT_WRITE on for a
             * while, it doesn't count FUTURE: against this check. FUTURE: Since
             * clean_pmem is now doing more than just dealing FUTURE: with the
             * sync object, have to be more careful about FUTURE: skipping the
             * call.
             */

            data.mm = mm;
            data.flags = 0;
            (void) memobj_pmem_walk_mm(MPW_PHYS | MPW_SYSRAM, mm, clean_pmem,
                                       &data);

            if (mm_flags_tracked(mm->mmap_flags) &&
                obp->hdr.type == OBJECT_MEM_FD) {
                int sync_r = mm_sync_unmapping(obp, mm);

                /* The unmap goes on. What was not written stays modified in the
                 * object, for a later write-back of it while the object lives.
                 */
                if (sync_r != EOK) {
                    stores_left = true;
                    root_log(
                        "munmap: pid %d: write back of %#lx-%#lx failed: "
                        "%s\n",
                        pid, (unsigned long) mm->start, (unsigned long) mm->end,
                        strerror(sync_r));
                }
            }

            data.start = mm->offset;
            data.end = mm->offset + (off64_t) (mm->end - mm->start);
            data.check_limit = 100;
            /* RUSH3: Make more object oriented */
            switch (obp->hdr.type) {
            case OBJECT_MEM_ANON:
                if (obp->mem.mm.flags & MM_ANMEM_MULTI_REFS) {
                    /* We can't bail out early or we'll leak anon memory. */
                    data.check_limit = ~0U;
                } else {
                    /* We can skip check_last_ref() if it's an anonymous object
                     * with no mapping of "/proc/<pid>/as".
                     */
                    data.check_limit = 0;
                }
                break;
            case OBJECT_MEM_SHARED:
                if (obp->hdr.refs != 0) {
                    /* Can't free any memory yet. */
                    data.check_limit = 0;
                    data.start = data.end + 1;
                }
                break;
            case OBJECT_MEM_FD:
                /* RUSH3: If could tell if there were no open fd's, RUSH3: we
                 * could start freeing memory here.
                 */
                data.check_limit = 0;
                data.start = data.end + 1;
                break;
            case OBJECT_MEM_TYPED:
                /* RUSH3: Are there some conditions that will allow us RUSH3: to
                 * skip the check? MAP_PRIVATE? non-allocable? Can't bail out
                 * early or we'll leak memory
                 */
                data.check_limit = ~0U;
                break;
            default:
                break;
            }
            if (data.check_limit != 0) {
                memref_walk(obp, check_last_ref, &data);
            }

            frees_obj_pages =
                (data.flags & PAQ_FLAG_INUSE) && (data.start < data.end);
            {
                /* If none of the quantums has the PAQ_FLAG_INITIALIZED bit on
                 * (from clean_pmem), we can't have mapped any page, and can
                 * skip the unmapping, unless pages past the object's end may
                 * carry the PTE_SW_BUS mark (MM_MEM_HAS_BAD_PAGE): the unmap
                 * clears it, or a later fault there would be SIGBUS.
                 *
                 * A private copy (UNMAP_PRIVATIZE) keeps the entries: its
                 * caller has mapped the copy over them already, so they name
                 * none of the object's pages, which may then be freed below,
                 * and a thread reading the range meanwhile never finds it
                 * unmapped (SIGSEGV).
                 */
                bool keep_ptes = (data.unmap_flags & UNMAP_PRIVATIZE) != 0;

                if (!keep_ptes && ((data.flags & PAQ_FLAG_INITIALIZED) ||
                                   (obp->mem.mm.flags & MM_MEM_HAS_BAD_PAGE))) {
                    /* Whatever the collection could not take, the entries go: a
                     * page the object may free must not stay reachable.
                     * mm_unmap_stored has looked up the bits of what it could
                     * not remove.
                     */
                    bool plain = !stores_left;

                    if (stores_left && mm_unmap_stored(obp, mm) != EOK) {
                        root_log(
                            "munmap: pid %d: entries of %#lx-%#lx "
                            "left to the plain unmap\n",
                            pid, (unsigned long) mm->start,
                            (unsigned long) mm->end);
                        plain = true;
                    }
                    if (plain)
                        pte_unmap(adp, mm->start, mm->end, obp);
                }
            }
            memref_del(mm);

            if (obp->hdr.type != OBJECT_MEM_ANON) {
                /* For MAP_PRIVATE, non-anonymous objects, we pre-allocated all
                 * potential anon memory for copy-on-write in as_mmap(), unless
                 * the mapping was read-only (EXTRA_FLAG_COW_LAZY). Free that
                 * now. Without an anonymous object there is none, and the
                 * object's own pages and lock are still dealt with below.
                 */
                path_object_t *anmem_obp = tmp ? tmp->anon : NULL;

                if (anmem_obp && ((mm->mmap_flags & MAP_TYPE) == MAP_PRIVATE) &&
                    !(mm->extra_flags & EXTRA_FLAG_COW_LAZY) &&
                    !(data.unmap_flags & UNMAP_PRIVATIZE)) {
                    off64_t anmem_off;
                    size_t anmem_size;
                    int anmem_lock;

                    anmem_size = (mm->end - mm->start) + 1;
                    anmem_lock = memobj_cond_lock(anmem_obp);
                    anmem_off = anmem_offset(anmem_obp, mm->start, anmem_size);
                    memobj_pmem_del_len(anmem_obp, anmem_off, anmem_size);
                    if (!anmem_lock)
                        memobj_unlock(anmem_obp);
                }
            }

            if (frees_obj_pages) {
                memobj_pmem_del_len(obp, data.start,
                                    (size_t) (data.end - data.start) + 1);
            }

            if (!haslock) {
#ifdef CONFIG_DEBUG_INJECT
                proc_mux_unlock(&obp->mem.mm.mux);
                path_object_unmapped(obp);
#else
                memobj_unlock(obp);
#endif
            }
        }
    }
    if (has_unmapped) {
        map_remove(ms);
        map_destroy(ms);
    } else {
        map_coalese(ms);
    }

    return EOK;
}


/* An unmap of part of a mapping past the end of its object must split the
 * level-one marks it covers in part, which needs page tables: take them first
 * (pte_split_marks), so that with none to be had the caller fails with ENOMEM
 * and leaves the mappings, marks included, as they were. ms_unmap unmaps each
 * mapping of the set apart, so each one's edges are split, not only the set's.
 * Only a mapping of an object that has marked pages (MM_MEM_HAS_BAD_PAGE) can
 * hold a mark.
 */
int munmap_split_marks(address_t *adp, struct map_set *ms)
{
    struct mm_map *mm;
    int r;

    for (mm = ms->first; mm != ms->last->next; mm = mm->next) {
        if (!mm->obj_ref)
            continue;
        path_object_t *obp = mm->obj_ref->obp;
        int held = memobj_cond_lock(obp);
        bool marked = (obp->mem.mm.flags & MM_MEM_HAS_BAD_PAGE) != 0;
        if (!held)
            memobj_unlock(obp);
        if (!marked)
            continue;
        r = pte_split_marks(adp, mm->start, mm->end);
        if (r != EOK)
            return r;
    }
    return EOK;
}


int as_munmap(pid_t pid, process_t *prp, uintptr_t vaddr, size_t len, int flags)
{
    int r;
    struct map_set ms;
    address_t *adp;
    root_process_t *tmp;

    if (pid == 0) {
        /* This code is assuming that all the memory we're unmapping was
         * pa_alloc'd - that is, a direct MAP_PHYS mapping never gets unmapped.
         * Right now the only time that kind of mapping is done is for mounting
         * an image file system and they never get unmounted, so we should be
         * safe for right now.
         */
        if (CPU_1TO1_IS_VADDR(vaddr)) {
            CPU_1TO1_FLUSH(vaddr, len);
            pa_free_paddr(VA_TO_PA(vaddr), len, 0);
        } else {
#if CPU_SYSTEM_PADDR_MUST
            crash();
#else
            va_rover = vaddr;
            do {
                paddr_t paddr;

                (void) as_vaddrinfo(0, NULL, vaddr, &paddr, NULL, VI_PGTBL);
                pte_unmap(NULL, vaddr, vaddr + (QUANTUM_SIZE - 1), NULL);
                pa_free_paddr(paddr, QUANTUM_SIZE, 0);
                vaddr += QUANTUM_SIZE;
                len -= QUANTUM_SIZE;
            } while (len != 0);
#endif
        }
        return EOK;
    }

    tmp = root_proc(pid);
    adp = tmp->adp;
    r = map_isolate(&ms, &tmp->map, vaddr, len, MI_SPLIT);
    if ((r == EOK) && (ms.first)) {
        r = munmap_split_marks(adp, &ms);
        if (r != EOK) {
            map_coalese(&ms);
            return r;
        }
        r = ms_unmap(pid, adp, &ms, (unsigned) flags);
    }
    return r;
}
