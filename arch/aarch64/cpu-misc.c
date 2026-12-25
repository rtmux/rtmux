/* SPDX-License-Identifier: Apache-2.0 */
#include <core/globals.h>
#include <stdatomic.h>
#include <options.h>
#include <aarch64-board.h>
#ifdef CONFIG_ARM64_VIRT
#include <gicv2.h>
#endif
extern _Atomic int timer_drain_busy;
extern void aarch64_restore(CPU_REGISTERS *, uintptr_t)
    __attribute__((noreturn));
static void aarch64_set_timer(uint64_t when)
{
    __asm__ volatile(
        "msr cntv_cval_el0, %0; msr cntv_ctl_el0, %1; isb" ::"r"(when), "r"(1UL)
        : "memory");
}
void cpu_force_fpu_save(thread_t *t)
{
    (void) t;
}
void cpu_mutex_adjust(thread_t *t)
{
    (void) t;
}
uintptr_t next_instruction(CPU_REGISTERS *r)
{
    return r->pc + 4;
}
uint64_t clock_cycles(void)
{
    return r_time();
}
uint64_t cpu_clock_ticks(void)
{
    return r_time();
}
void halt(void)
{
    intr_disable();
    for (;;)
        cpu_halt();
}
void cpu_shutdown(void)
{
    halt();
}
void cpu_reboot(void)
{
    halt();
}
uint32_t smp_slot[PROCESSORS_MAX];
uint64_t smp_start_tick[PROCESSORS_MAX];

long cpu_start_hart(unsigned cpu, uintptr_t start)
{
#ifdef CONFIG_ARM64_VIRT
    /* PSCI CPU_ON takes an MPIDR and the physical secondary entry. */
    register uint64_t x0 __asm__("x0") = 0xc4000003;
    register uint64_t x1 __asm__("x1") = cpu;
    register uint64_t x2 __asm__("x2") = start;
    register uint64_t x3 __asm__("x3") = 0;
    __asm__ volatile("dsb sy; hvc #0"
                     : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3)
                     :
                     : "memory", "cc");
    return (long) x0;
#else
    volatile uint64_t *release = (void *) (KERNEL_VIRT_BASE + 0xd8 + cpu * 8);
    *release = start;
    __asm__ volatile("dc cvac,%0; dsb sy; sev" ::"r"(release) : "memory");
    return 0;
#endif
}

unsigned cpu_start_others(uintptr_t start)
{
    if (start == ~0UL)
        return 0;
    start -= KERNEL_VIRT_BASE;
    for (unsigned cpu = 1; cpu < num_processors; cpu++) {
        smp_start_tick[cpu] = cpu_clock_ticks();
        __atomic_store_n(&smp_slot[cpu], SMP_SLOT_OPEN, __ATOMIC_RELEASE);
#ifdef CONFIG_DEBUG_INJECT
        if (smp_inject(cpu, "rtmux.inject=hart-start-fail")) {
            __atomic_store_n(&smp_slot[cpu], SMP_SLOT_ABANDONED,
                             __ATOMIC_RELEASE);
            continue;
        }
        if (smp_inject(cpu, "rtmux.inject=hart-start-late"))
            continue;
#endif
        long ret = cpu_start_hart(cpu, start);

        if (ret != 0 && ret != -4) { /* PSCI ALREADY_ON */
            kprintf("cpu_start_others: cpu %u failed: %ld\n", cpu, ret);
            __atomic_store_n(&smp_slot[cpu], SMP_SLOT_ABANDONED,
                             __ATOMIC_RELEASE);
        }
    }
    return 0;
}
static void aarch64_send_ipi(unsigned cpu)
{
    __asm__ volatile("dsb ishst" ::: "memory");
#ifdef CONFIG_ARM64_VIRT
    GICD(GICD_SGIR) = (1U << (16 + cpu)) | GIC_IPI;
#else
    *(volatile uint32_t *) (KERNEL_VIRT_BASE + 0x40000080 + cpu * 16) = 1;
#endif
}

