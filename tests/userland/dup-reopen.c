/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * dup_reopen: suite --dup-reopen, an inherited fd closed and reopened while its
 * spawn's loader is held between the fd's lookup and its dup, a debug-inject
 * stage.
 */
#include <errno.h>
#include <fcntl.h>
#include <sys/poll.h>
#include <pthread.h>
#include <signal.h>
#include <spawn.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/procmsg.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include "test.h"

extern char **environ;

/* An inherited fd closed and reopened while its spawn's loader is between the
 * fd's lookup and its dup. The loader checks the parent's fd twice: the dup key
 * names the fd as it is when the key is asked for (PGRP_WINDOW_LOADER_KEY, held
 * before that), and the _IO_DUP names the fd's cap, so the server refuses a
 * binding set for another cap (PGRP_WINDOW_LOADER_DUP, held before the send).
 * In both windows the replacement must never reach the child: a scanned
 * (inherited) fd is left out and the child sees EBADF; an fd the spawn request
 * lists fails the spawn with EBADF. The loader's check of the key's cap catches
 * the key window and the server's cap check the dup window: without either,
 * that window's two cases fail. The swap goes in once roottask reports the
 * window open and counts only if it is still open after, so the race is forced,
 * not hoped for. Both files come from the boot cpio, the one server every boot
 * has. The suite runs this as its own process (`suite --dup-reopen`), so only
 * its own threads see fds 0-39 made close-on-exec while a scanned spawn runs,
 * which keeps fd 40 the first fd the loader inherits and holds at. The later-fd
 * cases replace fd 41 at fd 40's dup window and require the new file to arrive.
 *
 * A loader window names the arming process, not one spawn. "The window is open"
 * identifies the spawn under test only because the cases run one at a time, each
 * arms once, and this process has one spawn in flight while armed. A case that
 * spawns concurrently or re-arms during a hold needs a per-arm identity first.
 */
#define DUP_REOPEN_FD 40
#define DUP_REOPEN_LATER_FD (DUP_REOPEN_FD + 1)
#define DUP_REOPEN_HOLD_MS 2000
/* How long the spawn may take to reach the window, polled every millisecond. */
#define DUP_REOPEN_WAIT_MS 5000

struct dup_reopen {
    bool listed;
    bool later;
    pid_t pid;
    int err;
    atomic_int done;
};

static void *dup_reopen_spawner(void *raw)
{
    struct dup_reopen *r = raw;
    char fdarg[12];
    char *argv[] = {"syscall_testing", "--dup-reopen-child", fdarg, NULL};

    snprintf(fdarg, sizeof fdarg, "%s%d", r->later ? "+" : "",
             r->listed ? (r->later ? 1 : 0)
                       : (r->later ? DUP_REOPEN_LATER_FD : DUP_REOPEN_FD));
    if (r->listed) {
        int map[] = {DUP_REOPEN_FD, DUP_REOPEN_LATER_FD};

        errno = 0;
        r->pid =
            rtmux_spawn("/bin/syscall_testing", r->later ? 2 : 1, map, NULL,
                        argv, environ);
        r->err = r->pid == -1 ? errno : EOK;
    } else {
        r->err = posix_spawn(&r->pid, "/bin/syscall_testing", NULL, NULL, argv,
                             environ);
        if (r->err != EOK)
            r->pid = -1;
    }
    atomic_store(&r->done, 1);
    return NULL;
}

/* Put path's file at target, closing what was there. 0, or an errno. */
static int dup_reopen_place(const char *path, int target)
{
    int fd = open(path, O_RDONLY), err = 0;

    if (fd == -1)
        return errno;
    if (fd != target) {
        if (dup2(fd, target) != target)
            err = errno;
        (void) close(fd);
    }
    return err;
}

/* Mark every open fd below DUP_REOPEN_FD close-on-exec, remembering in was[]
 * which were not. False if a flag could not be set, so another fd could reach
 * the window first.
 */
static bool dup_reopen_cloexec_set(unsigned char *was)
{
    bool ok = true;

    for (int fd = 0; fd < DUP_REOPEN_FD; fd++) {
        int flags = fcntl(fd, F_GETFD);

        was[fd] = flags != -1 && !(flags & FD_CLOEXEC);
        if (was[fd] && fcntl(fd, F_SETFD, FD_CLOEXEC) == -1) {
            was[fd] = 0;
            ok = false;
        }
    }
    return ok;
}

/* Clear close-on-exec again on the fds dup_reopen_cloexec_set marked. */
static void dup_reopen_cloexec_restore(const unsigned char *was)
{
    for (int fd = 0; fd < DUP_REOPEN_FD; fd++) {
        if (was[fd])
            (void) fcntl(fd, F_SETFD, 0);
    }
}

/* Wait for the spawn in r to be held in window, then put /bin/inject at fd.
 * True only if the window is still open after the swap.
 */
