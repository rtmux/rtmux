/*
 * cpu-elf.h — CPU-dependent ELF validation, implemented in arch/<cpu>/.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef _KERNEL_CPU_ELF_H
#define _KERNEL_CPU_ELF_H

#include <sys/elf.h>

/* Return non-zero if e_machine matches this CPU. */
int cpu_elf_machine_valid(uint16_t machine);

#endif /* _KERNEL_CPU_ELF_H */
