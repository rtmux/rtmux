/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/* Debug-only fault injection; built only with CONFIG_DEBUG_INJECT. */

#include <core/globals.h>

#ifdef CONFIG_DEBUG_INJECT
#include "as.h"
#include <sv39-lookup.h>
#include <private/inject.h>
#include <private/kstats.h>

/* Snapshot per-hart counters without walking live scheduler queues. */
static void inject_diag_dump(const char *why)
{
    uint64_t dl = 0;

    timer_next_deadline(&dl);
    kprintf("DIAG %s now=%llu next-timer=%llu\n", why,
            (unsigned long long) arch_timer_now_ns(qtimeptr),
            (unsigned long long) dl);
    for (unsigned c = 0; c < num_processors; c++) {
        kprintf(
            "DIAG hart %u kcall=%u phase=%d\n", c,
            __atomic_load_n(&in_kcall[c], __ATOMIC_RELAXED),
            (int) __atomic_load_n(&pcpu_array[c].pc_syscall, __ATOMIC_RELAXED));
    }
}

/* The armed one-shot allocation failure. Two words, both written only here and
 * consumed with an atomic exchange of `armed` in inject_should_fail_alloc, so a
 * failure is delivered to exactly one caller.
 */
static atomic_uint armed_soul = KSTAT_SOUL_COUNT; /* KSTAT_SOUL_COUNT: none */
static atomic_int armed_pid;
static atomic_int consumed;

/* The armed SchedSet failures: the pid they are armed for, how many are left,
 * and how many were delivered. A failure goes to exactly one caller by a
 * compare-and-swap of `sched_left`.
 */
static atomic_int sched_armed_pid = -1;
static atomic_int sched_left;
static atomic_int sched_consumed;
static atomic_int sched_displaced;
static thread_t *_Atomic sched_failed_thr; /* the caller just failed */

static inline bool inject_op_is_status(unsigned op)
{
    return op == INJECT_OP_SCHED_STATS || op == INJECT_OP_SYNC_WAKE_CLAIMS ||
           op == INJECT_OP_SITE_STATUS || op == INJECT_OP_INTR_SELECT_SEEN ||
           op == INJECT_OP_ALLOC_STATUS || op == INJECT_OP_SCHED_SET_STATUS ||
           op == INJECT_OP_SCHED_SET_DISPLACED || op == INJECT_OP_PTE_PROBE ||
           op == INJECT_OP_BUSY_SETTLE || op == INJECT_OP_MANIP_PARTIAL ||
           op == INJECT_OP_PRIO_SETTLE_STATS || op == INJECT_OP_XFER_STATS ||
           op == INJECT_OP_RCU_STALL_WAITS ||
           op == INJECT_OP_STOP_PARK_READIES ||
           op == INJECT_OP_KPAGE_ZERO_STATUS || op == INJECT_OP_ARM_QUERY ||
           op == INJECT_OP_PIN_COUNT || op == INJECT_OP_BLOCK_RELEASE_SENDER ||
           op == INJECT_OP_REMOTE_REACH || op == INJECT_OP_EXIT_OVERLAPS ||
           op == INJECT_OP_IRQ_HEIR_PASSED || op == INJECT_OP_VALID_THP ||
           op == INJECT_OP_POISON_PROCESS || op == INJECT_OP_STALL_REMOTE_PIN ||
           op == INJECT_OP_SOUL_GROW_CHECK ||
           op == INJECT_OP_COPIER_HOLD_INFO || op == INJECT_OP_WAKE_CLAIM ||
           op == INJECT_OP_TAKE_RACE || op == INJECT_OP_SS_STATS;
}

atomic_ullong inject_spin_state;

/* How long an injected SchedSet failure holds the caller in the kcall, after
 * the change is applied, with the other harts kicked (microseconds).
 */
#define SCHED_WINDOW_US 500

/* Leave the other harts a window to take a caller that the change exposed. */
static void inject_sched_window(void)
{
    unsigned me = get_cpunum();
    uint64_t live = cpu_online_snapshot();
    uint64_t end =
        r_time() + SCHED_WINDOW_US * (qtimeptr->cycles_per_sec / 1000000);

    for (unsigned h = 0; h < num_processors; h++)
        if (h != me && cpu_in_mask(live, h))
            SENDIPI(h, IPI_RESCHED);
    while (r_time() < end)
        ;
}

/* Called from ksys_sched_set once the change is applied; `lowered` says the
 * caller's priority went down. Only a lowering call fails, so the caller can
 * raise itself again with the failure still armed.
 */
bool inject_should_fail_sched_set(thread_t *act, bool lowered)
{
    int left;

    if (!lowered || !act || !act->process ||
        act->process->pid !=
            atomic_load_explicit(&sched_armed_pid, memory_order_acquire))
        return false;
    left = atomic_load_explicit(&sched_left, memory_order_relaxed);
    do {
        if (left <= 0)
            return false;
    } while (!atomic_compare_exchange_weak_explicit(
        &sched_left, &left, left - 1, memory_order_acq_rel,
        memory_order_relaxed));

    /* One pending mark: failures injected from two threads at once overwrite
     * it, and the displaced count then falls short. The tests that count
     * displaced switches inject from one thread.
     */
    atomic_store_explicit(&sched_failed_thr, act, memory_order_release);
    atomic_fetch_add_explicit(&sched_consumed, 1, memory_order_release);
    inject_sched_window();
    return true;
}

/* Called from the trap handler on every error return. If that error is the
 * SchedSet failure just injected for act, consume the mark, and count it when
 * the caller was already switched out or its switch was still owed to
 * kernel_exit, so a test can tell a status that met a switch from one that
 * never did. Consuming the mark on any other return keeps it from matching a
 * later, unrelated error.
 */
void inject_note_sched_return(thread_t *act, bool switched)
{
    thread_t *expect = act;

    if (atomic_compare_exchange_strong_explicit(&sched_failed_thr, &expect,
                                                NULL, memory_order_acq_rel,
                                                memory_order_relaxed) &&
        switched)
        atomic_fetch_add_explicit(&sched_displaced, 1, memory_order_release);
}

/* Where a client's departure settles the server's priority (K29). The settle is
 * deferred to thread context, so none may run inside force_ready's departure
 * (in_departure, per hart); the count of deferred ones that ran lets a test see
 * that the deferral happened at all.
 */
static atomic_int in_departure_hart[CONFIG_PROCESSORS_MAX];
static atomic_ullong prio_thread_runs;
static atomic_ullong prio_idle_runs;
static atomic_ullong prio_departure_work;

void inject_in_departure(int on)
{
    atomic_store_explicit(&in_departure_hart[get_cpunum()], on,
                          memory_order_relaxed);
}

/* A priority recomputation is about to run (thread_prio_update_dpp, settle). */
void inject_note_prio_work(void)
{
    if (atomic_load_explicit(&in_departure_hart[get_cpunum()],
                             memory_order_relaxed))
        atomic_fetch_add_explicit(&prio_departure_work, 1,
                                  memory_order_relaxed);
}

/* The busy-return sample (BUSY_SETTLE). The boot hart alone advances an armed
 * sample; the lock, a leaf of the debug class, keeps an arm or a report from
 * another hart out of a hook in flight.
 */
enum { BUSY_OFF, BUSY_ARMED, BUSY_QUEUED, BUSY_GATED, BUSY_RETURNED };
static struct {
    unsigned stage;
    unsigned pid, spinner, server; /* pthread_t values, tid plus one */
    unsigned preempt;
    uint64_t queued, settled;
    bool dispatched;
} busy;
static kspinlock_t busy_slock = {
    .spin.name = "busy_slock",
    .class_id = LOCK_CLASS_DEBUG,
    .owner_hart = 0xFF,
};

static bool busy_is(const thread_t *thp, unsigned tid)
{
    return thp->process && (unsigned) thp->process->pid == busy.pid &&
           thp->tid + 1 == tid;
}

void inject_busy_queued(const thread_t *srv)
{
    if (get_cpunum() != boot_cpunum)
        return;
    unsigned long flags = kspinlock_lock_irqsave(&busy_slock);
    if (busy.stage == BUSY_ARMED && busy_is(srv, busy.server)) {
        busy.queued = r_time();
        busy.stage = BUSY_QUEUED;
    }
    kspinlock_unlock_irqrestore(&busy_slock, flags);
}

bool inject_busy_gate(const thread_t *cur)
{
    bool take;

    if (get_cpunum() != boot_cpunum)
        return false;
    unsigned long flags = kspinlock_lock_irqsave(&busy_slock);

    /* A settle that already ran leaves nothing to sample: what is queued now is
     * another server's.
     */
    take = busy.stage == BUSY_QUEUED && !busy.settled &&
           busy_is(cur, busy.spinner);
    if (take) {
        busy.preempt = pcpu_array[boot_cpunum].pc_pending_preempt_prio;
        busy.stage = BUSY_GATED;
    }
    kspinlock_unlock_irqrestore(&busy_slock, flags);
    return take;
}

void inject_busy_return(bool dispatch)
{
    unsigned long flags = kspinlock_lock_irqsave(&busy_slock);
    if (busy.stage == BUSY_GATED) {
        busy.dispatched = dispatch;
        busy.stage = BUSY_RETURNED;
    }
    kspinlock_unlock_irqrestore(&busy_slock, flags);
}

void inject_busy_settled(const thread_t *srv)
{
    if (get_cpunum() != boot_cpunum)
        return;
    unsigned long flags = kspinlock_lock_irqsave(&busy_slock);
    if (busy.stage >= BUSY_QUEUED && !busy.settled && busy_is(srv, busy.server))
        busy.settled = r_time();
    kspinlock_unlock_irqrestore(&busy_slock, flags);
}

static int busy_settle_op(uint64_t pid, uint64_t tids)
{
    unsigned spinner = (unsigned) (tids >> 32), server = (unsigned) tids;
    unsigned long flags;

    if (pid) {
        if (pid > INT_MAX || !spinner || !server || spinner == server)
            return -EINVAL;
        flags = kspinlock_lock_irqsave(&busy_slock);
        busy.stage = BUSY_ARMED;
        busy.pid = (unsigned) pid;
        busy.spinner = spinner;
        busy.server = server;
        busy.preempt = 0;
        busy.queued = busy.settled = 0;
        busy.dispatched = false;
        kspinlock_unlock_irqrestore(&busy_slock, flags);
        return 0;
    }
    flags = kspinlock_lock_irqsave(&busy_slock);
    bool sampled = busy.stage == BUSY_RETURNED, dispatched = busy.dispatched;
    unsigned preempt = busy.preempt;
    uint64_t settled = busy.settled;
    uint64_t delay = settled ? settled - busy.queued : 0;
    busy.stage = BUSY_OFF;
    kspinlock_unlock_irqrestore(&busy_slock, flags);

    uint64_t tick =
        qtimeptr->cycles_per_sec * qtimeptr->nsec_inc / 1000000000ULL;
    kprintf(
        "busy-settle sampled=%u dispatched=%u preempt=%u settled=%u "
        "delay=%llu tick=%llu\n",
        sampled, dispatched, preempt, settled != 0, (unsigned long long) delay,
        (unsigned long long) tick);
    return sampled && dispatched && settled ? 0 : -ENOENT;
}

/* The idle hold (PRIO_SETTLE_STATS 4), one word so that a reset and the boot
 * hart's start of a hold cannot interleave: 0 none; IDLE_HOLD_ARMED plus its
 * length in ms while armed; its end in timer cycles once the boot hart began
 * it. Only the boot hart begins and ends one, each by a compare-exchange, and a
 * reset stores 0. idle_hold_settles counts the deferred settles the boot hart
 * ran while a hold was in progress: it dispatches no thread then, so only its
 * idle loop can have run them. No tighter window: a loaded host can delay the
 * idle pass without the settle being late.
 */
#define IDLE_HOLD_ARMED (1ULL << 63)
static _Atomic uint64_t idle_hold;
static atomic_int idle_holds, idle_hold_settles;

/* Whether the idle loop on cpu dispatches nothing this pass. */
bool inject_idle_hold(unsigned cpu)
{
    uint64_t v, now, end;

    if (cpu != boot_cpunum)
        return false;
    v = atomic_load_explicit(&idle_hold, memory_order_relaxed);
    if (!v)
        return false;
    if (!(v & IDLE_HOLD_ARMED)) {
        if (r_time() < v)
            return true;
        (void) atomic_compare_exchange_strong_explicit(
            &idle_hold, &v, 0, memory_order_relaxed, memory_order_relaxed);
        return false;
    }
    if (!__atomic_load_n(&prio_defer_pending[cpu], __ATOMIC_RELAXED))
        return false;
    now = r_time();
    end = now + (v & ~IDLE_HOLD_ARMED) * (qtimeptr->cycles_per_sec / 1000);
    if (!atomic_compare_exchange_strong_explicit(
            &idle_hold, &v, end, memory_order_relaxed, memory_order_relaxed))
        return false;
    atomic_fetch_add_explicit(&idle_holds, 1, memory_order_relaxed);
    return true;
}

void inject_note_prio_deferred_run(void)
{
    unsigned cpu = get_cpunum();
    thread_t *act = get_active_thread(cpu);
    uint64_t hold = atomic_load_explicit(&idle_hold, memory_order_relaxed);

    if (cpu == boot_cpunum && hold && !(hold & IDLE_HOLD_ARMED) &&
        r_time() < hold)
        atomic_fetch_add_explicit(&idle_hold_settles, 1, memory_order_relaxed);

    if (!act || act == pcpu_array[cpu].pc_idle_thp) {
        if (intr_get())
            crash("idle priority settle with interrupts enabled");
        atomic_fetch_add_explicit(&prio_idle_runs, 1, memory_order_relaxed);
    }
    atomic_fetch_add_explicit(&prio_thread_runs, 1, memory_order_relaxed);
}

/* The pid whose next turnstile allocation fails, or -1: consumed like
 * armed_soul so exactly one allocation takes the failure.
 */
static atomic_int armed_ts_pid = -1;
static atomic_bool ts_consumed;

int inject_should_fail_turnstile(process_t *prp)
{
    int pid = atomic_load_explicit(&armed_ts_pid, memory_order_acquire);

    if (pid < 0 || !prp || prp->pid != pid ||
        !atomic_compare_exchange_strong_explicit(&armed_ts_pid, &pid, -1,
                                                 memory_order_acq_rel,
                                                 memory_order_relaxed))
        return 0;
    atomic_store_explicit(&ts_consumed, true, memory_order_release);
    return 1;
}

/* One-shot stalls, one per site: the pid whose next pass through the site
 * stalls, or -1, and for how long. Consumed like armed_ts_pid. The sites are
 * the windows of a contended PI mutex lock (published but not queued, before
 * WAITING is published, after the priority walk) and force_ready's wait-chain
 * window.
 */
static struct {
    atomic_int pid;
    atomic_uint ms;
    atomic_bool taken, release;
    atomic_bool released_seen; /* released by the end of the last hold */
    atomic_bool done_seen;     /* its done() held by then */
    atomic_bool finished;      /* the held caller has acted since the arm */
    atomic_int holding;        /* pid + 1 of the process held now, or 0 */
    atomic_bool arming;        /* an arm is writing the site's state */
} stall_site[STALL_SITES] = {
    [STALL_LOCK] = {.pid = -1},
    [STALL_LOCK_EARLY] = {.pid = -1},
    [STALL_LOCK_PROPAGATED] = {.pid = -1},
    [STALL_FORCE_READY] = {.pid = -1},
    [STALL_SYNC_WAKER] = {.pid = -1},
    [STALL_BLOCK] = {.pid = -1},
    [STALL_STEAL] = {.pid = -1},
    [STALL_CANCEL] = {.pid = -1},
    [STALL_REPRIO] = {.pid = -1},
    [STALL_REPLY_CLAIM] = {.pid = -1},
    [STALL_REPLY_UNBLOCK] = {.pid = -1},
    [STALL_CLAIM_HELD] = {.pid = -1},
    [STALL_FORCE_CLAIMED] = {.pid = -1},
    [STALL_CAP_PEEK] = {.pid = -1},
    [STALL_READY] = {.pid = -1},
    [STALL_SWITCH] = {.pid = -1},
    [STALL_SEND_PICK] = {.pid = -1},
    [STALL_UNBLOCK_FORCE] = {.pid = -1},
    [STALL_UNBLOCK_REPLY] = {.pid = -1},
    [STALL_KPAGE_ZERO] = {.pid = -1},
    [STALL_THREAD_CREATE] = {.pid = -1},
    [STALL_TIMER_FIRE] = {.pid = -1},
    [STALL_IMTO_BOUNCE] = {.pid = -1},
    [STALL_BLOCK_RECHECK] = {.pid = -1},
    [STALL_INJECT_SNAPSHOT] = {.pid = -1},
    [STALL_TIMEOUT_START] = {.pid = -1},
    [STALL_IRQ_DISPATCH] = {.pid = -1},
    [STALL_TIMER_SETTIME] = {.pid = -1},
    [STALL_NOTIFICATION_LEND] = {.pid = -1},
    [STALL_STOP] = {.pid = -1},
    [STALL_SEND_HANDOFF] = {.pid = -1},
    [STALL_BLOCK_RELEASE] = {.pid = -1},
    [STALL_EXIT_HEIR] = {.pid = -1},
    [STALL_EXIT_FLAG] = {.pid = -1},
    [STALL_VECTOR_GROW] = {.pid = -1},
    [STALL_LOAN_MATCH] = {.pid = -1},
    [STALL_SEND_LEND] = {.pid = -1},
    [STALL_COPIER] = {.pid = -1},
    [STALL_CHAN_DESTROY] = {.pid = -1},
    [STALL_FORCE_JOIN] = {.pid = -1},
    [STALL_IRQ_TARGET] = {.pid = -1},
    [STALL_IRQ_CLAIM] = {.pid = -1},
    [STALL_THREAD_COUNTED] = {.pid = -1},
    [STALL_IRQ_MARK] = {.pid = -1},
    [STALL_REMOTE_PIN] = {.pid = -1},
    [STALL_DEFERRED_FIRE] = {.pid = -1},
    [STALL_IMTO_PENDING] = {.pid = -1},
    [STALL_STOP_PARK] = {.pid = -1},
    [STALL_STOP_PARKED] = {.pid = -1},
    [STALL_THREAD_CONT] = {.pid = -1},
    [STALL_KEYDATA] = {.pid = -1},
    [STALL_CAP_SWEEP] = {.pid = -1},
    [STALL_REMOTE_END] = {.pid = -1},
    [STALL_ATTACH_PUBLISH] = {.pid = -1},
    [STALL_ARM] = {.pid = -1},
    [STALL_NETCON_READY] = {.pid = -1},
    [STALL_RUNMASK_MOVE] = {.pid = -1},
    [STALL_NOTIFY_CLAIM] = {.pid = -1},
    [STALL_SEEN_READY] = {.pid = -1},
    [STALL_EVENT_COPIED] = {.pid = -1},
    [STALL_DETACH] = {.pid = -1},
    [STALL_DETACH_PREEMPT] = {.pid = -1},
    [STALL_DETACH_WOKE] = {.pid = -1},
    [STALL_NOTIFY_STATUS] = {.pid = -1},
    [STALL_SS_DROP] = {.pid = -1},
    [STALL_SS_RESTORE] = {.pid = -1},
    [STALL_REPRIO_LOCK] = {.pid = -1},
    [STALL_READY_LINK] = {.pid = -1},
};

static _Atomic(thread_t *) stalled_waiter;
static atomic_int wake_claims;
static atomic_int intr_before_switch_pid;
static atomic_int intr_after_select_pid;
static atomic_int intr_select_seen;
static atomic_uint
    stall_block_tid; /* pthread_t the STALL_BLOCK site waits for */
static atomic_uint stall_steal_tid;       /* and the STALL_STEAL site */
static atomic_uint stall_reprio_tid;      /* and the STALL_REPRIO site */
static atomic_uint stall_reprio_lock_tid; /* and the STALL_REPRIO_LOCK site */
static atomic_uint stall_ready_link_tid;  /* and the STALL_READY_LINK site */
atomic_uint inject_empty_steal_locks;     /* SCHED_STATS 0 */
atomic_uint inject_as_slock_takes;        /* SCHED_STATS 1 */
/* SCHED_STATS 2, 3 */
atomic_uint inject_futile_steal_locks[INJECT_STEAL_SCANS]
                                     [CONFIG_PROCESSORS_MAX];

/* NET_CRED: the remote credentials a connected remote client would have. It is
 * on no credential_list and must never reach cred_set: no kernel path does pass
 * a connection's remote credential there (connect_soul_free frees only the
 * connection, ConnectClientInfo copies the data). The store is plain to the
 * kernel's readers, so a test installs it before any rcvid call on the
 * connection.
 */
static credential_t inject_net_credential = {.links = 1};

static int inject_net_cred(uint64_t pid, uint64_t coid)
{
    process_t *prp;
    connect_t *cop;
    int ret = EINVAL;

    if (pid > INT32_MAX || coid > UINT32_MAX)
        return EINVAL;
    prp = lookup_pid_rcu((pid_t) pid);
    if (!prp || prp != remote_ipc.prp) {
        rcu_sched_read_unlock();
        return prp ? EINVAL : ESRCH;
    }
    kspinlock_lock(&prp->vec_slock);
    cop = vector_lookup(
        (coid & RTMUX_SIDE_CHANNEL) ? &prp->chancons : &prp->fdcons,
        (unsigned) (coid & ~(uint64_t) RTMUX_SIDE_CHANNEL));
    if (cop && cop->type == TYPE_CONNECTION && (cop->flags & COF_NETCON)) {
        __atomic_store_n(&cop->un.remote.cred, &inject_net_credential,
                         __ATOMIC_RELEASE);
        ret = EOK;
    }
    kspinlock_unlock(&prp->vec_slock);
    rcu_sched_read_unlock();
    return ret;
}

/* Publish a stopped virtual sender at the requested service vtid. */
static int inject_net_vthread(uint64_t pid, uint64_t vtid)
{
    thread_t *act = get_active_thread(get_cpunum());
    vthread_t *vthp;
    process_t *prp;
    int ret = EOK;

    if (pid > INT32_MAX || vtid >= 0x8000)
        return EINVAL;
    prp = lookup_pid_rcu((pid_t) pid);
    if (!prp || prp != remote_ipc.prp) {
        rcu_sched_read_unlock();
        return prp ? EINVAL : ESRCH;
    }
    if (vector_lookup(&vthread_vector, (unsigned) vtid)) {
        ret = EBUSY;
    } else if (!(vthp = object_alloc(NULL, &vthread_souls))) {
        ret = ENOMEM;
    } else {
        memset(vthp, 0, sizeof(struct vthread_soul));
        vthp->type = TYPE_VTHREAD;
        vthp->process = prp;
        vthp->state = STATE_STOPPED;
        vthp->policy = SCHED_FIFO;
        vthread_init_prio((thread_t *) (void *) vthp, act->real_priority);
        vthp->dpp = vthp->orig_dpp = act->dpp;
        vthp->un.remote.vtid = (uint32_t) vtid;

        for (;;) {
            kspinlock_lock(&vthread_slock);
            if (prp != remote_ipc.prp || !remote_ipc.chp ||
                __atomic_load_n(&remote_ipc.chp->destroying, __ATOMIC_ACQUIRE))
                ret = EINVAL;
            else if (vector_lookup2(&vthread_vector, (unsigned) vtid))
                ret = EBUSY;
            else if (vtid < vthread_vector.nentries) {
                int at = vector_add(&vthread_vector, vthp, (unsigned) vtid);
                if (at != (int) vtid)
                    crash(); /* Exact free slot under the writer lock. */
            } else {
                kspinlock_unlock(&vthread_slock);
                if (vector_grow(&vthread_vector, (unsigned) vtid,
                                &vthread_slock) == 0)
                    continue;
                ret = EAGAIN;
                break;
            }
            kspinlock_unlock(&vthread_slock);
            break;
        }
        if (ret)
            object_free(NULL, &vthread_souls, vthp);
    }
    rcu_sched_read_unlock();
    return ret;
}

