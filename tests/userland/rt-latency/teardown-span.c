/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/* teardown-span - does a teardown phase grow with the system around it?
 *
 * The kernel times the two teardown phases that used to walk a global table
 * (the gated-channel cap revoke and the per-process interrupt release) when it
 * is built with CONFIG_INSTRUMENTATION, and reports each through
 * RTMUX_TCTL_TEARDOWN_SPAN under its own phase. This probe runs two cases.
 *
 * Gate revoke: it times one gated-channel destroy at a time, first with the
 * boot process set alive and then with the process table filled to a target
 * count by idle residents (copies of the probe parked in pause()).
 *
 * interrupt_release_scale: it times the interrupt release of an exiting thread
 * that holds one attachment, first with the boot set of interrupt attachments
 * and then with a holder process keeping IRQ_HOLD_TOTAL more live on PLIC
 * sources no QEMU virt device drives. The timed thread attaches to one more
 * unused source, so its own process holds a single entry and only a release
 * that walks the system's attachments, not its own, gets slower.
 *
 * Each fill gets a warm-up and ROUNDS rounds of samples, and the probe fails
 * when the lowest round median at the full fill exceeds the one at the empty
 * fill by more than the limit. Each sample is a non-preemptible kernel-call
 * span on one hart.
 *
 *   teardown-span [samples] [procs]   (defaults: 31 samples, 512 processes)
 *
 *   teardown-span --interrupt-release [samples]   (the second case alone)
 *
 *   teardown-span --teardown-span   (one 16-thread target for an exit probe)
 *
 * In the default mode, a kernel without the counters prints a SKIP line and exits 0, so the
 * plain rt-check sequence carries it at no cost.
 */

#include <arch/plic-vector.h>
#include <devctl.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <spawn.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/procfs.h>
#include <sys/rtmux-core.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define DEFAULT_SAMPLES 31
#define MAX_SAMPLES 255
#define DEFAULT_PROCS 512
#define MAX_RESIDENTS 1024
#define RATIO_LIMIT_X1000 1200 /* full-table median / boot-set median */
#define SAMPLE_TRIES 4         /* a sample another teardown overlapped is redone */
#define ROUNDS 5
#define WARMUP_MS 200
#define SETTLE_S 2 /* after the residents are spawned, before measuring */

/* Interrupt-release case. Raw PLIC sources from 36 up are driven by no QEMU
 * virt device (the FDT lists virtio-mmio at 1-8, the UART at 10, the RTC at 11
 * and the PCIe INTx at 32-35), and every attachment here is NO_UNMASK, so none
 * ever fires. The holder fills IRQ_SOURCES of them to the per-level limit; the
 * timed threads use the next one.
 */
#define IRQ_SOURCE_FIRST 36
#define IRQ_SOURCES 8
#define IRQ_PER_SOURCE 32 /* INTR_LEVEL_ATTACH_MAX in the kernel */
#define IRQ_TIMED_SOURCE (IRQ_SOURCE_FIRST + IRQ_SOURCES)
#define IRQ_HOLD_TOTAL (IRQ_SOURCES * IRQ_PER_SOURCE)
#define IRQ_RATIO_LIMIT_X1000 2000
#define IRQ_RECORD_NS 200000000ULL /* wait for an exited thread's sample */

static uint64_t samples[MAX_SAMPLES];
static pid_t residents[MAX_RESIDENTS];

typedef int (*sample_fn)(uint64_t *ns);

static int span_read(struct _teardown_span_stats *s,
                     unsigned phase,
                     int reset)
{
    memset(s, 0, sizeof(*s));
    s->reset = reset ? 1U : 0U;
    s->phase = phase;
    return thread_ctl(RTMUX_TCTL_TEARDOWN_SPAN, s);
}

/* One gated global channel created and destroyed; the destroy is the timed
 * revoke. A sample that another teardown overlapped (count != 1) is redone.
 */
static int gate_sample(uint64_t *ns)
{
    struct _teardown_span_stats s;

    for (int t = 0; t < SAMPLE_TRIES; t++) {
        uint64_t cap = 0;
        int chid;

        if (span_read(&s, _TEARDOWN_SPAN_GATE_REVOKE, 1) == -1)
            return -1;
        chid = channel_create_cap(0, &cap);
        if (chid == -1) {
            fprintf(stderr, "teardown-span: channel_create_cap: %s\n",
                    strerror(errno));
            return -1;
        }
        if (channel_destroy(chid) == -1) {
            fprintf(stderr, "teardown-span: channel_destroy: %s\n",
                    strerror(errno));
            return -1;
        }
        if (span_read(&s, _TEARDOWN_SPAN_GATE_REVOKE, 0) == -1)
            return -1;
        /* sum == last too: the counters are updated one by one, so a lone
         * count could still pair with another hart's sample.
         */
        if (s.count == 1 && s.last_ns != 0 && s.sum_ns == s.last_ns) {
            *ns = s.last_ns;
            return 0;
        }
    }
    fprintf(stderr, "teardown-span: every try overlapped another teardown\n");
    return -1;
}

