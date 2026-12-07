/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/* pte_partial_map: a MAP that fails part of the way reports its progress, and
 * leaves the address space as it found it.
 *
 * A CONFIG_DEBUG_INJECT kernel can make that failure happen on demand, in the
 * two ways cpu_pte_manipulate can fail after it has mapped some pages:
 *
 * - EEXIST: /bin/inject pte-superpage turns one empty 2 MiB slot of this
 *   process's page table into a 2 MiB leaf, and a mapping that runs from the
 *   pages below it into the slot must fail without mapping anything inside the
 *   slot or leaving the pages below it behind.
 * - ENOMEM: /bin/inject fail-pte-map makes the next mapping of more than a few
 *   pages run dry after that many.
 *
 * In both, the failed call must say how far it got (/bin/inject manip-partial):
 * roottask's pte_map unmaps what a failed MAP already mapped, and can only do
 * so if it is told. Afterwards no page of the failed mapping may be left in the
 * page table, and the same range must map and work. Without the injection
 * call the case is skipped.
 */

#include <devctl.h>
#include <devctl/proc.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <spawn.h>
#include <stdbool.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/procfs.h>
#include <sys/procmsg.h>
#include <sys/select.h>
#include <sys/rtmux-core.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "test.h"

#define PTP_PAGE 4096UL
#define PTP_SLOT (2UL * 1024 * 1024)
#define PTP_BELOW 8UL /* pages of the mapping below the superpage */
#define PTP_ABOVE 2UL /* pages of it inside the superpage */
#define PTP_TRIES 12

extern int sticky_range_start(void);
extern void sticky_range_stop(void);
extern void sticky_range_size(size_t bytes);
extern void sticky_range_version(int version);

static char ptp_pid[24];
static pid_t zero_helper_pid;
static int zero_to = -1, zero_from = -1;
static void (*zero_old_sigpipe)(int);

/* Start before arming so the status query cannot itself spawn a process. */
static int zero_helper_start(void)
{
    int in[2], out[2], rc;
    posix_spawn_file_actions_t fa;
    char *argv[] = {"inject", "serve", NULL};

    if (pipe(in) != 0)
        return -1;
    if (pipe(out) != 0) {
        close(in[0]);
        close(in[1]);
        return -1;
    }
    if (in[0] <= 2 || in[1] <= 2 || out[0] <= 2 || out[1] <= 2) {
        close(in[0]);
        close(in[1]);
        close(out[0]);
        close(out[1]);
        return -1;
    }
    (void) fcntl(in[1], F_SETFD, FD_CLOEXEC);
    (void) fcntl(out[0], F_SETFD, FD_CLOEXEC);
    rc = posix_spawn_file_actions_init(&fa);
    if (!rc) {
        rc = posix_spawn_file_actions_adddup2(&fa, in[0], 0);
        if (!rc)
            rc = posix_spawn_file_actions_adddup2(&fa, out[1], 1);
        if (!rc)
            rc = posix_spawn_file_actions_addclose(&fa, in[0]);
        if (!rc)
            rc = posix_spawn_file_actions_addclose(&fa, in[1]);
        if (!rc)
            rc = posix_spawn_file_actions_addclose(&fa, out[0]);
        if (!rc)
            rc = posix_spawn_file_actions_addclose(&fa, out[1]);
        if (!rc)
            rc = posix_spawn(&zero_helper_pid, "/bin/inject", &fa, NULL, argv,
                             NULL);
        posix_spawn_file_actions_destroy(&fa);
    }
    close(in[0]);
    close(out[1]);
    if (rc) {
        close(in[1]);
        close(out[0]);
        return -1;
    }
    zero_to = in[1];
    zero_from = out[0];
    zero_old_sigpipe = signal(SIGPIPE, SIG_IGN);
    if (zero_old_sigpipe == SIG_ERR || zero_from >= FD_SETSIZE) {
        close(zero_to);
        close(zero_from);
        (void) kill(zero_helper_pid, SIGKILL);
        (void) waitpid(zero_helper_pid, NULL, 0);
        if (zero_old_sigpipe != SIG_ERR)
            (void) signal(SIGPIPE, zero_old_sigpipe);
        return -1;
    }
    return 0;
}

static int zero_helper_cmd(const char *command)
{
    char line[64], c, *end;
    long status;
    size_t n = 0, len = strlen(command);

    if (write(zero_to, command, len) != (ssize_t) len ||
        write(zero_to, "\n", 1) != 1) {
        (void) kill(zero_helper_pid, SIGKILL);
        return -1;
    }
    while (n + 1 < sizeof line) {
        fd_set fds;
        struct timeval timeout = {.tv_sec = 10, .tv_usec = 0};

        FD_ZERO(&fds);
        FD_SET(zero_from, &fds);
        if (select(zero_from + 1, &fds, NULL, NULL, &timeout) != 1 ||
            read(zero_from, &c, 1) != 1)
            break;
        if (c == '\n') {
            line[n] = '\0';
            errno = 0;
            status = strtol(line, &end, 10);
            if (errno || end == line || *end || status < 0 || status > 255)
                return -1;
            return (int) status;
        }
        line[n++] = c;
    }
    (void) kill(zero_helper_pid, SIGKILL);
    return -1;
}

static void zero_helper_stop(void)
{
    if (zero_helper_cmd("fail-kpage-zero 0") != 0)
        check(inject_run("fail-kpage-zero", "0", NULL) == 0,
              "page zero injection cleanup", "cannot disarm injection");
    close(zero_to);
    close(zero_from);
    (void) waitpid(zero_helper_pid, NULL, 0);
    zero_to = zero_from = -1;
    if (zero_old_sigpipe != SIG_ERR)
        (void) signal(SIGPIPE, zero_old_sigpipe);
}

static int ptp_inject(const char *op, uintptr_t va)
{
    char arg[24];

    snprintf(arg, sizeof arg, "%#lx", (unsigned long) va);
    return inject_run(op, ptp_pid, arg);
}

/* Whether the page table holds a leaf at va: 1, 0, or -1 if the probe failed. */
static int ptp_mapped(uintptr_t va)
{
    int rc = ptp_inject("pte-probe", va);

    return rc == 0 ? 0 : rc == 3 ? 1 : -1;
}

/* Check that the first and last of n pages from lo are out of the page table;
 * each probe is a process, so not every page.
 */
static void ptp_check_unmapped(uintptr_t lo, unsigned n, const char *name)
{
    check(ptp_mapped(lo) == 0 && ptp_mapped(lo + (n - 1) * PTP_PAGE) == 0, name,
          "a page of the failed mapping is still in the page table");
}

/* Whether the pages below slot are free: a hint mapping that lands exactly
 * there, given back at once. It does not touch the slot, whose table an
 * ordinary mapping would create, so the slot stays empty for the injection.
 */
static int ptp_below_free(uintptr_t slot)
{
    uintptr_t lo = slot - PTP_BELOW * PTP_PAGE;
    size_t len = PTP_BELOW * PTP_PAGE;
    void *p = mmap((void *) lo, len, PROT_READ | PROT_WRITE,
                   MAP_PRIVATE | MAP_ANON, -1, 0);

    if (p == MAP_FAILED)
        return 0;
    (void) munmap(p, len);
    return (uintptr_t) p == lo;
}

/* A mapping that runs dry after two pages: ENOMEM, with the two pages reported
 * and none of the range left, and the same mapping works afterwards.
 */
