/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <alloca.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <limits.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/elf.h>
#include <elf/dyn.h>
#include <elf/notes.h>
#include <sys/auxv.h>
#include <sys/mman.h>
#include <stdatomic.h>
#include <cpu-paging.h> /* RTMUX_ROOTTASK_UADDR_BASE / _END */
#include <align.h>
#include <elf-range.h>
#include "externs.h"
#include "cpudeps.h"
#include "root-log.h"

#define RTMUX_USER_STACK_TOP 0x40000000UL
#define ROOT_PC_IMAGE_VADDR 11


struct seg {
    uintptr_t addr;
    size_t size;
    size_t filesz;
    intptr_t reloc;
    int prot;
    int read_in;
};

/* Image loads elf_load finished for a spawn, the messages they sent to read the
 * image (the executable and its interpreter) and the most one load sent: the
 * loader.* keys of /sys/kstats.
 */
static atomic_ulong image_loads;
static atomic_ulong image_msgs;
static atomic_uint image_msgs_max;

static void image_note(unsigned msgs)
{
    unsigned max = atomic_load_explicit(&image_msgs_max, memory_order_relaxed);

    atomic_fetch_add_explicit(&image_loads, 1, memory_order_relaxed);
    atomic_fetch_add_explicit(&image_msgs, msgs, memory_order_relaxed);
    while (msgs > max && !atomic_compare_exchange_weak_explicit(
                             &image_msgs_max, &max, msgs, memory_order_relaxed,
                             memory_order_relaxed)) {
    }
}

void loader_image_stats(unsigned long *loads,
                        unsigned long *msgs,
                        unsigned *msgs_max)
{
    *loads = atomic_load_explicit(&image_loads, memory_order_relaxed);
    *msgs = atomic_load_explicit(&image_msgs, memory_order_relaxed);
    *msgs_max = atomic_load_explicit(&image_msgs_max, memory_order_relaxed);
}

/* proc_read for elf_load: count the messages against the load when there is one
 * (lsp != NULL).
 */
static ssize_t image_read(struct loader_startup *lsp,
                          int fd,
                          void *buff,
                          ssize_t nbytes,
                          off64_t off)
{
    iov_t iov;

    if (nbytes < 0) {
        errno = EINVAL;
        return -1;
    }
    SETIOV(&iov, buff, nbytes);
    return proc_readv(fd, &iov, 1, off, lsp ? &lsp->read_msgs : NULL);
}

/* Map a read-only PT_LOAD from the image file instead of copying it in.
 *
 * The mapping is private and shares the file's pages, through the mapped-file
 * object that holds them (vm-fd.c), with every process running the image; an
 * mprotect that makes it writable gives the process a copy of its own. Only a
 * segment that the file covers whole (no bss to clear) at a file offset
 * congruent with its address, and lying inside the file, qualifies; the copy
 * would fail a segment the file is too short for. The last page shows the bytes
 * that follow the segment, as the dynamic linker's mappings of libc.so do.
 * Parameters:
 *   fd    : the image file
 *   size  : its size
 *   phdr  : the PT_LOAD
 *   vaddr : where the segment goes (p_vaddr, relocated)
 *   prot  : its final protection
 *   flags : MAP_FIXED, or 0 to let vaddr's page be a hint
 * Return value: the address the segment's first page was mapped at, or
 *               MAP_FAILED if it does not qualify or the file cannot be
 *               mapped (the caller then copies it).
 */
static void *image_map_text(int fd,
                            off_t size,
                            const Elf64_Phdr *phdr,
                            uintptr_t vaddr,
                            int prot,
                            int flags)
{
    uintptr_t page = ROUNDDOWN(vaddr, __PAGESIZE);
    uintptr_t end;

    if ((phdr->p_flags & PF_W) || phdr->p_filesz == 0 ||
        phdr->p_filesz != phdr->p_memsz ||
        ((vaddr ^ phdr->p_offset) & (__PAGESIZE - 1)) || size <= 0 ||
        elf_file_range_overflows(phdr->p_offset, phdr->p_filesz,
                                 (size_t) size) ||
        elf_addr_range_overflows(vaddr, phdr->p_memsz, &end) ||
        elf_roundup_overflows(end, __PAGESIZE, &end))
        return MAP_FAILED;
    return mmap((void *) page, end - page, prot, MAP_PRIVATE | MAP_ELF | flags,
                fd, (off_t) ROUNDDOWN(phdr->p_offset, __PAGESIZE));
}

/* The file bytes [off, off + len) of one PT_LOAD and where they go. */
struct image_piece {
    void *dst;
    size_t len;
    off64_t off;
};

/* A mapped PT_LOAD of the interpreter, for the pass after its data is read. */
struct interp_seg {
    void *vaddr;
    size_t map_size;
    uintptr_t seg_start;
    int prot;
    int copied; /* anonymous, read in: mprotect it to prot */
    int phdr;
};

/* Read an image's PT_INTERP string into path (cap bytes): from head when the
 * head read brought it in, else with a read of its own. The string must lie in
 * the file, be 1 to cap bytes long and end with its NUL. Parameters:
 *   lsp   : load whose message count a read adds to
 *   fd    : file descriptor of the image
 *   head  : the nhead bytes read from offset 0
 *   nhead : number of bytes in head (0 once something else reused it)
 *   phdr  : the PT_INTERP header
 *   path  : where the string goes
 *   cap   : size of path
 * Return value: EOK, or ENOEXEC for a string that breaks those rules.
 */
