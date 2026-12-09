/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * mm_map_xfer — kernel-resident IOV remapper for cross-as message transfer
 * (xfermsg's dst-path / src-path). Replaces the call into as_map_xfer in
 * roottask text, which is unfetchable from S-mode now that roottask runs U-mode
 * (PTE_U=1 on its pages).
 *
 * Contract (matches vm_ops->map_xfer):
 *   Translate "parts" user-VA IOV entries from process "prp" (which
 *   may have a different satp than the active as "actprp") into
 *   up to "*pnparts" kernel-direct-map IOV entries in "niov".
 *
 *   Returns: bytes mapped, 0 if exhausted, -1 on error.
 *   Updates *piov / *pparts / *poff / *pnparts to reflect progress.
 *
 * Only the page-table walker differs from xferiov's plain memcpy path — once
 * the user VAs are translated to kernel-direct-map VAs (PA + KERNEL_VIRT_BASE),
 * xferiov copies them safely under the active satp. This keeps cross-as IPC
 * copy deterministic without a temporary satp switch.
 */

#include <core/globals.h>
#include "as.h"          /* address_t, pagetable_t, pte_t, paddr_t */
#include <limits.h>      /* INT_MAX */
#include <sv39-lookup.h> /* cpu_pte_lookup, sv39_leaf_paddr, PGSIZE */
#include <unistd.h>      /* iov_t, GETIOVBASE / GETIOVLEN / SETIOV */

/* vm-hooks.h flags — duplicated here to avoid header churn */
#ifndef MAPADDR_FLAGS_SYSPRP
#define MAPADDR_FLAGS_SYSPRP 0x2
#endif
#ifndef MAPADDR_FLAGS_IOVKERNEL
#define MAPADDR_FLAGS_IOVKERNEL 0x8000
#endif

/* WITHIN_BOUNDARY lives in macros.h (already pulled by core/globals.h) but is
 * namespaced for arch-specific overrides; the canonical RISC-V definition is
 * "addr/last must both be < boundary".
 */
#ifndef WITHIN_BOUNDARY
#define WITHIN_BOUNDARY(addr, last, bound)       \
    ((uintptr_t) (addr) < (uintptr_t) (bound) && \
     (uintptr_t) (last) < (uintptr_t) (bound))
#endif

/* sv39_va_to_pa — read-only walk of an Sv39 page table.
 *
 * Returns the physical address backing "va" and the number of contiguous bytes
 * remaining in that mapping (4 KiB for L0 leaf, 2 MiB for L1 megapage, 1 GiB
 * for L2 gigapage); (paddr_t)-1 on miss.
 *
 * The walk is the shared one in sv39-lookup.h, so a W-only leaf or a misaligned
 * superpage misses here exactly as the hardware would fault on it.
 */
/*@ requires contig == \null || \valid(contig); */
static paddr_t sv39_va_to_pa(pagetable_t pgdir,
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
    return (paddr_t) sv39_leaf_paddr(e, level, va, contig);
}

/* fetch_iov — copy one iov_t entry out of prp's address space into "out".
 *
 * When "xlate" is true the entry lives at a user VA whose backing page must be
 * walked; the 16-byte entry can straddle a page boundary (an array not aligned
 * to sizeof(iov_t) within its first page), so translate and copy per page. When
 * false (IOVKERNEL, or a kernel-direct VA) the entry is read directly.
 *
 * This is what lets the caller walk the IOV array by user VA and re-translate
 * every entry: consecutive user pages are not physically consecutive, so a
 * kernel-direct alias of the array's first page cannot be advanced across a
 * page boundary.
 *
 * When "bound" is non-zero the entry's own VA range is range-checked against it
 * first: the array cursor is a user VA the caller advances by sizeof(iov_t),
 * and a large part count could walk it past the process boundary into the
 * high-half kernel map (present in every AS), where the page walk below would
 * succeed and leak kernel memory. A zero "bound" waives the check
 * (MAPADDR_FLAGS_SYSPRP).
 *
 * "cache_va"/"cache_pa" carry the last translated 4 KiB page across calls (seed
 * cache_va = (uintptr_t)-1). Consecutive entries usually share a page — up to
 * 256 iov_t per 4 KiB — so this reuses one walk per page instead of one per
 * entry, keeping the old translate-once cost while re-walking on a page
 * crossing (which is exactly what the per-page correctness rule needs).
 *
 * Returns 0 on success, -1 on a translation miss or out-of-bounds entry VA.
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
            pa = sv39_va_to_pa(pgdir, uva, NULL, NULL);
            if (pa == (paddr_t) -1)
                return -1;
            *cache_va = page;
            *cache_pa = pa - pgoff; /* 4 KiB page-base PA */
        }

        /* Copy only to the 4 KiB page end; the next page re-checks the cache (a
         * 16-byte entry that straddles a page boundary needs both walks).
         */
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

