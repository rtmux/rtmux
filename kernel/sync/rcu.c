/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <core/globals.h>
#include <sys/calls.h>
#include <trace/events.h>
#include "rcu.h"

static volatile rcu_epoch_t rcu_sched_epoch = RCU_EPOCH_INIT;

rcu_t process_rcu = RCU_INITIALIZER("process_rcu");
rcu_t tthread_rcu = RCU_INITIALIZER("tthread_rcu");
rcu_t connobj_rcu = RCU_INITIALIZER("connobj_rcu");

/* Records rcu_sched_defer queued, mostly newest first: a chain that
 * rcu_sched_abandon gives back goes in front of records queued meanwhile, and
 * nothing relies on the order. A push (of one record or of such a chain) races
 * only another push or the take of a grace-period wait, which takes the list
 * whole, so no lock is needed.
 */
static struct rcu_head *rcu_sched_deferred;

void rcu_sched_defer(struct rcu_head *head, void (*fn)(struct rcu_head *))
{
    struct rcu_head *first =
        __atomic_load_n(&rcu_sched_deferred, __ATOMIC_RELAXED);

    head->free = fn;
    do {
        head->next = first;
    } while (!__atomic_compare_exchange_n(&rcu_sched_deferred, &first, head, 1,
                                          __ATOMIC_RELEASE, __ATOMIC_RELAXED));
}

/* Take every record queued so far, or NULL; the relaxed load spares the
 * exchange when there is none, the common case.
 */
static struct rcu_head *rcu_sched_deferred_take(void)
{
    if (!__atomic_load_n(&rcu_sched_deferred, __ATOMIC_RELAXED))
        return NULL;
    return __atomic_exchange_n(&rcu_sched_deferred, NULL, __ATOMIC_ACQ_REL);
}

static void rcu_sched_deferred_run(struct rcu_head *head)
{
    while (head) {
        struct rcu_head *next = head->next;

        head->free(head);
        head = next;
    }
}

unsigned rcu_sched_run(struct rcu_head **list, unsigned max)
{
    unsigned n = 0;

    while (n < max && *list) {
        struct rcu_head *head = *list;

        *list = head->next;
        head->free(head);
        n++;
    }
    return n;
}

void rcu_sched_quiescent(void)
{
    unsigned cpu = get_cpunum();
    rcu_epoch_t epoch = __atomic_load_n(&rcu_sched_epoch, __ATOMIC_RELAXED);

    if (__atomic_load_n(&pcpu_array[cpu].pc_rcu_qs, __ATOMIC_RELAXED) == epoch)
        return;
    __atomic_store_n(&pcpu_array[cpu].pc_rcu_qs, epoch, __ATOMIC_RELEASE);
    __asm__ volatile("" ::: "memory");
}

rcu_epoch_t rcu_sched_advance(void)
{
    rcu_epoch_t old;

    old = (rcu_epoch_t) atomic_add_value((volatile unsigned *) &rcu_sched_epoch,
                                         RCU_EPOCH_INCR);
    return old + RCU_EPOCH_INCR;
}