static int cmp_u64(const void *a, const void *b)
{
    uint64_t av = *(const uint64_t *) a;
    uint64_t bv = *(const uint64_t *) b;

    return (av > bv) - (av < bv);
}

/* Take n samples with fn and print them under label (such as "procs=8");
 * *p50 gets the median.
 */
static int measure_round(sample_fn fn,
                         const char *label,
                         int round,
                         int n,
                         uint64_t *p50)
{
    for (int i = 0; i < n; i++) {
        if (fn(&samples[i]) == -1)
            return -1;
    }
    qsort(samples, (size_t) n, sizeof(samples[0]), cmp_u64);
    *p50 = samples[n / 2];
    printf("teardown-span: %s round=%d samples=%d min_ns=%llu "
           "p50_ns=%llu p99_ns=%llu max_ns=%llu\n",
           label, round, n, (unsigned long long) samples[0],
           (unsigned long long) samples[n / 2],
           (unsigned long long) samples[((n - 1) * 99) / 100],
           (unsigned long long) samples[n - 1]);
    return 0;
}

/* Busy the probe's hart with discarded samples for about WARMUP_MS first. A
 * vCPU that was idle (a sleep, a wait on the residents) runs its first
 * microseconds of kernel work up to twice as slow under QEMU, which would
 * measure the host rather than the kernel path.
 */
static int warm_up(sample_fn fn)
{
    struct timespec t0, t;
    uint64_t ns;

    if (clock_gettime(CLOCK_MONOTONIC, &t0) != 0)
        return -1;
    do {
        if (fn(&ns) == -1 || clock_gettime(CLOCK_MONOTONIC, &t) != 0)
            return -1;
        ns = (uint64_t) (t.tv_sec - t0.tv_sec) * 1000000000ULL +
             (uint64_t) t.tv_nsec - (uint64_t) t0.tv_nsec;
    } while (ns < WARMUP_MS * 1000000ULL);
    return 0;
}

/* ROUNDS back-to-back rounds of n samples after a warm-up; *best gets the
 * lowest round median, the round least disturbed by activity elsewhere in the
 * guest or on the host.
 */
static int measure(sample_fn fn, const char *label, int n, uint64_t *best)
{
    *best = UINT64_MAX;
    if (warm_up(fn) == -1)
        return -1;
    for (int r = 0; r < ROUNDS; r++) {
        uint64_t p50;

        if (measure_round(fn, label, r, n, &p50) == -1)
            return -1;
        if (p50 < *best)
            *best = p50;
    }
    return 0;
}

/* Live processes, counted from the /proc directory. */
static int count_procs(void)
{
    DIR *d = opendir("/proc");
    struct dirent *de;
    int n = 0;

    if (!d)
        return -1;
    while ((de = readdir(d)) != NULL) {
        const char *p = de->d_name;

        if (!*p)
            continue;
        while (*p >= '0' && *p <= '9')
            p++;
        if (!*p)
            n++;
    }
    (void) closedir(d);
    return n;
}

/* Spawn want idle residents: copies of this probe parked in pause() until the
 * parent kills them. Returns how many were spawned.
 */
static int spawn_residents(int want)
{
    char *argv[] = {"teardown-span", "--idle", NULL};
    char *envp[] = {NULL};
    int n;

    for (n = 0; n < want; n++) {
        int rc = posix_spawn(&residents[n], "/bin/teardown-span", NULL, NULL,
                             argv, envp);

        if (rc) {
            fprintf(stderr, "teardown-span: resident %d: %s\n", n,
                    strerror(rc));
            break;
        }
    }
    return n;
}

/* Process-exit workload for a kernel-side timing probe. The libc listener
 * accounts for one thread. The main thread and 14 workers send once each
 * and stay reply-blocked until the parent initiates teardown.
 */
#define EXIT_THREADS 16
#define EXIT_SENDERS (EXIT_THREADS - 1)

static void *exit_sender(void *arg)
{
    char byte = 1;

    (void) msg_send(*(int *) arg, &byte, sizeof byte, NULL, 0);
    _exit(1);
}

