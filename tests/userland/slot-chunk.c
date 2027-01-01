/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * slot_chunk: more processes at once than one chunk of roottask's process table
 * holds (ROOT_CHUNK_SLOTS, 64), and, as the debug-inject stage
 * --slot-chunk-fail, a spawn for which the next chunk gets no memory.
 */
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <spawn.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <sys/procmsg.h>
#include <sys/wait.h>
#include <unistd.h>

#include "test.h"

#define CHUNK_SLOTS 64
#define CHUNK_PINDEX(pid) ((unsigned) (pid) & 0xfff)
/* Enough to pass the first chunk, whatever else runs. */
#define CHUNK_HELD (CHUNK_SLOTS + 8)
/* The most spawned to reach a chunk that is missing. */
#define CHUNK_HELD_MAX 256

/* Spawn /bin/cat blocked on a read of fd, in group pgrp (0: its own). */
static int chunk_spawn(pid_t *pid, int fd, pid_t pgrp)
{
    char *argv[] = {"cat", NULL};
    posix_spawn_file_actions_t fa;
    posix_spawnattr_t attr;
    int rc = posix_spawn_file_actions_init(&fa);

    if (rc)
        return rc;
    if ((rc = posix_spawnattr_init(&attr)) == 0) {
        rc = posix_spawn_file_actions_adddup2(&fa, fd, STDIN_FILENO);
        if (!rc)
            rc = posix_spawnattr_setflags(&attr, POSIX_SPAWN_SETPGROUP);
        if (!rc)
            rc = posix_spawnattr_setpgroup(&attr, pgrp);
        if (!rc)
            rc = posix_spawn(pid, "/bin/cat", &fa, &attr, argv, NULL);
        (void) posix_spawnattr_destroy(&attr);
    }
    (void) posix_spawn_file_actions_destroy(&fa);
    return rc;
}

/* Hold processes of one group past the first chunk, find each, and end them
 * with one signal to the group, which roottask delivers by a walk of the table.
 * With refuse, the chunks the table does not have yet are refused memory first:
 * the spawn that needs one must fail with ENOMEM and leave no process, and the
 * same spawn must work once memory is there.
 */
static void chunk_case(bool refuse)
{
    static const char what[] = "processes past the first chunk of slots live and die";
    static const char refused[] = "a spawn with no memory for its slot fails and leaves no process";
    static const char *const keys[] = {"soul.process.used"};
    static pid_t pids[CHUNK_HELD_MAX];
    long base = -1, now = -1;
    int p[2] = {-1, -1}, held = 0, rc = 0, lost = 0, bad = 0;
    unsigned top = 0;
    char why[160];

    if (pipe(p) != 0 || fcntl(p[0], F_SETFD, FD_CLOEXEC) != 0 ||
        fcntl(p[1], F_SETFD, FD_CLOEXEC) != 0 || kstats_quiet(-1, keys, &base, 1) != 0) {
        test_fail(what, "fixture: pipe or kstats");
        goto out;
    }
    if (refuse) {
        int taken;

        rc = test_jobctl_debug(PGRP_DEBUG_SLOT_CHUNK_FAIL, 1);
        while (!rc && held < CHUNK_HELD_MAX)
            if ((rc = chunk_spawn(&pids[held], p[0], held ? pids[0] : 0)) == 0)
                held++;
        taken = test_jobctl_debug(PGRP_DEBUG_SLOT_CHUNK_FAIL, -1) == EOK;
        (void) test_jobctl_debug(PGRP_DEBUG_SLOT_CHUNK_FAIL, 0);
        (void) kstats_wait(-1, keys[0], base + held, 0, &now);
        snprintf(why, sizeof why, "spawn %d errno %d (want ENOMEM), refused %d, %s %ld -> %ld",
                 held, rc, taken, keys[0], base, now);
        check(rc == ENOMEM && taken && now == base + held, refused, why);
        rc = held < CHUNK_HELD_MAX ? chunk_spawn(&pids[held], p[0], held ? pids[0] : 0) : 0;
        held += held < CHUNK_HELD_MAX && !rc;
    }
    while (!rc && held < CHUNK_HELD)
        if ((rc = chunk_spawn(&pids[held], p[0], held ? pids[0] : 0)) == 0)
            held++;
    for (int i = 0; i < held; i++) {
        if (CHUNK_PINDEX(pids[i]) > top)
            top = CHUNK_PINDEX(pids[i]);
        lost += getpgid(pids[i]) != pids[0];
    }
    if (held && kill(-pids[0], SIGTERM) != 0)
        lost++;
    for (int i = 0; i < held; i++) {
        int st = 0;

        if (!test_waitpid_ms(pids[i], &st, 10000)) {
            (void) test_kill_reap_ms(pids[i], &st, 5000);
            bad++;
        } else if (!WIFSIGNALED(st) || WTERMSIG(st) != SIGTERM) {
            bad++;
        }
    }
    (void) kstats_wait(-1, keys[0], base, 0, &now);
    snprintf(why, sizeof why, "spawn errno %d, held %d, top slot %u, lost %d, bad %d, %s %ld -> %ld",
             rc, held, top, lost, bad, keys[0], base, now);
    check(!rc && held >= CHUNK_HELD && top >= CHUNK_SLOTS && !lost && !bad && now == base, what,
          why);
out:
    for (int i = 0; i < 2; i++)
        if (p[i] >= 0)
            (void) close(p[i]);
}

void test_slot_chunk(void)
{
    chunk_case(false);
}

/* --slot-chunk-fail. TC_EXIT_SKIP without CONFIG_DEBUG_INJECT. */
int slot_chunk_fail(void)
{
    if (test_jobctl_debug(PGRP_DEBUG_SLOT_CHUNK_FAIL, 0) == ENOSYS)
        return TC_EXIT_SKIP;
    chunk_case(true);
    return 0;
}
