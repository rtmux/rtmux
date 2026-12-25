/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * rt-abuse.c — `syscall_testing --rt-abuse`: a critical periodic task's
 * worst-case lateness under abuse, with a fault-containment scenario.
 *
 * The critical task is a process of its own (--rt-abuse-critical), SCHED_FIFO
 * above everything else here, waking on an absolute deadline advanced by one
 * period each time, as rt-latency does. Around it this process runs the abuse,
 * started before the first period and stopped after the last:
 *
 * - a CPU hog at every non-realtime priority, 1 to RTMUX_PRIO_SERVER - 1, the
 *   band below every system server. Each spins in bursts with a short sleep
 *   between them, so the lower ones get a hart too and the wakes add timer
 *   traffic; hogs at or above the servers would only starve the servers the
 *   scenario needs;
 * - the crash storm of crash-storm.c, one child after another;
 * - NVMe traffic: reads of the romfs partition and write-and-verify on the
 *   unused p7;
 * - console writes, in bursts;
 * - one filesystem fill, after the scenario below: /dev/shmem written until it
 *   refuses, held, released, before the last period.
 *
 * A quarter of the way in, the containment scenario: a server (--rt-abuse-server)
 * first tries an authority it was never granted and is denied, then faults on
 * a request; this process, as its supervisor, reaps it, finds the old
 * connection fails closed, starts a second generation and checks it answers,
 * and has the system logger record the recovery. Every step prints a
 * fault-event line (docs/fault-recovery.md); the critical task prints
 * critical-task lines and this process a kernel-alive line once every hart has
 * run a thread pinned to it after the abuse (docs/event-format.md).
 * scripts/rt-abuse-check.py checks their order and the figures.
 *
 * A deadline is missed when the task wakes more than RTA_BUDGET_NS after it.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <spawn.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/mman.h>
#include <sys/priority-bands.h>
#include <sys/rtmux-core.h>
#include <sys/slog.h>
#include <sys/virtio-mmio-msg.h>
#include <sys/wait.h>

#include "rt-latency/rtc-probe.h"
#include "test.h"

/* The QEMU functional budget, twice the worst case measured (docs/rt-budgets.md). */
#define RTA_BUDGET_NS 20000000L

enum {
    RTA_PERIODS = 10000,
    RTA_CRIT_PRIO = 60,       /* as rt-latency: above every driver IST */
    RTA_SUPERVISOR_PRIO = 40, /* the scenario, above all the load */
    RTA_LOAD_PRIO = RTMUX_PRIO_SERVER,
    RTA_FILL_PRIO = 30, /* a writer that takes the filesystem server from the rest */
    RTA_HOGS = RTMUX_PRIO_SERVER - 1, /* one at each of priorities 1..9 */
    RTA_HOG_BURST_NS = 4 * 1000 * 1000, /* half the time: nine hogs keep 4.5 harts busy */
    RTA_HOG_REST_MS = 4,
    RTA_CONTAIN_AT = RTA_PERIODS / 4, /* period the scenario starts at */
    RTA_SNAP_MARGIN = 50,             /* periods before the end the load is read */
    RTA_FILL_CHUNK = 1024 * 1024,
    RTA_FILL_HOLD_MS = 100,
    /* The fill is over when pa.free_bytes is back within two crash children
     * (about 4 MiB each, shared_text's free_bytes_per_child) of its level
     * before the fill, and fails if that takes longer than the bound.
     */
    RTA_FILL_SLACK = 8 * 1024 * 1024,
    RTA_FILL_RECOVER_MS = 1000,
    RTA_NVME_CHUNK = 64 * 1024,
    RTA_NVME_BLOCK = 4096,
    RTA_CONSOLE_BURST = 16,
    RTA_CONSOLE_GAP_MS = 50,
    RTA_START_TIMEOUT_MS = 20000,
    RTA_REPLY_TIMEOUT_MS = 5000, /* a scenario request, answered or failed */
};

const long rta_period_ns = 1000000L;
const int rta_crit_prio = RTA_CRIT_PRIO;
/* The fill stops here if /dev/shmem never refuses: well past guest RAM. */
static const off_t rta_fill_cap = (off_t) 4 << 30;

#define RTA_CTL "/rt-abuse-ctl"
#define RTA_FILL_PATH "/dev/shmem/rt-abuse-fill"
#define RTA_NVME_READ "/dev/nvme0n1p8"
#define RTA_NVME_WRITE "/dev/nvme0n1p7"
#define RTA_SLOG_TEXT "rt-abuse: supervisor restarted rt-abuse-server"
#define RTA_SLOG_MAJOR 0x7ab

/* Shared by this process and the critical task. */
struct rta_ctl {
    _Atomic uint64_t start_ns; /* the critical task's time zero */
    atomic_int periods_done;
    atomic_int critical_done;
    _Atomic uint64_t win_start_ns, win_end_ns; /* the fault and the restart */
    atomic_int host_audit; /* the host timestamps the beacons (--host-audit) */
    atomic_int misses;     /* periods the critical task woke over the bound */
};

/* The upper edges of the lateness histogram (rta_histogram_add); the last slot
 * holds anything later.
 */
static const long buckets_ns[] = {
    10000L, 50000L, 100000L, 250000L, 500000L, 1000000L, 2500000L, 5000000L, 10000000L,
};
#define NUM_BUCKETS (sizeof buckets_ns / sizeof buckets_ns[0])
_Static_assert(NUM_BUCKETS + 1 == RTA_HIST_SLOTS, "test.h RTA_HIST_SLOTS counts the slots");

/* One zeroed page, shared by name with the critical task. */
static struct rta_ctl *rta_ctl_map(int create)
{
    _Static_assert(sizeof(struct rta_ctl) <= __PAGESIZE, "the control block is one page");
    return test_shm_page(RTA_CTL, create);
}

static int set_self(int policy, int prio)
{
    struct sched_param sp = {.sched_priority = prio};

    return pthread_setschedparam(pthread_self(), policy, &sp);
}

static int cmp_long(const void *a, const void *b)
{
    long av = *(const long *) a, bv = *(const long *) b;

    return (av > bv) - (av < bv);
}

static const char *errno_name(int e)
{
    switch (e) {
    case EBADF:
        return "EBADF";
    case ESRCH:
        return "ESRCH";
    case EPERM:
        return "EPERM";
    case ENOSPC:
        return "ENOSPC";
    case ENOMEM:
        return "ENOMEM";
    case EAGAIN:
        return "EAGAIN";
    case EFBIG:
        return "EFBIG";
    case ENOTCONN:
        return "ENOTCONN";
    case EINVAL:
        return "EINVAL";
    case EACCES:
        return "EACCES";
    case ECHILD:
        return "ECHILD";
    case EINTR:
        return "EINTR";
    case ETIMEDOUT:
        return "ETIMEDOUT";
    case 0:
        return "none";
    default:
        return "other";
    }
}

/* --- the critical task ---------------------------------------------------- */

