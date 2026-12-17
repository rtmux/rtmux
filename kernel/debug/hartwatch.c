/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * Per-hart neighbour watchdog (CONFIG_STALL_DETECTOR).
 *
 * The heartbeat stall detector goes blind if the boot hart wedges. Here every
 * hart watches the next online hart: each timer interrupt bumps its
 * pc_timer_progress, and the watcher names a neighbour whose counter has not
 * moved for HARTWATCH_TIMEOUT_SEC. An idle hart still wakes every
 * IDLE_MAX_SLEEP_NS, so a silent hart is spinning with interrupts off or dead.
 *
 * Shared-state invariant:
 *   - pc_timer_progress: single writer (owner hart), relaxed readers.
 *   - hw_seen/hw_stamp/hw_latched[t]: written by t's watcher; if two watchers
 *     briefly overlap the latch is an atomic exchange, so one reports.
 *   - Nothing takes a lock or waits on another hart: kprintf_emergency() gives
 *     up on the console lock after bounded tries (the stalled hart may own it).
 * One report per silent episode; the latch re-arms when the counter moves.
 */

#include <core/globals.h>
#include <stdatomic.h>

#ifdef CONFIG_STALL_DETECTOR

/* Silence that names a hart, in seconds of rdtime. */
#define HARTWATCH_TIMEOUT_SEC 2U

/* Poll period: keeps the common timer tick to one rdtime read and a compare,
 * which bounds the preempt-latency cost of the option.
 */
#define HARTWATCH_POLL_MS 50U

/* Console-lock tries before the report is written without the lock. */
#define HARTWATCH_LOCK_RETRIES 20000U

/* Per-watcher poll deadline, one cache line per hart, touched only by it. */
static struct {
    uint64_t next;
} __attribute__((aligned(64))) hw_poll[CONFIG_PROCESSORS_MAX];

/* Indexed by the watched hart ID. */
static _Atomic unsigned long hw_seen[CONFIG_PROCESSORS_MAX]; /* progress seen */
static _Atomic uint64_t hw_stamp[CONFIG_PROCESSORS_MAX]; /* rdtime of that */
static atomic_bool hw_latched[CONFIG_PROCESSORS_MAX];    /* reported */

/* Name a silent hart. The target's active thread is read inside an RCU-sched
 * section, which keeps the thread and its process from being freed under us.
 */
static void hartwatch_report(unsigned target, uint64_t stamp, uint64_t now)
{
    uint64_t cps = qtimeptr->cycles_per_sec;
    int tid = -1;
    int pid = -1;
    thread_t *thp;

    rcu_read_lock(&tthread_rcu);
    rcu_read_lock(&process_rcu);
    thp = get_active_thread(target);
    if (thp) {
        tid = (int) thp->tid;
        if (thp->process)
            pid = thp->process->pid;
    }
    rcu_read_unlock(&process_rcu);
    rcu_read_unlock(&tthread_rcu);

    kprintf_emergency(
        HARTWATCH_LOCK_RETRIES,
        "hartwatch: hart %u silent for %lu ms, last timer progress "
        "at t=%lu ms, active pid=%d tid=%d\n",
        target, (unsigned long) ((now - stamp) * 1000 / cps),
        (unsigned long) (stamp * 1000 / cps), pid, tid);
}

/* Check this hart's neighbour; from every hart's timer trap, SIE off. */
void hartwatch_tick(void)
{
    unsigned n = num_processors;
    unsigned self = get_cpunum();
    unsigned si = 0;
    unsigned target = ~0U;
    unsigned long cur;
    uint64_t now, stamp;

    now = r_time();
    if (now < hw_poll[self].next)
        return;
    hw_poll[self].next =
        now + qtimeptr->cycles_per_sec / 1000 * HARTWATCH_POLL_MS;

    /* Flush a report parked behind a busy console lock. */
    kprintf_flush_parked(HARTWATCH_LOCK_RETRIES);
    uint64_t online = cpu_online_snapshot();
    if (n < 2 || !cpu_in_mask(online, self))
        return;
    si = self;
    if (si >= n)
        return;
    for (unsigned k = 1; k < n; k++) {
        unsigned cpu = (si + k) % n;
        if (cpu_in_mask(online, cpu)) {
            target = cpu;
            break;
        }
    }
    if (target == ~0U)
        return;

    cur = atomic_load_explicit(&pcpu_array[target].pc_timer_progress,
                               memory_order_relaxed);
    stamp = atomic_load_explicit(&hw_stamp[target], memory_order_relaxed);
    if (!stamp ||
        cur != atomic_load_explicit(&hw_seen[target], memory_order_relaxed)) {
        /* First look, or the hart moved: restart its window and re-arm. */
        atomic_store_explicit(&hw_seen[target], cur, memory_order_relaxed);
        atomic_store_explicit(&hw_stamp[target], now ? now : 1,
                              memory_order_relaxed);
        atomic_store_explicit(&hw_latched[target], false, memory_order_relaxed);
        return;
    }

    if (now - stamp <
        (uint64_t) HARTWATCH_TIMEOUT_SEC * qtimeptr->cycles_per_sec)
        return;
    if (atomic_exchange_explicit(&hw_latched[target], true,
                                 memory_order_relaxed))
        return;
    hartwatch_report(target, stamp, now);
}

#endif /* CONFIG_STALL_DETECTOR */
