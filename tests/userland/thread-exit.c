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
#include <fcntl.h>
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
#include <sys/procmsg.h>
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
 * 1300 ms of seeing the main thread's begin, so inside the hold, and the kernel
 * must have seen its exit call begin there, before the thread-vector lock the
 * held exit keeps (EXIT_OVERLAPS): an exit that reached the kernel only
 * after the hold would pass without the window.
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

/* Spin for ms milliseconds. A sleep could end late: a timer expiry may wait
 * for the hart a hold keeps busy.
 */
static void spin_ms(unsigned ms)
{
    uint64_t end = test_mono_ns() + ms * 1000000ULL;

    while (test_mono_ns() < end) {
    }
}

/* Wait for a child spawned by this test; its status, or -1. */
static int reap(pid_t pid)
{
    int st;

    return test_waitpid(pid, &st) == pid ? st : -1;
}

/* libc's system thread takes the slot after the main thread, so a hand-over
 * from the main thread would always go to it: take it down (these children need
 * no signals), and wait until its slot is free. Return value: nonzero once it
 * is gone.
 */
static int drop_system_thread(int self)
{
    int gone = 0;

    for (int t = 2; t < 16 && !gone; t++) {
        struct sched_param sp;

        if (t == self || __sched_get(0, t, &sp) == -1)
            continue;
        if (thread_destroy_r(t, -1, NULL) != EOK)
            return 0;
        for (int i = 0; i < 1000 && !gone; i++, sleep_ms(1))
            gone = __sched_get(0, t, &sp) == -1 && errno == ESRCH;
    }
    return gone;
}

/* Freshly spawned, only main and libc's detached system thread exist. */
int thread_exit_child(void)
{
    if (!drop_system_thread((int) pthread_self()))
        return 2;
    pthread_exit(NULL);
}

static void check_child_reap(const char *path, char **argv, int sig)
{
    const char *label =
        sig ? "SIGKILL child reaped" : "last pthread_exit child reaped";
    int status = -1;
    pid_t pid;
    int rc = posix_spawn(&pid, path, NULL, NULL, argv, NULL);

    if (rc != 0) {
        test_fail(label, strerror(rc));
        return;
    }
    if (sig && kill(pid, sig) == -1) {
        test_fail(label, strerror(errno));
    } else if (test_waitpid_ms(pid, &status, 5000)) {
        char detail[48];

        snprintf(detail, sizeof detail, "pid %d wait status %#x", (int) pid,
                 status);
        check(sig ? WIFSIGNALED(status) && WTERMSIG(status) == sig
                  : WIFEXITED(status) && WEXITSTATUS(status) == 0,
              label, detail);
        return;
    } else {
        test_fail(label, "bounded waitpid did not reap the child");
    }
    (void) test_kill_reap_ms(pid, &status, 5000);
}

