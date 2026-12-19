/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <core/globals.h>
#include <stdatomic.h>

#define RESCHED_TIMESLICE 0x1 /* Timeslice is exhausted */
#define RESCHED_SCHEDULE 0x2  /* Scheduling parameters changed globally */
#define RESCHED_THREAD 0x4    /* This thread needs to be re-scheduled */

/* Points at qtime->nsec_stable once clock_start sees a large enough entry. */
static volatile uint64_t stable;
volatile uint64_t *nssptr = &stable;

/* Per-hart STIMER interrupt tally. Each hart writes its own slot; the boot CPU
 * reads all for the tickless-idle diagnostic, hence relaxed atomics.
 */
_Atomic uint64_t stimer_intr_count[CONFIG_PROCESSORS_MAX];

/* Set when the boot hart reprograms its timer inside a kernel call (a tick
 * taken there, which skips the clock advance and timer_expiry, or an
 * IPI_CLOCK_LOAD) and finds a timer overdue; cleared by clock_catch_up.
 */
atomic_int clock_boot_missed;

/* Clock time clock_catch_up added without a tick to bill it. Boot hart only,
 * with interrupts off on both sides, so plain accesses do.
 */
static uint64_t clock_boot_unbilled;

/* The boot hart's part of a tick for a timer that fell due inside a kernel
 * call: advance the clock and expire the timers that are due. The reprogram
 * there pushes an overdue timer out by a whole tick (arch_timer_program_next),
 * so without this the timer fires up to a tick late. Called from kernel_exit on
 * the boot hart, outside any lock. Dynamic-tick mode only: there the advance is
 * the real time passed, so the next tick bills nothing twice; with fixed ticks
 * the advance belongs to the next tick.
 */
void rdecl clock_catch_up(void)
{
    systime_t *qtp = qtimeptr;
    unsigned long sie;

    if (!atomic_exchange_explicit(&clock_boot_missed, 0, memory_order_acq_rel))
        return;
    sie = interrupt_save();
    {
        uint64_t now_nsec = arch_timer_now_ns(qtp);

        if (now_nsec > qtp->nsec) {
            clock_boot_unbilled += now_nsec - qtp->nsec;
            qtp->nsec = now_nsec;
            MEM_BARRIER_WR();
            *nssptr = qtp->nsec;
        }
    }

    /* Interrupts stay off throughout, as in the tick: hold the nesting depth so
     * the wakeups' own lock pairs do not turn them back on (kernel_exit may
     * have no active thread for a nested trap to run on).
     */
    get_pcpu()->pc_kspin_depth++;
    timer_expiry(qtp);
    (void) arch_timer_reload(qtp);
    get_pcpu()->pc_kspin_depth--;
    interrupt_restore(sie);
}

/* Per-tick clock interrupt: stall detector, accounting and timeslice for this
 * CPU's active thread, and (boot CPU only) global time and timer expiry.
 */
