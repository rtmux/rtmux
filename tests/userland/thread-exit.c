/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * Thread exit racing another thread of the same process: a second exit, or a
 * thread create that grows the thread vector. Both need a CONFIG_DEBUG_INJECT
 * kernel (mode debug-inject) to hold one side in its window.
 */

#include <errno.h>
#include <pthread.h>
#include <sched.h>
#include <semaphore.h>
#include <spawn.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/rtmux-core.h>
#include <sys/wait.h>

#include "test.h"

/* --exit-heir-window: a process timer whose thread exits passes to a thread
 * that stays, also when a second thread exits at the same time.
 *
 * The child's main thread sets a one-shot timer, so the timer targets it, and
 * exits; a second thread exits 300 ms after it sees the main thread's exit
 * begin, and a third waits on a channel for the timer's notification. A
 * CONFIG_DEBUG_INJECT kernel holds the main thread's exit once it has picked
 * the second thread to take the process over and before it hands it over
 * (STALL_EXIT_HEIR); the second thread exits inside the hold. Without the
 * hand-over serialized against the second thread's own exit, the timer was
 * passed to the second thread after that thread had looked for timers to pass
 * on, so it fired at the freed thread. With CONFIG_DEBUG_POISON_FREE the fire
 * then faults on the poisoned thread; without it, it reaches the third thread
 * or not depending on who reuses the memory. The second exit must come within
 * 1300 ms of seeing the main thread's begin, so inside the hold.
 * Return value: TC_EXIT_SKIP without three harts and fault injection, else 0.
 */
#define EXIT_HEIR_HOLD_MS "1500" /* the main thread's hold */
#define EXIT_HEIR_SECOND_MS 300  /* the second thread exits inside the hold */
#define EXIT_HEIR_FIRE_S 3       /* the timer fires after both exits */
#define EXIT_HEIR_WAIT_NS 8000000000ULL /* the third thread's wait */
#define EXIT_HEIR_CODE 9
#define EXIT_HEIR_INSIDE_MS 1300 /* the second exit, after the main's */
#define EXIT_HEIR_HELD_MASK 4U   /* the held main thread's hart */
#define EXIT_HEIR_OTHER_MASK 0xbU

static uint64_t now_ns(void)
{
    struct timespec ts;

    (void) clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t) ts.tv_sec * 1000000000ULL + (uint64_t) ts.tv_nsec;
}

/* Spin for ms milliseconds. A sleep could end late: a timer expiry may wait
 * for the hart a hold keeps busy.
 */
static void spin_ms(unsigned ms)
{
    uint64_t end = now_ns() + ms * 1000000ULL;

    while (now_ns() < end) {
    }
}

/* Wait for a child spawned by this test; its status, or -1. */
static int reap(pid_t pid)
{
    int st;

    while (waitpid(pid, &st, 0) != pid)
        if (errno != EINTR)
            return -1;
    return st;
}

/* The two threads' own stacks: a stack the kernel allocated would be freed
 * through roottask, whose unmap waits for the held hart, and the exit would not
 * reach the hand-over until the hold is over.
 */
static char exit_heir_stacks[2][64 * 1024] __attribute__((aligned(16)));
static int exit_heir_chid;
static atomic_int exit_heir_leaving;      /* the main thread is about to exit */
static int exit_heir_main;                /* its thread id */
static pthread_t exit_heir_ids[2];        /* the two threads */
static atomic_int exit_heir_started;      /* both ids are set */
static atomic_ullong exit_heir_seen_ns;   /* when its exit was seen begun */
static atomic_ullong exit_heir_second_ns; /* when the second thread exited */

static void *exit_heir_second(void)
{
    struct sched_param sp;
    uint64_t end = now_ns() + 10000000000ULL;

    if (!test_wait_flag(&exit_heir_leaving, 1, 10000))
        return NULL;
    /* The main thread's exit has begun once a lookup of it fails: it marks
     * its slot just before it picks the thread to hand the process to.
     */
    while (__sched_get(0, exit_heir_main, &sp) != -1 || errno != ESRCH)
        if (now_ns() > end)
            return NULL;
    atomic_store(&exit_heir_seen_ns, now_ns());
    spin_ms(EXIT_HEIR_SECOND_MS);
    atomic_store(&exit_heir_second_ns, now_ns());
    return NULL;
}