static void ptp_enomem_midway(void)
{
    const size_t len = 8 * PTP_PAGE;
    char arm[24];
    void *at;
    void *m;
    int err;

    /* A range that is free now stays free: nothing else maps in this process.
     * It lies in one 2 MiB region, so the MAP is one kernel call, the one
     * manip-partial reports.
     */
    const size_t mib2 = (size_t) 2 << 20;
    char *room =
        mmap(NULL, len + mib2, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON,
             -1, 0);
    if (room == MAP_FAILED) {
        test_fail("pte_partial_map fixture", strerror(errno));
        return;
    }
    (void) munmap(room, len + mib2);
    at = room;
    if (((uintptr_t) at ^ ((uintptr_t) at + len - 1)) & ~(mib2 - 1))
        at = (void *) (((uintptr_t) at + mib2 - 1) & ~(mib2 - 1));
    /* Two pages, only for the MAP that starts at this range. */
    snprintf(arm, sizeof arm, "%#lx", (unsigned long) at | 2);

    if (inject_run("fail-pte-map", ptp_pid, arm) != 0) {
        test_fail("pte_partial_map fixture", "fail-pte-map refused");
        return;
    }
    long before = kstats_value("vm.rollback_pages");
    errno = 0;
    m = mmap(at, len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    err = errno;
    check(before >= 0 && kstats_value("vm.rollback_pages") == before + 2,
          "pte_map rolled back exactly two pages", "successful rollback count");
    check(m == MAP_FAILED && err == ENOMEM, "pte_partial_map ENOMEM midway fails",
          "a MAP that runs dry must fail with ENOMEM");
    check(inject_run("alloc-status", NULL, NULL) == 0,
          "pte_partial_map ENOMEM was injected", "the armed failure was not taken");
    check(inject_run("manip-partial", "2", NULL) == 0,
          "pte_partial_map reports the pages done",
          "the failed MAP must say it mapped the two pages before it ran dry");
    if (m != MAP_FAILED)
        (void) munmap(m, len);
    ptp_check_unmapped((uintptr_t) at, 8, "pte_partial_map ENOMEM leaves no page");
    m = mmap(at, len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    check(m == at, "pte_partial_map maps after ENOMEM",
          "the same mapping must work once the failure is gone");
    if (m != MAP_FAILED) {
        ((volatile unsigned char *) m)[len - 1] = 7;
        (void) munmap(m, len);
    }
}


/* The first of bytes [from, to) of p that does not read as c, through
 * volatile loads, or to if they all do.
 */
static size_t range_not_byte(const void *p, size_t from, size_t to, int c)
{
    for (size_t i = from; i < to; i++)
        if (((const volatile unsigned char *) p)[i] != (unsigned char) c)
            return i;
    return to;
}

/* Whether bytes [from, to) of p read as zero, through volatile loads. */
static bool range_is_zero(const void *p, size_t from, size_t to)
{
    return range_not_byte(p, from, to, 0) == to;
}
/* An uncached RAM mapping must not expose a page whose zero failed. */
static void ptp_zero_failure(void)
{
    const size_t len = 128 * 1024;
    void *at, *m;
    int err;
    char arm[64];

    at = mmap(NULL, len, PROT_READ | PROT_WRITE | PROT_NOCACHE,
              MAP_PRIVATE | MAP_ANON, -1, 0);
    if (at == MAP_FAILED) {
        test_fail("page zero failure fixture", strerror(errno));
        return;
    }
    memset(at, 0xa5, len);
    (void) munmap(at, len);
    snprintf(arm, sizeof arm, "fail-kpage-zero %s 1", ptp_pid);
    if (zero_helper_cmd(arm) != 0) {
        test_fail("page zero failure fixture", "injection refused");
        return;
    }
    errno = 0;
    m = mmap(at, len, PROT_READ | PROT_WRITE | PROT_NOCACHE,
             MAP_PRIVATE | MAP_ANON | MAP_FIXED, -1, 0);
    err = errno;
    check(m == MAP_FAILED && err == EIO, "uncached page zero failure",
          "mapping must fail with EIO");
    check(zero_helper_cmd("kpage-zero-failed") == 0,
          "uncached zero failure was injected", "failure was not consumed");
    check(zero_helper_cmd("fail-kpage-zero 0") == 0,
          "uncached zero injection disarmed", "disarm failed");
    if (m != MAP_FAILED)
        (void) munmap(m, len);
    bool unmapped = true;
    for (size_t off = 0; off < len; off += PTP_PAGE)
        if (ptp_mapped((uintptr_t) at + off) != 0)
            unmapped = false;
    check(unmapped, "failed zero leaves no mapping",
          "a page remains mapped or the probe failed");
    m = mmap(at, len, PROT_READ | PROT_WRITE | PROT_NOCACHE,
             MAP_PRIVATE | MAP_ANON | MAP_FIXED, -1, 0);
    check(m == at, "uncached mapping retries after zero failure",
          "same range must map after the failure");
    if (m != MAP_FAILED) {
        bool zero = range_is_zero(m, 0, len);
        check(zero, "uncached retry is zeroed", "retry exposed nonzero data");
        (void) munmap(m, len);
    }
}

/* A partial file-backed MAP_ELF page must not be mapped if zeroing fails. */
static void ptp_file_zero_failure(void)
{
    enum { FILE_BYTES = 31 };
    unsigned char expected[FILE_BYTES];
    void *at, *m;
    int fd, err;
    char arm[64];

    fd = open("/sbin/init", O_RDONLY);
    if (fd < 0 || read(fd, expected, sizeof expected) != sizeof expected) {
        test_fail("file page zero failure fixture", "cannot read fixture");
        if (fd >= 0)
            (void) close(fd);
        return;
    }
    at = mmap(NULL, PTP_PAGE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON,
              -1, 0);
    if (at == MAP_FAILED) {
        test_fail("file page zero failure fixture", strerror(errno));
        (void) close(fd);
        return;
    }
    memset(at, 0xa5, PTP_PAGE);
    (void) munmap(at, PTP_PAGE);
    snprintf(arm, sizeof arm, "fail-kpage-zero %s", ptp_pid);
    if (zero_helper_cmd(arm) != 0) {
        test_fail("file page zero failure fixture", "injection refused");
        (void) close(fd);
        return;
    }
    errno = 0;
    m = mmap(at, FILE_BYTES, PROT_READ, MAP_PRIVATE | MAP_FIXED | MAP_ELF, fd,
             0);
    err = errno;
    check(m == MAP_FAILED && err == EIO, "file page zero failure",
          "mapping must fail with EIO");
    check(zero_helper_cmd("kpage-zero-failed") == 0,
          "file zero failure was injected", "failure was not consumed");
    check(zero_helper_cmd("fail-kpage-zero 0") == 0,
          "file zero injection disarmed", "disarm failed");
    if (m != MAP_FAILED)
        (void) munmap(m, PTP_PAGE);
    ptp_check_unmapped((uintptr_t) at, 1, "failed file zero leaves no mapping");
    m = mmap(at, FILE_BYTES, PROT_READ, MAP_PRIVATE | MAP_FIXED | MAP_ELF, fd,
             0);
    check(m == at, "file mapping retries after zero failure", "retry must map");
    if (m != MAP_FAILED) {
        bool zero = range_is_zero(m, FILE_BYTES, PTP_PAGE);
        check(memcmp(m, expected, FILE_BYTES) == 0 && zero,
              "file retry preserves data and zeroes BSS", "wrong bytes or BSS");
        (void) munmap(m, PTP_PAGE);
    }
    (void) close(fd);
}

/* Invalidate an existing short file page, then query it twice. This tests the
 * VI_INIT failure path without replacing the mapping between attempts. */
static void ptp_offset_zero_failure(void)
{
    /* These test executables are not running in pte-partial mode: invalidate
     * must not discard pages from init or another live service. */
    static const char *const files[] = {
        "/bin/setuid-probe-plain", "/bin/setuid-probe", "/bin/setgid-probe"};
    struct stat st;
    off_t file_off, pa;
    size_t tail, contig;
    unsigned char expected[PTP_PAGE];
    char arm[64];
    void *m;
    int fd = -1, rc, err;

    for (size_t i = 0; i < sizeof files / sizeof files[0]; ++i) {
        fd = open(files[i], O_RDONLY);
        if (fd >= 0 && fstat(fd, &st) == 0 && st.st_size > 0 &&
            (st.st_size % (off_t) PTP_PAGE) != 0)
            break;
        if (fd >= 0)
            (void) close(fd);
        fd = -1;
    }
    if (fd < 0) {
        test_fail("mem_offset zero failure fixture", "no short file page");
        return;
    }
    tail = (size_t) (st.st_size % (off_t) PTP_PAGE);
    file_off = st.st_size - (off_t) tail;
    if (pread(fd, expected, tail, file_off) != (ssize_t) tail) {
        test_fail("mem_offset zero failure fixture", "cannot read file tail");
        (void) close(fd);
        return;
    }
    m = mmap(NULL, PTP_PAGE, PROT_READ, MAP_SHARED, fd, file_off);
    if (m == MAP_FAILED || msync(m, PTP_PAGE, MS_INVALIDATE) != 0) {
        test_fail("mem_offset zero failure fixture",
                  "map or invalidate failed");
        if (m != MAP_FAILED)
            (void) munmap(m, PTP_PAGE);
        (void) close(fd);
        return;
    }
    snprintf(arm, sizeof arm, "fail-kpage-zero %s", ptp_pid);
    if (zero_helper_cmd(arm) != 0) {
        test_fail("mem_offset zero failure fixture", "injection refused");
        goto out;
    }
    errno = 0;
    rc = mem_offset(m, NOFD, PTP_PAGE, &pa, &contig);
    err = errno;
    check(rc == -1 && err == EACCES, "mem_offset fails closed on zero error",
          "query returned a physical address or the wrong error");
    check(zero_helper_cmd("kpage-zero-failed") == 0,
          "mem_offset zero failure was injected", "failure was not consumed");
    check(zero_helper_cmd("fail-kpage-zero 0") == 0,
          "mem_offset zero injection disarmed", "disarm failed");
    rc = mem_offset(m, NOFD, PTP_PAGE, &pa, &contig);
    check(rc == 0 && contig >= PTP_PAGE, "mem_offset retries same mapping",
          "retry failed or returned a short physical run");
    if (rc == 0) {
        bool zero = range_is_zero(m, tail, PTP_PAGE);
        check(memcmp(m, expected, tail) == 0 && zero,
              "mem_offset retry initializes file tail",
              "wrong file bytes or tail");
    }
out:
    (void) munmap(m, PTP_PAGE);
    (void) close(fd);
}

/* Each alias has a different object range. Invalidating one must only touch
 * the intersection in the other alias, never its neighboring mapping. */
static void ptp_msync_alias_ranges(void)
{
    const size_t page = PTP_PAGE;
    int fd = sticky_range_start();
    void *long_map = MAP_FAILED, *slot = MAP_FAILED, *short_map = MAP_FAILED;
    void *disjoint = MAP_FAILED;
    struct stat st;
    off_t pa;
    size_t run;

    if (fd < 0 || fstat(fd, &st) != 0 || st.st_size < (off_t) (4 * page))
        goto fail;
    long_map = mmap(NULL, 3 * page, PROT_READ, MAP_SHARED, fd, 0);
    disjoint = mmap(NULL, page, PROT_READ, MAP_SHARED, fd, (off_t) (3 * page));
    slot = mmap(NULL, 2 * page, PROT_READ | PROT_WRITE,
                MAP_PRIVATE | MAP_ANON, -1, 0);
    if (long_map == MAP_FAILED || disjoint == MAP_FAILED || slot == MAP_FAILED)
        goto fail;
    short_map = mmap(slot, page, PROT_READ, MAP_SHARED | MAP_FIXED, fd,
                     (off_t) page);
    if (short_map != slot)
        goto fail;
    ((volatile unsigned char *) slot)[page] = 0x5a;
    if (ptp_mapped((uintptr_t) long_map) != 1 ||
        ptp_mapped((uintptr_t) long_map + page) != 1 ||
        ptp_mapped((uintptr_t) long_map + 2 * page) != 1 ||
        ptp_mapped((uintptr_t) short_map) != 1 ||
        ptp_mapped((uintptr_t) disjoint) != 1)
        goto fail;
    if (msync(short_map, page, MS_INVALIDATE) != 0)
        goto fail;
    check(ptp_mapped((uintptr_t) long_map + page) == 0,
          "msync invalidates contained alias range",
          "the overlapping page in the longer alias remains mapped");
    check(ptp_mapped((uintptr_t) short_map) == 0 &&
              ptp_mapped((uintptr_t) long_map) == 1 &&
              ptp_mapped((uintptr_t) long_map + 2 * page) == 1,
          "msync leaves nonoverlapping alias pages intact",
          "an overlapping page remained mapped or an unrelated page was removed");
    check(ptp_mapped((uintptr_t) disjoint) == 1,
          "msync leaves disjoint alias intact",
          "invalidation crossed the object-range boundary");
    /* Reinitialize the short alias and remap the long alias before testing
     * the opposite intersection. A lookup alone need not restore every PTE. */
    if (mem_offset(short_map, NOFD, page, &pa, &run) != 0 ||
        mmap(long_map, 3 * page, PROT_READ, MAP_SHARED | MAP_FIXED, fd, 0) !=
            long_map)
        goto fail;
    if (ptp_mapped((uintptr_t) short_map) != 1 ||
        ptp_mapped((uintptr_t) long_map + page) != 1)
        goto fail;
    if (msync(long_map, 3 * page, MS_INVALIDATE) != 0)
        goto fail;
    check(ptp_mapped((uintptr_t) slot + page) == 1,
          "msync leaves adjacent mapping intact",
          "invalidation extended beyond the shorter alias");
    check(ptp_mapped((uintptr_t) short_map) == 0 &&
              ptp_mapped((uintptr_t) disjoint) == 1,
          "msync invalidates only overlapping aliases",
          "short alias stayed mapped or disjoint alias was invalidated");
    check(ptp_mapped((uintptr_t) long_map) == 0 &&
              ptp_mapped((uintptr_t) long_map + page) == 0 &&
              ptp_mapped((uintptr_t) long_map + 2 * page) == 0,
          "msync invalidates its full range", "a sync page remained mapped");
    goto out;
fail:
    test_fail("msync alias range fixture", "file, mapping or PTE setup failed");
out:
    if (slot != MAP_FAILED)
        (void) munmap(slot, 2 * page);
    if (long_map != MAP_FAILED)
        (void) munmap(long_map, 3 * page);
    if (disjoint != MAP_FAILED)
        (void) munmap(disjoint, page);
    if (fd >= 0)
        (void) close(fd);
    sticky_range_stop();
}

/* A physical-address query of a page that must be initialized first (here a
 * short file page whose object page msync(MS_INVALIDATE) discarded) reads the
 * page while the address space is write locked, and must then report the frame
 * the mapping shows: the query looks the mapping up and walks it again after
 * the read. A frame is checked by its bytes through a MAP_PHYS mapping of the
 * reported address, against a version byte the file server changes between
 * reads, and against a second mapping of the same page.
 */
#define VI_FILE_BYTES (PTP_PAGE + 100) /* the second page is short */

/* Map the file (VI_FILE_BYTES long) twice, discard its second object page,
 * have the server answer the next read with version, and query that page.
 * Returns NULL when every check passes, else what failed.
 */
static const char *vi_invalidated_query(int fd, int version)
{
    volatile unsigned char *a = MAP_FAILED, *b = MAP_FAILED,
                           *phys = MAP_FAILED;
    const unsigned char *p;
    const char *why = NULL;
    off_t pa, pb;
    size_t contig;

    a = mmap(NULL, 2 * PTP_PAGE, PROT_READ, MAP_SHARED, fd, 0);
    b = mmap(NULL, PTP_PAGE, PROT_READ, MAP_SHARED, fd, PTP_PAGE);
    if (a == MAP_FAILED || b == MAP_FAILED) {
        why = "file mapping failed";
        goto out;
    }
    sticky_range_version(version);
    if (msync((void *) b, PTP_PAGE, MS_INVALIDATE) != 0) {
        why = "invalidate failed";
        goto out;
    }
    if (mem_offset((const void *) (a + PTP_PAGE), NOFD, PTP_PAGE, &pa,
                   &contig) != 0 ||
        contig < PTP_PAGE) {
        why = "query of the invalidated page failed";
        goto out;
    }
    if (pa & (off_t) (PTP_PAGE - 1)) {
        why = "query reported an unaligned frame";
        goto out;
    }
    p = (const unsigned char *) (a + PTP_PAGE);
    if (p[0] != version || p[VI_FILE_BYTES - PTP_PAGE - 1] != version ||
        !range_is_zero(p, VI_FILE_BYTES - PTP_PAGE, PTP_PAGE)) {
        why = "page does not hold the version read last";
        goto out;
    }
    if (mem_offset((const void *) b, NOFD, PTP_PAGE, &pb, &contig) != 0 ||
        pb != pa) {
        why = "the second mapping reports another frame";
        goto out;
    }
    phys = mmap(NULL, PTP_PAGE, PROT_READ, MAP_PHYS | MAP_SHARED, NOFD, pa);
    if (phys == MAP_FAILED)
        why = "cannot map the reported frame";
    else if (phys[0] != version ||
             phys[VI_FILE_BYTES - PTP_PAGE - 1] != version ||
             phys[VI_FILE_BYTES - PTP_PAGE] != 0)
        why = "reported frame does not hold the page";
out:
    if (phys != MAP_FAILED)
        (void) munmap((void *) phys, PTP_PAGE);
    if (b != MAP_FAILED)
        (void) munmap((void *) b, PTP_PAGE);
    if (a != MAP_FAILED)
        (void) munmap((void *) a, 2 * PTP_PAGE);
    return why;
}

/* The concurrent case: one thread makes and queries invalidated pages while
 * another maps, protects, queries and unmaps anonymous memory and invalidates
 * and queries the first page of the same file, so the queries that trade their
 * read lock for the write lock meet writers and readers of the same address
 * space and object. A stop that does not come in time is taken as a deadlock.
 */
#define VI_ROUNDS 8
#define VI_WAIT_MS 90000

struct vi_race {
    int fd;
    atomic_int done;  /* the querier finished */
    atomic_int mdone; /* the mapper finished */
    atomic_int rounds; /* querier rounds made */
    atomic_int ops;   /* mapper rounds made */
    const char *why;  /* querier's first failure */
    const char *mwhy; /* mapper's first failure */
};

static void *vi_querier(void *arg)
{
    struct vi_race *r = arg;

    /* Start once the mapper is running, so the rounds overlap it. */
    for (int i = 0; i < VI_WAIT_MS / 100 && !atomic_load(&r->ops) &&
                    !atomic_load(&r->mdone);
         i++)
        sleep_ms(50);
    for (int i = 0; i < VI_ROUNDS && !r->why; i++) {
        r->why = vi_invalidated_query(r->fd, 'C' + i);
        atomic_fetch_add(&r->rounds, 1);
    }
    atomic_store(&r->done, 1);
    return NULL;
}

static void *vi_mapper(void *arg)
{
    struct vi_race *r = arg;
    off_t pa;
    size_t contig;

    while (!atomic_load(&r->done) && !r->mwhy) {
        volatile unsigned char *p =
            mmap(NULL, 4 * PTP_PAGE, PROT_READ | PROT_WRITE,
                 MAP_PRIVATE | MAP_ANON, -1, 0);
        void *f;

        if (p == MAP_FAILED) {
            r->mwhy = "anonymous mapping failed";
            break;
        }
        p[0] = 1;
        if (mprotect((void *) p, PTP_PAGE, PROT_READ) != 0 ||
            mem_offset((const void *) (p + PTP_PAGE), NOFD, PTP_PAGE, &pa,
                       &contig) != 0)
            r->mwhy = "anonymous protect or query failed";
        (void) munmap((void *) p, 4 * PTP_PAGE);
        f = mmap(NULL, PTP_PAGE, PROT_READ, MAP_SHARED, r->fd, 0);
        if (f == MAP_FAILED) {
            r->mwhy = "shared file mapping failed";
            break;
        }
        if (!r->mwhy && (msync(f, PTP_PAGE, MS_INVALIDATE) != 0 ||
                         mem_offset(f, NOFD, PTP_PAGE, &pa, &contig) != 0))
            r->mwhy = "shared file page query failed";
        (void) munmap(f, PTP_PAGE);
        atomic_fetch_add(&r->ops, 1);
    }
    atomic_store(&r->mdone, 1);
    return NULL;
}

/* Returns 0 when the threads may still be running (a deadlock): the caller
 * must then leave the file and its server alone. The state is static for the
 * same reason. */
static int ptp_offset_race(int fd)
{
    static struct vi_race r;
    pthread_t q, m;
    char why[160];
    int waited = 0, q_started = 1;

    r = (struct vi_race){.fd = fd};

    if (pthread_create(&m, NULL, vi_mapper, &r) != 0) {
        test_fail("mem_offset race fixture", "pthread_create");
        return 1;
    }
    if (pthread_create(&q, NULL, vi_querier, &r) != 0) {
        /* The mapper stops at its next round: wait for it as below. */
        r.why = "querier pthread_create failed";
        atomic_store(&r.done, 1);
        q_started = 0;
    }
    while (!(atomic_load(&r.done) && atomic_load(&r.mdone)) &&
           waited < VI_WAIT_MS) {
        sleep_ms(50);
        waited += 50;
    }
    if (!(atomic_load(&r.done) && atomic_load(&r.mdone))) {
        /* The threads are stuck in roottask: they cannot be joined, and the
         * process may not get much further. */
        snprintf(why, sizeof why,
                 "no progress in %d ms: %d query rounds, %d mapper rounds",
                 VI_WAIT_MS, atomic_load(&r.rounds), atomic_load(&r.ops));
        test_fail("mem_offset races mappings without deadlock", why);
        return 0;
    }
    if (q_started)
        (void) pthread_join(q, NULL);
    (void) pthread_join(m, NULL);
    printf("  note  %d query rounds, %d mapper rounds\n",
           atomic_load(&r.rounds), atomic_load(&r.ops));
    check(1, "mem_offset races mappings without deadlock", "");
    check(!r.why && atomic_load(&r.rounds) == VI_ROUNDS,
          "mem_offset race reports the mapping's frames",
          r.why ? r.why : "rounds missing");
    check(!r.mwhy && atomic_load(&r.ops) > 0, "mem_offset race mapper",
          r.mwhy ? r.mwhy : "the mapper made no round");
    return 1;
}

/* Start the range server with a file of size bytes (0: its default), and map
 * its first page into *keep, which holds the server's connection to the end
 * (as in ptp_offset_reinit), with the object page discarded so that the next
 * mapping initializes it. Returns the file, or -1 with nothing left to undo
 * but sticky_range_stop.
 */
static int elf_file_start(size_t size, void **keep)
{
    int fd = sticky_range_start();

    *keep = MAP_FAILED;
    if (size)
        sticky_range_size(size);
    if (fd >= 0)
        *keep = mmap(NULL, PTP_PAGE, PROT_READ, MAP_SHARED, fd, 0);
    if (*keep != MAP_FAILED && msync(*keep, PTP_PAGE, MS_INVALIDATE) == 0)
        return fd;
    if (*keep != MAP_FAILED)
        (void) munmap(*keep, PTP_PAGE);
    *keep = MAP_FAILED;
    if (fd >= 0)
        (void) close(fd);
    return -1;
}

static void elf_file_stop(int fd, void *keep)
{
    if (keep != MAP_FAILED)
        (void) munmap(keep, PTP_PAGE);
    if (fd >= 0)
        (void) close(fd);
    sticky_range_stop();
}

/* A private MAP_ELF mapping whose file size ends inside a page zeroes that
 * page's tail in its own copy only. When it is the mapping that initializes the
 * file's object page, that page is shared with every other mapping of the file,
 * which must still read the file's bytes there.
 */
static void ptp_elf_shared_tail(void)
{
    enum { FILE_BYTES = 31 };
    void *keep, *at = MAP_FAILED;
    int fd = elf_file_start(0, &keep);
    unsigned char *priv = MAP_FAILED, *shared = MAP_FAILED;

    if (fd >= 0)
        at = mmap(NULL, PTP_PAGE, PROT_READ | PROT_WRITE,
                  MAP_PRIVATE | MAP_ANON, -1, 0);
    if (at == MAP_FAILED) {
        test_fail("ELF tail fixture", "no file server, map or invalidate");
        goto out;
    }
    /* keep's page is discarded, and keep is not read again: the private
     * mapping initializes the object page. */
    priv = mmap(at, FILE_BYTES, PROT_READ, MAP_PRIVATE | MAP_FIXED | MAP_ELF,
                fd, 0);
    if (priv == MAP_FAILED) {
        test_fail("ELF tail fixture", strerror(errno));
        goto out;
    }
    check(range_not_byte(priv, 0, FILE_BYTES, 'A') == FILE_BYTES &&
              range_is_zero(priv, FILE_BYTES, PTP_PAGE),
          "private ELF page holds file bytes then BSS", "wrong bytes or BSS");
    shared = mmap(NULL, PTP_PAGE, PROT_READ, MAP_SHARED, fd, 0);
    if (shared == MAP_FAILED) {
        test_fail("ELF tail fixture", "second shared mapping failed");
        goto out;
    }
    size_t bad = range_not_byte(shared, 0, PTP_PAGE, 'A');
    char why[96];
    snprintf(why, sizeof why, "shared page byte %zu lost the file data", bad);
    check(bad == PTP_PAGE, "private ELF BSS leaves the shared page intact",
          why);
out:
    if (shared != MAP_FAILED)
        (void) munmap(shared, PTP_PAGE);
    if (at != MAP_FAILED)
        (void) munmap(at, PTP_PAGE);
    elf_file_stop(fd, keep);
}

/* A private MAP_ELF mapping that runs past the end of its file maps the pages
 * past it as anonymous memory first. Failing the file page's zeroing after
 * that must take the anonymous tail away too. Here the file is 100 bytes and
 * the mapping covers two pages: the tail's page is zeroed first, then the file
 * page past its 100 bytes, which fails.
 */
static void ptp_elf_tail_failure(void)
{
    void *keep, *at = MAP_FAILED, *m;
    int fd = elf_file_start(100, &keep);
    char arm[64];
    int err;

    if (fd >= 0)
        at = mmap(NULL, 2 * PTP_PAGE, PROT_READ, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (at == MAP_FAILED) {
        test_fail("ELF tail failure fixture", "no file server or address");
        goto out;
    }
    (void) munmap(at, 2 * PTP_PAGE);
    snprintf(arm, sizeof arm, "fail-kpage-zero %s 1", ptp_pid);
    if (zero_helper_cmd(arm) != 0) {
        test_fail("ELF tail failure fixture", "injection refused");
        goto out;
    }
    errno = 0;
    m = mmap(at, PTP_PAGE + 31, PROT_READ, MAP_PRIVATE | MAP_FIXED | MAP_ELF,
             fd, 0);
    err = errno;
    check(m == MAP_FAILED && err == EIO, "ELF mapping past EOF zero failure",
          "mapping must fail with EIO");
    check(zero_helper_cmd("kpage-zero-failed") == 0,
          "ELF past EOF zero failure was injected", "failure was not consumed");
    (void) zero_helper_cmd("fail-kpage-zero 0");
    if (m != MAP_FAILED)
        (void) munmap(m, 2 * PTP_PAGE);
    ptp_check_unmapped((uintptr_t) at, 2,
                       "failed ELF mapping leaves no anonymous tail");
    m = mmap(at, PTP_PAGE + 31, PROT_READ, MAP_PRIVATE | MAP_FIXED | MAP_ELF,
             fd, 0);
    check(m == at, "ELF mapping past EOF retries", "retry must map");
    if (m != MAP_FAILED)
        (void) munmap(m, 2 * PTP_PAGE);
out:
    elf_file_stop(fd, keep);
}

/* A private MAP_ELF mapping that ends inside a page needs a private copy of
 * that page to zero its BSS in. Physical memory mapped directly (a shm_ctl
 * SHMCTL_PHYS object, or MAP_PHYS) is never copied that way, so such a mapping
 * is refused with ENOTSUP; one of whole pages maps the memory itself.
 */
#define PTP_PHYS_NAME "/rtmux-pte-partial-phys"
#define PTP_SHMCTL_PHYS 0x2 /* SHMCTL_PHYS: give the object physical memory */

static void ptp_phys_elf(void)
{
    devctl_mem_object obj = {.size = PTP_PAGE, .flags = PTP_SHMCTL_PHYS};
    volatile unsigned char *page = MAP_FAILED;
    void *at = MAP_FAILED, *m;
    off_t pa = 0, got = 0;
    size_t contig = 0;
    int fd = -1, info = 0, err;

    page = mmap(NULL, PTP_PAGE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON,
                -1, 0);
    if (page == MAP_FAILED ||
        mem_offset((void *) page, NOFD, PTP_PAGE, &pa, &contig) != 0) {
        test_fail("physical ELF fixture", "no page or physical address");
        goto out;
    }
    page[0] = 0x5a;
    (void) shm_unlink(PTP_PHYS_NAME);
    fd = shm_open(PTP_PHYS_NAME, O_RDWR | O_CREAT | O_EXCL, 0600);
    obj.offset = pa;
    if (fd == -1 ||
        devctl(fd, DEVCTL_MEM_OBJECT_SET, &obj, sizeof obj, &info) != EOK ||
        info != 0) {
        test_fail("physical ELF fixture", "no physical shared memory object");
        goto out;
    }
    at = mmap(NULL, PTP_PAGE, PROT_READ, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (at == MAP_FAILED) {
        test_fail("physical ELF fixture", "no address");
        goto out;
    }
    (void) munmap(at, PTP_PAGE);

    errno = 0;
    m = mmap(at, 31, PROT_READ, MAP_PRIVATE | MAP_FIXED | MAP_ELF, fd, 0);
    err = errno;
    check(m == MAP_FAILED && err == ENOTSUP,
          "private ELF of a physical object ending mid-page is refused",
          "mapping must fail with ENOTSUP");
    if (m != MAP_FAILED)
        (void) munmap(m, PTP_PAGE);
    errno = 0;
    m = mmap(at, 31, PROT_READ, MAP_PRIVATE | MAP_FIXED | MAP_ELF | MAP_PHYS,
             NOFD, pa);
    err = errno;
    check(m == MAP_FAILED && err == ENOTSUP,
          "private ELF of MAP_PHYS memory ending mid-page is refused",
          "mapping must fail with ENOTSUP");
    if (m != MAP_FAILED)
        (void) munmap(m, PTP_PAGE);
    errno = 0;
    check(mem_offset(at, NOFD, 1, &got, &contig) == -1 && errno == EACCES &&
              ptp_mapped((uintptr_t) at) == 0,
          "refused physical ELF mapping leaves nothing",
          "a mapping or page of the refused request remains");

    m = mmap(at, PTP_PAGE, PROT_READ, MAP_PRIVATE | MAP_FIXED | MAP_ELF, fd, 0);
    check(m == at && mem_offset(m, NOFD, 1, &got, &contig) == 0 && got == pa &&
              *(volatile unsigned char *) m == 0x5a,
          "private ELF of whole physical pages maps the memory",
          "mapping failed or shows another frame");
    if (m != MAP_FAILED)
        (void) munmap(m, PTP_PAGE);
out:
    if (fd != -1) {
        (void) close(fd);
        (void) shm_unlink(PTP_PHYS_NAME);
    }
    if (page != MAP_FAILED)
        (void) munmap((void *) page, PTP_PAGE);
}

/* A private mapping made read-only maps the object's own pages, and has no
 * private copy yet. An mprotect that makes it writable must give it one first:
 * a store through it must not reach the object, which another, shared mapping
 * of the object shows. The mapping covers the first pages of fd, which read as
 * c; one of more than a page has its last page made writable first, then the
 * whole of it, whose copy then joins the copy made first.
 */
static void ptp_mprotect_copy(int fd, int c, size_t pages, const char *name)
{
    const size_t len = pages * PTP_PAGE;
    unsigned char *priv, *shared = MAP_FAILED;
    char why[96];

    priv = mmap(NULL, len, PROT_READ, MAP_PRIVATE, fd, 0);
    if (priv != MAP_FAILED)
        shared = mmap(NULL, len, PROT_READ, MAP_SHARED, fd, 0);
    if (shared == MAP_FAILED) {
        snprintf(why, sizeof why, "map failed: %s", strerror(errno));
        test_fail(name, why);
        goto out;
    }
    if (priv[0] != c || range_not_byte(shared, 0, len, c) != len) {
        test_fail(name, "object read wrong before the stores");
        goto out;
    }
    if ((pages > 1 && mprotect(priv + len - PTP_PAGE, PTP_PAGE,
                               PROT_READ | PROT_WRITE) != 0) ||
        mprotect(priv, len, PROT_READ | PROT_WRITE) != 0) {
        snprintf(why, sizeof why, "mprotect failed: %s", strerror(errno));
        test_fail(name, why);
        goto out;
    }
    for (size_t i = 0; i < len; i += PTP_PAGE)
        ((volatile unsigned char *) priv)[i] = 'X';
    size_t bad = range_not_byte(shared, 0, len, c);
    size_t lost = len;
    for (size_t i = 0; i < len && lost == len; i += PTP_PAGE)
        if (priv[i] != 'X' || range_not_byte(priv, i + 1, i + PTP_PAGE, c) !=
                                  i + PTP_PAGE)
            lost = i;
    snprintf(why, sizeof why,
             "shared byte %zu changed, private page at %zu wrong", bad, lost);
    check(bad == len && lost == len, name, why);
out:
    if (shared != MAP_FAILED)
        (void) munmap(shared, len);
    if (priv != MAP_FAILED)
        (void) munmap(priv, len);
}

#define PTP_SHM_NAME "/rtmux-pte-partial-copy"

static void ptp_mprotect_private(void)
{
    struct flock space = {.l_whence = SEEK_SET, .l_len = 3 * PTP_PAGE};
    void *keep;
    unsigned char *w = MAP_FAILED;
    int fd;

    (void) shm_unlink(PTP_SHM_NAME);
    fd = shm_open(PTP_SHM_NAME, O_RDWR | O_CREAT | O_EXCL, 0600);
    if (fd != -1 && fcntl(fd, F_ALLOCSP, &space) != -1)
        w = mmap(NULL, 3 * PTP_PAGE, PROT_READ | PROT_WRITE, MAP_SHARED, fd,
                 0);
    if (w == MAP_FAILED) {
        test_fail("mprotect private copy fixture", "no shared memory object");
    } else {
        memset(w, 'S', 3 * PTP_PAGE);
        ptp_mprotect_copy(fd, 'S', 1,
                          "mprotect write leaves a shared memory page intact");
        ptp_mprotect_copy(fd, 'S', 3,
                          "mprotect write in two steps leaves the object intact");
        (void) munmap(w, 3 * PTP_PAGE);
    }
    if (fd != -1) {
        (void) close(fd);
        (void) shm_unlink(PTP_SHM_NAME);
    }

    fd = elf_file_start(0, &keep);
    if (fd < 0)
        test_fail("mprotect private copy fixture", "no file server");
    else
        ptp_mprotect_copy(fd, 'A', 1,
                          "mprotect write leaves the file page intact");
    elf_file_stop(fd, keep);
}

/* A private MAP_ELF mapping at an offset at or past the end of its file holds
 * no byte of it. Its anonymous tail must not start below the request: the
 * request is refused, and its page and the pages below and above it keep their
 * contents.
 */
static void ptp_elf_past_eof(void)
{
    void *keep;
    int fd = elf_file_start(100, &keep);
    unsigned char *at = MAP_FAILED;
    void *m;
    int err, below, inside, above;

    if (fd >= 0)
        at = mmap(NULL, 3 * PTP_PAGE, PROT_READ | PROT_WRITE,
                  MAP_PRIVATE | MAP_ANON, -1, 0);
    if (at == MAP_FAILED) {
        test_fail("ELF past EOF fixture", "no file server or address");
        goto out;
    }
    memset(at, 'Z', PTP_PAGE);
    memset(at + PTP_PAGE, 'M', PTP_PAGE);
    memset(at + 2 * PTP_PAGE, 'Y', PTP_PAGE);
    errno = 0;
    m = mmap(at + PTP_PAGE, PTP_PAGE, PROT_READ,
             MAP_PRIVATE | MAP_FIXED | MAP_ELF, fd, 2 * PTP_PAGE);
    err = errno;
    check(m == MAP_FAILED && err == ENXIO,
          "ELF mapping wholly past EOF is refused",
          "mapping must fail with ENXIO");
    below = ptp_mapped((uintptr_t) at);
    inside = ptp_mapped((uintptr_t) at + PTP_PAGE);
    above = ptp_mapped((uintptr_t) at + 2 * PTP_PAGE);
    char why[96];
    snprintf(why, sizeof why, "mapped below %d, inside %d, above %d", below,
             inside, above);
    check(below == 1 && inside == 1 && above == 1 &&
              range_not_byte(at, 0, PTP_PAGE, 'Z') == PTP_PAGE &&
              range_not_byte(at, PTP_PAGE, 2 * PTP_PAGE, 'M') ==
                  2 * PTP_PAGE &&
              range_not_byte(at, 2 * PTP_PAGE, 3 * PTP_PAGE, 'Y') ==
                  3 * PTP_PAGE,
          "ELF mapping past EOF leaves its range and neighbours intact", why);
out:
    if (at != MAP_FAILED)
        (void) munmap(at, 3 * PTP_PAGE);
    elf_file_stop(fd, keep);
}

/* A private copy made by mprotect maps the copy over the object's pages, which
 * stay mapped until it does: a thread reading the mapping meanwhile must not
 * fault. roottask holds the copy, once its map entries are switched and before
 * its pages are mapped (PGRP_WINDOW_PRIVATIZE), while a second thread reads
 * every page; the copy used to unmap the object's pages there, and that read
 * was SIGSEGV. In the unlinked mode the private mapping is the last reference
 * of an unlinked shared memory object, so the copy may free the object's
 * pages: it must still map the copy before any of them goes. A child process runs it, so a fault ends only
 * the child. Exit status: 0 read through the window, 1 a page read wrong, 2 the
 * window was not seen, 3 fixture failure.
 */
#define PRV_NAME "/rtmux-pte-partial-privatize"
#define PRV_PAGES 8
#define PRV_HOLD_MS 600

struct prv_reader {
    const unsigned char *p;
    const unsigned char *want; /* what the mapping held before the copy */
    atomic_int started;
    atomic_int saw;
    atomic_int bad;
    atomic_int stop;
};

static void prv_read_all(struct prv_reader *r)
{
    if (memcmp(r->p, r->want, PRV_PAGES * PTP_PAGE) != 0)
        atomic_fetch_add(&r->bad, 1);
}

/* Read the mapping without a pause; ask roottask whether the copy is held only
 * every few milliseconds. Once it is, read on for a while within the hold;
 * the reads count only if the copy is still held after them.
 */
static void *prv_read(void *raw)
{
    struct prv_reader *r = raw;
    struct timespec t0;

    atomic_store(&r->started, 1);
    while (!atomic_load(&r->stop)) {
        (void) clock_gettime(CLOCK_MONOTONIC, &t0);
        while (ms_since(&t0) < 5)
            prv_read_all(r);
        if (!test_window_arm(PGRP_WINDOW_ACTIVE, PGRP_WINDOW_PRIVATIZE))
            continue;
        (void) clock_gettime(CLOCK_MONOTONIC, &t0);
        do
            prv_read_all(r);
        while (ms_since(&t0) < PRV_HOLD_MS / 4);
        if (test_window_arm(PGRP_WINDOW_ACTIVE, PGRP_WINDOW_PRIVATIZE))
            atomic_store(&r->saw, 1);
        break;
    }
    return NULL;
}

int pte_privatize_child(const char *mode)
{
    const size_t len = PRV_PAGES * PTP_PAGE;
    bool unlinked = mode && !strcmp(mode, "unlinked");
    static unsigned char want[PRV_PAGES * PTP_PAGE];
    struct prv_reader r = {.want = want};
    unsigned char *w = MAP_FAILED, *priv = MAP_FAILED;
    pthread_t th;
    const char *step = "open";
    int rc = 3;
    int fd;

    (void) shm_unlink(PRV_NAME);
    fd = shm_open(PRV_NAME, O_RDWR | O_CREAT | O_EXCL, 0600);
    if (fd == -1)
        goto out;
    step = "map";
    struct flock space = {.l_whence = SEEK_SET, .l_len = (off_t) len};

    if (fcntl(fd, F_ALLOCSP, &space) != -1)
        w = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (w == MAP_FAILED)
        goto out;
    memset(w, 'P', len);
    priv = mmap(NULL, len, PROT_READ, MAP_PRIVATE, fd, 0);
    if (priv == MAP_FAILED)
        goto out;
    if (unlinked) {
        /* The private mapping is left as the object's only reference. */
        if (munmap(w, len) != 0)
            goto out;
        w = MAP_FAILED;
        if (close(fd) != 0 || shm_unlink(PRV_NAME) != 0) {
            fd = -1;
            goto out;
        }
        fd = -1;
    }
    step = "mprotect";
    memcpy(want, priv, len);
    r.p = priv;
    if (pthread_create(&th, NULL, prv_read, &r) != 0)
        goto out;
    int mp = -1, mperr = ETIMEDOUT; /* no reader, or no window */
    if (test_wait_flag(&r.started, 1, 3000) &&
        test_window_arm(PGRP_WINDOW_PRIVATIZE, PRV_HOLD_MS)) {
        mp = mprotect(priv, len, PROT_READ | PROT_WRITE);
        mperr = errno;
    }
    atomic_store(&r.stop, 1);
    (void) pthread_join(th, NULL);
    (void) test_window_arm(PGRP_WINDOW_NONE, 0);
    if (mp != 0) {
        errno = mperr;
        goto out;
    }
    priv[0] = 'X';
    /* A wrong byte counts even when the hold was missed. */
    rc = (atomic_load(&r.bad) || (w != MAP_FAILED && w[0] != 'P')) ? 1
         : !atomic_load(&r.saw)                                    ? 2
                                                                   : 0;
out:
    if (rc == 3)
        fprintf(stderr, "pte-privatize-child %s: %s failed: %s\n",
                mode ? mode : "shared", step, strerror(errno));
    if (priv != MAP_FAILED)
        (void) munmap(priv, len);
    if (w != MAP_FAILED)
        (void) munmap(w, len);
    if (fd != -1)
        (void) close(fd);
    (void) shm_unlink(PRV_NAME);
    return rc;
}

/* An munmap of part of a 2 MiB region that a level-one past-end mark covers
 * splits the mark into a table of marks. With fail-pte-table no table can
 * be had: the munmap must fail with ENOMEM and leave the mapping as it was, so
 * the page it named still faults SIGBUS. Run in a child, which that SIGBUS
 * ends; exit 3 is a fixture failure, 4 an munmap that did not fail with
 * ENOMEM, 5 an injection never taken, 6 a touch that did not fault, 7 a
 * mapping the failed munmap removed.
 */
#define PSC_NAME "/rtmux-pte-split"
#define PSC_LEN ((size_t) 6 << 20)
#define PSC_MIB2 ((uintptr_t) 2 << 20)
#define PSC_TOUCH_FD 3 /* the child writes T on it just before its touch */
#define PSC_AREA ((uintptr_t) 0x3c000000) /* where pte_bad_child looks first */

int pte_split_child(void)
{
    struct flock space = {.l_whence = SEEK_SET, .l_len = PTP_PAGE};
    char pid[24];
    char *m = MAP_FAILED;
    int rc = 3;
    int fd;

    (void) shm_unlink(PSC_NAME);
    fd = shm_open(PSC_NAME, O_RDWR | O_CREAT | O_EXCL, 0600);
    if (fd == -1 || fcntl(fd, F_ALLOCSP, &space) == -1)
        goto out;
    /* One page of object, so every whole 2 MiB region of the rest is marked
     * in its level-one slot.
     */
    m = mmap(NULL, PSC_LEN, PROT_READ, MAP_SHARED, fd, 0);
    if (m == MAP_FAILED)
        goto out;
    volatile char *region =
        (char *) (((uintptr_t) m + PTP_PAGE + PSC_MIB2 - 1) & ~(PSC_MIB2 - 1));

    snprintf(pid, sizeof pid, "%d", (int) getpid());
    if (inject_run("fail-pte-table", pid, NULL) != 0)
        goto out;
    errno = 0;
    int um = munmap((char *) region + PTP_PAGE, PTP_PAGE);
    int err = errno;
    int taken = inject_run("alloc-status", "consumed", NULL) == 0;

    (void) inject_run("fail-pte-table", "0", NULL);
    if (um != -1 || err != ENOMEM) {
        rc = 4;
        goto out;
    }
    if (!taken) {
        rc = 5;
        goto out;
    }
    /* The mapping is still there, not only its mark. */
    if (msync((char *) region + PTP_PAGE, PTP_PAGE, MS_ASYNC) != 0) {
        rc = 7;
        goto out;
    }
    (void) shm_unlink(PSC_NAME);
    (void) write(PSC_TOUCH_FD, "T", 1); /* the fault is the touch's */
    (void) region[PTP_PAGE]; /* past the end: must not return */
    _exit(6);                 /* no cleanup whose fault could pass for it */
out:
    if (m != MAP_FAILED)
        (void) munmap(m, PSC_LEN);
    if (fd != -1)
        (void) close(fd);
    (void) shm_unlink(PSC_NAME);
    return rc;
}

/* An mmap of an object past its end marks the pages past it (BAD), one 2 MiB
 * region per kernel call. A region marked whole needs no table, one marked in
 * part does; with fail-pte-table bad, that table cannot be had, so the mmap
 * fails with ENOMEM, and the whole region marked before it must not keep its
 * mark: a touch of that unmapped page is SIGSEGV, not SIGBUS. Exit codes as
 * pte_split_child's.
 */
int pte_bad_child(bool lead)
{
    struct flock space = {.l_whence = SEEK_SET, .l_len = PTP_PAGE};
    /* With lead, the object page sits two pages below the boundary instead of
     * one, so the past-end range starts with a page of the region below.
     */
    const size_t below = (lead ? 2 : 1) * PTP_PAGE;
    const size_t len = below + PSC_MIB2 + 2 * PTP_PAGE;
    char pid[24];
    char *m;
    int rc = 3;
    int fd;

    (void) shm_unlink(PSC_NAME);
    fd = shm_open(PSC_NAME, O_RDWR | O_CREAT | O_EXCL, 0600);
    if (fd == -1 || fcntl(fd, F_ALLOCSP, &space) == -1)
        goto out;
    /* The object page ends just below a 2 MiB boundary, so the past-end range
     * is one whole region and then two pages of the next. A page table once
     * made stays, so the regions are ones this fresh process has not mapped
     * (msync fails ENOMEM on every page). The level-one table over the user
     * space is always there, so the whole region is marked without a table and
     * only the part region needs one: the failure comes after a mark was made.
     */
    volatile char *region = NULL;

    for (uintptr_t a = PSC_AREA; a >= PSC_AREA / 2 && !region; a -= PSC_MIB2) {
        bool free = true;

        for (uintptr_t v = a - PSC_MIB2; v < a + 3 * PSC_MIB2 && free;
             v += PTP_PAGE)
            free = msync((void *) v, PTP_PAGE, MS_ASYNC) == -1 &&
                   errno == ENOMEM;
        if (free)
            region = (char *) a;
    }
    if (!region) {
        fprintf(stderr, "pte-bad-child: no unused 8 MiB\n");
        goto out;
    }
    /* With lead, a locked page at the bottom of the region below gives it a
     * table, so its part is marked without one and is done before the
     * failure; the page stays, and must still read back after it, so the
     * rollback did not clear the region beyond the range.
     */
    volatile char *keep = MAP_FAILED;

    if (lead) {
        keep = mmap((char *) region - PSC_MIB2, PTP_PAGE,
                    PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON | MAP_FIXED,
                    -1, 0);
        if (keep == MAP_FAILED || mlock((void *) keep, PTP_PAGE) != 0)
            goto out;
        keep[0] = 'K';
    }

    snprintf(pid, sizeof pid, "%d", (int) getpid());
    if (inject_run("fail-pte-table", pid, "bad") != 0)
        goto out;
    errno = 0;
    m = mmap((char *) region - below, len, PROT_READ, MAP_SHARED | MAP_FIXED,
             fd, 0);
    int err = errno;
    int taken = inject_run("alloc-status", "consumed", NULL) == 0;

    (void) inject_run("fail-pte-table", "0", NULL);
    if (m != MAP_FAILED || err != ENOMEM) {
        fprintf(stderr, "pte-bad-child: mmap %s, errno %d, injection %s\n",
                m != MAP_FAILED ? "succeeded" : "failed", err,
                taken ? "taken" : "not taken");
        if (m != MAP_FAILED)
            (void) munmap(m, len);
        rc = 4;
        goto out;
    }
    if (!taken) {
        rc = 5;
        goto out;
    }
    (void) close(fd);
    (void) shm_unlink(PSC_NAME);
    if (lead && keep[0] != 'K') /* a fault here is before the touch */
        _exit(8);
    (void) write(PSC_TOUCH_FD, "T", 1); /* the fault is the touch's */
    (void) region[lead ? -(long) PTP_PAGE : 0]; /* unmapped: no return */
    _exit(6);
out:
    if (fd != -1)
        (void) close(fd);
    (void) shm_unlink(PSC_NAME);
    return rc;
}

static void ptp_mark_child(const char *flag, int sig, const char *name)
{
    char *argv[] = {"syscall_testing", (char *) flag, NULL};
    posix_spawn_file_actions_t fa;
    char why[112], mark = 0;
    int p[2] = {-1, -1};
    pid_t pid;
    int st = 0, spawned = -1;

    if (pipe(p) == 0 && posix_spawn_file_actions_init(&fa) == 0) {
        if (posix_spawn_file_actions_adddup2(&fa, p[1], PSC_TOUCH_FD) == 0)
            spawned = posix_spawn(&pid, "/bin/syscall_testing", &fa, NULL,
                                  argv, NULL);
        (void) posix_spawn_file_actions_destroy(&fa);
    }
    if (p[1] != -1)
        (void) close(p[1]);
    if (spawned != 0 || test_waitpid(pid, &st) != pid) {
        test_fail(name, "spawn failed");
        if (p[0] != -1)
            (void) close(p[0]);
        return;
    }
    /* A signal before the touch (in the fixture, the call or its cleanup)
     * proves nothing: the child marks the touch first.
     */
    if (read(p[0], &mark, 1) != 1)
        mark = 0;
    (void) close(p[0]);
    if (WIFSIGNALED(st) && mark != 'T')
        snprintf(why, sizeof why, "signal %d before the touch",
                 WTERMSIG(st));
    else if (WIFSIGNALED(st))
        snprintf(why, sizeof why, "the touch took signal %d, want %d",
                 WTERMSIG(st), sig);
    else
        snprintf(why, sizeof why, "child exit %d (3 fixture, 4 call not "
                 "ENOMEM, 5 not injected, 6 no fault, 7 unmapped, 8 lost page)",
                 WIFEXITED(st) ? WEXITSTATUS(st) : -1);
    check(WIFSIGNALED(st) && WTERMSIG(st) == sig && mark == 'T', name, why);
}

static void ptp_unmap_split_fail(void)
{
    ptp_mark_child("--pte-split-child", SIGBUS,
                   "munmap that cannot split a past-end mark keeps it");
    ptp_mark_child("--pte-bad-child", SIGSEGV,
                   "mmap that cannot mark past the end leaves no mark");
    ptp_mark_child("--pte-bad-child-lead", SIGSEGV,
                   "mmap that cannot mark past the end leaves no mark in its "
                   "first region");
}

static void ptp_privatize_read(const char *mode, const char *name)
{
    char *argv[] = {"syscall_testing", "--pte-privatize-child", (char *) mode,
                    NULL};

    char why[96];
    pid_t pid;
    int st = 0;

    /* The window is roottask's, not the child's: a copy made elsewhere between
     * the arm and the child's mprotect takes it (exit 2), so try again.
     */
    for (int tries = 0; tries < 3; tries++) {
        if (posix_spawn(&pid, "/bin/syscall_testing", NULL, NULL, argv,
                        NULL) != 0 ||
            waitpid(pid, &st, 0) != pid) {
            test_fail(name, "spawn failed");
            return;
        }
        if (!WIFEXITED(st) || WEXITSTATUS(st) != 2)
            break;
    }
    if (WIFSIGNALED(st))
        snprintf(why, sizeof why, "the reader took signal %d", WTERMSIG(st));
    else
        snprintf(why, sizeof why, "child exit %d (1 wrong bytes, 2 no window, "
                 "3 fixture)", WIFEXITED(st) ? WEXITSTATUS(st) : -1);
    check(WIFEXITED(st) && WEXITSTATUS(st) == 0, name, why);
}

/* mem_offset of directly mapped physical memory reports a contiguous length
 * that ends with the mapping: a one-page window of a two-page physical object
 * is one page long, though the object runs on.
 */
#define PTP_WINDOW_NAME "/rtmux-pte-partial-window"

static void ptp_phys_window_len(void)
{
    devctl_mem_object obj = {.size = 2 * PTP_PAGE, .flags = PTP_SHMCTL_PHYS};
    void *pages, *m = MAP_FAILED;
    off_t pa = 0, got = 0;
    size_t contig = 0;
    int fd = -1, info = 0;
    char why[96];

    pages = mmap(NULL, 2 * PTP_PAGE, PROT_READ | PROT_WRITE,
                 MAP_PRIVATE | MAP_ANON | MAP_PHYS, NOFD, 0);
    if (pages == MAP_FAILED ||
        mem_offset(pages, NOFD, 2 * PTP_PAGE, &pa, &contig) != 0 ||
        contig != 2 * PTP_PAGE) {
        test_fail("physical window fixture", "no two contiguous pages");
        goto out;
    }
    (void) shm_unlink(PTP_WINDOW_NAME);
    fd = shm_open(PTP_WINDOW_NAME, O_RDWR | O_CREAT | O_EXCL, 0600);
    obj.offset = pa;
    if (fd == -1 ||
        devctl(fd, DEVCTL_MEM_OBJECT_SET, &obj, sizeof obj, &info) != EOK ||
        info != 0) {
        test_fail("physical window fixture", "no physical shared memory object");
        goto out;
    }
    m = mmap(NULL, PTP_PAGE, PROT_READ, MAP_SHARED, fd, 0);
    contig = 0;
    if (m == MAP_FAILED ||
        mem_offset(m, NOFD, 2 * PTP_PAGE, &got, &contig) != 0 || got != pa) {
        test_fail("physical window fixture", "window not mapped at the object");
        goto out;
    }
    snprintf(why, sizeof why, "contiguous length %zu", contig);
    check(contig == PTP_PAGE,
          "mem_offset length of a physical window ends with it", why);
out:
    if (m != MAP_FAILED)
        (void) munmap(m, PTP_PAGE);
    if (fd != -1) {
        (void) close(fd);
        (void) shm_unlink(PTP_WINDOW_NAME);
    }
    if (pages != MAP_FAILED)
        (void) munmap(pages, 2 * PTP_PAGE);
}

/* mem_offset of a process address with no mapping fails instead of reporting
 * an address computed from the virtual one.
 */
static void ptp_offset_unmapped(void)
{
    void *p = mmap(NULL, PTP_PAGE, PROT_READ | PROT_WRITE,
                   MAP_PRIVATE | MAP_ANON, -1, 0);
    off_t pa = 0;
    size_t contig = 0;
    int rc, err;

    if (p == MAP_FAILED) {
        test_fail("mem_offset unmapped fixture", strerror(errno));
        return;
    }
    (void) munmap(p, PTP_PAGE);
    errno = 0;
    rc = mem_offset(p, NOFD, 1, &pa, &contig);
    err = errno;
    check(rc == -1 && err == EACCES, "mem_offset fails on an unmapped address",
          "an unmapped address must fail with EACCES");
    static const uintptr_t outside[] = {0x40000000UL, 0xffffffc000001000UL};
    int bad = 0;
    for (size_t i = 0; i < sizeof outside / sizeof outside[0]; ++i) {
        errno = 0;
        rc = mem_offset((const void *) outside[i], NOFD, 1, &pa, &contig);
        if (rc != -1 || errno != EACCES)
            bad++;
    }
    check(!bad, "mem_offset fails outside the user address range",
          "an address above user space must fail with EACCES");
}

/* What privatize copies under the address-space write lock: a private MAP_ELF
 * mapping that ends inside a page is copied whole, not just its BSS page. The
 * timing of one that ends on a page boundary (no copy) and one 100 bytes short
 * of it (every page copied) gives the cost of that copy. The range server
 * behind elf_file_start serves at most four pages, so a boot file is used.
 */
static void ptp_elf_copy_cost(void)
{
    enum { PAGES = 64 };
    const size_t bytes[2] = {PAGES * PTP_PAGE, PAGES * PTP_PAGE - 100};
    long best[2] = {-1, -1};
    struct stat st;
    void *at = MAP_FAILED;
    int fd = open("/bin/syscall_testing", O_RDONLY);

    if (fd >= 0 && fstat(fd, &st) == 0 &&
        st.st_size >= (off_t) (PAGES * PTP_PAGE))
        at = mmap(NULL, PAGES * PTP_PAGE, PROT_READ, MAP_PRIVATE | MAP_ANON, -1,
                  0);
    if (at == MAP_FAILED) {
        test_fail("ELF copy cost fixture", "no file or address");
        goto out;
    }
    (void) munmap(at, PAGES * PTP_PAGE);
    for (int i = 0; i < 4; ++i) {
        for (int k = 0; k < 2; ++k) {
            struct timespec t0, t1;
            void *m;
            long us;

            clock_gettime(CLOCK_MONOTONIC, &t0);
            m = mmap(at, bytes[k], PROT_READ, MAP_PRIVATE | MAP_FIXED | MAP_ELF,
                     fd, 0);
            clock_gettime(CLOCK_MONOTONIC, &t1);
            if (m == MAP_FAILED) {
                test_fail("ELF copy cost fixture", strerror(errno));
                goto out;
            }
            (void) munmap(m, PAGES * PTP_PAGE);
            us = (t1.tv_sec - t0.tv_sec) * 1000000L +
                 (t1.tv_nsec - t0.tv_nsec) / 1000L;
            if (best[k] < 0 || us < best[k])
                best[k] = us;
        }
    }
    printf("  INFO  private ELF map of %d pages, best of 4: page-aligned end "
           "%ld us, partial last page (all pages copied) %ld us\n",
           PAGES, best[0], best[1]);
out:
    if (fd >= 0)
        (void) close(fd);
}

/* Returns 0 when the race threads may still be running (see ptp_offset_race):
 * the later fixtures share this address space, so the caller stops there.
 */
static int ptp_offset_reinit(void)
{
    int fd = sticky_range_start();
    void *keep = MAP_FAILED;
    const char *why;

    /* The server hands every _IO_MMAP the connection of its first one, which
     * roottask closes once the file has no mapping: one stays to the end. */
    sticky_range_size(VI_FILE_BYTES);
    if (fd >= 0)
        keep = mmap(NULL, PTP_PAGE, PROT_READ, MAP_SHARED, fd, 0);
    if (keep == MAP_FAILED) {
        test_fail("mem_offset reinitialized frame fixture", "no file server");
        if (fd >= 0)
            (void) close(fd);
        sticky_range_stop();
        return 1;
    }
    why = vi_invalidated_query(fd, 'B');
    check(!why, "mem_offset reports the reinitialized frame", why ? why : "");
    if (!ptp_offset_race(fd))
        return 0;
    (void) munmap(keep, PTP_PAGE);
    (void) close(fd);
    sticky_range_stop();
    return 1;
}

int pte_partial_map(void)
{
    const size_t len = (PTP_BELOW + PTP_ABOVE) * PTP_PAGE;
    uintptr_t slot = 0;
    uintptr_t lo;
    void *p0;
    uintptr_t base;
    int failed_errno;
    void *m;

    if (inject_run("alloc-status", NULL, NULL) != 0)
        return TC_EXIT_SKIP;
    snprintf(ptp_pid, sizeof ptp_pid, "%d", (int) getpid());
    /* Some cases map frames of this process by physical address. */
    if (inject_run("grant-cap", ptp_pid, "pa") != 0) {
        test_fail("pte_partial_map fixture", "grant-cap refused");
        return 0;
    }
    if (zero_helper_start() != 0) {
        test_fail("page zero failure fixture", "cannot start inject helper");
        return 0;
    }
    static const char *const malformed_zero_commands[] = {
        "slow-kpage-zero -18446744071562067969 1/1",
        "slow-kpage-zero 2147483647 -18446744073709551615/1",
        "slow-kpage-zero 2147483647 1/-18446744073709551615",
        "slow-kpage-zero 1 1/",
        "slow-kpage-zero 1 1/1x",
        "slow-kpage-zero 1 1",
        "slow-kpage-zero 1 1x1",
        "slow-kpage-zero 1 4294967296/1",
        "slow-kpage-zero 1 1/4294967296",
        "fail-kpage-zero -18446744071562067969",
        "fail-kpage-zero 2147483647 -18446744073709551615",
        "fail-kpage-zero 1 -1",
        "fail-kpage-zero 1 18446744073709551616",
    };
    int bad_zero_args = 0;
    for (size_t i = 0;
         i < sizeof malformed_zero_commands / sizeof malformed_zero_commands[0];
         ++i)
        if (zero_helper_cmd(malformed_zero_commands[i]) != 2)
            bad_zero_args++;
    check(!bad_zero_args, "page zero rejects malformed numeric arguments",
          "a malformed argument did not return usage status 2");
    int slow_limits =
        zero_helper_cmd("slow-kpage-zero 2147483647 100000/100") == 0;
    slow_limits &= zero_helper_cmd("slow-kpage-zero 2147483647 100001/1") == 1;
    slow_limits &= zero_helper_cmd("slow-kpage-zero 2147483647 1/0") == 1;
    slow_limits &= zero_helper_cmd("slow-kpage-zero 2147483647 0/1") == 1;
    slow_limits &= zero_helper_cmd("site-release kpage-zero") == 0;
    check(slow_limits, "slow zero numeric limits",
          "delay boundary was misclassified");
    int fail_limits =
        zero_helper_cmd("fail-kpage-zero 2147483647 4294967295") == 0;
    fail_limits &=
        zero_helper_cmd("fail-kpage-zero 2147483647 4294967296") == 1;
    fail_limits &= zero_helper_cmd("fail-kpage-zero 2147483648") == 1;
    fail_limits &= zero_helper_cmd("fail-kpage-zero 0") == 0;
    check(fail_limits, "fail zero numeric limits",
          "failure boundary was misclassified");
    char disarm_arm[64];
    snprintf(disarm_arm, sizeof disarm_arm, "fail-kpage-zero %s", ptp_pid);
    int arm_ok = zero_helper_cmd(disarm_arm) == 0;
    int reject_ok =
        zero_helper_cmd("fail-kpage-zero 2147483647 4294967296") == 1;
    void *reject_map =
        mmap(NULL, PTP_PAGE, PROT_READ | PROT_WRITE | PROT_NOCACHE,
             MAP_PRIVATE | MAP_ANON, -1, 0);
    int still_armed = zero_helper_cmd("kpage-zero-failed") == 0;
    check(arm_ok && reject_ok && reject_map == MAP_FAILED && still_armed,
          "fail zero rejection preserves arm",
          "rejected request replaced the live arm");
    if (reject_map != MAP_FAILED)
        (void) munmap(reject_map, PTP_PAGE);
    arm_ok = zero_helper_cmd(disarm_arm) == 0;
    int disarm_ok = zero_helper_cmd("fail-kpage-zero 0") == 0;
    void *disarm_map =
        mmap(NULL, PTP_PAGE, PROT_READ | PROT_WRITE | PROT_NOCACHE,
             MAP_PRIVATE | MAP_ANON, -1, 0);
    int not_consumed = zero_helper_cmd("kpage-zero-failed") == 1;
    check(arm_ok && disarm_ok && disarm_map != MAP_FAILED && not_consumed,
          "page zero disarm remains valid", "live failure arm was not cleared");
    if (disarm_map != MAP_FAILED)
        (void) munmap(disarm_map, PTP_PAGE);
    check(zero_helper_cmd("slow-kpage-zero 0 1/1") == 1,
          "slow zero rejects PID zero", "invalid PID was accepted");
    char slow_arm[80];
    snprintf(slow_arm, sizeof slow_arm, "slow-kpage-zero %s 100000/101",
             ptp_pid);
    check(zero_helper_cmd(slow_arm) == 1, "slow zero bounds total delay",
          "delay over the cap was accepted");
    check(zero_helper_cmd("site-release kpage-zero") == 0,
          "slow zero rejection cleanup", "could not release the stall site");
    ptp_zero_failure();
    ptp_file_zero_failure();
    ptp_offset_zero_failure();
    ptp_msync_alias_ranges();
    ptp_elf_shared_tail();
    ptp_elf_tail_failure();
    ptp_elf_copy_cost();
    ptp_phys_elf();
    ptp_mprotect_private();
    ptp_elf_past_eof();
    ptp_privatize_read(NULL, "mprotect copy keeps the pages readable");
    ptp_privatize_read("unlinked", "mprotect copy of an unlinked object keeps "
                                   "the pages readable");
    ptp_unmap_split_fail();
    ptp_phys_window_len();
    ptp_offset_unmapped();
    if (!ptp_offset_reinit()) {
        zero_helper_stop();
        return 0;
    }
    zero_helper_stop();

    /* A free address to build around, then the nearest empty slot around it. */
    p0 = mmap(NULL, PTP_PAGE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON,
              -1, 0);
    if (p0 == MAP_FAILED) {
        test_fail("pte_partial_map fixture", strerror(errno));
        return 0;
    }
    base = ((uintptr_t) p0 + PTP_SLOT) & ~(PTP_SLOT - 1);
    (void) munmap(p0, PTP_PAGE);
    for (unsigned i = 2; i < PTP_TRIES && !slot; i++) {
        uintptr_t cand = (i & 1) ? base + (i / 2) * PTP_SLOT
                                 : base - (i / 2) * PTP_SLOT;

        /* Only an empty slot under an existing table takes the injection. */
        if (ptp_inject("pte-superpage", cand) != 0)
            continue;
        if (ptp_below_free(cand)) {
            slot = cand;
        } else {
            (void) ptp_inject("pte-clear-superpage", cand);
        }
    }
    if (!slot) {
        test_fail("pte_partial_map fixture", "no empty 2 MiB slot to plant a superpage in");
        return 0;
    }
    lo = slot - PTP_BELOW * PTP_PAGE;

    /* The mapping starts below the slot and ends inside the superpage. */
    errno = 0;
    m = mmap((void *) lo, len, PROT_READ | PROT_WRITE,
             MAP_PRIVATE | MAP_ANON | MAP_FIXED, -1, 0);
    failed_errno = errno;
    check(m == MAP_FAILED && failed_errno == EEXIST,
          "pte_partial_map over a superpage fails",
          "a MAP into a 2 MiB leaf must fail with EEXIST");
    if (m != MAP_FAILED)
        (void) munmap(m, len);
    else
        printf("  note  the failed mapping reported errno %d\n", failed_errno);

    /* A mapping wholly inside the superpage fails too. */
    m = mmap((void *) (slot + PTP_PAGE), 2 * PTP_PAGE, PROT_READ | PROT_WRITE,
             MAP_PRIVATE | MAP_ANON | MAP_FIXED, -1, 0);
    check(m == MAP_FAILED, "pte_partial_map inside a superpage fails",
          "a MAP wholly inside a 2 MiB leaf must not succeed");
    if (m != MAP_FAILED)
        (void) munmap(m, 2 * PTP_PAGE);

    ptp_check_unmapped(lo, PTP_BELOW, "pte_partial_map superpage leaves no page");

    /* Take the superpage out: the whole range maps and is usable. */
    check(ptp_inject("pte-clear-superpage", slot) == 0,
          "pte_partial_map fixture clear", "the injected leaf could not be removed");
    m = mmap((void *) lo, len, PROT_READ | PROT_WRITE,
             MAP_PRIVATE | MAP_ANON | MAP_FIXED, -1, 0);
    check(m == (void *) lo, "pte_partial_map maps once the superpage is gone",
          "the range must map after the failed attempt");
    if (m != MAP_FAILED) {
        volatile unsigned char *b = m;

        b[0] = 1;
        b[len - 1] = 2;
        check(b[0] == 1 && b[len - 1] == 2, "pte_partial_map range is usable",
              "stores to the remapped range must read back");
        (void) munmap(m, len);
    }
    ptp_enomem_midway();
    return 0;
}

/* anon_map_failure: a loader context whose mapping fails part of the way
 * gives its physical memory back.
 *
 * roottask maps each new loader context with kext_root_mmap_anon_user, which
 * takes a contiguous run of physical memory and maps it at the next address of
 * a grow-only window. fail-pte-map on roottask makes that MAP stop after one
 * page, as if a page table could not be had: the spawn fails with EAGAIN, and
 * roottask asks again, at the same address, for the next spawn of that size.
 * Each failure must leave pa.free_bytes where it was (it used to keep the run,
 * and the page it had mapped). Other memory moves as processes come and go,
 * either way, so the test allows a drop smaller than one argument's bytes: a
 * leaked run is a whole context, larger than its argument, each round, so the
 * leaking kernel lost AMF_ROUNDS of them (655360 bytes in 8 rounds of 24 KiB
 * spawns, an 80 KiB class).
 */
#define AMF_ROUNDS 8

/* Spawn /bin/true with one argument of `bytes` bytes, which sets the size class
 * of its loader context. Returns posix_spawn's error, or 0 once it has exited.
 */
static int amf_spawn(size_t bytes)
{
    /* Not malloc'd: a heap that grows to hold it would take the free memory the
     * test counts, and keep it. */
    static char arg[96 * 1024];
    char *argv[] = {"true", arg, NULL};
    char *envp[] = {NULL};
    pid_t pid;
    int rc;

    if (bytes > sizeof arg)
        return ENOMEM;
    memset(arg, 'a', bytes - 1);
    arg[bytes - 1] = '\0';
    rc = posix_spawn(&pid, "/bin/true", NULL, NULL, argv, envp);
    if (rc == 0 && waitpid(pid, NULL, 0) != pid)
        rc = ECHILD;
    return rc;
}

/* Arm the failure for roottask's next MAP of more than one page. */
static int amf_arm(void)
{
    char pid[16];

    snprintf(pid, sizeof pid, "%d", ROOTTASK_PID);
    return inject_run("fail-pte-map", pid, "1");
}

/* Move an arm that was not taken off roottask: one for this process, for a MAP
 * at a page it never maps.
 */
static void amf_disarm(void)
{
    (void) ptp_inject("fail-pte-map", 0x1001);
}

/* One spawn of `bytes` with the failure armed: 1 if its loader context map
 * took it and the spawn failed, 0 if the spawn did not map a context (it had a
 * free one), -1 on anything else.
 */
static int amf_fail_once(size_t bytes, int *errp)
{
    int rc;

    if (amf_arm() != 0)
        return -1;
    rc = amf_spawn(bytes);
    *errp = rc;
    if (inject_run("alloc-status", "consumed", NULL) != 0) {
        amf_disarm();
        return rc == 0 ? 0 : -1;
    }
    return rc == EAGAIN ? 1 : -1;
}

int anon_map_failure(void)
{
    /* One argument for each of the size classes past the standard one. */
    static const size_t sizes[] = {24 * 1024, 56 * 1024, 88 * 1024};
    char why[192];
    size_t bytes = 0;
    long before, after = -1;
    int err = 0;

    if (inject_run("alloc-status", NULL, NULL) != 0)
        return TC_EXIT_SKIP;
    snprintf(ptp_pid, sizeof ptp_pid, "%d", (int) getpid());

    /* A class that has no free context: its spawn maps one and takes the arm.
     * The first failure there is the warm-up: it may make the page tables of
     * the window, which stay.
     */
    for (size_t i = 0; i < sizeof sizes / sizeof sizes[0] && !bytes; i++) {
        int got = amf_fail_once(sizes[i], &err);

        if (got < 0) {
            snprintf(why, sizeof why, "spawn of %zu bytes: errno %d", sizes[i], err);
            test_fail("anon map failure fixture", why);
            return 0;
        }
        if (got)
            bytes = sizes[i];
    }
    /* Each run leaves a context cached in the class it used (its last spawn
     * works): a boot that has run it in every class has none left to fail. */
    if (!bytes) {
        test_skip("anon map failure fixture", "every size class had a free loader context");
        return 0;
    }

    before = kstats_value("pa.free_bytes");
    for (int r = 0; r < AMF_ROUNDS; r++) {
        int got = amf_fail_once(bytes, &err);

        if (got != 1) {
            snprintf(why, sizeof why, "round %d: %s, errno %d", r,
                     got ? "spawn did not fail as armed" : "a context was free", err);
            test_fail("anon map failure rounds", why);
            return 0;
        }
    }
    /* Give memory a moment to come back from processes that are ending. */
    for (int i = 0; i < 40 && (after = kstats_value("pa.free_bytes")) <= before - (long) bytes; i++)
        sleep_ms(50);
    snprintf(why, sizeof why,
             "pa.free_bytes %ld before, %ld after %d failed maps of %zu-byte spawns (a drop of "
             "%zu or more is a leak)",
             before, after, AMF_ROUNDS, bytes, bytes);
    check(before > 0 && after > before - (long) bytes, "a failed loader context map frees its memory",
          why);

    /* The failure is gone: the same spawn works. */
    err = amf_spawn(bytes);
    snprintf(why, sizeof why, "errno %d", err);
    check(err == 0, "the spawn works after its context map failed", why);
    return 0;
}

/* cow_privatize_failure: an mprotect that makes a read-only private mapping of
 * a file writable first gives the process a copy of its own (privatize(), in
 * roottask's mm-reference.c), allocated then for such a mapping (lazy COW).
 * fail-pte-map on this process makes the copy's first step fail, the MAP of
 * the file's pages it copies from: the mprotect must fail with EAGAIN (out of
 * memory for the copy, not an unmapped range) and leave the mapping as it was,
 * still the file's page and readable, and the same mprotect then works, its
 * store landing on a page of this process alone. The later steps cannot be
 * made to fail on demand; they come before the file mapping is replaced, so a
 * failure there leaves it the same way.
 */
static uint64_t cpf_pa(const void *va)
{
    off_t pa = 0;
    size_t run;

    if (mem_offset(va, NOFD, PTP_PAGE, &pa, &run) != 0)
        return 0;
    return (uint64_t) pa;
}

/* Each reader's mapping stays live from its first sample through its join. */
struct fresh_reader {
    volatile unsigned char *page;
    unsigned char marker;
    atomic_int ready, stop;
    unsigned long reads;
    bool bad;
};

static void *fresh_read(void *arg)
{
    struct fresh_reader *r = arg;
    if (test_pin_mask(2U) != 0) {
        r->bad = true;
        atomic_store(&r->ready, 1);
        return NULL;
    }
    do {
        if (r->page[0] != r->marker)
            r->bad = true;
        if (!r->reads++)
            atomic_store(&r->ready, 1);
    } while (!atomic_load(&r->stop));
    /* stop is published after mprotect returns. */
    if (r->page[0] != r->marker)
        r->bad = true;
    r->reads++;
    return NULL;
}

void fresh_privatizations(void)
{
    enum { ROUNDS = 1000 };
    char name[48], why[160];
    unsigned copies = 0, frees = 0;
    unsigned long reads = 0;
    unsigned char page[PTP_PAGE] = {0};

    if (test_pin_mask(1U) != 0) {
        test_fail("fresh privatization fixture", "could not pin writer");
        return;
    }
    snprintf(name, sizeof name, "/rtmux-private-%d", (int) getpid());
    (void) test_jobctl_debug(PGRP_DEBUG_PRIVATIZE_FREES, 0);
    for (int i = 0; i < ROUNDS; i++) {
        struct fresh_reader r = {.marker = (unsigned char) (1 + i % 251)};
        pthread_t reader;
        void *p = MAP_FAILED;
        int fd = shm_open(name, O_CREAT | O_EXCL | O_RDWR, 0600);
        if (fd == -1)
            break;
        page[0] = r.marker;
        if (pwrite(fd, page, sizeof page, 0) == sizeof page)
            p = mmap(NULL, sizeof page, PROT_READ, MAP_PRIVATE, fd, 0);
        int closed = close(fd);
        int unlinked = shm_unlink(name);
        if (p == MAP_FAILED)
            break;
        r.page = p;
        uint64_t before = cpf_pa(p);
        bool ok = closed == 0 && unlinked == 0 && before &&
                  pthread_create(&reader, NULL, fresh_read, &r) == 0;
        if (ok) {
            ok = test_wait_flag(&r.ready, 1, 3000) &&
                 mprotect(p, sizeof page, PROT_READ | PROT_WRITE) == 0;
            atomic_store(&r.stop, 1);
            (void) pthread_join(reader, NULL);
            uint64_t after = cpf_pa(p);
            ok = ok && after && before != after && !r.bad;
            if (ok) {
                copies++;
                reads += r.reads;
                if (test_jobctl_debug(PGRP_DEBUG_PRIVATIZE_FREES, 1) == EOK)
                    frees++;
            }
        }
        if (munmap(p, sizeof page) != 0) {
            test_fail("fresh privatization fixture", "munmap failed");
            break;
        }
        if (!ok)
            break;
        if (copies % 250 == 0)
            printf("  INFO  completed %u fresh copies, %u releases\n", copies, frees);
    }
    (void) test_pin_mask(~0U);
    snprintf(why, sizeof why, "fresh copies with reader %u, reads %lu, "
             "object-freeing rounds %u", copies, reads, frees);
    printf("  INFO  unlinked shm: %s\n", why);
    check(copies == ROUNDS && frees == ROUNDS,
          "1000 fresh unlinked shm copies preserve the reader", why);
}

static int cpf_protection(const void *p)
{
    static procfs_mapinfo maps[256];
    char path[32];
    int n = 0;
    snprintf(path, sizeof path, "/proc/%d", (int) getpid());
    int fd = open(path, O_RDONLY);
    if (fd < 0)
        return -1;
    int rc = devctl(fd, DEVCTL_PROC_MAPINFO, maps, sizeof maps, &n);
    (void) close(fd);
    if (rc != EOK || n > 256)
        return -1;
    for (int i = 0; i < n; i++)
        if ((uintptr_t) p >= maps[i].vaddr &&
            (uintptr_t) p - maps[i].vaddr < maps[i].size)
            return (int) maps[i].flags & (PROT_READ | PROT_WRITE);
    return -1;
}

int cow_privatize_failure(void)
{
    const size_t len = 2 * PTP_PAGE;
    volatile unsigned char *p, *q;
    uint64_t pa_file;
    char why[160];
    int fd, rc, err, taken;

    if (inject_run("alloc-status", NULL, NULL) != 0)
        return TC_EXIT_SKIP;
    snprintf(ptp_pid, sizeof ptp_pid, "%d", (int) getpid());
    if ((fd = open("/bin/true", O_RDONLY)) < 0) {
        test_fail("cow privatize failure fixture", strerror(errno));
        return 0;
    }
    p = mmap(NULL, len, PROT_READ, MAP_PRIVATE, fd, 0);
    if (p == MAP_FAILED) {
        test_fail("cow privatize failure fixture", strerror(errno));
        (void) close(fd);
        return 0;
    }
    (void) p[0]; /* fault the file's page in */
    pa_file = cpf_pa((const void *) p);

    /* No page, only for the MAP that starts at the mapping. */
    if (ptp_inject("fail-pte-map", (uintptr_t) p) != 0) {
        test_fail("cow privatize failure fixture", "fail-pte-map refused");
        (void) munmap((void *) p, len);
        (void) close(fd);
        return 0;
    }
    errno = 0;
    rc = mprotect((void *) p, len, PROT_READ | PROT_WRITE);
    err = errno;
    taken = inject_run("alloc-status", "consumed", NULL) == 0;
    if (!taken)
        amf_disarm();
    check(taken, "cow privatize failure was injected",
          "the mprotect's copy did not map the file's pages");
    snprintf(why, sizeof why, "mprotect returned %d, errno %d", rc, err);
    check(rc == -1 && err == EAGAIN, "a failed cow privatize fails mprotect with EAGAIN",
          why);
    snprintf(why, sizeof why, "byte %#x, pa %#lx (file %#lx)", (unsigned) p[0],
             (unsigned long) cpf_pa((const void *) p), (unsigned long) pa_file);
    check(p[0] == 0x7f && pa_file && cpf_pa((const void *) p) == pa_file,
          "a failed cow privatize leaves the file mapping", why);

    /* Observe the map entry without writing through the failed mapping.
     * Exercise the undo fallback by declining its MI_SPLIT isolation once.
     */
    int restored = cpf_protection((const void *) p);
    check(restored == PROT_READ, "a failed cow copy restores read protection",
          "unexpected mapinfo protection");
    if (test_jobctl_debug(PGRP_DEBUG_UNDO_SPLIT, 1) == EOK &&
        ptp_inject("fail-pte-map", (uintptr_t) p) == 0) {
        errno = 0;
        rc = mprotect((void *) p, len, PROT_READ | PROT_WRITE);
        err = errno;
        taken = inject_run("alloc-status", "consumed", NULL) == 0;
        int retained = cpf_protection((const void *) p);
        snprintf(why, sizeof why, "mprotect %d errno %d, protection %#x, copy failure taken %d",
                 rc, err, retained, taken);
        printf("  INFO  cow undo fallback: %s\n", why);
        check(taken && rc == -1 && err == EAGAIN &&
                  retained == (PROT_READ | PROT_WRITE) && p[0] == 0x7f,
              "a failed cow undo split retains the requested protection", why);
        if (!taken)
            amf_disarm();
    } else {
        test_fail("cow undo split fixture", "could not arm both failures");
    }
    (void) test_jobctl_debug(PGRP_DEBUG_UNDO_SPLIT, 0);

    /* The failure is gone: the mapping becomes writable, privately. */
    rc = mprotect((void *) p, len, PROT_READ | PROT_WRITE);
    if (rc == 0)
        p[0] = 'X';
    q = mmap(NULL, len, PROT_READ, MAP_PRIVATE, fd, 0);
    snprintf(why, sizeof why, "mprotect %d, pa %#lx (file %#lx), other mapping %#x", rc,
             (unsigned long) cpf_pa((const void *) p), (unsigned long) pa_file,
             q != MAP_FAILED ? (unsigned) q[0] : 0U);
    check(rc == 0 && p[0] == 'X' && cpf_pa((const void *) p) != pa_file && q != MAP_FAILED &&
              q[0] == 0x7f,
          "cow privatize works after its failure, the store staying private", why);
    if (q != MAP_FAILED)
        (void) munmap((void *) q, len);
    (void) munmap((void *) p, len);
    (void) close(fd);
    return 0;
}

/* Which harts a page-table change flushes (tlb.remote_shootdowns counts the
 * flushes sent to at least one other hart). A MAP into empty slots needs no
 * remote flush, even with a thread of the process on another hart; an UNMAP or a MAP_FIXED over mapped pages flushes only the
 * harts running in this address space, and it must reach a hart that is. Other
 * processes' flushes land in the same counter, so the quiet cases judge the
 * best of TLB_TRIES. With a thread of this process spinning on another hart,
 * a try must flush (one may not, if the spinner was switched out), the best
 * one only the spinner's hart
 * (tlb.remote_extra_targets), and a MAP_FIXED of a page the spinner has read must
 * show it the new page as soon as the call returns: a translation it kept
 * would read the old page's bytes. The new pages are a shared memory object
 * filled with TLB_NEW, so neither a fresh zeroed page nor the old one passes,
 * and nothing but the MAP_FIXED changes the page tables before the read. The
 * spinner pauses its reads over the call, which unmaps before it maps (a read
 * in between is SIGSEGV), and keeps the translation cached meanwhile.
 */
#define TLB_TRIES 8
#define TLB_LEN ((size_t) 16 * PTP_PAGE)
#define TLB_OLD 0x5a
#define TLB_NEW 0x33
#define TLB_SHM_NAME "/rtmux-pte-partial-tlb"

struct tlb_spin {
    _Atomic(volatile char *) p; /* the page to read, or NULL for idle */
    atomic_int started, stop;
    atomic_int pause, paused; /* hold the reads over the replacement */
    atomic_int gen, acked; /* the replacement the spinner was told of, saw */
    atomic_int seen;       /* what it read after it */
    atomic_uint reads;     /* reads of the old page so far */
};

static void *tlb_spin(void *raw)
{
    struct tlb_spin *s = raw;
    volatile char idle = 0;

    atomic_store(&s->started, test_pin_mask(1U << 1) == 0 ? 1 : -1);
    while (!atomic_load(&s->stop)) {
        /* gen first: the page a new gen comes with is stored before it. */
        int g = atomic_load(&s->gen);
        volatile char *q = atomic_load(&s->p);

        if (!q) {
            (void) idle;
            continue;
        }
        if (g == atomic_load(&s->acked)) {
            if (atomic_load(&s->pause)) {
                atomic_store(&s->paused, 1);
                (void) idle;
            } else {
                (void) *q; /* keep the old translation in this TLB */
                atomic_fetch_add(&s->reads, 1);
            }
            continue;
        }
        /* Told the page was replaced: read it once, and let go of it. */
        atomic_store(&s->seen, (int) (unsigned char) *q);
        atomic_store(&s->p, NULL);
        atomic_store(&s->paused, 0);
        atomic_store(&s->pause, 0);
        atomic_store(&s->acked, g);
    }
    return NULL;
}

enum tlb_case { TLB_FRESH, TLB_UNMAP, TLB_REPLACE };

/* What the spinner reads in place of a replacement that failed. */
static volatile char tlb_safe;

/* Wait up to a second for the spinner to read the page it was given. */
static bool tlb_spin_reads(struct tlb_spin *s, unsigned from)
{
    struct timespec t0;

    (void) clock_gettime(CLOCK_MONOTONIC, &t0);
    while (atomic_load(&s->reads) - from < 64U) {
        if (ms_since(&t0) >= 1000)
            return false;
    }
    return true;
}

/* One change of the case's kind, with the shootdowns sent across it, or -1.
 * A REPLACE maps repl, the TLB_NEW object, over the range. With s, it is made
 * while s reads the mapping, and *stale is set when s then read anything but
 * TLB_NEW, or did not read at all within a second; an UNMAP leaves s spinning
 * on a page of its own (a read of the unmapped range would kill the process).
 */
static long tlb_shootdowns(int fd, int repl, enum tlb_case what,
                           struct tlb_spin *s, bool *stale, long *extra)
{
    static const char *const key[] = {"tlb.remote_shootdowns",
                                      "tlb.remote_extra_targets"};
    const int rw = PROT_READ | PROT_WRITE, anon = MAP_PRIVATE | MAP_ANON;
    const bool watch = s && what == TLB_REPLACE;
    long before[2] = {0}, after[2] = {0};
    char *m = MAP_FAILED;
    int rc = -1, g = 0;

    if (what == TLB_FRESH && kstats_sample(fd, key, before, 2) != 0)
        return -1;
    m = mmap(NULL, TLB_LEN, rw, anon, -1, 0);
    if (m == MAP_FAILED || mlock(m, TLB_LEN) != 0)
        goto out;
    if (what == TLB_FRESH) {
        rc = 0;
    } else {
        if (watch) {
            unsigned from = atomic_load(&s->reads);

            memset(m, TLB_OLD, TLB_LEN);
            g = atomic_load(&s->acked) + 1;
            atomic_store(&s->p, m);
            if (!tlb_spin_reads(s, from))
                goto out; /* it never cached the translation */
            atomic_store(&s->pause, 1);
            if (!test_wait_flag(&s->paused, 1, 1000))
                goto out;
        }
        if (kstats_sample(fd, key, before, 2) != 0)
            goto out;
        if (what == TLB_UNMAP) {
            rc = munmap(m, TLB_LEN);
            if (rc == 0)
                m = MAP_FAILED;
        } else if (mmap(m, TLB_LEN, rw, MAP_SHARED | MAP_FIXED, repl, 0) ==
                   m) {
            rc = 0;
        }
    }
    if (watch && g) {
        if (rc != 0)
            atomic_store(&s->p, &tlb_safe); /* m may be a hole now */
        atomic_store(&s->gen, g);
        *stale = rc != 0 || !test_wait_flag(&s->acked, g, 1000) ||
                 atomic_load(&s->seen) != TLB_NEW;
    }
    if (rc == 0 && kstats_sample(fd, key, after, 2) != 0)
        rc = -1;
out:
    if (watch && g) {
        /* The spinner must be off the mapping before it goes. */
        if (rc != 0)
            atomic_store(&s->p, &tlb_safe);
        atomic_store(&s->gen, g);
        if (!test_wait_flag(&s->acked, g, 1000))
            rc = -1; /* it might still read: leave the mapping in place */
        else if (m != MAP_FAILED)
            (void) munmap(m, TLB_LEN);
    } else if (m != MAP_FAILED) {
        (void) munmap(m, TLB_LEN);
    }
    *extra = after[1] - before[1]; /* harts beyond one per shootdown */
    return rc == 0 ? after[0] - before[0] : -1;
}

static void tlb_case(int fd, int repl, enum tlb_case what, const char *name,
                     struct tlb_spin *s)
{
    long n, least = -1, most = -1, extra, least_extra = -1;
    int stale = 0, exact = 0; /* tries that flushed just one hart each time */
    char why[160];

    for (int i = 0; i < TLB_TRIES; i++) {
        bool old = false;

        n = tlb_shootdowns(fd, repl, what, s, &old, &extra);
        if (n < 0) {
            test_fail(name, "mmap, mlock, munmap, /sys/kstats or the spinner "
                            "failed");
            return;
        }
        least = least < 0 || n < least ? n : least;
        most = n > most ? n : most;
        least_extra = least_extra < 0 || extra < least_extra ? extra
                                                             : least_extra;
        exact += n >= 1 && extra == 0;
        stale += old;
    }
    snprintf(why, sizeof why,
             "shootdowns per change: least %ld, most %ld; %d stale reads; "
             "least %ld harts beyond one per shootdown, %d exact tries",
             least, most, stale, least_extra, exact);
    /* A fresh MAP flushes no other hart, even one running the process. One
     * that flushes reaches the spinner's hart and no other: with two harts
     * that is every other hart, so the count only tells with three or more.
     */
    if (s && what != TLB_FRESH)
        check(most >= 1 && stale == 0 &&
                  (sysconf(_SC_NPROCESSORS_ONLN) < 3 || exact > 0),
              name, why);
    else
        check(least == 0, name, why);
}

void test_tlb_flush(void)
{
    struct flock space = {.l_whence = SEEK_SET, .l_len = TLB_LEN};
    struct tlb_spin s = {0};
    long harts = sysconf(_SC_NPROCESSORS_ONLN);
    bool spinning;
    pthread_t th;
    char *fill = MAP_FAILED;
    int fd, repl;

    if (harts < 2) {
        test_skip("tlb flush targeting", "one hart online");
        return;
    }
    (void) shm_unlink(TLB_SHM_NAME);
    repl = shm_open(TLB_SHM_NAME, O_RDWR | O_CREAT | O_EXCL, 0600);
    if (repl != -1 && fcntl(repl, F_ALLOCSP, &space) != -1)
        fill = mmap(NULL, TLB_LEN, PROT_READ | PROT_WRITE, MAP_SHARED, repl,
                    0);
    if (fill != MAP_FAILED) {
        memset(fill, TLB_NEW, TLB_LEN);
        (void) munmap(fill, TLB_LEN);
    }
    fd = open("/sys/kstats", O_RDONLY | O_CLOEXEC);
    if (fill == MAP_FAILED || fd == -1 || test_pin_mask(1U << 0) != 0) {
        test_fail("tlb flush targeting fixture",
                  "shared memory object, open or pin failed");
        if (fd != -1)
            (void) close(fd);
        if (repl != -1)
            (void) close(repl);
        (void) shm_unlink(TLB_SHM_NAME);
        return;
    }
    tlb_case(fd, repl, TLB_FRESH, "a MAP into empty slots sends no shootdown", NULL);
    tlb_case(fd, repl, TLB_UNMAP, "an munmap flushes no hart outside the process",
             NULL);
    tlb_case(fd, repl, TLB_REPLACE,
             "a MAP_FIXED over mapped pages flushes no hart outside the "
             "process",
             NULL);
    spinning = pthread_create(&th, NULL, tlb_spin, &s) == 0;
    if (!spinning || !test_wait_flag(&s.started, 1, 3000)) {
        test_fail("tlb flush targeting fixture", "spinner did not start");
    } else {
        tlb_case(fd, repl, TLB_FRESH,
                 "a MAP into empty slots flushes no hart running the process",
                 &s);
        tlb_case(fd, repl, TLB_UNMAP,
                 "an munmap flushes a hart running in the process", &s);
        tlb_case(fd, repl, TLB_REPLACE,
                 "a MAP_FIXED over pages another hart reads shows it the new "
                 "page",
                 &s);
    }
    atomic_store(&s.stop, 1);
    if (spinning)
        (void) pthread_join(th, NULL);
    (void) test_pin_mask(~0U);
    (void) close(fd);
    (void) close(repl);
    (void) shm_unlink(TLB_SHM_NAME);
}
