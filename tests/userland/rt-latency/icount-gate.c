/*
 * icount-gate - repeatable instruction counts for named kernel paths.
 *
 * Wall-clock latency on a shared host is not repeatable, but a one-hart guest
 * on QEMU's instruction-count clock (EMU_ICOUNT, which puts
 * rtmux.icount=<shift> on the boot line and lets the kernel expose the
 * retired-instruction counter to user mode) retires the same instructions every
 * time it runs the same path. This probe turns that into a gate in two parts.
 *
 * Calibration decides whether the counter can be trusted at all. It rejects a
 * boot that did not ask for the instruction-count clock, a guest with more than
 * one hart, a counter that is not exact (an empty bracket must cost the same
 * every time, and a loop of known length must cost its length), and a clock
 * shift that disagrees with the time counter. It also reports the cost of the
 * empty bracket, which every row subtracts.
 *
 * The rows are named kernel paths: a null kernel call, a same-priority yield
 * round trip (two context switches), a direct message round trip (send, receive
 * and reply between two threads), the same with a server below the client
 * (priority donation), a notification sent and taken off again, a contended
 * mutex handed over between two threads, a message long enough to be copied in
 * steps, messages of three sizes, a server that reads and writes its blocked
 * client, a timed semaphore wait satisfied before its timeout with 1 and with
 * 256 far-future timers armed (which must cost the same), a thread created and
 * joined, from its creation to its reap, the first FP instruction of a new
 * thread, a signal the probe sends itself through roottask, one the calling
 * thread sends itself within libc, the semaphore round
 * trip on a sync chain another waiter shares, the map and the unmap of 256 KiB
 * of anonymous memory, the map and unmap of a page by a process that keeps 32
 * others, a round trip to a server in another process, the timer
 * wheel's walks (disarm, sorted insert, an insert into one slot of 1024), and
 * the three interrupts-off segments of a clock interrupt's timer expiry, which
 * the kernel counts itself, for a burst of 51 fires and for a full rotation of
 * the wheel. Each is
 * measured up to forty times, and a row is reported only when at least ten
 * samples give its lowest count. A timer interrupt that lands in a bracket only
 * adds instructions, so such a sample is higher and is discarded; extra work on
 * the path raises the lowest count itself and fails the baseline. The lowest
 * count is the warm path: work that runs in only some samples, with warm-up and
 * state otherwise the same, is not seen, and a row that needs that is not gated
 * here. The IPC and yield brackets span a blocked endpoint, so they include the
 * peer's executed segment; the report names that. The counter reads
 * instructions on QEMU 11 and 2^shift times that on QEMU 8.2; calibration finds
 * which and reports every count in instructions.
 *
 * Output lines, parsed by scripts/qemu-regress.sh:
 *   icount-gate: calibration key value
 *   icount-gate: row NAME count N samples 10 identical
 *
 * After the gated rows it runs the rows whose server receives again, once with
 * the server's receive made to fail and once with the send that stops the
 * server made to fail, and each must end with the failure named, so a row that
 * would leave a thread blocked until the run's timeout is caught.
 *
 * Before those it spawns and waits for two programs that differ only in 8 MiB
 * of bss they never touch (spawn-bss-0 and spawn-bss-8m), and reports each
 * spawn's lowest count, how many samples give it and the median as an info
 * line: a spawn's count does not repeat closely enough to be gated.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <fcntl.h>
#include <mqueue.h>
#include <pthread.h>
#include <sched.h>
#include <semaphore.h>
#include <signal.h>
#include <spawn.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/mman.h>
#include <sys/procmsg.h>
#include <sys/rtmux-core.h>
#include <sys/syspage.h>
#include <sys/wait.h>

#include "../outcome.h"

#define SAMPLES 10   /* samples that must agree on the lowest count */
#define ATTEMPTS 40  /* samples taken at most; the rest are discarded */
#define WARMUP 16
#define PROBE_PRIO 40
#define SERVER_PRIO 41
#define LOOP_SHORT 100
#define LOOP_LONG 10000
/* mtime ticks per second of the virt machine's timebase */
#define TIMEBASE_HZ 10000000ULL

static inline uint64_t rd_instret(void)
{
    uint64_t t;

    __asm__ volatile("rdinstret %0" : "=r"(t)::"memory");
    return t;
}

static inline uint64_t rd_time(void)
{
    uint64_t t;

    __asm__ volatile("rdtime %0" : "=r"(t)::"memory");
    return t;
}

/* A loop of exactly 1 + 2n instructions: one mv, then n times addi and bnez. The
 * count is an operand, so the compiler loads it before the bracket and the
 * bracket holds no length-dependent setup.
 */
static inline void known_loop(unsigned long n)
{
    unsigned long c;

    __asm__ volatile(
        "   mv %0, %1\n"
        "1: addi %0, %0, -1\n"
        "   bnez %0, 1b\n"
        : "=&r"(c)
        : "r"(n)
        : "memory");
}

/* The null kernel call: slot 0 of the call table, which does nothing. */
static inline long null_kcall(void)
{
    register long a7 __asm__("a7") = 0;
    register long a0 __asm__("a0");

    __asm__ volatile("ecall" : "=r"(a0) : "r"(a7) : "memory");
    return a0;
}

/* Wait for the clock reading to change, so each sample starts from a reading
 * of its own. It does not wait for a scheduler tick: the clock has nanosecond
 * resolution, so this returns after a few counter steps. The wait is not part
 * of any bracket.
 */
static void sync_to_tick(void)
{
    struct timespec a, b;

    clock_gettime(CLOCK_MONOTONIC, &a);
    do {
        clock_gettime(CLOCK_MONOTONIC, &b);
    } while (a.tv_sec == b.tv_sec && a.tv_nsec == b.tv_nsec);
}

/* The kernel's timer wheel (kernel/time/timer-core.c) has four slots per clock
 * base and puts a deadline in the slot its nanosecond bits from downshift up
 * name, where downshift is the bit length of the clock period. So where a
 * deadline lands, and with it the walk a timer row times, follows the
 * deadline's place in a period of four slots. A deadline taken from "now" moves
 * through that period with the boot time, which every change to the image
 * moves: the timer rows below fix their deadlines in the period, and start the
 * deadlines they take from "now" at one place in it.
 */
#define WHEEL_SLOTS 4
#define TIMER_NS ((uint64_t) 1000000000)
#define WHEEL_SYNC_WINDOW_NS ((uint64_t) 20000)
#define WHEEL_SYNC_READS_MAX 1000000

static uint64_t wheel_slot_ns; /* 0 until wheel_init */
static int wheel_warming;      /* set while a row warms up (see wheel_sync) */

static int wheel_init(void)
{
    struct timespec res;
    uint64_t inc;
    unsigned shift = 0;

    if (clock_getres(CLOCK_MONOTONIC, &res) != 0)
        return -1;
    inc = timespec2nsec(&res);
    if (inc == 0)
        return -1;
    do {
        ++shift;
        inc >>= 1;
    } while (inc != 0);
    wheel_slot_ns = (uint64_t) 1 << shift;
    return 0;
}

static uint64_t wheel_period_ns(void)
{
    return wheel_slot_ns * WHEEL_SLOTS;
}

/* The first multiple of the wheel's period at or after ns. */
static uint64_t wheel_period_up(uint64_t ns)
{
    uint64_t period = wheel_period_ns();

    return (ns + period - 1) / period * period;
}

/* Wait until clock id reads a time `after_ns` before the middle of a period's
 * first slot, so that a deadline after_ns from the reading lands in that slot's
 * middle on every boot, and give that reading in *now. The wait is outside
 * every bracket.
 */
static int wheel_sync(clockid_t id, uint64_t after_ns, uint64_t *now)
{
    uint64_t period = wheel_period_ns();
    uint64_t at = (period + wheel_slot_ns / 2 - after_ns % period) % period;

    /* The wait costs up to a period of guest time per sample, and the rows that
     * read the wheel's walk run before the system's own timers settle a few
     * seconds into the boot (docs/rt-budgets.md), so warmup, which keeps no
     * sample, does not wait.
     */
    if (wheel_warming)
        return __clock_time(id, NULL, now) == -1 ? -1 : 0;

    /* A clock that stopped, or that steps past the window every time, fails the
     * row after this many reads instead of hanging the probe.
     */
    for (int reads = 0; reads < WHEEL_SYNC_READS_MAX; reads++) {
        uint64_t phase;

        if (__clock_time(id, NULL, now) == -1) {
            printf("icount-gate: FAIL clock read: %s\n", strerror(errno));
            return -1;
        }
        phase = *now % period;
        if (phase >= at && phase - at < WHEEL_SYNC_WINDOW_NS)
            return 0;
    }
    printf("icount-gate: FAIL the clock never read the wheel phase\n");
    return -1;
}

/* Read the shift from rtmux.icount=<shift> on the boot line; -1 if absent. */
static int cmdline_icount_shift(void)
{
    static const char key[] = "rtmux.icount=";
    char buf[512];
    const char *p;
    FILE *f = fopen("/sys/cmdline", "r");

    if (!f)
        return -1;
    p = fgets(buf, (int) sizeof buf, f);
    fclose(f);
    if (!p)
        return -1;
    for (p = buf; (p = strstr(p, key)) != NULL; p += sizeof key - 1) {
        if ((p == buf || p[-1] == ' ') && p[sizeof key - 1] >= '0' &&
            p[sizeof key - 1] <= '9')
            return atoi(p + sizeof key - 1);
    }
    return -1;
}

/* Whether at least SAMPLES of the n samples give the lowest count, which is
 * stored in *low. An interrupt that lands in a bracket only adds instructions,
 * so a disturbed sample is higher than the rest and is discarded; extra work on
 * the path raises every sample, and with it the lowest count the baseline is
 * compared with.
 */
static int settled(const uint64_t *v, int n, uint64_t *low)
{
    int same = 0;

    *low = v[0];
    for (int i = 1; i < n; i++)
        if (v[i] < *low)
            *low = v[i];
    for (int i = 0; i < n; i++)
        same += v[i] == *low;
    return same >= SAMPLES;
}

static void print_samples(const char *what, const uint64_t *v, int n)
{
    printf("icount-gate: %s samples:", what);
    for (int i = 0; i < n; i++)
        printf(" %llu", (unsigned long long) v[i]);
    printf("\n");
}

static uint64_t empty_cost; /* raw counter units, as read */
/* Counter units per retired instruction. QEMU 11 counts instructions; QEMU 8.2
 * counts the instruction-count clock's nanoseconds, 2^shift for each. Found in
 * calibration, which accepts only 1 or 2^shift; every count printed is in
 * instructions, and a raw difference that is not a multiple of it is refused.
 */
static uint64_t scale = 1;
static int scale_inexact;

/* The instructions between two reads, less the empty bracket. */
static uint64_t net_count(uint64_t t0, uint64_t t1)
{
    uint64_t raw = t1 - t0 - empty_cost;

    if (raw % scale)
        scale_inexact = 1;
    return raw / scale;
}

/* Run body under a bracket up to ATTEMPTS times, each started after
 * sync_to_tick, and return 0 with the lowest net count in *out when at least
 * SAMPLES samples give it. Samples above it were disturbed and are reported.
 */
#define MEASURE_ROW(name, body, outp)                                       \
    ({                                                                      \
        uint64_t v_[ATTEMPTS], low_;                                        \
        for (int w_ = 0; w_ < WARMUP; w_++) {                               \
            body;                                                           \
        }                                                                   \
        for (int s_ = 0; s_ < ATTEMPTS; s_++) {                             \
            sync_to_tick();                                                 \
            uint64_t t0_ = rd_instret();                                    \
            body;                                                           \
            uint64_t t1_ = rd_instret();                                    \
            v_[s_] = net_count(t0_, t1_);                                   \
        }                                                                   \
        int same_ = settled(v_, ATTEMPTS, &low_) && !scale_inexact &&       \
                    low_ != UINT64_MAX;                                     \
        if (!same_)                                                         \
            print_samples(name, v_, ATTEMPTS);                              \
        *(outp) = low_;                                                     \
        same_ ? 0 : -1;                                                     \
    })

/* MEASURE_ROW with a setup statement run before each sample's first counter
 * read, for a path that needs state put back between samples (an armed timer
 * the body disarms). The setup is never inside the bracket. A sample that
 * counts no more than `floor` is dropped: it ran a path that cannot be the one
 * measured (a disarm that found its timer not the earliest), and the samples
 * left are judged as usual. A floor of 0 keeps every sample.
 */
#define MEASURE_ROW_PRE(name, pre, body, floor, outp)                       \
    ({                                                                      \
        uint64_t v_[ATTEMPTS], low_;                                        \
        wheel_warming = 1;                                                  \
        for (int w_ = 0; w_ < WARMUP; w_++) {                               \
            pre;                                                            \
            body;                                                           \
        }                                                                   \
        wheel_warming = 0;                                                  \
        for (int s_ = 0; s_ < ATTEMPTS; s_++) {                             \
            sync_to_tick();                                                 \
            pre;                                                            \
            uint64_t t0_ = rd_instret();                                    \
            body;                                                           \
            uint64_t t1_ = rd_instret();                                    \
            v_[s_] = net_count(t0_, t1_);                                   \
            if (v_[s_] <= (floor))                                          \
                v_[s_] = UINT64_MAX;                                        \
        }                                                                   \
        int same_ = settled(v_, ATTEMPTS, &low_) && !scale_inexact &&       \
                    low_ != UINT64_MAX;                                     \
        if (!same_)                                                         \
            print_samples(name, v_, ATTEMPTS);                              \
        *(outp) = low_;                                                     \
        same_ ? 0 : -1;                                                     \
    })