static atomic_uint remote_reached; /* REMOTE_REACH: one bit per site */

_Static_assert(REMOTE_SITE_COUNT <= 32, "one bit of remote_reached per site");

void inject_remote_reach(unsigned site)
{
    /* Write the shared word only for a site not yet seen. */
    if (!(atomic_load_explicit(&remote_reached, memory_order_relaxed) &
          (1U << site)))
        atomic_fetch_or_explicit(&remote_reached, 1U << site,
                                 memory_order_relaxed);
}

/* POKE: find thread tid (pthread_t) of pid, pinned, and wake or stop it. */
static int inject_poke(uint64_t pid, uint64_t arg)
{
    unsigned tid = (unsigned) (arg >> 8), action = (unsigned) (arg & 0xff);
    process_t *prp;
    thread_t *thp = NULL;

    if (pid > INT32_MAX || tid == 0)
        return EINVAL;
    prp = lookup_pid_rcu((pid_t) pid);
    if (prp) {
        /* Under vec_slock, as in inject_block_release_sender. */
        kspinlock_lock(&prp->vec_slock);
        thp = vector_lookup(&prp->threads, tid - 1);
        if (thp && (thp->tid != tid - 1 || tthread_pin(thp) != EOK))
            thp = NULL;
        kspinlock_unlock(&prp->vec_slock);
    }
    rcu_sched_read_unlock();
    if (!thp)
        return ESRCH;
    if (action == INJECT_POKE_STOP)
        unready(thp, STATE_STOPPED);
    else if (action == INJECT_POKE_UNBLOCK)
        (void) force_ready(thp, ETIMEDOUT);
    else
        ready(thp);
    tthread_unpin(thp);
    return EOK;
}

/* PIN_COUNT: move or check the pin count of thread tid (pthread_t) of pid. The
 * thread is not pinned for this, as that would change the count; vec_slock
 * keeps the thread vector from being regrown under the lookup, and the RCU read
 * section keeps the thread from being freed. A thread its reap has only marked
 * invalid is still found: ESRCH means it has left the vector.
 */
static int inject_pin_count(uint64_t pid, uint64_t arg)
{
    unsigned tid = (unsigned) (arg >> 32), mode = (unsigned) arg;
    unsigned from = mode == INJECT_PIN_RESTORE ? UINT_MAX : 0;
    unsigned to = mode == INJECT_PIN_SATURATE ? UINT_MAX : 0;
    process_t *prp;
    thread_t *thp;
    int ret = ESRCH;

    if (pid > INT32_MAX || tid == 0 || mode > INJECT_PIN_IDLE)
        return EINVAL;
    prp = lookup_pid_rcu((pid_t) pid);
    if (prp) {
        kspinlock_lock(&prp->vec_slock);
        thp = vector_lookup2(&prp->threads, tid - 1);
        if (thp && TYPE_MASK(thp->type) == TYPE_THREAD && thp->tid == tid - 1) {
            if (mode == INJECT_PIN_IDLE)
                ret = __atomic_load_n(&thp->pin_count, __ATOMIC_ACQUIRE) ? EBUSY
                                                                         : EOK;
            else if (__atomic_compare_exchange_n(&thp->pin_count, &from, to, 0,
                                                 __ATOMIC_ACQ_REL,
                                                 __ATOMIC_RELAXED))
                ret = EOK;
            else
                ret = EBUSY;
        }
        kspinlock_unlock(&prp->vec_slock);
    }
    rcu_sched_read_unlock();
    return ret;
}

/* WAKE_CLAIM: take thread tid's open wait as a waker of kind would. */
static int inject_wake_claim(uint64_t pid, uint64_t arg)
{
    unsigned tid = (unsigned) (arg >> 32), kind = (unsigned) arg;
    thread_t *thp = NULL;
    process_t *prp;
    uint8_t state;
    int ret = ESRCH;

    _Static_assert(INJECT_WAKE_SLEEP == THREAD_WAIT_SLEEP &&
                       INJECT_WAKE_INTR == THREAD_WAIT_INTR &&
                       INJECT_WAKE_COPIER == THREAD_WAIT_COPIER,
                   "injected wait kinds follow enum thread_wait_kind");
    if (pid > INT32_MAX || tid == 0 || kind < INJECT_WAKE_SLEEP ||
        kind > INJECT_WAKE_COPIER)
        return EINVAL;
    prp = lookup_pid_rcu((pid_t) pid);
    if (prp) {
        kspinlock_lock(&prp->vec_slock);
        thp = vector_lookup2(&prp->threads, tid - 1);
        if (!thp || TYPE_MASK(thp->type) != TYPE_THREAD ||
            thp->tid != tid - 1 || tthread_pin(thp) != EOK)
            thp = NULL;
        kspinlock_unlock(&prp->vec_slock);
    }
    rcu_sched_read_unlock();
    if (!thp)
        return ret;
    state = __atomic_load_n(&thp->state, __ATOMIC_ACQUIRE);
    if (state != STATE_NANOSLEEP && state != STATE_INTR) {
        ret = EAGAIN;
    } else if (thread_wake_claim_blocked(thp, thread_wake_seq(thp), state,
                                         (enum thread_wait_kind) kind)) {
        ready(thp);
        ret = EOK;
    } else {
        ret = EBUSY;
    }
    tthread_unpin(thp);
    return ret;
}

/* TAKE_RACE: the armed thread, and the step reached. Each hart's step waits for
 * the other's, in the order below; a wait that ends on its bound aborts the
 * race, which then never completes.
 */
#define TAKE_RACE_WAIT_MS 1000
static atomic_int take_race_pid, take_race_tid, take_race_step;

static bool take_race_wait(int step)
{
    uint64_t end =
        r_time() + TAKE_RACE_WAIT_MS * (qtimeptr->cycles_per_sec / 1000);
    int now;

    inject_spin_begin();
    while ((now = atomic_load_explicit(&take_race_step,
                                       memory_order_acquire)) >= 0 &&
           now < step && r_time() < end) {
    }
    inject_spin_end();
    if (now >= step)
        return true;
    atomic_store_explicit(&take_race_step, -1, memory_order_release);
    return false;
}

/* Wait for the other word of the race: thp's pending mark to read set. */
static void take_race_wait_mark(thread_t *thp, bool set)
{
    uint64_t end =
        r_time() + TAKE_RACE_WAIT_MS * (qtimeptr->cycles_per_sec / 1000);

    inject_spin_begin();
    while (!!(__atomic_load_n(&thp->flags, __ATOMIC_ACQUIRE) &
              RTMUX_FLG_THR_INTR_PENDING) != set) {
        if (r_time() >= end) {
            atomic_store_explicit(&take_race_step, -1, memory_order_release);
            break;
        }
    }
    inject_spin_end();
}

/* Move the race from step to step + 1; false when it is not at step. */
static bool take_race_advance(int step)
{
    return atomic_compare_exchange_strong_explicit(
        &take_race_step, &step, step + 1, memory_order_acq_rel,
        memory_order_relaxed);
}

void inject_take_race(thread_t *thp, enum inject_take_race_point point)
{
    if (atomic_load_explicit(&take_race_pid, memory_order_acquire) !=
            thp->process->pid ||
        atomic_load_explicit(&take_race_tid, memory_order_relaxed) !=
            thp->tid + 1)
        return;
    switch (point) {
    case TAKE_RACE_MARK: /* delivery, before the IST waits */
        if (take_race_advance(0))
            (void) take_race_wait(2);
        break;
    case TAKE_RACE_SWITCH: /* IST, its wait published */
        if (thp->state == STATE_INTR && take_race_advance(1))
            take_race_wait_mark(thp, true);
        break;
    case TAKE_RACE_TAKE_BACK: /* delivery, marked */
        if (atomic_load_explicit(&take_race_step, memory_order_acquire) == 2)
            (void) take_race_wait(3);
        break;
    case TAKE_RACE_SEEN: /* IST, saw the mark */
        if (take_race_advance(2))
            take_race_wait_mark(thp, false);
        break;
    case TAKE_RACE_TOOK_BACK: /* delivery, before its claim */
        if (take_race_advance(3))
            (void) take_race_wait(5);
        break;
    case TAKE_RACE_CLAIMED: /* IST, the claim is its own */
        if (take_race_wait(4))
            (void) take_race_advance(4);
        break;
    case TAKE_RACE_LOST: /* delivery, before it marks again */
        if (take_race_advance(5))
            (void) take_race_wait(7);
        break;
    case TAKE_RACE_RETRY: /* IST, its take found no mark */
        if (atomic_load_explicit(&take_race_step, memory_order_acquire) >= 5 &&
            take_race_wait(6))
            (void) take_race_advance(6);
        break;
    }
}

static int inject_take_race_arm(uint64_t pid, uint64_t tid)
{
    if (pid == 0)
        return atomic_load_explicit(&take_race_step, memory_order_acquire) == 7
                   ? EOK
                   : EBUSY;
    if (pid > INT32_MAX || tid == 0 || tid > INT32_MAX)
        return EINVAL;
    atomic_store_explicit(&take_race_pid, 0, memory_order_relaxed);
    atomic_store_explicit(&take_race_tid, (int) tid, memory_order_relaxed);
    atomic_store_explicit(&take_race_step, 0, memory_order_relaxed);
    atomic_store_explicit(&take_race_pid, (int) pid, memory_order_release);
    return EOK;
}

static int inject_fire_ist(uint64_t pid, uint64_t id)
{
    process_t *prp;
    int ret = ESRCH;

    if (pid > INT32_MAX || id > INT32_MAX)
        return EINVAL;
    prp = lookup_pid_rcu((pid_t) pid);
    if (prp)
        ret = interrupt_ist_fire(prp, (int) id);
    rcu_sched_read_unlock();
    return ret;
}

static atomic_uint stall_ready_tid;  /* and the STALL_READY site */
static atomic_uint stall_switch_tid; /* and the STALL_SWITCH site */
static atomic_uint stall_timer_tid;  /* and the STALL_TIMER_FIRE site */
static atomic_uint stall_imto_tid, stall_recheck_tid;
static atomic_uint stall_deferred_tid; /* and the STALL_DEFERRED_FIRE site */
static atomic_uint stall_pending_tid;  /* and the STALL_IMTO_PENDING site */
static atomic_uint stall_park_tid, stall_parked_tid; /* STALL_STOP_PARK(ED) */
static atomic_uint stall_cont_tid; /* and the STALL_THREAD_CONT site */
static atomic_uint stall_snapshot_tid;

/* Stand in for the PLIC handler finding thp as its hart's active thread: set
 * PENDING once for the process armed in *armed.
 *
 * Returns whether it did.
 */
static bool inject_intr_pending(atomic_int *armed, thread_t *thp)
{
    if (thp->state != STATE_INTR)
        return false;
    int pid = thp->process->pid;
    if (!atomic_compare_exchange_strong_explicit(
            armed, &pid, 0, memory_order_relaxed, memory_order_relaxed))
        return false;
    atomic_or(&thp->flags, RTMUX_FLG_THR_INTR_PENDING);
    return true;
}

void inject_intr_before_switch(thread_t *thp)
{
    inject_take_race(thp, TAKE_RACE_SWITCH);
    (void) inject_intr_pending(&intr_before_switch_pid, thp);
}

/* Called with the dispatch lock held again after the next thread was chosen. */
void inject_intr_after_select(thread_t *thp, const thread_t *chosen)
{
    if (inject_intr_pending(&intr_after_select_pid, thp))
        atomic_store_explicit(&intr_select_seen,
                              chosen ? 2 | (int) ((chosen->tid + 1) << 8) : 1,
                              memory_order_release);
}

/* Claim a one-shot stall armed for the site's pid and spin for its time, or
 * until the site is released or, with a watch, until *watch is cleared.
 *
 * Returns whether the stall was taken.
 */
static bool inject_stall_claim_pid(enum inject_site site,
                                   int prp_pid,
                                   uint64_t *end)
{
    int pid = atomic_load_explicit(&stall_site[site].pid, memory_order_acquire);
    uint64_t ms;

    if (pid < 0 || prp_pid != pid)
        return false;
    /* Read the duration the arm published before claiming it. */
    ms = atomic_load_explicit(&stall_site[site].ms, memory_order_relaxed);
    if (!atomic_compare_exchange_strong_explicit(&stall_site[site].pid, &pid,
                                                 -1, memory_order_acq_rel,
                                                 memory_order_relaxed))
        return false;
    *end = r_time() + ms * (qtimeptr->cycles_per_sec / 1000);
    return true;
}

static bool inject_stall_claim(enum inject_site site,
                               const process_t *prp,
                               uint64_t *end)
{
    return prp && inject_stall_claim_pid(site, prp->pid, end);
}

/* Harts now spinning in inject_stall_until, and for each hart the grace-period
 * waits on it that found one of them (INJECT_OP_RCU_STALL_WAITS).
 */
static atomic_ullong stall_harts;
static atomic_uint rcu_stall_waits[CONFIG_PROCESSORS_MAX];

/* Called by rcu_sched_wait() on each pass while it waits for hart cpu: counts
 * the wait for the waiting hart once cpu is seen in a stall.
 *
 * Returns whether it was, so the caller stops asking.
 */
bool inject_note_rcu_wait(unsigned cpu)
{
    if (!(atomic_load_explicit(&stall_harts, memory_order_acquire) &
          (1ULL << cpu)))
        return false;
    atomic_fetch_add_explicit(&rcu_stall_waits[get_cpunum()], 1,
                              memory_order_relaxed);
    return true;
}

/* Hold as inject_stall_until does, and also end the hold once done(arg). */
static bool inject_stall_pred(enum inject_site site,
                              int prp_pid,
                              thread_t *waiter,
                              void *const volatile *watch,
                              bool (*done)(void *),
                              void *arg)
{
    uint64_t end;
    bool release_seen, done_seen = false;

    if (!inject_stall_claim_pid(site, prp_pid, &end))
        return false;
    if (waiter) {
        atomic_store_explicit(&wake_claims, 0, memory_order_relaxed);
        atomic_store_explicit(&stalled_waiter, waiter, memory_order_release);
    }

    /* Marked before it is seen taken: a grace-period wait the test starts once
     * it sees the stall must find the mark.
     */
    atomic_fetch_or_explicit(&stall_harts, 1ULL << get_cpunum(),
                             memory_order_release);
    atomic_store_explicit(&stall_site[site].holding, prp_pid + 1,
                          memory_order_release);
    atomic_store_explicit(&stall_site[site].taken, true, memory_order_release);
    inject_spin_begin();
    for (;;) {
        release_seen = atomic_load_explicit(&stall_site[site].release,
                                            memory_order_acquire);

        /* After the release is read and whatever it says: what done() waits for
         * may have come about just before a release this hart was late to see.
         */
        done_seen = done && done(arg);
        if (release_seen || done_seen ||
            (watch && !__atomic_load_n(watch, __ATOMIC_ACQUIRE)) ||
            r_time() >= end)
            break;
    }
    if (!release_seen) /* by now: it may have come since the last look */
        release_seen = atomic_load_explicit(&stall_site[site].release,
                                            memory_order_acquire);
    atomic_store_explicit(&stall_site[site].released_seen, release_seen,
                          memory_order_release);
    atomic_store_explicit(&stall_site[site].done_seen, done_seen,
                          memory_order_release);
    atomic_store_explicit(&stall_site[site].holding, 0, memory_order_release);
    inject_spin_end();
    atomic_fetch_and_explicit(&stall_harts, ~(1ULL << get_cpunum()),
                              memory_order_release);
    if (waiter)
        atomic_store_explicit(&stalled_waiter, NULL, memory_order_release);
    return true;
}

static bool inject_stall_until(enum inject_site site,
                               const process_t *prp,
                               thread_t *waiter,
                               void *const volatile *watch)
{
    return inject_stall_pred(site, prp ? prp->pid : -1, waiter, watch, NULL,
                             NULL);
}

static void inject_stall_once(enum inject_site site,
                              const process_t *prp,
                              thread_t *waiter)
{
    (void) inject_stall_until(site, prp, waiter, NULL);
}

/* Validate before changing any state belonging to an existing arm. */
static bool inject_stall_args_valid(uint64_t pid, uint64_t ms)
{
    return pid <= INT32_MAX && ms != 0 && ms <= INJECT_SPIN_MAX_MS;
}

static atomic_uint *inject_arm_tid(unsigned site);
static connect_t *_Atomic block_release_cop;
static atomic_uint stall_arm_tid, stall_arm_site; /* the STALL_ARM hold */

/* Arming a site is begin, disarm (both inject_arm_prepare for a single site),
 * the site's parameters if any, then commit; or abort after begin. Begin
 * validates and takes the site's arm word, which excludes a concurrent arm
 * (EBUSY, inject.h), and changes nothing else; an errno. Disarming the previous
 * arm before any parameter changes keeps a hold from pairing its pid with a tid
 * or parameter of this one.
 */
static int inject_arm_begin(enum inject_site site, uint64_t pid, uint64_t ms)
{
    const thread_t *act = get_active_thread(get_cpunum());
    bool idle = false;

    /* A pid past INT32_MAX would truncate to another process's pid below. */
    if (!inject_stall_args_valid(pid, ms))
        return EINVAL;
    if (!atomic_compare_exchange_strong_explicit(
            &stall_site[site].arming, &idle, true, memory_order_acquire,
            memory_order_relaxed))
        return EBUSY;
    if (act && site != STALL_ARM &&
        atomic_load_explicit(&stall_arm_site, memory_order_acquire) == site &&
        atomic_load_explicit(&stall_arm_tid, memory_order_acquire) ==
            act->tid + 1)
        inject_stall_once(STALL_ARM, act->process, NULL);
    return EOK;
}

static void inject_arm_disarm(enum inject_site site)
{
    atomic_store_explicit(&stall_site[site].pid, -1, memory_order_release);
}

/* Begin an arm of a single site and disarm its previous arm, before any
 * parameter of the site changes; an errno.
 */
static int inject_arm_prepare(enum inject_site site, uint64_t pid, uint64_t ms)
{
    int ret = inject_arm_begin(site, pid, ms);

    if (ret == EOK)
        inject_arm_disarm(site);
    return ret;
}

/* Release the arm word of a begun arm without arming it. */
static void inject_arm_abort(enum inject_site site)
{
    atomic_store_explicit(&stall_site[site].arming, false,
                          memory_order_release);
}

/* Arm a begun site for pid and ms milliseconds, and for tid where the site
 * names a thread (inject_arm_tid), and release its arm word.
 */
static void inject_arm_commit(enum inject_site site,
                              uint64_t pid,
                              uint64_t ms,
                              unsigned tid)
{
    atomic_uint *tid_word = inject_arm_tid(site);

    if (tid_word)
        atomic_store_explicit(tid_word, tid, memory_order_release);
    if (site == STALL_BLOCK_RELEASE)
        atomic_store_explicit(&block_release_cop, NULL, memory_order_relaxed);
    atomic_store_explicit(&stall_site[site].taken, false, memory_order_relaxed);
    atomic_store_explicit(&stall_site[site].release, false,
                          memory_order_relaxed);
    atomic_store_explicit(&stall_site[site].released_seen, false,
                          memory_order_relaxed);
    atomic_store_explicit(&stall_site[site].done_seen, false,
                          memory_order_relaxed);
    atomic_store_explicit(&stall_site[site].finished, false,
                          memory_order_relaxed);
    atomic_store_explicit(&stall_site[site].ms, (unsigned) ms,
                          memory_order_relaxed);
    atomic_store_explicit(&stall_site[site].pid, (int) pid,
                          memory_order_release);
    inject_arm_abort(site);
}

/* Arm a stall at site with no parameters of its own; an errno. */
static int inject_stall_arm_tid(enum inject_site site,
                                uint64_t pid,
                                uint64_t ms,
                                unsigned tid)
{
    int ret = inject_arm_prepare(site, pid, ms);

    if (ret == EOK)
        inject_arm_commit(site, pid, ms, tid);
    return ret;
}

static int inject_stall_arm(enum inject_site site, uint64_t pid, uint64_t ms)
{
    return inject_stall_arm_tid(site, pid, ms, 0);
}

/* Called from the contended lock path with the chain lock dropped, after the
 * waiter published itself and before it queues.
 */
void inject_mutex_lock_stall(process_t *prp)
{
    inject_stall_once(STALL_LOCK, prp, NULL);
}

/* Called with the chain lock held, before WAITING is published. */
void inject_mutex_lock_early(process_t *prp)
{
    inject_stall_once(STALL_LOCK_EARLY, prp, NULL);
}

/* Called with the chain lock dropped, after the priority walk. */
void inject_mutex_lock_propagated(process_t *prp)
{
    inject_stall_once(STALL_LOCK_PROPAGATED, prp, NULL);
}

/* Called from force_ready before it takes a sync waiter's chain lock or a
 * receiver's channel lock.
 */
void inject_force_ready_stall(thread_t *thp)
{
    if (atomic_load_explicit(&stalled_waiter, memory_order_acquire) == thp)
        atomic_fetch_add_explicit(&wake_claims, 1, memory_order_relaxed);
    inject_stall_once(STALL_FORCE_READY, thp->process, NULL);
}

void inject_imto_bounce_stall(thread_t *thp)
{
    if (thp->tid + 1 ==
        atomic_load_explicit(&stall_imto_tid, memory_order_acquire))
        inject_stall_once(STALL_IMTO_BOUNCE, thp->process, NULL);
}

bool inject_block_recheck_stall(thread_t *thp)
{
    /* The blocking hart may be idle and enter here with interrupts disabled. */
    return thp->tid + 1 ==
               atomic_load_explicit(&stall_recheck_tid, memory_order_acquire) &&
           inject_stall_until(STALL_BLOCK_RECHECK, thp->process, NULL, NULL);
}

/* Called once the held recheck has acted on its thread. */
void inject_block_recheck_done(void)
{
    atomic_store_explicit(&stall_site[STALL_BLOCK_RECHECK].finished, true,
                          memory_order_release);
}

static atomic_uint
    stall_timeout_start_tid; /* thread STALL_TIMEOUT_START arms */

