/*
 * rtc-probe.h - shared goldfish-rtc alarm probe for the IRQ-latency fixtures.
 *
 * irq-notify and irq-latency both drive a real hardware IRQ from the QEMU virt
 * goldfish-rtc alarm.  This header holds the one copy of the RTC register
 * access and the attempt discipline, so the two fixtures cannot drift:
 *
 *   - the alarm delay of every attempt is drawn from a seeded generator,
 *     uniform in [1, 10] ms; the seed is printed (and can be replayed with
 *     --seed=N), so a fixed-phase artifact against the tick or the RTC cannot
 *     hide in a constant delay;
 *   - every wait carries a 1 s deadline (RTC_PROBE_DEADLINE_NS): a lost IRQ is
 *     a `timeout` outcome, never a hang.  The deadline is a one-shot
 *     __timer_timeout armed for the blocking state the caller waits in
 *     (RTMUX_TIMEOUT_RECEIVE for MsgReceive, RTMUX_TIMEOUT_INTR for
 *     interrupt_wait);
 *   - each attempt records the programmed alarm, the RTC read before and after
 *     arming, and the RTC read at wake, and yields exactly one outcome:
 *       ok       woke at or after the programmed alarm
 *       early    woke before the programmed alarm (a stale or spurious wake)
 *       timeout  the 1 s deadline expired with no wake
 *     An attempt is never retaken: a bad one is counted and reported.  A wait
 *     that fails for any other reason aborts the probe (rtc_probe_attempt
 *     returns -1) rather than inventing a fourth outcome;
 *   - the alarm and the asserted IRQ are cleared before each attempt, so one
 *     attempt cannot be satisfied by the leftovers of the previous one.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef RT_LATENCY_RTC_PROBE_H
#define RT_LATENCY_RTC_PROBE_H

#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <sys/rtmux-core.h>

/* goldfish-rtc register offsets (google,goldfish-rtc). All 32-bit. */
#define RTC_TIME_LOW 0x00        /* read latches the 64-bit time, returns low */
#define RTC_TIME_HIGH 0x04       /* read returns the latched high half */
#define RTC_ALARM_LOW 0x08       /* write sets low and arms the alarm */
#define RTC_ALARM_HIGH 0x0c      /* write sets the high half */
#define RTC_IRQ_ENABLED 0x10     /* write 1 to gate the alarm IRQ to the PLIC */
#define RTC_CLEAR_ALARM 0x14     /* write disarms a pending alarm */
#define RTC_ALARM_STATUS 0x18    /* read 1 while an armed alarm has not fired */
#define RTC_CLEAR_INTERRUPT 0x1c /* write lowers the asserted IRQ */

#define RTC_PROBE_DELAY_MIN_NS 1000000ULL       /* 1 ms */
#define RTC_PROBE_DELAY_MAX_NS 10000000ULL      /* 10 ms */
#define RTC_PROBE_DEADLINE_NS 1000000000ULL     /* 1 s on every wait */
#define RTC_PROBE_SUPPRESS_MIN_NS 1000000000ULL /* timeout window, 1.0 s */
#define RTC_PROBE_SUPPRESS_MAX_NS 1100000000ULL /* ... to 1.1 s after arm */
#define RTC_PROBE_MAX_ATTEMPTS 256

enum rtc_outcome { RTC_OUTCOME_OK, RTC_OUTCOME_EARLY, RTC_OUTCOME_TIMEOUT };

struct rtc_attempt {
    unsigned index;       /* attempt number within the probe, from 0 */
    int suppressed;       /* alarm programmed but its IRQ gated off */
    uint64_t delay_ns;    /* seeded delay: alarm - pre_arm */
    uint64_t alarm_ns;    /* programmed alarm, RTC ns */
    uint64_t pre_arm_ns;  /* RTC read before arming */
    uint64_t post_arm_ns; /* RTC read after arming */
    uint64_t wake_ns;     /* RTC read once the wait returned */
    uint32_t armed;       /* RTC_ALARM_STATUS at wake: 1 = alarm not yet fired */
    int level_mask;       /* level mask count once settled, -1 if not probed */
    enum rtc_outcome outcome;
};

struct rtc_probe {
    volatile unsigned char *base; /* mapped RTC MMIO */
    uint64_t seed;                /* printed, replayable with --seed=N */
    uint64_t rng;
    unsigned attempts;
    unsigned counts[3]; /* indexed by enum rtc_outcome */
};

/* Wait hooks supplied by the fixture.  prepare unmasks the vector (called with
 * the RTC alarm and IRQ already cleared, before the alarm is armed); wait must
 * block until the IRQ wakes the fixture and return 0, ETIMEDOUT if the deadline
 * it armed through rtc_probe_deadline() expired, or another errno on failure.
 * settle, if set, runs once the attempt's alarm and IRQ are cleared again and
 * returns the interrupt level's mask count, or -1.
 */
