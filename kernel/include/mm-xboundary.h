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

/* Physical address of a current-process user VA by walking satp: 0 (*pa set),
 * or -1 if unmapped. Keys process-shared syncs (docs/pshared-sync-design.md).
 */
int cpu_uvaddr_to_paddr(uintptr_t vaddr, paddr_t *pa);

struct pa_quantum;
struct block_head;
struct pa_restrict;
struct cpu_mm_as;

extern struct pa_restrict **kext_restrict_proc_pp;
extern struct cpu_mm_as **kext_pgtbl_list_pp;

void kext_register_mm_helpers(struct pa_restrict **restrict_proc_pp,
                              struct cpu_mm_as **pgtbl_list_pp);

#endif
