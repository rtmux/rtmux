/*
 * timer-coupling - how far work on the shared timer wheel delays a timer that
 * fires on another hart.
 *
 * The wheel is one queue under one lock (timer_wheel_slock), and the boot hart
 * owns the hardware timer, so a timer armed from any hart is fired by the boot
 * hart's clock interrupt. Disarming the earliest timer walks every armed timer
 * (timer_recompute_deadline) with that lock held and interrupts off, so a
 * thread that disarms it in a loop can hold up the boot hart's clock interrupt
 * and every other hart's arm and expiry that needs the lock.
 *
 * Topology (four harts): a probe thread on cpu1 sleeps to absolute deadlines
 * and records how late each wake is; a disturber thread on cpu0 (the boot hart)
 * or on cpu2 arms a timer and disarms it in a loop; the controller on cpu3
 * loads the wheel with timers that never come due and orchestrates. The
 * disturber comes in four kinds. "early" arms the earliest timer of the wheel,
 * unless the probe's or a system timer is due sooner: a disarm rebuilds the
 * cached earliest deadline only when the timer it removes holds it, and an arm
 * earlier than the cached one moves the hardware deadline (from cpu2, a kick to
 * the boot hart). disturber_rounds counts rounds, not kicks. "late" arms a
 * timer behind all the others, so it takes and drops the wheel lock the same
 * number of times and walks nothing: it separates the cost of sharing the queue
 * from the cost of the walk. "lock" makes the same two kernel calls a round as
 * "late" but reads its timer without a buffer (__timer_info), which takes and
 * drops the process's timer table lock (vec_slock, a short lookup with
 * interrupts off) and touches no wheel state: it enters the kernel at least as
 * often as "late" without the arm and disarm path, so it separates working the
 * wheel from entering the kernel. It does not separate contention on the wheel
 * lock from the rest of that path (the copy-in, the deadline, the timer's own
 * lock and the queue insert and unlink), which "late" also runs. Every timer
 * here is on CLOCK_MONOTONIC; the time-of-day queue shares the wheel lock but
 * is not exercised. "spin" only burns its hart in user mode and calls nothing:
 * it separates all of them from the emulator's scheduling of the harts. Each
 * load is measured with no disturber, with each kind on cpu2, and with "late"
 * and "early" on the boot hart too. The no-disturber row at the lightest load
 * is the floor the others are read against.
 *
 * Latencies under TCG are emulation-dependent, so the figures are reported and
 * not gated; the instruction-count rows of icount-gate give the exact cost of
 * the walk. Run it on the instruction-count clock (EMU_ICOUNT=1, four harts) so
 * the guest's own work, not the host's scheduling, sets the figures.
 *
 * Output lines:
 *   timer-coupling: load=N disturb=KIND@WHO iterations=I period_ns=P
 *       min_ns=A avg_ns=B max_ns=C p99_ns=D disturber_rounds=R
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <sys/rtmux-core.h>
#include <sys/siginfo.h>

#include "../outcome.h"
#include "probe-util.h"

#define PROBE_CPU 1
#define BOOT_CPU 0
#define OTHER_CPU 2
#define CTRL_CPU 3
#define PROBE_PRIO 60
#define DISTURB_PRIO 50
#define ITERATIONS 400
#define PERIOD_NS 500000L
#define LOAD_MAX 1024
enum { KIND_EARLY, KIND_LATE, KIND_LOCK, KIND_SPIN };
#define NS ((uint64_t) 1000000000)
/* Sooner than any timer the system holds, so disarming it walks the wheel. */
#define EARLIEST_NS ((uint64_t) 100000)
/* Behind every loaded timer. */
#define LATEST_NS (7200 * NS)

static const int loads[] = {1, 16, 128, 1024};
#define NLOADS (sizeof loads / sizeof loads[0])

static int timer_ids[LOAD_MAX];
static int timer_loaded;
static uint64_t epoch;

static atomic_int disturb_stop;
static atomic_int disturb_ready;
static atomic_int setup_failed;
static atomic_ulong disturb_rounds;
static long samples[ITERATIONS];
static long probe_min, probe_max, probe_avg, probe_p99;

