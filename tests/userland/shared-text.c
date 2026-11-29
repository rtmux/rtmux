/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * shared-text.c — what a process's images cost in physical memory: the pages
 * resident for that process alone (DEVCTL_PROC_PAGEDATA), and whether the
 * read-only pages of its images (the executable, the dynamic linker, libc.so)
 * are the same physical pages in every process running them. Part of the leak
 * gate (`syscall_testing --killspawn`).
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <devctl.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <spawn.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/auxv.h>
#include <sys/elf.h>
#include <sys/mman.h>
#include <sys/procfs.h>
#include <sys/rtmux-core.h>
#include <sys/wait.h>
#include <unistd.h>

#include "test.h"

enum {
    ST_PAGE = 4096,
    ST_CHILDREN = 8,     /* processes running the same images at once */
    ST_MAX_PAGES = 1024, /* room for one process's read-only image pages */
    ST_MAX_MAPS = 256,
    ST_KS_BUF = 4096,

    /* The most private resident pages one child may hold beyond the pages its
     * executable's writable PT_LOAD segments span. Those segments (data and
     * bss) grow with whatever the test binary holds, so the bound leaves them
     * out and counts everything else the child holds privately. With the text
     * shared, that rest measured 247 pages on two builds whose writable
     * segments spanned 421 and 696 pages (668 and 943 private pages in all).
     * With the text copied, the read-only image pages were private too and the
     * whole count was 898. Derivation: docs/rt-budgets.md, "Image text per
     * process".
     */
    ST_PRIVATE_OVER_IMAGE_MAX = 247,
};

/* Page-status bit DEVCTL_PROC_PAGEDATA reports for a resident run (roottask's
 * MM_PG_HWMAPPED, servers/roottask/include/path-object.h).
 */
#define ST_PG_HWMAPPED 0x00400000U

/* One page of a read-only PT_LOAD: its address and the physical page behind it.
 */
struct st_page {
    uint64_t va;
    uint64_t pa;
};

/* What a child with writes on reports after them: the physical page under its
 * write probe and under one libc.so text page, before and after it made each
 * writable and stored into it, and whether it read its own store back.
 */
struct st_write {
    uint64_t probe_va, probe_before, probe_after;
    uint64_t libc_va, libc_before, libc_after;
    uint32_t probe_readback, ok;
};

#define ST_PROBE_BYTE 0x5a

/* A page of read-only image data in the executable's text segment, alone on its
 * page, for a child to make writable and store into.
 */
static const volatile unsigned char st_probe[ST_PAGE]
    __attribute__((aligned(ST_PAGE))) = {ST_PROBE_BYTE};

static uint64_t st_pa(uint64_t va)
{
    off_t pa = 0;
    size_t run;

    if (mem_offset((void *) (uintptr_t) va, NOFD, ST_PAGE, &pa, &run) != 0)
        return 0;
    return (uint64_t) pa;
}

/* AT_BASE, the dynamic linker's load address, from the vector that follows the
 * initial envp; 0 when it is missing.
 */
static uint64_t st_interp_base(void)
{
    char **ep = test_initial_envp;
    const uint64_t *av;

    if (!ep)
        return 0;
    while (*ep)
        ep++;
    for (av = (const uint64_t *) (ep + 1); av[0] != AT_NULL; av += 2)
        if (av[0] == AT_BASE)
            return av[1];
    return 0;
}

/* Add the pages of the read-only PT_LOADs of the image whose ELF header is
 * mapped at base. *libc_va gets the first text page of a shared object that is
 * not the dynamic linker: libc.so, the only other one these programs load.
 * Returns the new count, or -1 when the pages do not fit in max.
 */
