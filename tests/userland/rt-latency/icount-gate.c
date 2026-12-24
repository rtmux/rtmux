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
 * round trip (two context switches), a direct message round trip (send,
 * receive and reply between two threads), the same with a server below the
 * client (priority donation), a notification sent and taken off again, a
 * contended mutex handed over between two threads, a message long enough to be
 * copied in steps, messages of three sizes and a server that reads and writes
 * its blocked client. Each is measured up to forty times, and a row is reported
 * only when at least ten samples give its lowest count. A timer interrupt that
 * lands in a bracket only adds instructions, so such a sample is higher and is
 * discarded; extra work on the path raises the lowest count itself and fails
 * the baseline. The lowest count is the warm path: work that runs in only some
 * samples, with warm-up and state otherwise the same, is not seen, and a row
 * that needs that is not gated here. The IPC and yield brackets span a blocked
 * endpoint, so they include the peer's executed segment; the report names that.
 * The counter reads instructions on QEMU 11 and 2^shift times that on QEMU 8.2;
 * calibration finds which and reports every count in instructions.
 *
 * Output lines, parsed by scripts/qemu-regress.sh:
 *   icount-gate: calibration key value
 *   icount-gate: row NAME count N samples 10 identical
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <pthread.h>
#include <sched.h>
#include <semaphore.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/rtmux-core.h>
#include <sys/syspage.h>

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
        int same_ = settled(v_, ATTEMPTS, &low_) && !scale_inexact;         \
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

/* ---- direct IPC row ---- */

static int ipc_chid;
static volatile int ipc_stop;

