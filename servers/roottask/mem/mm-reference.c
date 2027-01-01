/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <stdatomic.h>
#include "as.h"
#include "pa-pq.h"
#include "root-process.h"


struct data {
    off64_t off_start;
    off64_t off_end;
    struct mm_map *mm;
    struct pa_quantum *pq;
    struct pa_pq_win *win; /* pq_init's flags of the pages pq_init_run fills */
    uintptr_t va;
    uintptr_t init_run_start;
    int unlock_obp;
    int icache_check;
    int fresh; /* pq_init wrote pages in this reference */
    unsigned flags;
};

#define INIT_MPW_FLAGS MPW_SYSRAM /* Might be overridden - see pq_init(). */

/* The physical address of va inside the quantum run that starts at
 * data->init_run_start, for callbacks that may get a temporary VA.
 */
static inline paddr_t run_paddr(const struct data *data, uintptr_t va)
{
    return pa_quantum_to_paddr(data->pq) + (size_t) (va - data->init_run_start);
}



/* The most a mapping zeroes, or reads from its file, between looks at whether
 * its process is ending.
 */
#define PQ_ZERO_PIECE (256 * 1024)

/* The most one read of a mapping's file waits for its server, to receive the
 * request and to answer it, before the fill looks again at whether the
 * mapping's process is ending. A server that holds a read, or answers it
 * slowly, delayed that process's exit for as long as it held the read.
 */
#define PQ_READ_WAIT_NS (200ULL * 1000 * 1000)

/* A server that cannot answer a one-page read within PQ_READ_WAIT_NS is asked
 * again with this wait, which is also the longest an exit waits for a fill to
 * look again, until its one-page reads of one offset have waited
 * PQ_READ_WAIT_MAX_NS in all; past it the fill fails with ETIMEDOUT.
 */
#define PQ_READ_FLOOR_WAIT_NS (400ULL * 1000 * 1000)
#define PQ_READ_WAIT_MAX_NS (3200ULL * 1000 * 1000)

/* Whether the exit of process pid, for which a mapping is being filled, has
 * begun (exit_begun, set when roottask starts an exit and by the exit's cleanup
 * before its unmap). Such a mapping gets no more pages filled: its address
 * space goes with the exit, whose unmap waits for this request's address-space
 * lock, so filling on to the end of a large run would hold the end of a killed
 * process for as long as the run takes. The caller holds pid's address-space
 * lock, not its process lock, so the flag is read as the hint it is.
 */
static bool pq_exiting(pid_t pid)
{
    return pid > 0 && root_proc_exit_begun(pid);
}

/* Zero len bytes of physical memory at paddr for a mapping of process pid, a
 * piece at a time, stopping once pid's exit has begun (pq_exiting). Parameters:
 *   pid   : process whose mapping the pages are for
 *   paddr : physical base of the range
 *   len   : bytes to zero
 *   piece : the most to zero between the looks
 * Return value: EOK, ESRCH when pid's exit has begun, or an errno from the
 *               zeroing.
 */
static int pq_zero(pid_t pid, paddr_t paddr, size_t len, size_t piece)
{
    while (len) {
        size_t n = len < piece ? len : piece;
        int rc;

        if (pq_exiting(pid))
            return ESRCH;
        if ((rc = kernel_page_zero(paddr, n)) != EOK)
            return rc;
        paddr += n;
        len -= n;
    }
    return EOK;
}

/* Initialize the contents of a temporarily-mapped run of pages.
 *
 * Called from pte_temp_map with a direct or temporary VA covering part of a
 * physically contiguous run. Zeroes pages for anonymous/shared/typed objects,
 * or reads file contents for fd-backed objects, zero-filling past the end of
 * the file. A file page is the object's, shared by every mapping of the file,
 * so the BSS tail of a private MAP_ELF mapping is not zeroed here: privatize()
 * zeroes it in the mapping's private copy (pq_copy_run). Parameters:
 *   dst : mapped VA of the piece to initialize
 *   len : length of the run in bytes
 *   d   : pointer to the struct data describing the mapping
 * Return value: EOK on success, or an errno on failure.
 */