static int st_add_image(uint64_t base,
                        struct st_page *pages,
                        int n,
                        int max,
                        uint64_t *libc_va)
{
    const Elf64_Ehdr *eh = (const Elf64_Ehdr *) (uintptr_t) base;
    const Elf64_Phdr *ph;
    uint64_t bias;

    if (memcmp(eh->e_ident, ELFMAG, SELFMAG) || eh->e_phentsize != sizeof *ph ||
        eh->e_phoff + (uint64_t) eh->e_phnum * sizeof *ph > ST_PAGE ||
        (eh->e_type != ET_EXEC && eh->e_type != ET_DYN))
        return n;
    ph = (const Elf64_Phdr *) (uintptr_t) (base + eh->e_phoff);
    bias = eh->e_type == ET_DYN ? base : 0;
    for (int i = 0; i < eh->e_phnum; i++) {
        uint64_t va, end;

        if (ph[i].p_type != PT_LOAD || (ph[i].p_flags & PF_W) ||
            ph[i].p_memsz == 0)
            continue;
        va = (bias + ph[i].p_vaddr) & ~(uint64_t) (ST_PAGE - 1);
        end = (bias + ph[i].p_vaddr + ph[i].p_memsz + ST_PAGE - 1) &
              ~(uint64_t) (ST_PAGE - 1);
        if (!*libc_va && eh->e_type == ET_DYN && base != st_interp_base() &&
            (ph[i].p_flags & PF_X))
            *libc_va = va;
        for (; va < end; va += ST_PAGE) {
            if (n == max)
                return -1; /* a partial list would pass as a whole one */
            pages[n].va = va;
            pages[n].pa = st_pa(va);
            n++;
        }
    }
    return n;
}

/* The read-only PT_LOAD pages of every image this process runs, each image
 * found by its ELF header at the start of a read-only mapping, with the
 * physical page behind each. A page two segments share is listed twice.
 * Returns the count, or -1 when procfs cannot say or the pages exceed max.
 */
static int st_collect(struct st_page *pages, int max, uint64_t *libc_va)
{
    static procfs_mapinfo maps[ST_MAX_MAPS];
    char path[32];
    int fd, nmaps = 0, rc, n = 0;
    uint64_t dummy = 0;

    if (!libc_va)
        libc_va = &dummy;
    *libc_va = 0;
    snprintf(path, sizeof path, "/proc/%d", (int) getpid());
    if ((fd = open(path, O_RDONLY)) < 0)
        return -1;
    rc = devctl(fd, DEVCTL_PROC_MAPINFO, maps, sizeof maps, &nmaps);
    (void) close(fd);
    if (rc != EOK || nmaps <= 0 || nmaps > ST_MAX_MAPS)
        return -1;
    for (int i = 0; i < nmaps; i++) {
        if ((maps[i].flags & (PROT_READ | PROT_WRITE)) != PROT_READ ||
            (maps[i].flags & MAP_STACK) || (maps[i].vaddr & (ST_PAGE - 1)))
            continue;
        n = st_add_image(maps[i].vaddr, pages, n, max, libc_va);
        if (n < 0)
            return -1;
    }
    return n;
}

/* Make the page at va writable, store into it, and make it read-only again. A
 * private mapping must get a page of its own for the store: report the physical
 * page before and after. For libc.so the byte stored is the one already there,
 * so a store that did reach a shared page changes nothing.
 */
static int st_write_page(uint64_t va,
                         int prot,
                         unsigned char byte,
                         uint64_t *before,
                         uint64_t *after)
{
    volatile unsigned char *p = (volatile unsigned char *) (uintptr_t) va;

    *before = st_pa(va);
    if (mprotect((void *) (uintptr_t) va, ST_PAGE, prot | PROT_WRITE) != 0)
        return -1;
    p[0] = byte;
    *after = st_pa(va);
    return mprotect((void *) (uintptr_t) va, ST_PAGE, prot);
}

static int st_write_all(int fd, const void *buf, size_t len)
{
    const char *p = buf;

    while (len > 0) {
        ssize_t n = write(fd, p, len);

        if (n <= 0)
            return -1;
        p += n;
        len -= (size_t) n;
    }
    return 0;
}

static int st_read_all(int fd, void *buf, size_t len)
{
    char *p = buf;

    while (len > 0) {
        ssize_t n = read(fd, p, len);

        if (n <= 0)
            return -1;
        p += n;
        len -= (size_t) n;
    }
    return 0;
}

static struct st_page st_child_pages[ST_MAX_PAGES];

/* Child: report the pages of its images to fd, then with writes on store into
 * its probe page and one libc.so text page and report that, then wait to be
 * killed.
 */
