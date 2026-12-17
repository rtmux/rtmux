/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * Initramfs module scan and roottask ELF64 loader.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <core/globals.h>
#include <sys/elf.h>
#include <elf/dyn.h>
#include <cpu-elf.h>
#include <sys/cpio.h>
#include <sys/storage.h> /* struct _thread_local_storage */
#include <pthread.h>     /* RTMUX_SYNC_WAITING */
#include <stddef.h>      /* offsetof */
#include <paging.h>
#include <cpu-pgtable.h>
#include <module/initramfs-elf.h>
#include <elf-range.h>

struct initramfs_module initramfs_modules[INITRAMFS_MAX_MODULES];
int initramfs_nmodules;

/* The trust-boundary checks live in elf-validate.c (host-fuzzed). */

static int initramfs_elf_phdr_table_valid(const Elf64_Ehdr *ehdr, size_t size)
{
    return ehdr->e_phoff != 0 && ehdr->e_phnum != 0 &&
           ehdr->e_phentsize == sizeof(Elf64_Phdr) &&
           !elf_phdr_table_overflows(ehdr->e_phoff, ehdr->e_phnum,
                                     sizeof(Elf64_Phdr), size);
}

/* Validate an ET_DYN/ET_EXEC image into *v: program headers, page-aligned
 * PT_LOAD span (rejecting overlapping segments), PT_DYNAMIC.
 *
 * Returns 0 or -1.
 */
int elf64_dyn_open(struct elf64_dyn_view *v,
                   const void *file,
                   size_t size,
                   const char *name)
{
    const Elf64_Ehdr *ehdr = (const Elf64_Ehdr *) file;

    memset(v, 0, sizeof(*v));

    if (size < sizeof(Elf64_Ehdr)) {
        kprintf("elf64_dyn: %s: too small for ELF header\n", name);
        return -1;
    }
    if (ehdr->e_ident[EI_MAG0] != ELFMAG0 ||
        ehdr->e_ident[EI_MAG1] != ELFMAG1 ||
        ehdr->e_ident[EI_MAG2] != ELFMAG2 ||
        ehdr->e_ident[EI_MAG3] != ELFMAG3) {
        kprintf("elf64_dyn: %s: not an ELF file\n", name);
        return -1;
    }
    if (ehdr->e_ident[EI_CLASS] != ELFCLASS64 ||
        ehdr->e_ident[EI_DATA] != ELFDATA2LSB ||
        !cpu_elf_machine_valid(ehdr->e_machine)) {
        kprintf("elf64_dyn: %s: not a valid ELF64 LE binary\n", name);
        return -1;
    }
    if (ehdr->e_type != ET_DYN && ehdr->e_type != ET_EXEC) {
        kprintf("elf64_dyn: %s: not ET_DYN/ET_EXEC (type=%d)\n", name,
                ehdr->e_type);
        return -1;
    }
    if (!initramfs_elf_phdr_table_valid(ehdr, size)) {
        kprintf("elf64_dyn: %s: no program headers\n", name);
        return -1;
    }

    v->file_base = (const uint8_t *) file;
    v->file_size = size;
    v->ehdr = ehdr;
    v->phdr = (const Elf64_Phdr *) (v->file_base + ehdr->e_phoff);
    v->phnum = ehdr->e_phnum;

    uintptr_t lo = ~(uintptr_t) 0;
    uintptr_t hi = 0;
    for (int i = 0; i < v->phnum; i++) {
        const Elf64_Phdr *p = &v->phdr[i];
        if (p->p_type == PT_LOAD) {
            uintptr_t s = (uintptr_t) p->p_vaddr;
            uintptr_t e;
            if (elf_addr_range_overflows(p->p_vaddr, p->p_memsz, &e)) {
                kprintf("elf64_dyn: %s: PT_LOAD %d address overflow\n", name,
                        i);
                return -1;
            }
            for (int j = 0; j < i; j++) {
                uintptr_t ps;
                uintptr_t pe;

                if (v->phdr[j].p_type != PT_LOAD)
                    continue;
                ps = (uintptr_t) v->phdr[j].p_vaddr;
                if (elf_addr_range_overflows(v->phdr[j].p_vaddr,
                                             v->phdr[j].p_memsz, &pe)) {
                    kprintf("elf64_dyn: %s: PT_LOAD %d address overflow\n",
                            name, j);
                    return -1;
                }
                if (s < pe && ps < e) {
                    kprintf("elf64_dyn: %s: PT_LOAD %d overlaps %d\n", name, i,
                            j);
                    return -1;
                }
            }
            if (s < lo)
                lo = s;
            if (e > hi)
                hi = e;
        } else if (p->p_type == PT_DYNAMIC) {
            v->dyn_phdr = p;
        }
    }
    if (lo == ~(uintptr_t) 0 || lo >= hi) {
        kprintf("elf64_dyn: %s: no PT_LOAD segments\n", name);
        return -1;
    }
    v->va_lo = lo & ~(uintptr_t) 0xFFF;
    if (elf_roundup_overflows(hi, 0x1000, &v->va_hi)) {
        kprintf("elf64_dyn: %s: PT_LOAD span round-up overflow\n", name);
        return -1;
    }

    return 0;
}

