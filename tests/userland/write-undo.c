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
 * test_file_offset: the same for the read-only servers of roottask, /, /sys and
 * /cap. A read at the offset is held after it read the offset
 * (PGRP_WINDOW_FILE_POS) while a second read, a seek or a directory read starts
 * on the descriptor: the second must wait, and the two must get consecutive
 * ranges. A pread must not move the offset. An lseek and a read sent as one
 * combined message reply with the read alone, from the offset the seek set.
 * A seek past the limits fails without moving the offset, on those servers
 * and on /dev/mem and a shared memory object.
 *
 * test_failed_shared_map: a shared anonymous mapping that cannot be made frees
 * the object made for it once. Only a CONFIG_DEBUG_INJECT roottask tells: it
 * marks a freed object and stops when one is released again.
 */

#include <devctl.h>
#include <dirent.h>
#include <devctl/proc.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <spawn.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>
#include <sys/iomsg.h>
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

static pthread_mutex_t wu_gate = PTHREAD_MUTEX_INITIALIZER;

/* Wait at the gate, so that a thread's stack is still its own when the next
 * thread is made: one that ended first would hand it to that thread.
 */
static void *wu_gated(void *raw)
{
    pthread_mutex_lock(&wu_gate);
    pthread_mutex_unlock(&wu_gate);
    return raw;
}

/* Leave the process two default stacks kept for its next threads: two threads
 * live at once, then joined. Returns whether both were made.
 */
static bool wu_keep_stacks(void)
{
    pthread_t th[2];
    int made = 0;

    pthread_mutex_lock(&wu_gate);
    while (made < 2 && pthread_create(&th[made], NULL, wu_gated, NULL) == 0)
        made++;
    pthread_mutex_unlock(&wu_gate);
    for (int i = made; i > 0; i--)
        (void) pthread_join(th[i - 1], NULL);
    return made == 2;
}

/* The child that touches the object past its end. It also keeps two thread
 * stacks for reuse while it waits, idle: a destination mapping that failed for
 * want of memory would get them back and try again, but the failure armed for
 * that mapping is not one, and must stay.
 */