const struct sigevent *clock_handler(void *dummy, int id)
{
    if (kopt.disable_timer) {
        kprintf("!!! clock_handler fired on cpu %u — disable-timer leak !!!\n",
                get_cpunum());
        crash();
    }
    systime_t *qtp = qtimeptr;
    unsigned my_cpu;
    unsigned int my_inkernel;
    int hi_pri;
    unsigned reschedl;
    unsigned preempt_prio;
    uint64_t elapsed_nsec;

    elapsed_nsec = qtp->nsec_inc;
    if (get_cpunum() == boot_cpunum && qtp->timer_scale == -9) {
        /* Dynamic-tick mode: bill the real interval that passed, or nothing if
         * the clock did not advance. Periodic ticks are exactly nsec_inc apart.
         */
        uint64_t now_nsec = arch_timer_now_ns(qtp);
        elapsed_nsec = now_nsec > qtp->nsec ? now_nsec - qtp->nsec : 0;
    }

    /* What clock_catch_up advanced the clock by is billed with this tick: the
     * thread that ran meanwhile is charged for it (rr_ticks, system time), but
     * the clock is not advanced twice.
     */
    uint64_t carried = 0;

    if (get_cpunum() == boot_cpunum && !in_kernel_context()) {
        carried = clock_boot_unbilled;
        clock_boot_unbilled = 0;
        elapsed_nsec += carried;
    }
    if (!arch_timer_reload(qtp))
        return NULL;

    /* Before the in_kernel_context() bailout, so a hang inside the kernel is
     * still caught. Lock-free; its dump runs once per wedge on one hart.
     */
    stall_detector_tick();

    /* The interrupt shares the kernel stack with an interrupted kernel call. */
    if (in_kernel_context())
        return NULL;

#if defined(CONFIG_COUNT_CYCLES)
    CONFIG_COUNT_CYCLES(qtp->timer_load, &cycles);
#endif

    reschedl = 0;
    /* qtp->nsec already includes what clock_catch_up carried. */
    uint64_t ss_due = __atomic_load_n(&ss_replenish_time, __ATOMIC_RELAXED);
    if (ss_due != SS_REPL_NONE &&
        ss_due <= (qtp->nsec + elapsed_nsec - carried)) {
        reschedl |= RESCHED_SCHEDULE;
    }

    my_cpu = get_cpunum();
    my_inkernel = get_inkernel();

    if (scheduler_tick_hook) {
        if (scheduler_tick_hook()) {
            reschedl |= RESCHED_SCHEDULE;
        }
        hi_pri = NUM_PRI;
    } else {
        kdispatch_t *dpp0 = pcpu_array[my_cpu].pc_dispatch;
        hi_pri = dpp0 ? DISPATCH_HIGHEST_PRI(dpp0) : 0;
    }

    preempt_prio = 0;

    /* Each hart has its own timer and accounts only its own active thread.
     *
     * A SPORADIC thread's schedinfo.ss_info read below can be freed by a
     * foreign-hart sched_ss_cleanup(). No handshake is needed: this interrupt
     * cannot be preempted, so it is an implicit RCU-sched read-side section,
     * and cleanup's rcu_sched_synchronize() waits for it. The preemptible
     * lockless readers (resched_default, sched_get) still take the ticker_using
     * handshake.
     */
    {
        thread_t *act = get_active_thread(my_cpu);
        if (act && act->state == STATE_RUNNING) {
            /* Owner-hart write; see sched_account_switch(). */
            sched_account_current();

            if (kcall_op_clock_handler_hook) {
                kcall_op_clock_handler_hook(act);
            }

            if ((my_inkernel & INKERNEL_NOW) &&
                ((act->process->pid != ROOTTASK_PID) ||
                 (act->tid >= num_processors))) {
                /* Threads of one process tick on several harts: add atomically,
                 * and release so that a reader which sees this system time also
                 * sees the running_time billed above (resched_default's
                 * RLIMIT_CPU stop reads them in that order).
                 */
                __atomic_fetch_add(&act->process->system_time, elapsed_nsec,
                                   __ATOMIC_RELEASE);
            }

            /* Charge the RR timeslice by the time that elapsed, not a flat tick
             * (dynamic-tick interrupts come sub-period). schedinfo is a union:
             * rr_ticks overlays ss_info, so charge strictly for RR/OTHER.
             * Writing it for SPORADIC, or in the FIFO window of a
             * sched_thread() transition into SPORADIC, clobbers ss_info.
             */
            if (IS_SCHED_RR(act)) {
                /* Snapshot: clock_resolution() on another CPU may change it. */
                uint64_t nsec_inc = qtp->nsec_inc;
                uint64_t rr_add =
                    (elapsed_nsec * RR_FULLTICK + nsec_inc / 2) / nsec_inc;

                /* Compare in 64 bits: a huge elapsed must saturate, not wrap.
                 */
                act->schedinfo.rr_ticks =
                    (rr_add >= RR_MAXTICKS ||
                     act->schedinfo.rr_ticks > RR_MAXTICKS - (unsigned) rr_add)
                        ? RR_MAXTICKS
                        : act->schedinfo.rr_ticks + (unsigned) rr_add;
            }

            reschedl &= ~(unsigned) (RESCHED_THREAD | RESCHED_TIMESLICE);

            if (act->policy == SCHED_SPORADIC) {
                /* Load once. Cleanup sets policy to FIFO before its grace
                 * period, so a SPORADIC read here sees a valid ss; the NULL
                 * guard is a backstop.
                 */
                sched_info_t *ss = act->schedinfo.ss_info;

                /* Budget was charged by sched_account_current(); the tick only
                 * detects exhaustion.
                 */
                if (ss && ss->org_priority == 0 && ss->curr_budget == 0)
                    reschedl |= RESCHED_SCHEDULE;
            }

            if (!kopt.nopreempt && IS_SCHED_RR(act) &&
                (act->schedinfo.rr_ticks >= RR_MAXTICKS ||
                 hi_pri >= act->priority)) {
                reschedl |= RESCHED_TIMESLICE;
            }

            if ((reschedl & RESCHED_TIMESLICE) && hi_pri >= act->priority &&
                (act->policy == SCHED_RR || act->policy == SCHED_OTHER)) {
                reschedl |= RESCHED_THREAD;
            }

            /* RLIMIT_CPU is checked on every tick: a lone spinner has reschedl
             * == 0. This hart writes only its own active thread's async_flags
             * and reads running_time and max_cpu_time atomically, so whichever
             * hart of the process ticks first past the limit stops it, without
             * another hart's lock. resched_default then sets KILLSELF.
             */
            {
                uint64_t cpu_max = __atomic_load_n(&act->process->max_cpu_time,
                                                   __ATOMIC_RELAXED);
                int cpu_over =
                    cpu_max != 0 && __atomic_load_n(&act->process->running_time,
                                                    __ATOMIC_RELAXED) > cpu_max;

                if (cpu_over ||
                    (reschedl & (RESCHED_SCHEDULE | RESCHED_THREAD))) {
                    if ((my_inkernel & INKERNEL_NOW) &&
                        (preempt_prio <= act->priority)) {
                        preempt_prio = act->priority;
                    }
                    atomic_fetch_or_explicit(&act->async_flags,
                                             RTMUX_ATF_TIMESLICE,
                                             memory_order_release);
                }
            }
        }
    }

    /* Global time: boot CPU only. */
    if (my_cpu == boot_cpunum) {
        qtp->nsec += elapsed_nsec - carried;
        MEM_BARRIER_WR();

        if (qtp->adjust.tick_count) {
            qtp->nsec_tod_adjust += (unsigned long) qtp->adjust.tick_nsec_inc;
            if (--qtp->adjust.tick_count == 0) {
                qtp->adjust.tick_nsec_inc = 0;
            }
            MEM_BARRIER_WR();
        }

        *nssptr = qtp->nsec;

        /* Skip expiry while any CPU is in the kernel: block() and
         * block_and_ready_default() arm a timeout BEFORE taking the scheduler
         * lock, so firing it while the target is still mid-kcall on another CPU
         * would ready() a thread that is concurrently blocking.
         */
        if (!(my_inkernel & INKERNEL_NOW)) {
            timer_expiry(qtp);

            /* Reprogram for the deadline timer_expiry() may have changed. */
            (void) arch_timer_reload(qtp);
        }

#if defined(CONFIG_INSTRUMENTATION)
        /* Dump the irq-off window stats every 1 s. The trap's own window is
         * closed while the lines print, so console time is not measured as an
         * irq-off span.
         */
        {
            static uint64_t irqoff_last_report;
            if (qtp->nsec - irqoff_last_report >= 1000000000ULL) {
                irqoff_last_report = qtp->nsec;
                int irqoff_class = irqoff_suspend();

                nonpreempt_report();
                process_shutdown_report();

                /* Composite idle deadline: the winner and every candidate. */
                unsigned owner;
                uint64_t cands[CLOCK_OWNER_STALL + 1];
                for (unsigned i = 0; i <= CLOCK_OWNER_STALL; i++)
                    cands[i] = ~(uint64_t) 0;
                uint64_t dl = clock_next_deadline(qtp, my_cpu, &owner, cands);
                if (dl != ~(uint64_t) 0)
                    kprintf(
                        "[deadline] owner=%u in=%lu ns\n", owner,
                        (unsigned long) (dl > qtp->nsec ? dl - qtp->nsec : 0));
                else
                    kprintf("[deadline] owner=none (tickless-eligible)\n");
                for (unsigned i = CLOCK_OWNER_TIMER; i <= CLOCK_OWNER_STALL;
                     i++)
                    if (cands[i] != ~(uint64_t) 0)
                        kprintf("[deadline]   cand owner=%u in=%lu ns\n", i,
                                (unsigned long) (cands[i] > qtp->nsec
                                                     ? cands[i] - qtp->nsec
                                                     : 0));

                /* Per-hart STIMER interrupts in the last second, read by the
                 * tickless-idle probe to prove the periodic tick is gone.
                 */
                static uint64_t stimer_last[CONFIG_PROCESSORS_MAX];
                uint64_t online = cpu_online_snapshot();
                for (unsigned i = 0; i < num_processors; i++) {
                    uint64_t cur;

                    if (!cpu_in_mask(online, i))
                        continue;
                    cur = atomic_load_explicit(&stimer_intr_count[i],
                                               memory_order_relaxed);
                    kprintf("[tickless] cpu=%u stimer=%lu/s\n", i,
                            (unsigned long) (cur - stimer_last[i]));
                    stimer_last[i] = cur;
                }
                if (irqoff_class >= 0)
                    irqoff_open(irqoff_class);
            }
        }
#endif
    }

    if (preempt_prio > 0) {
        intrevent_preemption(preempt_prio + 1);
    }
    return NULL;
}