struct rtc_probe_ops {
    void (*prepare)(void *ctx);
    int (*wait)(void *ctx);
    int (*settle)(void *ctx);
};

static inline uint32_t rtc_rd(const struct rtc_probe *p, unsigned off)
{
    return *(volatile uint32_t *) (p->base + off);
}

static inline void rtc_wr(const struct rtc_probe *p, unsigned off, uint32_t v)
{
    *(volatile uint32_t *) (p->base + off) = v;
}

/* Read the 64-bit RTC time in nanoseconds.  Reading TIME_LOW latches the high
 * half, so the two reads see one consistent snapshot.
 */
static inline uint64_t rtc_now(const struct rtc_probe *p)
{
    uint32_t lo = rtc_rd(p, RTC_TIME_LOW);
    uint32_t hi = rtc_rd(p, RTC_TIME_HIGH);

    return ((uint64_t) hi << 32) | lo;
}

/* Program the alarm.  Write HIGH first, then LOW arms.  With enable_irq == 0
 * the alarm still runs but its IRQ is never gated to the PLIC (the line is
 * disabled before the alarm is written, so there is no window for it to fire).
 */
static inline void rtc_arm(const struct rtc_probe *p,
                           uint64_t when,
                           int enable_irq)
{
    rtc_wr(p, RTC_IRQ_ENABLED, enable_irq ? 1 : 0);
    rtc_wr(p, RTC_ALARM_HIGH, (uint32_t) (when >> 32));
    rtc_wr(p, RTC_ALARM_LOW, (uint32_t) when);
}

/* Lower an asserted IRQ. */
static inline void rtc_clear(const struct rtc_probe *p)
{
    rtc_wr(p, RTC_CLEAR_INTERRUPT, 1);
}

/* Disarm any pending alarm and lower any asserted IRQ, so a stale alarm cannot
 * fire the instant an attach path unmasks.
 */
static inline void rtc_reset(const struct rtc_probe *p)
{
    rtc_wr(p, RTC_IRQ_ENABLED, 0);
    rtc_wr(p, RTC_CLEAR_ALARM, 1);
    rtc_wr(p, RTC_CLEAR_INTERRUPT, 1);
}

static inline uint64_t rtc_probe_mono_ns(void)
{
    struct timespec ts;

    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0)
        return 0;
    return (uint64_t) ts.tv_sec * 1000000000ULL + (uint64_t) ts.tv_nsec;
}

/* Arm the 1 s deadline for the next blocking call in `state_flag`
 * (RTMUX_TIMEOUT_RECEIVE / RTMUX_TIMEOUT_INTR).  One-shot: the kernel drops it
 * when that call returns, blocked or not.  Returns 0, or -1 with errno set.
 */
static inline int rtc_probe_deadline(int state_flag)
{
    uint64_t ns = RTC_PROBE_DEADLINE_NS;

    return __timer_timeout(CLOCK_MONOTONIC, state_flag, NULL, &ns, NULL);
}

/* Shared hooks for the dedicated-IST wait (interrupt_attach_thread +
 * interrupt_wait), used by both fixtures.  ctx is a struct rtc_irq_ctx.
 */
struct rtc_irq_ctx {
    int vector, id;
};

static inline void rtc_irq_prepare(void *ctx)
{
    struct rtc_irq_ctx *c = ctx;

    (void) __interrupt_unmask(c->vector, c->id);
}

/* The level's mask count, read by masking once more and unmasking again; the
 * pair leaves the count where it was.  Once a fire has been taken the dispatch
 * has masked the level, so an attempt that woke on its IRQ reads 1 here; 0
 * means the wake came before the dispatch masked the level.
 */
static inline int rtc_irq_settle(void *ctx)
{
    struct rtc_irq_ctx *c = ctx;
    int n = __interrupt_mask(c->vector, c->id);

    if (n == -1)
        return -1;
    (void) __interrupt_unmask(c->vector, c->id);
    return n - 1;
}

static inline int rtc_ist_wait(void *ctx)
{
    (void) ctx;
    if (rtc_probe_deadline(RTMUX_TIMEOUT_INTR) == -1)
        return errno;
    if (interrupt_wait(0, NULL) == -1)
        return errno ? errno : EIO;
    return 0;
}

static inline uint64_t rtc_probe_next(struct rtc_probe *p)
{
    /* xorshift64*: never zero-state, period 2^64-1. */
    uint64_t x = p->rng;

    x ^= x >> 12;
    x ^= x << 25;
    x ^= x >> 27;
    p->rng = x;
    return x * 0x2545f4914f6cdd1dULL;
}

/* Seed from the caller (--seed=N) or, when seed_in is 0, from the monotonic and
 * RTC clocks.  Prints the seed so any run can be replayed.
 */
