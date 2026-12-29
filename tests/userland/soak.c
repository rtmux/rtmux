/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * soak.c — `syscall_testing --soak SECONDS LAPS INTERVAL`: the full suite in
 * laps for SECONDS (or for LAPS laps, whichever bound is not 0), under a
 * periodic critical task, with a census of the kernel and roottask resources
 * every INTERVAL seconds.
 *
 * Three processes, so that no suite case can reap, signal or close what the
 * soak itself needs:
 *
 * - this one, the supervisor: it takes the census (leak.c leak_census) and
 *   prints one "census sample=..." line per sample, the first before the
 *   workload starts and the last after it ends;
 * - the critical task (--soak-critical), rt-abuse's: SCHED_FIFO 60, one wake a
 *   millisecond on an absolute deadline (rt-abuse.c rta_next_period), a miss
 *   being a wake later than SOAK_BUDGET_NS, a QEMU functional threshold (not a
 *   1 ms real-time claim). It shares its counts with the census through a page
 *   of shared memory and prints critical-task lines (docs/event-format.md) at
 *   its start and its end;
 * - the workload (--soak-laps), the laps of `syscall_testing --laps`, with
 *   their gauge comparison between laps.
 *
 * scripts/soak-check.py judges the census lines against the tolerances in
 * docs/kstats.md "Soak census"; this process exits 0 when the workload passed,
 * the critical task missed no deadline and every sample was taken.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <fcntl.h>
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
#include <sys/wait.h>

#include "test.h"

#define SOAK_CTL "/soak-ctl"

/* The soak's QEMU functional threshold, kept at twice the worst case measured
 * on the host's clock (docs/rt-budgets.md, "Periodic task lateness over a
 * soak"): a bound on the emulator under this load, not a real-time claim. The
 * task's period is 1 ms, but nothing here says a wake comes within 1 ms; the
 * lateness line gives the distribution. qemu-regress.sh now runs the soak on
 * QEMU's instruction-count clock, where an 8-lap soak's worst wake was 24.6 ms,
 * since on the host's clock a translation-cache flush or a busy runner stops
 * the guest for hundreds of milliseconds. The threshold was left where it was.
 * A 460 ms wake on that clock came from a priority above the task's; one way a
 * thread can still run above it is open (docs/rt-budgets.md, "Open:").
 */
#define SOAK_BUDGET_NS 115000000L

enum {
    SOAK_LINE = 1536,          /* one census line */
    SOAK_START_TIMEOUT_S = 20, /* the critical task's first period */
    SOAK_STOP_TIMEOUT_S = 10,  /* its exit once told to stop */
    SOAK_EPISODES = 32,        /* late episodes the critical task keeps */
    SOAK_CENSUS_PRIO = 40,     /* as rt-abuse's supervisor: above the load, below
                                * the critical task
                                */
    SOAK_CENSUS_DRAIN_MS = 20, /* see census() */
    /* The longest a case may postpone a sample: with a sample a minute, less
     * than the half interval scripts/soak-check.py allows one to be late.
     */
    SOAK_HOLD_MS = 25000,
    SOAK_HOLD_POLL_MS = 20,
};

/* Shared by the supervisor, the critical task and, read-only, the workload. */
struct soak_ctl {
    atomic_int stop;
    _Atomic uint64_t census_seq; /* odd while a census sample is held (census()) */
    _Atomic int owner_pid;       /* the supervisor; 0 until it has set it */
    _Atomic uint64_t periods;
    _Atomic uint64_t misses;
    _Atomic uint64_t max_ns;    /* the worst wake since the start */
    _Atomic uint64_t window_ns; /* the worst since the census last took it */
    _Atomic uint64_t episodes;  /* runs of wakes over half the budget late */
    _Atomic uint64_t t0_ns;     /* the census's time zero */
    _Atomic uint64_t hold_until; /* no sample before this time (soak_census_hold) */
    _Atomic int due;             /* a sample waits for the hold to end */
};

/* An episode the critical task keeps, and prints when it stops. */
struct soak_episode {
    uint64_t at_ns;   /* the first late wake's deadline */
    long worst_ns;    /* the latest wake of the run */
    unsigned periods; /* wakes in the run */
};

