/*
 * irq-notify - section 15 unified-wait fixture: drive a real hardware IRQ two
 * ways and compare.
 *
 * A single MsgReceive-style loop can service messages, pulses, timers, and a
 * channel-routed IRQ together: interrupt_attach_event registers an IRQ as a
 * SIGEV_NOTIFICATION sigevent, and on fire the kernel delivers a notification
 * onto the target channel send_queue exactly like a pulse. This probe proves
 * that path works with a genuine hardware interrupt (not a synthetic call) and
 * measures its wake latency against the dedicated interrupt_wait/STATE_INTR
 * path, so the ergonomic cost of the unified wait is measured, not assumed.
 *
 * The IRQ source is the QEMU virt goldfish-rtc alarm (delegated by the
 * virtio-mmio server as RTMUX_DEVICE_GOLDFISH_RTC). It is isolated from the
 * OpenSBI firmware console, and the kernel reads it only once at boot for
 * wall-clock time, so a userland owner of its alarm IRQ does not collide with
 * anything. The alarm is a deterministic self-trigger: arm it a fixed delta in
 * the future and it raises IRQ 11 at that RTC time.
 *
 * Pass criteria:
 *   - channel path: the IRQ arrives as a notification with the exact code/value
 *     it was attached with, and a higher-priority IRQ notification is dequeued
 *     ahead of a lower-priority pulse already queued on the same channel
 *     (priority order honored);
 *   - dedicated path: interrupt_wait wakes on the same IRQ;
 *   - every wake finds the level masked: the dispatch masks it before it
 *     delivers, so a receiver woken on another hart cannot unmask ahead of
 *     that mask and leave the next attempt's IRQ masked (--hold-dispatch holds
 *     the dispatch open after delivery to force that interleaving);
 *   - both wake latencies are reported. Absolute latency under QEMU/TCG is
 *     inflated by host descheduling, so it is reported, not gated; the durable
 *     signal is that the channel path carries an extra receive-loop hop over the
 *     direct IST wake.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <devctl.h>
#include <devctl/proc.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <stdlib.h>
#include <stdint.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <signal.h>
#include <spawn.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <sys/rtmux-core.h>
#include <sys/siginfo.h>
#include <sys/iomsg.h>
#include <sys/procfs.h>
#include <sys/states.h>
#include <sys/virtio-mmio-msg.h>

#include <arch/plic-vector.h>

#include "../inject-reap.h"
#include "rtc-probe.h"

#define IRQ_CODE 42        /* user notification code for the RTC IRQ */
#define IRQ_VALUE 0x1234   /* user notification value */
#define IRQ_PRIORITY 60    /* high: the IRQ jumps ahead of the low pulse */
#define LOW_CODE 7         /* a lower-priority pulse queued on the channel */
#define LOW_VALUE 0x5678
#define LOW_PRIORITY 5
#define ALARM_DELTA_NS 1000000ULL /* 1 ms into the future */
#define LAT_ITERS 50
#define EXIT_ROUNDS 100
#define EXIT_GUARD_NS 500000000ULL /* a lost alarm fails the round, not hangs */
#define EXIT_WAIT_NS 20000000ULL /* bounded "no second wake" wait: 20 ms */

static struct rtc_probe probe; /* shared RTC state (rtc-probe.h) */

/* Delegate the goldfish-rtc MMIO + IRQ from the virtio-mmio resource server,
 * the same delegated-capability path dev-serial-8250 uses for the UART.
 *
 * Returns the physical base in *phys and the raw PLIC IRQ number in *irq.
 */
static int rtc_delegate(unsigned long *phys, int *irq)
{
    struct rtmux_resource_handle h;
    int rc = rtmux_delegate_device(RTMUX_DEVICE_GOLDFISH_RTC, 0x1000,
                                   RTMUX_DELEGATE_ANY_BASE, &h);

    if (rc != EOK)
        return rc;
    *phys = (unsigned long) h.base;
    *irq = h.irq_vector;
    return EOK;
}

/* Per-path result of the attempt loop. */
struct path_result {
    uint64_t lat[LAT_ITERS]; /* wake - alarm of every `ok` attempt */
    unsigned nok;
    unsigned counts[3];       /* ok / early / timeout, this path only */
    unsigned unmasked_wakes;  /* wakes that did not find the level masked */
};

/* --hold-dispatch: every HOLD_EVERY-th channel attempt has the dispatch of its
 * IRQ held on the hart that took it, after the delivery, while the woken
 * receiver runs on another hart. The receiver's settle probe masks the level,
 * and that mask kcall releases the hold once it has read the count (HOLD_MS
 * bounds the hold), so a hold that ended on the release proves the read ran
 * before the dispatch was done. The receiver must find the level masked and
 * the next attempt must get its own IRQ.
 */
#define HOLD_EVERY 10
#define HOLD_MS "5000"
static int hold_dispatch;
static unsigned holds, holds_released;

/* Run /bin/inject with up to three arguments, its teardown included; its exit
 * status, or -1.
 */
static int inject_run(char *a1, char *a2, char *a3)
{
    char *argv[] = {"inject", a1, a2, a3, NULL};
    pid_t pid;
    int st;

    if (posix_spawn(&pid, "/bin/inject", NULL, NULL, argv, NULL) != 0)
        return -1;
    while (waitpid(pid, &st, 0) == -1)
        if (errno != EINTR)
            return -1;
    if (!inject_wait_reaped(pid))
        return -1;
    return WIFEXITED(st) ? WEXITSTATUS(st) : -1;
}

/* Pin the calling thread to the harts in mask; 0, or -1 after reporting. */
static int pin(unsigned mask)
{
    if (thread_ctl(RTMUX_TCTL_RUNMASK_GET_AND_SET, &mask) == -1) {
        fprintf(stderr, "irq-notify: FAIL hold-dispatch: pin: %s\n",
                strerror(errno));
        return -1;
    }
    return 0;
}

static int suppress_one;           /* --suppress-one */
static int suppress_at = -1;       /* global attempt index to suppress */
static unsigned suppress_timeouts; /* timeouts seen on the suppressed attempt */
static unsigned suppress_window_ok;
static uint64_t suppress_elapsed_ns;

struct chan_ctx {
    struct rtc_irq_ctx irq; /* first: rtc_irq_prepare takes the ctx as-is */
    int chid;
};

static int chan_wait(void *ctx)
{
    struct chan_ctx *c = ctx;
    struct _notification n;

    if (rtc_probe_deadline(RTMUX_TIMEOUT_RECEIVE) == -1)
        return errno;
    memset(&n, 0, sizeof n);
    if (msg_receive_notification(c->chid, &n, sizeof n, NULL) != 0)
        return errno ? errno : EIO;
    if (n.code != IRQ_CODE || n.value.sival_int != IRQ_VALUE) {
        fprintf(stderr, "irq-notify: chan: unexpected notification code=%d\n",
                n.code);
        return EPROTO;
    }
    return 0;
}

static const struct rtc_probe_ops chan_ops = {rtc_irq_prepare, chan_wait,
                                             rtc_irq_settle};
static const struct rtc_probe_ops ist_ops = {rtc_irq_prepare, rtc_ist_wait,
                                            rtc_irq_settle};

/* LAT_ITERS attempts on one wait path.  None is retaken; a bad one is counted
 * and the run is judged on the totals in main().  suppress_at names the one
 * global attempt (across both paths) whose IRQ is gated off.
 */
static int run_attempts(const struct rtc_probe_ops *ops,
                        void *ctx,
                        const char *path,
                        int hold,
                        struct path_result *res)
{
    char pid[16];

    snprintf(pid, sizeof pid, "%d", (int) getpid());
    for (int i = 0; i < LAT_ITERS; i++) {
        struct rtc_attempt a;
        int sup = suppress_one && (int) probe.attempts == suppress_at;
        int held = hold && i % HOLD_EVERY == HOLD_EVERY / 2;

        if (held && inject_run("stall-irq-dispatch", pid, HOLD_MS) != 0) {
            fprintf(stderr, "irq-notify: FAIL hold-dispatch: arm refused\n");
            return -1;
        }
        if (rtc_probe_attempt(&probe, ops, ctx, sup, "irq-notify", path, &a) !=
            0)
            return -1;
        /* The hold is over by now; site-wait outlasts HOLD_MS. */
        if (held) {
            holds++;
            if (inject_run("site-wait", "irq-dispatch-released", NULL) == 0)
                holds_released++;
        }
        res->counts[a.outcome]++;
        if (a.outcome == RTC_OUTCOME_OK)
            res->lat[res->nok++] = a.wake_ns - a.alarm_ns;
        /* -1: the probe failed, which is not a pass either. */
        if (a.outcome != RTC_OUTCOME_TIMEOUT && a.level_mask <= 0)
            res->unmasked_wakes++;
        if (sup && a.outcome == RTC_OUTCOME_TIMEOUT) {
            uint64_t el = a.wake_ns - a.post_arm_ns;

            suppress_timeouts++;
            suppress_elapsed_ns = el;
            if (el >= RTC_PROBE_SUPPRESS_MIN_NS &&
                el <= RTC_PROBE_SUPPRESS_MAX_NS)
                suppress_window_ok++;
        }
    }
    return 0;
}

/* The procfs IRQ listing of this process must show the live event attachment
 * on vector with the sigevent it registered.
 */
static int check_proc_irqs(int vector, const struct sigevent *ev)
{
    procfs_irq irqs[8];
    char path[32];
    int fd, n = 0, rc;

    snprintf(path, sizeof path, "/proc/%d/as", (int) getpid());
    fd = open(path, O_RDONLY);
    if (fd == -1) {
        fprintf(stderr, "irq-notify: FAIL proc irqs: open %s: %s\n", path,
                strerror(errno));
        return -1;
    }
    memset(irqs, 0, sizeof irqs);
    rc = devctl(fd, DEVCTL_PROC_IRQS, irqs, sizeof irqs, &n);
    (void) close(fd);
    if (rc != EOK) {
        fprintf(stderr, "irq-notify: FAIL proc irqs: devctl: %s\n",
                strerror(rc));
        return -1;
    }
    for (int i = 0; i < n && i < (int) (sizeof irqs / sizeof irqs[0]); i++) {
        const procfs_irq *p = &irqs[i];

        if (p->pid == getpid() && p->vector == (unsigned) vector &&
            p->event.sigev_notify == ev->sigev_notify &&
            p->event.sigev_coid == ev->sigev_coid &&
            p->event.sigev_priority == ev->sigev_priority &&
            p->event.sigev_code == ev->sigev_code &&
            p->event.sigev_value.sival_ptr == ev->sigev_value.sival_ptr) {
            printf("irq-notify: PASS proc irqs list the event attachment\n");
            return 0;
        }
    }
    fprintf(stderr,
            "irq-notify: FAIL proc irqs: %d entries, none for vector %d with "
            "its event\n",
            n, vector);
    return -1;
}

/* Channel path: attach the IRQ as a SIGEV_NOTIFICATION on a channel, prove the
 * unified receive works and that a higher-priority IRQ notification is dequeued
 * ahead of a lower-priority pulse already sitting on the same channel.
 */
