/*
 * Host-side test for the tick/ns multiply-and-shift conversions.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <core/timebase.h>

typedef unsigned __int128 u128;

static const uint64_t freqs[] = {1000000,  3000000,  4000000,  10000000,
                                 24000000, 27000000, 50000000, 2000000000};
static const uint64_t deltas[] = {0, 1, 2, 1000, (uint64_t) 1 << 63,
                                  UINT64_MAX};

static u128 exact_ns_floor(u128 ticks, uint64_t f)
{
    return ticks * TIMEBASE_NS_PER_SEC / f;
}

static void test_ticks_to_ns(void)
{
    for (size_t i = 0; i < sizeof(freqs) / sizeof(freqs[0]); i++) {
        uint64_t f = freqs[i];
        struct timebase tb;

        timebase_init(&tb, f);
        /* Every tick count up to one hour, in a stride that is coprime to f
         * so the remainders vary, plus the ends.
         */
        uint64_t hour = 3600 * f;
        double worst = 0;
        for (uint64_t t = 1; t <= hour; t += hour / 99991 + 1) {
            uint64_t got = timebase_scale(t, tb.ns_mult, tb.ns_pre);
            u128 want = exact_ns_floor(t, f);
            u128 diff = got > want ? got - want : want - got;
            double ppm = (double) diff / (double) want * 1e6;

            assert(diff <= 1);
            if (ppm > worst)
                worst = ppm;
        }
        assert(worst < 1.0);
        /* Whole seconds are exact for every frequency tested. */
        assert(timebase_scale(hour, tb.ns_mult, tb.ns_pre) ==
               3600 * TIMEBASE_NS_PER_SEC);
        printf("  %10llu Hz: ticks_to_ns worst error %.6f ppm\n",
               (unsigned long long) f, worst);
    }
}

static uint64_t rng_state = 88172645463325252ULL;

static uint64_t rng(void)
{
    rng_state ^= rng_state << 13;
    rng_state ^= rng_state >> 7;
    rng_state ^= rng_state << 17;
    return rng_state;
}

static void test_ns_to_ticks(void)
{
    for (size_t i = 0; i < sizeof(freqs) / sizeof(freqs[0]); i++) {
        uint64_t f = freqs[i];
        struct timebase tb;

        timebase_init(&tb, f);
        for (size_t d = 0; d < sizeof(deltas) / sizeof(deltas[0]); d++) {
            u128 num = (u128) deltas[d] * f;
            u128 down = num / TIMEBASE_NS_PER_SEC;
            u128 up = (num + TIMEBASE_NS_PER_SEC - 1) / TIMEBASE_NS_PER_SEC;
            uint64_t gd = timebase_scale(deltas[d], tb.cyc_mult,
                                               tb.cyc_pre);
            uint64_t gu = timebase_ns_to_ticks_up(deltas[d], tb.cyc_mult,
                                                  tb.cyc_pre, f);

            if (up >> 64) {
                /* Saturates, never wraps to a small value. */
                assert(gu == UINT64_MAX);
                assert(gd == UINT64_MAX || (u128) gd + 2 >= down);
                continue;
            }
            /* The round-up is exact; the round-down is at most one tick
             * early.
             */
            assert((u128) gu == up);
            assert((u128) gd + 1 >= down && (u128) gd <= down);
            if (deltas[d] == 0)
                assert(gu == 0 && gd == 0);
            if (deltas[d] == 1)
                assert(gu >= 1);
        }
        /* Random deltas over the whole range, with the exact ceiling as the
         * reference: a timer must never fire early, nor a tick late.
         */
        for (int n = 0; n < 200000; n++) {
            uint64_t ns = rng() >> (rng() % 64);
            u128 num = (u128) ns * f;
            u128 up = (num + TIMEBASE_NS_PER_SEC - 1) / TIMEBASE_NS_PER_SEC;
            uint64_t gu = timebase_ns_to_ticks_up(ns, tb.cyc_mult, tb.cyc_pre,
                                                  f);

            if (up >> 64)
                assert(gu == UINT64_MAX);
            else
                assert((u128) gu == up);
        }
        /* Exact multiples of the tick period round up to themselves: one
         * millisecond, one second and one hour whenever they are whole ticks.
         */
        for (uint64_t sec = 1; sec <= 3600; sec *= 60) {
            uint64_t ns = sec * TIMEBASE_NS_PER_SEC;

            assert(timebase_ns_to_ticks_up(ns, tb.cyc_mult, tb.cyc_pre, f) ==
                   sec * f);
        }
        if (f % 1000 == 0)
            assert(timebase_ns_to_ticks_up(1000000, tb.cyc_mult, tb.cyc_pre,
                                           f) == f / 1000);
    }
}

/* Past about 2^34 ns the truncated multiplier alone can be a tick short of the
 * ceiling: the verified round-up must still reach it exactly.
 */
static void test_round_up_large(void)
{
    uint64_t f = 24000000;
    struct timebase tb;

    timebase_init(&tb, f);
    for (int n = 0; n < 200000; n++) {
        uint64_t ns = ((uint64_t) 1 << 36) + rng() % ((uint64_t) 1 << 60);
        u128 up = ((u128) ns * f + TIMEBASE_NS_PER_SEC - 1) /
                  TIMEBASE_NS_PER_SEC;

        assert((u128) timebase_ns_to_ticks_up(ns, tb.cyc_mult, tb.cyc_pre,
                                              f) == up);
    }
}

static void test_saturation(void)
{
    struct timebase tb;

    /* 1 MHz: UINT64_MAX ticks overflows 64 bits of ns. */
    timebase_init(&tb, 1000000);
    assert(timebase_scale(UINT64_MAX, tb.ns_mult, tb.ns_pre) ==
           UINT64_MAX);
    assert(timebase_scale((uint64_t) 1 << 63, tb.ns_mult, tb.ns_pre) ==
           UINT64_MAX);
    /* Just under the saturation point at 1 MHz: 2^64 / 1000 ticks. */
    assert(timebase_scale(UINT64_MAX / 1000, tb.ns_mult, tb.ns_pre) >=
           UINT64_MAX - 2000);
    assert(timebase_deadline(10, 5) == 15);
    assert(timebase_deadline(UINT64_MAX - 1, 5) == UINT64_MAX);
    assert(timebase_deadline(0, UINT64_MAX) == UINT64_MAX);
}

static void test_resolution(void)
{
    struct timebase tb;

    timebase_init(&tb, 1000000);
    assert(tb.res_ns == 1000);
    timebase_init(&tb, 10000000);
    assert(tb.res_ns == 100);
    timebase_init(&tb, 24000000);
    assert(tb.res_ns == 42); /* 41.67 ns, rounded */
    timebase_init(&tb, 2000000000);
    assert(tb.res_ns == 1); /* 0.5 ns is never reported as zero */
    timebase_init(&tb, 0);
    assert(tb.res_ns == 1 && tb.ns_mult == 0 && tb.cyc_mult == 0);
}

int main(void)
{
    test_ticks_to_ns();
    test_ns_to_ticks();
    test_round_up_large();
    test_saturation();
    test_resolution();
    puts("timebase: ok");
    return 0;
}