static void *exit_heir_last(void)
{
    struct _notification n;
    long long gap_ms;
    int rc;

    memset(&n, 0, sizeof n);
    test_receive_within(EXIT_HEIR_WAIT_NS);
    rc = msg_receive_notification(exit_heir_chid, &n, sizeof n, NULL);
    gap_ms = (long long) (atomic_load(&exit_heir_second_ns) -
                          atomic_load(&exit_heir_seen_ns)) /
             1000000LL;
    printf(
        "  INFO  exit heir window: notification rc %d errno %d code %d, "
        "second thread exited %lld ms after the main thread's exit began\n",
        rc, rc ? errno : 0, (int) n.code, gap_ms);
    /* The second exit must fall inside the main thread's hold. */
    if (!atomic_load(&exit_heir_second_ns) || gap_ms < 0 ||
        gap_ms > EXIT_HEIR_INSIDE_MS)
        _exit(4);
    _exit(rc == 0 && n.code == EXIT_HEIR_CODE ? 0 : 3);
}

/* Both threads start here. The hand-over takes the live thread in the lowest
 * slot, which need not be the one created first: the one with the lower id
 * exits, the other stays and waits for the timer.
 */
static void *exit_heir_thread(void *arg)
{
    (void) arg;
    (void) test_pin_mask(EXIT_HEIR_OTHER_MASK);
    if (!test_wait_flag(&exit_heir_started, 1, 10000))
        return NULL;
    if (pthread_self() == (exit_heir_ids[0] < exit_heir_ids[1]
                               ? exit_heir_ids[0]
                               : exit_heir_ids[1]))
        return exit_heir_second();
    return exit_heir_last();
}

/* The child: exit status 0 once the third thread got the timer's
 * notification, 3 when it did not, 4 when the second exit missed the hold, 2
 * after a setup failure.
 */
int exit_heir_child(void)
{
    struct itimerspec set = {.it_value = {.tv_sec = EXIT_HEIR_FIRE_S}};
    struct sigevent ev;
    pthread_attr_t attr[2];
    timer_t tid;
    char pidarg[16];
    const char *step;
    int coid, gone = 0;

    snprintf(pidarg, sizeof pidarg, "%d", (int) getpid());
    exit_heir_main = (int) pthread_self();
    step = "channel";
    if (!test_chan_open(0, &exit_heir_chid, &coid))
        goto fail;
    SIGEV_NOTIFICATION_INIT(&ev, coid, 10, EXIT_HEIR_CODE, NULL);
    /* libc's system thread takes the slot after the main thread, so the
     * hand-over would always go to it: take it down first (this child needs no
     * signals), and wait until its slot is free.
     */
    step = "system thread";
    for (int t = 2; t < 16 && !gone; t++) {
        struct sched_param sp;

        if (t == exit_heir_main || __sched_get(0, t, &sp) == -1)
            continue;
        if (thread_destroy_r(t, -1, NULL) != EOK)
            goto fail;
        for (int i = 0; i < 1000 && !gone; i++, sleep_ms(1))
            gone = __sched_get(0, t, &sp) == -1 && errno == ESRCH;
    }
    if (!gone)
        goto fail;
    step = "threads";
    if (test_pin_mask(EXIT_HEIR_HELD_MASK) != 0)
        goto fail;
    for (int i = 0; i < 2; i++)
        if (pthread_attr_init(&attr[i]) != 0 ||
            pthread_attr_setdetachstate(&attr[i], PTHREAD_CREATE_DETACHED) !=
                0 ||
            pthread_attr_setstack(&attr[i], exit_heir_stacks[i],
                                  sizeof exit_heir_stacks[i]) != 0 ||
            pthread_create(&exit_heir_ids[i], &attr[i], exit_heir_thread,
                           NULL) != 0)
            goto fail;
    atomic_store(&exit_heir_started, 1);
    /* Armed first, so the timer's time runs from just before the exit. */
    step = "arm";
    if (inject_run("stall-exit-heir", pidarg, EXIT_HEIR_HOLD_MS) != 0)
        goto fail;
    step = "timer";
    if (timer_create(CLOCK_MONOTONIC, &ev, &tid) != 0 ||
        timer_settime(tid, 0, &set, NULL) != 0)
        goto fail;
    atomic_store(&exit_heir_leaving, 1);
    pthread_exit(NULL);
fail:
    printf("  INFO  exit heir window: setup failed at %s: %s\n", step,
           strerror(errno));
    return 2;
}

