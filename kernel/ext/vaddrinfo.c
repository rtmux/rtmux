/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <core/globals.h>
#include "as.h"

extern unsigned cpu_as_vaddrinfo(process_t *prp,
                                 uintptr_t vaddr,
                                 paddr_t *paddrp,
                                 size_t *lenp);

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

extern unsigned mm_vaddrinfo(pid_t pid,
                             process_t *prp,
                             uintptr_t vaddr,
                             paddr_t *paddrp,
                             size_t *lenp,
                             unsigned flags);

/* Resolve a virtual address to its physical mapping; the PROT_* bits are the
 * kcall status. A user address is walked by mm_vaddrinfo (PROT_NONE for an
 * unmapped, supervisor-only or non-canonical page); cpu_as_vaddrinfo answers
 * the system addresses roottask asks about with no process.
 */
void ext_vaddrinfo(void *data)
{
    struct args_vaddrinfo *args = data;
    unsigned prot;

    kext_assert_kcall();
    args->paddr = 0;
    args->len = 0;
    if (args->prp && args->vaddr < KERNEL_VIRT_BASE) {
        /* Every unmap (ksys_manipulate) and mm_mdestroy's unlink hold as_slock,
         * so no page-table page is freed under the walk.
         */
        kspinlock_lock(&as_slock);
        if (args->prp->memory)
            prot = mm_vaddrinfo(0, args->prp, args->vaddr, &args->paddr,
                                &args->len, 0);
        else
            prot = PROT_NONE; /* torn down: nothing maps it */
        kspinlock_unlock(&as_slock);
    } else {
        prot =
            cpu_as_vaddrinfo(args->prp, args->vaddr, &args->paddr, &args->len);
    }
    kext_status(NULL, (int) prot);
}
