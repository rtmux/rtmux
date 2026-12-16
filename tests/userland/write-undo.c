/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/* write_undo: a failed write leaves the published size alone.
 *
 * A write past the end of a /dev/shmem object copies its data from the client
 * first and publishes the growth only with the data, so no failure after the
 * growth needs undoing. A CONFIG_DEBUG_INJECT roottask can hold such a write
 * between its reserve and its copy (PGRP_WINDOW_WRITE_RESERVED). While it is
 * held the object must still have its old size; another process then maps the
 * object over the range the write would grow, and the write's source buffer is
 * unmapped so its copy fails. The size must still be the old one. Before, the
 * write grew the object first, and the mapping voided the undo of the growth,
 * so the failed write left the object grown. PGRP_DEBUG_WRITE_FAIL then fails a
 * growing write at its reserve and at its copy, and the size must not move; a
 * last write grows the object, and the earlier mapping must reach the new page.
 * Without the window the case is skipped.
 *
 * test_shared_offset: the offset of an open file description and the transfer
 * at it are one step. Two threads that write through one descriptor land on
 * consecutive ranges, 100 times over. The same windows hold a first operation
 * inside its transfer while a second one starts on the descriptor.
 *
 * test_failed_shared_map: a shared anonymous mapping that cannot be made frees
 * the object made for it once. Only a CONFIG_DEBUG_INJECT roottask tells: it
 * marks a freed object and stops when one is released again.
 */

#include <devctl.h>
#include <devctl/proc.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <spawn.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/procmsg.h>
#include <sys/rtmux-core.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include "outcome.h"
#include "test.h"

#define WU_PAGE 4096
#define WU_NAME "/rtmux-write-undo"
#define WU_HOLD_MS 1500

struct wu_writer {
    int fd;
    void *buf;
    int reading;
    ssize_t rc;
    int err;
};

/* Grows the one-page object to three pages, from a buffer that is unmapped
 * while the write is held.
 */
static void *wu_grow(void *raw)
{
    struct wu_writer *w = raw;

    if (w->reading)
        w->rc = pread(w->fd, w->buf, 2 * WU_PAGE, WU_PAGE);
    else
        w->rc = pwrite(w->fd, w->buf, 2 * WU_PAGE, WU_PAGE);
    w->err = errno;
    return NULL;
}

/* One operation on a shared descriptor: op is 'w' write, 'r' read or 's' lseek
 * to n. It starts at gate, if there is one.
 */
struct wu_op {
    int fd;
    char op;
    char *buf;
    size_t n;
    ssize_t rc;
    int err;
    pthread_barrier_t *gate;
    atomic_int done;
};

static void *wu_run(void *raw)
{
    struct wu_op *o = raw;

    if (o->gate)
        (void) pthread_barrier_wait(o->gate);
    if (o->op == 'w')
        o->rc = write(o->fd, o->buf, o->n);
    else if (o->op == 'r')
        o->rc = read(o->fd, o->buf, o->n);
    else
        o->rc = (ssize_t) lseek(o->fd, (off_t) o->n, SEEK_SET);
    o->err = errno;
    atomic_store(&o->done, 1);
    return NULL;
}

static int wu_held(unsigned where)
{
    return test_window_held(where, 200);
}

static long long wu_size(int fd)
{
    struct stat st;

    st.st_size = -1;
    (void) fstat(fd, &st);
    return (long long) st.st_size;
}

/* Fail the next growing write at stage (PGRP_WRITE_FAIL_*): the write must
 * fail with want, take the arm, and leave the object at one page.
 */
static void wu_inject(int fd, const char *src, int stage, int want, const char *what)
{
    char name[96], detail[128];
    int arm = test_jobctl_debug(PGRP_DEBUG_WRITE_FAIL, stage);
    ssize_t rc = -2;
    int err = 0;

    if (arm == EOK) {
        rc = pwrite(fd, src, 2 * WU_PAGE, WU_PAGE);
        err = errno;
    }
    snprintf(name, sizeof name, "write_undo a write failed at its %s fails", what);
    snprintf(detail, sizeof detail, "arm %d, write returned %zd errno %d, want errno %d",
             arm, rc, err, want);
    check(arm == EOK && rc == -1 && err == want, name, detail);
    snprintf(name, sizeof name, "write_undo the %s failure took the arm", what);
    check(test_jobctl_debug(PGRP_DEBUG_WRITE_FAIL, -stage) == EOK, name,
          "the write did not reach the armed failure");
    (void) test_jobctl_debug(PGRP_DEBUG_WRITE_FAIL, 0);
    snprintf(name, sizeof name, "write_undo a failed %s leaves the size", what);
    snprintf(detail, sizeof detail, "size %lld, want %d", wu_size(fd), WU_PAGE);
    check(wu_size(fd) == WU_PAGE, name, detail);
}