void test_thread_exit(void)
{
    char *sleeper[] = {"sleep", "30", NULL};
    char *leaver[] = {"syscall_testing", "--thread-exit-child", NULL};

    check_child_reap("/bin/sleep", sleeper, SIGKILL);
    check_child_reap("/bin/syscall_testing", leaver, 0);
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
    uint64_t end = test_mono_ns() + 10000000000ULL;

    if (!test_wait_flag(&exit_heir_leaving, 1, 10000))
        return NULL;
    /* The main thread's exit has begun once a lookup of it fails: it marks
     * its slot just before it picks the thread to hand the process to.
     */
    while (__sched_get(0, exit_heir_main, &sp) != -1 || errno != ESRCH)
        if (test_mono_ns() > end)
            return NULL;
    atomic_store(&exit_heir_seen_ns, test_mono_ns());
    spin_ms(EXIT_HEIR_SECOND_MS);
    atomic_store(&exit_heir_second_ns, test_mono_ns());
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
    int coid;

    snprintf(pidarg, sizeof pidarg, "%d", (int) getpid());
    exit_heir_main = (int) pthread_self();
    step = "channel";
    if (!test_chan_open(0, &exit_heir_chid, &coid))
        goto fail;
    SIGEV_NOTIFICATION_INIT(&ev, coid, 10, EXIT_HEIR_CODE, NULL);
    step = "system thread";
    if (!drop_system_thread(exit_heir_main))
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
 * taken: sites names the holds, disarm the inject arguments that end the arm,
 * overlaps (or NULL) the least number of exit calls that must have begun
 * inside an exit-heir hold. Status 0 passes, 3 fails what, any other is a
 * fixture failure.
 */
static void run_window(const char *flag,
                       const char *label,
                       const char *const sites[],
                       const char *const disarm[4],
                       const char *overlaps,
                       const char *what)
{
    char *argv[] = {"syscall_testing", (char *) flag, NULL};
    char detail[96];
    pid_t pid;
    int st, taken = 1, overlapped;

    if (posix_spawn(&pid, "/bin/syscall_testing", NULL, NULL, argv, NULL) !=
        0) {
        test_fail(label, "spawn failed");
        return;
    }
    st = reap(pid);
    for (int i = 0; sites[i]; i++)
        taken &= inject_run("site-status", sites[i], NULL) == 0;
    /* Asked before the disarm, which re-arms and so resets what it counts. */
    overlapped = !overlaps || inject_run("exit-overlaps", overlaps, NULL) == 0;
    (void) inject_run4(disarm[0], disarm[1], disarm[2], disarm[3]);
    snprintf(detail, sizeof detail,
             "child status %#x, holds taken %d, overlapped %d", st, taken,
             overlapped);
    if (st == -1 || !WIFEXITED(st) ||
        (WEXITSTATUS(st) != 0 && WEXITSTATUS(st) != 3) || !taken) {
        test_fail(label, detail);
        return;
    }
    check(WEXITSTATUS(st) == 0 && overlapped, what, detail);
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
    /* The second exit must reach the kernel inside the hold, not only leave
     * user mode in time: one that came after the hold would pass without the
     * window.
     */
    run_window("--exit-heir-child", "exit heir window fixture", sites, disarm,
               "1",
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
    atomic_store(&exit_flag_left_ns, test_mono_ns());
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
        uint64_t t0 = test_mono_ns(), t1;

        rc = pthread_create(&th, &attr, exit_flag_filler, NULL);
        t1 = test_mono_ns();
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
               NULL, "a thread exiting while the thread vector grows is not found");
    return 0;
}

/* Create a thread in another process (the caller holds its process
 * capability), from a thread pinned to the harts in mask, so a hold there
 * leaves the others free. rc and err receive what __thread_create returned.
 */
struct remote_create {
    pid_t pid;
    void *(*func)(void *);
    unsigned mask;
    int rc, err;
};

static void *remote_create(void *arg)
{
    struct remote_create *rcp = arg;

    (void) test_pin_mask(rcp->mask);
    errno = 0;
    rcp->rc = __thread_create(rcp->pid, rcp->func, NULL, NULL);
    rcp->err = errno;
    return NULL;
}

/* The named semaphores a capped child posts ready on and waits go on. */
#define CAPPED_READY_SEM "/exit-capped-ready"
#define CAPPED_GO_SEM "/exit-capped-go"

/* Spawn this binary with child flag flag, holding its process capability, and
 * open the two named semaphores it waits on. Return value: its pid, or -1.
 */
static pid_t spawn_capped(const char *flag, sem_t **ready, sem_t **go)
{
    char *argv[] = {"syscall_testing", (char *) flag, NULL};
    int fd_map[] = {STDIN_FILENO, STDOUT_FILENO, STDERR_FILENO};
    struct inheritance inherit = {.flags = 0};
    uint64_t cap = 0;
    pid_t pid;

    (void) sem_unlink(CAPPED_READY_SEM);
    (void) sem_unlink(CAPPED_GO_SEM);
    *ready = sem_open(CAPPED_READY_SEM, O_CREAT, 0600, 0);
    *go = sem_open(CAPPED_GO_SEM, O_CREAT, 0600, 0);
    if (*ready == SEM_FAILED || *go == SEM_FAILED)
        return -1;
    /* A child without a capability is still returned, to be released and
     * reaped: its cross-process create then fails, a fixture failure.
     */
    pid = rtmux_spawn_cap("/bin/syscall_testing", 3, fd_map, &inherit, argv,
                          NULL, &cap);
    return pid > 0 ? pid : -1;
}

static void close_capped(sem_t *ready, sem_t *go)
{
    if (ready != SEM_FAILED)
        (void) sem_close(ready);
    if (go != SEM_FAILED)
        (void) sem_close(go);
    (void) sem_unlink(CAPPED_READY_SEM);
    (void) sem_unlink(CAPPED_GO_SEM);
}

/* --exit-counted-window: a process timer passes to a thread that is being
 * created and is already counted, when the threads that could take it exit
 * before that thread is readied.
 *
 * The parent holds the child's process capability and creates a thread in it;
 * a CONFIG_DEBUG_INJECT kernel holds that create once the thread is counted
 * active and before it is readied (STALL_THREAD_COUNTED). Meanwhile the child's
 * main thread exits, and its second thread arms a one-shot process timer, so
 * the timer targets it, and exits after it. The second exit found no thread to
 * pass the timer to, as the counted one had not been readied, and stopped it:
 * the new thread, once it ran, waited on the timer's channel in vain. A create
 * by the child itself could not show this: its creator is a live thread, and
 * takes the timer. The exits start 600 ms after the create, inside its hold;
 * the kernel counts the exit hand-overs that end during the hold
 * (EXIT_OVERLAPS), and a run where either missed it is a fixture failure. The
 * timer fires two seconds after its arm, well after the second exit; a second
 * thread held that long between the two would pass without the window, a
 * residual. Run EXIT_COUNTED_RUNS times.
 * Return value: TC_EXIT_SKIP without three harts and fault injection, else 0.
 */
#define EXIT_COUNTED_RUNS 20
#define EXIT_COUNTED_HOLD_MS "2000" /* the create's hold */
#define EXIT_COUNTED_DELAY_MS 600   /* the exits, after the create starts */
#define EXIT_COUNTED_FIRE_S 2 /* after the second thread arms it */
#define EXIT_COUNTED_READY_S 10 /* for the child to set up */
#define EXIT_COUNTED_WAIT_NS 8000000000ULL
#define EXIT_COUNTED_CODE 11
#define EXIT_COUNTED_HELD 4U   /* the held create's hart */
#define EXIT_COUNTED_MASK 0xbU /* the child's harts */

static char exit_counted_stack[64 * 1024] __attribute__((aligned(16)));
static int exit_counted_chid;
static int exit_counted_main;
static timer_t exit_counted_timer;

/* The child's second thread: once the main thread's exit has begun, arms the
 * timer, so the timer targets it, and exits. It ends the child with status 2,
 * a fixture failure, when either step fails.
 */
static void *exit_counted_second(void *arg)
{
    struct itimerspec set = {.it_value = {.tv_sec = EXIT_COUNTED_FIRE_S}};
    struct sched_param sp;
    uint64_t end;

    (void) test_pin_mask(EXIT_COUNTED_MASK);
    if (sem_wait(arg) != 0)
        _exit(2);
    end = test_mono_ns() + 5000000000ULL;
    while (__sched_get(0, exit_counted_main, &sp) != -1 || errno != ESRCH)
        if (test_mono_ns() > end)
            _exit(2); /* the main thread never exited: a fixture failure */
    if (timer_settime(exit_counted_timer, 0, &set, NULL) != 0)
        _exit(2);
    return NULL;
}

/* The thread the parent creates in the child: the process's exit status is
 * 0 once it gets the timer's notification, 3 when it does not.
 */
static void *exit_counted_last(void *arg)
{
    struct _notification n;
    int rc;

    (void) arg;
    memset(&n, 0, sizeof n);
    test_receive_within(EXIT_COUNTED_WAIT_NS);
    rc = msg_receive_notification(exit_counted_chid, &n, sizeof n, NULL);
    _exit(rc == 0 && n.code == EXIT_COUNTED_CODE ? 0 : 3);
}

int exit_counted_child(void)
{
    struct sigevent ev;
    pthread_attr_t attr;
    pthread_t second;
    sem_t *ready, *go;
    int coid;

    exit_counted_main = (int) pthread_self();
    ready = sem_open(CAPPED_READY_SEM, 0);
    go = sem_open(CAPPED_GO_SEM, 0);
    if (ready == SEM_FAILED || go == SEM_FAILED ||
        !test_chan_open(0, &exit_counted_chid, &coid) ||
        !drop_system_thread(exit_counted_main) ||
        test_pin_mask(EXIT_COUNTED_MASK) != 0 ||
        pthread_attr_init(&attr) != 0 ||
        pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED) != 0 ||
        pthread_attr_setstack(&attr, exit_counted_stack,
                              sizeof exit_counted_stack) != 0 ||
        pthread_create(&second, &attr, exit_counted_second, go) != 0) {
        printf("  INFO  exit counted window: setup failed: %s\n",
               strerror(errno));
        return 2;
    }
    SIGEV_NOTIFICATION_INIT(&ev, coid, 10, EXIT_COUNTED_CODE, NULL);
    if (timer_create(CLOCK_MONOTONIC, &ev, &exit_counted_timer) != 0 ||
        sem_post(ready) != 0 || sem_wait(go) != 0)
        return 2;
    /* Spun, not slept, and with no call to another process: the hold may
     * keep a hart that a sleep or such a call would wait for.
     */
    spin_ms(EXIT_COUNTED_DELAY_MS);
    pthread_exit(NULL);
}

