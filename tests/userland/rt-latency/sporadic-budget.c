/*
 * sporadic-budget - a SCHED_SPORADIC thread must drop to its low priority when
 * its execution budget is spent and recover it after the replenishment period,
 * so a middle-priority competitor on the same hart gets the CPU in between.
 *
 * The sporadic server charges elapsed runtime against the budget in
 * clock_handler; when the budget is exhausted the thread is rescheduled to
 * ss_low_priority, and a replenishment armed one period after the run makes the
 * budget (and the high priority) available again. That next replenishment feeds
 * the composite idle deadline (CLOCK_OWNER_SS), so tickless idle wakes exactly
 * when a replenishment is due rather than scanning every tick.
 *
 * Setup: a SPORADIC worker at high priority with ss_low_priority below a
 * SCHED_RR competitor, all pinned to one non-boot hart. If the budget drop
 * works, the competitor runs while the sporadic thread is at low priority and
 * both accumulate work; if the sporadic thread never dropped it would run at
 * high priority forever and the competitor would starve.
 *
 * A second phase follows. It runs sporadic threads on several harts that
 * exhaust, block and are replenished at once while their policy is changed and
 * threads of the policy come and go, and requires that none stays dropped.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <pthread.h>
#include <sched.h>
#include <semaphore.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/rtmux-core.h>

#define WORK_MS 600
#define SS_HI_PRIO 30
#define SS_LO_PRIO 10
#define COMP_PRIO 20 /* between SS low and high */
#define WORKER_CPU 1
#define BUDGET_MS 20
#define PERIOD_MS 60

static atomic_int stop_workers;
/* Start gate: workers finish policy+pin, publish their ready flag, then spin
 * until main opens the gate. Without it the competitor could bank a few ticks
 * during startup before the sporadic thread is pinned and monopolizing, so a
 * broken budget drop (sporadic never yields) could still show comp > 0 and
 * false pass. Counting only after the gate opens means comp > 0 proves the
 * competitor ran while the measurement was live, i.e. the sporadic thread
 * actually dropped.
 */
static atomic_int start_gate;
static atomic_int ss_ready;
static atomic_int comp_ready;

static void wait_for_gate(void)
{
    /* Also break on stop_workers so a failing run that never opened the gate
     * can still join these threads instead of leaving them spinning.
     */
    while (!atomic_load_explicit(&start_gate, memory_order_acquire) &&
           !atomic_load_explicit(&stop_workers, memory_order_acquire))
        ;
}

static int pin_to_cpu(unsigned cpu)
{
    unsigned size = 1U;
    size_t bytes =
        sizeof(struct _thread_runmask) + 2U * size * sizeof(unsigned);
    struct _thread_runmask *m = calloc(1U, bytes);
    unsigned *runmask;
    unsigned *inherit;
    unsigned mask = 0;
    int rc;

    if (!m)
        return -1;
    RMSK_SET(cpu, &mask);
    m->size = size;
    runmask = (unsigned *) (m + 1);
    inherit = runmask + size;
    runmask[0] = mask;
    inherit[0] = mask;
    rc = thread_ctl(RTMUX_TCTL_RUNMASK_GET_AND_SET_INHERIT, m);
    free(m);
    return rc;
}

/* Raise scheduling policy before pinning: pinning at the inherited low priority
 * onto the busy WORKER_CPU would strand the thread behind the others.
 */
static void *sporadic_worker(void *arg)
{
    volatile uint64_t *counter = arg;
    struct sched_param sp = {
        .sched_priority = SS_HI_PRIO,
        .ss_low_priority = SS_LO_PRIO,
        .ss_max_repl = 4,
        .ss_init_budget = {.tv_sec = 0, .tv_nsec = BUDGET_MS * 1000000L},
        .ss_repl_period = {.tv_sec = 0, .tv_nsec = PERIOD_MS * 1000000L},
    };

    if (__sched_set(0, 0, SCHED_SPORADIC, &sp) == -1) {
        fprintf(stderr, "sporadic-budget: SCHED_SPORADIC set: %s\n",
                strerror(errno));
        return NULL;
    }
    if (pin_to_cpu(WORKER_CPU) == -1)
        return NULL;
    atomic_store_explicit(&ss_ready, 1, memory_order_release);
    wait_for_gate();
    while (!atomic_load_explicit(&stop_workers, memory_order_acquire))
        (*counter)++;
    return NULL;
}