/* The lateness distribution: 1 us steps below 8 us, then 8 steps a power of
 * two (12.5 %) up to 2^24 us; the last bucket holds anything later. A
 * percentile is reported as the upper edge of its bucket.
 */
enum {
    LAT_SUB = 8,
    LAT_TOP_LOG2 = 24,
    LAT_BUCKETS = LAT_SUB + (LAT_TOP_LOG2 - 3) * LAT_SUB + 1,
};

static unsigned lat_bucket(long late_ns)
{
    uint64_t us = late_ns > 0 ? (uint64_t) late_ns / 1000U : 0;
    unsigned e;

    if (us < LAT_SUB)
        return (unsigned) us;
    for (e = 3; e < 63 && us >> (e + 1); e++) /* us is in [2^e, 2^(e+1)) */
        ;
    if (e >= LAT_TOP_LOG2)
        return LAT_BUCKETS - 1;
    return LAT_SUB + (e - 3) * LAT_SUB + (unsigned) ((us >> (e - 3)) & (LAT_SUB - 1));
}

/* The upper edge of bucket b, in ns. */
static uint64_t lat_bucket_top(unsigned b)
{
    unsigned e, sub;

    if (b < LAT_SUB)
        return (b + 1) * 1000ULL;
    if (b >= LAT_BUCKETS - 1)
        return UINT64_MAX;
    e = 3 + (b - LAT_SUB) / LAT_SUB;
    sub = (b - LAT_SUB) % LAT_SUB;
    return ((uint64_t) (LAT_SUB + sub + 1) << (e - 3)) * 1000ULL;
}

/* The upper edge of the bucket holding the q-th per-mille wake of n. */
static uint64_t lat_percentile(const unsigned long *lat, uint64_t n, unsigned q)
{
    uint64_t want = (n * q + 999) / 1000, seen = 0;

    for (unsigned b = 0; b < LAT_BUCKETS; b++)
        if ((seen += lat[b]) >= want && want)
            return lat_bucket_top(b);
    return 0;
}

/* One zeroed page, shared by name with the critical task. */
static struct soak_ctl *soak_ctl_map(int create)
{
    _Static_assert(sizeof(struct soak_ctl) <= __PAGESIZE, "the control block is one page");
    return test_shm_page(SOAK_CTL, create);
}

static struct soak_ctl *census_ctl;
static int census_tried;
static pthread_mutex_t census_lock = PTHREAD_MUTEX_INITIALIZER;

/* A page whose supervisor is gone leaves census_seq odd for good. It is
 * stale when its owner is recorded and no longer exists; an owner not yet
 * recorded (the page was just made) counts as live.
 */
static int census_page_stale(const struct soak_ctl *ctl)
{
    int owner = atomic_load(&ctl->owner_pid);

    return owner > 0 && kill((pid_t) owner, 0) != 0 && errno == ESRCH;
}

/* Readers can retain a sequence pointer, so retired mappings stay mapped. */
void soak_census_reset(void)
{
    (void) pthread_mutex_lock(&census_lock);
    census_ctl = NULL;
    census_tried = 0;
    (void) pthread_mutex_unlock(&census_lock);
}

/* Called with census_lock held. */
static int census_stale_locked(void)
{
    struct soak_ctl *cur;

    if (!census_ctl || !census_page_stale(census_ctl))
        return 0;
    /* Unlink by name only if the name still holds a page whose owner is gone:
     * a newer soak may have replaced the one this process mapped.
     */
    cur = soak_ctl_map(0);
    if (cur) {
        if (census_page_stale(cur))
            (void) shm_unlink(SOAK_CTL);
        (void) munmap(cur, __PAGESIZE);
    }
    census_ctl = NULL;
    census_tried = 1; /* absent until a reset says to look again */
    return 1;
}

int soak_census_stale(const _Atomic uint64_t *seq)
{
    int stale;

    (void) pthread_mutex_lock(&census_lock);
    stale = !census_ctl || seq != &census_ctl->census_seq || census_stale_locked();
    (void) pthread_mutex_unlock(&census_lock);
    return stale;
}

