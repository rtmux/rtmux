/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * vm_ops->map_xfer: translate another process's user-VA IOV entries into
 * kernel-direct-map ones, so xferiov copies cross-as without a satp switch.
 */

#include <core/globals.h>
#include "as.h"       /* address_t, pagetable_t, pte_t, paddr_t */
#include <limits.h>   /* INT_MAX */
#include <pte-walk.h> /* cpu_pte_lookup, pte_walk_leaf_paddr, PGSIZE */
#include <page-refresh.h>
#include <unistd.h> /* iov_t, GETIOVBASE / GETIOVLEN / SETIOV */

#ifndef MAPADDR_FLAGS_SYSPRP
#define MAPADDR_FLAGS_SYSPRP 0x2
#endif
#ifndef MAPADDR_FLAGS_IOVKERNEL
#define MAPADDR_FLAGS_IOVKERNEL 0x8000
#endif

#ifndef WITHIN_BOUNDARY
#define WITHIN_BOUNDARY(addr, last, bound)       \
    ((uintptr_t) (addr) < (uintptr_t) (bound) && \
     (uintptr_t) (last) < (uintptr_t) (bound))
#endif

/* PA backing va and the bytes left in its leaf; (paddr_t)-1 on a miss, which is
 * exactly where the hardware would fault (shared walk in pte-walk.h).
 */
/*@ requires contig == \null || \valid(contig); */
static paddr_t pte_walk_va_to_pa(pagetable_t pgdir,
                                 uintptr_t va,
                                 size_t *contig,
                                 pte_t *ep)
{
    int level;
    pte_t e;

    if (!cpu_pte_lookup(pgdir, va, &level, &e))
        return (paddr_t) -1;
    if (ep)
        *ep = e;
    return (paddr_t) pte_walk_leaf_paddr(e, level, va, contig);
}

/* Copy one iov_t out of prp's address space. With xlate, the entry is at a user
 * VA and is translated and copied per page: it can straddle a page, and
 * consecutive user pages are not physically consecutive.
 *
 * A non-zero bound range-checks the entry's VA first: a large part count could
 * walk the cursor past the process boundary into the high-half kernel map,
 * where the walk would succeed and leak kernel memory (zero: SYSPRP).
 *
 * cache_va/cache_pa carry the last translated 4 KiB page across calls (seed
 * cache_va = -1), so entries sharing a page share one walk.
 * Return value: 0, or -1 on a miss or an out-of-bounds entry VA.
 */
static int fetch_iov(pagetable_t pgdir,
                     uintptr_t uva,
                     bool xlate,
                     uintptr_t bound,
                     uintptr_t *cache_va,
                     paddr_t *cache_pa,
                     iov_t *out)
{
    if (!xlate) {
        *out = *(const iov_t *) uva;
        return 0;
    }

    if (bound) {
        uintptr_t last = uva + sizeof(iov_t) - 1;
        if (last < uva || !WITHIN_BOUNDARY(uva, last, bound))
            return -1;
    }

    uint8_t *dst = (uint8_t *) out;
    size_t remaining = sizeof(iov_t);
    while (remaining) {
        uintptr_t page = uva & ~((uintptr_t) PGSIZE - 1);
        size_t pgoff = uva & (PGSIZE - 1);
        paddr_t pa;

        if (page == *cache_va) {
            pa = *cache_pa + pgoff;
        } else {
            pa = pte_walk_va_to_pa(pgdir, uva, NULL, NULL);
            if (pa == (paddr_t) -1)
                return -1;
            *cache_va = page;
            *cache_pa = pa - pgoff; /* 4 KiB page-base PA */
        }

        size_t n = PGSIZE - pgoff;
        if (n > remaining)
            n = remaining;
        memcpy(dst, (const void *) ((uintptr_t) pa + KERNEL_VIRT_BASE), n);
        dst += n;
        uva += n;
        remaining -= n;
    }
    return 0;
}

/* The whole entry, not only the part that is still to move, must lie inside the
 * boundary: its base plus an offset can wrap into range while the entry itself
 * does not. An empty entry moves nothing and is not checked.
 */