static void rcu_sched_busy_add(struct rcu_sched_busy *detail, int syscall)
{
    if (!detail)
        return;

    if (syscall == IN_KCALL_PHASE_NONE) {
        detail->unstamped++;
        return;
    }
    if (syscall == IN_KCALL_PHASE_DISPATCH) {
        detail->dispatch++;
        return;
    }
    if (syscall == IN_KCALL_PHASE_TIMER) {
        detail->timer++;
        return;
    }
    if (syscall == IN_KCALL_PHASE_FAULT) {
        detail->fault++;
        return;
    }
    if (syscall == IN_KCALL_PHASE_PRIV) {
        detail->priv++;
        return;
    }
    if (syscall == IN_KCALL_PHASE_HEARTBEAT) {
        detail->heartbeat++;
        return;
    }
    if (syscall == IN_KCALL_PHASE_PRIV_SYSTEM) {
        detail->priv_system++;
        return;
    }
    if (syscall == IN_KCALL_PHASE_PRIV_VM) {
        detail->priv_vm++;
        return;
    }
    if (syscall == IN_KCALL_PHASE_PRIV_IPC) {
        detail->priv_ipc++;
        return;
    }
    if (syscall == IN_KCALL_PHASE_PRIV_PROCESS) {
        detail->priv_process++;
        return;
    }
    if (syscall == IN_KCALL_PHASE_PRIV_THREAD) {
        detail->priv_thread++;
        return;
    }
    if (syscall == IN_KCALL_PHASE_PRIV_PA) {
        detail->priv_pa++;
        return;
    }
    if (syscall == IN_KCALL_PHASE_PRIV_PA_ALLOC) {
        detail->priv_pa_alloc++;
        return;
    }
    if (syscall == IN_KCALL_PHASE_PRIV_PA_FREE) {
        detail->priv_pa_free++;
        return;
    }
    if (syscall == IN_KCALL_PHASE_PRIV_PA_ZERO) {
        detail->priv_pa_zero++;
        return;
    }
    if (syscall == IN_KCALL_PHASE_PRIV_PA_INFO) {
        detail->priv_pa_info++;
        return;
    }
    if (syscall == IN_KCALL_PHASE_PRIV_PA_XLAT) {
        detail->priv_pa_xlat++;
        return;
    }
    if (syscall == IN_KCALL_PHASE_PRIV_PA_PQ) {
        detail->priv_pa_pq++;
        return;
    }
    syscall = _TRACE_GETSYSCALL(syscall);
    if (syscall == __KSYS_PRIV) {
        detail->priv++;
    } else if (syscall >= __KSYS_THREAD_CREATE &&
               syscall <= __KSYS_THREAD_CTL) {
        detail->thread++;
    } else if (ksys_call_is_msg(syscall)) {
        detail->msg++;
    } else if (syscall >= __KSYS_NOP && syscall <= __KSYS_SYS_SPARE1) {
        detail->sys++;
    } else if (syscall >= __KSYS_CHANNEL_CREATE &&
               syscall <= __KSYS_CHANNEL_SPARE1) {
        detail->channel++;
    } else if (syscall >= __KSYS_CONNECT_ATTACH &&
               syscall <= __KSYS_CONNECT_SPARE2) {
        detail->connect++;
    } else if (syscall >= __KSYS_INTERRUPT_ATTACH_THREAD &&
               syscall <= __KSYS_INTERRUPT_SPARE4) {
        detail->interrupt++;
    } else if ((syscall >= __KSYS_SYNC_CREATE &&
                syscall <= __KSYS_SYNC_MUTEX_REVIVE) ||
               syscall == __KSYS_SYNC_MUTEX_TRYLOCK) {
        detail->sync++;
    } else if (syscall >= __KSYS_SCHED_GET && syscall <= __KSYS_SCHED_INFO) {
        detail->sched++;
    } else if ((syscall >= __KSYS_CLOCK_TIME && syscall <= __KSYS_CLOCK_ID) ||
               (syscall >= __KSYS_TIMER_CREATE &&
                syscall <= __KSYS_TIMER_TIMEOUT)) {
        detail->time++;
    } else {
        detail->other++;
    }
}

static void rcu_sched_busy_add_peer(struct rcu_sched_busy *detail, unsigned cpu)
{
    struct thread_entry *cur;

    if (!detail)
        return;
    cur = __atomic_load_n(&pcpu_array[cpu].pc_curthread, __ATOMIC_ACQUIRE);
    if (cur == pcpu_array[cpu].pc_idle_thp) {
        detail->idle++;
        return;
    }
    rcu_sched_busy_add(
        detail, __atomic_load_n(&pcpu_array[cpu].pc_syscall, __ATOMIC_ACQUIRE));
}

/* Whether cpu may be inside an RCU-sched read section: in a kernel call, or in
 * a section rcu_sched_reader_enter opened outside one (an interrupt dispatch).
 * A hart with neither is quiescent. A nonzero depth needs no ordering; a zero
 * one is confirmed with acquire loads, so whatever the caller frees after
 * seeing it is ordered behind the section's reads.
 */
static bool rcu_sched_hart_reading(unsigned cpu)
{
    unsigned depth = __atomic_load_n(&in_kcall[cpu], __ATOMIC_RELAXED);

    if (depth == 0 && __atomic_load_n(&in_kcall[cpu], __ATOMIC_ACQUIRE) == 0 &&
        __atomic_load_n(&pcpu_array[cpu].pc_rcu_reader, __ATOMIC_ACQUIRE) == 0)
        return false;
    return true;
}

