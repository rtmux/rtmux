/*
 * probe-util.h - helpers the realtime probes share: CPU pinning, sleeping,
 * the time counter and its conversion, and a sample comparison for qsort.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef RT_LATENCY_PROBE_UTIL_H
#define RT_LATENCY_PROBE_UTIL_H

#include <errno.h>
#include <stdint.h>
#include <stdlib.h>
#include <time.h>
#include <sys/rtmux-core.h>
#include <sys/syspage.h>

/* Pin the calling thread, and the threads it creates, to cpu. */
static inline int pin_to_cpu(unsigned cpu)
{
    unsigned size = 1U;
    size_t bytes =
        sizeof(struct _thread_runmask) + 2U * size * sizeof(unsigned);
    struct _thread_runmask *m = calloc(1U, bytes);
    unsigned *runmask;
    unsigned *inherit;
    unsigned mask = 0;
    int rc;

    if (!m)
        return -1;
    RMSK_SET(cpu, &mask);
    m->size = size;
    runmask = (unsigned *) (m + 1);
    inherit = runmask + size;
    runmask[0] = mask;
    inherit[0] = mask;
    rc = thread_ctl(RTMUX_TCTL_RUNMASK_GET_AND_SET_INHERIT, m);
    free(m);
    return rc;
}

/* Sleep ms milliseconds, through signals. */
static inline int sleep_ms(unsigned ms)
{
    struct timespec ts = {
        .tv_sec = ms / 1000U,
        .tv_nsec = (long) (ms % 1000U) * 1000000L,
    };

    while (nanosleep(&ts, &ts) != 0) {
        if (errno != EINTR)
            return -1;
    }
    return 0;
}

/* Read the shared time counter in ticks of cycles_per_sec(). AArch64 uses
 * the virtual counter. On RISC-V read rdtime, not rdcycle.
 * It is the one mtime source every hart shares, exposed to U-mode through
 * scounteren, so a delta stays valid when the thread migrates between harts
 * and keeps advancing when the boot CPU's software clock stalls; rdcycle is per
 * hart and runs at another rate. cycles_per_sec() is the mtime rate on QEMU; a
 * board whose CPU cycle rate differs from its timebase would need the timebase
 * frequency instead.
 */
static inline uint64_t read_time(void)
{
    uint64_t t;

#if defined(__aarch64__)
    __asm__ volatile("isb; mrs %0, cntvct_el0" : "=r"(t));
#else
    __asm__ volatile("rdtime %0" : "=r"(t));
#endif
    return t;
}

/* The time counter's rate from the syspage, or 0 when it is not there. */
static inline uint64_t cycles_per_sec(void)
{
    if (_syspage_ptr && _syspage_ptr->qtime.entry_off)
        return SYSPAGE_ENTRY(qtime)->cycles_per_sec;
    return 0;
}

/* Counter delta to nanoseconds without a 128-bit divide (freestanding userland
 * has no __udivti3): whole seconds plus remainder keeps every multiply in
 * range. A rate of 0 leaves the ticks as they are.
 */
static inline uint64_t ticks_to_ns(uint64_t ticks, uint64_t rate)
{
    if (rate == 0)
        return ticks;
    return (ticks / rate) * 1000000000ULL +
           (ticks % rate) * 1000000000ULL / rate;
}

/* qsort order for uint64_t samples. */
static inline int cmp_u64(const void *a, const void *b)
{
    uint64_t av = *(const uint64_t *) a;
    uint64_t bv = *(const uint64_t *) b;

    return (av > bv) - (av < bv);
}

#endif
