/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <core/globals.h>

/* thp->runmask is an excluded-CPU mask: set_runmask() stores ~mask, so a set
 * bit means "do not run on this CPU". runcpu is the last CPU placement.
 */

#ifndef NDEBUG

static void rdecl ready_default(thread_t *thp);

static void check_dispatch(int chkstate, const char *caller, unsigned line)
{
    thread_t *act;

    if (kopt.loglevel < 3)
        return;
    if (ready_default != ready)
        return;

    act = get_active_thread(get_cpunum());
    if (!act)
        return; /* idle CPU — no active thread to validate */
    if (!act->process)
        crash();
    if (!act->dpp)
        crash();
    if (chkstate) {
        unsigned state = act->state;

        if (state != STATE_RUNNING)
            crash("%s:%u: active pid=%d tid=%d state=%u", caller, line,
                  act->process->pid, act->tid, state);
    }

    /* No queue walk: most callers run before taking the local lock, a held lock
     * may belong to another CPU doing a cross-CPU enqueue/steal, and a walk
     * would see the transient (bit-set, head-NULL) window between LINK3_REM and
     * DISPATCH_CLR. A walk needs a per-CPU held-by-me flag.
     */
}

#define chk_dispatch(chkstate) check_dispatch(chkstate, __func__, __LINE__)

#else

#define chk_dispatch(chkstate)

#endif

#define chk_thread(thp) CRASHCHECK(TYPE_MASK((thp)->type) != TYPE_THREAD)

static void rdecl mark_running_default(thread_t *new);

/* Bill the active thread before it is queued READY and the dispatch lock
 * dropped: another hart may then steal and run it, and this hart must no longer
 * write its running_time. The next mark_running() bills nobody.
 */
static inline void sched_account_expose(void)
{
    sched_account_switch(NULL);
}

#if CONFIG_PROCESSORS_MAX > 1 /* PDB condition is true */

#define VALIDATE_NEEDTORUN(thp)                                    \
    if (need_to_run &&                                             \
        (need_to_run_cpu == get_cpunum() || need_to_run == thp)) { \
        need_to_run = NULL;                                        \
    }

static int dispatch_unlink_ready(kdispatch_t *dpp, thread_t *thp)
{
    LINK3_HDR *queue = &DISPATCH_LST(dpp, thp->qprio);

    /* Every picker unlinks here: leave a thread still current elsewhere. */
    if (thread_current_elsewhere(thp, get_cpunum()))
        return 0;
    dispatch_owner_pick(thp, __builtin_return_address(0));

    if (!thp->link3_link.prev) {
        if (queue->head != &thp->link3_link)
            return 0;
        thp->link3_link.prev = &queue->head;
    }

    DISPATCH_UNLINK(dpp, thp);
    THR_EV(thp);
    return 1;
}

/* Wake one idle hart that thp may run on, so its idle_pick_thread steals thp
 * from the busy hart it was queued on. No-op when every legal hart is busy. A
 * sleeping hart's active slot names its idle thread, not NULL (NULL is a hart
 * not yet started), so test for the idle thread.
 */
static void kick_idle_hart(thread_t *thp)
{
    unsigned mycpu = get_cpunum();
    uint64_t legal = __atomic_load_n(&LEGAL_CPU_BITMASK, __ATOMIC_RELAXED);
    uint64_t live = legal & cpu_online_snapshot();

    for (unsigned h = 0; h < num_processors; h++) {
        thread_t *act;

        /* Skip dropped CPUs (they keep their idle thread and would absorb the
         * kick) and CPUs not yet joined.
         */
        if (!cpu_in_mask(live, h) || h == mycpu ||
            (thp->runmask & (1u << h)) != 0)
            continue;
        act = get_active_thread(h);
        if (act && act == pcpu_array[h].pc_idle_thp) {
            SENDIPI(h, IPI_RESCHED);
            return;
        }
    }
}

/* The hart whose run queue dpp is, or -1. */
static int dpp_owner_cpu(const kdispatch_t *dpp)
{
    for (unsigned h = 0; h < num_processors; h++)
        if (pcpu_array[h].pc_dispatch == dpp)
            return (int) h;
    return -1;
}

static int rdecl select_cpu(thread_t *thp);

/* This hart has just switched away from old. A waker that could not wait for
 * the switch (ready_wait_switch_out) may have queued old already, and the
 * pickers passed it over while it was current here: re-kick its queue's hart
 * and an idle hart. Old on this hart's own queue goes to the hart running the
 * lowest priority below it.
 */
static inline void switched_away(thread_t *old)
{
    if (!old || old->state != STATE_READY)
        return;
    if (old->dpp == LOCAL_DPP) {
        /* Racy peek, as the boost path's; may name no hart. */
        int best = select_cpu(old);

        if (best >= 0 && (unsigned) best != get_cpunum() &&
            cpu_online((unsigned) best))
            SENDIPI((unsigned) best, IPI_RESCHED);
        return;
    }
    int owner = dpp_owner_cpu(old->dpp);

    if (owner >= 0 && (unsigned) owner != get_cpunum())
        SENDIPI((unsigned) owner, IPI_RESCHED);
    kick_idle_hart(old);
}

static int rdecl select_cpu(thread_t *thp)
{
    thread_t *act;
    unsigned i, j = 0;
    int cpu = -1;
    unsigned minprio;
    unsigned alternates[PROCESSORS_MAX];
    uint64_t legal = __atomic_load_n(&LEGAL_CPU_BITMASK, __ATOMIC_RELAXED);

    {
        for (int _hi = (int) num_processors - 1, _init = 1; _hi >= 0; --_hi) {
            i = (unsigned) _hi;
            if (_init) {
                j = 0;
                cpu = -1;
                minprio = thp->priority;
                _init = 0;
            }
            if (!smp_dispatch_enabled && i != get_cpunum())
                continue;
            if (!cpu_in_mask(legal, i))
                continue; /* offline: its hart never started */
            if ((thp->runmask & (1u << i)) == 0) {
                act = get_active_thread(i);
                if (!act)
                    continue; /* CPU not yet running a thread */
                if (act->priority < minprio) {
                    j = 0;
                    cpu = (int) i;
                    minprio = act->priority;
                } else if (act->priority == minprio) {
                    alternates[j++] = i;
                }
            }
        }
    }

    /* Among equal choices, prefer the thread's last CPU. */
    if (cpu != -1 && thp->runcpu != (unsigned) cpu && j) {
        while (j) {
            unsigned new_cpu;

            new_cpu = alternates[--j];
            if (new_cpu == thp->runcpu) {
                cpu = (int) new_cpu;
            }
        }
    }

    return cpu;
}

/* Whether a steal scan by cpu for prio or above should lock odpp, the queue of
 * hart other: not when it is empty (DISPATCH_ANY), nor when its hints say it
 * holds nothing for cpu. A racy peek; the scan rechecks under the lock.
 */
static inline bool steal_worth_lock(kdispatch_t *odpp,
                                    unsigned other,
                                    unsigned cpu,
                                    int prio)
{
    return odpp && DISPATCH_ANY(odpp) &&
           DISPATCH_HINT_MAY_STEAL(odpp, other, cpu, prio);
}

/* Whether any other hart's queue passes steal_worth_lock(). */
static bool steal_may_find(unsigned cpu, int prio)
{
    for (unsigned other = 0; other < num_processors; other++) {
        if (other != cpu &&
            steal_worth_lock(pcpu_array[other].pc_dispatch, other, cpu, prio))
            return true;
    }
    return false;
}

/* SMP: return a runnable thread at prio or better, local queue first, then a
 * steal scan of the other harts' queues. Caller holds the local dispatch lock.
 */
static thread_t *rdecl select_thread_default(int cpu, int prio)
{
    thread_t *thp;
    uint32_t runmask;
    int hipri;
    kdispatch_t *dpp;

    runmask = 1u << cpu;

    dpp = pcpu_array[cpu].pc_dispatch;
    hipri = DISPATCH_HIGHEST_PRI(dpp);
    for (; hipri >= prio && hipri > -1; hipri--) {
        for (thp = DISPATCH_THP(dpp, hipri); thp;
             thp = link3_to_thread(thp->link3_link.next)) {
            if ((thp->runmask & runmask) == 0) {
                /* Chosen by qprio; a returned thread must be unlinked. */
                if (!dispatch_unlink_ready(dpp, thp))
                    continue;
                return thp;
            }
        }
    }

    /* Steal phase: drop LOCAL_DPP so remote locks are never nested (no ABBA
     * with a symmetric scan), lock each remote on its own, and re-take
     * LOCAL_DPP before returning. A local enqueue in the window is benign.
     */
    {
        SCHED_UNLOCK(pcpu_array[cpu].pc_dispatch);

        inject_switch_stall(get_active_thread((unsigned) cpu));
        inject_switch_unblock((unsigned) cpu);

        for (int idx = 0; idx < (int) num_processors; idx++) {
            unsigned other = (unsigned) idx;

            /* Not cpu_online(): a thread queued on an AP before it joined or
             * was dropped is only ever taken from its queue here.
             */
            if (other == (unsigned) cpu)
                continue;
            kdispatch_t *odpp = pcpu_array[other].pc_dispatch;
            if (!steal_worth_lock(odpp, other, (unsigned) cpu, prio))
                continue;
            SCHED_LOCK(odpp);
            inject_note_empty_steal_lock(odpp);

            /* Recheck the hints under the lock, highest first. A walk that
             * takes nothing records that (and the exact harts hint), so this
             * queue is not locked again until its next enqueue.
             */
            uint32_t harts = 0;
            bool settled = true;
            int lowest = prio > 0 ? prio : 0;
            for (int pri = DISPATCH_HIGHEST_PRI(odpp); pri >= lowest; pri--) {
                if (!DISPATCH_ISSET(odpp, pri))
                    continue;
                for (thp = DISPATCH_THP(odpp, pri); thp;
                     thp = link3_to_thread(thp->link3_link.next)) {
                    harts |= ~thp->runmask;
                    if ((thp->runmask & runmask) != 0)
                        continue;
                    if ((int) (unsigned) thp->priority < prio ||
                        !dispatch_unlink_ready(odpp, thp)) {
                        settled = false;
                        continue;
                    }

                    /* Not READY before odpp drops, or an unready() before the
                     * local lock is taken would unlink thp a second time.
                     */
                    thp->runcpu = (unsigned) cpu;
                    thread_publish_stolen(thp, pcpu_array[cpu].pc_dispatch);
                    SCHED_UNLOCK(odpp);
                    inject_steal_stall(thp);
                    SCHED_LOCK(pcpu_array[cpu].pc_dispatch);

                    /* An unready() between the two locks gave thp a new state:
                     * not ours to run; its next wakeup queues it again.
                     */
                    if (thp->state == STATE_RUNNING)
                        return thp;
                    SCHED_UNLOCK(pcpu_array[cpu].pc_dispatch);
                    goto next_hart;
                }
            }
            DISPATCH_HINT_FUTILE(odpp, other, cpu, prio, lowest == 0, harts,
                                 settled);
            SCHED_UNLOCK(odpp);
            inject_note_futile_steal_lock(INJECT_STEAL_DISPATCH, other);
        next_hart:;
        }

        SCHED_LOCK(pcpu_array[cpu].pc_dispatch);
    }

    return NULL;
}

#define FIND_HIGHEST(act)                          \
    (act) = select_thread((int) get_cpunum(), -1); \
    if (act)                                       \
    (act)->runcpu = get_cpunum()

/* Wait for the preemptible lockless ss_info readers to finish with thp.
 *
 * Dekker handshake with resched_default() and ksys_sched_get(), which read
 * ss_info with interrupts on and so may pass a quiescent state mid-access
 * (non-preemptible readers are covered by sched_ss_cleanup()'s grace period).
 * The caller has stored a non-SPORADIC policy; the fence orders it before the
 * ticker_using load, and each reader bumps ticker_using behind a fence before
 * reading the policy. Either we see the count and spin, or the reader sees the
 * new policy and skips ss_info. ticker_using is a count (a tick can nest).
 */
#define WAIT_FOR_CLOCK_DONE(thp)                                        \
    do {                                                                \
        __cpu_membarrier();                                             \
        while (__atomic_load_n(&(thp)->ticker_using, __ATOMIC_RELAXED)) \
            __cpu_membarrier();                                         \
    } while (0)

#else /* uniprocessor */
#define VALIDATE_NEEDTORUN(thp)

#define FIND_HIGHEST(act) ((act) = select_thread(0, -1))

/* UP: return a runnable thread at prio or better; cpu is ignored. */
static thread_t *rdecl select_thread_default(int cpu, int prio)
{
    thread_t *thp;
    kdispatch_t *dpp;
    int hipri;
    (void) cpu;

    dpp = pcpu_array[get_cpunum()].pc_dispatch;

    hipri = DISPATCH_HIGHEST_PRI(dpp);
    if (hipri < prio)
        return NULL;

    thp = DISPATCH_THP(dpp, hipri);
    if (!thp)
        return NULL;

    DISPATCH_UNLINK(dpp, thp);
    THR_EV(thp);

    return thp;
}

#define WAIT_FOR_CLOCK_DONE(thp)

#endif

static void rdecl mark_running_default(thread_t *new)
{
    thread_t *old;
    int was_intr;

    old = get_active_thread(get_cpunum());
    was_intr = new->state == STATE_INTR;
    THR_EV(new);
    if (!new->process) {
        thr_trace_dump(new);
        kprintf(
            "FATAL: mark_running cpu=%u new=%p tid=%d process=NULL type=%u "
            "state=%u\n",
            get_cpunum(), (void *) new, new->tid, new->type, new->state);
        crash();
    }

    /* Bill old and start new's stretch before the quiescent state (the ss_info
     * deref in sched_account_switch is protected only until then) and before
     * set_active_thread() (a remote seqcount reader that sees new must find the
     * stamp already new's).
     */
    sched_account_switch(new);
    if (old != new)
        rcu_sched_quiescent();

    /* runcpu before the store: thread_current_elsewhere reads it to find the
     * one hart new can be current on.
     */
    new->runcpu = get_cpunum();
    dispatch_owner_run_site(__builtin_return_address(0));
    set_active_thread(get_cpunum(), new);
#if CONFIG_PROCESSORS_MAX > 1
    if (old != new)
        switched_away(old);
#endif

    new->state = STATE_RUNNING;

    /* While RUNNING, thp->dpp must be this CPU's dispatch. */
    new->dpp = pcpu_array[get_cpunum()].pc_dispatch;

    _TRACE_TH_EMIT_STATE(new, RUNNING);
    if (was_intr) {
        _TRACE_IST_DISPATCH(NULL, new);
    }

    VALIDATE_NEEDTORUN(new)

    /* No WAIT_FOR_CLOCK_DONE(old) here: old may be the thread whose
     * resched_default() bracket holds ticker_using, so waiting self-deadlocks.
     * sched_ss_cleanup() does the wait itself.
     */
}

/* CPU-time billing.
 *
 * SMP invariant: a thread's running_time (and the sporadic consumed/
 * curr_budget it drives) is written only by the hart whose pc_curthread it is,
 * from sched_account_switch(). The process running_time is shared across harts
 * and updated with atomic_fetch_add. pc_account_stamp and pc_account_thp are
 * owner-hart written under the pc_account_seq seqcount (odd while in flight),
 * so sched_account_read() can add a live stretch locklessly. Idle time is
 * billed to nobody.
 *
 * pc_account_thp names the thread whose stretch began at pc_account_stamp. A
 * switch bills the outgoing thread and names the incoming one in the same
 * seqcount update, before set_active_thread(): a reader still seeing the
 * outgoing thread finds its stretch closed and returns the banked value.
 * Matching pc_curthread alone would add the next thread's stretch to it.
 *
 * Every change of this hart's active thread calls sched_account_switch() or
 * sched_account_restart() (from idle) BEFORE set_active_thread(). The tick
 * bills too (sched_account_current) so RLIMIT_CPU and sporadic budgets see live
 * use. A dead pc_curthread abandoned in kernel_exit is not billed (its process
 * may be gone): pc_account_thp no longer matches it.
 *
 * Callers have interrupts off, so the tick never nests in a bill. The clock is
 * read inside the seqcount update: a reader takes its time first and then finds
 * the stretch open, so the closing bill must not end earlier than that time. A
 * switch away from a thread leaving in a wait state stamps its
 * timestamp_last_block with the same read; a yield or preemption keeps the old
 * one.
 *
 * snap_time() is ns-resolution because RISC-V sets timer_scale = -9; another
 * timer_scale degrades billing to tick resolution (still exact in total).
 */
void rdecl sched_account_switch(thread_t *next)
{
    struct pcpu *pc = get_pcpu();
    thread_t *act = pc->pc_account_thp;
    uint64_t stamp = __atomic_load_n(&pc->pc_account_stamp, __ATOMIC_RELAXED);
    uint64_t now, end, delta;
    unsigned seq =
        atomic_load_explicit(&pc->pc_account_seq, memory_order_relaxed);

    atomic_store_explicit(&pc->pc_account_seq, seq + 1, memory_order_relaxed);
    atomic_thread_fence(memory_order_release);
    snap_time(&now, 0);
    end = now > stamp ? now : stamp;
    delta = end - stamp;

    /* Only the current thread is ours to bill; an abandoned act may be freed,
     * so compare the pointer, never dereference it.
     */
    if (act != pc->pc_curthread || act == pc->pc_idle_thp)
        act = NULL;

    if (delta && act && act->process) {
        __atomic_store_n(
            &act->running_time,
            __atomic_load_n(&act->running_time, __ATOMIC_RELAXED) + delta,
            __ATOMIC_RELAXED);
        __atomic_fetch_add(&act->process->running_time, delta,
                           __ATOMIC_RELAXED);

        if (act->policy == SCHED_SPORADIC) {
            /* ss_info is safe: every caller is a non-preemptible RCU-sched
             * reader not yet quiescent, and sched_ss_cleanup() sets FIFO and
             * waits a grace period before freeing it.
             *
             * consumed/curr_budget have writers on other harts (refill,
             * resets), so use atomic RMW, never load-modify-store. A bill
             * racing a refill charges the new period at most one delta.
             */
            sched_info_t *ss = act->schedinfo.ss_info;
            if (ss &&
                __atomic_load_n(&ss->org_priority, __ATOMIC_RELAXED) == 0) {
                uint64_t c =
                    __atomic_load_n(&ss->curr_budget, __ATOMIC_RELAXED);

                __atomic_fetch_add(&ss->consumed, delta, __ATOMIC_RELAXED);
                while (!__atomic_compare_exchange_n(
                    &ss->curr_budget, &c, c > delta ? c - delta : 0, 0,
                    __ATOMIC_RELAXED, __ATOMIC_RELAXED))
                    ;
            }
        }
    }
    if (act && act != next) {
        uint8_t st = act->state;

        if (st != STATE_RUNNING && st != STATE_READY)
            act->timestamp_last_block = end;
    }
    __atomic_store_n(&pc->pc_account_stamp, end, __ATOMIC_RELAXED);
    __atomic_store_n(&pc->pc_account_thp, next, __ATOMIC_RELAXED);

    atomic_store_explicit(&pc->pc_account_seq, seq + 2, memory_order_release);
}

/* Bill the current stretch up to now without ending it (the tick, and a
 * process-clock read banking the caller's own stretch).
 */
