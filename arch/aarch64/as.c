/* SPDX-License-Identifier: Apache-2.0 */
#include <core/globals.h>
#include "as.h"
void as_switch(process_t *prp, process_t **current)
{
    address_t *adp = prp->memory;
    if (!adp)
        return;
    unsigned long flags = cpu_irq_save();
    __atomic_store_n(&get_pcpu()->pc_as_next, prp, __ATOMIC_RELAXED);
    __atomic_store_n(&get_pcpu()->pc_as_adp_next, adp, __ATOMIC_RELAXED);
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    __asm__ volatile(
        "dsb ish; msr ttbr0_el1,%0; isb" ::"r"(adp->cpu.ptroot_paddr)
        : "memory");
    cpu_tlb_flush();
    *current = prp;
    __atomic_store_n(&get_pcpu()->pc_as_adp, adp, __ATOMIC_RELAXED);
    cpu_irq_restore(flags);
}
