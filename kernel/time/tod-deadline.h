/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RTMUX_TOD_DEADLINE_H
#define RTMUX_TOD_DEADLINE_H

/* A TOD deadline in the monotonic timebase, 0 if it falls before boot and ~0
 * past the end of the counter. adj is nsec_tod_adjust, which clock_settime sets
 * to new TOD minus the counter: a TOD set below the time since boot wraps it,
 * and every reader adds it modulo 2^64. Read it as a signed offset and subtract
 * it exactly, so a wrapped offset still maps a future deadline to its monotonic
 * time, not to 0. The map never decreases with the deadline, so the timer
 * wheel's sorted slots stay sorted in the monotonic timebase.
 */
static inline uint64_t tod_deadline_mono(uint64_t deadline, uint64_t adj)
{
    uint64_t back = 0 - adj; /* the offset's size when it is negative */

    if ((int64_t) adj >= 0)
        return deadline > adj ? deadline - adj : 0;
    return deadline > ~(uint64_t) 0 - back ? ~(uint64_t) 0 : deadline + back;
}

#endif