void rdecl sched_account_current(void)
{
    sched_account_switch(get_pcpu()->pc_account_thp);
}

/* next is about to start on this hart from idle (or the hart has just come up):
 * begin its stretch now without billing the idle time.
 */
void rdecl sched_account_restart(thread_t *next)
{
    struct pcpu *pc = get_pcpu();
    uint64_t now;
    unsigned seq =
        atomic_load_explicit(&pc->pc_account_seq, memory_order_relaxed);

    atomic_store_explicit(&pc->pc_account_seq, seq + 1, memory_order_relaxed);
    atomic_thread_fence(memory_order_release);
    snap_time(&now, 0);
    if (now > pc->pc_account_stamp)
        __atomic_store_n(&pc->pc_account_stamp, now, __ATOMIC_RELAXED);
    __atomic_store_n(&pc->pc_account_thp, next, __ATOMIC_RELAXED);
    atomic_store_explicit(&pc->pc_account_seq, seq + 2, memory_order_release);
}

/* Return thp's running_time plus, when thp is running, the unbilled ns of its
 * current stretch, sampled under the owner hart's pc_account_seq. A torn sample
 * is retried without cap (the writer's section is short, irq-off, lockless);
 * giving up would step the clock back. A caller on thp's own hart should bill
 * with sched_account_current() first.
 */
uint64_t rdecl sched_account_read(thread_t *thp, uint64_t now)
{
    for (;;) {
        unsigned cpu = __atomic_load_n(&thp->runcpu, __ATOMIC_ACQUIRE);
        if (!cpu_online(cpu))
            break;
        struct pcpu *pc = &pcpu_array[cpu];

        /* Not current there and not moved: every stretch is banked. */
        if (__atomic_load_n(&pc->pc_curthread, __ATOMIC_ACQUIRE) != thp) {
            if (cpu == __atomic_load_n(&thp->runcpu, __ATOMIC_RELAXED))
                break;
            continue;
        }
        unsigned seq =
            atomic_load_explicit(&pc->pc_account_seq, memory_order_acquire);
        uint64_t stamp =
            __atomic_load_n(&pc->pc_account_stamp, __ATOMIC_RELAXED);
        thread_t *owner =
            __atomic_load_n(&pc->pc_account_thp, __ATOMIC_RELAXED);
        uint64_t banked = __atomic_load_n(&thp->running_time, __ATOMIC_RELAXED);
        thread_t *cur = __atomic_load_n(&pc->pc_curthread, __ATOMIC_ACQUIRE);

        atomic_thread_fence(memory_order_acquire);
        if ((seq & 1u) ||
            seq != atomic_load_explicit(&pc->pc_account_seq,
                                        memory_order_relaxed) ||
            cpu != __atomic_load_n(&thp->runcpu, __ATOMIC_RELAXED))
            continue; /* the hart is billing, or thp moved: sample again */
        if (owner == thp && cur == thp)
            return banked + (now > stamp ? now - stamp : 0);
        return banked;
    }
    return __atomic_load_n(&thp->running_time, __ATOMIC_RELAXED);
}

/* Caller holds the dispatch lock. During publication the channel lock orders
 * the priority change with insertion, even before blocked_on is available.
 */
static void store_dispatch_priority(thread_t *thp, unsigned prio)
{
    channel_t *chp = thp->publishing_send;
    if (!chp) {
        thp->priority = (uint8_t) prio;
        return;
    }
    if (thp->priority == prio)
        return;

    kspinlock_lock(&chp->lock);
    bool queued = thp->send_loan.type != 0;
    if (queued)
        channel_send_rem_locked(chp, thp);
    thp->priority = (uint8_t) prio;
    if (queued)
        channel_send_add_locked(chp, thp);
    kspinlock_unlock(&chp->lock);
}

/*** Sporadic scheduler policy functions ***/

/* Take *pssrepl off the replenishment list, and publish the new earliest time
 * if it was the head. Called with ss_repl_slock held.
 */
static void ss_repl_unlink(sched_replenish_t **pssrepl)
{
    sched_replenish_t *ssrepl = *pssrepl;

    *pssrepl = ssrepl->next;
    if (pssrepl == &ss_replenish_list)
        __atomic_store_n(&ss_replenish_time,
                         ssrepl->next ? ssrepl->next->repl_time : SS_REPL_NONE,
                         __ATOMIC_RELAXED);
}

/* Bring thp, which has just blocked, to the priority a drop left it. The caller
 * holds the dispatch lock (see SS_STOP_RUNNING_LOCKED), under which the PI lock
 * cannot be taken, so the priority is stored here, before thp can be woken.
 *
 * The store only lowers. A raise belongs to whoever made it (a restore, a
 * loan), which stores its input, fences, and skips an already-right priority.
 * So the inputs are reread behind a fence: either the raiser sees our store, or
 * we see its input and defer a recomputation to kernel exit.
 */
static void ss_drop_locked(thread_t *thp)
{
    unsigned target = thread_effective_prio(thp);

    inject_ss_drop_window(thp);
    if (target < thp->priority)
        store_dispatch_priority(thp, target);
    cpu_smp_mb();
    if (thread_effective_prio(thp) != thp->priority)
        thread_prio_defer_settle(thp);
}

/* Schedule or grow thp's replenishment. A call with nothing consumed charges
 * one unit so a replenishment is still scheduled.
 *
 * Deviates from POSIX (one replenishment per block): one pending replenishment
 * accumulates the consumed time and is given back whole, which avoids
 * fragmenting the budget.
 */
void rdecl sched_ss_update(thread_t *thp,
                           sched_info_t *ssinfo,
                           sched_replenish_t *ssrepl,
                           bool expired)
{
    sched_replenish_t **pssrepl;
    unsigned long sie, irq;
    bool earlier = false, drop, locked;

    /* ss_repl_slock covers the list, its published time, the entry, the drop
     * decision and the base priority a drop leaves. The thread is moved to the
     * new base after release (see the lock's rank), rereading the base, so an
     * overtaking restore or parameter change wins. Interrupts stay off until
     * the clock has been told, below.
     */
    irq = interrupt_save();
    sie = kspinlock_lock_irqsave(&ss_repl_slock);

    /* We don't do replenishments in low priority mode */
    if (ssinfo->org_priority != 0) {
        kspinlock_unlock_irqrestore(&ss_repl_slock, sie);
        interrupt_restore(irq);
        inject_note_ss_charge(thp);
        return;
    }

    if (ssrepl->amount == 0) { /* First replenishment in a period */
        ssrepl->amount = ssinfo->consumed;
        if (ssrepl->amount == 0) {
            ssrepl->amount++;
        }
        ssrepl->repl_time = ssinfo->activation_time + ssinfo->repl_period;

        pssrepl = &ss_replenish_list;
        while (*pssrepl && (*pssrepl)->repl_time < ssrepl->repl_time) {
            pssrepl = &(*pssrepl)->next;
        }

        ssrepl->next = *pssrepl;
        *pssrepl = ssrepl;
        if (pssrepl == &ss_replenish_list) {
            __atomic_store_n(&ss_replenish_time, ssrepl->repl_time,
                             __ATOMIC_RELAXED);
            earlier = true;
        }
    } else { /* Replenishment already scheduled */
        ssrepl->amount += ssinfo->consumed;
    }

    ssinfo->repl_count++;

    CRASHCHECK(ssrepl->amount == 0);

    /* Decide under the lock: another hart may have refilled or changed the
     * limit since the caller looked.
     */
    drop = expired ? ssinfo->curr_budget == 0
                   : ssinfo->repl_count >= ssinfo->max_repl;
    if (drop) {
        /* org_priority != 0 stops further ss operations. The drop lowers the
         * base only: a loan above low_priority still holds the thread up.
         */
        ssinfo->org_priority = (uint8_t) thread_base_prio(thp);
        thread_set_base_prio(thp, min((unsigned) ssinfo->org_priority,
                                      (unsigned) ssinfo->low_priority));
    }
    locked = ssinfo->sched_locked;
    kspinlock_unlock_irqrestore(&ss_repl_slock, sie);

    /* Tell the boot hart about a new earliest due time. Interrupts off: on the
     * boot hart this programs the timer, and a clock IPI between its look and
     * the program would be overwritten.
     */
    if (earlier)
        timer_kick_boot_clock();
    interrupt_restore(irq);

    inject_note_ss_charge(thp);

    /* ssinfo is not read from here on. */
    if (!drop)
        return;
    if (locked) {
        ss_drop_locked(thp);
        return;
    }
    inject_ss_drop_window(thp);
    (void) thread_prio_update_dpp(thp, thp->dpp, 0); /* CHECKME */
}

/* Apply due replenishments before a reschedule; return 0 if no priority
 * changed.
 *
 * One entry per hold of ss_repl_slock: budget, entry and base priority are
 * restored under it; moving the thread to that base takes other locks, so it
 * runs after release with ticker_using raised (thread_destroy waits on it via
 * WAIT_FOR_CLOCK_DONE). Entries of non-sporadic threads are left for
 * sched_ss_cleanup(). Interrupts are restored between entries.
 */
int rdecl sched_ss_adjust(void)
{
    int adjusted = 0;

    if (__atomic_load_n(&ss_replenish_time, __ATOMIC_RELAXED) != SS_REPL_NONE) {
        uint64_t bound;

        snap_time(&bound, 0);

        for (;;) {
            thread_t *thp = NULL;
            sched_info_t *ssinfo;
            sched_replenish_t *ssrepl, **pssrepl;
            unsigned long sie, irq;
            bool restore = false;

            /* Nothing due: skip the lock (rechecked under it below). */
            if (__atomic_load_n(&ss_replenish_time, __ATOMIC_RELAXED) > bound)
                break;

            /* Interrupts stay off from taking the entry to releasing
             * ticker_using, so this hart cannot free the schedinfo in between
             * and another hart's cleanup waits a bounded span. The nesting
             * depth keeps the lock pairs from re-enabling them.
             */
            irq = interrupt_save();
            get_pcpu()->pc_kspin_depth++;
            sie = kspinlock_lock_irqsave(&ss_repl_slock);
            pssrepl = &ss_replenish_list;
            while ((ssrepl = *pssrepl) && ssrepl->repl_time <= bound) {
                thp = ssrepl->thp;
                CRASHCHECK(!thp);
                if (!IS_SCHED_SS(thp)) {
                    pssrepl = &ssrepl->next;
                    thp = NULL;
                    continue;
                }
                ssinfo = thp->schedinfo.ss_info;

                ss_repl_unlink(pssrepl);

                /* Replenishments are gathered: give back the whole budget. */
                ssinfo->curr_budget = ssinfo->init_budget;

                ssinfo->repl_count = 0;

                /* Restore a dropped priority. The thread counts as high mode
                 * from here and may be dropped again before it is moved.
                 */
                if (ssinfo->org_priority != 0) {
                    ssinfo->activation_time = bound;
                    ssinfo->consumed = 0;
                    thread_set_base_prio(thp, ssinfo->org_priority);
                    ssinfo->org_priority = 0;
                    restore = true;
                    __atomic_fetch_add(&thp->ticker_using, 1u,
                                       __ATOMIC_RELAXED);
                }

                inject_note_ss_replenish(thp, ssrepl->repl_time);

                ssrepl->amount = ssrepl->repl_time = 0;
                break;
            }
            kspinlock_unlock_irqrestore(&ss_repl_slock, sie);

            if (restore) {
                inject_ss_restore_window(thp);
                (void) thread_prio_update_dpp(thp, thp->dpp, 0); /* CHECKME */
                __atomic_fetch_sub(&thp->ticker_using, 1u, __ATOMIC_RELEASE);
                adjusted++;
            }
            get_pcpu()->pc_kspin_depth--;
            interrupt_restore(irq);
            if (!thp)
                break;
        }
    }

    chk_dispatch(1);
    return adjusted;
}

/* Unlink thp's replenishment entry, if it has one, and return how many entries
 * it had: one at most (a debug build walks on, and crashes if there are more).
 */
static int ss_repl_remove(thread_t *thp)
{
    sched_replenish_t **pssrepl, *ssrepl;
    unsigned long sie;
    int found = 0;

    sie = kspinlock_lock_irqsave(&ss_repl_slock);
    pssrepl = &ss_replenish_list;
    while ((ssrepl = *pssrepl)) {
        if (ssrepl->thp == thp) {
            ss_repl_unlink(pssrepl);
            found++;
#ifdef NDEBUG
            break;
#endif
        } else {
            pssrepl = &ssrepl->next;
        }
    }
    kspinlock_unlock_irqrestore(&ss_repl_slock, sie);
    CRASHCHECK(found > 1);
    return found;
}

/* Wait for a grace period in a policy change, with interrupts on: a hart that
 * is waited for may itself wait, in a TLB shootdown, for this one's interrupt.
 */
static void sched_wait_readers(void)
{
    interrupt_enable_unnested();
    rcu_sched_synchronize();
}

/* Free thp's SCHED_SPORADIC state. Called from thread_destroy(), sched_thread()
 * (which installs a new policy right after) and sched_set_release() (the
 * cleanup a destroy handed the claim's holder).
 */
void rdecl sched_ss_cleanup(thread_t *thp)
{
    sched_info_t *ssinfo = thp->schedinfo.ss_info;
    int found;

    /* Switch to a policy that does not use ss_info, so no new reader enters. */
    thp->policy = SCHED_FIFO;

    /* Unlink now so a due entry does not keep the clock firing through the
     * grace period; an update that saw SPORADIC may re-add it, hence the second
     * removal below.
     */
    found = ss_repl_remove(thp);

    WAIT_FOR_CLOCK_DONE(thp);

    /* Drain ss_info readers before freeing it:
     *
     *   - Preemptible lockless readers (resched_default, ksys_sched_get) may
     *     pass a quiescent state mid-access; WAIT_FOR_CLOCK_DONE above covers
     *     them via ticker_using.
     *   - Non-preemptible readers (clock_handler, the SS_STOP_RUNNING /
     *     SS_MARK_ACTIVATION paths under SCHED_LOCK with IRQs off) are covered
     *     by the grace period. The per-CPU dispatch lock cannot give that
     *     guarantee to a caller holding no dispatch lock.
     *
     * Legal because every caller (sched_thread, thread_specret, thread_destroy,
     * sched_set_release) holds no kspinlock, and sched_wait_readers turns
     * interrupts on. Leaving SCHED_SPORADIC thus costs one grace period.
     */
    sched_wait_readers();

    /* No reader that saw SPORADIC is left: this unlink is the last. */
    found += ss_repl_remove(thp);

    /* A sched_ss_adjust() that took the entry earlier may still be restoring
     * the priority with ticker_using raised: wait it out too.
     */
    WAIT_FOR_CLOCK_DONE(thp);

    CRASHCHECK(ssinfo->replenishment.amount != 0 && found == 0);
    (void) found;

    thp->schedinfo.ss_info = NULL;
    object_free(thp->process, &ssinfo_souls, ssinfo);
}

/* Charge a replenishment when a running SPORADIC thread blocks (its new state
 * is already set; a preempted thread charges nothing).
 *
 * sched_thread on another hart may change the policy at any point, so it is not
 * asserted here or in sched_ss_queue. The schedinfo stays until this hart
 * reports a quiescent state; sched_ss_cleanup removes any entry left.
 */
void rdecl sched_ss_block(thread_t *thp, int preempted)
{
    /* Tested before the schedinfo: a preempted thread's hart may already have
     * reported its quiescent state (mark_running).
     */
    if (preempted)
        return;

    if (thp->schedinfo.ss_info->org_priority != 0)
        return;

    /* Nothing consumed: do not charge. sched_ss_update would force an amount of
     * 1 and may drop the thread, leaving the replenishment as its only way back
     * to high priority.
     */
    if (thp->schedinfo.ss_info->consumed == 0)
        return;

    /* Counts a replenishment; drops thp at the limit. */
    sched_ss_update(thp, thp->schedinfo.ss_info,
                    &thp->schedinfo.ss_info->replenishment, false);
}

/* Start a new sporadic activation for thp, unless it runs boosted. */
static void sched_ss_activate(thread_t *thp)
{
    if (thp->schedinfo.ss_info->org_priority != 0)
        return;
    snap_time(&thp->schedinfo.ss_info->activation_time, 0);
    thp->schedinfo.ss_info->consumed = 0;
}

/* Start a new activation for a thread about to be queued READY at the tail. A
 * boosted thread has already cleared its dropped flag.
 */
void rdecl sched_ss_queue(thread_t *thp)
{
    switch (thp->state) {
    case STATE_RUNNING: /* Time already snapped for these guys */
    case STATE_READY:
        break;

    default:
        /* Readied by an interrupt on its own hart before it switched away: that
         * hart finds it READY and charges no block (ss_preempted), so the
         * current activation goes on. A block charged earlier started the next
         * activation itself (block_and_ready_switch).
         */
        if (thp == get_active_thread(get_cpunum()))
            break;
        sched_ss_activate(thp);
        break;
    }
}

/* Give thp base priority prio, or, if it is a dropped sporadic thread, record
 * prio for the next replenishment. Called with ss_repl_slock held (which keeps
 * the base and org_priority consistent against a drop and a restore); the
 * caller applies the base after release.
 */
static void ss_set_base(thread_t *thp, unsigned prio)
{
    sched_info_t *ssinfo = IS_SCHED_SS(thp) ? thp->schedinfo.ss_info : NULL;

    if (ssinfo && ssinfo->org_priority != 0) {
        ssinfo->org_priority = (uint8_t) prio;
        prio = min(prio, (unsigned) ssinfo->low_priority);
    }
    thread_set_base_prio(thp, prio);
}

static kdispatch_t *thread_lock_dispatch(thread_t *thp, unsigned *state);

/* Move a READY thp to the head or tail of the list it is on (qprio), whose
 * ready bit stays set, under its queue's lock taken as a priority change takes
 * it: a thread read READY without it may be taken by another hart, or moved to
 * another queue, before the relink.
 *
 * Returns whether thp was READY.
 */
static bool dispatch_move_in_level(thread_t *thp, bool head)
{
    unsigned state;
    kdispatch_t *dpp = thread_lock_dispatch(thp, &state);

    if (state == STATE_READY) {
        LINK3_REM(DISPATCH_LST(dpp, thp->qprio), &thp->link3_link, thread_t);
        if (head) {
            LINK3_BEG(DISPATCH_LST(dpp, thp->qprio), &thp->link3_link,
                      thread_t);
        } else {
            RR_RESET_TICK(thp);
            LINK3_END(DISPATCH_LST(dpp, thp->qprio), &thp->link3_link,
                      thread_t);
        }
    }
    SCHED_UNLOCK(dpp);
    return state == STATE_READY;
}

