/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * crash-storm.c — `syscall_testing --crash-storm N`: N crashing children,
 * cycling through the crash kinds, while a 10 ms heartbeat thread measures how
 * long it is kept off the CPU.
 *
 * Each child must be reaped with its kind's signal. Afterwards the kernel
 * object gauges must return to their values from before the storm, and the
 * heartbeat's longest gap between two wakeups must stay under the bound. The
 * console side (rate-limited fault reports carrying a suppressed count, no
 * FATAL) is checked from the log by scripts/crash-storm-check.sh.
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
#include <sys/wait.h>

#include "test.h"

enum {
    HEARTBEAT_PERIOD_NS = 10 * 1000 * 1000, /* 10 ms */
    HEARTBEAT_MAX_GAP_US = 100 * 1000,      /* the gap bound: 100 ms */
    HEARTBEAT_PRIORITY = 50,                /* above the storm's spawns */
    PROGRESS_EVERY = 1000,
    NKINDS_MAX = 8,
};

static const struct crash_kind {
    const char *arg;
    int signo;
} crash_kinds[] = {
    {"--fault-main-stack-overflow", SIGSEGV},
    {"--fault-worker-stack-overflow", SIGSEGV},
    {"--fault-sigsegv", SIGSEGV},
    {"--fault-abort", SIGABRT},
    {"--fault-illegal", SIGILL},
};
#define NKINDS (sizeof crash_kinds / sizeof crash_kinds[0])

struct heartbeat {
    atomic_int stop;
    atomic_int started;
    atomic_int iteration; /* the storm's current child, for max_gap_at */
    uint64_t max_gap_ns;  /* written by the heartbeat, read after the join */
    int max_gap_at;
    uint64_t beats;
    uint64_t over_bound;  /* gaps above HEARTBEAT_MAX_GAP_US */
    uint64_t stop_ns;     /* when the storm ended, set before stop */
    int policy, priority; /* as the heartbeat thread runs */
    uint64_t over_by_kind[NKINDS_MAX]; /* the same, by the kind running when it ended */
    struct {
        int iteration;
        uint64_t gap_ns, at_ns;
    } over[16];               /* the first over-bound gaps, for the report */
};

/* Record one gap between two wakeups, ending at now: the longest gap and the
 * storm's child running when it ended, and each gap over the bound (the first
 * few with when they ended, all of them by crash kind).
 */
static void heartbeat_note(struct heartbeat *hb, uint64_t gap, uint64_t now)
{
    int at = atomic_load(&hb->iteration);

    if (gap > hb->max_gap_ns) {
        hb->max_gap_ns = gap;
        hb->max_gap_at = at;
    }
    if (gap / 1000 > HEARTBEAT_MAX_GAP_US) {
        if (hb->over_bound < sizeof hb->over / sizeof hb->over[0]) {
            hb->over[hb->over_bound].iteration = at;
            hb->over[hb->over_bound].gap_ns = gap;
            hb->over[hb->over_bound].at_ns = now;
        }
        hb->over_bound++;
        hb->over_by_kind[(size_t) at % NKINDS]++;
    }
}

/* Sleep one period at a time and record the longest time between two wakeups;
 * a gap above the period is time the storm kept this thread off the CPU (or
 * the sleep overshot: the figure is a conservative response time). The storm
 * starts only after the first wakeup, and the interval from the last wakeup to
 * the stop counts too, so a heartbeat starved to the end is not a pass.
 */
static void *heartbeat_main(void *arg)
{
    struct heartbeat *hb = arg;
    const struct timespec period = {.tv_sec = 0, .tv_nsec = HEARTBEAT_PERIOD_NS};
    struct sched_param sp;
    uint64_t last;

    if (pthread_getschedparam(pthread_self(), &hb->policy, &sp) == EOK)
        hb->priority = sp.sched_priority;
    (void) nanosleep(&period, NULL);
    last = test_mono_ns();
    atomic_store(&hb->started, 1);
    while (!atomic_load(&hb->stop)) {
        uint64_t now;

        (void) nanosleep(&period, NULL);
        now = test_mono_ns();
        heartbeat_note(hb, now - last, now);
        last = now;
        hb->beats++;
    }
    heartbeat_note(hb, hb->stop_ns > last ? hb->stop_ns - last : 0, hb->stop_ns);
    return NULL;
}

static int heartbeat_start(pthread_t *tid, struct heartbeat *hb)
{
    int rc = test_start_thread(tid, SCHED_FIFO, HEARTBEAT_PRIORITY, heartbeat_main, hb);

    if (rc != EOK)
        return rc;
    while (!atomic_load(&hb->started))
        (void) sched_yield();
    return EOK;
}

/* Child i of the storm, of kind i mod NKINDS: 0 when it was reaped with the
 * kind's signal, the posix_spawn error when it could not start,
 * CRASH_EXITED when it exited instead (as a child that cannot get memory for
 * its worker thread does), CRASH_UNREAPED when waitpid failed, and -1 when it
 * was killed by another signal. *err_out is the spawn's error, or waitpid's
 * errno when the reap failed, else 0. rt-abuse.c runs the same storm under its
 * load.
 */