void send_ipi(unsigned cpu, int cmd)
{
    if (num_processors <= 1 || cpu >= num_processors)
        return;
    if (!cpu_in_mask(__atomic_load_n(&legal_cpu_bitmask, __ATOMIC_RELAXED),
                     cpu)) {
        atomic_fetch_add_explicit(&pcpu_array[cpu].pc_ipi_refused, 1,
                                  memory_order_relaxed);
        return;
    }
    atomic_fetch_or_explicit(&pcpu_array[cpu].pc_ipicmds, (unsigned) cmd,
                             memory_order_release);
    if (get_pcpu()->pc_sched_depth) {
        get_pcpu()->pc_ipi_defer |= 1ULL << cpu;
        return;
    }
    aarch64_send_ipi(cpu);
}

void send_ipi_deferred(uint64_t cpus)
{
    for (unsigned cpu = 0; cpus; cpu++, cpus >>= 1)
        if (cpus & 1)
            aarch64_send_ipi(cpu);
}

_Atomic uint64_t icache_remote_syncs;

bool cpu_icache_sync_all(void)
{
    uint64_t others = cpu_online_snapshot() & ~(1ULL << get_cpunum());

    cpu_icache_sync();
    if (others)
        atomic_fetch_add_explicit(&icache_remote_syncs, 1,
                                  memory_order_relaxed);
    return others != 0;
}
void smp_flush_tlb(void)
{
    cpu_tlb_flush();
}
void idle_run_thread(thread_t *t)
{
    aarch64_restore(&t->reg, ksys_stack[get_cpunum()]);
}
void cpu_syspage_init(void) {}

void cpu_thread_init(thread_t *act, thread_t *thp, int align)
{
    (void) act;
    (void) align;

    memset(&thp->reg, 0, sizeof(thp->reg));

    thp->reg.tls = (uintptr_t) thp->un.lcl.tls;

    thp->reg.pstate = 5;
}

void cpu_thread_waaa(thread_t *thp)
{
    thp->reg.tls = (uintptr_t) thp->un.lcl.tls;

    thp->reg.gpr[AARCH64_REG_A0] = (uintptr_t) thp->un.lcl.tls->__arg;

    if (thp->un.lcl.tls->__exitfunc)
        thp->reg.gpr[AARCH64_REG_RA] = (uintptr_t) thp->un.lcl.tls->__exitfunc;
}

void cpu_thread_priv(thread_t *thp)
{
    (void) thp;
}

void cpu_thread_destroy(thread_t *thp)
{
    (void) thp;
}

void cpu_thread_align_fault(thread_t *thp)
{
    (void) thp;
}

void cpu_intr_attach(interrupt_t *itp, thread_t *thp)
{
    (void) thp;

    /* Both boards route peripheral interrupts to CPU0. */
    if (interrupt_level[itp->level].info->vector_base == 32)
        itp->owner_hart = 0;
}

int aarch64_console_irq_owned(void)
{
    if (!interrupt_level)
        return 0;
    int level = get_interrupt_level(NULL, 32 + ARM64_UART_IRQ);

    /* Only test the head for presence, without dereferencing it. Detachment
     * releases console input back to the boot console after the last owner.
     */
    return level >= 0 && __atomic_load_n(&interrupt_level[level].queue,
                                         __ATOMIC_ACQUIRE) != NULL;
}

void cpu_greg_load(thread_t *thp, CPU_REGISTERS *regs)
{
    uint64_t pstate = thp->reg.pstate;

    memcpy(&thp->reg, regs, __builtin_offsetof(AARCH64_CPU_REGISTERS, fpu));
    /* NZCV only. The kernel owns the mode, DAIF and remaining bits. */
    thp->reg.pstate = (pstate & ~0xf0000000UL) | (regs->pstate & 0xf0000000UL);
}

void cpu_invoke_func(thread_t *thp, uintptr_t addr)
{
    SETKIP(thp, addr);
}

