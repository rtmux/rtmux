/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * cpu-pgtable.h — AArch64 page table management interface
 *
 * License: Apache 2.0
 */

#ifndef _AARCH64_CPU_PGTABLE_H
#define _AARCH64_CPU_PGTABLE_H

#include <paging.h>
#include <aarch64-board.h>

/* Allocate a fresh root page table (zeroed 4KB page) */
pagetable_t cpu_pgdir_create(void);

/* Map VA → PA with given PTE flags in the page table */
int cpu_map_pages(pagetable_t pgdir,
                  uintptr_t va,
                  paddr_t pa,
                  size_t size,
                  uint64_t pte_flags);

void cpu_pgtable_page_release(void *va, unsigned kind);

/* RAM is normal memory; peripheral mappings use the Device attribute. */
static inline int cpu_pte_attr(paddr_t pa, paddr_t len, uint64_t *attr)
{
    paddr_t offset = pa - ARM64_RAM_BASE;
    if (len && offset < ARM64_RAM_SIZE && len <= ARM64_RAM_SIZE - offset) {
        *attr = 1UL << 2;
        return 0;
    }
    if (len && pa >= ARM64_IO_BASE && pa < ARM64_IO_END &&
        len <= ARM64_IO_END - pa) {
        *attr = 0;
        return 0;
    }
    return -1;
}

/* Free a page table tree (walk and free all levels) */
void cpu_pgdir_free(pagetable_t pgdir);

/* Look up a VA in a page table, return PA (or 0 if unmapped) */
paddr_t cpu_va2pa(pagetable_t pgdir, uintptr_t va);

#endif /* _AARCH64_CPU_PGTABLE_H */