static int image_read_interp(struct loader_startup *lsp,
                             int fd,
                             const char *head,
                             ssize_t nhead,
                             const Elf64_Phdr *phdr,
                             char *path,
                             size_t cap)
{
    size_t len = (size_t) phdr->p_filesz;

    if (phdr->p_filesz == 0 || phdr->p_filesz > cap ||
        phdr->p_offset > (uint64_t) INT64_MAX)
        return ENOEXEC;
    if (phdr->p_offset <= (uint64_t) nhead &&
        len <= (size_t) nhead - phdr->p_offset)
        memcpy(path, head + phdr->p_offset, len);
    else if (image_read(lsp, fd, path, (ssize_t) len,
                        (off64_t) phdr->p_offset) != (ssize_t) len)
        return ENOEXEC;
    return path[len - 1] == '\0' ? EOK : ENOEXEC;
}

/* Entries the spawn loader appends to the aux vector after elf_load returns
 * (AT_RTMUX_SIGMASK, AT_RTMUX_SIGIGN and AT_EXEFILE, proc-loader.c); the vector
 * has AT_NUM + 1 slots and its last holds AT_NULL.
 */
#define AUX_LOADER_TAIL 3

/* Append one aux entry at *auxv, leaving room for the spawn loader's tail and
 * the AT_NULL that ends the vector.
 *
 * Return value: EOK, or ENOEXEC when the image would overrun the vector (a
 * header repeated over and over).
 */
static int aux_put(const struct loader_startup *lsp,
                   auxv_t **auxv,
                   long type,
                   long val)
{
    if (*auxv >= lsp->aux + AT_NUM - AUX_LOADER_TAIL)
        return ENOEXEC;
    (*auxv)->a_type = type;
    (*auxv)->a_un.a_val = val;
    (*auxv)++;
    return EOK;
}

/* The most file bytes between two PT_LOADs that one read still spans: they go
 * to image_gap, which nothing reads, so concurrent loaders may share it.
 */
#define IMAGE_GAP_MAX __PAGESIZE
static char image_gap[IMAGE_GAP_MAX];

/* Read the file data of an image's PT_LOADs in as few messages as possible.
 *
 * Pieces whose file ranges follow one another, in order and at most
 * IMAGE_GAP_MAX apart, are read by one proc_readv into a buffer list that
 * scatters them to their destinations, so a reply that the server sends whole
 * (the boot cpio) costs one message for all of them. Pieces out of file order,
 * overlapping or far apart start a new read. Parameters:
 *   lsp   : load whose message count this adds to; NULL for none
 *   fd    : file descriptor of the image
 *   piece : the PT_LOADs with file data, in program-header order
 *   n     : number of entries in piece
 * Return value: 0 when every piece was read in full; -1 on a failed or short
 *               read (errno set by a failed one).
 */
static int image_read_pieces(struct loader_startup *lsp,
                             int fd,
                             const struct image_piece *piece,
                             int n)
{
    int i = 0;

    while (i < n) {
        iov_t iov[PROC_READV_MAX];

        /* Each piece has off <= INT64_MAX and len <= SSIZE_MAX (the callers
         * check), so these sums cannot wrap.
         */
        uint64_t start = (uint64_t) piece[i].off;
        uint64_t end = start + piece[i].len;
        size_t want;
        int niov = 1;

        SETIOV(&iov[0], piece[i].dst, piece[i].len);
        for (i++; i < n; i++) {
            uint64_t off = (uint64_t) piece[i].off;
            uint64_t gap = off - end;

            if (off < end || gap > IMAGE_GAP_MAX ||
                niov + (gap ? 2 : 1) > PROC_READV_MAX ||
                off + piece[i].len - start > (uint64_t) INT_MAX)
                break;
            if (gap) {
                SETIOV(&iov[niov], image_gap, gap);
                niov++;
            }
            SETIOV(&iov[niov], piece[i].dst, piece[i].len);
            niov++;
            end = off + piece[i].len;
        }
        want = (size_t) (end - start);
        if (proc_readv(fd, iov, niov, (off64_t) start,
                       lsp ? &lsp->read_msgs : NULL) != (ssize_t) want) {
            root_log("elf_load: FAILED fd=%d off=%llx sz=%zx errno=%d\n", fd,
                     (unsigned long long) start, want, errno);
            return -1;
        }
    }
    return 0;
}

/* Read the start of an image, which holds the ELF header and, in any image a
 * linker made, the program headers too, in one message. Parameters:
 *   lsp  : load whose message count this adds to; NULL for none
 *   fd   : file descriptor of the image
 *   head : buffer for the first cap bytes of the file
 *   cap  : size of head
 *   ehdr : receives the ELF header
 * Return value: the bytes read into head, at least sizeof *ehdr; -1 for a file
 *               shorter than an ELF header or a failed read.
 */
static ssize_t image_read_head(struct loader_startup *lsp,
                               int fd,
                               void *head,
                               size_t cap,
                               Elf64_Ehdr *ehdr)
{
    ssize_t nread = image_read(lsp, fd, head, (ssize_t) cap, 0);

    if (nread < (ssize_t) sizeof *ehdr)
        return -1;
    memcpy(ehdr, head, sizeof *ehdr);
    return nread;
}

/* Fetch the program headers: from head when image_read_head brought them in,
 * otherwise with one more read. phdrs may overlap head. Parameters:
 *   lsp   : load whose message count this adds to; NULL for none
 *   fd    : file descriptor of the image
 *   head  : the nhead bytes image_read_head read from offset 0
 *   nhead : number of bytes in head
 *   ehdr  : the image's ELF header (e_phoff <= INT64_MAX)
 *   phdrs : receives size bytes of program headers
 *   size  : bytes of program headers, at most SSIZE_MAX
 * Return value: 0 on success, -1 on a short or failed read.
 */
