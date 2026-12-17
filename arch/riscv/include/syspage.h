/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef _RISCV_SYSPAGE_H
#define _RISCV_SYSPAGE_H

#define SYSPAGE_KERNEL_ENTRY /* the kcall has its own trampoline page */
#define ARCH_SYSPAGE_ENTRY struct riscv_syspage_entry riscv

struct riscv_cpu_entry {
    uint64_t (*clock_cycles)(void);
};

struct riscv_syspage_entry {
    uint64_t startup_base;
    unsigned startup_size;
    syspage_entry_info cpu;
};

#endif
