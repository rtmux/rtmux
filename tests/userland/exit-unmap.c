/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/* exit_unmap_failure: a process exit whose whole-range unmap leaves mappings
 * behind must still let go of the objects they map.
 *
 * A child maps a shared memory object and touches every page of it. A debug
 * call (_PROC_JOBCTL_DEBUG, CONFIG_DEBUG_INJECT images) makes the child's exit
 * skip its whole-range unmap, as one that failed would. The exit then shuts
 * the address space down; a reference it left on the object would name that
 * address space after it was freed, and would keep the object, and its pages,
 * after the parent has closed and unlinked it. The parent compares
 * pa.free_bytes before the object was made with the figure once it is gone.
 */

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <spawn.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/procmsg.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "test.h"

#define EU_NAME "/exit-unmap-failure"
#define EU_BYTES (16L << 20)
/* What else may come and go in pa.free_bytes meanwhile. */
#define EU_SLACK (4L << 20)
#define EU_SETTLE_MS 3000

/* --exit-unmap-child: map fd 3 shared, touch each page, say so on fd 4 and
 * wait to be killed.
 */
int exit_unmap_child(void)
{
    char *m = mmap(NULL, EU_BYTES, PROT_READ | PROT_WRITE, MAP_SHARED, 3, 0);

    if (m == MAP_FAILED)
        return 3;
    for (long off = 0; off < EU_BYTES; off += 4096)
        m[off] = 1;
    if (write(4, "R", 1) != 1)
        return 4;
    for (;;)
        (void) sleep(1000);
}

/* Size the object fd to len bytes (there is no ftruncate). */
static int eu_size(int fd, off_t len)
{
    flock_t space;

    memset(&space, 0, sizeof space);
    space.l_whence = SEEK_SET;
    space.l_len = len;
    return fcntl(fd, F_ALLOCSP, &space);
}

/* Send PGRP_DEBUG_EXIT_UNMAP with arg2 to roottask: EOK or an errno. */
static int eu_debug(int arg2)
{
    return test_jobctl_debug(PGRP_DEBUG_EXIT_UNMAP, arg2);
}

int test_exit_unmap_failure(void)
{
    const char *name = "exit_unmap_failure";
    char *argv[] = {"syscall_testing", "--exit-unmap-child", NULL};
    posix_spawn_file_actions_t fa;
    int fd, from_child[2] = {-1, -1}, status = 0;
    long before, after = -1;
    int armed = 0, taken = 0, rc;
    char ready = 0, detail[160];
    pid_t pid = -1, reaped;

    /* Asking whether this process's exit took an arm changes nothing: EBUSY
     * from an image that has the call, ENOSYS from one without it.
     */
    rc = eu_debug(-(int) getpid());
    if (rc == ENOSYS)
        return TC_EXIT_SKIP;
    if (rc != EBUSY) {
        (void) snprintf(detail, sizeof detail, "debug query errno %d", rc);
        test_fail(name, detail);
        return 0;
    }
    (void) shm_unlink(EU_NAME);
    before = kstats_value("pa.free_bytes");
    fd = shm_open(EU_NAME, O_RDWR | O_CREAT | O_EXCL, 0600);
    if (fd < 0 || before < 0 || eu_size(fd, EU_BYTES) != 0 ||
        pipe(from_child) != 0 || posix_spawn_file_actions_init(&fa) != 0) {
        test_fail(name, "shm, kstats or pipe setup failed");
        goto out;
    }
    if (posix_spawn_file_actions_adddup2(&fa, fd, 3) != 0 ||
        posix_spawn_file_actions_adddup2(&fa, from_child[1], 4) != 0 ||
        posix_spawn(&pid, "/bin/syscall_testing", &fa, NULL, argv, NULL) != 0) {
        (void) posix_spawn_file_actions_destroy(&fa);
        pid = -1;
        test_fail(name, "spawn failed");
        goto out;
    }
    (void) posix_spawn_file_actions_destroy(&fa);
    (void) close(from_child[1]);
    from_child[1] = -1;
    if (read(from_child[0], &ready, 1) != 1 ||
        !(armed = eu_debug((int) pid) == EOK)) {
        test_fail(name, "the child did not map the object, or arming failed");
        goto out;
    }
    if (kill(pid, SIGKILL) != 0) {
        test_fail(name, "kill failed");
        goto out;
    }
    while ((rc = (int) waitpid(pid, &status, 0)) == -1 && errno == EINTR)
        ;
    if (rc != pid || !WIFSIGNALED(status)) {
        test_fail(name, "the child was not reaped as killed");
        pid = -1;
        goto out;
    }
    reaped = pid;
    pid = -1;
    (void) close(fd);
    fd = -1;
    (void) shm_unlink(EU_NAME);

    /* The object goes with its last reference; give the exit's cleanup, which
     * runs after the reap, time to finish, and to take the arm: one left means
     * the exit unmapped as usual and nothing was tested.
     */
    for (int ms = 0; ms < EU_SETTLE_MS; ms += 50) {
        taken = eu_debug(-(int) reaped) == EOK;
        after = kstats_value("pa.free_bytes");
        if (taken && after >= 0 && before - after <= EU_SLACK)
            break;
        sleep_ms(50);
    }
    if (!taken) {
        test_fail(name, "the child's exit did not skip its unmap");
        goto out;
    }
    (void) snprintf(detail, sizeof detail,
                    "pa.free_bytes %ld before, %ld after (%ld KiB short, "
                    "object %ld KiB)",
                    before, after, (before - after) / 1024, EU_BYTES / 1024);
    printf("  INFO  %s: %s\n", name, detail);
    check(after >= 0 && before - after <= EU_SLACK, name, detail);
out:
    if (armed && !taken)
        (void) eu_debug(0); /* not taken: do not leave it for another exit */
    if (pid > 0) {
        /* One that has exited already cannot be killed, only collected. */
        int opts = kill(pid, SIGKILL) == 0 ? 0 : WNOHANG;

        while (waitpid(pid, &status, opts) == -1 && errno == EINTR)
            ;
    }
    if (from_child[0] >= 0)
        (void) close(from_child[0]);
    if (from_child[1] >= 0)
        (void) close(from_child[1]);
    if (fd >= 0)
        (void) close(fd);
    (void) shm_unlink(EU_NAME);
    return 0;
}