static int image_read_phdrs(struct loader_startup *lsp,
                            int fd,
                            const void *head,
                            size_t nhead,
                            const Elf64_Ehdr *ehdr,
                            Elf64_Phdr *phdrs,
                            size_t size)
{
    if (ehdr->e_phoff <= nhead && size <= nhead - ehdr->e_phoff) {
        memmove(phdrs, (const char *) head + ehdr->e_phoff, size);
        return 0;
    }
    return (size_t) image_read(lsp, fd, phdrs, (ssize_t) size,
                               (off64_t) ehdr->e_phoff) == size
               ? 0
               : -1;
}

static int validate_pt_load_policy(const Elf64_Phdr *phdr, int error)
{
    if (phdr->p_filesz > phdr->p_memsz)
        return error;
    if ((phdr->p_flags & (PF_W | PF_X)) == (PF_W | PF_X))
        return error;
    return EOK;
}

/* Notify VM of a loaded segment for debugger support.
 *
 * Sends a _MEM_DEBUG_INFO message describing where a program-header segment was
 * mapped, so the debugger can correlate addresses with the file it came from.
 * Parameters:
 *   vaddr : virtual address the segment was loaded at
 *   phdr  : the program header describing the segment
 *   fd    : file descriptor of the loaded image
 *   name  : base name of the image
 */
static void debug_info(const void *vaddr,
                       const Elf64_Phdr *phdr,
                       int fd,
                       const char *name)
{
    mem_debug_info_t msg;
    iov_t iov[2];

    msg.i.type = _MEM_DEBUG_INFO;
    msg.i.zero = 0;
    msg.i.reserved = 0;
    msg.i.offset = (off64_t) phdr->p_offset;
    msg.i.ino = 0;
    msg.i.vaddr = (uintptr_t) vaddr;
    msg.i.size = phdr->p_memsz;
    msg.i.flags = 0;
    msg.i.dev = 0;
    msg.i.old_vaddr = phdr->p_vaddr;
    SETIOV(iov + 0, &msg.i, offsetof(mem_debug_info_t, i.path));
    SETIOV(iov + 1, name, strlen(name) + 1);

    /* ipc-send: roottask-fsio -> roottask-core */
    msg_sendv(VM_COID, iov, 2, 0, 0);
}

/* Take the bytes of stack an RTMUX_NT_STACK note asks for into *sizep: whole
 * pages, and no fewer than RTMUX_STACK_MIN.
 * Return value: EOK, or ENOEXEC (logged) above RTMUX_STACK_MAX.
 */
static int stack_request(const char *path, Elf32_Word bytes, uintptr_t *sizep)
{
    if (bytes > RTMUX_STACK_MAX) {
        root_log("elf_load: %s asks for a %u byte stack, more than %u\n", path,
                 bytes, RTMUX_STACK_MAX);
        return ENOEXEC;
    }
    *sizep = lib_align_up_size(max_size(bytes, RTMUX_STACK_MIN), __PAGESIZE);
    return EOK;
}

/* Load an ELF executable (and its interpreter, if any) into the address space
 * being prepared for a new process.
 *
 * Validates the ELF header, maps each PT_LOAD segment as anonymous memory and
 * reads its file data in directly (RTMux has no demand paging), processes
 * PT_NOTE / PT_PHDR / PT_INTERP, fills the aux vector, loads the dynamic
 * interpreter when present, and finally sends a _PROC_SPAWN/_PROC_SPAWN_DEBUG
 * message describing the text and data segments. Parameters:
 *   fd        : file descriptor of the executable
 *   path      : pathname of the executable
 *   lsp       : loader-startup state (aux vector, stack, entry point);
 *               NULL for a probe-only load
 *   statlocal : stat of the executable (its size bounds the text mapped)
 *   parms     : spawn inheritance parameters (unused here)
 * Return value: EOK on success; a positive errno on failure; -1 if the
 *               file is not a recognizable ELF so the caller can try a
 *               "#!" interpreter.
 */
int elf_load(int fd,
             const char *path,
             struct loader_startup *lsp,
             struct stat *statlocal,
             struct inheritance *parms)
{
    Elf64_Ehdr ehdr;
    Elf64_Phdr *phdr, *phdrs;
    uintptr_t base_addr;
    intptr_t base_reloc;
    char *addr;
    auxv_t *auxv;
    int i;
    int status;
    size_t size;
    int prot;
    int flags;
    char *interp;
    struct seg *seg;
    struct image_piece *piece;
    void *work;
    size_t work_size;
    int npiece;
    int text_seg, data_seg;
    ssize_t nhead;
    uintptr_t load_end;
    char buffer[1024] __attribute__((aligned(8)));
    char interp_path[PATH_MAX];
    struct {
        struct _proc_spawn_debug i;
        char filler[NAME_MAX + 1]; /* the basename, see below */
    } debug_msg;


    if (lsp)
        lsp->read_msgs = 0;
    nhead = image_read_head(lsp, fd, buffer, sizeof buffer, &ehdr);
    if (nhead < 0)
        return -1; /* not ELF — let caller try #! interpreter */
    if (memcmp(ehdr.e_ident, ELFMAG, SELFMAG) ||
        ehdr.e_ident[EI_DATA] != ELFDATA2LSB) {
        return -1;
    }
    if (ehdr.e_phentsize != sizeof *phdr)
        return ENOEXEC;
    switch (ehdr.e_machine) {
    case CPU_ELF_NUMBERS:
        break;
    default:
        return ENOEXEC;
    }
    switch (ehdr.e_type) {
    case ET_DYN:
    case ET_EXEC:
        break;
    default:
        return ENOEXEC;
    }

