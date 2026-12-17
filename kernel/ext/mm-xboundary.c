/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Roottask-side memory helpers that kernel bodies call: the kernel link cannot
 * see them, so roottask registers pointers to them during early init.
 */

#include <core/globals.h>
#include "mm-xboundary.h"

uintptr_t *kext_va_rover_p;
kext_pte_map_fn_t kext_pte_map;

struct pa_restrict **kext_restrict_proc_pp;
struct cpu_mm_as **kext_pgtbl_list_pp;

void kext_register_mm_helpers(uintptr_t *va_rover_p,
                              kext_pte_map_fn_t ptem,
                              struct pa_restrict **restrict_proc_pp,
                              struct cpu_mm_as **pgtbl_list_pp)
{
    kext_va_rover_p = va_rover_p;
    kext_pte_map = ptem;
    kext_restrict_proc_pp = restrict_proc_pp;
    kext_pgtbl_list_pp = pgtbl_list_pp;
}

/* Must mirror the copy in servers/roottask/sys/misc.c. */
struct kcall_args_register_mm {
    uintptr_t *va_rover_p;
    kext_pte_map_fn_t pte_map;
    struct pa_restrict **restrict_proc_pp;
    struct cpu_mm_as **pgtbl_list_pp;
};

void kext_register_mm_helpers_kex(void *data)
{
    struct kcall_args_register_mm *kap = data;
    kext_register_mm_helpers(kap->va_rover_p, kap->pte_map,
                             kap->restrict_proc_pp, kap->pgtbl_list_pp);
    kext_status(NULL, 0);
}
