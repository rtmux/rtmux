/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/* Direct-map VA window that a kernel stack must lie in. Usable from C and
 * assembly, so no integer suffixes.
 *
 *   low  = KERNEL_VIRT_BASE + CONFIG_RAM_PA_START
 *   high = KERNEL_VIRT_BASE + CONFIG_RAM_PA_END
 *
 * The defaults (0x80000000, 0x100000000) give the historical
 * 0xffffffc080000000..0xffffffc100000000.
 */
#ifndef _RISCV_KERN_VA_RANGE_H
#define _RISCV_KERN_VA_RANGE_H

#include <generated/autoconf.h>
#include "cpu-paging.h" /* KERNEL_VIRT_BASE_RAW */

/* Kconfig limits each value on its own; these need the three together. An
 * empty window would fail every kernel stack, and a kernel outside it would
 * run on a stack the checks reject.
 */
#if CONFIG_RAM_PA_START >= CONFIG_RAM_PA_END
#error "CONFIG_RAM_PA_START must be below CONFIG_RAM_PA_END"
#endif
#if CONFIG_KERNEL_LOAD_PA < CONFIG_RAM_PA_START || \
    CONFIG_KERNEL_LOAD_PA >= CONFIG_RAM_PA_END
#error "CONFIG_KERNEL_LOAD_PA must lie in [CONFIG_RAM_PA_START, CONFIG_RAM_PA_END)"
#endif

#define KERN_SP_LO_RAW (KERNEL_VIRT_BASE_RAW + CONFIG_RAM_PA_START)
#define KERN_SP_HI_RAW (KERNEL_VIRT_BASE_RAW + CONFIG_RAM_PA_END)

#endif