/* Keep the earliest of *best and cand, tagging its owner; record it in
 * cands[tag] when cands is set.
 */
static void deadline_min(uint64_t *best,
                         unsigned *who,
                         uint64_t cand,
                         unsigned tag,
                         uint64_t *cands)
{
    if (cands)
        cands[tag] = cand;
    if (cand < *best) {
        *best = cand;
        *who = tag;
    }
}

/* Earliest monotonic-ns deadline (arch_timer_now_ns base) idle must not sleep
 * past: the minimum over the timer wheel, the running RR slice, sporadic
 * replenishment, adjtime ticks, and the stall detector. Lock-free reads only,
 * so safe from idle and the clock ISR. All-ones means sleep indefinitely. owner
 * (diagnostic) receives the winning CLOCK_OWNER_* tag; cands, if set, is a
 * caller-initialized array indexed by CLOCK_OWNER_* that receives each
 * evaluated owner's candidate.
 */
uint64_t rdecl clock_next_deadline(systime_t *qtp,
                                   unsigned cpu,
                                   unsigned *owner,
                                   uint64_t *cands)
{
    uint64_t best = ~(uint64_t) 0;
    unsigned who = CLOCK_OWNER_NONE;
    uint64_t now = arch_timer_now_ns(qtp);

    /* Only the boot CPU's clock_handler drives these owners. */
    if (cpu == boot_cpunum) {
        uint64_t timer_dl;
        timer_next_deadline(&timer_dl);
        deadline_min(&best, &who, timer_dl, CLOCK_OWNER_TIMER, cands);

        uint64_t ss_due = __atomic_load_n(&ss_replenish_time, __ATOMIC_RELAXED);
        if (ss_due != SS_REPL_NONE)
            deadline_min(&best, &who, ss_due, CLOCK_OWNER_SS, cands);

        /* A converging adjtime needs a tick per nsec_inc. tick_count is read
         * unlocked; a stale read costs at most one extra or deferred wake.
         */
        if (qtp->adjust.tick_count && qtp->nsec_inc)
            deadline_min(&best, &who, now + qtp->nsec_inc, CLOCK_OWNER_TOD,
                         cands);

        deadline_min(&best, &who, stall_next_deadline(), CLOCK_OWNER_STALL,
                     cands);
    }

    /* Per-hart RR slice. clock_handler's round-half-up charge can trip the
     * slice up to half a tick early, so use that earliest expiry, (2*remain -
     * 1) * nsec_inc / 4. The idle thread is SCHED_RR but never needs
     * preempting; counting it would defeat tickless idle.
     */
    {
        thread_t *act = get_active_thread(cpu);

        if (act && act != pcpu_array[cpu].pc_idle_thp &&
            act->state == STATE_RUNNING && !kopt.nopreempt &&
            IS_SCHED_RR(act) && qtp->nsec_inc) {
            unsigned used = act->schedinfo.rr_ticks;
            uint64_t remain = used < RR_MAXTICKS ? RR_MAXTICKS - used : 0;
            uint64_t slice = remain ? (2 * remain - 1) * qtp->nsec_inc / 4 : 0;
            deadline_min(&best, &who, now + slice, CLOCK_OWNER_RR, cands);
        }
    }

    if (owner)
        *owner = who;
    return best;
}