    /* e_phnum is a 16-bit field, so "> SIZE_MAX / sizeof" can never fire and
     * the two alloca()s below would put up to ~65535 * (sizeof phdr + sizeof
     * seg + sizeof piece) — several MiB — on the loader thread's small stack
     * (LOADER_STACK_SIZE, under 20 KiB), a stack overflow driven by a crafted
     * exec image. Cap to a generous bound (real binaries have <= 7 program
     * headers; matches lib/ldso map_object()); the alloca is 64 * (56 + 40 +
     * 24) bytes at the cap. The interpreter's segment records reuse the space
     * of the program headers and pieces (work), dead by then: work is sized for
     * whichever is larger, so the worst image (64 headers and a PT_INTERP) adds
     * nothing to it.
     */
    if (ehdr.e_phnum == 0 || ehdr.e_phnum > 64 ||
        ehdr.e_phoff > (uint64_t) INT64_MAX) {
        return ENOEXEC;
    }

    work_size = max((sizeof *phdrs + sizeof *piece) * ehdr.e_phnum,
                    (sizeof(struct interp_seg) + sizeof *piece) *
                        (sizeof buffer / sizeof *phdrs));
    if (!(work = alloca(work_size)) ||
        !(seg = alloca(sizeof *seg * ehdr.e_phnum))) {
        return ENOEXEC;
    }
    phdrs = work;
    piece = (struct image_piece *) (void *) (phdrs + ehdr.e_phnum);
    npiece = 0;
    memset(seg, 0x00, sizeof *seg * ehdr.e_phnum);
    memset(&debug_msg, 0x00, sizeof debug_msg);

    auxv = 0;
    interp = 0;

    if (lsp) {
        auxv = lsp->aux;
        while (auxv->a_type != AT_NULL) {
            auxv++;
        }
        lsp->stackalloc = 0;
        if (SYSPAGE_ENTRY(cpuinfo)->flags & CPU_FLAG_MMU) {
            lsp->stacksize = DEF_VIRTUAL_FIRST_THREAD_STACKSIZE;
        } else {
            lsp->stacksize = DEF_PHYSICAL_FIRST_THREAD_STACKSIZE;
        }
        lsp->stackaddr = RTMUX_USER_STACK_TOP;
    }

    size = ehdr.e_phnum * sizeof(*phdrs);
    if (size > (size_t) SSIZE_MAX) {
        return ENOEXEC;
    }
    root_trace("elf_load: %s: %d phdrs, phentsz=%u (expect %u), phoff=%lu\n",
               path, ehdr.e_phnum, ehdr.e_phentsize, (unsigned) sizeof(*phdrs),
               (unsigned long) ehdr.e_phoff);
    if (image_read_phdrs(lsp, fd, buffer, (size_t) nhead, &ehdr, phdrs, size)) {
        root_trace("elf_load: failed to read program headers\n");
        return ENOEXEC;
    }