int shared_text_child(const char *fd_arg, const char *write_arg)
{
    int fd = atoi(fd_arg);
    uint64_t libc_va = 0;
    int32_t n = st_collect(st_child_pages, ST_MAX_PAGES, &libc_va);

    if (st_write_all(fd, &n, sizeof n) != 0 ||
        (n > 0 && st_write_all(fd, st_child_pages,
                               (size_t) n * sizeof st_child_pages[0]) != 0))
        return EXIT_FAILURE;
    if (atoi(write_arg)) {
        struct st_write w = {.probe_va = (uintptr_t) st_probe,
                             .libc_va = libc_va};
        int rc;

        rc = st_write_page(w.probe_va, PROT_READ | PROT_EXEC,
                           ST_PROBE_BYTE ^ 0xff, &w.probe_before,
                           &w.probe_after);
        w.probe_readback = st_probe[0];
        if (rc == 0 && libc_va)
            rc = st_write_page(libc_va, PROT_READ | PROT_EXEC,
                               *(volatile unsigned char *) (uintptr_t) libc_va,
                               &w.libc_before, &w.libc_after);
        w.ok = rc == 0 && libc_va != 0;
        if (st_write_all(fd, &w, sizeof w) != 0)
            return EXIT_FAILURE;
    }
    for (;;)
        pause();
}

/* Pages the writable PT_LOAD segments of the ELF at path span, or -1. */
static long st_image_writable_pages(const char *path)
{
    Elf64_Ehdr eh;
    Elf64_Phdr ph;
    long pages = 0;
    int fd = open(path, O_RDONLY);

    if (fd < 0)
        return -1;
    if (read(fd, &eh, sizeof eh) != (ssize_t) sizeof eh ||
        eh.e_phentsize != sizeof ph) {
        (void) close(fd);
        return -1;
    }
    for (unsigned i = 0; i < eh.e_phnum; i++) {
        if (lseek(fd, (off_t) (eh.e_phoff + (uint64_t) i * sizeof ph),
                  SEEK_SET) < 0 ||
            read(fd, &ph, sizeof ph) != (ssize_t) sizeof ph) {
            (void) close(fd);
            return -1;
        }
        if (ph.p_type == PT_LOAD && (ph.p_flags & PF_W) && ph.p_memsz) {
            uint64_t lo = ph.p_vaddr & ~(uint64_t) (ST_PAGE - 1);
            uint64_t hi = (ph.p_vaddr + ph.p_memsz + ST_PAGE - 1) &
                          ~(uint64_t) (ST_PAGE - 1);

            pages += (long) ((hi - lo) / ST_PAGE);
        }
    }
    (void) close(fd);
    return pages;
}

/* Pages resident for pid: all of them, and those in private (anonymous)
 * mappings, which no other process maps.
 */
static int st_resident(pid_t pid, long *total, long *private_pages)
{
    static procfs_mapinfo maps[ST_MAX_MAPS];
    char path[32];
    int fd, n = 0, rc;

    snprintf(path, sizeof path, "/proc/%d", (int) pid);
    if ((fd = open(path, O_RDONLY)) < 0)
        return -1;
    rc = devctl(fd, DEVCTL_PROC_PAGEDATA, maps, sizeof maps, &n);
    (void) close(fd);
    if (rc != EOK || n <= 0 || n > ST_MAX_MAPS)
        return -1;
    *total = *private_pages = 0;
    for (int i = 0; i < n; i++) {
        long pages = (long) (maps[i].size / ST_PAGE);

        if (!(maps[i].flags & ST_PG_HWMAPPED))
            continue;
        *total += pages;
        if (maps[i].flags & MAP_ANON)
            *private_pages += pages;
    }
    return 0;
}

static long st_free_bytes(void)
{
    char snap[ST_KS_BUF];

    return kstats_lookup("pa.free_bytes", snap, sizeof snap);
}

static int st_cmp_pa(const void *a, const void *b)
{
    uint64_t x = *(const uint64_t *) a, y = *(const uint64_t *) b;

    return x < y ? -1 : x > y;
}

static struct st_page st_self_pages[ST_MAX_PAGES];
static uint64_t st_self_pa[ST_MAX_PAGES];

/* The physical pages of pages[0..n), sorted into pa for st_count_added. */
static void st_sort_pa(const struct st_page *pages, int n, uint64_t *pa)
{
    for (int i = 0; i < n; i++)
        pa[i] = pages[i].pa;
    qsort(pa, (size_t) n, sizeof pa[0], st_cmp_pa);
}

/* The pages of pages[0..n) whose physical page is not among the sorted
 * base[0..nbase): the pages they add over the process base came from.
 */