/* One scheduling change at a time per thread. Two at once could act on each
 * other's half-made state: one leaving SCHED_SPORADIC freed the sporadic data
 * the other was writing, and one making the thread round-robin let the clock
 * count time slices over sporadic data being installed (they share a union). A
 * change may wait a grace period, so a second one cannot spin with interrupts
 * off: it waits with them on, as sched_wait_readers does, and reports a
 * quiescent state on each turn so the first one's grace period does not wait
 * for it; an interrupt it takes meanwhile ends before the next report. No
 * caller holds a lock or anything RCU-sched protects across the call:
 * ksys_sched_set has pinned the thread and its process, thread_specret works on
 * its own thread, thread_destroy on one no longer running.
 *
 * The holder's grace period can be long, and while a change waits its hart runs
 * nothing else (an interrupt returns to the wait, so a thread it wakes stays
 * queued), so a caller that can come back gives up as soon as its hart has a
 * thread to switch to (sched_set_yield) and comes back after that thread has
 * run: a SchedSet restarts from its entry, and thread_specret leaves the
 * creation's special return pending (RTMUX_ITF_SPECRET_YIELD) and goes on at
 * the explicit policy.
 *
 * thread_destroy closes the claim for good (sched_set_final) before the
 * sporadic cleanup, on every path a thread dies by, so a later change from a
 * caller that pinned the thread is refused (ESRCH) rather than give the dying
 * thread sporadic data again, or write it while the destroy clears the union.
 * It cannot give way: past the point it cannot return from, the thread already
 * dead, no caller of it comes back. It sets SCHED_SET_CLOSED in one step, which
 * refuses every later take, so only a holder of that moment can be left, and it
 * waits for that one no longer than SCHED_SET_CLOSE_WAIT_NS: the holder's
 * change may wait a grace period, and the destroying hart would run nothing
 * else meanwhile. A holder still there is handed the rest (SCHED_SET_HANDED):
 * its release does the sporadic cleanup and clears the schedinfo, and the
 * destroy goes on without them and leaves the free of the thread to
 * thread_reap_poll, which waits for the holder's pin to drop. Two reaps still
 * wait for that pin in place: the instrumented one, which waits out its whole
 * grace period for its stats, and one with timers disabled, where no later poll
 * may come. The cleanup the holder was handed waits a grace period itself, so
 * those waits (tthread_wait_unpinned) take interrupts and report a quiescent
 * state each pass; each then lasts the rest of that one change, its grace
 * period included.
 */
enum {
    SCHED_SET_FREE = 0,
    SCHED_SET_HELD = 1,
    SCHED_SET_CLOSED = 2,
    SCHED_SET_HANDED = 4
};

/* How long thread_destroy waits for the holder of a claim it closed before it
 * hands the holder the cleanup, as long as it waits for its grace period.
 */
#define SCHED_SET_CLOSE_WAIT_NS THREAD_REAP_WAIT_NS

/* act has a thread to switch to on its hart: a wake there (NEED_PREEMPT), a
 * reschedule another hart asked for, or the end of its timeslice, the last two
 * acted on at kernel exit, as xfer_piece_done takes them.
 */
static bool sched_set_yield(thread_t *act)
{
    return NEED_PREEMPT(act) ||
           (atomic_load_explicit(&act->async_flags, memory_order_relaxed) &
            (RTMUX_ATF_TIMESLICE | RTMUX_ATF_SMP_RESCHED));
}

/* Give the hart up for a thread to switch to, if act can (sched_set_claim). The
 * report first: a caller that gives way again at once, a special return that
 * kernel_exit calls straight back, must not hold up the holder's grace period.
 */
static bool sched_set_give_way(thread_t *act)
{
    if (!act || !sched_set_yield(act))
        return false;
    rcu_sched_quiescent();
    return true;
}

/* Take the claim: EOK, ESRCH if the thread is dying, or EAGAIN if act, given
 * when its caller can give the hart up and come back, has to give it up first.
 * act is looked at after every failed take, during the wait and once the claim
 * is taken after a wait: a take lost to each of several contenders in turn may
 * never see the claim held, and a wake may come after the last look of the
 * wait.
 */
int rdecl sched_set_claim(thread_t *thp, thread_t *act)
{
    unsigned seen = SCHED_SET_FREE;
    bool waiting = false;

#ifdef CONFIG_LOCK_DEBUG
    /* A contended claim waits with interrupts on for the holder, which may need
     * any lock to finish.
     */
    if (lock_debug_held_depth() != 0) {
        kprintf("sched_set: claim while holding a kspinlock\n");
        crash();
    }
#endif
    while (!__atomic_compare_exchange_n(&thp->sched_setting, &seen,
                                        SCHED_SET_HELD, false, __ATOMIC_ACQUIRE,
                                        __ATOMIC_RELAXED)) {
        if (seen & SCHED_SET_CLOSED)
            return ESRCH;
        if (!waiting) {
            waiting = true;
            interrupt_enable_unnested();
            inject_note_sched_set_wait(thp);
        }
        if (sched_set_give_way(act))
            return EAGAIN;
        while (__atomic_load_n(&thp->sched_setting, __ATOMIC_RELAXED) ==
               SCHED_SET_HELD) {
            if (sched_set_give_way(act))
                return EAGAIN;
            rcu_sched_quiescent();
            cpu_relax();
        }
        inject_sched_set_free_stall(thp);
        seen = SCHED_SET_FREE;
    }

    /* A wake that asked for the hart while this one waited, and the holder's
     * release seen before the next look: the claim was taken without a look at
     * the hart. Hand it back before anything is changed rather than make the
     * woken thread wait out a grace period of this change too.
     */
    if (waiting && sched_set_give_way(act)) {
        sched_set_release(thp);
        return EAGAIN;
    }
    return EOK;
}

/* Whether sched_set_final's wait should end now for the hart to reschedule: the
 * thread active here has one to switch to (sched_set_yield), or there is none
 * (a destroy that unreadied its own thread), and a thread readied here
 * meanwhile would find nothing to preempt.
 */
static bool sched_set_wait_due(void)
{
    thread_t *act = get_active_thread(get_cpunum());

    return !act || sched_set_yield(act);
}

/* Close thp's claim for good. True if this call owns the sporadic cleanup and
 * the clear of the schedinfo: it closed the claim, and no holder was left or
 * the one there released within SCHED_SET_CLOSE_WAIT_NS, or before a reschedule
 * was posted on this hart (sched_set_wait_due). False if an earlier call closed
 * it, or the holder was handed them (sched_set_handed).
 */
bool rdecl sched_set_final(thread_t *thp)
{
    unsigned seen;
    uint64_t end;

#ifdef CONFIG_LOCK_DEBUG
    if (lock_debug_held_depth() != 0) {
        kprintf("sched_set: close while holding a kspinlock\n");
        crash();
    }
#endif
    seen = __atomic_fetch_or(&thp->sched_setting, SCHED_SET_CLOSED,
                             __ATOMIC_ACQ_REL);
    if (seen & SCHED_SET_CLOSED)
        return false;
    if (!(seen & SCHED_SET_HELD))
        return true;

    interrupt_enable_unnested();
    end = arch_timer_now_ns(qtimeptr) + SCHED_SET_CLOSE_WAIT_NS;
    while (__atomic_load_n(&thp->sched_setting, __ATOMIC_ACQUIRE) &
           SCHED_SET_HELD) {
        if (arch_timer_now_ns(qtimeptr) >= end || sched_set_wait_due()) {
            /* Hand the rest over, unless the holder has released since: of this
             * step and its release, the one that comes second sees the other,
             * so exactly one of the two does the cleanup.
             */
            seen = __atomic_fetch_or(&thp->sched_setting, SCHED_SET_HANDED,
                                     __ATOMIC_ACQ_REL);
            if (seen & SCHED_SET_HELD)
                return false;
            __atomic_fetch_and(&thp->sched_setting,
                               ~(unsigned) SCHED_SET_HANDED, __ATOMIC_RELAXED);
            return true;
        }
        rcu_sched_quiescent();
        cpu_relax();
    }
    return true;
}

/* Whether a destroy of thp handed its sporadic cleanup to the holder of the
 * claim, which then owns the schedinfo until it drops its pin.
 */
bool rdecl sched_set_handed(const thread_t *thp)
{
    return __atomic_load_n(&thp->sched_setting, __ATOMIC_ACQUIRE) &
           SCHED_SET_HANDED;
}

/* Release the claim, leaving it closed if a destroy closed it meanwhile. A
 * destroy that handed this holder its cleanup goes on without it: do it here,
 * with the thread still pinned, before the reap can free it.
 */
void rdecl sched_set_release(thread_t *thp)
{
    unsigned seen = __atomic_fetch_and(
        &thp->sched_setting, ~(unsigned) SCHED_SET_HELD, __ATOMIC_ACQ_REL);

    if (!(seen & SCHED_SET_HANDED))
        return;
    if (thp->policy == SCHED_SPORADIC)
        sched_ss_cleanup(thp);
    thp->schedinfo.rr_ticks = 0;
}

/* Change thp's policy and parameters. The caller holds thp's claim
 * (sched_set_claim) and releases it after.
 */
int rdecl sched_thread(thread_t *thp, int policy, struct sched_param *param)
{
    unsigned new_prio;
    unsigned old_prio;
    int verify;
    struct _ss_schedinfo *ss_info;
    unsigned long sie;

    switch (policy) {
    case RTMUX_SCHED_ADJTOHEAD:
    case RTMUX_SCHED_ADJTOTAIL:
        /* Just a positional change, not a parameter change. */
        return dispatch_move_in_level(thp, policy == RTMUX_SCHED_ADJTOHEAD)
                   ? EOK
                   : EINVAL;
    case RTMUX_SCHED_NOCHANGE:
        policy = thp->policy;
        break;
    case RTMUX_SCHED_SETPRIO:
        if (param->sched_priority <= 0 || param->sched_priority >= NUM_PRI) {
            return EINVAL;
        } else {
            new_prio = (unsigned) param->sched_priority;
        }
        if (!(thp->process->priv_caps & RTMUX_PRIV_CAP_SCHED) &&
            new_prio >= kopt.priv_prio) {
            return EPERM;
        }

        /* Set the base and end a notification loan; other loans above it still
         * hold until they end.
         */
        old_prio = thp->priority;
        thread_end_notification_loan(thp);

        /* Policy read under the lock: another caller may make thp sporadic. */
        sie = kspinlock_lock_irqsave(&ss_repl_slock);
        ss_set_base(thp, new_prio);
        kspinlock_unlock_irqrestore(&ss_repl_slock, sie);
        (void) thread_prio_update_dpp(thp, thp->dpp, 0);

        /* If we lowered priority, ensure we will be head of priority list */
        if (thp->priority < old_prio)
            (void) dispatch_move_in_level(thp, true);
        return EOK;
    default:
        break;
    }
    new_prio = (unsigned) param->sched_priority;

    if ((verify = ksched_ok(thp, policy, param)) != EOK)
        return verify;

    /* For an already-sporadic thread only the parameters change; the other SS
     * paths pick them up over time.
     */
    if (policy == SCHED_SPORADIC) {
        /* Test the policy, not ss_info: schedinfo is a union, and rr_ticks of
         * an inherited RR policy makes ss_info look non-NULL.
         */
        if (thp->policy != SCHED_SPORADIC) {
            ss_info = object_alloc(thp->process, &ssinfo_souls);
            if (!ss_info)
                return EAGAIN;

            /* A tick under RR/OTHER charges rr_ticks over the union and would
             * corrupt the ss_info pointer installed below. Flip to FIFO (the
             * clock touches rr_ticks only under IS_SCHED_RR), then wait a grace
             * period: the tick is non-preemptible and does not bump
             * ticker_using, so WAIT_FOR_CLOCK_DONE is not enough. Legal as in
             * sched_ss_cleanup().
             */
            thp->policy = SCHED_FIFO;

            sched_wait_readers();

            memset(ss_info, 0, sizeof(*thp->schedinfo.ss_info));
            ss_info->replenishment.thp = thp;
            thp->schedinfo.ss_info = ss_info;
        }

        /* Under ss_repl_slock, with the base priority and the drop, which
         * another hart may be changing.
         */
        uint64_t budget = timespec2nsec(&param->ss_init_budget);
        uint64_t period = timespec2nsec(&param->ss_repl_period);

        ss_info = thp->schedinfo.ss_info;
        inject_sched_set_stall(thp);
        sie = kspinlock_lock_irqsave(&ss_repl_slock);

        /* Thread creation and newcomers to the policy need this info snapped */
        if (thp->flags & RTMUX_FLG_THR_WAAA || thp->policy != SCHED_SPORADIC) {
            snap_time(&ss_info->activation_time, 0);
            ss_info->curr_budget = budget;
        }

        ss_info->low_priority = (uint8_t) param->ss_low_priority;
        ss_info->max_repl = (uint16_t) param->ss_max_repl;
        ss_info->repl_period = period;
        ss_info->init_budget = budget;

        ss_set_base(thp, new_prio);

        /* In the same hold: once the policy shows, a block may drop thp. */
        thp->policy = SCHED_SPORADIC;
        kspinlock_unlock_irqrestore(&ss_repl_slock, sie);
    } else {
        if (thp->policy == SCHED_SPORADIC) {
            thp->policy =
                SCHED_FIFO; /* Temporary since we are nuking SS structures */
            sched_ss_cleanup(thp);
        }
        RR_RESET_TICK(thp);

        thp->policy = (uint8_t) policy;
        thread_set_base_prio(thp, new_prio);
    }

    /* End a notification loan. An unchanged priority still sends the caller to
     * the tail of its level.
     */
    thread_end_notification_loan(thp);
    if (!thread_prio_update_dpp(thp, thp->dpp, 0) &&
        thp == get_active_thread(get_cpunum()))
        yield();

    return EOK;
}

#if CONFIG_PROCESSORS_MAX > 1 && defined(CONFIG_SMP_MSGOPT)
/* Hand the force_ready of a thread claimed for msg transfer to its claimer. */
static void force_ready_msgxfer(thread_t *thp, unsigned err)
{
    /* The claimer passes err back to force_ready() unchanged (error and
     * _FORCE_* bits). Replacing a pending wake takes over its retirement duty.
     */
    if (TYPE_MASK(thp->type) == TYPE_VTHREAD) {
        if ((thp->internal_flags & RTMUX_ITF_MSG_FORCE_RDY) &&
            (thp->un.remote.deferred_status & _FORCE_RETIRE_VTHREAD))
            err |= _FORCE_RETIRE_VTHREAD | _FORCE_SET_ERROR;
        thp->un.remote.deferred_status = err;
    } else {
        SETKSTATUS(thp, err);
    }
    ITF_SET(thp, RTMUX_ITF_MSG_FORCE_RDY);

    /* A msg copier job's claim has no claimer to kick; the copier serves it. */
    if (msg_copy_wake_deferred(thp))
        return;

    /* Find the hart doing the transfer and IPI it to preempt the claimer. */
    {
        uint64_t online = cpu_online_snapshot();

        for (int _hi = 0; _hi < num_processors; _hi++) {
            unsigned h = (unsigned) _hi;

            if (!cpu_in_mask(online, h))
                continue;

            /* Load once: it can turn NULL after the test when h goes idle. */
            thread_t *ath = get_active_thread(h);

            if (!ath)
                continue;
            if (ath->internal_flags & RTMUX_ITF_MSG_DELIVERY) {
                if (((thread_t *) ath->blocked_on) == thp) {
                    SENDIPI(h, IPI_RESCHED);
                    break;
                }
            }
        }
    }
}

/* Whether thp is claimed (MSG_DELIVERY) and its wake was handed to the claimer
 * (MSG_FORCE_RDY). Claims are taken and dropped under the channel lock, and the
 * claimer checks MSG_FORCE_RDY as it drops the claim, so test and hand-over are
 * one step under that lock; unlocked, a claim could drop before the flag is set
 * and the wake be lost. With no channel, nothing can be claimed afresh.
 */
static bool force_ready_deferred(thread_t *thp,
                                 channel_t *chp,
                                 unsigned err,
                                 const uint32_t *seq)
{
    bool claimed;

    if (chp)
        kspinlock_lock(&chp->lock);

    /* A named wait (seq) hands over only that wait. */
    claimed = (thp->internal_flags & RTMUX_ITF_MSG_DELIVERY) != 0 &&
              !(seq && thread_wake_seq(thp) != *seq);
    if (claimed) {
        inject_force_ready_claimed(thp);
        force_ready_msgxfer(thp, err);
    }
    if (chp)
        kspinlock_unlock(&chp->lock);
    return claimed;
}
#endif

/* The channel lock a reply claims its client under; a uniprocessor kernel has
 * no claimer to exclude.
 */
static inline void unblock_chp_lock(channel_t *chp)
{
#if CONFIG_PROCESSORS_MAX > 1 && defined(CONFIG_SMP_MSGOPT)
    kspinlock_lock(&chp->lock);
#else
    (void) chp;
#endif
}

static inline void unblock_chp_unlock(channel_t *chp)
{
#if CONFIG_PROCESSORS_MAX > 1 && defined(CONFIG_SMP_MSGOPT)
    kspinlock_unlock(&chp->lock);
#else
    (void) chp;
#endif
}

/* A _FORCE_CANCEL wake that ends thp's wait posts RTMUX_ATF_CANCEL before thp
 * can run, so the kernel call returns into the cancel. A wake that ends no
 * wait, or only hands err to a claimer (which replays it), posts nothing.
 */
static inline void force_ready_post_cancel(thread_t *thp, unsigned err)
{
    if (err & _FORCE_CANCEL)
        atomic_fetch_or_explicit(&thp->async_flags, RTMUX_ATF_CANCEL,
                                 memory_order_release);
}

/* What force_ready_unblock_mark() decided. */
enum {
    UNBLOCK_HANDED_OVER,   /* a claimer has thp and gets the wake */
    UNBLOCK_EXCHANGE_OVER, /* the request was answered meanwhile */
    UNBLOCK_MARKED_BEFORE, /* a notification is queued for it already */
    UNBLOCK_QUEUE_NOW,     /* marked: the caller queues the notification */
};

/* Decide on the unblock notification for thp's request gen (blocked on cop of
 * chp) under the channel lock, where a reply or error claims thp, looks for a
 * queued notification and unlinks thp. An unlocked mark could outlive the
 * exchange, and the client's next request under the same rcvid would find a
 * notification "queued" and get none. A named wait (seq) ends only that one,
 * even when gen did not move (a remote request).
 */
static int force_ready_unblock_mark(thread_t *thp,
                                    channel_t *chp,
                                    const connect_t *cop,
                                    uint64_t gen,
                                    unsigned err,
                                    const uint32_t *seq)
{
    int ret;

    unblock_chp_lock(chp);
    /* The request first: a claim on a later one is not this wake's. */
    if (__atomic_load_n(&thp->blocked_on, __ATOMIC_ACQUIRE) != cop ||
        thp->req_gen != gen || (seq && thread_wake_seq(thp) != *seq)) {
        ret = UNBLOCK_EXCHANGE_OVER;
#if CONFIG_PROCESSORS_MAX > 1 && defined(CONFIG_SMP_MSGOPT)
    } else if (thp->internal_flags & RTMUX_ITF_MSG_DELIVERY) {
        inject_force_ready_claimed(thp);
        force_ready_msgxfer(thp, err);
        ret = UNBLOCK_HANDED_OVER;
#endif
    } else {
        /* Publish UNBLOCK_REQ before the notification can be received: another
         * server worker may handle it while the request is still dispatched.
         */
        if ((err & _FORCE_SET_ERROR) == 0)
            atomic_or(&thp->flags, RTMUX_FLG_THR_UNBLOCK_REQ);
        else /* this request's, under the lock a later request's mark takes */
            atomic_clr(&thp->flags, RTMUX_FLG_THR_UNBLOCK_REQ);

        /* A reply claims thp under this lock, so thp cannot run before the
         * cancel is posted.
         */
        force_ready_post_cancel(thp, err);
        ret = (thp->internal_flags & RTMUX_ITF_UNBLOCK_QUEUED)
                  ? UNBLOCK_MARKED_BEFORE
                  : UNBLOCK_QUEUE_NOW;
        if (ret == UNBLOCK_QUEUE_NOW)
            ITF_SET(thp, RTMUX_ITF_UNBLOCK_QUEUED);
    }
    unblock_chp_unlock(chp);
    return ret;
}

