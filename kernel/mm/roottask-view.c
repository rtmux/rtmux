/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Map roottask's image (RTMUX_ROOTTASK_UADDR_BASE, Sv39 L2[3]) into a child's
 * pgdir, so the loader thread running in the child's as can execute roottask's
 * loader and reach its globals while filling the child's PT_LOAD buffers. The
 * view is removed in kext_process_startup before the child runs user code.
 *
 * The child shares roottask's L1 page (one L2 PTE), so a child mapping in that
 * range would clobber roottask: the loader refuses such PT_LOADs
 * (servers/roottask/sys/loader-elf.c). cpu_pgdir_free skips this slot while it
 * holds roottask's entry, so a failed-load child never frees the shared L1.
 */

#include <core/globals.h>
#include "as.h"         /* address_t = struct mm_as */
#include <cpu-paging.h> /* RTMUX_ROOTTASK_UADDR_BASE, PX(), pte_t */

#define ROOTTASK_L2_SLOT PX(2, RTMUX_ROOTTASK_UADDR_BASE)

/* Return value: EOK, EINVAL, ENOMEM (roottask not up) or EBUSY (slot already
 * populated: one loader thread per child at a time).
 */
int mm_roottask_view_install(process_t *target_prp)
{
    process_t *root_prp;
    pagetable_t root_pgdir, child_pgdir;

    if (!target_prp || !target_prp->memory)
        return EINVAL;

    root_prp = roottask_prp;
    if (!root_prp || !root_prp->memory)
        return ENOMEM;

    root_pgdir = (pagetable_t) root_prp->memory->cpu.pgdir;
    child_pgdir = (pagetable_t) target_prp->memory->cpu.pgdir;
    if (!root_pgdir || !child_pgdir)
        return EINVAL;

    if (child_pgdir[ROOTTASK_L2_SLOT] != 0)
        return EBUSY;

    child_pgdir[ROOTTASK_L2_SLOT] = root_pgdir[ROOTTASK_L2_SLOT];

    /* No sfence.vma: no child thread has run with this slot yet. */
    return EOK;
}

/* Idempotent; called from kext_process_startup before the satp switch. */
void mm_roottask_view_remove(process_t *target_prp)
{
    pagetable_t child_pgdir;

    if (!target_prp || !target_prp->memory)
        return;

    child_pgdir = (pagetable_t) target_prp->memory->cpu.pgdir;
    if (!child_pgdir || child_pgdir[ROOTTASK_L2_SLOT] == 0)
        return;
    child_pgdir[ROOTTASK_L2_SLOT] = 0;

    /* Cheap insurance: only the loader thread uses this as, and it is about to
     * switch away, but no stale roottask entry may survive.
     */
    __asm__ volatile("sfence.vma" ::: "memory");
}