int test_write_undo_touch(void)
{
    int fd = shm_open(WU_NAME, O_RDWR, 0);
    volatile char *view =
        mmap(NULL, 2 * WU_PAGE, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (view == MAP_FAILED)
        return 1;
    atomic_int *stage = (atomic_int *) (view + sizeof(int));
    if (!wu_keep_stacks())
        return 4;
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
 * and second had sent its request and still waited for it while first still
 * was held.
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
        waited = test_thread_sent(b, second->fd) && !atomic_load(&second->done) &&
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

/* Whether the len bytes at a and at b say the same: for a directory the names
 * of its records, as a server need not clear the padding after a name.
 */
static int fo_same(const char *a, const char *b, size_t len, int dir)
{
    size_t at = 0;

    if (!dir)
        return memcmp(a, b, len) == 0;
    while (at < len) {
        const struct dirent *x = (const void *) (a + at), *y = (const void *) (b + at);

        if (len - at < sizeof *x || x->d_reclen != y->d_reclen || x->d_reclen == 0 ||
            x->d_reclen > len - at || strcmp(x->d_name, y->d_name) != 0)
            return 0;
        at += x->d_reclen;
    }
    return 1;
}

/* Two reads of n bytes through fd, into got0 and got1, the first held after it
 * read the offset while the second starts; their counts into rc. 1 if the
 * second waited for the first.
 */
static int fo_read_pair(int fd, size_t n, char *got0, char *got1, ssize_t rc[2])
{
    struct wu_op r1 = {.fd = fd, .op = 'r', .buf = got0, .n = n};
    struct wu_op r2 = {.fd = fd, .op = 'r', .buf = got1, .n = n};
    int waited = fd >= 0 && wu_pair(PGRP_WINDOW_FILE_POS, &r1, &r2, NULL);

    rc[0] = r1.rc;
    rc[1] = r2.rc;
    return waited;
}

/* Two reads of n bytes through one descriptor of path, the first held after
 * it read the offset: they must get what two reads in a row get, which want
 * holds (2 * n bytes, and the counts in want_rc).
 */
static void fo_reads(const char *path,
                     size_t n,
                     const char *want,
                     const ssize_t want_rc[2],
                     int dir,
                     const char *what)
{
    static char got[2][256];
    char detail[160];
    int fd = open(path, O_RDONLY);
    ssize_t rc[2];
    int waited;

    memset(got, 0, sizeof got);
    waited = fo_read_pair(fd, n, got[0], got[1], rc);
    snprintf(detail, sizeof detail, "%s: waited %d, read %zd and %zd, want %zd and %zd", path,
             waited, rc[0], rc[1], want_rc[0], want_rc[1]);
    check(waited && rc[0] == want_rc[0] && rc[1] == want_rc[1] &&
              fo_same(got[0], want, (size_t) want_rc[0], dir) &&
              fo_same(got[1], want + n, (size_t) want_rc[1], dir),
          what, detail);
    if (fd >= 0)
        (void) close(fd);
}

/* What two reads of n bytes in a row get from a descriptor of path of its own:
 * into want (2 * n bytes) and want_rc. 0 if they failed.
 */
static int fo_expect(const char *path, size_t n, char *want, ssize_t want_rc[2])
{
    int fd = open(path, O_RDONLY);

    memset(want, 0, 2 * n);
    if (fd < 0)
        return 0;
    want_rc[0] = read(fd, want, n);
    want_rc[1] = read(fd, want + n, n);
    (void) close(fd);
    return want_rc[0] > 0 && want_rc[1] >= 0;
}

/* A read held at the offset, and an lseek to to under it: the seek must win. */
static void fo_seek(const char *path, off_t to, const char *what)
{
    static char got[64];
    char detail[160];
    int fd = open(path, O_RDONLY);
    struct wu_op r1 = {.fd = fd, .op = 'r', .buf = got, .n = sizeof got};
    struct wu_op seek = {.fd = fd, .op = 's', .n = (size_t) to};
    int waited = fd >= 0 && wu_pair(PGRP_WINDOW_FILE_POS, &r1, &seek, NULL);
    off_t at = fd >= 0 ? lseek(fd, 0, SEEK_CUR) : -1;

    snprintf(detail, sizeof detail, "%s: waited %d, read %zd, seek %zd, offset %lld", path,
             waited, r1.rc, seek.rc, (long long) at);
    check(waited && r1.rc == (ssize_t) sizeof got && seek.rc == to && at == to, what, detail);
    if (fd >= 0)
        (void) close(fd);
}

/* A pread on path leaves the offset where an lseek put it, and reads what a
 * read from there would. A server without pread fails the case.
 */
static void fo_pread(const char *path, const char *what)
{
    char a[16], b[16], detail[160];
    int fd = open(path, O_RDONLY);
    ssize_t got = -1, want = -2;
    off_t at = -1;
    int err = 0;

    if (fd >= 0 && lseek(fd, 5, SEEK_SET) == 5) {
        errno = 0;
        got = pread(fd, a, sizeof a, 20);
        err = errno;
        at = lseek(fd, 0, SEEK_CUR);
        if (lseek(fd, 20, SEEK_SET) == 20)
            want = read(fd, b, sizeof b);
    }
    snprintf(detail, sizeof detail, "%s: pread %zd errno %d, read %zd, offset %lld after", path,
             got, err, want, (long long) at);
    check(got == (ssize_t) sizeof a && want == got && memcmp(a, b, sizeof a) == 0 && at == 5,
          what, detail);
    if (fd >= 0)
        (void) close(fd);
}

/* A pread of the directory at path fails with EISDIR before each of two reads
 * of n bytes on a fresh descriptor, which get what two reads in a row get (want
 * and want_rc, as in fo_reads): it neither reads from the cursor nor moves it,
 * also before the first entry.
 */
static void fo_dir_pread(const char *path,
                         size_t n,
                         const char *want,
                         const ssize_t want_rc[2])
{
    static char got[2][256], junk[256];
    char what[96], detail[192];
    int fd = open(path, O_RDONLY);
    ssize_t p[2] = {0, 0}, r[2] = {-1, -1};
    int err[2] = {0, 0};

    memset(got, 0, sizeof got);
    for (int i = 0; fd >= 0 && i < 2; i++) {
        errno = 0;
        p[i] = pread(fd, junk, n, 0);
        err[i] = errno;
        r[i] = read(fd, got[i], n);
    }
    if (fd >= 0)
        (void) close(fd);
    snprintf(what, sizeof what, "file_offset a pread of %s fails and keeps the cursor", path);
    snprintf(detail, sizeof detail,
             "%s: pread %zd errno %d, read %zd, pread %zd errno %d, read %zd, want %zd and %zd",
             path, p[0], err[0], r[0], p[1], err[1], r[1], want_rc[0], want_rc[1]);
    check(p[0] == -1 && err[0] == EISDIR && p[1] == -1 && err[1] == EISDIR &&
              r[0] == want_rc[0] && r[1] == want_rc[1] &&
              fo_same(got[0], want, (size_t) want_rc[0], 1) &&
              fo_same(got[1], want + n, (size_t) want_rc[1], 1),
          what, detail);
}

/* A seek past the largest offset fails with EOVERFLOW, from the current offset
 * or from the end, one to a negative offset or with an unknown whence fails
 * with EINVAL, and none of them moves the offset.
 */
static void fo_seek_limits(const char *path)
{
    char what[96], detail[192];
    int fd = open(path, O_RDONLY);
    off_t at = -1, over = 0, end = 0, neg = 0, bad = 0, after = -1;
    int over_err = 0, end_err = 0, neg_err = 0, bad_err = 0;

    if (fd >= 0) {
        at = lseek(fd, INT64_MAX, SEEK_SET);
        errno = 0;
        over = lseek(fd, 1, SEEK_CUR);
        over_err = errno;
        errno = 0;
        end = lseek(fd, INT64_MAX, SEEK_END); /* none of the files is empty */
        end_err = errno;
        errno = 0;
        neg = lseek(fd, -1, SEEK_SET);
        neg_err = errno;
        errno = 0;
        bad = lseek(fd, 0, 42);
        bad_err = errno;
        after = lseek(fd, 0, SEEK_CUR);
        (void) close(fd);
    }
    snprintf(what, sizeof what, "file_offset a seek of %s past the limits fails", path);
    snprintf(detail, sizeof detail,
             "at %lld, over %lld errno %d, end %lld errno %d, neg %lld errno %d, "
             "whence 42 %lld errno %d, after %lld",
             (long long) at, (long long) over, over_err, (long long) end, end_err,
             (long long) neg, neg_err, (long long) bad, bad_err, (long long) after);
    check(at == INT64_MAX && over == -1 && over_err == EOVERFLOW && end == -1 &&
              end_err == EOVERFLOW && neg == -1 && neg_err == EINVAL && bad == -1 &&
              bad_err == EINVAL && after == INT64_MAX,
          what, detail);
}

/* An lseek combined with a read in one message replies with the read alone,
 * which reads from where the seek put the offset and moves it on.
 */
static void fo_combined(const char *path)
{
    struct {
        struct _io_lseek seek;
        struct _io_read read;
    } packet = {0};
    char got[4], want[4], what[96], detail[160];
    int fd = open(path, O_RDONLY);
    int rc = -1, err = 0;
    ssize_t p = -1;
    off_t at = -1;

    packet.seek.type = _IO_LSEEK;
    packet.seek.combine_len = (uint16_t) offsetof(__typeof__(packet), read) | _IO_COMBINE_FLAG;
    packet.seek.whence = SEEK_SET;
    packet.seek.offset = 3;
    packet.read.type = _IO_READ;
    packet.read.combine_len = sizeof packet.read;
    packet.read.nbytes = sizeof got;
    packet.read.xtype = _IO_XTYPE_NONE;
    memset(got, 0, sizeof got);
    if (fd >= 0) {
        errno = 0;
        rc = msg_send(fd, &packet, sizeof packet, got, sizeof got);
        err = errno;
        at = lseek(fd, 0, SEEK_CUR);
        p = pread(fd, want, sizeof want, 3);
        (void) close(fd);
    }
    snprintf(what, sizeof what, "file_offset an lseek and a read of %s in one message", path);
    snprintf(detail, sizeof detail, "%s: reply %d errno %d, offset %lld after, pread %zd", path,
             rc, err, (long long) at, p);
    check(rc == (int) sizeof got && p == (ssize_t) sizeof want && memcmp(got, want, sizeof got) == 0 &&
              at == 3 + (off_t) sizeof got,
          what, detail);
}

int test_file_offset(void)
{
    static const struct {
        const char *path;
        size_t n;
        int dir;
        const char *what;
    } reads[] = {
        {"/bin/cat", 64, 0, "file_offset two reads of an archive file get two ranges"},
        {"/bin", 256, 1, "file_offset two directory reads of the archive go on"},
        {"/sys/version", 8, 0, "file_offset two reads of /sys/version get two ranges"},
        {"/sys", 128, 1, "file_offset two directory reads of /sys go on"},
        {"/cap", 64, 1, "file_offset two directory reads of /cap go on"},
    };
    static char want[2][256];
    ssize_t want_rc[2];
    char detail[160];
    int fd;

    if (!test_window_arm(PGRP_WINDOW_NONE, 0))
        return TC_EXIT_SKIP;
    for (size_t i = 0; i < sizeof reads / sizeof reads[0]; i++) {
        if (!fo_expect(reads[i].path, reads[i].n, want[0], want_rc)) {
            snprintf(detail, sizeof detail, "%s: errno %d", reads[i].path, errno);
            test_fail(reads[i].what, detail);
            continue;
        }
        fo_reads(reads[i].path, reads[i].n, want[0], want_rc, reads[i].dir, reads[i].what);
        if (reads[i].dir)
            fo_dir_pread(reads[i].path, reads[i].n, want[0], want_rc);
    }

    /* A stream (/sys/log) and a snapshot made at open (/cap/self) differ from
     * one open to the next: the same descriptor's pread gives what to expect.
     * The stream's two reads share one buffer of the open file description.
     */
    static const char *const snap[] = {"/sys/log", "/sys/kstats", "/cap/self"};

    for (size_t i = 0; i < sizeof snap / sizeof snap[0]; i++) {
        static char got[2][64];
        const size_t n = sizeof got[0];
        const ssize_t full = (ssize_t) n;
        char what[96];
        ssize_t r[2];
        int waited;

        fd = open(snap[i], O_RDONLY);
        memset(got, 0, sizeof got);
        waited = fo_read_pair(fd, n, got[0], got[1], r);
        snprintf(what, sizeof what, "file_offset two reads of %s get two ranges", snap[i]);
        errno = 0;
        ssize_t p0 = fd >= 0 ? pread(fd, want[0], n, 0) : -1;
        ssize_t p1 = fd >= 0 ? pread(fd, want[1], n, (off_t) n) : -1;
        int perr = errno;

        snprintf(detail, sizeof detail, "waited %d, read %zd and %zd, pread %zd and %zd errno %d",
                 waited, r[0], r[1], p0, p1, perr);
        /* A stream whose ring wrapped past the window since the open has no
         * bytes left to compare with: the reads may be right, but it cannot
         * tell.
         */
        if (i == 0 && (p0 == -1 || p1 == -1) && perr == EOVERFLOW)
            test_skip(what, "the log ring wrapped past the window during the case");
        else
            check(waited && r[0] == full && r[1] == full && p0 == full && p1 == full &&
                      memcmp(got[0], want[0], n) == 0 && memcmp(got[1], want[1], n) == 0,
                  what, detail);
        if (fd >= 0)
            (void) close(fd);
    }

    fo_seek("/bin/cat", 7, "file_offset an lseek of an archive file is not lost under a read");
    fo_seek("/sys/kstats", 0, "file_offset an lseek of /sys/kstats is not lost under a read");
    fo_seek("/cap/self", 7, "file_offset an lseek of /cap/self is not lost under a read");
    fo_pread("/bin/cat", "file_offset a pread of an archive file leaves the offset");
    fo_pread("/sys/kstats", "file_offset a pread of /sys/kstats leaves the offset");
    fo_pread("/cap/self", "file_offset a pread of /cap/self leaves the offset");
    (void) test_window_arm(PGRP_WINDOW_NONE, 0);
    {
        static const char *const paths[] = {"/bin/cat", "/sys/version", "/cap/self"};

        for (size_t i = 0; i < sizeof paths / sizeof paths[0]; i++) {
            fo_seek_limits(paths[i]);
            fo_combined(paths[i]);
        }
    }
    /* /dev/mem and a shared memory object seek in roottask's memory server. */
    fo_seek_limits("/dev/mem");
    {
        static const char name[] = "/fo-seek-limits";
        int fd;

        (void) shm_unlink(name);
        fd = shm_open(name, O_RDWR | O_CREAT | O_EXCL, 0600);
        if (fd == -1 || write(fd, "x", 1) != 1) {
            test_fail(
                "file_offset a seek of /dev/shmem/fo-seek-limits past "
                "the limits fails",
                fd == -1 ? strerror(errno) : "write of one byte failed");
        } else {
            fo_seek_limits("/dev/shmem/fo-seek-limits");
        }
        if (fd != -1)
            (void) close(fd);
        (void) shm_unlink(name);
    }
    return 0;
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
