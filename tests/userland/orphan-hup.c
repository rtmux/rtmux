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
 * case C has a group of its own, which M's exit orphans the same way. In the
 * "late" case C's stop has taken effect but its report to roottask is held
 * (__rtmux_test_jobctl_held) until M has exited: C must still be hung up. Once
 * the group is orphaned, a SIGTSTP C sends itself must be discarded (POSIX
 * 2.4.3), and a SIGSTOP must still stop it.
 *
 * C reports on a shared page P creates (test_shm_page): its pid, then 'H' from
 * its SIGHUP handler, 'C' from its SIGCONT handler when it never stopped, or
 * 'E' when it ends on its own, and held once its stop is held from its report.
 * Both signals wait in a stopped C and are taken in signal-number order once it
 * is continued, so the order they were sent in cannot be seen here.
 *
 * C waits for M's exit to be done by watching its own parent change: roottask
 * reparents M's children when it reaps M, after it has looked for the groups
 * the exit orphans, while P's waitpid for M can return before that.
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
#define ORPHAN_STAYS_MS 500  /* how long a stopped C is watched */
#define ORPHAN_STILL_MS 50   /* ticks unchanged this long: the stop took */

/* On a shared page (test_shm_page); both are 0 until set. */
struct orphan_report {
    atomic_int leaf;  /* C's pid */
    atomic_int mark;  /* 'H', 'C' or 'E' */
    atomic_int held;  /* the "late" C's stop is held from its report */
    atomic_int ticks; /* the "sigstop" C's work, which a stop must freeze */
    atomic_int done;  /* the "sigstop" C may end */
};

static struct orphan_report *orphan_report;

/* The report of a "late" C, whose stop the hook below holds; NULL otherwise. */
static struct orphan_report *orphan_late;

/* M's pid, as C's parent, until roottask has reaped it. */
static pid_t orphan_mid;

/* Wait until roottask has reaped M (C's parent is no longer M). It naps with
 * test_nap_ns: the stop hook calls this holding libc's signal lock.
 */
static bool orphan_mid_gone(void)
{
    for (int ms = 0; ms < ORPHAN_WAIT_MS; ms++) {
        if (getppid() != orphan_mid)
            return true;
        test_nap_ns(1000000);
    }
    return false;
}

/* libc calls this on the system thread of a process whose stop has just taken
 * effect, before it reports the stop to roottask: in a "late" C, hold the
 * report until M has exited.
 */
void __rtmux_test_jobctl_held(int signo)
{
    struct orphan_report *r = orphan_late;

    (void) signo;
    if (!r)
        return;
    orphan_late = NULL;
    atomic_store(&r->held, 1);
    (void) orphan_mid_gone();
}

static void orphan_signal(int signo)
{
    atomic_store(&orphan_report->mark, signo == SIGHUP ? 'H' : 'C');
    if (signo == SIGHUP)
        _exit(0);
}

/* --orphan-leaf WHAT NAME: C. Say who it is, then stop itself: at once (WHAT
 * "stop" or "late"), or once M is reaped with SIGTSTP ("tstp"); "run" does not.
 * Then live ORPHAN_LEAF_MS and say it ended on its own. A "sigstop" C instead
 * ticks, once M is reaped, until P says it is done, for P to stop it with
 * SIGSTOP and see the ticks freeze. SIGCONT is caught only by a C that never
 * stops, to which none should come.
 */
int orphan_leaf_child(const char *what, const char *name)
{
    bool run = strcmp(what, "run") == 0;
    bool tick = strcmp(what, "sigstop") == 0;
    bool after = tick || strcmp(what, "tstp") == 0;
    struct sigaction sa;
    int none = 0;

    if (!(orphan_report = test_shm_page(name, 0)))
        return 1;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = orphan_signal;
    (void) sigemptyset(&sa.sa_mask);
    if (sigaction(SIGHUP, &sa, NULL) != 0 ||
        (run && sigaction(SIGCONT, &sa, NULL) != 0))
        return 2;
    orphan_mid = getppid();
    if (strcmp(what, "late") == 0)
        orphan_late = orphan_report;
    atomic_store(&orphan_report->leaf, (int) getpid());
    if (after && !orphan_mid_gone())
        return 3;
    if (tick) {
        while (!atomic_load(&orphan_report->done)) {
            atomic_fetch_add(&orphan_report->ticks, 1);
            sleep_ms(1);
        }
    } else if (!run) {
        if (kill(getpid(), after ? SIGTSTP : SIGSTOP) != 0)
            return 4;
    }
    if (!tick)
        sleep_ms(ORPHAN_LEAF_MS);
    (void) atomic_compare_exchange_strong(&orphan_report->mark, &none, 'E');
    return 0;
}