void cpu_thread_enter_umode(thread_t *thp)
{
    uintptr_t saved_pc = thp->reg.pc;
    uintptr_t saved_sp = REGSP(&thp->reg);

    memset(&thp->reg.gpr, 0, sizeof(thp->reg.gpr));

    thp->reg.pc = saved_pc;
    SETREGSP(&thp->reg, saved_sp);
    thp->reg.gpr[0] = saved_sp;

    thp->reg.tls = (uintptr_t) thp->un.lcl.tls;

    thp->reg.pstate = 0;
    memset(&thp->reg.fpu, 0, sizeof(thp->reg.fpu));

    if (thp->fpudata) {
        fpu_drop_claims(thp);
        memset(FPUDATA_PTR(thp->fpudata), 0, sizeof(FPU_REGISTERS));
    }
}

unsigned arch_timer_value(struct qtime_entry *qtp)
{
    (void) qtp;
    return 0;
}

static uint64_t timer_base_cycle;
static uint64_t timer_base_nsec;

static _Atomic uint32_t timer_base_seq;

uint64_t arch_timer_now_ns(struct qtime_entry *qtp)
{
    uint64_t cyc, nsec;
    uint32_t s;

    if (qtp->timer_scale != -9)
        return qtp->nsec;
    do {
        s = atomic_load_explicit(&timer_base_seq, memory_order_acquire);
        cyc = timer_base_cycle;
        nsec = timer_base_nsec;
        atomic_thread_fence(memory_order_acquire);
    } while ((s & 1u) ||
             s != atomic_load_explicit(&timer_base_seq, memory_order_relaxed));
    return nsec +
           timebase_scale_fast(r_time() - cyc, qtp->ns_mult, qtp->ns_pre);
}

/* A delta in ns as timer ticks: rounded up so the timer never fires early,
 * clamped before the round-up so a huge delta cannot wrap, and at least 1.
 */
static uint64_t timer_delta_cycles(struct qtime_entry *qtp, uint64_t delta_ns)
{
    uint64_t cycles = timebase_ns_to_ticks_up(
        delta_ns, qtp->cyc_mult, qtp->cyc_pre, qtp->cycles_per_sec);

    return cycles ? cycles : 1;
}

#define TIMER_BACKLOG_DELTA_NS 100000ULL
extern volatile uint8_t timer_backlog;

#define IDLE_MAX_SLEEP_NS 50000000ULL