/* One run: 0 when the counted thread got the timer, 3 when not, 2 when the
 * fixture failed; detail says what happened.
 */
static int exit_counted_run(char *detail, size_t len)
{
    struct remote_create rc = {
        .func = exit_counted_last, .mask = EXIT_COUNTED_HELD, .rc = -1};
    sem_t *ready, *go;
    pthread_t creator;
    char pidarg[16];
    int st = -1, taken = 0, started = 0, overlapped = 0;

    rc.pid = spawn_capped("--exit-counted-child", &ready, &go);
    if (rc.pid > 0) {
        snprintf(pidarg, sizeof pidarg, "%d", (int) rc.pid);
        struct timespec until;

        (void) clock_gettime(CLOCK_REALTIME, &until);
        until.tv_sec += EXIT_COUNTED_READY_S;
        started =
            sem_timedwait(ready, &until) == 0 &&
            inject_run("stall-thread-counted", pidarg, EXIT_COUNTED_HOLD_MS) ==
                0;
        /* Posted in every case, so a child left waiting can end; the create
         * starts right after, well before the child's exits. Posted before the
         * hold starts: a post during it may wait for the held hart.
         */
        (void) sem_post(go);
        (void) sem_post(go);
        started = started &&
                  pthread_create(&creator, NULL, remote_create, &rc) == 0;
        if (started)
            (void) pthread_join(creator, NULL);
        st = reap(rc.pid);
        taken = inject_run("site-status", "thread-counted", NULL) == 0;
        /* Both exits handed over inside the hold. Asked before the disarm,
         * which resets the count.
         */
        overlapped = inject_run("exit-overlaps", "2", NULL) == 0;
        (void) inject_run("stall-thread-counted", "2147483647", "1");
    }
    close_capped(ready, go);
    snprintf(detail, len,
             "child status %#x, create rc %d errno %d, held %d, overlapped %d",
             st, rc.rc, rc.rc == -1 ? rc.err : 0, taken, overlapped);
    if (!taken || !overlapped || rc.rc == -1 || st == -1 || !WIFEXITED(st) ||
        (WEXITSTATUS(st) != 0 && WEXITSTATUS(st) != 3))
        return 2;
    return WEXITSTATUS(st);
}