static void *comp_worker(void *arg)
{
    volatile uint64_t *counter = arg;
    struct sched_param sp = {.sched_priority = COMP_PRIO};

    if (__sched_set(0, 0, SCHED_RR, &sp) == -1 || pin_to_cpu(WORKER_CPU) == -1)
        return NULL;
    atomic_store_explicit(&comp_ready, 1, memory_order_release);
    wait_for_gate();
    while (!atomic_load_explicit(&stop_workers, memory_order_acquire))
        (*counter)++;
    return NULL;
}

static int sleep_ms(unsigned ms)
{
    struct timespec ts = {
        .tv_sec = ms / 1000U,
        .tv_nsec = (long) (ms % 1000U) * 1000000L,
    };

    while (nanosleep(&ts, &ts) != 0) {
        if (errno != EINTR)
            return -1;
    }
    return 0;
}

static int phase_share(void)
{
    volatile uint64_t ss = 0, comp = 0;
    pthread_t ws, wc;

    if (pin_to_cpu(0) == -1)
        fprintf(stderr, "sporadic-budget: controller pin unavailable\n");

    /* Create the competitor first so the higher-priority sporadic worker cannot
     * keep it from reaching the gate.
     */
    if (pthread_create(&wc, NULL, comp_worker, (void *) &comp) != EOK ||
        pthread_create(&ws, NULL, sporadic_worker, (void *) &ss) != EOK) {
        fprintf(stderr, "sporadic-budget: worker create failed\n");
        return EXIT_FAILURE;
    }

    printf(
        "sporadic-budget: SPORADIC(%d/%d budget=%dms period=%dms) vs "
        "RR(%d) on cpu%d for %d ms\n",
        SS_HI_PRIO, SS_LO_PRIO, BUDGET_MS, PERIOD_MS, COMP_PRIO, WORKER_CPU,
        WORK_MS);
    fflush(stdout);

    /* Wait until both workers finished setup, then open the gate so the
     * measurement window excludes startup ticks. Bound the wait: if the budget
     * drop is broken the sporadic thread monopolizes the hart and the
     * competitor never reaches the gate, so fail cleanly rather than hang.
     */
    for (int waited = 0;
         !atomic_load_explicit(&ss_ready, memory_order_acquire) ||
         !atomic_load_explicit(&comp_ready, memory_order_acquire);
         waited += 5) {
        if (waited >= 2000) {
            printf(
                "sporadic-budget: FAIL a worker never reached the gate "
                "(sporadic monopolized setup)\n");
            atomic_store_explicit(&stop_workers, 1, memory_order_release);
            (void) thread_join(ws, NULL);
            (void) thread_join(wc, NULL);
            return EXIT_FAILURE;
        }
        if (sleep_ms(5) != 0)
            return EXIT_FAILURE;
    }
    atomic_store_explicit(&start_gate, 1, memory_order_release);

    if (sleep_ms(WORK_MS) != 0)
        return EXIT_FAILURE;

    atomic_store_explicit(&stop_workers, 1, memory_order_release);
    (void) thread_join(ws, NULL);
    (void) thread_join(wc, NULL);

    printf("sporadic-budget: counts sporadic=%llu comp=%llu\n",
           (unsigned long long) ss, (unsigned long long) comp);

    if (ss == 0) {
        printf("sporadic-budget: FAIL sporadic worker got no CPU time\n");
        return EXIT_FAILURE;
    }
    if (comp == 0) {
        printf(
            "sporadic-budget: FAIL competitor starved (budget never "
            "dropped the sporadic thread)\n");
        return EXIT_FAILURE;
    }
    printf(
        "sporadic-budget: PASS budget drop and replenishment share the "
        "hart\n");
    return EXIT_SUCCESS;
}

static uint64_t now_ns(void)
{
    struct timespec t;

    (void) clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t) t.tv_sec * 1000000000ULL + (uint64_t) t.tv_nsec;
}

static void burn_ns(uint64_t ns)
{
    uint64_t end = now_ns() + ns;

    while (now_ns() < end)
        ;
}

static int self_priority(void)
{
    struct sched_param sp;

    if (__sched_get(0, 0, &sp) == -1)
        return -1;
    return sp.sched_curpriority;
}