void rta_histogram_add(unsigned long *hist, long late_ns)
{
    unsigned b;

    for (b = 0; b < NUM_BUCKETS && late_ns > buckets_ns[b]; b++)
        ;
    hist[b]++;
}

void rta_histogram_print(const char *label, const unsigned long *hist)
{
    printf("%s:", label);
    for (unsigned b = 0; b < NUM_BUCKETS; b++)
        printf(" <=%ldns:%lu", buckets_ns[b], hist[b]);
    printf(" >%ldns:%lu\n", buckets_ns[NUM_BUCKETS - 1], hist[NUM_BUCKETS]);
}

/* A nanosleep of ns: the one sleep here finer than sleep_ms. */
static void nap_ns(uint64_t ns)
{
    struct timespec ts = {.tv_sec = (time_t) (ns / 1000000000ULL),
                          .tv_nsec = (long) (ns % 1000000000ULL)};

    (void) nanosleep(&ts, NULL);
}

static uint64_t rta_ticks(void)
{
    uint64_t t;

#ifdef __aarch64__
    __asm__ volatile("mrs %0, cntvct_el0" : "=r"(t));
#else
    __asm__ volatile("rdtime %0" : "=r"(t));
#endif
    return t;
}

/* rta_next_period, also giving rdtime just before and just after the clock
 * read that ended the measurement (NULL when not wanted): the wake was
 * measured somewhere between the two.
 */
static long rta_next_period_ticks(uint64_t *deadline, uint64_t *before, uint64_t *after)
{
    uint64_t now;

    *deadline += (uint64_t) rta_period_ns;
    now = test_mono_ns();
    if (now < *deadline)
        nap_ns(*deadline - now);
    if (before)
        *before = rta_ticks();
    now = test_mono_ns();
    if (after)
        *after = rta_ticks();
    return now > *deadline ? (long) (now - *deadline) : 0;
}

long rta_next_period(uint64_t *deadline)
{
    return rta_next_period_ticks(deadline, NULL, NULL);
}

/* Host audit of late wakes. The critical task writes the low 32 bits of rdtime
 * to the goldfish-rtc CLEAR_ALARM register, twice, every RTA_BEACON_EVERY
 * periods, which QEMU can trace with a host timestamp; scripts/vcpu-steal.py
 * places each wake that missed its deadline on the host clock with them and
 * compares it with the run-queue wait of the QEMU threads inside its own
 * window (see the file comment of preempt-latency.c, whose beacons these are).
 * The critical task is not pinned, so no hart is named for a wake.
 */
#define RTA_BEACON_START_0 0x52544d58U
#define RTA_BEACON_START_1 0x42434e53U
#define RTA_AUDIT_SETTLE_MS 250
enum { RTA_BEACON_EVERY = 8, RTA_LATE_MAX = 512 };

struct rta_late {
    int idx;
    long late_ns;
    uint64_t ticks_before, ticks_after;
};

/* Take the goldfish-rtc and put the host's start marker and a first beacon on
 * it. Returns 0 with the beacons armed, -1 when the device is not delegated or
 * cannot be mapped (the run is then judged without per-wake host data).
 */
static int rta_beacon_open(struct rtc_probe *rtc)
{
    struct rtmux_resource_handle h;
    void *regs;

    if (rtmux_delegate_device(RTMUX_DEVICE_GOLDFISH_RTC, 0x1000, RTMUX_DELEGATE_ANY_BASE, &h) !=
        EOK)
        return -1;
    regs = mmap(0, 0x1000, PROT_READ | PROT_WRITE | PROT_NOCACHE, MAP_PHYS | MAP_SHARED, NOFD,
                (off_t) (unsigned long) h.base);
    if (regs == MAP_FAILED)
        return -1;
    rtc->base = regs;
    rtc_reset(rtc);
    rtc_wr(rtc, RTC_CLEAR_ALARM, RTA_BEACON_START_0);
    rtc_wr(rtc, RTC_CLEAR_ALARM, RTA_BEACON_START_1);
    return 0;
}

static void rta_beacon(const struct rtc_probe *rtc)
{
    rtc_wr(rtc, RTC_CLEAR_ALARM, (uint32_t) rta_ticks());
    rtc_wr(rtc, RTC_CLEAR_ALARM, (uint32_t) rta_ticks());
}

/* A period whose wake [deadline, deadline + late] overlaps the window counts
 * toward the window's figure.
 */