/* Next space-separated token of the command line at *pp, or NULL at its end;
 * *lenp gets the token length and *pp moves past it.
 */
static const char *cmdline_next_arg(const char **pp, size_t *lenp)
{
    const char *p = *pp, *start;

    while (*p == ' ')
        p++;
    if (!*p)
        return NULL;
    start = p;
    while (*p && *p != ' ')
        p++;
    *pp = p;
    *lenp = (size_t) (p - start);
    return start;
}

/* Load the static ET_EXEC roottask into a fresh pgdir: one contiguous block
 * holds the whole PT_LOAD span, mapped per segment with its own permissions,
 * plus a user stack below TRAPFRAME with TLS and argv at its top. The image is
 * linked at its final VA, so there is no load bias.
 *
 * Returns the entry VA, or 0; fills m->pgdir, user_sp, tls_uva, load_base,
 * load_size.
 */

/* Shared with the roottask loader; see cpu-paging.h. */
#define ROOTTASK_LOAD_BASE RTMUX_ROOTTASK_UADDR_BASE

/* User stack pages, just below TRAPFRAME. */
#define ROOTTASK_STACK_PAGES 16

uintptr_t initramfs_elf_load_roottask(const void *file,
                                      size_t size,
                                      const char *name,
                                      struct initramfs_module *m)
{
    struct elf64_dyn_view v;
    int i;

    if (elf64_dyn_open(&v, file, size, name) != 0) {
        kprintf("%s: ELF header validation failed\n", name);
        return 0;
    }
    if (v.ehdr->e_type != ET_EXEC) {
        kprintf("%s: roottask must be static ET_EXEC\n", name);
        return 0;
    }

    /* Kernel high-half L2 entries come pre-shared. */
    pagetable_t pgdir = cpu_pgdir_create();
    if (!pgdir) {
        kprintf("%s: cpu_pgdir_create failed\n", name);
        return 0;
    }

    size_t total = v.va_hi - v.va_lo;
    uint8_t *block = (uint8_t *) _scalloc_pgalign(total);
    if (!block) {
        kprintf("%s: _scalloc_pgalign(%lu) failed\n", name,
                (unsigned long) total);
        cpu_pgdir_free(pgdir);
        return 0;
    }

    /* Copy file contents; BSS is already zeroed by _scalloc_pgalign. */
    for (i = 0; i < v.phnum; i++) {
        const Elf64_Phdr *p = &v.phdr[i];
        if (p->p_type != PT_LOAD)
            continue;
        size_t filesz = (size_t) p->p_filesz;
        if (filesz > (size_t) p->p_memsz) {
            kprintf("%s: segment %d filesz exceeds memsz\n", name, i);
            goto fail;
        }
        if (filesz > 0) {
            if (elf_file_range_overflows(p->p_offset, filesz, size)) {
                kprintf("%s: segment %d overflows file\n", name, i);
                goto fail;
            }
            memcpy(block + ((uintptr_t) p->p_vaddr - v.va_lo),
                   v.file_base + p->p_offset, filesz);
        }
    }

