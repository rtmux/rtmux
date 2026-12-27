/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/* inject-reap.h — wait for the teardown of a reaped /bin/inject helper. A header
 * of its own for the standalone probes, which do not link the suite's helpers.
 */

#ifndef _RTMUX_INJECT_REAP_H
#define _RTMUX_INJECT_REAP_H

#include <errno.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <sys/procmsg.h>
#include <sys/rtmux-core.h>
#include <time.h>

/* Wait, up to INJECT_REAP_MS, until roottask is done with the reaped helper pid.
 * waitpid returns before the helper is torn down, and the teardown waits for RCU
 * grace periods. Run on into a hold the helper armed, it would wait for the held
 * hart, in the kernel, until the hold ends: on the boot hart that stops the clock
 * for everyone (no timer, no replenishment), and it keeps any other hart from
 * its threads. An image without the query has no holds either.
 * False if the helper is still there: what comes next may not go on.
 */
#define INJECT_REAP_MS 5000

static inline bool inject_wait_reaped(pid_t pid)
{
    static const struct timespec ts = {.tv_nsec = 1000000};

    for (int ms = 0; ms < INJECT_REAP_MS; ms++) {
        struct _proc_jobctl msg;

        memset(&msg, 0, sizeof msg);
        msg.type = _PROC_JOBCTL;
        msg.subtype = _PROC_JOBCTL_DEBUG;
        msg.arg = PGRP_DEBUG_REAPED;
        msg.arg2 = (int32_t) pid;
        if (msg_sendnc(ROOTTASK_COID, &msg, sizeof msg, 0, 0) != -1 ||
            (errno != EAGAIN && errno != EINTR))
            return true;
        (void) nanosleep(&ts, NULL);
    }
    printf("inject: helper %d still not torn down after %d ms\n", (int) pid,
           INJECT_REAP_MS);
    return false;
}

#endif