static bool dup_reopen_swap(struct dup_reopen *r, unsigned window, int fd)
{
    for (int i = 0; i < DUP_REOPEN_WAIT_MS && !atomic_load(&r->done); i++) {
        if (test_window_arm(PGRP_WINDOW_ACTIVE, window))
            return dup_reopen_place("/bin/inject", fd) == 0 &&
                   test_window_arm(PGRP_WINDOW_ACTIVE, window);
        sleep_ms(1);
    }
    return false;
}

/* Spawned before the arm; wait for the parent to trigger an unrelated spawn. */
int dup_reopen_interferer(void)
{
    int map[] = {0}, status;
    char byte;
    char *argv[] = {"true", NULL};
    pid_t spawned;

    if (read(1, &byte, 1) != 1)
        return 1;
    spawned = rtmux_spawn("/bin/true", 1, map, NULL, argv, environ);
    byte = spawned > 0 && test_waitpid(spawned, &status) == spawned &&
                   WIFEXITED(status) && WEXITSTATUS(status) == 0
               ? '1' : '0';
    return write(2, &byte, 1) == 1 && byte == '1' ? 0 : 1;
}

/* One window, one kind of fd: 1 passed, 0 failed (reported), -1 skipped. */
static int dup_reopen_case(unsigned window, bool listed)
{
    struct dup_reopen r = {.listed = listed};
    unsigned char was[DUP_REOPEN_FD] = {0};
    char what[96], why[128];
    bool held = false;
    pthread_t t;
    int err, status = 0, ok = 0;

    snprintf(what, sizeof what, "dup reopen: %s fd, %s window",
             listed ? "listed" : "scanned",
             window == PGRP_WINDOW_LOADER_KEY ? "key" : "dup");
    if ((err = dup_reopen_place("/bin/true", DUP_REOPEN_FD)) != 0) {
        snprintf(why, sizeof why, "fixture: /bin/true at fd %d: %s",
                 DUP_REOPEN_FD, strerror(err));
        test_fail(what, why);
        return 0;
    }
    if (!listed && !dup_reopen_cloexec_set(was)) {
        test_fail(what, "fixture: cannot mark fds 0-39 close-on-exec");
        goto out;
    }

    /* Arm last, right before the spawn: the window is for this process's next
     * loader to take, whichever of its spawns that is.
     */
    if (!test_window_arm(window, DUP_REOPEN_HOLD_MS)) {
        if (!listed)
            dup_reopen_cloexec_restore(was);
        (void) close(DUP_REOPEN_FD);
        return -1;
    }
    if (pthread_create(&t, NULL, dup_reopen_spawner, &r) != 0) {
        test_fail(what, "fixture: pthread_create failed");
        goto out;
    }
    /* Swap the fd's file while the loader is held in the window. */
    held = dup_reopen_swap(&r, window, DUP_REOPEN_FD);
    (void) pthread_join(t, NULL);
    if (r.pid > 0 && test_waitpid(r.pid, &status) != r.pid)
        status = -1;
    if (!held) {
        test_fail(what, "the swap did not land inside the held window");
        goto out;
    }
    if (listed)
        ok = r.pid == -1 && r.err == EBADF;
    else
        ok = r.pid > 0 && WIFEXITED(status) && WEXITSTATUS(status) == 0;
    snprintf(why, sizeof why,
             "spawn pid %d err %d, child status 0x%x (want %s)", (int) r.pid,
             r.err, (unsigned) status,
             listed ? "spawn EBADF" : "child sees EBADF, exit 0");
    check(ok, what, why);
out:
    /* An arm the loader never took would hold the next spawn: drop it. */
    (void) test_window_arm(PGRP_WINDOW_NONE, 0);
    if (!listed)
        dup_reopen_cloexec_restore(was);
    (void) close(DUP_REOPEN_FD);
    return ok;
}

/* The first descriptor's dup precedes the second descriptor's lookup. A
 * parent can replace the second fd in that interval, and the loader must see
 * the replacement as it would if it had been opened before the lookup.
 */