const _Atomic uint64_t *soak_census_seq(void)
{
    const _Atomic uint64_t *seq;

    (void) pthread_mutex_lock(&census_lock);
    if (!census_tried) {
        census_tried = 1;
        census_ctl = soak_ctl_map(0);
    }
    if (census_ctl)
        (void) census_stale_locked();
    seq = census_ctl ? &census_ctl->census_seq : NULL;
    (void) pthread_mutex_unlock(&census_lock);
    return seq;
}

/* A suite case that fills memory on purpose would put its fill in the census as
 * a loss. It takes a hold first: census postpones a sample until the case
 * lets go, or until SOAK_HOLD_MS has passed, so a case that hangs or dies
 * delays one sample and hides nothing after it. Both sides store before they
 * load (here and in census), so either the sample sees the hold or this sees
 * the sample, and waits for it. A sample already postponed goes before a new
 * hold, or one case after another could keep it out.
 */
void soak_census_hold(void)
{
    const _Atomic uint64_t *seq = soak_census_seq();
    struct soak_ctl *ctl = census_ctl;
    uint64_t give_up = test_mono_ns() + SOAK_HOLD_MS * 1000000ULL;

    if (!seq || !ctl)
        return;
    while (atomic_load(&ctl->due) && test_mono_ns() < give_up)
        sleep_ms(SOAK_HOLD_POLL_MS);
    atomic_store(&ctl->hold_until, test_mono_ns() + SOAK_HOLD_MS * 1000000ULL);
    while ((atomic_load(seq) & 1) && !soak_census_stale(seq) && test_mono_ns() < give_up)
        sleep_ms(SOAK_HOLD_POLL_MS);
}

void soak_census_release(void)
{
    if (soak_census_seq() && census_ctl)
        atomic_store(&census_ctl->hold_until, 0);
}

/* Test fixture: make = 1 leaves a census page owned by this process with the
 * sequence odd, as a supervisor killed mid-sample would; make = 0 removes it.
 */
int soak_census_fixture(int make)
{
    struct soak_ctl *ctl;

    soak_census_reset();
    if (!make)
        return shm_unlink(SOAK_CTL);
    if (!(ctl = soak_ctl_map(1)))
        return -1;
    atomic_store(&ctl->owner_pid, (int) getpid());
    atomic_store(&ctl->census_seq, 1);
    (void) munmap(ctl, __PAGESIZE);
    return 0;
}

static void raise_max(_Atomic uint64_t *slot, uint64_t v)
{
    uint64_t cur = atomic_load(slot);

    while (v > cur && !atomic_compare_exchange_weak(slot, &cur, v))
        ;
}

/* --- the critical task ---------------------------------------------------- */

