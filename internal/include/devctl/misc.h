/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/* Non-portable miscellaneous devctl definitions. */
#ifndef __DEVCTL_MISC_H_INCLUDED
#define __DEVCTL_MISC_H_INCLUDED

#ifndef _DEVCTL_H_INCLUDED
#include <devctl.h>
#endif

#define DEVCTL_MQ_GET_ATTR __DIOF(DEVCTL_CLASS_MISC, 1, struct mq_attr)
/* CONFIG_DEBUG_INJECT builds only: the pipe server fails the waiting-entry
 * allocation of its next blocking write above PIPE_BUF that the free room
 * cannot hold whole, as if malloc had.
 */
#define DEVCTL_PIPE_DEBUG_FAIL_BLOCK __DION(DEVCTL_CLASS_MISC, 2)

#endif