/* Called by timeout_start for a thread it found waiting in a state its timeout
 * flags name, before it marks the timer active. Callers may hold a channel,
 * dispatch or sync chain lock.
 */
void inject_timeout_start_stall(const thread_t *thp)
{
    if (thp->tid + 1 ==
        atomic_load_explicit(&stall_timeout_start_tid, memory_order_acquire))
        inject_stall_once(STALL_TIMEOUT_START, thp->process, NULL);
}

/* Called from the PLIC dispatch in trap context after it delivered to an
 * attachment of prp, before the dispatch is done.
 */
static atomic_int irq_dispatch_pid =
    -1; /* the process STALL_IRQ_DISPATCH holds for */

void inject_irq_dispatch_stall(const process_t *prp)
{
    inject_stall_once(STALL_IRQ_DISPATCH, prp, NULL);
}

/* Called by the __interrupt_mask kcall: the first mask by the armed process
 * after the arm releases the hold, so a hold that ends on the release shows the
 * mask ran before the dispatch was done. The release is latched whatever state
 * the hold is in, including before the held hart has entered it (the delivery
 * precedes it): the hold then ends at once, still on the release. A mask issued
 * while the arm kcall itself runs is out of contract (the arm resets the
 * release); the caller arms before it lets the IRQ fire.
 */
void inject_irq_mask_seen(const process_t *prp)
{
    int pid = prp ? prp->pid : -1;

    if (pid >= 0 && atomic_compare_exchange_strong_explicit(
                        &irq_dispatch_pid, &pid, -1, memory_order_acq_rel,
                        memory_order_relaxed))
        atomic_store_explicit(&stall_site[STALL_IRQ_DISPATCH].release, true,
                              memory_order_release);
}

/* The STALL_IRQ_CLAIM mode. */
static atomic_uint irq_claim_mode;

struct irq_target_watch {
    interrupt_t *itp;
    thread_t *target;
};

static bool irq_target_moved_on(void *arg)
{
    const struct irq_target_watch *w = arg;

    return __atomic_load_n(&w->itp->thread, __ATOMIC_ACQUIRE) != w->target;
}

/* Called from the PLIC dispatch in trap context once it has loaded target, the
 * thread of IST attachment itp, and before it wakes it or marks it pending.
 */
void inject_irq_target_stall(interrupt_t *itp, thread_t *target)
{
    struct irq_target_watch w = {itp, target};

    if (atomic_load_explicit(&stall_site[STALL_IRQ_TARGET].pid,
                             memory_order_relaxed) >= 0)
        (void) inject_stall_pred(STALL_IRQ_TARGET, target->process->pid, NULL,
                                 NULL, irq_target_moved_on, &w);
}

/* The IST waits and has switched away, so its wait has looked for the mark. */
static bool irq_mark_waiting(void *arg)
{
    const thread_t *ist = arg;

    return __atomic_load_n(&ist->state, __ATOMIC_ACQUIRE) == STATE_INTR &&
           !thread_current_elsewhere(ist, get_cpunum());
}

/* Called by an interrupt delivery that found target not waiting, before it
 * marks the interrupt pending on it. Trap context, or a kernel call holding
 * intr_attach_slock and a vec_slock (the hand-over replay).
 */
void inject_irq_mark_stall(thread_t *target)
{
    if (atomic_load_explicit(&stall_site[STALL_IRQ_MARK].pid,
                             memory_order_relaxed) >= 0)
        (void) inject_stall_pred(STALL_IRQ_MARK, target->process->pid, NULL,
                                 NULL, irq_mark_waiting, target);
}

struct irq_claim_watch {
    intr_level_t *ilp;
    interrupt_t *head;
    int mode; /* -1 until the first look */
};

/* Mode 1 waits for another attachment, not for an empty queue. The mode is read
 * here on the first look, once the hold is taken, so it is the one its arm
 * published, and an arm made during the hold does not change it.
 */
static bool irq_claim_moved_on(void *arg)
{
    struct irq_claim_watch *w = arg;
    interrupt_t *now = __atomic_load_n(&w->ilp->queue, __ATOMIC_ACQUIRE);

    if (w->mode < 0)
        w->mode =
            (int) atomic_load_explicit(&irq_claim_mode, memory_order_acquire);
    return now != w->head && (now || !w->mode);
}

/* Called by the PLIC dispatch's claim (interrupt_mask_claim) in trap context
 * before it takes intr_slock. The first attachment is read without the lock:
 * none is freed while this hart is in the interrupt (interrupt_reap and
 * interrupt_detach_owned flush before the free), so its thread and process stay
 * readable.
 */
void inject_irq_claim_stall(intr_level_t *ilp)
{
    struct irq_claim_watch w = {
        ilp, __atomic_load_n(&ilp->queue, __ATOMIC_ACQUIRE), -1};

    if (atomic_load_explicit(&stall_site[STALL_IRQ_CLAIM].pid,
                             memory_order_relaxed) >= 0 &&
        w.head && w.head->thread)
        (void) inject_stall_pred(STALL_IRQ_CLAIM, w.head->thread->process->pid,
                                 NULL, NULL, irq_claim_moved_on, &w);
}

/* Called from ksys_thread_cancel between its read of a foreign target's wait
 * and the cancel it posts.
 */
void inject_cancel_stall(thread_t *thp)
{
    inject_stall_once(STALL_CANCEL, thp->process, NULL);
}

void inject_sync_waker_stall(thread_t *thp)
{
    inject_stall_once(STALL_SYNC_WAKER, thp->process, thp);
}

/* Hold thp at site if it is the thread the site waits for. */
static void inject_stall_tid(enum inject_site site, thread_t *thp)
{
    if (thp->tid + 1 ==
        atomic_load_explicit(inject_arm_tid(site), memory_order_acquire))
        inject_stall_once(site, thp->process, NULL);
}

/* Called by a thread about to publish a blocked state, after the pending checks
 * of its kernel call. Callers may hold a sync chain lock. Called by a hart that
 * has taken thp off another hart's run queue, between the two dispatch locks.
 * Holds no lock.
 */
void inject_steal_stall(thread_t *thp)
{
    inject_stall_tid(STALL_STEAL, thp);
}

/* Called by adjust_priority with a READY thp requeued at its new priority and
 * that run queue locked.
 */
void inject_reprio_stall(thread_t *thp)
{
    inject_stall_tid(STALL_REPRIO, thp);
}

/* Called with the queue of thp looked up and not locked. */
void inject_reprio_lock_stall(thread_t *thp)
{
    inject_stall_tid(STALL_REPRIO_LOCK, thp);
}

/* Called by ready() with thp READY, not yet linked on the queue it has locked.
 */
void inject_ready_link_stall(thread_t *thp)
{
    inject_stall_tid(STALL_READY_LINK, thp);
}

void inject_block_stall(thread_t *thp)
{
    inject_stall_tid(STALL_BLOCK, thp);
}

/* Called by a reply, an error or a follow-up copy after the rcvid lookup,
 * before it reads received->channel: hold the caller there until a channel
 * destroy on another hart has detached the connection (or the armed time
 * passes), so the caller reads the cleared field every time, not once in a long
 * soak. The caller's RCU-sched section keeps the destroyer from freeing the
 * channel meanwhile, as it does without the stall.
 */
static atomic_bool reply_claim_detached; /* the last stall ended on a detach */

void inject_reply_claim_stall(const connect_t *received)
{
    thread_t *act = get_active_thread(get_cpunum());

    if (act && inject_stall_until(STALL_REPLY_CLAIM, act->process, NULL,
                                  (void *const volatile *) &received->channel))
        atomic_store_explicit(
            &reply_claim_detached,
            !__atomic_load_n(&received->channel, __ATOMIC_ACQUIRE),
            memory_order_release);
}

static atomic_uint
    stall_send_pick_tid; /* pthread_t STALL_SEND_PICK waits for */

/* Called by a send that has looked for a receiver and dropped the lock. */
void inject_send_pick_window(const thread_t *act)
{
    if (act->tid + 1 ==
        atomic_load_explicit(&stall_send_pick_tid, memory_order_acquire))
        (void) inject_stall_until(STALL_SEND_PICK, act->process, NULL, NULL);
}

static atomic_uint stall_cap_peek_tid; /* pthread_t STALL_CAP_PEEK waits for */

/* Called between the copy of a long message and the look at its head. */
void inject_cap_peek_window(const thread_t *act)
{
    if (act->tid + 1 ==
        atomic_load_explicit(&stall_cap_peek_tid, memory_order_acquire))
        (void) inject_stall_until(STALL_CAP_PEEK, act->process, NULL, NULL);
}

/* The pthread_t STALL_CAP_SWEEP waits for. */
static atomic_uint stall_cap_sweep_tid;

/* Called by cap_revoke_object_all_tables once it has revoked in swept's table:
 * hold the walk there when that is the walking thread's own.
 */
void inject_cap_sweep_window(const process_t *swept)
{
    const thread_t *act = get_active_thread(get_cpunum());

    if (act && act->process == swept &&
        act->tid + 1 ==
            atomic_load_explicit(&stall_cap_sweep_tid, memory_order_acquire))
        inject_stall_once(STALL_CAP_SWEEP, swept, NULL);
}

/* Called by msg_readv with its claim on the client taken: hold it. */
void inject_claim_held(void)
{
    thread_t *act = get_active_thread(get_cpunum());

    if (act)
        (void) inject_stall_until(STALL_CLAIM_HELD, act->process, NULL, NULL);
}

/* HOLD_EXIT_DESTROY: the process whose thread destruction is held, and until
 * when (r_time).
 */
static atomic_int exit_hold_pid = -1;
static _Atomic uint64_t exit_hold_end;

/* SLOW_REAP: the arm, the parent whose next exiting child is held in the high
 * half and for how long (ms) in the low (0: none), taken whole by one exit; and
 * the process that armed it, which is no candidate.
 */
static atomic_ullong slow_reap_arm;
static atomic_int slow_reap_caller;

/* The pid of prp's parent, or 0. */
static pid_t inject_parent_pid(const process_t *prp)
{
    const process_t *parent;
    pid_t ppid;

    rcu_read_lock(&process_rcu);
    parent = __atomic_load_n(&prp->parent, __ATOMIC_ACQUIRE);
    ppid = parent ? parent->pid : 0;
    rcu_read_unlock(&process_rcu);
    return ppid;
}

/* Whether kext_exit_destroy_threads must ask for another pass for prp. */
bool inject_exit_destroy_held(const process_t *prp)
{
    unsigned long long arm =
        atomic_load_explicit(&slow_reap_arm, memory_order_acquire);
    int pid;

    /* SLOW_REAP: the first matching exit takes the arm and becomes the hold. */
    if (arm &&
        prp->pid !=
            atomic_load_explicit(&slow_reap_caller, memory_order_relaxed) &&
        inject_parent_pid(prp) == (pid_t) (arm >> 32) &&
        atomic_compare_exchange_strong_explicit(&slow_reap_arm, &arm, 0,
                                                memory_order_acq_rel,
                                                memory_order_relaxed)) {
        atomic_store_explicit(
            &exit_hold_end,
            r_time() + (arm & 0xffffffffU) * (qtimeptr->cycles_per_sec / 1000),
            memory_order_relaxed);
        atomic_store_explicit(&exit_hold_pid, prp->pid, memory_order_release);
    }
    pid = atomic_load_explicit(&exit_hold_pid, memory_order_acquire);
    if (pid < 0 || prp->pid != pid)
        return false;
    if (r_time() < atomic_load_explicit(&exit_hold_end, memory_order_relaxed))
        return true;
    (void) atomic_compare_exchange_strong_explicit(
        &exit_hold_pid, &pid, -1, memory_order_acq_rel, memory_order_relaxed);
    return false;
}

/* HOLD_EXIT_THREAD: the process (-1: none) and thread (pthread_t) an exit
 * leaves alone, and until when (r_time; 0 until disarmed).
 */
static atomic_int exit_thread_hold_pid = -1;
static atomic_uint exit_thread_hold_tid;
static _Atomic uint64_t exit_thread_hold_end;

/* Whether an exit's destroy pass must leave thread thp of prp alone. */
bool inject_exit_thread_held(const process_t *prp, const thread_t *thp)
{
    int pid = atomic_load_explicit(&exit_thread_hold_pid, memory_order_acquire);
    uint64_t end;

    if (pid < 0 || prp->pid != pid ||
        thp->tid + 1 !=
            atomic_load_explicit(&exit_thread_hold_tid, memory_order_relaxed))
        return false;

    /* An expired hold is left armed, and harmless, until the next arm. */
    end = atomic_load_explicit(&exit_thread_hold_end, memory_order_relaxed);
    return !end || r_time() < end;
}

/* ABANDON_EXEC: the process whose next exec is given up, how far that exec has
 * got (0 armed, 1 its begin step has been asked to run again), and from stage 1
 * the shell that names it. An exec that fails on its own once at stage 1 (its
 * caller died) leaves the arm unmatched: a later exec has another shell.
 */
static atomic_int abandon_exec_pid = -1;
static atomic_int abandon_exec_stage;
static atomic_int abandon_exec_shell = -1;

/* Whether the begin step of an exec in prp (shell its loader shell's pid), its
 * work done, must ask to be made again: the first call of the exec ABANDON_EXEC
 * armed.
 */
bool inject_exec_begin_again(const process_t *prp, pid_t shell)
{
    int pid = atomic_load_explicit(&abandon_exec_pid, memory_order_acquire);
    int from = 0;

    if (pid < 0 || prp->pid != pid ||
        !atomic_compare_exchange_strong_explicit(&abandon_exec_stage, &from, 1,
                                                 memory_order_acq_rel,
                                                 memory_order_relaxed))
        return false;
    atomic_store_explicit(&abandon_exec_shell, shell, memory_order_release);
    return true;
}

/* Whether this call of the begin step of an exec in prp must find the loader
 * shell gone: the call after the one inject_exec_begin_again held, of the same
 * exec. Disarms.
 */
bool inject_exec_begin_gone(const process_t *prp, pid_t shell)
{
    int pid = atomic_load_explicit(&abandon_exec_pid, memory_order_acquire);
    int from = 1;

    if (pid < 0 || prp->pid != pid ||
        atomic_load_explicit(&abandon_exec_shell, memory_order_acquire) !=
            shell ||
        !atomic_compare_exchange_strong_explicit(&abandon_exec_stage, &from, 2,
                                                 memory_order_acq_rel,
                                                 memory_order_relaxed))
        return false;
    atomic_store_explicit(&abandon_exec_pid, -1, memory_order_release);
    return true;
}

/* Called by force_ready when it finds thp claimed, before it hands its wake
 * over: let the claimer that inject_claim_held() holds go, and give it time to
 * release the claim.
 */
void inject_force_ready_claimed(thread_t *thp)
{
    int pid = atomic_load_explicit(&stall_site[STALL_FORCE_CLAIMED].pid,
                                   memory_order_acquire);
    uint64_t end;

    if (pid < 0 || thp->process->pid != pid)
        return;
    end = atomic_load_explicit(&stall_site[STALL_FORCE_CLAIMED].ms,
                               memory_order_relaxed);
    if (!atomic_compare_exchange_strong_explicit(
            &stall_site[STALL_FORCE_CLAIMED].pid, &pid, -1,
            memory_order_acq_rel, memory_order_relaxed))
        return;
    end = r_time() + end * (qtimeptr->cycles_per_sec / 1000);
    atomic_store_explicit(&stall_site[STALL_FORCE_CLAIMED].taken, true,
                          memory_order_release);
    atomic_store_explicit(&stall_site[STALL_CLAIM_HELD].release, true,
                          memory_order_release);
    inject_spin_begin();
    while ((thp->internal_flags & RTMUX_ITF_MSG_DELIVERY) && r_time() < end)
        __asm__ volatile("" ::: "memory");
    inject_spin_end();
}

static bool inject_wake_deferred(void *raw)
{
    const thread_t *thp = raw;

    return __atomic_load_n(&thp->internal_flags, __ATOMIC_ACQUIRE) &
           RTMUX_ITF_MSG_FORCE_RDY;
}

/* Called by a notification delivery that has claimed the waiting receiver thp
 * and not yet taken it off its queue.
 */
void inject_notification_claim_window(const thread_t *thp)
{
    (void) inject_stall_pred(STALL_NOTIFY_CLAIM, thp->process->pid, NULL, NULL,
                             inject_wake_deferred, (void *) thp);
}

static bool inject_receive_parked(void *raw)
{
    const thread_t *thp = raw;

    return __atomic_load_n(&thp->state, __ATOMIC_ACQUIRE) == STATE_RECEIVE &&
           !(__atomic_load_n(&thp->internal_flags, __ATOMIC_ACQUIRE) &
             RTMUX_ITF_WAIT_PENDING);
}

/* Called by a notification delivery that has taken the receiver thp off its
 * queue and dropped its claim, before the status is stored.
 */
void inject_notification_status_window(const thread_t *thp)
{
    inject_stall_once(STALL_NOTIFY_STATUS, thp->process, NULL);
}

/* A thread as one word, its process above its tid; 0 without a process. */
static unsigned long long inject_thread_key(const thread_t *thp)
{
    return thp->process
               ? (unsigned long long) thp->process->pid << 32 | (thp->tid + 1)
               : 0;
}

/* The thread whose sporadic steps are counted (inject_thread_key), 0 for none.
 */
static atomic_ullong ss_watched;
static atomic_uint ss_counter[INJECT_SS_IDLE + 1];

static bool inject_ss_watched(const thread_t *thp)
{
    return atomic_load_explicit(&ss_watched, memory_order_acquire) ==
           inject_thread_key(thp);
}

/* Called with the replenishment lock held, the budget of thp just refilled, due
 * at due.
 */
void inject_note_ss_replenish(const thread_t *thp, uint64_t due)
{
    uint64_t now;
    unsigned late;

    if (!inject_ss_watched(thp))
        return;
    snap_time(&now, 0);
    late = now > due ? (unsigned) ((now - due) / 1000000U) : 0;
    if (late > atomic_load_explicit(&ss_counter[INJECT_SS_LATE_MS],
                                    memory_order_relaxed))
        atomic_store_explicit(&ss_counter[INJECT_SS_LATE_MS], late,
                              memory_order_relaxed);
    if (!get_active_thread(get_cpunum()) ||
        get_active_thread(get_cpunum()) == get_pcpu()->pc_idle_thp)
        atomic_fetch_add_explicit(&ss_counter[INJECT_SS_IDLE], 1,
                                  memory_order_relaxed);
    atomic_fetch_add_explicit(&ss_counter[INJECT_SS_REPLENISHED], 1,
                              memory_order_release);
}

/* A block or an expiry of thp has been charged, or found not to be. */
void inject_note_ss_charge(const thread_t *thp)
{
    if (inject_ss_watched(thp))
        atomic_fetch_add_explicit(&ss_counter[INJECT_SS_CHARGES], 1,
                                  memory_order_release);
}

struct inject_ss_wait {
    unsigned counter, from;
};

static bool inject_ss_counted(void *raw)
{
    const struct inject_ss_wait *w = raw;

    return atomic_load_explicit(&ss_counter[w->counter],
                                memory_order_acquire) != w->from;
}

static void inject_ss_window(const thread_t *thp,
                             enum inject_site site,
                             unsigned counter)
{
    struct inject_ss_wait w = {.counter = counter};

    if (!inject_ss_watched(thp))
        return;
    w.from = atomic_load_explicit(&ss_counter[counter], memory_order_acquire);
    (void) inject_stall_pred(site, thp->process->pid, NULL, NULL,
                             inject_ss_counted, &w);
}

void inject_ss_drop_window(const thread_t *thp)
{
    inject_ss_window(thp, STALL_SS_DROP, INJECT_SS_REPLENISHED);
}

void inject_ss_restore_window(const thread_t *thp)
{
    if (thp != get_active_thread(get_cpunum()))
        inject_ss_window(thp, STALL_SS_RESTORE, INJECT_SS_CHARGES);
}

/* INJECT_SEEN_READY_*, and the harts in the window, whose hold goes by it: it
 * is not armed anew meanwhile.
 */
static atomic_uint seen_ready_until;
static atomic_uint seen_ready_harts;

static bool inject_seen_ready_done(void *raw)
{
    const thread_t *thp = raw;
    unsigned state = __atomic_load_n(&thp->state, __ATOMIC_ACQUIRE);

    switch (atomic_load_explicit(&seen_ready_until, memory_order_relaxed)) {
    case INJECT_SEEN_READY_PARKED:
        return inject_receive_parked(raw);
    case INJECT_SEEN_READY_COPY:
        return state != STATE_READY && state != STATE_RUNNING &&
               __atomic_load_n(&thp->restart, __ATOMIC_ACQUIRE);
    case INJECT_SEEN_READY_DEAD:
        return state == STATE_DEAD;
    default:
        return true;
    }
}

/* Called by force_ready once it has read thp as ready and before it looks at
 * thp's flags.
 */
void inject_force_ready_seen_ready(thread_t *thp)
{
    if (atomic_load_explicit(&stall_site[STALL_SEEN_READY].pid,
                             memory_order_relaxed) != thp->process->pid)
        return;

    /* Counted before the arm is claimed: one that finds the site disarmed and
     * no hart here has no hold to disturb.
     */
    atomic_fetch_add(&seen_ready_harts, 1);
    if (inject_stall_pred(STALL_SEEN_READY, thp->process->pid, NULL, NULL,
                          inject_seen_ready_done, thp) &&
        atomic_load_explicit(&stall_site[STALL_SEEN_READY].done_seen,
                             memory_order_acquire) &&
        atomic_load_explicit(&seen_ready_until, memory_order_relaxed) !=
            INJECT_SEEN_READY_COPY)
        ITF_SET(thp, RTMUX_ITF_MSG_FORCE_RDY);
    atomic_fetch_sub(&seen_ready_harts, 1);
}

/* Claim the one-shot stall armed at site for prp and spin until thp has one of
 * the internal flags in bits set, the site is released, or its time passes.
 */
static void inject_stall_for_flags(enum inject_site site,
                                   const process_t *prp,
                                   const thread_t *thp,
                                   unsigned bits)
{
    uint64_t end;

    if (!inject_stall_claim(site, prp, &end))
        return;
    atomic_store_explicit(&stall_site[site].taken, true, memory_order_release);
    inject_spin_begin();
    while (!(__atomic_load_n(&thp->internal_flags, __ATOMIC_ACQUIRE) & bits) &&
           !atomic_load_explicit(&stall_site[site].release,
                                 memory_order_acquire) &&
           r_time() < end)
        __asm__ volatile("" ::: "memory");
    inject_spin_end();
}

/* Called by force_ready on a reply-blocked thp before it takes the channel lock
 * to test the claim and decide on thp's unblock notification: wait for a reply
 * to claim thp (at once, if one already has).
 */
void inject_unblock_force_window(thread_t *thp)
{
    inject_stall_for_flags(STALL_UNBLOCK_FORCE, thp->process, thp,
                           RTMUX_ITF_MSG_DELIVERY);
}

