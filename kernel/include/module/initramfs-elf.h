/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * module/initramfs-elf.h — ELF64 parsing for CPIO modules
 *
 * License: Apache 2.0
 */

#ifndef _INITRAMFS_ELF_H
#define _INITRAMFS_ELF_H

#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
#include <sys/rtmux-ident.h>
#include <sys/elf.h>
#include <elf/dyn.h>

/* Initramfs slots: every executable with a .rtmux section is recorded */
#define INITRAMFS_MAX_MODULES 128

/* Module descriptor */
struct initramfs_module {
    char name[64];       /* filename from CPIO (copied) */
    uint16_t type;       /* RTMUX_TYPE_* */
    bool is_static;      /* true = no PT_INTERP (statically linked) */
    uintptr_t entry;     /* e_entry (or 0 for shlibs) */
    uintptr_t load_base; /* lowest PT_LOAD vaddr */
    size_t load_size;    /* span from lowest to highest PT_LOAD */
    /* Sv39 fields (populated when MMU is on) */
    void *pgdir;       /* user root page table (pagetable_t) */
    uintptr_t user_sp; /* initial user stack pointer */
    uintptr_t tls_uva; /* user VA of preallocated TLS (static EXEC); 0 if N/A */
};

/* Module table (populated by initramfs_load_modules) */
extern struct initramfs_module initramfs_modules[];
extern int initramfs_nmodules;

/* True if base holds a little-endian ELF64 image for a supported machine */
bool initramfs_elf_check(const void *base, size_t size);

/* The .rtmux section contents, or NULL */
const struct rtmux_ident *initramfs_elf_find_rtmux(const void *base,
                                                   size_t size);

/* Parse each CPIO file as ELF into initramfs_modules[] */
void initramfs_load_modules(const uint8_t *cpio_base, size_t cpio_size);


/* elf64_dyn_view — the parsed headers of an ELF image (elf64_dyn_open): the
 * program-header table, the page-aligned PT_LOAD span and PT_DYNAMIC.
 */
struct elf64_dyn_view {
    /* Filled by elf64_dyn_open() */
    const uint8_t *file_base;
    size_t file_size;
    const Elf64_Ehdr *ehdr;
    const Elf64_Phdr *phdr;
    int phnum;
    /* PT_LOAD span (ELF-VAs, before any runtime bias).  Page-aligned. */
    uintptr_t va_lo;
    uintptr_t va_hi;
    const Elf64_Phdr *dyn_phdr; /* PT_DYNAMIC, or NULL */
};

/* Validate an ET_DYN file and fill in "v"; 0, or -1 with the reason printed */
int elf64_dyn_open(struct elf64_dyn_view *v,
                   const void *file,
                   size_t size,
                   const char *name);

/* Load the static ET_EXEC roottask into pid 1 with TLS and stack.
 *
 * Returns the entry point, or 0; on success fills m's pgdir, user_sp, tls_uva,
 * load_base and load_size.
 */
uintptr_t initramfs_elf_load_roottask(const void *file,
                                      size_t size,
                                      const char *name,
                                      struct initramfs_module *m);

#endif /* _INITRAMFS_ELF_H */
