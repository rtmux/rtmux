/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "as.h"

/* struct pte_manip + the SPLIT/MANIPULATE/MERGE state machine (do_manipulation)
 * live in kernel/ext/manipulate.c; only the small pte_manipulate orchestrator +
 * pte_map remain roottask-side. The kcall_args blob passed through
 * __KSYS_PRIV_MANIPULATE is a "struct pte_manip" whose layout matches the
 * kernel-side definition.
 */
#define MSTATE_SPLIT_START 0

struct pte_manip {
    struct mm_pte_manipulate data;
    unsigned state;
    uintptr_t mapped;
};


/* The most a single kernel call manipulates: one 2 MiB region, so the time
 * spent with interrupts off under the kernel's as_slock, and the tables it
 * reserves for the walk before taking it, stay bounded.
 */
#define PTE_CHUNK ((uintptr_t) 2 * 1024 * 1024)

/* Drive a PTE manipulation through the kernel.
 *
 * Checks page alignment (EINVAL, except for an unmap) and issues
 * __KSYS_PRIV_MANIPULATE once per 2 MiB region of the range (PTE_OP_PREEMPT),
 * returning to roottask between them, so interrupts and preemption are taken
 * between regions (retrying a region on EINTR). An UNMAP goes on past a region
 * it cannot finish and returns that error at the end. On return manip->mapped
 * is how far the calls got before the first failure, and tlb_flush_pending
 * carries TLB_FLUSH_LOAD_DEFERRED if any region deferred its flush; the rest of
 * manip->data describes the last region. Parameters:
 *   manip : the manipulation descriptor (op, range, protection, ...)
 * Return value: EOK on success, else an error code
 */
static int pte_manipulate(struct pte_manip *manip)
{
    uintptr_t first = manip->data.start;
    uintptr_t last = manip->data.end;
    bool map = (manip->data.op & PTE_OP_MAP) != 0;
    paddr_t paddr = map ? manip->data.paddr : 0; /* only a MAP has one */
    unsigned deferred = 0;
    int r = EOK, first_err = EOK;

    manip->mapped = first;
    if (ADDR_OFFSET(first) != 0 || ADDR_OFFSET(last + 1) != 0 ||
        (map && ADDR_OFFSET(paddr) != 0)) {
        /* An unmap's caller drops its record of the range whatever it is told,
         * which would leave the pages mapped behind it.
         */
        if (manip->data.op & PTE_OP_UNMAP)
            crash();
        manip->data.tlb_flush_pending = 0;
        return EINVAL;
    }

    /* Always go into the kernel: U-mode roottask can't manipulate PTEs
     * directly, so there is no in-kernel direct-call path.
     */
    manip->data.op |= PTE_OP_PREEMPT;
    for (uintptr_t va = first; va <= last && va >= first;) {
        uintptr_t end = va | (PTE_CHUNK - 1);

        if (end > last)
            end = last;
        manip->state = MSTATE_SPLIT_START;
        manip->data.first = manip->data.start = va;
        manip->data.end = manip->data.split_end = end;
        if (map)
            manip->data.paddr = paddr + (va - first);
        manip->data.tlb_flush_pending = 0;
        do {
            r = (int) syscall_priv(__KSYS_PRIV_MANIPULATE, manip);
        } while (r == EINTR);
        deferred |= manip->data.tlb_flush_pending & TLB_FLUSH_LOAD_DEFERRED;

        /* An UNMAP that cannot split a mark keeps it and goes on: the other
         * regions still lose their entries, as the caller's map records will
         * say they did.
         */
        if (r != EOK && !(manip->data.op & PTE_OP_UNMAP))
            break;
        if (r != EOK && first_err == EOK)
            first_err = r;
        if (first_err == EOK)
            manip->mapped = end + 1;
        va = end + 1;
    }
    manip->data.tlb_flush_pending = deferred;
    return first_err != EOK ? first_err : r;
}


static unsigned long rolled_back_pages;

unsigned long pte_rollback_pages(void)
{
    return __atomic_load_n(&rolled_back_pages, __ATOMIC_RELAXED);
}

/* Map a virtual address range to physical memory, reporting a load's deferral.
 *
 * On failure, unmaps whatever portion was already mapped. Parameters:
 *   deferred : if not NULL, set to TLB_FLUSH_LOAD_DEFERRED when the address
 *              space is being loaded and the kernel left the map's other
 *              harts' TLB flush, and for an executable range its fence.i
 *              broadcast, to the process start; else to 0
 *   adp      : address space
 *   start    : range start VA
 *   end      : range end VA (inclusive)
 *   flags    : protection flags
 *   obp      : backing object (may be NULL)
 *   paddr    : physical address to map
 *   extra    : extra PTE-op bits
 * Return value: EOK on success, else an error code
 */