static unsigned rcu_sched_busy_peers(struct rcu_sched_busy *detail)
{
    unsigned self = get_cpunum();
    unsigned peers = 0;
    uint64_t online = cpu_online_snapshot();

    for (int i = 0; i < (int) num_processors; i++) {
        unsigned cpu = (unsigned) i;

        if (cpu == self)
            continue;
        if (!rcu_sched_hart_reading(cpu))
            continue;
        if (__atomic_load_n(&pcpu_array[cpu].pc_rcu_waiting,
                            __ATOMIC_ACQUIRE) != 0)
            continue;
        if (!cpu_in_mask(online, cpu))
            continue;
        peers++;
        rcu_sched_busy_add_peer(detail, cpu);
    }
    if (detail)
        detail->peers = peers;
    return peers;
}

/* The online harts other than the caller's: those a grace period starting now
 * must see pass a quiescent state.
 */
static uint64_t rcu_sched_peer_mask(void)
{
    uint64_t online = cpu_online_snapshot();
    unsigned self = get_cpunum();
    uint64_t pending = 0;

    for (int i = 0; i < (int) num_processors; i++) {
        unsigned cpu = (unsigned) i;

        if (cpu == self || !cpu_in_mask(online, cpu))
            continue;
        pending |= 1ULL << cpu;
    }
    return pending;
}

/* One look at every hart still in pending, for a grace period whose goal is
 * goal: returns those not yet seen quiescent. A hart is done once it is waiting
 * in a synchronize itself, offline, outside any read section, or past a
 * quiescent state at goal. With noted, each hart the wait is still held by is
 * counted once (inject_note_rcu_wait).
 *
 * Every hart still pending is looked at on each pass, rather than one waited
 * out before the next: a hart that only waits behind another (an interrupt
 * dispatch spinning on a lock a stalled kernel call holds) then does not hide
 * the one it waits for.
 */
static uint64_t rcu_sched_scan(rcu_epoch_t goal,
                               uint64_t pending,
                               uint64_t *noted)
{
    for (int i = 0; i < (int) num_processors; i++) {
        unsigned cpu = (unsigned) i;

        if (!(pending & (1ULL << cpu)))
            continue;
        if (__atomic_load_n(&pcpu_array[cpu].pc_rcu_waiting,
                            __ATOMIC_RELAXED) != 0 &&
            __atomic_load_n(&pcpu_array[cpu].pc_rcu_waiting,
                            __ATOMIC_ACQUIRE) != 0) {
            pending &= ~(1ULL << cpu);
            continue;
        }
        if (!cpu_online(cpu) || !rcu_sched_hart_reading(cpu)) {
            pending &= ~(1ULL << cpu);
            continue;
        }
        if (RCU_EPOCH_GEQ(
                __atomic_load_n(&pcpu_array[cpu].pc_rcu_qs, __ATOMIC_RELAXED),
                goal) &&
            RCU_EPOCH_GEQ(
                __atomic_load_n(&pcpu_array[cpu].pc_rcu_qs, __ATOMIC_ACQUIRE),
                goal)) {
            pending &= ~(1ULL << cpu);
            continue;
        }
        if (noted && !(*noted & (1ULL << cpu)) && inject_note_rcu_wait(cpu))
            *noted |= 1ULL << cpu;
    }
    return pending;
}

void rcu_sched_wait(rcu_epoch_t goal)
{
    uint64_t pending = rcu_sched_peer_mask();
    uint64_t noted = 0; /* harts inject_note_rcu_wait() has counted */

    while ((pending = rcu_sched_scan(goal, pending, &noted))) {
        cpu_relax();
    }
    cpu_smp_mb();
}

bool rcu_sched_try_synchronize(uint64_t budget_ns, struct rcu_sched_grace *gp)
{
    uint64_t noted = 0;
    uint64_t end;

#ifdef CONFIG_LOCK_DEBUG
    if (lock_debug_held_depth() != 0) {
        kprintf(
            "RCU-sched: rcu_sched_try_synchronize while holding a "
            "kspinlock\n");
        crash();
    }
#endif
    gp->deferred = rcu_sched_deferred_take();

    /* Enrolled while it waits, as rcu_sched_synchronize is: a synchronize on
     * another hart need not wait for this one meanwhile.
     */
    __atomic_store_n(&pcpu_array[get_cpunum()].pc_rcu_waiting, 1,
                     __ATOMIC_RELEASE);
    cpu_smp_mb();
    gp->goal = rcu_sched_advance();
    gp->pending = rcu_sched_peer_mask();
    end = arch_timer_now_ns(qtimeptr) + budget_ns;
    while ((gp->pending = rcu_sched_scan(gp->goal, gp->pending, &noted)) &&
           arch_timer_now_ns(qtimeptr) < end) {
        cpu_relax();
    }
    __atomic_store_n(&pcpu_array[get_cpunum()].pc_rcu_waiting, 0,
                     __ATOMIC_RELEASE);
    if (gp->pending)
        return false;
    return rcu_sched_poll(gp);
}

