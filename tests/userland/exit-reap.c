/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * exit_reap_race: the reap of a process must wait for whoever holds its process
 * lock in roottask.
 *
 * An exit whose threads do not all go at once is finished in passes, each of
 * which takes the process lock and hands the kernel the process's address. The
 * last thread to go starts the cleanup, and the reap at its end, on another
 * roottask thread, so a pass can take the lock just as the reap starts. A reap
 * that did not take the lock freed the process under the pass, and the kernel
 * faulted walking its threads. A debug call (_PROC_JOBCTL_DEBUG,
 * PGRP_DEBUG_EXIT_REAP, CONFIG_DEBUG_INJECT images) makes the two meet: the
 * exit of a child takes the lock once more, when its destroy is about to start,
 * and looks 100 ms later whether the kernel still has the process.
 */

#include <errno.h>
#include <stdio.h>
#include <sys/procmsg.h>
#include <unistd.h>

#include "test.h"

#define ER_SETTLE_MS 5000

int exit_reap_race(void)
{
    const char *name = "a reap waits for an exit pass holding the process lock";
    char detail[96];
    int rc, hold = -1, status = 0;
    pid_t pid, reaped;

    /* Asking about this process changes nothing: EBUSY from an image that has
     * the call, ENOSYS from one without it.
     */
    rc = test_jobctl_debug(PGRP_DEBUG_EXIT_REAP, -(int) getpid());
    if (rc == ENOSYS)
        return TC_EXIT_SKIP;
    if (rc != EBUSY) {
        (void) snprintf(detail, sizeof detail, "debug query errno %d", rc);
        test_fail(name, detail);
        return 0;
    }

    /* A child that ends by itself: the exit of a killed one may be finished
     * before the kill returns, and would wait there for the reap.
     */
    pid = test_hold_spawn("--getsid-hold", &hold);
    if (pid == (pid_t) -1) {
        test_fail(name, "spawn failed");
        return 0;
    }
    if (test_jobctl_debug(PGRP_DEBUG_EXIT_REAP, (int) pid) != EOK) {
        test_fail(name, "arming failed");
        test_hold_release(pid, hold);
        return 0;
    }
    (void) close(hold);
    reaped = test_waitpid(pid, &status);

    /* The parent hears of the exit before the destroy. */
    rc = EBUSY;
    for (int ms = 0; rc == EBUSY && ms < ER_SETTLE_MS; ms += 10) {
        rc = test_jobctl_debug(PGRP_DEBUG_EXIT_REAP, -(int) pid);
        if (rc == EBUSY)
            sleep_ms(10);
    }
    (void) test_jobctl_debug(PGRP_DEBUG_EXIT_REAP, 0);
    (void) snprintf(detail, sizeof detail, "reaped %d, %s", (int) reaped,
                    rc == EOK     ? "process kept"
                    : rc == ESRCH ? "process freed under the lock"
                                  : "the pass never met the destroy");
    check(reaped == pid && rc == EOK, name, detail);
    return 0;
}