int pte_map_deferred(unsigned *deferred,
                     address_t *adp,
                     uintptr_t start,
                     uintptr_t end,
                     int flags,
                     path_object_t *obp,
                     paddr_t paddr,
                     unsigned extra)
{
    struct pte_manip manip;
    int r;

    manip.data.adp = adp;
    manip.data.start = start;
    manip.data.end = end;
    manip.data.prot = (unsigned) flags;
    manip.data.paddr = paddr;
    manip.data.op = PTE_OP_MAP | extra;
    if (obp && ((obp->hdr.type == OBJECT_MEM_SHARED) ||
                (obp->hdr.type == OBJECT_MEM_TYPED))) {
        /* Keep the special-object flag synchronized for VM callers that pass a
         * populated shmem.special field.
         */
        if (obp->shmem.special != 0)
            obp->mem.mm.flags |= SHMCTL_HAS_SPECIAL;
        manip.data.shmem_flags = obp->mem.mm.flags;
        manip.data.special = obp->shmem.special;
    } else {
        manip.data.shmem_flags = 0;
    }
    r = pte_manipulate(&manip);
    if (deferred)
        *deferred = r == EOK
                        ? manip.data.tlb_flush_pending & TLB_FLUSH_LOAD_DEFERRED
                        : 0;
    if ((r != EOK) && (manip.mapped > start)) {
        /* pte_manipulate failed => need to unmap whatever's been mapped so far.
         */
        uintptr_t mapped = manip.mapped;
        manip.data.end = mapped - 1;
        manip.data.start = start;
        manip.data.op = PTE_OP_UNMAP;
        if (pte_manipulate(&manip) == EOK)
            __atomic_fetch_add(&rolled_back_pages,
                               (mapped - start) / __PAGESIZE, __ATOMIC_RELAXED);
    }
    return r;
}


/* Map a virtual address range to physical memory: pte_map_deferred without the
 * report. The kernel calls back into this one (kext_register_mm_helpers).
 */
int pte_map(address_t *adp,
            uintptr_t start,
            uintptr_t end,
            int flags,
            path_object_t *obp,
            paddr_t paddr,
            unsigned extra)
{
    return pte_map_deferred(NULL, adp, start, end, flags, obp, paddr, extra);
}


/* RUSH3: We're startlingly close to not needing pte_prot() anymore - just
 * RUSH3: two uses: dup.c & msync.c. Think about getting rid of it.
 */
/* Change the protection of a virtual address range.
 *
 * Parameters:
 *   deferred : if not NULL, set to TLB_FLUSH_LOAD_DEFERRED when the address
 *              space is being loaded and the kernel left the change's other
 *              harts' TLB flush, and for an executable range its fence.i
 *              broadcast, to the process start; else to 0
 *   adp      : address space
 *   start    : range start VA
 *   end      : range end VA (inclusive)
 *   flags    : new protection flags
 *   obp      : backing object
 * Return value: EOK on success, else an error code
 */
int pte_prot(unsigned *deferred,
             address_t *adp,
             uintptr_t start,
             uintptr_t end,
             unsigned flags,
             path_object_t *obp)
{
    struct pte_manip manip;
    int r;

    manip.data.adp = adp;
    manip.data.start = start;
    manip.data.end = end;
    manip.data.prot = flags;
    manip.data.op = PTE_OP_PROT;
    switch (obp->hdr.type) {
    case OBJECT_MEM_SHARED:
    case OBJECT_MEM_TYPED:
        manip.data.shmem_flags = obp->mem.mm.flags;
        manip.data.special = obp->shmem.special;
        break;
    default:
        manip.data.shmem_flags = 0;
        break;
    }
    r = pte_manipulate(&manip);
    if (deferred)
        *deferred = r == EOK
                        ? manip.data.tlb_flush_pending & TLB_FLUSH_LOAD_DEFERRED
                        : 0;
    return r;
}


/* Unmap a virtual address range.
 *
 * Parameters:
 *   adp   : address space
 *   start : range start VA
 *   end   : range end VA (inclusive)
 *   obp   : backing object (may be NULL)
 * Return value: EOK on success, else an error code
 */