/* The notification could not be queued: take the mark and UNBLOCK_REQ back
 * under the channel lock, unless the request was answered meanwhile.
 *
 * Returns whether it was still the request blocked on cop (and seq's wait).
 */
static bool force_ready_unblock_unmark(thread_t *thp,
                                       channel_t *chp,
                                       const connect_t *cop,
                                       uint64_t gen,
                                       const uint32_t *seq)
{
    bool ours;

    unblock_chp_lock(chp);
    ours = __atomic_load_n(&thp->blocked_on, __ATOMIC_ACQUIRE) == cop &&
           thp->req_gen == gen && !(seq && thread_wake_seq(thp) != *seq);
    if (ours) {
        ITF_CLR(thp, RTMUX_ITF_UNBLOCK_QUEUED);
        atomic_clr(&thp->flags, RTMUX_FLG_THR_UNBLOCK_REQ);
    }
    unblock_chp_unlock(chp);
    return ours;
}

/* A kill that cannot end thp's wait now leaves thp to destroy itself. */
static inline void force_ready_kill_self(thread_t *thp, unsigned err)
{
    if (err & _FORCE_KILL_SELF)
        atomic_or(&thp->flags, RTMUX_FLG_THR_KILLSELF | RTMUX_FLG_THR_ONLYME);
}

/* Force a blocked thread out of its wait state: unwind what it is blocked on,
 * deliver any unblock notification, and ready it with err (OR'd with _FORCE_*
 * bits) or tear down a vthread.
 *
 * Returns 1 if readied or already runnable, 0 if deferred (an unblock
 * notification or a cross-CPU delivery).
 */
static int force_ready_body(thread_t *thp,
                            unsigned err,
                            const uint32_t *seq,
                            bool owned);

static int force_ready_unbound(thread_t *thp, unsigned err, bool owned)
{
    if (TYPE_MASK(thp->type) != TYPE_VTHREAD)
        return force_ready_body(thp, err, NULL, owned);
    if (!vthread_wake_pin(thp))
        return 1;
    int done = force_ready_body(thp, err, NULL, owned);
    vthread_wake_unpin(thp);
    return done;
}

int rdecl force_ready(thread_t *thp, unsigned err)
{
    return force_ready_unbound(thp, err, false);
}

/* force_ready for the one wait the caller saw (wake_seq as read while thp
 * waited); a thread woken since is left alone (returns 1). Sync, receive and
 * send waits are retested under the lock that claims them, a reply wait once
 * its request is read, other waits only here at entry.
 */
int rdecl force_ready_wait(thread_t *thp, unsigned err, uint32_t wake_seq)
{
    if (thread_wake_seq(thp) != wake_seq)
        return 1;
    return force_ready_body(thp, err, &wake_seq, false);
}

/* force_ready for a queued sender or receiver the caller has claimed
 * (MSG_DELIVERY) and now gives up. The claim is dropped in the channel-lock
 * window that unlinks thp, not before: dropped first, another peer could claim
 * and serve thp, and this wake would end the following wait with err. A wake
 * deferred to the claim meanwhile (MSG_FORCE_RDY) wins over err. The claim
 * proves nothing else ended the wait, so no wake count is needed.
 */
int rdecl force_ready_claimed(thread_t *thp, unsigned err)
{
    return force_ready_unbound(thp, err, true);
}

/* Under the channel lock, thp still queued: take the claim back, with any
 * deferred wake. A one-hart kernel sets the claim too; it must not outlive the
 * wait.
 */
static unsigned force_ready_take_claim(thread_t *thp, unsigned err)
{
    if (thp->internal_flags & RTMUX_ITF_MSG_FORCE_RDY) {
        err = msg_deferred_status(thp);
        ITF_CLR(thp, RTMUX_ITF_MSG_FORCE_RDY);
    }
    ITF_CLR(thp, RTMUX_ITF_MSG_DELIVERY);
    return err;
}

static int force_ready_body(thread_t *thp,
                            unsigned err,
                            const uint32_t *seq,
                            bool owned)
{
    uint32_t wait_seq, retry_seq;
    uint8_t seen; /* the state the switch below went by */

#if CONFIG_PROCESSORS_MAX > 1 && defined(CONFIG_SMP_MSGOPT)
#ifndef NDEBUG
    if (thp->internal_flags & RTMUX_ITF_MSG_DELIVERY) {
        /* kprintf("try to force_ready() state %x.\n",thp->state); */
    }
#endif
#endif

    /* Report a non-thread pointer with the caller's return address. */
    if ((TYPE_MASK(thp->type) != TYPE_THREAD) &&
        (TYPE_MASK(thp->type) != TYPE_VTHREAD)) {
        kprintf(
            "force_ready BAD TYPE: thp=%p type=0x%02x state=%u ra=%lx cpu=%u\n",
            (void *) thp, (unsigned) thp->type, (unsigned) thp->state,
            (unsigned long) __builtin_return_address(0), get_cpunum());
        crash();
    }

    /* The channel thp is unlinked from, carried across the REPLY -> RECEIVE
     * fall-through (a direct RECEIVE entry derives it from blocked_on after the
     * WAIT_PENDING spin; SEND locks cop->channel itself).
     */
    channel_t *fr_chp = NULL;

    /* The REPLY arm already unlinked thp under fr_chp->lock: the shared tail
     * must not repeat the unlink or the MSG_DELIVERY check.
     */
    bool unlinked = false;

    /* Reached RECEIVE from REPLY: fr_chp (maybe NULL) is authoritative and
     * blocked_on must not be read as a channel.
     */
    bool from_reply = false;

    /* Clear the short-message flag. A named wait skips this unlocked clear (the
     * flag may belong to a later send; kcall entry clears it anyway). A queued
     * sender keeps it until the SEND arm unlinks it: a match on another hart
     * reads it under the channel lock to know it can deliver the send.
     */
    if (!seq && thp->state != STATE_READY && thp->state != STATE_RUNNING &&
        thp->state != STATE_REPLY && thp->state != STATE_SEND &&
        thp->state != STATE_NET_SEND) {
        atomic_clr(&thp->flags, RTMUX_FLG_THR_BUFF_MSG);
    }

reread_state:
    /* The wait this call ends, read before the state. A vthread soul has no
     * wake_seq; the lockless waits are real threads'.
     */
    wait_seq = seq                                   ? *seq
               : TYPE_MASK(thp->type) == TYPE_THREAD ? thread_wake_seq(thp)
                                                     : 0;
    (void) owned;
    CRASHCHECK(owned && thp->state != STATE_SEND &&
               thp->state != STATE_NET_SEND && thp->state != STATE_RECEIVE);
    seen = thp->state;
    switch (seen) {
    case STATE_READY:
#if CONFIG_PROCESSORS_MAX > 1 && defined(CONFIG_SMP_MSGOPT)
        /* No wake needed, and a thread blocked since stays queued: only a soul
         * is settled.
         */
        inject_force_ready_seen_ready(thp);
        if ((thp->internal_flags & RTMUX_ITF_MSG_FORCE_RDY) &&
            TYPE_MASK(thp->type) == TYPE_VTHREAD) {
            thp->state = STATE_STOPPED;
            snap_time(&thp->timestamp_last_block, 0);
        }
#endif

        /* fall through */
    case STATE_RUNNING:
    case STATE_DEAD:
    case STATE_STOPPED:
        /* Leave thp->restart: thp may have blocked in a transfer since, and its
         * copy resumes by that link. A stale one resumes nothing
         * (xfer_begin_call).
         */
        goto success;
    case STATE_WAITPAGE:
    case STATE_STACK:
        return 0;

    case STATE_NET_REPLY:
    case STATE_REPLY: {
        connect_t *cop;
        channel_t *chp;
        uint64_t gen;
        bool wants_unblock;

        /* A sender is on reply_queue in STATE_REPLY before block() restores
         * blocked_on; WAIT_PENDING covers that window. Without the spin the
         * transient NULL reads as "exchange completed" and thread_destroy would
         * kill a still-linked thread.
         */
        while (thp->internal_flags & RTMUX_ITF_WAIT_PENDING)
            __asm__ volatile("" ::: "memory");
        cpu_smp_mb();

        /* gen before cop: a cop seen afterwards is this request's or a later
         * one's, which the locked checks tell apart. The other order could pair
         * an old cop with a new request's gen.
         */
        gen = __atomic_load_n(&thp->req_gen, __ATOMIC_ACQUIRE);
        cop = __atomic_load_n(&thp->blocked_on, __ATOMIC_ACQUIRE);

        /* A named wait ends only that request; unwoken, gen is its request. */
        if (seq && thread_wake_seq(thp) != *seq)
            goto success;

        /* A reply on another hart may have completed the exchange already. */
        if (!cop)
            goto success;

        if ((TYPE_MASK(thp->type) != TYPE_VTHREAD) &&
            (cop->flags & COF_NETCON)) {
            chp = remote_ipc.chp;
        } else {
            chp = cop->channel;
        }
        fr_chp = chp; /* carried to the LINKPRIL_REM below */
        from_reply = true;

        /* A channel wanting unblock notification, its process not dying, defers
         * the unblock; the claim test is part of that decision
         * (force_ready_unblock_mark).
         */
        wants_unblock =
            chp && (chp->flags & RTMUX_FLG_CHF_UNBLOCK) &&
            !(err & _FORCE_NO_UNBLOCK) &&
            ((!chp->process) ||
             !(chp->process->flags &
               (RTMUX_FLG_PROC_TERMING | RTMUX_FLG_PROC_DESTROYALL))) &&
            (thp->state == STATE_REPLY);

#if CONFIG_PROCESSORS_MAX > 1 && defined(CONFIG_SMP_MSGOPT)
        if (!wants_unblock && force_ready_deferred(thp, chp, err, seq))
            return 0;
#endif

        if (wants_unblock) {
            int rcvid, mark;

            if (TYPE_MASK(thp->type) == TYPE_VTHREAD) {
                rcvid = (int) ((((vthread_t *) thp)->un.remote.vtid << 16) |
                               cop->scoid);
            } else if (cop->flags & COF_NETCON) {
                rcvid = (int) ((thp->args.ms.coid << 16) | 0xffff);
            } else {
                rcvid = (int) ((thp->tid << 16) | cop->scoid);
            }
            _TRACE_COMM_EMIT_SNOTIFICATION_UN(
                cop, cop->scoid | RTMUX_SIDE_CHANNEL, thp->priority);
            inject_unblock_force_window(thp);
            mark = force_ready_unblock_mark(thp, chp, cop, gen, err, seq);

            /* A claimer gets err, KILL_SELF included. */
            if (mark == UNBLOCK_HANDED_OVER)
                return 0;
            if (mark == UNBLOCK_EXCHANGE_OVER) {
                force_ready_kill_self(thp, err);
                goto success;
            }
            if (mark == UNBLOCK_QUEUE_NOW) {
                /* Per-CPU SOUL_CRITICAL override for the alloc (see lock.h). */
                unsigned cpu = get_cpunum();
                int rc;

                pcpu_array[cpu].pc_soul_alloc_override = SOUL_OVERRIDE_CRITICAL;

                /* The notification carries the request's gen to the server
                 * (msg_unblock_received); after an earlier reply it names an
                 * answered request, taken as a stale unblock.
                 */
                pcpu_array[cpu].pc_unblock_gen = gen;
                rc = notification_deliver(
                    chp, thp->priority, _NOTIFICATION_CODE_UNBLOCK,
                    (uintptr_t) rcvid, cop->scoid | RTMUX_SIDE_CHANNEL, 0,
                    NULL);
                pcpu_array[cpu].pc_unblock_gen = 0;
                pcpu_array[cpu].pc_soul_alloc_override = SOUL_OVERRIDE_NONE;

                /* Undeliverable: unblock the client as if the server had
                 * handled it, if it still waits for this request.
                 */
                if (rc != EOK) {
                    if (!force_ready_unblock_unmark(thp, chp, cop, gen, seq)) {
                        force_ready_kill_self(thp, err);
                        goto success;
                    }
                    err |= _FORCE_SET_ERROR;
                }
            }
            force_ready_kill_self(thp, err);
            /* UNBLOCK_REQ was published, or taken back, under the lock. */
            if ((err & _FORCE_SET_ERROR) == 0)
                return 0;
        }

#if CONFIG_PROCESSORS_MAX > 1 && defined(CONFIG_SMP_MSGOPT)
        /* Decide "abort now" vs "defer to the claimer" under the channel lock,
         * before any destructive step: a replier claims thp under this lock
         * after checking STATE_REPLY, so the lock-free test above can lose.
         * Acting on it would leave thp queued in STATE_REPLY with blocked_on
         * NULL and a stale MSG_FORCE_RDY that nothing wakes. Unlinking and
         * clearing blocked_on in one locked window makes a later claimer back
         * off with ESRCH.
         */
        if (fr_chp) {
            /* A sender is on reply_queue only once WAIT_PENDING is clear. */
            while (thp->internal_flags & RTMUX_ITF_WAIT_PENDING)
                __asm__ volatile("" ::: "memory");
            cpu_smp_mb();
            kspinlock_lock(&fr_chp->lock);

            /* The exchange may have completed and thp be in its next request
             * (req_gen). A remote send keeps its gen, so a named wait checks
             * its count too.
             */
            if ((thp->state != STATE_REPLY && thp->state != STATE_NET_REPLY) ||
                thp->blocked_on != cop || thp->req_gen != gen ||
                (seq && thread_wake_seq(thp) != *seq)) {
                kspinlock_unlock(&fr_chp->lock);
                goto success;
            }
            if (thp->internal_flags & RTMUX_ITF_MSG_DELIVERY) {
                force_ready_msgxfer(thp, err);
                kspinlock_unlock(&fr_chp->lock);
                return 0;
            }
            LINKPRIL_REM(thp);
            thp->blocked_on = NULL; /* == cop, checked above under the lock */
            IPC_BLK(thp);
            kspinlock_unlock(&fr_chp->lock);
            unlinked = true;
        } else {
            /* No channel lock: claim by CAS of blocked_on from cop to NULL, so
             * a second force_ready does not drop the link and ready it again.
             */
            void *expected = cop;

            if (!__atomic_compare_exchange_n(&thp->blocked_on, &expected, NULL,
                                             false, __ATOMIC_ACQ_REL,
                                             __ATOMIC_ACQUIRE))
                goto success;
            IPC_BLK(thp);
        }
#endif
        if (thp->args.ms.server) {
            /* The server's next receive clears its client link, then the
             * client's args.ms.server, as two stores; an abort between them
             * sees a NULL or later client, which is not corruption. The
             * server's link is cleared only if it still names thp (CAS).
             */
            thread_t *srv = thp->args.ms.server;

            /* The server's loan ends here. Its priority and chain are settled
             * in thread context: this runs under caller locks where the PI lock
             * and chain walk are not allowed.
             */
            inject_in_departure(1);
            if (thread_client_departed(srv, thp))
                thread_prio_defer_settle(srv);
            inject_in_departure(0);
            thp->args.ms.server = NULL;
        }

        /* Clear blocked_on before the last-link drop can free cop: later
         * readers (ksys_msg_readv &c.) dereference it outside connobj_rcu. The
         * fall-through below uses fr_chp, not blocked_on.
         */
        if (thp->blocked_on == cop) {
            thp->blocked_on = NULL;
            IPC_BLK(thp);
        }
        if (connect_links_drop(cop)) {
            connect_detach(cop, thp->priority);
        }
    }

        /* Fall Through */

    case STATE_RECEIVE:

        /* Wait out an in-flight LINKPRIL_BEG / LINKPRIL_REM transition before
         * observing the receive queue.
         */
        while (thp->internal_flags & RTMUX_ITF_WAIT_PENDING)
            __asm__ volatile("" ::: "memory");
        cpu_smp_mb();

        /* Direct entry: blocked_on is the channel (set after the receive
         * block). A REPLY fall-through already set fr_chp.
         */
        if (!fr_chp && !from_reply) {
            /* The state was read lock-free; thp may now be a client with
             * blocked_on a connect_t. Recheck state and type before locking
             * blocked_on as a channel.
             */
            void *bo = __atomic_load_n(&thp->blocked_on, __ATOMIC_ACQUIRE);

            /* A claimed receiver stays queued while the claim stands. */
            CRASHCHECK(owned && (thp->state != STATE_RECEIVE || !bo));
            if (thp->state != STATE_RECEIVE)
                goto success;
            if (bo && TYPE_MASK(((channel_t *) bo)->type) != TYPE_CHANNEL)
                goto success;

            /* A deliverer clears blocked_on under the channel lock as it
             * unlinks the receiver, and readies it later: the wait is its to
             * end.
             */
            if (!bo)
                goto success;
            fr_chp = (channel_t *) bo;
        }

        /* fr_chp == NULL exactly means the queue's channel is gone
         * (cop->channel and remote_ipc.chp are nulled on destroy) and freed
         * after its grace period. A sender that linked after the reply drain
         * may have thp->prev pointing into it, so LINKPRIL_REM would write
         * through a stale pointer; the links are abandoned instead. Such a
         * sender is woken only by its own teardown or timeout: a liveness
         * window, not a safety one.
         */
        if (unlinked) {
            /* The STATE_REPLY arm unlinked thp under fr_chp->lock already. */
        } else if (fr_chp) {
            if (!from_reply)
                inject_force_ready_stall(thp);
            kspinlock_lock(&fr_chp->lock);

            /* A receiver woken and receiving on fr_chp again differs only in
             * its wake count.
             */
            if (!from_reply &&
                (thp->state != STATE_RECEIVE || thp->blocked_on != fr_chp ||
                 (seq && thread_wake_seq(thp) != *seq))) {
                /* Moved on between the lock-free checks and the lock. */
                kspinlock_unlock(&fr_chp->lock);
                goto success;
            }

            /* A sender claims this receiver under fr_chp->lock; a claimed
             * thread is the claimer's to unlink. The claimer giving it up takes
             * the claim back here.
             */
            if (owned && !from_reply)
                err = force_ready_take_claim(thp, err);
#if CONFIG_PROCESSORS_MAX > 1 && defined(CONFIG_SMP_MSGOPT)
            else if (thp->internal_flags & RTMUX_ITF_MSG_DELIVERY) {
                force_ready_msgxfer(thp, err);
                kspinlock_unlock(&fr_chp->lock);
                return 0;
            }
#endif

            /* Still a receiver on fr_chp, so still queued: a deliverer would
             * have cleared blocked_on under this lock. Readying it twice would
             * queue it for two harts.
             */
            LINKPRIL_REM(thp);
            if (!from_reply)
                RECEIVER_TAKEN(thp);
            kspinlock_unlock(&fr_chp->lock);
        } else {
            /* Null the dangling links: exit.c teardown reads prev.pril as a
             * "still linked" flag (the unions clear the pril view too).
             */
            thp->next.thread = NULL;
            thp->prev.thread = NULL;
        }

        /* Only now is thp ours to abort: every early return above defers to a
         * claimer that still needs the notification flag and restart intact.
         */
        ITF_CLR(thp, RTMUX_ITF_RCVNOTIFICATION);
        thp->restart = NULL; /* Abort any restart on a message pass */
        break;

    case STATE_NET_SEND:
    case STATE_SEND: {
        connect_t *cop;
        channel_t *schp;

        /* Spin before reading blocked_on: a sender is queued in STATE_SEND
         * before block() restores blocked_on, and a transient NULL would skip
         * the unlink and ready a still-queued thread.
         */
        while (thp->internal_flags & RTMUX_ITF_WAIT_PENDING)
            __asm__ volatile("" ::: "memory");
        cpu_smp_mb();
        cop = __atomic_load_n(&thp->blocked_on, __ATOMIC_ACQUIRE);

        /* The send may be answered and thp in another wait (not a send). */
        if (cop && TYPE_MASK(cop->type) != TYPE_CONNECTION) {
            CRASHCHECK(owned);
            goto success;
        }

        /* cop->channel is nulled only after the destroy drain force-readied
         * every queued sender, so a NULL channel means thp is on no send_queue.
         * Keep that drain-before-null order. Read the channel once: the lock
         * taken must be the one released.
         */
        schp = cop ? __atomic_load_n(&cop->channel, __ATOMIC_ACQUIRE) : NULL;
        if (!schp) {
            /* No channel lock: claim by CAS of blocked_on from cop to NULL, so
             * two harts draining one connection do not both ready the sender.
             */
            void *expected = cop;

#if CONFIG_PROCESSORS_MAX > 1 && defined(CONFIG_SMP_MSGOPT)
            if (!owned && force_ready_deferred(thp, NULL, err, seq))
                return 0;
#endif

            /* A claimed sender is still queued, so its channel is live. */
            CRASHCHECK(owned);
            if (!cop ||
                (thp->state != STATE_SEND && thp->state != STATE_NET_SEND) ||
                !__atomic_compare_exchange_n(&thp->blocked_on, &expected, NULL,
                                             false, __ATOMIC_ACQ_REL,
                                             __ATOMIC_ACQUIRE))
                goto success;
            IPC_BLK(thp);
            atomic_clr(&thp->flags, RTMUX_FLG_THR_BUFF_MSG);
            if (connect_links_drop(cop))
                connect_detach(cop, thp->priority);
            break;
        }
        kspinlock_lock(&schp->lock);

        /* A named wait ends only that send. */
        if (seq && thread_wake_seq(thp) != *seq) {
            kspinlock_unlock(&schp->lock);
            goto success;
        }

        /* A receiver moves a sender to reply_queue and flips its state under
         * this lock; the reply then drops the link. Check before the claim
         * test: a claim on a moved-on thread is another exchange's.
         */
        if ((thp->state != STATE_SEND && thp->state != STATE_NET_SEND) ||
            thp->blocked_on != cop) {
            /* A send moved to the reply queue is still the wait this wake was
             * for: end the reply wait instead.
             */
            bool virtual_thread = TYPE_MASK(thp->type) == TYPE_VTHREAD;
            bool replying =
                (thp->state == STATE_REPLY || thp->state == STATE_NET_REPLY) &&
                thp->blocked_on == cop &&
                (virtual_thread || thread_wake_seq(thp) == wait_seq);

            CRASHCHECK(owned);
            kspinlock_unlock(&schp->lock);
            if (replying) {
                /* Bind to the wake count: once unlocked, the reply can come and
                 * thp send again. A kill is not bound to one wait.
                 */
                if (!virtual_thread && !(err & _FORCE_KILL_SELF)) {
                    retry_seq = wait_seq;
                    seq = &retry_seq;
                }
                goto reread_state;
            }
            goto success;
        }

        /* A receiver's claim gets the wake; a claimer giving up retakes it. */
        if (owned)
            err = force_ready_take_claim(thp, err);
#if CONFIG_PROCESSORS_MAX > 1 && defined(CONFIG_SMP_MSGOPT)
        else if (thp->internal_flags & RTMUX_ITF_MSG_DELIVERY) {
            force_ready_msgxfer(thp, err);
            kspinlock_unlock(&schp->lock);
            return 0;
        }
#endif
        channel_send_rem_locked(schp, thp);

        /* Unlink and claim in one window: a second force_ready backs off. Also
         * clears the back-reference before cop may be freed.
         */
        thp->blocked_on = NULL; /* == cop, checked above under the lock */
        IPC_BLK(thp);
        atomic_clr(&thp->flags, RTMUX_FLG_THR_BUFF_MSG); /* see the top */
        kspinlock_unlock(&schp->lock);

        if (connect_links_drop(cop)) {
            connect_detach(cop, thp->priority);
        }
        break;
    }

    case STATE_MUTEX:
    case STATE_CONDVAR:
    case STATE_SEM:
        CRASHCHECK(TYPE_MASK(thp->type) != TYPE_THREAD);

        /* See RTMUX_ITF_WAIT_PENDING in macros.h; the fence pairs with the
         * writer's fence before the flag clear.
         */
        while (thp->internal_flags & RTMUX_ITF_WAIT_PENDING)
            __asm__ volatile("" ::: "memory");
        cpu_smp_mb();

        /* The waiter can be woken and move on before the chain is locked. A
         * one-shot interrupt belongs only to the wait it observed.
         */
        inject_force_ready_stall(thp);
        if (!sync_chain_force_ready(thp, seq)) {
            if (!(err & _FORCE_KILL_SELF))
                goto success;

            /* KILLSELF is persistent and runs first at special return. A
             * still-blocked waiter with an empty key belongs to its waker. If
             * it moved to another wait, claim that wait instead.
             */
            atomic_or(&thp->flags, RTMUX_FLG_THR_KILLSELF);
            unsigned state = __atomic_load_n(&thp->state, __ATOMIC_ACQUIRE);
            if ((state == STATE_MUTEX || state == STATE_SEM ||
                 state == STATE_CONDVAR) &&
                !atomic_load_explicit(&thp->sync_wait_key,
                                      memory_order_acquire))
                return 0;
            goto reread_state;
        }
        break;

    case STATE_WAITTHREAD:
    case STATE_JOIN: {
        thread_t *target;
        process_t *prp;
        unsigned state;
        bool lost = false, moved = false;

        while (thp->internal_flags & RTMUX_ITF_WAIT_PENDING)
            __asm__ volatile("" ::: "memory");
        cpu_smp_mb();

        /* Link before count and state: a later wait's link is set after the
         * wake that moved the count. The state is reread, since the count can
         * move first; a link seen with a join state still on is a thread's.
         */
        target = __atomic_load_n(&thp->blocked_on, __ATOMIC_ACQUIRE);
        state = __atomic_load_n(&thp->state, __ATOMIC_ACQUIRE);
        if (thread_wake_seq(thp) != wait_seq ||
            (state != STATE_JOIN && state != STATE_WAITTHREAD)) {
            moved = lost = true;
        } else if (target) {
            prp = target->process;
            inject_force_join_window(thp);
            if (prp)
                kspinlock_lock(&prp->vec_slock);

            /* wait_seq and the state were read before this lock, and the wait
             * may be over: readying from that stale view could requeue a dying
             * thread. Any wake moves the count, so a moved count means the wait
             * is not ours: a named wait stops, any other looks again.
             *
             * Only whoever takes the link under this lock readies the thread
             * (thread_specret, thread_destroy, thread_detach, or this call). A
             * waker readies after dropping the lock, so the thread may still
             * read as waiting here.
             */
            moved = thread_wake_seq(thp) != wait_seq;
            lost = moved || target->join != thp;
            if (!lost) {
                if (thp->state == STATE_WAITTHREAD)
                    atomic_or(&target->flags,
                              (RTMUX_FLG_THR_KILLSELF | RTMUX_FLG_THR_ONLYME));
                target->join = NULL;
            }
            if (prp)
                kspinlock_unlock(&prp->vec_slock);
        }
        if (moved && !seq)
            goto reread_state;
        if (lost)
            goto success;
        break;
    }

    /* Lockless waits: claim the wait the state names, or leave it to the waker
     * that claimed it (thread_wake_claim), which readies the thread. A named
     * wait ends only that one; any other caller leaves the thread only while
     * the state still reads as seen and that wait is closed
     * (thread_wake_taken), else it looks again.
     */
    case STATE_NANOSLEEP:
        if (thread_wake_claim_blocked(thp, wait_seq, STATE_NANOSLEEP,
                                      THREAD_WAIT_SLEEP))
            break;
        goto claim_lost;

    case STATE_INTR:
        if (thread_wake_claim_blocked(thp, wait_seq, STATE_INTR,
                                      THREAD_WAIT_INTR) ||
            thread_wake_claim_blocked(thp, wait_seq, STATE_INTR,
                                      THREAD_WAIT_COPIER))
            break;
        /* fall through */
    case STATE_SIGSUSPEND:
    case STATE_SIGWAITINFO: /* no path opens a wait of these two states */
    claim_lost:
        if (seq || (__atomic_load_n(&thp->state, __ATOMIC_ACQUIRE) == seen &&
                    thread_wake_taken(thp, wait_seq)))
            goto success;
        goto reread_state;

    default:
        crash();
    }

    if (thp->state != STATE_READY && thp->state != STATE_RUNNING) {
        /* A forced wake completes a remote ChannelDestroy wait in place of
         * MsgError. Resume the drain with the original channel argument.
         */
        if (from_reply && TYPE_MASK(thp->type) == TYPE_THREAD &&
            _TRACE_GETSYSCALL(thp->syscall) == __KSYS_CHANNEL_DESTROY) {
            KCALL_RESTART(thp);
        } else {
            if ((err & _FORCE_LOCAL_TIMEOUT) &&
                (thp->state == STATE_SEND || thp->state == STATE_REPLY))
                send_timeout_completed(thp);
            kcall_err(thp, (int) (err & ~_FORCE_BITS));
        }
        if (TYPE_MASK(thp->type) == TYPE_VTHREAD) {
            CRASHCHECK(thp->state != STATE_SEND && thp->state != STATE_REPLY);
            thp->state = STATE_STOPPED;
            snap_time(&thp->timestamp_last_block, 0);

            _TRACE_TH_EMIT_STATE(thp, STOPPED);
#if CONFIG_PROCESSORS_MAX > 1 && defined(CONFIG_SMP_MSGOPT)
            channel_t *service = remote_ipc.chp;
            if (!(thp->internal_flags & RTMUX_ITF_NET_UNBLOCK) && service) {
                /* Tell the remote IPC service to release the client. */
                _TRACE_COMM_EMIT_SNOTIFICATION_QUN((-1), thp->priority);
                notification_deliver(service, thp->priority,
                                     _NOTIFICATION_CODE_NET_UNBLOCK,
                                     thp->un.remote.vtid, -1, 0, NULL);
            }
#endif
        } else {
            force_ready_post_cancel(thp, err);
            ready(thp);
        }
    }

success:
    if (err & _FORCE_RETIRE_VTHREAD)
        vthread_retire(thp);
    return 1;
}