/* --orphan-mid WHAT NAME: M, leader of a new group. Spawn C in the group, or in
 * a new group of its own (WHAT "stopgrp"), wait until it is stopped (WHAT
 * "stop" or "stopgrp"), its stop is held from its report ("late"), or it has
 * started, then exit without reaping it, which orphans C's group. P's wait for
 * M bounds the blocking wait for the stop.
 */
int orphan_mid_child(const char *what, const char *name)
{
    bool own = strcmp(what, "stopgrp") == 0;
    bool stop = own || strcmp(what, "stop") == 0;
    char *argv[] = {"syscall_testing", "--orphan-leaf",
                    stop ? "stop" : (char *) what, (char *) name, NULL};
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
    if (strcmp(what, "late") == 0)
        return test_wait_flag(&r->held, 1, ORPHAN_WAIT_MS) ? 0 : 3;
    return test_wait_flag(&r->leaf, 1, ORPHAN_WAIT_MS) ? 0 : 3;
}

/* The "sigstop" case: C ticks once M is gone. Send it SIGSTOP; its ticks must
 * stand still for ORPHAN_STAYS_MS, then move again once it is sent SIGCONT,
 * after which it ends on its own.
 */
static void orphan_sigstop_check(const char *name, struct orphan_report *r,
                                 pid_t leaf)
{
    bool ticking = test_wait_flag(&r->ticks, 1, ORPHAN_WAIT_MS);
    bool stayed = false, ran = false;
    char detail[160];
    int before, mark;

    if (ticking && kill(leaf, SIGSTOP) == 0) {
        /* P cannot wait for the stop of a process not its own: take it as
         * done once the ticks have stood still a while.
         */
        uint64_t end = test_mono_ns() + ORPHAN_WAIT_MS * 1000000ULL;

        before = atomic_load(&r->ticks);
        for (int still = 0;
             still < ORPHAN_STILL_MS && test_mono_ns() < end;) {
            int now;

            sleep_ms(1);
            now = atomic_load(&r->ticks);
            still = now == before ? still + 1 : 0;
            before = now;
        }
        sleep_ms(ORPHAN_STAYS_MS);
        stayed = atomic_load(&r->ticks) == before;
        ran = kill(leaf, SIGCONT) == 0 &&
              test_wait_flag(&r->ticks, before + 1, ORPHAN_WAIT_MS);
    }
    atomic_store(&r->done, 1);
    if (!test_wait_flag(&r->mark, 1, ORPHAN_WAIT_MS))
        (void) kill(leaf, SIGKILL);
    mark = atomic_load(&r->mark);
    (void) snprintf(detail, sizeof detail, "the leaf %s, mark '%c'",
                    !ticking  ? "never ran once M was gone"
                    : !stayed ? "went on while stopped"
                    : !ran    ? "did not go on after SIGCONT"
                              : "stopped and went on after SIGCONT",
                    mark ? mark : '-');
    check(stayed && ran && mark == 'E', name, detail);
}

/* Run the case WHAT and expect C's mark to end as expect, or, with expect 0,
 * check that a SIGSTOP stops it (orphan_sigstop_check).
 */
static void orphan_case(const char *name, const char *what, int expect)
{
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
    if (!expect) {
        orphan_sigstop_check(name, r, leaf);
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
    check(mark == expect, name, detail);
out:
    /* A C left stopped by a case that failed early has no one to continue it.
     */
    if ((leaf = (pid_t) atomic_load(&r->leaf)) > 0 && !atomic_load(&r->mark))
        (void) kill(leaf, SIGKILL);
    (void) munmap(r, __PAGESIZE);
    (void) shm_unlink(shm);
}

void test_orphan_hup(void)
{
    orphan_case("an exit that orphans a group hangs up its stopped member",
                "stop", 'H');
    orphan_case("an exit that orphans a child's own group hangs it up",
                "stopgrp", 'H');
    orphan_case("an exit that orphans a group with no stopped member sends "
                "nothing",
                "run", 'E');
    orphan_case("an exit that orphans a group hangs up a member whose stop "
                "was not yet reported",
                "late", 'H');
    orphan_case("a SIGTSTP to a member of an orphaned group is discarded",
                "tstp", 'E');
    orphan_case("a SIGSTOP still stops a member of an orphaned group",
                "sigstop", 0);
}
