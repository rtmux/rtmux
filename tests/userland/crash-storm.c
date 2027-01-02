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
 * It also holds the debug-inject case for one crash kind, the faulting worker,
 * whose fault's kill meets its main thread inside a join.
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
#include <sys/calls.h>
#include <sys/states.h>
#include <sys/wait.h>

#include "test-util.h"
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

/* The page the join-kill child reports in: where its main thread got to. */
#define JOIN_KILL_SHM "/crash-storm-join-kill"
#define JOIN_KILL_HOLD_MS "5000"
#define JOIN_KILL_WAIT_MS 4000

enum { JOIN_KILL_JOINING = 1, JOIN_KILL_ESCAPED };

struct join_kill_page {
    atomic_int state;   /* JOIN_KILL_*, 0 before the join */
    atomic_int join_rc; /* pthread_join's return, once escaped */
};

/* The harts the two threads run on: the last two, off the boot hart, whose
 * timers would stop while the main thread is held there.
 */
static unsigned join_kill_hart(int which)
{
    return (unsigned) (sysconf(_SC_NPROCESSORS_ONLN) - 1 - which);
}

/* The worker, on a hart of its own (pinned at its creation): it overflows once the main thread is in
 * its held join (its current kernel call, running), so the fault's kill meets
 * the join inside the hold. It asks /proc without sleeping between looks, and
 * not /bin/inject: reaping that helper waits for a grace period, which the held
 * hart delays until the hold ends. If the join is never seen held, the worker
 * returns and the case fails.
 */
static void *join_kill_worker(void *arg)
{
    int fd = test_proc_open(getpid());
    uint64_t end = test_mono_ns() + JOIN_KILL_WAIT_MS * 1000000ULL;
    procfs_status st;

    if (fd < 0)
        return (void *) (intptr_t) EXIT_FAILURE;
    while (test_mono_ns() < end) {
        if (test_tid_status(fd, 1, &st) == EOK && st.syscall == __KSYS_THREAD_JOIN &&
            st.state == STATE_RUNNING) {
            (void) close(fd);
            return stack_guard_worker(arg);
        }
        (void) sched_yield();
    }
    (void) close(fd);
    return (void *) (intptr_t) EXIT_FAILURE;
}

/* --fault-worker-join-kill: as --fault-worker-stack-overflow, with the join
 * held (STALL_JOIN_KILL) until the worker's fault has marked this thread for
 * the kill and an IPI was taken inside the join, which the fault's kill then
 * refuses. The thread must die there. One that returns only stores to the
 * shared page and returns: a kernel call would take the pending kill and hide
 * the escape.
 */
int stack_guard_join_kill_child(void)
{
    struct join_kill_page *pg = test_shm_page(JOIN_KILL_SHM, 0);
    char pid[16];
    pthread_t tid;
    int rc;

    /* The worker inherits the mask in force at its creation: the worker's hart,
     * not this thread's, whose held join would leave it no hart to run on.
     */
    (void) snprintf(pid, sizeof pid, "%d", (int) getpid());
    if (!pg || test_pin_mask(1U << join_kill_hart(1)) != 0 ||
        inject_run("stall-join-kill", pid, JOIN_KILL_HOLD_MS) != 0)
        return EXIT_FAILURE;
    if (pthread_create(&tid, NULL, join_kill_worker, &tid) != EOK ||
        test_pin_mask(1U << join_kill_hart(0)) != 0)
        return EXIT_FAILURE;
    atomic_store(&pg->state, JOIN_KILL_JOINING);
    rc = pthread_join(tid, NULL);
    atomic_store(&pg->join_rc, rc);
    atomic_store(&pg->state, JOIN_KILL_ESCAPED);
    return rc;
}

/* A process whose worker faults while its main thread is in a join that the
 * kill refuses is reaped with SIGSEGV, and the main thread never returns from
 * that join. Without the check at the kernel call's return, the main thread
 * returned to user mode with the kill still pending, and the process could
 * exit on its own.
 */