    base_reloc = 0;
    base_addr = ~(uintptr_t) 0;
    load_end = 0;
    text_seg = data_seg = -1;
    for (i = 0; i < ehdr.e_phnum; i++) {
        phdr = phdrs + i;
        switch (phdr->p_type) {
        case PT_LOAD:
            if ((status = validate_pt_load_policy(phdr, ENOEXEC)) != EOK)
                return status;

            /* Refuse PT_LOAD whose VA range overlaps the U-mode roottask
             * reservation (RTMUX_ROOTTASK_UADDR_BASE..END, L2[3]). During load
             * the loader thread runs with roottask temporarily mapped into the
             * child pgdir at that range; mmap(MAP_FIXED) into here would walk
             * the shared L1 page and rewrite roottask's L0 PTEs, corrupting
             * roottask itself. A well-formed user ELF never targets this range
             * — it's reserved.
             */
            {
                uintptr_t v_start = phdr->p_vaddr;
                uintptr_t v_end;
                if (elf_addr_range_overflows(v_start, phdr->p_memsz, &v_end)) {
                    return ENOEXEC;
                }
                if (v_end > RTMUX_ROOTTASK_UADDR_BASE &&
                    v_start < RTMUX_ROOTTASK_UADDR_END) {
                    root_log(
                        "elf_load: PT_LOAD[%d] vaddr=%lx memsz=%lx "
                        "overlaps reserved roottask range [%lx,%lx) — "
                        "refusing\n",
                        i, (unsigned long) v_start,
                        (unsigned long) phdr->p_memsz,
                        (unsigned long) RTMUX_ROOTTASK_UADDR_BASE,
                        (unsigned long) RTMUX_ROOTTASK_UADDR_END);
                    return ENOEXEC;
                }

                /* PT_LOADs ascend and their pages must not overlap: each is
                 * mapped MAP_FIXED and read in after the last one is mapped, so
                 * a segment sharing a page with an earlier one would have that
                 * page replaced, and the earlier segment's bytes then written
                 * over the later one's (its bss included).
                 */
                if (elf_load_order_bad(v_start, v_end, __PAGESIZE, &load_end))
                    return ENOEXEC;
            }

            if (phdr->p_flags & PF_W) {
                if (data_seg == -1)
                    data_seg = i;
                flags = MAP_ELF | MAP_FIXED | MAP_PRIVATE | MAP_NOSYNCFILE;
                prot = PROT_WRITE;
            } else {
                flags = MAP_ELF | MAP_FIXED | MAP_SHARED | MAP_NOSYNCFILE;
                prot = 0;
            }
            if (phdr->p_flags & PF_X) {
                if (text_seg == -1)
                    text_seg = i;
                prot |= PROT_EXEC;
            }
            if (phdr->p_flags & PF_R)
                prot |= PROT_READ;
            seg[i].addr = phdr->p_vaddr;
            seg[i].size = phdr->p_memsz;
            seg[i].filesz = phdr->p_filesz;
            seg[i].prot = prot;

            if (lsp && statlocal &&
                (addr = image_map_text(fd, statlocal->st_size, phdr,
                                       phdr->p_vaddr, prot, MAP_FIXED)) !=
                    MAP_FAILED) {
                /* Text shared from the file: nothing to read in. */
                addr += phdr->p_vaddr & (__PAGESIZE - 1);
                seg[i].reloc = (intptr_t) ((uintptr_t) addr - phdr->p_vaddr);
                if (base_addr == ~(uintptr_t) 0) {
                    base_addr = seg[i].addr;
                    base_reloc = seg[i].reloc;
                }
            } else if (lsp) {
                /* A writable segment, or text the file cannot be mapped for,
                 * gets anonymous pages of its own, and the file data is read
                 * into them after the loop.
                 */
                addr =
                    mmap((void *) (uintptr_t) phdr->p_vaddr, phdr->p_memsz,
                         prot | PROT_WRITE,
                         MAP_PRIVATE | MAP_ANON | MAP_ELF | MAP_FIXED, NOFD, 0);
                if (addr == MAP_FAILED) {
                    root_log(
                        "elf_load: mmap FAILED path=%s phdr[%d] vaddr=%lx "
                        "memsz=%lx prot=0x%x errno=%d\n",
                        path, i, (unsigned long) phdr->p_vaddr,
                        (unsigned long) phdr->p_memsz, prot | PROT_WRITE,
                        errno);
                    return errno;
                }
                if (phdr->p_filesz > 0) {
                    if (phdr->p_filesz > (uint64_t) SSIZE_MAX ||
                        phdr->p_offset > (uint64_t) INT64_MAX) {
                        return ENOEXEC;
                    }
                    /* Read in after the loop, with the other segments. */
                    piece[npiece].dst = addr;
                    piece[npiece].len = phdr->p_filesz;
                    piece[npiece].off = (off64_t) phdr->p_offset;
                    npiece++;
                }
                seg[i].read_in = 1;
                seg[i].reloc = (intptr_t) ((uintptr_t) addr - phdr->p_vaddr);
                if (base_addr == ~(uintptr_t) 0) {
                    base_addr = seg[i].addr;
                    base_reloc = seg[i].reloc;
                }
            } else {
                void *vaddr;
                size_t lsize;

                status =
                    root_vm_ops.mmap(0, NULL, (phdr->p_vaddr), (phdr->p_memsz),
                                     prot, MAP_PHYS + MAP_SHARED + MAP_SYSRAM,
                                     NULL, 0, 0, 0, NOFD, &vaddr, &lsize);
                if (status != EOK)
                    return status;
            }
            break;

        case PT_NOTE: {
            struct {
                Elf32_Nhdr nhdr;
                char strings[1];
            } *note;
            size_t size;

            if (0 == phdr->p_filesz)
                break;
            if (phdr->p_filesz >= sizeof *note) {
                /* A linker puts the notes right after the program headers, so
                 * the head read brought them in: no message of their own.
                 * Otherwise read them over the head (gone from then on). Each
                 * PT_NOTE is walked from its own start.
                 */
                if (!(phdr->p_offset & 3) && phdr->p_offset <= (size_t) nhead &&
                    phdr->p_filesz <= (size_t) nhead - phdr->p_offset) {
                    note = (void *) (buffer + phdr->p_offset);
                    size = phdr->p_filesz;
                } else {
                    note = (void *) buffer;
                    size = min(phdr->p_filesz, sizeof buffer);
                    nhead = 0;
                    if ((size_t) image_read(lsp, fd, note, (ssize_t) size,
                                            (off64_t) phdr->p_offset) != size)
                        return ENOEXEC;
                }
                while (size > 0) {
                    size_t len;
                    Elf32_Word *p;

                    /* Validate the note fits in the remaining buffer before
                     * touching its name/descriptor. A malformed note (from a
                     * crafted exec image) could otherwise drive the
                     * n_namesz/n_descsz-based offsets below past the buffer.
                     */
                    if (size < sizeof note->nhdr)
                        break;

                    /* Round up in size_t: n_namesz/n_descsz are 32-bit, so "(x
                     * + 3) & ~3" would wrap a near-UINT32_MAX field to a tiny
                     * value and make a huge note pass the len <= size check
                     * below. size_t (LP64) can't wrap for a 32-bit input.
                     */
                    len = sizeof note->nhdr +
                          (((size_t) note->nhdr.n_namesz + 3) & ~(size_t) 3) +
                          (((size_t) note->nhdr.n_descsz + 3) & ~(size_t) 3);
                    if (len > size)
                        break;

                    /* memcmp, not strcmp: n_namesz == sizeof RTMUX_NOTE_NAME
                     * bounds the length but does not prove a NUL terminator in
                     * the file data, so strcmp could read past the name.
                     */
                    if (note->nhdr.n_namesz == sizeof RTMUX_NOTE_NAME &&
                        !memcmp(note->strings, RTMUX_NOTE_NAME,
                                sizeof RTMUX_NOTE_NAME)) {
                        p = (Elf32_Word *) &note
                                ->strings[(note->nhdr.n_namesz + 3) & ~3U];
                        switch (note->nhdr.n_type) {
                        case RTMUX_NT_STACK:
                            if (lsp &&
                                note->nhdr.n_descsz >= sizeof(Elf32_Word)) {
                                if (stack_request(path, *p, &lsp->stacksize))
                                    return ENOEXEC;
                                lsp->stackalloc = lsp->stacksize;
                                if ((note->nhdr.n_descsz >
                                     sizeof(Elf32_Word)) &&
                                    *(++p)) {
                                    lsp->flags |= PROC_LF_LAZYSTACK;
                                    if (stack_request(path, *p,
                                                      &lsp->stackalloc))
                                        return ENOEXEC;
                                }
                            }
                            break;

                        case RTMUX_NT_DEBUG_FULLPATH:
                            break;

                        case RTMUX_NT_DEBUG_RELOC:
                            if (fpathconf(fd, ROOT_PC_IMAGE_VADDR) != -1) {
                                /* p[i] must lie inside the descriptor. */
                                if (text_seg != -1 &&
                                    (size_t) (text_seg + 1) *
                                            sizeof(Elf32_Word) <=
                                        note->nhdr.n_descsz) {
                                    seg[text_seg].reloc = p[text_seg];
                                }
                                if (data_seg != -1 &&
                                    (size_t) (data_seg + 1) *
                                            sizeof(Elf32_Word) <=
                                        note->nhdr.n_descsz) {
                                    seg[data_seg].reloc = p[data_seg];
                                }
                            }
                            break;

                        default:
                            break;
                        }
                    }
                    note = (void *) ((char *) note + len);
                    size -= len;
                }
            } else {
                return ENOEXEC;
            }
            break;
        }

        case PT_PHDR:
            if (auxv && (aux_put(lsp, &auxv, AT_PHDR, (long) phdr->p_vaddr) ||
                         aux_put(lsp, &auxv, AT_PHENT, ehdr.e_phentsize) ||
                         aux_put(lsp, &auxv, AT_PHNUM,
                                 (long) (phdr->p_memsz / ehdr.e_phentsize))))
                return ENOEXEC;
            break;

        case PT_INTERP:
            /* At most one, read from the file range it names, not from the
             * segment memory p_vaddr points into, which need not hold it.
             */
            if (auxv) {
                if (interp ||
                    image_read_interp(lsp, fd, buffer, nhead, phdr, interp_path,
                                      sizeof interp_path) ||
                    aux_put(lsp, &auxv, AT_ENTRY, (long) ehdr.e_entry))
                    return ENOEXEC;
                interp = interp_path;
            }
            break;

        default:
            break;
        }
    }