/* Note a kill or cancel posted to a thread this hart just put into a wait, for
 * kernel_exit to deliver (thread_block_recheck has the protocol).
 *
 * Called under a dispatch lock once thp is no longer this hart's current thread
 * (after the switch, or from unready() for a caller preempted in its kernel
 * call). thp cannot be freed yet: its reaper waits for a quiescent state this
 * hart reports only at its next switch; the pin extends that to the delivery.
 * The fence orders the displacement before the reads, against the requester's
 * fence after it publishes. One thread is noted per kernel pass; a second note
 * is dropped.
 */
static inline void block_recheck_arm(thread_t *thp)
{
    struct pcpu *pc = &pcpu_array[get_cpunum()];
    uint32_t wake_seq;

    cpu_smp_mb();
    if (!(thp->flags & RTMUX_FLG_THR_KILLSELF) &&
        !(thp->internal_flags & RTMUX_ITF_CANCEL_POSTED))
        return;
    wake_seq = thread_wake_seq(thp);
    switch (thp->state) {
    case STATE_RUNNING:
    case STATE_READY:
    case STATE_DEAD:
    case STATE_STOPPED:
    case STATE_STACK:
    case STATE_WAITPAGE:
        /* Not waiting for an event (a pin would hold up an exiting thread's
         * reap; roottask readies WAITPAGE/STACK whatever is pending).
         */
        return;
    default:
        break;
    }
    if (!pc->pc_block_recheck && tthread_pin(thp) == EOK) {
        pc->pc_block_recheck_seq = wake_seq;
        pc->pc_block_recheck = thp;
    }
}

/* Deliver a captured past-deadline timeout once thp is no longer current. A
 * thread inside a WAIT_PENDING transition keeps it for its own drain:
 * force_ready would spin on that bit here.
 */
static inline void block_timeout_drain(const thread_t *thp)
{
    if (!(thp->internal_flags & RTMUX_ITF_WAIT_PENDING))
        timeout_deferred_fire();
}

/* Put a thread select_thread took for this hart, which will not run now, back
 * at the head of its list. Caller holds the local dispatch lock.
 */
static void dispatch_requeue_head(thread_t *thp)
{
    kdispatch_t *dpp = LOCAL_DPP;

    /* Stolen reads RUNNING, local reads READY; any other state is an unready()
     * since the steal, and not ours to queue.
     */
    if (thp->state != STATE_RUNNING && thp->state != STATE_READY)
        return;
    thp->dpp = dpp;
    thread_publish_ready(thp);
    DISPATCH_LINK_BEG(dpp, thp->priority, thp);
    DISPATCH_SET(dpp, thp);
}

/* End ist's published wait on a pending interrupt: return the mark's bits if
 * this call claimed the wait, else 0 (the claim holder readies ist and the mark
 * stays). A remote delivery that takes back its mark to claim the wait
 * (interrupt_ist_claim) marks again at once on losing, so the take waits.
 */
static unsigned block_take_pending(thread_t *ist)
{
    unsigned mark;

    if (!(__atomic_load_n(&ist->flags, __ATOMIC_ACQUIRE) &
          RTMUX_FLG_THR_INTR_PENDING))
        return 0;
    inject_take_race(ist, TAKE_RACE_SEEN);
    if (!thread_wake_claim(ist, thread_wake_seq(ist), THREAD_WAIT_INTR))
        return 0;
    inject_take_race(ist, TAKE_RACE_CLAIMED);
    while (!(mark = intr_take_pending(ist)))
        inject_take_race(ist, TAKE_RACE_RETRY);
    return mark;
}

/* An interrupt reached the IST before the switch away from it: keep running.
 * Called with the local dispatch lock held, the IST still active; drops it.
 */
static void block_interrupt_arrived(thread_t *ist, unsigned mark)
{
    /* A kill may still land first at kernel_exit (RTMUX_ITF_INTR_WOKEN). */
    intr_note_woken(ist, mark & RTMUX_FLG_THR_INTR_PROCESS);
    /* The published STATE_INTR wait ends here. */
    thread_note_wakeup(ist);
    ist->state = STATE_RUNNING;
    CRITICAL_MARK_THREAD(ist);
    _TRACE_TH_EMIT_STATE(ist, RUNNING);
    SCHED_UNLOCK_LOCAL();
    if (ist->timeout_flags)
        timeout_stop(ist);
}

/* Still READY or RUNNING at the switch: it has not waited, so no charge. */
static inline bool ss_preempted(const thread_t *thp)
{
    return thp->state == STATE_READY || thp->state == STATE_RUNNING;
}

static void block_current(bool interrupt_wait)
{
    thread_t *act = get_active_thread(get_cpunum()), *thp = act;
    unsigned mark;

    chk_dispatch(0);

    /* A past deadline is captured and delivered after the switch: woken now,
     * act would be queued while still current here.
     */
    if (act->timeout_flags & RTMUX_FLG_TIMEOUT_MASK) {
        timeout_start_deferred(act);
    }

    if (interrupt_wait)
        inject_intr_before_switch(act);
    SCHED_LOCK_LOCAL();

    /* The PLIC handler only sets PENDING while the IST is still active here.
     * Check under the dispatch lock (local IRQs masked).
     */
    if (interrupt_wait && (mark = block_take_pending(act))) {
        block_interrupt_arrived(act, mark);
        return;
    }

    FIND_HIGHEST(act);

    /* select_thread's steal phase drops the lock and the interrupt mask, so
     * look again now that the lock is held through the switch: an IST displaced
     * with PENDING set would sleep with its source masked forever.
     */
    if (interrupt_wait) {
        inject_intr_after_select(thp, act);
        if ((mark = block_take_pending(thp))) {
            /* The IST keeps the hart; the picked thread goes back to the head
             * (kernel_exit switches if it outranks the IST).
             */
            if (act) {
                dispatch_requeue_head(act);
                intrevent_preemption(act->priority);
#if CONFIG_PROCESSORS_MAX > 1
                kick_idle_hart(act);
#endif
            }
            block_interrupt_arrived(thp, mark);
            return;
        }
    }

    if (!act) {
        /* Nothing runnable: clear the active slot so __kcall goes through
         * kernel_exit to cpu_idle.
         */
        unsigned cpu = get_cpunum();
        /* bill before reporting the quiescent state */
        sched_account_switch(NULL);

        if (!ss_preempted(thp))
            SS_STOP_RUNNING_LOCKED(thp);
        rcu_sched_quiescent();
        set_active_thread(cpu, NULL);
#if CONFIG_PROCESSORS_MAX > 1
        switched_away(thp);
#endif
        block_recheck_arm(thp);
        SCHED_UNLOCK_LOCAL();
        return;
    }

    if (IS_SCHED_RR(thp)) {
        if ((thp == act) || (thp->priority < act->priority)) {
            /* preempt */
            RR_ADD_PREEMPT_TICK(thp);
        }
    }

    /* Before mark_running: after it a peer may ready thp, which may run and
     * queue a send whose blocked_on is not ours to clear.
     */
    switch (thp->state) {
    case STATE_STOPPED:
    case STATE_WAITPAGE:
    case STATE_STACK:
        break;
    default:
        thp->blocked_on = NULL;
        IPC_BLK(thp);
    }

    /* Charge the activation while thp is still current here (after the switch
     * it may run elsewhere). Bill thp's stretch first, since the charge reads
     * consumed; mark_running then bills only the time since.
     */
    if (thp != act && IS_SCHED_SS(thp)) {
        sched_account_switch(thp);
        if (!ss_preempted(thp))
            SS_STOP_RUNNING_LOCKED(thp);
    }

    mark_running(act);
    if (thp != act)
        block_recheck_arm(thp);

    chk_dispatch(1);
    SCHED_UNLOCK_LOCAL();
}

void rdecl block(void)
{
    thread_t *act = get_active_thread(get_cpunum());

    block_current(false);
    block_timeout_drain(act);
}

void block_interrupt_wait(void)
{
    thread_t *act = get_active_thread(get_cpunum());

    block_current(true);
    block_timeout_drain(act);
}

/* Turnstile-style block: as block(), but releases the LOCK_CLASS_TURNSTILE
 * chain lock to_release only once pc_curthread here no longer names the waiter,
 * so a peer taking that lock may ready(waiter) without a double dispatch entry
 * (see the sync/wait.c header).
 *
 * TURNSTILE ranks below SCHED, so taking SCHED while holding to_release is
 * ascending; the out-of-LIFO release is permitted by lock_debug.
 */