/* Leave the policy before exiting. A sporadic thread that exits does its
 * cleanup, which waits out a grace period, inside the destroy that a joiner
 * spinning in its kernel call is waiting for; leaving it here does the same
 * wait in a call of its own.
 */
static void leave_sporadic(void)
{
    struct sched_param fifo = {.sched_priority = SS_HI_PRIO};

    (void) __sched_set(0, 0, SCHED_FIFO, &fifo);
}

static int become_sporadic(unsigned budget_ms, unsigned period_ms, unsigned cpu)
{
    struct sched_param sp = {
        .sched_priority = SS_HI_PRIO,
        .ss_low_priority = SS_LO_PRIO,
        .ss_max_repl = 64,
        .ss_init_budget = {.tv_sec = 0, .tv_nsec = budget_ms * 1000000L},
        .ss_repl_period = {.tv_sec = 0, .tv_nsec = period_ms * 1000000L},
    };

    if (__sched_set(0, 0, SCHED_SPORADIC, &sp) == -1)
        return -1;
    if (pin_to_cpu(cpu) != 0) {
        leave_sporadic();
        return -1;
    }
    return 0;
}

/* Sporadic threads on several harts whose budget is a fraction of what they
 * burn between blocks, so each one exhausts, blocks and is replenished all the
 * time, while a churn thread flips the policy of some of them and starts and
 * ends sporadic threads. A replenishment list entry lost to a race leaves a
 * thread dropped for good; a corrupted list crashes the kernel. Only threads
 * whose policy the churn leaves alone are watched for the first: setting it
 * anew would put a lost replenishment right.
 */
#define STRESS_WATCHED 6
#define STRESS_FLIPPED 2
#define STRESS_WORKERS (STRESS_WATCHED + STRESS_FLIPPED)
#define STRESS_BUDGET_MS 2
#define STRESS_PERIOD_MS 10
#define STRESS_RUN_MS 3000
#define STRESS_STUCK_NS (1000ULL * 1000000ULL)
#define STRESS_MIN_CPUS 4

static atomic_int stress_stop;
static atomic_int stress_ready;
static atomic_uint stress_stuck;
static atomic_uint stress_lows;
static atomic_uint stress_cycles;
static sem_t stress_sem[STRESS_WORKERS];
static pthread_t stress_tid[STRESS_WORKERS];

static void *stress_worker(void *arg)
{
    unsigned id = (unsigned) (uintptr_t) arg;
    uint64_t low_since = 0;

    if (become_sporadic(STRESS_BUDGET_MS, STRESS_PERIOD_MS,
                        1U + id % (STRESS_MIN_CPUS - 1U)) == -1) {
        atomic_store(&stress_stop, 1);
        return NULL;
    }
    atomic_fetch_add(&stress_ready, 1);
    while (!atomic_load(&stress_stop)) {
        while (sem_wait(&stress_sem[id]) == -1 && errno == EINTR)
            ;
        burn_ns(1000000ULL + 150000ULL * id);
        int prio = self_priority();
        uint64_t t = now_ns();
        if (prio == SS_LO_PRIO) {
            if (!low_since)
                low_since = t;
            else if (id < STRESS_WATCHED && t - low_since > STRESS_STUCK_NS) {
                atomic_fetch_add(&stress_stuck, 1U);
                low_since = t;
            }
            if (id < STRESS_WATCHED)
                atomic_fetch_add(&stress_lows, 1U);
        } else {
            low_since = 0;
        }
        atomic_fetch_add(&stress_cycles, 1U);
    }
    leave_sporadic();
    return NULL;
}

static void *stress_short(void *unused)
{
    (void) unused;
    if (become_sporadic(1, 5, 1U + (unsigned) (now_ns() & 1U)) == 0) {
        burn_ns(300000ULL);
        leave_sporadic();
    }
    return NULL;
}