static int exit_target(int chid)
{
    pthread_t worker;
    int coid = connect_attach(0, getppid(), chid, RTMUX_SIDE_CHANNEL, 0);

    if (coid < 0)
        return 1;
    for (int i = 1; i < EXIT_SENDERS; i++)
        if (pthread_create(&worker, NULL, exit_sender, &coid) != 0)
            return 1;
    exit_sender(&coid);
    return 1;
}

static int run_exit_target(void)
{
    char chid_arg[16], path[40];
    char *args[] = {"teardown-span", "--exit-target", chid_arg, NULL};
    int status, fd, count = -1, rc = 1;
    int chid = channel_create(RTMUX_FLG_CHF_UNBLOCK);
    procfs_info info = {0};
    pid_t pid;

    if (chid < 0)
        return 1;
    snprintf(chid_arg, sizeof chid_arg, "%d", chid);
    if (posix_spawn(&pid, "/bin/teardown-span", NULL, NULL, args, NULL) != 0)
        goto done;
    /* Each sender makes just one request. Holding its reply on an UNBLOCK
     * channel keeps it queued through the first thread-destroy pass.
     */
    for (int i = 0; i < EXIT_SENDERS; i++) {
        struct _msg_info sender;
        uint64_t timeout = 5000000000ULL;
        char byte;

        if (__timer_timeout(CLOCK_MONOTONIC, RTMUX_TIMEOUT_RECEIVE, NULL,
                            &timeout, NULL) == -1 ||
            msg_receive(chid, &byte, sizeof byte, &sender) <= 0 ||
            sender.pid != pid || byte != 1)
            goto reap;
    }
    snprintf(path, sizeof path, "/proc/%d", (int) pid);
    fd = open(path, O_RDONLY);
    if (fd >= 0) {
        if (devctl(fd, DEVCTL_PROC_INFO, &info, sizeof info, NULL) == EOK)
            count = (int) info.num_threads;
        close(fd);
    }
reap:
    /* The child may already have exited on a setup failure. */
    if (kill(pid, SIGKILL) == 0 || errno == ESRCH) {
        pid_t reaped;
        do {
            reaped = waitpid(pid, &status, 0);
        } while (reaped == -1 && errno == EINTR);
        if (count == EXIT_THREADS && reaped == pid && WIFSIGNALED(status) &&
            WTERMSIG(status) == SIGKILL) {
            printf("teardown-span: exit pid=%d threads=%d reply_waiters=%d\n",
                   (int) pid, count, EXIT_SENDERS);
            rc = 0;
        }
    }
done:
    if (rc != 0)
        fprintf(stderr, "teardown-span: failed to reap a %d-thread target with %d reply waiters (observed threads=%d)\n",
                EXIT_THREADS, EXIT_SENDERS, count);
    (void) channel_destroy(chid);
    return rc;
}

/* Interrupt-release workload. The holder is a copy of the probe that attaches
 * IRQ_PER_SOURCE entries to each of IRQ_SOURCES sources, tells its parent how
 * many it got, and stays reply-blocked on that report until the parent kills
 * it. Its entries sit on its own process list, so the timed thread's process
 * stays at one entry.
 */
static int irq_holder(int chid)
{
    int coid = connect_attach(0, getppid(), chid, RTMUX_SIDE_CHANNEL, 0);
    uint32_t attached = 0;

    if (coid < 0 || thread_ctl(RTMUX_TCTL_IO, 0) == -1)
        return 1;
    for (int src = 0; src < IRQ_SOURCES; src++) {
        for (int i = 0; i < IRQ_PER_SOURCE; i++) {
            if (interrupt_attach_thread(
                    PLIC_VECTOR_BASE + IRQ_SOURCE_FIRST + src,
                    RTMUX_INTR_FLAGS_NO_UNMASK) == -1)
                goto report;
            attached++;
        }
    }
report:
    (void) msg_send(coid, &attached, sizeof attached, NULL, 0);
    return 1;
}

/* Start the holder and wait for its report; *chidp and *pidp get its channel
 * and pid whether or not it filled every source.
 */
