/* SPDX-License-Identifier: Apache-2.0 */
#include <cpu-elf.h>

int cpu_elf_machine_valid(uint16_t machine)
{
    return machine == EM_AARCH64;
}