static bool entry_in_bound(const iov_t *e, unsigned flags, uintptr_t bound)
{
    uintptr_t base = (uintptr_t) GETIOVBASE(e), last;
    size_t len = GETIOVLEN(e);

    if (len == 0)
        return true;
    last = base + len - 1;
    return last >= base && ((flags & MAPADDR_FLAGS_SYSPRP) ||
                            WITHIN_BOUNDARY(base, last, bound));
}

/* Translate up to *pnparts of prp's IOV entries, *poff bytes into *piov, into
 * kernel-direct-map entries in niov; kernel VAs pass through. *piov, *pparts,
 * *poff and *pnparts are updated to the progress made. uva (may be NULL)
 * receives each entry's user range for mm_xfer_stored, or its kernel address
 * when it has no mark to set. Flags: SYSPRP bypasses bounds, IOVKERNEL skips
 * translating the IOV array, WRITE fails on a page without PTE_W but for one
 * whose access a page refresh holds: that one is mapped as one part within the
 * page, with bit i of *pmarked set for part i, and the caller breaks the mark
 * just before it copies into the part (xferiov_walk), so that a page it does
 * not reach keeps the mark and the refresh its merge. A WRITE that reaches a
 * tracked page marks the hart's step first (xfer_write_step_begin), which the
 * caller ends after mm_xfer_stored. pmarked and uva are needed with WRITE.
 * Return value: bytes mapped, 0 if exhausted, -1 on error.
 */
