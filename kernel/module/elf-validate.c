/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * ELF64 trust-boundary validation for initramfs modules: header sanity and the
 * .rtmux identity lookup on an untrusted buffer. No paging, allocation or
 * per-CPU state, so it builds host-side under tests/host/fuzz/fuzz-elf.c.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <sys/elf.h>
#include <sys/rtmux-ident.h>
#include <cpu-elf.h>
#include <elf-range.h>
#include <module/initramfs-elf.h>

/* True if base holds a little-endian ELF64 image for a supported machine. */
bool initramfs_elf_check(const void *base, size_t size)
{
    const Elf64_Ehdr *ehdr = (const Elf64_Ehdr *) base;

    return size >= sizeof(Elf64_Ehdr) && ehdr->e_ident[EI_MAG0] == ELFMAG0 &&
           ehdr->e_ident[EI_MAG1] == ELFMAG1 &&
           ehdr->e_ident[EI_MAG2] == ELFMAG2 &&
           ehdr->e_ident[EI_MAG3] == ELFMAG3 &&
           ehdr->e_ident[EI_CLASS] == ELFCLASS64 &&
           ehdr->e_ident[EI_DATA] == ELFDATA2LSB &&
           cpu_elf_machine_valid(ehdr->e_machine);
}

/* The .rtmux identity section, or NULL. Every offset is attacker-controlled, so
 * each range test uses elf_file_range_overflows: a raw off + len compare can
 * wrap.
 */
const struct rtmux_ident *initramfs_elf_find_rtmux(const void *base,
                                                   size_t size)
{
    const Elf64_Ehdr *ehdr = (const Elf64_Ehdr *) base;
    const Elf64_Shdr *shdr;
    const char *shstrtab;
    int i;

    if (!initramfs_elf_check(base, size))
        return NULL;

    if (ehdr->e_shoff == 0 || ehdr->e_shnum == 0)
        return NULL;
    if (ehdr->e_shstrndx == 0 || ehdr->e_shstrndx >= ehdr->e_shnum)
        return NULL;

    /* Entries are indexed with a fixed Elf64_Shdr stride. */
    if (ehdr->e_shentsize != sizeof(Elf64_Shdr))
        return NULL;

    if (elf_file_range_overflows(
            ehdr->e_shoff, (uint64_t) ehdr->e_shnum * sizeof(Elf64_Shdr), size))
        return NULL;
    shdr = (const Elf64_Shdr *) ((const uint8_t *) base + ehdr->e_shoff);

    const Elf64_Shdr *strtab_sh = &shdr[ehdr->e_shstrndx];
    if (elf_file_range_overflows(strtab_sh->sh_offset, strtab_sh->sh_size,
                                 size))
        return NULL;
    shstrtab = (const char *) base + strtab_sh->sh_offset;

    for (i = 0; i < ehdr->e_shnum; i++) {
        /* The ".rtmux\0" compare reads seven bytes of the table. */
        if (shdr[i].sh_name >= strtab_sh->sh_size ||
            strtab_sh->sh_size - shdr[i].sh_name < 7)
            continue;
        const char *name = shstrtab + shdr[i].sh_name;
        if (name[0] == '.' && name[1] == 'r' && name[2] == 't' &&
            name[3] == 'm' && name[4] == 'u' && name[5] == 'x' &&
            name[6] == '\0') {
            if (shdr[i].sh_size < sizeof(struct rtmux_ident))
                return NULL;
            if (elf_file_range_overflows(shdr[i].sh_offset, shdr[i].sh_size,
                                         size))
                return NULL;
            const struct rtmux_ident *qi =
                (const struct rtmux_ident *) ((const uint8_t *) base +
                                              shdr[i].sh_offset);
            return qi->qi_magic == RTMUX_MAGIC ? qi : NULL;
        }
    }

    return NULL;
}