static int test_channel_priority(int vector, struct path_result *res)
{
    struct sigevent ev;
    struct _notification n;
    struct chan_ctx cc;
    uint64_t when, recv_ns;
    uint32_t armed;
    int chid, coid, id;

    chid = channel_create(0);
    if (chid == -1) {
        fprintf(stderr, "irq-notify: channel_create: %s\n", strerror(errno));
        return -1;
    }
    coid = connect_attach(0, getpid(), chid, RTMUX_SIDE_CHANNEL, 0);
    if (coid == -1) {
        fprintf(stderr, "irq-notify: connect_attach: %s\n", strerror(errno));
        return -1;
    }

    /* The attach makes the calling hart the one that takes the IRQ. */
    if (hold_dispatch && pin(1U << 0) != 0)
        return -1;
    SIGEV_NOTIFICATION_INIT(&ev, coid, IRQ_PRIORITY, IRQ_CODE, IRQ_VALUE);
    id = __interrupt_attach_event(vector, &ev, 0);
    if (id == -1) {
        fprintf(stderr, "irq-notify: attach_event: %s\n", strerror(errno));
        return -1;
    }
    if (check_proc_irqs(vector, &ev) != 0)
        return -1;

    /* Priority order: queue a low-priority pulse, then let the higher-priority
     * IRQ fire while nothing is receiving, so both sit on send_queue. The IRQ
     * notification must come out first.
     */
    if (msg_send_notification(coid, LOW_PRIORITY, LOW_CODE, LOW_VALUE) != EOK) {
        fprintf(stderr, "irq-notify: msg_send_notification: %s\n",
                strerror(errno));
        return -1;
    }
    {
        /* Wait until the RTC has actually passed the alarm deadline (so the
         * hardware IRQ has fired), using bounded short blocking sleeps rather
         * than one fixed guess: a fixed sleep could return before delivery and
         * spuriously receive the low pulse first, and a busy-spin could be
         * starved. Anchoring on the RTC advancing makes ordering deterministic;
         * the bound stops a misbehaving RTC from hanging the probe.
         */
        when = rtc_now(&probe) + ALARM_DELTA_NS;
        struct timespec nap = {.tv_sec = 0, .tv_nsec = ALARM_DELTA_NS};
        int spins = 0;

        rtc_arm(&probe, when, 1);
        while (rtc_now(&probe) <= when && spins++ < 1000)
            (void) nanosleep(&nap, NULL);
        /* One more short sleep so the delivered notification has settled onto
         * send_queue before the ordered receive below.
         */
        (void) nanosleep(&nap, NULL);
    }

    recv_ns = rtc_now(&probe);
    armed = rtc_rd(&probe, RTC_ALARM_STATUS);
    memset(&n, 0, sizeof n);
    if (rtc_probe_deadline(RTMUX_TIMEOUT_RECEIVE) == -1 ||
        msg_receive_notification(chid, &n, sizeof n, NULL) != 0) {
        fprintf(stderr, "irq-notify: receive #1: %s\n", strerror(errno));
        return -1;
    }
    if (n.type != _NOTIFICATION_TYPE || n.subtype != _NOTIFICATION_SUBTYPE ||
        n.code != IRQ_CODE || n.value.sival_int != IRQ_VALUE || n.scoid == 0) {
        fprintf(stderr,
                "irq-notify: FAIL priority order: first out was type=%d code=%d "
                "val=%d scoid=%d (expected well-formed IRQ code=%d val=%d ahead "
                "of the low pulse)\n",
                n.type, n.code, n.value.sival_int, n.scoid, IRQ_CODE, IRQ_VALUE);
        /* Say whether the IRQ was late or lost: when it fired at the RTC, and
         * when, if ever, its notification arrived.
         */
        memset(&n, 0, sizeof n);
        if (rtc_probe_deadline(RTMUX_TIMEOUT_RECEIVE) == -1 ||
            msg_receive_notification(chid, &n, sizeof n, NULL) != 0)
            n.code = -1;
        fprintf(stderr,
                "irq-notify: priority order: receive %lld ns after the alarm "
                "(armed=%u); next out code=%d %lld ns after the alarm\n",
                (long long) (recv_ns - when), armed, n.code,
                (long long) (rtc_now(&probe) - when));
        return -1;
    }
    rtc_clear(&probe);
    (void) __interrupt_unmask(vector, id);

    memset(&n, 0, sizeof n);
    if (rtc_probe_deadline(RTMUX_TIMEOUT_RECEIVE) == -1 ||
        msg_receive_notification(chid, &n, sizeof n, NULL) != 0 ||
        n.code != LOW_CODE) {
        fprintf(stderr, "irq-notify: FAIL low pulse not second (code=%d)\n",
                n.code);
        return -1;
    }

    /* Latency loop: every attempt is one seeded alarm, one bounded receive and
     * exactly one outcome (rtc-probe.h).
     */
    cc.chid = chid;
    cc.irq.vector = vector;
    cc.irq.id = id;
    /* Receive away from the hart that takes the IRQ. */
    if (hold_dispatch && pin(1U << 1) != 0)
        return -1;
    if (run_attempts(&chan_ops, &cc, "chan", hold_dispatch, res) != 0)
        return -1;

    (void) interrupt_detach(id);
    (void) __connect_detach((uint64_t) coid);
    (void) channel_destroy(chid);
    return 0;
}

/* Dedicated path: the classic IST model, interrupt_attach_thread then block in
 * interrupt_wait. Same alarm, same latency metric, for comparison.
 */
static int test_dedicated(int vector, struct path_result *res)
{
    struct rtc_irq_ctx ic;
    int iid;

    iid = interrupt_attach_thread(vector, 0);
    if (iid == -1) {
        fprintf(stderr, "irq-notify: attach_thread: %s\n", strerror(errno));
        return -1;
    }
    ic.vector = vector;
    ic.id = iid;
    if (run_attempts(&ist_ops, &ic, "ist", 0, res) != 0) {
        (void) interrupt_detach(iid);
        return -1;
    }

    (void) interrupt_detach(iid);
    return 0;
}

/* Read one "key=value" gauge from /sys/kstats (Q02). Returns -1 if absent. */
static long kstat_get(const char *key)
{
    char buf[8192];
    char *p;
    ssize_t n;
    size_t klen = strlen(key);
    int fd = open("/sys/kstats", O_RDONLY);

    if (fd == -1)
        return -1;
    n = read(fd, buf, sizeof buf - 1);
    (void) close(fd);
    if (n <= 0)
        return -1;
    buf[n] = '\0';
    for (p = buf; p; p = strchr(p, '\n') ? strchr(p, '\n') + 1 : NULL)
        if (!strncmp(p, key, klen) && p[klen] == '=')
            return strtol(p + klen + 1, NULL, 10);
    return -1;
}

static int test_attach_unknown_flags(int vector)
{
    struct sigevent ev = {0};
    int id;

    _Static_assert(RTMUX_INTR_FLAGS_ALL == 0x1f,
                   "update the interrupt attach flag test when adding flags");
    SIGEV_NONE_INIT(&ev);
    id = interrupt_attach_thread(vector, RTMUX_INTR_FLAGS_NO_UNMASK);
    if (id == -1 || interrupt_detach(id) == -1) {
        fprintf(stderr, "irq-notify: attach flags setup: %s\n", strerror(errno));
        return -1;
    }
    id = __interrupt_attach_event(vector, &ev, RTMUX_INTR_FLAGS_NO_UNMASK);
    if (id == -1 || interrupt_detach(id) == -1) {
        fprintf(stderr, "irq-notify: event flags setup: %s\n", strerror(errno));
        return -1;
    }
    for (unsigned bit = 0; bit < 32; ++bit) {
        uint32_t flag = 1U << bit;
        if (flag & RTMUX_INTR_FLAGS_ALL)
            continue;
        for (unsigned event = 0; event < 2; ++event) {
            long before, after;
            int err;

            before = kstat_get("soul.interrupt.used");
            errno = 0;
            id = event ? __interrupt_attach_event(
                             vector, &ev, RTMUX_INTR_FLAGS_NO_UNMASK | flag)
                       : interrupt_attach_thread(
                             vector, RTMUX_INTR_FLAGS_NO_UNMASK | flag);
            err = errno;
            if (id != -1 && interrupt_detach(id) == -1) {
                fprintf(stderr, "irq-notify: unexpected attach detach failed\n");
                return -1;
            }
            after = kstat_get("soul.interrupt.used");
            if (id != -1 || err != EINVAL || before < 0 || before != after) {
                fprintf(stderr, "irq-notify: attach flags bit=%u event=%u "
                                "id=%d errno=%d used=%ld/%ld\n",
                        bit, event, id, err, before, after);
                return -1;
            }
        }
    }
    printf("irq-notify: PASS attach-flags undefined bits rejected\n");
    return 0;
}

/* An event attachment takes only the kinds the trap path delivers; any other
 * would be given a live id for an event that never fires.
 */
static int test_attach_event_kinds(int vector)
{
    for (int kind = 0; kind <= SIGEV_TYPE_MASK; ++kind) {
        struct sigevent ev = {.sigev_notify = kind};
        int id, err;

        if (kind == SIGEV_NONE || kind == SIGEV_NOTIFICATION ||
            kind == SIGEV_UNBLOCK)
            continue;
        errno = 0;
        id = __interrupt_attach_event(vector, &ev, RTMUX_INTR_FLAGS_NO_UNMASK);
        err = errno;
        if (id != -1)
            (void) interrupt_detach(id);
        if (id != -1 || err != EINVAL) {
            fprintf(stderr,
                    "irq-notify: FAIL attach event kind %d: id=%d errno=%d "
                    "(expected -1/EINVAL)\n",
                    kind, id, err);
            return -1;
        }
    }
    printf("irq-notify: PASS attach-event undeliverable kinds rejected\n");
    return 0;
}

/* Attach one thread (event=0) or SIGEV_NONE event (event=1) attachment with
 * extra flags on top of NO_UNMASK, which keeps the source quiet. Returns the id
 * or -1 with errno set.
 */
static int excl_attach(int vector, int event, unsigned flags)
{
    struct sigevent ev;

    SIGEV_NONE_INIT(&ev);
    flags |= RTMUX_INTR_FLAGS_NO_UNMASK;
    return event ? __interrupt_attach_event(vector, &ev, flags)
                 : interrupt_attach_thread(vector, flags);
}

#define SPARE_IRQ 20 /* a PLIC source no QEMU virt device drives */

static int proc_irq_count(pid_t pid);
static int churn_start(int vector, pid_t *pid);
static int churn_alive(pid_t *pid);

/* The attach and detach cycles a churn_attach() child has made, counted in
 * shared memory named for the parent. Not signals: a handler runs on libc's
 * system thread, which the race workers can keep off the harts.
 */
static atomic_uint *churn_cycles;

static void churn_shm_name(char *buf, size_t len, pid_t parent)
{
    snprintf(buf, len, "/irq-notify-churn-%d", (int) parent);
}

