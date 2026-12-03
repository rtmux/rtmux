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
    int append;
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
    else if (w->append)
        w->rc = write(w->fd, w->buf, 1);
    else
        w->rc = pwrite(w->fd, w->buf, 2 * WU_PAGE, WU_PAGE);
    w->err = errno;
    return NULL;
}

static int wu_held(unsigned where)
{
    for (int i = 0; i < 200; i++) {
        if (test_window_arm(PGRP_WINDOW_ACTIVE, where))
            return 1;
        sleep_ms(5);
    }
    return 0;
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
    struct wu_writer w = {.fd = app, .buf = "B", .append = 1};
    pthread_t th;
    char bytes[2];
    off_t end = lseek(fd, 0, SEEK_END);
    int held = 0;
    ssize_t wrote = -1;

    if (app >= 0 && test_window_arm(PGRP_WINDOW_WRITE_RESERVED, WU_HOLD_MS) &&
        pthread_create(&th, NULL, wu_grow, &w) == 0) {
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
