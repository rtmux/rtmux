/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * Helper pointers roottask registers at startup for kernel kext_* bodies.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef _RTMUX_KERNEL_KEXT_MM_XBOUNDARY_H
#define _RTMUX_KERNEL_KEXT_MM_XBOUNDARY_H

#include <stdint.h>
#include <stddef.h>
#include <sys/types.h>
#include "objects.h"

struct address_t; /* as.h, not forced on includers */

typedef int (*kext_pte_map_fn_t)(struct address_t *adp,
                                 uintptr_t start,
                                 uintptr_t end,
                                 int flags,
                                 path_object_t *obp,
                                 paddr_t paddr,
                                 unsigned extra);

/* Physical address of a current-process user VA by walking satp: 0 (*pa set),
 * or -1 if unmapped. Keys process-shared syncs (docs/pshared-sync-design.md).
 */
int cpu_uvaddr_to_paddr(uintptr_t vaddr, paddr_t *pa);

struct pa_quantum;
struct block_head;
struct pa_restrict;
struct cpu_mm_as;

extern uintptr_t *kext_va_rover_p;
extern kext_pte_map_fn_t kext_pte_map;
extern struct pa_restrict **kext_restrict_proc_pp;
extern struct cpu_mm_as **kext_pgtbl_list_pp;

void kext_register_mm_helpers(uintptr_t *va_rover_p,
                              kext_pte_map_fn_t ptem,
                              struct pa_restrict **restrict_proc_pp,
                              struct cpu_mm_as **pgtbl_list_pp);

#endif