int mm_map_xfer(process_t *actprp,
                process_t *prp,
                iov_t **piov,
                int *pparts,
                size_t *poff,
                iov_t *niov,
                iov_t *uva,
                int *pnparts,
                unsigned flags,
                uint32_t *pmarked)
{
    address_t *adp;
    pagetable_t pgdir;
    iov_t *iov;
    iov_t cur;
    uintptr_t uiov;
    int parts, nparts, nparts_max, iov_advances, bytes;
    size_t off;
    uintptr_t bound;
    uintptr_t iov_bound;
    uintptr_t cache_va = (uintptr_t) -1;
    paddr_t cache_pa = 0;
    bool xlate_iov;
    bool step_marked = false;

    /* A stepped call maps one step of work, returning XFER_MAP_YIELD with the
     * position updated when a skip or empty entries use it up.
     */
    bool step = (flags & MAPADDR_FLAGS_STEP) != 0;
    size_t bcap = step ? XFER_STEP_BYTES : (size_t) INT_MAX;
    int acap = step ? XFER_STEP_ENTRIES : INT_MAX;

    (void) actprp;

    if (pmarked)
        *pmarked = 0;
    if (!prp || !(adp = prp->memory))
        return -1;
    pgdir =
        (pagetable_t) ((uintptr_t) adp->cpu.ptroot_paddr + KERNEL_VIRT_BASE);

    iov = *piov;
    parts = *pparts;
    bound = prp->boundary_addr;
    nparts_max = *pnparts;
    iov_advances = 0;

    /* The IOV array may itself be in prp's user space: carry its user VA in
     * uiov and fetch each entry through fetch_iov().
     */
    xlate_iov = !(flags & MAPADDR_FLAGS_IOVKERNEL) &&
                (uintptr_t) iov < KERNEL_VIRT_BASE;
    iov_bound = (flags & MAPADDR_FLAGS_SYSPRP) ? 0 : bound;
    uiov = (uintptr_t) iov;
    if (fetch_iov(pgdir, uiov, xlate_iov, iov_bound, &cache_va, &cache_pa,
                  &cur) < 0)
        return -1;

    off = *poff;
    while (off >= GETIOVLEN(&cur)) {
        size_t len = GETIOVLEN(&cur);
        if (--parts == 0)
            return 0;
        off -= len;
        uiov += sizeof(iov_t);
        iov_advances++;
        if (fetch_iov(pgdir, uiov, xlate_iov, iov_bound, &cache_va, &cache_pa,
                      &cur) < 0)
            return -1;
        if (iov_advances >= acap) {
            *pnparts = 0;
            *pparts = parts;
            *poff = off;
            *piov = *piov + iov_advances;
            return XFER_MAP_YIELD;
        }
    }

    if (!entry_in_bound(&cur, flags, bound))
        return -1;
    uintptr_t addr = (uintptr_t) GETIOVBASE(&cur) + off;
    size_t size = GETIOVLEN(&cur) - off;

    nparts = 0;
    bytes = 0;

    while (nparts < nparts_max && (size_t) bytes < bcap &&
           iov_advances < acap) {
        if (size == 0) {
            if (--parts <= 0)
                break;
            uiov += sizeof(iov_t);
            iov_advances++;
            if (fetch_iov(pgdir, uiov, xlate_iov, iov_bound, &cache_va,
                          &cache_pa, &cur) < 0)
                return -1;
            if (!entry_in_bound(&cur, flags, bound))
                return -1;
            addr = (uintptr_t) GETIOVBASE(&cur);
            size = GETIOVLEN(&cur);
            if (size == 0)
                continue;
        }

        /* A kernel address passes through: no page to mark, bytes to count. */
        uintptr_t kva = addr, mark = addr;
        size_t chunk = size;

        if (addr < KERNEL_VIRT_BASE) {
            size_t contig = 0;
            pte_t te;
            paddr_t pa = pte_walk_va_to_pa(pgdir, addr, &contig, &te);

            /* The step is marked before the entry is read again: a refresh that
             * takes the access after this read waits for the step.
             */
            if (pa != (paddr_t) -1 && (flags & MAPADDR_FLAGS_WRITE) &&
                (te & PTE_SW_TRK) && !step_marked) {
                xfer_write_step_begin();
                step_marked = true;
                pa = pte_walk_va_to_pa(pgdir, addr, &contig, &te);
            }
            if (pa == (paddr_t) -1)
                return -1;

            /* A write never lands in a page a store would fault on: a read-only
             * or copy-pending page is shared with others. One whose access a
             * page refresh holds is writable, but only once the copy breaks the
             * mark, as it reaches the part (xferiov_walk): the part ends at the
             * page's end, so one break covers it.
             */
            if ((flags & MAPADDR_FLAGS_WRITE) && !(cpu_pte_prot(te) & PTE_W)) {
                if (!(te & PTE_SW_WP) || !pmarked || !uva ||
                    nparts >= XFER_MARKED_MAX)
                    return -1;
                *pmarked |= 1u << nparts;
                atomic_fetch_add_explicit(&page_refresh_xfer_marked, 1,
                                          memory_order_relaxed);
                contig = PGSIZE - (addr & (PGSIZE - 1));
            }
            kva = (uintptr_t) pa + KERNEL_VIRT_BASE;
            mark = (te & PTE_SW_TRK) ? addr : kva; /* only a tracked page */
            if (contig < size)
                chunk = contig;
        }
        if (chunk > bcap - (size_t) bytes)
            chunk = bcap - (size_t) bytes;
        SETIOV(&niov[nparts], (void *) kva, chunk);
        if (uva)
            SETIOV(&uva[nparts], (void *) mark, chunk);
        nparts++;
        bytes += (int) chunk;
        addr += chunk;
        size -= chunk;
    }

    *pnparts = nparts;
    *pparts = parts;
    *poff = GETIOVLEN(&cur) - size;
    *piov = *piov + iov_advances;

    /* The step ran out over empty entries: restart from the position. */
    if (bytes == 0 && parts > 0 && size == 0 && nparts == 0)
        return XFER_MAP_YIELD;
    return bytes;
}

