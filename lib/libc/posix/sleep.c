/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/* Adapted for RTMux. */

#include <unistd.h>
#include <time.h>
#include <errno.h>
#include <inttypes.h>
#include "signal-state.h"

unsigned sleep(unsigned seconds)
{
    uint64_t left;

    /* Only a sleep a signal ended has a remainder, in whole seconds. */
    if (__libc_sleep(CLOCK_REALTIME, 0, seconds * (uint64_t) 1000000000,
                     &left) != EINTR)
        return 0;
    return (unsigned) (left / (uint64_t) 1000000000);
}
