/*
 * cpu-elf-reloc.c — RISC-V ELF machine check for the initramfs loader.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <sys/elf.h>
#include <cpu-elf.h>

int cpu_elf_machine_valid(uint16_t machine)
{
    return machine == EM_RISCV;
}