/* mm_xfer_stored, with as_slock held. */
static void xfer_stored_locked(process_t *prp,
                               const iov_t *uva,
                               const iov_t *kva,
                               int n,
                               size_t bytes)
{
    address_t *adp;
    pagetable_t pgdir;

    if (!prp || !(adp = prp->memory))
        return;
    pgdir =
        (pagetable_t) ((uintptr_t) adp->cpu.ptroot_paddr + KERNEL_VIRT_BASE);

    /* The data stores come before the loads of the entries below: a store
     * buffer must not let this hart read PTE_D set, and skip the mark, ahead of
     * the data a collection that then cleared the bit would write back.
     */
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    for (int i = 0; i < n && bytes; ++i) {
        uintptr_t va = (uintptr_t) GETIOVBASE(&uva[i]);
        size_t len = GETIOVLEN(&uva[i]);
        uintptr_t first, last;
        paddr_t pa;

        if (len > bytes)
            len = bytes;
        bytes -= len;
        if (len == 0 || va >= KERNEL_VIRT_BASE)
            continue; /* its bytes are counted, and it has no page to mark */
        last = va + len - 1;

        /* Mark only the page the copy wrote: an entry since remapped names
         * another page and is not marked.
         */
        pa = ((paddr_t) (uintptr_t) GETIOVBASE(&kva[i]) - KERNEL_VIRT_BASE) &
             ~(paddr_t) (PGSIZE - 1);
        first = va & ~(uintptr_t) (PGSIZE - 1);
        for (va = first; va <= last; va += PGSIZE) {
            pte_t e;
            pte_t *pte = pte_walk_track_slot(pgdir, va, &e);
            const pte_t want = PTE_V | PTE_SW_TRK;

            if (pte && pte_refresh_marked(e) && PTE2PA(e) == pa + (va - first))
                e = page_refresh_break(pte, PTE_W | PTE_D);
            while (pte && (e & want) == want && (cpu_pte_prot(e) & PTE_U) &&
                   PTE2PA(e) == pa + (va - first) && !(e & PTE_D) &&
                   !__atomic_compare_exchange_n(pte, &e, e | PTE_D, 0,
                                                __ATOMIC_ACQ_REL,
                                                __ATOMIC_RELAXED))
                ;
            if (va + PGSIZE < va)
                break;
        }
    }
}

/* Record the stores a transfer made through the direct map into prp's pages
 * named by uva[0..n): set PTE_D of each tracked entry, as a store fault would.
 * Only the first bytes bytes count: an unreached page written back would
 * clobber another writer. It runs after the copy, or a collection clearing the
 * bit before the copy would leave data in a clean-looking page. The entry is
 * changed only while still valid and tracked (whatever its write permission).
 *
 * With no tracked page (nearly every transfer) it takes no lock or fence.
 * Otherwise it runs under as_slock, which mm_mdestroy takes before freeing the
 * tables. Tracked pages are 4 KiB and a step names at most XFER_IOV_NUM (32)
 * entries, so the lock covers at most 32 walks and compare-and-swaps.
 *
 * A store into a page being unmapped has no defined outcome. The debug arm that
 * has MS_INVALIDATE drop the clean pages (PGRP_DEBUG_MSYNC_DISCARD) can lose a
 * store with no fault: a read() whose copy has landed but whose mark has not is
 * one, as the drop is not ordered with the mark. A refresh in place waits for
 * the step that makes both (page-refresh.h). An entry whose access a refresh
 * holds takes PTE_W back with its PTE_D, which breaks the refresh.
 */
void mm_xfer_stored(process_t *prp,
                    const iov_t *uva,
                    const iov_t *kva,
                    int n,
                    size_t bytes)
{
    size_t left = bytes;
    bool marks = false;

    for (int i = 0; i < n && left && !marks; ++i) {
        size_t len = GETIOVLEN(&uva[i]);

        if (len > left)
            len = left;
        left -= len;
        marks = len && (uintptr_t) GETIOVBASE(&uva[i]) < KERNEL_VIRT_BASE;
    }
    if (!marks)
        return;
    kspinlock_lock(&as_slock);
    xfer_stored_locked(prp, uva, kva, n, bytes);
    kspinlock_unlock(&as_slock);
}

/* mm_xfer_stored for one range written outside a transfer; as_slock held. */
void mm_range_stored(process_t *prp,
                     const void *uva,
                     const void *kva,
                     size_t len)
{
    iov_t v, k;

    SETIOV(&v, (void *) uva, len);
    SETIOV(&k, (void *) kva, len);
    xfer_stored_locked(prp, &v, &k, 1, len);
}