static void rdecl block_release(int newstate, kspinlock_t *to_release)
{
    thread_t *act = get_active_thread(get_cpunum()), *thp = act;
    bool held; /* by the debug-inject window */

    chk_dispatch(0);

    inject_block_stall(thp);
    SCHED_LOCK_LOCAL();
    thp->state = (uint8_t) newstate;
    _TRACE_TH_EMIT_ANY_STATE(thp, (unsigned) newstate);
    if (act->timeout_flags & (1U << newstate)) {
        /* Arm outside SCHED; fire a past deadline only after to_release. */
        SCHED_UNLOCK_LOCAL();
        timeout_start_deferred(act);
        SCHED_LOCK_LOCAL();
    }

    FIND_HIGHEST(act);

    if (!act) {
        unsigned cpu = get_cpunum();
        /* bill before reporting the quiescent state */
        sched_account_switch(NULL);
        SS_STOP_RUNNING_LOCKED(thp);
        rcu_sched_quiescent();
        set_active_thread(cpu, NULL);
#if CONFIG_PROCESSORS_MAX > 1
        switched_away(thp);
#endif
        block_recheck_arm(thp);

        kspinlock_unlock(to_release);
        SCHED_UNLOCK_LOCAL();
        timeout_deferred_fire();
        return;
    }

    if (IS_SCHED_RR(thp)) {
        if ((thp == act) || (thp->priority < act->priority)) {
            RR_ADD_PREEMPT_TICK(thp);
        }
    }

    /* Charge before mark_running's quiescent state, after which a remote
     * sched_ss_cleanup() may free the schedinfo. Bill first, as in
     * block_current(). The chain lock keeps peers from waking thp meanwhile.
     */
    if (thp != act && IS_SCHED_SS(thp)) {
        sched_account_switch(thp);
        SS_STOP_RUNNING_LOCKED(thp);
    }

    mark_running(act);
    if (thp != act)
        block_recheck_arm(thp);

    /* Before to_release goes, as in block_current(). */
    switch (newstate) {
    case STATE_STOPPED:
    case STATE_WAITPAGE:
    case STATE_STACK:
        break;
    default:
        thp->blocked_on = NULL;
        IPC_BLK(thp);
    }

    /* pc_curthread != thp now. lock_debug matches out-of-LIFO releases by
     * (class, instance).
     */
    kspinlock_unlock(to_release);
    held = inject_block_release_window(thp);

    chk_dispatch(1);
    SCHED_UNLOCK_LOCAL();

    /* force_ready may re-take the chain lock now. */
    timeout_deferred_fire();
    if (held)
        inject_block_release_done();
}

/* Turnstile-style unready for the waiter's self-block (thp must be this hart's
 * active thread): see block_release(). Cross-CPU callers use unready().
 */
void rdecl unready_release(thread_t *thp, int newstate, kspinlock_t *to_release)
{
    chk_thread(thp);

    if (thp != get_active_thread(get_cpunum())) {
        kprintf("FATAL: unready_release non-active thp=%p active=%p\n",
                (void *) thp, (void *) get_active_thread(get_cpunum()));
        crash();
    }

    block_release(newstate, to_release);
}

#if CONFIG_PROCESSORS_MAX > 1
/* Tell hart cpu (if any) that a thread boosted to prio may outrank what it
 * runs: an IPI for another hart, a reschedule at kernel_exit for this one.
 */
static void reprio_tell_hart(int cpu, thread_t *act, unsigned prio)
{
    if (cpu < 0)
        return;
    if ((unsigned) cpu != get_cpunum()) {
        if (cpu_online((unsigned) cpu))
            SENDIPI((unsigned) cpu, IPI_RESCHED);
    } else if (act && prio > act->priority) {
        atomic_fetch_or_explicit(&act->async_flags, RTMUX_ATF_SMP_RESCHED,
                                 memory_order_release);
    }
}

/* thp, boosted to prio, is queued on dpp, whose lock is held. Tell the queue's
 * hart, the hart select_cpu() names (any picker steals what outranks its
 * thread) and an idle hart. act is this hart's active thread.
 */
static void reprio_tell_boost(kdispatch_t *dpp,
                              thread_t *thp,
                              thread_t *act,
                              unsigned prio)
{
    int owner = dpp_owner_cpu(dpp);
    int best = select_cpu(thp);

    reprio_tell_hart(owner, act, prio);
    if (best != owner)
        reprio_tell_hart(best, act, prio);
    kick_idle_hart(thp);
}
#endif

/* The priority to queue thp at, read once thp is published READY on the queue
 * whose lock is held: a priority change that found thp still waiting may have
 * stored a new one since the caller read it (reprio_missed_wake orders the
 * two). A wakeup that queued thp at a priority read before its READY left it on
 * the list of the old one, with the new one in force.
 */
static inline unsigned ready_queue_prio(const thread_t *thp)
{
    cpu_smp_mb();
    return __atomic_load_n(&thp->priority, __ATOMIC_RELAXED);
}

/* Queue a thread ready_default is making runnable at the tail, or, for a
 * round-robin client whose msg_sendvnc just completed, at the head (it runs in
 * the cache the server left). The RR tick budget bounds head insertion, so
 * same-priority peers are not starved; FIFO and sporadic threads have no such
 * budget and always go to the tail.
 */
static inline void ready_enqueue_client(kdispatch_t *dpp,
                                        thread_t *thp,
                                        unsigned prio,
                                        bool was_sendvnc)
{
    if (was_sendvnc && IS_SCHED_RR(thp)) {
        RR_ADD_PREEMPT_TICK(thp);
        if (RR_GET_TICKS(thp) < RR_MAXTICKS) {
            DISPATCH_LINK_BEG(dpp, prio, thp);
            return;
        }
    }
    RR_RESET_TICK(thp);
    DISPATCH_LINK_END(dpp, prio, thp);
}

#if CONFIG_PROCESSORS_MAX > 1
/* Make thp READY on another hart's queue. Called with no dispatch lock held, so
 * two are never nested. With kick, an idle hart is woken when target is busy (a
 * busy hart picks only from its own queue and may outrank thp).
 */
static void ready_on_hart(thread_t *thp,
                          unsigned target,
                          uint8_t prio,
                          bool was_sendvnc,
                          bool kick)
{
    kdispatch_t *target_dpp = pcpu_array[target].pc_dispatch;

    unsigned qprio;

    SCHED_LOCK(target_dpp);
    thp->dpp = target_dpp;
    thread_publish_ready(thp);
    inject_ready_link_stall(thp);
    _TRACE_TH_EMIT_STATE(thp, READY);
    qprio = ready_queue_prio(thp);
    ready_enqueue_client(target_dpp, thp, qprio, was_sendvnc);
    DISPATCH_SET(target_dpp, thp);
    SENDIPI(target, IPI_RESCHED);

    /* A hart not yet joined shows its idle thread but counts as busy. A thread
     * raised since the caller looked may now outrank what another hart runs.
     */
    if (qprio > prio)
        reprio_tell_boost(target_dpp, thp, get_active_thread(get_cpunum()),
                          qprio);
    else if (kick &&
             (!cpu_online(target) ||
              get_active_thread(target) != pcpu_array[target].pc_idle_thp))
        kick_idle_hart(thp);
    SCHED_UNLOCK(target_dpp);
}

/* The lowest hart thp may run on when its runmask bans this one, else -1 (a
 * thread queued on a banned hart is never picked).
 */
static int banned_here_target(const thread_t *thp)
{
    unsigned legal = (unsigned) (~thp->runmask & LEGAL_CPU_BITMASK);
    unsigned target = 0;

    if (!(thp->runmask & (1u << get_cpunum())) || !legal)
        return -1;
    while (!(legal & (1u << target)))
        target++;
    return (int) target;
}
#endif

#if CONFIG_PROCESSORS_MAX > 1
/* How long (us) ready() waits for a thread's hart to switch away before queuing
 * it anyway. The pickers never take a thread still current elsewhere
 * (thread_current_elsewhere), so the bound only trades a late dispatch for a
 * waker that cannot spin forever.
 */
#define READY_SWITCH_WAIT_US 100

/* Wait until thp is no longer current on another hart.
 *
 * Returns false when thp needs no wakeup (current there and runnable).
 *
 * A waker can claim a wait between its publication and the hart's switch away;
 * queued then, a third hart could pick thp while its own still runs block().
 * That hart only has to finish block(), whose locks no ready() caller holds;
 * the bound covers a hart that is slow or waiting on this one.
 *
 * A waker on thp's own hart cannot wait; the pickers hold thp back instead. A
 * thread seen current and RUNNING or READY has no wait to end: every waker
 * reads the published wait state before claiming. thp->runcpu is set before thp
 * is current there.
 */
static bool ready_wait_switch_out(const thread_t *thp)
{
    unsigned self = get_cpunum();
    uint64_t end;

    if (TYPE_MASK(thp->type) != TYPE_THREAD ||
        !thread_current_elsewhere(thp, self))
        return true;
    end =
        r_time() + READY_SWITCH_WAIT_US * (qtimeptr->cycles_per_sec / 1000000);
    do {
        uint8_t state = __atomic_load_n(&thp->state, __ATOMIC_ACQUIRE);

        if (state == STATE_RUNNING || state == STATE_READY)
            return false;
        if (r_time() > end)
            return true;
        __asm__ volatile("" ::: "memory");
    } while (thread_current_elsewhere(thp, self));
    cpu_smp_mb(); /* the switch before anything ready() reads of thp */
    return true;
}
#endif

/* The thread each hart is parking for a pending stop (thread_stop_park). */
static thread_t *stop_parking[CONFIG_PROCESSORS_MAX];

/* Park thp, whose wait is ending, if its pending stop still stands; return
 * whether it was parked.
 *
 * Dekker handshake with thread_stop_clear(): this hart names thp in
 * stop_parking before rereading the stop and until STATE_STOPPED is stored; a
 * continue clears the stop before reading stop_parking and waits there. So
 * either we see the stop gone, or the continue sees thp stopped and readies it.
 * No lock can order them: the wake holds locks ranked above thread_stop_slock.
 *
 * Called under a dispatch lock (interrupts off), so the continue never waits on
 * a preempted hart. Nothing is locked or called while thp is named.
 */
static bool rdecl thread_stop_park(thread_t *thp)
{
    unsigned cpu = get_cpunum();
    bool stop;

    __atomic_store_n(&stop_parking[cpu], thp, __ATOMIC_RELAXED);
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    stop = (__atomic_load_n(&thp->flags, __ATOMIC_RELAXED) &
            (RTMUX_FLG_THR_TO_BE_STOPPED | RTMUX_FLG_THR_KILLSELF)) ==
           RTMUX_FLG_THR_TO_BE_STOPPED;
    if (stop) {
        inject_stop_park_stall(thp, false);
        thp->state = STATE_STOPPED;
        snap_time(&thp->timestamp_last_block, 0);
        inject_stop_park_stall(thp, true);
    }
    __atomic_store_n(&stop_parking[cpu], NULL, __ATOMIC_RELEASE);
    return stop;
}

/* Wait until no hart is parking thp, whose pending stop the caller took off. */
static void rdecl thread_stop_park_wait(const thread_t *thp)
{
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    for (unsigned cpu = 0; cpu < num_processors; cpu++)
        while (__atomic_load_n(&stop_parking[cpu], __ATOMIC_ACQUIRE) == thp)
            inject_note_stop_waited(thp);
}

/* Callers must not hold sched_slock; sync_wakeup drops sync_slock first per the
 * SCHED < SYNC rank order.
 */
static void rdecl ready_default(thread_t *thp)
{
    thread_t *act;
    kdispatch_t *dpp;
    uint8_t prio = thp->priority;
    int was_sendvnc = 0;

    inject_ready_stall(thp);

    /* A wake can run after the local thread publishes a wait and before
     * block_current switches it out. Enqueuing thp does not end that window.
     */
    chk_dispatch(0);
    chk_thread(thp);
    THR_EV(thp);
    sync_chains_assert_readied(thp);
#if CONFIG_PROCESSORS_MAX > 1
    if (!ready_wait_switch_out(thp))
        return;
#endif
    dispatch_owner_ready(thp,
                         __builtin_return_address(0)); /* before any lock */

    if (thp->timeout_flags) {
        /* A server-requested restart of the private timed send keeps its
         * original deadline. Stop the old sequence's fire before rearming.
         */
        unsigned arm =
            thp->timeout_flags & ~(unsigned) RTMUX_FLG_TIMEOUT_ACTIVE;
        timeout_stop(thp);
        if (thp->internal_flags & RTMUX_ITF_RESTART_TIMEOUT) {
            ktimer_t *tip = thp->timeout;
            int clock = (tip->flags & RTMUX_TI_TOD_BASED) ? CLOCK_REALTIME
                                                          : CLOCK_MONOTONIC;

            ITF_CLR(thp, RTMUX_ITF_RESTART_TIMEOUT);
            if (timer_past(clock, TIMER_ABSTIME, &tip->itime.nsec))
                arm |= RTMUX_FLG_TIMEOUT_IMMEDIATE;
            thp->timeout_flags = arm;
        }
    }

    if (thp->state == STATE_REPLY &&
        _TRACE_GETSYSCALL(thp->syscall) == __KSYS_MSG_SENDVNC) {
        was_sendvnc = 1;
    }

    /* No check of the active thread's spent sporadic budget here, on any
     * configuration: a ready() can come from inside the active thread's own
     * kernel call, under its locks and in a wait transition, where its drop
     * must not requeue it. resched_default applies it at kernel exit.
     */
    SCHED_LOCK_LOCAL();

    /* A duplicate ready (an unblock race lost after another CPU queued thp) is
     * a no-op: clearing link3_link would corrupt the ready list.
     */
    if (thp->state == STATE_READY) {
        SCHED_UNLOCK_LOCAL();
        return;
    }

    if ((thp->flags & RTMUX_FLG_THR_TO_BE_STOPPED) &&
        !(thp->flags & RTMUX_FLG_THR_KILLSELF) && thread_stop_park(thp)) {
        _TRACE_TH_EMIT_STATE(thp, STOPPED);
        chk_dispatch(0);
        SCHED_UNLOCK_LOCAL();
        return;
    }
    inject_note_stop_ready(thp);

    /* The wakeup is decided: end the wait (force_ready_wait). */
    thread_note_wakeup(thp);
    thp->link3_link.next = NULL;
    thp->link3_link.prev = NULL;

    act = get_active_thread(get_cpunum());
    inject_note_spent_wake(act); /* the case the comment above is about */

    if (!act) {
        SS_MARK_ACTIVATION(thp);

        /* Only idle harts steal, so a busy legal hart is handed thp. */
#if CONFIG_PROCESSORS_MAX > 1
        {
            int target = banned_here_target(thp);

            if (target >= 0) {
                SCHED_UNLOCK_LOCAL();
                ready_on_hart(thp, (unsigned) target, prio, was_sendvnc, true);
                return;
            }
        }
#endif
        /* No active thread on this CPU; its idle path can pick thp up. */
        dpp = pcpu_array[get_cpunum()].pc_dispatch;
        thp->dpp = dpp;
        thread_publish_ready(thp);
        _TRACE_TH_EMIT_STATE(thp, READY);
        {
            /* Read once: the macro uses its priority twice. */
            unsigned qprio = ready_queue_prio(thp);

            DISPATCH_LINK_END(dpp, qprio, thp);
        }
        DISPATCH_SET(dpp, thp);
#if CONFIG_PROCESSORS_MAX > 1
        kick_idle_hart(thp);
#endif
        SCHED_UNLOCK_LOCAL();
        return;
    }

    /* act->dpp is this CPU's; the cross-CPU branches below override it. */
    dpp = act->dpp;
    thp->dpp = dpp;

#if CONFIG_PROCESSORS_MAX > 1
    {
        int cpu;

        SS_MARK_ACTIVATION(thp);

        if ((cpu = banned_here_target(thp)) >= 0) {
            SCHED_UNLOCK_LOCAL();
            ready_on_hart(thp, (unsigned) cpu, prio, was_sendvnc, true);
            return;
        }

        if (STATE_LAZY_RESCHED(thp) && (prio <= act->priority) &&
            (thp->runmask & (1u << get_cpunum())) == 0) {
            /* Keep client and server on one core: the server usually blocks
             * right after readying the client.
             */
            unsigned qprio;

            thread_publish_ready(thp);
            _TRACE_TH_EMIT_STATE(thp, READY);
            qprio = ready_queue_prio(thp);
            ready_enqueue_client(dpp, thp, qprio, was_sendvnc);
            DISPATCH_SET(dpp, thp);
#if CONFIG_PROCESSORS_MAX > 1
            /* If the server keeps running, the client would starve here while
             * other harts idle: kick one idle hart to steal it. A client raised
             * since the look above may outrank act.
             */
            if (qprio > prio)
                reprio_tell_boost(dpp, thp, act, qprio);
            else
                kick_idle_hart(thp);
#endif
            SCHED_UNLOCK_LOCAL();
            return;
        }
        if ((cpu = select_cpu(thp)) >= 0) {
            if (cpu != get_cpunum()) {
                /* Drop the local lock first: never hold two (no ABBA). */
                SCHED_UNLOCK_LOCAL();
                ready_on_hart(thp, (unsigned) cpu, prio, was_sendvnc, false);
                return;
            }

            /* Target is this CPU: signal preemption so kernel_exit dispatches
             * the higher-priority thp at trap return.
             */
            if (prio > act->priority) {
                atomic_fetch_or_explicit(&act->async_flags,
                                         RTMUX_ATF_SMP_RESCHED,
                                         memory_order_release);
            }

            /* Replacing act inline is disabled ("0 &&"): displacing act
             * mid-kcall lets another CPU steal and run it concurrently, and
             * under WAIT_PENDING its links are the wait-list entry. thp is
             * queued and kernel_exit dispatches it.
             */
            if (0 && !(act->internal_flags & RTMUX_ITF_WAIT_PENDING)) {
                mark_running(thp);

                thp = act;

                /* Never queue the idle thread: its saved context restarts
                 * idle() from the top. cpu_idle's wfi loop owns it.
                 */
                if (act == pcpu_array[get_cpunum()].pc_idle_thp) {
                    /* No chk_dispatch(): idle is in neither list nor slot. */
                    SCHED_UNLOCK_LOCAL();
                    return;
                }
                RR_ADD_PREEMPT_TICK(act);
                act->state = STATE_READY;
                DISPATCH_LINK_BEG(dpp, act->priority, act);
                DISPATCH_SET(dpp, act);

                SS_STOP_RUNNING(act, 1);
                goto enqueue_done;
            }
        }
        thread_publish_ready(thp);

        /* The choice of hart above went by prio; a thread raised since is told
         * as a boost.
         */
        {
            unsigned qprio = ready_queue_prio(thp);

            ready_enqueue_client(dpp, thp, qprio, was_sendvnc);

            /* The bits and steal hint before the tell, as ready_on_hart does: a
             * hart its IPI sends to the queue must find thp there.
             */
            DISPATCH_SET(dpp, thp);
            if (qprio > prio)
                reprio_tell_boost(dpp, thp, act, qprio);
        }
    enqueue_done:;
    }
#else

    SS_MARK_ACTIVATION(thp);

    /* Disabled as in the SMP variant above. */
    if (0 && prio > act->priority &&
        !(act->internal_flags & RTMUX_ITF_WAIT_PENDING)) {
        mark_running(thp);
        thp = act;

        /* Never queue the idle thread (see the SMP variant). */
        if (act == pcpu_array[get_cpunum()].pc_idle_thp) {
            chk_dispatch(1);
            SCHED_UNLOCK_LOCAL();
            return;
        }

        RR_ADD_PREEMPT_TICK(act);
        act->state = STATE_READY;
        DISPATCH_LINK_BEG(dpp, act->priority, act);

        SS_STOP_RUNNING(act, 1);
    } else {
        thread_publish_ready(thp);

        ready_enqueue_client(dpp, thp, ready_queue_prio(thp), was_sendvnc);
    }
    DISPATCH_SET(dpp, thp);
#endif
    /* On SMP each branch above has set the queue's bits already. */
    _TRACE_TH_EMIT_STATE(thp, READY);
    chk_dispatch(0);
    SCHED_UNLOCK_LOCAL();
}

