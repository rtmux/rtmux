/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * query_reap_race: a process query that roottask serves for a caller holding no
 * process lock must survive the reap of that process.
 *
 * Roottask answers fstat of /proc/<pid>/fd from a process query: the kernel
 * half first, then the process's session from its roottask slot. The reap tears
 * that slot down, clearing the session. A debug call (_PROC_JOBCTL_DEBUG,
 * PGRP_DEBUG_QUERY_STALL, CONFIG_DEBUG_INJECT images) stalls the next query of
 * one pid between its read of the session and its reads through it, until the
 * slot's session changes or two seconds pass, and the parent reaps the child
 * inside that window. A query that read the slot unlocked then follows a
 * session pointer the teardown has cleared, and roottask faults. The child
 * shares the parent's session: a session leader's exit keeps its slot past the
 * window, so the reap would not land inside it.
 *
 * Roottask's own exit cleanup queries the child too, holding the process lock,
 * which the reap waits for: a stall there would race nothing. So only the
 * thread answering this process's fstat can take the arm, claimed on its way
 * into the query. The cleanup must also be over before the arm: one that meets
 * the stall while it holds the process lock keeps the reap out of the window.
 * The child is a zombie only once that lock is free, so the test waits for
 * that. It reaps once roottask reports that query stalled, and passes only if
 * roottask saw the reap reach the slot inside the stall: its teardown clearing
 * the session under the stalled query, or, with the session read under its
 * lock, an operation of the reap waiting for that lock.
 */

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <spawn.h>
#include <stdio.h>
#include <sys/procmsg.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include "test.h"

#define QR_TAKE_MS 2000
#define QR_ZOMBIE_MS 5000

struct query_reap {
    int fd;
    int rc;
};

static void *query_reap_stat(void *arg)
{
    struct query_reap *q = arg;
    struct stat st;

    q->rc = fstat(q->fd, &st) == 0 ? 0 : errno;
    return NULL;
}

int query_reap_race(void)
{
    const char *name = "a process query survives the reap of its process";
    char *argv[] = {"sleep", "30", NULL};
    struct query_reap q = {.fd = -1, .rc = -1};
    pthread_t thread;
    siginfo_t si;
    char path[32], detail[160];
    int rc = EBUSY, status = 0, started = 0, held, reached = 0, alive;
    pid_t pid = -1, child, reaped = -1;

    /* Asking whether a query of this process took an arm changes nothing: EBUSY
     * from an image that has the call, ENOSYS from one without it.
     */
    rc = test_jobctl_debug(PGRP_DEBUG_QUERY_STALL, -(int) getpid());
    if (rc == ENOSYS)
        return TC_EXIT_SKIP;
    if (rc != EBUSY) {
        (void) snprintf(detail, sizeof detail, "debug query errno %d", rc);
        test_fail(name, detail);
        return 0;
    }
    if (posix_spawn(&pid, "/bin/sleep", NULL, NULL, argv, NULL) != 0) {
        test_fail(name, "spawn failed");
        return 0;
    }
    (void) snprintf(path, sizeof path, "/proc/%d/fd", (int) pid);
    q.fd = open(path, O_RDONLY);
    child = pid;
    /* The child ends but is not reaped: its slot, and its session, stay. */
    if (q.fd < 0 || kill(pid, SIGKILL) != 0 ||
        waitid(P_PID, (id_t) pid, &si, WEXITED | WNOWAIT) != 0) {
        test_fail(name, "proc handle or unreaped exit failed");
        goto out;
    }

    /* waitid answers while the exit cleanup still runs. */
    if (!proc_zombie_within(pid, QR_ZOMBIE_MS)) {
        test_fail(name, "the child never became a zombie");
        goto out;
    }
    if (test_jobctl_debug(PGRP_DEBUG_QUERY_STALL, (int) pid) != EOK) {
        test_fail(name, "arming the query stall failed");
        goto out;
    }
    started = pthread_create(&thread, NULL, query_reap_stat, &q) == 0;
    for (int ms = 0; started && ms < QR_TAKE_MS && rc == EBUSY; ms += 10) {
        rc = test_jobctl_debug(PGRP_DEBUG_QUERY_STALL, -(int) pid);
        if (rc == EBUSY)
            sleep_ms(10);
    }
    held = rc == EINPROGRESS;

    /* Reap inside the stall: the slot's teardown runs while the query holds the
     * session it read, or, with the session read under its lock, waits for it.
     */
    reaped = test_waitpid(pid, &status);
    if (reaped == pid)
        pid = -1;
    if (started)
        (void) pthread_join(thread, NULL);
    if (held)
        reached = test_jobctl_debug(PGRP_DEBUG_QUERY_STALL, -(int) child) == EOK;

    /* A roottask that faulted in the query can have answered the fstat first:
     * ask it something it must still answer, the probe with its known reply.
     */
    alive = test_jobctl_debug(PGRP_DEBUG_QUERY_STALL, -(int) getpid()) == EBUSY;
    (void) snprintf(detail, sizeof detail,
                    "thread %d, stall %s, reaped %d, fstat %d, roottask %s",
                    started,
                    reached           ? "held across the reap"
                    : held            ? "ended before the reap reached it"
                    : rc == EALREADY ? "ended before the reap"
                                     : "never taken",
                    (int) reaped, q.rc,
                    alive ? "answers" : "gone");
    check(reached && reaped > 0 && q.rc == 0 && alive, name, detail);
out:
    (void) test_jobctl_debug(PGRP_DEBUG_QUERY_STALL, 0);
    if (q.fd >= 0)
        (void) close(q.fd);
    if (pid > 0) {
        (void) kill(pid, SIGKILL);
        (void) test_waitpid(pid, &status);
    }
    return 0;
}