/* Called by a reply or an error that has claimed client and looked for its
 * unblock notification: wait for a timeout to mark one queued.
 */
void inject_unblock_reply_window(const thread_t *client)
{
    thread_t *act = get_active_thread(get_cpunum());

    if (act)
        inject_stall_for_flags(STALL_UNBLOCK_REPLY, act->process, client,
                               RTMUX_ITF_UNBLOCK_QUEUED);
}

/* SLOW_KPAGE_ZERO: the roottask thread it caught, its delay and the pages left.
 */
static _Atomic(const thread_t *) kpage_zero_thr;
static atomic_uint kpage_zero_us, kpage_zero_left;
/* High half is PID+1, low half is calls to skip. 0 is disarmed, 1 consumed. */
static atomic_uint_fast64_t kpage_zero_fail;

bool inject_kpage_zero_fail(const thread_t *act)
{
    uint_fast64_t state =
        atomic_load_explicit(&kpage_zero_fail, memory_order_acquire);
    const thread_t *client;

    if ((state >> 32) == 0)
        return false;
    client = __atomic_load_n(&act->client, __ATOMIC_ACQUIRE);

    while ((state >> 32) != 0 && client &&
           (state >> 32) == (uint64_t) client->process->pid + 1) {
        bool fail = (uint32_t) state == 0;
        uint_fast64_t next = fail ? 1 : state - 1;
        if (atomic_compare_exchange_weak_explicit(&kpage_zero_fail, &state,
                                                  next, memory_order_acq_rel,
                                                  memory_order_acquire)) {
            return fail;
        }
    }
    return false;
}

/* Called by kext_kpage_zero, on the roottask thread that zeroes a page. */
void inject_kpage_zero_slow(const thread_t *act)
{
    const thread_t *thr =
        atomic_load_explicit(&kpage_zero_thr, memory_order_acquire);
    uint64_t end;

    if (!thr) {
        int pid = atomic_load_explicit(&stall_site[STALL_KPAGE_ZERO].pid,
                                       memory_order_acquire);
        const thread_t *client =
            __atomic_load_n(&act->client, __ATOMIC_ACQUIRE);

        if (pid < 0 || !client || client->process->pid != pid ||
            !atomic_compare_exchange_strong_explicit(
                &stall_site[STALL_KPAGE_ZERO].pid, &pid, -1,
                memory_order_acq_rel, memory_order_relaxed))
            return;
        atomic_store_explicit(&kpage_zero_thr, act, memory_order_release);
        atomic_store_explicit(&stall_site[STALL_KPAGE_ZERO].taken, true,
                              memory_order_release);
    } else if (thr != act) {
        return;
    }
    if (atomic_load_explicit(&stall_site[STALL_KPAGE_ZERO].release,
                             memory_order_acquire) ||
        !atomic_load_explicit(&kpage_zero_left, memory_order_relaxed)) {
        atomic_store_explicit(&kpage_zero_thr, NULL, memory_order_release);
        return;
    }
    atomic_fetch_sub_explicit(&kpage_zero_left, 1, memory_order_relaxed);
    end = r_time() + (uint64_t) atomic_load_explicit(&kpage_zero_us,
                                                     memory_order_relaxed) *
                         (qtimeptr->cycles_per_sec / 1000000);
    inject_spin_begin();
    while (r_time() < end)
        __asm__ volatile("" ::: "memory");
    inject_spin_end();
}

/* Called by thread_create once the new thread is published, before it is
 * counted active: hold that window open for an armed process.
 */
void inject_thread_create_published(const process_t *prp)
{
    inject_stall_once(STALL_THREAD_CREATE, prp, NULL);
}

/* Called by set_runmask once it has readied a calling thread of prp it moved
 * off this hart.
 */
void inject_runmask_move_window(const process_t *prp)
{
    inject_stall_once(STALL_RUNMASK_MOVE, prp, NULL);
}

/* Called by timer_settime with the timer off the wheel and its lock held. */
void inject_timer_settime_window(const process_t *prp)
{
    inject_stall_once(STALL_TIMER_SETTIME, prp, NULL);
}

/* Called by a notification send that has queued and dropped the channel lock,
 * before it lends the notification's priority. Only a kernel call holds: in an
 * interrupt the active thread is whichever one the interrupt found.
 */
void inject_notification_lend_window(void)
{
    thread_t *act;

    if (in_interrupt())
        return;
    act = get_active_thread(get_cpunum());
    if (act)
        inject_stall_once(STALL_NOTIFICATION_LEND, act->process, NULL);
}

/* Called by a message send that has handed its message to a waiting receiver of
 * prp and dropped the channel lock, before the receiver runs.
 */
void inject_send_handoff_window(const process_t *prp)
{
    inject_stall_once(STALL_SEND_HANDOFF, prp, NULL);
}

/* Called by a send for a virtual thread, from a thread of prp, once it has
 * readied the receiver it handed the message to.
 */
static atomic_uint netcon_window_hart; /* 1 + the hart that took the hold */

/* A hold that expired on its own is not marked: the test may not have armed
 * what it watches for by then.
 */
void inject_netcon_ready_window(const process_t *prp)
{
    if (inject_stall_until(STALL_NETCON_READY, prp, NULL, NULL) &&
        atomic_load_explicit(&stall_site[STALL_NETCON_READY].released_seen,
                             memory_order_relaxed))
        atomic_store_explicit(&netcon_window_hart, get_cpunum() + 1,
                              memory_order_relaxed);
}

/* Called by a reply, error or channel destroy of a thread of prp before it ends
 * a virtual thread's send.
 */
void inject_remote_end_window(const process_t *prp)
{
    inject_stall_once(STALL_REMOTE_END, prp, NULL);
}

/* The send that took the hold is past the old arm (INJECT_SITE_NETCON_PASSED);
 * the hart runs it from the window to here without a switch.
 */
void inject_netcon_ready_passed(void)
{
    unsigned hart = get_cpunum() + 1;

    if (atomic_load_explicit(&netcon_window_hart, memory_order_relaxed) ==
        hart) {
        atomic_store_explicit(&netcon_window_hart, 0, memory_order_relaxed);
        atomic_store_explicit(&stall_site[STALL_NETCON_READY].finished, true,
                              memory_order_release);
    }
}

/* How many thread exits of a held process overlapped its hold (EXIT_OVERLAPS):
 * for STALL_EXIT_HEIR, an exit call that began during the hold; for
 * STALL_THREAD_COUNTED and STALL_THREAD_CREATE, an exit hand-over that ended
 * during it.
 */
static atomic_uint exit_overlaps;

/* Count an exit of prp when site is holding prp now. */
static void inject_exit_overlap_note(enum inject_site site,
                                     const process_t *prp)
{
    if (atomic_load_explicit(&stall_site[site].holding, memory_order_acquire) ==
        prp->pid + 1)
        atomic_fetch_add_explicit(&exit_overlaps, 1, memory_order_relaxed);
}

/* Called by an exiting thread that has picked the thread prp->valid_thp passes
 * to, before it stores it.
 */
void inject_exit_heir_window(const process_t *prp)
{
    inject_stall_once(STALL_EXIT_HEIR, prp, NULL);
}

/* Called by a channel destroy of prp that has taken a server connection out of
 * chancons and seen it still linked, before it clears the connection's channel.
 */
void inject_chan_destroy_window(const process_t *prp)
{
    inject_stall_once(STALL_CHAN_DESTROY, prp, NULL);
}

/* POISON_PROCESS: the pid armed (-1: none) and the soul held, poisoned. The
 * lock, a leaf of the debug class, serializes the arm, the hold, the check and
 * the release, so a soul is never checked while another party frees it; a soul
 * taken out of the slot is freed after the lock is dropped.
 */
#define INJECT_POISON_BYTE 0x6d /* what the heap free (_sfree) writes */
static kspinlock_t poison_hold_slock = {
    .spin.name = "poison_hold_slock",
    .class_id = LOCK_CLASS_DEBUG,
    .owner_hart = 0xFF,
};
static int poison_pid = -1; /* atomic: read unlocked by the destroy hook */
static process_t *poison_held;

/* Crash unless p, a held soul, is still all poison, naming the first byte that
 * is not.
 */
static void inject_poison_check(const process_t *p)
{
    const unsigned char *b = (const unsigned char *) p;

    for (size_t i = 0; i < sizeof(*p); i++)
        if (b[i] != INJECT_POISON_BYTE)
            crash_halt(
                "poison: freed process %p written after free at "
                "offset %#lx: %#x\n",
                (const void *) p, (unsigned long) i, (unsigned) b[i]);
}

/* Take the held soul out and check it, under poison_hold_slock. The caller
 * frees what this returns once it has dropped the lock.
 */
static process_t *inject_poison_take(void)
{
    process_t *p = poison_held;

    poison_held = NULL;
    if (p)
        inject_poison_check(p);
    return p;
}

static void inject_poison_free(process_t *p)
{
    if (p)
        object_free(NULL, &process_souls, p);
}

/* Called by kext_process_destroy instead of freeing prp's soul; pid_was is the
 * pid it had (prp->pid is already 0 here: the destroy cleared it).
 *
 * Returns true when the soul was poisoned and is held (the caller must not free
 * it).
 */
bool inject_process_soul_hold(process_t *prp, pid_t pid_was)
{
    process_t *old;

    if (__atomic_load_n(&poison_pid, __ATOMIC_RELAXED) != pid_was)
        return false; /* the common case: not armed for this one */
    kspinlock_lock(&poison_hold_slock);
    if (poison_pid < 0 || pid_was != poison_pid) {
        kspinlock_unlock(&poison_hold_slock);
        return false;
    }
    __atomic_store_n(&poison_pid, -1, __ATOMIC_RELAXED);
    memset(prp, INJECT_POISON_BYTE, sizeof(*prp));
    old = inject_poison_take(); /* one held at a time */
    poison_held = prp;
    kspinlock_unlock(&poison_hold_slock);
    inject_poison_free(old);
    return true;
}

static int inject_poison_process(uint64_t pid, uint64_t mode)
{
    process_t *p = NULL;
    int ret = EOK;

    if (mode == INJECT_POISON_ARM && (pid == 0 || pid > INT32_MAX))
        return EINVAL;
    kspinlock_lock(&poison_hold_slock);
    switch (mode) {
    case INJECT_POISON_ARM:
        p = inject_poison_take();
        __atomic_store_n(&poison_pid, (int) pid, __ATOMIC_RELAXED);
        break;
    case INJECT_POISON_STATUS:
        if (poison_held)
            inject_poison_check(poison_held);
        ret = poison_held != NULL;
        break;
    case INJECT_POISON_RELEASE: /* and disarm: no later destroy is held */
        ret = poison_held != NULL;
        p = inject_poison_take();
        __atomic_store_n(&poison_pid, -1, __ATOMIC_RELAXED);
        break;
    default:
        ret = EINVAL;
        break;
    }
    kspinlock_unlock(&poison_hold_slock);
    inject_poison_free(p);
    return ret;
}

/* STALL_REMOTE_PIN: what the last hold found as it ended (op comment), in the
 * low two bits, under the arm's generation: a hold publishes only into the arm
 * it was taken under, never into a later one.
 */
static atomic_uint remote_pin_seen;

/* Whether the process soul arg was poisoned and held: freed. */
static bool inject_remote_pin_freed(void *arg)
{
    bool freed;

    kspinlock_lock(&poison_hold_slock);
    freed = poison_held == arg;
    kspinlock_unlock(&poison_hold_slock);
    return freed;
}

/* Called by connect attach to a remote node once it has read the service
 * process srv and before it pins it. The hold ends early if srv is freed.
 */
void inject_remote_pin_window(const process_t *act_prp, const process_t *srv)
{
    unsigned armed =
        atomic_load_explicit(&remote_pin_seen, memory_order_acquire) & ~3u;

    if (!inject_stall_pred(STALL_REMOTE_PIN, act_prp ? act_prp->pid : -1, NULL,
                           NULL, inject_remote_pin_freed, (void *) srv))
        return;
    (void) atomic_compare_exchange_strong_explicit(
        &remote_pin_seen, &armed,
        armed | (inject_remote_pin_freed((void *) srv) ? 2u : 1u),
        memory_order_release, memory_order_relaxed);
}

void inject_attach_publish_window(const process_t *prp)
{
    inject_stall_once(STALL_ATTACH_PUBLISH, prp, NULL);
}

/* Called by msg_deliver_event and msg_verify_event of prp once they have copied
 * the event. An unmap of its page meanwhile waits for this hart's flush, which
 * the hold keeps off, so flush here as a TLB eviction could: the old
 * translation would otherwise hide a second read of the page.
 */
void inject_event_copied_window(const process_t *prp)
{
    if (inject_stall_until(STALL_EVENT_COPIED, prp, NULL, NULL))
        sfence_vma();
}

/* Called by a connect detach of prp that has claimed its slot, and after each
 * thread it wakes. The preempt sites leave a preemption pending, which the
 * detach's next checkpoint takes.
 */
void inject_detach_window(const process_t *prp, bool woke)
{
    if (!woke)
        inject_stall_once(STALL_DETACH, prp, NULL);
    if (inject_stall_until(woke ? STALL_DETACH_WOKE : STALL_DETACH_PREEMPT, prp,
                           NULL, NULL))
        pcpu_array[get_cpunum()].pc_pending_preempt_prio = UINT8_MAX;
}

void inject_keydata_window(const process_t *prp)
{
    inject_stall_once(STALL_KEYDATA, prp, NULL);
}

/* FAIL_NEXT_CRED_ALLOC: the pid armed (-1: none). */
static atomic_int cred_fail_pid = -1;

/* Called by cred_set before it makes a new credential for a change made for
 * process prp.
 */
bool inject_cred_alloc_fails(const process_t *prp)
{
    int pid = atomic_load_explicit(&cred_fail_pid, memory_order_acquire);

    if (pid < 0 || prp->pid != pid ||
        !atomic_compare_exchange_strong_explicit(&cred_fail_pid, &pid, -1,
                                                 memory_order_acq_rel,
                                                 memory_order_relaxed))
        return false;
    atomic_store_explicit(&consumed, 1, memory_order_release);
    return true;
}

/* SOUL_GROW_CHECK: the armed pool (KSTAT_SOUL_COUNT: none), its process, the
 * answer (0: not run yet) and the arm it belongs to. The lock, a leaf of the
 * debug class, makes the arm, the claim and the answer whole; the grow itself
 * runs with it dropped.
 */
static kspinlock_t grow_slock = {
    .spin.name = "grow_slock",
    .class_id = LOCK_CLASS_DEBUG,
    .owner_hart = 0xFF,
};
static unsigned grow_soul = KSTAT_SOUL_COUNT; /* atomic: read unlocked */
static int grow_pid;
static int grow_seen;
static unsigned grow_gen; /* bumped by each arm */

/* Called by object_alloc: grow the armed pool once, before the pop, and note
 * the kspinlocks this hart holds there.
 */
void inject_soul_grow_check(process_t *prp, soul_t *soulp)
{
    static soul_t *const pools[KSTAT_SOUL_COUNT] = {
#define KSTAT_SOUL_PTR(name, var) [KSTAT_SOUL_##name] = &var,
        KSTAT_SOUL_LIST(KSTAT_SOUL_PTR)
#undef KSTAT_SOUL_PTR
    };
    unsigned depth, gen, pool;
    bool grown;

    if (!prp ||
        __atomic_load_n(&grow_soul, __ATOMIC_RELAXED) >= KSTAT_SOUL_COUNT)
        return; /* the common case: nothing armed */
    depth = pcpu_array[get_cpunum()].pc_kspin_depth; /* before grow_slock */
    kspinlock_lock(&grow_slock);
    pool = __atomic_load_n(&grow_soul, __ATOMIC_RELAXED);
    if (pool >= KSTAT_SOUL_COUNT || pools[pool] != soulp ||
        prp->pid != grow_pid) {
        kspinlock_unlock(&grow_slock);
        return;
    }
    __atomic_store_n(&grow_soul, KSTAT_SOUL_COUNT, __ATOMIC_RELAXED);
    gen = grow_gen;
    kspinlock_unlock(&grow_slock);
    grown = object_grow(soulp);
    kspinlock_lock(&grow_slock);
    if (grow_gen == gen)
        grow_seen = grown ? (int) depth + 1 : SOUL_GROW_FAILED;
    kspinlock_unlock(&grow_slock);
}

/* SOUL_GROW_CHECK(pool, pid) arms it; SOUL_GROW_CHECK(KSTAT_SOUL_COUNT, 0)
 * reads the answer.
 */
static int inject_soul_grow_op(uint64_t pool, uint64_t pid)
{
    int ret = EOK;

    if (pool != KSTAT_SOUL_COUNT &&
        (pool > KSTAT_SOUL_COUNT || pid == 0 || pid > INT32_MAX))
        return EINVAL;
    kspinlock_lock(&grow_slock);
    if (pool == KSTAT_SOUL_COUNT) {
        ret = grow_seen;
    } else {
        grow_gen++;
        grow_seen = 0;
        grow_pid = (int) pid;
        __atomic_store_n(&grow_soul, (unsigned) pool, __ATOMIC_RELAXED);
    }
    kspinlock_unlock(&grow_slock);
    return ret;
}

/* The STALL_FORCE_JOIN hold's end test: the held thread is dead. Seen inside
 * the hold, that is what INJECT_SITE_FORCE_JOIN_DEAD reports; a hold released
 * or run out first leaves it unset, and a read after the hold could find the
 * soul already reused.
 */
static bool inject_thread_dead(void *arg)
{
    if (__atomic_load_n(&((const thread_t *) arg)->state, __ATOMIC_ACQUIRE) !=
        STATE_DEAD)
        return false;
    atomic_store_explicit(&stall_site[STALL_FORCE_JOIN].finished, true,
                          memory_order_release);
    return true;
}

/* Called by force_ready for a thread it read waiting for a thread, before it
 * takes vec_slock to claim that wait. A caller inside thread_destroy holds the
 * thread's destroy claim, which its self-reap waits for before it can die: that
 * one is passed over, and the stall stays armed for the next.
 */
void inject_force_join_window(const thread_t *thp)
{
    if (__atomic_load_n(&thp->destroy_claim, __ATOMIC_ACQUIRE))
        return;
    (void) inject_stall_pred(STALL_FORCE_JOIN, thp->process->pid, NULL, NULL,
                             inject_thread_dead, (void *) thp);
}

/* Called by a thread-exit kernel call before it takes its process's vec_slock,
 * which a STALL_EXIT_HEIR hold keeps.
 */
void inject_exit_begin(const process_t *prp)
{
    inject_exit_overlap_note(STALL_EXIT_HEIR, prp);
}

/* Called by thread_create once it has counted the new thread active, before it
 * readies it.
 */
void inject_thread_create_counted(const process_t *prp)
{
    inject_stall_once(STALL_THREAD_COUNTED, prp, NULL);
}

/* The process and valid_thp's id (VALID_THP) as the last exit hand-over that
 * ended during a STALL_THREAD_CREATE hold left it, pid << 32 | id, or -1.
 */
static atomic_llong create_held_valid_thp = -1;

static long long inject_valid_thp_note(const process_t *prp)
{
    /* The soul outlives this exit's kernel call (RCU-sched). */
    thread_t *thp = __atomic_load_n(&prp->valid_thp, __ATOMIC_ACQUIRE);

    return (long long) prp->pid << 32 | (thp ? (long long) thp->tid + 1 : 0);
}

/* Called by an exiting thread once its exit hand-over (valid_thp and timers) is
 * done. The create's hold records the main thread's alone: another thread's
 * hand-over can end in it too.
 */
void inject_exit_handed_over(const process_t *prp, const thread_t *thp)
{
    if (atomic_load_explicit(&stall_site[STALL_THREAD_CREATE].holding,
                             memory_order_acquire) == prp->pid + 1 &&
        thp->tid == 0)
        atomic_store_explicit(&create_held_valid_thp,
                              inject_valid_thp_note(prp), memory_order_release);
    inject_exit_overlap_note(STALL_THREAD_COUNTED, prp);
    inject_exit_overlap_note(STALL_THREAD_CREATE, prp);
}

/* IRQ_HEIR_PASSED: the process armed, and the threads its heir picks passed
 * over since the arm.
 */
static atomic_int irq_heir_pid = -1;
static atomic_uint irq_heir_passed;

/* Called by an interrupt heir pick under intr_attach_slock and prp's vec_slock
 * for each thread of prp other than the dying one that cannot take a
 * process-wide attachment.
 */
void inject_irq_heir_passed(const process_t *prp)
{
    if (atomic_load_explicit(&irq_heir_pid, memory_order_acquire) == prp->pid)
        atomic_fetch_add_explicit(&irq_heir_passed, 1, memory_order_relaxed);
}

/* The process and valid_thp's id (VALID_THP) as the last STALL_EXIT_FLAG hold
 * ended, pid << 32 | id, or -1 for none.
 */
static atomic_llong exit_flag_valid_thp = -1;

/* Called by an exiting thread before it marks its slot in the thread vector. */
void inject_exit_flag_window(const process_t *prp)
{
    if (inject_stall_until(STALL_EXIT_FLAG, prp, NULL, NULL))
        atomic_store_explicit(&exit_flag_valid_thp, inject_valid_thp_note(prp),
                              memory_order_release);
}

/* The thread vector of the process STALL_VECTOR_GROW is armed for, resolved
 * when it is armed. Should that process be gone and its memory reused, the
 * stall still names the armed pid, which a new owner does not match.
 */
static _Atomic(const vector_t *) vector_grow_vec;

/* Called by vector_add growing vec, between the copy of the slots and the
 * switch to the copy: hold there if vec is the armed process's thread vector.
 */
void inject_vector_grow_window(const vector_t *vec)
{
    process_t *prp;

    if (atomic_load_explicit(&vector_grow_vec, memory_order_acquire) != vec)
        return;
    prp = (process_t *) ((uintptr_t) vec - offsetof(process_t, threads));
    inject_stall_once(STALL_VECTOR_GROW, prp, NULL);
}

/* Called by a message send that has queued on a channel of prp and blocked,
 * before it lends its priority to the channel's threads.
 */
void inject_send_lend_window(const process_t *prp)
{
    inject_stall_once(STALL_SEND_LEND, prp, NULL);
}

static atomic_uint loan_match_chid;

void inject_loan_match_window(const channel_t *chp)
{
    if (!intr_get() || in_interrupt()) /* not a kernel call */
        return;
    thread_t *act = get_active_thread(get_cpunum());
    if (act && act->process == chp->process &&
        (unsigned) chp->chid ==
            atomic_load_explicit(&loan_match_chid, memory_order_acquire))
        inject_stall_once(STALL_LOAN_MATCH, chp->process, NULL);
}

/* Called by a thread taking a pending stop, before it publishes the stop. */
void inject_stop_window(const thread_t *thp)
{
    inject_stall_once(STALL_STOP, thp->process, NULL);
}