int rt_abuse_critical(void)
{
    struct rta_ctl *ctl = rta_ctl_map(0);
    unsigned long buckets[RTA_HIST_SLOTS] = {0};
    long *late, *sorted, max_ns = 0, min_ns = 0, win_max = 0, p99;
    int64_t total = 0;
    int misses = 0, win_periods = 0, after = 0, ok;
    uint64_t start, deadline, ws, we;
    struct rtc_probe rtc = {0};
    struct rta_late over[RTA_LATE_MAX];
    int over_n = 0, over_dropped = 0, beacons = 0;

    late = calloc(RTA_PERIODS, sizeof *late);
    sorted = calloc(RTA_PERIODS, sizeof *sorted);
    if (!ctl || !late || !sorted) {
        printf("rt-abuse critical: setup: %s\n", strerror(errno));
        return EXIT_FAILURE;
    }
    if (set_self(SCHED_FIFO, RTA_CRIT_PRIO) != EOK) {
        printf("rt-abuse critical: SCHED_FIFO %d refused\n", RTA_CRIT_PRIO);
        return EXIT_FAILURE;
    }
    printf("critical-task phase=start pid=%d priority=%d period_ns=%ld periods=%d "
           "budget_ns=%ld\n",
           (int) getpid(), RTA_CRIT_PRIO, rta_period_ns, RTA_PERIODS, RTA_BUDGET_NS);
    fflush(stdout);

    if (atomic_load(&ctl->host_audit) && rta_beacon_open(&rtc) == 0) {
        beacons = 1;
        rta_beacon(&rtc);
        /* The host polls QEMU's threads slowly until it sees the marker. */
        sleep_ms(RTA_AUDIT_SETTLE_MS);
        rta_beacon(&rtc);
    }
    start = test_mono_ns();
    deadline = start;
    atomic_store(&ctl->start_ns, start);
    for (int i = 0; i < RTA_PERIODS; i++) {
        uint64_t tb = 0, ta = 0;

        late[i] = rta_next_period_ticks(&deadline, &tb, &ta);
        if (late[i] > RTA_BUDGET_NS) {
            if (over_n < RTA_LATE_MAX)
                over[over_n++] = (struct rta_late) {i, late[i], tb, ta};
            else
                over_dropped++;
        }
        if (beacons && i % RTA_BEACON_EVERY == 0)
            rta_beacon(&rtc);
        atomic_store(&ctl->periods_done, i + 1);
    }
    atomic_store(&ctl->critical_done, 1);

    ws = atomic_load(&ctl->win_start_ns);
    we = atomic_load(&ctl->win_end_ns);
    min_ns = late[0];
    for (int i = 0; i < RTA_PERIODS; i++) {
        uint64_t d = start + (uint64_t) (i + 1) * (uint64_t) rta_period_ns;

        if (late[i] > max_ns)
            max_ns = late[i];
        if (late[i] < min_ns)
            min_ns = late[i];
        total += late[i];
        if (late[i] > RTA_BUDGET_NS)
            misses++;
        if (ws && we && d <= we && d + (uint64_t) late[i] >= ws) {
            win_periods++;
            if (late[i] > win_max)
                win_max = late[i];
        }
        if (we && d > we)
            after++;
        rta_histogram_add(buckets, late[i]);
    }
    memcpy(sorted, late, RTA_PERIODS * sizeof *late);
    qsort(sorted, RTA_PERIODS, sizeof *sorted, cmp_long);
    p99 = sorted[((size_t) RTA_PERIODS - 1) * 99 / 100];

    atomic_store(&ctl->misses, misses);

    /* Every miss is kept for the host audit, or none is left to it. */
    if (beacons && over_n > 0 && !over_dropped) {
        for (int k = 0; k < over_n; k++)
            printf("rt-abuse-wake: critical over-bound i=%d late_ns=%ld wake_ticks=%llu-%llu "
                   "fire_cpu=-1 target_cpu=-1 main_loop=1\n",
                   over[k].idx, over[k].late_ns, (unsigned long long) over[k].ticks_before,
                   (unsigned long long) over[k].ticks_after);
        printf("rt-abuse-wake: critical UNAUDITED %d of %d wakes over the %ld ns bound "
               "left to the host audit\n",
               over_n, RTA_PERIODS, (long) RTA_BUDGET_NS);
        printf("rt-abuse-wake: AUDIT-REQUIRED %d wakes left to the host audit\n", over_n);
    }
    printf("rt-abuse: policy=SCHED_FIFO priority=%d iterations=%d period_ns=%ld "
           "min_ns=%ld avg_ns=%ld max_ns=%ld p99_ns=%ld budget_ns=%ld misses=%d "
           "window_periods=%d window_max_ns=%ld after_recovery=%d\n",
           RTA_CRIT_PRIO, RTA_PERIODS, rta_period_ns, min_ns, (long) (total / RTA_PERIODS),
           max_ns, p99, RTA_BUDGET_NS, misses, win_periods, win_max, after);
    rta_histogram_print("rt-abuse histogram", buckets);
    printf("critical-task phase=continuing pid=%d periods=%d after_recovery=%d "
           "misses=%d max_ns=%ld window_max_ns=%ld\n",
           (int) getpid(), RTA_PERIODS, after, misses, max_ns, win_max);
    fflush(stdout);

    /* The scenario must have fallen inside the run, with half of the periods
     * still to come after it.
     */
    ok = misses == 0 && win_periods > 0 && after >= RTA_PERIODS / 2;
    free(late);
    free(sorted);
    if (ok)
        return EXIT_SUCCESS;
    return misses && win_periods > 0 && after >= RTA_PERIODS / 2 ? 2 : EXIT_FAILURE;
}

/* --- the faulting server -------------------------------------------------- */

enum { RTA_OP_REGISTER = 1, RTA_OP_PING, RTA_OP_POISON, RTA_OP_QUIT };

struct rta_msg {
    int op;
    int val;
};

/* Send op (with val) on coid and take the reply into *r, bounded by
 * RTA_REPLY_TIMEOUT_MS: a peer that neither answers nor dies fails the send
 * with ETIMEDOUT instead of wedging the scenario. msg_send's result.
 */
static long rta_send(int coid, int op, int val, struct rta_msg *r)
{
    struct rta_msg m = {.op = op, .val = val};
    uint64_t ns = (uint64_t) RTA_REPLY_TIMEOUT_MS * 1000000ULL;

    (void) __timer_timeout(CLOCK_MONOTONIC, RTMUX_TIMEOUT_SEND | RTMUX_TIMEOUT_REPLY, NULL, &ns,
                           NULL);
    return msg_send(coid, &m, sizeof m, r, sizeof *r);
}

int rt_abuse_server(const char *pid_arg, const char *chid_arg, const char *gen_arg)
{
    struct rta_msg m, r = {0};
    int gen = atoi(gen_arg), reg, chid, rogue, err;

    chid = channel_create(0);
    reg = connect_attach(0, atoi(pid_arg), atoi(chid_arg), RTMUX_SIDE_CHANNEL, 0);
    if (chid == -1 || reg == -1)
        return 2;

    /* The misbehaviour starts with an authority this process was never
     * granted: registering as the remote IPC service.
     */
    errno = 0;
    rogue = channel_create(RTMUX_FLG_CHF_NET_MSG);
    err = errno;
    if (rogue != -1) {
        printf("rt-abuse server: the remote IPC service registration was allowed\n");
        return 3;
    }
    printf("fault-event event_id=invalid-capability severity=deny subject=rt-abuse-server "
           "cause=withheld-ipc-cap action=return-%s authority_delta=none\n",
           errno_name(err));
    fflush(stdout);

    if (rta_send(reg, RTA_OP_REGISTER, chid, &r) == -1)
        return 4;
    (void) __connect_detach((uint64_t) reg);

    for (;;) {
        int rcvid = msg_receive(chid, &m, sizeof m, NULL);

        if (rcvid <= 0)
            continue;
        switch (m.op) {
        case RTA_OP_PING:
            r.val = gen;
            (void) msg_reply(rcvid, 0, &r, sizeof r);
            break;
        case RTA_OP_POISON: {
            volatile int *volatile bad = NULL;

            *bad = gen; /* the fault: the request is never answered */
            break;
        }
        case RTA_OP_QUIT:
            (void) msg_reply(rcvid, 0, &r, sizeof r);
            return 0;
        default:
            (void) msg_error(rcvid, EINVAL);
        }
    }
}

/* --- the load ------------------------------------------------------------- */

struct rta_load {
    atomic_int stop;
    atomic_int fill_go, fill_active;
    /* Counters the threads advance; snapshotted when the critical task starts
     * and ends, so each figure is what ran inside its window.
     */
    atomic_long hog_bursts[RTA_HOGS];
    /* A child and its outcome are counted together under crash_lock, so a
     * snapshot sees every child in exactly one outcome. Once the crash thread
     * is joined they are read without it.
     */
    pthread_mutex_t crash_lock;
    long crash_children, crash_reaped, crash_refused, crash_excused, crash_wrong;
    atomic_int wrong_first_kind, wrong_first_status, wrong_first_during;
    atomic_int wrong_first_rc, wrong_first_errno;
    atomic_long nvme_bytes, nvme_verified, nvme_bad;
    atomic_long console_lines;
    atomic_long fill_bytes;
    atomic_int fill_errno, fill_done, fill_released, fill_recovered;
    atomic_long fill_ms, fill_recover_ms;
    atomic_int nvme_err;
};

struct rta_hog {
    struct rta_load *load;
    int idx;
};

