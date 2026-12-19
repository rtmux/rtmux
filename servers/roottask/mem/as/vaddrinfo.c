/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "as.h"
#include "pa-pq.h"
#include "root-process.h"

/* ext_vaddrinfo body relocated to kernel/ext/vaddrinfo.c as part of
 * U-mode-roottask migration.
 */
extern void ext_vaddrinfo(void *data);

struct args_vaddrinfo {
    off64_t off;
    paddr_t paddr;
    process_t *prp;
    uintptr_t vaddr;
    struct mm_map *mm;
    int init;
    int found;
    unsigned pg_offset;
    size_t len;
};

/* Roottask-only walk state around the kernel-call arguments, which must keep
 * the layout kernel/ext/vaddrinfo.c reads.
 */
struct vaddrinfo_walk {
    struct args_vaddrinfo args;
    int need_init;     /* out: init_va must be initialized first */
    uintptr_t init_va; /* the page to initialize */
};

/* Whether a query must initialize the page at vaddr of mm (quantum pq) before
 * it can report the page's physical address. Besides a quantum that is not
 * initialized, the partial last page of a private file mapping (MAP_ELF BSS)
 * never shows the object's quantum: memory_reference privatizes it (its
 * valid_end test), so the frame the mapping uses is the private copy. as_mmap
 * privatizes that page when it maps it, so this is a guard rather than a path a
 * process is known to reach.
 */
static int vi_needs_init(const struct mm_map *mm,
                         uintptr_t vaddr,
                         struct pa_quantum *pq)
{
    /* pq_init marks every quantum it is given initialized, even one it leaves
     * unfilled for a MAP_NOINIT mapping, so each request progresses.
     */
    if (!(pa_pq_flags(pq) & PAQ_FLAG_INITIALIZED))
        return 1;
    return mm->last_page_bss != 0 &&
           (mm->mmap_flags & MAP_TYPE) == MAP_PRIVATE &&
           mm->obj_ref->obp->hdr.type != OBJECT_MEM_ANON &&
           (vaddr | (QUANTUM_SIZE - 1)) > mm->end - mm->last_page_bss;
}

static int get_paddr(path_object_t *obp,
                     off64_t off,
                     struct pa_quantum *pq,
                     size_t num,
                     void *d)
{
    struct vaddrinfo_walk *walk = d;
    struct args_vaddrinfo *data = &walk->args;
    uintptr_t vaddr;
    struct mm_map *mm;
    size_t skip;

    data->paddr = pa_quantum_to_paddr(pq) + data->pg_offset;
    mm = data->mm;
    if (pa_pq_blk(pq) == PAQ_BLK_FAKE) {
        /* We only have a single pa_quantum_fake to cover the whole of the run,
         * so we need to adjust the paddr with the offset from the start.
         */
        skip = (size_t) (data->off - off);
        data->paddr += skip;
        data->len = NQUANTUM_TO_LEN(pa_pq_run(pq)) - skip - data->pg_offset;

        /* The run is the object's, which can go on past the mapping; the
         * virtual range is contiguous only to the mapping's end.
         */
        vaddr = mm->start + (size_t) (data->off - mm->offset) + data->pg_offset;
        data->len = min(data->len, mm->end - vaddr + 1);
    } else {
        data->len = QUANTUM_SIZE - data->pg_offset;
        vaddr = mm->start + (size_t) (off - mm->offset);
        data->paddr += ADDR_OFFSET(vaddr);
        if (data->init) {
            /* Scan through the physically contiguous run of memory. A page that
             * is not initialized yet must be before its address is given out: a
             * driver might be programing some hardware to DMA into the memory
             * and we don't want to overwrite that data later. The walk only
             * reports the page; as_vaddrinfo initializes it with the address
             * space write locked and walks again, since the initialization can
             * replace the mapping and its frames.
             */
            for (;;) {
                int run;
                if (vi_needs_init(mm, vaddr, pq)) {
                    walk->need_init = 1;
                    walk->init_va = vaddr;
                    return -1;
                }
                run = pa_pq_run(pq);
                if (run < 0)
                    break;
                if (run == 1)
                    break;
                vaddr += QUANTUM_SIZE;
                if (vaddr > mm->end)
                    break;
                data->len += QUANTUM_SIZE;
                ++pq;
            }
        }
    }
    data->found = 1;
    return -1;
}

/* FUTURE: Do we need to go into the kernel for this? Have to mux with FUTURE:
 * page table destruction if not.
 */

/* The physical address and protection of vaddr in process pid.
 *
 * For a process address the caller holds pid's address-space lock for reading,
 * once (a write-locked caller would corrupt the reader count when the query
 * trades the lock). With VI_INIT, a page the query covers that still has to be
 * initialized (vi_needs_init) is initialized first, which may read it from its
 * file and may replace the mapping with a private copy; that needs the write
 * lock. A read-locked call that finds such a page trades its lock for the write
 * lock and returns holding that instead, which the caller's unlock releases.
 * Every initialization is followed by a new lookup of the mapping and a new
 * walk, so the address reported is the frame of the mapping as it is then. A
 * process address with no page of a mapping behind it fails (PROT_NONE).
 */