    if (text_seg == -1 || data_seg == -1) {
        return ENOEXEC;
    }

    if (lsp) {
        if (image_read_pieces(lsp, fd, piece, npiece))
            return ENOEXEC;

        /* Drop PROT_WRITE from the segments that do not keep it. Taking a
         * written segment to PROT_EXEC is what makes its code visible to
         * instruction fetch (as_mprotect): while the process is being loaded
         * the kernel owes that fence.i, and the other harts' TLB flush, to its
         * start, once for the whole load, so no msync follows. A refused call
         * would leave the text writable: refuse the spawn.
         */
        for (i = 0; i < ehdr.e_phnum; i++) {
            if (seg[i].size != 0 && seg[i].read_in &&
                (seg[i].prot & PROT_WRITE) == 0 &&
                mprotect((void *) seg[i].addr, seg[i].size, seg[i].prot) ==
                    -1) {
                return errno;
            }
        }

        lsp->start_ip = ehdr.e_entry + (uintptr_t) base_reloc;
        root_trace(
            "elf_load: main exe start_ip=%p (e_entry=%p base_reloc=%p)\n",
            (void *) lsp->start_ip, (void *) (uintptr_t) ehdr.e_entry,
            (void *) base_reloc);
    }

    if (lsp && interp) {
        /* The interpreter's mapped PT_LOADs and their file data; its program
         * headers fit buffer.
         */
        struct interp_seg *imap;
        struct image_piece *ipiece;
        const char *iname;
        int nimap;
        struct stat interpstat;
        int fd2;

        CRASHCHECK(!auxv);

        if (seg[text_seg].reloc) {
            auxv_t *p;

            for (p = lsp->aux; p < auxv; p++) {
                switch (p->a_type) {
                case AT_ENTRY:
                case AT_PHDR:
                    p->a_un.a_ptr =
                        (char *) p->a_un.a_ptr + seg[text_seg].reloc;
                    break;
                default:
                    break;
                }
            }
        }
        if (seg[text_seg].reloc != seg[data_seg].reloc &&
            aux_put(lsp, &auxv, AT_DATA, (long) seg[data_seg].addr))
            return ENOEXEC;

        root_trace("elf_load: interp=%s\n", interp);

        /* ipc-send: roottask-fsio -> romfs,lkl-fsd,dev-nvme,pipe */
        if ((fd2 = open(interp, O_RDONLY)) == -1) {
            root_trace("elf_load: cannot open interpreter: %d\n", errno);
            return errno == EBUSY ? ETXTBSY : ELIBACC;
        }
        interpstat.st_dev = 0;
        interpstat.st_ino = 0;
        interpstat.st_size = 0;
        (void) fstat(fd2, &interpstat);

        nhead = image_read_head(lsp, fd2, buffer, sizeof buffer, &ehdr);
        if (nhead < 0 || memcmp(ehdr.e_ident, ELFMAG, SELFMAG) ||
            ehdr.e_ident[EI_DATA] != ELFDATA2LSB ||
            ehdr.e_phentsize != sizeof *phdr) {
            close(fd2);
            return ELIBBAD;
        }
        if (ehdr.e_type != ET_DYN) {
            root_log("elf_load: interpreter %s is not ET_DYN (type=%d)\n",
                     interp, ehdr.e_type);
            close(fd2);
            return ELIBBAD;
        }
        if (ehdr.e_phnum == 0 ||
            ehdr.e_phnum > sizeof(buffer) / sizeof(*phdrs) ||
            ehdr.e_phoff > (uint64_t) INT64_MAX) {
            close(fd2);
            return ELIBBAD;
        }
        phdrs = (Elf64_Phdr *) buffer;
        size = ehdr.e_phnum * sizeof(*phdrs);
        if (image_read_phdrs(lsp, fd2, buffer, (size_t) nhead, &ehdr, phdrs,
                             size)) {
            close(fd2);
            return ELIBBAD;
        }

        /* The executable's program headers and pieces are dead: work holds the
         * interpreter's records (sized for the most headers buffer holds).
         */
        imap = work;
        ipiece = (struct image_piece *) (void *) (imap + ehdr.e_phnum);
        nimap = 0;
        npiece = 0;

        base_addr = ~(uintptr_t) 0;

        /* Page-aligned high-water mark of the previously mapped PT_LOAD,
         * already in the relocated address space. Used to reject interpreters
         * whose page-rounded segment ranges overlap — MAP_FIXED below would
         * silently replace a sibling segment's pages otherwise.
         */
        uintptr_t prev_end = 0;
        for (i = 0, phdr = phdrs; i < ehdr.e_phnum; i++, phdr++) {
            void *vaddr;
            uintptr_t elf_page;
            uintptr_t seg_start;
            uintptr_t map_start;
            uintptr_t page_delta;
            uintptr_t map_size_u;
            size_t map_size;
            int copied;

            if (phdr->p_type != PT_LOAD)
                continue;
            if (validate_pt_load_policy(phdr, ELIBBAD) != EOK) {
                close(fd2);
                return ELIBBAD;
            }
            /* Empty PT_LOAD: nothing to map, advance to the next entry. */
            if (phdr->p_memsz == 0)
                continue;

            /* ELF requires p_vaddr ≡ p_offset (mod PAGESIZE). The seg_start |=
             * p_offset trick below — and the page_delta math — depend on that
             * congruence; reject violators.
             */
            if ((phdr->p_vaddr & (__PAGESIZE - 1)) !=
                (phdr->p_offset & (__PAGESIZE - 1))) {
                close(fd2);
                return ELIBBAD;
            }

            elf_page = ROUNDDOWN(phdr->p_vaddr, __PAGESIZE);
            seg_start = phdr->p_vaddr;
            if (phdr->p_flags & PF_W) {
                if (base_addr == ~(uintptr_t) 0) {
                    close(fd2);
                    return ELIBBAD;
                }
                prot = PROT_READ | PROT_WRITE;
                if (elf_addr_reloc_overflows(seg_start, base_reloc,
                                             &seg_start)) {
                    close(fd2);
                    return ELIBBAD;
                }
            } else {
                prot = PROT_READ | PROT_EXEC;
                if (base_addr != ~(uintptr_t) 0) {
                    if (elf_addr_reloc_overflows(seg_start, base_reloc,
                                                 &seg_start)) {
                        close(fd2);
                        return ELIBBAD;
                    }
                } else if (seg_start == 0) {
                    seg_start = ROUNDDOWN(CPU_LIBC_BASE, __PAGESIZE);
                    seg_start |= phdr->p_offset & (__PAGESIZE - 1);
                }
            }
            map_start = ROUNDDOWN(seg_start, __PAGESIZE);
            page_delta = seg_start - map_start;
            if (elf_addr_range_overflows(page_delta, phdr->p_memsz,
                                         &map_size_u) ||
                elf_roundup_overflows(map_size_u, __PAGESIZE, &map_size_u)) {
                close(fd2);
                return ELIBBAD;
            }
            map_size = (size_t) map_size_u;

            /* Page-rounded ranges must not overlap a sibling already mapped
             * this pass — MAP_FIXED would replace those pages and destroy bytes
             * loaded by the prior iteration. Only meaningful once base_addr is
             * known, since the first segment fixes the load bias.
             */
            if (base_addr != ~(uintptr_t) 0 && map_start < prev_end) {
                close(fd2);
                return ELIBBAD;
            }

            /* Text is shared from the file; a writable segment, or text the
             * file cannot be mapped for, gets anonymous pages with the data
             * read in, as for the main exe.
             */
            flags = base_addr != ~(uintptr_t) 0 ? MAP_FIXED : 0;
            copied = 0;
            vaddr = image_map_text(fd2, interpstat.st_size, phdr, seg_start,
                                   prot, flags);
            if (vaddr == MAP_FAILED) {
                copied = 1;
                vaddr = mmap((void *) map_start, map_size, prot | PROT_WRITE,
                             flags | MAP_ANON | MAP_PRIVATE | MAP_ELF, NOFD, 0);
            }
            if (vaddr == MAP_FAILED) {
                int orig_errno = errno;
                close(fd2);
                return (orig_errno == ENOMEM) ? ENOMEM : ELIBBAD;
            }
            if (base_addr == ~(uintptr_t) 0) {
                base_addr = (uintptr_t) vaddr;
                base_reloc = (intptr_t) ((uintptr_t) vaddr - elf_page);
                if (elf_addr_range_overflows((uintptr_t) vaddr, page_delta,
                                             &seg_start)) {
                    close(fd2);
                    return ELIBBAD;
                }
            }
            if (elf_addr_range_overflows((uintptr_t) vaddr, map_size,
                                         &prev_end)) {
                close(fd2);
                return ELIBBAD;
            }
            if (copied && phdr->p_filesz > 0) {
                if (phdr->p_filesz > (uint64_t) SSIZE_MAX ||
                    phdr->p_offset > (uint64_t) INT64_MAX) {
                    close(fd2);
                    return ELIBBAD;
                }
                ipiece[npiece].dst = (void *) seg_start;
                ipiece[npiece].len = phdr->p_filesz;
                ipiece[npiece].off = (off64_t) phdr->p_offset;
                npiece++;
            }
            imap[nimap].vaddr = vaddr;
            imap[nimap].map_size = map_size;
            imap[nimap].seg_start = seg_start;
            imap[nimap].prot = prot;
            imap[nimap].copied = copied;
            imap[nimap].phdr = i;
            nimap++;
        }

        /* Read every segment in, then drop PROT_WRITE on the text segments now
         * that their content is loaded, mirroring the main-exe path above.
         */
        if (image_read_pieces(lsp, fd2, ipiece, npiece)) {
            close(fd2);
            return ENOEXEC;
        }
        iname = strrchr(interp, '/');
        iname = iname ? iname + 1 : interp;
        for (i = 0; i < nimap; i++) {
            if (imap[i].copied && (imap[i].prot & PROT_WRITE) == 0 &&
                mprotect(imap[i].vaddr, imap[i].map_size, imap[i].prot) == -1) {
                int err = errno;

                close(fd2);
                return err;
            }
            debug_info((void *) imap[i].seg_start, phdrs + imap[i].phdr, fd2,
                       iname);
        }

        /* Sanity check: the interpreter must be self-contained (no PLT
         * imports). An ldso with JUMP_SLOT relocations would infinitely recurse
         * when lazy binding tries to resolve symbols through itself. Scan
         * PT_DYNAMIC for DT_PLTRELSZ > 0.
         */
        for (i = 0, phdr = phdrs; i < ehdr.e_phnum; i++, phdr++) {
            if (phdr->p_type == PT_DYNAMIC) {
                Elf64_Dyn *dyn =
                    (Elf64_Dyn *) (phdr->p_vaddr + (uintptr_t) base_reloc);
                for (; dyn->d_tag != DT_NULL; dyn++) {
                    if (dyn->d_tag == DT_PLTRELSZ && dyn->d_un.d_val > 0) {
                        root_log(
                            "elf_load: interpreter %s has PLT relocations"
                            " (DT_PLTRELSZ=%lu) — not self-contained!\n",
                            interp, (unsigned long) dyn->d_un.d_val);
                        close(fd2);
                        return ELIBBAD;
                    }
                }
                break;
            }
        }

        close(fd2);

        /* The interpreter's base and the DEVICE/INODE it was loaded from. */
        if (aux_put(lsp, &auxv, AT_BASE, (long) base_addr) ||
            aux_put(lsp, &auxv, AT_INTP_DEVICE, (long) interpstat.st_dev) ||
            aux_put(lsp, &auxv, AT_INTP_INODE, (long) interpstat.st_ino))
            return ENOEXEC;

        lsp->start_ip = ehdr.e_entry + (uintptr_t) base_reloc;
        root_trace(
            "elf_load: interp start_ip=%p (e_entry=%p base_reloc=%p "
            "base_addr=%p)\n",
            (void *) lsp->start_ip, (void *) (uintptr_t) ehdr.e_entry,
            (void *) base_reloc, (void *) base_addr);
    }