static int monotonic_ns(uint64_t *out)
{
    return __clock_time(CLOCK_MONOTONIC, NULL, out);
}

static int prio_then_pin(int priority, unsigned cpu)
{
    struct sched_param sp = {.sched_priority = priority};

    if (__sched_set(0, 0, SCHED_FIFO, &sp) == -1 || pin_to_cpu(cpu) == -1) {
        atomic_store(&setup_failed, 1);
        return -1;
    }
    return 0;
}

static int load_to(int n)
{
    struct sigevent ev;

    SIGEV_NONE_INIT(&ev);
    if (epoch == 0 && monotonic_ns(&epoch) == -1)
        return -1;
    while (timer_loaded < n) {
        struct _itimer it = {
            .nsec = epoch + 600 * NS + (uint64_t) timer_loaded * 1000000,
            .interval_nsec = 0};
        int id = __timer_create(CLOCK_MONOTONIC, &ev);

        if (id == -1)
            return -1;
        timer_ids[timer_loaded++] = id;
        if (__timer_settime((timer_t) id, TIMER_ABSTIME, &it, NULL) == -1)
            return -1;
    }
    return 0;
}

static void unload(void)
{
    while (timer_loaded > 0)
        (void) __timer_destroy((timer_t) timer_ids[--timer_loaded]);
}

/* Arm a timer and disarm it (KIND_LOCK: read it twice), over and over. */
static void *disturber(void *arg)
{
    unsigned cpu = (unsigned) (uintptr_t) arg & 0xff;
    int kind = (int) ((uintptr_t) arg >> 8);
    int late = kind == KIND_LATE;
    struct sigevent ev;
    struct _itimer on = {.nsec = late ? LATEST_NS : EARLIEST_NS,
                         .interval_nsec = 0};
    struct _itimer off = {.nsec = 0, .interval_nsec = 0};
    unsigned long rounds = 0;
    int id;

    if (prio_then_pin(DISTURB_PRIO, cpu) == -1)
        return NULL;
    SIGEV_NONE_INIT(&ev);
    id = __timer_create(CLOCK_MONOTONIC, &ev);
    if (id == -1) {
        atomic_store(&setup_failed, 1);
        return NULL;
    }
    atomic_store(&disturb_ready, 1);
    while (!atomic_load(&disturb_stop)) {
        if (kind == KIND_LOCK) {
            if (__timer_info(0, (timer_t) id, 0, NULL) == -1 ||
                __timer_info(0, (timer_t) id, 0, NULL) == -1) {
                atomic_store(&setup_failed, 1);
                break;
            }
        } else if (kind != KIND_SPIN) {
            if (__timer_settime((timer_t) id, 0, &on, NULL) == -1 ||
                __timer_settime((timer_t) id, 0, &off, NULL) == -1) {
                atomic_store(&setup_failed, 1);
                break;
            }
        }
        rounds++;
    }
    atomic_store(&disturb_rounds, rounds);
    (void) __timer_destroy((timer_t) id);
    return NULL;
}

static int cmp_long(const void *a, const void *b)
{
    long av = *(const long *) a, bv = *(const long *) b;

    return (av > bv) - (av < bv);
}

/* Sleep to absolute deadlines PERIOD_NS apart and record each wake's lateness.
 */
static void *prober(void *arg)
{
    uint64_t deadline, now;
    int64_t total = 0;

    (void) arg;
    if (prio_then_pin(PROBE_PRIO, PROBE_CPU) == -1)
        return NULL;
    if (monotonic_ns(&deadline) == -1) {
        atomic_store(&setup_failed, 1);
        return NULL;
    }
    for (int i = 0; i < ITERATIONS; i++) {
        long late;

        deadline += (uint64_t) PERIOD_NS;
        if (monotonic_ns(&now) == -1) {
            atomic_store(&setup_failed, 1);
            return NULL;
        }
        if (now < deadline) {
            struct timespec wait;
            uint64_t d = deadline - now;

            wait.tv_sec = (time_t) (d / NS);
            wait.tv_nsec = (long) (d % NS);
            if (nanosleep(&wait, NULL) != 0 && errno != EINTR) {
                atomic_store(&setup_failed, 1);
                return NULL;
            }
        }
        if (monotonic_ns(&now) == -1) {
            atomic_store(&setup_failed, 1);
            return NULL;
        }
        late = (long) (now - deadline);
        if (late < 0)
            late = 0;
        samples[i] = late;
        total += late;
    }
    qsort(samples, ITERATIONS, sizeof samples[0], cmp_long);
    probe_min = samples[0];
    probe_max = samples[ITERATIONS - 1];
    probe_avg = (long) (total / ITERATIONS);
    probe_p99 = samples[((ITERATIONS - 1) * 99) / 100];
    return NULL;
}

