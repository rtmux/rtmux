/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * vm_ops->vaddrinfo: VA to PA through the process's Sv39 table, with prot
 * derived from the live PTE bits (conservative but correct).
 */

#include <core/globals.h>
#include "as.h"
#include <pte-walk.h> /* PTE_*, cpu_pte_lookup, pte_walk_leaf_paddr */
#include <sys/mman.h>

/* *lenp receives the bytes from vaddr to the end of its leaf.
 * Return value: PROT_* bits, or PROT_NONE if no user leaf maps vaddr.
 */
unsigned mm_vaddrinfo(pid_t pid,
                      process_t *prp,
                      uintptr_t vaddr,
                      paddr_t *paddrp,
                      size_t *lenp,
                      unsigned flags)
{
    unsigned prot = PROT_NONE;

    (void) pid;
    (void) flags;

    /* Kernel direct map: PA = VA - KERNEL_VIRT_BASE. */
    if ((uintptr_t) vaddr >= KERNEL_VIRT_BASE) {
        if (paddrp)
            *paddrp = (paddr_t) ((uintptr_t) vaddr - KERNEL_VIRT_BASE);
        if (lenp)
            *lenp = ~(size_t) 0;
        return PROT_READ | PROT_WRITE | PROT_EXEC;
    }

    /* Between the top of the Sv39 user half and KERNEL_VIRT_BASE an address is
     * non-canonical: the walk indexes only the low VPN bits and would answer
     * for the user page it aliases.
     */
    if ((uintptr_t) vaddr >= (uintptr_t) MAXVA || !prp || !prp->memory)
        return PROT_NONE;

    pagetable_t pgdir = (pagetable_t) prp->memory->cpu.pgdir;

    /* Use the entry as the walk checked it, so prot and paddr describe one leaf
     * even if a concurrent unmap or remap changes it afterwards.
     */
    int level;
    pte_t pv;
    if (!cpu_pte_lookup(pgdir, vaddr, &level, &pv))
        return PROT_NONE;

    /* Every caller asks about user memory: report a supervisor-only leaf
     * unmapped so its frame is never named (a backstop; none exists today).
     */
    pte_t perm = cpu_pte_prot(pv);
    if (!(perm & PTE_U))
        return PROT_NONE;

    if (perm & PTE_R)
        prot |= PROT_READ;
    if (perm & PTE_W)
        prot |= PROT_WRITE;
    if (perm & PTE_X)
        prot |= PROT_EXEC;

    paddr_t paddr = (paddr_t) pte_walk_leaf_paddr(pv, level, vaddr, lenp);
    if (paddrp)
        *paddrp = paddr;

    return prot;
}