static void arch_timer_program_next(struct qtime_entry *qtp, int idle)
{
    uint64_t delta_ns = qtp->nsec_inc;
    uint64_t next;

    /* Idle reprogram: a hart with no runnable work sleeps until the composite
     * deadline (timer wheel, sporadic replenishment, TOD convergence, stall
     * watchdog on the boot CPU; the running RR slice per hart) instead of the
     * fixed nsec_inc heartbeat, but never longer than IDLE_MAX_SLEEP_NS. The
     * cap is a liveness backstop: a hart that slept only to a far composite
     * deadline (or forever) and relied solely on a cross-hart IPI to wake can
     * miss that wakeup under a rare SMP race and strand a freshly readied or
     * migrated thread, since the old periodic tick that used to rescue it is
     * gone. Normal wakeups still arrive immediately by IPI or device IRQ; the
     * cap only bounds the pathological miss, so a quiet hart drops from the
     * nsec_inc rate to at most 1e9 / IDLE_MAX_SLEEP_NS interrupts per second
     * rather than to zero.
     */
    if (idle) {
        uint64_t now = arch_timer_now_ns(qtp);
        uint64_t horizon = now + IDLE_MAX_SLEEP_NS;

        next = clock_next_deadline(qtp, get_cpunum(), NULL, NULL);
        if (next == ~(uint64_t) 0 || next > horizon)
            next = horizon;

        /* An already-overdue deadline arms a bounded short delta rather than a
         * near-zero one, matching the periodic path's anti-livelock reasoning
         * below: the idle hart wakes promptly to service it without spinning.
         */
        delta_ns = next > now ? next - now : TIMER_BACKLOG_DELTA_NS;
        atomic_or_64(&qtp->flags, QTIME_FLAG_TICKLESS);
        aarch64_set_timer(
            timebase_deadline(r_time(), timer_delta_cycles(qtp, delta_ns)));
        return;
    }

    if (get_cpunum() == boot_cpunum) {
        uint64_t now = arch_timer_now_ns(qtp);
        timer_next_deadline(&next);

        /* Trim the next interrupt down to an upcoming deadline, but only when
         * it is still in the future. Do NOT special-case an overdue deadline
         * with a near-zero delta to "fire immediately": clock_handler() rearms
         * the timer at its top, before the in_kernel_context() bailout, so when
         * the boot CPU is mid-kernel-call (timer_expiry deferred) a ~1-cycle
         * delta re-fires before the interrupted call can advance — a livelock.
         * An overdue timer instead falls back to nsec_inc and fires at the next
         * tick that finds the CPU outside the kernel (<= one period late). The
         * trim-down path is self-limiting: as `now` reaches `next` it stops
         * trimming and reverts to nsec_inc.
         */
        if (next != ~(uint64_t) 0 && next > now && next - now < delta_ns)
            delta_ns = next - now;

        /* An overdue deadline met inside a kernel call (a tick or an
         * IPI_CLOCK_LOAD taken there) is expired at the call's exit
         * (clock_catch_up), not a tick later.
         */
        if (next != ~(uint64_t) 0 && next <= now && in_kernel_context() &&
            qtp->timer_scale == -9)
            atomic_store_explicit(&clock_boot_missed, 1, memory_order_release);

        /* A backlog from the fire cap: come back in TIMER_BACKLOG_DELTA_NS to
         * drain the rest, rather than waiting a full tick. Bounded, so no
         * re-entry livelock if this fires mid-kernel-call.
         */
        if (timer_backlog && delta_ns > TIMER_BACKLOG_DELTA_NS)
            delta_ns = TIMER_BACKLOG_DELTA_NS;
    }

    /* qtp->flags lives in the shared syspage and is updated by every CPU on
     * every reprogram; use atomic RMW so a sibling CPU's update can't clobber
     * unrelated flag bits.
     */
    atomic_clr_64(&qtp->flags, QTIME_FLAG_TICKLESS);
    aarch64_set_timer(
        timebase_deadline(r_time(), timer_delta_cycles(qtp, delta_ns)));
}

int arch_timer_reload(struct qtime_entry *qtp)
{
    if (!kopt.disable_timer)
        arch_timer_program_next(qtp, 0);
    return 1;
}

int arch_timer_load(struct qtime_entry *qtp)
{
    if (!kopt.disable_timer) {
        int en = intr_get();
        interrupt_disable();

        atomic_fetch_add_explicit(&timer_base_seq, 1u, memory_order_release);
        atomic_thread_fence(memory_order_release);
        timer_base_cycle = r_time();
        timer_base_nsec = qtp->nsec;
        atomic_thread_fence(memory_order_release);
        atomic_fetch_add_explicit(&timer_base_seq, 1u, memory_order_release);
        arch_timer_program_next(qtp, 0);

        if (en)
            interrupt_enable();
    }
    return 1;
}

static bool idle_claim(unsigned cpu, thread_t *thp)
{
    unsigned long sie = kspinlock_lock_irqsave(&LOCAL_DPP->lock);
    bool ours = thp->state == STATE_RUNNING;

    if (ours) {
        sched_account_restart(thp); /* idle time is billed to nobody */
        set_active_thread(cpu, thp);
    }
    kspinlock_unlock_irqrestore(&LOCAL_DPP->lock, sie);
    return ours;
}

