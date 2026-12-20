/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * loader_exit: suite --loader-exit-twice, the reap notice for a child whose
 * load failed arriving while roottask's cleanup of it is held after answering
 * its spawner, a debug-inject stage; and suite --loader-no-thread, a spawn whose
 * child gets no loader thread and whose cleanup notice cannot be posted.
 */
#include <errno.h>
#include <signal.h>
#include <spawn.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <sys/procmsg.h>
#include <sys/wait.h>
#include <unistd.h>

#include "test.h"

/* A child whose load fails gets two cleanup notices when its spawner dies
 * before the cleanup is over: its last thread's, and the reap notice the kernel
 * posts for each loading (NOZOMBIE) child when its parent is destroyed. Only
 * the first may run the cleanup: loader_exit answers the spawner, then frees
 * the loader context, and a second run freed it again and halted roottask. A
 * helper spawns a path that does not exist with PGRP_WINDOW_LOADER_EXIT armed,
 * so the cleanup of its failed child is held between the answer and the free.
 * The answer lets the helper exit; reaping it here destroys it and posts the
 * second notice while the first cleanup is still held. It counts only once
 * roottask has counted that notice as a repeat (exit.terminate_repeats) and the
 * window is still open after it, so the race is forced, not hoped for. Once the
 * window closes roottask must still serve a spawn, and the processes must be
 * back to the count before the case. Every wait is bounded: a roottask the race
 * has halted fails the case instead of hanging the suite.
 */
#define LOADER_EXIT_HOLD_MS 1500
/* How long the failed spawn may take to reach the window, polled every ms. */
#define LOADER_EXIT_WAIT_MS 5000

#define LOADER_EXIT_PATH "/rtmux-no-such-binary"

/* --loader-exit-child: spawn LOADER_EXIT_PATH and exit with the spawn's error
 * (0 if it ran, which it must not).
 */
int loader_exit_child(void)
{
    char *argv[] = {"x", NULL};
    pid_t pid;

    return posix_spawn(&pid, LOADER_EXIT_PATH, NULL, NULL, argv, NULL);
}

/* Poll window LOADER_EXIT until it is open (want) or closed, for ms at most.
 * True when it got there.
 */
static bool loader_exit_window_is(bool want, int ms)
{
    for (int i = 0; i < ms; i++) {
        if ((bool) test_window_arm(PGRP_WINDOW_ACTIVE, PGRP_WINDOW_LOADER_EXIT) ==
            want)
            return true;
        sleep_ms(1);
    }
    return false;
}

/* --loader-exit-twice. TC_EXIT_SKIP without the debug windows (no
 * CONFIG_DEBUG_INJECT).
 */
