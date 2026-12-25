/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef _SYS_SCHED_OPS_H_INCLUDED
#define _SYS_SCHED_OPS_H_INCLUDED

#include <sched.h>

/* Private sched_set operation selectors. Public <sched.h> only publishes POSIX
 * scheduling policies.
 */
#define RTMUX_SCHED_NOCHANGE 0
#define RTMUX_SCHED_ADJTOHEAD 5
#define RTMUX_SCHED_ADJTOTAIL 6
#define RTMUX_SCHED_SETPRIO 7

/* OR'd into a thread's policy: on success the call returns the policy the
 * thread had, read under the same claim as the change (sched_setscheduler).
 * Public wrappers pass only POSIX policies, never a selector or this flag.
 */
#define RTMUX_SCHED_RETPREV 0x100

/* A POSIX policy, which is what a public wrapper may pass: no selector above. */
static inline int rtmux_sched_posix_policy(int policy)
{
    return policy >= SCHED_FIFO && policy <= SCHED_SPORADIC;
}

#endif
