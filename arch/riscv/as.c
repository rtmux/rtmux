/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * as_switch — in kernel text so kernel_exit and the SWITCH_AS paths can fetch
 * it in S-mode while roottask text is PTE_U=1.
 */

#include <core/globals.h>
#include "as.h"
#include <cpu-inline.h>

/* Load actprp's page table (none: no-op) and set *pactprp once in effect. */
void as_switch(process_t *actprp, process_t **pactprp)
{
    address_t *adp;

    if ((adp = actprp->memory)) {
        uint64_t satp = (uint64_t) SATP_SV39 |
                        ((uint64_t) adp->cpu.asid << 44) |
                        (adp->cpu.ptroot_paddr >> PGSHIFT);

        interrupt_disable();

        /* Announce the switch before making it; pairs with the fence in
         * tlb_flush_harts (arch/riscv/cpu-pte.c) after its PTE stores.
         */
        __atomic_store_n(&get_pcpu()->pc_as_next, actprp, __ATOMIC_RELAXED);
        __atomic_store_n(&get_pcpu()->pc_as_adp_next, adp, __ATOMIC_RELAXED);
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
        w_satp(satp);
        sfence_vma();
        *pactprp = actprp;
        __atomic_store_n(&get_pcpu()->pc_as_adp, adp, __ATOMIC_RELAXED);

        /* The message-passing and kernel_exit callers rely on the enable; trace
         * emitters switch address space from inside the trap dispatch.
         */
        interrupt_enable_unnested();
    }
}