/* Map the cycle counter of parent's churn child, creating it if create. */
static atomic_uint *churn_shm_map(pid_t parent, int create)
{
    char name[48];
    void *p;
    int fd;

    churn_shm_name(name, sizeof name, parent);
    fd = shm_open(name, create ? O_RDWR | O_CREAT | O_EXCL : O_RDWR, 0600);
    if (fd == -1)
        return NULL;
    if (create) {
        flock_t space;

        memset(&space, 0, sizeof space);
        space.l_whence = SEEK_SET;
        space.l_len = 4096;
        if (fcntl(fd, F_ALLOCSP, &space) == -1) {
            (void) close(fd);
            (void) shm_unlink(name);
            return NULL;
        }
    }
    p = mmap(0, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    (void) close(fd);
    if (p == MAP_FAILED) {
        if (create)
            (void) shm_unlink(name);
        return NULL;
    }
    return p;
}

/* Drop the parent's mapping and name of the cycle counter. */
static void churn_shm_release(void)
{
    char name[48];

    churn_shm_name(name, sizeof name, getpid());
    (void) shm_unlink(name);
    (void) munmap((void *) churn_cycles, 4096);
    churn_cycles = NULL;
}
static void foreign_release(pid_t pid);

/* Expect an attach to fail with want and leave this process no attachment it
 * did not have. Its own count, not the system's: another process may attach
 * or detach meanwhile.
 */
static int attach_expect_err(int vector, int event, unsigned flags, int want,
                             const char *what)
{
    int before = proc_irq_count(getpid()), after;
    int id, err;

    errno = 0;
    id = excl_attach(vector, event, flags);
    err = errno;
    if (id != -1)
        (void) interrupt_detach(id);
    after = proc_irq_count(getpid());
    if (id != -1 || err != want || before < 0 || before != after) {
        fprintf(stderr,
                "irq-notify: FAIL %s: id=%d errno=%d attachments=%d/%d "
                "(expected -1/%d, no leak)\n",
                what, id, err, before, after, want);
        return -1;
    }
    return 0;
}

/* Expect an exclusive conflict: EBUSY and no leak. */
static int excl_expect_busy(int vector, int event, unsigned flags,
                            const char *what)
{
    char label[96];

    snprintf(label, sizeof label, "exclusive %s", what);
    return attach_expect_err(vector, event, flags, EBUSY, label);
}

/* Attach that must succeed; returns the id or -1 after reporting. */
static int excl_expect_ok(int vector, int event, unsigned flags,
                          const char *what)
{
    int id = excl_attach(vector, event, flags);

    if (id == -1)
        fprintf(stderr, "irq-notify: FAIL exclusive %s: %s\n", what,
                strerror(errno));
    return id;
}

#define EXCL_WORKERS 4
#define EXCL_ITERS 400

struct excl_shared {
    int vector;
    atomic_uint holders;      /* attachments a worker holds right now */
    atomic_uint excl_holders; /* of which exclusive */
    atomic_uint violations;
    atomic_uint ok_excl, ok_shared, busy, other_err;
    unsigned acks_start, acks_end; /* churn cycles around worker 0's loop */
    atomic_uint done;   /* workers past their last detach */
    atomic_int release; /* set once the parent has counted */
};

struct excl_worker {
    struct excl_shared *sh;
    unsigned seed;
    int first; /* records the churn acks seen while it runs */
};

/* A worker attaches and detaches in a loop, mixing thread and event, exclusive
 * and shared attachments. Every counted holder really is attached (counted
 * after attach succeeds, uncounted before detach), so an exclusive holder that
 * sees any other holder, or a shared holder that sees an exclusive one, means
 * the kernel let two conflicting attachments coexist. It samples: an overlap
 * that falls only in the short uncounted gaps after attach and before detach
 * goes unseen, but nothing the kernel does right can raise a violation.
 */
static void *excl_worker_main(void *arg)
{
    struct excl_worker *w = arg;
    struct excl_shared *sh = w->sh;

    if (thread_ctl(RTMUX_TCTL_IO, 0) == -1) {
        atomic_fetch_add(&sh->other_err, 1);
        atomic_fetch_add(&sh->done, 1);
        return NULL;
    }
    if (w->first)
        sh->acks_start = atomic_load(churn_cycles);
    for (int i = 0; i < EXCL_ITERS; i++) {
        unsigned r = (w->seed = w->seed * 1103515245u + 12345u) >> 16;
        int event = r & 1, excl = (r >> 1) % 3 == 0;
        int id = excl_attach(sh->vector, event,
                             excl ? RTMUX_INTR_FLAGS_EXCLUSIVE : 0);

        if (id == -1) {
            atomic_fetch_add(errno == EBUSY ? &sh->busy : &sh->other_err, 1);
            continue;
        }
        if (excl) {
            atomic_fetch_add(&sh->excl_holders, 1);
            if (atomic_fetch_add(&sh->holders, 1) != 0)
                atomic_fetch_add(&sh->violations, 1);
            atomic_fetch_add(&sh->ok_excl, 1);
        } else {
            atomic_fetch_add(&sh->holders, 1);
            if (atomic_load(&sh->excl_holders) != 0)
                atomic_fetch_add(&sh->violations, 1);
            atomic_fetch_add(&sh->ok_shared, 1);
        }
        sched_yield(); /* widen the observed window */
        atomic_fetch_sub(&sh->holders, 1);
        if (excl)
            atomic_fetch_sub(&sh->excl_holders, 1);
        if (interrupt_detach(id) == -1)
            atomic_fetch_add(&sh->other_err, 1);
    }
    if (w->first)
        sh->acks_end = atomic_load(churn_cycles);
    /* Stay alive until the parent has counted: a thread's exit detaches what
     * it still holds, which would hide an attachment a failed attach left.
     */
    atomic_fetch_add(&sh->done, 1);
    while (!atomic_load(&sh->release))
        sched_yield();
    return NULL;
}

/* RTMUX_INTR_FLAGS_EXCLUSIVE: an exclusive attachment needs an empty level,
 * and nothing joins a level holding one. Both orders, thread and event kinds,
 * reattachment after detach, and racing attach/detach on one vector.
 */
static int test_attach_exclusive(int vector)
{
    static const char *const kind[2] = {"thread", "event"};
    const unsigned X = RTMUX_INTR_FLAGS_EXCLUSIVE;
    long used_base = kstat_get("soul.interrupt.used"), used_end;
    struct excl_shared sh = {.vector = vector};
    struct excl_worker w[EXCL_WORKERS];
    pthread_t th[EXCL_WORKERS];
    int a, b, own_base, own_end, churned;
    pid_t churn;

    /* Sharing stays permitted: a thread and an event share the level. */
    if ((a = excl_expect_ok(vector, 0, 0, "shared thread")) == -1 ||
        (b = excl_expect_ok(vector, 1, 0, "shared event")) == -1)
        return -1;
    (void) interrupt_detach(b);
    (void) interrupt_detach(a);

    for (int first = 0; first < 2; first++) {
        for (int second = 0; second < 2; second++) {
            char what[64];

            /* Shared first: a later exclusive attach is refused. */
            if ((a = excl_expect_ok(vector, first, 0, "shared first")) == -1)
                return -1;
            snprintf(what, sizeof what, "%s after shared %s", kind[second],
                     kind[first]);
            if (excl_expect_busy(vector, second, X, what) != 0)
                return -1;
            (void) interrupt_detach(a);

            /* Exclusive first: any later attach is refused. */
            if ((a = excl_expect_ok(vector, first, X, "exclusive first")) == -1)
                return -1;
            snprintf(what, sizeof what, "shared %s after exclusive %s",
                     kind[second], kind[first]);
            if (excl_expect_busy(vector, second, 0, what) != 0)
                return -1;
            snprintf(what, sizeof what, "exclusive %s after exclusive %s",
                     kind[second], kind[first]);
            if (excl_expect_busy(vector, second, X, what) != 0)
                return -1;
            (void) interrupt_detach(a);

            /* Detach frees the level for either kind of reattachment. */
            if ((a = excl_expect_ok(vector, second, X, "reattach")) == -1)
                return -1;
            (void) interrupt_detach(a);
            if ((a = excl_expect_ok(vector, second, 0, "reattach shared")) ==
                    -1 ||
                (b = excl_expect_ok(vector, first, 0, "reattach shared")) == -1)
                return -1;
            (void) interrupt_detach(b);
            (void) interrupt_detach(a);
        }
    }

    /* The race: a worker's attach can pass the kernel's first admission check
     * and then lose the level to another worker before its commit, which then
     * fails and discards the entry it built. Another process attaches and
     * detaches on a spare source all the while, so the system's interrupt
     * count moves under the race; this process's own count must not.
     */
    own_base = proc_irq_count(getpid());
    if (!(churn_cycles = churn_shm_map(getpid(), 1))) {
        fprintf(stderr, "irq-notify: FAIL exclusive race: shm: %s\n",
                strerror(errno));
        return -1;
    }
    if (churn_start(PLIC_VECTOR_BASE + SPARE_IRQ, &churn) != 0) {
        churn_shm_release();
        return -1;
    }
    for (int i = 0; i < EXCL_WORKERS; i++) {
        w[i].sh = &sh;
        w[i].seed = 0x9e3779b9u * (unsigned) (i + 1);
        w[i].first = i == 0;
        if (pthread_create(&th[i], NULL, excl_worker_main, &w[i]) != 0) {
            fprintf(stderr, "irq-notify: FAIL exclusive race: create\n");
            atomic_store(&sh.release, 1);
            while (i-- > 0)
                (void) pthread_join(th[i], NULL);
            foreign_release(churn);
            churn_shm_release();
            return -1;
        }
    }
    while (atomic_load(&sh.done) < EXCL_WORKERS)
        sched_yield();
    own_end = proc_irq_count(getpid());
    atomic_store(&sh.release, 1);
    for (int i = 0; i < EXCL_WORKERS; i++)
        (void) pthread_join(th[i], NULL);
    /* The other process went on attaching and detaching through the race. */
    churned = sh.acks_end != sh.acks_start && churn_alive(&churn);
    if (churn)
        foreign_release(churn);
    churn_shm_release();
    /* With the other process gone, every interrupt object the race made must
     * be freed too, those its failed commits discarded among them. The other
     * process's own are freed as its exit completes, so give that a second.
     */
    for (int i = 0; i < 100; i++) {
        struct timespec ts = {0, 10000000};

        if ((used_end = kstat_get("soul.interrupt.used")) == used_base)
            break;
        (void) nanosleep(&ts, NULL);
    }
    printf("irq-notify: exclusive race ok_excl=%u ok_shared=%u busy=%u "
           "other=%u violations=%u\n",
           atomic_load(&sh.ok_excl), atomic_load(&sh.ok_shared),
           atomic_load(&sh.busy), atomic_load(&sh.other_err),
           atomic_load(&sh.violations));
    if (atomic_load(&sh.violations) || atomic_load(&sh.other_err) ||
        !atomic_load(&sh.ok_excl) || !atomic_load(&sh.ok_shared) ||
        !churned || own_base < 0 || own_base != own_end || used_base < 0 ||
        used_base != used_end) {
        fprintf(stderr,
                "irq-notify: FAIL exclusive race: attachments %d -> %d, "
                "other process %s, soul.interrupt.used %ld -> %ld\n",
                own_base, own_end, churned ? "churned" : "did not churn",
                used_base, used_end);
        return -1;
    }

    /* The level is empty again: an exclusive attach succeeds. */
    if ((a = excl_expect_ok(vector, 0, X, "after race")) == -1)
        return -1;
    (void) interrupt_detach(a);
    printf("irq-notify: PASS exclusive attach enforced, sharing kept\n");
    return 0;
}

/* Report a kernel call that had to fail with "want" and did not. */
static int expect_errno(const char *what, int rc, int err, int want)
{
    if (rc == -1 && err == want)
        return 0;
    fprintf(stderr, "irq-notify: FAIL %s: rc=%d errno=%d (expected -1/%d)\n",
            what, rc, err, want);
    return -1;
}

#define ATTACH_MAX 32 /* INTR_LEVEL_ATTACH_MAX in kernel/include/core/macros.h */

/* A level takes ATTACH_MAX attachments; the next one is EAGAIN and leaves no
 * interrupt object behind.
 */
static int test_attach_limit(int vector)
{
    long before = kstat_get("soul.interrupt.used"), after;
    int ids[ATTACH_MAX];
    int n, bad = 0;

    for (n = 0; n < ATTACH_MAX; n++) {
        if ((ids[n] = excl_attach(vector, 1, 0)) == -1) {
            fprintf(stderr, "irq-notify: FAIL attach limit: attachment %d: %s\n",
                    n + 1, strerror(errno));
            bad = -1;
            break;
        }
    }
    if (!bad)
        bad = attach_expect_err(vector, 1, 0, EAGAIN,
                                "attachment past the limit");
    while (n-- > 0)
        (void) interrupt_detach(ids[n]);
    after = kstat_get("soul.interrupt.used");
    if (before < 0 || before != after) {
        fprintf(stderr, "irq-notify: FAIL attach limit: soul.interrupt.used "
                        "%ld -> %ld\n",
                before, after);
        bad = -1;
    }
    if (bad)
        return -1;
    printf("irq-notify: PASS attach limit %d per level\n", ATTACH_MAX);
    return 0;
}

/* Take I/O privilege and attach a quiet event (SIGEV_NONE) to vector with
 * flags and RTMUX_INTR_FLAGS_NO_UNMASK. Return value: 0, or -1 with errno.
 */
static int attach_quiet(int vector, unsigned flags)
{
    struct sigevent ev;

    SIGEV_NONE_INIT(&ev);
    if (thread_ctl(RTMUX_TCTL_IO, 0) == -1 ||
        __interrupt_attach_event(vector, &ev,
                                 flags | RTMUX_INTR_FLAGS_NO_UNMASK) == -1)
        return -1;
    return 0;
}

/* --hold-attach=VECTOR: the child side of foreign_attach(). Attach a quiet
 * event to vector and hold it until killed.
 */
static int hold_attach(int vector)
{
    if (attach_quiet(vector, 0) != 0)
        return 1;
    for (;;)
        (void) pause();
}

/* --reply-attach=VECTOR,CHID: attach an event to vector, then send to the
 * parent's channel CHID and stay reply-blocked there until killed.
 */
static int reply_attach(const char *arg)
{
    char *end;
    int vector = (int) strtol(arg, &end, 0), chid, coid;

    if (*end != ',')
        return 1;
    chid = (int) strtol(end + 1, NULL, 0);
    if (attach_quiet(vector, 0) != 0)
        return 1;
    coid = connect_attach(0, getppid(), chid, RTMUX_SIDE_CHANNEL, 0);
    if (coid == -1)
        return 1;
    (void) msg_send(coid, &chid, sizeof chid, NULL, 0);
    return 1; /* not reached: the parent never replies */
}

/* Attachments listed for pid in its procfs IRQ listing, or -1. */
static int proc_irq_count(pid_t pid)
{
    procfs_irq irq[4];
    char path[32];
    int fd, n = 0, rc;

    snprintf(path, sizeof path, "/proc/%d/as", (int) pid);
    if ((fd = open(path, O_RDONLY)) == -1)
        return -1;
    rc = devctl(fd, DEVCTL_PROC_IRQS, irq, sizeof irq, &n);
    (void) close(fd);
    return rc == EOK ? n : -1;
}

struct exec_attach_ctx {
    int vector;
    atomic_int state; /* 0 starting, 1 attached, -1 failed */
};

/* A second thread that attaches for the whole process and stays. */
static void *exec_attach_worker(void *arg)
{
    struct exec_attach_ctx *c = arg;

    atomic_store(&c->state,
                 attach_quiet(c->vector, RTMUX_INTR_FLAGS_PROCESS) == 0 ? 1
                                                                       : -1);
    for (;;)
        (void) pause();
    return NULL;
}

/* --exec-attach=VECTOR: attach one event from this thread and one for the
 * whole process from a second thread, then exec "irq-notify --exec-check".
 */
static int exec_attach(int vector)
{
    struct exec_attach_ctx c = {.vector = vector};
    struct timespec nap = {0, 1000000};
    pthread_t th;
    char *argv[] = {"irq-notify", "--exec-check", NULL};

    if (attach_quiet(vector, 0) != 0 ||
        pthread_create(&th, NULL, exec_attach_worker, &c) != 0)
        return 1;
    for (int i = 0; i < 5000 && !atomic_load(&c.state); i++)
        (void) nanosleep(&nap, NULL);
    if (atomic_load(&c.state) != 1)
        return 1;
    (void) execv("/bin/irq-notify", argv);
    return 1;
}

/* --exec-check: the image an exec started holds no attachment of the old one.
 * Exit status 0 when none is listed, 2 when one is, 1 when it cannot tell.
 */
static int exec_check(void)
{
    int n = proc_irq_count(getpid());

    return n < 0 ? 1 : n ? 2 : 0;
}

#define FOREIGN_POLLS 500 /* 10 ms apart: the child's attach, in 5 s */

/* Spawn a second irq-notify that holds an attachment on vector and read its id
 * from the child's procfs IRQ listing; the id, or -1 after reporting.
 */
static int foreign_attach(int vector, pid_t *pid)
{
    struct timespec ts = {0, 10000000};
    char arg[32], path[32];
    char *argv[] = {"irq-notify", arg, NULL};
    int rc;

    snprintf(arg, sizeof arg, "--hold-attach=%d", vector);
    if ((rc = posix_spawn(pid, "/bin/irq-notify", NULL, NULL, argv, NULL))) {
        fprintf(stderr, "irq-notify: FAIL foreign attach: spawn: %s\n",
                strerror(rc));
        *pid = 0;
        return -1;
    }
    snprintf(path, sizeof path, "/proc/%d/as", (int) *pid);
    for (int i = 0; i < FOREIGN_POLLS; i++, (void) nanosleep(&ts, NULL)) {
        procfs_irq irq;
        int fd, n = 0;

        if (waitpid(*pid, &rc, WNOHANG) == *pid) {
            fprintf(stderr, "irq-notify: FAIL foreign attach: child exited "
                            "with status %#x\n",
                    rc);
            *pid = 0;
            return -1;
        }
        if ((fd = open(path, O_RDONLY)) == -1)
            continue;
        memset(&irq, 0, sizeof irq);
        rc = devctl(fd, DEVCTL_PROC_IRQS, &irq, sizeof irq, &n);
        (void) close(fd);
        if (rc == EOK && n > 0 && irq.vector == (unsigned) vector)
            return irq.id;
    }
    fprintf(stderr, "irq-notify: FAIL foreign attach: no attachment listed\n");
    return -1;
}

/* Kill and reap the foreign_attach() child; its exit detaches it. */
static void foreign_release(pid_t pid)
{
    int st;

    (void) kill(pid, SIGKILL);
    while (waitpid(pid, &st, 0) == -1 && errno == EINTR) {
    }
}

/* --churn-attach=VECTOR,PID: hold one attachment on vector, and attach and
 * detach a second there until killed, counting the cycles in PID's shared
 * counter (churn_shm_map). Exits with status 1 when it cannot start or PID is
 * gone, 2 when a later attach or detach fails.
 */
static int churn_attach(const char *arg)
{
    char *end;
    int vector = (int) strtol(arg, &end, 0);
    atomic_uint *cycles;
    pid_t parent;
    struct sigevent ev;

    if (*end != ',')
        return 1;
    parent = (pid_t) strtol(end + 1, NULL, 0);
    if (!(cycles = churn_shm_map(parent, 0)))
        return 1;
    SIGEV_NONE_INIT(&ev);
    if (attach_quiet(vector, 0) != 0)
        return 1;
    for (unsigned n = 1;; n++) {
        int id = __interrupt_attach_event(vector, &ev,
                                          RTMUX_INTR_FLAGS_NO_UNMASK);

        if (id == -1 || interrupt_detach(id) == -1)
            return 2;
        atomic_fetch_add(cycles, 1);
        if (n % 64 == 0 && kill(parent, 0) == -1)
            return 1;
    }
}

/* Whether the churn_attach() child *pid is still running. One that has exited
 * is reaped here and *pid cleared, so it is not killed after its pid is reused.
 */
static int churn_alive(pid_t *pid)
{
    pid_t rc;
    int st;

    while ((rc = waitpid(*pid, &st, WNOHANG)) == -1 && errno == EINTR) {
    }
    if (rc == 0)
        return 1;
    if (rc == *pid)
        *pid = 0;
    return 0;
}

/* Spawn a churn_attach() child on vector and wait until it is attached.
 * Return value: 0, or -1 after reporting; release the child with
 * foreign_release().
 */
static int churn_start(int vector, pid_t *pid)
{
    struct timespec ts = {0, 10000000};
    char arg[32];
    char *argv[] = {"irq-notify", arg, NULL};
    int rc;

    snprintf(arg, sizeof arg, "--churn-attach=%d,%d", vector, (int) getpid());
    if ((rc = posix_spawn(pid, "/bin/irq-notify", NULL, NULL, argv, NULL))) {
        fprintf(stderr, "irq-notify: FAIL churn attach: spawn: %s\n",
                strerror(rc));
        return -1;
    }
    for (int i = 0; i < FOREIGN_POLLS; i++, (void) nanosleep(&ts, NULL)) {
        if (waitpid(*pid, &rc, WNOHANG) == *pid) {
            fprintf(stderr, "irq-notify: FAIL churn attach: child exited "
                            "with status %#x\n",
                    rc);
            return -1;
        }
        if (proc_irq_count(*pid) > 0)
            return 0;
    }
    fprintf(stderr, "irq-notify: FAIL churn attach: no attachment listed\n");
    foreign_release(*pid);
    return -1;
}

/* Mask then unmask on one vector and id must both fail with want. Run in that
 * order, a kernel without the check is left with the mask it took dropped.
 */
static int expect_mask_refused(const char *what, int vector, int id, int want)
{
    char label[64];
    int mrc, merr, urc, uerr, bad = 0;

    errno = 0;
    mrc = __interrupt_mask(vector, id);
    merr = errno;
    errno = 0;
    urc = __interrupt_unmask(vector, id);
    uerr = errno;
    snprintf(label, sizeof label, "mask %s", what);
    bad |= expect_errno(label, mrc, merr, want);
    snprintf(label, sizeof label, "unmask %s", what);
    bad |= expect_errno(label, urc, uerr, want);
    return bad;
}

/* A synthetic hook vector takes only a kernel callback: attaching to one or
 * masking it is EINVAL, never an access past the interrupt level table.
 */
static int test_hook_vector(void)
{
    struct sigevent ev;
    int bad = 0, rc;

    SIGEV_NONE_INIT(&ev);
    errno = 0;
    rc = interrupt_attach_thread(RTMUX_HOOK_TRACE, RTMUX_INTR_FLAGS_NO_UNMASK);
    if (rc != -1)
        (void) interrupt_detach(rc);
    bad |= expect_errno("hook thread attach", rc, errno, EINVAL);
    errno = 0;
    rc = __interrupt_attach_event(RTMUX_HOOK_TRACE, &ev,
                                  RTMUX_INTR_FLAGS_NO_UNMASK);
    if (rc != -1)
        (void) interrupt_detach(rc);
    bad |= expect_errno("hook event attach", rc, errno, EINVAL);
    bad |= expect_mask_refused("hook", RTMUX_HOOK_TRACE, -1, EINVAL);
    if (bad)
        return -1;
    printf("irq-notify: PASS hook vectors refused\n");
    return 0;
}

/* Mask and unmask take an attachment id only of the caller's own process, and
 * only on the level it is attached to.
 */
static int test_mask_ownership(int vector)
{
    pid_t child = 0;
    int own, fid, rc, bad = 0;

    if ((own = excl_attach(vector, 1, 0)) == -1) {
        fprintf(stderr, "irq-notify: FAIL mask ownership: attach: %s\n",
                strerror(errno));
        return -1;
    }
    bad |= expect_mask_refused("own id on another level",
                               PLIC_VECTOR_BASE + SPARE_IRQ, own, EINVAL);
    if (__interrupt_mask(vector, own) == -1 ||
        __interrupt_unmask(vector, own) == -1) {
        fprintf(stderr, "irq-notify: FAIL mask ownership: own id: %s\n",
                strerror(errno));
        bad = -1;
    }
    (void) interrupt_detach(own);
    /* Nothing is attached to vector now: a level-only unmask, or one naming
     * the stale id, would enable the source with no handler.
     */
    errno = 0;
    rc = __interrupt_unmask(vector, -1);
    bad |= expect_errno("level-only unmask of an empty level", rc, errno,
                        EINVAL);
    errno = 0;
    rc = __interrupt_unmask(vector, own);
    bad |= expect_errno("unmask by a detached id", rc, errno, EINVAL);
    if ((fid = foreign_attach(vector, &child)) < 0)
        bad = -1;
    else
        bad |= expect_mask_refused("another process's id", vector, fid, EPERM);
    if (child > 0)
        foreign_release(child);
    if (bad)
        return -1;
    printf("irq-notify: PASS mask takes only the caller's attachment\n");
    return 0;
}

struct ist_exit_ctx {
    int vector;
    volatile int id;   /* attach result + 1; 0 until the worker has attached */
    volatile int woke; /* 1 once the worker's wait returned */
};

/* Thread-bound IST that exits without detaching: thread death must release the
 * attachment (kernel/thread/lifecycle.c).
 */
static void *ist_exit_worker(void *arg)
{
    struct ist_exit_ctx *c = arg;
    uint64_t guard_ns;
    int id;

    if (thread_ctl(RTMUX_TCTL_IO, 0) == -1) {
        c->id = -1;
        return NULL;
    }
    id = interrupt_attach_thread(c->vector, 0);
    c->id = id == -1 ? -1 : id + 1; /* +1: a valid id may be 0 */
    if (id == -1)
        return NULL;
    guard_ns = EXIT_GUARD_NS;
    (void) __timer_timeout(CLOCK_MONOTONIC, RTMUX_TIMEOUT_INTR, NULL, &guard_ns,
                           NULL);
    if (interrupt_wait(0, NULL) == 0)
        c->woke = 1;
    rtc_clear(&probe);
    return NULL; /* exits with the attachment still live */
}

static int test_ist_exit(int vector)
{
    /* interrupt_wait itself rejects a timeout pointer (ENOTSUP); bound the wait
     * with a one-shot timer_timeout on STATE_INTR instead.
     */
    uint64_t wait_ns = EXIT_WAIT_NS;
    long used_base = -1, used_end;

    for (int round = 0; round < EXIT_ROUNDS; round++) {
        struct ist_exit_ctx c = {.vector = vector};
        struct timespec nap = {.tv_sec = 0, .tv_nsec = 100000};
        pthread_t th;
        int spins = 0, old_id, iid, wakes;

        if (round == 1)
            used_base = kstat_get("soul.interrupt.used");
        if (pthread_create(&th, NULL, ist_exit_worker, &c) != 0) {
            fprintf(stderr, "irq-notify: FAIL ist-exit round %d: create\n",
                    round);
            return -1;
        }
        while (!c.id && spins++ < 20000)
            (void) nanosleep(&nap, NULL);
        if (c.id <= 0) {
            fprintf(stderr, "irq-notify: FAIL ist-exit round %d: attach\n",
                    round);
            return -1;
        }
        old_id = c.id - 1;
        rtc_arm(&probe, rtc_now(&probe) + ALARM_DELTA_NS, 1);
        (void) pthread_join(th, NULL);
        if (!c.woke) {
            fprintf(stderr, "irq-notify: FAIL ist-exit round %d: no wake\n",
                    round);
            return -1;
        }
        /* Thread death released the attachment, so the id is gone: the kernel
         * answers ESRCH (no such interrupt id), not EINVAL.
         */
        errno = 0;
        if (interrupt_detach(old_id) != -1 || errno != ESRCH) {
            fprintf(stderr,
                    "irq-notify: FAIL ist-exit round %d: stale detach of id %d "
                    "errno=%d (expected -1/ESRCH)\n",
                    round, old_id, errno);
            return -1;
        }

        rtc_reset(&probe);
        iid = interrupt_attach_thread(vector, 0);
        if (iid == -1) {
            fprintf(stderr,
                    "irq-notify: FAIL ist-exit round %d: re-attach: %s\n",
                    round, strerror(errno));
            return -1;
        }
        rtc_arm(&probe, rtc_now(&probe) + ALARM_DELTA_NS, 1);
        wait_ns = EXIT_GUARD_NS;
        (void) __timer_timeout(CLOCK_MONOTONIC, RTMUX_TIMEOUT_INTR, NULL,
                               &wait_ns, NULL);
        wakes = interrupt_wait(0, NULL) == 0;
        wait_ns = EXIT_WAIT_NS;
        rtc_clear(&probe);
        (void) __interrupt_unmask(vector, iid);
        (void) __timer_timeout(CLOCK_MONOTONIC, RTMUX_TIMEOUT_INTR, NULL,
                               &wait_ns, NULL);
        errno = 0;
        if (!wakes || interrupt_wait(0, NULL) != -1 || errno != ETIMEDOUT) {
            fprintf(stderr,
                    "irq-notify: FAIL ist-exit round %d: replacement wake=%d, "
                    "extra wait errno=%d (expected one wake then ETIMEDOUT)\n",
                    round, wakes, errno);
            return -1;
        }
        (void) interrupt_detach(iid);
        rtc_reset(&probe);
    }
    used_end = kstat_get("soul.interrupt.used");
    if (used_base < 0 || used_base != used_end) {
        fprintf(stderr,
                "irq-notify: FAIL ist-exit: soul.interrupt.used %ld -> %ld\n",
                used_base, used_end);
        return -1;
    }
    printf("irq-notify: PASS ist-exit rounds=%d soul.interrupt.used=%ld\n",
           EXIT_ROUNDS, used_end);
    return 0;
}

/* Reap pid within ms milliseconds, so a child whose exit never finishes fails
 * the case instead of hanging the suite. Returns pid with *st set, or -1.
 */
static pid_t reap_within(pid_t pid, int *st, int ms)
{
    struct timespec nap = {0, 10000000}, now, end;

    (void) clock_gettime(CLOCK_MONOTONIC, &end);
    end.tv_sec += ms / 1000;
    end.tv_nsec += (long) (ms % 1000) * 1000000L;
    if (end.tv_nsec >= 1000000000L) {
        end.tv_sec++;
        end.tv_nsec -= 1000000000L;
    }
    for (;;) {
        pid_t r = waitpid(pid, st, WNOHANG);

        if (r == pid)
            return pid;
        if (r == -1 && errno != EINTR)
            return -1;
        (void) clock_gettime(CLOCK_MONOTONIC, &now);
        if (now.tv_sec > end.tv_sec ||
            (now.tv_sec == end.tv_sec && now.tv_nsec >= end.tv_nsec))
            break;
        (void) nanosleep(&nap, NULL);
    }
    errno = ETIMEDOUT;
    return -1;
}

/* A thread that dies reply-blocked is taken down in the exit's second pass
 * (kernel/ext/exit.c), not by its own thread exit: its attachment must still
 * go with it. Before, it stayed attached and named the freed thread, so the
 * soul count stayed up and the next listing read freed memory.
 */
static int test_reply_exit(int vector)
{
    struct timespec nap = {0, 10000000};
    uint64_t guard_ns = EXIT_GUARD_NS * 10;
    char arg[48];
    char *argv[] = {"irq-notify", arg, NULL};
    long used0, used1;
    pid_t pid;
    int chid, rcvid, rc, st, n;

    used0 = kstat_get("soul.interrupt.used");
    if ((chid = channel_create(RTMUX_FLG_CHF_UNBLOCK)) == -1) {
        fprintf(stderr, "irq-notify: FAIL reply-exit: channel_create: %s\n",
                strerror(errno));
        return -1;
    }
    snprintf(arg, sizeof arg, "--reply-attach=%d,%d", vector, chid);
    if ((rc = posix_spawn(&pid, "/bin/irq-notify", NULL, NULL, argv, NULL))) {
        fprintf(stderr, "irq-notify: FAIL reply-exit: spawn: %s\n",
                strerror(rc));
        (void) channel_destroy(chid);
        return -1;
    }
    (void) __timer_timeout(CLOCK_MONOTONIC, RTMUX_TIMEOUT_RECEIVE, NULL,
                           &guard_ns, NULL);
    rcvid = msg_receive(chid, &rc, sizeof rc, NULL);
    (void) kill(pid, SIGKILL);
    st = -1;
    rc = (int) reap_within(pid, &st, 10000);
    if (rc != pid) {
        fprintf(stderr, "irq-notify: FAIL reply-exit: waitpid: %s\n",
                strerror(errno));
        (void) channel_destroy(chid);
        return -1;
    }
    /* The child must have died reply-blocked by the kill: a send that came
     * back early would let it exit normally and release through its own exit.
     */
    if (rcvid <= 0 || !WIFSIGNALED(st) || WTERMSIG(st) != SIGKILL) {
        fprintf(stderr, "irq-notify: FAIL reply-exit: child not killed while "
                        "reply-blocked (rcvid %d, status %#x)\n",
                rcvid, st);
        (void) channel_destroy(chid);
        return -1;
    }
    /* The kill's unblock notification may still be queued; the exit is done
     * once waitpid returned, so the count is final.
     */
    for (int i = 0; i < 10 && (used1 = kstat_get("soul.interrupt.used")) != used0;
         i++)
        (void) nanosleep(&nap, NULL);
    n = proc_irq_count(getpid());
    (void) channel_destroy(chid);
    if (used0 < 0 || used1 != used0 || n != 0) {
        fprintf(stderr,
                "irq-notify: FAIL reply-exit: soul.interrupt.used %ld -> %ld, "
                "own listing %d (expected no change and 0)\n",
                used0, used1, n);
        return -1;
    }
    printf("irq-notify: PASS reply-blocked exit detaches\n");
    return 0;
}

/* An exec releases what the old image attached, its own and those handed to
 * the exec caller by the threads the exec took down.
 */
static int test_exec_detach(int vector)
{
    char arg[32];
    char *argv[] = {"irq-notify", arg, NULL};
    pid_t pid;
    int rc, st = -1;

    snprintf(arg, sizeof arg, "--exec-attach=%d", vector);
    if ((rc = posix_spawn(&pid, "/bin/irq-notify", NULL, NULL, argv, NULL))) {
        fprintf(stderr, "irq-notify: FAIL exec-detach: spawn: %s\n",
                strerror(rc));
        return -1;
    }
    if (reap_within(pid, &st, 30000) != pid) {
        int err = errno;

        (void) kill(pid, SIGKILL);
        /* Bounded, as above: a wait that cannot end would hang the suite. */
        (void) reap_within(pid, &st, 10000);
        fprintf(stderr, "irq-notify: FAIL exec-detach: child not reaped: %s\n",
                strerror(err));
        return -1;
    }
    if (st == -1 || !WIFEXITED(st) || WEXITSTATUS(st) != 0) {
        fprintf(stderr,
                "irq-notify: FAIL exec-detach: child status %#x (exit 2: the "
                "new image still holds the old one's attachments)\n",
                st);
        return -1;
    }
    printf("irq-notify: PASS exec detaches the old image's attachments\n");
    return 0;
}

/* --hold-dispatch hand-over cases. Each holds one window open on a debug-inject
 * kernel (/bin/inject) and checks what an attachment of vector does across it:
 * an interrupt held across an exit's hand-over, and a claim held across the
 * last detach and across a detach and an attach. The PLIC pins the source to
 * the hart that attached it, so the attaching thread takes hart 1 and the
 * others stay off it while it is held.
 *
 * A hold keeps its hart from taking part in a grace period, so no /bin/inject
 * run is waited for while one is on: a process exit waits for the hold. Each
 * case acts a fixed time after it lets the held event happen, well inside the
 * hold, and reads what the holds saw once they are over.
 */
#define HAND_HOLD_MS "3000"
#define HAND_SETTLE_MS 300   /* for the held event to be reached */
#define HAND_GUARD_NS 1000000000ULL /* a lost interrupt fails, not hangs */
#define HAND_WAIT_NS 5000000000ULL  /* the heir's wait spans the setup */
#define HAND_POLLS 2000 /* 1 ms apart */

/* Exit 0 from /bin/inject: the site was taken, or the status is true. */
static int site(const char *how, const char *name)
{
    return inject_run((char *) how, (char *) name, NULL) == 0;
}

static void nap_ms(long ms)
{
    struct timespec ts = {ms / 1000, (ms % 1000) * 1000000L};

    while (nanosleep(&ts, &ts) == -1 && errno == EINTR) {
    }
}

/* Wait for one interrupt with a guard; 0 on a wake, else the errno. */
static int guarded_wait(uint64_t ns)
{
    if (__timer_timeout(CLOCK_MONOTONIC, RTMUX_TIMEOUT_INTR, NULL, &ns, NULL) ==
        -1)
        return errno;
    return interrupt_wait(0, NULL) == 0 ? 0 : errno ? errno : EIO;
}

/* Take any interrupt an earlier case left pending on the caller. */
static void drain_pending(void)
{
    while (guarded_wait(1000000ULL) == 0) {
    }
}

struct heir_owner {
    int vector, id;
    atomic_int state; /* 0 starting, 1 attached, -1 failed */
    atomic_int go;    /* set once the dispatch is held: exit */
    int armed;
};

/* Attach a process-wide IST from hart 1, move to hart 2 and exit when told,
 * still attached: the exit passes the attachment to the main thread.
 */
static void *heir_owner_main(void *arg)
{
    struct heir_owner *o = arg;

    if (pin(1U << 1) != 0 || thread_ctl(RTMUX_TCTL_IO, 0) == -1 ||
        (o->id = interrupt_attach_thread(o->vector,
                                         RTMUX_INTR_FLAGS_PROCESS)) == -1 ||
        pin(1U << 2) != 0) {
        atomic_store(&o->state, -1);
        return NULL;
    }
    atomic_store(&o->state, 1);
    while (!atomic_load(&o->go))
        nap_ms(1);
    return NULL;
}

/* Drive the heir wake case from hart 0 while the main thread waits: arm the
 * hold, fire the interrupt, and once the dispatch is held let the owner exit.
 */
static void *heir_driver_main(void *arg)
{
    struct heir_owner *o = arg;

    /* The owner runs on a stack of its own: an exit that gives back a stack
     * the kernel allocated waits for the unmap, whose TLB shootdown the held
     * hart would answer only once the hold is over.
     */
    static char stack[64 * 1024] __attribute__((aligned(16)));
    pthread_attr_t attr;
    char pid[16];
    pthread_t th;

    snprintf(pid, sizeof pid, "%d", (int) getpid());
    if (pin(1U << 0) != 0 || pthread_attr_init(&attr) != 0 ||
        pthread_attr_setstack(&attr, stack, sizeof stack) != 0 ||
        pthread_create(&th, &attr, heir_owner_main, o) != 0)
        return NULL;
    for (int i = 0; i < HAND_POLLS && !atomic_load(&o->state); i++)
        nap_ms(1);
    if (atomic_load(&o->state) == 1 &&
        inject_run("stall-irq-target", pid, HAND_HOLD_MS) == 0) {
        o->armed = 1;
        rtc_arm(&probe, rtc_now(&probe) + ALARM_DELTA_NS, 1);
        nap_ms(HAND_SETTLE_MS);
    }
    atomic_store(&o->go, 1);
    (void) pthread_join(th, NULL);
    return NULL;
}

/* The dispatch of an interrupt for a process-wide IST is held once it has
 * loaded the IST as the thread to wake; the IST exits and its attachment passes
 * to the main thread, already waiting in interrupt_wait, and only then is the
 * dispatch let go. The main thread must still wake: the interrupt the dispatch
 * marks pending on the dead IST is passed on to it.
 */
static int test_heir_wake(int vector)
{
    struct heir_owner o = {.vector = vector, .id = -1};
    pthread_t th;
    int rc, held, moved;

    if (pin(1U << 3) != 0)
        return -1;
    drain_pending();
    rtc_reset(&probe);
    if (pthread_create(&th, NULL, heir_driver_main, &o) != 0) {
        fprintf(stderr, "irq-notify: FAIL heir wake: create\n");
        return -1;
    }
    rc = guarded_wait(HAND_WAIT_NS);
    (void) pthread_join(th, NULL);
    rtc_reset(&probe);
    if (o.id != -1)
        (void) interrupt_detach(o.id); /* the main thread's now */
    held = site("site-status", "irq-target");
    moved = site("site-status", "irq-target-moved");
    if (!o.armed || !held || !moved || rc != 0) {
        fprintf(stderr,
                "irq-notify: FAIL heir wake: attach=%d armed=%d held=%d "
                "moved=%d wait=%d (want 1/1/1/1/0)\n",
                atomic_load(&o.state), o.armed, held, moved, rc);
        return -1;
    }
    printf("irq-notify: PASS heir wake: an interrupt held across the hand-over "
           "wakes the waiting heir\n");
    return 0;
}

/* A claim is held before its intr_slock section while the level's only
 * attachment is detached. The claim then finds the level empty and masked by
 * the detach, and takes no mask of its own, so the first unmask of a later
 * attachment made with RTMUX_INTR_FLAGS_NO_UNMASK enables the source and
 * completes the claim: the next interrupt reaches it.
 */
static int test_claim_last_detach(int vector)
{
    char pid[16];
    int id, id2 = -1, held, moved, rc = -1;

    snprintf(pid, sizeof pid, "%d", (int) getpid());
    rtc_reset(&probe);
    if (pin(1U << 1) != 0 || (id = interrupt_attach_thread(vector, 0)) == -1)
    {
        fprintf(stderr, "irq-notify: FAIL claim last detach: attach\n");
        return -1;
    }
    if (pin(1U << 2) != 0) {
        (void) interrupt_detach(id);
        return -1;
    }
    drain_pending();
    if (inject_run("stall-irq-claim", pid, HAND_HOLD_MS) != 0) {
        fprintf(stderr, "irq-notify: FAIL claim last detach: arm\n");
        (void) interrupt_detach(id);
        return -1;
    }
    rtc_arm(&probe, rtc_now(&probe) + ALARM_DELTA_NS, 1);
    nap_ms(HAND_SETTLE_MS);
    (void) interrupt_detach(id); /* returns once the held claim is done */
    rtc_reset(&probe);
    id2 = interrupt_attach_thread(vector, RTMUX_INTR_FLAGS_NO_UNMASK);
    if (id2 != -1 && __interrupt_unmask(vector, id2) != -1) {
        rtc_arm(&probe, rtc_now(&probe) + ALARM_DELTA_NS, 1);
        rc = guarded_wait(HAND_GUARD_NS);
    }
    rtc_reset(&probe);
    if (id2 != -1)
        (void) interrupt_detach(id2);
    held = site("site-status", "irq-claim");
    moved = site("site-status", "irq-claim-moved");
    if (!held || !moved || rc != 0) {
        fprintf(stderr,
                "irq-notify: FAIL claim last detach: held=%d moved=%d "
                "attach=%d wait=%d (want 1/1/1/0)\n",
                held, moved, id2 != -1, rc);
        return -1;
    }
    printf("irq-notify: PASS claim racing the last detach leaves one mask\n");
    return 0;
}

struct swap_owner {
    int vector;
    atomic_int state; /* 0 starting, 1 attached, -1 failed */
    atomic_int go;    /* set once the claim is held: detach */
};

/* Attach an IST from hart 1, move to hart 2 and detach when told. */
static void *swap_owner_main(void *arg)
{
    struct swap_owner *o = arg;
    int id;

    if (pin(1U << 1) != 0 || thread_ctl(RTMUX_TCTL_IO, 0) == -1 ||
        (id = interrupt_attach_thread(o->vector, 0)) == -1 || pin(1U << 2)) {
        atomic_store(&o->state, -1);
        return NULL;
    }
    atomic_store(&o->state, 1);
    while (!atomic_load(&o->go))
        nap_ms(1);
    (void) interrupt_detach(id); /* returns once the held claim is done */
    return NULL;
}

/* A claim is held before its intr_slock section while another thread's
 * attachment is detached and this thread attaches in its place. The claim reads
 * the level queue in its section, so it delivers to the new attachment; read
 * before it, the queue still held the old one, and this thread would never
 * wake.
 */
static int test_claim_attach_swap(int vector)
{
    struct swap_owner o = {.vector = vector};
    char pid[16];
    pthread_t th;
    int id2 = -1, held, gone = 0, moved, rc = -1;

    snprintf(pid, sizeof pid, "%d", (int) getpid());
    rtc_reset(&probe);
    if (pin(1U << 3) != 0)
        return -1;
    drain_pending();
    if (pthread_create(&th, NULL, swap_owner_main, &o) != 0) {
        fprintf(stderr, "irq-notify: FAIL claim attach swap: create\n");
        return -1;
    }
    for (int i = 0; i < HAND_POLLS && !atomic_load(&o.state); i++)
        nap_ms(1);
    if (atomic_load(&o.state) != 1 ||
        inject_run("stall-irq-claim-swap", pid, HAND_HOLD_MS) != 0) {
        fprintf(stderr, "irq-notify: FAIL claim attach swap: attach or arm\n");
        atomic_store(&o.go, 1);
        (void) pthread_join(th, NULL);
        return -1;
    }
    rtc_arm(&probe, rtc_now(&probe) + ALARM_DELTA_NS, 1);
    nap_ms(HAND_SETTLE_MS);
    atomic_store(&o.go, 1);
    for (int i = 0; i < HAND_POLLS && !gone; i++) {
        gone = proc_irq_count(getpid()) == 0;
        if (!gone)
            nap_ms(1);
    }
    /* No unmask of its own: one that completed the held claim would let the
     * still asserted line fire again and reach the new attachment anyway.
     */
    if (gone)
        id2 = interrupt_attach_thread(vector, RTMUX_INTR_FLAGS_NO_UNMASK);
    if (id2 != -1)
        rc = guarded_wait(HAND_GUARD_NS);
    (void) pthread_join(th, NULL);
    rtc_reset(&probe);
    if (id2 != -1)
        (void) interrupt_detach(id2);
    held = site("site-status", "irq-claim");
    moved = site("site-status", "irq-claim-moved");
    if (!held || !gone || !moved || rc != 0) {
        fprintf(stderr,
                "irq-notify: FAIL claim attach swap: held=%d gone=%d moved=%d "
                "attach=%d wait=%d (want 1/1/1/1/0)\n",
                held, gone, moved, id2 != -1, rc);
        return -1;
    }
    printf("irq-notify: PASS claim racing a detach and attach delivers to the "
           "new attachment\n");
    return 0;
}

/* The thread id of pid's only listed attachment, 0 for none, -1 on an error. */
static int proc_irq_tid(pid_t pid)
{
    procfs_irq irq[2];
    char path[32];
    int fd, n = 0, rc;

    snprintf(path, sizeof path, "/proc/%d/as", (int) pid);
    if ((fd = open(path, O_RDONLY)) == -1)
        return -1;
    rc = devctl(fd, DEVCTL_PROC_IRQS, irq, sizeof irq, &n);
    (void) close(fd);
    return rc != EOK || n > 1 ? -1 : n ? (int) irq[0].tid : 0;
}

/* Make the caller the holder of a process-wide IST attachment of vector the
 * way an exit hands one on: a thread attaches it from hart 1, so the PLIC
 * delivers on hart 1, and exits; the attachment passes to the caller, which
 * runs on hart 3. Return value: the attachment id, or -1 after reporting.
 */
static int heir_take(int vector, const char *what)
{
    struct heir_owner o = {.vector = vector, .id = -1};
    pthread_t th;

    if (pthread_create(&th, NULL, heir_owner_main, &o) != 0) {
        fprintf(stderr, "irq-notify: FAIL %s: create\n", what);
        return -1;
    }
    for (int i = 0; i < HAND_POLLS && !atomic_load(&o.state); i++)
        nap_ms(1);
    atomic_store(&o.go, 1);
    (void) pthread_join(th, NULL);
    if (atomic_load(&o.state) != 1 || proc_irq_tid(getpid()) !=
                                          (int) pthread_self()) {
        fprintf(stderr, "irq-notify: FAIL %s: attach or hand-over\n", what);
        if (o.id != -1)
            (void) interrupt_detach(o.id);
        return -1;
    }
    return o.id;
}

/* The delivery to an IST that an exit handed the attachment to, on another
 * hart than the PLIC's, finds it not yet waiting and is held before it marks
 * the interrupt pending, until the IST has entered its wait, found no mark and
 * switched away (the kernel reports the hold ended on that). The IST must still wake, once: the delivery looks again after
 * its mark, and takes the mark back as it claims the wait, so a second wait
 * before the unmask times out. Run HEIR_MARK_ROUNDS times.
 */
#define HEIR_MARK_ROUNDS 20

static int test_heir_mark(int vector)
{
    char pid[16];
    int id, round, rc = 0, again = ETIMEDOUT, held = 1;

    snprintf(pid, sizeof pid, "%d", (int) getpid());
    if (pin(1U << 3) != 0)
        return -1;
    rtc_reset(&probe);
    if ((id = heir_take(vector, "heir mark")) == -1)
        return -1;
    for (round = 0;
         round < HEIR_MARK_ROUNDS && rc == 0 && again == ETIMEDOUT && held;
         round++) {
        drain_pending();
        rtc_reset(&probe);
        if (inject_run("stall-irq-mark", pid, HAND_HOLD_MS) != 0) {
            held = 0;
            round++; /* reported as round - 1, like a round that ran */
            break;
        }
        rtc_arm(&probe, rtc_now(&probe) + ALARM_DELTA_NS, 1);
        nap_ms(HAND_SETTLE_MS); /* the delivery is held before its mark */
        rc = guarded_wait(HAND_GUARD_NS);
        held = site("site-status", "irq-mark-waited");
        rtc_reset(&probe);
        again = guarded_wait(HAND_GUARD_NS / 5); /* still masked: no mark */
        (void) __interrupt_unmask(vector, id);
    }
    (void) interrupt_detach(id);
    rtc_reset(&probe);
    if (rc != 0 || again != ETIMEDOUT || !held) {
        fprintf(stderr,
                "irq-notify: FAIL heir mark round %d: held=%d wait=%d "
                "again=%d (want 1/0/ETIMEDOUT)\n",
                round - 1, held, rc, again);
        return -1;
    }
    printf("irq-notify: PASS heir mark: %d of %d interrupts marked as the "
           "heir began to wait woke it\n",
           HEIR_MARK_ROUNDS, HEIR_MARK_ROUNDS);
    return 0;
}

/* An IST holding a process-wide attachment is woken by an interrupt and then
 * exits: if it took the interrupt to user mode, its heir must not get it again;
 * if a kill ended it after its wait was claimed and before it ran, the heir
 * must get it. Each order is run UNSEEN_ROUNDS times; each interrupt must be
 * delivered once, to one of the two.
 */
#define UNSEEN_ROUNDS 5
#define UNSEEN_BLOCKER_PRIORITY 62 /* above the IST, under the user cap 63 */

struct unseen_ist {
    int vector, id;
    atomic_int state; /* 0 starting, 1 attached, -1 failed */
    atomic_int got;   /* its wait returned with the interrupt */
    _Atomic uint64_t waiting; /* when its wait began (monotonic ns) */
};

static void *unseen_ist_main(void *arg)
{
    struct unseen_ist *u = arg;

    if (pin(1U << 1) != 0 || thread_ctl(RTMUX_TCTL_IO, 0) == -1 ||
        (u->id = interrupt_attach_thread(u->vector,
                                         RTMUX_INTR_FLAGS_PROCESS)) == -1) {
        atomic_store(&u->state, -1);
        return NULL;
    }
    atomic_store(&u->waiting, rtc_probe_mono_ns());
    atomic_store(&u->state, 1);
    if (guarded_wait(HAND_WAIT_NS) == 0)
        atomic_store(&u->got, 1);
    return NULL; /* exits still attached, the level masked */
}

struct unseen_blocker {
    atomic_int on, stop;
};

static void *unseen_blocker_main(void *arg)
{
    struct unseen_blocker *b = arg;
    struct sched_param sp = {.sched_priority = UNSEEN_BLOCKER_PRIORITY};

    if (__sched_set(0, 0, SCHED_FIFO, &sp) == -1 || pin(1U << 1) != 0) {
        atomic_store(&b->on, -1);
        return NULL;
    }
    atomic_store(&b->on, 1);
    while (!atomic_load(&b->stop)) {
    }
    return NULL;
}

/* Thread tid's state in this process, or -1. */
static int own_thread_state(int tid)
{
    char path[32];
    procfs_status st = {.tid = tid};
    int fd, rc;

    snprintf(path, sizeof path, "/proc/%d", (int) getpid());
    if ((fd = open(path, O_RDONLY)) < 0)
        return -1;
    rc = devctl(fd, DEVCTL_PROC_TIDSTATUS, &st, sizeof st, NULL);
    (void) close(fd);
    return rc == EOK && (int) st.tid == tid ? (int) st.state : -1;
}

/* One round; killed selects the order. 0 when the interrupt reached exactly
 * one of the IST and the heir, else -1 after reporting. In the killed order
 * the IST must be seen waiting before the blocker starts and as the interrupt
 * is raised, and readied (its wait claimed, the blocker keeping it off its
 * hart) before the kill, or the interrupt could reach the heir directly.
 */
static int unseen_round(int vector, int killed)
{
    struct unseen_ist u = {.vector = vector, .id = -1};
    struct unseen_blocker b = {0};
    pthread_t ist, blocker;
    int heir, again = ETIMEDOUT, blocked = 0, claimed = !killed;

    drain_pending();
    rtc_reset(&probe);
    if (pthread_create(&ist, NULL, unseen_ist_main, &u) != 0)
        return -1;
    for (int i = 0; i < HAND_POLLS && !atomic_load(&u.state); i++)
        nap_ms(1);
    nap_ms(HAND_SETTLE_MS); /* the IST waits */
    if (killed && atomic_load(&u.state) == 1 &&
        own_thread_state((int) ist) == STATE_INTR &&
        pthread_create(&blocker, NULL, unseen_blocker_main, &b) == 0) {
        blocked = 1;
        for (int i = 0; i < HAND_POLLS && !atomic_load(&b.on); i++)
            nap_ms(1);
    }
    if (atomic_load(&u.state) == 1 && (!killed || atomic_load(&b.on) == 1) &&
        (!killed || own_thread_state((int) ist) == STATE_INTR)) {
        rtc_arm(&probe, rtc_now(&probe) + ALARM_DELTA_NS, 1);
        nap_ms(HAND_SETTLE_MS); /* its wait is claimed */
        for (int i = 0; killed && !claimed && i < HAND_POLLS; i++)
            if (!(claimed = own_thread_state((int) ist) == STATE_READY))
                nap_ms(1);
        /* Readied well before its guard could end the wait: the claim did. */
        claimed = claimed && (!killed || rtc_probe_mono_ns() - atomic_load(&u.waiting) <
                                             HAND_WAIT_NS / 2);
    }
    if (killed)
        (void) __thread_destroy((int) ist, -1, NULL);
    atomic_store(&b.stop, 1);
    if (blocked)
        (void) pthread_join(blocker, NULL);
    (void) pthread_join(ist, NULL);
    heir = guarded_wait(killed ? HAND_GUARD_NS : HAND_GUARD_NS / 5);
    rtc_reset(&probe);
    /* Still masked: a replay that also left a mark would wake this. */
    if (killed && heir == 0)
        again = guarded_wait(HAND_GUARD_NS / 5);
    if (u.id != -1) {
        (void) __interrupt_unmask(vector, u.id);
        (void) interrupt_detach(u.id); /* the heir's now */
    }
    if (atomic_load(&u.state) != 1 || (killed && atomic_load(&b.on) != 1) ||
        !claimed || atomic_load(&u.got) == killed ||
        heir != (killed ? 0 : ETIMEDOUT) || again != ETIMEDOUT) {
        fprintf(stderr,
                "irq-notify: FAIL unseen wake (%s): attach=%d blocker=%d "
                "claimed=%d ist got=%d heir wait=%d again=%d (want "
                "1/%d/1/%d/%s/ETIMEDOUT)\n",
                killed ? "killed before it ran" : "taken, then exited",
                atomic_load(&u.state), atomic_load(&b.on), claimed,
                atomic_load(&u.got), heir, again, killed ? 1 : 0, !killed,
                killed ? "0" : "ETIMEDOUT");
        return -1;
    }
    return 0;
}

static int test_unseen_wake(int vector)
{
    if (pin(1U << 3) != 0)
        return -1;
    for (int r = 0; r < UNSEEN_ROUNDS; r++)
        if (unseen_round(vector, 0) != 0 || unseen_round(vector, 1) != 0)
            return -1;
    printf("irq-notify: PASS unseen wake: %d rounds each, an interrupt the "
           "exiting IST took is not passed on and one it never saw is\n",
           UNSEEN_ROUNDS);
    return 0;
}

/* The interrupt an exiting IST has not taken to user mode is passed on only
 * when it came through a process-wide attachment, once. An IST holds two
 * attachments, to the RTC's vector and to a source nothing drives, and is
 * delivered interrupts of one of them (fire-ist, standing in for the dispatch
 * of either). In one order it is blocked, kept off its hart and then killed,
 * with the delivery's claim of its wait, and in the last case also with a
 * pending mark from a second delivery; in the other it naps, so the delivery
 * only marks it, and exits. Its heir, this thread, must then take exactly one
 * interrupt if that attachment is process-wide and none if it was the IST's
 * own. The IST exits only once the heir is seen in its wait, so a second
 * delivery would end a wait of its own. Where the attachment that woke the IST
 * and the one that marked it differ, the heir's interrupt is the process-wide
 * one's. Each case runs CLASS_ROUNDS times.
 */
#define CLASS_ROUNDS 20
/* The IST is killed in its wait, which must not time out before the fire. */
#define CLASS_IST_WAIT_NS 60000000000ULL

enum class_wake { CLASS_CLAIMED, CLASS_MARKED, CLASS_CLAIMED_AND_MARKED };

struct class_case {
    const char *name;
    enum class_wake wake;
    int fired;        /* the attachment delivered: 0 or 1, in attach order */
    int process_wide; /* the one that is process-wide */
    int marked;       /* CLAIMED_AND_MARKED: the one delivered second */
};

/* Releases the IST into its exit once thread heir waits for an interrupt. */
struct class_release {
    int heir;
    struct class_ist *c;
    struct unseen_blocker *b;
    int seen;
};

struct class_ist {
    int vector[2];
    unsigned flags[2];
    int id[2];
    bool blocks;         /* in interrupt_wait, else napping until go */
    atomic_int state;    /* 0 starting, 1 attached, -1 failed */
    atomic_int got;      /* its wait returned with an interrupt */
    _Atomic uint64_t go; /* monotonic ns to exit at; 0 not yet */
};

static void *class_ist_main(void *arg)
{
    struct class_ist *c = arg;

    if (pin(1U << 1) != 0 || thread_ctl(RTMUX_TCTL_IO, 0) == -1) {
        atomic_store(&c->state, -1);
        return NULL;
    }
    for (int i = 0; i < 2; i++)
        if ((c->id[i] = interrupt_attach_thread(c->vector[i], c->flags[i])) ==
            -1) {
            atomic_store(&c->state, -1);
            return NULL;
        }
    atomic_store(&c->state, 1);
    if (c->blocks) {
        if (guarded_wait(CLASS_IST_WAIT_NS) == 0)
            atomic_store(&c->got, 1);
    } else {
        while (!atomic_load(&c->go) ||
               rtc_probe_mono_ns() < atomic_load(&c->go))
            nap_ms(1);
    }
    return NULL; /* exits still attached */
}

static int fire_ist(int id)
{
    char pid[16], arg[16];

    snprintf(pid, sizeof pid, "%d", (int) getpid());
    snprintf(arg, sizeof arg, "%d", id);
    return inject_run("fire-ist", pid, arg);
}

/* Wait until thread tid of this process is in state. */
static int await_own_state(int tid, int state)
{
    for (int i = 0; i < HAND_POLLS; i++) {
        if (own_thread_state(tid) == state)
            return 1;
        nap_ms(1);
    }
    return 0;
}

static void *class_release_main(void *arg)
{
    struct class_release *r = arg;

    r->seen = pin(1U << 2) == 0 && await_own_state(r->heir, STATE_INTR);
    atomic_store(&r->c->go, 1);
    atomic_store(&r->b->stop, 1);
    return NULL;
}

static int class_round(int vector, const struct class_case *k)
{
    struct class_ist c = {.vector = {vector, PLIC_VECTOR_BASE + SPARE_IRQ},
                          .id = {-1, -1},
                          .blocks = k->wake != CLASS_MARKED};
    struct unseen_blocker b = {0};
    struct class_release r = {.heir = (int) pthread_self(), .c = &c, .b = &b};
    pthread_t ist, blocker, releaser;
    int ready_ok = 1, blocked = 0, released, heir, again = ETIMEDOUT;
    int want =
        k->fired == k->process_wide || (k->wake == CLASS_CLAIMED_AND_MARKED &&
                                        k->marked == k->process_wide)
            ? 0
            : ETIMEDOUT;

    c.flags[k->process_wide] = RTMUX_INTR_FLAGS_PROCESS;
    drain_pending();
    if (pthread_create(&ist, NULL, class_ist_main, &c) != 0)
        return -1;
    for (int i = 0; i < HAND_POLLS && !atomic_load(&c.state); i++)
        nap_ms(1);
    if (atomic_load(&c.state) != 1) {
        ready_ok = 0;
    } else if (c.blocks) {
        ready_ok = await_own_state((int) ist, STATE_INTR) &&
                   pthread_create(&blocker, NULL, unseen_blocker_main, &b) == 0;
        blocked = ready_ok;
        for (int i = 0; blocked && i < HAND_POLLS && !atomic_load(&b.on); i++)
            nap_ms(1);
        /* The claim readies the IST; the blocker keeps it off its hart. */
        ready_ok = ready_ok && atomic_load(&b.on) == 1 &&
                   own_thread_state((int) ist) == STATE_INTR &&
                   fire_ist(c.id[k->fired]) == 0 &&
                   await_own_state((int) ist, STATE_READY);
        if (ready_ok && k->wake == CLASS_CLAIMED_AND_MARKED)
            ready_ok = fire_ist(c.id[k->marked]) == 0;
    } else {
        ready_ok = fire_ist(c.id[k->fired]) == 0;
    }
    if (c.blocks)
        (void) __thread_destroy((int) ist, -1, NULL);
    released = pthread_create(&releaser, NULL, class_release_main, &r) == 0;
    heir = guarded_wait(HAND_GUARD_NS);
    if (released)
        (void) pthread_join(releaser, NULL);
    ready_ok = ready_ok && released && r.seen;
    atomic_store(&c.go, 1);
    atomic_store(&b.stop, 1);
    if (blocked)
        (void) pthread_join(blocker, NULL);
    (void) pthread_join(ist, NULL);
    /* The exit is over, so nothing can follow this wait's look. */
    again = guarded_wait(HAND_GUARD_NS / 5);
    if (c.id[k->process_wide] != -1)
        (void) interrupt_detach(c.id[k->process_wide]); /* the heir's now */
    if (!ready_ok || atomic_load(&c.got) || heir != want ||
        again != ETIMEDOUT) {
        fprintf(stderr,
                "irq-notify: FAIL interrupt class (%s): setup=%d ist got=%d "
                "heir wait=%d again=%d (want 1/0/%s/ETIMEDOUT)\n",
                k->name, ready_ok, atomic_load(&c.got), heir, again,
                want == 0 ? "0" : "ETIMEDOUT");
        return -1;
    }
    return 0;
}

static int test_intr_class(int vector)
{
    static const struct class_case cases[] = {
        {"woken by its own, attached second", CLASS_CLAIMED, 1, 0, 0},
        {"woken by the process-wide one, attached second", CLASS_CLAIMED, 1, 1,
         0},
        {"marked by its own", CLASS_MARKED, 0, 1, 0},
        {"marked by the process-wide one", CLASS_MARKED, 0, 0, 0},
        {"woken and marked", CLASS_CLAIMED_AND_MARKED, 0, 0, 0},
        {"woken by the process-wide one, marked by its own",
         CLASS_CLAIMED_AND_MARKED, 0, 0, 1},
        {"woken by its own, marked by the process-wide one",
         CLASS_CLAIMED_AND_MARKED, 1, 0, 0},
    };

    if (pin(1U << 3) != 0)
        return -1;
    rtc_reset(&probe);
    for (unsigned i = 0; i < sizeof cases / sizeof cases[0]; i++)
        for (int r = 0; r < CLASS_ROUNDS; r++)
            if (class_round(vector, &cases[i]) != 0) {
                fprintf(stderr, "irq-notify: FAIL interrupt class round %d\n",
                        r);
                return -1;
            }
    printf(
        "irq-notify: PASS interrupt class: %d rounds each, an exiting "
        "IST's heir takes one interrupt for a process-wide attachment's "
        "wake, mark or both, none for the IST's own\n",
        CLASS_ROUNDS);
    return 0;
}

/* The delivery of an exiting IST's interrupt to its heir meets the heir's own
 * take of the pending mark as that wait begins (take-race): the delivery marks
 * the heir, takes the mark back to claim the wait, loses the claim to the heir
 * and marks again, which the heir's take waits for. The interrupt must reach
 * the heir once. Run TAKE_RACE_ROUNDS times; a round whose IST reached its
 * delivery only after the heir had begun to wait, the interrupt arriving once
 * all the same, is run again, up to TAKE_RACE_MISSES in all.
 */
#define TAKE_RACE_ROUNDS 20
#define TAKE_RACE_MISSES 5

static int take_race_round(int vector, int *met)
{
    struct class_ist c = {.vector = {vector, PLIC_VECTOR_BASE + SPARE_IRQ},
                          .flags = {RTMUX_INTR_FLAGS_PROCESS, 0},
                          .id = {-1, -1}};
    char pid[16], tid[16];
    pthread_t ist;
    int armed = 0, heir = -1, again = -1;

    snprintf(pid, sizeof pid, "%d", (int) getpid());
    snprintf(tid, sizeof tid, "%d", (int) pthread_self());
    drain_pending();
    if (pthread_create(&ist, NULL, class_ist_main, &c) != 0)
        return -1;
    for (int i = 0; i < HAND_POLLS && !atomic_load(&c.state); i++)
        nap_ms(1);
    if (atomic_load(&c.state) == 1)
        armed =
            fire_ist(c.id[0]) == 0 && inject_run("take-race", pid, tid) == 0;
    atomic_store(&c.go, 1);
    if (armed) {
        nap_ms(20); /* the hand-over's delivery is held before its mark */
        heir = guarded_wait(HAND_GUARD_NS);
    }
    (void) pthread_join(ist, NULL);
    if (armed)
        again = guarded_wait(HAND_GUARD_NS / 5);
    *met = armed && inject_run("take-race-status", NULL, NULL) == 0;
    if (c.id[0] != -1)
        (void) interrupt_detach(c.id[0]);
    if (armed && !*met && heir == 0 && again == ETIMEDOUT)
        return 1;
    if (!*met || heir != 0 || again != ETIMEDOUT) {
        fprintf(stderr,
                "irq-notify: FAIL take race: armed=%d met=%d heir wait=%d "
                "again=%d (want 1/1/0/ETIMEDOUT)\n",
                armed, *met, heir, again);
        return -1;
    }
    return 0;
}

static int test_take_race(int vector)
{
    int met = 0;

    if (pin(1U << 3) != 0)
        return -1;
    rtc_reset(&probe);
    for (int r = 0, missed = 0; r < TAKE_RACE_ROUNDS;) {
        int rc = take_race_round(vector, &met);

        if (rc == 1 && ++missed <= TAKE_RACE_MISSES)
            continue;
        if (rc != 0) {
            fprintf(stderr, "irq-notify: FAIL take race round %d (%d missed)\n",
                    r, missed);
            return -1;
        }
        r++;
    }
    printf(
        "irq-notify: PASS take race: %d rounds, an interrupt passed on as "
        "the heir took its mark reached it once\n",
        TAKE_RACE_ROUNDS);
    return 0;
}

/* --dead-heir-child=VECTOR: the child of test_dead_heir(). No libc system
 * thread; the main thread M (slot 0) attaches nothing and exits joinable, so it
 * stays in the thread vector as a dead thread no one joins. Thread A attaches a
 * quiet process-wide event to vector; thread L, once M is gone, has the
 * kernel count the threads the heir pick passes over, lets A exit and joins it,
 * and checks the attachment passed over the dead M to itself. Exit status 0
 * for that, 4 when it names another thread, 5 when it is gone, 6 when the pick
 * passed over no thread, 2 for a fixture failure.
 */
struct dead_heir {
    int vector;
    pthread_t main, a;
    atomic_int attached; /* 1 once A is attached, -1 on a failure */
    atomic_int go;       /* A exits */
};

static void *dead_heir_a(void *arg)
{
    struct dead_heir *d = arg;

    atomic_store(&d->attached,
                 attach_quiet(d->vector, RTMUX_INTR_FLAGS_PROCESS) == 0 ? 1
                                                                       : -1);
    while (!atomic_load(&d->go))
        nap_ms(1);
    return NULL; /* exits with the attachment still live */
}

static void *dead_heir_l(void *arg)
{
    struct dead_heir *d = arg;
    struct sched_param sp;
    char pid[16];
    int tid, passed, i;

    snprintf(pid, sizeof pid, "%d", (int) getpid());
    for (i = 0; i < HAND_POLLS && !atomic_load(&d->attached); i++)
        nap_ms(1);
    for (; i < HAND_POLLS && (__sched_get(0, (int) d->main, &sp) != -1 ||
                              errno != ESRCH);
         i++)
        nap_ms(1);
    if (atomic_load(&d->attached) != 1 || i == HAND_POLLS ||
        inject_run("irq-heir-arm", pid, NULL) != 0)
        _exit(2);
    atomic_store(&d->go, 1);
    if (pthread_join(d->a, NULL) != 0)
        _exit(2);
    tid = proc_irq_tid(getpid());
    passed = inject_run("irq-heir-passed", pid, "1") == 0;
    printf("irq-notify: dead heir: attachment on tid %d (want %d, main %d), "
           "dead thread passed over %d\n",
           tid, (int) pthread_self(), (int) d->main, passed);
    (void) fflush(stdout);
    _exit(tid < 0 ? 2 : tid == 0 ? 5 : tid != (int) pthread_self() ? 4
          : !passed                                              ? 6
                                                                 : 0);
}

static int dead_heir_child(int vector)
{
    static struct dead_heir d;
    struct sched_param sp;
    pthread_t l;
    int gone = 0;

    d.vector = vector;
    d.main = pthread_self();
    if (__thread_destroy(2, -1, NULL) == -1)
        return 2;
    for (int i = 0; i < HAND_POLLS && !gone; i++) {
        gone = __sched_get(0, 2, &sp) == -1 && errno == ESRCH;
        if (!gone)
            nap_ms(1);
    }
    if (!gone || pthread_create(&d.a, NULL, dead_heir_a, &d) != 0 ||
        pthread_create(&l, NULL, dead_heir_l, &d) != 0)
        return 2;
    for (int i = 0; i < HAND_POLLS && !atomic_load(&d.attached); i++)
        nap_ms(1);
    pthread_exit(NULL); /* joinable: stays a dead thread in slot 0 */
}

/* A process-wide attachment whose thread exits passes to a live thread, never
 * to one that has exited: the child's exited main thread, first in its thread
 * vector, is passed over (the kernel counts it) for the live thread after it.
 * DEAD_HEIR_ROUNDS children, each must pass.
 */
#define DEAD_HEIR_ROUNDS 20

static int test_dead_heir(void)
{
    char arg[40];
    char *argv[] = {"irq-notify", arg, NULL};
    int st = -1, round, rc;
    pid_t pid = -1;

    snprintf(arg, sizeof arg, "--dead-heir-child=%d",
             PLIC_VECTOR_BASE + SPARE_IRQ);
    for (round = 0; round < DEAD_HEIR_ROUNDS; round++) {
        st = -1;
        if ((rc = posix_spawn(&pid, "/bin/irq-notify", NULL, NULL, argv,
                              NULL))) {
            fprintf(stderr, "irq-notify: FAIL dead heir: spawn: %s\n",
                    strerror(rc));
            return -1;
        }
        if (reap_within(pid, &st, 10000) != pid) {
            (void) kill(pid, SIGKILL);
            (void) reap_within(pid, &st, 5000);
            st = -1;
        }
        if (st == -1 || !WIFEXITED(st) || WEXITSTATUS(st) != 0)
            break;
    }
    if (round < DEAD_HEIR_ROUNDS) {
        fprintf(stderr,
                "irq-notify: FAIL dead heir round %d: child status %#x (want "
                "0; 4 the attachment passed to another thread, 5 it was "
                "released, 6 no dead thread passed over, 2 fixture)\n",
                round, st);
        return -1;
    }
    printf("irq-notify: PASS dead heir: %d of %d attachments passed over an "
           "exited thread to a live one\n",
           DEAD_HEIR_ROUNDS, DEAD_HEIR_ROUNDS);
    return 0;
}

static int judge(const struct path_result *chan,
                 const struct path_result *ist)
{
    unsigned ok = chan->counts[RTC_OUTCOME_OK] + ist->counts[RTC_OUTCOME_OK];
    unsigned early =
        chan->counts[RTC_OUTCOME_EARLY] + ist->counts[RTC_OUTCOME_EARLY];
    unsigned tmo =
        chan->counts[RTC_OUTCOME_TIMEOUT] + ist->counts[RTC_OUTCOME_TIMEOUT];

    printf("irq-notify: outcomes ok=%u early=%u timeout=%u attempts=%u "
           "suppress_one=%d\n",
           ok, early, tmo, probe.attempts, suppress_one);
    printf("irq-notify: unmasked wakes chan=%u/%u ist=%u/%u\n",
           chan->unmasked_wakes, LAT_ITERS - chan->counts[RTC_OUTCOME_TIMEOUT],
           ist->unmasked_wakes, LAT_ITERS - ist->counts[RTC_OUTCOME_TIMEOUT]);
    if (hold_dispatch) {
        printf("irq-notify: hold-dispatch holds=%u released=%u\n", holds,
               holds_released);
        if (!holds || holds_released != holds) {
            printf("irq-notify: FAIL hold-dispatch: %u of %u holds not ended "
                   "on the receiver's release\n",
                   holds - holds_released, holds);
            return -1;
        }
    }
    if (chan->unmasked_wakes || ist->unmasked_wakes) {
        printf("irq-notify: FAIL %u wakes ran before the dispatch masked the "
               "level (expected 0)\n",
               chan->unmasked_wakes + ist->unmasked_wakes);
        return -1;
    }
    if (ok + early + tmo != probe.attempts ||
        probe.attempts != 2 * LAT_ITERS) {
        printf("irq-notify: FAIL outcome accounting: %u+%u+%u != %u attempts\n",
               ok, early, tmo, probe.attempts);
        return -1;
    }
    if (!suppress_one) {
        if (early || tmo) {
            printf("irq-notify: FAIL early=%u timeout=%u (expected 0 and 0)\n",
                   early, tmo);
            return -1;
        }
        return 0;
    }
    if (early || tmo != 1 || suppress_timeouts != 1 ||
        suppress_window_ok != 1 || ok != probe.attempts - 1) {
        printf("irq-notify: FAIL suppress-one: ok=%u early=%u timeout=%u "
               "suppressed_timeouts=%u in_window=%u elapsed_ns=%llu "
               "(expected exactly one timeout, on the suppressed attempt, "
               "%llu-%llu ns after arm)\n",
               ok, early, tmo, suppress_timeouts, suppress_window_ok,
               (unsigned long long) suppress_elapsed_ns,
               (unsigned long long) RTC_PROBE_SUPPRESS_MIN_NS,
               (unsigned long long) RTC_PROBE_SUPPRESS_MAX_NS);
        return -1;
    }
    printf("irq-notify: suppress-one timeout=1 elapsed_ns=%llu window=[%llu,%llu]\n",
           (unsigned long long) suppress_elapsed_ns,
           (unsigned long long) RTC_PROBE_SUPPRESS_MIN_NS,
           (unsigned long long) RTC_PROBE_SUPPRESS_MAX_NS);
    return 0;
}

int main(int argc, char **argv)
{
    unsigned long phys = 0;
    int irq = -1, vector;
    uint64_t seed = 0, chan_p50, chan_max, ist_p50, ist_max;
    static struct path_result chan, ist;
    volatile unsigned char *rtc;
    struct sched_param sp = {.sched_priority = IRQ_PRIORITY};

    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--suppress-one")) {
            suppress_one = 1;
        } else if (!strcmp(argv[i], "--hold-dispatch")) {
            hold_dispatch = 1;
        } else if (!strncmp(argv[i], "--hold-attach=", 14)) {
            return hold_attach(atoi(argv[i] + 14));
        } else if (!strncmp(argv[i], "--churn-attach=", 15)) {
            return churn_attach(argv[i] + 15);
        } else if (!strncmp(argv[i], "--reply-attach=", 15)) {
            return reply_attach(argv[i] + 15);
        } else if (!strncmp(argv[i], "--exec-attach=", 14)) {
            return exec_attach(atoi(argv[i] + 14));
        } else if (!strncmp(argv[i], "--dead-heir-child=", 18)) {
            return dead_heir_child(atoi(argv[i] + 18));
        } else if (!strcmp(argv[i], "--exec-check")) {
            return exec_check();
        } else if (!strncmp(argv[i], "--seed=", 7)) {
            seed = strtoull(argv[i] + 7, NULL, 0);
        } else {
            fprintf(stderr, "irq-notify: usage: irq-notify [--suppress-one] "
                            "[--hold-dispatch] [--seed=N]\n");
            return 1;
        }
    }
    /* A suppressed attempt takes no dispatch, so a hold armed for it would be
     * left for a later one.
     */
    if (suppress_one && hold_dispatch) {
        fprintf(stderr, "irq-notify: --suppress-one and --hold-dispatch "
                        "cannot be combined\n");
        return 1;
    }

    /* Run at a realtime priority so the wake-latency measurement is not
     * polluted by scheduling delay behind other threads (rt-latency and
     * timer-jitter do the same), and so an earlier stage's leftover threads
     * cannot starve this probe when it runs inside the rt-check sequence.
     */
    if (__sched_set(0, 0, SCHED_FIFO, &sp) == -1) {
        fprintf(stderr, "irq-notify: __sched_set: %s\n", strerror(errno));
        return 1;
    }
    if (thread_ctl(RTMUX_TCTL_IO, 0) == -1) {
        fprintf(stderr, "irq-notify: thread_ctl IO: %s\n", strerror(errno));
        return 1;
    }
    if (rtc_delegate(&phys, &irq) != EOK || phys == 0 || irq < 0) {
        fprintf(stderr, "irq-notify: no delegated goldfish-rtc MMIO\n");
        return 1;
    }
    vector = PLIC_VECTOR_BASE + irq;

    rtc = mmap(0, 0x1000, PROT_READ | PROT_WRITE | PROT_NOCACHE,
               MAP_PHYS | MAP_SHARED, NOFD, (off_t) phys);
    if (rtc == MAP_FAILED) {
        fprintf(stderr, "irq-notify: mmap RTC: %s\n", strerror(errno));
        return 1;
    }
    rtc_probe_init(&probe, rtc, seed, "irq-notify");
    if (suppress_one) {
        /* One of the 2 * LAT_ITERS latency attempts, chosen by the seed, so
         * either wait path can be the one that must hit its deadline.
         */
        suppress_at = (int) (rtc_probe_next(&probe) % (2 * LAT_ITERS));
        printf("irq-notify: suppress-one attempt=%d\n", suppress_at);
    }
    rtc_reset(&probe);

    if (test_channel_priority(vector, &chan) != 0)
        return 1;
    if (test_dedicated(vector, &ist) != 0)
        return 1;
    if (judge(&chan, &ist) != 0)
        return 1;
    if (hold_dispatch) {
        /* Each runs even after another failed, so one run shows them all. */
        int gaps = 0;

        gaps |= test_heir_wake(vector);
        gaps |= test_claim_last_detach(vector);
        gaps |= test_claim_attach_swap(vector);
        gaps |= test_heir_mark(vector);
        gaps |= test_unseen_wake(vector);
        gaps |= test_intr_class(vector);
        gaps |= test_take_race(vector);
        gaps |= test_dead_heir();
        if (gaps)
            return 1;
    }
    /* The ist-exit rounds are an unrelated lifecycle check; keep the suppress
     * and hold runs to what they exist to prove.
     */
    if (!suppress_one && !hold_dispatch) {
        if (test_ist_exit(vector) != 0)
            return 1;
        /* Thread attachment pins this thread, so run these after the latency
         * tests.
         */
        if (test_attach_unknown_flags(vector) != 0 ||
            test_attach_event_kinds(vector) != 0 ||
            test_attach_exclusive(vector) != 0)
            return 1;
        /* Each runs even after another failed, so one run shows them all. */
        int gaps = 0;

        gaps |= test_attach_limit(vector);
        gaps |= test_mask_ownership(vector);
        gaps |= test_hook_vector();
        gaps |= test_exec_detach(vector);
        gaps |= test_reply_exit(vector); /* last: a leak stays on vector */
        if (gaps)
            return 1;
    }

    rtc_probe_stats(chan.lat, chan.nok, &chan_p50, &chan_max);
    rtc_probe_stats(ist.lat, ist.nok, &ist_p50, &ist_max);
    printf("irq-notify: rtc phys=%#lx irq=%d vector=%d iters=%d seed=%llu "
           "chan_ok=%u chan_p50_ns=%llu chan_max_ns=%llu ist_ok=%u "
           "ist_p50_ns=%llu ist_max_ns=%llu\n",
           phys, irq, vector, LAT_ITERS, (unsigned long long) probe.seed,
           chan.nok, (unsigned long long) chan_p50,
           (unsigned long long) chan_max, ist.nok,
           (unsigned long long) ist_p50, (unsigned long long) ist_max);
    printf("irq-notify: PASS unified channel-routed IRQ works, priority order "
           "honored, both paths measured\n");
    return 0;
}