void cpu_idle(unsigned cpu)
{
    /* TPIDR_EL1 is invariant per CPU (set once at bootstrap, never reassigned
     * in EL1), so thread migration cannot leave it stale. ksys_exit's
     * idle-fallback path stamps tp = &pcpu_array[cpu] before tail-calling here.
     */

    /* A secondary CPU's first entry commits it to joining (see SMP_SLOT_* in
     * decls.h) by moving its slot from ARRIVED to JOINED. Anything else means
     * kext_smp_bringup() abandoned the slot after _smpstart claimed it: park,
     * with interrupts still off, before publishing pc_alive, so nothing ever
     * sees this CPU. The boot CPU (slot CLOSED) and later entries (pc_alive
     * already set) skip the commit.
     */
    if (cpu != boot_cpunum &&
        !__atomic_load_n(&pcpu_array[cpu].pc_alive, __ATOMIC_RELAXED)) {
        uint32_t st = SMP_SLOT_ARRIVED;

        if (!__atomic_compare_exchange_n(&smp_slot[cpu], &st, SMP_SLOT_JOINED,
                                         false, __ATOMIC_ACQ_REL,
                                         __ATOMIC_ACQUIRE))
            halt();
#ifdef CONFIG_DEBUG_INJECT
        smp_inject_ap_crash(cpu);
#endif
    }

    /* Discard every translation cached during _smpstart bring-up before we
     * publish pc_alive. cpu_tlb_flush_complete() skips not-yet-alive harts in
     * its cross-hart shootdown; this TLBI is the other half of that contract —
     * once a hart is alive its TLB holds nothing stale, so a concurrent flusher
     * that skipped it (saw pc_alive == false) left no stale entry behind.
     * _smpstart already invalidates its TLB right after writing TTBR0; this
     * covers anything walked between that point and here.
     */
    cpu_tlb_flush();
    __atomic_or_fetch(&online_cpu_mask, 1ULL << cpu, __ATOMIC_RELEASE);
    __atomic_store_n(&pcpu_array[cpu].pc_alive, true, __ATOMIC_RELEASE);

    for (;;) {
        /* IRQs stays off in this loop except across the wfi window below (see
         * above). Not every way in disables it first: kernel_exit runs with
         * interrupts on and reaches here when it abandons a dead current
         * thread. An IPI taken during the idle picks is cleared without
         * readying anything here, and the hart then sleeps on the thread that
         * IPI announced until the IDLE_MAX_SLEEP_NS backstop.
         */
        interrupt_disable();

        /* Idle state convention: while we're in this loop (no real thread has
         * the CPU), the idle thread for this CPU is conceptually RUNNING. The
         * state field is flipped to READY just before we dispatch a real thread
         * below, so /proc readers reflect the real picture.
         */
        if (pcpu_array[cpu].pc_idle_thp)
            pcpu_array[cpu].pc_idle_thp->state = STATE_RUNNING;

        /* If a thread was already mark_running()'d for us before we entered the
         * loop (the EL0 roottask bring-up path does this from kernel context,
         * with no trap-return to consume actives[]), dispatch it directly —
         * idle_pick_thread won't find it because it's not on the dispatch
         * queue.
         */
        {
            thread_t *pre = get_active_thread(cpu);
            if (pre && pre != pcpu_array[cpu].pc_idle_thp &&
                pre->state == STATE_RUNNING) {
                if (pcpu_array[cpu].pc_idle_thp)
                    pcpu_array[cpu].pc_idle_thp->state = STATE_READY;
                pcpu_array[cpu].pc_active_prp = pre->process;
                pre->runcpu = cpu;
                if (!kopt.disable_timer)
                    arch_timer_reload(qtimeptr);
                in_kcall_inc();
                in_kcall_phase(IN_KCALL_PHASE_DISPATCH);
                kernel_exit();
                /* not reached — kernel_exit decrements in_kcall. */
            }
        }

        /* A debug-inject idle hold dispatches nothing here for a while. */
        thread_t *thp = inject_idle_hold(cpu) ? NULL : idle_pick_thread(cpu);
        if (thp) {
            if (!thp->process) {
                kprintf(
                    "FATAL: cpu_idle cpu=%u picked thread %p tid=%d "
                    "process=NULL\n",
                    cpu, (void *) thp, thp->tid);
                crash();
            }

            /* thp->state and thp->runcpu were set under sched_slock inside
             * idle_pick_thread() — don't re-write here. The per-CPU slots below
             * are single-writer (this CPU only).
             */
            if (!idle_claim(cpu, thp))
                continue; /* stopped or torn down since the pick */

            /* Idle is displaced by a real thread now that the claim held. Flip
             * its state to READY so /proc readers show it in the
             * runqueue-visible ready bucket.
             */
            if (pcpu_array[cpu].pc_idle_thp)
                pcpu_array[cpu].pc_idle_thp->state = STATE_READY;
            pcpu_array[cpu].pc_active_prp = thp->process;

            if (!kopt.disable_timer)
                arch_timer_reload(qtimeptr);

            in_kcall_inc();
            in_kcall_phase(IN_KCALL_PHASE_DISPATCH);
            kernel_exit();

            /* kernel_exit never returns — the thread resumes from its saved
             * context and eventually re-enters cpu_idle when it blocks and no
             * other thread is runnable. kernel_exit decrements in_kcall before
             * __kernel_restore.
             */
        } else {
            /* Nothing to dispatch: this hart is going idle. Point its active
             * slot at the (permanent, never-freed) idle thread so pc_curthread
             * does not lag, still naming the last real thread we ran. A stale
             * pc_curthread on an idle hart is the freed-active UAF: when that
             * last thread is later destroyed, the destroyer's guards see this
             * hart "still running" it and either defer forever or free it out
             * from under our next trap. The idle thread is never freed, so the
             * free-site check (in thread_destroy) can never match it.
             */
            if (pcpu_array[cpu].pc_idle_thp)
                set_active_thread(cpu, pcpu_array[cpu].pc_idle_thp);

            /* Deferred-timer-work drain — same as kernel_exit. timer_pending
             * needs INKERNEL_NOW set, so bump in_kcall to satisfy that.
             * Sigevents from IRQs deliver inline from their producer, so no
             * IRQ-side drain is needed here.
             *
             * CAS-claim (timer_drain_busy): only one hart at a time enters
             * timer_pending; others see the busy flag and skip, avoiding a
             * multi-hart livelock on the timer queue.
             */
            int expected = 0;
            if (timer_ops_delayed &&
                atomic_compare_exchange_strong_explicit(
                    &timer_drain_busy, &expected, 1, memory_order_acq_rel,
                    memory_order_acquire)) {
                in_kcall_inc();
                in_kcall_phase(IN_KCALL_PHASE_TIMER);
                interrupt_enable();
                timer_pending();
                interrupt_disable();
                in_kcall_dec();
                atomic_store_explicit(&timer_drain_busy, 0,
                                      memory_order_release);
                continue;
            }

            /* Reaps a long grace period left queued (thread_destroy): finish
             * those whose grace period has passed, as kernel_exit does. Inside
             * a counted kernel call, as the timer drain is, but with interrupts
             * kept off: the nesting depth is held so the reap's lock pairs do
             * not turn them on. Any left wait for the next look, here or at a
             * kernel_exit.
             */
            if (__atomic_load_n(&thread_reap_list, __ATOMIC_RELAXED)) {
                in_kcall_inc();
                in_kcall_phase(IN_KCALL_PHASE_DISPATCH);
                pcpu_array[cpu].pc_kspin_depth++;
                thread_reap_poll();
                pcpu_array[cpu].pc_kspin_depth--;
                in_kcall_dec();
            }

            /* Clear the per-CPU pending-preempt-prio before we wfi. An IRQ that
             * fires during the wfi delivers its sigevent inline (no queue), so
             * the bit is restored fresh by the trap if a wakeup happens.
             */
            pcpu_array[cpu].pc_pending_preempt_prio = 0;

            /* Drop to the long-lived roottask (pid 1) address space before
             * sleeping. Otherwise an idle hart retains the last user thread's
             * as, and when that process later exits the shutdown path must
             * chase us off the dying pgdir via a cross-hart IPI. Releasing the
             * as here, in our own context, lets the shutdown path's "still on
             * the dying as?" test never match an idle hart. roottask's pgdir is
             * never freed during normal operation, and the kernel is mapped
             * high-half in every as, so this loop keeps running. Guarded so we
             * only pay the TTBR0 write + TLBI on the user->idle transition, not
             * every wfi. (Skipped before roottask exists, or before its address
             * space is ready.)
             */
            if (roottask_prp && roottask_prp->memory &&
                pcpu_array[cpu].pc_as_prp != roottask_prp) {
                vm_ops->as(roottask_prp, &pcpu_array[cpu].pc_as_prp);
            }

            /* A sporadic replenishment is due and no hart has run the resched
             * that applies it: one that idles runs none. This hart's timer was
             * armed for it (clock_next_deadline), so apply it here, as the
             * settle below is made, and arm the timer for the next one. Once a
             * pass: an entry the call leaves, of a thread on its way out of the
             * policy, is not waited for. Interrupts are on between two
             * entries, as in the timer drain above. Not on a single hart, for
             * the reason given at the settle below.
             */
#if CONFIG_PROCESSORS_MAX > 1
            uint64_t ss_due =
                __atomic_load_n(&ss_replenish_time, __ATOMIC_RELAXED);

            if (cpu == boot_cpunum && ss_due != SS_REPL_NONE &&
                ss_due <= arch_timer_now_ns(qtimeptr)) {
                in_kcall_inc();
                in_kcall_phase(IN_KCALL_PHASE_DISPATCH);
                interrupt_enable();
                (void) sched_ss_adjust();
                interrupt_disable();
                in_kcall_dec();
            }
#endif

            /* Arm a periodic tick before sleeping. The idle STIMER path in
             * trap-handler.c does not re-arm the timer, so without this an idle
             * hart's timer would fire only once (from its last dispatch) and
             * the hart would sleep in wfi with no heartbeat, rousable only by
             * an IPI. Re-arming on every wfi-entry guarantees an idle hart
             * wakes within one timer_load and runs the trap-entry IPI pre-drain
             * — dropping a dying as, picking up a freshly-readied thread —
             * without depending on the IPI itself to wake the hart.
             */
            if (!kopt.disable_timer)
                arch_timer_program_next(qtimeptr, 1);

            /* Final re-pick before sleeping — closes an idle lost-wakeup race.
             * Between idle_pick_thread() at the top of the loop and here, the
             * idle prologue (timer drain, as drop, timer arm) runs with
             * interrupts disabled. Another hart can ready a thread onto THIS
             * hart's dispatch and SENDIPI(cpu, IPI_RESCHED) during that window;
             * the IPI is then delivered by the interrupt_enable() below and its
             * pending bit cleared, so a plain wfi would sleep with a runnable
             * thread stranded on our queue until the next coarse timer tick
             * (or, under a long tick, far longer). Re-pick with interrupts
             * still disabled and dispatch instead of sleeping.
             * idle_pick_thread() honours runmask, so this cannot spin on an
             * unpickable thread. It leaves IRQs as it finds it, and the
             * prologue above (as switch, timer arm) can take and drop plain
             * kspinlocks, which turn IRQs back on: disable it again so the IPI
             * of a thread readied after the pick's scan stays pending for the
             * wfi below.
             */
            interrupt_disable();

            /* A departure an interrupt delivered since the last pass (in the
             * wfi window below, or in the prologue's lock pairs) left its
             * server's priority stale on this hart. Settle it before sleeping:
             * the hart may not dispatch a thread for a long time, and nothing
             * else on it would. From here to the wfi interrupts stay off, so no
             * new one can be queued unseen, and the re-pick below sees a thread
             * the settle readied. Not on a single hart: there a priority change
             * swaps the changed thread with the active one, the idle thread
             * here, and a stale loan matters only once a thread is runnable,
             * which this hart then dispatches through kernel_exit, settling
             * first.
             */
#if CONFIG_PROCESSORS_MAX > 1
            if (atomic_load_explicit(&prio_defer_pending[cpu],
                                     memory_order_relaxed)) {
                (void) inject_idle_hold(cpu); /* may begin one now */
                in_kcall_inc();
                in_kcall_phase(IN_KCALL_PHASE_DISPATCH);
                (void) idle_settle_deferred(cpu);
                in_kcall_dec();
            }
#endif
            {
                thread_t *late =
                    inject_idle_hold(cpu) ? NULL : idle_pick_thread(cpu);
                if (late) {
                    if (!late->process)
                        crash();
                    if (!idle_claim(cpu, late))
                        continue;
                    if (pcpu_array[cpu].pc_idle_thp)
                        pcpu_array[cpu].pc_idle_thp->state = STATE_READY;
                    pcpu_array[cpu].pc_active_prp = late->process;
                    if (!kopt.disable_timer)
                        arch_timer_reload(qtimeptr);
                    in_kcall_inc();
                    in_kcall_phase(IN_KCALL_PHASE_DISPATCH);
                    kernel_exit(); /* not reached */
                }
            }

            /* No thread, no pending events: sleep until interrupt. wfi runs
             * with interrupts still masked (DAIF.I=1): AArch64 resumes wfi on
             * any locally enabled pending interrupt regardless of the global
             * enable, so a reschedule IPI that lands between the final re-pick
             * above and here stays pending and wakes wfi immediately, instead
             * of being taken by a handler that returns straight into wfi and
             * then sleeps on a stranded thread until the
             * IDLE_MAX_SLEEP_NS-capped STIMER backstop fires. After waking,
             * open a window so the pending interrupt is actually serviced
             * (readying threads, PLIC claim/complete), then loop to re-pick.
             */
            rcu_sched_quiescent();
            __asm__ volatile("wfi" ::: "memory");
            interrupt_enable();
            interrupt_disable();
        }
    }
}

