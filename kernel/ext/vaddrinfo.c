/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * ext_vaddrinfo — virtual-address info PRIV callback. A user address is walked
 * by mm_vaddrinfo (kernel/mm/vaddrinfo.c); cpu_as_vaddrinfo
 * (arch/riscv/cpu-pte.c) answers the rest.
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

/* Resolve a virtual address to its physical mapping (PRIV callback).
 *
 * A user address of a process with an address space is answered from that
 * process's page table by mm_vaddrinfo: PROT_NONE for an unmapped page (a stack
 * guard), a supervisor-only page or a non-canonical address. cpu_as_vaddrinfo
 * only biases the address; it stays for the system addresses roottask asks
 * about with no process. Parameters:
 *   data : pointer to a struct args_vaddrinfo (in: prp, vaddr;
 *          out: paddr, len); the PROT_* bits are the kernel-call status
 */
void ext_vaddrinfo(void *data)
{
    struct args_vaddrinfo *args = data;
    unsigned prot;

    kext_lock();
    args->paddr = 0;
    args->len = 0;
    if (args->prp && args->vaddr < KERNEL_VIRT_BASE) {
        /* as_slock is held by ksys_manipulate for every unmap and by
         * mm_mdestroy while it unlinks the address space, so neither can free a
         * page-table page under the walk. prp->memory is read under it for the
         * same reason.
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