static int await(atomic_int *flag)
{
    for (int waited = 0; waited < 2000; waited += 5) {
        if (atomic_load(&setup_failed))
            return -1;
        if (atomic_load(flag))
            return 0;
        (void) sleep_ms(5);
    }
    return -1;
}

/* One scenario: who disturbs (BOOT_CPU, OTHER_CPU or -1 for nobody) and what it
 * does (KIND_*).
 */
static int run_case(int load, int who, int kind)
{
    pthread_t pt, dt;
    int made_d = 0;
    char name[24];

    if (who < 0)
        snprintf(name, sizeof name, "none");
    else
        snprintf(name, sizeof name, "%s@%s",
                 kind == KIND_SPIN   ? "spin"
                 : kind == KIND_LOCK ? "lock"
                 : kind == KIND_LATE ? "late"
                                     : "early",
                 who == BOOT_CPU ? "boot" : "cpu2");

    atomic_store(&disturb_stop, 0);
    atomic_store(&disturb_ready, 0);
    atomic_store(&disturb_rounds, 0);
    if (load_to(load) != 0)
        return -1;
    if (who >= 0) {
        uintptr_t arg = (uintptr_t) (((unsigned) who) | ((unsigned) kind << 8));

        if (pthread_create(&dt, NULL, disturber, (void *) arg) != EOK)
            return -1;
        made_d = 1;
        if (await(&disturb_ready) == -1)
            goto fail;
    }
    if (pthread_create(&pt, NULL, prober, NULL) != EOK)
        goto fail;
    pthread_join(pt, NULL);
    atomic_store(&disturb_stop, 1);
    if (made_d)
        pthread_join(dt, NULL);
    if (atomic_load(&setup_failed))
        return -1;
    printf("timer-coupling: load=%d disturb=%s iterations=%d period_ns=%ld "
           "min_ns=%ld avg_ns=%ld max_ns=%ld p99_ns=%ld disturber_rounds=%lu\n",
           load, name, ITERATIONS, PERIOD_NS, probe_min, probe_avg, probe_max,
           probe_p99, atomic_load(&disturb_rounds));
    fflush(stdout);
    return 0;
fail:
    atomic_store(&disturb_stop, 1);
    if (made_d)
        pthread_join(dt, NULL);
    return -1;
}

int main(void)
{
    static const struct {
        int who, kind;
    } cases[] = {{-1, KIND_EARLY},       {OTHER_CPU, KIND_SPIN},
                 {BOOT_CPU, KIND_LATE},  {OTHER_CPU, KIND_LATE},
                 {BOOT_CPU, KIND_EARLY}, {OTHER_CPU, KIND_EARLY},
                 {OTHER_CPU, KIND_LOCK}};

    if (pin_to_cpu(OTHER_CPU) == -1 || pin_to_cpu(CTRL_CPU) == -1) {
        printf("timer-coupling: SKIP needs at least 4 harts\n");
        return TC_EXIT_SKIP;
    }
    for (unsigned l = 0; l < NLOADS; l++) {
        for (unsigned w = 0; w < sizeof cases / sizeof cases[0]; w++) {
            if (run_case(loads[l], cases[w].who, cases[w].kind) != 0) {
                printf("timer-coupling: FAIL load=%d\n", loads[l]);
                unload();
                return EXIT_FAILURE;
            }
        }
    }
    unload();
    printf("timer-coupling: PASS\n");
    return EXIT_SUCCESS;
}