/* mm_map_xfer — translate a process's user-VA IOV list into kernel- direct-map
 * IOV entries for cross-as message transfer.
 *
 * Walks prp's Sv39 page table to convert up to *pnparts user-VA IOV entries
 * (starting *poff bytes into *piov) into kernel-direct-map IOV entries in niov;
 * kernel-VA entries pass through untranslated. Updates *piov / *pparts / *poff
 * / *pnparts to reflect progress. Parameters:
 *   actprp  : active address space (unused; satp is set by the caller)
 *   prp     : process whose page table backs the source IOV VAs
 *   piov    : in/out pointer to the current IOV entry, advanced on return
 *   pparts  : in/out count of remaining IOV entries
 *   poff    : in/out byte offset into the current IOV entry
 *   niov    : output array of translated kernel-direct-map IOV entries
 *   uva     : with MAPADDR_FLAGS_WRITE, the same entries as the user VA
 *             ranges they came from, for mm_xfer_stored once the copy is done;
 *             an entry that has no mark to set (a kernel address, or a page
 *             that is not tracked) names its kernel address instead; may be
 *             NULL
 *   pnparts : in/out capacity of niov, set to entries produced on return
 *   flags   : MAPADDR_FLAGS_* (SYSPRP bypasses bounds, IOVKERNEL skips
 *             translating the IOV pointer itself, WRITE makes a page without
 *             PTE_W, a PROT_READ mapping or a private one still to be copied,
 *             fail the call)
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
                unsigned flags)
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

    /* A stepped call (msg_readv, msg_writev) maps at most one step of work and
     * returns XFER_MAP_YIELD with the position updated when a skip or a run of
     * empty entries uses up its step; any other call is not capped.
     */
    bool step = (flags & MAPADDR_FLAGS_STEP) != 0;
    size_t bcap = step ? XFER_STEP_BYTES : (size_t) INT_MAX;
    int acap = step ? XFER_STEP_ENTRIES : INT_MAX;

    (void) actprp; /* satp is set by the caller; we walk prp's table */

    if (!prp || !(adp = prp->memory))
        return -1;
    pgdir =
        (pagetable_t) ((uintptr_t) adp->cpu.ptroot_paddr + KERNEL_VIRT_BASE);

    iov = *piov;
    parts = *pparts;
    bound = prp->boundary_addr;
    nparts_max = *pnparts;
    iov_advances = 0;

    /* The IOV array itself may live in "prp"'s user space (when xfermsg passes
     * a non-IOVKERNEL iov from a remote process). Carry the user VA in "uiov"
     * and fetch each entry through fetch_iov(), which re-translates per entry —
     * the array can span several user pages that are not physically contiguous,
     * so a one-shot translation of its first page cannot be walked with iov++
     * across a page boundary.
     */
    xlate_iov = !(flags & MAPADDR_FLAGS_IOVKERNEL) &&
                (uintptr_t) iov < KERNEL_VIRT_BASE;
    iov_bound = (flags & MAPADDR_FLAGS_SYSPRP) ? 0 : bound;
    uiov = (uintptr_t) iov;
    if (fetch_iov(pgdir, uiov, xlate_iov, iov_bound, &cache_va, &cache_pa,
                  &cur) < 0)
        return -1;

    /* Skip over the initial offset within the IOV list. */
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
            /* The skip used up its step: hand back the entry it reached, the
             * entries left from it and the offset still to skip.
             */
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

        /* Kernel-direct-map addresses need no translation. */
        if (addr >= KERNEL_VIRT_BASE) {
            size_t chunk = size;

            if (chunk > bcap - (size_t) bytes)
                chunk = bcap - (size_t) bytes;
            SETIOV(&niov[nparts], (void *) addr, chunk);
            if (uva) /* a kernel address: no page to mark, bytes to count */
                SETIOV(&uva[nparts], (void *) addr, chunk);
            nparts++;
            bytes += (int) chunk;
            addr += chunk;
            size -= chunk;
            continue;
        }

        size_t contig = 0;
        pte_t te;
        paddr_t pa = sv39_va_to_pa(pgdir, addr, &contig, &te);
        if (pa == (paddr_t) -1)
            return -1;

        /* A transfer that writes does not write a page a store to it would
         * fault on: a page that is read-only, or waits for its copy, is shared
         * with others that must not see the bytes.
         */
        if ((flags & MAPADDR_FLAGS_WRITE) && !(te & PTE_W))
            return -1;

        size_t chunk = (contig < size) ? contig : size;

        if (chunk > bcap - (size_t) bytes)
            chunk = bcap - (size_t) bytes;

        SETIOV(&niov[nparts], (void *) ((uintptr_t) pa + KERNEL_VIRT_BASE),
               chunk);
        if (uva) /* only a tracked page has a mark to set: the rest only count
                  */
            SETIOV(&uva[nparts],
                   (te & PTE_SW_TRK)
                       ? (void *) addr
                       : (void *) ((uintptr_t) pa + KERNEL_VIRT_BASE),
                   chunk);
        nparts++;
        bytes += (int) chunk;
        addr += chunk;
        size -= chunk;
    }

    *pnparts = nparts;
    *pparts = parts;
    *poff = GETIOVLEN(&cur) - size;
    *piov = *piov + iov_advances;

    /* Nothing mapped but entries left: the step ran out over a run of empty
     * entries, so the caller restarts from the updated position.
     */
    if (bytes == 0 && parts > 0 && size == 0 && nparts == 0)
        return XFER_MAP_YIELD;
    return bytes;
}