    /* Map per segment so each keeps its own permissions. */
    for (i = 0; i < v.phnum; i++) {
        const Elf64_Phdr *p = &v.phdr[i];
        if (p->p_type != PT_LOAD)
            continue;
        uintptr_t va_lo = (uintptr_t) p->p_vaddr;
        uintptr_t va_hi;
        uintptr_t pg_hi;
        if (elf_addr_range_overflows(va_lo, p->p_memsz, &va_hi) ||
            elf_roundup_overflows(va_hi, PGSIZE, &pg_hi)) {
            kprintf("%s: segment %d VA overflow\n", name, i);
            goto fail;
        }
        uintptr_t pg_lo = va_lo & ~(uintptr_t) (PGSIZE - 1);
        paddr_t pa = PTR_TO_PHYS((void *) (block + (pg_lo - v.va_lo)));

        /* Pre-set PTE_A (and PTE_D if writable): the U74 page-faults on first
         * access when they are clear (QEMU sets them in hardware).
         */
        uint64_t flags = PTE_V | PTE_U | PTE_A;
        if (p->p_flags & PF_R)
            flags |= PTE_R;
        if (p->p_flags & PF_W)
            flags |= PTE_W | PTE_D;
        if (p->p_flags & PF_X)
            flags |= PTE_X;

        if (cpu_map_pages(pgdir, pg_lo, pa, pg_hi - pg_lo, flags) != 0) {
            kprintf("%s: cpu_map_pages failed for segment %d\n", name, i);
            goto fail;
        }
    }

    cpu_icache_sync();

    size_t stack_size = ROOTTASK_STACK_PAGES * PGSIZE;
    uintptr_t stack_va = TRAPFRAME - stack_size;
    uint8_t *stack_ptr = (uint8_t *) _scalloc_pgalign(stack_size);
    if (!stack_ptr ||
        cpu_map_pages(pgdir, stack_va, PTR_TO_PHYS(stack_ptr), stack_size,
                      PTE_V | PTE_U | PTE_R | PTE_W | PTE_A | PTE_D) != 0) {
        kprintf("%s: stack mapping failed\n", name);
        goto fail;
    }

    /* Top stack page, top-down: TLS, argv string pool, then the frame (argc,
     * argv[], NULL, envp NULL) at user_sp, 16-byte aligned for crt0. The TLS is
     * prefilled (__pid == ROOTTASK_PID is how libc knows it is roottask). argv
     * comes from boot_command_line_orig, the copy taken before setup_cmdline()
     * tokenises in place.
     */
    extern char boot_command_line_orig[];
    size_t tls_sz = (sizeof(struct _thread_local_storage) + 15) & ~(size_t) 15;
    const char *cl = boot_command_line_orig, *arg;
    size_t alen;

    /* Pass 1: count argc and string bytes (with NULs). */
    int argc = 0;
    size_t strings_sz = 0;
    while ((arg = cmdline_next_arg(&cl, &alen))) {
        argc++;
        strings_sz += alen + 1;
    }

    /* Frame: argc(8) + argv[argc] pointers + argv NULL + envp NULL. */
    size_t frame_sz = ((size_t) argc + 3) * sizeof(uint64_t);
    size_t strings_a = (strings_sz + 15) & ~(size_t) 15;
    size_t frame_a = (frame_sz + 15) & ~(size_t) 15;
    size_t total_top = tls_sz + strings_a + frame_a;

    if (total_top > PGSIZE) {
        kprintf("%s: argv frame (%lu bytes) overflows stack page\n", name,
                (unsigned long) total_top);
        goto fail;
    }

    uintptr_t tls_uva = TRAPFRAME - tls_sz;
    uintptr_t strings_uva = tls_uva - strings_a;
    size_t tls_off = PGSIZE - tls_sz;
    size_t strings_off = tls_off - strings_a;
    size_t frame_off = strings_off - frame_a;

    uint8_t *page =
        (uint8_t *) PHYS_TO_PTR(PTR_TO_PHYS(stack_ptr) + stack_size - PGSIZE);