static int pq_init_run(void *dst, size_t len, void *d)
{
    struct data *data = d;
    struct mm_map *mm;
    struct pa_quantum *pq;
    path_object_t *obp;
    size_t got;
    size_t piece = PQ_ZERO_PIECE; /* the most one read of the file asks for */
    uint64_t wait_ns = PQ_READ_WAIT_NS; /* the most one read waits */
    uint64_t floor_ns = 0; /* how long one offset's one-page reads waited */
    void *piece_start = dst;
    size_t piece_offset = (size_t) (data->va - data->init_run_start);
    paddr_t piece_paddr = run_paddr(data, data->va);
/* The physical address of va inside this mapped piece. */
#define PIECE_PA(va) \
    (piece_paddr + (size_t) ((uint8_t *) (va) - (uint8_t *) piece_start))

    pq = data->pq + (piece_offset >> QUANTUM_BITS);
    mm = data->mm;
    obp = mm->obj_ref->obp;
    /* RUSH3: Make more object oriented... */
    switch (obp->hdr.type) {
    case OBJECT_MEM_TYPED:
    case OBJECT_MEM_ANON:
    case OBJECT_MEM_SHARED:
        if ((ssize_t) len <= 0 ||
            ((mm->mmap_flags & PROT_NOCACHE) && len > 0x1000000)) {
            root_log("pq_init_run: BOGUS len=%lx, aborting\n",
                     (unsigned long) len);
            return EINVAL;
        }

        /* The callback can receive a temporary VA; use the quantum run to
         * locate the physical pages passed to the kernel zeroing extension.
         */
        if (mm->mmap_flags & PROT_NOCACHE) {
            /* Chunk the zeroing: one kernel_page_zero kernel extension over the
             * full run (up to 16 MiB) would memset uncached RAM in S-mode with
             * preemption disabled for milliseconds, blowing the RT budget. 64
             * KiB chunks bound each non-preemptible burst (pq_zero).
             */
            int rc = pq_zero(mm->obj_ref->pid, piece_paddr, len, 64 * 1024);

            if (rc)
                return rc;
        } else {
            void *endp;
            void *run = NULL; /* the first page of a run still to zero */
            size_t zi = (size_t) (pq - data->win->base);
            int rc;

            /* The run is physically contiguous, so consecutive pages that need
             * zeroing go to the kernel as one range; it bounds each call.
             */
            endp = (uint8_t *) dst + len;
            do {
                if (pa_pq_win_flags(data->win, zi) & PAQ_FLAG_ZEROED) {
                    if (run && (rc = pq_zero(mm->obj_ref->pid, PIECE_PA(run),
                                             (size_t) ((uint8_t *) dst -
                                                       (uint8_t *) run),
                                             PQ_ZERO_PIECE)))
                        return rc; /* the run is not zero: do not expose it */
                    run = NULL;
                } else {
                    if (!run)
                        run = dst;

                    /* RUSH3: If we set PAQ_FLAG_ZEROED here and maintained
                     * RUSH3: it properly (e.g. turned it off when setting
                     * RUSH3: PAQ_FLAG_MODIFIED), we might be able save RUSH3:
                     * some zeroing when reusing the page. Gather RUSH3: some
                     * stats on how often a page is freed while RUSH3: still
                     * zeroed - don't forget to turn off RUSH3: PAQ_FLAG_ZEROED
                     * in the OBJECT_MEM_FD case.
                     */
                }
                ++zi;
                dst = (uint8_t *) dst + QUANTUM_SIZE;
            } while (dst < endp);
            if (run &&
                (rc = pq_zero(mm->obj_ref->pid, PIECE_PA(run),
                              (size_t) ((uint8_t *) endp - (uint8_t *) run),
                              PQ_ZERO_PIECE)))
                return rc;
        }
        break;
    case OBJECT_MEM_FD:
        /* Read the run a piece at a time, as pq_zero zeroes, so that the exit
         * of the mapping's process stops the reads: one read of a large run
         * from a slow server held that exit for as long as the read took. A
         * read also waits for its server at most PQ_READ_WAIT_NS. One that
         * timed out is asked again, if the process is not ending, for half as
         * much, down to a page and then with PQ_READ_FLOOR_WAIT_NS until
         * PQ_READ_WAIT_MAX_NS in all, so that a slow server still gets the run
         * read and no single wait holds an exit longer. The retry reads the
         * same bytes, so a late answer to the abandoned read can only bring
         * those. A reply of 0 bytes is the end of the file.
         */
        for (got = 0; got < len;) {
            size_t want = len - got < piece ? len - got : piece;
            size_t n;
            bool local_expired;
            int read_err;

            if (pq_exiting(mm->obj_ref->pid))
                return ESRCH;
            if (proc_thread_pool_reserve() != 0)
                return EAGAIN;
            n = (size_t) proc_read_wait_ex(
                obp->fdmem.fd, (uint8_t *) dst + got, want,
                mm->offset + (off64_t) (data->va - mm->start) + (off64_t) got,
                wait_ns, &local_expired);
            read_err = errno;
            proc_thread_pool_reserve_done();
            if (n == (size_t) -1 && read_err == ETIMEDOUT && local_expired) {
                if (want > __PAGESIZE) {
                    piece = want / 2 > __PAGESIZE ? want / 2 : __PAGESIZE;
                } else if ((floor_ns += wait_ns) >= PQ_READ_WAIT_MAX_NS) {
                    return pq_exiting(mm->obj_ref->pid) ? ESRCH : ETIMEDOUT;
                } else {
                    wait_ns = PQ_READ_WAIT_MAX_NS - floor_ns;
                    if (wait_ns > PQ_READ_FLOOR_WAIT_NS)
                        wait_ns = PQ_READ_FLOOR_WAIT_NS;
                }
                continue;
            }
            if (n == (size_t) -1) {
                root_log("pq_init_run: proc_read(fd=%d) failed, errno=%d\n",
                         obp->fdmem.fd, read_err);
                return read_err;
            }

            /* A buggy or hostile file server may claim more than was asked. */
            if (n > want) {
                root_log("pq_init_run: proc_read returned %lx > %lx (fd=%d)\n",
                         (unsigned long) n, (unsigned long) want,
                         obp->fdmem.fd);
                return EIO;
            }
            if (n == 0)
                break;
            got += n;

            /* Each offset gets its own one-page retries, and a server that
             * answers again gets larger reads again.
             */
            floor_ns = 0;
            wait_ns = PQ_READ_WAIT_NS;
            if (piece < PQ_ZERO_PIECE)
                piece = piece * 2 < PQ_ZERO_PIECE ? piece * 2 : PQ_ZERO_PIECE;
        }
        if (len != got) {
            /* Past the end of the file. U-mode roottask cannot write the kernel
             * direct map: route through kernel_page_zero.
             */
            int rc = pq_zero(mm->obj_ref->pid, piece_paddr + got, len - got,
                             PQ_ZERO_PIECE);
            if (rc)
                return rc;
        }
        data->icache_check = 1;
        break;
    default:
        crash();
    }

    data->va += len;
    return EOK;
}
#undef PIECE_PA


