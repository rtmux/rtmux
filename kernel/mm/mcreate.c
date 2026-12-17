/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * vm_ops->mcreate / mdestroy: a process's pgdir (kernel L2 entries copied in)
 * and address_t. The mm_map list, rwlock and rlimits belong to roottask.
 */

#include <core/globals.h>
#include <cpu-pgtable.h>
#include "as.h" /* address_t = struct mm_as */

int mm_mcreate(process_t *prp)
{
    pagetable_t pgdir;
    address_t *adp;

    if (!prp)
        return EINVAL;

    poison_free_selftest();
    pgdir = cpu_pgdir_create();
    if (!pgdir)
        return ENOMEM;

    adp = _scalloc(sizeof(address_t));
    if (!adp) {
        cpu_pgdir_free(pgdir);
        return ENOMEM;
    }

    adp->cpu.pgdir = pgdir;
    adp->cpu.ptroot_paddr = (paddr_t) ((uintptr_t) pgdir - KERNEL_VIRT_BASE);
    adp->cpu.asid = 0;
    adp->cpu.next = NULL;
    adp->cpu.prev = NULL;

    /* prp is already in process_vector, so a page-table walker (ext_vaddrinfo)
     * may look it up now: publish under the as_slock it reads prp->memory
     * under, which also orders the fields above before the pointer.
     */
    kspinlock_lock(&as_slock);
    prp->memory = adp;
    kspinlock_unlock(&as_slock);
    return EOK;
}

/* Tear down mm_mcreate's address space. The free runs unlocked: it takes the
 * physical allocator's lock and broadcasts a TLB flush.
 */
void mm_mdestroy(process_t *prp)
{
    address_t *adp;
    pagetable_t pgdir = NULL;

    if (!prp)
        return;

    /* Unlink under as_slock, which ksys_manipulate and ext_vaddrinfo hold
     * across their walks: a running one finishes first, a later one finds no
     * tables (ESRCH). Only one caller claims adp, and a reader through prp
     * (inject_pte) sees both or neither. Roottask must not hand the kernel this
     * adp once process_shutdown has returned.
     */
    kspinlock_lock(&as_slock);
    if ((adp = prp->memory)) {
        pgdir = (pagetable_t) adp->cpu.pgdir;
        prp->memory = NULL;
#ifdef CONFIG_DEBUG_POISON_FREE
        memset(adp, POISON_FREE_BYTE, sizeof(*adp));
#endif
        adp->cpu.pgdir = NULL;
    }
    kspinlock_unlock(&as_slock);
    if (!adp)
        return;
    if (pgdir)
        cpu_pgdir_free(pgdir);
    _sfree(adp, sizeof(*adp));
}