/* Block the active thread and ready thp, running thp at once if it outranks
 * every ready thread. With a pending stop on thp this degrades to block().
 */
static void rdecl block_and_ready_switch(thread_t *thp)
{
    thread_t *act = get_active_thread(get_cpunum());
    thread_t *old = act; /* a sender leaves in STATE_REPLY through here */
    kdispatch_t *dpp;
    uint8_t prio;
    unsigned qprio;
#if CONFIG_PROCESSORS_MAX > 1
    int ipi_cpu = -1;
#endif

    chk_dispatch(0);
    chk_thread(thp);
    inject_block_stall(act);

    /* A past deadline is delivered after the switch, as in block_current. */
    if (act->timeout_flags & RTMUX_FLG_TIMEOUT_MASK) {
        timeout_start_deferred(act);
    }

    if (thp->timeout_flags)
        timeout_stop(thp);

    thp->restart = NULL;

    if ((thp->flags & RTMUX_FLG_THR_TO_BE_STOPPED) &&
        !(thp->flags & RTMUX_FLG_THR_KILLSELF)) {
        bool parked;

        SCHED_LOCK_LOCAL();
        parked = thread_stop_park(thp);
        SCHED_UNLOCK_LOCAL();
        if (parked) {
            _TRACE_TH_EMIT_STATE(thp, STOPPED);
            /* block() takes sched_slock — call it before our acquire. */
            block();
            chk_dispatch(1);
            return;
        }
    }
    inject_note_stop_ready(thp);

    dispatch_owner_ready(thp,
                         __builtin_return_address(0)); /* before the lock */
    /* The thread leaves its wait: force_ready_wait. */
    thread_note_wakeup(thp);
    SCHED_LOCK_LOCAL();

    thp->link3_link.next = NULL;
    thp->link3_link.prev = NULL;

    /* Queue on the instance SCHED_LOCK_LOCAL() holds: thp->dpp may be another
     * hart's, and linking into it under our lock would tear its list.
     */
    dpp = LOCAL_DPP;
    thp->dpp = dpp;
    prio = thp->priority;

    /* Charge act before FIND_HIGHEST can drop the lock and an interrupt ready
     * it while still current (sched_ss_queue then leaves the activation, so the
     * new one must already start here). Bill first, as elsewhere.
     */
    if (IS_SCHED_SS(act) && !ss_preempted(act)) {
        sched_account_switch(act);
        SS_STOP_RUNNING_LOCKED(act);
        sched_ss_activate(act);
    }
    SS_MARK_ACTIVATION(thp);

#if CONFIG_PROCESSORS_MAX > 1
    if ((thp->runmask & (1u << get_cpunum())) == 0) {
        if (prio > act->priority || prio > DISPATCH_HIGHEST_PRI(dpp)) {
            mark_running(thp);

            /* The choice went by a priority read before thp was RUNNING. A
             * change that found thp still waiting stored the new one before it
             * looked at the state; the state is stored before this look (a full
             * fence between, as in ready_queue_prio), so a lowering either sees
             * RUNNING and reschedules thp itself, or is seen here: then
             * kernel_exit reschedules.
             */
            if (ready_queue_prio(thp) < prio)
                atomic_fetch_or_explicit(&thp->async_flags,
                                         RTMUX_ATF_SMP_RESCHED,
                                         memory_order_release);
            block_recheck_arm(old);
            chk_dispatch(1);
            SCHED_UNLOCK_LOCAL();
            return;
        }
    } else {
        /* IPI the other hart only after thp is queued and the hints set. */
        if ((ipi_cpu = select_cpu(thp)) >= 0 &&
            (unsigned) ipi_cpu == get_cpunum())
            crash();
    }
#else
    if (prio > act->priority || prio > DISPATCH_HIGHEST_PRI(dpp)) {
        mark_running(thp);
        block_recheck_arm(old);
        chk_dispatch(1);
        SCHED_UNLOCK_LOCAL();
        return;
    }
#endif

    /* Queue at the priority read once thp is READY (ready_queue_prio): the
     * choice above went by the one read before.
     */
    thread_publish_ready(thp);
    _TRACE_TH_EMIT_STATE(thp, READY);
    qprio = ready_queue_prio(thp);
    if (thp->policy == SCHED_FIFO) {
        /* FIFO goes to the tail, behind runnable peers at its priority. */
        DISPATCH_LINK_END(dpp, qprio, thp);
    } else {
        DISPATCH_LINK_BEG(dpp, qprio, thp);
    }
    DISPATCH_SET(dpp, thp);
#if CONFIG_PROCESSORS_MAX > 1
    if (ipi_cpu >= 0)
        SENDIPI((unsigned) ipi_cpu, IPI_RESCHED);

    /* Raised since: the other harts are told; this one picks below. */
    if (qprio > prio)
        reprio_tell_boost(dpp, thp, NULL, qprio);
#endif
    FIND_HIGHEST(act);
    if (!act) {
        sched_account_switch(NULL);
        rcu_sched_quiescent();
        set_active_thread(get_cpunum(), NULL);
#if CONFIG_PROCESSORS_MAX > 1
        switched_away(old);
#endif
        block_recheck_arm(old);
        chk_dispatch(1);
        SCHED_UNLOCK_LOCAL();
        return;
    }

    mark_running(act);
    if (act != old)
        block_recheck_arm(old);

    chk_dispatch(1);
    SCHED_UNLOCK_LOCAL();
}

/* The switch, then the timeout it captured for the thread that blocked. */
static void rdecl block_and_ready_default(thread_t *thp)
{
    thread_t *act = get_active_thread(get_cpunum());

    block_and_ready_switch(thp);
    block_timeout_drain(act);
}

/* Take thp off the ready list and give it newstate. The active thread blocks
 * (block() takes the non-reentrant lock itself); any other thread is unlinked
 * under the lock of thp->dpp.
 */
void rdecl unready(thread_t *thp, int newstate)
{
    kdispatch_t *thp_dpp;
    unsigned state;

    chk_thread(thp);

    if (thp == get_active_thread(get_cpunum())) {
        inject_block_stall(thp);
        SCHED_LOCK_LOCAL();

        /* thp->state may hold a stale transition value; stamp it anyway. */
        thp->state = (uint8_t) newstate;
        _TRACE_TH_EMIT_ANY_STATE(thp, (unsigned) newstate);
        SCHED_UNLOCK_LOCAL();
        block();
        return;
    }

    /* Lock the queue thp->dpp names as a priority change locks it: a wakeup or
     * a steal changes thp->dpp under another queue's lock, so a value read
     * before the lock can name a queue thp has left.
     */
    thp_dpp = thread_lock_dispatch(thp, &state);

    /* RUNNING but not active here: displaced mid-kcall (runcpu is not reliable
     * enough to tell where). Stamp the new state; force_ready IPIs as needed.
     */
    if (state == STATE_RUNNING) {
        thp->state = (uint8_t) newstate;
        _TRACE_TH_EMIT_ANY_STATE(thp, (unsigned) newstate);
        block_recheck_arm(thp); /* preempted inside its call, blocks now */
        SCHED_UNLOCK(thp_dpp);
        return;
    }

    if (state == STATE_READY) {
        DISPATCH_UNLINK(thp_dpp, thp);
    }

    SNAP_TIME_INLINE(thp->timestamp_last_block, 0);

    thp->state = (uint8_t) newstate;
    _TRACE_TH_EMIT_ANY_STATE(thp, (unsigned) newstate);

    if (thp->timeout_flags & RTMUX_FLG_TIMEOUT_MASK) {
        timeout_start(thp);
    }

    block_recheck_arm(thp);
    chk_dispatch(1);
    SCHED_UNLOCK(thp_dpp);
}

/* Have resched() at kernel_exit (after the kcall status is stored) put act
 * behind the threads at its level and run one, stolen if none is here.
 */
static void sched_post_yield_tail(thread_t *act)
{
    ITF_SET(act, RTMUX_ITF_YIELD_TAIL);
    atomic_fetch_or_explicit(&act->async_flags, RTMUX_ATF_SMP_RESCHED,
                             memory_order_release);
}

/* Defer a displacement the kcall asked to defer (RTMUX_ITF_DEFER_DISPLACE) to
 * resched() at kernel_exit; return whether it was deferred.
 */
static bool sched_defer_displacement(thread_t *act)
{
    if (!(act->internal_flags & RTMUX_ITF_DEFER_DISPLACE))
        return false;
    sched_post_yield_tail(act);
    return true;
}

static void rdecl yield_default(void)
{
    thread_t *act = get_active_thread(get_cpunum());
    thread_t *thp;
    uint8_t prio = act->priority;
    kdispatch_t *dpp = act->dpp;
#if CONFIG_PROCESSORS_MAX > 1
    uint32_t runmask = 1u << get_cpunum();
#endif

    /* Same WAIT_PENDING guard as resched_default: yield() can run inside a sync
     * kcall body (adjust_priority_default with an equal priority).
     */
    if (act->internal_flags & RTMUX_ITF_WAIT_PENDING)
        return;

    if (act->policy == SCHED_FIFO) {
        SCHED_LOCK_LOCAL();
#if CONFIG_PROCESSORS_MAX > 1
        for (thp = DISPATCH_THP(dpp, prio); thp;
             thp = link3_to_thread(thp->link3_link.next)) {
            if ((thp->runmask & runmask) == 0 &&
                !thread_current_elsewhere(thp, get_cpunum()))
                break;
        }

        /* None here; only idle harts steal by themselves, so if the hints say a
         * busy hart's queue may hold a peer, let resched_default look.
         */
        if (!thp) {
            if (steal_may_find(get_cpunum(), prio))
                sched_post_yield_tail(act);
            SCHED_UNLOCK_LOCAL();
            return;
        }
#else
        thp = DISPATCH_THP(dpp, prio);
        if (!thp) {
            SCHED_UNLOCK_LOCAL();
            return;
        }
#endif
        if (sched_defer_displacement(act)) {
            SCHED_UNLOCK_LOCAL();
            return;
        }
        LINK3_REM(DISPATCH_LST(dpp, thp->qprio), &thp->link3_link, thread_t);
        DISPATCH_LINK_END(dpp, prio, act);
        RR_RESET_TICK(act);
        sched_account_expose(); /* bill before act can be stolen */
        act->state = STATE_READY;
        _TRACE_TH_EMIT_STATE(act, READY);
        inject_switch_stall(act);
        mark_running(thp); /* before the unlock: see resched_default */
        SCHED_UNLOCK_LOCAL();
        SS_STOP_RUNNING(act, 0);
        SS_MARK_ACTIVATION(act);
        chk_dispatch(1);
        return;
    }

    if (IS_SCHED_RR(act))
        act->schedinfo.rr_ticks = RR_MAXTICKS;
    atomic_fetch_or_explicit(&act->async_flags, RTMUX_ATF_TIMESLICE,
                             memory_order_release);
}