static void *ipc_server(void *arg)
{
    struct sched_param sp = {.sched_priority = (int) (intptr_t) arg};
    char buf[16];

    (void) __sched_set(0, 0, SCHED_FIFO, &sp);
    for (;;) {
        struct _msg_info info;
        int rcvid = msg_receive(ipc_chid, buf, sizeof buf, &info);

        if (rcvid == -1)
            return NULL;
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

    ipc_stop = 0;
    ipc_chid = channel_create(0);
    if (ipc_chid == -1)
        return -2;
    coid = connect_attach((uint32_t) 0, 0, ipc_chid, RTMUX_SIDE_CHANNEL, 0);
    if (coid == -1 ||
        pthread_create(&tid, NULL, ipc_server, (void *) (intptr_t) server_prio) != EOK)
        return -2;
    if (server_prio < PROBE_PRIO) {
        /* A server below this thread only runs once this one blocks: let it
         * lower its priority and reach its receive before the first send.
         */
        struct timespec ts = {0, 5000000};

        (void) nanosleep(&ts, NULL);
    }
    rc = MEASURE_ROW(name, (void) msg_send(coid, sbuf, 8, rbuf, 8),
                     out);
    if (server_prio < PROBE_PRIO) {
        /* Stopping a server below the client hangs the client after the
         * server's reply, so it is left blocked in its receive; the channel
         * and connection live until the probe exits.
         */
        return rc;
    }
    ipc_stop = 1;
    (void) msg_send(coid, sbuf, 8, rbuf, 8);
    pthread_join(tid, NULL);
    (void) __connect_detach((uint64_t) coid);
    (void) channel_destroy(ipc_chid);
    return rc;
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

/* One sample: post the peer's semaphore (it becomes ready, same priority, so
 * no preemption), wait on ours (this thread blocks on a sync chain, the peer
 * runs, posts and blocks again). It covers a sync wait, a wake and two
 * switches on one hart.
 */
static int row_sync_pair(sem_t *pair, uint64_t *out)
{
    pthread_t tid;
    int rc;

    if (sem_init(&pair[0], 0, 0) == -1 || sem_init(&pair[1], 0, 0) == -1)
        return -2;
    sem_stop = 0;
    if (pthread_create(&tid, NULL, sem_peer, pair) != EOK)
        return -2;
    sched_yield();
    rc = MEASURE_ROW("sync wait and wake round trip",
                     ((void) sem_post(&pair[0]), (void) sem_wait(&pair[1])),
                     out);
    sem_stop = 1;
    (void) sem_post(&pair[0]);
    pthread_join(tid, NULL);
    (void) sem_destroy(&pair[0]);
    (void) sem_destroy(&pair[1]);
    return rc;
}

static int row_sync(uint64_t *out)
{
    uint64_t settled_low = UINT64_MAX, any_low = UINT64_MAX;

    /* A settled pair wins over any unsettled one, whatever their counts. */
    for (int i = 0; i < SYNC_PAIRS; i++) {
        uint64_t n;
        int rc = row_sync_pair(sem_pairs[i], &n);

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
static int copy_chid;
static int copy_size;
static enum copy_mode copy_mode;
static volatile int copy_stop, copy_failed;

static void *copy_server(void *arg)
{
    struct sched_param sp = {.sched_priority = SERVER_PRIO};

    (void) arg;
    (void) __sched_set(0, 0, SCHED_FIFO, &sp);
    for (;;) {
        struct _msg_info info;
        int rcvid;

        if (copy_mode == COPY_CLAIM) {
            rcvid = msg_receive(copy_chid, copy_rcv, COPY_HEAD, &info);
            if (rcvid == -1)
                goto fail;
            if (!copy_stop &&
                (msg_read(rcvid, copy_rcv + COPY_HEAD, copy_size - COPY_HEAD,
                          COPY_HEAD) != copy_size - COPY_HEAD ||
                 msg_write(rcvid, copy_rcv, COPY_HEAD, 0) != COPY_HEAD))
                copy_failed = 1;
            (void) msg_reply(rcvid, 0, copy_rcv, 0);
        } else {
            rcvid = msg_receive(copy_chid, copy_rcv, (size_t) copy_size, &info);
            if (rcvid == -1)
                goto fail;
            (void) msg_reply(rcvid, 0, copy_rcv, COPY_HEAD);
        }
        if (copy_stop)
            return NULL;
    }
fail:
    /* A receive that fails would leave the client's next send without a
     * receiver; end the channel so that send fails and the row reports it.
     */
    copy_failed = 1;
    (void) channel_destroy(copy_chid);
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

    copy_stop = copy_failed = 0;
    copy_size = size;
    copy_mode = mode;
    memset(copy_snd, 0x5a, (size_t) size);
    copy_chid = channel_create(0);
    if (copy_chid == -1)
        return -2;
    coid = connect_attach((uint32_t) 0, 0, copy_chid, RTMUX_SIDE_CHANNEL, 0);
    if (coid == -1) {
        (void) channel_destroy(copy_chid);
        return -2;
    }
    if (pthread_create(&tid, NULL, copy_server, NULL) != EOK) {
        (void) __connect_detach((uint64_t) coid);
        (void) channel_destroy(copy_chid);
        return -2;
    }
    /* Once, outside the bracket: a send that fails would measure the failure.
     * The server is above this thread and waits in its receive; destroying the
     * channel ends it.
     */
    if (msg_send(coid, copy_snd, (size_t) size, rbuf, sizeof rbuf) == -1) {
        (void) __connect_detach((uint64_t) coid);
        (void) channel_destroy(copy_chid);
        pthread_join(tid, NULL);
        return -2;
    }
    rc = MEASURE_ROW(name, (void) msg_send(coid, copy_snd, (size_t) size, rbuf,
                                           sizeof rbuf),
                     out);
    copy_stop = 1;
    (void) msg_send(coid, copy_snd, (size_t) size, rbuf, sizeof rbuf);
    pthread_join(tid, NULL);
    (void) __connect_detach((uint64_t) coid);
    (void) channel_destroy(copy_chid);
    if (copy_failed) {
        printf("icount-gate: FAIL %s: a read or write of the client failed\n",
               name);
        return -3;
    }
    return rc;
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

int main(void)
{
    struct sched_param sp = {.sched_priority = PROBE_PRIO};
    uint64_t n;
    int shift = cmdline_icount_shift(), rc, fails = 0;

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

    rc = row_sync(&n);
    if (rc == 0)
        printf("icount-gate: row sync-roundtrip count %llu samples %d "
               "identical\n",
               (unsigned long long) n, SAMPLES);
    else
        fails++;

    rc = row_mutex(&n);
    if (rc == 0)
        printf("icount-gate: row mutex-blocked-roundtrip count %llu samples %d "
               "identical\n",
               (unsigned long long) n, SAMPLES);
    else
        fails++;

    rc = row_object(&n);
    if (rc == 0)
        printf("icount-gate: row channel-create-destroy count %llu samples %d "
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

    if (fails) {
        printf("icount-gate: FAIL %d row(s) not repeatable\n", fails);
        return EXIT_FAILURE;
    }
    printf("icount-gate: PASS\n");
    return EXIT_SUCCESS;
}