void test_worker_fault_join_kill(void)
{
    const char *name = "worker_fault_refused_join";
    char *argv[] = {"syscall_testing", "--fault-worker-join-kill", NULL};
    struct join_kill_page *pg;
    char detail[192];
    pid_t pid;
    int status = 0, state;
    int escaped;
    bool taken;

    if (inject_run("alloc-status", NULL, NULL) != 0) {
        test_skip(name, "fault injection unavailable");
        return;
    }
    if (sysconf(_SC_NPROCESSORS_ONLN) < 3) {
        test_skip(name, "needs two harts besides the boot hart");
        return;
    }
    pg = test_shm_page(JOIN_KILL_SHM, 1);
    if (!pg) {
        test_fail(name, strerror(errno));
        return;
    }
    if (posix_spawn(&pid, "/bin/syscall_testing", NULL, NULL, argv, NULL) != 0) {
        test_fail(name, "spawn failed");
        goto out;
    }
    if (test_waitpid(pid, &status) != pid) {
        test_fail(name, "the child was not reaped");
        goto out;
    }
    taken = inject_run("site-status", "join-kill-taken", NULL) == 0;
    /* 3: the flag is clear; 0 is set, and anything else a probe that failed. */
    escaped = inject_run("site-status", "kill-escaped", NULL);
    state = atomic_load(&pg->state);
    (void) snprintf(detail, sizeof detail,
                    "status %#x, joined %s, kill taken in the join %s, returned to user mode "
                    "with the kill pending %s, join returned %s (%d)",
                    status, state >= JOIN_KILL_JOINING ? "yes" : "no", taken ? "yes" : "no",
                    escaped == 3 ? "no" : escaped == 0 ? "yes" : "unknown", state == JOIN_KILL_ESCAPED ? "yes" : "no",
                    atomic_load(&pg->join_rc));
    printf("  INFO  %s: %s\n", name, detail);
    check(taken && escaped == 3 && state == JOIN_KILL_JOINING && WIFSIGNALED(status) &&
              WTERMSIG(status) == SIGSEGV,
          name, detail);
out:
    (void) inject_run("site-release", "join-kill", NULL);
    (void) munmap(pg, __PAGESIZE);
    (void) shm_unlink(JOIN_KILL_SHM);
}

/* The kernel's null call (slot 0), which does nothing and returns through
 * kernel_exit. No library function makes it, so STALL_KEXIT_KILL can pick out
 * the main thread's return by it.
 */
static inline long exit_kill_null_call(void)
{
    register long a7 __asm__("a7") = 0;
    register long a0 __asm__("a0");

    __asm__ volatile("ecall" : "=r"(a0) : "r"(a7) : "memory");
    return a0;
}

enum { EXIT_KILL_CALLING = 1, EXIT_KILL_SURVIVED };

/* As join_kill_worker, once the main thread's last kernel call is the null
 * call, which means it has left for the null-call loop on its own hart. That
 * is only a hint of where it is: the fault itself waits in the kernel until the
 * main thread is held (STALL_FAULT_KILL waits for STALL_KEXIT_KILL's hold).
 */
static void *exit_kill_worker(void *arg)
{
    int fd = test_proc_open(getpid());
    uint64_t end = test_mono_ns() + JOIN_KILL_WAIT_MS * 1000000ULL;
    procfs_status st;

    if (fd < 0)
        return (void *) (intptr_t) EXIT_FAILURE;
    while (test_mono_ns() < end) {
        if (test_tid_status(fd, 1, &st) == EOK && st.syscall == 0) {
            (void) close(fd);
            return stack_guard_worker(arg);
        }
        (void) sched_yield();
    }
    (void) close(fd);
    return (void *) (intptr_t) EXIT_FAILURE;
}