static int dup_reopen_later_case(bool listed)
{
    struct dup_reopen r = {.listed = listed, .later = true};
    unsigned char was[DUP_REOPEN_FD] = {0};
    char what[96], why[128];
    bool held = false;
    pthread_t t;
    int err, status = 0, ok = 0;
    struct stat old_file, new_file;
    int start[2] = {-1, -1}, done[2] = {-1, -1};
    pid_t interferer = -1;

    snprintf(what, sizeof what, "dup reopen: later %s fd before lookup",
             listed ? "listed" : "scanned");
    if (stat("/bin/true", &old_file) != 0 ||
        stat("/bin/inject", &new_file) != 0 ||
        (old_file.st_dev == new_file.st_dev && old_file.st_ino == new_file.st_ino)) {
        test_fail(what, "fixture: files lack distinct identities");
        goto out;
    }
    err = dup_reopen_place("/bin/true", DUP_REOPEN_FD);
    if (!err)
        err = dup_reopen_place("/bin/true", DUP_REOPEN_LATER_FD);
    if (err) {
        snprintf(why, sizeof why, "fixture: %s", strerror(err));
        test_fail(what, why);
        goto out;
    }
    if (!listed && !dup_reopen_cloexec_set(was)) {
        test_fail(what, "fixture: cannot mark fds 0-39 close-on-exec");
        goto out;
    }
    if (pipe(start) != 0 || pipe(done) != 0) {
        test_fail(what, "fixture: pipe failed");
        goto out;
    }
    {
        int map[] = {DUP_REOPEN_FD, start[0], done[1]};
        char *argv[] = {"syscall_testing", "--dup-reopen-interferer", NULL};

        interferer = rtmux_spawn("/bin/syscall_testing", 3, map, NULL, argv,
                                 environ);
    }
    (void) close(start[0]);
    start[0] = -1;
    (void) close(done[1]);
    done[1] = -1;
    if (interferer == -1) {
        test_fail(what, "fixture: unrelated parent spawn failed");
        goto out;
    }
    if (!test_window_arm(PGRP_WINDOW_LOADER_DUP, DUP_REOPEN_HOLD_MS)) {
        ok = -1;
        goto out;
    }
    {
        char byte = 'x';
        struct pollfd reply = {.fd = done[0], .events = POLLIN};
        void (*old_sigpipe)(int) = signal(SIGPIPE, SIG_IGN);
        ssize_t sent;

        if (old_sigpipe == SIG_ERR) {
            test_fail(what, "fixture: cannot ignore SIGPIPE");
            goto out;
        }
        sent = write(start[1], &byte, 1);
        (void) signal(SIGPIPE, old_sigpipe);
        if (sent != 1 || poll(&reply, 1, DUP_REOPEN_WAIT_MS) != 1 ||
            read(done[0], &byte, 1) != 1 || byte != '1' ||
            !test_waitpid_ms(interferer, &status, DUP_REOPEN_WAIT_MS)) {
            test_fail(what, "fixture: unrelated parent spawn failed");
            goto out;
        }
        interferer = -1;
        if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
            test_fail(what, "fixture: unrelated parent spawn failed");
            goto out;
        }
    }
    (void) close(start[1]);
    start[1] = -1;
    (void) close(done[0]);
    done[0] = -1;
    if (pthread_create(&t, NULL, dup_reopen_spawner, &r) != 0) {
        test_fail(what, "fixture: pthread_create failed");
        goto out;
    }
    held = dup_reopen_swap(&r, PGRP_WINDOW_LOADER_DUP, DUP_REOPEN_LATER_FD);
    (void) pthread_join(t, NULL);
    if (r.pid > 0 && test_waitpid(r.pid, &status) != r.pid)
        status = -1;
    ok = held && r.pid > 0 && WIFEXITED(status) && WEXITSTATUS(status) == 0;
    snprintf(why, sizeof why, "held=%d spawn pid %d err %d child status 0x%x",
             held, (int) r.pid, r.err, (unsigned) status);
    check(ok, what, why);
out:
    (void) test_window_arm(PGRP_WINDOW_NONE, 0);
    if (start[0] != -1)
        (void) close(start[0]);
    if (start[1] != -1)
        (void) close(start[1]);
    if (done[0] != -1)
        (void) close(done[0]);
    if (done[1] != -1)
        (void) close(done[1]);
    if (interferer > 0) {
        (void) kill(interferer, SIGKILL);
        (void) test_waitpid(interferer, &status);
    }
    if (!listed)
        dup_reopen_cloexec_restore(was);
    (void) close(DUP_REOPEN_FD);
    (void) close(DUP_REOPEN_LATER_FD);
    return ok;
}

/* Child of the scanned case: exit 0 if fd argv[2] is not open (EBADF), 1 if it
 * is, so the parent sees whether any file reached it.
 */
int dup_reopen_child(const char *fdarg)
{
    int fd = atoi(fdarg);

    if (fdarg[0] == '+') {
        struct stat got, want, first, first_want;

        return fstat(fd, &got) == 0 && stat("/bin/inject", &want) == 0 &&
                       fstat(fd - 1, &first) == 0 &&
                       stat("/bin/true", &first_want) == 0 &&
                       got.st_dev == want.st_dev && got.st_ino == want.st_ino &&
                       first.st_dev == first_want.st_dev &&
                       first.st_ino == first_want.st_ino
                   ? 0
                   : 1;
    }

    return fcntl(fd, F_GETFD) == -1 && errno == EBADF ? 0 : 1;
}

/* --dup-reopen: every window with both kinds of fd. TC_EXIT_SKIP without the
 * debug windows (no CONFIG_DEBUG_INJECT).
 */
int dup_reopen(void)
{
    static const unsigned windows[] = {PGRP_WINDOW_LOADER_KEY,
                                       PGRP_WINDOW_LOADER_DUP};

    printf("[dup_reopen]\n");
    for (size_t w = 0; w < sizeof windows / sizeof windows[0]; w++) {
        for (int listed = 0; listed < 2; listed++) {
            if (dup_reopen_case(windows[w], listed) < 0)
                return TC_EXIT_SKIP;
        }
    }
    for (int listed = 0; listed < 2; listed++) {
        if (dup_reopen_later_case(listed) < 0)
            return TC_EXIT_SKIP;
    }
    return 0;
}