static void *stress_churn(void *unused)
{
    struct sched_param fifo = {.sched_priority = SS_HI_PRIO};
    struct sched_param ss = {
        .sched_priority = SS_HI_PRIO,
        .ss_low_priority = SS_LO_PRIO,
        .ss_max_repl = 64,
        .ss_init_budget = {.tv_sec = 0, .tv_nsec = STRESS_BUDGET_MS * 1000000L},
        .ss_repl_period = {.tv_sec = 0,
                           .tv_nsec = STRESS_PERIOD_MS * 1000000L},
    };
    unsigned n = 0;

    (void) unused;
    while (!atomic_load(&stress_stop)) {
        unsigned id = STRESS_WATCHED + n++ % STRESS_FLIPPED;
        pthread_t t;

        (void) __sched_set(0, stress_tid[id], SCHED_FIFO, &fifo);
        (void) __sched_set(0, stress_tid[id], SCHED_SPORADIC, &ss);
        if (pthread_create(&t, NULL, stress_short, NULL) == EOK)
            (void) thread_join(t, NULL);
    }
    return NULL;
}

/* Stop the first n workers: release each from its wait and join it. */
static void stress_stop_workers(pthread_t *workers, unsigned n)
{
    atomic_store(&stress_stop, 1);
    for (unsigned i = 0; i < n; i++) {
        (void) sem_post(&stress_sem[i]);
        (void) thread_join(workers[i], NULL);
    }
}

static int phase_stress(void)
{
    pthread_t churn, workers[STRESS_WORKERS];
    struct timespec gap = {.tv_sec = 0, .tv_nsec = 1000000L};
    uint64_t start;

    if (sysconf(_SC_NPROCESSORS_ONLN) < STRESS_MIN_CPUS) {
        printf("sporadic-budget: stress SKIP needs %d harts\n",
               STRESS_MIN_CPUS);
        return EXIT_SUCCESS;
    }
    for (unsigned i = 0; i < STRESS_WORKERS; i++)
        if (sem_init(&stress_sem[i], 0, 0) == -1)
            return EXIT_FAILURE;
    for (unsigned i = 0; i < STRESS_WORKERS; i++) {
        if (pthread_create(&workers[i], NULL, stress_worker,
                           (void *) (uintptr_t) i) != EOK) {
            printf("sporadic-budget: FAIL stress worker create\n");
            stress_stop_workers(workers, i);
            return EXIT_FAILURE;
        }
        stress_tid[i] = workers[i];
    }
    for (int waited = 0; atomic_load(&stress_ready) < STRESS_WORKERS &&
                         !atomic_load(&stress_stop) && waited < 4000;
         waited += 5)
        (void) sleep_ms(5);
    if (atomic_load(&stress_ready) < STRESS_WORKERS) {
        printf("sporadic-budget: FAIL stress workers not ready\n");
        stress_stop_workers(workers, STRESS_WORKERS);
        return EXIT_FAILURE;
    }
    if (pthread_create(&churn, NULL, stress_churn, NULL) != EOK) {
        printf("sporadic-budget: FAIL stress churn create\n");
        stress_stop_workers(workers, STRESS_WORKERS);
        return EXIT_FAILURE;
    }
    start = now_ns();
    while (now_ns() - start < STRESS_RUN_MS * 1000000ULL) {
        for (unsigned i = 0; i < STRESS_WORKERS; i++) {
            int pending = 0;

            /* One outstanding wake per worker, so that it blocks for each. */
            if (sem_getvalue(&stress_sem[i], &pending) == 0 && pending == 0)
                (void) sem_post(&stress_sem[i]);
        }
        (void) nanosleep(&gap, NULL);
    }
    atomic_store(&stress_stop, 1);
    (void) thread_join(churn, NULL);
    stress_stop_workers(workers, STRESS_WORKERS);
    printf("sporadic-budget: stress cycles=%u lows=%u stuck=%u\n",
           atomic_load(&stress_cycles), atomic_load(&stress_lows),
           atomic_load(&stress_stuck));
    if (atomic_load(&stress_cycles) == 0 || atomic_load(&stress_lows) == 0) {
        printf("sporadic-budget: FAIL stress never exhausted a budget\n");
        return EXIT_FAILURE;
    }
    if (atomic_load(&stress_stuck)) {
        printf("sporadic-budget: FAIL a dropped thread was never replenished\n");
        return EXIT_FAILURE;
    }
    printf("sporadic-budget: stress PASS replenishments survive concurrency\n");
    return EXIT_SUCCESS;
}

int main(void)
{
    int rc = phase_share();

    if (rc == EXIT_SUCCESS)
        rc = phase_stress();
    return rc;
}