void rcu_sched_abandon(struct rcu_sched_grace *gp)
{
    struct rcu_head *first = gp->deferred, *last = first, *head;

    if (!first)
        return;
    gp->deferred = NULL;
    while (last->next)
        last = last->next;

    /* Pushed back whole, as rcu_sched_defer pushes one record. */
    head = __atomic_load_n(&rcu_sched_deferred, __ATOMIC_RELAXED);
    do {
        last->next = head;
    } while (!__atomic_compare_exchange_n(&rcu_sched_deferred, &head, first, 1,
                                          __ATOMIC_RELEASE, __ATOMIC_RELAXED));
}

void rcu_sched_finish(struct rcu_sched_grace *gp)
{
    uint64_t noted = 0;

#ifdef CONFIG_LOCK_DEBUG
    if (lock_debug_held_depth() != 0) {
        kprintf("RCU-sched: rcu_sched_finish while holding a kspinlock\n");
        crash();
    }
#endif

    /* Enrolled while it waits, as in rcu_sched_synchronize, so that a hart
     * waiting for this one meanwhile does not wait for it in turn.
     */
    __atomic_store_n(&pcpu_array[get_cpunum()].pc_rcu_waiting, 1,
                     __ATOMIC_RELEASE);
    cpu_smp_mb();
    while ((gp->pending = rcu_sched_scan(gp->goal, gp->pending, &noted)))
        cpu_relax();
    __atomic_store_n(&pcpu_array[get_cpunum()].pc_rcu_waiting, 0,
                     __ATOMIC_RELEASE);
    (void) rcu_sched_poll(gp);
}

bool rcu_sched_poll(struct rcu_sched_grace *gp)
{
    struct rcu_head *deferred;

    if (gp->pending &&
        (gp->pending = rcu_sched_scan(gp->goal, gp->pending, NULL)))
        return false;
    cpu_smp_mb();
    deferred = gp->deferred;
    gp->deferred = NULL;
    rcu_sched_deferred_run(deferred);
    return true;
}

int rcu_sched_synchronize_detail(struct rcu_sched_busy *busy)
{
    struct rcu_head *deferred;
    unsigned busy_peers;
    uint64_t t0 = 0;
    uint64_t t1 = 0;
    uint64_t t2 = 0;
    uint64_t t3 = 0;

    if (busy)
        *busy = (struct rcu_sched_busy) {0};
#ifdef CONFIG_LOCK_DEBUG
    if (lock_debug_held_depth() != 0) {
        kprintf("RCU-sched: rcu_sched_synchronize while holding a kspinlock\n");
        crash();
    }
#endif
    if (busy)
        t0 = cpu_clock_ticks();

    /* Memory deferred before now (rcu_sched_defer): a reader that could still
     * see it began before it was unpublished, so the wait below covers it, and
     * it is freed after, like the objects the caller frees.
     */
    deferred = rcu_sched_deferred_take();
    /* Publish local enrollment before any skip/advance decision. */
    __atomic_store_n(&pcpu_array[get_cpunum()].pc_rcu_waiting, 1,
                     __ATOMIC_RELEASE);
    cpu_smp_mb();
    if (busy)
        t1 = cpu_clock_ticks();
    busy_peers = rcu_sched_busy_peers(busy);
    if (busy)
        t2 = cpu_clock_ticks();
    if (busy_peers) {
        rcu_epoch_t goal = rcu_sched_advance();

        rcu_sched_wait(goal);
    }
    if (busy) {
        t3 = cpu_clock_ticks();
        busy->enroll_cycles = t1 - t0;
        busy->scan_cycles = t2 - t1;
        busy->post_scan_cycles = t3 - t2;
    }
    __atomic_store_n(&pcpu_array[get_cpunum()].pc_rcu_waiting, 0,
                     __ATOMIC_RELEASE);
    rcu_sched_deferred_run(deferred);
    return (int) busy_peers;
}

int rcu_sched_synchronize(void)
{
    return rcu_sched_synchronize_detail(NULL);
}