/* Calibration. Returns 0 when the counter can be trusted. */
static int calibrate(int shift)
{
    uint64_t e[ATTEMPTS], lo[ATTEMPTS], hi[ATTEMPTS], k[ATTEMPTS];
    uint64_t t0, t1, i0, i1, e_low, lo_low, hi_low, k_low;
    long ncpu = sysconf(_SC_NPROCESSORS_ONLN);

    printf("icount-gate: calibration clock-shift %d\n", shift);
    printf("icount-gate: calibration harts %ld\n", ncpu);
    if (ncpu != 1) {
        printf("icount-gate: FAIL one hart required, have %ld\n", ncpu);
        return -1;
    }

    /* empty bracket: two reads back to back */
    for (int i = 0; i < WARMUP; i++)
        (void) rd_instret();
    for (int i = 0; i < ATTEMPTS; i++) {
        sync_to_tick();
        t0 = rd_instret();
        t1 = rd_instret();
        e[i] = t1 - t0;
    }
    if (!settled(e, ATTEMPTS, &e_low) || e_low == 0 || e_low > 4) {
        print_samples("empty bracket", e, ATTEMPTS);
        printf("icount-gate: FAIL empty bracket not exact\n");
        return -1;
    }
    empty_cost = e_low;
    printf("icount-gate: calibration empty-bracket %llu\n",
           (unsigned long long) empty_cost);

    /* One instruction is one counter unit, or 2^shift where the counter reads
     * the instruction-count clock's nanoseconds; the empty bracket is one
     * instruction.
     */
    if (empty_cost != 1 && empty_cost != (1ULL << shift)) {
        printf("icount-gate: FAIL counter scale %llu is neither 1 nor 2^%d\n",
               (unsigned long long) empty_cost, shift);
        return -1;
    }
    scale = empty_cost;
    printf("icount-gate: calibration counter-scale %llu\n",
           (unsigned long long) scale);

    /* known loop at two lengths: the net count must be the loop's length */
    for (int i = 0; i < ATTEMPTS; i++) {
        sync_to_tick();
        t0 = rd_instret();
        known_loop(LOOP_SHORT);
        t1 = rd_instret();
        lo[i] = net_count(t0, t1);
        sync_to_tick();
        t0 = rd_instret();
        known_loop(LOOP_LONG);
        t1 = rd_instret();
        hi[i] = net_count(t0, t1);
    }
    if (!settled(lo, ATTEMPTS, &lo_low) || !settled(hi, ATTEMPTS, &hi_low) ||
        scale_inexact || lo_low != 1 + 2ULL * LOOP_SHORT ||
        hi_low != 1 + 2ULL * LOOP_LONG) {
        print_samples("loop 100", lo, ATTEMPTS);
        print_samples("loop 10000", hi, ATTEMPTS);
        printf("icount-gate: FAIL known loop not counted exactly\n");
        return -1;
    }
    printf("icount-gate: calibration known-loop exact 1+2n at n=%d and %d\n",
           LOOP_SHORT, LOOP_LONG);

    /* the clock shift: one instruction is 2^shift ns of time counter */
    i0 = rd_instret();
    t0 = rd_time();
    known_loop(1000000);
    i1 = rd_instret();
    t1 = rd_time();
    {
        uint64_t di = (i1 - i0) / scale, dt = t1 - t0;
        uint64_t want = (di << shift) / (1000000000ULL / TIMEBASE_HZ);

        printf("icount-gate: calibration time-ticks %llu for %llu instructions"
               " (expect about %llu)\n",
               (unsigned long long) dt, (unsigned long long) di,
               (unsigned long long) want);
        /* tick noise and a timer interrupt keep this from being exact; a wrong
         * shift or a wrong clock is off by far more than 5%
         */
        if (dt < want - want / 20 || dt > want + want / 20) {
            printf("icount-gate: FAIL time counter does not follow the "
                   "instruction count at shift %d\n",
                   shift);
            return -1;
        }
    }

    /* a null kernel call must retire kernel instructions: S-mode is counted */
    for (int i = 0; i < ATTEMPTS; i++) {
        sync_to_tick();
        t0 = rd_instret();
        (void) null_kcall();
        t1 = rd_instret();
        k[i] = net_count(t0, t1);
    }
    if (!settled(k, ATTEMPTS, &k_low) || scale_inexact || k_low < 20) {
        print_samples("null kcall", k, ATTEMPTS);
        printf("icount-gate: FAIL supervisor instructions not counted\n");
        return -1;
    }
    printf("icount-gate: calibration privilege user+supervisor\n");
    return 0;
}

/* ---- forced failures ---- */

/* After the gated rows the probe runs the rows whose server receives twice
 * more, each time with one call made to fail, and each row must end with that
 * failure named instead of leaving a thread blocked until the run's timeout.
 * The first run points the servers at a channel id no channel has, so their
 * first receive fails; the second points the send that stops the server at a
 * connection id no connection has, so it fails with the channel standing. The
 * ids are set before the server starts or before that send; the measured paths
 * read them where they would read the row's own, so they are the same with or
 * without a forced failure.
 */
#define BAD_CHID 0x3fffffff
#define BAD_COID 0x3ffffffe
static int fail_receive, fail_stop;

/* A row's verdicts besides 0 (settled) and -1 (not repeatable): -2 setup
 * failed, -3 the row's own sends failed, and the two that a forced failure
 * must give.
 */
#define ROW_RECV_FAILED (-4)
#define ROW_STOP_FAILED (-5)

/* A failure is named as FAIL, or as forced when it is the one being forced. */
static void row_failed(const char *name, const char *what, int forced)
{
    printf("icount-gate: %s %s: %s\n", forced ? "forced" : "FAIL", name, what);
}

/* A row's channel is destroyed once, by whichever of the row and its server
 * takes the id first: the server when its receive fails, so the client's sends
 * fail at once instead of blocking, and the row when it is done. A destroy that
 * fails means an id was destroyed twice and is counted; the probe fails on it.
 */
static int destroy_failures;

static int channel_take(int *chid)
{
    return __atomic_exchange_n(chid, -1, __ATOMIC_SEQ_CST);
}

static void channel_destroy_taken(int c)
{
    if (channel_destroy(c) == -1)
        __atomic_fetch_add(&destroy_failures, 1, __ATOMIC_SEQ_CST);
}

static void channel_end(int *chid)
{
    int c = channel_take(chid);

    if (c != -1)
        channel_destroy_taken(c);
}

/* A server whose receive failed: flag it before the destroy releases the
 * client, which reads the flag. A receive that fails because the row ended the
 * channel first is the row's own shutdown and is not flagged.
 */
static void server_receive_failed(int *chid, volatile int *failed)
{
    int c = channel_take(chid);

    if (c != -1) {
        *failed = 1;
        channel_destroy_taken(c);
    }
}

/* The send that stops a row's server, outside the bracket. A send that fails
 * while the channel stands would leave the server in its receive and the join
 * waiting for it, so the channel is ended first. Returns 0, or ROW_STOP_FAILED
 * after naming the failed send.
 */
static int stop_server(int coid, const void *sbuf, size_t slen, void *rbuf, size_t rlen,
                       int *chid, const char *name)
{
    int c;

    if (msg_send(fail_stop ? BAD_COID : coid, sbuf, slen, rbuf, rlen) != -1)
        return 0;
    c = channel_take(chid);
    if (c == -1)
        return 0; /* the server ended the channel: its failure is reported */
    channel_destroy_taken(c);
    row_failed(name, "the send that stops the server failed", fail_stop);
    return ROW_STOP_FAILED;
}

/* A row's verdict once its server is done: ROW_RECV_FAILED, named, when its
 * receive failed.
 */
static int row_verdict(int rc, int recv_failed, const char *name)
{
    if (!recv_failed)
        return rc;
    row_failed(name, "the server's receive failed", fail_receive);
    return ROW_RECV_FAILED;
}

/* The verdict of a row whose send outside the bracket failed, once its server
 * is done: the server's receive failure, or the send's own.
 */
static int first_send_failed(int recv_failed, const char *name)
{
    if (!recv_failed)
        row_failed(name, "a send outside the bracket failed", 0);
    return row_verdict(-3, recv_failed, name);
}

/* ---- direct IPC row ---- */

static int ipc_chid, ipc_recv_chid;
static volatile int ipc_stop, ipc_recv_failed;

static void *ipc_server(void *arg)
{
    struct sched_param sp = {.sched_priority = (int) (intptr_t) arg};
    char buf[16];

    (void) __sched_set(0, 0, SCHED_FIFO, &sp);
    for (;;) {
        struct _msg_info info;
        int rcvid = msg_receive(ipc_recv_chid, buf, sizeof buf, &info);

        if (rcvid == -1) {
            server_receive_failed(&ipc_chid, &ipc_recv_failed);
            return NULL;
        }
        (void) msg_reply(rcvid, 0, buf, 8);
        if (ipc_stop)
            return NULL;
    }
}

static int row_ipc(uint64_t *out, int server_prio, const char *name)
{
    pthread_t tid;
    char sbuf[8] = "icount", rbuf[8];
    int coid, rc;

    ipc_stop = ipc_recv_failed = 0;
    ipc_chid = channel_create(0);
    if (ipc_chid == -1)
        return -2;
    ipc_recv_chid = fail_receive ? BAD_CHID : ipc_chid;
    coid = connect_attach((uint32_t) 0, 0, ipc_chid, RTMUX_SIDE_CHANNEL, 0);
    if (coid == -1) {
        channel_end(&ipc_chid);
        return -2;
    }
    if (pthread_create(&tid, NULL, ipc_server, (void *) (intptr_t) server_prio) != EOK) {
        (void) __connect_detach((uint64_t) coid);
        channel_end(&ipc_chid);
        return -2;
    }
    if (server_prio < PROBE_PRIO) {
        /* A server below this thread only runs once this one blocks: let it
         * lower its priority and reach its receive before the first send.
         */
        struct timespec ts = {0, 5000000};

        (void) nanosleep(&ts, NULL);
    }
    /* Once, outside the bracket, as in the copy rows: a send that fails would
     * measure the failure. Ending the channel ends the server.
     */
    if (msg_send(coid, sbuf, 8, rbuf, 8) == -1) {
        channel_end(&ipc_chid);
        pthread_join(tid, NULL);
        (void) __connect_detach((uint64_t) coid);
        return first_send_failed(ipc_recv_failed, name);
    }
    rc = MEASURE_ROW(name, (void) msg_send(coid, sbuf, 8, rbuf, 8),
                     out);
    if (server_prio < PROBE_PRIO) {
        /* Stopping a server below the client hangs the client after the
         * server's reply, so it is left blocked in its receive; the channel
         * and connection live until the probe exits. A server whose receive
         * failed flagged it before ending the channel, which released this
         * thread's send.
         */
        return row_verdict(rc, ipc_recv_failed, name);
    }
    ipc_stop = 1;
    if (stop_server(coid, sbuf, 8, rbuf, 8, &ipc_chid, name) != 0)
        rc = ROW_STOP_FAILED;
    pthread_join(tid, NULL);
    (void) __connect_detach((uint64_t) coid);
    channel_end(&ipc_chid);
    return row_verdict(rc, ipc_recv_failed, name);
}

/* ---- notification row: send to a channel and take it off again ---- */

static int row_notification(uint64_t *out)
{
    struct _notification n;
    int chid = channel_create(0), coid, rc;

    if (chid == -1)
        return -2;
    coid = connect_attach((uint32_t) 0, 0, chid, RTMUX_SIDE_CHANNEL, 0);
    if (coid == -1)
        return -2;
    /* Once, outside the bracket: a take that fails would measure the failure. */
    if (msg_send_notification(coid, 5, 10, 100) == -1 ||
        msg_receive_notification(chid, &n, sizeof n, NULL) == -1)
        return -2;
    rc = MEASURE_ROW("notification round trip",
                     ((void) msg_send_notification(coid, 5, 10, 100),
                      (void) msg_receive_notification(chid, &n, sizeof n, NULL)),
                     out);
    (void) __connect_detach((uint64_t) coid);
    (void) channel_destroy(chid);
    return rc;
}

/* ---- yield row: two same-priority threads rotate ---- */

static volatile int yield_stop;

static void *yield_peer(void *arg)
{
    struct sched_param sp = {.sched_priority = PROBE_PRIO};

    (void) arg;
    (void) __sched_set(0, 0, SCHED_FIFO, &sp);
    while (!yield_stop)
        sched_yield();
    return NULL;
}

static int row_yield(uint64_t *out)
{
    pthread_t tid;
    int rc;

    if (pthread_create(&tid, NULL, yield_peer, NULL) != EOK)
        return -2;
    sched_yield();
    rc = MEASURE_ROW("yield round trip", sched_yield(), out);
    yield_stop = 1;
    sched_yield();
    pthread_join(tid, NULL);
    return rc;
}

/* ---- sync row: two same-priority threads pass a semaphore token ---- */

/* The kernel's sync wait chains are keyed by a semaphore's physical address, so
 * whether a semaphore shares its chain with some other waiter depends on where
 * the process's pages land, not on the code measured: a shared chain adds a
 * walk step. The row measures SYNC_PAIRS adjacent pairs (adjacent semaphores
 * hash to different chains) and keeps the lowest settled count, the path with
 * no other waiter on the chain.
 */
#define SYNC_PAIRS 4

static sem_t sem_pairs[SYNC_PAIRS][2];
static volatile int sem_stop;

static void *sem_peer(void *arg)
{
    sem_t *pair = arg;
    struct sched_param sp = {.sched_priority = PROBE_PRIO};

    (void) __sched_set(0, 0, SCHED_FIFO, &sp);
    for (;;) {
        (void) sem_wait(&pair[0]);
        if (sem_stop)
            break;
        (void) sem_post(&pair[1]);
    }
    return NULL;
}

