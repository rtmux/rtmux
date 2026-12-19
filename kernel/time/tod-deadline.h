/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RTMUX_TOD_DEADLINE_H
#define RTMUX_TOD_DEADLINE_H

/* A TOD deadline in the monotonic timebase, 0 if it falls before boot. adj is
 * nsec_tod_adjust, which clock_settime sets to new TOD minus the counter: a TOD
 * set below the time since boot wraps it, and every reader adds it modulo 2^64.
 * Subtract the same way and read the result signed, so a wrapped offset still
 * maps a future deadline to its monotonic time, not to 0.
 */
static inline uint64_t tod_deadline_mono(uint64_t deadline, uint64_t adj)
{
    int64_t mono = (int64_t) (deadline - adj);

    return mono > 0 ? (uint64_t) mono : 0;
}

#endif