int soak_critical(void)
{
    struct soak_ctl *ctl = soak_ctl_map(0);
    struct sched_param sp = {.sched_priority = rta_crit_prio};
    unsigned long buckets[RTA_HIST_SLOTS] = {0};
    static unsigned long lat[LAT_BUCKETS];
    struct soak_episode ep[SOAK_EPISODES] = {{0}};
    uint64_t deadline, periods = 0, misses = 0, episodes = 0;
    uint64_t run = 0, run_max = 0, run_at = 0, run_start = 0;
    int in_episode = 0;

    if (!ctl) {
        printf("soak critical: setup: %s\n", strerror(errno));
        return EXIT_FAILURE;
    }
    if (pthread_setschedparam(pthread_self(), SCHED_FIFO, &sp) != EOK) {
        printf("soak critical: SCHED_FIFO %d refused\n", rta_crit_prio);
        return EXIT_FAILURE;
    }
    printf("critical-task phase=start pid=%d priority=%d period_ns=%ld budget_ns=%ld\n",
           (int) getpid(), rta_crit_prio, rta_period_ns, SOAK_BUDGET_NS);
    (void) fflush(stdout);

    deadline = test_mono_ns();
    while (!atomic_load(&ctl->stop)) {
        long late = rta_next_period(&deadline);

        rta_histogram_add(buckets, late);
        lat[lat_bucket(late)]++;
        misses += late > SOAK_BUDGET_NS;
        /* A wake more than a period late: the task is catching up after a
         * stall, one period a wake. The longest such run says how many periods
         * the worst stall cost.
         */
        if (late > rta_period_ns) {
            if (!run++)
                run_start = deadline;
            if (run > run_max) {
                run_max = run;
                run_at = run_start;
            }
        } else {
            run = 0;
        }
        /* One stall makes a run of late wakes, the task catching up period by
         * period: an episode is such a run of wakes over half the budget late.
         * Nothing is printed here: a console write would delay the next wake.
         */
        if (late > SOAK_BUDGET_NS / 2) {
            if (!in_episode) {
                in_episode = 1;
                if (episodes < SOAK_EPISODES)
                    ep[episodes] = (struct soak_episode) {.at_ns = deadline};
                atomic_store(&ctl->episodes, ++episodes);
            }
            if (episodes <= SOAK_EPISODES) {
                ep[episodes - 1].periods++;
                if (late > ep[episodes - 1].worst_ns)
                    ep[episodes - 1].worst_ns = late;
            }
        } else {
            in_episode = 0;
        }
        atomic_store(&ctl->misses, misses);
        raise_max(&ctl->max_ns, (uint64_t) late);
        raise_max(&ctl->window_ns, (uint64_t) late);
        atomic_store(&ctl->periods, ++periods);
    }

    for (uint64_t i = 0; i < episodes && i < SOAK_EPISODES; i++)
        printf("soak critical: late episode t_ms=%lld deadline_ns=%llu worst_ns=%ld periods=%u\n",
               ((long long) ep[i].at_ns - (long long) atomic_load(&ctl->t0_ns)) / 1000000LL,
               (unsigned long long) ep[i].at_ns, ep[i].worst_ns, ep[i].periods);
    printf("soak critical: episodes=%llu\n", (unsigned long long) episodes);
    rta_histogram_print("soak critical histogram", buckets);
    /* Percentiles as bucket upper edges (12.5 % wide), max exact; the late run
     * in periods, and when it started (ms since the census's time zero).
     */
    printf("soak critical: lateness p50_ns=%llu p99_ns=%llu p999_ns=%llu max_ns=%llu "
           "late_run_periods=%llu late_run_t_ms=%lld\n",
           (unsigned long long) lat_percentile(lat, periods, 500),
           (unsigned long long) lat_percentile(lat, periods, 990),
           (unsigned long long) lat_percentile(lat, periods, 999),
           (unsigned long long) atomic_load(&ctl->max_ns), (unsigned long long) run_max,
           run_max ? ((long long) run_at - (long long) atomic_load(&ctl->t0_ns)) / 1000000LL
                   : 0LL);
    printf("critical-task phase=continuing pid=%d periods=%llu misses=%llu max_ns=%llu "
           "mono_ns=%llu\n",
           (int) getpid(), (unsigned long long) periods, (unsigned long long) misses,
           (unsigned long long) atomic_load(&ctl->max_ns), (unsigned long long) test_mono_ns());
    (void) fflush(stdout);
    return misses ? EXIT_FAILURE : EXIT_SUCCESS;
}

/* --- the supervisor ------------------------------------------------------- */

enum { CENSUS_HELD = 1 };

/* Whether a suite case holds the census off; if so the sample is marked due. */
static bool census_held(struct soak_ctl *ctl)
{
    if (test_mono_ns() >= atomic_load(&ctl->hold_until))
        return false;
    atomic_store(&ctl->due, 1);
    return true;
}

/* Print one census line: the sample's number, its time since t0, the census,
 * the critical task's counts, and how long the census took. /sys/kstats is
 * opened for the sample only: its server has a fixed pool of open files, and a
 * suite case counts them. Returns 0, or -1 if /sys/kstats could not be read.
 *
 * While the sample is held, its descriptor and the /proc directories it reads
 * are connections and notices in the gauges, so census_seq is odd from before
 * the first open until roottask has retired them: a suite case that compares a
 * gauge with a baseline reads it with kstats_quiet, which waits out the odd
 * span and rejects a read the census overlapped. Roottask retires a connection
 * on its disconnect notice after the close returns, at the census's priority
 * and above the suite's threads: SOAK_CENSUS_DRAIN_MS covers that.
 *
 * With may_wait, a sample due while a suite case holds the census off
 * (soak_census_hold) is not taken: CENSUS_HELD, with due set, and the caller
 * tries again.
 */
