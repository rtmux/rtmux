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
#include <ipc/reply-client.h>
#include <sv39-lookup.h>
#include <private/inject.h>
#include <page-refresh.h>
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

/* The armed one-shot allocation failure, consumed by an atomic exchange of
 * `armed` so exactly one caller fails.
 */
static atomic_uint armed_soul = KSTAT_SOUL_COUNT; /* KSTAT_SOUL_COUNT: none */
static atomic_int armed_pid;
static atomic_int consumed;

/* Armed SchedSet failures for a pid; a CAS of `sched_left` hands each one to
 * exactly one caller.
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
           op == INJECT_OP_TAKE_RACE || op == INJECT_OP_SS_STATS ||
           op == INJECT_OP_DEFER_EXIT || op == INJECT_OP_EXIT_STATUS ||
           op == INJECT_OP_TIMER_FIRE_HOLD || op == INJECT_OP_TLB_FLUSH_HELD ||
           op == INJECT_OP_DBGPRINT_POLLS;
}

atomic_ullong inject_spin_state;
_Atomic uint64_t inject_spin_began[CONFIG_PROCESSORS_MAX];
_Atomic uint64_t inject_spin_ended[CONFIG_PROCESSORS_MAX];
static _Atomic unsigned dbgprint_polls[CONFIG_PROCESSORS_MAX];

unsigned inject_tlb_done_now(void)
{
    return atomic_load_explicit(&pcpu_array[get_cpunum()].pc_tlb_flush_done,
                                memory_order_relaxed);
}

void inject_dbgprint_polled(unsigned done_before)
{
    if (inject_tlb_done_now() != done_before)
        atomic_fetch_add_explicit(&dbgprint_polls[get_cpunum()], 1,
                                  memory_order_relaxed);
}

static atomic_int exit_pid; /* 0 idle, positive pid armed, -1 busy */
static atomic_int exit_deferred_pid;
static thread_t *_Atomic exit_held;

/* Hold the exiting main thread as a transfer would. Both real teardown passes
 * must leave it on roottask's reply queue. Release the claim when the second
 * pass defers, delivering the wake the first pass left to the claimer. No real
 * transfer is performed.
 *
 * This is the one exception to reply_client_claim's one-entry bound. Other
 * claimers restart until the second pass calls inject_exit_take. If it never
 * does, the claim stays held and defer-exit returns -EBUSY until reboot.
 */
void inject_exit_hold(process_t *prp)
{
    int pid = prp->pid;
    thread_t *thp, *empty = NULL;
    connect_t *cop;
    channel_t *chp;
    int held = 0;

    if (!atomic_compare_exchange_strong(&exit_pid, &pid, -1))
        return;
    kspinlock_lock(&prp->vec_slock);
    thp = vector_lookup2(&prp->threads, 0);
    kspinlock_unlock(&prp->vec_slock);
    if (thp)
        thread_join_wait_ready(thp);
    if (!(prp->flags & RTMUX_FLG_PROC_TERMING) ||
        __atomic_load_n(&prp->num_active_threads, __ATOMIC_ACQUIRE) != 1 ||
        !thp || thp->state != STATE_REPLY)
        goto missed;
    cop = thp->blocked_on;
    if (!cop || TYPE_MASK(cop->type) != TYPE_CONNECTION ||
        !(chp = cop->channel))
        goto missed;
    kspinlock_lock(&chp->lock);
    if (thp->state == STATE_REPLY && thp->blocked_on == cop &&
        thp->prev.thread && cop->channel == chp && chp->process &&
        chp->process->pid == ROOTTASK_PID &&
        !(thp->internal_flags & RTMUX_ITF_MSG_DELIVERY) &&
        atomic_compare_exchange_strong(&exit_held, &empty, thp)) {
        ITF_SET(thp, RTMUX_ITF_MSG_DELIVERY);
        held = 1;
    }
    kspinlock_unlock(&chp->lock);
    if (held)
        return;
missed:
    atomic_store(&exit_deferred_pid, -pid);
    atomic_store(&exit_pid, 0);
}

void inject_exit_take(thread_t *thp, channel_t *chp)
{
    thread_t *held = thp;
    unsigned flags = RTMUX_ITF_MSG_DELIVERY | RTMUX_ITF_MSG_FORCE_RDY;

    if (!atomic_compare_exchange_strong(&exit_held, &held, NULL))
        return;
    kspinlock_lock(&chp->lock);
    if (thp->state == STATE_REPLY && thp->prev.thread &&
        (thp->internal_flags & flags) == flags)
        atomic_store(&exit_deferred_pid, thp->process->pid);
    kspinlock_unlock(&chp->lock);
    msg_claim_release(chp, thp);
    atomic_store(&exit_pid, 0);
}

/* How long an injected SchedSet failure holds the caller (us), other harts
 * kicked.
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

/* From ksys_sched_set once the change is applied. Only a lowering call fails,
 * so the caller can raise itself again with the failure still armed.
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

    /* One pending mark: tests that count displaced switches inject from one
     * thread.
     */
    atomic_store_explicit(&sched_failed_thr, act, memory_order_release);
    atomic_fetch_add_explicit(&sched_consumed, 1, memory_order_release);
    inject_sched_window();
    return true;
}

/* From the trap handler on every error return: consume act's SchedSet mark and
 * count it when the caller was switched out or owed a switch. Consuming it on
 * any other return keeps it from matching a later error.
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
 * deferred to thread context, so none may run inside force_ready's departure.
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

/* BUSY_SETTLE sample. Only the boot hart advances it; the leaf debug-class lock
 * keeps an arm or report off a hook in flight.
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

    /* A settle that already ran leaves nothing: what is queued is another's. */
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

/* The idle hold (PRIO_SETTLE_STATS 4), one word so a reset and the boot hart's
 * start cannot interleave: 0 none; IDLE_HOLD_ARMED | ms while armed; its end in
 * timer cycles once begun. Only the boot hart begins and ends it, each by CAS.
 * idle_hold_settles counts the deferred settles run during a hold, when only
 * the idle loop can have run them.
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

/* The pid whose next turnstile allocation fails, or -1; consumed once. */
static atomic_int armed_ts_pid = -1;
static atomic_bool ts_consumed;

/* Take a one-shot arm for prp's pid (armed, -1 when none): only the caller that
 * swaps it away delivers the failure, and marks it consumed. A non-NULL need
 * must also be set, read after the arm's acquire so that it is the value its
 * arming published with it.
 */
static int inject_take_pid_arm(atomic_int *armed,
                               atomic_bool *consumed,
                               const atomic_bool *need,
                               const process_t *prp)
{
    int pid = atomic_load_explicit(armed, memory_order_acquire);

    if (pid < 0 || !prp || prp->pid != pid ||
        (need && !atomic_load_explicit(need, memory_order_relaxed)) ||
        !atomic_compare_exchange_strong_explicit(
            armed, &pid, -1, memory_order_acq_rel, memory_order_relaxed))
        return 0;
    atomic_store_explicit(consumed, true, memory_order_release);
    return 1;
}

/* The pid whose next unblock notification is not delivered, or -1. */
static atomic_int armed_unblock_pid = -1;
static atomic_bool armed_unblock_any; /* reserved notices fail too */
static atomic_bool unblock_consumed;

int inject_should_fail_unblock(const process_t *prp, bool reserved)
{
    return inject_take_pid_arm(&armed_unblock_pid, &unblock_consumed,
                               reserved ? &armed_unblock_any : NULL, prp);
}

int inject_should_fail_turnstile(process_t *prp)
{
    return inject_take_pid_arm(&armed_ts_pid, &ts_consumed, NULL, prp);
}

/* One-shot stalls, one per site: the pid whose next pass stalls (-1 none) and
 * for how long; consumed once.
 */
static struct {
    atomic_int pid;
    atomic_uint ms;
    atomic_bool taken, release;

    /* A release seen by the end of the last hold, whatever ended it (the
     * INJECT_SITE_*_RELEASED selectors), and whether the last hold ended on a
     * release made in it (INJECT_STATUS_RELEASE_ENDED).
     */
    atomic_bool released_seen;
    atomic_bool release_ended;
    atomic_uint hold_order; /* HOLD_ENTERED, HOLD_RELEASED, set in order */
    atomic_bool done_seen;  /* its done() held by then */
    atomic_bool finished;   /* the held caller has acted since the arm */
    atomic_int holding;     /* pid + 1 of the process held now, or 0 */
    atomic_bool arming;     /* an arm is writing the site's state */
    atomic_uint tid;        /* pthread_t a tid-keyed site waits for */
} stall_site[STALL_SITES] = {
    [0 ... STALL_SITES - 1] = {.pid = -1},
};

/* The time counter as the last STALL_TIMER_FIRE hold since its arm began and as
 * it ended; 0 until then (TIMER_FIRE_HOLD).
 */
static atomic_ullong timer_fire_hold_in, timer_fire_hold_out;

/* Whether thp is the thread the tid-keyed site waits for. */
static bool inject_tid_is(enum inject_site site, const thread_t *thp)
{
    return thp->tid + 1 ==
           atomic_load_explicit(&stall_site[site].tid, memory_order_acquire);
}

/* hold_order bits, each set once per arm by a fetch-or, so the value one of
 * them returns says whether the other came first: the hold entering
 * (inject_stall_pred) and the release (INJECT_OP_SITE_RELEASE).
 */
#define HOLD_ENTERED 1U
#define HOLD_RELEASED 2U

static _Atomic(thread_t *) stalled_waiter;
static atomic_int wake_claims;
static atomic_int intr_before_switch_pid;
static atomic_int intr_after_select_pid;
static atomic_int intr_select_seen;
atomic_uint inject_empty_steal_locks;  /* SCHED_STATS 0 */
atomic_uint inject_as_slock_takes;     /* SCHED_STATS 1 */
atomic_uint inject_sched_set_waits;    /* INJECT_SCHED_SET_WAITS */
atomic_ullong inject_sched_set_waited; /* INJECT_SCHED_SET_WAITED */
static atomic_uint spent_wakes;        /* INJECT_SCHED_SPENT_WAKES */
static atomic_uint handed_pin_waits;   /* INJECT_SCHED_HANDED_PIN_WAITS */
/* SCHED_STATS 2, 3 */
atomic_uint inject_futile_steal_locks[INJECT_STEAL_SCANS]
                                     [CONFIG_PROCESSORS_MAX];

/* A SCHED_STATS count, mod 2^31, set back to 0 by the read if reset. */
static int sched_stat_take(atomic_uint *count, bool reset)
{
    unsigned n = reset
                     ? atomic_exchange_explicit(count, 0, memory_order_relaxed)
                     : atomic_load_explicit(count, memory_order_relaxed);

    return (int) (n & INT32_MAX);
}

/* NET_CRED: a remote client's credentials. On no credential_list and never
 * passed to cred_set; plain stores, so a test installs it before any rcvid call
 * on the connection.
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
            if (!remote_ipc_live(prp))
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

    int ret = EOK;

    if (action == INJECT_POKE_STOP) {
        unready(thp, STATE_STOPPED);
    } else if (action == INJECT_POKE_UNBLOCK) {
        (void) force_ready(thp, ETIMEDOUT);
    } else if (action == INJECT_POKE_INTR) {
        /* As thread_interrupt: end only the wait read here. */
        uint32_t wake_seq = thread_wake_seq(thp);

        if (STATE_INTERRUPTIBLE(thp))
            (void) force_ready_wait(thp, EINTR, wake_seq);
        else
            ret = EAGAIN;
    } else {
        ready(thp);
    }
    tthread_unpin(thp);
    return ret;
}