    /* Every image, static or dynamic, gets the page size once. */
    if (auxv) {
        if (aux_put(lsp, &auxv, AT_PAGESZ, (long) root_vm_ops.pagesize))
            return ENOEXEC;
        auxv->a_type = AT_NULL;
        auxv->a_un.a_val = 0;
    }

    debug_msg.i.type = _PROC_SPAWN;
    debug_msg.i.subtype = _PROC_SPAWN_DEBUG;
    debug_msg.i.text_addr = seg[text_seg].addr;
    debug_msg.i.text_size = seg[text_seg].size;
    debug_msg.i.text_reloc = 0;
    debug_msg.i.data_addr = seg[data_seg].addr;
    debug_msg.i.data_size = seg[data_seg].size;
    debug_msg.i.data_reloc = 0;
    if (!debug_msg.i.name[0]) {
        const char *base = strrchr(path, '/');
        base = base ? base + 1 : path;
        STRLCPY(debug_msg.i.name, base,
                sizeof(debug_msg) - offsetof(struct _proc_spawn_debug, name));
    }
    /* ipc-send: roottask-fsio -> roottask-core */
    (void) msg_send(
        VM_COID, &debug_msg.i,
        offsetof(struct _proc_spawn_debug, name) + strlen(debug_msg.i.name) + 1,
        0, 0);

    if (lsp)
        image_note(lsp->read_msgs);
    return EOK;
}