static int st_count_added(const struct st_page *pages, int n, const uint64_t *base, int nbase)
{
    int added = 0;

    for (int i = 0; i < n; i++)
        if (!pages[i].pa || !bsearch(&pages[i].pa, base, (size_t) nbase, sizeof base[0], st_cmp_pa))
            added++;
    return added;
}

/* Spawn path as a --shared-text-child (one that stores into its text when
 * write), its pid in *pid, and read the image pages it reports into pages.
 * Returns their count, -1 for a bad report, or -2 if it did not start (*pid is
 * then -1). With rfd the report pipe is left open there, for what the child
 * sends after its pages; else it is closed.
 */
static int st_spawn_report(const char *path, int write, struct st_page *pages, pid_t *pid, int *rfd)
{
    char fdarg[16];
    char *argv[] = {"syscall_testing", "--shared-text-child", fdarg, write ? "1" : "0", NULL};
    int pfd[2];
    int32_t n = -1;

    *pid = -1;
    if (pipe(pfd) != 0)
        return -2;
    snprintf(fdarg, sizeof fdarg, "%d", pfd[1]);
    if (posix_spawn(pid, path, NULL, NULL, argv, NULL) != 0) {
        *pid = -1;
        (void) close(pfd[0]);
        (void) close(pfd[1]);
        return -2;
    }
    (void) close(pfd[1]);
    if (st_read_all(pfd[0], &n, sizeof n) != 0 || n <= 0 || n > ST_MAX_PAGES ||
        st_read_all(pfd[0], pages, (size_t) n * sizeof pages[0]) != 0)
        n = -1;
    if (rfd)
        *rfd = pfd[0];
    else
        (void) close(pfd[0]);
    return n;
}

/* Spawn ST_CHILDREN copies of this binary that stay alive together, and count
 * the text pages each adds: its read-only image pages whose physical page this
 * process (running the same images) does not have. Then check one child's
 * stores into its executable's and libc.so's text land on pages of its own.
 */
void test_shared_text(void)
{
    pid_t pids[ST_CHILDREN];
    int nself, nchild = 0, added = 0, bad_report = 0;
    long free_before, free_after, total = -1, private_pages = -1, image_rw;
    struct st_write w = {0};
    int have_write = 0;
    uint64_t own_probe, own_libc;
    char detail[200];

    nself = st_collect(st_self_pages, ST_MAX_PAGES, NULL);
    if (nself <= 0) {
        test_fail("shared text fixture",
                  nself < 0 ? "cannot list the image pages (more than ST_MAX_PAGES?)"
                            : "no image pages");
        return;
    }
    st_sort_pa(st_self_pages, nself, st_self_pa);

    free_before = st_free_bytes();
    for (int c = 0; c < ST_CHILDREN; c++) {
        int rfd, n = st_spawn_report("/bin/syscall_testing", c == ST_CHILDREN - 1, st_child_pages,
                                     &pids[c], &rfd);

        if (n == -2)
            break;
        nchild++;
        if (n < 0) {
            bad_report = 1;
        } else {
            added += st_count_added(st_child_pages, n, st_self_pa, nself);
            if (n != nself)
                bad_report = 1;
        }
        if (c == ST_CHILDREN - 1 && !bad_report && st_read_all(rfd, &w, sizeof w) == 0)
            have_write = 1;
        (void) close(rfd);
    }
    free_after = st_free_bytes();
    if (nchild > 0 && st_resident(pids[0], &total, &private_pages) != 0)
        total = private_pages = -1;
    for (int c = 0; c < nchild; c++) {
        int status;

        (void) kill(pids[c], SIGKILL);
        (void) waitpid(pids[c], &status, 0);
    }

    printf(
        "shared_text: text_pages=%d children=%d added=%d of %d (%ld.%ld%%) "
        "free_bytes_per_child=%ld resident=%ld private=%ld\n",
        nself, nchild, added, nchild * nself,
        nchild ? 100L * added / (nchild * nself) : 0L,
        nchild ? (1000L * added / (nchild * nself)) % 10 : 0L,
        nchild && free_before >= 0 && free_after >= 0
            ? (free_before - free_after) / nchild
            : -1L,
        total, private_pages);
    check(nchild == ST_CHILDREN && !bad_report,
          "shared text children report their image pages",
          bad_report ? "bad report" : "spawn failed");
    snprintf(detail, sizeof detail, "added=%d of %d", added, nchild * nself);
    check(nchild == ST_CHILDREN && !bad_report &&
              10L * added < (long) nchild * nself,
          "8 processes running the same images add under 10% of 8 x their text "
          "pages",
          detail);
    image_rw = st_image_writable_pages("/bin/syscall_testing");
    snprintf(detail, sizeof detail,
             "private=%ld image_writable=%ld resident=%ld max_over=%d",
             private_pages, image_rw, total, ST_PRIVATE_OVER_IMAGE_MAX);
    check(private_pages > 0 && image_rw > 0 &&
              private_pages - image_rw <= ST_PRIVATE_OVER_IMAGE_MAX,
          "a process holds at most 247 private pages beyond its image's data "
          "and bss",
          detail);

    /* The child's stores must land on pages of its own: never on the page this
     * process runs at the same address.
     */
    own_probe = st_pa((uintptr_t) st_probe);
    own_libc = have_write ? st_pa(w.libc_va) : 0;
    if (have_write)
        printf(
            "shared_text: write probe pa %#lx->%#lx (own %#lx) readback %#x, "
            "libc pa %#lx->%#lx (own %#lx)\n",
            (unsigned long) w.probe_before, (unsigned long) w.probe_after,
            (unsigned long) own_probe, (unsigned) w.probe_readback,
            (unsigned long) w.libc_before, (unsigned long) w.libc_after,
            (unsigned long) own_libc);
    snprintf(detail, sizeof detail, "report=%d ok=%u readback=%#x own=%#x",
             have_write, w.ok, w.probe_readback, (unsigned) st_probe[0]);
    check(have_write && w.ok && w.probe_readback == (ST_PROBE_BYTE ^ 0xff) &&
              st_probe[0] == ST_PROBE_BYTE && w.probe_after &&
              w.probe_after != own_probe,
          "a store into made-writable executable text stays in the storing "
          "process",
          detail);
    snprintf(detail, sizeof detail, "pa %#lx own %#lx",
             (unsigned long) w.libc_after, (unsigned long) own_libc);
    check(have_write && w.ok && w.libc_after && w.libc_after != own_libc,
          "a store into made-writable libc.so text lands on a page of its own",
          detail);
}