/* --fault-worker-exit-kill: the main thread makes null calls while its worker
 * overflows. Its first return from one is held in kernel_exit, past the
 * special-return check, until the fault has marked it for the kill
 * (STALL_KEXIT_KILL). The fault waits for that hold before it marks the
 * thread, and holds the kill's IPIs until a marked thread returns to user mode
 * (STALL_FAULT_KILL). The thread must die in that return.
 */
int stack_guard_exit_kill_child(void)
{
    struct join_kill_page *pg = test_shm_page(JOIN_KILL_SHM, 0);
    char pid[16];
    pthread_t tid;
    uint64_t end;

    (void) snprintf(pid, sizeof pid, "%d", (int) getpid());
    if (!pg || test_pin_mask(1U << join_kill_hart(1)) != 0 ||
        inject_run("stall-exit-kill", pid, JOIN_KILL_HOLD_MS) != 0)
        return EXIT_FAILURE;
    if (pthread_create(&tid, NULL, exit_kill_worker, &tid) != EOK ||
        test_pin_mask(1U << join_kill_hart(0)) != 0)
        return EXIT_FAILURE;
    atomic_store(&pg->state, EXIT_KILL_CALLING);
    end = test_mono_ns() + 2ULL * JOIN_KILL_WAIT_MS * 1000000ULL;
    for (unsigned n = 1;; n++) {
        (void) exit_kill_null_call();
        if (!(n & 1023) && test_mono_ns() >= end)
            break;
    }
    atomic_store(&pg->state, EXIT_KILL_SURVIVED);
    return EXIT_FAILURE;
}

/* A fault marks every sibling for the kill before it sends them the kill's
 * IPIs. A sibling in kernel_exit that passed its special-return check before
 * the mark must not resume in user mode with the kill pending: without the
 * look at the common exit it did, and ran on until the IPI landed.
 */
void test_worker_fault_exit_kill(void)
{
    const char *name = "worker_fault_kill_before_ipi";
    char *argv[] = {"syscall_testing", "--fault-worker-exit-kill", NULL};
    struct join_kill_page *pg;
    char detail[160];
    pid_t pid;
    int status = 0, state, escaped;
    bool taken;

    if (inject_run("alloc-status", NULL, NULL) != 0) {
        test_skip(name, "fault injection unavailable");
        return;
    }
    if (sysconf(_SC_NPROCESSORS_ONLN) < 3) {
        test_skip(name, "needs two harts besides the boot hart");
        return;
    }
    pg = test_shm_page(JOIN_KILL_SHM, 1);
    if (!pg) {
        test_fail(name, strerror(errno));
        return;
    }
    if (posix_spawn(&pid, "/bin/syscall_testing", NULL, NULL, argv, NULL) != 0) {
        test_fail(name, "spawn failed");
        goto out;
    }
    if (test_waitpid(pid, &status) != pid) {
        test_fail(name, "the child was not reaped");
        goto out;
    }
    taken = inject_run("site-status", "kexit-kill-taken", NULL) == 0;
    /* 3: the flag is clear; 0 is set, and anything else a probe that failed. */
    escaped = inject_run("site-status", "kill-escaped", NULL);
    state = atomic_load(&pg->state);
    (void) snprintf(detail, sizeof detail,
                    "status %#x, calling %s, marked in the hold %s, returned to user mode with "
                    "the kill pending %s, survived %s",
                    status, state >= EXIT_KILL_CALLING ? "yes" : "no", taken ? "yes" : "no",
                    escaped == 3   ? "no"
                    : escaped == 0 ? "yes"
                                   : "unknown",
                    state == EXIT_KILL_SURVIVED ? "yes" : "no");
    printf("  INFO  %s: %s\n", name, detail);
    check(taken && escaped == 3 && state == EXIT_KILL_CALLING && WIFSIGNALED(status) &&
              WTERMSIG(status) == SIGSEGV,
          name, detail);
out:
    (void) inject_run("site-release", "kexit-kill", NULL);
    (void) inject_run("site-release", "fault-kill", NULL);
    (void) munmap(pg, __PAGESIZE);
    (void) shm_unlink(JOIN_KILL_SHM);
}