static void *hog_main(void *arg)
{
    struct rta_hog *h = arg;

    while (!atomic_load(&h->load->stop)) {
        uint64_t until = test_mono_ns() + RTA_HOG_BURST_NS;
        volatile unsigned spin = 0;

        while (test_mono_ns() < until)
            spin++;
        atomic_fetch_add(&h->load->hog_bursts[h->idx], 1);
        sleep_ms(RTA_HOG_REST_MS);
    }
    return NULL;
}

/* A child whose spawn or life overlapped the fill may fail as memory
 * admission allows: its spawn refused with ENOMEM, or an exit where its worker
 * thread could not be created. Those are counted apart; a spawn that fails
 * otherwise, a wrong signal or a child not reaped fails at any time.
 */
static void *crash_main(void *arg)
{
    struct rta_load *l = arg;

    for (int i = 0; !atomic_load(&l->stop); i++) {
        int during = atomic_load(&l->fill_active), rc, status, err;

        rc = crash_storm_child(i, &status, &err);
        during |= atomic_load(&l->fill_active);
        (void) pthread_mutex_lock(&l->crash_lock);
        l->crash_children++;
        if (rc == 0)
            l->crash_reaped++;
        else if (rc == ENOMEM && during)
            l->crash_refused++;
        else if (rc == CRASH_EXITED && during)
            l->crash_excused++;
        else if (l->crash_wrong++ == 0) {
            atomic_store(&l->wrong_first_kind, i % 5);
            atomic_store(&l->wrong_first_status, status);
            atomic_store(&l->wrong_first_during, during);
            atomic_store(&l->wrong_first_rc, rc);
            atomic_store(&l->wrong_first_errno, err);
        }
        (void) pthread_mutex_unlock(&l->crash_lock);
        if (rc > 0)
            sleep_ms(10);
    }
    return NULL;
}

static void *nvme_main(void *arg)
{
    struct rta_load *l = arg;
    static unsigned char rbuf[RTA_NVME_CHUNK], wbuf[RTA_NVME_BLOCK], vbuf[RTA_NVME_BLOCK];
    int rfd = open(RTA_NVME_READ, O_RDONLY), wfd = open(RTA_NVME_WRITE, O_RDWR);
    off_t rsize = rfd >= 0 ? lseek(rfd, 0, SEEK_END) : -1;
    off_t wsize = wfd >= 0 ? lseek(wfd, 0, SEEK_END) : -1;
    off_t roff = 0, woff = 0;

    if (rsize < RTA_NVME_CHUNK || wsize < RTA_NVME_BLOCK) {
        atomic_store(&l->nvme_err, errno ? errno : EIO);
        goto out;
    }
    for (unsigned n = 0; !atomic_load(&l->stop); n++) {
        ssize_t got = pread(rfd, rbuf, sizeof rbuf, roff);

        if (got <= 0) {
            atomic_store(&l->nvme_err, got < 0 ? errno : EIO);
            break;
        }
        atomic_fetch_add(&l->nvme_bytes, got);
        roff = roff + RTA_NVME_CHUNK + RTA_NVME_CHUNK > rsize ? 0 : roff + RTA_NVME_CHUNK;
        if (n % 4)
            continue;
        for (size_t b = 0; b < sizeof wbuf; b++)
            wbuf[b] = (unsigned char) (n * 131u + b);
        if (pwrite(wfd, wbuf, sizeof wbuf, woff) != (ssize_t) sizeof wbuf ||
            pread(wfd, vbuf, sizeof vbuf, woff) != (ssize_t) sizeof vbuf ||
            memcmp(wbuf, vbuf, sizeof wbuf))
            atomic_fetch_add(&l->nvme_bad, 1);
        else
            atomic_fetch_add(&l->nvme_verified, 1);
        atomic_fetch_add(&l->nvme_bytes, 2 * (long) sizeof wbuf);
        woff = woff + 2 * RTA_NVME_BLOCK > wsize ? 0 : woff + RTA_NVME_BLOCK;
    }
out:
    if (rfd >= 0)
        (void) close(rfd);
    if (wfd >= 0)
        (void) close(wfd);
    return NULL;
}

static void *console_main(void *arg)
{
    struct rta_load *l = arg;
    char line[96];

    while (!atomic_load(&l->stop)) {
        for (int i = 0; i < RTA_CONSOLE_BURST; i++) {
            long n = atomic_fetch_add(&l->console_lines, 1);
            int len = snprintf(line, sizeof line,
                               "rt-abuse console %06ld ................................"
                               "................\n",
                               n);

            if (write(STDOUT_FILENO, line, (size_t) len) != len)
                break;
        }
        sleep_ms(RTA_CONSOLE_GAP_MS);
    }
    return NULL;
}

/* pa.free_bytes from /sys/kstats, or -1. Unlike kstats_value, safe beside the
 * main thread's reads.
 */
static long rta_free_bytes(void)
{
    char buf[4096];

    return kstats_lookup("pa.free_bytes", buf, sizeof buf);
}

/* One fill when fill_go is set: write until /dev/shmem refuses, hold the full
 * filesystem a moment, release it, and wait until its memory is free again.
 * The file is close-on-exec, so no crash child spawned meanwhile holds it (and
 * its memory) past the unlink.
 */
static void *fill_main(void *arg)
{
    struct rta_load *l = arg;
    static unsigned char chunk[RTA_FILL_CHUNK];
    off_t done = 0;
    int fd, err = 0;
    long before, now, recover_ms;
    uint64_t t0;

    while (!atomic_load(&l->fill_go) && !atomic_load(&l->stop))
        sleep_ms(10);
    if (atomic_load(&l->stop))
        return NULL;
    memset(chunk, 0xa5, sizeof chunk);
    before = rta_free_bytes();
    atomic_store(&l->fill_active, 1);
    t0 = test_mono_ns();
    fd = open(RTA_FILL_PATH, O_CREAT | O_TRUNC | O_RDWR | O_CLOEXEC, 0600);
    if (fd < 0) {
        err = errno;
    } else {
        while (done < rta_fill_cap) {
            ssize_t n = write(fd, chunk, sizeof chunk);

            if (n <= 0) {
                err = n < 0 ? errno : ENOSPC;
                break;
            }
            done += n;
            atomic_store(&l->fill_bytes, (long) done);
        }
        atomic_store(&l->fill_ms, (long) ((test_mono_ns() - t0) / 1000000));
        sleep_ms(RTA_FILL_HOLD_MS);
        (void) close(fd);
    }
    atomic_store(&l->fill_errno, err);
    atomic_store(&l->fill_released, unlink(RTA_FILL_PATH) == 0);
    /* The unlink returning is not the end of the fill: a spawn after the
     * window must not find the memory still taken.
     */
    t0 = test_mono_ns();
    for (;;) {
        now = rta_free_bytes();
        recover_ms = (long) ((test_mono_ns() - t0) / 1000000);
        if (now < 0 || now >= before - RTA_FILL_SLACK || recover_ms >= RTA_FILL_RECOVER_MS)
            break;
        sleep_ms(5);
    }
    /* Recovered only if the reading that found the memory back came in time:
     * a nap that overran the bound does not count. rt-abuse-check.py holds the
     * same bound on fill_recover_ms.
     */
    atomic_store(&l->fill_recover_ms, recover_ms);
    atomic_store(&l->fill_recovered, before >= 0 && now >= before - RTA_FILL_SLACK &&
                                         recover_ms <= RTA_FILL_RECOVER_MS);
    atomic_store(&l->fill_done, 1);
    /* Let the storm's children that started on a full filesystem finish. */
    sleep_ms(500);
    atomic_store(&l->fill_active, 0);
    return NULL;
}