int exit_counted_window(void)
{
    char detail[128], what[192];
    int run, rc = 0;

    /* Off the hart the create is held on, as the polls need to run. */
    if (window_unavailable() || test_pin_mask(EXIT_COUNTED_MASK) != 0)
        return TC_EXIT_SKIP;
    for (run = 0; run < EXIT_COUNTED_RUNS && rc == 0; run++)
        rc = exit_counted_run(detail, sizeof detail);
    snprintf(what, sizeof what, "run %d of %d: %s", run, EXIT_COUNTED_RUNS,
             detail);
    if (rc != 0 && rc != 3) {
        test_fail("exit counted window fixture", what);
        return 0;
    }
    check(rc == 0,
          "a process timer passes to a counted thread still being created "
          "when the other threads exit",
          what);
    return 0;
}

/* --create-window: an exit that finds no thread to hand the process to, while
 * another process creates a thread in it, leaves the process to that thread
 * once it is readied.
 *
 * As --exit-counted-window, but the create is held once its thread is in the
 * child's thread vector and before it is counted active (STALL_THREAD_CREATE),
 * between thread_create's two vec_slock sections. Inside that hold the child's
 * second thread exits and is held before its hand-over (STALL_EXIT_FLAG), still
 * counted active, past the end of the create's hold, and then the main thread
 * exits. The main thread can hand valid_thp neither to the exiting second
 * thread nor to the held one, which could still fail to be made, and leaves it
 * NULL with the process live. The create must elect its thread once readied:
 * with valid_thp left NULL, the process would name no thread for its kill, its
 * process events and its timers' hand-over until the second thread's hand-over.
 * So the kernel notes valid_thp as the main thread's hand-over inside the
 * create's hold ends, which must be none, and as the second thread's hold ends,
 * before that hand-over. The kernel counts the hand-overs that end during the
 * create's hold (EXIT_OVERLAPS); a run where the main thread's missed it is run
 * again, and more than CREATE_WINDOW_MISSES such runs are a fixture failure.
 * Run CREATE_WINDOW_RUNS times.
 * Return value: TC_EXIT_SKIP without three harts and fault injection, else 0.
 */