/* PIN_COUNT: move or check thread tid's pin count. Not pinned for this (that
 * would change the count): vec_slock and the RCU section keep it. ESRCH means
 * it has left the vector.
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

/* TAKE_RACE: the armed thread and the step reached. Each hart's step waits for
 * the other's; a wait that ends on its bound aborts the race.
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


/* Stand in for the PLIC handler finding thp active: set PENDING once for the
 * armed process.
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

/* Claim a one-shot stall armed for the site's pid and spin for its time, until
 * released, or until *watch clears.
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

/* Harts spinning in inject_stall_until or an IPI_DEBUG_SPIN, and per hart the
 * grace-period waits that found one (INJECT_OP_RCU_STALL_WAITS).
 */
static atomic_ullong stall_harts;
static atomic_uint rcu_stall_waits[CONFIG_PROCESSORS_MAX];

/* Mark this hart as held by an injected interrupts-off spin (IPI_DEBUG_SPIN),
 * or no longer: a grace-period wait that this spin holds up is then counted.
 */
void inject_spin_stalls(bool on)
{
    if (on)
        atomic_fetch_or_explicit(&stall_harts, 1ULL << get_cpunum(),
                                 memory_order_release);
    else
        atomic_fetch_and_explicit(&stall_harts, ~(1ULL << get_cpunum()),
                                  memory_order_release);
}

/* From rcu_sched_wait() per pass on hart cpu: count the wait once cpu is seen
 * stalled.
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

/* The time, read after every memory read before it. The time CSR counts as
 * device input, which an acquire load does not order, so a time read could
 * otherwise come from before a load that precedes it in program order.
 */