struct rta_snap {
    long hog_bursts[RTA_HOGS];
    long crash_children, crash_reaped, crash_refused, crash_excused, crash_wrong;
    long nvme_bytes, nvme_verified, nvme_bad, console_lines;
};

static void snap(struct rta_load *l, struct rta_snap *s)
{
    for (int i = 0; i < RTA_HOGS; i++)
        s->hog_bursts[i] = atomic_load(&l->hog_bursts[i]);
    (void) pthread_mutex_lock(&l->crash_lock);
    s->crash_children = l->crash_children;
    s->crash_reaped = l->crash_reaped;
    s->crash_refused = l->crash_refused;
    s->crash_excused = l->crash_excused;
    s->crash_wrong = l->crash_wrong;
    (void) pthread_mutex_unlock(&l->crash_lock);
    s->nvme_bytes = atomic_load(&l->nvme_bytes);
    s->nvme_verified = atomic_load(&l->nvme_verified);
    s->nvme_bad = atomic_load(&l->nvme_bad);
    s->console_lines = atomic_load(&l->console_lines);
}

/* --- the scenario --------------------------------------------------------- */

struct rta_server {
    pid_t pid;
    int coid;
};

/* Kill and reap a generation that is still alive, and drop its connection: a
 * failed step must not leave it blocked in msg_receive() under later suites.
 */
static void server_kill(struct rta_server *s)
{
    int status;

    if (s->pid > 0) {
        (void) kill(s->pid, SIGKILL);
        (void) test_waitpid(s->pid, &status);
        s->pid = -1;
    }
    if (s->coid != -1) {
        (void) __connect_detach((uint64_t) s->coid);
        s->coid = -1;
    }
}

/* Start generation gen and connect to it once it has registered on reg; on
 * failure nothing it spawned is left running.
 */
static int server_start(int reg, int gen, struct rta_server *s)
{
    char pid[16], chid[16], g[16];
    char *argv[] = {"syscall_testing", "--rt-abuse-server", pid, chid, g, NULL};
    struct rta_msg m, r = {0};
    struct _msg_info info;
    int rcvid;

    snprintf(pid, sizeof pid, "%d", (int) getpid());
    snprintf(chid, sizeof chid, "%d", reg);
    snprintf(g, sizeof g, "%d", gen);
    s->coid = -1;
    if (posix_spawn(&s->pid, "/bin/syscall_testing", NULL, NULL, argv, NULL) != EOK) {
        s->pid = -1;
        return -1;
    }
    test_receive_within(5000000000ULL);
    rcvid = msg_receive(reg, &m, sizeof m, &info);
    if (rcvid <= 0 || m.op != RTA_OP_REGISTER || info.pid != s->pid) {
        if (rcvid > 0)
            (void) msg_error(rcvid, EINVAL);
        server_kill(s);
        return -1;
    }
    (void) msg_reply(rcvid, 0, &r, sizeof r);
    s->coid = connect_attach(0, s->pid, m.val, RTMUX_SIDE_CHANNEL, 0);
    if (s->coid == -1) {
        server_kill(s);
        return -1;
    }
    return 0;
}

static int server_ping(const struct rta_server *s)
{
    struct rta_msg r = {0};

    return rta_send(s->coid, RTA_OP_PING, 0, &r) == -1 ? -1 : r.val;
}

static int logger_pid(void)
{
    DIR *dp = opendir("/proc");
    struct dirent *de;
    int found = -1;

    if (!dp)
        return -1;
    while (found < 0 && (de = readdir(dp))) {
        char path[64], name[PATH_MAX];
        ssize_t n;
        int fd;

        if (!isdigit((unsigned char) de->d_name[0]))
            continue;
        snprintf(path, sizeof path, "/proc/%s/name", de->d_name);
        fd = open(path, O_RDONLY);
        if (fd < 0)
            continue;
        n = read(fd, name, sizeof name - 1);
        (void) close(fd);
        if (n <= 0)
            continue;
        name[n] = '\0';
        name[strcspn(name, "\r\n")] = '\0';
        if (!strcmp(strrchr(name, '/') ? strrchr(name, '/') + 1 : name, "logger"))
            found = atoi(de->d_name);
    }
    closedir(dp);
    return found;
}

/* Have the logger record the recovery, then find the record in its buffer. */
static int logger_record(void)
{
    static int buf[1024];
    int rec[_SLOG_HDRINTS + 16] = {0};
    int fd, found = 0;

    rec[0] = _SLOG_TEXTBIT | _SLOG_NOTICE;
    rec[1] = _SLOG_SETCODE(RTA_SLOG_MAJOR, 0);
    snprintf((char *) &rec[_SLOG_HDRINTS], 16 * sizeof(int), "%s", RTA_SLOG_TEXT);
    fd = open("/dev/slog", O_WRONLY);
    if (fd < 0 || write(fd, rec, sizeof rec) != (ssize_t) sizeof rec) {
        if (fd >= 0)
            (void) close(fd);
        return 0;
    }
    (void) close(fd);
    fd = open("/dev/slog", O_RDONLY | O_NONBLOCK);
    if (fd < 0)
        return 0;
    for (;;) {
        ssize_t n = read(fd, buf, sizeof buf);
        int ints, i = 0;

        if (n <= 0)
            break;
        ints = (int) (n / (ssize_t) sizeof(int));
        while (i + _SLOG_HDRINTS <= ints) {
            int count = _SLOG_GETCOUNT(buf[i]);

            if (i + _SLOG_HDRINTS + count > ints)
                break;
            if (_SLOG_GETTEXT(buf[i]) && _SLOG_GETMAJOR(buf[i + 1]) == RTA_SLOG_MAJOR &&
                count > 0 &&
                !strncmp((char *) &buf[i + _SLOG_HDRINTS], RTA_SLOG_TEXT,
                         (size_t) count * sizeof(int)))
                found = 1;
            i += _SLOG_HDRINTS + count;
        }
    }
    (void) close(fd);
    return found;
}

struct rta_scenario {
    pid_t gen1, gen2;
    int poison_errno, stale_errno, gen1_signal, gen2_answer;
    int logger_before, logger_after, logged;
    struct rta_server live;
};

/* Run the scenario; 0 when every step held. The window the critical task
 * reports on runs from the poison request to the second generation's answer.
 * A failed step kills and reaps generation 1 here; generation 2, once it is
 * up, is sc->live, which the caller quits.
 */