/* No power-management idle hook is installed. */
void rdecl snap_time_wakeup(void) {}

void rdecl snap_time(uint64_t *tsp, int incl_tod)
{
    systime_t *qtp = qtimeptr;
    uint64_t now, adjust;

    /* Read the free-running counter, not qtp->nsec: under tickless idle
     * qtp->nsec freezes across a skipped-tick gap. clock_handler refreshes
     * qtp->nsec to this same base each tick, so sleeps stay consistent. Retry
     * if clock_settime moves nsec_tod_adjust, so REALTIME sees a consistent
     * pair.
     */
    do {
        adjust = qtp->nsec_tod_adjust;
        now = arch_timer_now_ns(qtp);
        if (now == (uint64_t) -1) {
            snap_time_wakeup();
        }
    } while (adjust != qtp->nsec_tod_adjust);
    *tsp = now;
    if (incl_tod) {
        *tsp += adjust;
    }
}

/* (val * mul) / div with a 64-bit intermediate. */
static unsigned long muldiv(unsigned long val,
                            unsigned long mul,
                            unsigned long div)
{
    return ((uint64_t) val * mul) / div;
}

#define NANO_SCALE (-9)

/* 10^factor, factor >= 0. */
static unsigned long scale_factor(int factor)
{
    unsigned long scale = 1;

    while (factor != 0) {
        scale *= 10;
        --factor;
    }
    return scale;
}