/* Global reschedule, on a clock tick or at another CPU's request. */
static void rdecl resched_default(void)
{
    thread_t *act = get_active_thread(get_cpunum());
    thread_t *thp;
    kdispatch_t *dpp = act->dpp;
    uint8_t prio = act->priority;
    bool yield_tail;

    /* A deferred displacement: act goes behind the threads at its level, which
     * are eligible too, and queues at the tail.
     */
    yield_tail = (act->internal_flags & RTMUX_ITF_YIELD_TAIL) != 0;
    if (yield_tail)
        ITF_CLR(act, RTMUX_ITF_YIELD_TAIL);

    /* Never preempt a thread mid sync transition (WAIT_PENDING, set inside
     * cv_wait / mutex_lock / sem_wait, interrupts on): queuing act READY then
     * lets another CPU's idle_pick_thread run it while its kcall body is still
     * on this CPU's kernel stack. force_ready, sync_wakeup and adjust_priority
     * honor the same flag.
     */
    if (act->internal_flags & RTMUX_ITF_WAIT_PENDING)
        return;

    /* A sporadic budget expiry may drop act's priority here.
     *
     * SS_CHECK_EXPIRY derefs ss_info lockless with interrupts on and may
     * context-switch, passing a quiescent state mid-access; bracket it with
     * ticker_using so sched_ss_cleanup()'s WAIT_FOR_CLOCK_DONE waits it out
     * (the count tolerates a nested tick).
     */
    if (__atomic_load_n(&act->policy, __ATOMIC_RELAXED) == SCHED_SPORADIC) {
        __atomic_fetch_add(&act->ticker_using, 1u, __ATOMIC_RELAXED);
        __cpu_membarrier();

        /* SS_CHECK_EXPIRY rechecks the policy after the reader is published. */
        SS_CHECK_EXPIRY(act);
        __cpu_membarrier();
        __atomic_fetch_sub(&act->ticker_using, 1u, __ATOMIC_RELAXED);
    }

    /* Apply due replenishments; stop if the active thread changed. */
    if ((__atomic_load_n(&ss_replenish_time, __ATOMIC_RELAXED) !=
             SS_REPL_NONE &&
         sched_ss_adjust() != 0) ||
        (act != get_active_thread(get_cpunum()))) {
        return;
    }

    CRASHCHECK(get_active_thread(get_cpunum()) != act);

    /* RLIMIT_CPU: kill the whole process with a fatal SIGXCPU via deliver_fault
     * (killing one thread would leave its siblings unreaped). Siblings on
     * several harts can arrive together; the CAS disarming max_cpu_time lets
     * exactly one deliver. User time ends here; the kill's cost reads as system
     * time (docs/rt-budgets.md, "RLIMIT_CPU stop").
     */
    {
        process_t *prp = act->process;
        uint64_t cpu_max =
            __atomic_load_n(&prp->max_cpu_time, __ATOMIC_RELAXED);

        if (cpu_max != 0) {
            /* System time first (acquire against the tick's release): a bill
             * between the reads counts as user time, never the reverse.
             */
            uint64_t sys = __atomic_load_n(&prp->system_time, __ATOMIC_ACQUIRE);
            uint64_t run =
                __atomic_load_n(&prp->running_time, __ATOMIC_RELAXED);

            if (run > cpu_max && __atomic_compare_exchange_n(
                                     &prp->max_cpu_time, &cpu_max, 0, 0,
                                     __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
                siginfo_t info;

                __atomic_store_n(&prp->cpu_limit_utime,
                                 (run > sys ? run - sys : 0) + 1,
                                 __ATOMIC_RELAXED);
                memset(&info, 0, sizeof info);
                info.si_signo = SIGXCPU;
                info.si_code = CLD_KILLED;

                /* No si_status: it aliases si_addr; exit status is si_signo. */
                deliver_fault(act, &info);
                return;
            }
        }
    }

    /* A FIFO thread is displaced only by a higher priority, so select above it;
     * a thread banned here takes anything.
     */
    prio = (uint8_t) ((act->runmask & (1u << get_cpunum())) ? 0
                      : (act->policy == SCHED_FIFO && !yield_tail)
                          ? min(act->priority + 1, NUM_PRI - 1)
                          : act->priority);

    /* Hold the lock across select_thread, act's requeue and the switch. */
    SCHED_LOCK_LOCAL();
    thp = select_thread((int) get_cpunum(), prio);

    if (thp) {
        RR_ADD_PREEMPT_TICK(act);

        /* A spent RR quantum goes to the tail; a preempted act to the head. */
        if (yield_tail ||
            (IS_SCHED_RR(act) && RR_GET_TICKS(act) >= RR_MAXTICKS)) {
            RR_RESET_TICK(act);
            DISPATCH_LINK_END(dpp, act->priority, act);
        } else {
            DISPATCH_LINK_BEG(dpp, act->priority, act);
        }
        DISPATCH_SET(dpp, act);

        sched_account_expose(); /* bill before act can be stolen */
        act->state = STATE_READY;
        _TRACE_TH_EMIT_STATE(act, READY);

        /* Switch before the unlock: once queued, act may be stolen, and it must
         * not stay current here too.
         */
        inject_switch_stall(act);
        mark_running(thp);
        SCHED_UNLOCK_LOCAL();
    } else {
        SCHED_UNLOCK_LOCAL();
#if CONFIG_PROCESSORS_MAX > 1
        _TRACE_TH_EMIT_STATE(act, RUNNING);
        VALIDATE_NEEDTORUN(0)
#endif
    }
    chk_dispatch(1);
}


/* Lock the dispatch instance thp is on and read its state there. A thread read
 * READY stays linked on that queue until the lock drops: every unlinker holds
 * the queue's lock.
 *
 * Ready and steal change dpp and state under another queue's lock, so both are
 * reread:
 *
 *   ready:  holds the new queue's lock; stores dpp, then READY (release)
 *   steal:  holds the old queue's lock; stores RUNNING, then dpp (release)
 *   here:   holds dpp's lock; loads state, dpp and state, each with acquire
 *
 * READY with an unchanged dpp is thp's place on this queue. A thread stolen to
 * this hart's queue meanwhile shows RUNNING (or a state set under this lock) to
 * the second state load. Each retry follows a dpp or state store since the last
 * look; interrupts and caller locks stay as they were across retries.
 */
static kdispatch_t *thread_lock_dispatch(thread_t *thp, unsigned *state)
{
    for (;;) {
        kdispatch_t *dpp = thp->dpp;

        inject_reprio_lock_stall(thp);
        SCHED_LOCK(dpp);
        *state = __atomic_load_n(&thp->state, __ATOMIC_ACQUIRE);
        if (__atomic_load_n(&thp->dpp, __ATOMIC_ACQUIRE) == dpp &&
            __atomic_load_n(&thp->state, __ATOMIC_ACQUIRE) == *state)
            return dpp;
        SCHED_UNLOCK(dpp);
    }
}

/* A priority change found thp waiting (state, under the lock of dpp) and has
 * stored the new priority. A wakeup on another hart queues thp under the lock
 * of the queue it picks, which need not be dpp's: it stores dpp and READY and
 * only then reads the priority to queue thp at (ready_queue_prio). Each side
 * makes its store, then a full fence, then its load, so at least one sees the
 * other's store: the wakeup queues thp at the new priority, or this look finds
 * READY (or another queue) and the change goes round again, requeueing thp
 * under the lock of the queue it is on once the wakeup has let it go. Any other
 * change of state since the look sends it round too; each such round follows a
 * store of dpp or of the state, as in thread_lock_dispatch.
 */
static bool reprio_missed_wake(thread_t *thp, kdispatch_t *dpp, unsigned state)
{
    cpu_smp_mb();
    return __atomic_load_n(&thp->state, __ATOMIC_ACQUIRE) != state ||
           __atomic_load_n(&thp->dpp, __ATOMIC_RELAXED) != dpp;
}

/* Move thp to priority prio. Takes sched_slock around the list mutations, not
 * across yield(); callers must not hold it.
 */
static void rdecl adjust_priority_default(thread_t *thp,
                                          unsigned prio,
                                          kdispatch_t *newdpp,
                                          int priority_inherit)
{
    thread_t *act = get_active_thread(get_cpunum());
    kdispatch_t *dpp;
    unsigned state;

    chk_dispatch(1);
    chk_thread(thp);

    if (thp->priority == prio) {
        if (thp == act) {
            yield();
        }
        return;
    }

relock:
    dpp = thread_lock_dispatch(thp, &state);
    switch (state) {
    case STATE_READY:
#ifndef NDEBUG
        /* crash_halt never waits on the console lock under SCHED_LOCK. */
        if (thp == act)
            crash_halt(
                "sched: priority %u -> %u of the active thread %d.%d, "
                "which is READY (runcpu %u, internal flags 0x%x, "
                "flags 0x%x)",
                (unsigned) thp->priority, (unsigned) prio,
                thp->process ? (int) thp->process->pid : -1, (int) thp->tid,
                (unsigned) thp->runcpu, (unsigned) thp->internal_flags,
                (unsigned) thp->flags);
#endif
        chk_thread(thp);

        DISPATCH_UNLINK(dpp, thp);

        /* By the list it was on: a retry below finds the priority stored. */
        bool boost = prio > thp->qprio;

        store_dispatch_priority(thp, prio);
#if CONFIG_PROCESSORS_MAX > 1

        /* Requeue on the same queue under the same lock, so a stop meanwhile
         * finds thp READY there. A boost is told (reprio_tell_boost); a drop
         * tells no one.
         */
        ready_enqueue_client(dpp, thp, prio, false);
        DISPATCH_SET(dpp, thp);
        inject_reprio_stall(thp);
        if (boost)
            reprio_tell_boost(dpp, thp, act, prio);
#else
        (void) boost;
        if (thp->priority > act->priority) {
            sched_account_expose(); /* bill before act can be stolen */
            act->state = STATE_READY;
            _TRACE_TH_EMIT_STATE(act, READY);
            RR_ADD_PREEMPT_TICK(act);
            mark_running(thp);
            thp = act;

            /* The preempted act goes to the head. */
            DISPATCH_LINK_BEG(dpp, thp->priority, thp);

            SS_STOP_RUNNING(act, 1);
        } else {
            /* The lower of (act, thp) goes to the tail. */
            RR_RESET_TICK(thp);
            DISPATCH_LINK_END(dpp, thp->priority, thp);
        }

        DISPATCH_SET(dpp, thp);
#endif
        chk_dispatch(1);
        break;

    case STATE_RUNNING:
        chk_thread(thp);
#if CONFIG_PROCESSORS_MAX > 1
        if (act != thp) {
            store_dispatch_priority(thp, prio);
            SENDIPI(thp->runcpu, IPI_RESCHED);
            break;
        }
#else
        CRASHCHECK(thp != act);
#endif

        /* A loan changing under the running thread: never switch away here. The
         * caller is inside one of act's kernel calls, which must finish and may
         * unready_release() act (act must stay active); displacing act would
         * also queue a thread still on this stack. Post a reschedule; resched()
         * at kernel_exit puts act at the head of its new queue.
         */
        if (priority_inherit) {
            if (prio < act->priority) {
                atomic_fetch_or_explicit(&act->async_flags,
                                         RTMUX_ATF_SMP_RESCHED,
                                         memory_order_release);
            }
            store_dispatch_priority(act, prio);
            _TRACE_TH_EMIT_ANY_STATE(act, act->state);
            chk_dispatch(1);
            break;
        }
#if CONFIG_PROCESSORS_MAX > 1
        if (prio < act->priority) {
            /* Mid sync transition: only store the priority (see
             * resched_default).
             */
            if (act->internal_flags & RTMUX_ITF_WAIT_PENDING) {
                store_dispatch_priority(act, prio);
                break;
            }
            if (sched_defer_displacement(act)) {
                store_dispatch_priority(act, prio);
                _TRACE_TH_EMIT_ANY_STATE(act, act->state);
                break;
            }
            thp = select_thread((int) get_cpunum(), (int) prio);
            if (thp && thp->priority >= prio) {
                sched_account_expose(); /* bill before act can be stolen */
                act->state = STATE_READY;
                store_dispatch_priority(act, prio);
                if (priority_inherit) {
                    RR_ADD_PREEMPT_TICK(act);
                    DISPATCH_LINK_BEG(dpp, act->priority, act);
                } else {
                    RR_RESET_TICK(act);
                    DISPATCH_LINK_END(dpp, act->priority, act);
                }

                DISPATCH_SET(dpp, act);

                _TRACE_TH_EMIT_STATE(act, READY);

                mark_running(thp);

                SS_STOP_RUNNING(act, 1);
            } else {
                /* select_thread took thp off a queue: put it back. A stolen
                 * thread can have been lowered below prio since it was taken,
                 * and one taken from this hart's queue can sit on a list above
                 * its priority; dropped here, it stayed READY or RUNNING on no
                 * queue, and no hart ever ran it.
                 */
                if (thp) {
                    dispatch_requeue_head(thp);
                    kick_idle_hart(thp);

                    /* A thread queued here at prio or above, behind it: have
                     * resched() at kernel_exit look again rather than wait for
                     * the next tick, act going where the link above would have
                     * put it (behind its level but for a loan).
                     */
                    if (DISPATCH_HIGHEST_PRI(dpp) >= prio) {
                        if (!priority_inherit)
                            ITF_SET(act, RTMUX_ITF_YIELD_TAIL);
                        atomic_fetch_or_explicit(&act->async_flags,
                                                 RTMUX_ATF_SMP_RESCHED,
                                                 memory_order_release);
                    }
                }
                store_dispatch_priority(act, prio);
                _TRACE_TH_EMIT_ANY_STATE(act, act->state);
            }
        } else {
            store_dispatch_priority(act, prio);
            _TRACE_TH_EMIT_ANY_STATE(act, act->state);
        }
#else
        if (prio < act->priority && !sched_defer_displacement(act) &&
            prio <= DISPATCH_HIGHEST_PRI(dpp)) {
            thread_t *oldact = act;

            store_dispatch_priority(act, prio);
            sched_account_expose(); /* bill before act can be stolen */
            act->state = STATE_READY;

            _TRACE_TH_EMIT_STATE(act, READY);
            if (priority_inherit) {
                RR_ADD_PREEMPT_TICK(act);
                DISPATCH_LINK_BEG(dpp, act->priority, act);
            } else {
                RR_RESET_TICK(act);
                DISPATCH_LINK_END(dpp, act->priority, act);
            }

            DISPATCH_SET(dpp, act);

            act = DISPATCH_THP(dpp, DISPATCH_HIGHEST_PRI(dpp));
            DISPATCH_UNLINK(dpp, act);

            mark_running(act);

            SS_STOP_RUNNING(oldact, 1);
        } else {
            store_dispatch_priority(act, prio);
            _TRACE_TH_EMIT_ANY_STATE(act, act->state);
        }
#endif
        chk_dispatch(1);
        break;

    case STATE_NET_SEND:
    case STATE_SEND: {
        connect_t *cop;
        uint8_t cur_state;
        channel_t *schp;

        if (thp->publishing_send) {
            store_dispatch_priority(thp, prio);
            if (reprio_missed_wake(thp, dpp, state)) {
                SCHED_UNLOCK(dpp);
                goto relock;
            }
            break;
        }

        /* A force_ready may unlink the sender concurrently: lock the snapshot's
         * channel and re-sort only if thp is still SEND with blocked_on == cop
         * (else just store the priority; the re-sort is best-effort).
         */
        cop = thp->blocked_on;
        schp = cop ? cop->channel : NULL;
        if (schp) {
            kspinlock_lock(&schp->lock);
            cur_state = thp->state;
            if ((cur_state == STATE_SEND || cur_state == STATE_NET_SEND) &&
                thp->blocked_on == cop) {
                channel_send_rem_locked(schp, thp);
                thp->priority = (uint8_t) prio;
                channel_send_add_locked(schp, thp);
            }
            kspinlock_unlock(&schp->lock);
            thp->priority = (uint8_t) prio;
        } else {
            thp->priority = (uint8_t) prio;
        }
        if (reprio_missed_wake(thp, dpp, state)) {
            SCHED_UNLOCK(dpp);
            goto relock;
        }
        break;
    }

    /* Sync waiters sit on a sync chain (blocked_on NULL or stale): prio_apply
     * repositions them.
     */
    default:
        thp->priority = (uint8_t) prio;
        if (reprio_missed_wake(thp, dpp, state)) {
            SCHED_UNLOCK(dpp);
            goto relock;
        }
    }
    chk_dispatch(1);
    SCHED_UNLOCK(dpp);
}

/* Publish the stop and its flags under the same lock as thread_stop_clear. A
 * newborn supplies a process mask: a continue that has already cleared those
 * process flags must also cancel this request. Readers that need a consistent
 * view of internal_flags and TO_BE_STOPPED must hold this lock.
 */
void rdecl thread_stop_request(thread_t *thp,
                               unsigned flags,
                               unsigned iflags,
                               unsigned proc_mask)
{
    inject_note_stop_request(thp);
    kspinlock_lock(&thread_stop_slock);
    if (!proc_mask || (thp->process->flags & proc_mask)) {
        if (iflags)
            ITF_SET(thp, iflags);
        atomic_or(&thp->flags, RTMUX_FLG_THR_TO_BE_STOPPED | flags);
    }
    kspinlock_unlock(&thread_stop_slock);
}

int rdecl stop_one_thread(process_t *prp,
                          int tid,
                          unsigned flags,
                          unsigned iflags)
{
    thread_t *thp, *thp2;

    if ((tid < prp->threads.nentries) &&
        (thp = VECP2(thp2, &prp->threads, tid))) {
        if ((thp == thp2) || (thp->flags & RTMUX_FLG_THR_WAAA)) {
            thread_stop_request(thp, flags, iflags, 0);
#if CONFIG_PROCESSORS_MAX > 1
            if (thp->state == STATE_RUNNING &&
                thp != get_active_thread(get_cpunum())) {
                SENDIPI(thp->runcpu, IPI_RESCHED);
            }
#endif
            return 1;
        }
    }
    return 0;
}

void rdecl stop_threads(process_t *prp, unsigned flags, unsigned iflags)
{
    int tid;

    for (tid = 0; tid < prp->threads.nentries; ++tid) {
        stop_one_thread(prp, tid, flags, iflags);
    }
}

int rdecl cont_one_thread(process_t *prp, int tid, unsigned flags, bool all)
{
    thread_t *thp, *thp2;

    if ((tid < prp->threads.nentries) &&
        (thp = VECP2(thp2, &prp->threads, tid))) {
        if ((thp == thp2) || (thp->flags & RTMUX_FLG_THR_WAAA)) {
            thread_cont(prp, thp, flags, all);
            return 1;
        }
    }
    return 0;
}

/* The active thread takes its own pending stop (specialret).
 *
 * thread_stop_slock orders this against a continue: the bit is rechecked under
 * it, STATE_STOPPED is published, and the lock is held until thp is off this
 * hart (unready_release). A continue thus either clears the bit first, or finds
 * thp stopped and displaced, safe to ready.
 *
 * The bit stays set while stopped (the continue clears it), so thp reads as
 * stopped from the request on; any other wakeup parks it again (ready_default).
 * A thread with KILLSELF does not stop: the stop would hold the kill until a
 * continue.
 */
void rdecl thread_stop_self(thread_t *thp)
{
    kspinlock_lock(&thread_stop_slock);
    if ((thp->flags & (RTMUX_FLG_THR_TO_BE_STOPPED | RTMUX_FLG_THR_KILLSELF)) !=
        RTMUX_FLG_THR_TO_BE_STOPPED) {
        kspinlock_unlock(&thread_stop_slock);
        return;
    }
    unready_release(thp, STATE_STOPPED, &thread_stop_slock);
}

/* thread_stop_clear with thread_stop_slock held. */
static void rdecl thread_stop_clear_locked(thread_t *thp)
{
    atomic_clr(&thp->flags, RTMUX_FLG_THR_TO_BE_STOPPED);
    thread_stop_park_wait(thp);
    if (thp->state == STATE_STOPPED)
        ready(thp);
}

/* Continue thp if the process allows it: clear flags (the hold or freeze being
 * released) and, with none left, take its pending stop off. prp is read under
 * thread_stop_slock: a process stop marks prp before requesting each thread's
 * stop, so a continue never takes such a request off.
 */
void rdecl thread_cont(process_t *prp, thread_t *thp, unsigned flags, bool all)
{
    unsigned stops = RTMUX_FLG_PROC_COREDUMP;

    kspinlock_lock(&thread_stop_slock);

    /* Only a debugger release (flags == 0) lets the thread that held its peers
     * run during a job stop to take SIGCONT.
     */
    if (flags || thp != prp->hold_owner)
        stops |= RTMUX_FLG_PROC_STOPPED;
    if (!(prp->flags & stops)) {
        inject_thread_cont_stall(thp);
        if (all && (flags & RTMUX_FLG_THR_THREADS_HOLD) &&
            thp == prp->hold_owner)
            prp->hold_owner = NULL;
        atomic_clr(&thp->flags, flags);

        /* A debugger stop can interrupt THREADS_CONT. Drop the hold, but leave
         * the stop for the debugger to release.
         */
        if (!(prp->flags & RTMUX_FLG_PROC_DEBUG_STOPPED) &&
            !(thp->flags & (RTMUX_FLG_THR_FROZEN | RTMUX_FLG_THR_THREADS_HOLD)))
            thread_stop_clear_locked(thp);
    }
    kspinlock_unlock(&thread_stop_slock);
}

/* Take thp's pending stop off and ready it if stopped: the continue side of
 * thread_stop_self and thread_stop_park.
 */
void rdecl thread_stop_clear(thread_t *thp)
{
    kspinlock_lock(&thread_stop_slock);
    thread_stop_clear_locked(thp);
    kspinlock_unlock(&thread_stop_slock);
}

void rdecl cont_threads(process_t *prp, unsigned flags)
{
    int tid;

    for (tid = 0; tid < prp->threads.nentries; ++tid) {
        cont_one_thread(prp, tid, flags, true);
    }
}

#if CONFIG_PROCESSORS_MAX > 1
struct steal_futile_row steal_futile[CONFIG_PROCESSORS_MAX];
#endif

/* thp's runmask was widened, maybe while queued: add its harts to its queue's
 * steal hint (else steal scans skip it until the queue empties) and, with kick,
 * wake an idle hart it may now run on; the kick follows the hint stores (see
 * DISPATCH_HINT_HARTS). sync_wakeup passes no kick: it narrowed the waiter to
 * run here first. Adding harts is always safe; a thread that moved is followed
 * to its new queue, and each retry follows a completed migration.
 */
void rdecl dispatch_hint_runmask(thread_t *thp, bool kick)
{
#if CONFIG_PROCESSORS_MAX > 1
    kdispatch_t *dpp;

    while ((dpp = thp->dpp)) {
        SCHED_LOCK(dpp);
        if (thp->dpp == dpp) {
            if (thp->state == STATE_READY) {
                DISPATCH_HINT_LINK(dpp, thp);
                if (kick)
                    kick_idle_hart(thp);
            }
            SCHED_UNLOCK(dpp);
            return;
        }
        SCHED_UNLOCK(dpp);
    }
#else
    (void) thp;
    (void) kick;
#endif
}

/* Set the runmask for the calling thread. */
int rdecl set_runmask(thread_t *thp, unsigned runmask)
{
    thread_t *act = get_active_thread(get_cpunum());

    /* Must specify at least one available processor. */
    if ((runmask & LEGAL_CPU_BITMASK) == 0) {
        kcall_err(act, EINVAL);
        return -1;
    }

    /* We keep an inverted copy of the mask internally. */
    thp->runmask = ~runmask;
    if (thp != act)
        dispatch_hint_runmask(thp, true); /* act runs: on no queue */

#if CONFIG_PROCESSORS_MAX > 1
    /* If we are on a CPU which we have masked then force us off! */
    if (thp->runmask & (1u << thp->runcpu)) {
        if (thp == act) {
            /* Move off: block() hands the hart on and ready() requeues act on a
             * legal hart. act stays RUNNING throughout, so a continue or
             * teardown never readies it twice. ready_default skips the sporadic
             * activation of a RUNNING thread, so start it here.
             */
            block();

            /* Recheck under the lock: block() may have passed a quiescent
             * state, after which a policy change frees ss_info.
             */
            if (IS_SCHED_SS(thp)) {
                SCHED_LOCK_LOCAL();
                if (IS_SCHED_SS(thp))
                    sched_ss_activate(thp);
                SCHED_UNLOCK_LOCAL();
            }
            ready(thp);
            inject_runmask_move_window(thp->process);
        } else if (thp->state == STATE_RUNNING) {
            SENDIPI(thp->runcpu, IPI_RESCHED);
        }
    }
#endif

    return 0;
}

static int rdecl may_thread_run_default(thread_t *thp)
{
    return 1;
}

static void sched_trace_initial_parms_default() {}

static void rdecl debug_moduleinfo_default(process_t *prp,
                                           thread_t *thp,
                                           void *dbg)
{
    if (!thp) { /* process_t-level information */
        memset(dbg, 0, sizeof(((debug_process_t *) NULL)->extsched));
    } else { /* thread_t-level information */
        memset(dbg, 0, sizeof(((debug_thread_t *) NULL)->extsched));
    }
}

kdispatch_t *init_scheduler_default(void)
{
    ready = ready_default;
    block_and_ready = block_and_ready_default;
    select_thread = select_thread_default;
    mark_running = mark_running_default;
    adjust_priority = adjust_priority_default;
    resched = resched_default;
    yield = yield_default;
    may_thread_run = may_thread_run_default;
    sched_trace_initial_parms = sched_trace_initial_parms_default;
    debug_moduleinfo = debug_moduleinfo_default;

    /* One kdispatch_t per hart, each with its own queues, bitmap and lock.
     * Multi-CPU sequences take locks in ascending hart order.
     */
    for (int idx = 0; idx < (int) num_processors; idx++) {
        unsigned hart = (unsigned) idx;
        pcpu_array[hart].pc_dispatch = _scalloc(sizeof(kdispatch_t));
        kspinlock_init(&pcpu_array[hart].pc_dispatch->lock, LOCK_CLASS_SCHED,
                       "sched_dpp");
    }
    scheduler_type = SCHEDULER_TYPE_DEFAULT;

    /* The boot CPU's instance is the canonical default dispatch (inherited by
     * kernel_threads_prp->default_dpp for pointer-equality checks such as
     * fastmsg.c's); all per-CPU instances form one logical default group.
     */
    return pcpu_array[boot_cpunum].pc_dispatch;
}