/* RUSH1: Have to be more careful here. If one guy has the page RUSH1: mapped
 * MAP_NOINIT and another doesn't, we have a race RUSH1: condition about whether
 * the page is inited or not. RUSH1: Can only do the MAP_NOINIT if _all_ mmap's
 * to this RUSH1: page are MAP_NOINIT.
 */
static inline bool init_required(unsigned mmf, unsigned f)
{
    return !(f & PAQ_FLAG_INITIALIZED) &&
           ((f & PAQ_FLAG_INIT_REQUIRED) || !(mmf & MAP_NOINIT));
}


/* pmem-walk callback that initializes runs of pages needing init.
 *
 * Skips pages already initialized or not requiring init, then maps and
 * initializes each contiguous run that does, marking the quanta
 * PAQ_FLAG_INITIALIZED. The flags are read a window of quanta at a time and
 * each skipped or initialized stretch is marked by one call. Parameters:
 *   obp : object being walked (unused here)
 *   off : object offset of this quantum range (unused here)
 *   pq  : first quantum of the range
 *   num : number of quanta in the range
 *   d   : pointer to the struct data describing the mapping
 * Return value: EOK on success, or an errno on failure.
 */
static int pq_init(path_object_t *obp,
                   off64_t off,
                   struct pa_quantum *pq,
                   size_t num,
                   void *d)
{
    struct data *data = d;
    int r;
    struct mm_map *mm;
    struct pa_pq_win w;
    size_t at = 0; /* quanta of the range passed */
    size_t i;

#ifndef NDEBUG
    /* Check to make sure we've allocated pmem for the whole range */
    if (!pq)
        crash();
#undef INIT_MPW_FLAGS
#define INIT_MPW_FLAGS (MPW_HOLES | MPW_SYSRAM)
#endif
    mm = data->mm;
    pa_pq_win_init(&w, pq, num);
    data->win = &w;

    for (;;) {
        /* skip over pages that don't need initialization */
        size_t skip_start = at;
        bool unmarked = false;

        for (; at < num; at++) {
            unsigned f = pa_pq_win_flags(&w, at);

            if (init_required(mm->mmap_flags, f))
                break;
            unmarked |= !(f & PAQ_FLAG_INITIALIZED);
        }

        /* Mark those not yet initialized, if there are any: the test is on the
         * flags as they are now, so a page another thread marked meanwhile
         * keeps its own.
         */
        if (unmarked)
            pa_pq_modify_flags_all(
                pq + skip_start, at - skip_start, PAQ_FLAG_INITIALIZED,
                PAQ_FLAG_INIT_REQUIRED,
                PAQ_FLAG_INITIALIZED | PAQ_FLAG_INIT_REQUIRED, 0);
        data->va += (at - skip_start) << QUANTUM_BITS;
        if (at == num)
            return EOK;

        /* find the run of pages that need initialization; */
        data->pq = pq + at;
        data->init_run_start = data->va;
        i = 1;
        while (at + i < num &&
               init_required(mm->mmap_flags, pa_pq_win_flags(&w, at + i)))
            i++;

        /* do the initialization */
        r = pte_temp_map(mm->obj_ref->adp, data->va, data->pq, mm,
                         i << QUANTUM_BITS, pq_init_run, d);
        if (r != EOK)
            return r;
        data->fresh = 1;
        pa_pq_modify_flags_all(pq + at, i, PAQ_FLAG_INITIALIZED,
                               PAQ_FLAG_INIT_REQUIRED, 0, 0);
        at += i;
        /* The init may have waited on a server: read the rest afresh. */
        pa_pq_win_init(&w, pq, num);
    }
}


/* pmem-walk callback that installs page-table entries for a run.
 *
 * For fake (direct-physical) quanta it maps the whole run in one operation,
 * handling write-fault deferral and cache-coherency setup. For real quanta it
 * maps runs of initialized pages, adjusting protection for copy-on-write and
 * flushing caches when needed for instruction coherency. Parameters:
 *   obp : object being walked
 *   off : object offset of this quantum range
 *   pq  : first quantum of the range
 *   num : number of quanta in the range
 *   d   : pointer to the struct data describing the mapping
 * Return value: EOK on success, or an errno on failure.
 */