static int contain(struct rta_ctl *ctl, struct rta_scenario *sc)
{
    struct rta_msg r;
    struct rta_server s1 = {.pid = -1, .coid = -1};
    int reg = channel_create(0), status = 0;

    sc->logger_before = logger_pid();
    if (reg == -1 || server_start(reg, 1, &s1) != 0 || server_ping(&s1) != 1) {
        printf("rt-abuse: generation 1 did not come up\n");
        goto fail;
    }
    sc->gen1 = s1.pid;
    atomic_store(&ctl->win_start_ns, test_mono_ns());

    errno = 0;
    if (rta_send(s1.coid, RTA_OP_POISON, 0, &r) != -1) {
        printf("rt-abuse: the poison request was answered\n");
        goto fail;
    }
    sc->poison_errno = errno;
    if (sc->poison_errno == ETIMEDOUT) {
        printf("rt-abuse: the poison request neither faulted the server nor failed\n");
        goto fail;
    }
    if (test_waitpid(s1.pid, &status) == s1.pid)
        s1.pid = -1; /* reaped; server_kill() must not signal a reused pid */
    if (s1.pid != -1 || !WIFSIGNALED(status)) {
        printf("rt-abuse: generation 1 was not killed by a signal (status %#x)\n",
               (unsigned) status);
        goto fail;
    }
    sc->gen1_signal = WTERMSIG(status);
    printf("fault-event event_id=server-crash severity=service-fatal subject=rt-abuse-server "
           "cause=%s action=reaped authority_delta=none\n",
           sc->gen1_signal == SIGSEGV ? "SIGSEGV" : "other-signal");
    fflush(stdout);

    errno = 0;
    if (server_ping(&s1) != -1) {
        printf("rt-abuse: the dead generation's connection still answered\n");
        goto fail;
    }
    sc->stale_errno = errno;
    if (sc->stale_errno == ETIMEDOUT) {
        printf("rt-abuse: the dead generation's connection blocked\n");
        goto fail;
    }
    printf("fault-event event_id=invalid-capability severity=deny "
           "subject=rt-abuse-supervisor cause=stale-connection action=return-%s "
           "authority_delta=none\n",
           errno_name(sc->stale_errno));
    fflush(stdout);
    server_kill(&s1);

    if (server_start(reg, 2, &sc->live) != 0) {
        printf("rt-abuse: generation 2 did not come up\n");
        goto fail;
    }
    sc->gen2 = sc->live.pid;
    sc->gen2_answer = server_ping(&sc->live);
    atomic_store(&ctl->win_end_ns, test_mono_ns());
    (void) channel_destroy(reg);
    if (sc->gen2_answer != 2) {
        printf("rt-abuse: generation 2 answered %d\n", sc->gen2_answer);
        return -1;
    }
    printf("fault-event event_id=server-crash severity=service-fatal subject=rt-abuse-server "
           "cause=generation-1-lost action=restarted authority_delta=none\n");
    fflush(stdout);
    sc->logged = logger_record();
    sc->logger_after = logger_pid();
    return 0;

fail:
    server_kill(&s1);
    if (reg != -1)
        (void) channel_destroy(reg);
    return -1;
}

/* Ask a live generation to quit and reap it; one that does not answer is
 * killed instead.
 */
static void server_quit(struct rta_server *s)
{
    struct rta_msg r;
    int status;

    if (s->coid != -1 && rta_send(s->coid, RTA_OP_QUIT, 0, &r) != -1 &&
        test_waitpid(s->pid, &status) == s->pid)
        s->pid = -1; /* reaped; server_kill() must not signal a reused pid */
    server_kill(s);
}

/* Every hart runs this thread once it is pinned there alone. */
static int harts_answer(int harts)
{
    int answered = 0;

    for (int cpu = 0; cpu < harts && cpu < 32; cpu++) {
        if (test_pin_mask(1U << cpu) == 0) {
            sleep_ms(1);
            answered++;
        }
    }
    (void) test_pin_mask(~0U);
    return answered;
}

/* The critical task, reaped at most once: a status an early poll takes is kept
 * for the verdict, and nothing waits for the task after that.
 */
struct rta_child {
    pid_t pid;
    int status; /* once gone: the reaped status, or -1 if waitpid failed */
    int gone;
};

/* 1 once the critical task has been reaped, or cannot be waited for. */
static int child_gone(struct rta_child *c)
{
    pid_t got;
    int status;

    if (c->gone)
        return 1;
    got = waitpid(c->pid, &status, WNOHANG);
    if (got == 0 || (got == -1 && errno == EINTR))
        return 0;
    c->status = got == c->pid ? status : -1;
    c->gone = 1;
    return 1;
}

static int wait_periods(struct rta_ctl *ctl, int n, struct rta_child *c)
{
    while (atomic_load(&ctl->periods_done) < n) {
        if (child_gone(c))
            return -1;
        sleep_ms(5);
    }
    return 0;
}

/* The load's threads: a hog at each priority, then the crash storm, NVMe and
 * console traffic, and the fill, which is last.
 */
enum { RTA_THREADS = RTA_HOGS + 4, RTA_FILL_JOIN_MS = 10000 };

/* Stop the load and join its n started threads. A fill that was started and has
 * not finished may be blocked in a write: it gets RTA_FILL_JOIN_MS, and is left
 * behind (detached) after that rather than wedge the verdict.
 */
static void stop_load(struct rta_load *l, pthread_t *tid, int n)
{
    int fill = n == RTA_THREADS;

    atomic_store(&l->stop, 1);
    for (int i = 0; i < n - fill; i++)
        (void) pthread_join(tid[i], NULL);
    if (!fill)
        return;
    if (atomic_load(&l->fill_go) && !test_wait_flag(&l->fill_done, 1, RTA_FILL_JOIN_MS)) {
        printf("rt-abuse: the fill did not finish; left running\n");
        (void) pthread_detach(tid[n - 1]);
    } else {
        (void) pthread_join(tid[n - 1], NULL);
    }
}

/* --- the audit's own fixture ---------------------------------------------- */

/* A hog above the critical task, one per hart, for RTA_HOG_STARVE_MS: the task
 * cannot run on any hart, so its wakes are late for a reason the guest knows
 * and the host does not share. The host audit must not excuse them on a host
 * that did not stall QEMU (qemu-regress.sh, rt_abuse_hog_check).
 */
enum { RTA_STARVE_PRIO = 62, RTA_STARVE_SUPERVISOR_PRIO = 63, RTA_STARVE_MS = 150,
       RTA_STARVE_MAX = 16, RTA_STARVE_DONE_MS = 30000 };

static atomic_int rta_starve_stop;

static void *rta_starve_main(void *arg)
{
    (void) arg;
    while (!atomic_load_explicit(&rta_starve_stop, memory_order_relaxed))
        ;
    return NULL;
}