#define CREATE_WINDOW_RUNS 20
#define CREATE_WINDOW_HOLD_MS "2500"
#define EXIT_FUNC_HOLD_MS "1500"
#define CREATE_WINDOW_EXIT_HOLD_MS "5000" /* the second thread's */
#define CREATE_WINDOW_SNAP_TRIES 100      /* 100 ms apart, for the note */
#define CREATE_WINDOW_MISSES 5 /* runs the main thread's exit may miss */

/* The second thread can hold its hart before the parent posts again.
 * Both the parent and the main thread must be able to run elsewhere.
 */
#define CREATE_WINDOW_EXIT_MASK 2U
#define CREATE_WINDOW_OTHER_MASK (EXIT_COUNTED_MASK & ~CREATE_WINDOW_EXIT_MASK)

static sem_t *create_window_go;

/* The child's second thread: exits at once when told, held in its exit. */
static void *create_window_second(void *arg)
{
    (void) arg;
    if (test_pin_mask(CREATE_WINDOW_EXIT_MASK) != 0 ||
        sem_wait(create_window_go) != 0)
        _exit(2);
    return NULL;
}

int create_window_child(void)
{
    pthread_attr_t attr;
    pthread_t second;
    sem_t *ready;

    exit_counted_main = (int) pthread_self();
    ready = sem_open(CAPPED_READY_SEM, 0);
    create_window_go = sem_open(CAPPED_GO_SEM, 0);
    if (ready == SEM_FAILED || create_window_go == SEM_FAILED ||
        !drop_system_thread(exit_counted_main) ||
        test_pin_mask(CREATE_WINDOW_OTHER_MASK) != 0 ||
        pthread_attr_init(&attr) != 0 ||
        pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED) != 0 ||
        pthread_attr_setstack(&attr, exit_counted_stack,
                              sizeof exit_counted_stack) != 0 ||
        pthread_create(&second, &attr, create_window_second, NULL) != 0 ||
        sem_post(ready) != 0 || sem_wait(create_window_go) != 0)
        return 2;
    spin_ms(EXIT_COUNTED_DELAY_MS); /* the second thread is held by now */
    pthread_exit(NULL);
}

/* The thread the parent creates: ends the child once told to. */
static void *create_window_last(void *arg)
{
    (void) arg;
    _exit(sem_wait(create_window_go) == 0 ? 0 : 2);
}

/* One run: 0 when the readied thread held valid_thp, 3 when not, 4 when the
 * main thread's hand-over missed the create's hold, 2 when the fixture failed
 * otherwise; detail says what happened.
 */