static int pq_map(path_object_t *obp,
                  off64_t off,
                  struct pa_quantum *pq,
                  size_t num,
                  void *d)
{
    struct data *data = d;
    struct mm_map *mm;
    struct mm_object_ref * or ;
    uintptr_t start;
    uintptr_t curr;
    paddr_t paddr;
    off64_t skip;
    unsigned mmap_flags;
    int r;
    unsigned i;
    unsigned paq_flag_intersection;
    unsigned mask;
    unsigned map_type;
    bool file_shared;
    int need_dcache_flush_for_icache;
    unsigned deferred;
    struct pa_pq_win w;

    mm = data->mm;
    or = mm->obj_ref;
    mmap_flags = mm->mmap_flags;
    map_type = mmap_flags & MAP_TYPE;

    /* A reference does not mark the pages of a shared file mapping as modified:
     * its stores are told by the dirty bit of its entries, and with
     * MAP_NOSYNCFILE they are not written at all.
     */
    file_shared = or->obp->hdr.type == OBJECT_MEM_FD && map_type == MAP_SHARED;
    start = data->va;
    paddr = pa_quantum_to_paddr(pq);
    need_dcache_flush_for_icache = 0;

    /* A write reference marks each initialized page it maps as modified. One
     * that a failure then leaves unmapped keeps the mark, which only says that
     * the page may have been written.
     */
    pa_pq_win_init_set(
        &w, pq, num,
        (data->flags & MR_WRITE) && !file_shared ? PAQ_FLAG_MODIFIED : 0,
        PAQ_FLAG_INITIALIZED);
    if (pa_pq_win_fake(&w)) {
        /* We only have a single pa_quantum_fake to cover the whole of the run,
         * so we need to adjust the paddr with the offset from the start.
         */
        skip = 0;
        if (data->off_start > off) {
            skip = data->off_start - off;
            paddr += (uint64_t) skip;
            num -= LEN_TO_NQUANTUM(skip);
        }
        if ((map_type != MAP_SHARED) && !(data->flags & MR_WRITE)) {
            /* Still want to fault on first write */
            mmap_flags &= ~(unsigned) PROT_WRITE;
        }
        if (!(mm->extra_flags & EXTRA_FLAG_CACHE_CLEANED)) {
            mm->extra_flags |= EXTRA_FLAG_CACHE_CLEANED;

            /* We're making an assumption here that we set up the PTE's for a
             * direct mapping in only one operation and as such we can get away
             * with just maintaining one bit about the cache being invalidated
             * rather than a bitmask for each of the pages. This is currently
             * the way things work because of the gear in mmap.c
             * (setup_mappings()). If things ever change, the check below will
             * catch the problem and someone will read this comment and say
             * Aaarrrggghhh!
             */
            if ((((mm->end - mm->start) + 1) != NQUANTUM_TO_LEN(num)) &&
                (obp->hdr.type == OBJECT_MEM_ANON)) {
                crash();
            }

            /* RUSH3: We can optimize this by not turning off the PROT_NOCACHE
             * RUSH3: if the paddr doesn't point to RAM: pa_paddr_to_quantum()
             * RUSH3: returns NULL. Maybe not - what about special purpose
             * RUSH3: ram that's outside the sysram region(s)? We need to map
             * cached initially so we can flush
             */
            mmap_flags &= ~(unsigned) PROT_NOCACHE;
        }

        data->va = start + NQUANTUM_TO_LEN(num);
        r = pte_map(or->adp, start, data->va - 1, (int) mmap_flags, or->obp,
                    paddr, 0);
        if (r == EOK) {
            if ((mmap_flags & PROT_WRITE) && !file_shared) {
                pa_pq_or_flags(pq, PAQ_FLAG_MODIFIED);
            }
            if (!(mmap_flags & PROT_NOCACHE) &&
                (mm->mmap_flags & PROT_NOCACHE)) {
                /* We've done a cached mapping, but the actual flags were for
                 * no-cache. We did this so that we can make sure there are no
                 * bits sitting around in the cache for the physical memory by
                 * invalidating the cache first
                 */
                r = pte_map(or->adp, start, data->va - 1,
                            (int) (mmap_flags | PROT_NOCACHE), or->obp, paddr,
                            0);
            }
        }
    } else {
        size_t at = 0; /* quanta of the range passed */

        data->va = start + NQUANTUM_TO_LEN(num);
        curr = start;
        for (;;) {
            size_t skip_start = at;

            /* Skip over non-initialized regions */
            while (at < num &&
                   !(pa_pq_win_flags(&w, at) & PAQ_FLAG_INITIALIZED))
                at++;
            if ((mmap_flags & PROT_EXEC) && at > skip_start)
                pa_pq_modify_flags_all(pq + skip_start, at - skip_start,
                                       PAQ_FLAG_HAS_INSTRS, 0, 0, 0);
            curr += (at - skip_start) << QUANTUM_BITS;
            paddr += (at - skip_start) << QUANTUM_BITS;
            if (at == num)
                return EOK;

            paq_flag_intersection = ~0U;
            start = curr;
            /* Find run of init'd pages */
            i = 0;
            {
                unsigned any_instrs = 0;

                do {
                    unsigned cur_flags = pa_pq_win_flags(&w, at + i);

                    paq_flag_intersection &= cur_flags;
                    any_instrs |= cur_flags & PAQ_FLAG_HAS_INSTRS;
                    ++i;
                } while (at + i < num &&
                         (pa_pq_win_flags(&w, at + i) & PAQ_FLAG_INITIALIZED));
                curr += (size_t) i << QUANTUM_BITS;
                if (!(mmap_flags & PROT_EXEC) && data->icache_check &&
                    any_instrs) {
                    pa_pq_modify_flags_all(pq + at, i, 0, PAQ_FLAG_HAS_INSTRS,
                                           PAQ_FLAG_HAS_INSTRS,
                                           PAQ_FLAG_HAS_INSTRS);
                    need_dcache_flush_for_icache = 1;
                }
            }
            if ((data->flags & MR_WRITE) || file_shared) {
                mask = ~0U;
            } else if ((paq_flag_intersection & PAQ_FLAG_MODIFIED) &&
                       (map_type == MAP_SHARED)) {
                /* If MAP_SHARED and all the pages were already marked as
                 * modified, we can turn on write perms in the PTE, even if this
                 * reference is only a read request.
                 */
                mask = ~0U;
            } else {
                /* Still need to know about the first write to the pages. */
                mask = ~(unsigned) PROT_WRITE;
            }
            /* Map the initialized region */
            r = pte_map_deferred(&deferred, or->adp, start, curr - 1,
                                 (int) (mmap_flags & mask), or->obp, paddr, 0);
            if (r != EOK)
                break;
            paddr += i << QUANTUM_BITS;
            at += i;
            if (data->icache_check) {
                unsigned cache_flags = 0;

                if (mm->mmap_flags & PROT_EXEC) {
                    cache_flags = MS_INVALIDATE_ICACHE;
                } else if (need_dcache_flush_for_icache) {
                    /* We don't have PROT_EXEC perms for the mapping, but
                     * there's at least one page that has a different mapping
                     * that does have PROT_EXEC and wasn't initialized at the
                     * time of the mmap(). We need to make sure that we flush
                     * the page down to a unified cache so the other mapping
                     * will pick up the right data for instruction fetches
                     */
                    cache_flags = MS_ASYNC;
                }
                if (cache_flags != 0) {
                    /* Program text (or data that aliases an executable mapping)
                     * was just written into these — possibly recycled — pages
                     * via ordinary data stores. RISC-V keeps NO coherence
                     * between data stores and the I-cache, and has no user-mode
                     * cross-hart fence.i, so before this code can run on any
                     * hart, fence.i must execute there. A hart still holding
                     * the previous tenant's I-cache lines for these physical
                     * pages would otherwise fetch stale instructions and jump
                     * into garbage (the FU740 "any program faults after N runs"
                     * bug — invisible on QEMU, which models no I-cache).
                     *
                     * Broadcast fence.i to every hart now, while we still hold
                     * the as, so the program is safe to dispatch wherever the
                     * scheduler later picks. Routed through a kernel extension:
                     * U-mode roottask cannot issue fence.i / SBI.
                     *
                     * RUSH1: a narrow window remains between pte_map above and
                     * this sync where a peer already executing in this as could
                     * fetch stale lines; closing it fully needs the pages
                     * mapped kernel-only until after the sync. Broadcasting
                     * here covers the spawn case (the program is not yet
                     * dispatched) which is what bites.
                     *
                     * While the process is being loaded the kernel owes that
                     * broadcast for an executable map to its start instead
                     * (mm_load_settle): nothing runs in it before then. Not for
                     * pages this reference wrote, though: a shared object's
                     * pages are another process's to map before that start, and
                     * must not be left for it to run unsynced.
                     */
                    if (!(deferred && !data->fresh &&
                          cache_flags == MS_INVALIDATE_ICACHE))
                        (void) kernel_icache_sync_all(or->adp);
                }
            }
        }
    }
    return r;
}