/* xfer_stored_locked — mm_xfer_stored, with as_slock held. */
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

        /* The page the copy wrote into, which one entry of the step is one
         * range of: the entry that a remap since has replaced is another
         * page's, and is not marked.
         */
        pa = ((paddr_t) (uintptr_t) GETIOVBASE(&kva[i]) - KERNEL_VIRT_BASE) &
             ~(paddr_t) (PGSIZE - 1);
        first = va & ~(uintptr_t) (PGSIZE - 1);
        for (va = first; va <= last; va += PGSIZE) {
            pte_t e;
            pte_t *pte = sv39_track_slot(pgdir, va, &e);
            const pte_t want = PTE_V | PTE_U | PTE_SW_TRK;

            while (pte && (e & want) == want &&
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

/* mm_xfer_stored — record the stores a cross-address-space transfer made
 * through the direct map into the pages of prp named by uva[0..n): set PTE_D of
 * each tracked entry, which the page fault a store through the mapping would
 * have done. Only the first bytes bytes of the ranges are taken, the ones the
 * copy moved: a page the transfer did not reach is not a stored page, and would
 * be written back over what another writer put in the file. It runs after the
 * copy: a collection that cleared the bit before the copy would otherwise leave
 * the data in a page that looks clean. The entry is changed only while it is
 * still a valid, tracked one (its write permission may have been taken away
 * since, and the bit is the record of the store whatever the permission is).
 *
 * A transfer into pages none of which is tracked (mm_map_xfer left no user
 * address for them) takes no lock and no fence: nearly all of them are. With
 * one, it runs under as_slock, which mm_mdestroy takes before it frees the
 * tables, so the walk never meets a freed one. A tracked page is a page of 4
 * KiB (a superpage is never tracked) and one step names at most XFER_IOV_NUM
 * (32) entries, so the lock is held for a walk and one compare-and-swap for at
 * most 32 pages: each entry is a range of one page.
 *
 * A transfer into a page that is being unmapped (munmap, exit) is a store
 * racing it, with no defined outcome: the mark may find the entry gone. The
 * invalidating msync (MS_INVALIDATE) is the one that can lose a store with no
 * fault to show for it: it drops a page whose bit is clear, and a read() whose
 * copy has landed in that page and whose mark has not yet is such a page. The
 * mark follows the copy at once, but the drop is not ordered with it.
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

/* mm_range_stored — mm_xfer_stored for one range the kernel wrote through the
 * direct map outside a transfer. Caller holds as_slock.
 */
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