unsigned as_vaddrinfo(pid_t pid,
                      process_t *prp,
                      uintptr_t vaddr,
                      paddr_t *paddrp,
                      size_t *lenp,
                      unsigned flags)
{
    root_process_t *tmp = (pid != 0) ? root_proc(pid) : NULL;
    struct map_set ms;
    struct mm_map *mm;
    path_object_t *obp;
    struct vaddrinfo_walk walk = {0};
    int r;
    unsigned prot;
    int wlocked = 0;
    uintptr_t last_init_va = 0;
    unsigned backwards = 0;

    if (tmp && !(flags & (VI_PGTBL | VI_KDEBUG)) &&
        !WITHIN_BOUNDARY(vaddr, vaddr, user_boundary_addr)) {
        /* Not a process address: nothing the process maps is there. */
        return PROT_NONE;
    }
    if (CPU_1TO1_IS_VADDR(vaddr)) {
        *paddrp = VA_TO_PA(vaddr);
        if (lenp)
            *lenp = ~(size_t) 0;
        return PROT_READ | PROT_WRITE | PROT_EXEC;
    }

    if (flags & VI_KDEBUG) {
        return cpu_as_vaddrinfo(prp, vaddr, paddrp, lenp);
    }

    prot = PROT_NONE;

    if (tmp && !(flags & VI_PGTBL)) {
        walk.args.init = flags & VI_INIT;
        for (;;) {
            walk.args.found = 0;
            walk.need_init = 0;
            r = map_isolate(&ms, &tmp->map, (uintptr_t) vaddr, 0, MI_NONE);
            mm = (r == EOK) ? ms.first : NULL;
            if (!mm)
                break;
            if (!mm->obj_ref) {
                map_coalese(&ms);
                break;
            }
            walk.args.mm = mm;
            walk.args.pg_offset = ADDR_OFFSET((uintptr_t) vaddr);
            walk.args.off =
                (off64_t) ((uint64_t) mm->offset +
                           (ADDR_PAGE((uintptr_t) vaddr) - mm->start));
            obp = mm->obj_ref->obp;
            memobj_lock(obp);
            memobj_pmem_walk(MPW_PHYS | MPW_SYSRAM, obp, walk.args.off,
                             walk.args.off, get_paddr, &walk);
            if (walk.need_init && wlocked) {
                /* Object lock under the address-space lock, as mmap takes them;
                 * the read of a file page is made holding both, as a mapping's
                 * first reference is.
                 */
                r = memory_reference(&mm, walk.init_va,
                                     walk.init_va | (QUANTUM_SIZE - 1), MR_NONE,
                                     &ms);
            }
            memobj_unlock(obp);
            if (!walk.need_init) {
                /* Turn on MAP_PHYS to make sure PROT_NONE isn't returned. */
                if (walk.args.found)
                    prot = mm->mmap_flags | MAP_PHYS;
                map_coalese(&ms);
                break;
            }
            map_coalese(&ms);
            if (!wlocked) {
                /* The mapping and its frames may change unless the promotion
                 * keeps other writers out, hence the walk again from the
                 * lookup.
                 */
                proc_rlock_upgrade_adp(pid);
                wlocked = 1;
            } else if (r != EOK) {
                walk.args.init = -1; /* initialization failed */
                break;
            } else if (walk.init_va <= last_init_va && ++backwards > 8) {
                /* Pages initialized here are made uninitialized again under the
                 * object lock this loop drops between walks (an MS_INVALIDATE
                 * of another mapping by a process armed with
                 * PGRP_DEBUG_MSYNC_DISCARD): fail rather than chase.
                 */
                walk.args.init = -1;
                break;
            } else {
                last_init_va = walk.init_va;
            }
        }
        if (!walk.args.found) {
            /* No mapping, a mapping with no object (a stack guard), no page of
             * its object there, or a page whose initialization failed; with the
             * write lock taken, the mapping the query started from may have
             * gone meanwhile. A process address has no identity translation to
             * fall back on, and a failed initialization must not become a
             * successful query of an uninitialized frame.
             */
            return PROT_NONE;
        }
    }

    if (prot == PROT_NONE) {
        /* If we didn't find anything in the upper level data structures, check
         * with the CPU specific code.
         */
        walk.args.prp = prp;
        walk.args.vaddr = vaddr;
        prot = (unsigned) syscall_priv(__KSYS_PRIV_VADDRINFO, &walk.args);
    }

    *paddrp = walk.args.paddr;
    if (lenp)
        *lenp = walk.args.len;
    return prot;
}