static int create_window_run(char *detail, size_t len)
{
    struct remote_create rc = {
        .func = create_window_last, .mask = EXIT_COUNTED_HELD, .rc = -1};
    struct inject_serve srv;
    sem_t *ready, *go;
    pthread_t creator;
    char pidarg[16], tidarg[16];
    int st = -1, taken = 0, started = 0, overlapped = 0, elected = 0,
        exit_held = 0, got = -1, overlaps = -1, left = -1;

    /* The helper that sees the create held, started now: a spawn while a hart
     * is held may wait for it. On the child's harts, not the held one.
     */
    if (inject_serve_start_on(&srv, EXIT_COUNTED_MASK) != 0) {
        snprintf(detail, len, "inject helper failed to start");
        return 2;
    }
    rc.pid = spawn_capped("--create-window-child", &ready, &go);
    if (rc.pid > 0) {
        struct timespec until;

        snprintf(pidarg, sizeof pidarg, "%d", (int) rc.pid);
        (void) clock_gettime(CLOCK_REALTIME, &until);
        until.tv_sec += EXIT_COUNTED_READY_S;
        started = sem_timedwait(ready, &until) == 0 &&
                  inject_run4("stall-exit-flag", pidarg,
                              CREATE_WINDOW_EXIT_HOLD_MS, "1") == 0 &&
                  inject_run("stall-thread-create", pidarg,
                             CREATE_WINDOW_HOLD_MS) == 0 &&
                  pthread_create(&creator, NULL, remote_create, &rc) == 0;
        /* Both exits start once the create is held (its site taken): the
         * second thread's at once, the main thread's later. Posted in every
         * case, so a child left waiting can end; a create never held fails the
         * run below.
         */
        if (started)
            (void) inject_serve_cmd(&srv, "site-wait thread-create");
        (void) sem_post(go);
        (void) sem_post(go);
        if (started)
            (void) pthread_join(creator, NULL);
        taken = inject_run("site-status", "thread-create", NULL) == 0;
        exit_held = inject_run("site-status", "exit-flag", NULL) == 0;
        overlaps = inject_run("exit-overlaps", "1", NULL); /* 3: none */
        overlapped = overlaps == 0;
        /* 3: the hand-over that ended in the hold left no thread. */
        if (overlapped)
            left = inject_run4("valid-thp", pidarg, "0", "create-held");

        /* The created thread, by the id the create returned, as the kernel
         * noted it when the second thread's hold ended; asked until it has (1:
         * not yet), before the created thread ends the child.
         */
        if (rc.rc > 0) {
            snprintf(tidarg, sizeof tidarg, "%d", rc.rc);
            got = 1;
            for (int i = 0; got == 1 && i < CREATE_WINDOW_SNAP_TRIES; i++)
                if ((got = inject_run4("valid-thp", pidarg, tidarg,
                                       "exit-held")) == 1)
                    sleep_ms(100);
            elected = got == 0;
        }
        (void) sem_post(go); /* the created thread ends the child */
        if (rc.rc < 0)
            (void) kill(rc.pid, SIGKILL);
        st = reap(rc.pid);
        (void) inject_run("stall-thread-create", "2147483647", "1");
        (void) inject_run4("stall-exit-flag", "2147483647", "1", "1");
    }
    close_capped(ready, go);
    inject_serve_stop(&srv);
    snprintf(detail, len,
             "child status %#x, create rc %d errno %d, held %d/%d, "
             "overlapped %d, left in the hold %d, noted %d",
             st, rc.rc, rc.rc == -1 ? rc.err : 0, taken, exit_held, overlapped,
             left, got);
    if (!started || !taken || !exit_held || rc.rc <= 0 || st == -1 ||
        !WIFEXITED(st) || WEXITSTATUS(st) != 0 || (got != 0 && got != 3) ||
        (!overlapped && overlaps != 3))
        return 2;
    /* 1: only the second thread's hand-over ended in the hold. */
    if (!overlapped || left == 1)
        return 4;
    if (left != 3)
        return 5;
    return elected ? 0 : 3;
}

int create_window(void)
{
    char detail[160], what[224];
    int run, rc = 0, missed = 0;

    if (window_unavailable() || test_pin_mask(CREATE_WINDOW_OTHER_MASK) != 0)
        return TC_EXIT_SKIP;
    /* A run whose window the main thread's exit missed tests nothing and is
     * run again, up to CREATE_WINDOW_MISSES times in all.
     */
    for (run = 0; run < CREATE_WINDOW_RUNS && rc == 0; run++)
        while ((rc = create_window_run(detail, sizeof detail)) == 4 &&
               ++missed <= CREATE_WINDOW_MISSES) {
        }
    snprintf(what, sizeof what, "run %d of %d (%d missed): %s", run,
             CREATE_WINDOW_RUNS, missed, detail);
    if (rc == 5) {
        test_fail("an exit that finds no thread leaves the process to none",
                  what);
        return 0;
    }
    if (rc != 0 && rc != 3) {
        test_fail("create window fixture", what);
        return 0;
    }
    check(rc == 0,
          "a thread created while the others exit takes the process over once "
          "readied",
          what);
    return 0;
}

/* --exit-func-window: a thread made with no exit function returns through
 * pthread_exit, also while the thread the process is handed to exits.
 *
 * The child ends libc's system thread, whose create named the image's exit
 * function, and its maker thread, itself made with no attributes, creates with
 * no attributes a thread that returns a value, and joins it; a
 * CONFIG_DEBUG_INJECT kernel holds that create once the thread is published
 * (STALL_THREAD_CREATE), and the child's main thread, valid_thp, exits inside
 * the hold, handing the process to the maker. A thread with no exit function
 * used to take valid_thp's from its TLS: a sibling's TLS may be half set up or
 * being unmapped, and the main thread's and so the maker's name none, so the
 * thread returned to address 0 and faulted, and the process died. It now
 * returns to the image's own exit function (libc's pthread exit trampoline),
 * so the join gets the value while the maker stays alive. The kernel counts the main thread's hand-over ending during the
 * hold (EXIT_OVERLAPS).
 * Return value: TC_EXIT_SKIP without three harts and fault injection, else 0.
 */
#define EXIT_FUNC_VALUE ((void *) 0x5a)