/* A deadline timeout_ns from now on CLOCK_REALTIME, sem_timedwait's clock. */
static const struct timespec *deadline_in(long timeout_ns)
{
    static struct timespec ts;

    (void) clock_gettime(CLOCK_REALTIME, &ts);
    ts.tv_nsec += timeout_ns;
    if (ts.tv_nsec >= 1000000000L) {
        ts.tv_sec++;
        ts.tv_nsec -= 1000000000L;
    }
    return &ts;
}

/* One sample: post the peer's semaphore (it becomes ready, same priority, so
 * no preemption), wait on ours (this thread blocks on a sync chain, the peer
 * runs, posts and blocks again). It covers a sync wait, a wake and two
 * switches on one hart.
 */
static int row_sync_pair(sem_t *pair, long timeout_ns, uint64_t *out)
{
    pthread_t tid;
    int rc;

    if (sem_init(&pair[0], 0, 0) == -1 || sem_init(&pair[1], 0, 0) == -1)
        return -2;
    sem_stop = 0;
    if (pthread_create(&tid, NULL, sem_peer, pair) != EOK)
        return -2;
    sched_yield();
    if (timeout_ns) {
        uint64_t synced;
        int bad = 0;

        rc = MEASURE_ROW_PRE(
            "timed sync wait satisfied before its timeout",
            (void) (bad |= wheel_sync(CLOCK_REALTIME, (uint64_t) timeout_ns,
                                      &synced) != 0),
            ((void) (bad |= sem_post(&pair[0]) != 0),
             (void) (bad |= sem_timedwait(&pair[1],
                                          deadline_in(timeout_ns)) != 0)),
            0, out);
        if (bad) {
            printf("icount-gate: FAIL timed-wait-early: a post or timed wait "
                   "failed\n");
            rc = -2; /* fails the row, whatever the other pairs gave */
        }
    } else {
        rc = MEASURE_ROW("sync wait and wake round trip",
                         ((void) sem_post(&pair[0]), (void) sem_wait(&pair[1])),
                         out);
    }
    sem_stop = 1;
    (void) sem_post(&pair[0]);
    pthread_join(tid, NULL);
    (void) sem_destroy(&pair[0]);
    (void) sem_destroy(&pair[1]);
    return rc;
}

static int row_sync(long timeout_ns, uint64_t *out)
{
    uint64_t settled_low = UINT64_MAX, any_low = UINT64_MAX;

    /* A settled pair wins over any unsettled one, whatever their counts. */
    for (int i = 0; i < SYNC_PAIRS; i++) {
        uint64_t n;
        int rc = row_sync_pair(sem_pairs[i], timeout_ns, &n);

        if (rc == -2)
            return rc;
        if (rc == 0 && n < settled_low)
            settled_low = n;
        if (n < any_low)
            any_low = n;
    }
    if (settled_low != UINT64_MAX) {
        *out = settled_low;
        return 0;
    }
    *out = any_low;
    return -1;
}

/* ---- mutex row: two same-priority threads hand a contended mutex over ---- */

static pthread_mutex_t mtx_row;
static volatile int mtx_stop;

static void *mtx_peer(void *arg)
{
    struct sched_param sp = {.sched_priority = PROBE_PRIO};

    (void) arg;
    (void) __sched_set(0, 0, SCHED_FIFO, &sp);
    for (;;) {
        (void) pthread_mutex_lock(&mtx_row);
        if (mtx_stop) {
            (void) pthread_mutex_unlock(&mtx_row);
            return NULL;
        }
        (void) pthread_mutex_unlock(&mtx_row);
    }
}

/* This thread holds the mutex and the peer waits for it. One sample: unlock
 * (the peer, waiting, is handed the mutex and made ready; same priority, so no
 * preemption), then lock again, which blocks on the peer's ownership. The peer
 * runs, unlocks (handing it back, and waking this thread) and blocks on its
 * next lock. Each sample is a blocked wait and a wake in each direction, and
 * two context switches.
 */
static int row_mutex(uint64_t *out)
{
    pthread_t tid;
    int rc;

    if (pthread_mutex_init(&mtx_row, NULL) != EOK)
        return -2;
    mtx_stop = 0;
    (void) pthread_mutex_lock(&mtx_row);
    if (pthread_create(&tid, NULL, mtx_peer, NULL) != EOK) {
        (void) pthread_mutex_unlock(&mtx_row);
        (void) pthread_mutex_destroy(&mtx_row);
        return -2;
    }
    sched_yield(); /* the peer runs and blocks on the mutex */
    rc = MEASURE_ROW("mutex blocked wait and wake round trip",
                     ((void) pthread_mutex_unlock(&mtx_row),
                      (void) pthread_mutex_lock(&mtx_row)),
                     out);
    mtx_stop = 1;
    (void) pthread_mutex_unlock(&mtx_row);
    pthread_join(tid, NULL);
    (void) pthread_mutex_destroy(&mtx_row);
    return rc;
}

/* sized message rows */

#define COPY_MAX (256 * 1024)
#define COPY_HEAD 8

/* A copy this long is cut into steps: the budget of a kernel entry (100 us,
 * XFER_BUDGET_US, about 50000 instructions at shift 1) runs from the end of its
 * first 8 KiB piece (XFER_STEP_BYTES) and is checked at the next clock read, so
 * an entry works up to two pieces plus the budget, and the copy takes some
 * 180000. The steps are set by the instruction-count clock, so they fall in the
 * same places every time.
 */
#define COPY_STEPPED COPY_MAX

/* The claim row sends this much and the server takes the head only. */
#define CLAIM_SIZE 256

enum copy_mode {
    COPY_PLAIN, /* receive the whole message, reply with 8 bytes */
    COPY_CLAIM  /* receive the head, msg_read the rest, msg_write, reply */
};

static char copy_snd[COPY_MAX], copy_rcv[COPY_MAX];
static int copy_chid, copy_recv_chid;
static int copy_size;
static enum copy_mode copy_mode;
static volatile int copy_stop, copy_failed, copy_recv_failed;

static void *copy_server(void *arg)
{
    struct sched_param sp = {.sched_priority = SERVER_PRIO};

    (void) arg;
    (void) __sched_set(0, 0, SCHED_FIFO, &sp);
    for (;;) {
        struct _msg_info info;
        int rcvid;

        if (copy_mode == COPY_CLAIM) {
            rcvid = msg_receive(copy_recv_chid, copy_rcv, COPY_HEAD, &info);
            if (rcvid == -1)
                goto fail;
            if (!copy_stop &&
                (msg_read(rcvid, copy_rcv + COPY_HEAD, copy_size - COPY_HEAD,
                          COPY_HEAD) != copy_size - COPY_HEAD ||
                 msg_write(rcvid, copy_rcv, COPY_HEAD, 0) != COPY_HEAD))
                copy_failed = 1;
            (void) msg_reply(rcvid, 0, copy_rcv, 0);
        } else {
            rcvid = msg_receive(copy_recv_chid, copy_rcv, (size_t) copy_size, &info);
            if (rcvid == -1)
                goto fail;
            (void) msg_reply(rcvid, 0, copy_rcv, COPY_HEAD);
        }
        if (copy_stop)
            return NULL;
    }
fail:
    server_receive_failed(&copy_chid, &copy_recv_failed);
    return NULL;
}

/* A send of size bytes to a higher-priority server of the same process. In
 * claim mode the server takes the rest with msg_read and writes the reply with
 * msg_write: each claims the client, which is blocked for its reply.
 */
static int row_copy(uint64_t *out, const char *name, int size,
                    enum copy_mode mode)
{
    pthread_t tid;
    char rbuf[COPY_HEAD];
    int coid, rc;

    copy_stop = copy_failed = copy_recv_failed = 0;
    copy_size = size;
    copy_mode = mode;
    memset(copy_snd, 0x5a, (size_t) size);
    copy_chid = channel_create(0);
    if (copy_chid == -1)
        return -2;
    copy_recv_chid = fail_receive ? BAD_CHID : copy_chid;
    coid = connect_attach((uint32_t) 0, 0, copy_chid, RTMUX_SIDE_CHANNEL, 0);
    if (coid == -1) {
        channel_end(&copy_chid);
        return -2;
    }
    if (pthread_create(&tid, NULL, copy_server, NULL) != EOK) {
        (void) __connect_detach((uint64_t) coid);
        channel_end(&copy_chid);
        return -2;
    }
    /* Once, outside the bracket: a send that fails would measure the failure.
     * The server is above this thread and waits in its receive, unless that
     * receive failed and ended the channel; ending it here ends the server.
     */
    if (msg_send(coid, copy_snd, (size_t) size, rbuf, sizeof rbuf) == -1) {
        channel_end(&copy_chid);
        pthread_join(tid, NULL);
        (void) __connect_detach((uint64_t) coid);
        return first_send_failed(copy_recv_failed, name);
    }
    rc = MEASURE_ROW(name, (void) msg_send(coid, copy_snd, (size_t) size, rbuf,
                                           sizeof rbuf),
                     out);
    copy_stop = 1;
    if (stop_server(coid, copy_snd, (size_t) size, rbuf, sizeof rbuf, &copy_chid, name) != 0)
        rc = ROW_STOP_FAILED;
    pthread_join(tid, NULL);
    (void) __connect_detach((uint64_t) coid);
    channel_end(&copy_chid);
    if (copy_failed) {
        row_failed(name, "a read or write of the client failed", 0);
        rc = -3;
    }
    return row_verdict(rc, copy_recv_failed, name);
}

/* The size sweep: per-byte cost is the difference between two of its rows. */
static const struct {
    const char *row, *what;
    int size;
} sweep[] = {
    {"ipc-copy-64", "ipc copy of 64 bytes", 64},
    {"ipc-copy-1024", "ipc copy of 1024 bytes", 1024},
    {"ipc-copy-4096", "ipc copy of 4096 bytes", 4096},
};

/* ---- timed sync rows: the same, with a timeout the wake beats ---- */

/* The wait arms a timeout 2 ms out, taken in the bracket so every sample's
 * is the same distance away: the earliest timer armed, so that the post that
 * satisfies the wait first cancels it and the kernel finds the next deadline
 * among the rest. Background timers, armed an hour out at one deadline so
 * they share one wheel slot, are the rest: the count must not depend on how
 * many there are.
 */
#define TIMED_BG_MAX 256
#define TIMED_TIMEOUT_NS 2000000L

static int row_timed(int background, uint64_t *out)
{
    static timer_t bg[TIMED_BG_MAX];
    struct sigevent ev = {.sigev_notify = SIGEV_NONE};
    struct itimerspec far = {0};
    int made = 0, rc;
    uint64_t at;

    if (__clock_time(CLOCK_MONOTONIC, NULL, &at) == -1)
        return -2;
    at = wheel_period_up(at + 3600 * TIMER_NS) + wheel_slot_ns / 2;
    far.it_value.tv_sec = (time_t) (at / TIMER_NS);
    far.it_value.tv_nsec = (long) (at % TIMER_NS);
    for (; made < background; made++) {
        if (timer_create(CLOCK_MONOTONIC, &ev, &bg[made]) != 0)
            break;
        if (timer_settime(bg[made], TIMER_ABSTIME, &far, NULL) != 0) {
            (void) timer_delete(bg[made]);
            break;
        }
    }
    rc = made == background ? row_sync(TIMED_TIMEOUT_NS, out) : -2;
    while (made > 0)
        (void) timer_delete(bg[--made]);
    return rc;
}

/* ---- object row: create and free a kernel object ---- */

static int row_object(uint64_t *out)
{
    int chid = channel_create(0);

    if (chid == -1)
        return -2;
    (void) channel_destroy(chid);
    return MEASURE_ROW("channel create and destroy",
                       ((void) (chid = channel_create(0)),
                        (void) channel_destroy(chid)),
                       out);
}

/* ---- message queue row: one message sent and received ---- */

/* A non-blocking send and receive on one descriptor of an empty queue: the
 * message goes in and comes back out, with no wait. The queue's mapping is the
 * descriptor's, made at open, so neither call goes to a server.
 */
static int row_mqueue(uint64_t *out)
{
    static const char name[] = "/icount-gate-mq";
    struct mq_attr attr = {.mq_maxmsg = 1, .mq_msgsize = 8};
    char buf[8] = "message";
    mqd_t mq;
    int rc;

    (void) mq_unlink(name);
    mq = mq_open(name, O_CREAT | O_EXCL | O_RDWR | O_NONBLOCK, 0600, &attr);
    if (mq == (mqd_t) -1)
        return -2;
    (void) mq_unlink(name);
    /* A row that measured failing calls would gate the wrong path. */
    if (mq_send(mq, buf, sizeof buf, 0) != 0 ||
        mq_receive(mq, buf, sizeof buf, NULL) != (ssize_t) sizeof buf) {
        (void) mq_close(mq);
        return -2;
    }
    rc = MEASURE_ROW("message queue send and receive",
                     ((void) mq_send(mq, buf, sizeof buf, 0),
                      (void) mq_receive(mq, buf, sizeof buf, NULL)),
                     out);
    (void) mq_close(mq);
    return rc;
}

/* ---- connection row: a channel's connection from attach to destroy ---- */

/* One channel per sample: the whole lifecycle, from its attach to its destroy.
 * Its cost above the channel row is the connection's: the attach, the last
 * detach (which only marks the server, as the channel asked for no notice) and
 * the destroy that frees the connection. The reuse row below keeps the channel
 * and measures the attach and detach in a loop, so it includes the attach's
 * reap of the previous connection.
 */