void mmu_set_domain(unsigned domain)
{
    (void) domain;
}

int rdecl cpu_debug_sstep(debug_t *dep, thread_t *thp)
{
    (void) dep;
    (void) thp;
    return 0;
}

int rdecl cpu_debug_brkpt(debug_t *dep, breakpoint_t *bpp)
{
    (void) dep;
    (void) bpp;
    return 0;
}

void rdecl cpu_debug_attach_brkpts(debug_t *dep)
{
    (void) dep;
}

void rdecl cpu_debug_detach_brkpts(debug_t *dep)
{
    (void) dep;
}

int rdecl cpu_debug_fault(debug_t *dep,
                          thread_t *thp,
                          siginfo_t *info,
                          unsigned *pflags)
{
    (void) dep;
    (void) thp;
    (void) info;
    (void) pflags;
    return 0;
}

int rdecl cpu_debug_get_altregs(thread_t *thp, debug_altreg_t *regs)
{
    (void) thp;
    (void) regs;
    return ENOSYS;
}

int rdecl cpu_debug_set_altregs(thread_t *thp, debug_altreg_t *regs)
{
    (void) thp;
    (void) regs;
    return ENOSYS;
}

int rdecl cpu_debug_set_perfregs(thread_t *thp, debug_perfreg_t *regs)
{
    (void) thp;
    (void) regs;
    return ENOSYS;
}