static void *exit_func_returner(void *arg)
{
    return arg;
}

/* The child's maker thread: makes the returning thread once told, joins it,
 * and ends the child with 0 for the value, 3 for another, 2 for a fixture
 * failure.
 */
static void *exit_func_maker(void *arg)
{
    void *value = NULL;
    int tid;

    if (test_pin_mask(EXIT_COUNTED_HELD) != 0 || sem_wait(arg) != 0)
        _exit(2);
    tid = __thread_create(0, exit_func_returner, EXIT_FUNC_VALUE, NULL);
    if (tid <= 0 || pthread_join((pthread_t) tid, &value) != 0)
        _exit(2);
    _exit(value == EXIT_FUNC_VALUE ? 0 : 3);
}

int exit_func_child(void)
{
    sem_t *ready, *go;

    ready = sem_open(CAPPED_READY_SEM, 0);
    go = sem_open(CAPPED_GO_SEM, 0);
    if (ready == SEM_FAILED || go == SEM_FAILED ||
        !drop_system_thread((int) pthread_self()) ||
        test_pin_mask(EXIT_COUNTED_MASK) != 0 ||
        __thread_create(0, exit_func_maker, go, NULL) <= 0 ||
        sem_post(ready) != 0 || sem_wait(go) != 0)
        return 2;
    spin_ms(EXIT_COUNTED_DELAY_MS);
    pthread_exit(NULL);
}

int exit_func_window(void)
{
    sem_t *ready, *go;
    char pidarg[16], detail[96];
    int st = -1, started = 0, taken, overlapped;
    pid_t pid;

    if (window_unavailable())
        return TC_EXIT_SKIP;
    pid = spawn_capped("--exit-func-child", &ready, &go);
    if (pid > 0) {
        struct timespec until;

        snprintf(pidarg, sizeof pidarg, "%d", (int) pid);
        (void) clock_gettime(CLOCK_REALTIME, &until);
        until.tv_sec += EXIT_COUNTED_READY_S;
        started = sem_timedwait(ready, &until) == 0 &&
                  inject_run("stall-thread-create", pidarg,
                             EXIT_FUNC_HOLD_MS) == 0;
        (void) sem_post(go);
        (void) sem_post(go);
        st = reap(pid);
    }
    taken = inject_run("site-status", "thread-create", NULL) == 0;
    overlapped = inject_run("exit-overlaps", "1", NULL) == 0;
    (void) inject_run("stall-thread-create", "2147483647", "1");
    close_capped(ready, go);
    snprintf(detail, sizeof detail,
             "child status %#x, held %d, overlapped %d", st, taken,
             overlapped);
    if (!started || !taken || !overlapped || st == -1 ||
        (WIFEXITED(st) && WEXITSTATUS(st) != 0 && WEXITSTATUS(st) != 3)) {
        test_fail("exit func window fixture", detail);
        return 0;
    }
    check(WIFEXITED(st) && WEXITSTATUS(st) == 0,
          "a thread made with no exit function returns its value through "
          "pthread_exit while valid_thp exits",
          detail);
    return 0;
}

/* Keep the first of every four timers. The vector retains its high-water
 * extent, giving the zero- and one-target rows the same holes and live set.
 * Each exit in the one-target row follows a fresh cross-thread arm.
 */
#define EXIT_SCAN_TIMERS 48
#define EXIT_SCAN_SAMPLES 100

static const struct itimerspec exit_scan_arm = {.it_value = {.tv_sec = 3600}};

static void *exit_scan_worker(void *arg)
{
    if (arg && timer_settime(*(timer_t *) arg, 0, &exit_scan_arm, NULL) == -1)
        return arg;
    return NULL;
}