    struct _thread_local_storage *tls =
        (struct _thread_local_storage *) (page + tls_off);
    tls->__pid = ROOTTASK_PID;
    tls->__tid = 1;
    tls->__errptr = (int *) ((uintptr_t) tls_uva +
                             offsetof(struct _thread_local_storage, __errval));
    tls->__owner = (unsigned) ((ROOTTASK_PID << 16) | 1) & ~RTMUX_SYNC_WAITING;
    tls->__stackaddr = (void *) stack_va;

    /* Pass 2: copy strings and fill argv. */
    char *strings_dst = (char *) (page + strings_off);
    uint64_t *frame = (uint64_t *) (page + frame_off);
    size_t soff = 0;
    frame[0] = (uint64_t) argc;
    cl = boot_command_line_orig;
    for (i = 1; (arg = cmdline_next_arg(&cl, &alen)); i++) {
        memcpy(strings_dst + soff, arg, alen);
        strings_dst[soff + alen] = '\0';
        frame[i] = (uint64_t) (strings_uva + soff);
        soff += alen + 1;
    }
    frame[1 + argc] = 0;     /* argv terminator */
    frame[1 + argc + 1] = 0; /* envp terminator (no envp) */

    m->tls_uva = tls_uva;
    m->user_sp = strings_uva - frame_a;
    m->pgdir = pgdir;
    m->load_base = 0;
    m->load_size = total;
    return (uintptr_t) v.ehdr->e_entry;

fail:
    _sfree(block, total);
    cpu_pgdir_free(pgdir);
    return 0;
}

/* Crash, naming the module, when the table is full: dropping modules silently
 * would surface much later as a misleading "not found".
 */
static struct initramfs_module *initramfs_alloc_slot(const char *name,
                                                     uint16_t type)
{
    if (initramfs_nmodules >= INITRAMFS_MAX_MODULES) {
        kprintf(
            "initramfs: too many modules (>%d), cannot record %s — "
            "raise INITRAMFS_MAX_MODULES or shrink initramfs.cpio\n",
            INITRAMFS_MAX_MODULES, name);
        crash();
    }
    struct initramfs_module *m = &initramfs_modules[initramfs_nmodules++];
    strncpy(m->name, name, sizeof(m->name) - 1);
    m->name[sizeof(m->name) - 1] = '\0';
    m->type = type;
    m->entry = 0;
    return m;
}

/* CPIO callback: examine each file and load ELF modules. */
static void initramfs_load_cb(const cpio_file_info_t *info, void *data)
{
    (void) data;

    if (info->filesize == 0)
        return;
    if (!initramfs_elf_check(info->data, info->filesize))
        return;

    const struct rtmux_ident *qi =
        initramfs_elf_find_rtmux(info->data, info->filesize);
    if (!qi) {
        LOGF_D("initramfs: %s: ELF but no .rtmux section, skipping\n",
               info->filename);
        return;
    }

    struct initramfs_module *m;

    if (qi->qi_type != RTMUX_TYPE_EXEC && qi->qi_type != RTMUX_TYPE_SHLIB) {
        kprintf("initramfs: %s: unknown RTMux type %d\n", info->filename,
                qi->qi_type);
        return;
    }
    m = initramfs_alloc_slot(info->filename, qi->qi_type);
    m->load_base = (uintptr_t) info->data;
    m->load_size = info->filesize;
    LOGF_I("initramfs: %s: %s (recorded)\n", info->filename,
           qi->qi_type == RTMUX_TYPE_EXEC ? "executable" : "shared library");
}

/* Record every executable and shared library in the CPIO archive. Nothing is
 * loaded here: roottask mounts the archive as / and spawns programs itself, and
 * ksys_start_roottask_umode() loads roottask from the recorded metadata.
 */
void initramfs_load_modules(const uint8_t *cpio_base, size_t cpio_size)
{
    initramfs_nmodules = 0;
    cpio_iterate(cpio_base, cpio_size, initramfs_load_cb, NULL);
    kprintf("initramfs: %d module(s) found\n", initramfs_nmodules);
}
