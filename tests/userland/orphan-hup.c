/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * A process group that an exit orphans, with a stopped member, is sent SIGHUP
 * and then SIGCONT (POSIX _exit). The parent P spawns M in a new group, M
 * spawns C in that group, and M exits: the group then has no member whose
 * parent is in another group of the session. A C that stopped itself must be
 * hung up and continued; a C that never stopped must see no signal. In a third
 * case C has a group of its own, which M's exit orphans the same way.
 *
 * C reports on a shared page P creates (test_shm_page): its pid, then 'H' from
 * its SIGHUP handler, 'C' from its SIGCONT handler when it never stopped, or
 * 'E' when it ends on its own. Both signals wait in a stopped C and are taken
 * in signal-number order once it is continued, so the order they were sent in
 * cannot be seen here.
 */

#include <errno.h>
#include <signal.h>
#include <spawn.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <sys/mman.h>
#include <sys/wait.h>

#include "test.h"

#define ORPHAN_LEAF_MS 1000  /* how long a C that is not hung up lives */
#define ORPHAN_WAIT_MS 10000 /* how long P waits for M, and then for C */

/* On a shared page (test_shm_page); both are 0 until set. */
struct orphan_report {
    atomic_int leaf; /* C's pid */
    atomic_int mark; /* 'H', 'C' or 'E' */
};

static struct orphan_report *orphan_report;

static void orphan_signal(int signo)
{
    atomic_store(&orphan_report->mark, signo == SIGHUP ? 'H' : 'C');
    if (signo == SIGHUP)
        _exit(0);
}

/* --orphan-leaf WHAT NAME: C. Say who it is, stop itself if WHAT is "stop",
 * then live ORPHAN_LEAF_MS and say it ended on its own. SIGCONT is caught only
 * by a C that never stops, to which none should come.
 */
int orphan_leaf_child(const char *what, const char *name)
{
    bool stop = strcmp(what, "stop") == 0;
    struct sigaction sa;
    int none = 0;

    if (!(orphan_report = test_shm_page(name, 0)))
        return 1;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = orphan_signal;
    (void) sigemptyset(&sa.sa_mask);
    if (sigaction(SIGHUP, &sa, NULL) != 0 ||
        (!stop && sigaction(SIGCONT, &sa, NULL) != 0))
        return 2;
    atomic_store(&orphan_report->leaf, (int) getpid());
    if (stop)
        (void) kill(getpid(), SIGSTOP);
    sleep_ms(ORPHAN_LEAF_MS);
    (void) atomic_compare_exchange_strong(&orphan_report->mark, &none, 'E');
    return 0;
}

/* --orphan-mid WHAT NAME: M, leader of a new group. Spawn C in the group, or in
 * a new group of its own (WHAT "stopgrp"), wait until it is stopped (WHAT
 * "stop" or "stopgrp") or has started, then exit without reaping it, which
 * orphans C's group. P's wait for M bounds the blocking wait for the stop.
 */
int orphan_mid_child(const char *what, const char *name)
{
    bool own = strcmp(what, "stopgrp") == 0;
    bool stop = own || strcmp(what, "stop") == 0;
    char *argv[] = {"syscall_testing", "--orphan-leaf", stop ? "stop" : "run",
                    (char *) name, NULL};
    struct orphan_report *r = test_shm_page(name, 0);
    posix_spawnattr_t attr;
    int status, rc;
    pid_t c, got;

    if (!r)
        return 1;
    (void) posix_spawnattr_init(&attr);
    if (own) {
        (void) posix_spawnattr_setpgroup(&attr, 0);
        (void) posix_spawnattr_setflags(&attr, POSIX_SPAWN_SETPGROUP);
    }
    rc = posix_spawn(&c, "/bin/syscall_testing", NULL, &attr, argv, NULL);
    (void) posix_spawnattr_destroy(&attr);
    if (rc != 0)
        return 1;
    if (stop) {
        do
            got = waitpid(c, &status, WUNTRACED);
        while (got == -1 && errno == EINTR);
        return got == c && WIFSTOPPED(status) ? 0 : 2;
    }
    return test_wait_flag(&r->leaf, 1, ORPHAN_WAIT_MS) ? 0 : 3;
}

static void orphan_case(const char *name, const char *what)
{
    bool stop = strcmp(what, "run") != 0;
    char shm[48], detail[160];
    char *argv[] = {"syscall_testing", "--orphan-mid", (char *) what, shm,
                    NULL};
    posix_spawnattr_t attr;
    struct orphan_report *r;
    int status = 0, rc, mark;
    pid_t m, leaf;

    (void) snprintf(shm, sizeof shm, "/orphan-hup-%d-%s", (int) getpid(),
                    what);
    if (!(r = test_shm_page(shm, 1))) {
        test_fail(name, "the report object could not be made");
        return;
    }
    (void) posix_spawnattr_init(&attr);
    (void) posix_spawnattr_setpgroup(&attr, 0);
    (void) posix_spawnattr_setflags(&attr, POSIX_SPAWN_SETPGROUP);
    rc = posix_spawn(&m, "/bin/syscall_testing", NULL, &attr, argv, NULL);
    (void) posix_spawnattr_destroy(&attr);
    if (rc != 0) {
        (void) snprintf(detail, sizeof detail, "spawn failed, errno %d", rc);
        test_fail(name, detail);
        goto out;
    }
    if (!test_waitpid_ms(m, &status, ORPHAN_WAIT_MS)) {
        (void) test_kill_reap_ms(m, &status, 5000);
        test_fail(name, "the middle process did not end");
        goto out;
    }
    leaf = (pid_t) atomic_load(&r->leaf);
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0 || leaf <= 0) {
        (void) snprintf(detail, sizeof detail,
                        "the middle process failed (status 0x%x, leaf %d)",
                        status, (int) leaf);
        test_fail(name, detail);
        goto out;
    }
    if (!test_wait_flag(&r->mark, 1, ORPHAN_WAIT_MS))
        (void) kill(leaf, SIGKILL);
    mark = atomic_load(&r->mark);
    (void) snprintf(detail, sizeof detail, "the leaf %s",
                    mark == 'H'   ? "was hung up"
                    : mark == 'C' ? "was sent SIGCONT"
                    : mark == 'E' ? "ended on its own"
                                  : "never went on (still stopped)");
    check(mark == (stop ? 'H' : 'E'), name, detail);
out:
    (void) munmap(r, __PAGESIZE);
    (void) shm_unlink(shm);
}

void test_orphan_hup(void)
{
    orphan_case("an exit that orphans a group hangs up its stopped member",
                "stop");
    orphan_case("an exit that orphans a child's own group hangs it up",
                "stopgrp");
    orphan_case("an exit that orphans a group with no stopped member sends "
                "nothing",
                "run");
}