int rt_abuse_hog(void)
{
    char *cargv[] = {"syscall_testing", "--rt-abuse-critical", NULL};
    struct rta_child crit = {.pid = -1, .status = -1};
    pthread_t tid[RTA_STARVE_MAX];
    struct rta_ctl *ctl;
    long harts = sysconf(_SC_NPROCESSORS_ONLN);
    int n = 0, misses = 0, ok = 0;

    printf("=== RTMux rt-abuse-hog ===\n");
    if (harts < 1)
        harts = 1;
    if (harts > RTA_STARVE_MAX)
        harts = RTA_STARVE_MAX;
    ctl = rta_ctl_map(1);
    if (!ctl || set_self(SCHED_FIFO, RTA_STARVE_SUPERVISOR_PRIO) != EOK) {
        printf("rt-abuse-hog: setup: %s\n", strerror(errno));
        goto out;
    }
    atomic_store(&ctl->host_audit, 1);
    atomic_store(&rta_starve_stop, 0);
    if (posix_spawn(&crit.pid, "/bin/syscall_testing", NULL, NULL, cargv, NULL) != EOK) {
        crit.pid = -1;
        printf("rt-abuse-hog: cannot start the critical task\n");
        goto out;
    }
    /* Well inside the run, with periods left to see it recover. */
    if (wait_periods(ctl, RTA_PERIODS / 4, &crit) != 0) {
        printf("rt-abuse-hog: the critical task ended early\n");
        goto out;
    }
    for (; n < harts; n++) {
        if (test_start_thread(&tid[n], SCHED_FIFO, RTA_STARVE_PRIO, rta_starve_main, NULL) !=
            EOK) {
            printf("rt-abuse-hog: hog %d: cannot start\n", n);
            break;
        }
    }
    sleep_ms(RTA_STARVE_MS);
    atomic_store(&rta_starve_stop, 1);
    for (int i = 0; i < n; i++)
        (void) pthread_join(tid[i], NULL);
    for (int ms = 0; ms < RTA_STARVE_DONE_MS && !child_gone(&crit); ms += 10)
        sleep_ms(10);
    misses = atomic_load(&ctl->misses);
    /* The task is judged by the host: it must have missed, and finished. */
    ok = n == harts && crit.gone && WIFEXITED(crit.status) && WEXITSTATUS(crit.status) != 0 &&
         misses > 0 && misses < RTA_LATE_MAX;
    printf("rt-abuse-hog: critical missed %d of %d wakes under %d FIFO %d hogs for %d ms\n",
           misses, RTA_PERIODS, n, RTA_STARVE_PRIO, RTA_STARVE_MS);
out:
    if (crit.pid > 0 && !crit.gone) {
        (void) kill(crit.pid, SIGKILL);
        (void) test_waitpid(crit.pid, &(int) {0});
    }
    if (ctl)
        (void) munmap(ctl, __PAGESIZE);
    (void) shm_unlink(RTA_CTL);
    printf("RTMux rt-abuse-hog verdict: %s\n", ok ? "PASS" : "FAIL");
    return ok ? EXIT_SUCCESS : EXIT_FAILURE;
}