/* Copy a run of source pages into freshly-mapped private storage.
 *
 * Copies from the target process's user VA into the kernel-direct-map VA of the
 * new anonymous pages, zero-filling the trailing bss of a MAP_ELF mapping.
 * Parameters:
 *   dst : kernel-direct-map VA of the destination run
 *   len : length of the run in bytes
 *   d   : pointer to the struct data describing the mapping
 * Return value: EOK on success, or an errno on failure.
 */
static int pq_copy_run(void *dst, size_t len, void *d)
{
    struct data *data = d;
    struct mm_map *mm = data->mm;
    uintptr_t src = data->va;
    size_t copy_len = len;
    pid_t target_pid;
    int r;

    if ((src + len - 1) > (mm->end - mm->last_page_bss)) {
        /* The tail is the BSS of this private copy. U-mode roottask cannot
         * write the kernel direct map that dst points into.
         */
        copy_len -= mm->last_page_bss;
        r = kernel_page_zero(run_paddr(data, src) + copy_len,
                             mm->last_page_bss);
        if (r != EOK)
            return r;
    }

    /* src is a user VA in the TARGET process's as. In U-mode roottask the satp
     * stays loaded with roottask's own pgdir (the ROOTTASK_PID carve-out in
     * kernel_exit), so a direct memcpy from "src" would fault. as_memcpy
     * switches satp on the kernel side, copies under xfer fault recovery, then
     * restores satp. dst here is a kernel-direct-map VA from pte_temp_map(),
     * which remains accessible across the satp swap.
     */
    target_pid = mm->obj_ref ? mm->obj_ref->pid : 0;
    r = as_memcpy(target_pid, (void *) src, dst, copy_len,
                  AS_MEMCPY_FROM_TARGET);
    if (r != EOK)
        return r;
    data->va = src + len;
    return EOK;
}


/* pmem-walk callback that copies a run into private storage.
 *
 * Temporarily maps the run and copies via pq_copy_run, then marks the quanta
 * PAQ_FLAG_INITIALIZED. Parameters:
 *   obp : object being walked (unused here)
 *   off : object offset of this quantum range (unused here)
 *   pq  : first quantum of the range
 *   num : number of quanta in the range
 *   d   : pointer to the struct data describing the mapping
 * Return value: EOK on success, or an errno on failure.
 */
