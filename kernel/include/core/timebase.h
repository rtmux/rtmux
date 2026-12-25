/*
 * Timebase conversion: counter ticks to nanoseconds and back.
 *
 * Each direction is a pre-shift and a multiplier computed once from the counter
 * frequency: result = ((value << pre) * mult) >> 64, one shift and one
 * high-half multiply. The multiplier is the conversion factor scaled by 2^(64 -
 * pre), so ticks to ns carries 64 significant bits and ns to ticks 57 bits at
 * 10 MHz and 34 at 1 Hz: a relative error far below 1 ppm for any frequency
 * from 1 Hz to beyond 4 GHz, unlike an integer ns-per-tick, which is off by
 * 1.6% at 24 MHz and zero above 1 GHz. Pure arithmetic with no kernel
 * dependencies, so a host test links it.
 */
#ifndef TIMEBASE_H
#define TIMEBASE_H

#include <stdint.h>

#define TIMEBASE_NS_PER_SEC 1000000000ULL

typedef unsigned __int128 timebase_u128_t;

struct timebase {
    uint64_t ns_mult;  /* ticks to ns */
    uint64_t cyc_mult; /* ns to ticks */
    unsigned ns_pre;   /* left shift of the ticks before the multiply */
    unsigned cyc_pre;  /* left shift of the ns before the multiply */
    uint64_t res_ns;   /* one tick in ns, rounded, at least 1 */
};

/* n / d by shift-and-subtract: the freestanding kernel has no libgcc, hence no
 * 128-bit divide. Boot-time only.
 */
static inline timebase_u128_t timebase_div(timebase_u128_t n, uint64_t d)
{
    timebase_u128_t q = 0, r = 0;
    int i;

    for (i = 127; i >= 0; i--) {
        r = (r << 1) | ((n >> i) & 1);
        if (r >= d) {
            r -= d;
            q |= (timebase_u128_t) 1 << i;
        }
    }
    return q;
}

/* The factor num / den as a pre-shift and a 64-bit multiplier: the smallest pre
 * with num / den < 2^pre (0 if the factor is below 1), and a multiplier of num
 * / den * 2^(64 - pre), rounded to nearest (down != 0: truncated).
 */
static inline unsigned timebase_pick(uint64_t num,
                                     uint64_t den,
                                     int down,
                                     uint64_t *mult)
{
    unsigned pre = 0;
    timebase_u128_t q;

    while (pre < 63 && num >= ((timebase_u128_t) den << pre))
        pre++;
    q = timebase_div(
        ((timebase_u128_t) num << (64 - pre)) + (down ? 0 : den / 2), den);
    /* num / den == 2^pre only for pre == 63 and rounding up: clamp. */
    *mult = (q >> 64) ? UINT64_MAX : (uint64_t) q;
    return pre;
}

/* freq is the counter rate in Hz; zero leaves every conversion at zero. */
static inline void timebase_init(struct timebase *tb, uint64_t freq)
{
    tb->ns_mult = tb->cyc_mult = 0;
    tb->ns_pre = tb->cyc_pre = 0;
    tb->res_ns = 1;
    if (!freq)
        return;
    tb->ns_pre = timebase_pick(TIMEBASE_NS_PER_SEC, freq, 0, &tb->ns_mult);
    tb->cyc_pre = timebase_pick(freq, TIMEBASE_NS_PER_SEC, 1, &tb->cyc_mult);
    tb->res_ns = (TIMEBASE_NS_PER_SEC + freq / 2) / freq;
    if (!tb->res_ns)
        tb->res_ns = 1;
}

/* value * factor, rounded down, for a pre-shift and multiplier from
 * timebase_pick(); saturates at UINT64_MAX. Ticks to ns, or ns to ticks: with
 * the truncated ns-to-ticks multiplier the result can fall short of the exact
 * quotient by about v / 2^(64 - pre), a tick or two at most.
 */
static inline uint64_t timebase_scale(uint64_t v, uint64_t mult, unsigned pre)
{
    timebase_u128_t p;

    if (!pre || !(v >> (64 - pre)))
        return (uint64_t) (((timebase_u128_t) (v << pre) * mult) >> 64);
    /* v << pre needs more than 64 bits: scale the full product. */
    p = (timebase_u128_t) v * mult;
    return p >> (128 - pre) ? UINT64_MAX : (uint64_t) (p >> (64 - pre));
}

/* timebase_scale() without the overflow test, for the hot read of a clock: v
 * must be below 2^(64 - pre): at least 140 years of ticks at any rate up to 4
 * GHz (450 at 10 MHz); the caller counts from a base taken at boot.
 */
static inline uint64_t timebase_scale_fast(uint64_t v,
                                           uint64_t mult,
                                           unsigned pre)
{
    return (uint64_t) (((timebase_u128_t) (v << pre) * mult) >> 64);
}

/* ns to ticks, rounded up: the smallest tick count whose span is at least ns,
 * so a timer armed with it never fires early. The multiplier is truncated, so
 * the estimate can fall short of the exact quotient; the estimate is therefore
 * raised until it is verified against the exact product, ticks * 1e9 >= ns *
 * freq, in 128 bits. This keeps an exact multiple of the tick period at exactly
 * that many ticks. Saturates at UINT64_MAX; a caller adds the result to a
 * counter with timebase_deadline(). freq must be nonzero.
 */
static inline uint64_t timebase_ns_to_ticks_up(uint64_t ns,
                                               uint64_t mult,
                                               unsigned pre,
                                               uint64_t freq)
{
    uint64_t t = timebase_scale(ns, mult, pre);
    timebase_u128_t need = (timebase_u128_t) ns * freq;

    while (t != UINT64_MAX &&
           (timebase_u128_t) t * TIMEBASE_NS_PER_SEC < need) {
        t++;
#ifdef __clang__
        /* Keep Clang from replacing this loop with a call to __udivti3. */
        __asm__ volatile("" : "+r"(t));
#endif
    }
    return t;
}

/* now + delta, saturating instead of wrapping: a deadline past 2^64 ticks is
 * centuries away and is left at the furthest the comparator can hold.
 */
static inline uint64_t timebase_deadline(uint64_t now, uint64_t delta)
{
    return delta > UINT64_MAX - now ? UINT64_MAX : now + delta;
}

#endif /* TIMEBASE_H */