static inline uint64_t inject_time_after_reads(void)
{
    __asm__ volatile("fence r, i" ::: "memory");
    return r_time();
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
    bool release_seen, release_early, release_ended, expired = false;
    bool done_seen = false;

    if (!inject_stall_claim_pid(site, prp_pid, &end))
        return false;
    if (waiter) {
        atomic_store_explicit(&wake_claims, 0, memory_order_relaxed);
        atomic_store_explicit(&stalled_waiter, waiter, memory_order_release);
    }

    /* Marked before it is seen taken: a grace-period wait the test starts on
     * seeing the stall must find it.
     */
    atomic_fetch_or_explicit(&stall_harts, 1ULL << get_cpunum(),
                             memory_order_release);
    atomic_store_explicit(&stall_site[site].holding, prp_pid + 1,
                          memory_order_release);

    /* A release that set its bit before this one came before the hold and did
     * not end it; one after it came while it held. The two fetch-ors on one
     * word leave no window between the look and the entry.
     */
    release_early =
        atomic_fetch_or_explicit(&stall_site[site].hold_order, HOLD_ENTERED,
                                 memory_order_acq_rel) &
        HOLD_RELEASED;
    atomic_store_explicit(&stall_site[site].taken, true, memory_order_release);
    inject_spin_begin();
    for (;;) {
        /* The clock after the release is read: a release counts only if a time
         * read once it was seen is still before the deadline, so one read after
         * the deadline passed, which had already ended the hold, does not.
         */
        release_seen = atomic_load_explicit(&stall_site[site].release,
                                            memory_order_acquire);
        expired = inject_time_after_reads() >= end;

        /* After the release is read: done() may have come true just before a
         * release this hart was late to see.
         */
        done_seen = done && done(arg);
        if (expired || release_seen || done_seen ||
            (watch && !__atomic_load_n(watch, __ATOMIC_ACQUIRE)))
            break;
    }

    /* What ended the hold is what was read when it decided to end: a release
     * read below came after that decision, and did not end it.
     */
    release_ended = release_seen && !release_early && !expired;
    if (!release_seen) /* by now: it may have come since the last look */
        release_seen = atomic_load_explicit(&stall_site[site].release,
                                            memory_order_acquire);
    atomic_store_explicit(&stall_site[site].released_seen, release_seen,
                          memory_order_release);
    atomic_store_explicit(&stall_site[site].release_ended, release_ended,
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

/* Hold thp's process at the tid-keyed site as inject_stall_pred does, if thp is
 * the thread it waits for.
 *
 * Returns whether the hold was taken.
 */
static bool inject_stall_tid_pred(enum inject_site site,
                                  const thread_t *thp,
                                  bool (*done)(void *),
                                  void *arg)
{
    return inject_tid_is(site, thp) && thp->process &&
           inject_stall_pred(site, thp->process->pid, NULL, NULL, done, arg);
}

/* Hold thp at site if it is the thread the site waits for. */
static void inject_stall_tid(enum inject_site site, const thread_t *thp)
{
    if (inject_tid_is(site, thp))
        inject_stall_once(site, thp->process, NULL);
}

/* Hooks that only hold their caller: the process prp, thp's process, or thp
 * when the tid-keyed site waits for it.
 */
#define INJECT_PRP_HOOK(fn, site, type)     \
    void fn(type *prp)                      \
    {                                       \
        inject_stall_once(site, prp, NULL); \
    }
#define INJECT_THP_HOOK(fn, site, type)              \
    void fn(type *thp)                               \
    {                                                \
        inject_stall_once(site, thp->process, NULL); \
    }
#define INJECT_TID_HOOK(fn, site, type) \
    void fn(type *thp)                  \
    {                                   \
        inject_stall_tid(site, thp);    \
    }

/* Validate before changing any state belonging to an existing arm. */
static bool inject_stall_args_valid(uint64_t pid, uint64_t ms)
{
    return pid <= INT32_MAX && ms != 0 && ms <= INJECT_SPIN_MAX_MS;
}

static atomic_uint *inject_arm_tid(unsigned site);
static void inject_kill_watch_open(int pid);
static connect_t *_Atomic block_release_cop;
static atomic_uint stall_arm_tid, stall_arm_site; /* the STALL_ARM hold */

/* Arming a site: begin (validates, takes the site's arm word, EBUSY on a
 * concurrent arm), disarm the previous arm, set parameters, commit; or abort
 * after begin. Disarming first keeps a hold from pairing its pid with this
 * arm's tid or parameters.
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

/* Begin a single-site arm and disarm the previous one; an errno. */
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

/* Arm a begun site for pid, ms (and tid where it names a thread); release the
 * arm word.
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
    if (site == STALL_TIMER_FIRE) {
        atomic_store_explicit(&timer_fire_hold_in, 0, memory_order_relaxed);
        atomic_store_explicit(&timer_fire_hold_out, 0, memory_order_relaxed);
    }
    /* A new hold opens a new watch: only once the arm is valid and begun. */
    if (site == STALL_JOIN_KILL || site == STALL_KEXIT_KILL)
        inject_kill_watch_open((int) pid);
    atomic_store_explicit(&stall_site[site].taken, false, memory_order_relaxed);
    atomic_store_explicit(&stall_site[site].release, false,
                          memory_order_relaxed);
    atomic_store_explicit(&stall_site[site].released_seen, false,
                          memory_order_relaxed);
    atomic_store_explicit(&stall_site[site].release_ended, false,
                          memory_order_relaxed);
    atomic_store_explicit(&stall_site[site].hold_order, 0,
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

/* Contended lock path, chain lock dropped, waiter published but not queued. */
INJECT_PRP_HOOK(inject_mutex_lock_stall, STALL_LOCK, process_t)

/* Called with the chain lock held, before WAITING is published. */
INJECT_PRP_HOOK(inject_mutex_lock_early, STALL_LOCK_EARLY, process_t)

/* Called with the chain lock dropped, after the priority walk. */
INJECT_PRP_HOOK(inject_mutex_lock_propagated, STALL_LOCK_PROPAGATED, process_t)

/* From force_ready before it takes a waiter's chain lock or channel lock. */
void inject_force_ready_stall(thread_t *thp)
{
    if (atomic_load_explicit(&stalled_waiter, memory_order_acquire) == thp)
        atomic_fetch_add_explicit(&wake_claims, 1, memory_order_relaxed);
    inject_stall_once(STALL_FORCE_READY, thp->process, NULL);
}

INJECT_TID_HOOK(inject_imto_bounce_stall, STALL_IMTO_BOUNCE, thread_t)

bool inject_block_recheck_stall(thread_t *thp)
{
    /* The blocking hart may be idle and enter here with interrupts disabled. */
    return inject_tid_is(STALL_BLOCK_RECHECK, thp) &&
           inject_stall_until(STALL_BLOCK_RECHECK, thp->process, NULL, NULL);
}

/* Called once the held recheck has acted on its thread. */
void inject_block_recheck_done(void)
{
    atomic_store_explicit(&stall_site[STALL_BLOCK_RECHECK].finished, true,
                          memory_order_release);
}


/* From timeout_start for a thread waiting in a state its timeout flags name,
 * before it marks the timer active. Callers may hold a channel, dispatch or
 * sync chain lock.
 */
INJECT_TID_HOOK(inject_timeout_start_stall, STALL_TIMEOUT_START, const thread_t)

/* PLIC dispatch, trap context, after delivering to prp, before done. */
static atomic_int irq_dispatch_pid =
    -1; /* the process STALL_IRQ_DISPATCH holds for */

INJECT_PRP_HOOK(inject_irq_dispatch_stall, STALL_IRQ_DISPATCH, const process_t)

/* From __interrupt_mask: the armed process's first mask after the arm releases
 * the hold, so a hold ending on it shows the mask ran before the dispatch was
 * done. The release is latched in any hold state, even before the hold is
 * entered. A mask during the arm kcall is out of contract.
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

/* PLIC dispatch, trap context, once it loaded target (IST of itp), before it
 * wakes it or marks it pending.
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

/* An interrupt delivery found target not waiting, before marking it pending.
 * Trap context, or a kcall holding intr_attach_slock and a vec_slock.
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

/* Mode 1 waits for another attachment, not an empty queue. The mode is read on
 * the first look, so an arm made during the hold does not change it.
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

/* From interrupt_mask_claim in trap context before intr_slock. The first
 * attachment is read unlocked: none is freed while this hart is in the
 * interrupt (reap and detach flush first).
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

/* ksys_thread_cancel, between reading a foreign target's wait and posting. */
INJECT_THP_HOOK(inject_cancel_stall, STALL_CANCEL, thread_t)

void inject_sync_waker_stall(thread_t *thp)
{
    inject_stall_once(STALL_SYNC_WAKER, thp->process, thp);
}

/* From a thread about to publish a blocked state (may hold a sync chain lock),
 * and from a hart stealing thp between the two dispatch locks.
 */
INJECT_TID_HOOK(inject_steal_stall, STALL_STEAL, thread_t)

/* adjust_priority: READY thp requeued, its run queue locked. */
INJECT_TID_HOOK(inject_reprio_stall, STALL_REPRIO, thread_t)

/* Called with the queue of thp looked up and not locked. */
INJECT_TID_HOOK(inject_reprio_lock_stall, STALL_REPRIO_LOCK, thread_t)

/* ready(): thp READY, not yet linked on the queue it has locked. */
INJECT_TID_HOOK(inject_ready_link_stall, STALL_READY_LINK, thread_t)

/* Polled by the STALL_SCHED_SET hold: the hart passes a quiescent state each
 * time, as the wait for a held claim does (sched_set_claim). The held change
 * reads nothing RCU protects there (its thread is pinned, its sporadic data its
 * own under the claim), so a grace period started meanwhile, such as the one a
 * destroy of the thread waits for, ends during the hold.
 */
static bool sched_set_stall_quiescent(void *arg)
{
    (void) arg;
    rcu_sched_quiescent();
    return false;
}

/* sched_thread making thp sporadic: its sporadic data in hand, no lock held. */
void inject_sched_set_stall(thread_t *thp)
{
    (void) inject_stall_tid_pred(STALL_SCHED_SET, thp,
                                 sched_set_stall_quiescent, NULL);
}

/* A reap that waits for the pins of a thread in place found one held by the
 * change its destroy handed the sporadic cleanup (tthread_wait_unpinned).
 */
void inject_note_handed_pin_wait(void)
{
    atomic_fetch_add_explicit(&handed_pin_waits, 1, memory_order_relaxed);
}

/* Called by ready_default with this hart's dispatch lock held and interrupts
 * off: count a wakeup made from an interrupt while act, the hart's thread, is
 * sporadic with its budget spent and not yet dropped, the tick that spent it
 * having only asked kernel exit to drop it. The policy is read before ss_info,
 * as the clock handler does: sporadic, the data stays until a grace period this
 * hart, interrupts off, holds up.
 */
void inject_note_spent_wake(const thread_t *act)
{
    const sched_info_t *ss;

    if (!act || !in_interrupt() || act->policy != SCHED_SPORADIC)
        return;
    ss = act->schedinfo.ss_info;
    if (ss && ss->org_priority == 0 && ss->curr_budget == 0)
        atomic_fetch_add_explicit(&spent_wakes, 1, memory_order_relaxed);
}

/* What the hold of STALL_SCHED_SET_FREE has seen, for
 * SITE_STATUS(INJECT_SITE_SCHED_SET_FREE_YIELD): 0 until the waiting change's
 * hart has a thread queued above the waiter and a reschedule posted for it,
 * then its hart + 1 | the waiter's tid + 1 << 8.
 */
static atomic_uint sched_set_free_yield;

/* Polled by the hold on the waiting change's hart: what sched_set_yield looks
 * at, and the hart's queue, read without its lock (a stale read only delays the
 * sight). It records the first sight and never ends the hold.
 */
static bool sched_set_free_saw_yield(void *arg)
{
    const thread_t *act = arg;
    kdispatch_t *dpp;

    if (!act || !(dpp = act->dpp) || !DISPATCH_ANY(dpp) ||
        DISPATCH_HIGHEST_PRI(dpp) <= act->priority)
        return false;
    if (GIVE_WAY_DUE(act))
        atomic_store_explicit(&sched_set_free_yield,
                              (get_cpunum() + 1) | ((act->tid + 1) << 8),
                              memory_order_release);
    return false;
}

/* A contended change of thp that has seen its claim free, before it takes it
 * (sched_set_claim): interrupts on, no lock held.
 */
void inject_sched_set_free_stall(thread_t *thp)
{
    if (!inject_tid_is(STALL_SCHED_SET_FREE, thp))
        return;
    atomic_store_explicit(&sched_set_free_yield, 0, memory_order_relaxed);
    (void) inject_stall_tid_pred(STALL_SCHED_SET_FREE, thp,
                                 sched_set_free_saw_yield,
                                 get_active_thread(get_cpunum()));
}

/* Settles of the STALL_PRIO_SETTLE thread now in inject_prio_settle_stall,
 * counted before they read the arm and until the hold has published its end: an
 * arm waits for none to be left (prio_settle_arm), so the arm a counted settle
 * reads does not change under it but to a disarm, and a hold of an earlier arm
 * cannot publish its end over the flags of a later one.
 */
static atomic_uint prio_settle_holds;

/* Called by a deferred settle with thp popped from its list and pinned, before
 * it recomputes thp's priority, with no lock held.
 */
void inject_prio_settle_stall(thread_t *thp)
{
    int pid;

    if (thp->tid + 1 != atomic_load_explicit(&stall_site[STALL_PRIO_SETTLE].tid,
                                             memory_order_relaxed))
        return;
    atomic_fetch_add_explicit(&prio_settle_holds, 1, memory_order_relaxed);

    /* Counted before it reads the arm: pairs with prio_settle_arm. The pid
     * first: its acquire makes the tid read below the one its arm committed, so
     * the claim takes only an arm of this thread.
     */
    atomic_thread_fence(memory_order_seq_cst);
    pid = atomic_load_explicit(&stall_site[STALL_PRIO_SETTLE].pid,
                               memory_order_acquire);
    if (pid >= 0 && thp->process && pid == thp->process->pid &&
        thp->tid + 1 == atomic_load_explicit(&stall_site[STALL_PRIO_SETTLE].tid,
                                             memory_order_relaxed))
        (void) inject_stall_until(STALL_PRIO_SETTLE, thp->process, NULL, NULL);
    atomic_fetch_sub_explicit(&prio_settle_holds, 1, memory_order_release);
}

/* Arm STALL_PRIO_SETTLE as inject_stall_arm_tid does, once no settle that could
 * have claimed the previous arm is left in inject_prio_settle_stall; an errno,
 * EBUSY if one is still there after the longest hold.
 */
static int prio_settle_arm(uint64_t pid, uint64_t ms, unsigned tid)
{
    uint64_t end;
    int ret = inject_arm_prepare(STALL_PRIO_SETTLE, pid, ms);

    if (ret != EOK)
        return ret;

    /* From the disarm, not before inject_arm_prepare, which can itself stall
     * (STALL_ARM) for as long as a settle's hold.
     */
    end = r_time() +
          (INJECT_SPIN_MAX_MS + 1000ULL) * (qtimeptr->cycles_per_sec / 1000);

    /* After the disarm: a settle not counted below claims no arm of before. */
    atomic_thread_fence(memory_order_seq_cst);
    inject_spin_begin();
    while (atomic_load_explicit(&prio_settle_holds, memory_order_acquire)) {
        if (r_time() >= end) {
            ret = EBUSY;
            break;
        }
    }
    inject_spin_end();
    if (ret != EOK)
        inject_arm_abort(STALL_PRIO_SETTLE);
    else
        inject_arm_commit(STALL_PRIO_SETTLE, pid, ms, tid);
    return ret;
}

INJECT_TID_HOOK(inject_block_stall, STALL_BLOCK, thread_t)

/* After the rcvid lookup of a reply, error or follow-up copy, before it reads
 * received->channel: hold until a channel destroy elsewhere has detached the
 * connection (or time passes). The caller's RCU-sched section keeps the channel
 * alive.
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


/* Called by a send that has looked for a receiver and dropped the lock. */
INJECT_TID_HOOK(inject_send_pick_window, STALL_SEND_PICK, const thread_t)


/* Called between the copy of a long message and the look at its head. */
INJECT_TID_HOOK(inject_cap_peek_window, STALL_CAP_PEEK, const thread_t)


/* cap_revoke_object_all_tables, after revoking in swept's table: hold when it
 * is the walker's own.
 */
void inject_cap_sweep_window(const process_t *swept)
{
    const thread_t *act = get_active_thread(get_cpunum());

    if (act && act->process == swept)
        inject_stall_tid(STALL_CAP_SWEEP, act);
}

/* Called by msg_readv with its claim on the client taken: hold it. */
void inject_claim_held(void)
{
    thread_t *act = get_active_thread(get_cpunum());

    if (act)
        (void) inject_stall_until(STALL_CLAIM_HELD, act->process, NULL, NULL);
}

/* HOLD_EXIT_DESTROY: the held process and until when (r_time). */
static atomic_int exit_hold_pid = -1;
static _Atomic uint64_t exit_hold_end;

/* SLOW_REAP: parent pid (high half) and ms (low half; 0 none), taken whole by
 * one exit; and the arming process, which is no candidate.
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

/* HOLD_EXIT_THREAD: the process (-1 none) and thread an exit leaves alone, and
 * until when (r_time; 0 until disarmed).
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

/* ABANDON_EXEC: the process whose next exec is given up, its stage (0 armed, 1
 * begin asked to run again) and from stage 1 the shell naming it.
 */
static atomic_int abandon_exec_pid = -1;
static atomic_int abandon_exec_stage;
static atomic_int abandon_exec_shell = -1;

/* Whether an exec's begin step in prp, its work done, must ask to run again:
 * the first call of the armed exec.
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

/* Whether this begin step must find the loader shell gone: the call after the
 * one held, same exec. Disarms.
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

/* force_ready found thp claimed: let the held claimer go and give it time to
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

/* Notification delivery: receiver claimed, not yet off its queue. */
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

/* Notification delivery: receiver off its queue, claim dropped, status not
 * stored.
 */
INJECT_THP_HOOK(inject_notification_status_window,
                STALL_NOTIFY_STATUS,
                const thread_t)

/* A thread as one word, its process above its tid; 0 without a process. */
static unsigned long long inject_thread_key(const thread_t *thp)
{
    return thp->process
               ? (unsigned long long) thp->process->pid << 32 | (thp->tid + 1)
               : 0;
}

/* The thread whose sporadic steps are counted, 0 for none. */
static atomic_ullong ss_watched;
static atomic_uint ss_counter[INJECT_SS_IDLE + 1];

static bool inject_ss_watched(const thread_t *thp)
{
    return atomic_load_explicit(&ss_watched, memory_order_acquire) ==
           inject_thread_key(thp);
}

/* Replenishment lock held, thp's budget just refilled, due at due. */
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

/* INJECT_SEEN_READY_*, and the harts in the window, whose hold goes by it. */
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

/* force_ready read thp as ready, before it looks at thp's flags. */
void inject_force_ready_seen_ready(thread_t *thp)
{
    if (atomic_load_explicit(&stall_site[STALL_SEEN_READY].pid,
                             memory_order_relaxed) != thp->process->pid)
        return;

    /* Counted before the claim: a disarmed site with no hart here has no hold
     * to disturb.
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

/* Claim the stall armed at site for prp and spin until thp has a flag in bits,
 * the site is released, or its time passes.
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

/* force_ready on a reply-blocked thp before it takes the channel lock: wait for
 * a reply to claim thp.
 */
void inject_unblock_force_window(thread_t *thp)
{
    inject_stall_for_flags(STALL_UNBLOCK_FORCE, thp->process, thp,
                           RTMUX_ITF_MSG_DELIVERY);
}

/* A reply or error claimed client and looked for its unblock notification: wait
 * for a timeout to queue one.
 */
void inject_unblock_reply_window(const thread_t *client)
{
    thread_t *act = get_active_thread(get_cpunum());

    if (act)
        inject_stall_for_flags(STALL_UNBLOCK_REPLY, act->process, client,
                               RTMUX_ITF_UNBLOCK_QUEUED);
}

/* SLOW_KPAGE_ZERO: the caught roottask thread, its delay and pages left. */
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

/* A held refresh or transfer answers TLB flushes, which another hart's
 * shootdown may wait for with interrupts off; never done.
 */
static bool inject_refresh_poll(void *arg)
{
    (void) arg;
    cpu_tlb_flush_poll();
    return false;
}

/* kext_kpage_refresh on roottask's thread act, the access of the page's entries
 * taken: held for the client it serves.
 */
void inject_page_refresh_window(const thread_t *act)
{
    const thread_t *client = __atomic_load_n(&act->client, __ATOMIC_ACQUIRE);

    if (client)
        (void) inject_stall_pred(STALL_PAGE_REFRESH, client->process->pid, NULL,
                                 NULL, inject_refresh_poll, NULL);
}

/* A transfer step into dprp that has translated a tracked page and marked its
 * step (pc_xfer_step odd), before its copy: held for dprp.
 */
void inject_xfer_store_window(const process_t *dprp)
{
    if (dprp && (atomic_load_explicit(&pcpu_array[get_cpunum()].pc_xfer_step,
                                      memory_order_relaxed) &
                 1))
        (void) inject_stall_pred(STALL_XFER_STORE, dprp->pid, NULL, NULL,
                                 inject_refresh_poll, NULL);
}

/* A contended lock's priority walk, a turnstile's owner read and pinned, before
 * it checks that the turnstile still names that owner and reads what the owner
 * waits on; no spinlock held.
 */
INJECT_THP_HOOK(inject_pi_walk_owner_window,
                STALL_PI_WALK_OWNER,
                const thread_t)

/* A contended lock's priority walk that read a cycle of mutexes back to its
 * waiter, before it checks the cycle again; no spinlock held.
 */
INJECT_THP_HOOK(inject_pi_cycle_confirm_window,
                STALL_PI_CYCLE_CONFIRM,
                const thread_t)

/* A sync call of thp, its words checked and translated, no spinlock held. */
INJECT_THP_HOOK(inject_sync_keyed_window, STALL_SYNC_KEYED, const thread_t)

/* A call has interrupts off until it lets go of its first lock. Off here, the
 * unmap's shootdown would wait for the end of the hold, with the words still in
 * this hart's TLB; no lock is held yet, so turn them on that much sooner.
 */
void inject_sync_probed_window(const thread_t *act)
{
    interrupt_enable_unnested();
    inject_stall_once(STALL_SYNC_PROBED, act->process, NULL);
}

/* STALL_JOIN_KILL's end test: the kill's IPI was taken in this call, so only
 * its marks are left for the return to find. thread_destroy sets ONLYME on a
 * thread active on another hart, sends it IPI_RESCHED and then drops its
 * destroy claim: once ONLYME is set and the claim is dropped, that IPI has been
 * posted, and once this hart has no IPI_RESCHED pending and the thread has the
 * resched mark, it has been taken here (an earlier one may have set the mark,
 * but not left the kill's pending).
 */
static bool inject_join_killed(void *arg)
{
    const thread_t *act = arg;

    return (__atomic_load_n(&act->flags, __ATOMIC_ACQUIRE) &
            RTMUX_FLG_THR_ONLYME) &&
           !__atomic_load_n(&act->destroy_claim, __ATOMIC_ACQUIRE) &&
           !(atomic_load_explicit(&pcpu_array[get_cpunum()].pc_ipicmds,
                                  memory_order_acquire) &
             IPI_RESCHED) &&
           (atomic_load_explicit(&act->async_flags, memory_order_acquire) &
            RTMUX_ATF_SMP_RESCHED);
}

/* The process whose thread STALL_JOIN_KILL or STALL_KEXIT_KILL last held, and
 * whether a thread of it has since returned to U-mode with a kill pending
 * (INJECT_SITE_KILL_ESCAPED). An arm for a pid opens the watch for that pid
 * (KILL_WATCH_OPEN), the hold's end installs its pid only into a watch open for
 * it, and a release closes it (KILL_WATCH_CLOSED), so a hold that ends after
 * the release, or a hold of an arm for another pid since replaced, installs
 * nothing. An open or closed watch matches no pid.
 */
#define KILL_WATCH_OPEN(pid) ((1LL << 32) | (long long) (pid))
#define KILL_WATCH_CLOSED (-1LL)
static atomic_llong kill_watch_pid = KILL_WATCH_CLOSED;
static atomic_bool kill_escaped;

static void inject_kill_watch(int pid)
{
    long long open = KILL_WATCH_OPEN(pid);

    (void) atomic_compare_exchange_strong_explicit(&kill_watch_pid, &open, pid,
                                                   memory_order_acq_rel,
                                                   memory_order_relaxed);
}

/* From the arm's commit, before its pid is published. */
static void inject_kill_watch_open(int pid)
{
    atomic_store_explicit(&kill_escaped, false, memory_order_relaxed);
    atomic_store_explicit(&kill_watch_pid, KILL_WATCH_OPEN(pid),
                          memory_order_release);
}

/* A join kcall, before its vec_slock. Interrupts are still off from the trap:
 * on, the kill's IPI is taken here, in the call, as it is once the call lets go
 * of a lock. Only an armed pid's join turns them on.
 */
void inject_join_kill_window(thread_t *act)
{
    if (atomic_load_explicit(&stall_site[STALL_JOIN_KILL].pid,
                             memory_order_relaxed) != act->process->pid)
        return;
    interrupt_enable_unnested();
    if (inject_stall_pred(STALL_JOIN_KILL, act->process->pid, NULL, NULL,
                          inject_join_killed, act))
        inject_kill_watch(act->process->pid);
}

/* A thread returns to U-mode, from a kernel call's fast return or from
 * kernel_exit.
 */
void inject_note_user_return(const thread_t *act)
{
    if ((__atomic_load_n(&act->flags, __ATOMIC_ACQUIRE) &
         RTMUX_FLG_THR_KILLSELF) &&
        act->process &&
        act->process->pid ==
            atomic_load_explicit(&kill_watch_pid, memory_order_acquire))
        atomic_store_explicit(&kill_escaped, true, memory_order_release);
}

/* STALL_KEXIT_KILL's end test: the thread has been marked for the kill. Its
 * first test inside the hold stores whether the thread was marked before the
 * hold was published (kexit_kill_late), so the store comes before the hold's
 * done_seen that INJECT_SITE_KEXIT_KILL_TAKEN reads with it.
 */
struct kexit_kill_hold {
    const thread_t *thp;
    bool late, begun;
};
static atomic_bool kexit_kill_late;

static bool inject_kexit_marked(const thread_t *thp)
{
    return (__atomic_load_n(&thp->flags, __ATOMIC_ACQUIRE) &
            RTMUX_FLG_THR_KILLSELF) != 0;
}

static bool inject_kexit_killed(void *arg)
{
    struct kexit_kill_hold *hold = arg;

    if (!hold->begun) {
        hold->begun = true;
        atomic_store_explicit(&kexit_kill_late, hold->late,
                              memory_order_relaxed);
    }
    return inject_kexit_marked(hold->thp);
}

/* kernel_exit, past its special-return check, with interrupts on: a thread of
 * the armed pid whose last kernel call was the null call.
 */
void inject_kexit_kill_window(thread_t *thp)
{
    struct kexit_kill_hold hold = {.thp = thp};

    if (!thp->process ||
        atomic_load_explicit(&stall_site[STALL_KEXIT_KILL].pid,
                             memory_order_relaxed) != thp->process->pid ||
        thp->syscall != 0)
        return;

    /* Read before the hold is published (its holding store is a release), so a
     * fault that waited to see the hold marks the thread after this; kept by
     * the thread that took the hold only.
     */
    hold.late = inject_kexit_marked(thp);
    if (inject_stall_pred(STALL_KEXIT_KILL, thp->process->pid, NULL, NULL,
                          inject_kexit_killed, &hold))
        inject_kill_watch(thp->process->pid);
}

/* STALL_FAULT_KILL's end test: a watched thread returned to U-mode with the
 * kill pending, so there is nothing more to hold for.
 */
static bool inject_fault_kill_escaped(void *arg)
{
    (void) arg;
    return atomic_load_explicit(&kill_escaped, memory_order_acquire);
}

/* deliver_fault, before it marks the siblings for the kill: wait, for the
 * STALL_FAULT_KILL hold's ms at most and without claiming it, until a sibling
 * is held by STALL_KEXIT_KILL, so the mark comes inside that hold.
 */
void inject_fault_kill_begin(const thread_t *thp)
{
    int pid = thp->process->pid;
    uint64_t end;

    if (atomic_load_explicit(&stall_site[STALL_FAULT_KILL].pid,
                             memory_order_acquire) != pid)
        return;
    end = r_time() + atomic_load_explicit(&stall_site[STALL_FAULT_KILL].ms,
                                          memory_order_relaxed) *
                         (qtimeptr->cycles_per_sec / 1000);
    /* A release, or an arm's replacement, ends the wait as it ends the hold. */
    while (atomic_load_explicit(&stall_site[STALL_KEXIT_KILL].holding,
                                memory_order_acquire) != pid + 1 &&
           !atomic_load_explicit(&stall_site[STALL_FAULT_KILL].release,
                                 memory_order_acquire) &&
           atomic_load_explicit(&stall_site[STALL_FAULT_KILL].pid,
                                memory_order_relaxed) == pid &&
           inject_time_after_reads() < end)
        ;
}

/* deliver_fault, between marking the siblings for the kill and sending them the
 * kill's IPIs (thread_destroy).
 */
void inject_fault_kill_window(const thread_t *thp)
{
    if (atomic_load_explicit(&stall_site[STALL_FAULT_KILL].pid,
                             memory_order_relaxed) != thp->process->pid)
        return;
    (void) inject_stall_pred(STALL_FAULT_KILL, thp->process->pid, NULL, NULL,
                             inject_fault_kill_escaped, NULL);
}

/* HOLD_REAP: the pid armed, and the time at which its hold ends. */
static atomic_int reap_hold_pid;
static atomic_ullong reap_hold_end;

bool inject_reap_held(const process_t *prp)
{
    return prp &&
           atomic_load_explicit(&reap_hold_pid, memory_order_acquire) ==
               (int) prp->pid &&
           r_time() <
               atomic_load_explicit(&reap_hold_end, memory_order_relaxed);
}

/* DROP_DEATH_NOTICE: the pid armed, 0 when taken. */
static atomic_int drop_death_notice;

bool inject_drop_death_notice(const process_t *prp)
{
    int pid = (int) prp->pid;

    return atomic_compare_exchange_strong(&drop_death_notice, &pid, 0);
}

/* thread_create: new thread published, not yet counted active. */
INJECT_PRP_HOOK(inject_thread_create_published,
                STALL_THREAD_CREATE,
                const process_t)

/* set_runmask readied a calling thread of prp it moved off this hart. */
INJECT_PRP_HOOK(inject_runmask_move_window, STALL_RUNMASK_MOVE, const process_t)

/* Called by timer_settime with the timer off the wheel and its lock held. */
INJECT_PRP_HOOK(inject_timer_settime_window,
                STALL_TIMER_SETTIME,
                const process_t)

/* Notification send queued, channel lock dropped, before it lends priority.
 * Only a kcall holds: in an interrupt the active thread is arbitrary.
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

/* Message send handed off to a waiting receiver of prp, lock dropped. */
INJECT_PRP_HOOK(inject_send_handoff_window, STALL_SEND_HANDOFF, const process_t)

/* A send for a virtual thread, from prp, readied its receiver. */
static atomic_uint netcon_window_hart; /* 1 + the hart that took the hold */

/* A hold that expired on its own is not marked: the test may not be watching
 * yet.
 */
void inject_netcon_ready_window(const process_t *prp)
{
    if (inject_stall_until(STALL_NETCON_READY, prp, NULL, NULL) &&
        atomic_load_explicit(&stall_site[STALL_NETCON_READY].released_seen,
                             memory_order_relaxed))
        atomic_store_explicit(&netcon_window_hart, get_cpunum() + 1,
                              memory_order_relaxed);
}

/* Reply, error or channel destroy of prp, before it ends a vthread's send. */
INJECT_PRP_HOOK(inject_remote_end_window, STALL_REMOTE_END, const process_t)
INJECT_PRP_HOOK(inject_remote_forward_window,
                STALL_REMOTE_FORWARD,
                const process_t)

/* The send that took the hold is past the old arm; no switch since the window.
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

/* EXIT_OVERLAPS: thread exits of a held process overlapping its hold (an exit
 * call begun during STALL_EXIT_HEIR, or a hand-over ended during
 * STALL_THREAD_COUNTED / STALL_THREAD_CREATE).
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

/* An exiting thread picked prp->valid_thp's successor, before storing it. */
INJECT_PRP_HOOK(inject_exit_heir_window, STALL_EXIT_HEIR, const process_t)

/* Channel destroy took a still-linked server connection out of chancons, before
 * clearing its channel.
 */
INJECT_PRP_HOOK(inject_chan_destroy_window, STALL_CHAN_DESTROY, const process_t)

/* POISON_PROCESS: the armed pid (-1 none) and the held, poisoned soul. The leaf
 * debug-class lock serializes arm, hold, check and release; a soul taken out is
 * freed after the lock is dropped.
 */
#define INJECT_POISON_BYTE 0x6d /* what the heap free (_sfree) writes */
static kspinlock_t poison_hold_slock = {
    .spin.name = "poison_hold_slock",
    .class_id = LOCK_CLASS_DEBUG,
    .owner_hart = 0xFF,
};
static int poison_pid = -1; /* atomic: read unlocked by the destroy hook */
static process_t *poison_held;

/* Crash unless held soul p is still all poison. */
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

/* Take the held soul out and check it; the caller frees it unlocked. */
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

/* From kext_process_destroy instead of freeing prp's soul (pid_was: its pid,
 * already cleared).
 *
 * Returns true when the soul is held; do not free it.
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

/* STALL_REMOTE_PIN: the last hold's finding in the low two bits, under the
 * arm's generation, so a hold publishes only into its own arm.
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

/* Connect attach to a remote node read service process srv, before pinning it.
 * The hold ends early if srv is freed.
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

INJECT_PRP_HOOK(inject_attach_publish_window,
                STALL_ATTACH_PUBLISH,
                const process_t)

/* msg_deliver_event / msg_verify_event copied the event. An unmap meanwhile
 * waits for this hart's flush, which the hold keeps off, so flush here as a TLB
 * eviction could, or the old translation would hide a second read.
 */
void inject_event_copied_window(const process_t *prp)
{
    if (inject_stall_until(STALL_EVENT_COPIED, prp, NULL, NULL))
        sfence_vma();
}

/* Connect detach claimed its slot, and after each thread it wakes. Preempt
 * sites leave a preemption pending for the detach's next checkpoint.
 */
void inject_detach_window(const process_t *prp, bool woke)
{
    if (!woke)
        inject_stall_once(STALL_DETACH, prp, NULL);
    if (inject_stall_until(woke ? STALL_DETACH_WOKE : STALL_DETACH_PREEMPT, prp,
                           NULL, NULL))
        pcpu_array[get_cpunum()].pc_pending_preempt_prio = UINT8_MAX;
}

INJECT_PRP_HOOK(inject_keydata_window, STALL_KEYDATA, const process_t)

/* FAIL_NEXT_CRED_ALLOC: the pid armed (-1: none). */
static atomic_int cred_fail_pid = -1;

/* cred_set, before making a new credential for prp. */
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

/* SOUL_GROW_CHECK: the armed pool (KSTAT_SOUL_COUNT none), its process, the
 * answer (0 not yet) and its arm. The leaf debug-class lock covers arm, claim
 * and answer; the grow runs unlocked.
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

/* object_alloc: grow the armed pool once before the pop, noting the kspinlocks
 * held.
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

/* SOUL_GROW_CHECK(pool, pid) arms; (KSTAT_SOUL_COUNT, 0) reads the answer. */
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

/* A STALL_FORCE_JOIN hold: its thread, and whether it has made its wake. */
struct force_join_hold {
    thread_t *thp;
    bool woken;
};

/* STALL_FORCE_JOIN's end test: the held thread is dead. Only a hold sees it
 * (INJECT_SITE_FORCE_JOIN_DEAD); afterwards the soul may be reused.
 *
 * The held wake may be the last one due, and then nothing would end the wait
 * inside the hold. So the hold makes the other waker's wake itself, once the
 * thread is being killed.
 */
static bool inject_force_join_dead(void *arg)
{
    struct force_join_hold *hold = arg;

    if (!hold->woken && (__atomic_load_n(&hold->thp->flags, __ATOMIC_ACQUIRE) &
                         RTMUX_FLG_THR_KILLSELF)) {
        hold->woken = true;
        (void) force_ready(hold->thp, _FORCE_KILL_SELF);
    }
    if (__atomic_load_n(&hold->thp->state, __ATOMIC_ACQUIRE) != STATE_DEAD)
        return false;
    atomic_store_explicit(&stall_site[STALL_FORCE_JOIN].finished, true,
                          memory_order_release);
    return true;
}

/* force_ready read thp waiting for a thread, before vec_slock. A caller in
 * thread_destroy holds the destroy claim its self-reap waits for: it is passed
 * over and the stall stays armed.
 */
void inject_force_join_window(const thread_t *thp)
{
    struct force_join_hold hold = {.thp = (thread_t *) thp};

    if (__atomic_load_n(&thp->destroy_claim, __ATOMIC_ACQUIRE))
        return;
    (void) inject_stall_pred(STALL_FORCE_JOIN, thp->process->pid, NULL, NULL,
                             inject_force_join_dead, &hold);
}

/* Thread-exit kcall, before its vec_slock (held by STALL_EXIT_HEIR). */
void inject_exit_begin(const process_t *prp)
{
    inject_exit_overlap_note(STALL_EXIT_HEIR, prp);
}

/* thread_create counted the new thread active, before readying it. */
INJECT_PRP_HOOK(inject_thread_create_counted,
                STALL_THREAD_COUNTED,
                const process_t)

/* pid << 32 | valid_thp id as the last exit hand-over during a
 * STALL_THREAD_CREATE hold left it, or -1.
 */
static atomic_llong create_held_valid_thp = -1;

static long long inject_valid_thp_note(const process_t *prp)
{
    /* The soul outlives this exit's kernel call (RCU-sched). */
    thread_t *thp = __atomic_load_n(&prp->valid_thp, __ATOMIC_ACQUIRE);

    return (long long) prp->pid << 32 | (thp ? (long long) thp->tid + 1 : 0);
}

/* An exiting thread's hand-over is done. Only the main thread's is recorded:
 * another's can end in the hold too.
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

/* IRQ_HEIR_PASSED: the armed process and the threads its heir pick passed. */
static atomic_int irq_heir_pid = -1;
static atomic_uint irq_heir_passed;

/* Heir pick, under intr_attach_slock and vec_slock, for each other thread that
 * cannot take a process-wide attachment.
 */
void inject_irq_heir_passed(const process_t *prp)
{
    if (atomic_load_explicit(&irq_heir_pid, memory_order_acquire) == prp->pid)
        atomic_fetch_add_explicit(&irq_heir_passed, 1, memory_order_relaxed);
}

/* pid << 32 | valid_thp id as the last STALL_EXIT_FLAG hold ended, or -1. */
static atomic_llong exit_flag_valid_thp = -1;

/* Called by an exiting thread before it marks its slot in the thread vector. */
void inject_exit_flag_window(const process_t *prp)
{
    if (inject_stall_until(STALL_EXIT_FLAG, prp, NULL, NULL))
        atomic_store_explicit(&exit_flag_valid_thp, inject_valid_thp_note(prp),
                              memory_order_release);
}

/* STALL_VECTOR_GROW's thread vector, resolved at arm. Should its memory be
 * reused, the armed pid no longer matches.
 */
static _Atomic(const vector_t *) vector_grow_vec;

/* vector_add, between copying the slots and switching to the copy. */
void inject_vector_grow_window(const vector_t *vec)
{
    process_t *prp;

    if (atomic_load_explicit(&vector_grow_vec, memory_order_acquire) != vec)
        return;
    prp = (process_t *) ((uintptr_t) vec - offsetof(process_t, threads));
    inject_stall_once(STALL_VECTOR_GROW, prp, NULL);
}

/* A send queued on prp's channel and blocked, before lending priority. */
INJECT_PRP_HOOK(inject_send_lend_window, STALL_SEND_LEND, const process_t)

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
INJECT_THP_HOOK(inject_stop_window, STALL_STOP, const thread_t)

/* Lossy, lock-free trace of IPC_BLK() writes to thread_t.blocked_on, so a hang
 * dump can name the last writer of a STATE_REPLY client with a NULL blocked_on.
 * Records keep all of internal_flags.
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

/* STALL_BLOCK_RELEASE: the armed thread, the connection its send blocked on,
 * and the holding hart + 1.
 */
static connect_t *_Atomic block_release_cop;
static thread_t *_Atomic block_release_thp; /* compared, not followed */

/* Whether thp is a published queued sender; note its connection. The sender
 * sets blocked_on, fences, then clears WAIT_PENDING, so the bit is read last.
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

/* block_release on thp's hart, dispatch lock held, chain lock dropped (thp may
 * already run elsewhere): hold until thp is a queued sender again, the site is
 * released or time passes.
 *
 * Returns whether it held.
 */
bool inject_block_release_window(thread_t *thp)
{
    if (!inject_tid_is(STALL_BLOCK_RELEASE, thp))
        return false;
    if (!inject_stall_pred(STALL_BLOCK_RELEASE, thp->process->pid, NULL, NULL,
                           inject_published_send, thp))
        return false;

    /* Only the thread that took the hold may repoint the query; published
     * before inject_block_release_done, which the query reads first.
     */
    atomic_store_explicit(&block_release_thp, thp, memory_order_relaxed);
    return true;
}

/* block_release on its way out after a hold. */
void inject_block_release_done(void)
{
    atomic_store_explicit(&stall_site[STALL_BLOCK_RELEASE].finished, true,
                          memory_order_release);
}

/* BLOCK_RELEASE_SENDER: see private/inject.h. One test at a time; a nonzero
 * answer for the held thread consumes the observation.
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
        /* Under vec_slock: a concurrent create can grow and free the array. */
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

/* Whether the reply that removed an unblock notification restarts as if
 * preempted: once, for the armed pid, after the 1 ms arm stall.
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

/* The STALL_COPIER hold, guarded by copier_hold_slock (a debug-class leaf,
 * taken under msg_copy_slock or with no lock): arm, the copier taking the hold,
 * a destroy giving up the job, a release, and the copier's time check are each
 * one critical section, so a hold comes only from the current arm, an arm is
 * refused during a hold, and a give-up counts only within it. copier_held is
 * compared, never dereferenced.
 *
 * The hold does not spin in the copier's kcall (that would starve the test's
 * threads queued on its hart): the copier leaves the job queued and yields at
 * the priority the held job lends it.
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
/* COPIER_HOLD_INFO: when the last hold began and ended, and how; began 0 means
 * none since the arm.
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

/* First thing in each locked section: a hold whose time is up ends at its
 * deadline.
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

/* The copier, under msg_copy_slock, requeues rcv's job (sender pid): take the
 * hold if armed for pid.
 */
void inject_copier_hold_begin(pid_t pid, const thread_t *rcv)
{
    kspinlock_lock(&copier_hold_slock);
    if (!copier_holding &&
        inject_stall_claim_pid(STALL_COPIER, pid, &copier_hold_end)) {
        /* Deadline less the length, which only an arm changes. */
        copier_hold_began =
            copier_hold_end -
            (uint64_t) atomic_load_explicit(&stall_site[STALL_COPIER].ms,
                                            memory_order_relaxed) *
                (qtimeptr->cycles_per_sec / 1000);
        copier_holding = true;
        copier_held = rcv;
        copier_hold_how = INJECT_COPIER_HOLD_ON;
        atomic_store_explicit(&diag_copier_polls, 0, memory_order_relaxed);

        /* Holding before seen taken: the test's destroy must find it on. */
        atomic_store_explicit(&stall_site[STALL_COPIER].taken, true,
                              memory_order_release);
    }
    kspinlock_unlock(&copier_hold_slock);
}

/* msg_copy_cancel_claimed gives up rcv's queued job: that ends the hold, a
 * give-up only before its time is up.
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

/* SITE_RELEASE of STALL_COPIER: end any hold and withdraw an untaken arm. */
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

/* At each copier call: whether a hold is on (the call takes no job). */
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

/* Arm STALL_COPIER: EINVAL as inject_stall_arm, EBUSY during a hold. */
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

/* Whether a copier step for sender pid ends at its first clock read. */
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
INJECT_TID_HOOK(inject_ready_stall, STALL_READY, thread_t)

/* timer_expiry, interrupts off, wheel unlocked, before delivering a fire to thp
 * bound to wait_seq (or NULL). The stall also ends once thp left that wait and
 * sleeps again: the fire then belongs to a finished sleep.
 */
void inject_timer_fire_stall(thread_t *thp, const uint32_t *wait_seq)
{
    uint64_t end;
    uint32_t seq;

    if (!inject_tid_is(STALL_TIMER_FIRE, thp) ||
        !inject_stall_claim(STALL_TIMER_FIRE, thp->process, &end))
        return;
    seq = wait_seq ? *wait_seq : thread_wake_seq(thp);
    atomic_fetch_or_explicit(&stall_harts, 1ULL << get_cpunum(),
                             memory_order_release);
    atomic_store_explicit(&timer_fire_hold_in, r_time(), memory_order_relaxed);
    atomic_store_explicit(&stall_site[STALL_TIMER_FIRE].taken, true,
                          memory_order_release);
    inject_spin_begin();
    while (!atomic_load_explicit(&stall_site[STALL_TIMER_FIRE].release,
                                 memory_order_acquire) &&
           r_time() < end &&
           (thread_wake_seq(thp) == seq ||
            __atomic_load_n(&thp->state, __ATOMIC_ACQUIRE) != STATE_NANOSLEEP))
        ;
    atomic_store_explicit(&timer_fire_hold_out, r_time(), memory_order_release);
    inject_spin_end();
    atomic_fetch_and_explicit(&stall_harts, ~(1ULL << get_cpunum()),
                              memory_order_release);
}

/* The wait a deferred fire names, and its thread. */
struct deferred_fire_wait {
    thread_t *thp;
    uint32_t seq;
};

/* DEFERRED_FIRE_RETURNED: the named receive returned since the arm. */
static atomic_bool deferred_returned;

/* Whether the thread left that wait and is in a receive again; only the
 * caller's word that the receive returned tells the two apart.
 */
static bool inject_deferred_fire_past(void *arg)
{
    const struct deferred_fire_wait *w = arg;

    return atomic_load_explicit(&deferred_returned, memory_order_acquire) &&
           thread_wake_seq(w->thp) != w->seq && inject_receive_parked(w->thp);
}

/* timeout_deferred_fire, between its last look at the timeout and delivery.
 * Returns whether it held.
 */
bool inject_deferred_fire_stall(thread_t *thp, uint32_t wait_seq)
{
    struct deferred_fire_wait w = {.thp = thp, .seq = wait_seq};

    return inject_stall_tid_pred(STALL_DEFERRED_FIRE, thp,
                                 inject_deferred_fire_past, &w);
}

/* Called once the held fire has been delivered. */
void inject_deferred_fire_done(void)
{
    atomic_store_explicit(&stall_site[STALL_DEFERRED_FIRE].finished, true,
                          memory_order_release);
}

/* DEBUG_PINS: FILL's process and pin count. pins_busy admits one FILL until
 * GIVE; pins_pid is published after the other two.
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

/* GIVE returns exactly what FILL took, to that process (the pins keep it even
 * if its pid is gone). A FILL that takes none fails.
 */
static int inject_debug_pins(uint64_t pid, uint64_t mode)
{
    process_t *prp;
    int ret = ESRCH;

    if (pid > INT32_MAX || mode > INJECT_PINS_GIVE)
        return EINVAL;
    if (mode == INJECT_PINS_GIVE) {
        unsigned filled = (unsigned) pid;

        /* Claimed before touching the process: the pins keep it. */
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

/* Per STALL_STOP_PARK(ED): the last armed thread (pid << 32 | tid) and how
 * often a wake readied it from STATE_STOPPED.
 */
static struct stop_park_probe {
    atomic_ullong target;
    atomic_uint readies;
} stop_park_probe[2];

/* The thread a continue last waited for while parked; noted every pass. */
static const thread_t *_Atomic stop_waited;

static bool inject_stop_park_continued(void *arg)
{
    return atomic_load_explicit(&stop_waited, memory_order_acquire) == arg;
}

/* Ready path, between its pending-stop look and storing STATE_STOPPED, and
 * after (parked). Ends once a continue of the thread waits for this hart.
 */
void inject_stop_park_stall(thread_t *thp, bool parked)
{
    (void) inject_stall_tid_pred(parked ? STALL_STOP_PARKED : STALL_STOP_PARK,
                                 thp, inject_stop_park_continued, thp);
}

/* Called on each pass of a continue waiting for a hart that parks thp. */
void inject_note_stop_waited(const thread_t *thp)
{
    atomic_store_explicit(&stop_waited, thp, memory_order_release);
}

/* A wake that leaves thp off a run queue: one count per stopped insertion. */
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

/* STALL_THREAD_CONT: the held process, and whether a stop request for any of
 * its threads arrived since the arm (a process stop waits at the first).
 */
static const process_t *_Atomic cont_held;
static atomic_bool cont_stop_seen;

/* The predicate of that hold: it only marks whose continue is held. */
static bool inject_cont_holding(void *arg)
{
    atomic_store_explicit(&cont_held, arg, memory_order_release);
    return false;
}

/* A continue holding thread_stop_slock found thp's process not stopped. */
void inject_thread_cont_stall(thread_t *thp)
{
    if (inject_stall_tid_pred(STALL_THREAD_CONT, thp, inject_cont_holding,
                              thp->process))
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

/* Local send, between queueing the sender and making it unready. */
void inject_imto_pending_stall(thread_t *sender)
{
    if (!inject_tid_is(STALL_IMTO_PENDING, sender) || !sender->process)
        return;
    atomic_store_explicit(&imto_pending_seen, NULL, memory_order_relaxed);
    (void) inject_stall_pred(STALL_IMTO_PENDING, sender->process->pid, NULL,
                             NULL, inject_imto_pending_waited, sender);
}

/* On thp's hart before switching away; may hold the dispatch lock; thp may be
 * NULL.
 */
void inject_switch_stall(thread_t *thp)
{
    if (thp)
        inject_stall_tid(STALL_SWITCH, thp);
}

/* SWITCH_UNBLOCK: the pid and tid armed, 0 when taken. */
static _Atomic uint64_t switch_unblock;

/* As inject_switch_stall, while stealing, dispatch lock dropped. */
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

/* object_alloc, before the free list. The reserved path must never fail. */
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

/* Pages done by the last failed MAP, as cpu_pte_manipulate reported. */
static atomic_uint manip_partial;

void inject_note_manip_failure(unsigned pages)
{
    atomic_store_explicit(&manip_partial, pages, memory_order_release);
}

/* pid's address space, or NULL; the caller closes the RCU section. */
static address_t *inject_pid_memory(uint64_t pid)
{
    process_t *prp = lookup_pid_rcu((pid_t) pid);

    return prp ? prp->memory : NULL;
}

/* FAIL_PTE_TABLE in one word: process << 1 | 1 for BAD; -1 disarmed. */
static atomic_llong armed_table = -1;

/* ksys_manipulate, unlocked, when an op needs a page table: take a matching arm
 * once and fail as if no table could be had.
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

/* cpu_pte_manipulate MAP of [start, *endp] (last byte): if armed for adp and
 * longer than the armed pages, cut *endp there, take the arm once; ENOMEM.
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

    /* The pid stays armed, not the AS: its generation makes a stale arm match
     * nothing. Read the process inside the RCU section.
     */
    prp = lookup_pid_rcu(armed);
    match = prp && prp->memory == adp;
    rcu_sched_read_unlock();
    if (!match)
        return false;
    pages = atomic_load_explicit(&armed_map_pages, memory_order_relaxed);
    va = atomic_load_explicit(&armed_map_va, memory_order_relaxed);

    /* Roottask maps 2 MiB per call, so the stop page falls in whichever call
     * covers it.
     */
    if (va) {
        uintptr_t stop = va + (uintptr_t) pages * __PAGESIZE;

        /* The MAP from va or a later call; *endp may be the last byte or one
         * past.
         */
        if (start < va || start > stop ||
            (start != va && (start & (sv39_leaf_size(1) - 1))) ||
            *endp < stop + __PAGESIZE - 1)
            return false;
        pages = (unsigned) ((stop - start) / __PAGESIZE);
    } else if (*endp < start || (*endp - start + 1) / __PAGESIZE <= pages) {
        return false;
    }

    /* Only the swapper takes the arm; a newer one stays. */
    if (!atomic_compare_exchange_strong_explicit(&armed_map_pid, &armed, -1,
                                                 memory_order_acq_rel,
                                                 memory_order_relaxed))
        return false;
    atomic_store_explicit(&consumed, 1, memory_order_release);
    *endp = start + pages * __PAGESIZE;
    return true;
}

/* PTE_SUPERPAGE, PTE_CLEAR_SUPERPAGE and PTE_PROBE on pid's table, under
 * as_slock.
 *
 * Returns an errno, PTE_PROBE's answer through *probedp.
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

/* The tid word of a tid-keyed arm, or NULL. */
static atomic_uint *inject_arm_tid(unsigned site)
{
    static const bool keyed[STALL_SITES] = {
        [STALL_READY] = true,           [STALL_SWITCH] = true,
        [STALL_TIMER_FIRE] = true,      [STALL_STEAL] = true,
        [STALL_REPRIO] = true,          [STALL_REPRIO_LOCK] = true,
        [STALL_READY_LINK] = true,      [STALL_SCHED_SET] = true,
        [STALL_PRIO_SETTLE] = true,     [STALL_BLOCK] = true,
        [STALL_CAP_PEEK] = true,        [STALL_CAP_SWEEP] = true,
        [STALL_SEND_PICK] = true,       [STALL_IMTO_BOUNCE] = true,
        [STALL_DEFERRED_FIRE] = true,   [STALL_IMTO_PENDING] = true,
        [STALL_STOP_PARK] = true,       [STALL_STOP_PARKED] = true,
        [STALL_THREAD_CONT] = true,     [STALL_BLOCK_RECHECK] = true,
        [STALL_INJECT_SNAPSHOT] = true, [STALL_TIMEOUT_START] = true,
        [STALL_BLOCK_RELEASE] = true,   [STALL_SCHED_SET_FREE] = true,
    };

    return site < STALL_SITES && keyed[site] ? &stall_site[site].tid : NULL;
}

/* Ops that only arm a site: the site plus one, ARM_OP_TID when arg1 carries the
 * tid in its high half and the ms in its low half.
 */
#define ARM_OP_TID 0x80
_Static_assert(STALL_SITES < ARM_OP_TID, "a site does not fit arm_op");
static const uint8_t arm_op[] = {
    [INJECT_OP_STALL_MUTEX_LOCK] = STALL_LOCK + 1,
    [INJECT_OP_STALL_MUTEX_EARLY] = STALL_LOCK_EARLY + 1,
    [INJECT_OP_STALL_MUTEX_PROPAGATED] = STALL_LOCK_PROPAGATED + 1,
    [INJECT_OP_STALL_FORCE_READY] = STALL_FORCE_READY + 1,
    [INJECT_OP_STALL_CANCEL] = STALL_CANCEL + 1,
    [INJECT_OP_STALL_SYNC_WAKER] = STALL_SYNC_WAKER + 1,
    [INJECT_OP_STALL_RUNMASK_MOVE] = STALL_RUNMASK_MOVE + 1,
    [INJECT_OP_STALL_REMOTE_END] = STALL_REMOTE_END + 1,
    [INJECT_OP_STALL_NETCON_READY] = STALL_NETCON_READY + 1,
    [INJECT_OP_STALL_TIMER_SETTIME] = STALL_TIMER_SETTIME + 1,
    [INJECT_OP_STALL_NOTIFICATION_LEND] = STALL_NOTIFICATION_LEND + 1,
    [INJECT_OP_STALL_STOP] = STALL_STOP + 1,
    [INJECT_OP_STALL_SEND_HANDOFF] = STALL_SEND_HANDOFF + 1,
    [INJECT_OP_STALL_CHAN_DESTROY] = STALL_CHAN_DESTROY + 1,
    [INJECT_OP_STALL_FORCE_JOIN] = STALL_FORCE_JOIN + 1,
    [INJECT_OP_STALL_SEND_LEND] = STALL_SEND_LEND + 1,
    [INJECT_OP_STALL_IRQ_TARGET] = STALL_IRQ_TARGET + 1,
    [INJECT_OP_STALL_IRQ_MARK] = STALL_IRQ_MARK + 1,
    [INJECT_OP_STALL_STEAL] = STALL_STEAL + 1 + ARM_OP_TID,
    [INJECT_OP_STALL_REPRIO] = STALL_REPRIO + 1 + ARM_OP_TID,
    [INJECT_OP_STALL_SCHED_SET_FREE] = STALL_SCHED_SET_FREE + 1 + ARM_OP_TID,
    [INJECT_OP_STALL_REPRIO_LOCK] = STALL_REPRIO_LOCK + 1 + ARM_OP_TID,
    [INJECT_OP_STALL_READY_LINK] = STALL_READY_LINK + 1 + ARM_OP_TID,
    [INJECT_OP_STALL_SCHED_SET] = STALL_SCHED_SET + 1 + ARM_OP_TID,
    [INJECT_OP_STALL_CAP_SWEEP] = STALL_CAP_SWEEP + 1 + ARM_OP_TID,
    [INJECT_OP_STALL_BLOCK] = STALL_BLOCK + 1 + ARM_OP_TID,
    [INJECT_OP_STALL_READY] = STALL_READY + 1 + ARM_OP_TID,
    [INJECT_OP_STALL_SWITCH] = STALL_SWITCH + 1 + ARM_OP_TID,
    [INJECT_OP_STALL_TIMER_FIRE] = STALL_TIMER_FIRE + 1 + ARM_OP_TID,
    [INJECT_OP_STALL_IMTO_PENDING] = STALL_IMTO_PENDING + 1 + ARM_OP_TID,
    [INJECT_OP_STALL_CAP_PEEK] = STALL_CAP_PEEK + 1 + ARM_OP_TID,
    [INJECT_OP_STALL_SEND_PICK] = STALL_SEND_PICK + 1 + ARM_OP_TID,
    [INJECT_OP_STALL_NOTIFY_CLAIM] = STALL_NOTIFY_CLAIM + 1,
    [INJECT_OP_STALL_NOTIFY_STATUS] = STALL_NOTIFY_STATUS + 1,
    [INJECT_OP_STALL_SS_DROP] = STALL_SS_DROP + 1,
    [INJECT_OP_STALL_SS_RESTORE] = STALL_SS_RESTORE + 1,
    [INJECT_OP_STALL_CLAIM_HELD] = STALL_CLAIM_HELD + 1,
    [INJECT_OP_STALL_FORCE_CLAIMED] = STALL_FORCE_CLAIMED + 1,
    [INJECT_OP_STALL_ATTACH_PUBLISH] = STALL_ATTACH_PUBLISH + 1,
    [INJECT_OP_STALL_EVENT_COPIED] = STALL_EVENT_COPIED + 1,
    [INJECT_OP_STALL_DETACH] = STALL_DETACH + 1,
    [INJECT_OP_STALL_DETACH_PREEMPT] = STALL_DETACH_PREEMPT + 1,
    [INJECT_OP_STALL_DETACH_WOKE] = STALL_DETACH_WOKE + 1,
    [INJECT_OP_STALL_REMOTE_FORWARD] = STALL_REMOTE_FORWARD + 1,
    [INJECT_OP_STALL_PAGE_REFRESH] = STALL_PAGE_REFRESH + 1,
    [INJECT_OP_STALL_XFER_STORE] = STALL_XFER_STORE + 1,
    [INJECT_OP_STALL_PI_WALK_OWNER] = STALL_PI_WALK_OWNER + 1,
    [INJECT_OP_STALL_PI_CYCLE_CONFIRM] = STALL_PI_CYCLE_CONFIRM + 1,
    [INJECT_OP_STALL_SYNC_KEYED] = STALL_SYNC_KEYED + 1,
    [INJECT_OP_STALL_SYNC_PROBED] = STALL_SYNC_PROBED + 1,
    [INJECT_OP_STALL_JOIN_KILL] = STALL_JOIN_KILL + 1,
    [INJECT_OP_STALL_KEXIT_KILL] = STALL_KEXIT_KILL + 1,
    [INJECT_OP_STALL_FAULT_KILL] = STALL_FAULT_KILL + 1,
    [INJECT_OP_STALL_KEYDATA] = STALL_KEYDATA + 1,
    [INJECT_OP_STALL_IMTO_BOUNCE] = STALL_IMTO_BOUNCE + 1 + ARM_OP_TID,
    [INJECT_OP_STALL_BLOCK_RECHECK] = STALL_BLOCK_RECHECK + 1 + ARM_OP_TID,
    [INJECT_OP_STALL_TIMEOUT_START] = STALL_TIMEOUT_START + 1 + ARM_OP_TID,
    [INJECT_OP_STALL_BLOCK_RELEASE] = STALL_BLOCK_RELEASE + 1 + ARM_OP_TID,
};

/* Hold a named caller after the input loads; released by another tid. */
static void inject_snapshot_window(const thread_t *act, unsigned op)
{
    if (op == INJECT_OP_STALL_SNAPSHOT || op == INJECT_OP_SITE_STATUS ||
        op == INJECT_OP_SITE_RELEASE)
        return;
    if (act)
        inject_stall_tid(STALL_INJECT_SNAPSHOT, act);
}

extern unsigned cpu_tlb_flush_complete_probe(unsigned hart,
                                             unsigned *ticket,
                                             uint64_t *posted_at);

/* INJECT_OP_TLB_FLUSH_HELD: hold hart with interrupts off for ms and, once it
 * is inside the hold, shoot down every hart's TLB, so that a hold past the
 * report limit is reported.
 */
static int inject_tlb_flush_held(uint64_t arg0, uint64_t arg1, unsigned self)
{
    uint64_t online = cpu_online_snapshot();
    uint64_t cps = qtimeptr->cycles_per_sec;
    uint64_t began, give_up, sent_at, waited, posted_at, ended, done_at;
    unsigned ticket, hart, live = 0;

    if (arg0 >= CONFIG_PROCESSORS_MAX || arg1 == 0 ||
        arg1 > INJECT_SPIN_MAX_MS || !cps)
        return -EINVAL;
    hart = (unsigned) arg0;
    for (unsigned c = 0; c < num_processors; c++)
        live += cpu_in_mask(online, c) ? 1u : 0u;
    if (hart == self || !cpu_in_mask(online, hart) || live < 2)
        return -EINVAL;

    began =
        atomic_load_explicit(&inject_spin_began[hart], memory_order_acquire);
    pcpu_array[hart].pc_inject_spin_ms = (unsigned) arg1;
    pcpu_array[hart].pc_inject_hold_console = 0;
    SENDIPI(hart, IPI_DEBUG_SPIN);

    /* Interrupts on while waiting, so this hart answers others meanwhile. */
    give_up = r_time() + cps; /* one second */
    while (atomic_load_explicit(&inject_spin_began[hart],
                                memory_order_acquire) == began) {
        interrupt_enable();
        interrupt_disable();
        if ((int64_t) (r_time() - give_up) >= 0)
            return -ETIMEDOUT;
    }

    sent_at = r_time();
    (void) cpu_tlb_flush_complete_probe(hart, &ticket, &posted_at);
    done_at = r_time();
    waited = done_at - sent_at;

    /* The ticket this call posted hart was posted inside the hold, answered,
     * and the call returned after the hold ended: the hold ends before its hart
     * takes the IPI, so its end is stored by now.
     */
    ended =
        atomic_load_explicit(&inject_spin_ended[hart], memory_order_acquire);
    if (!posted_at || (int64_t) (posted_at - sent_at) < 0 ||
        (int64_t) (ended - posted_at) <= 0 || (int64_t) (done_at - ended) < 0 ||
        (int) (atomic_load_explicit(&pcpu_array[hart].pc_tlb_flush_done,
                                    memory_order_acquire) -
               ticket) < 0)
        return -EAGAIN;
    waited = cycles_to_ns(waited, cps) / 1000U;
    return waited > INT32_MAX ? INT32_MAX : (int) waited;
}

/* kext_debug_inject — the DEBUG_INJECT private call. */
void kext_debug_inject(void *data)
{
    struct kcall_args_debug_inject *kap = data;

    /* Use one read of each field: the caller may reuse its buffer. */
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

        /* Refuse the caller's hart, a dead hart and the last live hart: each
         * would be an unrecoverable stop.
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
    case INJECT_OP_TLB_FLUSH_HELD:
        ret = inject_tlb_flush_held(arg0, arg1, self);
        break;
    case INJECT_OP_DBGPRINT_POLLS:
        ret = arg0 < CONFIG_PROCESSORS_MAX
                  ? (int) (atomic_load_explicit(&dbgprint_polls[arg0],
                                                memory_order_relaxed) &
                           INT32_MAX)
                  : -EINVAL;
        break;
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
        /* As a stall arm; INT32_MAX stays valid to disarm. */
        if (arg0 > INT32_MAX) {
            ret = EINVAL;
            break;
        }
        atomic_store_explicit(&ts_consumed, false, memory_order_relaxed);
        atomic_store_explicit(&armed_ts_pid, (int) arg0, memory_order_release);
        break;
    case INJECT_OP_FAIL_NEXT_UNBLOCK:
        if (arg0 > INT32_MAX) {
            ret = EINVAL;
            break;
        }
        atomic_store_explicit(&unblock_consumed, false, memory_order_relaxed);
        atomic_store_explicit(&armed_unblock_any, arg1 != 0,
                              memory_order_relaxed);
        atomic_store_explicit(&armed_unblock_pid, (int) arg0,
                              memory_order_release);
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
    case INJECT_OP_CRASH:
        if (arg0 == INJECT_CRASH_SHUTDOWN) {
            /* The roottask crash power-off: report, then abnormal reboot. */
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
    case INJECT_OP_STALL_THREAD_CREATE:
        ret = inject_arm_prepare(STALL_THREAD_CREATE, arg0, arg1);
        if (ret != EOK)
            break;
        atomic_store_explicit(&exit_overlaps, 0, memory_order_relaxed);
        atomic_store_explicit(&create_held_valid_thp, -1, memory_order_relaxed);
        inject_arm_commit(STALL_THREAD_CREATE, arg0, arg1, 0);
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
            /* Under the counting pick's lock: an older arm cannot count here.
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

        /* The soul outlives this RCU-sched section. */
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
    case INJECT_OP_STALL_COPIER:
        ret = inject_copier_arm(arg0, arg1);
        break;
    case INJECT_OP_COPIER_HOLD_INFO:
        ret = inject_copier_hold_info();
        break;
    case INJECT_OP_TIMER_FIRE_HOLD: {
        uint64_t out =
            atomic_load_explicit(&timer_fire_hold_out, memory_order_acquire);
        uint64_t in =
            atomic_load_explicit(&timer_fire_hold_in, memory_order_relaxed);

        ret = !in || !out ? -EAGAIN
                          : (int) (in <= arg0) | (int) (out > arg1) << 1;
        break;
    }
    case INJECT_OP_BLOCK_RELEASE_SENDER:
        ret = inject_block_release_sender(arg0, arg1);
        break;
    case INJECT_OP_STALL_IRQ_DISPATCH:
        /* Release target first, so a hold the arm lets already has it. */
        ret = inject_arm_prepare(STALL_IRQ_DISPATCH, arg0, arg1);
        if (ret != EOK)
            break;
        atomic_store_explicit(&irq_dispatch_pid, (int) arg0,
                              memory_order_release);
        inject_arm_commit(STALL_IRQ_DISPATCH, arg0, arg1, 0);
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
        } else if (arg0 == INJECT_SCHED_SET_WAITS)
            ret = (int) (atomic_load_explicit(&inject_sched_set_waits,
                                              memory_order_acquire) &
                         INT32_MAX);
        else if (arg0 == INJECT_SCHED_SET_WAITED)
            ret = atomic_load_explicit(&inject_sched_set_waited,
                                       memory_order_relaxed) == arg1;
        else if (arg0 == INJECT_SCHED_SPENT_WAKES)
            ret = sched_stat_take(&spent_wakes, arg1 == 1);
        else if (arg0 == INJECT_SCHED_HANDED_PIN_WAITS)
            ret = sched_stat_take(&handed_pin_waits, arg1 == 1);
        else
            ret = -EINVAL;
        break;
    case INJECT_OP_STALL_PRIO_SETTLE:
        ret = prio_settle_arm(arg0, (uint32_t) arg1, (unsigned) (arg1 >> 32));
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
    case INJECT_OP_DROP_DEATH_NOTICE:
        if (arg0 > INT32_MAX) {
            ret = EINVAL;
            break;
        }
        ret = EOK;
        if (arg0)
            atomic_store(&drop_death_notice, (int) arg0);
        else if (atomic_load(&drop_death_notice))
            ret = EAGAIN;
        break;
    case INJECT_OP_HOLD_REAP:
        if (!inject_stall_args_valid(arg0, arg1) || arg0 == 0) {
            ret = EINVAL;
            break;
        }
        atomic_store_explicit(&reap_hold_pid, 0, memory_order_relaxed);
        atomic_store_explicit(
            &reap_hold_end, r_time() + arg1 * (qtimeptr->cycles_per_sec / 1000),
            memory_order_relaxed);
        atomic_store_explicit(&reap_hold_pid, (int) arg0, memory_order_release);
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
        if (arg1 == INJECT_STATUS_RELEASE_ENDED)
            ret = arg0 < STALL_SITES
                      ? atomic_load_explicit(&stall_site[arg0].release_ended,
                                             memory_order_acquire)
                      : -EINVAL;
        else if (arg0 == INJECT_SITE_NOTIFY_CLAIM_WOKEN)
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
        else if (arg0 == INJECT_SITE_SCHED_SET_FREE_YIELD)
            ret = (int) atomic_load_explicit(&sched_set_free_yield,
                                             memory_order_acquire);
        else if (arg0 == INJECT_SITE_UNBLOCK_FAILED)
            ret = atomic_load_explicit(&unblock_consumed, memory_order_acquire);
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
        else if (arg0 == INJECT_SITE_KILL_ESCAPED)
            ret = atomic_load_explicit(&kill_escaped, memory_order_acquire);
        else if (arg0 == INJECT_SITE_KEXIT_KILL_TAKEN)
            ret = atomic_load_explicit(&stall_site[STALL_KEXIT_KILL].done_seen,
                                       memory_order_acquire) &&
                  !atomic_load_explicit(&kexit_kill_late, memory_order_relaxed);
        else if (arg0 == INJECT_SITE_JOIN_KILL_TAKEN)
            ret = atomic_load_explicit(&stall_site[STALL_JOIN_KILL].done_seen,
                                       memory_order_acquire);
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
        else {
            /* Its order against the hold's entry first (hold_order), then the
             * flag a hold polls: a hold that sees the flag finds the bit too.
             */
            atomic_fetch_or_explicit(&stall_site[arg0].hold_order,
                                     HOLD_RELEASED, memory_order_acq_rel);
            atomic_store_explicit(&stall_site[arg0].release, true,
                                  memory_order_release);
            /* The watch ends with the hold; what it saw stays readable. */
            if (arg0 == STALL_JOIN_KILL || arg0 == STALL_KEXIT_KILL)
                atomic_store_explicit(&kill_watch_pid, KILL_WATCH_CLOSED,
                                      memory_order_release);
        }
        break;
    case INJECT_OP_DISARM_IMTO:
        if (arg0 != 0 || arg1 != 0) {
            ret = EINVAL;
            break;
        }

        /* No concurrent armer: a claimant loses its CAS or sees the release. */
        atomic_store_explicit(&stall_site[STALL_IMTO_BOUNCE].release, true,
                              memory_order_release);
        (void) atomic_exchange_explicit(&stall_site[STALL_IMTO_BOUNCE].pid, -1,
                                        memory_order_acq_rel);
        break;
    case INJECT_OP_DEFER_EXIT: {
#if CONFIG_PROCESSORS_MAX > 1 && defined(CONFIG_SMP_MSGOPT)
        bool creating = false;

        if (atomic_load(&exit_pid) != 0) {
            ret = -EBUSY;
            break;
        }

        /* Retire libc's system thread so the exit request is the last thread.
         * Use the normal self-reap path; its entry point must not return.
         */
        for (unsigned tid = 0; tid < act->process->threads.nentries; tid++) {
            thread_t *thp;

            kspinlock_lock(&act->process->vec_slock);
            thp = vector_lookup2(&act->process->threads, tid);
            if (thp && (thp->internal_flags & RTMUX_ITF_CREATING)) {
                creating = true;
                thp = NULL;
            }
            kspinlock_unlock(&act->process->vec_slock);

            if (thp && thp != act)
                thread_destroy(thp);
        }
        /* A creating thread may not count as active yet. */
        if (creating)
            break;
        ret = (int) __atomic_load_n(&act->process->num_active_threads,
                                    __ATOMIC_ACQUIRE);
        if (ret == 1) {
            int idle = 0;

            if (!atomic_compare_exchange_strong(&exit_pid, &idle,
                                                act->process->pid)) {
                ret = -EBUSY;
                break;
            }
            atomic_store(&exit_deferred_pid, 0);
        }
#else
        ret = -ENOTSUP;
#endif
        break;
    }
    case INJECT_OP_EXIT_STATUS: {
        int pid = atomic_load(&exit_deferred_pid);

        if (arg0 && arg0 <= INT32_MAX) {
            if (pid == (int) arg0)
                ret = 1;
            else if (pid == -(int) arg0)
                ret = 2;
        }
        break;
    }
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

        /* New generation once the arm replaced the last: an old hold cannot
         * publish, and a racing one reads as not seen, never wrong. Arms come
         * from one thread.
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
        if (op >= NUM_ELTS(arm_op) || !arm_op[op])
            ret = EINVAL;
        else if (arm_op[op] & ARM_OP_TID)
            ret = inject_stall_arm_tid(
                (enum inject_site)((arm_op[op] & ~ARM_OP_TID) - 1), arg0,
                (uint32_t) arg1, (unsigned) (arg1 >> 32));
        else
            ret = inject_stall_arm((enum inject_site)(arm_op[op] - 1), arg0,
                                   arg1);
        break;
    }
    kap->ret = ret;

    /* *_STATUS and *_DISPLACED answer through kap->ret; nonzero status would
     * read as a refused call.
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

/* Tripwire: a receive claimed a sender with a NULL blocked_on. Name the newest
 * IPC_BLK() write for it (a lead, not a proof: the ring is lossy) for the first
 * few; count them all.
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

/* Last arms and clears of the per-hart xfer fault handler: one left armed past
 * kernel exit makes the next fault longjmp into a dead frame.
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

/* Lossy, lock-free lifecycle trace of thread_t (ready, dequeue, run, destroy,
 * free) with call sites, to tell freed-while-queued from readied-after-death.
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