int pte_unmap(address_t *adp,
              uintptr_t start,
              uintptr_t end,
              path_object_t *obp)
{
    struct pte_manip manip;

    manip.data.adp = adp;
    manip.data.start = start;
    manip.data.end = end;
    manip.data.op = PTE_OP_UNMAP;
    if (obp && ((obp->hdr.type == OBJECT_MEM_SHARED) ||
                (obp->hdr.type == OBJECT_MEM_TYPED))) {
        /* Keep the special-object flag synchronized for VM callers that pass a
         * populated shmem.special field.
         */
        if (obp->shmem.special != 0)
            obp->mem.mm.flags |= SHMCTL_HAS_SPECIAL;
        manip.data.shmem_flags = obp->mem.mm.flags;
        manip.data.special = obp->shmem.special;
    } else {
        manip.data.shmem_flags = 0;
    }
    return pte_manipulate(&manip);
}


/* Pre-allocate page-table entries for a virtual address range.
 *
 * Parameters:
 *   adp   : address space
 *   start : range start VA
 *   end   : range end VA (inclusive)
 * Return value: EOK on success, else an error code
 */
int pte_prealloc(address_t *adp, uintptr_t start, uintptr_t end)
{
    struct pte_manip manip;

    manip.data.adp = adp;
    manip.data.start = start;
    manip.data.end = end;
    manip.data.op = PTE_OP_PREALLOC;
    manip.data.shmem_flags = 0;
    return pte_manipulate(&manip);
}


/* Take the page tables an unmap of [start, end] would need, before it: a
 * level-one past-end mark that covers a 2 MiB region only part of which the
 * unmap clears is split into a table of marks (PTE_OP_SPLITMARK). Only the
 * regions holding start and end can be covered in part. With no table to be had
 * this fails with ENOMEM and nothing is changed, so the unmap that would have
 * dropped the mark is not made. Parameters:
 *   adp   : address space
 *   start : range start VA (page aligned)
 *   end   : range end VA (inclusive)
 * Return value: EOK on success, else an error code
 */
static int pte_split_region(address_t *adp, uintptr_t start, uintptr_t end)
{
    struct pte_manip manip = {0};

    manip.data.adp = adp;
    manip.data.start = start;
    manip.data.end = end;
    manip.data.op = PTE_OP_SPLITMARK;
    return pte_manipulate(&manip);
}

int pte_split_marks(address_t *adp, uintptr_t start, uintptr_t end)
{
    uintptr_t head_end = start | (PTE_CHUNK - 1);
    uintptr_t tail = end & ~(PTE_CHUNK - 1);
    int r = EOK;

    if (head_end > end)
        head_end = end;
    /* A region the range covers whole holds no mark it covers in part. */
    if ((start & (PTE_CHUNK - 1)) || ((head_end + 1) & (PTE_CHUNK - 1)))
        r = pte_split_region(adp, start, head_end);
    if (r == EOK && tail > start && ((end + 1) & (PTE_CHUNK - 1)))
        r = pte_split_region(adp, tail, end);
    return r;
}


/* Mark a virtual address range past the end of the object it maps.
 *
 * The pages get an invalid PTE with the PTE_SW_BUS mark, so an access faults
 * with SIGBUS instead of SIGSEGV (POSIX mmap, for whole pages following the end
 * of an object), until a growth of the object maps them or an unmap clears the
 * mark. On failure the 2 MiB regions done before the one that failed are
 * unmapped again, marks there before the call included: the range is left
 * unmapped, as every caller leaves it on failure, so one that does not record
 * the marks keeps none in it. Parameters:
 *   adp   : address space
 *   start : range start VA (page aligned)
 *   end   : range end VA (inclusive)
 * Return value: EOK on success, else an error code
 */
int pte_bad(address_t *adp, uintptr_t start, uintptr_t end)
{
    struct pte_manip manip;
    int r;

    manip.data.adp = adp;
    manip.data.start = start;
    manip.data.end = end;
    manip.data.op = PTE_OP_BAD;
    manip.data.prot = 0;
    manip.data.shmem_flags = 0;
    manip.data.paddr = 0;
    r = pte_manipulate(&manip);
    if (r != EOK && manip.mapped > start) {
        uintptr_t whole = (start + PTE_CHUNK - 1) & ~(PTE_CHUNK - 1);

        /* The whole regions done need no table to unmap. The first, if done in
         * part, holds a table of marks unless a whole-region mark was there
         * already, which the BAD left alone and whose split may fail: it goes
         * last, and when it cannot be split it stays as it was.
         */
        if (manip.mapped > whole)
            (void) pte_unmap(adp, whole, manip.mapped - 1, NULL);
        if (whole > start)
            (void) pte_unmap(adp, start,
                             (whole < manip.mapped ? whole : manip.mapped) - 1,
                             NULL);
    }
    return r;
}