static int row_connect(uint64_t *out)
{
    int chid = channel_create(0), coid;

    if (chid == -1)
        return -2;
    (void) channel_destroy(chid);
    return MEASURE_ROW("connection attach, detach and reap",
                       ((void) (chid = channel_create(0)),
                        (void) (coid = connect_attach((uint32_t) 0, 0, chid,
                                                      RTMUX_SIDE_CHANNEL, 0)),
                        (void) __connect_detach((uint64_t) coid),
                        (void) channel_destroy(chid)),
                       out);
}

static int row_connect_reuse(uint64_t *out)
{
    int chid = channel_create(0), coid, rc, failed = 0;

    if (chid == -1)
        return -2;
    rc = MEASURE_ROW("connection attach and detach on one channel",
                     ((void) (coid = connect_attach((uint32_t) 0, 0, chid,
                                                    RTMUX_SIDE_CHANNEL, 0)),
                      (void) (failed |= coid == -1 ||
                                        __connect_detach((uint64_t) coid) != 0)),
                     out);
    (void) channel_destroy(chid);
    if (failed) {
        printf("icount-gate: FAIL connection-reuse: an attach or detach "
               "failed\n");
        return -3;
    }
    return rc;
}

/* As the reuse row, with the connection's capability minted in between by
 * asking for its server info, so the detach has one to revoke: the two rows
 * above attach by number and mint none.
 */
static int row_connect_cap(uint64_t *out)
{
    struct _server_info info;
    int chid = channel_create(0), coid, rc, failed = 0;

    if (chid == -1)
        return -2;
    rc = MEASURE_ROW(
        "connection attach, mint and detach",
        ((void) (coid = connect_attach((uint32_t) 0, 0, chid,
                                       RTMUX_SIDE_CHANNEL, 0)),
         (void) (failed |=
                 coid == -1 ||
                 connect_server_info(0, (uint64_t) coid, &info) != coid ||
                 info.endpoint_cap == 0 ||
                 __connect_detach((uint64_t) coid) != 0)),
        out);
    (void) channel_destroy(chid);
    if (failed) {
        printf("icount-gate: FAIL connection-cap: an attach, info or detach "
               "failed\n");
        return -3;
    }
    return rc;
}

/* ---- timer rows: disarming the earliest timer on a loaded wheel ---- */

/* The timer queue is one wheel under one lock, and the cached earliest
 * deadline is rebuilt by a walk of every armed timer when the earliest one is
 * disarmed (timer_recompute_deadline, with the wheel lock held and interrupts
 * off). The rows disarm the earliest timer with a growing number of others
 * armed far behind it, so the count grows with the wheel; the control row
 * disarms a timer that is not the earliest, which walks nothing. The timers are
 * SIGEV_NONE and none comes due during the run. The armed count is the probe's
 * plus the few the system holds, the same on every run.
 */
#define TIMER_LOAD_MAX 1024
/* Sooner than any timer the system holds (one does fall between 400 and 700 us
 * from now, and a deadline past it is no longer the earliest), and later than a
 * bracket lasts with room for a thread that runs first between the arm and the
 * disarm: a timer that fires before the disarm is not the earliest at it, and
 * the sample reads the cost of a disarm with no walk.
 */
#define TIMER_SOON_NS ((uint64_t) 250000)

static int timer_ids[TIMER_LOAD_MAX];
static int timer_loaded;
/* The first loaded deadline, in monotonic ns. A walk that finds a new earliest
 * timer takes one more step than one that does not, so the rows fix where their
 * deadlines fall in the wheel: this one is on a multiple of the wheel's period,
 * so the row that arms between the first two loaded deadlines shares their
 * slot, and a deadline taken from "now" is armed after a wait for one place in
 * the period (wheel_sync).
 */
static uint64_t timer_first;

/* Arm timers until n of the probe's timers stand, at absolute deadlines one
 * millisecond apart from the first, ten minutes out, in order of arming.
 */