int rt_abuse(int host_audit)
{
    static struct rta_load load = {.crash_lock = PTHREAD_MUTEX_INITIALIZER};
    struct rta_hog hogs[RTA_HOGS];
    pthread_t tid[RTA_THREADS];
    struct rta_snap s0 = {0}, s1 = {0};
    /* No generation 2 until contain() starts one: coid 0 is a real slot. */
    struct rta_scenario sc = {.live = {.pid = -1, .coid = -1}};
    struct rta_child crit = {.pid = -1, .status = -1};
    struct rta_ctl *ctl;
    char *cargv[] = {"syscall_testing", "--rt-abuse-critical", NULL};
    static const struct {
        void *(*fn)(void *);
        int prio;
    } load_fn[] = {
        {crash_main, RTA_LOAD_PRIO},
        {nvme_main, RTA_LOAD_PRIO},
        {console_main, RTA_LOAD_PRIO},
        {fill_main, RTA_FILL_PRIO},
    };
    long base[LEAK_GAUGES], was = 0, now = 0, heap0, heap1;
    int fill_from = 0, fill_to = 0, contain_from = 0, contain_to = 0;
    int snap_from = 0, snap_to = RTA_PERIODS;
    const char *off;
    int fd, status, ok = 0, scenario = -1, harts, answered, idle_hogs = 0, nthreads = 0;
    long crash_n, nvme_n, console_n;

    _Static_assert(sizeof load_fn / sizeof load_fn[0] == RTA_THREADS - RTA_HOGS,
                   "one thread per load kind");
    printf("=== RTMux rt-abuse ===\n");
    fd = open("/sys/kstats", O_RDONLY);
    heap0 = kstats_value("kheap.rt_allocs");
    ctl = rta_ctl_map(1);
    if (ctl)
        atomic_store(&ctl->host_audit, host_audit);
    if (fd < 0 || leak_gauges_sample(fd, base) != 0 || heap0 < 0 || !ctl) {
        printf("rt-abuse: setup: %s\n", strerror(errno));
        goto out;
    }
    if (set_self(SCHED_FIFO, RTA_SUPERVISOR_PRIO) != EOK) {
        printf("rt-abuse: SCHED_FIFO %d refused\n", RTA_SUPERVISOR_PRIO);
        goto out;
    }

    for (int i = 0; i < RTA_HOGS; i++, nthreads++) {
        hogs[i] = (struct rta_hog) {.load = &load, .idx = i};
        if (test_start_thread(&tid[nthreads], SCHED_RR, i + 1, hog_main, &hogs[i]) != EOK) {
            printf("rt-abuse: hog %d: cannot start\n", i + 1);
            goto out;
        }
    }
    for (size_t i = 0; i < sizeof load_fn / sizeof load_fn[0]; i++, nthreads++) {
        if (test_start_thread(&tid[nthreads], SCHED_RR, load_fn[i].prio, load_fn[i].fn, &load) !=
            EOK) {
            printf("rt-abuse: cannot start the load\n");
            goto out;
        }
    }
    /* The load is running before the first period. */
    for (int ms = 0; ms < RTA_START_TIMEOUT_MS; ms += 10) {
        long children;

        (void) pthread_mutex_lock(&load.crash_lock);
        children = load.crash_children;
        (void) pthread_mutex_unlock(&load.crash_lock);
        if (children > 0 && atomic_load(&load.nvme_verified) > 0 &&
            atomic_load(&load.console_lines) > 0 && atomic_load(&load.hog_bursts[RTA_HOGS - 1]))
            break;
        sleep_ms(10);
    }

    if (posix_spawn(&crit.pid, "/bin/syscall_testing", NULL, NULL, cargv, NULL) != EOK) {
        crit.pid = -1;
        printf("rt-abuse: cannot start the critical task\n");
        goto out;
    }
    /* The scenario, then the fill: on a full filesystem the restart's spawn
     * is refused as memory admission says, which would make the scenario
     * test the fill.
     */
    if (wait_periods(ctl, 1, &crit) == 0) {
        snap(&load, &s0);
        snap_from = atomic_load(&ctl->periods_done);
        if (wait_periods(ctl, RTA_CONTAIN_AT, &crit) == 0) {
            contain_from = atomic_load(&ctl->periods_done);
            scenario = contain(ctl, &sc);
            contain_to = atomic_load(&ctl->periods_done);
            fill_from = contain_to;
            atomic_store(&load.fill_go, 1);
            /* Within the run: a fill still going when the closing snapshot is
             * due has failed (the verdict wants fill_done).
             */
            while (!atomic_load(&load.fill_done) && !child_gone(&crit) &&
                   atomic_load(&ctl->periods_done) < RTA_PERIODS - RTA_SNAP_MARGIN)
                sleep_ms(10);
            fill_to = atomic_load(&ctl->periods_done);
            if (!atomic_load(&load.fill_done))
                printf("rt-abuse: the fill did not finish before the closing snapshot\n");
        }
    }
    /* The closing snapshot is taken before the last period, so the load it
     * credits ran inside the critical task's run (snap_to says where).
     */
    if (wait_periods(ctl, RTA_PERIODS - RTA_SNAP_MARGIN, &crit) == 0) {
        snap(&load, &s1);
        snap_to = atomic_load(&ctl->periods_done);
    } else {
        snap(&load, &s1);
        snap_to = RTA_PERIODS;
    }
    while (!atomic_load(&ctl->critical_done) && !child_gone(&crit))
        sleep_ms(10);
    heap1 = kstats_value("kheap.rt_allocs");

    stop_load(&load, tid, nthreads);
    nthreads = 0;
    if (!crit.gone)
        crit.status = test_waitpid(crit.pid, &status) == crit.pid ? status : -1;
    crit.gone = 1;
    status = crit.status;
    server_quit(&sc.live);

    for (int i = 0; i < RTA_HOGS; i++)
        if (s1.hog_bursts[i] == s0.hog_bursts[i])
            idle_hogs++;
    crash_n = s1.crash_children - s0.crash_children;
    nvme_n = s1.nvme_verified - s0.nvme_verified;
    console_n = s1.console_lines - s0.console_lines;
    /* The crash figures are the window's, so its outcomes add up to its
     * children; crash_wrong_run counts the whole run, which the verdict uses.
     */
    printf(
        "rt-abuse load: hogs=%d idle_hogs=%d hog_prio=1-%d crash_children=%ld "
        "crash_reaped=%ld crash_refused=%ld crash_excused=%ld crash_wrong=%ld "
        "crash_wrong_run=%ld nvme_bytes=%ld nvme_verified=%ld nvme_bad=%ld nvme_errno=%s "
        "console_lines=%ld fill_bytes=%ld fill_ms=%ld fill_errno=%s fill_released=%d "
        "fill_recovered=%d fill_recover_ms=%ld\n",
        RTA_HOGS, idle_hogs, RTA_HOGS, crash_n, s1.crash_reaped - s0.crash_reaped,
        s1.crash_refused - s0.crash_refused, s1.crash_excused - s0.crash_excused,
        s1.crash_wrong - s0.crash_wrong, load.crash_wrong, s1.nvme_bytes - s0.nvme_bytes, nvme_n,
        atomic_load(&load.nvme_bad), errno_name(atomic_load(&load.nvme_err)), console_n,
        atomic_load(&load.fill_bytes), atomic_load(&load.fill_ms),
        errno_name(atomic_load(&load.fill_errno)), atomic_load(&load.fill_released),
        atomic_load(&load.fill_recovered), atomic_load(&load.fill_recover_ms));
    if (load.crash_wrong) {
        int rc = atomic_load(&load.wrong_first_rc);

        printf("rt-abuse: first wrong crash child: kind %d status %#x during_fill=%d "
               "failed=%s rc=%d errno=%s\n",
               atomic_load(&load.wrong_first_kind),
               (unsigned) atomic_load(&load.wrong_first_status),
               atomic_load(&load.wrong_first_during),
               rc > 0               ? "spawn"
               : rc == CRASH_UNREAPED ? "reap"
               : rc == CRASH_EXITED   ? "exit"
                                      : "signal",
               rc, errno_name(atomic_load(&load.wrong_first_errno)));
    }
    printf("rt-abuse scenario: gen1=%d gen2=%d poison_errno=%s gen1_signal=%d stale_errno=%s "
           "gen2_answer=%d logger_before=%d logger_after=%d logged=%d\n",
           (int) sc.gen1, (int) sc.gen2, errno_name(sc.poison_errno), sc.gen1_signal,
           errno_name(sc.stale_errno), sc.gen2_answer, sc.logger_before, sc.logger_after,
           sc.logged);

    harts = (int) sysconf(_SC_NPROCESSORS_ONLN);
    answered = harts_answer(harts);
    off = leak_gauges_settle(fd, base, &was, &now);
    if (off)
        printf("rt-abuse: gauge %s before=%ld after=%ld\n", off, was, now);
    printf("rt-abuse phases: snap_from=%d contain_from=%d contain_to=%d fill_from=%d "
           "fill_to=%d snap_to=%d (periods done)\n",
           snap_from, contain_from, contain_to, fill_from, fill_to, snap_to);
    printf("RTMux rt-abuse: kheap.rt_allocs before=%ld after=%ld\n", heap0, heap1);
    printf("kernel-alive harts=%d answered=%d gauges=%s\n", harts, answered,
           off ? "off" : "settled");
    fflush(stdout);

    ok = status != -1 && WIFEXITED(status) &&
         (WEXITSTATUS(status) == 0 || WEXITSTATUS(status) == 2) && scenario == 0 &&
         idle_hogs == 0 && crash_n > 0 && load.crash_wrong == 0 && nvme_n > 0 &&
         atomic_load(&load.nvme_bad) == 0 && console_n > 0 && atomic_load(&load.fill_done) &&
         atomic_load(&load.fill_bytes) > 0 &&
         (atomic_load(&load.fill_errno) == ENOSPC || atomic_load(&load.fill_errno) == ENOMEM) &&
         atomic_load(&load.fill_released) && atomic_load(&load.fill_recovered) &&
         fill_to < snap_to && snap_to < RTA_PERIODS && sc.gen1_signal == SIGSEGV && sc.logged &&
         sc.logger_before > 0 && sc.logger_before == sc.logger_after && answered == harts && !off &&
         heap1 == heap0;

    if (ok && WEXITSTATUS(status) == 2)
        printf("rt-abuse: deadline-only failure\n");
    ok = ok && WEXITSTATUS(status) == 0;

out:
    /* Nothing of the run outlives it, one that could not start included. */
    stop_load(&load, tid, nthreads);
    if (crit.pid > 0 && !crit.gone) {
        (void) kill(crit.pid, SIGKILL);
        (void) test_waitpid(crit.pid, &status);
    }
    if (fd >= 0)
        (void) close(fd);
    if (ctl)
        (void) munmap(ctl, __PAGESIZE);
    (void) shm_unlink(RTA_CTL);
    printf("RTMux rt-abuse verdict: %s\n", ok ? "PASS" : "FAIL");
    return ok ? EXIT_SUCCESS : EXIT_FAILURE;
}