static int census(int sample, uint64_t t0, struct soak_ctl *ctl, bool may_wait)
{
    char line[SOAK_LINE];
    uint64_t begin, end;
    size_t len;
    int fd, rc = -1;

    if (may_wait && census_held(ctl))
        return CENSUS_HELD;
    atomic_fetch_add(&ctl->census_seq, 1);
    if (may_wait && census_held(ctl)) {
        /* Taken since the look above. */
        atomic_fetch_add(&ctl->census_seq, 1);
        return CENSUS_HELD;
    }
    begin = test_mono_ns();
    fd = open("/sys/kstats", O_RDONLY);
    snprintf(line, sizeof line, "census sample=%d t_ms=%llu", sample,
             (unsigned long long) ((begin - t0) / 1000000ULL));
    if (fd >= 0) {
        rc = leak_census(fd, line, sizeof line);
        (void) close(fd);
    }
    end = test_mono_ns();
    sleep_ms(SOAK_CENSUS_DRAIN_MS);
    atomic_fetch_add(&ctl->census_seq, 1);
    atomic_store(&ctl->due, 0);
    len = strlen(line);
    snprintf(line + len, sizeof line - len,
             " crit.periods=%llu crit.misses=%llu crit.episodes=%llu crit.window_ns=%llu "
             "census.ns=%llu",
             (unsigned long long) atomic_load(&ctl->periods),
             (unsigned long long) atomic_load(&ctl->misses),
             (unsigned long long) atomic_load(&ctl->episodes),
             (unsigned long long) atomic_exchange(&ctl->window_ns, 0),
             (unsigned long long) (end - begin));
    printf("%s\n", line);
    (void) fflush(stdout);
    return rc;
}

/* Spawn this binary with argv; 0 if it could not start. */
static pid_t spawn_self(char *const argv[])
{
    pid_t pid;

    return posix_spawn(&pid, "/bin/syscall_testing", NULL, NULL, argv, test_initial_envp) ==
                   EOK
               ? pid
               : 0;
}

