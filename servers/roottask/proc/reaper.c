/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * reaper.c - finds a process whose end was never reported.
 *
 * Roottask frees a process and answers its parent on the notification the
 * kernel sends once the last thread is gone. That notice has memory of its own
 * reserved, so it is not lost for want of any; were one lost all the same, the
 * process would stay for good and its parent might wait for ever. The heartbeat
 * thread looks for such processes and sends the notice again.
 *
 * It only looks. A worker runs the cleanup, as for the kernel's notice, so the
 * heartbeat waits for no server, and a notice that was only late costs a repeat
 * that proc_terminate_pid drops. It has no thread or timer of its own: one more
 * timer always armed would show in the cost of every timed wait.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <stdatomic.h>

#include "externs.h"
#include "private.h"
#include "root-process.h"
#include <private/root-proc-info.h>

/* The most processes one pass asks the kernel about. */
#define REAPER_BATCH 256

/* That of an ordinary program, for the notice. */
#define REAPER_PRIORITY 10

static _Atomic uint64_t reaper_lost;

uint64_t proc_reaper_lost(void)
{
    return atomic_load(&reaper_lost);
}

/* Whether pid has no thread left and no cleanup has made it a zombie or taken
 * it away. True for a moment at every exit, so once proves nothing. A process
 * still loading has no thread yet unless it is ending.
 */
static bool reaper_unreported(pid_t pid)
{
    root_proc_info_t info;

    return process_query_info(pid, &info) == EOK &&
           info.num_total_threads == 0 &&
           !(info.flags & RTMUX_FLG_PROC_ZOMBIE) &&
           (!(info.flags & RTMUX_FLG_PROC_LOADING) ||
            (info.flags &
             (RTMUX_FLG_PROC_TERMING | RTMUX_FLG_PROC_DESTROYALL))) &&
           root_proc_cleanup(pid) != ROOT_CLEANUP_RUNNING;
}

/* One pass, on the heartbeat thread alone: send the notice again for each
 * process the last pass found and that is still so, then look at the next
 * REAPER_BATCH. A pid is not used again while its process is there. A notice
 * that could not be sent needs no care here: the process is found again.
 */
void proc_reaper_pass(void)
{
    static pid_t suspect[REAPER_BATCH];
    static unsigned suspects, next;
    unsigned asked = 0;

    for (unsigned i = 0; i < suspects; i++) {
        if (!reaper_unreported(suspect[i]))
            continue;
        atomic_fetch_add(&reaper_lost, 1);
        root_warn("reaper: pid %d ended without a notice\n", (int) suspect[i]);
        (void) msg_send_notification_r(ROOTTASK_COID, REAPER_PRIORITY,
                                       PROC_CODE_TERM, suspect[i]);
    }
    suspects = 0;
    for (unsigned n = 0; n < root_slot_limit() && asked < REAPER_BATCH; n++) {
        pid_t pid = root_slot_pid(next);

        next = next + 1 < root_slot_limit() ? next + 1 : 0;
        if (pid <= ROOTTASK_PID)
            continue;
        asked++;
        if (reaper_unreported(pid))
            suspect[suspects++] = pid;
    }
}