int rdecl cpu_debug_get_perfregs(thread_t *thp, debug_perfreg_t *regs)
{
    (void) thp;
    (void) regs;
    return ENOSYS;
}

unsigned cpu_perfreg_id(void)
{
    return 0;
}

void rdecl cpu_save_perfregs(void *regs)
{
    (void) regs;
}

void rdecl cpu_restore_perfregs(void *regs)
{
    (void) regs;
}

void rdecl cpu_free_perfregs(thread_t *thp)
{
    (void) thp;
}

void rdecl cpu_debug_init_perfregs(void) {}

extern unsigned hart_ids[];

unsigned num_processors;
void cpu_board_interrupt_init(void) {}
void aarch64_secondary_entry(unsigned cpu)
{
    extern void init_traps(void), init_cpu(void);
    cpu_set_kernel_tp(&pcpu_array[cpu]);
    pcpu_array[cpu].pc_cpu = cpu;
    uint32_t state =
        __atomic_exchange_n(&smp_slot[cpu], SMP_SLOT_ARRIVED, __ATOMIC_ACQ_REL);
    if (state != SMP_SLOT_OPEN)
        halt();
    init_traps();
    init_cpu();
    extern void aarch64_idle_enter(unsigned, uintptr_t)
        __attribute__((noreturn));
    aarch64_idle_enter(cpu, ksys_stack[cpu]);
}