void timer_exit_scan(void)
{
    struct sigevent ev = {.sigev_notify = SIGEV_NONE};
    const char *rows[] = {"empty", "sibling", "one"};
    timer_t timers[EXIT_SCAN_TIMERS];
    int created = 0;
    int row;

    for (row = 0; row < 3; row++) {
        if (row == 1) {
            for (; created < EXIT_SCAN_TIMERS; created++) {
                if (timer_create(CLOCK_MONOTONIC, &ev, &timers[created]) != 0)
                    goto done;
            }
            for (int i = 0; i < created; i++) {
                if (i % 4) {
                    if (timer_delete(timers[i]) != 0)
                        goto done;
                    timers[i] = (timer_t) -1;
                } else if (timer_settime(timers[i], 0, &exit_scan_arm, NULL) !=
                           0)
                    goto done;
            }
        }
        printf("timer-exit-scan pid=%d row=%s\n", (int) getpid(), rows[row]);
        for (int i = 0; i < EXIT_SCAN_SAMPLES; i++) {
            pthread_t th;
            void *result;
            if (pthread_create(&th, NULL, exit_scan_worker,
                               row == 2 ? &timers[0] : NULL) != 0 ||
                pthread_join(th, &result) != 0 || result != NULL)
                goto done;
        }
        for (int i = 0; i < created; i += 4) {
            struct itimerspec left;
            if (timer_gettime(timers[i], &left) != 0 ||
                left.it_value.tv_sec == 0)
                goto done;
        }
    }
done:
    for (int i = 0; i < created; i++) {
        if (timers[i] != (timer_t) -1)
            timer_delete(timers[i]);
    }
    check(row == 3, "workers exit with zero or one active timer target",
          row < 3 ? rows[row] : "100 exits per row");
}

/* --thread-create-alloc-failure: a thread's create allocates the thread, its
 * timeout timer and its FP save area, so that neither its first timed wait nor
 * its first FP instruction grows a pool on a realtime path. With any one of the
 * three failed (fail-alloc, armed for this process), the create fails EAGAIN
 * and gives back what it had taken: the souls no live thread owns stay where
 * they were. The /bin/inject runs around the create make and reap threads of
 * their own, and a server pool may add a thread meanwhile, so the raw used
 * counts move without a leak: compare each pool less what live threads hold
 * (thread.live for threads and FP save areas, timeout.live for timers), and
 * give a reap still in flight time to settle.
 * Return value: TC_EXIT_SKIP without fault injection, else 0.
 */
static void *create_alloc_noop(void *arg)
{
    return arg;
}

enum { CREATE_POOLS = 3, CREATE_KEYS = 5 };

/* The unowned soul counts of the three pools into out: 0, or -1 when
 * /sys/kstats is unreadable.
 */
static int create_alloc_unowned(long out[CREATE_POOLS])
{
    static const char *const keys[CREATE_KEYS] = {
        "soul.thread.used", "thread.live", "soul.timer.used", "timeout.live",
        "soul.fpu.used"};
    long v[CREATE_KEYS];

    if (kstats_quiet(-1, keys, v, CREATE_KEYS) != 0)
        return -1;
    out[0] = v[0] - v[1];
    out[1] = v[2] - v[3];
    out[2] = v[4] - v[1];
    return 0;
}

int thread_create_alloc_failure(void)
{
    static const char *const pools[CREATE_POOLS] = {"thread", "timer", "fpu"};
    char pidarg[16], name[96], detail[160];
    long base[CREATE_POOLS], after[CREATE_POOLS];

    if (inject_run("alloc-status", NULL, NULL) != 0)
        return TC_EXIT_SKIP;
    snprintf(pidarg, sizeof pidarg, "%d", (int) getpid());
    for (int i = 0; i < CREATE_POOLS; i++) {
        pthread_t t;
        int rc, consumed, readable = 1;

        snprintf(name, sizeof name,
                 "a create whose %s allocation fails is refused and leaks nothing",
                 pools[i]);
        if (create_alloc_unowned(base) != 0 ||
            inject_run("fail-alloc", pools[i], pidarg) != 0) {
            test_fail(name, "baseline unreadable, or inject refused to arm");
            break;
        }
        rc = pthread_create(&t, NULL, create_alloc_noop, NULL);
        consumed = inject_run("alloc-status", "consumed", NULL) == 0;
        (void) inject_run("fail-alloc", pools[i], "2147483647"); /* disarm */
        if (rc == 0)
            (void) pthread_join(t, NULL);
        /* A reap in flight settles within a second. */
        for (int tries = 0; tries < 100; tries++) {
            if (create_alloc_unowned(after) != 0) {
                readable = 0;
                break;
            }
            if (!memcmp(after, base, sizeof base))
                break;
            sleep_ms(10);
        }
        if (!readable) {
            test_fail(name, "/sys/kstats unreadable");
            break;
        }
        snprintf(detail, sizeof detail,
                 "create rc %d (want EAGAIN %d), failure delivered %d; "
                 "unowned thread %+ld timer %+ld fpu %+ld",
                 rc, EAGAIN, consumed, after[0] - base[0], after[1] - base[1],
                 after[2] - base[2]);
        check(rc == EAGAIN && consumed && !memcmp(after, base, sizeof base),
              name, detail);
    }
    return 0;
}