static int start_irq_holder(int *chidp, pid_t *pidp)
{
    char chid_arg[16];
    char *args[] = {"teardown-span", "--irq-holder", chid_arg, NULL};
    struct _msg_info sender;
    uint64_t timeout = 10000000000ULL;
    uint32_t attached = 0;
    int chid = channel_create(RTMUX_FLG_CHF_UNBLOCK);

    *chidp = chid;
    *pidp = -1;
    if (chid < 0)
        return -1;
    snprintf(chid_arg, sizeof chid_arg, "%d", chid);
    if (posix_spawn(pidp, "/bin/teardown-span", NULL, NULL, args, NULL) != 0) {
        *pidp = -1;
        return -1;
    }
    if (__timer_timeout(CLOCK_MONOTONIC, RTMUX_TIMEOUT_RECEIVE, NULL, &timeout,
                        NULL) == -1 ||
        msg_receive(chid, &attached, sizeof attached, &sender) <= 0 ||
        sender.pid != *pidp) {
        fprintf(stderr, "teardown-span: the interrupt holder did not report\n");
        return -1;
    }
    if (attached != IRQ_HOLD_TOTAL) {
        fprintf(stderr, "teardown-span: the holder attached %u of %d\n",
                (unsigned) attached, IRQ_HOLD_TOTAL);
        return -1;
    }
    return 0;
}

/* A timed thread: attach to the unused source and return with the entry live,
 * so the release is that of its exit.
 */
static void *irq_worker(void *arg)
{
    int *err = arg;

    if (thread_ctl(RTMUX_TCTL_IO, 0) == -1 ||
        interrupt_attach_thread(PLIC_VECTOR_BASE + IRQ_TIMED_SOURCE,
                                RTMUX_INTR_FLAGS_NO_UNMASK) == -1)
        *err = errno ? errno : EIO;
    return NULL;
}

/* One thread attaches and exits; its release is the sample. The kernel records
 * it when the thread is torn down, which can follow the join, so the reading
 * waits for it. A sample another release overlapped (count != 1) is redone.
 */
static int irq_sample(uint64_t *ns)
{
    struct _teardown_span_stats s;

    for (int t = 0; t < SAMPLE_TRIES; t++) {
        struct timespec t0, t1;
        pthread_t th;
        int err = 0, rc;

        if (span_read(&s, _TEARDOWN_SPAN_INTR_RELEASE, 1) == -1)
            return -1;
        if ((rc = pthread_create(&th, NULL, irq_worker, &err)) != 0) {
            fprintf(stderr, "teardown-span: pthread_create: %s\n",
                    strerror(rc));
            return -1;
        }
        (void) pthread_join(th, NULL);
        if (err) {
            fprintf(stderr, "teardown-span: timed thread attach: %s\n",
                    strerror(err));
            return -1;
        }
        if (clock_gettime(CLOCK_MONOTONIC, &t0) != 0)
            return -1;
        do {
            if (span_read(&s, _TEARDOWN_SPAN_INTR_RELEASE, 0) == -1)
                return -1;
            if (s.count != 0 || clock_gettime(CLOCK_MONOTONIC, &t1) != 0)
                break;
        } while ((uint64_t) (t1.tv_sec - t0.tv_sec) * 1000000000ULL +
                     (uint64_t) t1.tv_nsec - (uint64_t) t0.tv_nsec <
                 IRQ_RECORD_NS);
        if (s.count == 1 && s.last_ns != 0 && s.sum_ns == s.last_ns) {
            *ns = s.last_ns;
            return 0;
        }
    }
    fprintf(stderr, "teardown-span: no clean interrupt release sample\n");
    return -1;
}

/* interrupt_release_scale: the release span of a thread holding one
 * attachment, with no extra attachments in the system and with
 * IRQ_HOLD_TOTAL held by another process.
 */
static int run_irq_case(int nsamples)
{
    char label[48];
    uint64_t p50_base, p50_full, ratio;
    pid_t holder = -1;
    int chid = -1, rc = 1;

    snprintf(label, sizeof label, "interrupt_release attached=%d", 0);
    if (measure(irq_sample, label, nsamples, &p50_base) == -1)
        return 1;
    if (start_irq_holder(&chid, &holder) == -1)
        goto out;
    snprintf(label, sizeof label, "interrupt_release attached=%d",
             IRQ_HOLD_TOTAL);
    if (measure(irq_sample, label, nsamples, &p50_full) == -1)
        goto out;

    ratio = p50_base ? p50_full * 1000 / p50_base : UINT64_MAX;
    printf("teardown-span: interrupt_release_scale base_attached=0 "
           "base_p50_ns=%llu full_attached=%d full_p50_ns=%llu sources=%d "
           "per_source=%d ratio_x1000=%llu limit_x1000=%d\n",
           (unsigned long long) p50_base, IRQ_HOLD_TOTAL,
           (unsigned long long) p50_full, IRQ_SOURCES, IRQ_PER_SOURCE,
           (unsigned long long) ratio, IRQ_RATIO_LIMIT_X1000);
    if (ratio <= IRQ_RATIO_LIMIT_X1000) {
        printf("teardown-span: interrupt_release_scale PASS\n");
        rc = 0;
    } else {
        printf("teardown-span: interrupt_release_scale FAIL the release "
               "grows with the attachments in the system\n");
    }

out:
    if (holder != -1) {
        int status;

        (void) kill(holder, SIGKILL);
        (void) waitpid(holder, &status, 0);
    }
    if (chid >= 0)
        (void) channel_destroy(chid);
    return rc;
}