int crash_storm_child(int i, int *status_out, int *err_out)
{
    const struct crash_kind *k = &crash_kinds[(size_t) i % NKINDS];
    char *quiet = k->signo == SIGSEGV && strstr(k->arg, "stack") ? "--quiet" : NULL;
    char *argv[] = {"syscall_testing", (char *) k->arg, quiet, NULL};
    pid_t pid;
    int status = 0, rc;

    *status_out = -1;
    *err_out = 0;
    rc = posix_spawn(&pid, "/bin/syscall_testing", NULL, NULL, argv, NULL);
    if (rc != EOK) {
        *err_out = rc;
        return rc;
    }
    /* rt-abuse runs this under its load, where a caught signal can
     * interrupt the reap.
     */
    if (test_waitpid(pid, &status) != pid) {
        *err_out = errno;
        return CRASH_UNREAPED;
    }
    *status_out = status;
    if (WIFEXITED(status))
        return CRASH_EXITED;
    return WIFSIGNALED(status) && WTERMSIG(status) == k->signo ? 0 : -1;
}

int crash_storm(int iterations)
{
    struct heartbeat hb = {0};
    long base[LEAK_GAUGES], was = 0, now = 0;
    unsigned wrong[NKINDS] = {0};
    const char *off = NULL;
    pthread_t tid;
    int fd, reaped = 0, rc;
    uint64_t start_ns;

    printf("=== RTMux Crash Storm ===\n");
    fd = open("/sys/kstats", O_RDONLY);
    if (fd < 0 || leak_gauges_sample(fd, base) != 0) {
        printf("crash-storm: cannot read /sys/kstats: %s\n", strerror(errno));
        return EXIT_FAILURE;
    }
    start_ns = test_mono_ns();
    rc = heartbeat_start(&tid, &hb);
    if (rc != EOK) {
        printf("crash-storm: heartbeat: %s\n", strerror(rc));
        return EXIT_FAILURE;
    }
    for (int i = 0; i < iterations; i++) {
        int status, err;

        atomic_store(&hb.iteration, i);
        if (crash_storm_child(i, &status, &err) == 0)
            reaped++;
        else
            wrong[(size_t) i % NKINDS]++;
        if ((i + 1) % PROGRESS_EVERY == 0)
            printf("crash-storm: done=%d reaped=%d\n", i + 1, reaped);
    }
    hb.stop_ns = test_mono_ns();
    atomic_store(&hb.stop, 1);
    (void) pthread_join(tid, NULL);
    off = leak_gauges_settle(fd, base, &was, &now);
    (void) close(fd);

    _Static_assert(NKINDS <= NKINDS_MAX, "one over-bound count per kind");
    for (size_t k = 0; k < NKINDS; k++) {
        if (hb.over_by_kind[k])
            printf("crash-storm: kind %s: %llu heartbeat gaps above the bound\n",
                   crash_kinds[k].arg, (unsigned long long) hb.over_by_kind[k]);
        if (wrong[k])
            printf("crash-storm: kind %s: %u children not reaped with signal %d\n",
                   crash_kinds[k].arg, wrong[k], crash_kinds[k].signo);
    }
    for (uint64_t g = 0; g < hb.over_bound && g < sizeof hb.over / sizeof hb.over[0]; g++)
        printf("crash-storm: gap %llu us at iteration %d, %llu ms into the storm\n",
               (unsigned long long) (hb.over[g].gap_ns / 1000), hb.over[g].iteration,
               (unsigned long long) ((hb.over[g].at_ns - start_ns) / 1000000));
    if (off)
        printf("crash-storm: gauge %s before=%ld after=%ld\n", off, was, now);
    printf("crash-storm: iterations=%d kinds=%zu reaped=%d heartbeat_policy=%s "
           "heartbeat_priority=%d beats=%llu max_gap_us=%llu "
           "gap_bound_us=%d over_bound=%llu max_gap_at=%d max_gap_kind=%s gauges=%s\n",
           iterations, NKINDS, reaped, hb.policy == SCHED_FIFO ? "fifo" : "other",
           hb.priority, (unsigned long long) hb.beats,
           (unsigned long long) (hb.max_gap_ns / 1000), HEARTBEAT_MAX_GAP_US,
           (unsigned long long) hb.over_bound, hb.max_gap_at,
           crash_kinds[(size_t) hb.max_gap_at % NKINDS].arg, off ? "off" : "settled");
    rc = reaped == iterations && !off && hb.beats > 0 && hb.policy == SCHED_FIFO &&
         hb.priority == HEARTBEAT_PRIORITY && hb.max_gap_ns / 1000 <= HEARTBEAT_MAX_GAP_US;
    printf("RTMux crash-storm verdict: %s\n", rc ? "PASS" : "FAIL");
    return rc ? EXIT_SUCCESS : EXIT_FAILURE;
}