/* Run child mode flag in a new syscall_testing and check that its holds were
 * taken: sites names the holds, disarm the inject arguments that end the arm.
 * Status 0 passes, 3 fails what, any other is a fixture failure.
 */
static void run_window(const char *flag,
                       const char *label,
                       const char *const sites[],
                       const char *const disarm[4],
                       const char *what)
{
    char *argv[] = {"syscall_testing", (char *) flag, NULL};
    char detail[96];
    pid_t pid;
    int st, taken = 1;

    if (posix_spawn(&pid, "/bin/syscall_testing", NULL, NULL, argv, NULL) !=
        0) {
        test_fail(label, "spawn failed");
        return;
    }
    st = reap(pid);
    for (int i = 0; sites[i]; i++)
        taken &= inject_run("site-status", sites[i], NULL) == 0;
    (void) inject_run4(disarm[0], disarm[1], disarm[2], disarm[3]);
    snprintf(detail, sizeof detail, "child status %#x, holds taken %d", st,
             taken);
    if (st == -1 || !WIFEXITED(st) ||
        (WEXITSTATUS(st) != 0 && WEXITSTATUS(st) != 3) || !taken) {
        test_fail(label, detail);
        return;
    }
    check(WEXITSTATUS(st) == 0, what, detail);
}

static int window_unavailable(void)
{
    return sysconf(_SC_NPROCESSORS_ONLN) < 3 ||
           inject_run("alloc-status", NULL, NULL) != 0;
}

int exit_heir_window(void)
{
    static const char *const sites[] = {"exit-heir", NULL};
    static const char *const disarm[4] = {"stall-exit-heir", "2147483647", "1",
                                          NULL};

    if (window_unavailable())
        return TC_EXIT_SKIP;
    run_window("--exit-heir-child", "exit heir window fixture", sites, disarm,
               "a process timer passes to the thread that stays when two "
               "exit");
    return 0;
}

/* --exit-flag-window: a thread that exits while another thread's create grows
 * the thread vector is no longer found by a lookup of its id.
 *
 * A CONFIG_DEBUG_INJECT kernel holds a joinable thread's exit before it marks
 * its slot (STALL_EXIT_FLAG), while this thread creates threads until one
 * grows the vector; that create is held, vec_slock taken, between its copy of
 * the slots and its switch to the copy (STALL_VECTOR_GROW), and outlasts the
 * first hold. The exit's mark marks the slot so lookups skip the thread while
 * it waits to be joined. Made without vec_slock, it went into the old array
 * and was lost, and a lookup of the exited thread still found it. The two holds
 * are checked to overlap by the times around the calls; a create preempted
 * for over a second before its copy would pass without the window: left as a
 * residual.
 * Return value: TC_EXIT_SKIP without three harts and fault injection, else 0.
 */
#define EXIT_FLAG_HOLD_MS 1500   /* the exit's hold */
#define EXIT_FLAG_GROW_MS "3000" /* the growth's: it ends after the exit's */
#define EXIT_FLAG_MARGIN_NS 200000000ULL
#define EXIT_FLAG_HELD_MIN_MS 1000
#define EXIT_FLAG_FILLERS 64
#define EXIT_FLAG_LOOKUP_TRIES 100 /* 20 ms apart */
#define EXIT_FLAG_GROWER_MASK 4U
#define EXIT_FLAG_LEAVER_MASK 2U

static sem_t exit_flag_park;

/* The leaver's own stack, for the reason exit_heir_stack has one: a stack the
 * kernel allocated would be freed through roottask first, and the hold would
 * begin later than exit_flag_left_ns says.
 */
static char exit_flag_stack[64 * 1024] __attribute__((aligned(16)));

static atomic_ullong exit_flag_left_ns; /* when the leaver began its exit */