/* Gate revoke case: the span of one gated-channel destroy with the boot process
 * set alive and with the process table filled to target.
 */
static int run_gate_case(int nsamples, int target)
{
    char label[48];
    int base, full, spawned = 0, want, rc = 1;
    uint64_t p50_base, p50_full, ratio;

    base = count_procs();
    if (base < 1) {
        fprintf(stderr, "teardown-span: cannot count /proc entries\n");
        return 1;
    }
    /* A target the boot set already meets would compare the boot set with
     * itself and pass without the full table.
     */
    if (target <= base) {
        fprintf(stderr, "teardown-span: FAIL target %d is not above the %d live processes\n",
                target, base);
        return 1;
    }
    if (target - base > MAX_RESIDENTS) {
        fprintf(stderr, "teardown-span: FAIL target %d needs more than %d residents\n", target,
                MAX_RESIDENTS);
        return 1;
    }
    snprintf(label, sizeof label, "procs=%d", base);
    if (measure(gate_sample, label, nsamples, &p50_base) == -1)
        return 1;

    want = target - base;
    spawned = spawn_residents(want);
    if (spawned != want)
        goto out;
    sleep(SETTLE_S);
    full = count_procs();
    if (full < target) {
        fprintf(stderr, "teardown-span: %d processes alive, want %d\n", full,
                target);
        goto out;
    }
    snprintf(label, sizeof label, "procs=%d", full);
    if (measure(gate_sample, label, nsamples, &p50_full) == -1)
        goto out;

    ratio = p50_base ? p50_full * 1000 / p50_base : UINT64_MAX;
    printf("teardown-span: base_procs=%d base_p50_ns=%llu full_procs=%d "
           "full_p50_ns=%llu ratio_x1000=%llu limit_x1000=%d\n",
           base, (unsigned long long) p50_base, full,
           (unsigned long long) p50_full, (unsigned long long) ratio,
           RATIO_LIMIT_X1000);
    if (ratio <= RATIO_LIMIT_X1000) {
        printf("teardown-span: PASS\n");
        rc = 0;
    } else {
        printf("teardown-span: FAIL the span grows with the process table\n");
    }

out:
    for (int i = 0; i < spawned; i++)
        (void) kill(residents[i], SIGKILL);
    for (int i = 0; i < spawned; i++) {
        int status;

        (void) waitpid(residents[i], &status, 0);
    }
    return rc;
}

int main(int argc, char **argv)
{
    struct _teardown_span_stats s;
    int nsamples = DEFAULT_SAMPLES, target = DEFAULT_PROCS;
    int irq_only = 0, rc_gate = 0, rc_irq;

    if (argc == 3 && !strcmp(argv[1], "--exit-target"))
        return exit_target(atoi(argv[2]));
    if (argc == 3 && !strcmp(argv[1], "--irq-holder"))
        return irq_holder(atoi(argv[2]));
    if (argc == 2 && !strcmp(argv[1], "--teardown-span"))
        return run_exit_target();
    if (argc == 2 && !strcmp(argv[1], "--idle")) {
        for (;;)
            (void) pause();
    }
    if (argc > 1 && !strcmp(argv[1], "--interrupt-release")) {
        irq_only = 1;
        argv++;
        argc--;
    }
    if (argc > 1)
        nsamples = atoi(argv[1]);
    if (argc > 2 && !irq_only)
        target = atoi(argv[2]);
    if (nsamples < 1 || nsamples > MAX_SAMPLES || target < 1 || argc > 3 ||
        (irq_only && argc > 2)) {
        fprintf(stderr,
                "usage: teardown-span [samples 1..%d] [procs]\n"
                "       teardown-span --interrupt-release [samples]\n",
                MAX_SAMPLES);
        return 2;
    }

    if (span_read(&s, _TEARDOWN_SPAN_GATE_REVOKE, 1) == -1) {
        if (errno == ENOTSUP) {
            printf("teardown-span: SKIP kernel built without "
                   "CONFIG_INSTRUMENTATION\n");
            return 0;
        }
        fprintf(stderr, "teardown-span: thread_ctl: %s\n", strerror(errno));
        return 1;
    }

    if (!irq_only)
        rc_gate = run_gate_case(nsamples, target);
    rc_irq = run_irq_case(nsamples);
    return rc_gate || rc_irq;
}