int test_write_undo_touch(void)
{
    int fd = shm_open(WU_NAME, O_RDWR, 0);
    volatile char *view =
        mmap(NULL, 2 * WU_PAGE, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (view == MAP_FAILED)
        return 1;
    atomic_int *stage = (atomic_int *) (view + sizeof(int));
    atomic_store(stage, 1);
    if (!test_wait_flag(stage, 2, 10000))
        return 2;
    atomic_store(stage, 3);
    (void) view[WU_PAGE];
    return 3;
}

/* Inspect EOF after backing and VA reservation, immediately before the
 * destination PTE setup fails. The earlier source-copy window is closed.
 */
static void wu_destination(int fd, char *src, char *view)
{
    struct wu_writer w = {.fd = fd, .buf = src};
    pthread_t th;
    char byte;
    int held = 0;
    off_t end = -1;
    long long size = -1;
    ssize_t count = -1;
    int observer = shm_open(WU_NAME, O_RDONLY, 0);

    char *argv[] = {"syscall_testing", "--write-undo-touch", NULL};
    pid_t child = -1;
    int waited = 0;
    int status = 0;
    atomic_int *stage = NULL;

    if (view != MAP_FAILED) {
        stage = (atomic_int *) (view + sizeof(int));
        atomic_store(stage, 0);
        if (posix_spawn(&child, "/bin/syscall_testing", NULL, NULL, argv,
                        NULL) == 0)
            waited = test_wait_flag(stage, 1, 10000);
    }
    if (observer >= 0 &&
        test_jobctl_debug(PGRP_DEBUG_WRITE_FAIL, PGRP_WRITE_FAIL_DEST) == EOK &&
        test_window_arm(PGRP_WINDOW_WRITE_DEST, WU_HOLD_MS) &&
        pthread_create(&th, NULL, wu_grow, &w) == 0) {
        held = wu_held(PGRP_WINDOW_WRITE_DEST);
        size = wu_size(observer);
        end = lseek(observer, 0, SEEK_END);
        count = pread(observer, &byte, 1, WU_PAGE);
        held =
            held && test_window_arm(PGRP_WINDOW_ACTIVE, PGRP_WINDOW_WRITE_DEST);
        (void) pthread_join(th, NULL);
    }
    check(held && size == WU_PAGE && end == WU_PAGE && count == 0,
          "write_undo readers see committed EOF during destination setup",
          "fstat, SEEK_END and pread must finish at the old EOF inside the "
          "window");
    check(w.rc == -1 && w.err == ENOMEM &&
              test_jobctl_debug(PGRP_DEBUG_WRITE_FAIL, -PGRP_WRITE_FAIL_DEST) ==
                  EOK,
          "write_undo destination setup fails at the armed mapping",
          "expected injected ENOMEM");
    check(wu_size(fd) == WU_PAGE, "write_undo failed destination leaves size",
          "reserved pages became visible");
    (void) test_window_arm(PGRP_WINDOW_NONE, 0);
    (void) test_jobctl_debug(PGRP_DEBUG_WRITE_FAIL, 0);
    if (stage)
        atomic_store(stage, 2);
    if (child > 0)
        waited = waitpid(child, &status, 0) == child && waited;
    check(waited && atomic_load(stage) == 3 && WIFSIGNALED(status) &&
              WTERMSIG(status) == SIGBUS,
          "write_undo failed destination keeps earlier mapping past EOF",
          "expected SIGBUS on the child's second page");
    if (observer >= 0)
        (void) close(observer);
}

/* A concurrent attempt to configure an empty object must be evaluated after
 * the failed write releases its reserved backing.
 */
static void wu_configure(char *src)
{
    const char *name = "/rtmux-write-undo-ctl";
    devctl_mem_object obj = {.size = WU_PAGE, .flags = 1 /* SHMCTL_ANON */};
    pthread_t th;
    int info = -1;
    int rc = -1;
    int held = 0;
    (void) shm_unlink(name);
    struct wu_writer w = {.fd = shm_open(name, O_CREAT | O_EXCL | O_RDWR, 0600),
                          .buf = src};

    if (w.fd >= 0 &&
        test_jobctl_debug(PGRP_DEBUG_WRITE_FAIL, PGRP_WRITE_FAIL_DEST) == EOK &&
        test_window_arm(PGRP_WINDOW_WRITE_DEST, WU_HOLD_MS) &&
        pthread_create(&th, NULL, wu_grow, &w) == 0) {
        held = wu_held(PGRP_WINDOW_WRITE_DEST);
        rc = devctl(w.fd, DEVCTL_MEM_OBJECT_SET, &obj, sizeof obj, &info);
        (void) pthread_join(th, NULL);
    }
    check(held && w.rc == -1 && w.err == ENOMEM &&
              test_jobctl_debug(PGRP_DEBUG_WRITE_FAIL, -PGRP_WRITE_FAIL_DEST) ==
                  EOK &&
              rc == EOK && info == 0 && wu_size(w.fd) == WU_PAGE,
          "write_undo object configuration waits for reserved backing",
          "empty object could not be configured after aborted reservation");
    (void) test_window_arm(PGRP_WINDOW_NONE, 0);
    (void) test_jobctl_debug(PGRP_DEBUG_WRITE_FAIL, 0);
    if (w.fd >= 0)
        (void) close(w.fd);
    (void) shm_unlink(name);
}

/* The first append has staged its request while a second writer commits. */
static void wu_append(int fd)
{
    int app = shm_open(WU_NAME, O_WRONLY | O_APPEND, 0);
    struct wu_op w = {.fd = app, .op = 'w', .buf = "B", .n = 1};
    pthread_t th;
    char bytes[2];
    off_t end = lseek(fd, 0, SEEK_END);
    int held = 0;
    ssize_t wrote = -1;

    if (app >= 0 && test_window_arm(PGRP_WINDOW_WRITE_RESERVED, WU_HOLD_MS) &&
        pthread_create(&th, NULL, wu_run, &w) == 0) {
        held = wu_held(PGRP_WINDOW_WRITE_RESERVED);
        wrote = write(app, "A", 1);
        (void) pthread_join(th, NULL);
    }
    check(held && wrote == 1 && w.rc == 1 && wu_size(fd) == end + 2 &&
              pread(fd, bytes, 2, end) == 2 && memcmp(bytes, "AB", 2) == 0 &&
              lseek(app, 0, SEEK_CUR) == end + 2,
          "write_undo append uses EOF at commit",
          "expected consecutive A and B bytes");
    (void) test_window_arm(PGRP_WINDOW_NONE, 0);
    if (app >= 0)
        (void) close(app);
}

/* Truncate between the initial size sample and temporary mapping setup.
 * A read must clamp to EOF and a write must take the growing-write path.
 */
static void wu_truncate(int fd, char *buf, int reading)
{
    struct wu_writer w = {.fd = fd, .buf = buf, .reading = reading};
    pthread_t th;
    int truncated = 0;
    flock_t space = {.l_whence = SEEK_SET, .l_start = WU_PAGE + 1};

    if (test_window_arm(PGRP_WINDOW_IO_SIZED, WU_HOLD_MS) &&
        pthread_create(&th, NULL, wu_grow, &w) == 0) {
        truncated =
            wu_held(PGRP_WINDOW_IO_SIZED) && fcntl(fd, F_FREESP, &space) != -1;
        (void) pthread_join(th, NULL);
    }
    if (reading)
        check(truncated && w.rc == 1 && buf[0] == 'R',
              "write_undo read reclamps after truncate",
              "expected one remaining byte");
    else
        check(truncated && w.rc == 2 * WU_PAGE && wu_size(fd) == 3 * WU_PAGE,
              "write_undo write regrows after truncate",
              "expected a complete growing write");
    (void) test_window_arm(PGRP_WINDOW_NONE, 0);
}

/* Hold first at window and start second behind it. unmap, if not NULL, is the
 * page first copies from, dropped so that its copy fails. 1 if first was held
 * and second, though started, had not finished while first still was.
 */
static int wu_pair(unsigned window,
                   struct wu_op *first,
                   struct wu_op *second,
                   void *unmap)
{
    pthread_t a, b;
    int waited = 0;
    bool started;

    started = test_window_arm(window, WU_HOLD_MS) &&
              pthread_create(&a, NULL, wu_run, first) == 0;
    if (started && wu_held(window) &&
        pthread_create(&b, NULL, wu_run, second) == 0) {
        sleep_ms(100);
        waited = !atomic_load(&second->done) &&
                 test_window_arm(PGRP_WINDOW_ACTIVE, window);
        if (unmap)
            (void) munmap(unmap, WU_PAGE);
        unmap = NULL;
        (void) pthread_join(b, NULL);
    }
    if (started)
        (void) pthread_join(a, NULL);
    (void) test_window_arm(PGRP_WINDOW_NONE, 0);
    if (unmap) /* the pair did not run: the page goes all the same */
        (void) munmap(unmap, WU_PAGE);
    return waited;
}

/* The windowed cases of test_shared_offset, on the three-page object of fd. */
static void wu_offset_windows(int fd)
{
    static char x[WU_PAGE], y[WU_PAGE], got[2 * WU_PAGE];
    const off_t size = 3 * WU_PAGE;
    char detail[160];
    int waited;

    memset(x, 'X', sizeof x);
    memset(y, 'Y', sizeof y);

    (void) lseek(fd, 0, SEEK_SET);
    waited = wu_pair(PGRP_WINDOW_IO_SIZED,
                     &(struct wu_op) {.fd = fd, .op = 'w', .buf = x, .n = WU_PAGE},
                     &(struct wu_op) {.fd = fd, .op = 'w', .buf = y, .n = WU_PAGE},
                     NULL);
    (void) pread(fd, got, sizeof got, 0);
    snprintf(detail, sizeof detail, "waited %d, offset %lld, pages '%c' '%c'", waited,
             (long long) lseek(fd, 0, SEEK_CUR), got[0], got[WU_PAGE]);
    check(waited && lseek(fd, 0, SEEK_CUR) == 2 * WU_PAGE &&
              memcmp(got, x, WU_PAGE) == 0 &&
              memcmp(got + WU_PAGE, y, WU_PAGE) == 0,
          "shared_offset a write waits for the one before it", detail);

    struct wu_op r1 = {.fd = fd, .op = 'r', .buf = got, .n = WU_PAGE};
    struct wu_op r2 = {.fd = fd, .op = 'r', .buf = got + WU_PAGE, .n = WU_PAGE};

    (void) lseek(fd, size - WU_PAGE - 100, SEEK_SET);
    waited = wu_pair(PGRP_WINDOW_IO_SIZED, &r1, &r2, NULL);
    snprintf(detail, sizeof detail, "waited %d, read %zd and %zd, offset %lld", waited, r1.rc, r2.rc,
             (long long) lseek(fd, 0, SEEK_CUR));
    check(waited && r1.rc == WU_PAGE && r2.rc == 100 && lseek(fd, 0, SEEK_CUR) == size,
          "shared_offset a short read takes what the first left", detail);

    struct wu_op seek = {.fd = fd, .op = 's', .n = 7};

    (void) lseek(fd, 0, SEEK_SET);
    r1.rc = 0;
    atomic_store(&r1.done, 0);
    waited = wu_pair(PGRP_WINDOW_IO_SIZED, &r1, &seek, NULL);
    snprintf(detail, sizeof detail, "waited %d, read %zd, offset %lld", waited, r1.rc,
             (long long) lseek(fd, 0, SEEK_CUR));
    check(waited && r1.rc == WU_PAGE && lseek(fd, 0, SEEK_CUR) == 7,
          "shared_offset an lseek is not lost under a read", detail);

    /* An append through the same description commits after the held read. */
    int app = shm_open(WU_NAME, O_RDWR | O_APPEND, 0);
    struct wu_op ra = {.fd = app, .op = 'r', .buf = got, .n = WU_PAGE};
    struct wu_op wa = {.fd = app, .op = 'w', .buf = y, .n = 1};

    waited = app >= 0 && wu_pair(PGRP_WINDOW_IO_SIZED, &ra, &wa, NULL);
    snprintf(detail, sizeof detail, "waited %d, read %zd, wrote %zd, offset %lld", waited, ra.rc,
             wa.rc, (long long) lseek(app, 0, SEEK_CUR));
    check(waited && ra.rc == WU_PAGE && wa.rc == 1 && lseek(app, 0, SEEK_CUR) == size + 1,
          "shared_offset an append's offset is not lost under a read", detail);
    if (app >= 0)
        (void) close(app);

    /* A write that fails leaves the offset to the one that waited for it. */
    char *gone = mmap(NULL, WU_PAGE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, NOFD, 0);
    struct wu_op w1 = {.fd = fd, .op = 'w', .buf = gone, .n = WU_PAGE};
    struct wu_op w2 = {.fd = fd, .op = 'w', .buf = x, .n = WU_PAGE};

    if (gone != MAP_FAILED) {
        memset(gone, 'G', WU_PAGE);
        (void) lseek(fd, size, SEEK_SET);
        waited = wu_pair(PGRP_WINDOW_WRITE_RESERVED, &w1, &w2, gone);
    } else {
        waited = 0;
    }
    (void) pread(fd, got, WU_PAGE, size);
    snprintf(detail, sizeof detail, "waited %d, writes %zd errno %d and %zd, offset %lld, page '%c'",
             waited, w1.rc, w1.err, w2.rc, (long long) lseek(fd, 0, SEEK_CUR), got[0]);
    check(waited && w1.rc == -1 && w1.err == EFAULT && w2.rc == WU_PAGE &&
              lseek(fd, 0, SEEK_CUR) == size + WU_PAGE && memcmp(got, x, WU_PAGE) == 0,
          "shared_offset a failed write leaves no gap", detail);
}

void test_failed_shared_map(void)
{
    const int rw = PROT_READ | PROT_WRITE, flags = MAP_SHARED | MAP_ANON;
    void *outside = (void *) 0x3000000000UL; /* past the user address space */
    char detail[128];
    int err = 0, good = 0;

    for (int i = 0; i < 64; i++) {
        char *a, *b;

        errno = 0;
        if (mmap(outside, WU_PAGE, rw, flags | MAP_FIXED, NOFD, 0) != MAP_FAILED)
            break;
        err = errno;
        a = mmap(NULL, WU_PAGE, rw, flags, NOFD, 0);
        b = mmap(NULL, WU_PAGE, rw, flags, NOFD, 0);
        if (a != MAP_FAILED && b != MAP_FAILED) {
            *(volatile char *) a = 'a';
            *(volatile char *) b = 'b';
            good += err == EINVAL && *(volatile char *) a == 'a';
        }
        if (a != MAP_FAILED)
            (void) munmap(a, WU_PAGE);
        if (b != MAP_FAILED)
            (void) munmap(b, WU_PAGE);
    }
    snprintf(detail, sizeof detail, "%d of 64 rounds, errno %d", good, err);
    check(good == 64, "failed_shared_map frees its object once", detail);
}

void test_shared_offset(void)
{
    static char x[WU_PAGE], y[WU_PAGE], got[2 * WU_PAGE];
    const char *name = "/rtmux-shared-offset";
    flock_t empty = {.l_whence = SEEK_SET};
    pthread_barrier_t gate;
    char detail[128];
    int good = 0;
    int fd;

    memset(x, 'X', sizeof x);
    memset(y, 'Y', sizeof y);
    (void) shm_unlink(name);
    fd = shm_open(name, O_RDWR | O_CREAT | O_EXCL, 0600);

    (void) pthread_barrier_init(&gate, NULL, 2);

    /* Even rounds write over a two-page object, odd ones grow an empty one. */
    for (int i = 0; i < 100 && fd >= 0; i++) {
        struct wu_op a = {.fd = fd, .op = 'w', .buf = x, .n = WU_PAGE, .gate = &gate};
        struct wu_op b = {.fd = fd, .op = 'w', .buf = y, .n = WU_PAGE, .gate = &gate};
        pthread_t th;

        memset(got, 0, sizeof got);
        if (fcntl(fd, F_FREESP, &empty) == -1 ||
            (i % 2 == 0 && pwrite(fd, got, sizeof got, 0) != (ssize_t) sizeof got) ||
            lseek(fd, 0, SEEK_SET) != 0 || pthread_create(&th, NULL, wu_run, &a) != 0)
            break;
        (void) wu_run(&b);
        (void) pthread_join(th, NULL);
        if (pread(fd, got, sizeof got, 0) != (ssize_t) sizeof got)
            continue;
        const int x_first = got[0] == 'X';
        good += a.rc == WU_PAGE && b.rc == WU_PAGE && lseek(fd, 0, SEEK_CUR) == 2 * WU_PAGE &&
                memcmp(got, x_first ? x : y, WU_PAGE) == 0 &&
                memcmp(got + WU_PAGE, x_first ? y : x, WU_PAGE) == 0;
    }
    snprintf(detail, sizeof detail, "%d of 100 rounds wrote two ranges", good);
    check(good == 100, "shared_offset two writers get consecutive ranges", detail);
    (void) pthread_barrier_destroy(&gate);
    if (fd >= 0)
        (void) close(fd);
    (void) shm_unlink(name);
}

int test_write_undo(void)
{
    struct wu_writer w = {.fd = -1, .buf = MAP_FAILED};
    char mark[WU_PAGE], src[2 * WU_PAGE];
    char detail[128];
    char *view = MAP_FAILED;
    long long held_size = -1;
    pthread_t th;
    int held = 0;
    int fd;

    (void) shm_unlink(WU_NAME);
    fd = shm_open(WU_NAME, O_RDWR | O_CREAT | O_EXCL, 0600);
    if (fd == -1) {
        snprintf(detail, sizeof detail, "shm_open errno %d", errno);
        test_fail("write_undo fixture", detail);
        return 1;
    }
    memset(mark, 'A', sizeof mark);
    w.fd = fd;
    w.buf = mmap(NULL, 2 * WU_PAGE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, NOFD, 0);
    if (pwrite(fd, mark, WU_PAGE, 0) != WU_PAGE || w.buf == MAP_FAILED) {
        test_fail("write_undo fixture", "one-page object");
        goto out;
    }
    memset(w.buf, 'G', 2 * WU_PAGE);
    if (!test_window_arm(PGRP_WINDOW_WRITE_RESERVED, WU_HOLD_MS)) {
        (void) munmap(w.buf, 2 * WU_PAGE);
        (void) close(fd);
        (void) shm_unlink(WU_NAME);
        return TC_EXIT_SKIP;
    }
    if (pthread_create(&th, NULL, wu_grow, &w) != 0) {
        test_fail("write_undo fixture", "pthread_create");
        goto out;
    }
    held = wu_held(PGRP_WINDOW_WRITE_RESERVED);

    /* Inside the held write: no size yet, and a mapping over its range. */
    held_size = wu_size(fd);
    view = mmap(NULL, 3 * WU_PAGE, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    (void) munmap(w.buf, 2 * WU_PAGE); /* the held write's copy now fails */
    w.buf = MAP_FAILED;
    (void) pthread_join(th, NULL);

    check(held, "write_undo the growing write was held", "the window never opened");
    snprintf(detail, sizeof detail, "size %lld while held, want %d", held_size, WU_PAGE);
    check(held_size == WU_PAGE, "write_undo a held write publishes no size", detail);
    check(view != MAP_FAILED, "write_undo the object maps past its end", "mmap failed");
    snprintf(detail, sizeof detail, "held write returned %zd errno %d", w.rc, w.err);
    check(w.rc == -1 && w.err == EFAULT, "write_undo the held write fails",
          detail);
    snprintf(detail, sizeof detail, "size %lld after the failed write, want %d", wu_size(fd),
             WU_PAGE);
    check(wu_size(fd) == WU_PAGE, "write_undo a failed copy leaves the size", detail);

    memset(src, 'R', sizeof src);
    wu_inject(fd, src, PGRP_WRITE_FAIL_RESERVE, ENOMEM, "reserve");
    wu_inject(fd, src, PGRP_WRITE_FAIL_COPY, EFAULT, "copy");

    wu_destination(fd, src, view);
    wu_configure(src);

    /* The growth, once it succeeds, reaches the mapping made before it. */
    ssize_t grew = pwrite(fd, src, 2 * WU_PAGE, WU_PAGE);
    snprintf(detail, sizeof detail, "write returned %zd, size %lld, want %d", grew, wu_size(fd),
             3 * WU_PAGE);
    check(grew == 2 * WU_PAGE && wu_size(fd) == 3 * WU_PAGE, "write_undo a growing write succeeds",
          detail);
    check(view != MAP_FAILED && grew == 2 * WU_PAGE && view[0] == 'A' && view[2 * WU_PAGE] == 'R',
          "write_undo the earlier mapping reaches the growth",
          "the mapping made before the growth does not see its bytes");
    wu_append(fd);
    wu_truncate(fd, src, 0);
    wu_truncate(fd, src, 1);
    if (wu_size(fd) == WU_PAGE + 1 &&
        pwrite(fd, src, 2 * WU_PAGE, WU_PAGE) == 2 * WU_PAGE)
        wu_offset_windows(fd);
    else
        test_fail("shared_offset fixture", "three-page object");
    if (view != MAP_FAILED)
        (void) munmap(view, 3 * WU_PAGE);
    (void) close(fd);
    (void) shm_unlink(WU_NAME);
    return 0;

out:
    (void) test_window_arm(PGRP_WINDOW_NONE, 0);
    if (w.buf != MAP_FAILED)
        (void) munmap(w.buf, 2 * WU_PAGE);
    (void) close(fd);
    (void) shm_unlink(WU_NAME);
    return 1;
}