static int timer_load_to(int n)
{
    struct sigevent ev;

    SIGEV_NONE_INIT(&ev);
    if (timer_first == 0) {
        if (__clock_time(CLOCK_MONOTONIC, NULL, &timer_first) == -1)
            return -1;
        timer_first = wheel_period_up(timer_first + 600 * TIMER_NS);
    }
    while (timer_loaded < n) {
        struct _itimer it = {
            .nsec = timer_first + (uint64_t) timer_loaded * 1000000,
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

/* Arm id after_ns from now, now being one place in the wheel's period when the
 * deadline comes before the loaded set's. One behind it is not the earliest, so
 * its disarm walks nothing and its slot does not matter.
 */
static int timer_probe_arm(int id, uint64_t after_ns)
{
    struct _itimer it = {.interval_nsec = 0};
    uint64_t now;

    if (after_ns >= 600 * TIMER_NS) {
        if (__clock_time(CLOCK_MONOTONIC, NULL, &now) == -1)
            return -1;
    } else if (wheel_sync(CLOCK_MONOTONIC, after_ns, &now) != 0)
        return -1;
    it.nsec = now + after_ns;
    return __timer_settime((timer_t) id, TIMER_ABSTIME, &it, NULL);
}

/* Arm at an absolute deadline, as far into the loaded set as `slot` ms. */
static int timer_probe_arm_at(int id, uint64_t slot_ms)
{
    struct _itimer it = {.nsec = timer_first + slot_ms * 1000000 + 500000,
                         .interval_nsec = 0};

    return __timer_settime((timer_t) id, TIMER_ABSTIME, &it, NULL);
}

/* Disarm a timer with `load` others armed. It is the earliest of them when
 * after_ns is below their first deadline, and the latest when above the last.
 */
static int row_timer_disarm(int load, uint64_t after_ns, uint64_t floor,
                            uint64_t *out, const char *name)
{
    struct sigevent ev;
    struct _itimer off = {.nsec = 0, .interval_nsec = 0};
    int id, rc, failed = 0;

    if (timer_load_to(load) != 0)
        return -2;
    SIGEV_NONE_INIT(&ev);
    id = __timer_create(CLOCK_MONOTONIC, &ev);
    if (id == -1)
        return -2;
    rc = MEASURE_ROW_PRE(
        name, failed |= timer_probe_arm(id, after_ns) != 0,
        failed |= __timer_settime((timer_t) id, 0, &off, NULL) != 0, floor,
        out);
    (void) __timer_destroy((timer_t) id);
    if (failed) {
        printf("icount-gate: FAIL timer-disarm: a timer call failed\n");
        return -3;
    }
    return rc;
}

/* Arm a timer whose deadline falls in the middle of the `load` armed ones, so
 * the sorted insert walks from its slot's head toward the middle of that slot.
 * The disarm that readies the next sample is outside the bracket and walks
 * nothing, since the timer is not the earliest.
 */
static int row_timer_arm_middle(int load, uint64_t *out, const char *name)
{
    struct sigevent ev;
    struct _itimer off = {.nsec = 0, .interval_nsec = 0};
    int id, rc, failed = 0;

    if (timer_load_to(load) != 0)
        return -2;
    SIGEV_NONE_INIT(&ev);
    id = __timer_create(CLOCK_MONOTONIC, &ev);
    if (id == -1)
        return -2;
    rc = MEASURE_ROW_PRE(
        name, failed |= __timer_settime((timer_t) id, 0, &off, NULL) != 0,
        failed |= timer_probe_arm_at(id, (uint64_t) load / 2) != 0, 0, out);
    (void) __timer_destroy((timer_t) id);
    if (failed) {
        printf("icount-gate: FAIL timer-arm: a timer call failed\n");
        return -3;
    }
    return rc;
}

static void timer_unload(void)
{
    while (timer_loaded > 0)
        (void) __timer_destroy((timer_t) timer_ids[--timer_loaded]);
}

/* Arm n timers in one wheel slot: one wheel period apart, so every deadline
 * names the same slot, from a deadline in the middle of a period's first slot,
 * ten minutes out. The insert row below arms one between the middle two, the
 * place a search from both ends of the slot reaches last.
 */
static uint64_t same_slot_first;

static int timer_load_same_slot(int n)
{
    struct sigevent ev;

    SIGEV_NONE_INIT(&ev);
    if (same_slot_first == 0) {
        if (__clock_time(CLOCK_MONOTONIC, NULL, &same_slot_first) == -1)
            return -1;
        same_slot_first =
            wheel_period_up(same_slot_first + 600 * TIMER_NS) + wheel_slot_ns / 2;
    }
    while (timer_loaded < n) {
        struct _itimer it = {
            .nsec = same_slot_first + (uint64_t) timer_loaded * wheel_period_ns(),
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

/* Arm a timer into the middle of `load` timers that share its slot: the longest
 * sorted insert the wheel makes at that load, since the search runs from both
 * ends of the slot and meets in its middle.
 */
static int row_timer_arm_same_slot(int load, uint64_t *out, const char *name)
{
    struct sigevent ev;
    struct _itimer off = {.nsec = 0, .interval_nsec = 0};
    struct _itimer mid = {.interval_nsec = 0};
    int id, rc, failed = 0;

    if (timer_load_same_slot(load) != 0)
        return -2;
    mid.nsec = same_slot_first + (uint64_t) (load / 2 - 1) * wheel_period_ns() +
               wheel_slot_ns / 4;
    SIGEV_NONE_INIT(&ev);
    id = __timer_create(CLOCK_MONOTONIC, &ev);
    if (id == -1)
        return -2;
    rc = MEASURE_ROW_PRE(
        name, failed |= __timer_settime((timer_t) id, 0, &off, NULL) != 0,
        failed |= __timer_settime((timer_t) id, TIMER_ABSTIME, &mid, NULL) != 0,
        0, out);
    (void) __timer_destroy((timer_t) id);
    if (failed) {
        printf("icount-gate: FAIL timer-arm-same-slot: a timer call failed\n");
        return -3;
    }
    return rc;
}

/* ---- timer expiry rows: the clock interrupt's three segments ---- */

/* The clock interrupt runs timer_expiry with interrupts off in three segments:
 * the walk of the due slots with the wheel lock held, the rebuild of the cached
 * earliest deadline with it still held, and the delivery of the fires it
 * recorded once the lock is released. A user-mode bracket cannot hold an
 * interrupt, so the kernel counts each segment's instructions itself on this
 * boot and keeps them, with the slots and timers its walk visited and the
 * timers it fired, for the last expiry that fired a timer (timer.expiry.* in
 * /sys/kstats). A row reads that record before and after each sample. A sample
 * whose record does not show the expiry the row arranged (no expiry was
 * published since the first read, another timer fired since, a timer was armed
 * on a queue other than the current monotonic one as it began, its walk visited
 * other slots or timers than the row arranged, or the record changed while it
 * was read) is dropped, and the rows are judged on the samples left, each
 * segment on its own. The record holds raw instret deltas; the rows divide them
 * by the calibrated counter scale.
 */
struct expiry_rec {
    uint64_t seq, walk, recompute, drain;
    unsigned torn, slots, timers, fires, capped, others;
    unsigned rb_slots, rb_entries, rb_lowers;
};

static int kstats_fd = -1;
static char kstats_snap[8192];

static uint64_t kstats_key(const char *key, int *missing)
{
    size_t len = strlen(key);

    for (const char *p = kstats_snap; *p;) {
        const char *nl = strchr(p, '\n');

        if (!strncmp(p, key, len) && p[len] == '=')
            return strtoull(p + len + 1, NULL, 10);
        if (!nl)
            break;
        p = nl + 1;
    }
    *missing = 1;
    return 0;
}

/* One snapshot of the expiry record, the counts converted to instructions. */
static int expiry_read(struct expiry_rec *e)
{
    ssize_t total = 0, n;
    int missing = 0;

    if (kstats_fd < 0 && (kstats_fd = open("/sys/kstats", O_RDONLY)) < 0)
        return -1;
    if (lseek(kstats_fd, 0, SEEK_SET) != 0)
        return -1;
    while (total < (ssize_t) sizeof kstats_snap - 1 &&
           (n = read(kstats_fd, kstats_snap + total,
                     sizeof kstats_snap - 1 - (size_t) total)) > 0)
        total += n;
    kstats_snap[total] = '\0';
    e->seq = kstats_key("timer.expiry.seq", &missing);
    e->torn = (unsigned) kstats_key("timer.expiry.torn", &missing);
    e->slots = (unsigned) kstats_key("timer.expiry.slots", &missing);
    e->timers = (unsigned) kstats_key("timer.expiry.timers", &missing);
    e->fires = (unsigned) kstats_key("timer.expiry.fires", &missing);
    e->capped = (unsigned) kstats_key("timer.expiry.capped", &missing);
    e->others = (unsigned) kstats_key("timer.expiry.others", &missing);
    e->rb_slots = (unsigned) kstats_key("timer.expiry.rebuild_slots", &missing);
    e->rb_entries =
        (unsigned) kstats_key("timer.expiry.rebuild_entries", &missing);
    e->rb_lowers =
        (unsigned) kstats_key("timer.expiry.rebuild_lowers", &missing);
    e->walk = kstats_key("timer.expiry.walk_instret", &missing);
    e->recompute = kstats_key("timer.expiry.recompute_instret", &missing);
    e->drain = kstats_key("timer.expiry.drain_instret", &missing);
    if (missing) {
        printf("icount-gate: FAIL /sys/kstats has no timer.expiry record\n");
        return -1;
    }
    if (e->walk % scale || e->recompute % scale || e->drain % scale)
        scale_inexact = 1;
    e->walk /= scale;
    e->recompute /= scale;
    e->drain /= scale;
    return 0;
}

enum { SEG_WALK, SEG_RECOMPUTE, SEG_DRAIN, SEGS };

/* Whether the rebuild read the shape the rows arrange: every slot of the
 * monotonic queue occupied, the first timer of each read, and the minimum
 * fallen once, in the first slot read. Which timer gave it, the probe's anchor
 * or a system timer at that slot's head, does not matter: the rebuild's count
 * moves with the three alone (docs/rt-budgets.md), so with them fixed where the
 * system's own timers fall does not change it.
 */
static int rebuild_arranged(const struct expiry_rec *e)
{
    return e->rb_slots == WHEEL_SLOTS && e->rb_entries == WHEEL_SLOTS &&
           e->rb_lowers == 1;
}
static const char *const seg_names[SEGS] = {"walk", "recompute", "drain"};

/* Judge the three segments of the samples kept, print a row for each that
 * settles and an info line with what the walk visited, and return the rows that
 * did not settle. v[s] is UINT64_MAX for a dropped sample.
 */
static int expiry_rows(const char *row, uint64_t v[SEGS][ATTEMPTS],
                       const struct expiry_rec *recs)
{
    int fails = 0;

    for (int g = 0; g < SEGS; g++) {
        uint64_t low;
        char what[64];

        snprintf(what, sizeof what, "%s %s", row, seg_names[g]);
        if (!settled(v[g], ATTEMPTS, &low) || low == UINT64_MAX ||
            scale_inexact) {
            print_samples(what, v[g], ATTEMPTS);
            fails++;
            continue;
        }
        printf("icount-gate: row %s-%s count %llu samples %d identical\n", row,
               seg_names[g], (unsigned long long) low, SAMPLES);
        if (g == SEG_WALK) {
            for (int s = 0; s < ATTEMPTS; s++) {
                if (v[g][s] == low) {
                    printf("icount-gate: info %s slots %u timers %u fires %u\n",
                           row, recs[s].slots, recs[s].timers, recs[s].fires);
                    break;
                }
            }
        }
    }
    return fails;
}

/* A burst: EXPIRY_BURST timers due at one deadline, the most one interrupt
 * fires (timer_expiry stops at its fire cap after them). A pacing timer due
 * shortly before them, in the same slot, is fired by an expiry of its own, so
 * the burst's expiry starts its walk at that slot and visits only it. For the
 * rebuild after it, a far timer stands in each other slot for the whole row
 * and an anchor timer is due near the end of the burst's slot, so every slot is
 * occupied and the earliest timer is found in the first slot the rebuild reads
 * (rebuild_arranged); the probe disarms the anchor once it has read the record.
 */
#define EXPIRY_BURST 51
#define EXPIRY_PACE_AFTER_NS ((uint64_t) 600000)
#define EXPIRY_BURST_GAP_NS ((uint64_t) 100000)
#define EXPIRY_SETTLE_NS ((uint64_t) 300000)
#define EXPIRY_BURST_ANCHOR_NS ((uint64_t) 50000) /* before the slot's end */

/* The periodic burst's interval: each fire puts its timer back on the wheel
 * (timer_rearm) inside the walk, about a second on, so all 51 land in one slot
 * that holds no other timer of the probe's but that slot's far timer. A system
 * timer due later than they are can stand in that slot too, and each insert
 * steps over it; which slot has one moves with the boot time. So the samples
 * take the three slots with a far timer in turn, and the row is judged on the
 * lowest count, from those with no such timer.
 */
#define EXPIRY_PERIOD_NS ((uint64_t) 1000000000)

static int spin_until(uint64_t at)
{
    uint64_t now;

    do {
        if (__clock_time(CLOCK_MONOTONIC, NULL, &now) == -1)
            return -1;
    } while (now < at);
    return 0;
}

static int row_expiry_burst(uint64_t interval, const char *row)
{
    /* ids[0] paces, ids[1..EXPIRY_BURST] burst, then the anchor and the far
     * timers of the other slots.
     */
    enum { ANCHOR = EXPIRY_BURST + 1, FAR = ANCHOR + 1, IDS = FAR + 3 };
    static int ids[IDS];
    static uint64_t v[SEGS][ATTEMPTS];
    static struct expiry_rec recs[ATTEMPTS];
    struct _itimer off = {.nsec = 0, .interval_nsec = 0};
    struct sigevent ev;
    uint64_t far = 0;
    int made = 0, failed = 0, fails;

    SIGEV_NONE_INIT(&ev);
    for (; made < IDS; made++)
        if ((ids[made] = __timer_create(CLOCK_MONOTONIC, &ev)) == -1)
            break;
    if (made < IDS) {
        printf("icount-gate: FAIL %s: timer_create: %s\n", row,
               strerror(errno));
        failed = 1;
    }
    /* Slot k of a period's slots 1 to 3, ten minutes out. */
    if (!failed && __clock_time(CLOCK_MONOTONIC, NULL, &far) == -1)
        failed = 1;
    if (!failed)
        far = wheel_period_up(far + 600 * TIMER_NS) + wheel_slot_ns / 2;
    for (int k = 1; !failed && k < WHEEL_SLOTS; k++) {
        struct _itimer at = {.nsec = far + (uint64_t) k * wheel_slot_ns,
                             .interval_nsec = 0};

        failed |= __timer_settime((timer_t) ids[FAR + k - 1], TIMER_ABSTIME,
                                  &at, NULL) != 0;
    }
    wheel_warming = 1;
    for (int s = -WARMUP; !failed && s < ATTEMPTS; s++) {
        struct _itimer pace = {.interval_nsec = 0},
                       burst = {.interval_nsec = interval},
                       anchor = {.interval_nsec = 0};
        struct expiry_rec e0, e;
        uint64_t now;

        if (s == 0)
            wheel_warming = 0;
        if (expiry_read(&e0) != 0 ||
            wheel_sync(CLOCK_MONOTONIC, EXPIRY_PACE_AFTER_NS, &now) != 0) {
            failed = 1;
            break;
        }
        if (interval)
            burst.interval_nsec = wheel_period_up(interval) +
                                  (uint64_t) (1 + (s + WARMUP) % 3) *
                                      wheel_slot_ns;
        pace.nsec = now + EXPIRY_PACE_AFTER_NS;
        burst.nsec = pace.nsec + EXPIRY_BURST_GAP_NS;
        /* As late in the burst's slot as the margin allows, so that the record
         * is read and the anchor disarmed before it is due; an anchor that
         * fires first replaces the record, and its sample is dropped.
         */
        anchor.nsec = (burst.nsec / wheel_slot_ns + 1) * wheel_slot_ns -
                      EXPIRY_BURST_ANCHOR_NS;
        /* A warmup sample, which keeps nothing, is not put in place. */
        if (!wheel_warming && anchor.nsec <= burst.nsec + EXPIRY_SETTLE_NS) {
            printf("icount-gate: FAIL %s: the anchor falls past the burst's "
                   "slot (%llu ns slots)\n",
                   row, (unsigned long long) wheel_slot_ns);
            failed = 1;
            break;
        }
        for (int i = 1; i <= EXPIRY_BURST; i++)
            failed |= __timer_settime((timer_t) ids[i], TIMER_ABSTIME, &burst,
                                      NULL) != 0;
        failed |= __timer_settime((timer_t) ids[ANCHOR], TIMER_ABSTIME, &anchor,
                                  NULL) != 0;
        failed |= __timer_settime((timer_t) ids[0], TIMER_ABSTIME, &pace, NULL) != 0;
        failed |= spin_until(burst.nsec + EXPIRY_SETTLE_NS) != 0;
        failed |= expiry_read(&e) != 0;
        failed |= __timer_settime((timer_t) ids[ANCHOR], 0, &off, NULL) != 0;
        if (failed || s < 0)
            continue;
        recs[s] = e;
        for (int g = 0; g < SEGS; g++)
            v[g][s] = UINT64_MAX;

        /* The pacing timer's expiry and the burst's each publish a record; the
         * burst's walk visits its one slot and stops at the cap, after its last
         * fire.
         */
        if (!e.torn && e.seq >= e0.seq + 2 && e.others == 0 &&
            e.fires == EXPIRY_BURST && e.slots == 1 &&
            e.timers == EXPIRY_BURST && rebuild_arranged(&e)) {
            v[SEG_WALK][s] = e.walk;
            v[SEG_RECOMPUTE][s] = e.recompute;
            v[SEG_DRAIN][s] = e.drain;
        }
    }
    wheel_warming = 0;
    while (made > 0)
        (void) __timer_destroy((timer_t) ids[--made]);
    if (failed) {
        printf("icount-gate: FAIL %s: a timer call or the record read "
               "failed\n",
               row);
        return SEGS;
    }
    fails = expiry_rows(row, v, recs);
    return fails;
}

/* A full rotation: the probe sleeps to an absolute deadline more than a wheel
 * period away with `load` far timers in every slot, and nothing else wakes the
 * hart meanwhile, so the expiry that ends the sleep finds every slot of the
 * queue due and visits each, examining the timer at its head. It fires the
 * sleep's own timeout, the one timer due. An anchor timer due a little after
 * the sleep, in its slot, keeps that slot occupied ahead of the far timers, so
 * the earliest timer, the anchor or a system timer at that slot's head, is
 * found in the first slot the rebuild reads (rebuild_arranged). The probe
 * disarms the anchor as soon as it wakes, before it can fire and replace the
 * record.
 */
#define EXPIRY_ROTATION_SLEEP_NS ((uint64_t) 20000000)
#define EXPIRY_ANCHOR_AFTER_NS ((uint64_t) 400000)

static int row_expiry_rotation(int load, const char *row)
{
    static uint64_t v[SEGS][ATTEMPTS];
    static struct expiry_rec recs[ATTEMPTS];
    struct _itimer off = {.nsec = 0, .interval_nsec = 0};
    struct sigevent ev;
    int anchor, failed = 0;

    if (timer_load_to(load) != 0)
        return SEGS;
    SIGEV_NONE_INIT(&ev);
    if ((anchor = __timer_create(CLOCK_MONOTONIC, &ev)) == -1)
        return SEGS;
    wheel_warming = 1;
    for (int s = -WARMUP; !failed && s < ATTEMPTS; s++) {
        struct _itimer at = {.interval_nsec = 0};
        struct expiry_rec e0, e;
        struct timespec ts;
        uint64_t now, wake;

        if (s == 0)
            wheel_warming = 0;
        if (expiry_read(&e0) != 0 ||
            wheel_sync(CLOCK_MONOTONIC, EXPIRY_ROTATION_SLEEP_NS, &now) != 0) {
            failed = 1;
            break;
        }
        wake = now + EXPIRY_ROTATION_SLEEP_NS;
        at.nsec = wake + EXPIRY_ANCHOR_AFTER_NS;
        ts.tv_sec = (time_t) (wake / TIMER_NS);
        ts.tv_nsec = (long) (wake % TIMER_NS);
        failed |= __timer_settime((timer_t) anchor, TIMER_ABSTIME, &at, NULL) != 0;
        failed |= clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &ts, NULL) != 0;
        failed |= __timer_settime((timer_t) anchor, 0, &off, NULL) != 0;
        failed |= expiry_read(&e) != 0;
        if (failed || s < 0)
            continue;
        recs[s] = e;
        for (int g = 0; g < SEGS; g++)
            v[g][s] = UINT64_MAX;

        /* One rotation of the monotonic queue: no timer on another queue, so
         * every slot visited is of it, each slot visited once, its head
         * examined, and the sleep's timeout the one timer fired.
         */
        if (!e.torn && e.seq > e0.seq && e.others == 0 && e.fires == 1 &&
            e.slots == WHEEL_SLOTS && e.timers == WHEEL_SLOTS + 1 &&
            rebuild_arranged(&e)) {
            v[SEG_WALK][s] = e.walk;
            v[SEG_RECOMPUTE][s] = e.recompute;
            v[SEG_DRAIN][s] = e.drain;
        }
    }
    wheel_warming = 0;
    (void) __timer_destroy((timer_t) anchor);
    if (failed) {
        printf("icount-gate: FAIL %s: a sleep or the record read failed\n", row);
        return SEGS;
    }
    return expiry_rows(row, v, recs);
}

/* ---- timer fire row: the clock interrupt that fires the earliest timer ---- */

/* A thread spinning on the counter sees the interrupt as one gap between two
 * consecutive reads: trap entry, the wheel walk with the lock held and
 * interrupts off, the rebuild of the cached earliest deadline (a walk of every
 * armed timer, run because a timer fired), delivery, and the return. The gap is
 * measured with `load` other timers armed behind the one that fires.
 *
 * It is reported, not gated: where the interrupt lands against the time
 * counter's step moves the count by a few tens of instructions from sample to
 * sample, so too few samples agree on the lowest for the gate's rule. The lowest
 * and the number of samples at it are printed as an info line.
 */
#define TIMER_FIRE_AFTER_NS ((uint64_t) 300000)
#define TIMER_FIRE_WINDOW 400000 /* instructions spun per sample */
#define TIMER_GAP_MIN 40         /* instructions: above a loop step */

static int row_timer_fire(int load, uint64_t *out, const char *name)
{
    struct sigevent ev;
    uint64_t v[ATTEMPTS], low;
    int id, missed = 0, same = 0;

    if (timer_load_to(load) != 0)
        return -2;
    SIGEV_NONE_INIT(&ev);
    id = __timer_create(CLOCK_MONOTONIC, &ev);
    if (id == -1)
        return -2;
    for (int s = -WARMUP; s < ATTEMPTS; s++) {
        uint64_t base, last, now, gap = 0;

        wheel_warming = s < 0;
        sync_to_tick();
        if (timer_probe_arm(id, TIMER_FIRE_AFTER_NS) != 0) {
            wheel_warming = 0;
            (void) __timer_destroy((timer_t) id);
            return -3;
        }
        base = last = rd_instret();
        do {
            now = rd_instret();
            if (now - last > TIMER_GAP_MIN * scale && now - last > gap)
                gap = now - last;
            last = now;
        } while ((now - base) / scale < TIMER_FIRE_WINDOW);
        if (s < 0)
            continue;
        if (gap == 0) {
            missed++;
            v[s] = UINT64_MAX;
        } else {
            v[s] = net_count(0, gap + empty_cost);
        }
    }
    (void) __timer_destroy((timer_t) id);
    (void) settled(v, ATTEMPTS, &low);
    for (int i = 0; i < ATTEMPTS; i++)
        same += v[i] == low;
    printf("icount-gate: info %s lowest %llu at %d of %d samples\n", name,
           (unsigned long long) low, same, ATTEMPTS);
    *out = low;
    return scale_inexact || missed ? -1 : 0;
}

/* The rows whose server receives, once with each forced failure, after the
 * gated rows so their counts are not touched. Every row must name the failure
 * forced on it (want); the row with a server below the client stops it with no
 * send, so it has no stop send to force. Returns the rows that did not.
 */
static int forced_rows(int want, const char *what)
{
    uint64_t n;
    int rows = 0, named = 0;

    rows++, named += row_ipc(&n, SERVER_PRIO, "ipc round trip") == want;
    if (fail_receive)
        rows++, named += row_ipc(&n, PROBE_PRIO - 1, "ipc donate round trip") == want;
    rows++, named += row_copy(&n, "ipc stepped copy", COPY_STEPPED, COPY_PLAIN) == want;
    for (unsigned k = 0; k < sizeof sweep / sizeof *sweep; k++)
        rows++, named += row_copy(&n, sweep[k].what, sweep[k].size, COPY_PLAIN) == want;
    rows++, named += row_copy(&n, "ipc reply claim", CLAIM_SIZE, COPY_CLAIM) == want;
    printf("icount-gate: %s%s named by %d of %d rows\n", named == rows ? "" : "FAIL ",
           what, named, rows);
    return rows - named;
}

static int forced_failures(void)
{
    int fails;

    fail_receive = 1;
    fails = forced_rows(ROW_RECV_FAILED, "forced receive failure");
    fail_receive = 0;
    fail_stop = 1;
    fails += forced_rows(ROW_STOP_FAILED, "forced stop send failure");
    fail_stop = 0;
    return fails;
}

/* rows of paths outside message passing */

/* Below a count this low the first FP instruction ran without its trap. */
#define FPU_TRAP_MIN 20

static uint64_t fpu_sample;

/* The first FP instruction of a new thread, which starts with FP off and takes
 * the first-use trap (fpu_first_use): the trap, the load of the thread's save
 * area into the registers, and the retried instruction.
 */
static void *fpu_row_body(void *arg)
{
    uint64_t t0, t1;

    (void) arg;
    t0 = rd_instret();
    __asm__ volatile("fadd.d ft0, ft0, ft0" ::: "ft0", "memory");
    t1 = rd_instret();
    fpu_sample = net_count(t0, t1);
    return NULL;
}

/* One thread per sample, made and joined outside its bracket, which is the
 * thread's own: MEASURE_ROW cannot hold it.
 */
static int row_fpu_first_use(uint64_t *out)
{
    uint64_t v[ATTEMPTS], low;

    for (int s = -WARMUP; s < ATTEMPTS; s++) {
        pthread_t t;

        sync_to_tick();
        if (pthread_create(&t, NULL, fpu_row_body, NULL) != 0 ||
            pthread_join(t, NULL) != 0) {
            printf("icount-gate: FAIL fpu-first-use: a create or join failed\n");
            return -3;
        }
        if (s >= 0)
            v[s] = fpu_sample;
    }
    if (!settled(v, ATTEMPTS, &low) || scale_inexact) {
        print_samples("fpu first use", v, ATTEMPTS);
        return -1;
    }
    *out = low;
    if (low < FPU_TRAP_MIN) {
        printf("icount-gate: FAIL fpu-first-use: %llu instructions, the first FP "
               "instruction did not trap\n", (unsigned long long) low);
        return -3;
    }
    return 0;
}

/* A watchdog for the rows that wait on a peer which may never answer: a thread
 * above the probe that sleeps until a deadline and, on reaching it, runs the
 * row's action, which ends the probe's wait, and marks the row failed. It is
 * started before a row's first sample and stopped after its last, so its timer
 * is armed through every sample alike and nothing is armed or taken in a
 * bracket.
 */
#define WATCHDOG_SEC 30

static struct {
    sem_t done;
    pthread_t tid;
    void (*fire)(void);
    volatile int fired;
} watchdog;

static void *watchdog_run(void *arg)
{
    struct sched_param sp = {.sched_priority = SERVER_PRIO + 1};
    struct timespec ts;

    (void) arg;
    (void) __sched_set(0, 0, SCHED_FIFO, &sp);
    (void) clock_gettime(CLOCK_REALTIME, &ts);
    ts.tv_sec += WATCHDOG_SEC;
    while (sem_timedwait(&watchdog.done, &ts) == -1) {
        if (errno == EINTR)
            continue;
        watchdog.fired = 1;
        watchdog.fire();
        break;
    }
    return NULL;
}

static int watchdog_start(void (*fire)(void))
{
    watchdog.fired = 0;
    watchdog.fire = fire;
    if (sem_init(&watchdog.done, 0, 0) == -1)
        return -1;
    if (pthread_create(&watchdog.tid, NULL, watchdog_run, NULL) != EOK) {
        (void) sem_destroy(&watchdog.done);
        return -1;
    }
    return 0;
}

/* Returns whether the watchdog fired. */
static int watchdog_stop(void)
{
    (void) sem_post(&watchdog.done);
    (void) pthread_join(watchdog.tid, NULL);
    (void) sem_destroy(&watchdog.done);
    return watchdog.fired;
}

/* The signal a process sends itself through roottask. kill() of the caller's
 * own pid is taken in libc and never reaches the kernel, so the row sends the
 * _PROC_KILL message kill() sends for any other pid. Roottask checks the sender
 * and delivers the signal with kext_signal_deliver, a notification on this
 * process's system channel, which makes the system thread ready, and replies:
 * the bracket holds that, up to the reply. The system thread is below this one,
 * so it runs once this thread waits for the handler's post, outside the
 * bracket. That wait is not gated: one in every eight reads some 2150
 * instructions fewer than the rest, before the handler is entered, also with
 * each wait started right after a clock interrupt, and the period moved to
 * seven when a thread was added to the probe. Its counts, from the waits after
 * the warmup, are printed as an info line. Roottask replies with success also
 * when the delivery failed (it keeps no error but a missing channel), so a lost
 * signal would leave the wait blocked: the watchdog posts the semaphore in its
 * place, and the row fails.
 */
static sem_t signal_sem;
static int signal_sent, signal_waits;
static uint64_t signal_wait_v[ATTEMPTS];

static void signal_row_handler(int signo)
{
    (void) signo;
    (void) sem_post(&signal_sem);
}

static void signal_lost(void)
{
    (void) sem_post(&signal_sem);
}

static int signal_send_self(void)
{
    proc_kill_t msg;

    if (watchdog.fired)
        return -1;

    msg.i.type = _PROC_KILL;
    msg.i.zero = 0;
    msg.i.pid = (int32_t) getpid();
    msg.i.signo = SIGUSR1;
    if (msg_sendnc(ROOTTASK_COID, &msg.i, sizeof msg.i, 0, 0) == -1)
        return -1;
    signal_sent = 1; /* only a signal sent has a handler to wait for */
    return 0;
}

/* Let roottask workers return to receive after a reply. Restore the probe's
 * priority before counting any instructions.
 */
static int settle_receivers(void)
{
    struct sched_param low = {.sched_priority = 1},
                       sp = {.sched_priority = PROBE_PRIO};
    int rc;

    if (__sched_set(0, 0, SCHED_FIFO, &low) == -1)
        return -1;
    rc = sched_yield();
    if (__sched_set(0, 0, SCHED_FIFO, &sp) == -1)
        return -1;
    return rc;
}

/* Wait for the previous signal's handler outside the bracket. */
static int signal_settle(void)
{
    int rc = 0;

    if (watchdog.fired)
        return -1;
    if (signal_sent) {
        uint64_t t0 = rd_instret(), t1;
        int k = signal_waits++ - WARMUP;

        signal_sent = 0;
        rc = sem_wait(&signal_sem) != 0 || watchdog.fired ? -1 : 0;
        t1 = rd_instret();
        if (k >= 0 && k < ATTEMPTS)
            signal_wait_v[k] = net_count(t0, t1);
    }
    if (settle_receivers() != 0)
        return -1;
    return rc;
}

static int row_signal(uint64_t *out)
{
    struct sigaction sa;
    int failed = 0, rc;

    memset(&sa, 0, sizeof sa);
    sa.sa_handler = signal_row_handler;
    /* With SA_RESTART the handler does not end the wait on its semaphore. */
    sa.sa_flags = SA_RESTART;
    sigemptyset(&sa.sa_mask);
    if (sem_init(&signal_sem, 0, 0) == -1 || sigaction(SIGUSR1, &sa, NULL) == -1)
        return -2;
    if (watchdog_start(signal_lost) != 0)
        return -2;
    rc = MEASURE_ROW_PRE("signal sent to itself through roottask",
                         (void) (failed |= signal_settle() != 0),
                         (void) (failed |= signal_send_self() != 0), 0, out);
    failed |= signal_settle() != 0;
    if (watchdog_stop()) {
        printf("icount-gate: FAIL signal-self: a handler never ran\n");
        failed = 1;
    }
    if (!failed && signal_waits >= WARMUP + ATTEMPTS)
        print_samples("info signal handler wait, not gated,", signal_wait_v, ATTEMPTS);

    /* The handler stays installed, as a signal that came late would otherwise
     * meet the default action and end the probe.
     */
    if (failed) {
        printf("icount-gate: FAIL signal-self: a send or a wait for its handler "
               "failed\n");
        return -3;
    }
    return rc;
}

/* A signal the calling thread sends itself: pthread_kill runs the handler before
 * it returns, without roottask or the system thread, so the bracket holds
 * libc's whole delivery.
 */
static volatile sig_atomic_t thread_signal_runs;

static void thread_signal_handler(int signo)
{
    (void) signo;
    thread_signal_runs++;
}

static int row_signal_thread(uint64_t *out)
{
    struct sigaction sa, old;
    pthread_t self = pthread_self();
    int failed = 0, rc;

    memset(&sa, 0, sizeof sa);
    sa.sa_handler = thread_signal_handler;
    sa.sa_flags = SA_RESTART;
    sigemptyset(&sa.sa_mask);
    if (sigaction(SIGUSR2, &sa, &old) == -1)
        return -2;
    rc = MEASURE_ROW("signal sent to the calling thread",
                     (void) (failed |= pthread_kill(self, SIGUSR2) != 0), out);
    (void) sigaction(SIGUSR2, &old, NULL);
    if (failed || thread_signal_runs != WARMUP + ATTEMPTS) {
        printf("icount-gate: FAIL signal-thread-self: %d of %d handlers ran\n",
               (int) thread_signal_runs, WARMUP + ATTEMPTS);
        return -3;
    }
    return rc;
}

/* A sync chain shared with a waiter on another semaphore. The chain is picked
 * by key bits 4 to 10 exclusive-or'd with bits 13 to 19 (sync_chain_idx), so
 * two semaphores 2048 bytes apart in one page share a chain wherever the page
 * lands. The semaphore round trip runs on the first of such a pair, with a
 * thread of its own waiting on the second: the wait's enqueue and the post's
 * search for a waiter each step past it. As in the round trip row, a chain that
 * some other process's waiter shares adds steps, so the row runs SYNC_PAIRS
 * places in the page and keeps the lowest settled count.
 */
#define CHAIN_PAGE 4096
#define CHAIN_SHARE ((size_t) 2048)

static union {
    sem_t sem;
    char bytes[CHAIN_PAGE];
} chain_page __attribute__((aligned(CHAIN_PAGE)));

static sem_t *chain_sem(size_t off)
{
    return (sem_t *) (void *) (chain_page.bytes + off);
}

static void *chain_bystander(void *arg)
{
    (void) sem_wait(arg);
    return NULL;
}

static int row_sync_shared(uint64_t *out)
{
    uint64_t settled_low = UINT64_MAX, any_low = UINT64_MAX;

    for (int i = 0; i < SYNC_PAIRS; i++) {
        size_t off = (size_t) i * 2 * sizeof(sem_t);
        sem_t *pair = chain_sem(off), *other = chain_sem(off + CHAIN_SHARE);
        pthread_t tid;
        uint64_t n;
        int rc;

        if (sem_init(other, 0, 0) == -1 ||
            pthread_create(&tid, NULL, chain_bystander, other) != EOK)
            return -2;
        sched_yield(); /* the bystander runs and waits */
        rc = row_sync_pair(pair, 0, &n);
        (void) sem_post(other);
        pthread_join(tid, NULL);
        (void) sem_destroy(other);
        if (rc == -2)
            return rc;
        if (rc == 0 && n < settled_low)
            settled_low = n;
        if (n < any_low)
            any_low = n;
    }
    if (settled_low != UINT64_MAX) {
        *out = settled_low;
        return 0;
    }
    *out = any_low;
    return -1;
}

/* One whole anonymous mmap of 256 KiB, and its munmap: roottask's work, its
 * page-table calls and the kernel's, as the caller sees them. Every page is
 * backed at the mmap (there is no demand paging), so the mapping needs no
 * mlock, which libc answers without a kernel call. The size keeps the map's
 * bracket well under the 1 ms clock period, so that most samples take no clock
 * interrupt; at 1 MiB every sample took one. Every sample maps the same range,
 * at a hint, which the sample before it unmapped, so the map row's unmap and
 * the unmap row's map are outside the bracket. A new range for each sample read
 * counts that moved by a few instructions from one sample to the next and never
 * settled. A mapping that does not take the hint fails the row.
 */
#define PTE_ROW_LEN ((size_t) 256 << 10)
#define PTE_ROW_AT ((uintptr_t) 0x08000000)

static int pte_row_err;
static uintptr_t pte_row_got;

static void *pte_row_map(void)
{
    void *p = mmap((void *) PTE_ROW_AT, PTE_ROW_LEN, PROT_READ | PROT_WRITE,
                   MAP_PRIVATE | MAP_ANON, -1, 0);

    if (p == MAP_FAILED) {
        pte_row_err = errno;
        return NULL;
    }
    if ((uintptr_t) p != PTE_ROW_AT) {
        pte_row_err = EADDRINUSE;
        pte_row_got = (uintptr_t) p;
        (void) munmap(p, PTE_ROW_LEN);
        return NULL;
    }
    return p;
}

static int row_pte(int unmap, uint64_t *out, const char *name)
{
    void *p = NULL;
    int failed = 0, rc;

    /* Removing the last receiver takes two fewer instructions than removing
     * one with a successor. Let workers rejoin the queue before each sample.
     */
    if (unmap) {
        rc = MEASURE_ROW_PRE(
            name,
            failed |= (p = pte_row_map()) == NULL || settle_receivers() != 0,
            failed |= munmap(p, PTE_ROW_LEN) != 0, 0, out);
    } else {
        rc = MEASURE_ROW_PRE(name,
                             failed |= (p && munmap(p, PTE_ROW_LEN) != 0) ||
                                       settle_receivers() != 0,
                             failed |= (p = pte_row_map()) == NULL, 0, out);
        if (p)
            failed |= munmap(p, PTE_ROW_LEN) != 0;
    }
    if (failed) {
        if (pte_row_err)
            printf("icount-gate: FAIL %s: map failed (%s, mapped at %#lx)\n",
                   name, strerror(pte_row_err), (unsigned long) pte_row_got);
        else
            printf("icount-gate: FAIL %s: unmap or receiver setup failed\n",
                   name);
        return -3;
    }
    return rc;
}

/* An anonymous mmap of one page and its munmap, by a process that keeps maps
 * others below it. roottask lists a process's anonymous memory in address order
 * and finds the page's place on the list through an index, so the two rows, a
 * few mappings and many, differ by what each kept mapping adds. Every other
 * mapping is read-only, so that no two become one.
 */
#define KEPT_AT (PTE_ROW_AT - 0x200000)
#define KEPT_PAGE ((size_t) 4096)

static int kept_map(uintptr_t at, int prot)
{
    void *p = mmap((void *) at, KEPT_PAGE, prot, MAP_PRIVATE | MAP_ANON, -1, 0);

    if (p == MAP_FAILED) {
        pte_row_err = errno;
        return -1;
    }
    if ((uintptr_t) p != at) {
        pte_row_err = EADDRINUSE;
        pte_row_got = (uintptr_t) p;
        (void) munmap(p, KEPT_PAGE);
        return -1;
    }
    return 0;
}

static int row_map_kept(int maps, uint64_t *out, const char *name)
{
    int kept = 0, failed = 0, rc = -1;

    while (kept < maps &&
           kept_map(KEPT_AT + (uintptr_t) kept * KEPT_PAGE,
                    PROT_READ | (kept & 1 ? PROT_WRITE : 0)) == 0)
        kept++;
    /* As in row_pte, start each sample with the workers back in receive. */
    if (kept == maps)
        rc = MEASURE_ROW_PRE(name, failed |= settle_receivers() != 0,
                             failed |= kept_map(PTE_ROW_AT, PROT_READ | PROT_WRITE) != 0 ||
                                       munmap((void *) PTE_ROW_AT, KEPT_PAGE) != 0,
                             0, out);
    else
        failed = 1;
    for (int i = 0; i < kept; i++)
        failed |= munmap((void *) (KEPT_AT + (uintptr_t) i * KEPT_PAGE), KEPT_PAGE) != 0;
    if (failed) {
        printf("icount-gate: FAIL %s: map, unmap or receiver setup failed "
               "(%s, mapped at %#lx)\n",
               name, strerror(pte_row_err), (unsigned long) pte_row_got);
        return -3;
    }
    return rc;
}

/* A round trip to a server in another process, so each sample switches the
 * address space twice (as_switch). The server is this program, started with
 * SWITCH_SERVER_ARG and the chid of a channel it sends its own chid to; it
 * echoes each message and ends on a failed receive or reply. Every send and its
 * echo are checked, the echo outside the bracket, each into a buffer filled
 * with ECHO_FILL first, so that a reply short of the zero-padded message fails.
 * The watchdog, armed once the spawn has returned and until the server's exit,
 * kills a server that stops answering, which fails the send waiting on it.
 */
#define SELF_PATH "/bin/icount-gate"
#define SWITCH_SERVER_ARG "--switch-server"
#define SWITCH_STOP "stop"
#define SWITCH_WAIT_NS ((uint64_t) 10 * 1000000000)
#define ECHO_FILL 0xa5

/* Both halves of the exchange run inside the bracket, so neither is inlined
 * into main: their code would follow the register pressure of whatever main
 * holds (one spill and reload around the send moved the row by 2).
 */
__attribute__((noinline)) static int switch_server(const char *arg)
{
    struct sched_param sp = {.sched_priority = SERVER_PRIO};
    char buf[8];
    int chid, coid;

    if (__sched_set(0, 0, SCHED_FIFO, &sp) == -1 || (chid = channel_create(0)) == -1)
        return EXIT_FAILURE;
    coid = connect_attach((uint32_t) 0, getppid(), atoi(arg), RTMUX_SIDE_CHANNEL, 0);
    if (coid == -1 || msg_send(coid, &chid, sizeof chid, NULL, 0) == -1)
        return EXIT_FAILURE;
    (void) __connect_detach((uint64_t) coid);
    for (;;) {
        int rcvid = msg_receive(chid, buf, sizeof buf, NULL);

        if (rcvid == -1)
            return EXIT_FAILURE;
        if (rcvid == 0)
            continue; /* a notification */
        if (msg_reply(rcvid, 0, buf, sizeof buf) == -1)
            return EXIT_FAILURE;
        if (!memcmp(buf, SWITCH_STOP, sizeof SWITCH_STOP))
            return EXIT_SUCCESS;
    }
}

static pid_t switch_pid;

static void switch_lost(void)
{
    (void) kill(switch_pid, SIGKILL);
}

__attribute__((noinline)) static int row_switch(uint64_t *out)
{
    char arg[16], sbuf[8] = "icount", rbuf[8], stop[8] = SWITCH_STOP;
    char *argv[] = {SELF_PATH, SWITCH_SERVER_ARG, arg, NULL};
    struct _msg_info info;
    uint64_t ns = SWITCH_WAIT_NS;
    int rchid, chid, rcvid, coid = -1, status, rc = -2, failed = 0;
    pid_t pid;

    if ((rchid = channel_create(0)) == -1)
        return -2;
    snprintf(arg, sizeof arg, "%d", rchid);
    if (posix_spawn(&pid, SELF_PATH, NULL, NULL, argv, NULL) != 0) {
        (void) channel_destroy(rchid);
        return -2;
    }
    switch_pid = pid;
    if (watchdog_start(switch_lost) != 0) {
        (void) kill(pid, SIGKILL);
        (void) waitpid(pid, &status, 0);
        (void) channel_destroy(rchid);
        return -2;
    }
    if (__timer_timeout(CLOCK_MONOTONIC, RTMUX_TIMEOUT_RECEIVE, NULL, &ns, NULL) == -1 ||
        (rcvid = msg_receive(rchid, &chid, sizeof chid, &info)) <= 0 || info.pid != pid) {
        printf("icount-gate: FAIL process-switch: the server never sent its channel\n");
        goto out;
    }
    (void) msg_reply(rcvid, 0, NULL, 0);
    coid = connect_attach((uint32_t) 0, pid, chid, RTMUX_SIDE_CHANNEL, 0);

    /* Once, outside the bracket: a send that fails would measure the failure.
     */
    memset(rbuf, ECHO_FILL, sizeof rbuf);
    if (coid == -1 || msg_send(coid, sbuf, 8, rbuf, 8) == -1 || memcmp(rbuf, sbuf, 8)) {
        printf("icount-gate: FAIL process-switch: a send outside the bracket failed\n");
        goto out;
    }
    /* Before each sample the echo of the one before is checked and the buffer
     * filled again.
     */
    rc = MEASURE_ROW_PRE("round trip to another process",
                         ((void) (failed |= memcmp(rbuf, sbuf, 8) != 0),
                          (void) memset(rbuf, ECHO_FILL, sizeof rbuf)),
                         (void) (failed |= msg_send(coid, sbuf, 8, rbuf, 8) == -1), 0,
                         out);
    if (failed || memcmp(rbuf, sbuf, 8)) {
        printf("icount-gate: FAIL process-switch: a measured send failed or its echo "
               "differed\n");
        rc = -3;
    }
    memset(rbuf, ECHO_FILL, sizeof rbuf);
    if (msg_send(coid, stop, sizeof stop, rbuf, sizeof rbuf) == -1 ||
        memcmp(rbuf, stop, sizeof stop)) {
        printf("icount-gate: FAIL process-switch: the send that stops the server failed\n");
        rc = ROW_STOP_FAILED;
    }
out:
    if (rc == -2 || rc == ROW_STOP_FAILED)
        (void) kill(pid, SIGKILL);
    if (coid != -1)
        (void) __connect_detach((uint64_t) coid);
    if (waitpid(pid, &status, 0) != pid ||
        (rc != -2 && rc != ROW_STOP_FAILED &&
         (!WIFEXITED(status) || WEXITSTATUS(status) != EXIT_SUCCESS))) {
        printf("icount-gate: FAIL process-switch: the server did not exit cleanly\n");
        rc = -3;
    }
    if (watchdog_stop()) {
        printf("icount-gate: FAIL process-switch: the server stopped answering\n");
        rc = -3;
    }
    (void) channel_destroy(rchid);
    return rc;
}

/* ---- thread row: a thread created, run, exited and joined ---- */

static void *thread_row_body(void *arg)
{
    return arg;
}

/* pthread_create with default attributes, then pthread_join: the create, the
 * new thread's start and return, its exit and reap (thread_destroy), and the
 * join's wake. The thread runs at the probe's priority, so it first runs when
 * the join blocks.
 */
static int thread_create_join(void)
{
    pthread_t t;

    if (pthread_create(&t, NULL, thread_row_body, NULL) != 0)
        return -1;
    return pthread_join(t, NULL) != 0 ? -1 : 0;
}

/* Each sample allocates kernel objects, the thread and its timeout timer among
 * them, and frees them again. A type's freed objects stay in its pool unless
 * the pool holds more than the most in use during the type's last 100
 * allocations, and the excess goes back to the kernel heap; an allocation from
 * an empty pool grows it from the heap (object_alloc_common and
 * object_free_track_heap_common). A heap call walks the heap's first-fit free
 * list, whose length the whole boot set, so a sample that makes one reads a
 * count that any change to the boot image moves: the firmware, or the size of a
 * program in the image. 56 samples need not span a 100-allocation window, so
 * whether they did was left to how many objects the boot had allocated before.
 *
 * Before the row, outside its bracket: TIMER_DRAIN timers made and destroyed
 * one at a time bring the timer pool down to its floor (the timed-wait rows
 * leave 256 spare, of which every later timer freed would return one to the
 * heap), and SOUL_SETTLE threads made and joined one at a time span a whole
 * window, after which each pool keeps what one thread uses. Every sample then
 * takes its objects from the pools and gives them back, with no heap call.
 */
#define TIMER_DRAIN (2 * (TIMER_LOAD_MAX + TIMED_BG_MAX))
#define SOUL_SETTLE 128

static int soul_settle(void)
{
    struct sigevent ev = {.sigev_notify = SIGEV_NONE};

    for (int i = 0; i < TIMER_DRAIN; i++) {
        int id = __timer_create(CLOCK_MONOTONIC, &ev);

        if (id == -1)
            return -1;
        (void) __timer_destroy((timer_t) id);
    }
    for (int i = 0; i < SOUL_SETTLE; i++) {
        if (thread_create_join() != 0)
            return -1;
    }
    return 0;
}

static int row_thread(uint64_t *out)
{
    int failed = 0, rc;

    if (soul_settle() != 0) {
        printf("icount-gate: FAIL thread-create-join: the pools could not be "
               "settled\n");
        return -3;
    }
    rc = MEASURE_ROW("thread create and join",
                     (void) (failed |= thread_create_join()), out);
    if (failed) {
        printf("icount-gate: FAIL thread-create-join: a create or join "
               "failed\n");
        return -3;
    }
    return rc;
}

/* ---- spawn rows: a program spawned and waited for ---- */

/* posix_spawn of path with no file actions or attributes, then waitpid for its
 * exit: the load, the child's run to exit, and the teardown roottask does
 * before it answers the wait, the unmap of the address space among it. The
 * final reap comes after that answer, so it may fall outside the bracket. The
 * two fixtures differ only in 8 MiB of bss the child never touches, so the
 * difference between the rows is what that bss costs from spawn to wait return.
 */
static int spawn_wait(const char *path)
{
    char *argv[] = {(char *) path, NULL};
    pid_t pid;
    int status;

    if (posix_spawn(&pid, path, NULL, NULL, argv, NULL) != 0)
        return -1;
    if (waitpid(pid, &status, 0) != pid)
        return -1;
    return WIFEXITED(status) && WEXITSTATUS(status) == 0 ? 0 : -1;
}

static int cmp_u64(const void *a, const void *b)
{
    uint64_t x = *(const uint64_t *) a, y = *(const uint64_t *) b;

    return (x > y) - (x < y);
}

/* The spawn rows are reported, not gated: a spawn crosses roottask's allocators
 * and the process table, whose state moves from one spawn to the next, so its
 * count moves by tens of thousands of instructions between samples and too few
 * agree on the lowest for the gate's rule. The lowest, the number of samples at
 * it and the median (the mean of the two middle samples, rounded down) are
 * printed as an info line. A spawn or wait that fails is a failure.
 */
static int row_spawn(const char *path, const char *name)
{
    uint64_t v[ATTEMPTS], low;
    int failed = 0, same = 0;

    for (int s = -WARMUP; s < ATTEMPTS; s++) {
        sync_to_tick();
        uint64_t t0 = rd_instret();
        failed |= spawn_wait(path);
        uint64_t t1 = rd_instret();
        if (s >= 0)
            v[s] = net_count(t0, t1);
    }
    if (failed) {
        printf("icount-gate: FAIL %s: a spawn or wait failed\n", name);
        return -3;
    }
    (void) settled(v, ATTEMPTS, &low);
    for (int i = 0; i < ATTEMPTS; i++)
        same += v[i] == low;
    qsort(v, ATTEMPTS, sizeof v[0], cmp_u64);
    printf("icount-gate: info %s lowest %llu at %d of %d samples, median %llu\n",
           name, (unsigned long long) low, same, ATTEMPTS,
           (unsigned long long) ((v[ATTEMPTS / 2 - 1] + v[ATTEMPTS / 2]) / 2));
    return scale_inexact ? -1 : 0;
}

/* Print a settled row's line; returns 1 for a row that failed. */
static int row_print(int rc, const char *row, uint64_t n)
{
    if (rc != 0)
        return 1;
    printf("icount-gate: row %s count %llu samples %d identical\n", row,
           (unsigned long long) n, SAMPLES);
    return 0;
}

int main(int argc, char *argv[])
{
    struct sched_param sp = {.sched_priority = PROBE_PRIO};
    uint64_t n, sync_alone;
    int shift, rc, fails = 0;

    if (argc == 3 && !strcmp(argv[1], SWITCH_SERVER_ARG))
        return switch_server(argv[2]);
    shift = cmdline_icount_shift();
    if (shift < 0) {
        printf("icount-gate: FAIL the boot line has no rtmux.icount=; "
               "the instruction counter is not exposed or not exact\n");
        return EXIT_FAILURE;
    }
    if (__sched_set(0, 0, SCHED_FIFO, &sp) == -1) {
        printf("icount-gate: FAIL set priority: %s\n", strerror(errno));
        return EXIT_FAILURE;
    }
    if (calibrate(shift) != 0)
        return EXIT_FAILURE;
    if (wheel_init() != 0) {
        printf("icount-gate: FAIL clock_getres: %s\n", strerror(errno));
        return EXIT_FAILURE;
    }
    printf("icount-gate: info timer wheel slot %llu ns\n",
           (unsigned long long) wheel_slot_ns);

    rc = MEASURE_ROW("null kcall", (void) null_kcall(), &n);
    if (rc == 0)
        printf("icount-gate: row null-kcall count %llu samples %d identical\n",
               (unsigned long long) n, SAMPLES);
    else
        fails++;

    rc = row_yield(&n);
    if (rc == 0)
        printf("icount-gate: row yield-roundtrip count %llu samples %d "
               "identical\n",
               (unsigned long long) n, SAMPLES);
    else
        fails++;

    rc = row_ipc(&n, SERVER_PRIO, "ipc round trip");
    if (rc == 0)
        printf("icount-gate: row ipc-roundtrip count %llu samples %d "
               "identical\n",
               (unsigned long long) n, SAMPLES);
    else
        fails++;

    /* A server below the client takes the client's priority for the call. */
    rc = row_ipc(&n, PROBE_PRIO - 1, "ipc donate round trip");
    if (rc == 0)
        printf("icount-gate: row ipc-donate-roundtrip count %llu samples %d "
               "identical\n",
               (unsigned long long) n, SAMPLES);
    else
        fails++;

    rc = row_notification(&n);
    if (rc == 0)
        printf("icount-gate: row notification-roundtrip count %llu samples %d "
               "identical\n",
               (unsigned long long) n, SAMPLES);
    else
        fails++;

    rc = row_sync(0, &n);
    if (rc == 0)
        printf("icount-gate: row sync-roundtrip count %llu samples %d "
               "identical\n",
               (unsigned long long) n, SAMPLES);
    else
        fails++;
    sync_alone = rc == 0 ? n : 0;

    rc = row_mutex(&n);
    if (rc == 0)
        printf("icount-gate: row mutex-blocked-roundtrip count %llu samples %d "
               "identical\n",
               (unsigned long long) n, SAMPLES);
    else
        fails++;

    {
        static const int backgrounds[] = {1, TIMED_BG_MAX};
        enum { N = sizeof backgrounds / sizeof backgrounds[0] };
        uint64_t counts[N];
        int settled_both = 1;

        for (int i = 0; i < N; i++) {
            rc = row_timed(backgrounds[i], &counts[i]);
            settled_both &= rc == 0;
            if (rc == 0)
                printf("icount-gate: row timed-wait-early-%d count %llu samples %d "
                       "identical\n",
                       backgrounds[i], (unsigned long long) counts[i], SAMPLES);
            else
                fails++;
        }
        if (settled_both && counts[0] != counts[1]) {
            printf("icount-gate: FAIL timed-wait-early: %llu instructions with %d "
                   "background timers, %llu with %d\n",
                   (unsigned long long) counts[0], backgrounds[0],
                   (unsigned long long) counts[1], backgrounds[1]);
            fails++;
        }
    }

    rc = row_object(&n);
    if (rc == 0)
        printf("icount-gate: row channel-create-destroy count %llu samples %d "
               "identical\n",
               (unsigned long long) n, SAMPLES);
    else
        fails++;

    rc = row_mqueue(&n);
    if (rc == 0)
        printf("icount-gate: row mqueue-roundtrip count %llu samples %d "
               "identical\n",
               (unsigned long long) n, SAMPLES);
    else
        fails++;

    rc = row_connect(&n);
    if (rc == 0)
        printf("icount-gate: row connection-lifecycle count %llu samples %d "
               "identical\n",
               (unsigned long long) n, SAMPLES);
    else
        fails++;

    rc = row_connect_reuse(&n);
    if (rc == 0)
        printf("icount-gate: row connection-reuse count %llu samples %d "
               "identical\n",
               (unsigned long long) n, SAMPLES);
    else
        fails++;

    rc = row_connect_cap(&n);
    if (rc == 0)
        printf("icount-gate: row connection-cap count %llu samples %d "
               "identical\n",
               (unsigned long long) n, SAMPLES);
    else
        fails++;

    rc = row_thread(&n);
    if (rc == 0)
        printf("icount-gate: row thread-create-join count %llu samples %d "
               "identical\n",
               (unsigned long long) n, SAMPLES);
    else
        fails++;

    rc = row_copy(&n, "ipc stepped copy", COPY_STEPPED, COPY_PLAIN);
    if (rc == 0)
        printf("icount-gate: row ipc-stepped-copy count %llu samples %d "
               "identical\n",
               (unsigned long long) n, SAMPLES);
    else
        fails++;

    /* The same send at three sizes, none longer than one piece of a transfer:
     * the 64 byte row takes the short message path, the others the transfer
     * path. The 8 byte row above is the floor.
     */
    for (unsigned k = 0; k < sizeof sweep / sizeof *sweep; k++) {
        rc = row_copy(&n, sweep[k].what, sweep[k].size, COPY_PLAIN);
        if (rc == 0)
            printf("icount-gate: row %s count %llu samples %d identical\n",
                   sweep[k].row, (unsigned long long) n, SAMPLES);
        else
            fails++;
    }

    rc = row_copy(&n, "ipc reply claim", CLAIM_SIZE, COPY_CLAIM);
    if (rc == 0)
        printf("icount-gate: row ipc-reply-claim count %llu samples %d "
               "identical\n",
               (unsigned long long) n, SAMPLES);
    else
        fails++;

    /* A disarm that is not the earliest walks nothing, and it is the floor for
     * the rows below: their samples that read no more than it are dropped (a
     * timer the system holds came due before ours, so ours was not the
     * earliest at its disarm). It is measured here with 1 other armed, and the
     * row that is gated is the one with 1024.
     */
    static const int timer_loads[] = {1, 16, 128, 1024};
    uint64_t nowalk = 0;

    rc = row_timer_disarm(1, 7200 * TIMER_NS, 0, &nowalk, "timer disarm floor");
    if (rc != 0)
        fails++;
    for (unsigned i = 0; i < sizeof timer_loads / sizeof timer_loads[0]; i++) {
        char name[48];

        snprintf(name, sizeof name, "timer disarm earliest, %d armed",
                 timer_loads[i]);
        rc = row_timer_disarm(timer_loads[i], TIMER_SOON_NS, nowalk, &n, name);
        if (rc == 0)
            printf("icount-gate: row timer-disarm-earliest-%d count %llu "
                   "samples %d identical\n",
                   timer_loads[i], (unsigned long long) n, SAMPLES);
        else
            fails++;
    }
    rc = row_timer_disarm(TIMER_LOAD_MAX, 7200 * TIMER_NS, 0, &n,
                          "timer disarm, not the earliest");
    if (rc == 0)
        printf("icount-gate: row timer-disarm-late count %llu samples %d "
               "identical\n",
               (unsigned long long) n, SAMPLES);
    else
        fails++;
    timer_unload();
    for (unsigned i = 0; i < sizeof timer_loads / sizeof timer_loads[0]; i++) {
        char name[48];

        snprintf(name, sizeof name, "timer arm in the middle, %d armed",
                 timer_loads[i]);
        rc = row_timer_arm_middle(timer_loads[i], &n, name);
        if (rc == 0)
            printf("icount-gate: row timer-arm-middle-%d count %llu samples "
                   "%d identical\n",
                   timer_loads[i], (unsigned long long) n, SAMPLES);
        else
            fails++;
    }
    /* The arm rows leave 1024 timers armed, one a millisecond, in every slot:
     * the load the full rotation walks past.
     */
    fails += row_expiry_rotation(TIMER_LOAD_MAX, "timer-expiry-rotation-1024");
    timer_unload();
    rc = row_timer_arm_same_slot(TIMER_LOAD_MAX, &n,
                                 "timer arm into one slot of 1024");
    if (rc == 0)
        printf("icount-gate: row timer-arm-same-slot-1024 count %llu samples "
               "%d identical\n",
               (unsigned long long) n, SAMPLES);
    else
        fails++;
    timer_unload();
    fails += row_expiry_burst(0, "timer-expiry-burst-51");
    fails += row_expiry_burst(EXPIRY_PERIOD_NS, "timer-expiry-periodic-51");

    for (unsigned i = 0; i < sizeof timer_loads / sizeof timer_loads[0]; i++) {
        char name[48];

        snprintf(name, sizeof name, "timer fire interrupt, %d armed",
                 timer_loads[i]);
        if (row_timer_fire(timer_loads[i], &n, name) != 0)
            fails++;
    }
    timer_unload();

    /* After the timer rows, so that the time these take does not move the timer
     * rows' place in the boot: their counts change once the system's own timers
     * do, a few seconds into it. Each row's result is taken in a statement of
     * its own, so that its count is stored before row_print reads it.
     */
    rc = row_fpu_first_use(&n);
    fails += row_print(rc, "fpu-first-use", n);
    rc = row_signal(&n);
    fails += row_print(rc, "signal-self", n);
    rc = row_sync_shared(&n);
    fails += row_print(rc, "sync-roundtrip-shared-chain", n);
    if (rc == 0 && sync_alone && n <= sync_alone) {
        printf("icount-gate: FAIL sync-roundtrip-shared-chain: %llu instructions, "
               "no more than the %llu of a chain of its own\n",
               (unsigned long long) n, (unsigned long long) sync_alone);
        fails++;
    }
    rc = row_pte(0, &n, "pte map of 256 KiB");
    fails += row_print(rc, "pte-map-256k", n);
    rc = row_pte(1, &n, "pte unmap of 256 KiB");
    fails += row_print(rc, "pte-unmap-256k", n);
    rc = row_switch(&n);
    fails += row_print(rc, "process-switch-roundtrip", n);
    rc = row_map_kept(32, &n, "map and unmap beside 32 kept mappings");
    fails += row_print(rc, "map-unmap-kept-32", n);
    rc = row_map_kept(200, &n, "map and unmap beside 200 kept mappings");
    fails += row_print(rc, "map-unmap-kept-200", n);
    rc = row_signal_thread(&n);
    fails += row_print(rc, "signal-thread-self", n);

    {
        static const struct {
            const char *path, *row;
        } spawns[] = {
            {"/bin/spawn-bss-0", "spawn-bss-0"},
            {"/bin/spawn-bss-8m", "spawn-bss-8m"},
        };

        for (unsigned i = 0; i < sizeof spawns / sizeof spawns[0]; i++)
            if (row_spawn(spawns[i].path, spawns[i].row) != 0)
                fails++;
    }

    fails += forced_failures();
    if (destroy_failures) {
        printf("icount-gate: FAIL %d channel destroy(s) failed: an id was destroyed "
               "twice\n", destroy_failures);
        fails++;
    }
    if (fails) {
        printf("icount-gate: FAIL %d row(s) or check(s) failed\n", fails);
        return EXIT_FAILURE;
    }
    printf("icount-gate: PASS\n");
    return EXIT_SUCCESS;
}