int soak(long seconds, int laps, int interval_s)
{
    char secs[24], nlaps[16];
    char *crit_argv[] = {"syscall_testing", "--soak-critical", NULL};
    char *work_argv[] = {"syscall_testing", "--soak-laps", nlaps, secs, NULL};
    const uint64_t step = (uint64_t) interval_s * 1000000000U;
    struct sched_param sp;
    struct soak_ctl *ctl;
    uint64_t t0, next;
    pid_t critical, work = 0;
    int samples = 0, bad_samples = 0, work_status = -1, crit_status = -1, status, rc;
    int prio_failed = 0, ok = 0, postponed = 0;
    bool held = false;
    long long work_ms = -1; /* when the workload's exit was seen, ms after t0 */

    printf("=== RTMux soak ===\n");
    printf("census begin seconds=%ld laps=%d interval_s=%d period_ns=%ld budget_ns=%ld "
           "stop_timeout_s=%d\n",
           seconds, laps, interval_s, rta_period_ns, SOAK_BUDGET_NS, SOAK_STOP_TIMEOUT_S);
    (void) fflush(stdout);
    if (!(ctl = soak_ctl_map(1))) {
        printf("soak: setup: %s\n", strerror(errno));
        (void) shm_unlink(SOAK_CTL);
        return EXIT_FAILURE;
    }
    atomic_store(&ctl->owner_pid, (int) getpid());
    if (!(critical = spawn_self(crit_argv))) {
        printf("soak: cannot start the critical task\n");
        goto out;
    }
    for (int i = 0; i < SOAK_START_TIMEOUT_S * 10 && !atomic_load(&ctl->periods); i++)
        sleep_ms(100);
    if (!atomic_load(&ctl->periods)) {
        printf("soak: the critical task did not start\n");
        (void) kill(critical, SIGKILL);
        (void) test_waitpid(critical, &status);
        goto out;
    }

    t0 = test_mono_ns();
    atomic_store(&ctl->t0_ns, t0);
    printf("soak: time origin mono_ns=%llu\n", (unsigned long long) t0);
    bad_samples += census(samples++, t0, ctl, false) != 0;
    snprintf(secs, sizeof secs, "%ld", seconds);
    snprintf(nlaps, sizeof nlaps, "%d", laps);
    if (!(work = spawn_self(work_argv)))
        printf("soak: cannot start the workload\n");

    /* Only now, so the workload does not inherit it: the census runs above the
     * suite's threads (on one hart a suite case can hold the hart for seconds)
     * and below the critical task, for the tens of milliseconds a sample takes.
     */
    sp.sched_priority = SOAK_CENSUS_PRIO;
    if ((rc = pthread_setschedparam(pthread_self(), SCHED_FIFO, &sp)) != EOK) {
        /* An unboosted census is starved for seconds by a suite case on one
         * hart and its cadence then measures the suite, not the system: the
         * soak fails rather than run that way.
         */
        printf("soak: the census's SCHED_FIFO %d refused: %s\n", SOAK_CENSUS_PRIO, strerror(rc));
        prio_failed = 1;
        if (work) {
            (void) kill(work, SIGKILL);
            if (test_waitpid(work, &status) == work)
                work_status = status;
            work = 0;
        }
    }

    /* A sample every interval_s on the clock from t0. One taken late does not
     * make the next ones early: a slot that passed is skipped, and the gap
     * shows in t_ms. The workload's exit is noticed within a second and gets
     * the last sample.
     */
    next = t0 + step;
    while (work) {
        pid_t got = waitpid(work, &status, WNOHANG);

        if (got == work) {
            work_status = status;
            work_ms = (long long) ((test_mono_ns() - t0) / 1000000U);
            break;
        }
        /* The workload can no longer be waited for: its status is lost, and the
         * soak fails (workload_status stays -1).
         */
        if (got == -1 && errno != EINTR) {
            printf("soak: cannot wait for the workload: %s\n", strerror(errno));
            break;
        }
        if (test_mono_ns() >= next) {
            rc = census(samples, t0, ctl, true);
            if (rc == CENSUS_HELD) {
                postponed += !held;
                held = true;
                sleep_ms(SOAK_HOLD_POLL_MS);
                continue;
            }
            held = false;
            samples++;
            bad_samples += rc != 0;
            while (next <= test_mono_ns())
                next += step;
            continue;
        }
        sleep_ms(1000);
    }
    /* The workload is gone, and any hold with it. */
    bad_samples += census(samples++, t0, ctl, false) != 0;

    atomic_store(&ctl->stop, 1);
    for (int i = 0; i <= SOAK_STOP_TIMEOUT_S; i++) {
        if (waitpid(critical, &status, WNOHANG) == critical) {
            crit_status = status;
            break;
        }
        sleep_ms(1000);
    }
    if (crit_status == -1) {
        printf("soak: the critical task did not stop\n");
        (void) kill(critical, SIGKILL);
        (void) test_waitpid(critical, &status);
    }
    printf(
        "census end samples=%d t_ms=%llu work_t_ms=%lld unreadable=%d workload_status=%d "
        "critical_status=%d prio_failed=%d postponed=%d periods=%llu misses=%llu max_ns=%llu\n",
        samples, (unsigned long long) ((test_mono_ns() - t0) / 1000000U), work_ms, bad_samples,
        work_status, crit_status, prio_failed, postponed,
        (unsigned long long) atomic_load(&ctl->periods),
        (unsigned long long) atomic_load(&ctl->misses),
        (unsigned long long) atomic_load(&ctl->max_ns));
    ok = work_status == 0 && crit_status == 0 && !bad_samples && !prio_failed &&
         !atomic_load(&ctl->misses);

out:
    (void) munmap(ctl, __PAGESIZE);
    (void) shm_unlink(SOAK_CTL);
    return ok ? EXIT_SUCCESS : EXIT_FAILURE;
}