/* The suite on the /usr romfs (syscall-testing-disk). */
#define ST_DISK_IMAGE "/usr/bin/syscall_testing"

static struct st_page st_disk_pages[2][ST_MAX_PAGES];

/* Spawn two children of the copy of this binary on the /usr romfs and count the
 * text pages the second adds over the first: romfs answers roottask's mmap, so
 * an image run from a disk shares its text like one run from the boot cpio.
 * Skipped where /usr holds no copy (every mode but syscall-testing-disk).
 */
void test_shared_text_disk(void)
{
    pid_t pids[2];
    int n[2] = {-1, -1};
    int nchild = 0, added;
    char detail[120];

    if (access(ST_DISK_IMAGE, X_OK) != 0) {
        test_skip("shared text of a romfs image", "no " ST_DISK_IMAGE);
        return;
    }
    for (int c = 0; c < 2; c++) {
        n[c] = st_spawn_report(ST_DISK_IMAGE, 0, st_disk_pages[c], &pids[c], NULL);
        if (n[c] == -2) {
            n[c] = -1;
            break;
        }
        nchild++;
    }
    for (int c = 0; c < nchild; c++) {
        int status;

        (void) kill(pids[c], SIGKILL);
        (void) waitpid(pids[c], &status, 0);
    }
    if (nchild != 2 || n[0] <= 0 || n[1] != n[0]) {
        snprintf(detail, sizeof detail, "children=%d pages=%d,%d", nchild, n[0], n[1]);
        test_fail("shared text of a romfs image", detail);
        return;
    }
    /* Here st_self_pa holds the first child's pages: the second's base. */
    st_sort_pa(st_disk_pages[0], n[0], st_self_pa);
    added = st_count_added(st_disk_pages[1], n[1], st_self_pa, n[0]);
    printf("shared_text_disk: text_pages=%d added=%d\n", n[0], added);
    snprintf(detail, sizeof detail, "added=%d of %d", added, n[1]);
    check(10L * added < (long) n[1],
          "a second process running a romfs image adds under 10% of its text "
          "pages",
          detail);
}