/* Set the tick period: program the timer load for nsec, record nsec_inc. */
void rdecl clock_resolution(unsigned long nsec)
{
    systime_t *qtp = qtimeptr;
    unsigned long scale;
    unsigned long timer_load;

    if ((qtp->flags & QTIME_FLAG_TIMER_ON_CPU0) && (get_cpunum() != 0)) {
        qtp->nsec_inc = nsec;
        SENDIPI(0, IPI_CLOCK_LOAD);
    } else {
        nsec += 1; /* Correct for rounding error on an exact specification. */

        if (qtp->timer_scale < NANO_SCALE) {
            scale = scale_factor((int) (NANO_SCALE - qtp->timer_scale));
            timer_load = muldiv(nsec, scale, qtp->timer_rate);
            nsec = muldiv(timer_load, qtp->timer_rate, scale);
        } else {
            scale = scale_factor((int) (qtp->timer_scale - NANO_SCALE));
            timer_load = nsec / (qtp->timer_rate * scale);
            if (timer_load == 0)
                timer_load = 1;
            nsec = timer_load * (qtp->timer_rate * scale);
        }
        qtp->timer_load = timer_load;
        qtp->nsec_inc = nsec;
        arch_timer_load(qtp);

        INTR_LOCK(&clock_slock);
        qtp->adjust.tick_count = 0;
        qtp->adjust.tick_nsec_inc = 0;
        INTR_UNLOCK(&clock_slock);

        /* Rounded below the settable minimum: lower it, so a saved period can
         * be restored.
         */
        if (nsec < tick_minimum)
            tick_minimum = nsec;
    }
}

/* Attach the clock handler and start the tick at *(unsigned long *) data nsec.
 * Runs once in single-threaded boot context, so interrupt_attach is
 * uncontested.
 */
void kext_clock_start(void *data)
{
    int level;
    int id;

    level = get_interrupt_level(NULL, (unsigned) qtimeptr->intr);
    if (level < 0) {
        kprintf("Illegal clock intr\n");
        crash();
    }
    id =
        interrupt_attach((unsigned) level, &clock_handler, 0,
                         RTMUX_INTR_FLAGS_PROCESS | RTMUX_INTR_FLAGS_NO_UNMASK);
    if (id >= 0) {
        clock_isr = vector_lookup(&interrupt_vector, (unsigned) id);
        interrupt_level[level].mask_count = 0;
        SETKSTATUS(get_active_thread(get_cpunum()), 0);
        clock_resolution(*(unsigned long *) data);
        timer_period();
    }
}

/* Start the system clock with an initial tick period of nsec. */
void clock_start(unsigned long nsec)
{
    if (_syspage_ptr->qtime.entry_size >=
        (offsetof(struct qtime_entry, nsec_stable) + sizeof(uint64_t))) {
        qtimeptr->flags |= QTIME_FLAG_CHECK_STABLE;
        nssptr = &qtimeptr->nsec_stable;
    }

    /* RISC-V startup never sets this: the machine timer is per-hart. */
    if (qtimeptr->flags & QTIME_FLAG_TIMER_ON_CPU0) {
        crash_halt(
            "clock_start: QTIME_FLAG_TIMER_ON_CPU0 set but no "
            "kernel-internal thread_ctl wrapper");
    }
    if (syscall_priv(__KSYS_PRIV_CLOCK_START, &nsec) < 0) {
        kprintf("clock intr failure (%d)\n", errno);
        crash();
    }
}