static inline void rtc_probe_init(struct rtc_probe *p,
                                  volatile unsigned char *base,
                                  uint64_t seed_in,
                                  const char *tag)
{
    memset(p, 0, sizeof *p);
    p->base = base;
    p->seed = seed_in ? seed_in : (rtc_probe_mono_ns() ^ rtc_now(p) ^ 1ULL);
    p->rng = p->seed ? p->seed : 1ULL;
    printf("%s: seed=%llu delay_ns=[%llu,%llu] deadline_ns=%llu\n", tag,
           (unsigned long long) p->seed,
           (unsigned long long) RTC_PROBE_DELAY_MIN_NS,
           (unsigned long long) RTC_PROBE_DELAY_MAX_NS,
           (unsigned long long) RTC_PROBE_DEADLINE_NS);
}

/* Uniform draw in [1, 10] ms. */
static inline uint64_t rtc_probe_delay(struct rtc_probe *p)
{
    uint64_t span = RTC_PROBE_DELAY_MAX_NS - RTC_PROBE_DELAY_MIN_NS + 1;

    return RTC_PROBE_DELAY_MIN_NS + rtc_probe_next(p) % span;
}

static inline const char *rtc_outcome_name(enum rtc_outcome o)
{
    return o == RTC_OUTCOME_OK      ? "ok"
           : o == RTC_OUTCOME_EARLY ? "early"
                                    : "timeout";
}

/* Run one attempt and fill *a.  Returns 0 with exactly one outcome recorded, or
 * -1 (errno set, message printed) if the wait failed for a reason other than the
 * deadline, in which case nothing is counted and the caller must abort.
 * suppress != 0 programs the alarm with its IRQ gated off, so the attempt must
 * end in the deadline.
 */
static inline int rtc_probe_attempt(struct rtc_probe *p,
                                    const struct rtc_probe_ops *ops,
                                    void *ctx,
                                    int suppress,
                                    const char *tag,
                                    const char *path,
                                    struct rtc_attempt *a)
{
    int rc;

    memset(a, 0, sizeof *a);
    a->index = p->attempts;
    a->suppressed = suppress;
    a->level_mask = -1;

    /* Alarm and IRQ cleared first, then the vector unmasked, then armed. */
    rtc_reset(p);
    ops->prepare(ctx);

    a->delay_ns = rtc_probe_delay(p);
    a->pre_arm_ns = rtc_now(p);
    a->alarm_ns = a->pre_arm_ns + a->delay_ns;
    rtc_arm(p, a->alarm_ns, !suppress);
    a->post_arm_ns = rtc_now(p);

    rc = ops->wait(ctx);
    a->wake_ns = rtc_now(p);
    a->armed = rtc_rd(p, RTC_ALARM_STATUS);

    if (rc == 0)
        a->outcome =
            a->wake_ns >= a->alarm_ns ? RTC_OUTCOME_OK : RTC_OUTCOME_EARLY;
    else if (rc == ETIMEDOUT)
        a->outcome = RTC_OUTCOME_TIMEOUT;
    else {
        fprintf(stderr, "%s: FAIL %s attempt %u: wait: %s\n", tag, path,
                a->index, strerror(rc));
        rtc_reset(p);
        errno = rc;
        return -1;
    }
    /* Leave nothing armed or asserted for whatever runs next. */
    rtc_reset(p);
    if (ops->settle)
        a->level_mask = ops->settle(ctx);

    p->attempts++;
    p->counts[a->outcome]++;
    printf("%s: attempt path=%s n=%u delay_ns=%llu alarm=%llu pre=%llu "
           "post=%llu wake=%llu outcome=%s%s lat_ns=%lld elapsed_ns=%llu "
           "armed=%u mask=%d\n",
           tag, path, a->index, (unsigned long long) a->delay_ns,
           (unsigned long long) a->alarm_ns,
           (unsigned long long) a->pre_arm_ns,
           (unsigned long long) a->post_arm_ns,
           (unsigned long long) a->wake_ns, rtc_outcome_name(a->outcome),
           suppress ? " suppressed" : "",
           (long long) (a->wake_ns - a->alarm_ns),
           (unsigned long long) (a->wake_ns - a->post_arm_ns), a->armed,
           a->level_mask);
    return 0;
}

/* Median and maximum of n recorded ok latencies (wake - alarm). */
static inline void rtc_probe_stats(const uint64_t *lat,
                                   unsigned n,
                                   uint64_t *p50,
                                   uint64_t *max)
{
    uint64_t s[RTC_PROBE_MAX_ATTEMPTS];
    unsigned i, j;

    *p50 = *max = 0;
    if (n == 0 || n > RTC_PROBE_MAX_ATTEMPTS)
        return;
    for (i = 0; i < n; i++) {
        uint64_t v = lat[i];

        for (j = i; j > 0 && s[j - 1] > v; j--)
            s[j] = s[j - 1];
        s[j] = v;
    }
    *p50 = s[n / 2];
    *max = s[n - 1];
}

#endif /* RT_LATENCY_RTC_PROBE_H */
