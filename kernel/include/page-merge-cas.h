/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef _PAGE_MERGE_CAS_H
#define _PAGE_MERGE_CAS_H

/* page-merge.h with the kernel's compare-and-swap, for the merges of
 * KPAGE_MERGE (kernel/ext/as-memcpy.c) and KPAGE_REFRESH
 * (kernel/mm/page-refresh.c).
 */

#include <cpu-inline.h>
#include <stdint.h>

#ifdef __riscv
/* page-merge.h's compare-and-swap: one LR/SC pair, never retried here (GCC's
 * weak __atomic_compare_exchange_n still loops on a failed SC). Interrupts are
 * off around the pair: neither a same-hart store nor an sret has to break an LR
 * reservation. A caller that has them off already (KPAGE_REFRESH, under
 * as_slock) keeps them off.
 */
static inline int page_merge_cas(uint64_t *word, uint64_t *cur, uint64_t want)
{
    unsigned long sie = interrupt_save();
    unsigned long failed = 1;
    uint64_t seen;

    __asm__ volatile(
        "   lr.d %0, (%2)\n"
        "   bne %0, %3, 1f\n"
        "   sc.d %1, %4, (%2)\n"
        "1:"
        : "=&r"(seen), "+&r"(failed)
        : "r"(word), "r"(*cur), "r"(want)
        : "memory");
    interrupt_restore(sie);
    *cur = seen;
    return !failed;
}
#define PAGE_MERGE_CAS page_merge_cas
#endif
#include <page-merge.h>

#endif /* _PAGE_MERGE_CAS_H */