static int pq_copy(path_object_t *obp,
                   off64_t off,
                   struct pa_quantum *pq,
                   size_t num,
                   void *d)
{
    struct data *data = d;
    struct mm_map *mm;
    int r;

    mm = data->mm;
    data->pq = pq;
    data->init_run_start = data->va;
    r = pte_temp_map(mm->obj_ref->adp, data->va, pq, mm, NQUANTUM_TO_LEN(num),
                     pq_copy_run, d);
    if (r == EOK) {
        do {
            pa_pq_or_flags(pq, PAQ_FLAG_INITIALIZED);
            ++pq;
            --num;
        } while (num > 0);
    }
    return r;
}


/* Convert a shared/file-backed mapping run to private anonymous memory.
 *
 * Maps the source read-only, allocates anonymous backing store, copies the
 * contents into it, then swaps the map structures over to the new anonymous
 * object (copy-on-write fault handling). The copy is mapped over the object's
 * pages before the old mapping is unmapped, which keeps the entries
 * (UNMAP_PRIVATIZE), so the range never reads as unmapped. Parameters:
 *   data : the struct data describing the mapping; on success data->mm
 *          is updated to the new anonymous mapping
 * Return value: EOK on success, or an errno on failure.
 */
static int privatize(struct data *data)
{
    struct map_set ms;
    struct map_set repl_ms;
    int r;
    uintptr_t start;
    struct mm_object_ref * or ;
    path_object_t *anon;
    path_object_t *obp;
    struct mm_map *mm;
    struct mm_map *new;
    off64_t off;
    size_t len;
    address_t *adp;
    unsigned orig_mmap_flags;
    pid_t pid;
    int lazy = 0;

    start = data->va;
    mm = data->mm;
    or = mm->obj_ref;
    adp = or->adp;
    obp = or->obp;
    pid = or->pid; /* ms_unmap below may free mm and its reference */


    /* Create a readable mapping. icache_check is off so that pq_map() does no
     * cache flushing, since nothing executes from the object's pages here; the
     * copy's mapping below turns it on. MR_WRITE is off since these pages are
     * not modified. PROT_READ is set for the walk so the mapping is readable:
     * if the mmap() specified only PROT_WRITE, pq_map() would clear PROT_WRITE
     * to catch the first write, and pq_copy() below would fault on a mapping
     * with no access permissions.
     */
    data->icache_check = 0;
    data->flags &= ~(unsigned) MR_WRITE;
    orig_mmap_flags = mm->mmap_flags;
    mm->mmap_flags |= PROT_READ;
    len = (size_t) ((data->off_end - data->off_start) + 1);
    r = memobj_pmem_walk(MPW_PHYS | MPW_SYSRAM | MPW_KEEPS, obp,
                         data->off_start, data->off_end, pq_map, data);
    mm->mmap_flags = orig_mmap_flags;
    if (r != EOK)
        goto fail2; /* earlier runs of the walk may be mapped */
    data->flags |= MR_WRITE;

    /* Allocate anonymous memory.  adp->anon moved to root_process_t. */
    anon = (pid != 0) ? (root_proc(pid))->anon : NULL;
    if (!anon) {
        r = EINVAL;
        goto fail2;
    }
    if (ANMEM_MULTI_REFS(anon)) {
        memobj_lock(anon);
    }

    /* RUSH2: Assuming that we always get the same offset for the same 'start'
     */
    off = anmem_offset(anon, start, len);
    if (mm->extra_flags & EXTRA_FLAG_COW_LAZY) {
        /* as_mmap reserved no copy for a read-only mapping: allocate it now.
         * The range is this mapping's, so the anonymous object holds nothing
         * there, and on failure all of it is freed again.
         */
        lazy = 1;
        r = memobj_pmem_add(anon, off, len, (int) mm->mmap_flags);
        if (r != EOK)
            goto fail3;
    }
    /* Copy from the shared to private storage */
    data->va = start;
    data->off_start = off;
    data->off_end = off + (off64_t) len - 1;
    r = memobj_pmem_walk(MPW_SYSRAM | MPW_KEEPS, anon, off, data->off_end,
                         pq_copy, data);
    if (r != EOK)
        goto fail3;
    /* Switch the map structures to the anonymous memory */
    r = map_create(&ms, &repl_ms, &(root_proc(pid))->map, start, len, 0,
                   MAP_FIXED);
    if (r != EOK)
        goto fail3;
    new = ms.first;
    new->offset = off;

    /* Keep MAP_ELF on privatized mappings. Loader paths may mprotect unaligned
     * PLT regions, and vm-ctrl.c relies on MAP_ELF to tolerate that case.
     */
    new->mmap_flags =
        (mm->mmap_flags & ~(unsigned) (MAP_PHYS | MAP_NOSYNCFILE)) |
        MAP_SYSRAM | MAP_ANON;
    new->extra_flags = mm->extra_flags & ~(unsigned) EXTRA_FLAG_COW_LAZY;
    new->reloc = mm->reloc;

    /* Take the reference first: it is the last step that can fail, and once
     * ms_unmap has run the old mapping is gone and cannot be restored.
     */
    r = memref_add(new, anon, pid, adp, NOFD);
    if (r != EOK)
        goto fail4;

    /* Map the copy over the object's pages before the old mapping lets them go,
     * so a thread reading the range meanwhile never finds it unmapped, even
     * when the unmap below frees the object's pages (the last mapping of an
     * unlinked object, or typed memory): the entries name the copy by then. The
     * copy's pages may be recycled and were written by data stores, so an
     * executable range is synced (fence.i on every hart) before its entries are
     * published: a thread of this process may be running in it. The caller maps
     * the copy again, which changes nothing and owes no sync.
     */
    if (mm->mmap_flags & PROT_EXEC)
        (void) kernel_icache_sync_all(adp);
    data->mm = new;
    data->va = start;
    r = memobj_pmem_walk(MPW_SYSRAM | MPW_KEEPS, anon, off, data->off_end,
                         pq_map, data);

    /* MAPFIELDS: copy field data from 'mm' to 'new'. The as owner's pid lives
     * on or->pid (mm_object_ref); pass it so ms_unmap's proc_lock_owner_mark /
     * rwlock checks see the correct root_process_t. The rwlock state is
     * per-root_process_t, so a pid=0 fallback would trip the !WLOCK CRASHCHECK
     * in proc_lock_owner_mark. Neither ms_unmap nor map_add fails; map_create
     * refused a range holding a special mapping, the one kind ms_unmap keeps.
     */
    if (r == EOK)
        r = ms_unmap(pid, adp, &repl_ms, UNMAP_PRIVATIZE | UNMAP_NORLIMIT);
    if (r != EOK) {
        /* The copy's pages are unmapped before they can be freed below. */
        (void) pte_unmap(adp, start, start + len - 1, anon);
        memref_del(new);
        goto fail4;
    }

    /* ms_unmap freed mm and its object reference, and nothing from here on can
     * fail.
     */
    (void) map_add(&ms);
    map_coalese(&ms);

    data->mm = ms.first;
    data->unlock_obp = ANMEM_MULTI_REFS(anon);
    proc_pgrp_window(PGRP_WINDOW_PRIVATIZE);
    return EOK;

fail4:
    map_destroy(&ms);
    map_coalese(&repl_ms);

fail3:
    if (lazy)
        memobj_pmem_del_len(anon, off, len);
    if (ANMEM_MULTI_REFS(anon)) {
        memobj_unlock(anon);
    }

fail2:
    /* The mapping may show the object pages mapped above, whose tail is not
     * this mapping's zeroed BSS. Mark them (SIGBUS) as a failed growth does, or
     * drop them; a later reference of the range (mem_offset, a retried mmap)
     * privatizes again.
     */
    if (pte_bad(adp, start, start + len - 1) == EOK)
        obp->mem.mm.flags |= MM_MEM_HAS_BAD_PAGE;
    else
        (void) pte_unmap(adp, start, start + len - 1, obp);
    return r;
}


