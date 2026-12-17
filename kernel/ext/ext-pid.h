/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef KERNEL_EXT_EXT_PID_H
#define KERNEL_EXT_EXT_PID_H

#include <core/globals.h>

/* Look pid up in the RCU-sched section lookup_pid_rcu opens. A hit returns with
 * the section still open, for the caller to close; a miss closes it, fails the
 * kernel call of act with ESRCH and returns NULL.
 */
static inline process_t *kext_lookup_pid(thread_t *act, pid_t pid)
{
    process_t *prp = lookup_pid_rcu(pid);

    if (!prp) {
        rcu_read_unlock(&process_rcu);
        kcall_err(act, ESRCH);
    }
    return prp;
}

/* Look pid up and pin it, the pin taken before the RCU-sched section closes. A
 * failure (ESRCH, or the pin's error) fails the kernel call of act and returns
 * NULL; a success returns the process pinned, for process_unpin.
 */
static inline process_t *kext_pin_pid(thread_t *act, pid_t pid)
{
    process_t *prp = lookup_pid_rcu(pid);
    int status = prp ? process_pin(prp) : ESRCH;

    rcu_read_unlock(&process_rcu);
    if (status != EOK) {
        kcall_err(act, status);
        return NULL;
    }
    return prp;
}

#endif
