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
#include <sched.h>
#include <spawn.h>
#include <stdbool.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/iomsg.h>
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
#define PTP_TRIES 40

extern int sticky_range_start(void);
extern void sticky_range_stop(void);
extern void sticky_range_size(size_t bytes);
extern void sticky_range_version(int version);
extern void sticky_range_store(void);
extern void sticky_range_refuse_writes(void);
extern void sticky_range_written(int *writes, int *end);
extern void sticky_range_claim(int extra);
extern void sticky_range_mtime(int mtime);
extern void sticky_range_read_pace(int ms);
extern void sticky_range_write_maps(bool on);
extern bool sticky_range_child_execed(void);
extern void sticky_range_pages(int pages);
extern int sticky_range_reads(void);
extern pid_t sticky_range_child(const char *what);
extern bool sticky_range_child_ready(void);
extern void sticky_range_child_go(void);
extern void sticky_range_empty(void);
extern void sticky_range_read_short(int bytes, int from);
extern void sticky_range_read_fail(int from);
extern void sticky_range_read_hold(int from);
extern int sticky_range_read_held(void);
extern void sticky_range_read_trickle(int ms, int from);
extern void sticky_range_read_fault(int bytes);
extern void *sticky_range_read_bad_entry(size_t *size);
extern void sticky_range_huge(int mode);
extern int sticky_range_stats(void);
extern void sticky_range_stat_fail(int err, int after);
extern void sticky_range_ino(int ino);
extern void sticky_range_stat_hold(int ms, int skip);
extern int sticky_range_stat_held(void);
extern void sticky_range_read_claim(int extra);
extern void sticky_range_write_hold(int ms);
extern int sticky_range_write_held(void);
extern void sticky_range_sync_hold(int ms);
extern int sticky_range_sync_held(void);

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

/* Have each msync(MS_INVALIDATE) of this process (on) or none (off) unmap its
 * range and drop the clean pages there, as a fixture that needs a page to be
 * initialized again does: msync refreshes them in place otherwise.
 */
static bool ptp_discard(bool on)
{
    return test_jobctl_debug(PGRP_DEBUG_MSYNC_DISCARD, on) == EOK;
}