/* Reference (fault in) a range of a single mapping.
 *
 * Allocates and initializes the backing physical memory for [start, end],
 * privatizing the range when a write reference hits a non-anonymous private
 * mapping, then installs the page-table entries. Operates on one mm_map entry
 * at a time. Parameters:
 *   mmp   : in/out — the mapping to reference; updated if privatize()
 *           replaces it (a failed privatize() leaves it in place)
 *   start : start virtual address of the range
 *   end   : end virtual address of the range
 *   flags : MR_* reference flags (MR_WRITE, MR_NOINIT, MR_TRUNC, …)
 *   ms    : map set to keep in sync across a privatize (may be NULL)
 * Return value: EOK on success, or an errno on failure.
 */
int memory_reference(struct mm_map **mmp,
                     uintptr_t start,
                     uintptr_t end,
                     unsigned flags,
                     struct map_set *ms)
{
    path_object_t *obp;
    struct mm_map *mm;
    struct mm_object_ref * or ;
    int r;
    struct data data;
    uintptr_t valid_end;
    bool copied = false; /* privatize mapped a copy over the range */

    mm = *mmp;

    /* Memory-pressure policy (section 18): RTMux does not reclaim, page out, or
     * swap a process's mapped memory, and has no OOM killer, so a process keeps
     * its mapped memory until it frees it or exits. The per-process cap is
     * RLIMIT_AS (and RLIMIT_DATA for private anonymous memory), checked at map
     * time by rlimit_blown in mm-rlimit.c; with no demand paging a mapping is
     * backed when it is created, so that cap also bounds what the process can
     * allocate. Realtime processes stay safe by allocating their working set up
     * front, since it is never reclaimed.
     */

    /* Only handles one mm_map entry at a time. */
    CRASHCHECK(start < mm->start || end > mm->end);

    or = mm->obj_ref;
    obp = or->obp;

    if (mm->mmap_flags & PROT_WRITE) {
        if (!CPU_FAULT_ON_WRITE_WORKS) {
            /* If we can write to this memory and fault on write doesn't work,
             * always pretend the access is a write to force privatization (if
             * needed)
             */
            flags |= MR_WRITE;

            /* RUSH3: If we force on MR_WRITE and MR_NOINIT is also on, RUSH3:
             * kick out of the optimization because privatize() doesn't RUSH3:
             * handle a range that has uninitialized quantums properly.
             */
            if (((mm->mmap_flags & MAP_TYPE) == MAP_PRIVATE) &&
                (obp->hdr.type != OBJECT_MEM_ANON) && (flags & MR_NOINIT)) {
                return EOK;
            }
        }
    }

