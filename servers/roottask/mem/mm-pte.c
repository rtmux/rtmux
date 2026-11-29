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


/* Drive a PTE manipulation through the kernel.
 *
 * Validates page alignment, primes the manipulation state, and issues the
 * __KSYS_PRIV_MANIPULATE syscall (retrying on EINTR). Parameters:
 *   manip : the manipulation descriptor (op, range, protection, ...)
 * Return value: EOK on success, else an error code
 */
static int pte_manipulate(struct pte_manip *manip)
{
    int r;

    if (ADDR_OFFSET(manip->data.start) != 0)
        crash();
    if (ADDR_OFFSET(manip->data.end + 1) != 0)
        crash();
    if ((manip->data.op & PTE_OP_MAP) && (ADDR_OFFSET(manip->data.paddr) != 0))
        crash();

    manip->state = MSTATE_SPLIT_START;
    manip->mapped = manip->data.first = manip->data.start;
    manip->data.split_end = manip->data.end;
    manip->data.tlb_flush_pending = 0;

    /* Always go into the kernel: U-mode roottask can't manipulate PTEs
     * directly, so there is no in-kernel direct-call path.
     */
    manip->data.op |= PTE_OP_PREEMPT;
    do {
        r = (int) syscall_priv(__KSYS_PRIV_MANIPULATE, manip);
    } while (r == EINTR);

    return r;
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


/* Mark a virtual address range past the end of the object it maps.
 *
 * The pages get an invalid PTE with the PTE_SW_BUS mark, so an access faults
 * with SIGBUS instead of SIGSEGV (POSIX mmap, for whole pages following the end
 * of an object), until a growth of the object maps them or an unmap clears the
 * mark. Parameters:
 *   adp   : address space
 *   start : range start VA (page aligned)
 *   end   : range end VA (inclusive)
 * Return value: EOK on success, else an error code
 */
int pte_bad(address_t *adp, uintptr_t start, uintptr_t end)
{
    struct pte_manip manip;

    manip.data.adp = adp;
    manip.data.start = start;
    manip.data.end = end;
    manip.data.op = PTE_OP_BAD;
    manip.data.prot = 0;
    manip.data.shmem_flags = 0;
    manip.data.paddr = 0;
    return pte_manipulate(&manip);
}