/* Drop the clean pages of [p, p + len) and the entries that map them. */
static bool ptp_discard_range(void *p, size_t len)
{
    bool ok = ptp_discard(true) && msync(p, len, MS_INVALIDATE) == 0;

    return ptp_discard(false) && ok;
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
    if (m == MAP_FAILED || !ptp_discard_range(m, PTP_PAGE)) {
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

/* Whether the byte at p is c. */
static bool ptp_byte_is(const void *p, int c)
{
    return *(const volatile unsigned char *) p == (unsigned char) c;
}

/* Each alias has a different object range. Invalidating one reads the
 * intersection again in place: every alias, and its neighboring mapping, stays
 * mapped. The file's bytes change on both sides of each boundary of the range
 * asked for: the aliases see the new ones inside it only, and the disjoint
 * alias and the pages beside the range keep the old ones until a call covers
 * them.
 */
static void ptp_msync_alias_ranges(void)
{
    const size_t page = PTP_PAGE;
    const off_t marks[] = {(off_t) page - 1, (off_t) page,
                           (off_t) (2 * page) - 1, (off_t) (2 * page),
                           (off_t) (3 * page)};
    int fd = sticky_range_start(), rw = -1;
    unsigned char *long_map = MAP_FAILED, *short_map = MAP_FAILED;
    void *slot = MAP_FAILED, *disjoint = MAP_FAILED;
    const char b = 'B';
    struct stat st;

    sticky_range_store(); /* all 'A', and writes are kept */
    if (fd < 0 || (rw = open("/k86-sticky/file", O_RDWR)) < 0 ||
        fstat(fd, &st) != 0 || st.st_size < (off_t) (4 * page))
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
    if (!ptp_byte_is(long_map + page - 1, 'A') ||
        !ptp_byte_is(long_map + 2 * page, 'A') ||
        !ptp_byte_is(short_map, 'A') || !ptp_byte_is(disjoint, 'A'))
        goto fail;
    for (size_t i = 0; i < sizeof marks / sizeof marks[0]; i++) {
        if (pwrite(rw, &b, 1, marks[i]) != 1)
            goto fail;
    }
    if (msync(short_map, page, MS_INVALIDATE) != 0)
        goto fail;
    check(ptp_mapped((uintptr_t) long_map + page) == 1 &&
              ptp_mapped((uintptr_t) short_map) == 1,
          "msync invalidate keeps the contained alias range mapped",
          "an overlapping page was taken out of the page table");
    check(ptp_byte_is(short_map, 'B') &&
              ptp_byte_is(short_map + page - 1, 'B') &&
              ptp_byte_is(long_map + page, 'B') &&
              ptp_byte_is(long_map + 2 * page - 1, 'B'),
          "msync invalidate gives both aliases the file's new bytes",
          "an overlapping alias kept an old byte of the range");
    check(ptp_mapped((uintptr_t) long_map) == 1 &&
              ptp_mapped((uintptr_t) long_map + 2 * page) == 1 &&
              ptp_byte_is(long_map + page - 1, 'A') &&
              ptp_byte_is(long_map + 2 * page, 'A'),
          "msync leaves nonoverlapping alias pages intact",
          "an unrelated page was removed or read again");
    check(ptp_mapped((uintptr_t) disjoint) == 1 && ptp_byte_is(disjoint, 'A'),
          "msync leaves disjoint alias intact",
          "invalidation crossed the object-range boundary");
    if (msync(long_map, 3 * page, MS_INVALIDATE) != 0)
        goto fail;
    check(ptp_mapped((uintptr_t) slot + page) == 1 &&
              ((volatile unsigned char *) slot)[page] == 0x5a,
          "msync leaves adjacent mapping intact",
          "invalidation extended beyond the shorter alias");
    check(ptp_mapped((uintptr_t) short_map) == 1 &&
              ptp_mapped((uintptr_t) disjoint) == 1 &&
              ptp_byte_is(disjoint, 'A'),
          "msync invalidate keeps every alias mapped",
          "the short alias or the disjoint one was taken out or read again");
    check(ptp_mapped((uintptr_t) long_map) == 1 &&
              ptp_mapped((uintptr_t) long_map + page) == 1 &&
              ptp_mapped((uintptr_t) long_map + 2 * page) == 1 &&
              ptp_byte_is(long_map + page - 1, 'B') &&
              ptp_byte_is(long_map + 2 * page, 'B'),
          "msync invalidate keeps its full range mapped and reads it",
          "a page of the range was taken out or kept an old byte");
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
    if (rw >= 0)
        (void) close(rw);
    if (fd >= 0)
        (void) close(fd);
    sticky_range_stop();
}

/* The write-back of a modified page of a file mapping fails: the page stays
 * modified, so that a later write-back still has it. The file is the range
 * server's, which keeps what roottask writes to it and counts the writes.
 */
#define MSF_LEN (4 * PTP_PAGE)

struct msf {
    int fd; /* open for reading and writing */
    int ro; /* sticky_range_start's own */
    unsigned char *map;
    size_t len; /* of map */
};

static bool msf_start(struct msf *f)
{
    f->len = MSF_LEN;
    f->map = MAP_FAILED;
    f->fd = -1;
    f->ro = sticky_range_start();
    if (f->ro < 0)
        return false;
    sticky_range_store();
    f->fd = open("/k86-sticky/file", O_RDWR);
    if (f->fd < 0)
        return false;
    f->map = mmap(NULL, MSF_LEN, PROT_READ | PROT_WRITE, MAP_SHARED, f->fd, 0);
    return f->map != MAP_FAILED;
}

static void msf_stop(struct msf *f)
{
    (void) inject_run("fail-msync", "off", NULL);
    if (f->map != MAP_FAILED)
        (void) munmap(f->map, f->len);
    if (f->fd >= 0)
        (void) close(f->fd);
    if (f->ro >= 0)
        (void) close(f->ro);
    sticky_range_stop();
}

/* Whether the file's bytes [off, off + len) all read as c, from its server. */
static bool msf_file_is(const struct msf *f, size_t off, size_t len, int c)
{
    unsigned char buf[PTP_PAGE];

    if (len > sizeof buf || pread(f->fd, buf, len, (off_t) off) != (ssize_t) len)
        return false;
    return range_not_byte(buf, 0, len, c) == len;
}

/* An msync whose write-back fails as stage says must report want, and the same
 * msync afterwards must write the page as it was.
 */
static void ptp_msync_failure(const char *stage, int want, const char *name)
{
    struct msf f;
    int rc, err, writes, end;
    bool taken, held;
    char why[160];

    if (!msf_start(&f)) {
        test_fail(name, "range server or mapping setup failed");
        goto out;
    }
    memset(f.map, 'm', PTP_PAGE);
    if (inject_run("fail-msync", stage, NULL) != 0) {
        test_fail(name, "fail-msync refused");
        goto out;
    }
    errno = 0;
    rc = msync(f.map, PTP_PAGE, MS_SYNC);
    err = errno;
    taken = inject_run("msync-failed", stage, NULL) == 0;
    sticky_range_written(&writes, &end);
    /* Only a short write reaches the file, and only with its first half. */
    held = !strcmp(stage, "short")
               ? writes == 1 && end == (int) PTP_PAGE / 2 &&
                     msf_file_is(&f, PTP_PAGE / 2, PTP_PAGE / 2, 'A')
               : writes == 0 && msf_file_is(&f, 0, PTP_PAGE, 'A');
    snprintf(why, sizeof why,
             "msync %d errno %d (want %d), arm taken %d, %d writes to %d", rc,
             err, want, taken, writes, end);
    if (rc != -1 || err != want || !taken || !held) {
        test_fail(name, why);
        goto out;
    }
    errno = 0;
    rc = msync(f.map, PTP_PAGE, MS_SYNC);
    err = errno;
    sticky_range_written(&writes, &end);
    snprintf(why, sizeof why, "retry %d errno %d, %d writes to %d", rc, err,
             writes, end);
    check(rc == 0 && end == (int) PTP_PAGE && msf_file_is(&f, 0, PTP_PAGE, 'm'),
          name, why);
out:
    msf_stop(&f);
}

/* A file truncated under a dirty mapping: msync writes what is below the new
 * end and nothing past it, and succeeds.
 */
static void ptp_msync_truncated(void)
{
    const char *name = "msync writes nothing past a truncated end";
    const size_t size = PTP_PAGE + 100;
    struct msf f;
    int rc, err, writes, end;
    char why[128];

    if (!msf_start(&f)) {
        test_fail(name, "range server or mapping setup failed");
        goto out;
    }
    memset(f.map, 't', 2 * PTP_PAGE);
    memset(f.map + 3 * PTP_PAGE, 't', PTP_PAGE);
    sticky_range_size(size);
    errno = 0;
    rc = msync(f.map, MSF_LEN, MS_SYNC);
    err = errno;
    sticky_range_written(&writes, &end);
    snprintf(why, sizeof why, "msync %d errno %d, %d writes to %d of %zu", rc,
             err, writes, end, size);
    check(rc == 0 && writes == 2 && end == (int) size &&
              msf_file_is(&f, 0, PTP_PAGE, 't') &&
              msf_file_is(&f, PTP_PAGE, 100, 't'),
          name, why);
out:
    msf_stop(&f);
}

/* A writable MAP_NOSYNCFILE mapping stores nothing for the file: pages it only
 * references are not written by another mapping's msync, over what another
 * writer has put there since.
 */
static void ptp_msync_nosync_alias(void)
{
    const char *name = "msync leaves what a no-sync mapping only references";
    struct msf f;
    unsigned char *alias = MAP_FAILED;
    unsigned char other[PTP_PAGE];
    int rc, err, writes, end;
    char why[128];

    if (!msf_start(&f)) {
        test_fail(name, "range server or mapping setup failed");
        goto out;
    }
    alias = mmap(NULL, MSF_LEN, PROT_READ | PROT_WRITE,
                 MAP_SHARED | MAP_NOSYNCFILE, f.fd, 0);
    memset(other, 'X', sizeof other);
    if (alias == MAP_FAILED ||
        pwrite(f.fd, other, sizeof other, 0) != (ssize_t) sizeof other) {
        test_fail(name, "no-sync mapping or write setup failed");
        goto out;
    }
    memset(f.map + PTP_PAGE, 'm', PTP_PAGE);
    errno = 0;
    rc = msync(f.map, MSF_LEN, MS_SYNC);
    err = errno;
    sticky_range_written(&writes, &end);
    snprintf(why, sizeof why, "msync %d errno %d, %d writes to %d", rc, err,
             writes, end);
    check(rc == 0 && msf_file_is(&f, 0, PTP_PAGE, 'X') &&
              msf_file_is(&f, PTP_PAGE, PTP_PAGE, 'm'),
          name, why);
out:
    if (alias != MAP_FAILED)
        (void) munmap(alias, MSF_LEN);
    msf_stop(&f);
}

/* Start the range server with a stored file of bytes zeros and nothing after
 * them in it, of which size is the file for now, and map len of it.
 */
static bool msf_start_short(struct msf *f, size_t size, size_t len)
{
    static const char zeros[2 * PTP_PAGE];

    f->len = len;
    f->map = MAP_FAILED;
    f->fd = -1;
    f->ro = sticky_range_start();
    if (f->ro < 0)
        return false;
    sticky_range_store();
    f->fd = open("/k86-sticky/file", O_RDWR);
    if (f->fd < 0 || pwrite(f->fd, zeros, sizeof zeros, 0) != sizeof zeros)
        return false;
    sticky_range_size(size);
    sticky_range_store(); /* count from here */
    f->map = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_SHARED, f->fd, 0);
    return f->map != MAP_FAILED;
}

/* msync of [p, p + len), and the file's byte at off afterwards: whether the call
 * returned want (an errno, or 0) and the byte is c. why takes what it did.
 */
static bool msf_sync_gives(const struct msf *f,
                           void *p,
                           size_t len,
                           int want,
                           size_t off,
                           int c,
                           char *why,
                           size_t size)
{
    int rc, err;
    bool byte;

    errno = 0;
    rc = msync(p, len, MS_SYNC);
    err = rc == 0 ? 0 : errno;
    byte = msf_file_is(f, off, 1, c);
    snprintf(why, size, "msync errno %d (want %d), file byte %zu %s %d", err,
             want, off, byte ? "is" : "is not", c);
    return err == want && byte;
}

/* A file that grew under a mapping of its first page: msync writes what the
 * mapping holds past the old end, also when the first try stops short.
 */
static void ptp_msync_grown(void)
{
    const char *name = "msync writes what a grown file's page holds";
    struct msf f;
    char why[128];
    bool ok;

    if (!msf_start_short(&f, 100, PTP_PAGE)) {
        test_fail(name, "range server or mapping setup failed");
        goto out;
    }
    sticky_range_size(PTP_PAGE);
    f.map[0] = 'g';
    f.map[1000] = 'g';
    f.map[3000] = 'g';
    if (inject_run("fail-msync", "short", NULL) != 0) {
        test_fail(name, "fail-msync refused");
        goto out;
    }
    ok = msf_sync_gives(&f, f.map, PTP_PAGE, ENOSPC, 1000, 'g', why,
                        sizeof why);
    if (ok)
        ok = msf_sync_gives(&f, f.map, PTP_PAGE, 0, 3000, 'g', why, sizeof why);
    check(ok && msf_file_is(&f, 0, 1, 'g'), name, why);
out:
    msf_stop(&f);
}

/* The same, where somebody else wrote into the file's new part while the page
 * held no store: taking the new size reads those bytes into the page, so a store
 * made after it writes the page back with them. With remap, a later mmap() takes
 * the size.
 */
static void ptp_msync_grown_written(bool remap)
{
    const char *name = remap ? "msync reads appended bytes after a later mmap"
                             : "msync reads appended bytes of a grown file";
    void *other = MAP_FAILED;
    struct msf f;
    char why[128];
    bool ok;

    if (!msf_start_short(&f, 100, PTP_PAGE)) {
        test_fail(name, "range server or mapping setup failed");
        goto out;
    }
    sticky_range_size(PTP_PAGE);
    if (pwrite(f.fd, "x", 1, 1000) != 1) {
        test_fail(name, "write into the grown part failed");
        goto out;
    }
    if (remap) {
        /* The mmap counts the file's new size in, and may not reload. */
        sticky_range_mtime(2000);
        other = mmap(NULL, PTP_PAGE, PROT_READ, MAP_SHARED, f.fd, 0);
        if (other == MAP_FAILED) {
            test_fail(name, "the second mmap failed");
            goto out;
        }
    } else if (msync(f.map, PTP_PAGE, MS_SYNC) != 0) {
        test_fail(name, "the first msync failed");
        goto out;
    }
    f.map[50] = 'h';
    f.map[2000] = 'g';
    ok = msf_sync_gives(&f, f.map, PTP_PAGE, 0, 1000, 'x', why, sizeof why);
    if (ok && !(msf_file_is(&f, 50, 1, 'h') && msf_file_is(&f, 2000, 1, 'g') &&
                f.map[1000] == 'x')) {
        snprintf(why, sizeof why, "a store or the others' byte is lost");
        ok = false;
    }
    check(ok, name, why);
out:
    if (other != MAP_FAILED)
        (void) munmap(other, PTP_PAGE);
    msf_stop(&f);
}

/* One growth after another, one of them from an empty file: each brings the
 * file's new bytes into the page.
 */
static void ptp_msync_regrown(void)
{
    const char *name = "msync reads appended bytes after each growth";
    struct msf f;
    char why[128];
    bool ok;

    if (!msf_start_short(&f, 100, PTP_PAGE)) {
        test_fail(name, "range server or mapping setup failed");
        goto out;
    }
    sticky_range_size(200);
    f.map[10] = 'a';
    ok = msf_sync_gives(&f, f.map, PTP_PAGE, 0, 10, 'a', why, sizeof why);
    sticky_range_size(PTP_PAGE);
    ok = ok && pwrite(f.fd, "x", 1, 1000) == 1 &&
         msync(f.map, PTP_PAGE, MS_SYNC) == 0;
    f.map[50] = 'b';
    ok = ok && msf_sync_gives(&f, f.map, PTP_PAGE, 0, 1000, 'x', why,
                              sizeof why);
    sticky_range_empty();
    ok = ok && msync(f.map, PTP_PAGE, MS_SYNC) == 0;
    sticky_range_size(PTP_PAGE);
    ok = ok && pwrite(f.fd, "y", 1, 2000) == 1 &&
         msync(f.map, PTP_PAGE, MS_SYNC) == 0;
    f.map[60] = 'c';
    ok = ok && msf_sync_gives(&f, f.map, PTP_PAGE, 0, 2000, 'y', why, sizeof why);
    check(ok, name, why);
out:
    msf_stop(&f);
}

/* A file emptied under its mapping keeps the page the mapping took, past its
 * new end of 0. The cleaner frees the object once the mapping and the fd are
 * gone, emptying it of that page: an object of size 0 with pages crashed
 * roottask there.
 */
static void ptp_emptied_file_freed(void)
{
    const char *name = "an emptied mapped file's object is freed";
    char detail[64] = "range server or mapping setup failed";
    struct msf f;
    bool ok = false;
    long zombies = -1;

    if (msf_start_short(&f, 100, PTP_PAGE)) {
        f.map[10] = 'a';
        sticky_range_empty();
        ok = msync(f.map, PTP_PAGE, MS_SYNC) == 0;
        if (!ok)
            snprintf(detail, sizeof detail, "msync errno %d", errno);
    }
    msf_stop(&f);
    if (ok) {
        for (int i = 0; i < 500 && (zombies = kstats_value("mmapfd.zombies")) > 0;
             i++)
            sleep_ms(20);
        snprintf(detail, sizeof detail, "%ld zombies left", zombies);
        ok = zombies == 0;
    }
    check(ok, name, detail);
}

/* Somebody else appends to the file while the mapping's page holds a store,
 * and the store came first: taking the new size keeps both, the store and the
 * appended bytes.
 */
static void ptp_msync_grown_dirty(void)
{
    const char *name = "msync keeps a store and the bytes appended after it";
    struct msf f;
    char why[128];
    bool ok;

    if (!msf_start_short(&f, 100, PTP_PAGE)) {
        test_fail(name, "range server or mapping setup failed");
        goto out;
    }
    f.map[50] = 'h';
    sticky_range_size(PTP_PAGE);
    if (pwrite(f.fd, "x", 1, 1000) != 1) {
        test_fail(name, "write into the grown part failed");
        goto out;
    }
    f.map[2000] = 'g';
    ok = msf_sync_gives(&f, f.map, PTP_PAGE, 0, 1000, 'x', why, sizeof why);
    if (ok && !(msf_file_is(&f, 50, 1, 'h') && msf_file_is(&f, 2000, 1, 'g') &&
                f.map[1000] == 'x')) {
        snprintf(why, sizeof why, "a store or the appended byte is lost");
        ok = false;
    }
    check(ok, name, why);
out:
    msf_stop(&f);
}

/* A growth over more cached pages than one step reads, in several runs that
 * the step's limit cuts through, with a store to one of them: the size follows
 * the pages read, no page the file has bytes for is written as zeros, and the
 * call returns with the store in the file.
 */
static void ptp_msync_grown_cap(void)
{
    const char *name = "msync takes a large growth a few pages at a time";
    static unsigned char bytes[40 * PTP_PAGE - 100];
    static const unsigned pages[] = {15, 16, 17};
    struct msf f;
    void *other = MAP_FAILED;
    char why[128] = "setup failed";
    bool ok = false;

    if (!msf_start_short(&f, 40 * PTP_PAGE, 40 * PTP_PAGE)) {
        test_fail(name, "range server or mapping setup failed");
        goto out;
    }
    sticky_range_size(100); /* the pages past it are zeros in the cache */
    other = mmap(NULL, PTP_PAGE, PROT_READ, MAP_SHARED, f.fd, 0);
    {
        /* Pages 15 to 17 are cached, a run that the first step's limit (16
         * pages) cuts through, with others around them not.
         */
        volatile char touch = (char) (f.map[15 * PTP_PAGE] +
                                      f.map[16 * PTP_PAGE] +
                                      f.map[17 * PTP_PAGE]);

        (void) touch;
    }
    memset(bytes, 'x', sizeof bytes);
    sticky_range_size(40 * PTP_PAGE);
    if (other != MAP_FAILED &&
        pwrite(f.fd, bytes, sizeof bytes, 100) == (ssize_t) sizeof bytes) {
        f.map[16 * PTP_PAGE + 100] = 'S'; /* in the page the cut ends at */
        snprintf(why, sizeof why, "msync failed");
        ok = msync(f.map, 40 * PTP_PAGE, MS_SYNC) == 0;
        for (size_t i = 0; ok && i < sizeof pages / sizeof pages[0]; ++i) {
            if (f.map[pages[i] * PTP_PAGE + 5] != 'x') {
                snprintf(why, sizeof why, "page %u was not read", pages[i]);
                ok = false;
            } else if (!msf_file_is(&f, pages[i] * PTP_PAGE + 5, 1, 'x')) {
                snprintf(why, sizeof why, "page %u was written as zeros",
                         pages[i]);
                ok = false;
            }
        }
        if (ok && !msf_file_is(&f, 16 * PTP_PAGE + 100, 1, 'S')) {
            snprintf(why, sizeof why, "the store did not reach the file");
            ok = false;
        }
    }
    check(ok, name, why);
out:
    if (other != MAP_FAILED)
        (void) munmap(other, PTP_PAGE);
    msf_stop(&f);
}

/* A file of three pages that the object knows as 100 bytes, with pages 0 to 2
 * of a mapping cached: the file then has 'x' from byte 100 on, and the next
 * write-back reads it into those pages.
 */
static bool msf_start_growing(struct msf *f, void **other)
{
    static unsigned char bytes[3 * PTP_PAGE];

    if (!msf_start_short(f, 4 * PTP_PAGE, 4 * PTP_PAGE))
        return false;
    sticky_range_size(100);
    *other = mmap(NULL, PTP_PAGE, PROT_READ, MAP_SHARED, f->fd, 0);
    {
        volatile char touch = (char) (f->map[1] + f->map[PTP_PAGE] +
                                      f->map[2 * PTP_PAGE]);

        (void) touch;
    }
    memset(bytes, 'x', sizeof bytes);
    sticky_range_size(3 * PTP_PAGE);
    return *other != MAP_FAILED &&
           pwrite(f->fd, bytes, 3 * PTP_PAGE - 100, 100) ==
               (ssize_t) (3 * PTP_PAGE - 100);
}

struct msf_sync {
    void *map;
    int rc;
    size_t len; /* 0: four pages */
    int flags;  /* 0: MS_SYNC */
    int err;    /* errno when rc is -1 */
};

static void *msf_sync_thread(void *arg)
{
    struct msf_sync *m = arg;

    m->rc = msync(m->map, m->len ? m->len : 4 * PTP_PAGE,
                  m->flags ? m->flags : MS_SYNC);
    m->err = m->rc ? errno : 0;
    return NULL;
}

/* Wait until the file's server holds a read. */
static bool msf_read_held(void)
{
    for (int i = 0; i < 1000; ++i) {
        if (sticky_range_read_held())
            return true;
        sleep_ms(5);
    }
    return false;
}

/* Stores made while a growth waits for the file's server reach the file,
 * whether the read it waits for succeeds or fails. A read that fails leaves the
 * pages read before it with the file's bytes, and the others as they were.
 */
static void ptp_store_during_growth(bool fails, const char *name)
{
    struct msf f;
    struct msf_sync m = {.rc = -2};
    void *other = MAP_FAILED;
    char why[128] = "setup failed";
    pthread_t t;
    bool held = false, started = false, ok = false;

    if (!msf_start_growing(&f, &other)) {
        test_fail(name, "range server or mapping setup failed");
        goto out;
    }
    m.map = f.map;
    sticky_range_read_hold(2 * PTP_PAGE); /* the third page waits */
    started = pthread_create(&t, NULL, msf_sync_thread, &m) == 0;
    held = started && msf_read_held();
    if (held) {
        f.map[PTP_PAGE + 200] = 's';
        f.map[2 * PTP_PAGE + 5] = 't';
        if (fails)
            sticky_range_read_fail(2 * PTP_PAGE);
    }
    sticky_range_read_hold(0);
    if (started)
        (void) pthread_join(t, NULL);
    sticky_range_read_fail(0);
    snprintf(why, sizeof why, "held %d, msync %d; reads %d and %d", held, m.rc,
             f.map[PTP_PAGE + 5], f.map[2 * PTP_PAGE + 7]);
    ok = held && m.rc == (fails ? -1 : 0) && f.map[PTP_PAGE + 5] == 'x' &&
         f.map[2 * PTP_PAGE + 7] == (fails ? 0 : 'x');
    ok = ok && msf_sync_gives(&f, f.map, 4 * PTP_PAGE, 0, 2 * PTP_PAGE + 5,
                              't', why, sizeof why);
    if (ok && !msf_file_is(&f, PTP_PAGE + 200, 1, 's')) {
        snprintf(why, sizeof why, "the store to the second page is lost");
        ok = false;
    }
    check(ok, name, why);
out:
    sticky_range_read_hold(0);
    sticky_range_read_fail(0);
    if (other != MAP_FAILED)
        (void) munmap(other, PTP_PAGE);
    msf_stop(&f);
}

/* A growth whose look for the stores fails leaves the page it was about to
 * fill: it zeros nothing. Both pages are cached, and every collection fails, the
 * write-back's first and then the growth's look at page 0, whose store lies past
 * the size the object knows. The retry reads the file's bytes around the store.
 */
static void ptp_growth_collect_fails(void)
{
    const char *name = "a growth whose collection fails keeps a store";
    struct msf f;
    void *other;
    char why[128] = "setup failed";
    bool ok;

    if (!msf_start_short(&f, 2 * PTP_PAGE, 2 * PTP_PAGE)) {
        test_fail(name, "range server or mapping setup failed");
        goto out;
    }
    sticky_range_size(100);
    /* The object takes the size from this MAP. The view goes again, so that the
     * collection that fails is of the mapping with the stores.
     */
    other = mmap(NULL, PTP_PAGE, PROT_READ, MAP_SHARED, f.fd, 0);
    if (other == MAP_FAILED || munmap(other, PTP_PAGE) != 0) {
        test_fail(name, why);
        goto out;
    }
    sticky_range_size(2 * PTP_PAGE); /* the object's size lags */
    f.map[200] = 'u';
    f.map[PTP_PAGE + 5] = 'v';
    if (inject_run("fail-msync", "collect-all", NULL) != 0) {
        test_fail(name, "fail-msync refused");
        goto out;
    }
    ok = msync(f.map, 2 * PTP_PAGE, MS_SYNC) == -1 && errno == ENOMEM &&
         inject_run("msync-failed", "collect-all", NULL) == 0 &&
         inject_run("fail-msync", "off", NULL) == 0 &&
         msf_sync_gives(&f, f.map, 2 * PTP_PAGE, 0, 200, 'u', why, sizeof why);
    if (ok && !msf_file_is(&f, PTP_PAGE + 5, 1, 'v')) {
        snprintf(why, sizeof why, "the store to the second page is lost");
        ok = false;
    }
    check(ok, name, why);
out:
    msf_stop(&f);
}

/* A store past the size the object knows, in a page that reaches past it, and a
 * growth whose read of that page fails, in an msync or in a munmap: the
 * write-back writes the page up to the size only, and the page stays modified.
 * The msync that reads the file's bytes later keeps the store and writes it.
 */
static void ptp_growth_fails_over_store(bool unmap, const char *name)
{
    struct msf f;
    void *other = MAP_FAILED;
    char why[128] = "setup failed";
    bool ok;
    int rc, err;

    if (!msf_start_growing(&f, &other)) {
        test_fail(name, "range server or mapping setup failed");
        goto out;
    }
    f.map[200] = 's';
    sticky_range_read_fail(100); /* the growth's first read */
    errno = 0;
    if (unmap) {
        rc = munmap(f.map, 4 * PTP_PAGE);
        if (rc == 0)
            f.map = MAP_FAILED;
    } else {
        rc = msync(f.map, 4 * PTP_PAGE, MS_SYNC);
    }
    err = errno;
    sticky_range_read_fail(0);
    snprintf(why, sizeof why, "the failing call returned %d, errno %d", rc, err);
    ok = unmap ? rc == 0 : rc == -1 && err == EIO;
    ok = ok && msf_sync_gives(&f, other, PTP_PAGE, 0, 200, 's', why,
                              sizeof why);
    if (ok && !msf_file_is(&f, 1000, 1, 'x')) {
        snprintf(why, sizeof why, "the file's own byte was written over");
        ok = false;
    }
    check(ok, name, why);
out:
    sticky_range_read_fail(0);
    if (other != MAP_FAILED)
        (void) munmap(other, PTP_PAGE);
    msf_stop(&f);
}

/* A collection that fails once at munmap, or a look at the bits that fails in
 * an invalidation, counts no page as stored: a page nobody stored to is not
 * written over what another writer has put in the file since, and the store
 * that was made still gets there. The invalidation's failed look is at page 0,
 * the first it looks at, which is clean and whose file byte has changed: it
 * keeps its old byte, as no look said it holds no store, while page 3, clean
 * too, takes the file's new byte, and the call then fails with the look's
 * ENOMEM. Its store is on page 1, so that page 0 is not passed over only for a
 * dirty bit.
 */
static void ptp_failed_collect_invents_nothing(bool invalidate,
                                               const char *name)
{
    struct msf f;
    void *keep = MAP_FAILED;
    size_t stored = invalidate ? PTP_PAGE : 0;
    char why[128] = "setup failed";
    char z = 'Z', was = 0, now = 0;
    bool ok = false;
    int rc, err;

    if (!msf_start(&f) || (keep = mmap(NULL, MSF_LEN, PROT_READ, MAP_SHARED,
                                       f.fd, 0)) == MAP_FAILED) {
        test_fail(name, why);
        goto out;
    }
    {
        volatile char touch = (char) (f.map[0] + f.map[PTP_PAGE] +
                                      f.map[3 * PTP_PAGE]);

        (void) touch;
    }
    was = (char) f.map[0];
    now = was == 'Y' ? 'X' : 'Y';
    f.map[stored] = 'm';
    if (pwrite(f.fd, &z, 1, 3 * PTP_PAGE) != 1 ||
        (invalidate && pwrite(f.fd, &now, 1, 0) != 1) ||
        inject_run("fail-msync", "collect", NULL) != 0) {
        test_fail(name, why);
        goto out;
    }
    errno = 0;
    if (invalidate) {
        rc = msync(f.map, MSF_LEN, MS_INVALIDATE);
        err = errno;
        ok = rc == -1 && err == ENOMEM; /* the look's error, after the rest */
    } else {
        rc = munmap(f.map, MSF_LEN);
        err = errno;
        f.map = MAP_FAILED;
        ok = rc == 0;
    }
    snprintf(why, sizeof why, "the failing call returned %d, errno %d", rc,
             err);
    if (ok && invalidate) {
        volatile unsigned char *m = f.map;

        ok = m[0] == (unsigned char) was && m[PTP_PAGE] == 'm' &&
             m[3 * PTP_PAGE] == 'Z';
        if (!ok)
            snprintf(why, sizeof why,
                     "pages 0, 1, 3 hold %d, %d, %d (want %d, %d, %d)", m[0],
                     m[PTP_PAGE], m[3 * PTP_PAGE], (unsigned char) was, 'm',
                     'Z');
    }
    ok = ok && inject_run("msync-failed", "collect", NULL) == 0 &&
         msf_sync_gives(&f, keep, MSF_LEN, 0, stored, 'm', why, sizeof why);
    if (ok && (!msf_file_is(&f, 3 * PTP_PAGE, 1, 'Z') ||
               (invalidate && !msf_file_is(&f, 0, 1, (unsigned char) now)))) {
        snprintf(why, sizeof why,
                 "a page nobody stored to was written over the file");
        ok = false;
    }
    check(ok, name, why);
out:
    if (keep != MAP_FAILED)
        (void) munmap(keep, MSF_LEN);
    msf_stop(&f);
}

/* A page with a store that the write-back could not write, then wholly past a
 * shrunk file: it holds nothing the file can take, and does not hold back the
 * reload a changed file gets.
 */
static void ptp_reload_after_shrink(void)
{
    const char *name = "a shrunk file's lost page does not hold back a reload";
    struct msf f;
    void *other = MAP_FAILED, *again = MAP_FAILED;
    char why[128] = "setup failed";
    bool ok = false;

    if (!msf_start(&f)) {
        test_fail(name, "range server or mapping setup failed");
        goto out;
    }
    f.map[PTP_PAGE + 5] = 'a';
    if (inject_run("fail-msync", "write", NULL) != 0) {
        test_fail(name, "fail-msync refused");
        goto out;
    }
    ok = msync(f.map, MSF_LEN, MS_SYNC) == -1;
    (void) inject_run("fail-msync", "off", NULL);
    if (ok) {
        sticky_range_size(100);
        other = mmap(NULL, PTP_PAGE, PROT_READ, MAP_SHARED, f.fd, 0);
        ok = other != MAP_FAILED && pwrite(f.fd, "N", 1, 50) == 1;
    }
    if (ok) {
        sticky_range_mtime(5000);
        again = mmap(NULL, PTP_PAGE, PROT_READ, MAP_SHARED, f.fd, 0);
        ok = again != MAP_FAILED;
        snprintf(why, sizeof why, "the mapping reads %d, not the reload",
                 f.map[50]);
        ok = ok && f.map[50] == 'N';
    }
    check(ok, name, why);
out:
    if (other != MAP_FAILED)
        (void) munmap(other, PTP_PAGE);
    if (again != MAP_FAILED)
        (void) munmap(again, PTP_PAGE);
    msf_stop(&f);
}

/* A read() into a read-only shared mapping of a file fails, and writes nothing:
 * the page is not stored to, and no write-back puts the bytes in the file.
 */
static void ptp_read_into_readonly(void)
{
    const char *name = "read into a read-only shared mapping fails";
    struct msf f;
    char why[128] = "setup failed";
    static const char long_data[1000] = {'K'}; /* not a short message */
    int fds[2] = {-1, -1};
    bool ok = false;

    if (!msf_start(&f)) {
        test_fail(name, "range server or mapping setup failed");
        goto out;
    }
    {
        char tail = 'T';
        volatile char touch = f.map[PTP_PAGE + 1];

        (void) touch;
        ok = pwrite(f.fd, &tail, 1, PTP_PAGE) == 1 &&
             msync(f.map, MSF_LEN, MS_SYNC) == 0 &&
             mprotect(f.map + PTP_PAGE, PTP_PAGE, PROT_READ) == 0 &&
             pipe(fds) == 0 && write(fds[1], long_data, sizeof long_data) ==
                 (ssize_t) sizeof long_data;
    }
    if (ok) {
        ssize_t n;

        errno = 0;
        n = read(fds[0], f.map + PTP_PAGE, sizeof long_data);
        snprintf(why, sizeof why, "read returned %zd errno %d", n, errno);
        ok = n == -1 && errno == EFAULT;
    }
    if (ok) {
        (void) mprotect(f.map + PTP_PAGE, PTP_PAGE, PROT_READ | PROT_WRITE);
        ok = msf_sync_gives(&f, f.map, MSF_LEN, 0, PTP_PAGE, 'T', why,
                            sizeof why);
    }
    check(ok, name, why);
out:
    if (fds[0] >= 0) {
        close(fds[0]);
        close(fds[1]);
    }
    msf_stop(&f);
}

/* A store past the end of a shrunk file is not part of the file: after the file
 * grows again the page holds the file's bytes, not the store.
 */
static void ptp_msync_store_past_shrunk(void)
{
    const char *name = "msync drops a store past a shrunk file's end";
    struct msf f;
    char why[128] = "setup failed";
    bool ok = false;

    if (!msf_start_short(&f, 2 * PTP_PAGE, 2 * PTP_PAGE)) {
        test_fail(name, "range server or mapping setup failed");
        goto out;
    }
    sticky_range_size(100);
    ok = msync(f.map, 2 * PTP_PAGE, MS_SYNC) == 0;
    f.map[PTP_PAGE + 5] = 'a';
    ok = ok && msync(f.map, 2 * PTP_PAGE, MS_SYNC) == 0;
    sticky_range_size(2 * PTP_PAGE);
    ok = ok && msync(f.map, 2 * PTP_PAGE, MS_SYNC) == 0 &&
         !msf_file_is(&f, PTP_PAGE + 5, 1, 'a');
    snprintf(why, sizeof why, "the store past the end reached the file");
    check(ok, name, why);
out:
    msf_stop(&f);
}

/* A file that grows while only a read-only mapping has its page, with no change
 * of mtime: a writable mapping made after must not write zeros over the new
 * bytes.
 */
static void ptp_msync_grown_before_write(void)
{
    const char *name = "msync keeps bytes appended before the writable mmap";
    struct msf f;
    void *ro = MAP_FAILED, *rw;
    char why[128] = "setup or the writable mmap failed";
    bool ok = false;

    if (!msf_start_short(&f, 100, PTP_PAGE) ||
        (ro = mmap(NULL, PTP_PAGE, PROT_READ, MAP_SHARED, f.fd, 0)) ==
            MAP_FAILED ||
        munmap(f.map, PTP_PAGE) != 0) {
        test_fail(name, "range server or mapping setup failed");
        goto out;
    }
    f.map = MAP_FAILED;
    sticky_range_size(PTP_PAGE);
    if (pwrite(f.fd, "x", 1, 1000) == 1) {
        rw = mmap(NULL, PTP_PAGE, PROT_READ | PROT_WRITE, MAP_SHARED, f.fd, 0);
        if (rw != MAP_FAILED) {
            f.map = rw;
            f.map[50] = 'h';
            ok = msf_sync_gives(&f, f.map, PTP_PAGE, 0, 1000, 'x', why,
                                sizeof why) &&
                 msf_file_is(&f, 50, 1, 'h');
        }
    }
    check(ok, name, why);
out:
    if (ro != MAP_FAILED)
        (void) munmap(ro, PTP_PAGE);
    msf_stop(&f);
}

/* A page wholly past a size the object once had is written each time. */
static void ptp_msync_page_past_size(void)
{
    const char *name = "msync writes a page again after a shrink and regrowth";
    struct msf f;
    void *other = MAP_FAILED;
    char why[128] = "the second mmap failed";
    bool ok;

    if (!msf_start_short(&f, 2 * PTP_PAGE, 2 * PTP_PAGE)) {
        test_fail(name, "range server or mapping setup failed");
        goto out;
    }
    sticky_range_size(100);
    other = mmap(NULL, PTP_PAGE, PROT_READ, MAP_SHARED, f.fd, 0);
    sticky_range_size(2 * PTP_PAGE);
    /* The write-back takes the file's size again before the stores. */
    ok = other != MAP_FAILED && msync(f.map, 2 * PTP_PAGE, MS_SYNC) == 0;
    for (int c = '1'; ok && c <= '2'; ++c) {
        f.map[PTP_PAGE] = (unsigned char) c;
        ok = msf_sync_gives(&f, f.map + PTP_PAGE, PTP_PAGE, 0, PTP_PAGE, c, why,
                            sizeof why);
    }
    check(ok, name, why);
out:
    if (other != MAP_FAILED)
        (void) munmap(other, PTP_PAGE);
    msf_stop(&f);
}

/* A file truncated and grown again: what a page held past the truncation is not
 * written back.
 */
static void ptp_msync_shrunk(void)
{
    const char *name = "msync does not return bytes a truncation removed";
    static const char zeros[PTP_PAGE];
    struct msf f;
    void *other = MAP_FAILED;
    char why[128] = "setup failed";
    bool ok;

    if (!msf_start(&f)) {
        test_fail(name, "range server or mapping setup failed");
        goto out;
    }
    f.map[2000] = 'o';
    ok = msf_sync_gives(&f, f.map, PTP_PAGE, 0, 2000, 'o', why, sizeof why);
    sticky_range_size(100);
    sticky_range_mtime(2000);
    other = mmap(NULL, PTP_PAGE, PROT_READ, MAP_SHARED, f.fd, 0);
    sticky_range_size(MSF_LEN);
    ok = ok && other != MAP_FAILED &&
         pwrite(f.fd, zeros, PTP_PAGE - 100, 100) == PTP_PAGE - 100 &&
         msf_sync_gives(&f, f.map, PTP_PAGE, 0, 2000, 0, why, sizeof why);
    check(ok && f.map[2000] == 0, name, why);
out:
    if (other != MAP_FAILED)
        (void) munmap(other, PTP_PAGE);
    msf_stop(&f);
}

/* One page that cannot be written does not keep the others back. */
static void ptp_msync_walks_on(void)
{
    const char *name = "msync writes the pages after one that fails";
    struct msf f;
    int rc, err, writes, end;
    char why[128];

    if (!msf_start(&f)) {
        test_fail(name, "range server or mapping setup failed");
        goto out;
    }
    memset(f.map, 'w', 3 * PTP_PAGE);
    if (inject_run("fail-msync", "write", NULL) != 0) {
        test_fail(name, "fail-msync refused");
        goto out;
    }
    errno = 0;
    rc = msync(f.map, 3 * PTP_PAGE, MS_SYNC);
    err = errno;
    sticky_range_written(&writes, &end);
    snprintf(why, sizeof why, "msync %d errno %d, %d writes to %d", rc, err,
             writes, end);
    check(rc == -1 && err == EIO && writes == 2 &&
              msf_file_is(&f, PTP_PAGE, PTP_PAGE, 'w') &&
              msf_file_is(&f, 2 * PTP_PAGE, PTP_PAGE, 'w') &&
              msync(f.map, 3 * PTP_PAGE, MS_SYNC) == 0 &&
              msf_file_is(&f, 0, PTP_PAGE, 'w'),
          name, why);
out:
    msf_stop(&f);
}

/* A file server that gives fewer bytes than it claims, as a grown file's new
 * bytes are read: what it did not give reads as nothing new, not as whatever the
 * reader's buffer held.
 */
static void ptp_msync_read_overclaimed(void)
{
    const char *name = "msync takes no bytes a read only claims";
    static unsigned char grown[512];
    struct msf f;
    char why[128] = "setup failed";
    bool ok;

    if (!msf_start_short(&f, 100, PTP_PAGE)) {
        test_fail(name, "range server or mapping setup failed");
        goto out;
    }
    sticky_range_size(PTP_PAGE);
    memset(grown, 'x', 256);
    memset(grown + 256, 'y', 256);
    ok = pwrite(f.fd, grown, sizeof grown, 100) == (ssize_t) sizeof grown;
    sticky_range_read_short(8, 356); /* the second read of the growth on */
    ok = ok && msf_sync_gives(&f, f.map, PTP_PAGE, 0, 0, 0, why, sizeof why);
    sticky_range_read_short(0, 0);
    if (ok) {
        snprintf(why, sizeof why, "page reads %d %d %d", f.map[100 + 255],
                 f.map[100 + 256], f.map[100 + 511]);
        ok = f.map[100 + 256] == 'y' && f.map[100 + 511] == 0;
    }
    check(ok, name, why);
out:
    sticky_range_read_short(0, 0);
    msf_stop(&f);
}

/* A growth whose reads fail partway, and the file truncated back before the
 * next look: what had been read does not come back with a later growth.
 */
static void ptp_msync_growth_fails(void)
{
    const char *name = "msync forgets a growth that failed partway";
    static unsigned char bytes[PTP_PAGE - 100];
    struct msf f;
    char why[128] = "setup failed";
    bool ok;

    if (!msf_start_short(&f, 100, PTP_PAGE)) {
        test_fail(name, "range server or mapping setup failed");
        goto out;
    }
    sticky_range_size(PTP_PAGE);
    memset(bytes, 'x', sizeof bytes);
    ok = pwrite(f.fd, bytes, sizeof bytes, 100) == (ssize_t) sizeof bytes;
    sticky_range_read_fail(356);
    ok = ok && msf_sync_gives(&f, f.map, PTP_PAGE, EIO, 0, 0, why, sizeof why);
    sticky_range_read_fail(0);
    sticky_range_size(100);
    ok = ok && msync(f.map, PTP_PAGE, MS_SYNC) == 0;
    memset(bytes, 0, sizeof bytes);
    sticky_range_size(PTP_PAGE);
    ok = ok && pwrite(f.fd, bytes, sizeof bytes, 100) == (ssize_t) sizeof bytes &&
         msf_sync_gives(&f, f.map, PTP_PAGE, 0, 100, 0, why, sizeof why);
    check(ok && f.map[100] == 0, name, why);
out:
    sticky_range_read_fail(0);
    msf_stop(&f);
}

/* A growth whose read fails does not keep the pages below the old end from the
 * file: the store to the first page is written, and the call reports the error
 * of the growth.
 */
static void ptp_msync_growth_fails_below(void)
{
    const char *name = "msync writes the pages below a growth that failed";
    static unsigned char bytes[PTP_PAGE - 100];
    struct msf f;
    char why[128] = "setup failed";
    bool ok;

    if (!msf_start_short(&f, PTP_PAGE + 100, 2 * PTP_PAGE)) {
        test_fail(name, "range server or mapping setup failed");
        goto out;
    }
    f.map[0] = 'c';
    sticky_range_size(2 * PTP_PAGE);
    memset(bytes, 'x', sizeof bytes);
    ok = pwrite(f.fd, bytes, sizeof bytes, PTP_PAGE + 100) ==
         (ssize_t) sizeof bytes;
    sticky_range_read_fail(PTP_PAGE + 100 + 256);
    ok = ok && msf_sync_gives(&f, f.map, 2 * PTP_PAGE, EIO, 0, 'c', why,
                              sizeof why);
    check(ok, name, why);
out:
    sticky_range_read_fail(0);
    msf_stop(&f);
}

/* Unmapping a read-only mapping writes nothing for the writable one. */
static void ptp_munmap_reader(void)
{
    const char *name = "unmapping a read-only mapping writes nothing";
    struct msf f;
    void *other = MAP_FAILED;
    int writes = -1, end;
    char why[64];

    if (!msf_start(&f) || (other = mmap(NULL, MSF_LEN, PROT_READ, MAP_SHARED,
                                        f.fd, 0)) == MAP_FAILED) {
        test_fail(name, "range server or mapping setup failed");
        goto out;
    }
    f.map[0] = 'r'; /* the writable mapping has a store, which is not this one's */
    if (munmap(other, MSF_LEN) == 0)
        sticky_range_written(&writes, &end);
    snprintf(why, sizeof why, "%d writes", writes);
    check(writes == 0, name, why);
out:
    msf_stop(&f);
}

/* The range file with no mapping in this process, stored and open. */
static bool msf_start_unmapped(struct msf *f)
{
    f->len = MSF_LEN;
    f->map = MAP_FAILED;
    f->fd = -1;
    f->ro = sticky_range_start();
    if (f->ro < 0)
        return false;
    sticky_range_store();
    f->fd = open("/k86-sticky/file", O_RDWR);
    return f->fd >= 0;
}

/* An msync whose process is killed stops between pages: the exit's unmap then
 * writes the pages the msync had not reached, and not the first again. A write
 * armed to fail meets the exit's unmap, not the msync, which has stopped before
 * it: that page stays unwritten, and the other two are written. An msync that
 * did not stop would have met the failure itself, and the exit's unmap would
 * have written the page.
 */
static void ptp_msync_killed(void)
{
    const char *name = "msync of a killed process stops between pages";
    struct msf f;
    int writes = -1, end, status = 0;
    char why[96] = "setup, child or window failed";
    pid_t pid = -1;
    bool held = false;
    void *ro = MAP_FAILED;

    if (!msf_start_unmapped(&f) ||
        (ro = mmap(NULL, MSF_LEN, PROT_READ, MAP_SHARED, f.fd, 0)) ==
            MAP_FAILED) {
        test_fail(name, why);
        goto out;
    }
    pid = sticky_range_child("msync-killed");
    if (pid != -1 && sticky_range_child_ready()) {
        for (int i = 0; !held && i < 500; ++i) {
            held = test_window_arm(PGRP_WINDOW_ACTIVE, PGRP_WINDOW_MSYNC_PAGE);
            if (!held)
                (void) nanosleep(&(struct timespec) {.tv_nsec = 10000000}, NULL);
        }
    }
    if (held && inject_run("fail-msync", "write", NULL) != 0)
        held = false;
    if (pid != -1) {
        (void) kill(pid, SIGKILL);
        (void) test_waitpid(pid, &status);
    }
    if (held) {
        /* The exit unmaps after the parent may have reaped the child. */
        for (int i = 0; writes < 3 && i < 500; ++i) {
            (void) nanosleep(&(struct timespec) {.tv_nsec = 10000000}, NULL);
            sticky_range_written(&writes, &end);
        }
        (void) nanosleep(&(struct timespec) {.tv_sec = 1}, NULL);
        sticky_range_written(&writes, &end);
        snprintf(why, sizeof why, "%d writes, want 3", writes);
    }
    check(writes == 3 && msf_file_is(&f, 0, 1, 'q') &&
              msf_file_is(&f, PTP_PAGE, 1, 'A') &&
              msf_file_is(&f, 3 * PTP_PAGE, 1, 'q'),
          name, why);
out:
    (void) test_window_arm(PGRP_WINDOW_NONE, 0);
    if (ro != MAP_FAILED)
        (void) munmap(ro, MSF_LEN);
    msf_stop(&f);
}

/* A store made while msync(MS_INVALIDATE) has written a page and not yet read
 * it again would be lost if the read went over it: it stays, for the next msync.
 */
/* A child of the range server's file ends with status 0. */
static void ptp_msync_child(const char *what, const char *name)
{
    struct msf f;
    int status = 0;
    char why[64] = "setup or child failed";
    pid_t pid = -1;
    void *ro = MAP_FAILED;

    /* The mapping keeps the server's file once the child is gone. */
    if (msf_start_unmapped(&f) &&
        (ro = mmap(NULL, MSF_LEN, PROT_READ, MAP_SHARED, f.fd, 0)) !=
            MAP_FAILED)
        pid = sticky_range_child(what);
    if (pid != -1 && test_waitpid(pid, &status) == pid)
        snprintf(why, sizeof why, "child status %#x", status);
    check(pid != -1 && status == 0, name, why);
    (void) test_window_arm(PGRP_WINDOW_NONE, 0);
    if (ro != MAP_FAILED)
        (void) munmap(ro, MSF_LEN);
    msf_stop(&f);
}

/* msync(MS_INVALIDATE) alone writes nothing, and drops no store: a later
 * write-back still has it.
 */
static void ptp_msync_invalidate_alone(void)
{
    const char *name = "msync invalidate alone keeps a store";
    void *view = MAP_FAILED;
    struct msf f;
    char why[128] = "setup failed";
    bool ok;

    if (!msf_start_short(&f, 100, PTP_PAGE)) {
        test_fail(name, "range server or mapping setup failed");
        goto out;
    }
    f.map[50] = 'h';
    ok = msync(f.map, PTP_PAGE, MS_INVALIDATE) == 0;
    /* The page was not dropped: a new view still has the store. */
    view = mmap(NULL, PTP_PAGE, PROT_READ, MAP_SHARED, f.fd, 0);
    ok = ok && view != MAP_FAILED && ((unsigned char *) view)[50] == 'h';
    snprintf(why, sizeof why, "a new view of the page lost the store");
    ok = ok && msf_sync_gives(&f, f.map, PTP_PAGE, 0, 50, 'h', why, sizeof why);
    check(ok, name, why);
out:
    if (view != MAP_FAILED)
        (void) munmap(view, PTP_PAGE);
    msf_stop(&f);
}

struct msf_unmap {
    void *map;
    size_t len;
    int rc;
};

static void *msf_unmap_thread(void *arg)
{
    struct msf_unmap *u = arg;

    u->rc = munmap(u->map, u->len);
    return NULL;
}

/* A process that stores to a mapping of the file and ends, with no msync and
 * no munmap of its own, has its stores written by the exit's unmap, and only
 * the pages it stored to.
 */
static void ptp_exit_stores(const char *what, const char *name)
{
    struct msf f;
    int writes = -1, end = 0, status = -1;
    char why[128] = "setup or child failed";
    pid_t pid = -1;
    void *ro = MAP_FAILED;

    if (msf_start_unmapped(&f) &&
        (ro = mmap(NULL, MSF_LEN, PROT_READ, MAP_SHARED, f.fd, 0)) !=
            MAP_FAILED)
        pid = sticky_range_child(what);
    if (pid != -1 && test_waitpid(pid, &status) == pid && status == 0) {
        /* The exit unmaps after the parent may have reaped the child. */
        for (int i = 0; writes < 2 && i < 500; ++i) {
            sticky_range_written(&writes, &end);
            if (writes < 2)
                (void) nanosleep(&(struct timespec) {.tv_nsec = 10000000},
                                 NULL);
        }
        snprintf(why, sizeof why, "%d writes to %d, child status %#x", writes,
                 end, status);
    }
    check(writes == 2 && end == (int) PTP_PAGE + PTP_PAGE &&
              msf_file_is(&f, 0, 1, 'x') && msf_file_is(&f, PTP_PAGE + 5, 1, 'y'),
          name, why);
    if (ro != MAP_FAILED)
        (void) munmap(ro, MSF_LEN);
    msf_stop(&f);
}

/* A munmap whose collection of the entries fails every time still removes the
 * entries (the child finds the range gone), and the stores reach the file by a
 * write-back through another mapping. A page without one is not written over
 * what the file was given meanwhile, unless (lost) even the look at the bits
 * fails, when every page counts as stored.
 */
static void ptp_munmap_persistent_failure(bool lost, const char *name)
{
    struct msf f;
    int status = -1;
    char why[128] = "setup or child failed";
    pid_t pid = -1;
    void *ro = MAP_FAILED;
    char z = 'Z';
    bool ok = false;

    if (msf_start_unmapped(&f) &&
        (ro = mmap(NULL, MSF_LEN, PROT_READ, MAP_SHARED, f.fd, 0)) !=
            MAP_FAILED &&
        pwrite(f.fd, &z, 1, 3 * PTP_PAGE) == 1)
        pid = sticky_range_child(lost ? "munmap-lost" : "munmap-persist");
    if (pid != -1 && test_waitpid(pid, &status) == pid) {
        snprintf(why, sizeof why, "child status %#x", status);
        ok = status == SIGSEGV &&
             msf_sync_gives(&f, ro, MSF_LEN, 0, 0, 'x', why, sizeof why) &&
             msf_file_is(&f, PTP_PAGE + 5, 1, 'y');
        if (ok && !lost && !msf_file_is(&f, 3 * PTP_PAGE, 1, 'Z')) {
            snprintf(why, sizeof why,
                     "a page nobody stored to was written over the file");
            ok = false;
        }
    }
    check(ok, name, why);
    if (ro != MAP_FAILED)
        (void) munmap(ro, MSF_LEN);
    msf_stop(&f);
}

/* The lock word of a robust mutex that the kernel marks dead for the thread
 * that ended holding it is a store to the page it lies in.
 */
static void ptp_robust_word_stored(void)
{
    ptp_msync_child("robust-word",
                    "a robust mutex word the kernel marks is written");
}

/* Reads into a mapping never reach a page the file has not got bytes for: a
 * long read over a page that holds a store already (its dirty bit is set)
 * keeps both the store and the bytes read.
 */
static void ptp_long_read_over_dirty(void)
{
    const char *name = "a long read into a page already stored to is written";
    struct msf f;
    char why[128] = "setup failed";
    static const char long_data[1000] = {'L'};
    int fds[2] = {-1, -1};
    bool ok = false;

    if (!msf_start(&f)) {
        test_fail(name, "range server or mapping setup failed");
        goto out;
    }
    f.map[2 * PTP_PAGE + 2000] = 'd'; /* its dirty bit is set */
    ok = pipe(fds) == 0 &&
         write(fds[1], long_data, sizeof long_data) == (ssize_t) sizeof long_data &&
         read(fds[0], f.map + 2 * PTP_PAGE, sizeof long_data) ==
             (ssize_t) sizeof long_data;
    ok = ok && msf_sync_gives(&f, f.map, MSF_LEN, 0, 2 * PTP_PAGE, 'L',
                              why, sizeof why);
    if (ok && !msf_file_is(&f, 2 * PTP_PAGE + 2000, 1, 'd')) {
        snprintf(why, sizeof why, "the earlier store is not in the file");
        ok = false;
    }
    check(ok, name, why);
out:
    if (fds[0] >= 0) {
        close(fds[0]);
        close(fds[1]);
    }
    msf_stop(&f);
}

/* After msync(MS_SYNC | MS_INVALIDATE), a new view of the file reads what was
 * stored and stores again, and the file gets both.
 */
static void ptp_access_after_invalidate(void)
{
    const char *name = "a new view works after msync invalidate";
    struct msf f;
    char why[128] = "setup failed";
    char *view = MAP_FAILED;
    bool ok;

    if (!msf_start(&f)) {
        test_fail(name, "range server or mapping setup failed");
        goto out;
    }
    f.map[10] = 'a';
    ok = msync(f.map, MSF_LEN, MS_SYNC | MS_INVALIDATE) == 0;
    view = mmap(NULL, MSF_LEN, PROT_READ | PROT_WRITE, MAP_SHARED, f.fd, 0);
    ok = ok && view != MAP_FAILED && view[10] == 'a';
    if (ok)
        view[11] = 'b';
    ok = ok && msf_sync_gives(&f, view, MSF_LEN, 0, 11, 'b', why, sizeof why);
    ok = ok && msf_file_is(&f, 10, 1, 'a');
    check(ok, name, why);
out:
    if (view != MAP_FAILED)
        (void) munmap(view, MSF_LEN);
    msf_stop(&f);
}

/* A size the server gives that no file has: msync reports EOVERFLOW, writes
 * what the mapping stored, and goes on with the size the object had.
 */
static void ptp_msync_size_overflow(void)
{
    const char *name = "msync refuses a size it cannot hold";
    struct msf f;
    char why[128] = "setup failed";
    bool ok = true;

    if (!msf_start(&f)) {
        test_fail(name, "range server or mapping setup failed");
        goto out;
    }
    for (int mode = 1; ok && mode <= 2; ++mode) {
        int rc, err;

        f.map[100 + mode] = (char) ('0' + mode);
        sticky_range_huge(mode);
        errno = 0;
        rc = msync(f.map, MSF_LEN, MS_SYNC);
        err = errno;
        sticky_range_huge(0);
        snprintf(why, sizeof why, "mode %d: msync %d errno %d", mode, rc, err);
        /* A size that cannot be taken is no size: nothing is written. */
        ok = rc == -1 && err == EOVERFLOW &&
             msf_file_is(&f, 100 + (size_t) mode, 1, 'A') &&
             msync(f.map, MSF_LEN, MS_SYNC) == 0 &&
             msf_file_is(&f, 100 + (size_t) mode, 1, '0' + mode);
    }
    check(ok, name, why);
out:
    sticky_range_huge(0);
    msf_stop(&f);
}

/* msync of a mapping with no store asks the file's server nothing when no
 * writable mapping of the file ever stored: only readers map it.
 */
static void ptp_msync_clean_asks_nothing(void)
{
    const char *name = "msync of a file only read through asks its server nothing";
    struct msf f;
    void *ro = MAP_FAILED;
    int before = -1, after = -1;
    char why[96] = "setup failed";

    if (!msf_start_unmapped(&f) ||
        (ro = mmap(NULL, MSF_LEN, PROT_READ, MAP_SHARED, f.fd, 0)) ==
            MAP_FAILED) {
        test_fail(name, why);
        goto out;
    }
    before = sticky_range_stats();
    (void) msync(ro, MSF_LEN, MS_ASYNC);
    (void) msync(ro, MSF_LEN, MS_SYNC);
    after = sticky_range_stats();
    snprintf(why, sizeof why, "%d stats before, %d after", before, after);
    check(before >= 0 && before == after, name, why);
out:
    if (ro != MAP_FAILED)
        (void) munmap(ro, MSF_LEN);
    msf_stop(&f);
}

/* A mapping of a file opened read-only has no store to collect: an unmap of it
 * takes no dirty bits (a failure armed for them is not met), where a read-only
 * mapping of a file opened for writing does, as it may be given write later.
 */
static void ptp_munmap_skips_readonly_file(void)
{
    const char *name = "munmap of a mapping of a read-only file collects nothing";
    struct msf f;
    int rfd = -1;
    void *ro = MAP_FAILED, *rw = MAP_FAILED;
    bool skipped = false, collected = false;
    char why[96] = "setup failed";

    if (!msf_start(&f) || (rfd = open("/k86-sticky/file", O_RDONLY)) < 0 ||
        (ro = mmap(NULL, MSF_LEN, PROT_READ, MAP_SHARED, rfd, 0)) ==
            MAP_FAILED ||
        (rw = mmap(NULL, MSF_LEN, PROT_READ, MAP_SHARED, f.fd, 0)) ==
            MAP_FAILED) {
        test_fail(name, why);
        goto out;
    }
    if (inject_run("fail-msync", "collect", NULL) != 0) {
        test_fail(name, "fail-msync refused");
        goto out;
    }
    (void) munmap(ro, MSF_LEN);
    ro = MAP_FAILED;
    skipped = inject_run("msync-failed", "collect", NULL) != 0;
    (void) munmap(rw, MSF_LEN);
    rw = MAP_FAILED;
    collected = inject_run("msync-failed", "collect", NULL) == 0;
    snprintf(why, sizeof why, "read-only file skipped %d, read-only view of a "
             "writable file collected %d", skipped, collected);
    check(skipped && collected, name, why);
out:
    if (ro != MAP_FAILED)
        (void) munmap(ro, MSF_LEN);
    if (rw != MAP_FAILED)
        (void) munmap(rw, MSF_LEN);
    if (rfd >= 0)
        close(rfd);
    msf_stop(&f);
}

/* munmap whose collection of its entries fails keeps what is stored while it
 * writes the pages, and does not drop it: the entries it left are taken, with
 * their dirty bits, by the unmap that follows, and a later write-back through
 * another mapping writes the store.
 */
static void ptp_munmap_failed_harvest(void)
{
    const char *name = "munmap whose collection failed keeps a store made meanwhile";
    struct msf f;
    struct msf_unmap u = {.rc = -1};
    pthread_t t;
    void *keep = MAP_FAILED;
    bool held = false, started = false;
    char why[128] = "setup failed";

    if (!msf_start(&f) || (keep = mmap(NULL, MSF_LEN, PROT_READ, MAP_SHARED,
                                       f.fd, 0)) == MAP_FAILED) {
        test_fail(name, why);
        goto out;
    }
    f.map[0] = 'm';
    {
        volatile char touch = f.map[PTP_PAGE];

        (void) touch; /* page 1 is mapped, and clean */
    }
    if (inject_run("fail-msync", "collect", NULL) != 0 ||
        !test_window_arm(PGRP_WINDOW_MSYNC_PAGE, 2000)) {
        test_fail(name, "arm refused");
        goto out;
    }
    u.map = f.map;
    u.len = MSF_LEN;
    started = pthread_create(&t, NULL, msf_unmap_thread, &u) == 0;
    for (int i = 0; started && !held && i < 500; ++i) {
        held = test_window_arm(PGRP_WINDOW_ACTIVE, PGRP_WINDOW_MSYNC_PAGE);
        if (!held)
            (void) nanosleep(&(struct timespec) {.tv_nsec = 10000000}, NULL);
    }
    if (held) /* the first page is written; the unmap has not come yet */
        f.map[PTP_PAGE] = 'n';
    if (started)
        (void) pthread_join(t, NULL);
    if (u.rc == 0)
        f.map = MAP_FAILED;
    (void) test_window_arm(PGRP_WINDOW_NONE, 0);
    snprintf(why, sizeof why, "held %d, munmap %d, store %s in the file", held,
             u.rc, "after the write-back through the other mapping");
    check(held && u.rc == 0 &&
              msf_sync_gives(&f, keep, MSF_LEN, 0, PTP_PAGE, 'n', why,
                             sizeof why) &&
              msf_file_is(&f, 0, 1, 'm'),
          name, why);
out:
    (void) test_window_arm(PGRP_WINDOW_NONE, 0);
    if (keep != MAP_FAILED)
        (void) munmap(keep, MSF_LEN);
    msf_stop(&f);
}

/* A store made through a mapping that is PROT_NONE when MS_INVALIDATE reads the
 * range again is not lost: its entry keeps the bit, the page is not read again
 * over it, and a later msync writes it.
 */
static void ptp_invalidate_prot_none(void)
{
    const char *name = "msync invalidate of a PROT_NONE mapping keeps stores";
    struct msf f;
    char why[128] = "setup failed";
    bool ok;

    if (!msf_start(&f)) {
        test_fail(name, "range server or mapping setup failed");
        goto out;
    }
    f.map[0] = 'n';
    ok = mprotect(f.map, MSF_LEN, PROT_NONE) == 0 &&
         msync(f.map, MSF_LEN, MS_INVALIDATE) == 0 &&
         mprotect(f.map, MSF_LEN, PROT_READ | PROT_WRITE) == 0 &&
         msf_sync_gives(&f, f.map, MSF_LEN, 0, 0, 'n', why, sizeof why);
    check(ok, name, why);
out:
    msf_stop(&f);
}

/* msync(MS_INVALIDATE) reads the range again in place: the file's new bytes
 * are in the pages, and every mapping of them, this one and another, still
 * maps them, so an access does not fault. Not accessed where a page is out of
 * the page table: nothing would map it again.
 */
static void ptp_invalidate_refreshes(void)
{
    const char *name = "msync invalidate refreshes the range in place";
    unsigned char *other = MAP_FAILED;
    struct msf f;
    char why[128] = "setup failed";
    char z = 'Z';
    bool ok = false;

    if (!msf_start(&f) || (other = mmap(NULL, MSF_LEN, PROT_READ, MAP_SHARED,
                                        f.fd, 0)) == MAP_FAILED) {
        test_fail(name, "range server or mapping setup failed");
        goto out;
    }
    for (size_t i = 0; i < MSF_LEN; i += PTP_PAGE) {
        volatile unsigned char touch = (unsigned char) (f.map[i] + other[i]);

        (void) touch;
    }
    if (pwrite(f.fd, &z, 1, PTP_PAGE) != 1 ||
        msync(f.map, MSF_LEN, MS_INVALIDATE) != 0) {
        snprintf(why, sizeof why, "the write or the msync failed");
        goto done;
    }
    ok = true;
    for (size_t i = 0; ok && i < MSF_LEN; i += PTP_PAGE) {
        int a = ptp_mapped((uintptr_t) f.map + i);
        int b = ptp_mapped((uintptr_t) other + i);

        ok = a == 1 && b == 1;
        if (!ok)
            snprintf(why, sizeof why, "page %zu: mapped %d here, %d there",
                     i / PTP_PAGE, a, b);
    }
    if (ok && (f.map[PTP_PAGE] != 'Z' || other[PTP_PAGE] != 'Z')) {
        snprintf(why, sizeof why, "read %#x here, %#x there", f.map[PTP_PAGE],
                 other[PTP_PAGE]);
        ok = false;
    }
done:
    check(ok, name, why);
out:
    if (other != MAP_FAILED)
        (void) munmap(other, MSF_LEN);
    msf_stop(&f);
}

/* Run this thread, and the range server it starts, on hart 0 (on) or let them
 * run anywhere (off). The reply of a server is copied into the pages of its
 * client straight through the direct map only when it runs where the server
 * did, which is every time on one hart and seldom on four.
 */
static void ptp_one_hart(bool on)
{
    long harts = sysconf(_SC_NPROCESSORS_ONLN);

    if (harts > 1 && harts < 32)
        (void) test_pin_mask(on ? 1U : (1U << harts) - 1U);
}

/* The kernel's own store into a mapped page, a read() into the mapping, is a
 * store: it marks the page, and the next msync writes it. A file served by
 * another process is filled through the direct map, which the transfer marks.
 */
static void ptp_read_into_mapping(void)
{
    const char *name = "msync writes a page a read() filled";
    struct msf f;
    char why[128] = "setup failed";
    int fds[2] = {-1, -1};
    bool ok = false;

    ptp_one_hart(true);
    if (!msf_start(&f)) {
        test_fail(name, "range server or mapping setup failed");
        goto out;
    }
    if (pipe(fds) == 0 && write(fds[1], "KKKK", 4) == 4 &&
        msync(f.map, MSF_LEN, MS_SYNC) == 0) {
        /* The page is clean now: the read's store is the first since. */
        ok = read(fds[0], f.map + 2 * PTP_PAGE, 4) == 4 &&
             msf_sync_gives(&f, f.map, MSF_LEN, 0, 2 * PTP_PAGE + 3, 'K', why,
                            sizeof why);
    }
    /* A file served by another process fills the page through the kernel's
     * direct map, with no store of the reader's own: the page is clean after
     * this msync and must be marked by the transfer.
     */
    if (ok) {
        char c = 'Q';

        /* The page is mapped, clean and writable before the read. */
        volatile char touch = f.map[3 * PTP_PAGE + 1];

        (void) touch;
        ok = pwrite(f.fd, &c, 1, 0) == 1 &&
             msync(f.map, MSF_LEN, MS_SYNC) == 0;
        if (!ok)
            snprintf(why, sizeof why, "setup of the second read failed");
        /* Longer than a short message, which is copied by the client. */
        ok = ok && pread(f.fd, f.map + 3 * PTP_PAGE, 300, 0) == 300;
        if (!ok && why[0] != 's')
            snprintf(why, sizeof why, "the read from the other process failed");
        ok = ok && msf_sync_gives(&f, f.map, MSF_LEN, 0, 3 * PTP_PAGE, 'Q',
                                  why, sizeof why);
    }
    check(ok, name, why);
out:
    if (fds[0] >= 0) {
        close(fds[0]);
        close(fds[1]);
    }
    msf_stop(&f);
    ptp_one_hart(false);
}

/* A short reply into a large buffer marks only the pages it reached: the others
 * stay clean, and a write to the file under them is not written over.
 */
static void ptp_short_read_into_mapping(void)
{
    const char *name = "msync writes only the pages a short read reached";
    struct msf f;
    char why[128] = "setup failed";
    bool ok = false;

    ptp_one_hart(true);
    if (!msf_start(&f)) {
        test_fail(name, "range server or mapping setup failed");
        goto out;
    }
    /* Pages 0 to 2 are mapped and clean; the file's last 1000 bytes are 'K',
     * more than a short message, which the client would copy itself.
     */
    {
        char tail[1000];
        char z = 'Z';

        memset(tail, 'K', sizeof tail);
        volatile char touch =
            (char) (f.map[0] + f.map[PTP_PAGE] + f.map[2 * PTP_PAGE]);

        (void) touch;
        ok = pwrite(f.fd, tail, sizeof tail, MSF_LEN - sizeof tail) ==
                 (ssize_t) sizeof tail &&
             msync(f.map, MSF_LEN, MS_SYNC) == 0 &&
             pwrite(f.fd, &z, 1, PTP_PAGE + 7) == 1 &&
             pread(f.fd, f.map, 3 * PTP_PAGE, MSF_LEN - sizeof tail) ==
                 (ssize_t) sizeof tail;
    }
    ok = ok && msf_sync_gives(&f, f.map, MSF_LEN, 0, PTP_PAGE + 7, 'Z', why,
                              sizeof why);
    if (ok && !msf_file_is(&f, 50, 1, 'K')) {
        snprintf(why, sizeof why, "the page the read filled was not written");
        ok = false;
    }
    check(ok, name, why);
out:
    msf_stop(&f);
    ptp_one_hart(false);
}

/* A reply whose source faults after some bytes marks the page those bytes went
 * into, and no page of the buffer beyond it: that one is clean, and a write to
 * the file under it is not written over.
 */
static void ptp_faulted_read_into_mapping(void)
{
    const char *name = "msync writes only the pages a faulted read reached";
    struct msf f;
    char why[128] = "setup failed";
    char q = 'Q', z = 'Z';
    bool ok = false;
    ssize_t got = 0;
    int err = 0;

    ptp_one_hart(true);
    if (!msf_start(&f)) {
        test_fail(name, "range server or mapping setup failed");
        goto out;
    }
    {
        /* Pages 2 and 3 are mapped and clean; the file then changes in both. */
        volatile char touch2 = f.map[2 * PTP_PAGE];
        volatile char touch3 = f.map[3 * PTP_PAGE];

        (void) touch2;
        (void) touch3;
        ok = msync(f.map, MSF_LEN, MS_SYNC) == 0 &&
             pwrite(f.fd, &q, 1, 0) == 1 &&
             pwrite(f.fd, &z, 1, 3 * PTP_PAGE + 7) == 1;
    }
    if (ok) {
        sticky_range_read_fault(100);
        errno = 0;
        got = pread(f.fd, f.map + 2 * PTP_PAGE, 2 * PTP_PAGE, 0);
        err = errno;
        sticky_range_read_fault(0);
        ok = got == -1;
        if (!ok)
            snprintf(why, sizeof why, "the read gave %zd, errno %d", got, err);
    }
    ok = ok && msf_sync_gives(&f, f.map, MSF_LEN, 0, 2 * PTP_PAGE, 'Q', why,
                              sizeof why);
    if (ok && !msf_file_is(&f, 3 * PTP_PAGE + 7, 1, 'Z')) {
        snprintf(why, sizeof why,
                 "a page the read did not reach was written over the file");
        ok = false;
    }
    check(ok, name, why);
out:
    sticky_range_read_fault(0);
    msf_stop(&f);
    ptp_one_hart(false);
}

/* A reply that fails on reading its second source entry wrote nothing past the
 * first: the page where the next byte would have gone is clean, and a write to
 * the file under it is not written over.
 */
static void ptp_bad_entry_into_mapping(void)
{
    const char *name = "msync skips the page after a reply's refused entry";
    struct msf f;
    char why[128] = "setup failed";
    char z = 'Z';
    bool ok = false;

    ptp_one_hart(true);
    if (!msf_start(&f)) {
        test_fail(name, "range server or mapping setup failed");
        goto out;
    }
    {
        volatile char touch = f.map[2 * PTP_PAGE];

        (void) touch;
        ok = msync(f.map, MSF_LEN, MS_SYNC) == 0 &&
             pwrite(f.fd, &z, 1, 2 * PTP_PAGE + 7) == 1;
    }
    if (ok) {
        io_read_t req;
        iov_t siov, iov[2];
        size_t size = 0;
        void *vector = sticky_range_read_bad_entry(&size);
        long got;

        memset(&req, 0, sizeof req);
        req.i.type = _IO_READ;
        req.i.combine_len = sizeof req.i;
        req.i.nbytes = PTP_PAGE;
        req.i.xtype = _IO_XTYPE_NONE;
        SETIOV(&siov, &req.i, sizeof req.i);
        SETIOV(&iov[0], vector, size);
        SETIOV(&iov[1], f.map + 2 * PTP_PAGE, PTP_PAGE);
        errno = 0;
        got = msg_sendv(f.fd, &siov, 1, iov, 2);
        snprintf(why, sizeof why, "the read gave %ld, errno %d", got, errno);
        (void) sticky_range_read_bad_entry(NULL);
        ok = got == -1 && errno == EFAULT;
    }
    if (ok && (msync(f.map, MSF_LEN, MS_SYNC) != 0 ||
               !msf_file_is(&f, 2 * PTP_PAGE + 7, 1, 'Z'))) {
        snprintf(why, sizeof why,
                 "a page the read did not reach was written over the file");
        ok = false;
    }
    check(ok, name, why);
out:
    (void) sticky_range_read_bad_entry(NULL);
    msf_stop(&f);
    ptp_one_hart(false);
}

/* A reply whose source faults after some bytes, into a read-only shared mapping:
 * the read fails before it moves a byte, and the page is not marked: a write to
 * the file under it is not written over.
 */
static void ptp_faulted_read_into_readonly(void)
{
    const char *name = "a faulted read into a read-only mapping writes nothing";
    struct msf f;
    char why[128] = "setup failed";
    char z = 'Z';
    bool ok = false;

    ptp_one_hart(true);
    if (!msf_start(&f)) {
        test_fail(name, "range server or mapping setup failed");
        goto out;
    }
    {
        volatile char touch = f.map[2 * PTP_PAGE];

        (void) touch;
        ok = msync(f.map, MSF_LEN, MS_SYNC) == 0 &&
             pwrite(f.fd, &z, 1, 2 * PTP_PAGE + 200) == 1 &&
             mprotect(f.map + 2 * PTP_PAGE, PTP_PAGE, PROT_READ) == 0;
    }
    if (ok) {
        ssize_t got;

        sticky_range_read_fault(100);
        errno = 0;
        got = pread(f.fd, f.map + 2 * PTP_PAGE, PTP_PAGE, 2 * PTP_PAGE);
        snprintf(why, sizeof why, "the read returned %zd, errno %d", got,
                 errno);
        sticky_range_read_fault(0);
        ok = got == -1;
    }
    if (ok) {
        (void) mprotect(f.map + 2 * PTP_PAGE, PTP_PAGE, PROT_READ | PROT_WRITE);
        ok = msf_sync_gives(&f, f.map, MSF_LEN, 0, 2 * PTP_PAGE + 200, 'Z', why,
                            sizeof why);
    }
    check(ok, name, why);
out:
    sticky_range_read_fault(0);
    msf_stop(&f);
    ptp_one_hart(false);
}

/* munmap takes the entries of its mapping in the step that takes their stores,
 * before it writes: while the write-back waits (after its first page), a page
 * of the mapping is already out of the page table, so that no store of another
 * thread sets a bit that the unmap after the write would discard.
 */
static void ptp_munmap_takes_entries_first(void)
{
    const char *name = "munmap removes its entries before it writes";
    struct msf f;
    struct msf_unmap u = {.rc = -1};
    pthread_t t;
    bool held = false, started = false;
    int mapped = -1;
    char why[96] = "setup failed";

    if (!msf_start(&f)) {
        test_fail(name, why);
        goto out;
    }
    {
        volatile char touch = f.map[3 * PTP_PAGE];

        (void) touch; /* page 3 is mapped, and clean */
    }
    f.map[0] = 'm';
    f.map[PTP_PAGE] = 'm';
    if (!test_window_arm(PGRP_WINDOW_MSYNC_PAGE, 2000)) {
        test_fail(name, "window refused");
        goto out;
    }
    u.map = f.map;
    u.len = MSF_LEN;
    started = pthread_create(&t, NULL, msf_unmap_thread, &u) == 0;
    for (int i = 0; started && !held && i < 500; ++i) {
        held = test_window_arm(PGRP_WINDOW_ACTIVE, PGRP_WINDOW_MSYNC_PAGE);
        if (!held)
            (void) nanosleep(&(struct timespec) {.tv_nsec = 10000000}, NULL);
    }
    if (held)
        mapped = ptp_mapped((uintptr_t) f.map + 3 * PTP_PAGE);
    if (started)
        (void) pthread_join(t, NULL);
    if (u.rc == 0)
        f.map = MAP_FAILED;
    snprintf(why, sizeof why, "held %d, munmap %d, page 3 mapped %d", held,
             u.rc, mapped);
    check(held && u.rc == 0 && mapped == 0 && msf_file_is(&f, 0, 1, 'm') &&
              msf_file_is(&f, PTP_PAGE, 1, 'm'),
          name, why);
out:
    (void) test_window_arm(PGRP_WINDOW_NONE, 0);
    msf_stop(&f);
}

/* A read into a read-only private mapping, whose page is the file's own until
 * it is copied, fails, and leaves the file's page as it was.
 */
static void ptp_read_into_private(void)
{
    const char *name = "read into a read-only private mapping fails";
    struct msf f;
    void *priv = MAP_FAILED;
    char why[128] = "setup failed";
    static const char long_data[1000] = {'K'};
    int fds[2] = {-1, -1};
    bool ok = false;

    if (!msf_start(&f)) {
        test_fail(name, "range server or mapping setup failed");
        goto out;
    }
    priv = mmap(NULL, PTP_PAGE, PROT_READ, MAP_PRIVATE, f.fd, PTP_PAGE);
    /* Longer than a short message: the client does not copy it. */
    if (priv != MAP_FAILED && pipe(fds) == 0 &&
        write(fds[1], long_data, sizeof long_data) == (ssize_t) sizeof long_data) {
        unsigned char before = f.map[PTP_PAGE + 1];
        volatile unsigned char touch = ((unsigned char *) priv)[1];
        ssize_t n;

        (void) touch; /* the page is in the table, read-only */
        errno = 0;
        n = read(fds[0], (unsigned char *) priv + 1, sizeof long_data);
        snprintf(why, sizeof why, "read returned %zd errno %d, file byte %c",
                 n, errno, f.map[PTP_PAGE + 1]);
        ok = n == -1 && errno == EFAULT && f.map[PTP_PAGE + 1] == before;
    }
    check(ok, name, why);
out:
    if (fds[0] >= 0) {
        close(fds[0]);
        close(fds[1]);
    }
    if (priv != MAP_FAILED)
        (void) munmap(priv, PTP_PAGE);
    msf_stop(&f);
}

/* A reply longer than a short message is copied into the pages of its client
 * straight through the direct map: the transfer marks them. A page the read
 * filled is written by the next msync, and the page past it is not.
 */
static void ptp_long_read_into_mapping(void)
{
    const char *name = "msync writes a page a long read filled";
    struct msf f;
    char why[128] = "setup failed";
    char q = 'Q', z = 'Z';
    bool ok = false;

    ptp_one_hart(true);
    if (!msf_start(&f)) {
        test_fail(name, "range server or mapping setup failed");
        goto out;
    }
    {
        volatile char touch2 = f.map[2 * PTP_PAGE];
        volatile char touch3 = f.map[3 * PTP_PAGE];

        (void) touch2;
        (void) touch3;
        ok = msync(f.map, MSF_LEN, MS_SYNC) == 0 &&
             pwrite(f.fd, &q, 1, 0) == 1 &&
             pwrite(f.fd, &z, 1, 3 * PTP_PAGE + 7) == 1;
    }
    ok = ok && pread(f.fd, f.map + 2 * PTP_PAGE, 1000, 0) == 1000;
    ok = ok && msf_sync_gives(&f, f.map, MSF_LEN, 0, 2 * PTP_PAGE, 'Q', why,
                              sizeof why);
    if (ok && !msf_file_is(&f, 3 * PTP_PAGE + 7, 1, 'Z')) {
        snprintf(why, sizeof why, "the page past the read was written over");
        ok = false;
    }
    check(ok, name, why);
out:
    msf_stop(&f);
    ptp_one_hart(false);
}

/* A reply whose source faults, into a buffer that crosses a page boundary: the
 * copy stops in a chunk it has not counted, with bytes written into the next
 * page, and that page is marked as well.
 */
static void ptp_faulted_read_across_pages(void)
{
    const char *name = "msync writes the next page a faulted read reached";
    struct msf f;
    char why[128] = "setup failed";
    char q = 'Q';
    bool ok = false;
    ssize_t got = 0;

    ptp_one_hart(true);
    if (!msf_start(&f)) {
        test_fail(name, "range server or mapping setup failed");
        goto out;
    }
    {
        volatile char touch2 = f.map[2 * PTP_PAGE];
        volatile char touch3 = f.map[3 * PTP_PAGE];

        (void) touch2;
        (void) touch3;
        /* Both pages are clean; the file's byte 60 is the one that lands in
         * page 3, 10 bytes into it.
         */
        ok = msync(f.map, MSF_LEN, MS_SYNC) == 0 &&
             pwrite(f.fd, &q, 1, 60) == 1 &&
             !msf_file_is(&f, 3 * PTP_PAGE + 10, 1, 'Q');
    }
    if (ok) {
        sticky_range_read_fault(100);
        /* Longer than a short message, which is copied by the client. */
        got = pread(f.fd, f.map + 3 * PTP_PAGE - 50, 3000, 0);
        sticky_range_read_fault(0);
        ok = got == -1;
        if (!ok)
            snprintf(why, sizeof why, "the read gave %zd", got);
    }
    ok = ok && msf_sync_gives(&f, f.map, MSF_LEN, 0, 3 * PTP_PAGE + 10, 'Q',
                              why, sizeof why);
    check(ok, name, why);
out:
    sticky_range_read_fault(0);
    msf_stop(&f);
    ptp_one_hart(false);
}

/* A store past the end of the file, in the last page, is not part of it: the
 * write-back that takes the size drops it, and a file that grows after has
 * zeros there, not the store.
 */
static void ptp_msync_store_past_end(void)
{
    const char *name = "msync drops a store past the file's end in its last page";
    struct msf f;
    char why[128] = "setup failed";
    bool ok;

    if (!msf_start_short(&f, 100, PTP_PAGE)) {
        test_fail(name, "range server or mapping setup failed");
        goto out;
    }
    f.map[10] = 'a';
    f.map[3000] = 's';
    ok = msf_sync_gives(&f, f.map, PTP_PAGE, 0, 10, 'a', why, sizeof why);
    f.map[20] = 'b';
    sticky_range_size(PTP_PAGE);
    ok = ok && msf_sync_gives(&f, f.map, PTP_PAGE, 0, 20, 'b', why, sizeof why);
    if (ok && (f.map[3000] != 0 || msf_file_is(&f, 3000, 1, 's'))) {
        snprintf(why, sizeof why, "the store past the end is in the file");
        ok = false;
    }
    check(ok, name, why);
out:
    msf_stop(&f);
}

/* msync(MS_SYNC | MS_INVALIDATE) through a read-only mapping takes the stores
 * of a writable one to the file first, and drops no page that holds one.
 */
static void ptp_msync_invalidate_leftover(void)
{
    const char *name = "msync invalidate through a reader keeps other stores";
    struct msf f;
    void *other = MAP_FAILED;
    char why[128] = "setup failed";
    bool ok;

    if (!msf_start(&f) || (other = mmap(NULL, MSF_LEN, PROT_READ, MAP_SHARED,
                                        f.fd, 0)) == MAP_FAILED) {
        test_fail(name, "range server or mapping setup failed");
        goto out;
    }
    f.map[0] = 'q';
    ok = msync(other, MSF_LEN, MS_SYNC | MS_INVALIDATE) == 0 &&
         msf_file_is(&f, 0, 1, 'q');
    snprintf(why, sizeof why, "the store did not reach the file");
    check(ok, name, why);
out:
    if (other != MAP_FAILED)
        (void) munmap(other, MSF_LEN);
    msf_stop(&f);
}

/* A file server that claims to have written more than it was given: msync must
 * fail, and not take the claim into the file's size.
 */
static void ptp_msync_overclaimed(void)
{
    const char *name = "msync fails a write that claims more than it was given";
    struct msf f;
    char why[128];
    bool ok;

    if (!msf_start_short(&f, 100, PTP_PAGE)) {
        test_fail(name, "range server or mapping setup failed");
        goto out;
    }
    sticky_range_size(PTP_PAGE);
    f.map[2000] = 'g';
    sticky_range_claim(PTP_PAGE);
    ok = msf_sync_gives(&f, f.map, PTP_PAGE, EIO, 2000, 'g', why, sizeof why);
    check(ok, name, why);
out:
    msf_stop(&f);
}

/* A page that lies wholly past the size roottask last asked for, while the file
 * covers it again: msync writes it. A second mmap while the file is short makes
 * roottask take the short size, leaving the first mapping's pages in place.
 */
static void ptp_msync_grown_page(void)
{
    const char *name = "msync writes a page past the size it last knew";
    struct msf f;
    void *other;
    char why[128];

    if (!msf_start_short(&f, 2 * PTP_PAGE, 2 * PTP_PAGE)) {
        test_fail(name, "range server or mapping setup failed");
        goto out;
    }
    sticky_range_size(100);
    other = mmap(NULL, 100, PROT_READ, MAP_SHARED, f.fd, 0);
    if (other == MAP_FAILED) {
        test_fail(name, "second mmap failed");
        goto out;
    }
    sticky_range_size(2 * PTP_PAGE);
    f.map[PTP_PAGE + 5] = 'g';
    check(msf_sync_gives(&f, f.map, 2 * PTP_PAGE, 0, PTP_PAGE + 5, 'g', why,
                         sizeof why),
          name, why);
    (void) munmap(other, 100);
out:
    msf_stop(&f);
}

/* Store c at off of the mapping, msync its first page, and find c in the file.
 * A fault is fatal whatever handler is set, so a store that is refused ends the
 * program and the lane with it.
 */
static bool msf_store_syncs(const struct msf *f, size_t off, int c, char *why,
                            size_t size)
{
    *(volatile unsigned char *) (f->map + off) = (unsigned char) c;
    return msf_sync_gives(f, f->map, PTP_PAGE, 0, off, c, why, size);
}

/* A mapping can be stored to again after msync, and the next msync writes it. */
static void ptp_msync_redirty(void)
{
    const char *name = "msync writes a store made after an earlier msync";
    struct msf f;
    char why[128];

    if (!msf_start(&f)) {
        test_fail(name, "range server or mapping setup failed");
        goto out;
    }
    check(msf_store_syncs(&f, 0, '1', why, sizeof why) &&
              msf_store_syncs(&f, 0, '2', why, sizeof why) &&
              msf_store_syncs(&f, 1, '3', why, sizeof why),
          name, why);
out:
    msf_stop(&f);
}

/* mprotect() takes write away and gives it back, on a mapping made writable and
 * on one made read-only: msync writes what is stored afterwards.
 */
static void ptp_msync_mprotect(void)
{
    const char *name = "msync writes a store made after mprotect gave write";
    struct msf f;
    unsigned char *ro = MAP_FAILED;
    char why[128] = "mprotect failed";
    bool ok;

    if (!msf_start(&f)) {
        test_fail(name, "range server or mapping setup failed");
        goto out;
    }
    ok = msf_store_syncs(&f, 0, '1', why, sizeof why) &&
         mprotect(f.map, PTP_PAGE, PROT_READ) == 0 &&
         msync(f.map, PTP_PAGE, MS_SYNC) == 0 &&
         mprotect(f.map, PTP_PAGE, PROT_READ | PROT_WRITE) == 0 &&
         msf_store_syncs(&f, 0, '4', why, sizeof why);
    check(ok, name, why);

    name = "msync writes a store made before mprotect took write";
    f.map[0] = '7';
    snprintf(why, sizeof why, "mprotect failed");
    check(mprotect(f.map, PTP_PAGE, PROT_READ) == 0 &&
              msf_sync_gives(&f, f.map, PTP_PAGE, 0, 0, '7', why, sizeof why),
          name, why);
    msf_stop(&f);

    /* Nothing was ever mapped writable here before the mprotect(). */
    name = "msync writes a store through a mapping made read-only";
    f.map = MAP_FAILED;
    f.fd = -1;
    f.ro = sticky_range_start();
    if (f.ro >= 0) {
        sticky_range_store();
        f.fd = open("/k86-sticky/file", O_RDWR);
    }
    if (f.fd >= 0)
        ro = mmap(NULL, PTP_PAGE, PROT_READ, MAP_SHARED, f.fd, 0);
    if (ro != MAP_FAILED) { /* msf_stop unmaps it, whatever fails next */
        f.map = ro;
        f.len = PTP_PAGE;
    }
    if (ro == MAP_FAILED ||
        mprotect(ro, PTP_PAGE, PROT_READ | PROT_WRITE) != 0) {
        test_fail(name, "range server, mapping or mprotect failed");
        goto out;
    }
    check(msf_store_syncs(&f, 0, '5', why, sizeof why), name, why);
out:
    msf_stop(&f);
}

/* munmap writes what was stored after the last msync. */
static void ptp_munmap_redirty(void)
{
    const char *name = "munmap writes a store made after msync";
    struct msf f;
    char why[128];
    bool ok;

    if (!msf_start(&f)) {
        test_fail(name, "range server or mapping setup failed");
        goto out;
    }
    ok = msf_store_syncs(&f, 0, '1', why, sizeof why);
    if (ok) {
        *(volatile unsigned char *) f.map = '6';
        ok = munmap(f.map, f.len) == 0;
        f.map = MAP_FAILED;
        snprintf(why, sizeof why, "munmap failed or the file lacks the store");
        ok = ok && msf_file_is(&f, 0, 1, '6');
    }
    check(ok, name, why);
out:
    msf_stop(&f);
}

/* A later mmap of a file whose mtime changed reloads the file's content, but
 * not over a store that has not been written back.
 */
static void ptp_mmap_keeps_stores(void)
{
    const char *name = "a later mmap of a changed file keeps unwritten stores";
    struct msf f;
    void *other = MAP_FAILED;
    char why[128] = "the second mmap failed";
    bool ok;

    if (!msf_start(&f)) {
        test_fail(name, "range server or mapping setup failed");
        goto out;
    }
    f.map[0] = 'k';
    sticky_range_mtime(2000);
    other = mmap(NULL, MSF_LEN, PROT_READ, MAP_SHARED, f.fd, 0);
    ok = other != MAP_FAILED;
    if (ok) {
        snprintf(why, sizeof why, "after the mmap the mapping reads %d",
                 f.map[0]);
        ok = f.map[0] == 'k' &&
             msf_sync_gives(&f, f.map, PTP_PAGE, 0, 0, 'k', why, sizeof why);
    }
    check(ok, name, why);
out:
    if (other != MAP_FAILED)
        (void) munmap(other, MSF_LEN);
    msf_stop(&f);
}

/* The same, when the unwritten page is not the first of the pages the object
 * holds: page 0 is clean, and page 1 was stored to and its write-back failed,
 * which clears its dirty bit and leaves it modified in the object.
 */
static void ptp_mmap_keeps_later_modified(void)
{
    const char *name = "a later mmap keeps a modified page after a clean one";
    struct msf f;
    void *other = MAP_FAILED;
    char why[128] = "the second mmap failed";
    bool ok;

    if (!msf_start(&f)) {
        test_fail(name, "range server or mapping setup failed");
        goto out;
    }
    {
        volatile char touch = f.map[0];

        (void) touch; /* page 0 is cached, and clean */
    }
    ok = true;
    f.map[PTP_PAGE] = 'k';
    if (inject_run("fail-msync", "write", NULL) != 0) {
        test_fail(name, "fail-msync refused");
        goto out;
    }
    (void) msync(f.map, MSF_LEN, MS_SYNC);
    (void) inject_run("fail-msync", "off", NULL);
    sticky_range_mtime(2000);
    other = mmap(NULL, MSF_LEN, PROT_READ, MAP_SHARED, f.fd, 0);
    ok = ok && other != MAP_FAILED;
    if (ok) {
        snprintf(why, sizeof why, "after the mmap page 1 reads %d",
                 f.map[PTP_PAGE]);
        ok = f.map[PTP_PAGE] == 'k' &&
             msf_sync_gives(&f, f.map, MSF_LEN, 0, PTP_PAGE, 'k', why,
                            sizeof why);
    }
    check(ok, name, why);
out:
    if (other != MAP_FAILED)
        (void) munmap(other, MSF_LEN);
    msf_stop(&f);
}

/* A write that fails while munmap writes a mapping back leaves the page modified
 * in the object: a later write-back through any mapping of it writes it, one
 * that is read-only included.
 */
static void ptp_munmap_write_failure(void)
{
    const char *name = "a failed munmap write-back keeps the page modified";
    struct msf f;
    void *other = MAP_FAILED;
    int rc, err, writes, end;
    bool taken;
    char why[128];

    if (!msf_start(&f) || (other = mmap(NULL, MSF_LEN, PROT_READ, MAP_SHARED,
                                        f.fd, 0)) == MAP_FAILED) {
        test_fail(name, "range server or mapping setup failed");
        goto out;
    }
    memset(f.map, 'u', PTP_PAGE);
    if (inject_run("fail-msync", "write", NULL) != 0) {
        test_fail(name, "fail-msync refused");
        goto out;
    }
    rc = munmap(f.map, MSF_LEN);
    f.map = MAP_FAILED;
    taken = inject_run("msync-failed", "write", NULL) == 0;
    sticky_range_written(&writes, &end);
    snprintf(why, sizeof why, "munmap %d, arm taken %d, %d writes", rc, taken,
             writes);
    if (rc != 0 || !taken || writes != 0) {
        test_fail(name, why);
        goto out;
    }
    errno = 0;
    rc = msync(other, MSF_LEN, MS_SYNC);
    err = errno;
    sticky_range_written(&writes, &end);
    snprintf(why, sizeof why, "later msync %d errno %d, %d writes to %d", rc,
             err, writes, end);
    check(rc == 0 && writes == 1 && end == PTP_PAGE, name, why);
out:
    if (other != MAP_FAILED)
        (void) munmap(other, MSF_LEN);
    msf_stop(&f);
}

struct msf_mapper {
    int fd;
    int err; /* of the read-only one */
    void *map;
};

static void *msf_map_rw(void *arg)
{
    struct msf_mapper *m = arg;

    m->map = mmap(NULL, MSF_LEN, PROT_READ | PROT_WRITE, MAP_SHARED, m->fd, 0);
    return NULL;
}

/* A msync by another process between a MAP's stat and its use of the answer
 * does not keep the MAP from reloading a file that has changed.
 */
static void ptp_reload_beside_msync(void)
{
    const char *name = "msync beside an mmap leaves its reload alone";
    struct msf f;
    struct msf_mapper m = {0};
    pthread_t t;
    void *other = MAP_FAILED;
    pid_t pid = -1;
    int status = -1;
    bool held = false, started = false;
    char why[96] = "setup, child or window failed";

    if (!msf_start(&f) || (other = mmap(NULL, MSF_LEN, PROT_READ, MAP_SHARED,
                                        f.fd, 0)) == MAP_FAILED) {
        test_fail(name, why);
        goto out;
    }
    (void) munmap(f.map, MSF_LEN);
    f.map = MAP_FAILED;
    pid = sticky_range_child("msync-ro");
    if (pid == -1 || !sticky_range_child_ready())
        goto fail;
    if (pwrite(f.fd, "Z", 1, 0) != 1)
        goto fail;
    sticky_range_mtime(2000);
    if (!test_window_arm(PGRP_WINDOW_FDMEM_RELOCK, 2000))
        goto fail;
    m.fd = f.fd;
    started = pthread_create(&t, NULL, msf_map_rw, &m) == 0;
    for (int i = 0; started && !held && i < 500; ++i) {
        held = test_window_arm(PGRP_WINDOW_ACTIVE, PGRP_WINDOW_FDMEM_RELOCK);
        if (!held)
            (void) nanosleep(&(struct timespec) {.tv_nsec = 10000000}, NULL);
    }
    sticky_range_child_go();
    if (test_waitpid(pid, &status) == pid)
        pid = -1;
    if (started)
        (void) pthread_join(t, NULL);
    if (started && m.map != MAP_FAILED)
        f.map = m.map;
    if (held && status == 0 && f.map != MAP_FAILED) {
        int c = f.map[0];

        snprintf(why, sizeof why, "the page reads %d, want %d", c, 'Z');
        check(c == 'Z', name, why);
        goto out;
    }
    snprintf(why, sizeof why, "held %d, child %#x", held, status);
fail:
    test_fail(name, why);
out:
    if (pid != -1) {
        (void) kill(pid, SIGKILL);
        (void) test_waitpid(pid, &status);
    }
    (void) test_window_arm(PGRP_WINDOW_NONE, 0);
    if (other != MAP_FAILED)
        (void) munmap(other, MSF_LEN);
    msf_stop(&f);
}

/* Wait until roottask is in the window that was armed. */
static bool msf_window_held(unsigned where)
{
    return test_window_held(where, 1000);
}

/* A store that lands after roottask has looked for the page's stores, and
 * before it puts in the page what a new size asks for: the file's bytes where
 * the file grew (with a store in the page already, or none), zeros past its end
 * where an earlier store was just taken. The store stays, and it is in the file
 * once the file has that byte. A page that held no store is changed with the
 * write access of its entries taken (KPAGE_REFRESH), which the store, made
 * before that, has it refuse: the whole page stays as it was. A growth then
 * stops before the page with EAGAIN, the page now one that holds a store, and
 * the next growth gives it the file's bytes where it holds zeros, around the
 * store; the zeroing past the end keeps the page whole, the earlier store past
 * the end included, as a page whose dirty bit is set. In a page that held a
 * store already, merged without the access taken, the bytes around the store
 * change, and one of zero over that store stays as well.
 */
enum merge_case { MERGE_GROWN, MERGE_GROWN_STORED, MERGE_PAST_END };

/* How long the window stays open for the store; a check follows that it was
 * still open then.
 */
#define MERGE_HOLD_MS 4000

static void ptp_store_beside_merge(enum merge_case how, const char *name)
{
    struct msf f;
    struct msf_sync m = {.rc = -2};
    void *other = MAP_FAILED;
    char why[128] = "setup failed";
    char around = how == MERGE_PAST_END ? 0 : 'x';
    pthread_t t;
    bool held = false, inside = false, ok;

    if (how == MERGE_PAST_END ? !msf_start(&f) : !msf_start_growing(&f, &other)) {
        test_fail(name, why);
        goto out;
    }
    if (how == MERGE_PAST_END) {
        sticky_range_size(100);
        if (msync(f.map, PTP_PAGE, MS_SYNC) != 0) { /* the object takes 100 */
            test_fail(name, why);
            goto out;
        }
    }
    if (how != MERGE_GROWN)
        f.map[300] = f.map[301] = 'p';
    m.map = f.map;
    if (!test_window_arm(PGRP_WINDOW_MSYNC_MERGE, MERGE_HOLD_MS) ||
        pthread_create(&t, NULL, msf_sync_thread, &m) != 0) {
        test_fail(name, why);
        goto out;
    }
    held = msf_window_held(PGRP_WINDOW_MSYNC_MERGE);
    if (held) {
        f.map[200] = 's';
        if (how == MERGE_GROWN_STORED)
            f.map[300] = 0; /* over a store, not over the file's byte */
        inside = test_window_arm(PGRP_WINDOW_ACTIVE, PGRP_WINDOW_MSYNC_MERGE);
    }
    (void) pthread_join(t, NULL);
    snprintf(why, sizeof why,
             "held %d to %d, msync %d errno %d, the page reads %d %d %d, %d %d",
             held, inside, m.rc, m.err, f.map[199], f.map[200], f.map[201],
             f.map[300], f.map[301]);
    if (how == MERGE_GROWN) /* the growth stopped before the page */
        ok = inside && m.rc == -1 && m.err == EAGAIN && f.map[199] == 0 &&
             f.map[200] == 's' && f.map[201] == 0;
    else
        ok = inside && m.rc == 0 && f.map[199] == around &&
             f.map[200] == 's' && f.map[201] == around &&
             f.map[300] == (how == MERGE_GROWN_STORED ? 0 : 'p') &&
             f.map[301] == 'p';
    sticky_range_size(3 * PTP_PAGE);
    ok = ok && msf_sync_gives(&f, f.map, 4 * PTP_PAGE, 0, 200, 's', why,
                              sizeof why);
    if (ok && how == MERGE_GROWN && (f.map[199] != 'x' || f.map[201] != 'x')) {
        snprintf(why, sizeof why, "the next growth left %d %d around the store",
                 f.map[199], f.map[201]);
        ok = false;
    }
    check(ok, name, why);
out:
    (void) test_window_arm(PGRP_WINDOW_NONE, 0);
    if (other != MAP_FAILED)
        (void) munmap(other, PTP_PAGE);
    msf_stop(&f);
}

/* A store past the end of the file whose zeroing fails, after the write-back
 * has collected it: msync says so, and the page stays modified, so the store is
 * written once the file has grown over it.
 */
static void ptp_past_page_zero_fails(void)
{
    const char *name = "msync keeps a page past the end it could not zero";
    struct msf f;
    char why[128] = "setup failed", arm[64];
    int rc, err;
    bool taken;

    if (!msf_start(&f)) {
        test_fail(name, why);
        goto out;
    }
    sticky_range_size(100);
    if (msync(f.map, MSF_LEN, MS_SYNC) != 0) { /* the object takes 100 */
        test_fail(name, why);
        goto out;
    }
    f.map[PTP_PAGE + 5] = 's';
    snprintf(arm, sizeof arm, "fail-kpage-zero %s", ptp_pid);
    if (zero_helper_cmd(arm) != 0) {
        test_fail(name, "injection refused");
        goto out;
    }
    errno = 0;
    rc = msync(f.map, MSF_LEN, MS_SYNC);
    err = errno;
    taken = zero_helper_cmd("kpage-zero-failed") == 0;
    (void) zero_helper_cmd("fail-kpage-zero 0");
    snprintf(why, sizeof why, "msync %d errno %d, zero failure taken %d", rc,
             err, taken);
    if (rc != -1 || err != EIO || !taken) {
        test_fail(name, why);
        goto out;
    }
    sticky_range_size(2 * PTP_PAGE);
    check(msf_sync_gives(&f, f.map, MSF_LEN, 0, PTP_PAGE + 5, 's', why,
                         sizeof why) &&
              msf_file_is(&f, PTP_PAGE + 6, 1, 'A'),
          name, why);
out:
    (void) zero_helper_cmd("fail-kpage-zero 0");
    msf_stop(&f);
}

/* Pages a mapping was made over before the file had them: once the file has
 * grown, and an msync(), an mmap(), an exit or an exec has asked for its size, every
 * mapping reads the new bytes there, a shared one can store to them, and the
 * store reaches the file. The page table is asked first, as a load of a page
 * still marked past the end is SIGBUS.
 */
enum grown_by { GROWN_MSYNC, GROWN_MMAP, GROWN_EXIT, GROWN_EXEC };

static void ptp_grown_pages_usable(enum grown_by how, const char *name)
{
    static unsigned char bytes[2 * PTP_PAGE];
    struct msf f;
    volatile unsigned char *ro = MAP_FAILED, *priv = MAP_FAILED;
    volatile unsigned char *more = MAP_FAILED;
    char why[128] = "setup failed";
    int status = 0, before = -1, after[3] = {-1, -1, -1};
    pid_t pid = -1;
    bool ok;

    if (!msf_start_short(&f, PTP_PAGE, MSF_LEN))
        goto done;
    ro = mmap(NULL, MSF_LEN, PROT_READ, MAP_SHARED, f.fd, 0);
    priv = mmap(NULL, MSF_LEN, PROT_READ | PROT_WRITE, MAP_PRIVATE, f.fd, 0);
    if (ro == MAP_FAILED || priv == MAP_FAILED)
        goto done;
    if (how >= GROWN_EXIT) {
        pid = sticky_range_child(how == GROWN_EXIT ? "exit-grown"
                                                   : "exec-grown");
        if (pid == -1 || !sticky_range_child_ready())
            goto done;
    }
    before = ptp_mapped((uintptr_t) f.map + PTP_PAGE);
    memset(bytes, 'g', sizeof bytes);
    sticky_range_size(3 * PTP_PAGE);
    ok = pwrite(f.fd, bytes, sizeof bytes, PTP_PAGE) == (ssize_t) sizeof bytes;
    if (how == GROWN_EXIT) {
        sticky_range_child_go();
        ok = ok && test_waitpid(pid, &status) == pid && status == 0;
        pid = -1;
    } else if (how == GROWN_EXEC) {
        sticky_range_child_go();
        ok = ok && sticky_range_child_execed();
    } else if (how == GROWN_MMAP) {
        more = mmap(NULL, PTP_PAGE, PROT_READ, MAP_SHARED, f.fd, 0);
        ok = ok && more != MAP_FAILED;
    } else {
        f.map[0] = 'm';
        ok = ok && msync(f.map, PTP_PAGE, MS_SYNC) == 0;
    }
    /* An exit and an exec do not wait for the pages of the others. */
    for (int i = 0; how >= GROWN_EXIT && ok && i < 500 &&
                    (ptp_mapped((uintptr_t) f.map + PTP_PAGE) != 1 ||
                     ptp_mapped((uintptr_t) ro + 2 * PTP_PAGE) != 1 ||
                     ptp_mapped((uintptr_t) priv + PTP_PAGE) != 1);
         ++i)
        sleep_ms(10);
    after[0] = ptp_mapped((uintptr_t) f.map + PTP_PAGE);
    after[1] = ptp_mapped((uintptr_t) ro + 2 * PTP_PAGE);
    after[2] = ptp_mapped((uintptr_t) priv + PTP_PAGE);
    snprintf(why, sizeof why, "asked %d, mapped before %d, after %d %d %d", ok,
             before, after[0], after[1], after[2]);
    ok = ok && before == 0 && after[0] == 1 && after[1] == 1 && after[2] == 1;
    if (ok) {
        snprintf(why, sizeof why, "the pages read %d %d %d", f.map[PTP_PAGE],
                 ro[3 * PTP_PAGE - 1], priv[PTP_PAGE]);
        ok = f.map[PTP_PAGE] == 'g' && ro[3 * PTP_PAGE - 1] == 'g' &&
             priv[PTP_PAGE] == 'g';
    }
    if (ok) {
        f.map[2 * PTP_PAGE + 7] = 'w';
        priv[2 * PTP_PAGE + 8] = 'p';
        ok = msf_sync_gives(&f, f.map, MSF_LEN, 0, 2 * PTP_PAGE + 7, 'w', why,
                            sizeof why) &&
             msf_file_is(&f, 2 * PTP_PAGE + 8, 1, 'g') &&
             ro[2 * PTP_PAGE + 7] == 'w' &&
             /* what the file still has not got stays out of reach */
             ptp_mapped((uintptr_t) f.map + 3 * PTP_PAGE) == 0;
    }
    check(ok, name, why);
    goto out;
done:
    test_fail(name, why);
out:
    if (pid != -1) {
        (void) kill(pid, SIGKILL);
        (void) test_waitpid(pid, &status);
    }
    if (ro != MAP_FAILED)
        (void) munmap((void *) ro, MSF_LEN);
    if (priv != MAP_FAILED)
        (void) munmap((void *) priv, MSF_LEN);
    if (more != MAP_FAILED)
        (void) munmap((void *) more, PTP_PAGE);
    msf_stop(&f);
}

/* The growth of a file whose server cannot give one of the new pages: the pages
 * it gives are mapped, and the one it does not give stays out of reach.
 */
static void ptp_grown_page_unread(void)
{
    const char *name = "a grown page that cannot be read keeps no other back";
    struct msf f;
    char why[128] = "setup failed";
    int rc, next, bad;

    if (!msf_start_short(&f, PTP_PAGE, MSF_LEN)) {
        test_fail(name, why);
        goto out;
    }
    sticky_range_size(3 * PTP_PAGE);
    sticky_range_read_fail(2 * PTP_PAGE);
    f.map[0] = 'm';
    rc = msync(f.map, PTP_PAGE, MS_SYNC);
    sticky_range_read_fail(0);
    next = ptp_mapped((uintptr_t) f.map + PTP_PAGE);
    bad = ptp_mapped((uintptr_t) f.map + 2 * PTP_PAGE);
    snprintf(why, sizeof why, "msync %d, mapped %d and %d", rc, next, bad);
    check(rc == 0 && next == 1 && bad == 0 && f.map[PTP_PAGE] == 0, name, why);
out:
    sticky_range_read_fail(0);
    msf_stop(&f);
}

/* A file grows by many pages under several mappings, and its server fails the
 * read of each: it is not asked for every page of every mapping.
 */
static void ptp_grown_pages_unread(void)
{
    enum { PAGES = 64, VIEWS = 3 };

    const char *name = "a growth asks a server that fails for few pages";
    void *view[VIEWS];
    struct msf f;
    char why[128] = "setup failed";
    int rc, reads, mapped = 0;
    bool ok;

    for (int i = 0; i < VIEWS; ++i)
        view[i] = MAP_FAILED;
    ok = msf_start_short(&f, PTP_PAGE, PAGES * PTP_PAGE);
    for (int i = 0; i < VIEWS && ok; ++i) {
        view[i] = mmap(NULL, PAGES * PTP_PAGE, PROT_READ, MAP_SHARED, f.fd, 0);
        ok = view[i] != MAP_FAILED;
    }
    if (!ok) {
        test_fail(name, why);
        goto out;
    }
    sticky_range_pages(PAGES);
    sticky_range_read_fail(PTP_PAGE);
    reads = sticky_range_reads();
    f.map[0] = 'm';
    rc = msync(f.map, PTP_PAGE, MS_SYNC);
    reads = sticky_range_reads() - reads;
    for (int i = 0; i < PAGES; ++i)
        mapped += ptp_mapped((uintptr_t) f.map + (size_t) i * PTP_PAGE) == 1;
    snprintf(why, sizeof why, "msync %d, %d reads for 4 mappings, %d mapped",
             rc, reads, mapped);
    check(rc == 0 && reads > 0 && reads < PAGES && mapped == 1, name, why);
out:
    sticky_range_read_fail(0);
    sticky_range_pages(0);
    for (int i = 0; i < VIEWS; ++i) {
        if (view[i] != MAP_FAILED)
            (void) munmap(view[i], PAGES * PTP_PAGE);
    }
    msf_stop(&f);
}

/* A writable mapping that lies past the end of the file as a whole: nothing of
 * it is stored to, and an msync() of it finds the growth all the same.
 */
static void ptp_grown_under_empty(void)
{
    const char *name = "msync finds a growth under a mapping with no page";
    static const char zeros[2 * PTP_PAGE];
    struct msf f;
    char why[128] = "setup failed";
    int rc, before, after;

    if (!msf_start_unmapped(&f) ||
        pwrite(f.fd, zeros, sizeof zeros, 0) != sizeof zeros)
        goto fail;
    sticky_range_size(PTP_PAGE);
    f.len = PTP_PAGE;
    f.map = mmap(NULL, f.len, PROT_READ | PROT_WRITE, MAP_SHARED, f.fd,
                 PTP_PAGE);
    if (f.map == MAP_FAILED)
        goto fail;
    before = ptp_mapped((uintptr_t) f.map);
    sticky_range_size(2 * PTP_PAGE);
    rc = msync(f.map, f.len, MS_SYNC);
    after = ptp_mapped((uintptr_t) f.map);
    snprintf(why, sizeof why, "msync %d, mapped %d, then %d", rc, before,
             after);
    check(rc == 0 && before == 0 && after == 1, name, why);
    goto out;
fail:
    test_fail(name, why);
out:
    msf_stop(&f);
}

/* Wait until the file's server holds a stat. */
static bool msf_stat_held(void)
{
    for (int i = 0; i < 500; ++i) {
        if (sticky_range_stat_held())
            return true;
        (void) nanosleep(&(struct timespec) {.tv_nsec = 10000000}, NULL);
    }
    return false;
}

/* A file of 100 bytes in a mapping of len made while it had two pages: an
 * msync asks for the size, and before the answer arrives the file grows to
 * len and a store is made at off, past the size the answer gives. Neither this
 * msync nor the next may lose it.
 */
static void ptp_msync_store_during_stat(size_t len,
                                        size_t off,
                                        const char *name)
{
    struct msf f;
    struct msf_sync m = {.rc = -2, .len = len};
    char why[128] = "setup failed";
    pthread_t t;
    bool held = false, started = false, ok;

    if (!msf_start_short(&f, 2 * PTP_PAGE, len)) {
        test_fail(name, "range server or mapping setup failed");
        goto out;
    }
    sticky_range_size(100);
    f.map[0] = 'a';
    if (msync(f.map, len, MS_SYNC) != 0) { /* the object takes 100 */
        test_fail(name, why);
        goto out;
    }
    f.map[1] = 'b';
    m.map = f.map;
    sticky_range_stat_hold(2000, 0);
    started = pthread_create(&t, NULL, msf_sync_thread, &m) == 0;
    held = started && msf_stat_held();
    if (held) {
        sticky_range_size(len);
        f.map[off] = 's';
    }
    sticky_range_stat_hold(0, 0);
    if (started)
        (void) pthread_join(t, NULL);
    snprintf(why, sizeof why, "held %d, msync %d, the mapping reads %d", held,
             m.rc, f.map[off]);
    ok = held && m.rc == 0 && f.map[off] == 's' &&
         msf_sync_gives(&f, f.map, len, 0, off, 's', why, sizeof why);
    if (ok && f.map[off] != 's') {
        snprintf(why, sizeof why, "the store is gone from memory");
        ok = false;
    }
    check(ok, name, why);
out:
    sticky_range_stat_hold(0, 0);
    msf_stop(&f);
}

/* msync(MS_SYNC | MS_INVALIDATE) has written the first page when the file grows
 * and a store is made past the size the call was given: the page is not read
 * again over its store, and the next msync, which asks for the size again,
 * writes it.
 */
static void ptp_invalidate_store_after_stat(void)
{
    const char *name = "msync invalidate keeps a store past its first size";
    struct msf f;
    struct msf_sync m = {.rc = -2, .len = 2 * PTP_PAGE,
                         .flags = MS_SYNC | MS_INVALIDATE};
    char why[128] = "setup failed";
    pthread_t t;
    bool held = false, started = false;

    if (!msf_start_short(&f, 2 * PTP_PAGE, 2 * PTP_PAGE)) {
        test_fail(name, "range server or mapping setup failed");
        goto out;
    }
    sticky_range_size(100);
    f.map[0] = 'a';
    m.map = f.map;
    if (!test_window_arm(PGRP_WINDOW_MSYNC_PAGE, 2000)) {
        test_fail(name, "arm refused");
        goto out;
    }
    started = pthread_create(&t, NULL, msf_sync_thread, &m) == 0;
    for (int i = 0; started && !held && i < 500; ++i) {
        held = test_window_arm(PGRP_WINDOW_ACTIVE, PGRP_WINDOW_MSYNC_PAGE);
        if (!held)
            (void) nanosleep(&(struct timespec) {.tv_nsec = 10000000}, NULL);
    }
    if (held) {
        sticky_range_size(2 * PTP_PAGE);
        f.map[PTP_PAGE + 5] = 's';
    }
    if (started)
        (void) pthread_join(t, NULL);
    snprintf(why, sizeof why, "held %d, msync %d, the store is not written",
             held, m.rc);
    check(held && m.rc == 0 &&
              msync(f.map, 2 * PTP_PAGE, MS_SYNC) == 0 &&
              msf_file_is(&f, PTP_PAGE + 5, 1, 's'),
          name,
          why);
out:
    (void) test_window_arm(PGRP_WINDOW_NONE, 0);
    msf_stop(&f);
}

/* A growth from 100 to 200 bytes waits for the file's server, during which the
 * file grows to the page and a store is made past 200: the write-back, which
 * writes up to 200, does not clean the page of that store.
 */
static void ptp_store_past_growth_target(void)
{
    const char *name = "msync keeps a store past the size it grows to";
    struct msf f;
    struct msf_sync m = {.rc = -2, .len = PTP_PAGE};
    char why[128] = "setup failed";
    pthread_t t;
    bool held = false, started = false, ok;

    if (!msf_start_short(&f, 100, PTP_PAGE)) {
        test_fail(name, "range server or mapping setup failed");
        goto out;
    }
    sticky_range_size(200);
    f.map[0] = 'a';
    m.map = f.map;
    sticky_range_read_hold(100);
    started = pthread_create(&t, NULL, msf_sync_thread, &m) == 0;
    held = started && msf_read_held();
    if (held) {
        /* The size first, so that the read let go finds the file longer. */
        sticky_range_size(PTP_PAGE);
        f.map[300] = 's';
    }
    sticky_range_read_hold(0);
    if (started)
        (void) pthread_join(t, NULL);
    snprintf(why, sizeof why, "held %d, msync %d", held, m.rc);
    ok = held && m.rc == 0 &&
         msf_sync_gives(&f, f.map, PTP_PAGE, 0, 300, 's', why, sizeof why);
    check(ok && f.map[300] == 's', name, why);
out:
    sticky_range_read_hold(0);
    msf_stop(&f);
}

/* An mmap asks for the size of a file of 100 bytes, and before the answer
 * arrives the file grows again and a store is made past 100, which with
 * invalidate an msync(MS_INVALIDATE) leaves in its page. The old size must not
 * erase the store.
 */
static void ptp_mmap_old_size(bool invalidate, const char *name)
{
    struct msf f;
    struct msf_mapper m = {.map = MAP_FAILED};
    char why[128] = "setup failed";
    void *keep = MAP_FAILED;
    pthread_t t;
    bool held = false, started = false, ok = false;

    /* keep stays while f.map is invalidated, for the msync that follows. */
    if (!msf_start(&f) || (keep = mmap(NULL, MSF_LEN, PROT_READ, MAP_SHARED,
                                       f.fd, 0)) == MAP_FAILED) {
        test_fail(name, why);
        goto out;
    }
    sticky_range_size(100);
    m.fd = f.fd;
    sticky_range_stat_hold(2000, 0);
    started = pthread_create(&t, NULL, msf_map_rw, &m) == 0;
    held = started && msf_stat_held();
    if (held) {
        sticky_range_size(MSF_LEN);
        f.map[PTP_PAGE + 5] = 's';
        ok = !invalidate || msync(f.map, MSF_LEN, MS_INVALIDATE) == 0;
    }
    sticky_range_stat_hold(0, 0);
    if (started)
        (void) pthread_join(t, NULL);
    snprintf(why, sizeof why, "held %d, invalidate %d, mmap %d", held, ok,
             m.map != MAP_FAILED);
    ok = held && ok && m.map != MAP_FAILED &&
         msf_sync_gives(&f, keep, MSF_LEN, 0, PTP_PAGE + 5, 's', why,
                        sizeof why);
    check(ok, name, why);
out:
    sticky_range_stat_hold(0, 0);
    if (m.map != MAP_FAILED)
        (void) munmap(m.map, MSF_LEN);
    if (keep != MAP_FAILED)
        (void) munmap(keep, MSF_LEN);
    msf_stop(&f);
}

/* A truncation that an mmap notices takes a store made before it, though no
 * write-back has taken that yet: once another writer has grown the file again
 * over the same bytes, the next write-back leaves that writer's there.
 */
static void ptp_truncate_then_regrow(void)
{
    const char *name = "a truncated store does not return over a regrown file";
    static unsigned char bytes[PTP_PAGE];
    struct msf f;
    void *other = MAP_FAILED;
    char why[128] = "setup failed";
    bool ok;

    if (!msf_start(&f)) {
        test_fail(name, why);
        goto out;
    }
    f.map[PTP_PAGE + 5] = 's';
    f.map[200] = 's';
    sticky_range_size(100);
    other = mmap(NULL, PTP_PAGE, PROT_READ, MAP_SHARED, f.fd, 0);
    ok = other != MAP_FAILED;
    snprintf(why, sizeof why, "after the truncation the pages read %d and %d",
             f.map[PTP_PAGE + 5], f.map[200]);
    ok = ok && f.map[PTP_PAGE + 5] == 0 && f.map[200] == 0;
    memset(bytes, 'W', sizeof bytes);
    sticky_range_size(MSF_LEN);
    ok = ok && pwrite(f.fd, bytes, PTP_PAGE - 100, 100) ==
                   (ssize_t) (PTP_PAGE - 100) &&
         pwrite(f.fd, bytes, PTP_PAGE, PTP_PAGE) == (ssize_t) PTP_PAGE &&
         msf_sync_gives(&f, f.map, MSF_LEN, 0, PTP_PAGE + 5, 'W', why,
                        sizeof why) &&
         msf_sync_gives(&f, f.map, MSF_LEN, 0, 200, 'W', why, sizeof why);
    if (ok) {
        snprintf(why, sizeof why, "the pages read %d and %d",
                 f.map[PTP_PAGE + 5], f.map[200]);
        ok = f.map[PTP_PAGE + 5] == 'W' && f.map[200] == 'W';
    }
    check(ok, name, why);
out:
    if (other != MAP_FAILED)
        (void) munmap(other, PTP_PAGE);
    msf_stop(&f);
}

/* A truncation that an mmap notices while a page past it holds a store not yet
 * taken drops the store with the rest of the page, so that a later growth and
 * store do not put the truncated bytes back.
 */
static void ptp_truncate_over_pending_store(void)
{
    const char *name = "msync drops what a truncation left beside a store";
    static const char zeros[PTP_PAGE];
    struct msf f;
    void *other = MAP_FAILED;
    char why[128] = "setup failed";
    bool ok;

    if (!msf_start(&f)) {
        test_fail(name, why);
        goto out;
    }
    f.map[PTP_PAGE + 5] = 's';
    sticky_range_size(100);
    other = mmap(NULL, PTP_PAGE, PROT_READ, MAP_SHARED, f.fd, 0);
    ok = other != MAP_FAILED && msync(f.map, MSF_LEN, MS_SYNC) == 0;
    sticky_range_size(MSF_LEN);
    ok = ok && pwrite(f.fd, zeros, PTP_PAGE, PTP_PAGE) == (ssize_t) PTP_PAGE;
    f.map[PTP_PAGE + 9] = 't';
    ok = ok && msf_sync_gives(&f, f.map, MSF_LEN, 0, PTP_PAGE + 9, 't', why,
                              sizeof why);
    if (ok && !msf_file_is(&f, PTP_PAGE + 100, 1, 0)) {
        snprintf(why, sizeof why, "a truncated byte is back in the file");
        ok = false;
    }
    check(ok, name, why);
out:
    if (other != MAP_FAILED)
        (void) munmap(other, PTP_PAGE);
    msf_stop(&f);
}

/* msync of a file that was truncated, whose server then fails the size query:
 * the call reports the error and writes nothing, so the file is not grown back.
 * The pages stay modified, for the call that has the size.
 */
static void ptp_msync_stat_fails(int error, const char *name)
{
    struct msf f;
    char why[128] = "setup failed";
    int rc, err, writes, end;

    if (!msf_start(&f)) {
        test_fail(name, why);
        goto out;
    }
    memset(f.map, 'n', 2 * PTP_PAGE);
    sticky_range_size(PTP_PAGE + 100);
    sticky_range_stat_fail(error, 0);
    errno = 0;
    rc = msync(f.map, MSF_LEN, MS_SYNC);
    err = errno;
    sticky_range_stat_fail(0, 0);
    sticky_range_written(&writes, &end);
    snprintf(why, sizeof why, "msync %d errno %d (want %d), %d writes to %d",
             rc, err, error, writes, end);
    if (rc != -1 || err != error || writes != 0) {
        test_fail(name, why);
        goto out;
    }
    rc = msync(f.map, MSF_LEN, MS_SYNC);
    sticky_range_written(&writes, &end);
    snprintf(why, sizeof why, "retry %d, %d writes to %d", rc, writes, end);
    check(rc == 0 && writes == 2 && end == (int) PTP_PAGE + 100 &&
              msf_file_is(&f, 0, 1, 'n') && msf_file_is(&f, PTP_PAGE, 1, 'n'),
          name, why);
out:
    sticky_range_stat_fail(0, 0);
    msf_stop(&f);
}

/* The file was truncated and the zeroing of what its cached page holds past the
 * new end fails: the size the object keeps is still the old one, above the
 * file's, so msync writes nothing rather than grow the file again.
 */
static void ptp_msync_shrink_fails(void)
{
    const char *name = "msync writes nothing when a shrink cannot be applied";
    struct msf f;
    char why[128] = "setup failed", arm[64];
    int rc, err, writes, end;
    bool taken;

    if (!msf_start(&f)) {
        test_fail(name, why);
        goto out;
    }
    f.map[0] = 'z';
    sticky_range_size(100);
    snprintf(arm, sizeof arm, "fail-kpage-zero %s", ptp_pid);
    if (zero_helper_cmd(arm) != 0) {
        test_fail(name, "injection refused");
        goto out;
    }
    errno = 0;
    rc = msync(f.map, MSF_LEN, MS_SYNC);
    err = errno;
    taken = zero_helper_cmd("kpage-zero-failed") == 0;
    (void) zero_helper_cmd("fail-kpage-zero 0");
    sticky_range_written(&writes, &end);
    snprintf(why, sizeof why, "msync %d errno %d, zero failure taken %d, %d writes to %d",
             rc, err, taken, writes, end);
    if (rc != -1 || err != EIO || !taken || writes != 0) {
        test_fail(name, why);
        goto out;
    }
    rc = msync(f.map, MSF_LEN, MS_SYNC);
    sticky_range_written(&writes, &end);
    snprintf(why, sizeof why, "retry %d, %d writes to %d", rc, writes, end);
    check(rc == 0 && writes == 1 && end == 100 && msf_file_is(&f, 0, 1, 'z'),
          name, why);
out:
    (void) zero_helper_cmd("fail-kpage-zero 0");
    msf_stop(&f);
}

/* msync(MS_SYNC | MS_INVALIDATE) with no size from the start: it writes nothing
 * and the mappings stay, so a store made after it is written with the first.
 */
static void ptp_invalidate_stat_fails(void)
{
    const char *name = "msync invalidate with no size keeps the mapping";
    struct msf f;
    char why[128] = "setup failed";
    int rc, err, writes, end;

    if (!msf_start(&f)) {
        test_fail(name, why);
        goto out;
    }
    f.map[0] = 'k';
    sticky_range_stat_fail(EIO, 0);
    errno = 0;
    rc = msync(f.map, MSF_LEN, MS_SYNC | MS_INVALIDATE);
    err = errno;
    sticky_range_stat_fail(0, 0);
    sticky_range_written(&writes, &end);
    snprintf(why, sizeof why, "msync %d errno %d, %d writes", rc, err, writes);
    if (rc != -1 || err != EIO || writes != 0) {
        test_fail(name, why);
        goto out;
    }
    f.map[1] = 'l'; /* faults if the entry is gone */
    check(msf_sync_gives(&f, f.map, MSF_LEN, 0, 0, 'k', why, sizeof why) &&
              msf_file_is(&f, 1, 1, 'l'),
          name, why);
out:
    sticky_range_stat_fail(0, 0);
    msf_stop(&f);
}

/* msync(MS_SYNC | MS_INVALIDATE) of one mapping whose file server holds the
 * answer to its first page write (held_sync false) or to its flush (true). The
 * limit counts from the start of the call: the write is waited for, as one
 * given up could still land over a later one, and past the limit nothing more
 * is asked; the flush is given up at the limit, while still held. Either way
 * the call fails with ETIMEDOUT and reads nothing again.
 */
static void ptp_invalidate_held_write(bool held_sync, const char *name)
{
    struct msf f;
    char why[160] = "setup failed";
    int rc, err, writes, end, reads, held;
    uint64_t took;

    if (!msf_start(&f)) {
        test_fail(name, why);
        goto out;
    }
    f.map[0] = 'h';
    if (held_sync)
        sticky_range_sync_hold(8000);
    else
        sticky_range_write_hold(6000);
    reads = sticky_range_reads();
    took = test_mono_ns();
    errno = 0;
    rc = msync(f.map, MSF_LEN, MS_SYNC | MS_INVALIDATE);
    err = errno;
    took = (test_mono_ns() - took) / 1000000;
    held = held_sync ? sticky_range_sync_held() : sticky_range_write_held();
    sticky_range_sync_hold(0);
    sticky_range_write_hold(0);
    reads = sticky_range_reads() - reads;
    sticky_range_written(&writes, &end);
    snprintf(why, sizeof why,
             "msync %d errno %d after %llu ms, held %d, %d writes, %d reads",
             rc, err, (unsigned long long) took, held, writes, reads);
    /* The held flush is let go at 8 s, the write at 6 s. */
    check(rc == -1 && err == ETIMEDOUT && held && writes == 1 && reads == 0 &&
              (held_sync ? took < 7500 : took >= 5900) && f.map[0] == 'h' &&
              msf_file_is(&f, 0, 1, 'h'),
          name, why);
out:
    sticky_range_sync_hold(0);
    sticky_range_write_hold(0);
    msf_stop(&f);
}

/* A store made while msync(MS_SYNC | MS_INVALIDATE) writes back, with the
 * file's server failing every size query after that write-back: the call needs
 * none (the pages read again are whole), the store is not written by it, and
 * its page is not read again over it; a later msync writes it.
 */
static void ptp_invalidate_second_stat_fails(void)
{
    const char *name = "msync invalidate keeps a store made during its write-back";
    struct msf f;
    struct msf_sync m = {.rc = -2, .len = MSF_LEN,
                         .flags = MS_SYNC | MS_INVALIDATE};
    void *view = MAP_FAILED, *keep = MAP_FAILED;
    char why[128] = "setup failed";
    pthread_t t;
    bool held = false, started = false, ok;
    int writes, end;

    /* keep stays while f.map is invalidated, for the msync that follows. */
    if (!msf_start(&f) || (keep = mmap(NULL, MSF_LEN, PROT_READ, MAP_SHARED,
                                       f.fd, 0)) == MAP_FAILED) {
        test_fail(name, why);
        goto out;
    }
    f.map[0] = 'a';
    m.map = f.map;
    if (!test_window_arm(PGRP_WINDOW_MSYNC_PAGE, 2000)) {
        test_fail(name, "arm refused");
        goto out;
    }
    started = pthread_create(&t, NULL, msf_sync_thread, &m) == 0;
    for (int i = 0; started && !held && i < 500; ++i) {
        held = test_window_arm(PGRP_WINDOW_ACTIVE, PGRP_WINDOW_MSYNC_PAGE);
        if (!held)
            (void) nanosleep(&(struct timespec) {.tv_nsec = 10000000}, NULL);
    }
    if (held) {
        f.map[PTP_PAGE + 5] = 's';
        sticky_range_stat_fail(EIO, 0);
    }
    if (started)
        (void) pthread_join(t, NULL);
    sticky_range_stat_fail(0, 0);
    sticky_range_written(&writes, &end);
    snprintf(why, sizeof why, "held %d, msync %d, %d writes", held, m.rc,
             writes);
    ok = held && m.rc == 0 && writes == 1;
    if (ok) {
        view = mmap(NULL, MSF_LEN, PROT_READ, MAP_SHARED, f.fd, 0);
        ok = view != MAP_FAILED &&
             ((unsigned char *) view)[PTP_PAGE + 5] == 's';
        if (!ok)
            snprintf(why, sizeof why, "the page with the store was read again");
    }
    ok = ok && msf_sync_gives(&f, keep, MSF_LEN, 0, PTP_PAGE + 5, 's', why,
                              sizeof why);
    check(ok, name, why);
out:
    (void) test_window_arm(PGRP_WINDOW_NONE, 0);
    sticky_range_stat_fail(0, 0);
    if (view != MAP_FAILED)
        (void) munmap(view, MSF_LEN);
    if (keep != MAP_FAILED)
        (void) munmap(keep, MSF_LEN);
    msf_stop(&f);
}

/* A growth read fails, and so does the size query that follows it to learn
 * whether the file shrank: msync writes nothing, the page below the old end
 * included, and reports the query's error rather than the read's.
 */
static void ptp_msync_growth_stat_fails(void)
{
    const char *name = "msync writes nothing when a growth loses the size";
    static unsigned char bytes[PTP_PAGE - 100];
    struct msf f;
    char why[128] = "setup failed";
    int writes, end;
    bool ok;

    if (!msf_start_short(&f, PTP_PAGE + 100, 2 * PTP_PAGE)) {
        test_fail(name, why);
        goto out;
    }
    f.map[0] = 'c';
    sticky_range_size(2 * PTP_PAGE);
    memset(bytes, 'x', sizeof bytes);
    ok = pwrite(f.fd, bytes, sizeof bytes, PTP_PAGE + 100) ==
         (ssize_t) sizeof bytes;
    sticky_range_store(); /* count from here */
    sticky_range_read_fail(PTP_PAGE + 100 + 256);
    sticky_range_stat_fail(EINTR, 1); /* the first answers */
    ok = ok && msf_sync_gives(&f, f.map, 2 * PTP_PAGE, EINTR, 0, 0, why,
                              sizeof why);
    sticky_range_stat_fail(0, 0);
    sticky_range_read_fail(0);
    sticky_range_written(&writes, &end);
    if (ok && writes != 0) {
        snprintf(why, sizeof why, "%d writes with no size", writes);
        ok = false;
    }
    ok = ok && msf_sync_gives(&f, f.map, 2 * PTP_PAGE, 0, 0, 'c', why,
                              sizeof why);
    check(ok, name, why);
out:
    sticky_range_stat_fail(0, 0);
    sticky_range_read_fail(0);
    msf_stop(&f);
}

/* munmap whose size query fails writes up to the size last known. */
static void ptp_munmap_stat_fails(void)
{
    const char *name = "munmap writes when the size cannot be asked";
    struct msf f;
    char why[128] = "setup failed";
    int rc, writes, end;

    if (!msf_start(&f)) {
        test_fail(name, why);
        goto out;
    }
    f.map[0] = 'w';
    sticky_range_stat_fail(EIO, 0);
    rc = munmap(f.map, MSF_LEN);
    f.map = MAP_FAILED;
    sticky_range_stat_fail(0, 0);
    sticky_range_written(&writes, &end);
    snprintf(why, sizeof why, "munmap %d, %d writes to %d", rc, writes, end);
    check(rc == 0 && writes == 1 && end == (int) PTP_PAGE &&
              msf_file_is(&f, 0, 1, 'w'),
          name, why);
out:
    sticky_range_stat_fail(0, 0);
    msf_stop(&f);
}

/* Whether roottask's log holds want. */
static bool ptp_log_has(const char *want)
{
    char *log = eh_read_log();
    bool found = log && strstr(log, want);

    free(log);
    return found;
}

/* An object freed with a page whose write failed at munmap says so: the file
 * refuses every write, so the cleaner's tries at it fail too, and after the
 * last one the page is discarded. The log line is rate limited (eight in ten
 * seconds), and no test before this one leaves a modified page behind.
 */
static void ptp_discard_logged(void)
{
    const char *name = "a discarded object's unwritten page is logged";
    struct msf f = {.map = MAP_FAILED, .fd = -1, .len = MSF_LEN};
    char why[128] = "setup failed";
    char want[64];
    struct timespec now = {0};
    bool found = false;
    int ino;

    if (!msf_start_unmapped(&f)) {
        test_fail(name, why);
        goto out;
    }
    /* An inode of this run's own: the log keeps an earlier run's line. */
    (void) clock_gettime(CLOCK_MONOTONIC, &now);
    ino = 0x10000 + (int) (now.tv_nsec & 0xffffff);
    sticky_range_ino(ino);
    snprintf(want, sizeof want,
             "dev 0x4b86 ino %d from offset 0x2000", ino);
    f.map = mmap(NULL, MSF_LEN, PROT_READ | PROT_WRITE, MAP_SHARED, f.fd, 0);
    if (f.map == MAP_FAILED) {
        test_fail(name, why);
        goto out;
    }
    f.map[2 * PTP_PAGE] = 'g';
    sticky_range_refuse_writes();
    if (munmap(f.map, MSF_LEN) != 0) {
        test_fail(name, why);
        goto out;
    }
    f.map = MAP_FAILED;
    /* The cleaner's tries, a second and more apart, take a few seconds. */
    for (int i = 0; !found && i < 1000; ++i) {
        found = ptp_log_has(want);
        if (!found)
            (void) nanosleep(&(struct timespec) {.tv_nsec = 20000000}, NULL);
    }
    check(found, name, "no report in /sys/log");
out:
    msf_stop(&f);
}

/* The page-table holds of the dirty-page calls, from the kernel's counters
 * (CONFIG_INSTRUMENTATION only: the control returns ENOTSUP without them). The
 * msync and munmap cases of the group they follow run the clean, peek and
 * tracked unmap calls; a tracked unmap counts under the unmap kind. Nothing
 * here limits a hold, it prints them, and checks that no call covered more
 * than one 2 MiB region.
 */
static void ptp_dirty_span_report(const struct _pte_span_stats *s)
{
    printf("  INFO  pte-partial page-table holds: calls=%llu longest_len=%llu "
           "clean_calls=%llu clean_max_ns=%llu peek_calls=%llu "
           "peek_max_ns=%llu unmap_calls=%llu unmap_max_ns=%llu\n",
           (unsigned long long) s->count, (unsigned long long) s->longest_len,
           (unsigned long long) s->op_count[_PTE_SPAN_CLEAN],
           (unsigned long long) s->op_max_ns[_PTE_SPAN_CLEAN],
           (unsigned long long) s->op_count[_PTE_SPAN_PEEK],
           (unsigned long long) s->op_max_ns[_PTE_SPAN_PEEK],
           (unsigned long long) s->op_count[_PTE_SPAN_UNMAP],
           (unsigned long long) s->op_max_ns[_PTE_SPAN_UNMAP]);
    check(s->count > 0 && s->longest_len <= ((uint64_t) 2 << 20),
          "no page-table call of the msync group covered more than 2 MiB",
          s->count ? "a call covered more than one 2 MiB region"
                   : "the group made no counted page-table call");
}

/* A server that does not answer in time: SLOW_STAT holds the size query,
 * SLOW_READ gives the bytes of a growth one at a time, each 300 ms late, and
 * SLOW_RESTAT does the first after a read that came up short. msync, or for
 * SLOW_MMAP an mmap that finds the growth, gives up after 5 seconds with
 * ETIMEDOUT, while the server goes on like that until the test lets it go after
 * SLOW_GIVES_UP_MS, and a call that is not over by then has waited for it. The
 * growth keeps the page read before the server fell behind and nothing of the
 * next, and goes on once it answers. SLOW_LATE_RESTAT has the reads of both
 * pages come late, the second's then fail, and the size query after them take 3
 * seconds: that is more than 5 seconds in all, but each step is in time, so
 * msync waits for the answer and reports the read (EIO). SLOW_UNMAP_STAT and
 * SLOW_UNMAP_READ are the stat and the reads for a munmap, which gives up on
 * them as soon and writes the store in the page that it has. The write has no
 * limit, so after a held size query it waits until the server's one thread is
 * let go: that munmap gave up on the query shows in the write, which ends at the
 * size known before. With late reads it shows in munmap being over before the
 * server is let go.
 */
enum slow_mode {
    SLOW_STAT,
    SLOW_RESTAT,
    SLOW_LATE_RESTAT,
    SLOW_READ,
    SLOW_MMAP,
    SLOW_UNMAP_STAT,
    SLOW_UNMAP_READ
};

#define SLOW_GIVES_UP_MS 12000
#define SLOW_HOLD_MS 30000

struct slow_call {
    const struct msf *f;
    enum slow_mode mode;
    int err;
    long ms;
    atomic_int done;
};

static void *slow_call_thread(void *arg)
{
    struct slow_call *c = arg;
    uint64_t start = test_mono_ns();
    void *p = NULL;
    int rc;

    errno = 0;
    if (c->mode == SLOW_MMAP) {
        p = mmap(NULL, PTP_PAGE, PROT_READ, MAP_SHARED, c->f->fd, 0);
        rc = p == MAP_FAILED ? -1 : 0;
    } else if (c->mode >= SLOW_UNMAP_STAT) {
        rc = munmap(c->f->map, c->f->len);
    } else {
        rc = msync(c->f->map, 4 * PTP_PAGE, MS_SYNC);
    }
    c->err = rc == 0 ? 0 : errno;
    c->ms = (long) ((test_mono_ns() - start) / 1000000);
    if (c->mode == SLOW_MMAP && rc == 0)
        (void) munmap(p, PTP_PAGE);
    atomic_store(&c->done, 1);
    return NULL;
}

static void slow_server_release(void)
{
    sticky_range_stat_hold(0, 0);
    sticky_range_read_trickle(0, 0);
    sticky_range_read_pace(0);
    sticky_range_read_hold(0);
    sticky_range_read_fail(0);
}

static void ptp_slow_server(enum slow_mode mode, const char *name)
{
    struct msf f;
    struct slow_call c = {.f = &f, .mode = mode, .err = -1};
    void *other = MAP_FAILED;
    bool unmaps = mode >= SLOW_UNMAP_STAT;
    bool reads = mode == SLOW_READ || mode == SLOW_MMAP ||
                 mode == SLOW_UNMAP_READ;
    bool late = mode == SLOW_LATE_RESTAT;
    char why[160] = "setup failed";
    pthread_t t;
    int writes, end, want_end;
    bool ok, over;

    if (!msf_start_growing(&f, &other)) {
        test_fail(name, why);
        goto out;
    }
    f.map[10] = 's';
    sticky_range_store(); /* count from here */
    if (reads)
        sticky_range_read_trickle(300, PTP_PAGE);
    if (mode == SLOW_RESTAT)
        sticky_range_read_fail(PTP_PAGE);
    if (late) {
        /* 2 seconds a page, less the last KiB of the second */
        sticky_range_read_pace(500);
        sticky_range_read_fail(2 * PTP_PAGE - 1024);
    }
    if (!reads) /* the first size query, or the one after the failed read */
        sticky_range_stat_hold(late ? 3000 : SLOW_HOLD_MS,
                               mode == SLOW_RESTAT || late);
    if (pthread_create(&t, NULL, slow_call_thread, &c) != 0) {
        test_fail(name, why);
        goto out;
    }
    over = test_wait_flag(&c.done, 1, late ? SLOW_HOLD_MS : SLOW_GIVES_UP_MS);
    slow_server_release();
    (void) pthread_join(t, NULL);
    sticky_range_written(&writes, &end);
    if (unmaps) {
        f.map = MAP_FAILED;
        /* The size known before, or the end of the one page read. */
        want_end = mode == SLOW_UNMAP_STAT ? 100 : (int) PTP_PAGE;
        snprintf(why, sizeof why,
                 "errno %d after %ld ms, %d writes to %d (want %d)", c.err,
                 c.ms, writes, end, want_end);
        check(c.err == 0 && (over || mode == SLOW_UNMAP_STAT) &&
                  writes == 1 && end == want_end &&
                  msf_file_is(&f, 10, 1, 's'),
              name, why);
        goto out;
    }
    snprintf(why, sizeof why,
             "errno %d after %ld ms, %d writes, the pages read %d and %d",
             c.err, c.ms, writes, f.map[1000], f.map[PTP_PAGE + 5]);
    ok = over && c.err == (late ? EIO : ETIMEDOUT) &&
         f.map[1000] == (mode == SLOW_STAT ? 0 : 'x') &&
         f.map[PTP_PAGE + 5] == 0 &&
         /* With a size from the server, the store in the page read is written. */
         (reads || writes == (late ? 1 : 0));
    ok = ok && msf_sync_gives(&f, f.map, 4 * PTP_PAGE, 0, 10, 's', why,
                              sizeof why);
    if (ok && f.map[PTP_PAGE + 5] != 'x') {
        snprintf(why, sizeof why, "the growth did not go on: %d",
                 f.map[PTP_PAGE + 5]);
        ok = false;
    }
    check(ok, name, why);
out:
    slow_server_release();
    if (other != MAP_FAILED)
        (void) munmap(other, PTP_PAGE);
    msf_stop(&f);
}

/* A file server that needs memory while it serves the write-back that found its
 * file grown: its mmap() is answered, though the growth still waits for that
 * write-back to end, and so the msync() comes back.
 */
static void ptp_grown_server_maps(void)
{
    const char *name = "a file server can map memory during a write-back";
    struct msf f;
    struct slow_call c = {.f = &f, .mode = SLOW_STAT, .err = -1};
    char why[128] = "setup failed";
    pthread_t t;
    bool over;

    if (!msf_start_short(&f, PTP_PAGE, MSF_LEN)) {
        test_fail(name, why);
        goto out;
    }
    sticky_range_size(3 * PTP_PAGE);
    sticky_range_write_maps(true);
    f.map[0] = 'm';
    if (pthread_create(&t, NULL, slow_call_thread, &c) != 0) {
        test_fail(name, why);
        goto out;
    }
    over = test_wait_flag(&c.done, 1, SLOW_GIVES_UP_MS);
    if (!over)
        sticky_range_stop(); /* nothing else ends it */
    (void) pthread_join(t, NULL);
    snprintf(why, sizeof why, "msync errno %d after %ld ms", c.err, c.ms);
    check(over && c.err == 0 && ptp_mapped((uintptr_t) f.map + PTP_PAGE) == 1,
          name, why);
out:
    msf_stop(&f);
}

/* A server that stops answering reads as the pages of a growth are mapped: the
 * call waits for it once, and not again for each mapping of the file.
 */
static void ptp_grown_server_stuck(void)
{
    const char *name = "a growth waits once for a server that is stuck";
    enum { MAPS = 8 }; /* a wait of some seconds each, if each one waits */
    struct msf f;
    struct slow_call c = {.f = &f, .mode = SLOW_STAT, .err = -1};
    void *maps[MAPS];
    char why[128] = "setup failed";
    pthread_t t;
    bool over, ok = true;

    for (int i = 0; i < MAPS; ++i)
        maps[i] = MAP_FAILED;
    ok = msf_start_short(&f, PTP_PAGE, MSF_LEN);
    for (int i = 0; ok && i < MAPS; ++i) {
        maps[i] = mmap(NULL, MSF_LEN, PROT_READ, MAP_SHARED, f.fd, 0);
        ok = maps[i] != MAP_FAILED;
    }
    sticky_range_size(3 * PTP_PAGE);
    sticky_range_read_hold(PTP_PAGE);
    if (ok)
        f.map[0] = 'm';
    if (!ok || pthread_create(&t, NULL, slow_call_thread, &c) != 0) {
        test_fail(name, why);
        goto out;
    }
    over = test_wait_flag(&c.done, 1, SLOW_HOLD_MS);
    slow_server_release();
    (void) pthread_join(t, NULL);
    snprintf(why, sizeof why, "msync errno %d after %ld ms", c.err, c.ms);
    check(over && c.err == 0, name, why);
out:
    slow_server_release();
    for (int i = 0; i < MAPS; ++i) {
        if (maps[i] != MAP_FAILED)
            (void) munmap(maps[i], MSF_LEN);
    }
    msf_stop(&f);
}

/* Another writer grows the file under the mapping's cached pages, and its
 * server gives each page in good time but the whole growth only after more than
 * the 5 seconds that one page may take. Every call that takes the size waits
 * for all of it: an msync() and an mmap() succeed, and a munmap() and an exit,
 * which no later call completes, write the store in the last page.
 */
enum slow_growth { GROWTH_MSYNC, GROWTH_MMAP, GROWTH_MUNMAP, GROWTH_EXIT };

static void ptp_slow_growth(enum slow_growth by, const char *name)
{
    bool by_exit = by == GROWTH_EXIT;
    static unsigned char bytes[3 * PTP_PAGE];
    struct msf f;
    void *other = MAP_FAILED;
    char why[160] = "setup failed";
    pid_t pid = -1;
    uint64_t start;
    int rc, status = 0, before, writes, end;
    long ms;
    bool file;

    if (!msf_start_short(&f, 4 * PTP_PAGE, 4 * PTP_PAGE))
        goto fail;
    if (by_exit) {
        pid = sticky_range_child("exit-late");
        if (pid == -1 || !sticky_range_child_ready())
            goto fail;
    }
    /* The object takes 100 bytes, with its four pages cached. */
    sticky_range_size(100);
    other = mmap(NULL, PTP_PAGE, PROT_READ, MAP_SHARED, f.fd, 0);
    if (other == MAP_FAILED || munmap(other, PTP_PAGE) != 0)
        goto fail;
    memset(bytes, 'x', sizeof bytes);
    sticky_range_size(3 * PTP_PAGE);
    if (pwrite(f.fd, bytes, 3 * PTP_PAGE - 100, 100) !=
        (ssize_t) (3 * PTP_PAGE - 100))
        goto fail;

    /* No mapping but the one that goes: a page it leaves behind is lost. */
    if (by_exit) {
        rc = munmap(f.map, f.len);
        f.map = MAP_FAILED;
        if (rc != 0)
            goto fail;
    } else {
        f.map[2 * PTP_PAGE + 9] = 's';
    }
    sticky_range_read_pace(500); /* a page in 2 seconds */
    start = test_mono_ns();
    if (by_exit) {
        sticky_range_written(&before, &end);
        sticky_range_child_go();
        rc = test_waitpid(pid, &status) == pid ? status : -1;
        pid = -1;
        /* The exit unmaps after the parent may have reaped the child. */
        writes = before;
        for (int i = 0; rc == 0 && writes == before && i < 3000; ++i) {
            (void) nanosleep(&(struct timespec) {.tv_nsec = 10000000}, NULL);
            sticky_range_written(&writes, &end);
        }
    } else if (by == GROWTH_MUNMAP) {
        rc = munmap(f.map, f.len);
        f.map = MAP_FAILED;
    } else if (by == GROWTH_MMAP) {
        other = mmap(NULL, PTP_PAGE, PROT_READ, MAP_SHARED, f.fd, 0);
        rc = other == MAP_FAILED ? errno : 0;
    } else {
        rc = msync(f.map, f.len, MS_SYNC) == 0 ? 0 : errno;
    }
    ms = (long) ((test_mono_ns() - start) / 1000000);
    slow_server_release();
    if (by == GROWTH_MMAP && other != MAP_FAILED &&
        (munmap(other, PTP_PAGE) != 0 || msync(f.map, f.len, MS_SYNC) != 0))
        rc = errno;
    file = msf_file_is(&f, 2 * PTP_PAGE + 9, 1, 's') &&
           msf_file_is(&f, 100, PTP_PAGE - 100, 'x') &&
           msf_file_is(&f, PTP_PAGE, PTP_PAGE, 'x') &&
           msf_file_is(&f, 2 * PTP_PAGE, 9, 'x') &&
           msf_file_is(&f, 2 * PTP_PAGE + 10, PTP_PAGE - 10, 'x');
    snprintf(why, sizeof why,
             "result %d after %ld ms, the file has the %s bytes", rc, ms,
             file ? "right" : "wrong");
    check(rc == 0 && ms > 5000 && file, name, why);
    goto out;
fail:
    test_fail(name, why);
out:
    slow_server_release();
    if (pid != -1) {
        (void) kill(pid, SIGKILL);
        (void) test_waitpid(pid, &status);
    }
    msf_stop(&f);
}

static void *msf_map_ro(void *arg)
{
    struct msf_mapper *m = arg;

    m->map = mmap(NULL, MSF_LEN, PROT_READ, MAP_SHARED, m->fd, 0);
    m->err = m->map == MAP_FAILED ? errno : 0;
    return NULL;
}

/* Whether the first byte of page n of the mapping can be read, and is c. */
static bool msf_page_reads(const struct msf *f, unsigned n, int c)
{
    return ptp_mapped((uintptr_t) f->map + n * PTP_PAGE) == 1 &&
           f->map[n * PTP_PAGE] == c;
}

/* Change the first bytes of the file's first two pages to c. */
static bool msf_file_change(const struct msf *f, int c)
{
    unsigned char bytes[256];

    memset(bytes, c, sizeof bytes);
    return pwrite(f->fd, bytes, sizeof bytes, 0) == (ssize_t) sizeof bytes &&
           pwrite(f->fd, bytes, sizeof bytes, PTP_PAGE) ==
               (ssize_t) sizeof bytes;
}

/* A file server whose read claims more bytes than were asked for: msync
 * (MS_INVALIDATE) fails with EIO, and the page keeps what it had, not the
 * file's new bytes with what the server did not give.
 */
static void ptp_invalidate_overclaimed(void)
{
    const char *name = "msync invalidate fails a read that claims too much";
    struct msf f;
    char why[128] = "setup failed";
    int rc, err;

    if (!msf_start(&f) || !msf_page_reads(&f, 0, 'A') ||
        !msf_page_reads(&f, 1, 'A') || !msf_file_change(&f, 'N')) {
        test_fail(name, why);
        goto out;
    }
    sticky_range_read_claim(1);
    errno = 0;
    rc = msync(f.map, MSF_LEN, MS_INVALIDATE);
    err = errno;
    sticky_range_read_claim(0);
    snprintf(why, sizeof why, "msync %d errno %d, page 0 %#x, page 1 %#x", rc,
             err, (unsigned char) f.map[0], (unsigned char) f.map[PTP_PAGE]);
    check(rc == -1 && err == EIO && msf_page_reads(&f, 0, 'A') &&
              msf_page_reads(&f, 1, 'A'),
          name, why);
out:
    sticky_range_read_claim(0);
    msf_stop(&f);
}

/* One mmap() of the file, undone at once: 0 or its errno. */
static int msf_remap(const struct msf *f)
{
    void *p = mmap(NULL, PTP_PAGE, PROT_READ, MAP_SHARED, f->fd, 0);

    if (p == MAP_FAILED)
        return errno;
    (void) munmap(p, PTP_PAGE);
    return 0;
}

/* A store that a truncation took does not count any more, once an mmap has
 * taken the short size: the file then grows, another mmap reads the new bytes
 * over the page, and a later write by somebody else is not written over with
 * them. With fails the store cannot be taken from the mapping at first: that
 * mmap fails, and the next takes the short size.
 */
static void ptp_truncated_store_forgotten(bool fails, const char *name)
{
    static unsigned char bytes[PTP_PAGE];
    struct msf f;
    char why[128] = "setup failed";
    bool ok;

    if (!msf_start(&f)) {
        test_fail(name, why);
        goto out;
    }
    f.map[PTP_PAGE + 5] = 's';
    sticky_range_size(100);
    ok = true;
    if (fails)
        ok = inject_run("fail-msync", "collect", NULL) == 0 &&
             msf_remap(&f) == ENOMEM;
    if (!ok)
        snprintf(why, sizeof why, "the mmap did not fail");
    else
        snprintf(why, sizeof why, "the page does not read as the file");
    ok = ok && msf_remap(&f) == 0;
    memset(bytes, 'W', sizeof bytes);
    sticky_range_size(MSF_LEN);
    ok = ok &&
         pwrite(f.fd, bytes, PTP_PAGE, PTP_PAGE) == (ssize_t) PTP_PAGE &&
         msf_remap(&f) == 0 && msf_page_reads(&f, 1, 'W') &&
         pwrite(f.fd, "X", 1, PTP_PAGE + 5) == 1 &&
         msf_sync_gives(&f, f.map, MSF_LEN, 0, PTP_PAGE + 5, 'X', why,
                        sizeof why);
    check(ok, name, why);
out:
    msf_stop(&f);
}

/* A file that changed is read again page by page: a page with a store keeps it,
 * the others get the file's bytes, and as one was passed over the next mmap()
 * reads the file again, though its time is still the same.
 */
static void ptp_reload_by_page(void)
{
    const char *name = "a reload passes over the stored page only";
    struct msf f;
    char why[128] = "setup failed";
    bool ok;

    if (!msf_start(&f)) {
        test_fail(name, why);
        goto out;
    }
    f.map[0] = 'k';
    ok = msf_file_change(&f, 'N');
    sticky_range_mtime(2000);
    ok = ok && msf_remap(&f) == 0 && msf_page_reads(&f, 1, 'N') &&
         f.map[0] == 'k';
    snprintf(why, sizeof why, "the stored page reads %d", f.map[0]);
    if (ok) {
        ok = msf_file_change(&f, 'M') && msf_remap(&f) == 0 &&
             msf_page_reads(&f, 1, 'M') && f.map[0] == 'k';
        snprintf(why, sizeof why, "the next mmap did not read the file again");
    }
    ok = ok && msf_sync_gives(&f, f.map, MSF_LEN, 0, 0, 'k', why, sizeof why);
    if (ok) {
        /* Nothing is stored now: the reload is done, and once. */
        ok = msf_remap(&f) == 0 && msf_file_change(&f, 'L') &&
             msf_remap(&f) == 0 && msf_page_reads(&f, 1, 'M');
        snprintf(why, sizeof why, "the same file was read twice");
    }
    check(ok, name, why);
out:
    msf_stop(&f);
}

/* A reload does not ask for the bytes of a page it passes over: that the server
 * cannot give them does not fail the mmap().
 */
static void ptp_reload_stored_unread(void)
{
    const char *name = "a reload does not read a stored page";
    struct msf f;
    char why[128] = "setup failed";
    int err;
    bool ok;

    if (!msf_start(&f) || !msf_file_change(&f, 'N')) {
        test_fail(name, why);
        goto out;
    }
    f.map[3 * PTP_PAGE] = 'k';
    sticky_range_read_fail(3 * PTP_PAGE);
    sticky_range_mtime(2000);
    err = msf_remap(&f);
    sticky_range_read_fail(0);
    snprintf(why, sizeof why, "mmap errno %d, the pages read %d and %d", err,
             f.map[PTP_PAGE], f.map[3 * PTP_PAGE]);
    ok = err == 0 && msf_page_reads(&f, 1, 'N') &&
         msf_page_reads(&f, 3, 'k');
    check(ok, name, why);
out:
    sticky_range_read_fail(0);
    msf_stop(&f);
}

/* A reload whose read fails, or whose server takes too long, fails the mmap()
 * and takes no page away from the mappings; the next mmap() completes it.
 */
static void ptp_reload_fails(bool slow, const char *name)
{
    struct msf f;
    char why[128] = "setup failed";
    uint64_t t0, ms;
    int err;
    bool ok;

    if (!msf_start(&f)) {
        test_fail(name, why);
        goto out;
    }
    ok = msf_file_change(&f, 'N');
    if (slow)
        sticky_range_read_trickle(100, PTP_PAGE + 1);
    else
        sticky_range_read_fail(PTP_PAGE + 1);
    sticky_range_mtime(2000);
    t0 = test_mono_ns();
    err = msf_remap(&f);
    ms = (test_mono_ns() - t0) / 1000000;
    slow_server_release();
    snprintf(why, sizeof why, "mmap errno %d after %d ms", err, (int) ms);
    ok = ok && err == (slow ? ETIMEDOUT : EIO) && ms < SLOW_GIVES_UP_MS;
    if (ok) {
        snprintf(why, sizeof why, "a page is gone or half read");
        ok = msf_page_reads(&f, 0, 'N') &&
             ptp_mapped((uintptr_t) f.map + PTP_PAGE) == 1 &&
             f.map[PTP_PAGE] != 'N';
    }
    if (ok) {
        snprintf(why, sizeof why, "the next mmap did not complete the reload");
        ok = msf_remap(&f) == 0 && msf_page_reads(&f, 1, 'N');
    }
    check(ok, name, why);
out:
    slow_server_release();
    msf_stop(&f);
}

/* A store made while a reload changes its page: after the look at the page's
 * stores and before the file's bytes go in. The store stays, whatever byte it
 * stores, also the one the page holds already: the page is left as it was, with
 * the store, and the write-back puts it over the file's new bytes. The page
 * after it takes them.
 */
static void ptp_store_beside_reload(int c, const char *name)
{
    struct msf f;
    struct msf_mapper m = {.map = MAP_FAILED};
    char why[128] = "setup failed";
    pthread_t t;
    bool held, ok;

    if (!msf_start(&f) || !msf_file_change(&f, 'N')) {
        test_fail(name, why);
        goto out;
    }
    m.fd = f.fd;
    sticky_range_mtime(2000);
    if (!test_window_arm(PGRP_WINDOW_MSYNC_MERGE, MERGE_HOLD_MS) ||
        pthread_create(&t, NULL, msf_map_ro, &m) != 0) {
        test_fail(name, why);
        goto out;
    }
    held = msf_window_held(PGRP_WINDOW_MSYNC_MERGE);
    ok = held && ptp_mapped((uintptr_t) f.map) == 1;
    if (ok) {
        ((volatile unsigned char *) f.map)[20] = (unsigned char) c;
        ok = test_window_arm(PGRP_WINDOW_ACTIVE, PGRP_WINDOW_MSYNC_MERGE);
    }
    (void) pthread_join(t, NULL);
    ok = ok && m.map != MAP_FAILED && msf_page_reads(&f, 0, 'A') &&
         f.map[20] == c && f.map[21] == 'A' && msf_page_reads(&f, 1, 'N');
    snprintf(why, sizeof why, "held %d, mmap %d, bytes %d %d, the store lost",
             held, m.map != MAP_FAILED, f.map[20], f.map[21]);
    ok = ok && msf_sync_gives(&f, f.map, MSF_LEN, 0, 20, c, why, sizeof why) &&
         msf_file_is(&f, 21, 1, 'A') && msf_file_is(&f, PTP_PAGE, 1, 'N');
    check(ok, name, why);
out:
    (void) test_window_arm(PGRP_WINDOW_NONE, 0);
    if (m.map != MAP_FAILED)
        (void) munmap(m.map, MSF_LEN);
    msf_stop(&f);
}

/* Bytes a reply copies into a page needs more than the kernel buffers for a
 * short reply (HELD_SHORT_MSG_LEN, the kernel's _SHORT_MSG_LEN in
 * kernel/include/objects.h), which the reader's own thread copies through the
 * user address on its way out of the kernel: past that the server's transfer
 * maps the reader's pages and copies through the direct map (mm_map_xfer). The
 * short read's reply, 20 bytes less, is past it too.
 */
#define HELD_SHORT_MSG_LEN 256
#define HELD_XFER_BYTES 300
_Static_assert(HELD_XFER_BYTES - 20 > HELD_SHORT_MSG_LEN,
               "a held transfer's reply is not copied as a short reply");

/* A writer of the page: a store of 'A' at 20, or a read() from a pipe of len
 * bytes, at most HELD_XFER_BYTES, to at. It is made before the call it meets,
 * as a thread that waits for its turn in read(): an msync() holds the process's
 * address space, which a thread's creation needs. With store set it reads one
 * byte from fd, then stores; else it reads into at from fd. It notes when it is
 * done.
 */
struct held_store {
    volatile unsigned char *at;
    size_t len;
    bool store;
    int fd;
    atomic_int done;
    ssize_t got;
    struct timespec t_done;
};

static void *held_store_run(void *arg)
{
    struct held_store *h = arg;
    char go;

    if (h->store) {
        h->got = read(h->fd, &go, 1);
        if (h->got == 1)
            *h->at = 'A';
    } else {
        h->got = read(h->fd, (void *) h->at, h->len);
    }
    (void) clock_gettime(CLOCK_MONOTONIC, &h->t_done);
    atomic_store(&h->done, 1);
    return NULL;
}

/* Let a held_store go: len bytes of c into the pipe it reads. */
static bool held_store_feed(int fd, size_t len, char c)
{
    char buf[HELD_XFER_BYTES];

    memset(buf, c, len);
    return write(fd, buf, len) == (ssize_t) len;
}

/* A feeder of a held_store, for a reply that is held on its way: the write()
 * that makes the pipe's server reply returns only once the reply has been
 * copied, so it is made on a thread of its own, made before the call it meets,
 * which waits in read() on go for a byte that lets it write.
 */
struct held_feed {
    int go, fd;
    size_t len;
    atomic_int fed; /* 1 written, -1 failed */
};

static void *held_feed_run(void *arg)
{
    struct held_feed *hf = arg;
    char b;

    if (read(hf->go, &b, 1) == 1 && held_store_feed(hf->fd, hf->len, 'A'))
        atomic_store(&hf->fed, 1);
    else
        atomic_store(&hf->fed, -1);
    return NULL;
}

struct msf_syncer {
    const struct msf *f;
    int rc, err;
};

static void *msf_invalidate(void *arg)
{
    struct msf_syncer *s = arg;

    s->rc = msync(s->f->map, MSF_LEN, MS_INVALIDATE);
    s->err = s->rc ? errno : 0;
    return NULL;
}

/* Whether a came before b. */
static bool ts_before(const struct timespec *a, const struct timespec *b)
{
    return a->tv_sec < b->tv_sec ||
           (a->tv_sec == b->tv_sec && a->tv_nsec < b->tv_nsec);
}

/* How long a refresh, and a transfer, is held at most; the writer must be done
 * within HELD_WRITER_MS of its start, and the test lets the refresh go well
 * before its hold would end by itself.
 */
#define HELD_REFRESH_MS 4000
#define HELD_WRITER_MS 1500

/* While a hart is held, nothing here may spawn a process (inject_run): the
 * spawn, and the reaping of one, can wait for an RCU grace period on the held
 * hart, and so for the hold to end by itself. The holds are seen and let go by
 * watchers spawned before them (stall_watch_start_spin), which poll without
 * sleeping and release their site when their command pipe closes; this thread
 * does not sleep either, as the held hart may be the one that expires timers.
 * The watchers are reaped once nothing is held.
 */

/* Spin, yielding, until *flag is set or ms have passed since t0. */
static bool held_spin_until(atomic_int *flag, const struct timespec *t0, long ms)
{
    while (!atomic_load(flag) && ms_since(t0) < ms)
        (void) sched_yield();
    return atomic_load(flag) != 0;
}

/* The start of a held case: f with both pages read as 'A' and the file then
 * changed to 'N', and a pipe pfd. It needs three harts, the third for needs,
 * else the case is skipped. 1 when set up; 0 when skipped; -1 when the case
 * failed, with f to stop.
 */
static int held_fixture_start(const char *name,
                              const char *needs,
                              struct msf *f,
                              int pfd[2])
{
    char why[64];

    if (sysconf(_SC_NPROCESSORS_ONLN) < 3) {
        snprintf(why, sizeof why, "needs a third hart for the %s", needs);
        test_skip(name, why);
        return 0;
    }
    if (!msf_start(f) || !msf_page_reads(f, 0, 'A') ||
        !msf_page_reads(f, 1, 'A') || !msf_file_change(f, 'N') ||
        pipe(pfd) != 0) {
        test_fail(name, "setup failed");
        return -1;
    }
    return 1;
}

/* Arm the hold of site (page-refresh or xfer-store) for this process, for
 * HELD_REFRESH_MS at most, and start a watcher w of it, which waits for
 * stall_watch_go. False if either failed.
 */
static bool held_arm(const char *site, struct stall_watch *w)
{
    char cmd[32], pid[16], ms[16];

    snprintf(cmd, sizeof cmd, "stall-%s", site);
    snprintf(pid, sizeof pid, "%d", (int) getpid());
    snprintf(ms, sizeof ms, "%d", HELD_REFRESH_MS);
    return inject_run(cmd, pid, ms) == 0 && stall_watch_start_spin(w, site) == 0;
}

/* Let the holds of the watchers rw and xw go (either may be NULL), and join the
 * msync() thread ts if *syncing.
 */
static void held_release(struct stall_watch *rw,
                         struct stall_watch *xw,
                         pthread_t *ts,
                         bool *syncing)
{
    if (rw)
        stall_watch_release(rw);
    if (xw)
        stall_watch_release(xw);
    if (*syncing) {
        (void) pthread_join(*ts, NULL);
        *syncing = false;
    }
}

/* The end of a held case, once its holds are let go: close the write end of
 * pfd, so that a writer still in read() gets 0, join the writer tw if writing,
 * reap the watchers rw of the refresh hold and xw of the transfer hold (either
 * may be NULL), release the site of each, close the read end and stop f. Only
 * now, with nothing held, is a process spawned.
 */
static void held_fixture_end(struct msf *f,
                             int pfd[2],
                             pthread_t *tw,
                             bool writing,
                             struct stall_watch *rw,
                             struct stall_watch *xw)
{
    if (pfd[1] >= 0)
        (void) close(pfd[1]);
    if (writing)
        (void) pthread_join(*tw, NULL);
    if (rw)
        stall_watch_finish(rw);
    if (xw)
        stall_watch_finish(xw);
    if (rw)
        (void) inject_run("site-release", "page-refresh", NULL);
    if (xw)
        (void) inject_run("site-release", "xfer-store", NULL);
    if (pfd[0] >= 0)
        (void) close(pfd[0]);
    msf_stop(f);
}

/* Arm the refresh hold for this process, start a watcher of it, start an
 * msync(MS_INVALIDATE) of f on s, and wait until the first page refresh it
 * makes is held, with the write access of the page's tracked entries taken and
 * the TLBs that held them flushed (inject_page_refresh_window comes after
 * both). *t_held is when that was seen. False if it was not; *w is the watcher,
 * if one was started, which lets the hold go once it is released.
 */
static bool held_refresh_start(struct msf_syncer *s,
                               pthread_t *ts,
                               bool *syncing,
                               struct stall_watch *w,
                               struct timespec *t_held)
{
    bool held;

    if (!held_arm("page-refresh", w))
        return false;
    *syncing = pthread_create(ts, NULL, msf_invalidate, s) == 0;
    held = *syncing && stall_watch_go(w) == 0 && stall_watch_entered(w);
    (void) clock_gettime(CLOCK_MONOTONIC, t_held);
    return held;
}

/* The writers of ptp_store_in_held_refresh. */
enum held_writer {
    HELD_BY_STORE,    /* a store from another thread */
    HELD_BY_READ,     /* a read() of one byte, copied through the address */
    HELD_BY_TRANSFER, /* a longer read(), held after it translated the page */
};

/* A store of the byte the page already holds, made on another hart while an
 * msync(MS_INVALIDATE) holds the write access of the page's entries. No writer
 * waits for a refresh: the store breaks the hold (the kernel gives the entry
 * its write access back, counted in tlb.refresh_breaks) and is done while the
 * refresh is still held. The refresh then merges nothing in that page, which
 * keeps the store and its old bytes, and msync() leaves it modified: the call
 * succeeds, the other page reads the file's new bytes, and a write-back puts
 * the whole stored page in the file. HELD_BY_READ stores by the kernel's copy
 * of a short reply through the reader's address, which faults on the entry;
 * HELD_BY_TRANSFER by a reply long enough for the server's transfer to map the
 * page, held once it has translated the page and before its copy, which it must
 * reach while the refresh is held, and let go before the refresh, so that its
 * copy then meets the mark. Against a writer that waits for the refresh, the
 * writer is done only once the refresh is let go, and the page takes the file's
 * bytes around the store. Three harts: the refresh holds one in the kernel, the
 * transfer or its watcher another, and the writer or this thread a third.
 */
static void ptp_store_in_held_refresh(enum held_writer how, const char *name)
{
    struct msf f;
    struct msf_syncer s = {.f = &f, .rc = -1};
    struct held_store h = {.fd = -1, .got = -1};
    struct held_feed hf = {.go = -1, .fd = -1};
    struct stall_watch rw = {.pid = -1}, xw = {.pid = -1};
    char why[256] = "setup failed";
    int pfd[2] = {-1, -1}, gfd[2] = {-1, -1};
    pthread_t ts, tw, tf;
    struct timespec t_held = {0}, t_release = {0};
    bool syncing = false, writing = false, feeding = false, held = false;
    bool xheld = how != HELD_BY_TRANSFER, prompt = false;
    long breaks = -1, breaks_after = -1, held_ms = -1;
    long marked = -1, marked_after = -1;
    size_t len = how == HELD_BY_TRANSFER ? HELD_XFER_BYTES : 1;
    bool ok = false;
    int set_up = held_fixture_start(name, "controller", &f, pfd);

    if (set_up == 0)
        return;
    if (set_up < 0)
        goto out;
    h = (struct held_store) {.at = (volatile unsigned char *) f.map + 20,
                             .len = len,
                             .store = how == HELD_BY_STORE,
                             .fd = pfd[0],
                             .got = -1};
    writing = pthread_create(&tw, NULL, held_store_run, &h) == 0;
    if (how == HELD_BY_TRANSFER && pipe(gfd) == 0) {
        hf = (struct held_feed) {.go = gfd[0], .fd = pfd[1], .len = len};
        feeding = pthread_create(&tf, NULL, held_feed_run, &hf) == 0;
    }
    if (!writing || (how == HELD_BY_TRANSFER &&
                     (!feeding || !held_arm("xfer-store", &xw)))) {
        test_fail(name, "writer or stall-xfer-store not set up");
        goto out;
    }
    held = held_refresh_start(&s, &ts, &syncing, &rw, &t_held);
    if (held) {
        breaks = kstats_value("tlb.refresh_breaks");
        marked = kstats_value("tlb.refresh_xfer_marked");
        if (how == HELD_BY_TRANSFER ? write(gfd[1], "g", 1) != 1
                                    : !held_store_feed(pfd[1], len, 'A'))
            held = false;
    }
    if (held && how == HELD_BY_TRANSFER) {
        xheld = stall_watch_go(&xw) == 0 && stall_watch_entered(&xw);
        stall_watch_release(&xw); /* the copy goes on */
    }
    if (held && xheld)
        (void) held_spin_until(&h.done, &t_held, HELD_WRITER_MS);
    if (held) {
        breaks_after = kstats_value("tlb.refresh_breaks");
        marked_after = kstats_value("tlb.refresh_xfer_marked");
    }
    held_ms = ms_since(&t_held);
    (void) clock_gettime(CLOCK_MONOTONIC, &t_release);
    held_release(&rw, &xw, &ts, &syncing);

    /* Done before the refresh was let go, and let go before its own hold could
     * have ended: the writer did not wait for it.
     */
    prompt = atomic_load(&h.done) == 1 && ts_before(&h.t_done, &t_release) &&
             held_ms < HELD_REFRESH_MS / 2;
    snprintf(why, sizeof why,
             "held %d, transfer held %d, writer prompt %d done %d got %ld "
             "after %ld ms, breaks %ld to %ld, marked %ld to %ld, msync %d "
             "errno %d, bytes %#x %#x",
             held, xheld, prompt, atomic_load(&h.done), (long) h.got, held_ms,
             breaks, breaks_after, marked, marked_after, s.rc, s.err,
             f.map[20], f.map[21]);
    ok = held && xheld && prompt &&
         h.got == (ssize_t) (how == HELD_BY_STORE ? 1 : len) && breaks >= 0 &&
         breaks_after > breaks && s.rc == 0 && f.map[20] == 'A' &&
         f.map[21] == 'A' &&
         (how != HELD_BY_TRANSFER || (marked >= 0 && marked_after > marked));
    ok = ok && msf_page_reads(&f, 1, 'N') &&
         msf_sync_gives(&f, f.map, MSF_LEN, 0, 20, 'A', why, sizeof why) &&
         msf_file_is(&f, 21, 1, 'A') && msf_file_is(&f, PTP_PAGE, 1, 'N');
    check(ok, name, why);
out:
    held_release(&rw, &xw, &ts, &syncing);
    if (gfd[1] >= 0)
        (void) close(gfd[1]); /* a feeder still in read() gets 0 */
    if (feeding)
        (void) pthread_join(tf, NULL);
    if (gfd[0] >= 0)
        (void) close(gfd[0]);
    held_fixture_end(&f, pfd, &tw, writing, &rw,
                     how == HELD_BY_TRANSFER ? &xw : NULL);
}

/* A read() whose reply is shorter than its buffer, which starts in a page that
 * no refresh holds and reaches into one whose refresh is held. The server's
 * transfer translates the whole buffer ahead of its copy, but copies only the
 * reply, all of it in the first page: the second page, never written, must not
 * count as stored. The transfer notes the second page as marked when it
 * translates it (tlb.refresh_xfer_marked moves, which shows it did), and breaks
 * no mark (tlb.refresh_breaks stays), msync() takes the file's bytes into the
 * second page, and the first keeps the bytes read. A transfer that broke the
 * mark when it translated the page would have the refresh fail, and the second
 * page would keep its old bytes, with a dirty bit for bytes never written. The
 * first page holds a store before the call, so that its refresh, which would be
 * the one held, is not made.
 */
static void ptp_short_read_beside_refresh(void)
{
    const char *name = "msync invalidate takes a page a short read only maps";
    const size_t at = PTP_PAGE - HELD_XFER_BYTES; /* the buffer, in page 0 */
    struct msf f;
    struct msf_syncer s = {.f = &f, .rc = -1};
    struct held_store h = {.fd = -1, .got = -1};
    struct stall_watch rw = {.pid = -1};
    char why[256] = "setup failed";
    int pfd[2] = {-1, -1};
    pthread_t ts, tw;
    struct timespec t_held = {0};
    bool syncing = false, writing = false, held = false, done = false;
    long breaks = -1, breaks_after = -1, marked = -1, marked_after = -1;
    size_t got = HELD_XFER_BYTES - 20; /* past what is buffered, short of page 1 */
    bool ok = false;
    int set_up = held_fixture_start(name, "controller", &f, pfd);

    if (set_up == 0)
        return;
    if (set_up < 0)
        goto out;
    ((volatile char *) f.map)[0] = 'A'; /* page 0 is stored to: not refreshed */
    h = (struct held_store) {.at = (volatile unsigned char *) f.map + at,
                             .len = 2 * HELD_XFER_BYTES,
                             .fd = pfd[0],
                             .got = -1};
    writing = pthread_create(&tw, NULL, held_store_run, &h) == 0;
    held = writing && held_refresh_start(&s, &ts, &syncing, &rw, &t_held);
    if (held) {
        breaks = kstats_value("tlb.refresh_breaks");
        marked = kstats_value("tlb.refresh_xfer_marked");
        if (!held_store_feed(pfd[1], got, 'r'))
            held = false;
    }
    if (held) {
        done = held_spin_until(&h.done, &t_held, HELD_WRITER_MS);
        breaks_after = kstats_value("tlb.refresh_breaks");
        marked_after = kstats_value("tlb.refresh_xfer_marked");
    }
    held_release(&rw, NULL, &ts, &syncing);
    snprintf(why, sizeof why,
             "held %d, reader done %d got %ld, breaks %ld to %ld, marked %ld "
             "to %ld, msync %d errno %d, bytes %#x %#x %#x, page 1 %#x",
             held, done, (long) h.got, breaks, breaks_after, marked,
             marked_after, s.rc, s.err, f.map[at], f.map[at + got - 1],
             f.map[at + got], f.map[PTP_PAGE]);
    ok = held && done && h.got == (ssize_t) got && breaks >= 0 &&
         breaks_after == breaks && marked >= 0 && marked_after > marked &&
         s.rc == 0 && range_not_byte(f.map, at, at + got, 'r') == at + got &&
         f.map[at + got] == 'A';
    ok = ok && msf_page_reads(&f, 1, 'N') &&
         msf_sync_gives(&f, f.map, MSF_LEN, 0, at, 'r', why, sizeof why) &&
         msf_file_is(&f, PTP_PAGE, 1, 'N');
    check(ok, name, why);
out:
    held_release(&rw, NULL, &ts, &syncing);
    held_fixture_end(&f, pfd, &tw, writing, &rw, NULL);
}

/* A read() whose transfer into the page has translated it, and marked its step,
 * but not yet copied, held there while msync(MS_INVALIDATE) refreshes the page.
 * The reply is long enough for the server's transfer to map the page. The
 * refresh waits for that step, as its copy and dirty bit come after the look:
 * it gives up once the step outlasts its wait (KREFRESH_WAIT_US), which the
 * kernel counts (tlb.refresh_drain_timeouts), and the call fails with EAGAIN,
 * every page left as it was. The copy then lands on the old bytes with its
 * dirty bit, and a write-back puts the page in the file. Without the wait, the
 * refresh would merge first, the store being of the byte the page held, and
 * msync would return 0 with the file's bytes in the page.
 */
static void ptp_transfer_held_before_store(void)
{
    const char *name = "msync invalidate waits for a transfer before its copy";
    struct msf f;
    struct held_store h = {.fd = -1, .got = -1};
    struct stall_watch xw = {.pid = -1};
    char why[160] = "setup failed";
    int pfd[2] = {-1, -1};
    pthread_t tw;
    bool writing = false, held = false;
    long drains = -1, drains_after = -1;
    int rc = 0, err = 0;
    bool ok = false;
    int set_up = held_fixture_start(name, "watcher", &f, pfd);

    if (set_up == 0)
        return;
    if (set_up < 0)
        goto out;
    if (!held_store_feed(pfd[1], HELD_XFER_BYTES, 'A')) {
        test_fail(name, why);
        goto out;
    }
    h = (struct held_store) {.at = (volatile unsigned char *) f.map + 20,
                             .len = HELD_XFER_BYTES,
                             .fd = pfd[0],
                             .got = -1};
    if (!held_arm("xfer-store", &xw)) {
        test_fail(name, "stall-xfer-store could not be armed");
        goto out;
    }
    writing = pthread_create(&tw, NULL, held_store_run, &h) == 0;
    held = writing && stall_watch_go(&xw) == 0 && stall_watch_entered(&xw);
    if (held) {
        drains = kstats_value("tlb.refresh_drain_timeouts");
        errno = 0;
        rc = msync(f.map, MSF_LEN, MS_INVALIDATE);
        err = rc == 0 ? 0 : errno;
        drains_after = kstats_value("tlb.refresh_drain_timeouts");
    }
    stall_watch_release(&xw);
    if (writing) {
        (void) pthread_join(tw, NULL);
        writing = false;
    }
    stall_watch_finish(&xw);
    snprintf(why, sizeof why,
             "held %d, drains %ld to %ld, done %d got %ld, msync %d errno %d, "
             "bytes %#x %#x, page 1 %d",
             held, drains, drains_after, atomic_load(&h.done), (long) h.got,
             rc, err, f.map[20], f.map[21], msf_page_reads(&f, 1, 'A'));
    ok = held && drains >= 0 && drains_after > drains &&
         h.got == HELD_XFER_BYTES && rc == -1 && err == EAGAIN &&
         f.map[20] == 'A' && f.map[21] == 'A' && msf_page_reads(&f, 1, 'A');
    ok = ok && msf_sync_gives(&f, f.map, MSF_LEN, 0, 20, 'A', why, sizeof why) &&
         msf_file_is(&f, 21, 1, 'A');
    check(ok, name, why);
out:
    stall_watch_release(&xw);
    held_fixture_end(&f, pfd, &tw, writing, NULL, &xw);
}

/* A file that is cut short while a reload reads it: the mmap() that found the
 * change does not fail for that, and no mapping loses a page it can still read.
 */
static void ptp_reload_cut_short(void)
{
    const char *name = "a reload of a file that is cut short succeeds";
    struct msf f;
    struct msf_mapper m = {.map = MAP_FAILED};
    char why[128] = "setup failed";
    pthread_t t;
    bool held, inside = false, ok;

    if (!msf_start(&f) || !msf_file_change(&f, 'N')) {
        test_fail(name, why);
        goto out;
    }
    m.fd = f.fd;
    sticky_range_mtime(2000);
    if (!test_window_arm(PGRP_WINDOW_MSYNC_MERGE, MERGE_HOLD_MS) ||
        pthread_create(&t, NULL, msf_map_ro, &m) != 0) {
        test_fail(name, why);
        goto out;
    }
    held = msf_window_held(PGRP_WINDOW_MSYNC_MERGE);
    if (held) { /* the first page is read, the second is not */
        sticky_range_size(PTP_PAGE);
        inside = test_window_arm(PGRP_WINDOW_ACTIVE, PGRP_WINDOW_MSYNC_MERGE);
    }
    (void) pthread_join(t, NULL);
    snprintf(why, sizeof why, "held %d to %d, mmap errno %d", held, inside,
             m.err);
    ok = inside && m.map != MAP_FAILED && msf_page_reads(&f, 0, 'N');
    check(ok, name, why);
out:
    (void) test_window_arm(PGRP_WINDOW_NONE, 0);
    if (m.map != MAP_FAILED)
        (void) munmap(m.map, MSF_LEN);
    msf_stop(&f);
}



static void ptp_msync_failures(void)
{
    struct _pte_span_stats span = {.reset = 1};
    bool counted = thread_ctl(RTMUX_TCTL_PTE_SPAN, &span) != -1;

    ptp_msync_failure("map", ENOMEM, "msync keeps a page it could not map");
    ptp_msync_failure("write", EIO, "msync keeps a page whose write failed");
    ptp_msync_failure("short", ENOSPC,
                      "msync keeps a page whose write stopped short");
    ptp_msync_failure("collect", ENOMEM,
                      "msync fails when it cannot take a page's store");
    ptp_msync_truncated();
    ptp_msync_nosync_alias();
    ptp_msync_stat_fails(EIO, "msync writes nothing when the size query fails");
    ptp_msync_stat_fails(EINTR,
                         "msync writes nothing when the size query is "
                         "interrupted");
    ptp_msync_shrink_fails();
    ptp_past_page_zero_fails();
    ptp_reload_by_page();
    ptp_reload_stored_unread();
    ptp_reload_fails(false, "a reload whose read fails keeps the mappings");
    ptp_reload_fails(true, "a reload gives up on a server that is too slow");
    ptp_store_beside_reload('s',
                            "a reload keeps a store made as it changes the page");
    ptp_store_beside_reload('A', "a reload keeps a store of the byte it holds");
    ptp_store_in_held_refresh(HELD_BY_STORE,
                              "msync invalidate gives way to a store");
    ptp_store_in_held_refresh(HELD_BY_READ,
                              "msync invalidate gives way to a pipe read");
    ptp_store_in_held_refresh(HELD_BY_TRANSFER,
                              "msync invalidate gives way to a held transfer");
    ptp_short_read_beside_refresh();
    ptp_transfer_held_before_store();
    ptp_reload_cut_short();
    ptp_grown_pages_usable(GROWN_MSYNC,
                           "msync maps the pages a file has grown by");
    ptp_grown_pages_usable(GROWN_MMAP,
                           "mmap maps the pages a file has grown by");
    ptp_grown_pages_usable(GROWN_EXIT,
                           "an exit maps the pages a file has grown by");
    ptp_grown_page_unread();
    ptp_grown_pages_unread();
    ptp_grown_pages_usable(GROWN_EXEC,
                           "an exec maps the pages a file has grown by");
    ptp_grown_under_empty();
    ptp_grown_server_maps();
    ptp_grown_server_stuck();
    ptp_store_beside_merge(MERGE_GROWN,
                           "a growth keeps a store made as it fills the page");
    ptp_store_beside_merge(MERGE_GROWN_STORED,
                           "a growth keeps a later store in a stored page");
    ptp_store_beside_merge(MERGE_PAST_END,
                           "msync keeps a store made as it zeroes past the end");
    ptp_invalidate_stat_fails();
    ptp_invalidate_overclaimed();
    ptp_invalidate_held_write(false,
                              "msync invalidate waits for a held page write");
    ptp_invalidate_held_write(true,
                              "msync invalidate gives up on a held flush");
    ptp_invalidate_second_stat_fails();
    ptp_msync_growth_stat_fails();
    ptp_munmap_stat_fails();
    ptp_slow_server(SLOW_STAT, "msync gives up on a size query nobody answers");
    ptp_slow_server(SLOW_RESTAT, "msync gives up on a growth's second size query");
    ptp_slow_server(SLOW_LATE_RESTAT,
                    "msync gives a growth's second size query its own time");
    ptp_slow_server(SLOW_READ, "msync gives up on a growth read byte by byte");
    ptp_slow_server(SLOW_MMAP, "mmap gives up on a growth read byte by byte");
    ptp_slow_server(SLOW_UNMAP_STAT,
                    "munmap gives up on a size query nobody answers");
    ptp_slow_server(SLOW_UNMAP_READ,
                    "munmap gives up on a growth read byte by byte");
    ptp_slow_growth(GROWTH_MSYNC, "msync waits for a growth that goes on");
    ptp_slow_growth(GROWTH_MMAP, "mmap waits for a growth that goes on");
    ptp_slow_growth(GROWTH_MUNMAP, "munmap writes a store behind a slow growth");
    ptp_slow_growth(GROWTH_EXIT, "an exit writes a store behind a slow growth");
    ptp_discard_logged();
    ptp_msync_grown();
    ptp_msync_grown_written(false);
    ptp_msync_grown_written(true);
    ptp_msync_grown_page();
    ptp_msync_overclaimed();
    ptp_msync_redirty();
    ptp_msync_mprotect();
    ptp_munmap_redirty();
    ptp_mmap_keeps_stores();
    ptp_mmap_keeps_later_modified();
    ptp_munmap_write_failure();
    ptp_msync_regrown();
    ptp_emptied_file_freed();
    ptp_msync_grown_dirty();
    ptp_msync_grown_cap();
    ptp_store_during_growth(true, "a failed growth keeps stores made meanwhile");
    ptp_store_during_growth(false, "a growth keeps stores made while it reads");
    ptp_growth_collect_fails();
    ptp_growth_fails_over_store(
        false, "a failed growth keeps a store past the old size");
    ptp_growth_fails_over_store(
        true, "a munmap whose growth fails keeps a store");
    ptp_failed_collect_invents_nothing(false,
                                       "a failed munmap harvest writes no clean page");
    ptp_failed_collect_invents_nothing(true,
                                       "a failed invalidation invents no stores");
    ptp_msync_store_past_shrunk();
    ptp_reload_after_shrink();
    ptp_msync_grown_before_write();
    ptp_msync_page_past_size();
    ptp_msync_shrunk();
    ptp_msync_walks_on();
    ptp_msync_read_overclaimed();
    ptp_msync_growth_fails();
    ptp_msync_growth_fails_below();
    ptp_munmap_reader();
    ptp_munmap_takes_entries_first();
    ptp_msync_killed();
    ptp_msync_child("invalidate-store",
                    "msync invalidate keeps a store made meanwhile");
    ptp_msync_child("invalidate-fails",
                    "msync invalidate that fails keeps the mapping");
    ptp_msync_invalidate_alone();
    ptp_invalidate_prot_none();
    ptp_invalidate_refreshes();
    ptp_read_into_mapping();
    ptp_short_read_into_mapping();
    ptp_faulted_read_into_mapping();
    ptp_bad_entry_into_mapping();
    ptp_faulted_read_into_readonly();
    ptp_long_read_into_mapping();
    ptp_faulted_read_across_pages();
    ptp_read_into_readonly();
    ptp_read_into_private();
    ptp_msync_store_past_end();
    ptp_exit_stores("exit-store",
                    "a process that stores and exits has its stores written");
    ptp_exit_stores("exit-nostat",
                    "exit writes when the size cannot be asked");
    ptp_munmap_persistent_failure(false,
                                  "munmap whose collection always fails still unmaps");
    ptp_munmap_persistent_failure(true,
                                  "munmap with unreadable dirty bits keeps stores");
    ptp_robust_word_stored();
    ptp_long_read_over_dirty();
    ptp_access_after_invalidate();
    ptp_msync_size_overflow();
    ptp_msync_clean_asks_nothing();
    ptp_munmap_skips_readonly_file();
    ptp_munmap_failed_harvest();
    ptp_msync_invalidate_leftover();
    ptp_reload_beside_msync();
    ptp_msync_store_during_stat(2 * PTP_PAGE, PTP_PAGE + 5,
                                "msync keeps a store made past a size it asks");
    ptp_msync_store_during_stat(PTP_PAGE, 200,
                                "msync zeros no store made past a size it asks");
    ptp_invalidate_store_after_stat();
    ptp_store_past_growth_target();
    ptp_mmap_old_size(false, "an mmap's old size erases no store");
    ptp_mmap_old_size(true, "an mmap's old size erases no collected store");
    ptp_truncate_over_pending_store();
    ptp_truncate_then_regrow();
    ptp_truncated_store_forgotten(
        false, "a truncated store writes nothing over a later write");
    ptp_truncated_store_forgotten(
        true, "a shrink that cannot take a store is taken again");
    span.reset = 0;
    if (counted && thread_ctl(RTMUX_TCTL_PTE_SPAN, &span) != -1)
        ptp_dirty_span_report(&span);
}

/* A physical-address query of a page that must be initialized first (here a
 * short file page whose object page msync(MS_INVALIDATE) discarded, armed by
 * ptp_discard) reads the page while the address space is write locked, and must then report the frame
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
    if (*keep != MAP_FAILED && ptp_discard_range(*keep, PTP_PAGE))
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
    /* Both the query and the race discard the page they query. */
    if (!ptp_discard(true)) {
        test_fail("mem_offset reinitialized frame fixture", "discard refused");
        (void) munmap(keep, PTP_PAGE);
        (void) close(fd);
        sticky_range_stop();
        return 1;
    }
    why = vi_invalidated_query(fd, 'B');
    check(!why, "mem_offset reports the reinitialized frame", why ? why : "");
    if (!ptp_offset_race(fd)) {
        (void) ptp_discard(false);
        return 0;
    }
    (void) ptp_discard(false);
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
    ptp_msync_failures();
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