    /* RUSH1: We might be asked to 'reference' beyond the end of a shared RUSH1:
     * memory object (the start/end pointers might be beyond RUSH1:
     * obp->mem.mm.size). Make sure we handle that without blowing RUSH1: up.
     */
    start = ADDR_PAGE(start);
    end = ADDR_PAGE(end) | (__PAGESIZE - 1);
    data.off_end = mm->offset + (off64_t) (end - mm->start);
    data.off_start = mm->offset + (off64_t) (start - mm->start);
    if (flags & MR_TRUNC) {
        /* Truncate the reference to the limit of the object. The pages past it
         * are marked so that touching one is SIGBUS; vm_grow_drain maps them if
         * the object grows to cover them.
         */
        off64_t limit = obp->mem.mm.size;
        /* The growing writer holds both locks during destination setup. */
        if (or->pid == ROOTTASK_PID && obp->hdr.type == OBJECT_MEM_SHARED &&
                  obp->shmem.write_end)
            limit = obp->shmem.write_end;
        if (data.off_end >= limit) {
            uintptr_t past = start;

            if (data.off_start < limit) {
                data.off_end = (limit - 1) | (off64_t) (__PAGESIZE - 1);
                past += (uintptr_t) (data.off_end + 1 - data.off_start);
            }
            if (past <= end) {
                r = pte_bad(or->adp, past, end);
                if (r != EOK)
                    return r;
                obp->mem.mm.flags |= MM_MEM_HAS_BAD_PAGE;

                /* A writable mapping with no page of the file yet makes no
                 * entry that would say so (pte_track), and its msync() is to
                 * ask for the size all the same.
                 */
                if (obp->hdr.type == OBJECT_MEM_FD &&
                    mm_flags_tracked(mm->mmap_flags) &&
                    (mm->mmap_flags & PROT_WRITE))
                    atomic_store_explicit(&obp->mem.mm.needssync, true,
                                          memory_order_relaxed);
            }
            if (past == start)
                return EOK;
        }
    }

    data.mm = mm;
    data.unlock_obp = 0;
    data.icache_check = 0;
    data.fresh = 0;
    data.flags = flags;

    valid_end = mm->end - mm->last_page_bss;

    if (!(flags & MR_NOINIT)) {
        data.va = start;
        r = memobj_pmem_walk(INIT_MPW_FLAGS | MPW_KEEPS, obp, data.off_start,
                             data.off_end, pq_init, &data);
        if (r != EOK)
            return r;
        if (end > valid_end) {
            /* Force privatization. We can only zero the last partial page when
             * it's been privatized, since the memory might be coming from an
             * OBJECT_MEM_SHARED and we don't want to damage the underlying
             * memory.
             */
            flags |= MR_WRITE;
        }
    } else if (end > valid_end) {
        /* Don't try to map in the partial last page - we need to wait until we
         * really reference it so it can be privatized
         */
        if ((data.off_end - data.off_start) <= QUANTUM_SIZE) {
            return EOK;
        }
        data.off_end -= QUANTUM_SIZE;
    }

    /* RUSH2: Have to handle COW, COR */
    if (flags & MR_WRITE) {
        /* MR_WRITE might have been turned on after first assignment above */
        data.flags = flags;
        if ((mm->mmap_flags & MAP_TYPE) == MAP_PRIVATE) {
            switch (obp->hdr.type) {
            case OBJECT_MEM_ANON:
                break;
            default:
                /* Change the memory to private and anonymous. */
                data.va = start;
                r = privatize(&data);
                if (r != EOK)
                    return r;
                copied = true;
                if (mm != data.mm) {
                    if (ms) {
                        map_set_update(ms, mm, data.mm);
                    }
                    mm = data.mm;
                    *mmp = mm;
                    or = mm->obj_ref;
                    obp = or->obp;
                }
                break;
            }
        } else if (obp->hdr.type == OBJECT_MEM_FD) {
            if (!(mm->mmap_flags & MAP_NOSYNCFILE)) {
                atomic_store_explicit(&obp->mem.mm.needssync, true,
                                      memory_order_relaxed);
            }
        }
    }

    switch (obp->hdr.type) {
    case OBJECT_MEM_SHARED:
        if (obp->mem.mm.flags & MM_SHMEM_IFS)
            break;
        /* fall through */
    case OBJECT_MEM_FD:
    case OBJECT_MEM_TYPED:
        /* RUSH3: If we could tell if the object has been written to RUSH3: or
         * not since the last PROC_EXEC mapping, we could RUSH3: reduce the
         * number of times that we have to invalidate RUSH3: the icache.
         */
        data.icache_check = 1;
        break;
    default:
        break;
    }

    data.va = start;
    r = memobj_pmem_walk(MPW_PHYS | MPW_SYSRAM | MPW_KEEPS, obp, data.off_start,
                         data.off_end, pq_map, &data);
    if (copied && r != EOK) {
        /* privatize mapped the copy over all of the range, and the object it
         * copied may be gone: a failure leaves none of the copy mapped.
         */
        (void) pte_unmap(or->adp, start,
                         start + (uintptr_t) (data.off_end - data.off_start),
                         obp);
    }

    if (data.unlock_obp)
        memobj_unlock(obp);
    return r;
}