int loader_exit_twice(void)
{
    static const char what[] = "a failed load's cleanup runs once when its spawner is reaped";
    static const char *const keys[] = {"soul.process.used",
                                       "exit.terminate_repeats"};
    char *argv[] = {"syscall_testing", "--loader-exit-child", NULL};
    char *targv[] = {"true", NULL};
    char why[160];
    long base[2] = {-1, -1}, now = -1, repeats_now = -1;
    pid_t helper = -1, tpid;
    int status = 0, tstatus = 0;
    bool entered, held = false, closed, ran;

    printf("[loader_exit]\n");
    if (kstats_quiet(-1, keys, base, 2) != 0) {
        test_fail(what, "fixture: cannot read soul.process.used or "
                        "exit.terminate_repeats");
        return 0;
    }

    /* Arm last, right before the helper: the window is the next failed load's
     * to take, and only the helper's spawn fails.
     */
    if (!test_window_arm(PGRP_WINDOW_LOADER_EXIT, LOADER_EXIT_HOLD_MS))
        return TC_EXIT_SKIP;
    if (posix_spawn(&helper, "/bin/syscall_testing", NULL, NULL, argv, NULL) != 0) {
        (void) test_window_arm(PGRP_WINDOW_NONE, 0);
        test_fail(what, "fixture: helper spawn failed");
        return 0;
    }
    entered = loader_exit_window_is(true, LOADER_EXIT_WAIT_MS);
    if (!test_waitpid_ms(helper, &status, LOADER_EXIT_WAIT_MS)) {
        /* Not left behind for the cases after this one. */
        (void) test_kill_reap_ms(helper, &status, LOADER_EXIT_WAIT_MS);
        status = -1;
    }
    if (entered) {
        /* The reap above destroys the helper, which posts the reap notice for
         * its failed child: wait for roottask to count it as a repeat, then
         * check the first cleanup was still held when it did.
         */
        held = kstats_wait(-1, keys[1], base[1] + 1, 1, &repeats_now) == 0 &&
               test_window_arm(PGRP_WINDOW_ACTIVE, PGRP_WINDOW_LOADER_EXIT);
    }
    /* An arm the helper's spawn never took would hold another's: drop it. */
    (void) test_window_arm(PGRP_WINDOW_NONE, 0);
    closed = loader_exit_window_is(false, LOADER_EXIT_HOLD_MS + LOADER_EXIT_WAIT_MS);

    ran = false;
    if (posix_spawn(&tpid, "/bin/true", NULL, NULL, targv, NULL) == 0) {
        if (test_waitpid_ms(tpid, &tstatus, LOADER_EXIT_WAIT_MS))
            ran = WIFEXITED(tstatus) && WEXITSTATUS(tstatus) == 0;
        else {
            (void) test_kill_reap_ms(tpid, &tstatus, LOADER_EXIT_WAIT_MS);
        }
    }
    (void) kstats_wait(-1, keys[0], base[0], 0, &now);

    if (!entered || !held) {
        snprintf(why, sizeof why, "the helper's reap did not land inside the held window "
                                  "(entered %d, held %d, repeats %ld -> %ld, helper "
                                  "status 0x%x)",
                 entered, held, base[1], repeats_now, (unsigned) status);
        test_fail(what, why);
        return 0;
    }
    snprintf(why, sizeof why,
             "helper status 0x%x (want exit ENOENT), window closed %d, "
             "/bin/true %s 0x%x, %s %ld -> %ld",
             (unsigned) status, closed, ran ? "ran" : "failed", (unsigned) tstatus, keys[0],
             base[0], now);
    check(WIFEXITED(status) && WEXITSTATUS(status) == ENOENT && closed && ran &&
              now == base[0],
          what, why);
    return 0;
}

/* --loader-no-thread: a spawn whose child gets no loader thread, and whose
 * notice for the child's cleanup cannot be posted, must still be answered with
 * the error and leave no process behind. The child has no thread whose end
 * would post the notice, so only the spawn itself can run the cleanup; one that
 * only answered the spawner left the child and its loader context for good.
 * PGRP_DEBUG_SPAWN_NO_LOADER makes both fail for the next spawn of this
 * process. TC_EXIT_SKIP without CONFIG_DEBUG_INJECT.
 */
int loader_no_thread(void)
{
    static const char what[] = "a spawn with no loader thread and no notice leaves no process";
    static const char *const keys[] = {"soul.process.used"};
    char *argv[] = {"true", NULL};
    char why[160];
    long base = -1, now = -1;
    pid_t pid = -1;
    int rc, taken;

    printf("[loader_no_thread]\n");
    rc = test_jobctl_debug(PGRP_DEBUG_SPAWN_NO_LOADER, -(int) getpid());
    if (rc == ENOSYS)
        return TC_EXIT_SKIP;
    if (rc != EBUSY) {
        snprintf(why, sizeof why, "fixture: debug query errno %d", rc);
        test_fail(what, why);
        return 0;
    }
    if (kstats_quiet(-1, keys, &base, 1) != 0) {
        test_fail(what, "fixture: cannot read soul.process.used");
        return 0;
    }
    if (test_jobctl_debug(PGRP_DEBUG_SPAWN_NO_LOADER, (int) getpid()) != EOK) {
        test_fail(what, "fixture: arming failed");
        return 0;
    }
    rc = posix_spawn(&pid, "/bin/true", NULL, NULL, argv, NULL);
    taken = test_jobctl_debug(PGRP_DEBUG_SPAWN_NO_LOADER, -(int) getpid()) == EOK;
    (void) test_jobctl_debug(PGRP_DEBUG_SPAWN_NO_LOADER, 0);
    if (rc == 0)
        (void) test_kill_reap_ms(pid, &(int) {0}, 5000);
    (void) kstats_wait(-1, keys[0], base, 0, &now);
    snprintf(why, sizeof why, "spawn errno %d (want EAGAIN), arm taken %d, %s %ld -> %ld", rc,
             taken, keys[0], base, now);
    check(rc == EAGAIN && taken && now == base, what, why);
    return 0;
}