static void *exit_flag_leaver(void *arg)
{
    (void) arg;
    (void) test_pin_mask(EXIT_FLAG_LEAVER_MASK);
    atomic_store(&exit_flag_left_ns, now_ns());
    return NULL; /* held in its exit by STALL_EXIT_FLAG */
}

static void *exit_flag_filler(void *arg)
{
    (void) arg;
    for (;;)
        (void) sem_wait(&exit_flag_park);
    return NULL;
}

/* The child: exit status 0 once the exited thread's id is not found, 3 when it
 * still is, 4 when no create was held, 2 after a setup failure.
 */
int exit_flag_child(void)
{
    struct sched_param sp;
    pthread_attr_t attr, lattr;
    pthread_t leaver, th;
    char pidarg[16];
    uint64_t held_ns = 0, grow_start = 0, hold_end;
    int rc = 0, err = 0, tries;
    char holdarg[16];

    snprintf(pidarg, sizeof pidarg, "%d", (int) getpid());
    snprintf(holdarg, sizeof holdarg, "%d", EXIT_FLAG_HOLD_MS);
    if (sem_init(&exit_flag_park, 0, 0) != 0 ||
        test_pin_mask(EXIT_FLAG_GROWER_MASK) != 0 ||
        pthread_attr_init(&attr) != 0 ||
        pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED) != 0 ||
        pthread_attr_init(&lattr) != 0 ||
        pthread_attr_setstack(&lattr, exit_flag_stack,
                              sizeof exit_flag_stack) != 0 ||
        inject_run4("stall-exit-flag", pidarg, holdarg, EXIT_FLAG_GROW_MS) !=
            0 ||
        pthread_create(&leaver, &lattr, exit_flag_leaver, NULL) != 0) {
        printf("  INFO  exit flag window: setup failed: %s\n", strerror(errno));
        return 2;
    }
    /* Give the leaver its hart and its exit, then grow the vector. */
    spin_ms(100);
    for (int i = 0; i < EXIT_FLAG_FILLERS && !held_ns; i++) {
        uint64_t t0 = now_ns(), t1;

        rc = pthread_create(&th, &attr, exit_flag_filler, NULL);
        t1 = now_ns();
        if (rc != 0) {
            printf("  INFO  exit flag window: create %d failed: %s\n", i,
                   strerror(rc));
            return 2;
        }
        if (t1 - t0 > EXIT_FLAG_HELD_MIN_MS * 1000000ULL) {
            held_ns = t1 - t0;
            grow_start = t0;
        }
    }
    /* The exit's hold must end inside the growth's, with a margin: then the
     * exit marked its slot while the copy was under way.
     */
    hold_end = atomic_load(&exit_flag_left_ns) + EXIT_FLAG_HOLD_MS * 1000000ULL;
    if (!held_ns || !atomic_load(&exit_flag_left_ns) ||
        grow_start + EXIT_FLAG_MARGIN_NS > hold_end ||
        hold_end + EXIT_FLAG_MARGIN_NS > grow_start + held_ns) {
        printf("  INFO  exit flag window: missed: create held %llu ms\n",
               (unsigned long long) (held_ns / 1000000ULL));
        return 4;
    }
    /* The exit marks the slot once it can take vec_slock: wait for that. */
    for (tries = 0; tries < EXIT_FLAG_LOOKUP_TRIES; tries++) {
        errno = 0;
        rc = __sched_get(0, (int) leaver, &sp);
        err = errno;
        if (rc == -1 && err == ESRCH)
            break;
        sleep_ms(20);
    }
    (void) pthread_join(leaver, NULL);
    printf(
        "  INFO  exit flag window: create held %llu ms, lookup of the "
        "exited thread rc %d errno %d after %d tries\n",
        (unsigned long long) (held_ns / 1000000ULL), rc, err, tries);
    return rc == -1 && err == ESRCH ? 0 : 3;
}

int exit_flag_window(void)
{
    static const char *const sites[] = {"exit-flag", "vector-grow", NULL};
    static const char *const disarm[4] = {"stall-exit-flag", "2147483647", "1",
                                          "1"};

    if (window_unavailable())
        return TC_EXIT_SKIP;
    run_window("--exit-flag-child", "exit flag window fixture", sites, disarm,
               "a thread exiting while the thread vector grows is not found");
    return 0;
}
