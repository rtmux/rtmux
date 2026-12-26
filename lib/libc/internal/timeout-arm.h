/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef _LIBC_TIMEOUT_ARM_H
#define _LIBC_TIMEOUT_ARM_H

#include <stdint.h>
#include <time.h>
#include <sys/rtmux-core.h>

/* Arm the calling thread's timeout for its next wait in the states flags names,
 * at the absolute time abs on clock id: 0, or an errno. The kernel call returns
 * the previous timeout state, which the arm replaces, so only a negative return
 * is an error. When the kernel ends the timeout is in docs/syscalls.md.
 */
static inline int __libc_timeout_arm(clockid_t id, int flags, uint64_t abs)
{
    int rc = __timer_timeout_r(id, TIMER_ABSTIME | flags, NULL, &abs, NULL);

    return rc < 0 ? -rc : 0;
}

#endif