/* Trace of the writes to thread_t.blocked_on in the IPC paths, for a client
 * found in STATE_REPLY with a NULL blocked_on while still linked on a channel's
 * reply queue. Each IPC_BLK() site records who touched the thread last, so the
 * hang dump can name the writer. Lock-free and lossy by design: a slot being
 * rewritten when the dump reads it is just noise. Both event records keep the
 * whole of thread_t.internal_flags.
 */
#define ITF_RECORDED(ev)                                         \
    _Static_assert(sizeof(((struct ev *) 0)->itf) ==             \
                       sizeof(((thread_t *) 0)->internal_flags), \
                   "struct " #ev " truncates internal_flags")

struct ipc_blk_ev {
    uint64_t t;
    const char *file;
    thread_t *thp;
    void *blocked_on;
    int line;
    unsigned char cpu;
    unsigned char state;
    int_fl_t itf;
};
ITF_RECORDED(ipc_blk_ev);

#define IPC_BLK_RING 2048
struct ipc_blk_ev ipc_blk_ring[IPC_BLK_RING];
atomic_uint ipc_blk_idx;

static bool inject_queued_null_writer(const thread_t *thp,
                                      struct ipc_blk_ev *out);
static void inject_report_queued_null(const thread_t *thp,
                                      const struct ipc_blk_ev *e);
static bool inject_queued_null_counted(void);

/* STALL_BLOCK_RELEASE: the thread it is armed for (pthread_t), the connection
 * the hold saw that thread's new send blocked on, and the holding hart plus 1
 * (0 for none).
 */
static atomic_uint stall_block_release_tid;
static connect_t *_Atomic block_release_cop;
static thread_t *_Atomic block_release_thp; /* compared, not followed */

/* Whether thp is a queued sender whose send is published (STATE_SEND,
 * blocked_on set, WAIT_PENDING clear); if so, note the connection. The sender
 * sets blocked_on and then clears WAIT_PENDING after a fence, so the bit is
 * read last.
 */
static bool inject_published_send(void *arg)
{
    const thread_t *thp = arg;
    connect_t *cop;

    if (__atomic_load_n(&thp->state, __ATOMIC_ACQUIRE) != STATE_SEND)
        return false;
    cop = __atomic_load_n(&thp->blocked_on, __ATOMIC_ACQUIRE);
    if (!cop || (__atomic_load_n(&thp->internal_flags, __ATOMIC_ACQUIRE) &
                 RTMUX_ITF_WAIT_PENDING))
        return false;
    atomic_store_explicit(&block_release_cop, cop, memory_order_release);
    return true;
}

/* Called by block_release on the hart thp blocked on, with that hart's dispatch
 * lock held and the wait's chain lock dropped: thp may already be woken and
 * running elsewhere. Holds until thp is a queued sender again, the site is
 * released or the armed time passes.
 *
 * Returns whether it held.
 */
bool inject_block_release_window(thread_t *thp)
{
    if (thp->tid + 1 !=
        atomic_load_explicit(&stall_block_release_tid, memory_order_acquire))
        return false;
    if (!inject_stall_pred(STALL_BLOCK_RELEASE, thp->process->pid, NULL, NULL,
                           inject_published_send, thp))
        return false;

    /* Only the thread that took the hold: a thread with the same number in
     * another process, or one blocking after the arm was taken, must not
     * repoint the query. Published before inject_block_release_done marks the
     * site finished, which the query reads first.
     */
    atomic_store_explicit(&block_release_thp, thp, memory_order_relaxed);
    return true;
}

/* Called by block_release on its way out after a hold: the held call has done
 * all it does to its thread.
 */
void inject_block_release_done(void)
{
    atomic_store_explicit(&stall_site[STALL_BLOCK_RELEASE].finished, true,
                          memory_order_release);
}

/* BLOCK_RELEASE_SENDER: see private/inject.h. One test at a time: it keeps the
 * connection and the channel its thread sends on until it has asked, and
 * re-arms only after that. A nonzero answer for the held thread consumes the
 * observation, so a later query does not look at the saved connection again.
 */
static int inject_block_release_sender(uint64_t pid, uint64_t arg)
{
    unsigned tid = (unsigned) (arg >> 32);
    bool repair = (uint32_t) arg != 0;
    connect_t *cop =
        atomic_load_explicit(&block_release_cop, memory_order_acquire);
    struct ipc_blk_ev writer;
    bool have_writer = false;
    channel_t *chp;
    process_t *prp;
    thread_t *thp = NULL;
    int ret = 3;

    if (pid > INT32_MAX || tid == 0)
        return -EINVAL;
    if (!atomic_load_explicit(&stall_site[STALL_BLOCK_RELEASE].finished,
                              memory_order_acquire) ||
        !cop)
        return 0;
    prp = lookup_pid_rcu((pid_t) pid);
    if (prp) {
        /* Under vec_slock: a thread created meanwhile can grow the vector and
         * free the array a lockless lookup reads.
         */
        kspinlock_lock(&prp->vec_slock);
        thp = vector_lookup(&prp->threads, tid - 1);
        if (!thp ||
            thp != atomic_load_explicit(&block_release_thp,
                                        memory_order_relaxed) ||
            TYPE_MASK(thp->type) != TYPE_THREAD || thp->tid != tid - 1)
            thp = NULL;
        kspinlock_unlock(&prp->vec_slock);
    }
    if (!thp) {
        rcu_sched_read_unlock();
        return -ESRCH;
    }
    chp = __atomic_load_n(&cop->channel, __ATOMIC_ACQUIRE);
    if (chp) {
        void *p;

        kspinlock_lock(&chp->lock);
        for (p = pril_first(&chp->send_queue); p && p != (void *) thp;
             p = pril_next((pril_t *) p))
            ;
        if (p && thp->state == STATE_SEND &&
            !(thp->internal_flags & RTMUX_ITF_WAIT_PENDING)) {
            if (thp->blocked_on == cop) {
                ret = 1;
            } else if (!thp->blocked_on) {
                ret = 2;
                /* Find the writer before the repair, which is traced too. */
                have_writer = inject_queued_null_writer(thp, &writer);
                if (repair) {
                    thp->blocked_on = cop;
                    IPC_BLK(thp);
                }
            }
        }
        kspinlock_unlock(&chp->lock);
    }
    atomic_store_explicit(&block_release_cop, NULL, memory_order_relaxed);
    if (ret == 2 && inject_queued_null_counted())
        inject_report_queued_null(thp, have_writer ? &writer : NULL);
    rcu_sched_read_unlock();
    return ret;
}

/* Whether the reply that just removed an unblock notification restarts as if a
 * preemption were pending: once, for the armed pid, after the 1 ms stall that
 * arming a stall site costs.
 */
bool inject_reply_unblock_preempt(void)
{
    thread_t *act = get_active_thread(get_cpunum());

    return act &&
           inject_stall_until(STALL_REPLY_UNBLOCK, act->process, NULL, NULL);
}

/* Stepped message copies of one process, counted (XFER_TRACE). */
static atomic_int xfer_trace_pid = -1;
static atomic_uint xfer_counter[INJECT_XFER_COUNTERS];

static void inject_xfer_note(const thread_t *act, unsigned what)
{
    if (act->process->pid ==
        atomic_load_explicit(&xfer_trace_pid, memory_order_relaxed))
        atomic_fetch_add_explicit(&xfer_counter[what], 1, memory_order_relaxed);
}

void inject_xfer_start(const thread_t *act)
{
    inject_xfer_note(act, INJECT_XFER_STARTS);
}

void inject_xfer_yield(const thread_t *act)
{
    inject_xfer_note(act, INJECT_XFER_YIELDS);
}

void inject_xfer_peek(const thread_t *act)
{
    inject_xfer_note(act, INJECT_XFER_PEEKS);
}

/* The STALL_COPIER hold, whose state copier_hold_slock guards: an arm, the
 * copier taking the hold (inject_copier_hold_begin, under msg_copy_slock in the
 * section that queues the job again), a destroy reporting its give-up of a job
 * (inject_copier_cancelled, under msg_copy_slock at detach), a release, and the
 * copier's own check that its time is up (inject_copier_held). Each is one
 * critical section, so they happen in one order: a hold is taken only from the
 * arm that is current, an arm is refused while a hold is on, a release ends
 * only the hold it finds, and a give-up counts only if it comes while the hold
 * is on, before its time is up or it is released. copier_held, the held job's
 * receiver, is compared and never dereferenced. The lock is a leaf of the debug
 * class, taken under msg_copy_slock or with no lock held.
 *
 * The hold does not spin in the copier's kernel call: a hart spinning there for
 * seconds keeps the threads queued on it from running until an idle hart they
 * may use takes them, and the test's own threads, which must run while the job
 * is held, could wait out the whole hold that way. The copier's calls instead
 * leave the held job queued and yield while the hold is on, at the priority its
 * jobs lend it: the held job's, which is that of the threads the test runs.
 */
static kspinlock_t copier_hold_slock = {
    .spin.name = "copier_hold_slock",
    .class_id = LOCK_CLASS_DEBUG,
    .owner_hart = 0xFF,
};
static bool copier_holding;         /* a hold is on */
static bool copier_hold_cancelled;  /* the last one ended on a give-up */
static const thread_t *copier_held; /* its job's receiver */
static uint64_t copier_hold_end;    /* when its time is up */
/* For COPIER_HOLD_INFO: when the last hold began and ended, and how it ended
 * (INJECT_COPIER_HOLD_*); none was taken since the arm while began is 0.
 */
static uint64_t copier_hold_began, copier_hold_ended;
static int copier_hold_how;
static bool copier_hold_ran_out; /* a time-up end not yet reported */
static atomic_uint diag_copier_polls;
static atomic_int diag_copier_last;

/* Under copier_hold_slock: the hold that is on ends at time at, the way how. */
static void copier_hold_stop(int how, uint64_t at)
{
    copier_holding = false;
    copier_hold_ended = at;
    copier_hold_how = how;
}

/* Under copier_hold_slock, first thing in each section that looks at the hold,
 * with now the section's one reading of the clock: a hold whose time is up
 * ends, at its deadline, whichever section sees it first.
 */
static void copier_hold_expire_locked(uint64_t now)
{
    if (copier_holding && now >= copier_hold_end) {
        copier_hold_stop(INJECT_COPIER_HOLD_TIME_UP, copier_hold_end);
        copier_hold_ran_out = true;
        atomic_store_explicit(&stall_site[STALL_COPIER].released_seen, false,
                              memory_order_release);
    }
}

/* Called by the msg copier under msg_copy_slock as it queues the job of
 * receiver rcv again between two steps, its sender of process pid: take the
 * hold if it is armed for pid.
 */
void inject_copier_hold_begin(pid_t pid, const thread_t *rcv)
{
    kspinlock_lock(&copier_hold_slock);
    if (!copier_holding &&
        inject_stall_claim_pid(STALL_COPIER, pid, &copier_hold_end)) {
        /* The claim's own reading of the clock: the deadline less the length,
         * which only an arm changes, under this lock.
         */
        copier_hold_began =
            copier_hold_end -
            (uint64_t) atomic_load_explicit(&stall_site[STALL_COPIER].ms,
                                            memory_order_relaxed) *
                (qtimeptr->cycles_per_sec / 1000);
        copier_holding = true;
        copier_held = rcv;
        copier_hold_how = INJECT_COPIER_HOLD_ON;
        atomic_store_explicit(&diag_copier_polls, 0, memory_order_relaxed);

        /* Holding before it is seen taken: the destroy the test starts once it
         * sees the hold must find it on.
         */
        atomic_store_explicit(&stall_site[STALL_COPIER].taken, true,
                              memory_order_release);
    }
    kspinlock_unlock(&copier_hold_slock);
}

/* Called by msg_copy_cancel_claimed, under msg_copy_slock, as it detaches the
 * queued job of receiver rcv to give it up: that ends the hold on it, which
 * counts as a give-up within the hold only before its time is up.
 */
void inject_copier_cancelled(const thread_t *rcv)
{
    uint64_t now;

    kspinlock_lock(&copier_hold_slock);
    now = r_time();
    copier_hold_expire_locked(now);
    if (copier_holding && copier_held == rcv) {
        copier_hold_cancelled = true;
        copier_hold_stop(INJECT_COPIER_HOLD_CANCELLED, now);
        atomic_store_explicit(&stall_site[STALL_COPIER].released_seen, false,
                              memory_order_release);
    }
    kspinlock_unlock(&copier_hold_slock);
}

/* SITE_RELEASE of STALL_COPIER: mark it released, end the hold that is on, if
 * any, and withdraw an arm not yet taken, so no hold can begin released.
 */
static void inject_copier_release(void)
{
    uint64_t now;

    kspinlock_lock(&copier_hold_slock);
    now = r_time();
    copier_hold_expire_locked(now);
    atomic_store_explicit(&stall_site[STALL_COPIER].release, true,
                          memory_order_release);
    atomic_store_explicit(&stall_site[STALL_COPIER].pid, -1,
                          memory_order_release);
    if (copier_holding) {
        copier_hold_stop(INJECT_COPIER_HOLD_RELEASED, now);
        atomic_store_explicit(&stall_site[STALL_COPIER].released_seen, true,
                              memory_order_release);
    }
    kspinlock_unlock(&copier_hold_slock);
}

/* Called by the msg copier at the start of each of its calls: whether a hold is
 * on, in which case the call takes no job. A hold whose time is up ends here.
 */
bool inject_copier_held(void)
{
    bool on, ran_out;

    kspinlock_lock(&copier_hold_slock);
    copier_hold_expire_locked(r_time());
    on = copier_holding;
    ran_out = copier_hold_ran_out;
    copier_hold_ran_out = false;
    kspinlock_unlock(&copier_hold_slock);
    if (ran_out) {
        kprintf("DIAG copier taken=%d polls=%u last=%d\n",
                (int) atomic_load(&stall_site[STALL_COPIER].taken),
                atomic_load_explicit(&diag_copier_polls, memory_order_relaxed),
                atomic_load_explicit(&diag_copier_last, memory_order_relaxed));
        inject_diag_dump("copier hold ran out");
    }
    return on;
}

/* Arm STALL_COPIER. Refused (EINVAL) with nothing changed for arguments
 * inject_stall_arm would refuse, and (EBUSY) while a hold is on.
 */
static int inject_copier_arm(uint64_t pid, uint64_t ms)
{
    /* The arm word first: a STALL_ARM hold must not spin under the lock. */
    int ret = inject_arm_begin(STALL_COPIER, pid, ms);

    if (ret != EOK)
        return ret;
    kspinlock_lock(&copier_hold_slock);
    copier_hold_expire_locked(r_time());
    if (copier_holding) {
        ret = EBUSY;
        inject_arm_abort(STALL_COPIER);
    } else {
        inject_arm_disarm(STALL_COPIER);
        copier_hold_cancelled = false;
        copier_held = NULL;
        copier_hold_how = INJECT_COPIER_HOLD_ON;
        copier_hold_began = 0;
        inject_arm_commit(STALL_COPIER, pid, ms, 0);
    }
    kspinlock_unlock(&copier_hold_slock);
    return ret;
}

/* COPIER_HOLD_INFO: one snapshot of the last hold. */
static int inject_copier_hold_info(void)
{
    uint64_t now, ticks;
    int ret = INJECT_COPIER_HOLD_NONE;

    kspinlock_lock(&copier_hold_slock);
    now = r_time();
    copier_hold_expire_locked(now);
    if (copier_hold_began) {
        ticks = (copier_holding ? now : copier_hold_ended) - copier_hold_began;
        ret = (int) (ticks / (qtimeptr->cycles_per_sec / 1000)) *
                  INJECT_COPIER_HOLD_HOWS +
              copier_hold_how;
    }
    kspinlock_unlock(&copier_hold_slock);
    return ret;
}

/* SITE_STATUS(INJECT_SITE_COPIER_CANCELLED). */
static bool inject_copier_was_cancelled(void)
{
    bool cancelled;

    kspinlock_lock(&copier_hold_slock);
    cancelled = copier_hold_cancelled;
    kspinlock_unlock(&copier_hold_slock);
    return cancelled;
}

/* Whether the copier's step of a job whose sender is of process pid is to end
 * at its first read of the clock: STALL_COPIER is armed for pid.
 */
bool inject_copier_yield(pid_t pid)
{
    return pid == atomic_load_explicit(&stall_site[STALL_COPIER].pid,
                                       memory_order_acquire);
}

void inject_copier_step(pid_t pid)
{
    if (pid == atomic_load_explicit(&xfer_trace_pid, memory_order_relaxed))
        atomic_fetch_add_explicit(&xfer_counter[INJECT_XFER_COPIER], 1,
                                  memory_order_relaxed);
}

void inject_xfer_budget(const thread_t *act)
{
    inject_xfer_note(act, INJECT_XFER_BUDGETS);
}

/* Called at the start of ready_default, before it looks at the thread. */
void inject_ready_stall(thread_t *thp)
{
    if (thp->tid + 1 ==
        atomic_load_explicit(&stall_ready_tid, memory_order_acquire))
        inject_stall_once(STALL_READY, thp->process, NULL);
}

/* Called by timer_expiry, interrupts off and the wheel lock released, before it
 * delivers a recorded fire to thp; wait_seq is the wait the fire is bound to,
 * or NULL. The stall also ends once thp has left that wait (the one it is in
 * now, unbound) and sleeps again: the fire then belongs to a sleep that is
 * over, the case the window is held open for.
 */
void inject_timer_fire_stall(thread_t *thp, const uint32_t *wait_seq)
{
    uint64_t end;
    uint32_t seq;

    if (thp->tid + 1 !=
            atomic_load_explicit(&stall_timer_tid, memory_order_acquire) ||
        !inject_stall_claim(STALL_TIMER_FIRE, thp->process, &end))
        return;
    seq = wait_seq ? *wait_seq : thread_wake_seq(thp);
    atomic_fetch_or_explicit(&stall_harts, 1ULL << get_cpunum(),
                             memory_order_release);
    atomic_store_explicit(&stall_site[STALL_TIMER_FIRE].taken, true,
                          memory_order_release);
    inject_spin_begin();
    while (!atomic_load_explicit(&stall_site[STALL_TIMER_FIRE].release,
                                 memory_order_acquire) &&
           r_time() < end &&
           (thread_wake_seq(thp) == seq ||
            __atomic_load_n(&thp->state, __ATOMIC_ACQUIRE) != STATE_NANOSLEEP))
        ;
    inject_spin_end();
    atomic_fetch_and_explicit(&stall_harts, ~(1ULL << get_cpunum()),
                              memory_order_release);
}

/* The wait a deferred fire names, and its thread. */
struct deferred_fire_wait {
    thread_t *thp;
    uint32_t seq;
};

/* DEFERRED_FIRE_RETURNED: the receive the fire names has returned to its caller
 * since the arm.
 */
static atomic_bool deferred_returned;

/* Whether the thread has left that wait and is published in a receive again.
 * The wake counts the wait before it takes the thread out of it, so only the
 * caller's word that the receive returned tells a receive seen now from that
 * one.
 */
static bool inject_deferred_fire_past(void *arg)
{
    const struct deferred_fire_wait *w = arg;

    return atomic_load_explicit(&deferred_returned, memory_order_acquire) &&
           thread_wake_seq(w->thp) != w->seq && inject_receive_parked(w->thp);
}

/* Called by timeout_deferred_fire between its last look at thp's timeout and
 * the delivery of the captured fire.
 *
 * Returns whether it held.
 */
bool inject_deferred_fire_stall(thread_t *thp, uint32_t wait_seq)
{
    struct deferred_fire_wait w = {.thp = thp, .seq = wait_seq};

    if (thp->tid + 1 !=
            atomic_load_explicit(&stall_deferred_tid, memory_order_acquire) ||
        !thp->process)
        return false;
    return inject_stall_pred(STALL_DEFERRED_FIRE, thp->process->pid, NULL, NULL,
                             inject_deferred_fire_past, &w);
}

/* Called once the held fire has been delivered. */
void inject_deferred_fire_done(void)
{
    atomic_store_explicit(&stall_site[STALL_DEFERRED_FIRE].finished, true,
                          memory_order_release);
}

/* DEBUG_PINS: the process FILL holds pins on, and how many. pins_busy admits
 * one FILL until its GIVE; pins_pid, nonzero while there are pins to return, is
 * published after the other two.
 */
static atomic_bool pins_busy;
static atomic_uint pins_pid;
static process_t *pins_prp;
static unsigned pins_held;

/* Take every pin process_pin() still grants on prp. Returns how many. */
static unsigned inject_take_pins(process_t *prp)
{
    unsigned count = __atomic_load_n(&prp->pin_count, __ATOMIC_RELAXED);

    while (count < PROCESS_PIN_LIMIT &&
           !__atomic_compare_exchange_n(&prp->pin_count, &count,
                                        PROCESS_PIN_LIMIT, 0, __ATOMIC_ACQ_REL,
                                        __ATOMIC_RELAXED))
        ;
    return count < PROCESS_PIN_LIMIT ? PROCESS_PIN_LIMIT - count : 0;
}

/* GIVE returns exactly what FILL took, to the process it took it from: those
 * pins keep it from being freed, though its pid may be gone by then. A FILL
 * that finds none to take fails, as it would hold nothing.
 */
static int inject_debug_pins(uint64_t pid, uint64_t mode)
{
    process_t *prp;
    int ret = ESRCH;

    if (pid > INT32_MAX || mode > INJECT_PINS_GIVE)
        return EINVAL;
    if (mode == INJECT_PINS_GIVE) {
        unsigned filled = (unsigned) pid;

        /* Claimed before the process is touched: until a GIVE has dropped them,
         * the pins keep it.
         */
        if (!filled || !atomic_compare_exchange_strong(&pins_pid, &filled, 0))
            return ESRCH;
        prp = pins_prp;
        (void) __atomic_fetch_sub(&prp->pin_count, pins_held, __ATOMIC_RELEASE);
        atomic_store_explicit(&pins_busy, false, memory_order_release);
        return EOK;
    }
    if (atomic_exchange(&pins_busy, true))
        return EBUSY;
    prp = lookup_pid_rcu((pid_t) pid);
    if (prp) {
        pins_held = inject_take_pins(prp);
        if (pins_held) {
            pins_prp = prp;
            atomic_store_explicit(&pins_pid, (unsigned) pid,
                                  memory_order_release);
            ret = EOK;
        } else
            ret = EAGAIN;
    }
    rcu_read_unlock(&process_rcu);
    if (ret != EOK)
        atomic_store_explicit(&pins_busy, false, memory_order_release);
    return ret;
}

/* For each of STALL_STOP_PARK and STALL_STOP_PARKED: the thread its last arm
 * named, as pid << 32 | tid, and how often a wake readied that thread from
 * STATE_STOPPED.
 */
static struct stop_park_probe {
    atomic_ullong target;
    atomic_uint readies;
} stop_park_probe[2];

/* The thread a continue last waited for while a hart parked it. A waiting
 * continue notes it on every pass, so a new arm may clear it under a hold.
 */
static const thread_t *_Atomic stop_waited;

static bool inject_stop_park_continued(void *arg)
{
    return atomic_load_explicit(&stop_waited, memory_order_acquire) == arg;
}

/* Called by a thread's ready path between its look at a pending stop and the
 * store of STATE_STOPPED, and again after the store (parked). Ends once a
 * continue of the thread waits for this hart.
 */
void inject_stop_park_stall(thread_t *thp, bool parked)
{
    enum inject_site site = parked ? STALL_STOP_PARKED : STALL_STOP_PARK;
    atomic_uint *tid = parked ? &stall_parked_tid : &stall_park_tid;

    if (thp->tid + 1 != atomic_load_explicit(tid, memory_order_acquire) ||
        !thp->process)
        return;
    (void) inject_stall_pred(site, thp->process->pid, NULL, NULL,
                             inject_stop_park_continued, thp);
}

/* Called on each pass of a continue waiting for a hart that parks thp. */
void inject_note_stop_waited(const thread_t *thp)
{
    atomic_store_explicit(&stop_waited, thp, memory_order_release);
}

/* Called by a wake past its last return that leaves thp off a run queue, so
 * each count from STATE_STOPPED is one insertion of a stopped thread.
 */
void inject_note_stop_ready(const thread_t *thp)
{
    if (thp->state != STATE_STOPPED)
        return;
    for (int i = 0; i < 2; i++)
        if (inject_thread_key(thp) ==
            atomic_load_explicit(&stop_park_probe[i].target,
                                 memory_order_acquire))
            atomic_fetch_add_explicit(&stop_park_probe[i].readies, 1,
                                      memory_order_relaxed);
}

static int inject_stall_stop_park(enum inject_site site,
                                  uint64_t pid,
                                  uint64_t arg1)
{
    struct stop_park_probe *probe = &stop_park_probe[site == STALL_STOP_PARKED];
    unsigned tid = (unsigned) (arg1 >> 32);
    int ret = inject_arm_prepare(site, pid, (uint32_t) arg1);

    if (ret != EOK)
        return ret;
    atomic_store_explicit(&stop_waited, NULL, memory_order_relaxed);
    atomic_store_explicit(&probe->readies, 0, memory_order_relaxed);
    atomic_store_explicit(&probe->target, pid << 32 | tid,
                          memory_order_release);
    inject_arm_commit(site, pid, (uint32_t) arg1, tid);
    return EOK;
}

/* The process whose thread's continue STALL_THREAD_CONT holds, and whether a
 * stop request for any thread of it has arrived since the arm. Any thread: a
 * process stop requests its threads in turn, and waits at the first for the
 * lock the held continue has.
 */
static const process_t *_Atomic cont_held;
static atomic_bool cont_stop_seen;

/* The predicate of that hold: it only marks whose continue is held. */
static bool inject_cont_holding(void *arg)
{
    atomic_store_explicit(&cont_held, arg, memory_order_release);
    return false;
}

/* Called by a continue that holds thread_stop_slock and has found the process
 * of thp not stopped, before it takes anything off thp.
 */
void inject_thread_cont_stall(thread_t *thp)
{
    if (thp->tid + 1 !=
            atomic_load_explicit(&stall_cont_tid, memory_order_acquire) ||
        !thp->process)
        return;
    if (inject_stall_pred(STALL_THREAD_CONT, thp->process->pid, NULL, NULL,
                          inject_cont_holding, thp->process))
        atomic_store_explicit(&cont_held, NULL, memory_order_release);
}

/* Called by a stop request for thp before it takes thread_stop_slock. */
void inject_note_stop_request(const thread_t *thp)
{
    if (thp->process &&
        atomic_load_explicit(&cont_held, memory_order_acquire) == thp->process)
        atomic_store_explicit(&cont_stop_seen, true, memory_order_release);
}

static int inject_stall_thread_cont(uint64_t pid, uint64_t arg1)
{
    int ret = inject_arm_prepare(STALL_THREAD_CONT, pid, (uint32_t) arg1);

    if (ret != EOK)
        return ret;
    atomic_store_explicit(&cont_stop_seen, false, memory_order_relaxed);
    inject_arm_commit(STALL_THREAD_CONT, pid, (uint32_t) arg1,
                      (unsigned) (arg1 >> 32));
    return EOK;
}

/* The sender a receive last bounced while its WAIT_PENDING bit was set. */
static const thread_t *_Atomic imto_pending_seen;

void inject_note_imto_pending(const thread_t *sender)
{
    atomic_store_explicit(&imto_pending_seen, sender, memory_order_release);
}

static bool inject_imto_pending_waited(void *arg)
{
    return atomic_load_explicit(&imto_pending_seen, memory_order_acquire) ==
           arg;
}

/* Called by a send on a local channel between queueing its sender and making it
 * unready, WAIT_PENDING still set.
 */
void inject_imto_pending_stall(thread_t *sender)
{
    if (sender->tid + 1 !=
            atomic_load_explicit(&stall_pending_tid, memory_order_acquire) ||
        !sender->process)
        return;
    atomic_store_explicit(&imto_pending_seen, NULL, memory_order_relaxed);
    (void) inject_stall_pred(STALL_IMTO_PENDING, sender->process->pid, NULL,
                             NULL, inject_imto_pending_waited, sender);
}

/* Called on the hart of thp, still its current thread, before the hart switches
 * away from it. Callers may hold the dispatch lock; thp may be NULL.
 */
void inject_switch_stall(thread_t *thp)
{
    if (thp && thp->tid + 1 == atomic_load_explicit(&stall_switch_tid,
                                                    memory_order_acquire))
        inject_stall_once(STALL_SWITCH, thp->process, NULL);
}

/* SWITCH_UNBLOCK: the pid and tid armed, 0 when taken. */
static _Atomic uint64_t switch_unblock;

/* Called where inject_switch_stall is while the hart looks for a thread to
 * steal, with the dispatch lock dropped.
 */
void inject_switch_unblock(unsigned cpu)
{
    thread_t *thp = get_active_thread(cpu);
    uint64_t key = atomic_load_explicit(&switch_unblock, memory_order_acquire);
    unsigned long irq;

    if (!key || !thp || inject_thread_key(thp) != key ||
        thp->state == STATE_RUNNING || thp->state == STATE_READY ||
        !atomic_compare_exchange_strong(&switch_unblock, &key, 0))
        return;
    irq = interrupt_save();
    get_pcpu()->pc_kspin_depth++;
    (void) force_ready(thp, EINTR);
    get_pcpu()->pc_kspin_depth--;
    interrupt_restore(irq);
}

/* Called from object_alloc before it touches the free list. Ordinary allocation
 * only: the reserved path (object_alloc_reserved) must never fail this way.
 */
int inject_should_fail_alloc(process_t *prp, soul_t *soulp)
{
    static soul_t *const pools[KSTAT_SOUL_COUNT] = {
#define KSTAT_SOUL_PTR(name, var) [KSTAT_SOUL_##name] = &var,
        KSTAT_SOUL_LIST(KSTAT_SOUL_PTR)
#undef KSTAT_SOUL_PTR
    };
    unsigned id = atomic_load_explicit(&armed_soul, memory_order_acquire);

    if (id >= KSTAT_SOUL_COUNT || pools[id] != soulp || !prp ||
        prp->pid != atomic_load_explicit(&armed_pid, memory_order_relaxed))
        return 0;
    /* Only the caller that swaps the arm away delivers the failure. */
    if (atomic_exchange_explicit(&armed_soul, KSTAT_SOUL_COUNT,
                                 memory_order_acq_rel) != id)
        return 0;
    atomic_store_explicit(&consumed, 1, memory_order_release);
    return 1;
}

/* Pages done by the most recent failed MAP, as cpu_pte_manipulate reported it.
 */
static atomic_uint manip_partial;

void inject_note_manip_failure(unsigned pages)
{
    atomic_store_explicit(&manip_partial, pages, memory_order_release);
}

/* pid's address space, or NULL. Opens the RCU read section, which the caller
 * closes either way.
 */
static address_t *inject_pid_memory(uint64_t pid)
{
    process_t *prp = lookup_pid_rcu((pid_t) pid);

    return prp ? prp->memory : NULL;
}

/* The armed FAIL_PTE_TABLE in one word, so a consumer takes the process and the
 * ops it matched together: the process << 1, | 1 for a BAD; -1 disarmed.
 */
static atomic_llong armed_table = -1;

/* Called by ksys_manipulate, with no lock held, when an op in adp needs a page
 * table: if a failure is armed for adp's process and op, take the arm (once)
 * and the caller fails as if no table could be had.
 */
bool inject_pte_table_fail(const void *adp, unsigned op)
{
    long long armed = atomic_load_explicit(&armed_table, memory_order_acquire);
    unsigned ops = (armed & 1) ? PTE_OP_BAD : PTE_OP_UNMAP | PTE_OP_SPLITMARK;
    process_t *prp;
    bool match;

    if (!adp || armed < 0 || !(op & ops))
        return false;
    prp = lookup_pid_rcu((pid_t) (armed >> 1));
    match = prp && prp->memory == adp;
    rcu_sched_read_unlock();
    if (!match || !atomic_compare_exchange_strong_explicit(
                      &armed_table, &armed, -1, memory_order_acq_rel,
                      memory_order_relaxed))
        return false;
    atomic_store_explicit(&consumed, 1, memory_order_release);
    return true;
}

/* The armed FAIL_PTE_MAP: the process, and how many pages it may map. */
static atomic_int armed_map_pid = -1;
static atomic_uint armed_map_pages;
static _Atomic uintptr_t armed_map_va; /* 0: any start */

/* Called from cpu_pte_manipulate for a MAP of [start, *endp] in adp (*endp is
 * the last byte, as in struct mm_pte_manipulate): if a failure is armed for adp
 * and the range is longer than the armed pages, cut *endp there and take the
 * arm (once), and the caller reports ENOMEM.
 */
bool inject_pte_map_stop(const void *adp, uintptr_t start, uintptr_t *endp)
{
    int armed = atomic_load_explicit(&armed_map_pid, memory_order_acquire);
    process_t *prp;
    bool match;
    unsigned pages;
    uintptr_t va;

    if (!adp || armed < 0)
        return false;

    /* The pid, not the address space, stays armed: a pid carries a generation,
     * so an arm that outlives its process matches nothing. The process can go
     * away under us, so read it inside the RCU section lookup_pid_rcu opens.
     */
    prp = lookup_pid_rcu(armed);
    match = prp && prp->memory == adp;
    rcu_sched_read_unlock();
    if (!match)
        return false;
    pages = atomic_load_explicit(&armed_map_pages, memory_order_relaxed);
    va = atomic_load_explicit(&armed_map_va, memory_order_relaxed);

    /* *endp is the last byte of the range, not one past it. Roottask maps one 2
     * MiB region per call, so a MAP from va stops at the page pages past it in
     * whichever call covers that page.
     */
    if (va) {
        uintptr_t stop = va + (uintptr_t) pages * __PAGESIZE;

        /* The MAP from va itself, or one of its later 2 MiB calls; and the
         * whole stop page, whether *endp is its last byte or one past.
         */
        if (start < va || start > stop ||
            (start != va && (start & (sv39_leaf_size(1) - 1))) ||
            *endp < stop + __PAGESIZE - 1)
            return false;
        pages = (unsigned) ((stop - start) / __PAGESIZE);
    } else if (*endp < start || (*endp - start + 1) / __PAGESIZE <= pages) {
        return false;
    }

    /* Only the caller that swaps this arm away takes it; a newer arm for
     * another address space stays.
     */
    if (!atomic_compare_exchange_strong_explicit(&armed_map_pid, &armed, -1,
                                                 memory_order_acq_rel,
                                                 memory_order_relaxed))
        return false;
    atomic_store_explicit(&consumed, 1, memory_order_release);
    *endp = start + pages * __PAGESIZE;
    return true;
}

/* inject_pte — PTE_SUPERPAGE, PTE_CLEAR_SUPERPAGE and PTE_PROBE on the page
 * table of process pid.
 *
 * Returns an errno (EOK on success), or for PTE_PROBE 0 or 1 through *probedp.
 * The table is read and written under as_slock, the lock ksys_manipulate holds
 * for every other change to it.
 */
static int inject_pte(unsigned op, uint64_t pid, uint64_t va, int *probedp)
{
    address_t *adp;
    pagetable_t pgdir;
    int ret = EOK;
    bool flush = false;

    if (pid > INT32_MAX || va >= MAXVA ||
        (op != INJECT_OP_PTE_PROBE && (va & (sv39_leaf_size(1) - 1))))
        return EINVAL;
    /* mm_mdestroy takes prp->memory and its tables away under as_slock. */
    kspinlock_lock(&as_slock);
    adp = inject_pid_memory(pid);
    pgdir = adp ? adp->cpu.pgdir : NULL;
    if (!pgdir) {
        ret = ESRCH;
    } else if (op == INJECT_OP_PTE_PROBE) {
        *probedp = sv39_lookup_leaf(pgdir, (uintptr_t) va, NULL, NULL) != NULL;
    } else {
        pte_t top = pgdir[PX(2, va)];

        SV39_POISON_CHECK(&pgdir[PX(2, va)], top);
        if (!(top & PTE_V) || sv39_is_leaf(top)) {
            ret = EINVAL;
        } else {
            pte_t *slot = &((pagetable_t) PA_TO_VA(PTE2PA(top)))[PX(1, va)];

            SV39_POISON_CHECK(slot, *slot);
            if (op == INJECT_OP_PTE_SUPERPAGE && !(*slot & PTE_V)) {
                *slot = PA2PTE(0) | PTE_V | PTE_R | PTE_U | PTE_A;
                atomic_store_explicit(&manip_partial, 0, memory_order_relaxed);
                flush = true;
            } else if (op == INJECT_OP_PTE_CLEAR_SUPERPAGE && (*slot & PTE_V) &&
                       sv39_is_leaf(*slot)) {
                *slot = 0;
                flush = true;
            } else {
                ret = EBUSY;
            }
        }
    }
    kspinlock_unlock(&as_slock);
    rcu_sched_read_unlock();
    if (flush)
        cpu_tlb_flush_complete();
    return ret;
}

/* The tid word of a tid-keyed arm, for the arm and ARM_QUERY; NULL for a site
 * that names no thread.
 */
static atomic_uint *inject_arm_tid(unsigned site)
{
    switch (site) {
    case STALL_READY:
        return &stall_ready_tid;
    case STALL_SWITCH:
        return &stall_switch_tid;
    case STALL_TIMER_FIRE:
        return &stall_timer_tid;
    case STALL_STEAL:
        return &stall_steal_tid;
    case STALL_REPRIO:
        return &stall_reprio_tid;
    case STALL_REPRIO_LOCK:
        return &stall_reprio_lock_tid;
    case STALL_READY_LINK:
        return &stall_ready_link_tid;
    case STALL_BLOCK:
        return &stall_block_tid;
    case STALL_CAP_PEEK:
        return &stall_cap_peek_tid;
    case STALL_CAP_SWEEP:
        return &stall_cap_sweep_tid;
    case STALL_SEND_PICK:
        return &stall_send_pick_tid;
    case STALL_IMTO_BOUNCE:
        return &stall_imto_tid;
    case STALL_DEFERRED_FIRE:
        return &stall_deferred_tid;
    case STALL_IMTO_PENDING:
        return &stall_pending_tid;
    case STALL_STOP_PARK:
        return &stall_park_tid;
    case STALL_STOP_PARKED:
        return &stall_parked_tid;
    case STALL_THREAD_CONT:
        return &stall_cont_tid;
    case STALL_BLOCK_RECHECK:
        return &stall_recheck_tid;
    case STALL_INJECT_SNAPSHOT:
        return &stall_snapshot_tid;
    case STALL_TIMEOUT_START:
        return &stall_timeout_start_tid;
    case STALL_BLOCK_RELEASE:
        return &stall_block_release_tid;
    default:
        return NULL;
    }
}

/* Hold a named caller after the input loads. The controller uses a different
 * tid to query and release the hold.
 */
static void inject_snapshot_window(const thread_t *act, unsigned op)
{
    if (op == INJECT_OP_STALL_SNAPSHOT || op == INJECT_OP_SITE_STATUS ||
        op == INJECT_OP_SITE_RELEASE)
        return;
    if (act && act->tid + 1 == atomic_load_explicit(&stall_snapshot_tid,
                                                    memory_order_acquire))
        inject_stall_once(STALL_INJECT_SNAPSHOT, act->process, NULL);
}

/* kext_debug_inject — the DEBUG_INJECT private call. */
void kext_debug_inject(void *data)
{
    struct kcall_args_debug_inject *kap = data;

    /* Validate and use the same value of each field if the caller reuses its
     * buffer.
     */
    const unsigned op = __atomic_load_n(&kap->op, __ATOMIC_RELAXED);
    const uint64_t arg0 = __atomic_load_n(&kap->arg0, __ATOMIC_RELAXED);
    const uint64_t arg1 = __atomic_load_n(&kap->arg1, __ATOMIC_RELAXED);
    thread_t *act = get_active_thread(get_cpunum());
    unsigned self = get_cpunum();
    int ret = EOK;

    inject_snapshot_window(act, op);
    switch (op) {
    case INJECT_OP_SPIN_IRQOFF:
    case INJECT_OP_SPIN_CONSOLE:
    case INJECT_OP_HANG_HART: {
        unsigned hart;
        unsigned ms;
        unsigned live = 0;

        /* Range-check the full 64-bit arguments before narrowing them. */
        if (arg0 >= CONFIG_PROCESSORS_MAX ||
            (op != INJECT_OP_HANG_HART &&
             (arg1 == 0 || arg1 > INJECT_SPIN_MAX_MS))) {
            ret = EINVAL;
            break;
        }
        hart = (unsigned) arg0;
        ms = op == INJECT_OP_HANG_HART ? UINT32_MAX : (unsigned) arg1;

        uint64_t online = cpu_online_snapshot();
        for (unsigned c = 0; c < num_processors; c++)
            live += cpu_in_mask(online, c) ? 1u : 0u;

        /* Refuse the caller's own hart, a hart that is not alive, and the last
         * live hart: any of them would turn a test into an unrecoverable stop
         * rather than a stall to be diagnosed.
         */
        if (hart == self || !cpu_in_mask(online, hart) || live < 2) {
            ret = EINVAL;
            break;
        }
        pcpu_array[hart].pc_inject_spin_ms = ms;
        pcpu_array[hart].pc_inject_hold_console = op == INJECT_OP_SPIN_CONSOLE;
        SENDIPI(hart, IPI_DEBUG_SPIN);
        break;
    }
    case INJECT_OP_FAIL_NEXT_ALLOC:
        /* A pid past INT32_MAX would truncate to another process's pid. */
        if (arg0 >= KSTAT_SOUL_COUNT || arg1 > INT32_MAX) {
            ret = EINVAL;
            break;
        }
        atomic_store_explicit(&consumed, 0, memory_order_relaxed);
        atomic_store_explicit(&armed_pid, (int) arg1, memory_order_relaxed);
        atomic_store_explicit(&armed_soul, (unsigned) arg0,
                              memory_order_release);
        break;
    case INJECT_OP_FAIL_NEXT_TURNSTILE:
        /* Same truncation as a stall arm; INT32_MAX stays valid, as the pid
         * tests use to disarm.
         */
        if (arg0 > INT32_MAX) {
            ret = EINVAL;
            break;
        }
        atomic_store_explicit(&ts_consumed, false, memory_order_relaxed);
        atomic_store_explicit(&armed_ts_pid, (int) arg0, memory_order_release);
        break;
    case INJECT_OP_STALL_MUTEX_LOCK:
        ret = inject_stall_arm(STALL_LOCK, arg0, arg1);
        break;
    case INJECT_OP_STALL_MUTEX_EARLY:
        ret = inject_stall_arm(STALL_LOCK_EARLY, arg0, arg1);
        break;
    case INJECT_OP_STALL_MUTEX_PROPAGATED:
        ret = inject_stall_arm(STALL_LOCK_PROPAGATED, arg0, arg1);
        break;
    case INJECT_OP_STALL_FORCE_READY:
        ret = inject_stall_arm(STALL_FORCE_READY, arg0, arg1);
        break;
    case INJECT_OP_STALL_CANCEL:
        ret = inject_stall_arm(STALL_CANCEL, arg0, arg1);
        break;
    case INJECT_OP_FIRE_IST:
        ret = inject_fire_ist(arg0, arg1);
        break;
    case INJECT_OP_TAKE_RACE:
        ret = inject_take_race_arm(arg0, arg1);
        break;
    case INJECT_OP_WAKE_CLAIM:
        ret = inject_wake_claim(arg0, arg1);
        break;
    case INJECT_OP_INTR_SELECT_SEEN:
        ret = atomic_exchange_explicit(&intr_select_seen, 0,
                                       memory_order_acq_rel);
        break;
    case INJECT_OP_INTR_BEFORE_SWITCH:
    case INJECT_OP_INTR_AFTER_SELECT:
        if (!arg0 || arg0 > INT_MAX)
            ret = EINVAL;
        else {
            atomic_store_explicit(op == INJECT_OP_INTR_BEFORE_SWITCH
                                      ? &intr_before_switch_pid
                                      : &intr_after_select_pid,
                                  (int) arg0, memory_order_relaxed);
            ret = EOK;
        }
        break;
    case INJECT_OP_STALL_SYNC_WAKER:
        ret = inject_stall_arm(STALL_SYNC_WAKER, arg0, arg1);
        break;
    case INJECT_OP_CRASH:
        if (arg0 == INJECT_CRASH_SHUTDOWN) {
            /* The power-off a roottask crash ends in (root_crash, through
             * __KSYS_PRIV_REBOOT): report, then the abnormal reboot, which
             * shuts the machine down through the SBI.
             */
            kprintf(
                "FATAL: power-off crash requested by debug-inject on "
                "hart %u\n",
                self);
            system_reboot(1);
        } else if (arg0 != 0) {
            ret = EINVAL;
            break;
        }
        kprintf("FATAL: crash requested by debug-inject on hart %u\n", self);
        crash();
        break;
    case INJECT_OP_POKE:
        ret = inject_poke(arg0, arg1);
        break;
    case INJECT_OP_PIN_COUNT:
        ret = inject_pin_count(arg0, arg1);
        break;
    case INJECT_OP_SLOW_KPAGE_ZERO: {
        unsigned us = (unsigned) (arg1 >> 32);
        unsigned count = (unsigned) (arg1 & 0xffffffffU);

        if (arg0 == 0 || arg0 > INT32_MAX || us == 0 || us > 100000 ||
            count == 0 ||
            (uint64_t) us * count > (uint64_t) INJECT_SPIN_MAX_MS * 1000) {
            ret = EINVAL;
            break;
        }
        ret = inject_arm_prepare(STALL_KPAGE_ZERO, arg0, 1);
        if (ret != EOK)
            break;
        atomic_store_explicit(&kpage_zero_thr, NULL, memory_order_relaxed);
        atomic_store_explicit(&kpage_zero_us, us, memory_order_relaxed);
        atomic_store_explicit(&kpage_zero_left, count, memory_order_relaxed);
        inject_arm_commit(STALL_KPAGE_ZERO, arg0, 1, 0);
        break;
    }
    case INJECT_OP_FAIL_KPAGE_ZERO:
        if (arg0 > INT32_MAX || arg1 > UINT32_MAX) {
            ret = EINVAL;
            break;
        }
        atomic_store_explicit(&kpage_zero_fail,
                              arg0 ? ((arg0 + 1) << 32) | arg1 : 0,
                              memory_order_release);
        ret = EOK;
        break;
    case INJECT_OP_KPAGE_ZERO_STATUS:
        ret = atomic_load_explicit(&kpage_zero_fail, memory_order_acquire) == 1;
        break;
    case INJECT_OP_STALL_IMTO_BOUNCE:
    case INJECT_OP_STALL_BLOCK_RECHECK:
    case INJECT_OP_STALL_TIMEOUT_START:
    case INJECT_OP_STALL_BLOCK_RELEASE: {
        enum inject_site site =
            op == INJECT_OP_STALL_IMTO_BOUNCE     ? STALL_IMTO_BOUNCE
            : op == INJECT_OP_STALL_BLOCK_RECHECK ? STALL_BLOCK_RECHECK
            : op == INJECT_OP_STALL_BLOCK_RELEASE ? STALL_BLOCK_RELEASE
                                                  : STALL_TIMEOUT_START;

        ret = inject_stall_arm_tid(site, arg0, (uint32_t) arg1,
                                   (unsigned) (arg1 >> 32));
        break;
    }
    case INJECT_OP_STALL_SNAPSHOT:
        if ((arg1 >> 32) == 0) {
            ret = EINVAL;
            break;
        }
        ret = inject_stall_arm_tid(STALL_INJECT_SNAPSHOT, arg0, (uint32_t) arg1,
                                   (unsigned) (arg1 >> 32));
        break;
    case INJECT_OP_STALL_ARM:
        if ((uint32_t) arg1 >= STALL_SITES || (uint32_t) arg1 == STALL_ARM ||
            (arg1 >> 32) == 0) {
            ret = EINVAL;
            break;
        }
        ret = inject_arm_prepare(STALL_ARM, arg0, INJECT_SPIN_MAX_MS);
        if (ret != EOK)
            break;
        atomic_store_explicit(&stall_arm_site, (uint32_t) arg1,
                              memory_order_relaxed);
        atomic_store_explicit(&stall_arm_tid, (unsigned) (arg1 >> 32),
                              memory_order_release);
        inject_arm_commit(STALL_ARM, arg0, INJECT_SPIN_MAX_MS, 0);
        break;
    case INJECT_OP_STALL_RUNMASK_MOVE:
        ret = inject_stall_arm(STALL_RUNMASK_MOVE, arg0, arg1);
        break;
    case INJECT_OP_STALL_REMOTE_END:
        ret = inject_stall_arm(STALL_REMOTE_END, arg0, arg1);
        break;
    case INJECT_OP_STALL_NETCON_READY:
        ret = inject_stall_arm(STALL_NETCON_READY, arg0, arg1);
        break;
    case INJECT_OP_STALL_THREAD_CREATE:
        ret = inject_arm_prepare(STALL_THREAD_CREATE, arg0, arg1);
        if (ret != EOK)
            break;
        atomic_store_explicit(&exit_overlaps, 0, memory_order_relaxed);
        atomic_store_explicit(&create_held_valid_thp, -1, memory_order_relaxed);
        inject_arm_commit(STALL_THREAD_CREATE, arg0, arg1, 0);
        break;
    case INJECT_OP_STALL_TIMER_SETTIME:
        ret = inject_stall_arm(STALL_TIMER_SETTIME, arg0, arg1);
        break;
    case INJECT_OP_STALL_NOTIFICATION_LEND:
        ret = inject_stall_arm(STALL_NOTIFICATION_LEND, arg0, arg1);
        break;
    case INJECT_OP_STALL_STOP:
        ret = inject_stall_arm(STALL_STOP, arg0, arg1);
        break;
    case INJECT_OP_STALL_SEND_HANDOFF:
        ret = inject_stall_arm(STALL_SEND_HANDOFF, arg0, arg1);
        break;
    case INJECT_OP_STALL_EXIT_HEIR:
    case INJECT_OP_STALL_THREAD_COUNTED: {
        enum inject_site site = op == INJECT_OP_STALL_EXIT_HEIR
                                    ? STALL_EXIT_HEIR
                                    : STALL_THREAD_COUNTED;

        ret = inject_arm_prepare(site, arg0, arg1);
        if (ret != EOK)
            break;
        atomic_store_explicit(&exit_overlaps, 0, memory_order_relaxed);
        inject_arm_commit(site, arg0, arg1, 0);
        break;
    }
    case INJECT_OP_IRQ_HEIR_PASSED:
        if (arg0 > INT32_MAX) {
            ret = -EINVAL;
        } else if (arg1) {
            /* Under the lock the counting pick holds: a pick for the process
             * armed before cannot count into this arm's count.
             */
            kspinlock_lock(&intr_attach_slock);
            atomic_store_explicit(&irq_heir_passed, 0, memory_order_relaxed);
            atomic_store_explicit(&irq_heir_pid, (int) arg0,
                                  memory_order_release);
            kspinlock_unlock(&intr_attach_slock);
            ret = 0;
        } else {
            /* Under the lock the arm and the count take. */
            kspinlock_lock(&intr_attach_slock);
            ret = atomic_load_explicit(&irq_heir_pid, memory_order_acquire) ==
                          (int) arg0
                      ? (int) atomic_load_explicit(&irq_heir_passed,
                                                   memory_order_relaxed)
                      : 0;
            kspinlock_unlock(&intr_attach_slock);
        }
        break;
    case INJECT_OP_VALID_THP: {
        process_t *prp;
        thread_t *thp;

        if (arg0 > INT32_MAX) {
            ret = -EINVAL;
            break;
        }
        if (arg1) {
            long long noted = atomic_load_explicit(
                arg1 == INJECT_VALID_THP_CREATE_HELD ? &create_held_valid_thp
                                                     : &exit_flag_valid_thp,
                memory_order_acquire);

            ret = noted >= 0 && (uint64_t) noted >> 32 == arg0
                      ? (int) (noted & 0xffffffff)
                      : -ENOENT;
            break;
        }

        /* The thread soul outlives this RCU-sched section: its reap waits for a
         * grace period before the free.
         */
        prp = lookup_pid_rcu((pid_t) arg0);
        if (!prp) {
            ret = -ESRCH;
        } else {
            thp = __atomic_load_n(&prp->valid_thp, __ATOMIC_ACQUIRE);
            ret = thp ? (int) thp->tid + 1 : 0;
        }
        rcu_sched_read_unlock();
        break;
    }
    case INJECT_OP_EXIT_OVERLAPS:
        ret = (int) atomic_load_explicit(&exit_overlaps, memory_order_relaxed);
        break;
    case INJECT_OP_STALL_CHAN_DESTROY:
        ret = inject_stall_arm(STALL_CHAN_DESTROY, arg0, arg1);
        break;
    case INJECT_OP_STALL_FORCE_JOIN:
        ret = inject_stall_arm(STALL_FORCE_JOIN, arg0, arg1);
        break;
    case INJECT_OP_STALL_EXIT_FLAG:
        /* Both or neither: begin both before changing either. */
        ret = inject_arm_begin(STALL_VECTOR_GROW, arg0, arg1 >> 32);
        if (ret != EOK)
            break;
        ret = inject_arm_begin(STALL_EXIT_FLAG, arg0, arg1 & 0xffffffffU);
        if (ret != EOK) {
            inject_arm_abort(STALL_VECTOR_GROW);
            break;
        }
        inject_arm_disarm(STALL_VECTOR_GROW);
        inject_arm_disarm(STALL_EXIT_FLAG);
        {
            process_t *prp = lookup_pid_rcu((pid_t) arg0);

            atomic_store_explicit(&vector_grow_vec, prp ? &prp->threads : NULL,
                                  memory_order_release);
            rcu_sched_read_unlock();
        }
        atomic_store_explicit(&exit_flag_valid_thp, -1, memory_order_release);
        inject_arm_commit(STALL_VECTOR_GROW, arg0, arg1 >> 32, 0);
        inject_arm_commit(STALL_EXIT_FLAG, arg0, arg1 & 0xffffffffU, 0);
        break;
    case INJECT_OP_STALL_LOAN_MATCH:
        ret = inject_arm_prepare(STALL_LOAN_MATCH, arg0, INJECT_SPIN_MAX_MS);
        if (ret == EOK) {
            atomic_store_explicit(&loan_match_chid, (unsigned) arg1,
                                  memory_order_release);
            inject_arm_commit(STALL_LOAN_MATCH, arg0, INJECT_SPIN_MAX_MS, 0);
        }
        break;
    case INJECT_OP_STALL_SEND_LEND:
        ret = inject_stall_arm(STALL_SEND_LEND, arg0, arg1);
        break;
    case INJECT_OP_STALL_COPIER:
        ret = inject_copier_arm(arg0, arg1);
        break;
    case INJECT_OP_COPIER_HOLD_INFO:
        ret = inject_copier_hold_info();
        break;
    case INJECT_OP_BLOCK_RELEASE_SENDER:
        ret = inject_block_release_sender(arg0, arg1);
        break;
    case INJECT_OP_STALL_IRQ_DISPATCH:
        /* The release target first, so a dispatch the arm lets hold already has
         * it.
         */
        ret = inject_arm_prepare(STALL_IRQ_DISPATCH, arg0, arg1);
        if (ret != EOK)
            break;
        atomic_store_explicit(&irq_dispatch_pid, (int) arg0,
                              memory_order_release);
        inject_arm_commit(STALL_IRQ_DISPATCH, arg0, arg1, 0);
        break;
    case INJECT_OP_STALL_IRQ_TARGET:
        ret = inject_stall_arm(STALL_IRQ_TARGET, arg0, arg1);
        break;
    case INJECT_OP_STALL_IRQ_MARK:
        ret = inject_stall_arm(STALL_IRQ_MARK, arg0, arg1);
        break;
    case INJECT_OP_STALL_IRQ_CLAIM:
        if (arg1 >> 32 > 1) {
            ret = EINVAL;
            break;
        }
        ret = inject_arm_prepare(STALL_IRQ_CLAIM, arg0, arg1 & 0xffffffffU);
        if (ret != EOK)
            break;
        atomic_store_explicit(&irq_claim_mode, (unsigned) (arg1 >> 32),
                              memory_order_release);
        inject_arm_commit(STALL_IRQ_CLAIM, arg0, arg1 & 0xffffffffU, 0);
        break;
    case INJECT_OP_HOLD_EXIT_DESTROY:
        if (arg0 > INT32_MAX || arg1 == 0 || arg1 > INJECT_SPIN_MAX_MS) {
            ret = EINVAL;
            break;
        }
        atomic_store_explicit(
            &exit_hold_end, r_time() + arg1 * (qtimeptr->cycles_per_sec / 1000),
            memory_order_relaxed);
        atomic_store_explicit(&exit_hold_pid, (int) arg0, memory_order_release);
        ret = EOK;
        break;
    case INJECT_OP_HOLD_EXIT_THREAD:
        if (arg0 > INT32_MAX ||
            (arg0 && ((arg1 >> 32) == 0 ||
                      (arg1 & 0xffffffffU) > INJECT_SPIN_MAX_MS))) {
            ret = EINVAL;
            break;
        }
        /* Withdraw the old hold before the new thread and time are seen. */
        atomic_store_explicit(&exit_thread_hold_pid, -1, memory_order_release);
        if (!arg0)
            break;
        atomic_store_explicit(&exit_thread_hold_tid, (unsigned) (arg1 >> 32),
                              memory_order_relaxed);
        atomic_store_explicit(
            &exit_thread_hold_end,
            (arg1 & 0xffffffffU)
                ? r_time() +
                      (arg1 & 0xffffffffU) * (qtimeptr->cycles_per_sec / 1000)
                : 0,
            memory_order_relaxed);
        atomic_store_explicit(&exit_thread_hold_pid, (int) arg0,
                              memory_order_release);
        break;
    case INJECT_OP_SLOW_REAP:
        if (arg0 > INT32_MAX ||
            (arg0 && (arg1 == 0 || arg1 > INJECT_SPIN_MAX_MS))) {
            ret = EINVAL;
            break;
        }
        atomic_store_explicit(&slow_reap_caller,
                              act && act->process ? act->process->pid : 0,
                              memory_order_relaxed);
        atomic_store_explicit(&slow_reap_arm, arg0 ? arg0 << 32 | arg1 : 0,
                              memory_order_release);
        break;
    case INJECT_OP_ABANDON_EXEC:
        if (arg0 > INT32_MAX) {
            ret = EINVAL;
            break;
        }
        atomic_store_explicit(&abandon_exec_stage, 0, memory_order_relaxed);
        atomic_store_explicit(&abandon_exec_shell, -1, memory_order_relaxed);
        atomic_store_explicit(&abandon_exec_pid, (int) arg0,
                              memory_order_release);
        ret = EOK;
        break;
    case INJECT_OP_SCHED_STATS:
        if (arg0 == 0)
            ret = (int) atomic_load_explicit(&inject_empty_steal_locks,
                                             memory_order_relaxed);
        else if (arg0 == 1)
            ret = (int) (atomic_load_explicit(&inject_as_slock_takes,
                                              memory_order_relaxed) &
                         INT32_MAX);
        else if (arg0 == 2 || arg0 == 3) {
            unsigned sum = 0;

            /* arg1: the CPUs whose queues to count, 0 for all. */
            for (unsigned c = 0; c < CONFIG_PROCESSORS_MAX; c++)
                if (!arg1 || (arg1 & (1ULL << c)))
                    sum += atomic_load_explicit(
                        &inject_futile_steal_locks[arg0 - 2][c],
                        memory_order_relaxed);
            ret = (int) (sum & INT32_MAX);
        } else
            ret = -EINVAL;
        break;
    case INJECT_OP_STALL_STEAL:
        ret = inject_stall_arm_tid(STALL_STEAL, arg0, (uint32_t) arg1,
                                   (unsigned) (arg1 >> 32));
        break;
    case INJECT_OP_STALL_REPRIO:
        ret = inject_stall_arm_tid(STALL_REPRIO, arg0, (uint32_t) arg1,
                                   (unsigned) (arg1 >> 32));
        break;
    case INJECT_OP_STALL_REPRIO_LOCK:
        ret = inject_stall_arm_tid(STALL_REPRIO_LOCK, arg0, (uint32_t) arg1,
                                   (unsigned) (arg1 >> 32));
        break;
    case INJECT_OP_STALL_READY_LINK:
        ret = inject_stall_arm_tid(STALL_READY_LINK, arg0, (uint32_t) arg1,
                                   (unsigned) (arg1 >> 32));
        break;
    case INJECT_OP_STALL_CAP_SWEEP:
        ret = inject_stall_arm_tid(STALL_CAP_SWEEP, arg0, (uint32_t) arg1,
                                   (unsigned) (arg1 >> 32));
        break;
    case INJECT_OP_STALL_BLOCK:
        ret = inject_stall_arm_tid(STALL_BLOCK, arg0, (uint32_t) arg1,
                                   (unsigned) (arg1 >> 32));
        break;
    case INJECT_OP_STALL_READY:
        ret = inject_stall_arm_tid(STALL_READY, arg0, (uint32_t) arg1,
                                   (unsigned) (arg1 >> 32));
        break;
    case INJECT_OP_STALL_SWITCH:
        ret = inject_stall_arm_tid(STALL_SWITCH, arg0, (uint32_t) arg1,
                                   (unsigned) (arg1 >> 32));
        break;
    case INJECT_OP_STALL_TIMER_FIRE:
        ret = inject_stall_arm_tid(STALL_TIMER_FIRE, arg0, (uint32_t) arg1,
                                   (unsigned) (arg1 >> 32));
        break;
    case INJECT_OP_DEBUG_PINS:
        ret = inject_debug_pins(arg0, arg1);
        break;
    case INJECT_OP_STALL_STOP_PARK:
        ret = inject_stall_stop_park(STALL_STOP_PARK, arg0, arg1);
        break;
    case INJECT_OP_STALL_STOP_PARKED:
        ret = inject_stall_stop_park(STALL_STOP_PARKED, arg0, arg1);
        break;
    case INJECT_OP_STOP_PARK_READIES:
        ret = arg0 > 1
                  ? -EINVAL
                  : (int) atomic_load_explicit(&stop_park_probe[arg0].readies,
                                               memory_order_relaxed);
        break;
    case INJECT_OP_STALL_IMTO_PENDING:
        ret = inject_stall_arm_tid(STALL_IMTO_PENDING, arg0, (uint32_t) arg1,
                                   (unsigned) (arg1 >> 32));
        break;
    case INJECT_OP_DEFERRED_FIRE_RETURNED:
        atomic_store_explicit(&deferred_returned, true, memory_order_release);
        break;
    case INJECT_OP_STALL_THREAD_CONT:
        ret = inject_stall_thread_cont(arg0, arg1);
        break;
    case INJECT_OP_STALL_DEFERRED_FIRE:
        ret = inject_arm_prepare(STALL_DEFERRED_FIRE, arg0, (uint32_t) arg1);
        if (ret == EOK) {
            atomic_store_explicit(&deferred_returned, false,
                                  memory_order_relaxed);
            inject_arm_commit(STALL_DEFERRED_FIRE, arg0, (uint32_t) arg1,
                              (unsigned) (arg1 >> 32));
        }
        break;
    case INJECT_OP_SYNC_WAKE_CLAIMS:
        ret = atomic_load_explicit(&wake_claims, memory_order_acquire);
        break;
    case INJECT_OP_XFER_TRACE:
        if (arg0 > INT32_MAX) {
            ret = EINVAL;
            break;
        }
        atomic_store_explicit(&xfer_trace_pid, -1, memory_order_relaxed);
        for (unsigned i = 0; i < INJECT_XFER_COUNTERS; i++)
            atomic_store_explicit(&xfer_counter[i], 0, memory_order_relaxed);
        atomic_store_explicit(&xfer_trace_pid, (int) arg0,
                              memory_order_release);
        ret = EOK;
        break;
    case INJECT_OP_STALL_CAP_PEEK:
        ret = inject_stall_arm_tid(STALL_CAP_PEEK, arg0, (uint32_t) arg1,
                                   (unsigned) (arg1 >> 32));
        break;
    case INJECT_OP_STALL_SEND_PICK:
        ret = inject_stall_arm_tid(STALL_SEND_PICK, arg0, (uint32_t) arg1,
                                   (unsigned) (arg1 >> 32));
        break;
    case INJECT_OP_STALL_NOTIFY_CLAIM:
        ret = inject_stall_arm(STALL_NOTIFY_CLAIM, arg0, arg1);
        break;
    case INJECT_OP_STALL_SEEN_READY:
        if (arg1 >> 32 > INJECT_SEEN_READY_DEAD) {
            ret = EINVAL;
            break;
        }
        ret = inject_arm_prepare(STALL_SEEN_READY, arg0, (uint32_t) arg1);
        if (ret != EOK)
            break;
        atomic_thread_fence(memory_order_seq_cst);
        if (atomic_load(&seen_ready_harts)) {
            inject_arm_abort(STALL_SEEN_READY);
            ret = EBUSY;
            break;
        }
        atomic_store_explicit(&seen_ready_until, (unsigned) (arg1 >> 32),
                              memory_order_relaxed);
        inject_arm_commit(STALL_SEEN_READY, arg0, (uint32_t) arg1, 0);
        break;
    case INJECT_OP_STALL_NOTIFY_STATUS:
        ret = inject_stall_arm(STALL_NOTIFY_STATUS, arg0, arg1);
        break;
    case INJECT_OP_SS_WATCH:
        if (arg0 > INT32_MAX || arg1 > UINT32_MAX) {
            ret = EINVAL;
            break;
        }
        atomic_store_explicit(&ss_watched, 0, memory_order_release);
        for (unsigned i = 0; i <= INJECT_SS_IDLE; i++)
            atomic_store_explicit(&ss_counter[i], 0, memory_order_relaxed);
        if (arg1)
            atomic_store_explicit(&ss_watched, arg0 << 32 | arg1,
                                  memory_order_release);
        ret = EOK;
        break;
    case INJECT_OP_SWITCH_UNBLOCK:
        if (arg0 > INT32_MAX || arg1 > UINT32_MAX || !arg0 != !arg1) {
            ret = EINVAL;
            break;
        }
        if (!arg0) {
            ret = atomic_load(&switch_unblock) ? EAGAIN : EOK;
            break;
        }
        atomic_store(&switch_unblock, arg0 << 32 | arg1);
        ret = EOK;
        break;
    case INJECT_OP_SS_STATS:
        ret = arg0 <= INJECT_SS_IDLE
                  ? (int) atomic_load_explicit(&ss_counter[arg0],
                                               memory_order_acquire)
                  : -EINVAL;
        break;
    case INJECT_OP_STALL_SS_DROP:
        ret = inject_stall_arm(STALL_SS_DROP, arg0, arg1);
        break;
    case INJECT_OP_STALL_SS_RESTORE:
        ret = inject_stall_arm(STALL_SS_RESTORE, arg0, arg1);
        break;
    case INJECT_OP_STALL_CLAIM_HELD:
        ret = inject_stall_arm(STALL_CLAIM_HELD, arg0, arg1);
        break;
    case INJECT_OP_STALL_FORCE_CLAIMED:
        ret = inject_stall_arm(STALL_FORCE_CLAIMED, arg0, arg1);
        break;
    case INJECT_OP_XFER_STATS:
        ret = arg0 < INJECT_XFER_COUNTERS
                  ? (int) atomic_load_explicit(&xfer_counter[arg0],
                                               memory_order_relaxed)
                  : -EINVAL;
        break;
    case INJECT_OP_STALL_REPLY_CLAIM:
        ret = inject_arm_prepare(STALL_REPLY_CLAIM, arg0, arg1);
        if (ret != EOK)
            break;
        atomic_store_explicit(&reply_claim_detached, false,
                              memory_order_relaxed);
        inject_arm_commit(STALL_REPLY_CLAIM, arg0, arg1, 0);
        break;
    case INJECT_OP_STALL_UNBLOCK_RACE:
        /* Both or neither, as STALL_EXIT_FLAG. */
        ret = inject_arm_begin(STALL_UNBLOCK_FORCE, arg0, arg1);
        if (ret != EOK)
            break;
        ret = inject_arm_begin(STALL_UNBLOCK_REPLY, arg0, arg1);
        if (ret != EOK) {
            inject_arm_abort(STALL_UNBLOCK_FORCE);
            break;
        }
        inject_arm_disarm(STALL_UNBLOCK_FORCE);
        inject_arm_disarm(STALL_UNBLOCK_REPLY);
        inject_arm_commit(STALL_UNBLOCK_FORCE, arg0, arg1, 0);
        inject_arm_commit(STALL_UNBLOCK_REPLY, arg0, arg1, 0);
        break;
    case INJECT_OP_PREEMPT_REPLY_UNBLOCK:
        ret = inject_stall_arm(STALL_REPLY_UNBLOCK, arg0, 1);
        break;
    case INJECT_OP_SITE_STATUS:
        if (arg0 == INJECT_SITE_NOTIFY_CLAIM_WOKEN)
            ret =
                atomic_load_explicit(&stall_site[STALL_NOTIFY_CLAIM].done_seen,
                                     memory_order_acquire);
        else if (arg0 == INJECT_SITE_NOTIFY_STATUS_RELEASED)
            ret = atomic_load_explicit(
                &stall_site[STALL_NOTIFY_STATUS].released_seen,
                memory_order_acquire);
        else if (arg0 == INJECT_SITE_SS_DROP_DONE)
            ret = atomic_load_explicit(&stall_site[STALL_SS_DROP].done_seen,
                                       memory_order_acquire);
        else if (arg0 == INJECT_SITE_SS_RESTORE_DONE)
            ret = atomic_load_explicit(&stall_site[STALL_SS_RESTORE].done_seen,
                                       memory_order_acquire);
        else if (arg0 == INJECT_SITE_SEEN_READY_DONE)
            ret = atomic_load_explicit(&stall_site[STALL_SEEN_READY].done_seen,
                                       memory_order_acquire);
        else if (arg0 == INJECT_SITE_LOAN_MATCH_RELEASED)
            ret = atomic_load_explicit(
                &stall_site[STALL_LOAN_MATCH].released_seen,
                memory_order_acquire);
        else if (arg0 == INJECT_SITE_KEYDATA_RELEASED)
            ret = atomic_load_explicit(&stall_site[STALL_KEYDATA].released_seen,
                                       memory_order_acquire);
        else if (arg0 == INJECT_SITE_TURNSTILE)
            ret = atomic_load_explicit(&ts_consumed, memory_order_acquire);
        else if (arg0 == INJECT_SITE_REPLY_DETACHED)
            ret = atomic_load_explicit(&reply_claim_detached,
                                       memory_order_acquire);
        else if (arg0 == INJECT_SITE_SNAPSHOT_RELEASED)
            ret = atomic_load_explicit(
                &stall_site[STALL_INJECT_SNAPSHOT].released_seen,
                memory_order_acquire);
        else if (arg0 == INJECT_SITE_IRQ_DISPATCH_RELEASED)
            ret = atomic_load_explicit(
                &stall_site[STALL_IRQ_DISPATCH].released_seen,
                memory_order_acquire);
        else if (arg0 == INJECT_SITE_IRQ_TARGET_MOVED)
            ret = atomic_load_explicit(&stall_site[STALL_IRQ_TARGET].done_seen,
                                       memory_order_acquire);
        else if (arg0 == INJECT_SITE_IRQ_CLAIM_MOVED)
            ret = atomic_load_explicit(&stall_site[STALL_IRQ_CLAIM].done_seen,
                                       memory_order_acquire);
        else if (arg0 == INJECT_SITE_IRQ_MARK_WAITED)
            ret = atomic_load_explicit(&stall_site[STALL_IRQ_MARK].done_seen,
                                       memory_order_acquire);
        else if (arg0 == INJECT_SITE_DEFERRED_FIRE_PAST)
            ret =
                atomic_load_explicit(&stall_site[STALL_DEFERRED_FIRE].finished,
                                     memory_order_acquire) &&
                atomic_load_explicit(&stall_site[STALL_DEFERRED_FIRE].done_seen,
                                     memory_order_acquire);
        else if (arg0 == INJECT_SITE_THREAD_CONT_STOP)
            ret = atomic_load_explicit(&cont_stop_seen, memory_order_acquire);
        else if (arg0 == INJECT_SITE_STOP_PARK_WAITED ||
                 arg0 == INJECT_SITE_STOP_PARKED_WAITED)
            ret = atomic_load_explicit(
                &stall_site[arg0 == INJECT_SITE_STOP_PARK_WAITED
                                ? STALL_STOP_PARK
                                : STALL_STOP_PARKED]
                     .done_seen,
                memory_order_acquire);
        else if (arg0 == INJECT_SITE_IMTO_PENDING_SEEN)
            ret =
                atomic_load_explicit(&stall_site[STALL_IMTO_PENDING].done_seen,
                                     memory_order_acquire);
        else if (arg0 == INJECT_SITE_NETCON_PASSED)
            ret = atomic_load_explicit(&stall_site[STALL_NETCON_READY].finished,
                                       memory_order_acquire);
        else if (arg0 == INJECT_SITE_COPIER_CANCELLED)
            ret = inject_copier_was_cancelled();
        else if (arg0 == INJECT_SITE_FORCE_JOIN_DEAD)
            ret = atomic_load_explicit(&stall_site[STALL_FORCE_JOIN].finished,
                                       memory_order_acquire);
        else if (arg0 == INJECT_SITE_IMTO_RELEASED)
            ret = atomic_load_explicit(
                &stall_site[STALL_IMTO_BOUNCE].released_seen,
                memory_order_acquire);
        else if (arg0 == INJECT_SITE_RECHECK_RELEASED)
            ret =
                atomic_load_explicit(&stall_site[STALL_BLOCK_RECHECK].finished,
                                     memory_order_acquire) &&
                atomic_load_explicit(
                    &stall_site[STALL_BLOCK_RECHECK].released_seen,
                    memory_order_acquire);
        else if (arg0 < STALL_SITES)
            ret = atomic_load_explicit(&stall_site[arg0].taken,
                                       memory_order_acquire);
        else
            ret = -EINVAL;
        if (arg0 == STALL_COPIER) { /* DIAG */
            atomic_fetch_add_explicit(&diag_copier_polls, 1,
                                      memory_order_relaxed);
            atomic_store_explicit(&diag_copier_last, ret, memory_order_relaxed);
        }
        break;
    case INJECT_OP_ARM_QUERY: {
        atomic_uint *tid =
            arg0 < STALL_SITES ? inject_arm_tid((unsigned) arg0) : NULL;
        if (!tid || arg1 != 0) {
            ret = -EINVAL;
            break;
        }
        unsigned site = (unsigned) arg0;
        kap->arg0 = (uint64_t) (int64_t) atomic_load_explicit(
            &stall_site[site].pid, memory_order_acquire);
        kap->arg1 =
            ((uint64_t) atomic_load_explicit(tid, memory_order_acquire) << 32) |
            atomic_load_explicit(&stall_site[site].ms, memory_order_relaxed);
        ret = (int) atomic_load_explicit(&stall_site[site].taken,
                                         memory_order_acquire) |
              ((int) atomic_load_explicit(&stall_site[site].release,
                                          memory_order_acquire)
               << 1);
        break;
    }
    case INJECT_OP_SITE_RELEASE:
        if (arg0 >= STALL_SITES)
            ret = EINVAL;
        else if (arg0 == STALL_COPIER)
            inject_copier_release();
        else
            atomic_store_explicit(&stall_site[arg0].release, true,
                                  memory_order_release);
        break;
    case INJECT_OP_DISARM_IMTO:
        if (arg0 != 0 || arg1 != 0) {
            ret = EINVAL;
            break;
        }

        /* With no concurrent armer, a claimant either loses its CAS against
         * this exchange or has already claimed and sees the release.
         */
        atomic_store_explicit(&stall_site[STALL_IMTO_BOUNCE].release, true,
                              memory_order_release);
        (void) atomic_exchange_explicit(&stall_site[STALL_IMTO_BOUNCE].pid, -1,
                                        memory_order_acq_rel);
        break;
    case INJECT_OP_ALLOC_STATUS:
        ret = atomic_load_explicit(&consumed, memory_order_acquire);
        break;
    case INJECT_OP_RCU_STALL_WAITS:
        if (arg0 >= CONFIG_PROCESSORS_MAX) {
            ret = -1;
            break;
        }
        ret = (int) (arg1 ? atomic_exchange_explicit(&rcu_stall_waits[arg0], 0,
                                                     memory_order_relaxed)
                          : atomic_load_explicit(&rcu_stall_waits[arg0],
                                                 memory_order_relaxed));
        break;
    case INJECT_OP_FAIL_NEXT_SCHED_SET:
        if (arg0 > INT32_MAX || arg1 > INT32_MAX) {
            ret = EINVAL;
            break;
        }
        atomic_store_explicit(&sched_consumed, 0, memory_order_relaxed);
        atomic_store_explicit(&sched_displaced, 0, memory_order_relaxed);
        atomic_store_explicit(&sched_left, (int) arg1, memory_order_relaxed);
        atomic_store_explicit(&sched_armed_pid, (int) arg0,
                              memory_order_release);
        break;
    case INJECT_OP_SCHED_SET_STATUS:
        ret = atomic_load_explicit(&sched_consumed, memory_order_acquire);
        break;
    case INJECT_OP_SCHED_SET_DISPLACED:
        ret = atomic_load_explicit(&sched_displaced, memory_order_acquire);
        break;
    case INJECT_OP_BUSY_SETTLE:
        ret = busy_settle_op(arg0, arg1);
        break;
    case INJECT_OP_PRIO_SETTLE_STATS:
        if (arg0 == 2) {
            atomic_store_explicit(&prio_idle_runs, 0, memory_order_relaxed);
            atomic_store_explicit(&prio_thread_runs, 0, memory_order_relaxed);
            atomic_store_explicit(&prio_departure_work, 0,
                                  memory_order_relaxed);
            atomic_store_explicit(&idle_hold, 0, memory_order_relaxed);
            atomic_store_explicit(&idle_holds, 0, memory_order_relaxed);
            atomic_store_explicit(&idle_hold_settles, 0, memory_order_relaxed);
        } else if (arg0 == 4) {
            if (arg1 == 0 || arg1 > INJECT_SPIN_MAX_MS)
                ret = -EINVAL; /* a count op: errors read negative */
            else
                atomic_store_explicit(&idle_hold, IDLE_HOLD_ARMED | arg1,
                                      memory_order_relaxed);
        } else if (arg0 == 5 || arg0 == 6) {
            ret = atomic_load_explicit(
                arg0 == 5 ? &idle_holds : &idle_hold_settles,
                memory_order_relaxed);
        } else if (arg0 == 3) {
            ret = (int) atomic_load_explicit(&prio_idle_runs,
                                             memory_order_relaxed);
        } else if (arg0 <= 1) {
            ret = (int) atomic_load_explicit(
                arg0 ? &prio_departure_work : &prio_thread_runs,
                memory_order_relaxed);
        } else {
            ret = -EINVAL;
        }
        break;
    case INJECT_OP_PTE_SUPERPAGE:
    case INJECT_OP_PTE_CLEAR_SUPERPAGE:
        ret = inject_pte(op, arg0, arg1, NULL);
        break;
    case INJECT_OP_PTE_PROBE: {
        int mapped = 0;

        ret = inject_pte(op, arg0, arg1, &mapped);
        ret = ret == EOK ? mapped : -ret; /* a status: errors read negative */
        break;
    }
    case INJECT_OP_FAIL_PTE_TABLE:
        if (arg0 > INT32_MAX || arg1 > 1) {
            ret = EINVAL;
        } else if (arg0 == 0) {
            atomic_store_explicit(&armed_table, -1, memory_order_release);
            ret = EOK;
        } else if (!inject_pid_memory(arg0)) {
            rcu_sched_read_unlock();
            ret = ESRCH;
        } else {
            rcu_sched_read_unlock();
            atomic_store_explicit(&consumed, 0, memory_order_relaxed);
            atomic_store_explicit(&armed_table, (long long) (arg0 << 1 | arg1),
                                  memory_order_release);
            ret = EOK;
        }
        break;
    case INJECT_OP_FAIL_PTE_MAP: {
        address_t *adp;

        if (arg0 > INT32_MAX) {
            ret = EINVAL;
            break;
        }
        adp = inject_pid_memory(arg0);
        if (!adp) {
            ret = ESRCH;
        } else {
            atomic_store_explicit(&consumed, 0, memory_order_relaxed);
            atomic_store_explicit(&manip_partial, 0, memory_order_relaxed);
            atomic_store_explicit(&armed_map_pages,
                                  (unsigned) (arg1 & (__PAGESIZE - 1)),
                                  memory_order_relaxed);
            atomic_store_explicit(&armed_map_va,
                                  (uintptr_t) (arg1 & ~(__PAGESIZE - 1)),
                                  memory_order_relaxed);
            atomic_store_explicit(&armed_map_pid, (int) arg0,
                                  memory_order_release);
        }
        rcu_sched_read_unlock();
        break;
    }
    case INJECT_OP_GRANT_CAP: {
        process_t *prp;

        /* One bit of the grantable set: a nonzero power of two inside it. */
        if (arg0 > INT32_MAX || !arg1 || (arg1 & (arg1 - 1)) ||
            (arg1 & ~(uint64_t) INJECT_GRANT_CAPS)) {
            ret = EINVAL;
            break;
        }
        prp = lookup_pid_rcu((pid_t) arg0);
        if (!prp)
            ret = ESRCH;
        else if (prp->flags & RTMUX_FLG_PROC_LOADING)
            ret = EBUSY; /* its start sets the capabilities, over this one */
        else
            prp->priv_caps |= arg1;
        rcu_sched_read_unlock();
        break;
    }
    case INJECT_OP_NET_CRED:
        ret = inject_net_cred(arg0, arg1);
        break;
    case INJECT_OP_NET_VTHREAD:
        ret = inject_net_vthread(arg0, arg1);
        break;
    case INJECT_OP_REMOTE_REACH:
        ret = (int) (arg0 ? atomic_exchange(&remote_reached, 0)
                          : atomic_load(&remote_reached));
        break;
    case INJECT_OP_MANIP_PARTIAL:
        ret = (int) atomic_load_explicit(&manip_partial, memory_order_acquire);
        break;
    case INJECT_OP_POISON_PROCESS:
        ret = inject_poison_process(arg0, arg1);
        break;
    case INJECT_OP_STALL_REMOTE_PIN:
        if (arg0 == 0 && arg1 == 0) {
            ret = (int) (atomic_load_explicit(&remote_pin_seen,
                                              memory_order_acquire) &
                         3u);
            break;
        }
        if (!inject_stall_args_valid(arg0, arg1)) {
            ret = EINVAL; /* the last answer stands */
            break;
        }

        /* A new generation, nothing seen, once the arm has replaced the last
         * one: a hold of the old arm read the old generation and cannot
         * publish, and one of this arm that read it too loses its result (reads
         * as not seen, never as a wrong answer). Arms must not race each other
         * (one may clear the other's result): a test makes them from one
         * thread.
         */
        ret = inject_stall_arm(STALL_REMOTE_PIN, arg0, arg1);
        if (ret == EOK) {
            unsigned next =
                (atomic_load_explicit(&remote_pin_seen, memory_order_relaxed) &
                 ~3u) +
                4u;

            atomic_store_explicit(&remote_pin_seen, next, memory_order_release);
        }
        break;
    case INJECT_OP_STALL_ATTACH_PUBLISH:
        ret = inject_stall_arm(STALL_ATTACH_PUBLISH, arg0, arg1);
        break;
    case INJECT_OP_STALL_EVENT_COPIED:
        ret = inject_stall_arm(STALL_EVENT_COPIED, arg0, arg1);
        break;
    case INJECT_OP_STALL_DETACH:
        ret = inject_stall_arm(STALL_DETACH, arg0, arg1);
        break;
    case INJECT_OP_STALL_DETACH_PREEMPT:
        ret = inject_stall_arm(STALL_DETACH_PREEMPT, arg0, arg1);
        break;
    case INJECT_OP_STALL_DETACH_WOKE:
        ret = inject_stall_arm(STALL_DETACH_WOKE, arg0, arg1);
        break;
    case INJECT_OP_STALL_KEYDATA:
        ret = inject_stall_arm(STALL_KEYDATA, arg0, arg1);
        break;
    case INJECT_OP_FAIL_NEXT_CRED_ALLOC:
        if (arg0 == 0 || arg0 > INT32_MAX) {
            ret = EINVAL;
            break;
        }
        atomic_store_explicit(&consumed, 0, memory_order_relaxed);
        atomic_store_explicit(&cred_fail_pid, (int) arg0, memory_order_release);
        break;
    case INJECT_OP_SOUL_GROW_CHECK:
        ret = inject_soul_grow_op(arg0, arg1);
        break;
    default:
        ret = EINVAL;
        break;
    }
    kap->ret = ret;

    /* The *_STATUS and *_DISPLACED ops answer through kap->ret; a nonzero
     * status would read as a refused call to syscall_priv callers.
     */
    SETKSTATUS(act, inject_op_is_status(op) ? EOK : ret);
}


void ipc_blk_trace(const char *file, int line, thread_t *thp)
{
    unsigned i =
        atomic_fetch_add_explicit(&ipc_blk_idx, 1, memory_order_relaxed);
    struct ipc_blk_ev *e = &ipc_blk_ring[i % IPC_BLK_RING];

    e->t = r_time();
    e->file = file;
    e->line = line;
    e->thp = thp;
    e->blocked_on = thp->blocked_on;
    e->cpu = (unsigned char) get_cpunum();
    e->state = (unsigned char) thp->state;
    e->itf = thp->internal_flags;
}

/* Tripwire: a receive found a sender it claimed on a send queue with a NULL
 * blocked_on, which no path should leave. Name the newest IPC_BLK() write the
 * ring holds for that thread, which is the writer when it left NULL, for the
 * first few such senders; count them all. The ring is lossy: a slot is copied
 * and kept only if it still names the thread at the same time afterwards, and a
 * slot being filled can still mislead, so the name is a lead, not a proof.
 */
static atomic_uint queued_null_seen;

/* Copy into *out the newest traced write to thp; whether one was found. */
static bool inject_queued_null_writer(const thread_t *thp,
                                      struct ipc_blk_ev *out)
{
    unsigned last = atomic_load_explicit(&ipc_blk_idx, memory_order_acquire);

    /* Every slot: the index wraps, and a slot never written names no thread. */
    for (unsigned i = 1; i <= IPC_BLK_RING; i++) {
        const volatile struct ipc_blk_ev *c =
            &ipc_blk_ring[(last - i) % IPC_BLK_RING];

        if (c->thp != thp)
            continue;
        *out = *(const struct ipc_blk_ev *) c;
        if (c->thp == thp && c->t == out->t)
            return true;
        /* Rewritten while copied: try the next older slot. */
    }
    return false;
}

/* Whether this one is among the first few reported. */
static bool inject_queued_null_counted(void)
{
    return atomic_fetch_add_explicit(&queued_null_seen, 1,
                                     memory_order_relaxed) < 8;
}

static void inject_report_queued_null(const thread_t *thp,
                                      const struct ipc_blk_ev *e)
{
    if (e && !e->blocked_on)
        kprintf(
            "blocked_on tripwire: queued sender pid %d tid %u, cleared by "
            "%s:%d on cpu %u in state %u\n",
            thp->process ? thp->process->pid : -1, thp->tid + 1, e->file,
            e->line, e->cpu, e->state);
    else
        kprintf(
            "blocked_on tripwire: queued sender pid %d tid %u, no traced "
            "write cleared it\n",
            thp->process ? thp->process->pid : -1, thp->tid + 1);
}

void inject_note_queued_null(const thread_t *thp)
{
    struct ipc_blk_ev e;

    /* Count first: a stuck sender meets this on every restart. */
    if (inject_queued_null_counted())
        inject_report_queued_null(
            thp, inject_queued_null_writer(thp, &e) ? &e : NULL);
}

/* The last arms and clears of the per-hart xfer fault handler. A handler still
 * armed when a thread leaves the kernel makes the next fault on that hart, from
 * any thread and any code, longjmp into a frame that no longer exists.
 */
#define XH_RING 16
struct xh_ev {
    uint64_t t;
    const char *file;
    const void *handler;
    int line;
};
static struct xh_ev xh_ring[CONFIG_PROCESSORS_MAX][XH_RING];
static unsigned xh_idx[CONFIG_PROCESSORS_MAX];

void xfer_handler_trace(const char *file, int line, const void *handler)
{
    unsigned cpu = get_cpunum();
    struct xh_ev *e = &xh_ring[cpu][xh_idx[cpu]++ % XH_RING];

    e->t = r_time();
    e->file = file;
    e->line = line;
    e->handler = handler;
}

void xfer_handler_check_exit(void)
{
    unsigned cpu = get_cpunum();
    thread_t *act = get_active_thread(cpu);

    if (!get_pcpu()->pc_xfer_handlers)
        return;
    kprintf(
        "xfer handler %p still armed on cpu %u at kcall exit, thread "
        "pid %d tid %u syscall %d; last sets, newest first:\n",
        (void *) get_pcpu()->pc_xfer_handlers, cpu,
        (act && act->process) ? act->process->pid : -1, act ? act->tid : 0U,
        act ? (int) act->syscall : -1);
    for (unsigned k = 0; k < XH_RING; k++) {
        struct xh_ev *e = &xh_ring[cpu][(xh_idx[cpu] - 1 - k) % XH_RING];

        if (e->file)
            kprintf("  t=%lu %s:%d handler %p\n", (unsigned long) e->t, e->file,
                    e->line, e->handler);
    }
    crash();
}

/* Lifecycle trace of thread_t objects: readies, dequeues, running, destroys and
 * frees, with the call site and its caller. A thread found zeroed on a ready
 * queue was freed while queued or readied after it was dead; the events for its
 * address say which. Lock-free and lossy, like the blocked_on trace.
 */
struct thr_ev {
    uint64_t t;
    const char *file;
    thread_t *thp;
    void *ra;
    int line;
    unsigned char cpu;
    unsigned char state;
    int_fl_t itf;
};
ITF_RECORDED(thr_ev);

#define THR_RING 4096
static struct thr_ev thr_ring[THR_RING];
static atomic_uint thr_idx;

void thr_trace(const char *file, int line, thread_t *thp, void *ra)
{
    unsigned i = atomic_fetch_add_explicit(&thr_idx, 1, memory_order_relaxed);
    struct thr_ev *e = &thr_ring[i % THR_RING];

    e->t = r_time();
    e->file = file;
    e->line = line;
    e->thp = thp;
    e->ra = ra;
    e->cpu = (unsigned char) get_cpunum();
    e->state = (unsigned char) thp->state;
    e->itf = thp->internal_flags;
}

void thr_trace_dump(const thread_t *thp)
{
    unsigned end = atomic_load_explicit(&thr_idx, memory_order_relaxed);
    unsigned shown = 0;

    kprintf("thread %p events, newest first:\n", (const void *) thp);
    for (unsigned k = 1; k <= THR_RING && k <= end && shown < 32; k++) {
        struct thr_ev *e = &thr_ring[(end - k) % THR_RING];

        if (e->thp != thp)
            continue;
        kprintf("  t=%lu cpu%u %s:%d state %u itf %#x ra %p\n",
                (unsigned long) e->t, (unsigned) e->cpu, e->file, e->line,
                (unsigned) e->state, (unsigned) e->itf, e->ra);
        shown++;
    }
}

#endif /* CONFIG_DEBUG_INJECT */
