/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/* RISC-V CPU-specific kernel functions. */

#include <core/globals.h>
#include <sys/storage.h>
#include <sbi.h>
#include <cpu-inline.h>
#include <stdatomic.h>

static void arch_timer_program_next(struct qtime_entry *qtp, int idle);

void cpu_syspage_init(void)
{
}

/* Must be called before SETKIP/SETKSP: the memset clears pc and sp too.
 * object_alloc does not zero thread structs. Threads start in S-mode (SPP=1);
 * cpu_thread_enter_umode() clears SPP for user threads.
 */
void cpu_thread_init(thread_t *act, thread_t *thp, int align)
{
    (void) act;
    (void) align;

    memset(&thp->reg, 0, sizeof(thp->reg));
    thp->reg.gpr[RISCV_REG_TP] = (uintptr_t) thp->un.lcl.tls;
    thp->reg.sstatus = SSTATUS_SPP | SSTATUS_SPIE | SSTATUS_SUM;
}

void cpu_thread_waaa(thread_t *thp)
{
    thp->reg.gpr[RISCV_REG_TP] = (uintptr_t) thp->un.lcl.tls;
    thp->reg.gpr[RISCV_REG_A0] = (uintptr_t) thp->un.lcl.tls->__arg;

    /* Returning from the start function lands in __exitfunc. */
    if (thp->un.lcl.tls->__exitfunc)
        thp->reg.gpr[RISCV_REG_RA] = (uintptr_t) thp->un.lcl.tls->__exitfunc;
}

/* RISC-V privilege is mode-based, not a per-thread flag. */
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
    (void) itp;
    (void) thp;
}

/* No privileged bits live in the general register set. */
void cpu_greg_load(thread_t *thp, CPU_REGISTERS *regs)
{
    thp->reg = *regs;
}

void cpu_invoke_func(thread_t *thp, uintptr_t addr)
{
    SETKIP(thp, addr);
}

/* Repurpose a thread that ran the kernel ELF loader in S-mode as a user-mode
 * thread: zero the GPRs (they hold kernel addresses from the loader) but keep
 * the pc and sp process_startup set, and make sret enter U-mode.
 */
void cpu_thread_enter_umode(thread_t *thp)
{
    uintptr_t saved_pc = thp->reg.pc;
    uintptr_t saved_sp = REGSP(&thp->reg);

    memset(&thp->reg.gpr, 0, sizeof(thp->reg.gpr));
    thp->reg.pc = saved_pc;
    SETREGSP(&thp->reg, saved_sp);
    thp->reg.gpr[RISCV_REG_TP] = (uintptr_t) thp->un.lcl.tls;

    /* FS=Off: FP traps until the first FP instruction loads the context
     * (fpu_first_use), so a thread that never uses FP never owns the registers.
     */
    thp->reg.sstatus = SSTATUS_SPIE | SSTATUS_SUM | SSTATUS_FS_OFF;

    /* A new image must not see the old one's f0-f31 or fcsr (exec reuses the
     * thread): zero its save area and drop its claim on any hart's registers,
     * so the first FP instruction loads zeros.
     */
    if (thp->fpudata) {
        fpu_drop_claims(thp);
        memset(FPUDATA_PTR(thp->fpudata), 0, sizeof(FPU_REGISTERS));
    }
}

/* Returns the character, or a negative SBI error if none is available. */
int cpu_console_getc(void)
{
    return sbi_ecall_console_getc();
}

/* SBI SRST, falling back to the SBI v0.1 shutdown call if SRST fails. */
void cpu_reboot(void)
{
    sbi_system_reset(SBI_SRST_RESET_TYPE_COLD_REBOOT,
                     SBI_SRST_RESET_REASON_NONE);
    SBI_ECALL_0(SBI_EXT_0_1_SHUTDOWN);
}

void cpu_shutdown(void)
{
    sbi_system_reset(SBI_SRST_RESET_TYPE_SHUTDOWN, SBI_SRST_RESET_REASON_NONE);
    SBI_ECALL_0(SBI_EXT_0_1_SHUTDOWN);
}

uint32_t smp_slot[PROCESSORS_MAX];
uint64_t smp_start_tick[PROCESSORS_MAX]; /* rdtime when the start was asked */

static void smp_slot_open(unsigned cpu)
{
    smp_start_tick[cpu] = cpu_clock_ticks();
    __atomic_store_n(&smp_slot[cpu], SMP_SLOT_OPEN, __ATOMIC_RELEASE);
}

/* Start an already configured logical CPU at a physical entry address. */
long cpu_start_hart(unsigned cpu, uintptr_t start)
{
    extern unsigned hart_ids[];
    return sbi_hart_start(hart_ids[cpu], start, cpu);
}

/* Start cpu's hart at physical address start via SBI HSM, passing cpu as the
 * opaque word _smpstart reads in a1. A hart that fails to start has its slot
 * abandoned at once.
 */
static void cpu_start_one(unsigned cpu, uintptr_t start)
{
    extern unsigned hart_ids[];
    unsigned hart = hart_ids[cpu];
    long ret;

    smp_slot_open(cpu);
#ifdef CONFIG_DEBUG_INJECT
    if (smp_inject(cpu, "rtmux.inject=hart-start-fail"))
        ret = SBI_ERR_FAILED;
    else
#endif
        ret = sbi_hart_start(hart, start, cpu);
    if (ret == SBI_SUCCESS) {
        kprintf("cpu_start_others: hart %u (cpu %u) started\n", hart, cpu);
    } else if (ret != SBI_ERR_ALREADY_AVAILABLE) {
        kprintf("cpu_start_others: hart %u (cpu %u) failed: %ld\n", hart, cpu,
                ret);
        __atomic_store_n(&smp_slot[cpu], SMP_SLOT_ABANDONED, __ATOMIC_RELEASE);
    }
}

/* start = _smpstart, or ~0UL for shutdown (no-op). Returns the number of harts
 * started outside the scheduler (the monitor hart), which kext_smp_bringup
 * counts as online.
 */
unsigned cpu_start_others(uintptr_t start)
{
    unsigned extra = 0;

    if (start == ~0UL)
        return 0;

    if (CPU_VADDR_IN_RANGE(start))
        start = CPU_V2P(start);

    for (unsigned i = 0; i < num_processors && i < PROCESSORS_MAX; i++) {
        if (i == get_cpunum())
            continue;
#ifdef CONFIG_DEBUG_INJECT
        if (smp_inject(i, "rtmux.inject=hart-start-late")) {
            /* Leave the slot open but the hart stopped; kext_smp_bringup()
             * starts it after giving up on it.
             */
            smp_slot_open(i);
            continue;
        }
#endif
        cpu_start_one(i, start);
    }

#ifdef CONFIG_MONITORING_KTHREAD
    if (monitor_hart_id != ~0U) {
        uintptr_t mstart = (uintptr_t) _monitor_start;
        if (CPU_VADDR_IN_RANGE(mstart))
            mstart = CPU_V2P(mstart);
        long ret = sbi_hart_start(monitor_hart_id, mstart, monitor_hart_id);
        if (ret == SBI_SUCCESS || ret == SBI_ERR_ALREADY_AVAILABLE)
            extra++;
        if (ret == SBI_SUCCESS)
            kprintf("cpu_start_others: monitor hart %u started\n",
                    monitor_hart_id);
        else if (ret != SBI_ERR_ALREADY_AVAILABLE)
            kprintf("cpu_start_others: monitor hart %u failed: %ld\n",
                    monitor_hart_id, ret);
    }
#endif
    return extra;
}

/* The caller has checked that thp's context is the one loaded on this hart. */
void cpu_force_fpu_save(thread_t *thp)
{
    if (thp->fpudata)
        cpu_fpu_save(FPUDATA_PTR(thp->fpudata));
}

uint64_t clock_cycles(void)
{
    uint64_t cycles;
    __asm__ volatile("rdcycle %0" : "=r"(cycles));
    return cycles;
}

/* The time CSR is the counter qtimeptr->cycles_per_sec describes; use it, not
 * clock_cycles(), wherever a duration leaves the kernel as nanoseconds. The
 * cycle CSR has another rate and is host-derived under QEMU. On QEMU virt one
 * tick is 100 ns.
 */
uint64_t cpu_clock_ticks(void)
{
    uint64_t ticks;
    __asm__ volatile("rdtime %0" : "=r"(ticks));
    return ticks;
}

void halt(void)
{
    for (;;) {
        __asm__ volatile("wfi");
    }
}

/* No SBI call is made with a dispatch lock held: the call traps to the
 * firmware, and a hart spinning on the lock waits for it. The debug build
 * checks it at the calls the scheduler makes.
 */
#ifdef CONFIG_DEBUG_DISPATCH_OWNER
#define SBI_NO_DISPATCH_LOCK()                                               \
    do {                                                                     \
        if (get_pcpu()->pc_sched_depth)                                      \
            crash_halt("sbi call on cpu %u with a dispatch lock held",       \
                       get_cpunum());                                        \
    } while (0)
#else
#define SBI_NO_DISPATCH_LOCK() ((void) 0)
#endif

/* Whether the deadline is a stimecmp write (Sstc) or an SBI call. Set once at
 * boot, before another hart starts, and only when every cpu node of the device
 * tree the firmware handed over lists sstc (init_qtime). The kernel does not
 * probe: a stimecmp write the firmware did not enable is an illegal
 * instruction that firmware need not delegate to S-mode, so a trap probe
 * cannot be relied on. The device tree is the contract (see
 * docs/platform-boundary-contracts.md, PB-TIMER-SBI-SET).
 */
bool timer_use_sstc;

/* Arm the next timer interrupt at the absolute time value. */
static inline void timer_set_next(uint64_t when)
{
    if (__atomic_load_n(&timer_use_sstc, __ATOMIC_RELAXED)) {
        w_stimecmp(when);
        return;
    }
    SBI_NO_DISPATCH_LOCK();
    sbi_set_timer(when);
}

/* The SBI call is made unconditionally: an "if old == 0, fire SBI" shortcut
 * races ipi_handler, which clears sip.SSIP before TAS-clearing ipicmds, and
 * would leave bits pending with no hardware notification. cpu is a logical CPU
 * (the SBI mask base is its hart, so any hart ID works).
 */
void rdecl send_ipi(unsigned cpu, int cmd)
{
    extern unsigned hart_ids[];

    if (num_processors <= 1 || cpu >= num_processors)
        return;

    /* A hart dropped at bring-up never joins. Callers should have tested
     * cpu_online(), so count the attempt (qemu-regress reports the warning).
     */
    if (!cpu_in_mask(__atomic_load_n(&legal_cpu_bitmask, __ATOMIC_RELAXED),
                     cpu)) {
        if (__atomic_fetch_add(&pcpu_array[cpu].pc_ipi_refused, 1,
                               __ATOMIC_RELAXED) == 0)
            LOGF_W("send_ipi: cpu %u was dropped at bring-up\n", cpu);
        return;
    }

    if (cmd != 0) {
        atomic_fetch_or_explicit(&pcpu_array[cpu].pc_ipicmds, (unsigned) cmd,
                                 memory_order_release);
    }

    /* Under a dispatch lock, leave the SBI call to the outermost unlock
     * (sched_unlock): it traps to the firmware and can take long, and the
     * target would only spin on the lock this hart holds. The command bits are
     * already posted, so a target that runs ipi_handler for another reason
     * meanwhile acts on them; the later call is then a spurious interrupt.
     */
    if (get_pcpu()->pc_sched_depth) {
        get_pcpu()->pc_ipi_defer |= 1ULL << cpu;
        return;
    }
    SBI_NO_DISPATCH_LOCK();
    sbi_send_ipi(1UL, hart_ids[cpu]);
}

/* Make the SBI calls send_ipi queued while this hart held a dispatch lock. */
void rdecl send_ipi_deferred(uint64_t cpus)
{
    extern unsigned hart_ids[];

    SBI_NO_DISPATCH_LOCK();
    for (unsigned cpu = 0; cpus; cpu++, cpus >>= 1)
        if (cpus & 1)
            sbi_send_ipi(1UL, hart_ids[cpu]);
}

/* cpu_icache_sync_all calls that fenced another hart (icache.remote_syncs). */
_Atomic uint64_t icache_remote_syncs;

/* Make freshly-written instructions visible to fetch on every hart. RISC-V
 * keeps no coherence between data stores and the I-cache, and a recycled page
 * can still have the previous tenant's lines cached on another hart, so the
 * local fence.i is followed by an SBI REMOTE_FENCE_I broadcast. True if the
 * broadcast went to another hart.
 */
bool cpu_icache_sync_all(void)
{
    extern unsigned hart_ids[];
    unsigned self = get_cpunum();
    uint64_t online = cpu_online_snapshot();
    unsigned long mask = 0;
    unsigned i;

    cpu_icache_sync();

    if (num_processors <= 1)
        return false;

    /* Every admitted hart ID is below 64 (admit_hart() parks larger ones for
     * want of a PLIC context), so one mask from base 0 names them all.
     */
    for (i = 0; i < num_processors; ++i) {
        if (i != self && cpu_in_mask(online, i))
            mask |= 1UL << hart_ids[i];
    }
    if (mask == 0)
        return false;
    sbi_remote_fence_i(mask, 0);
    atomic_fetch_add_explicit(&icache_remote_syncs, 1, memory_order_relaxed);
    return true;
}

/* Make idle_pick_thread's thread this hart's current thread, if it still is
 * ours to run. The pick left it RUNNING with thp->dpp naming this hart's queue,
 * and an unready() since (a stop, a teardown) gives it a wait state under that
 * queue's lock: test and publish under the same lock. A thread given up is
 * left to its next wakeup, which queues it again.
 */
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

/* Hand this hart to thp, which the caller made its current thread: show the
 * idle thread as READY again and leave through kernel_exit, which drops the
 * in_kcall count taken here before the thread resumes.
 */
static inline __attribute__((always_inline, noreturn)) void
idle_dispatch(unsigned cpu, thread_t *thp)
{
    if (pcpu_array[cpu].pc_idle_thp)
        pcpu_array[cpu].pc_idle_thp->state = STATE_READY;
    pcpu_array[cpu].pc_active_prp = thp->process;
    in_kcall_inc();
    in_kcall_phase(IN_KCALL_PHASE_DISPATCH);
    /* In the kernel context, so a timer found overdue is expired by kernel_exit
     * (clock_catch_up), not pushed out by a whole tick on each pass through
     * here.
     */
    if (!kopt.disable_timer)
        arch_timer_reload(qtimeptr);
    kernel_exit();
}

#ifdef CONFIG_DEBUG_INJECT
/* Write an S-level IMSIC register through siselect (0x150) and sireg (0x151),
 * numbered for assemblers without Ssaia.
 */
static void inject_imsic_write(unsigned long reg, unsigned long val)
{
    __asm__ volatile("csrw 0x150, %0\n\tcsrw 0x151, %1" ::"r"(reg), "r"(val)
                     : "memory");
}

/* "rtmux.inject=seip-no-plic": with no PLIC, leave SIE.SEIE set and an
 * external interrupt pending so the trap handler reaches plic_claim(), which
 * must crash. Raised on this hart's S-level IMSIC file (needs Ssaia, QEMU virt
 * aia=aplic-imsic): eidelivery 0x70 on, eithreshold 0x72 off, identity 1
 * enabled (eie0 0xc0) and pending (eip0 0x80).
 */
static void inject_seip_no_plic(unsigned cpu)
{
    kprintf("seip-no-plic: arming cpu %u\n", cpu);
    if (plic_base)
        crash("cpu %u: seip-no-plic needs a machine with no PLIC", cpu);
    inject_imsic_write(0x70, 1);
    inject_imsic_write(0x72, 0);
    inject_imsic_write(0xc0, 1UL << 1);
    inject_imsic_write(0x80, 1UL << 1);
    if (!(r_sip() & SIE_SEIE)) /* sip.SEIP, the same bit */
        crash("cpu %u: seip-no-plic left SEIP clear", cpu);
    w_sie(r_sie() | SIE_SEIE);
    interrupt_enable();
    cpu_halt();
}
#endif

/* Per-CPU idle loop. tp is invariant per hart (ksys_exit's idle fallback
 * stamps tp = &pcpu_array[cpu] before tail-calling here).
 */
void cpu_idle(unsigned cpu)
{
    /* A secondary CPU's first entry commits it to joining by moving its slot
     * ARRIVED -> JOINED (SMP_SLOT_* in decls.h). Otherwise kext_smp_bringup()
     * abandoned the slot after _smpstart claimed it: park before publishing
     * pc_alive, so nothing ever sees this CPU.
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

    /* Flush before publishing pc_alive: cpu_tlb_flush_complete() skips harts
     * not yet alive, so an alive hart must hold no stale translation.
     */
    sfence_vma();
    __atomic_or_fetch(&online_cpu_mask, 1ULL << cpu, __ATOMIC_RELEASE);
    __atomic_store_n(&pcpu_array[cpu].pc_alive, true, __ATOMIC_RELEASE);

    /* Sets or clears SIE.SEIE by whether a PLIC exists. */
    plic_inithart();

    /* Global interrupts stay off (sstatus.SIE=0) except around wfi: taking a
     * trap while setting up here re-enters on the same kernel stack.
     */
    w_sie(r_sie() | SIE_SSIE | (kopt.disable_timer ? 0 : SIE_STIE));
    if (!plic_base && (r_sie() & SIE_SEIE))
        crash("cpu %u: SIE.SEIE set without a PLIC", cpu);
#ifdef CONFIG_DEBUG_INJECT
    if (smp_inject(cpu, "rtmux.inject=seip-no-plic"))
        inject_seip_no_plic(cpu);
#endif

    for (;;) {
        /* kernel_exit can reach here with interrupts on when it abandons a
         * dead current thread. An IPI taken during the picks would be cleared
         * without readying anything, stranding its thread until the
         * IDLE_MAX_SLEEP_NS backstop.
         */
        interrupt_disable();

        /* The idle thread shows RUNNING while this loop owns the CPU. */
        if (pcpu_array[cpu].pc_idle_thp)
            pcpu_array[cpu].pc_idle_thp->state = STATE_RUNNING;

        /* A thread mark_running()'d for us before the loop (roottask bring-up)
         * is not on the dispatch queue, so idle_pick_thread won't find it.
         */
        {
            thread_t *pre = get_active_thread(cpu);
            if (pre && pre != pcpu_array[cpu].pc_idle_thp &&
                pre->state == STATE_RUNNING) {
                pre->runcpu = cpu;
                idle_dispatch(cpu, pre);
            }
        }

        thread_t *thp = inject_idle_hold(cpu) ? NULL : idle_pick_thread(cpu);
        if (thp) {
            if (!thp->process) {
                kprintf(
                    "FATAL: cpu_idle cpu=%u picked thread %p tid=%d "
                    "process=NULL\n",
                    cpu, (void *) thp, thp->tid);
                crash();
            }
            /* thp->state and runcpu were set under sched_slock by the pick. */
            if (!idle_claim(cpu, thp))
                continue; /* stopped or torn down since the pick */
            idle_dispatch(cpu, thp);
        } else {
            /* Point the active slot at the never-freed idle thread: a stale
             * pc_curthread naming the last real thread makes its destroyer see
             * this hart still running it (the freed-active UAF).
             */
            if (pcpu_array[cpu].pc_idle_thp)
                set_active_thread(cpu, pcpu_array[cpu].pc_idle_thp);

            /* Deferred timer drain, as in kernel_exit (timer_pending needs
             * in_kcall raised). timer_drain_busy lets one hart in at a time,
             * avoiding a multi-hart livelock on the timer queue.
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

            /* Finish queued reaps whose grace period passed, as kernel_exit
             * does. pc_kspin_depth is held so the reap's lock pairs keep
             * interrupts off.
             */
            if (__atomic_load_n(&thread_reap_list, __ATOMIC_RELAXED)) {
                in_kcall_inc();
                in_kcall_phase(IN_KCALL_PHASE_DISPATCH);
                pcpu_array[cpu].pc_kspin_depth++;
                thread_reap_poll();
                pcpu_array[cpu].pc_kspin_depth--;
                in_kcall_dec();
            }

            /* A wakeup during wfi sets it afresh from the trap. */
            pcpu_array[cpu].pc_pending_preempt_prio = 0;

            /* Switch to roottask's never-freed address space before sleeping,
             * so a dying process's shutdown never has to IPI an idle hart off
             * its pgdir. Only on the user->idle transition.
             */
            if (roottask_prp && roottask_prp->memory &&
                pcpu_array[cpu].pc_as_prp != roottask_prp) {
                vm_ops->as(roottask_prp, &pcpu_array[cpu].pc_as_prp);
            }

            /* A due sporadic replenishment is applied by a resched, which an
             * idle hart never runs; the boot hart's timer was armed for it
             * (clock_next_deadline), so apply it here, once a pass. Not on a
             * single hart, for the reason given at the settle below.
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

            /* The idle STIMER path does not re-arm the timer, so arm it on
             * every wfi entry: an idle hart must not depend on an IPI to wake.
             */
            if (!kopt.disable_timer)
                arch_timer_program_next(qtimeptr, 1);

            /* Final re-pick, closing a lost-wakeup race: a thread readied onto
             * this hart since the first pick has its IPI cleared by the window
             * below, and a plain wfi would strand it. The prologue's plain
             * kspinlocks turn SIE back on, so disable it again so a later IPI
             * stays pending for the wfi. idle_pick_thread() honours runmask,
             * so this cannot spin on an unpickable thread.
             */
            interrupt_disable();

            /* Settle a server priority an interrupt left stale on this hart
             * since the last pass; interrupts stay off to the wfi, so the
             * re-pick sees anything the settle readied. Not on a single hart:
             * there a priority change swaps with the active (idle) thread, and
             * kernel_exit settles before dispatching.
             */
#if CONFIG_PROCESSORS_MAX > 1
            if (__atomic_load_n(&prio_defer_pending[cpu], __ATOMIC_RELAXED)) {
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
                    idle_dispatch(cpu, late);
                }
            }

            /* wfi with SIE=0: RISC-V wakes on a locally enabled pending
             * interrupt regardless of the global enable, so an IPI landing
             * after the re-pick stays pending and wakes wfi at once. Then open
             * a window to service it, and loop to re-pick.
             */
            rcu_sched_quiescent();
            __asm__ volatile("wfi" ::: "memory");
            interrupt_enable();
            interrupt_disable();
        }
    }
}

/* PA -> high VA offset for _smpstart: one ld, not a 64-bit constant. */
const uint64_t kern_va_offset __attribute__((used)) = KERNEL_VIRT_BASE;

/* Secondary CPU entry from SBI HSM: a0 = hartid, a1 = logical CPU. Before
 * touching per-CPU state, check that a1 is below PROCESSORS_MAX and names this
 * hart, and claim the start slot by swapping in ARRIVED; a hart failing that,
 * or finding its slot no longer OPEN, parks in wfi. Then enable the MMU and
 * jump to cpu_idle() at high VA.
 */
void __attribute__((naked)) _smpstart(void)
{
    __asm__ volatile(
        /* The checks run at PA, MMU off. */
        "li   t0, %[ncpu]\n"
        "bgeu a1, t0, 9f\n" /* no logical slot */
        "slli t4, a1, 2\n" /* t4 = cpu * 4, for both u32 arrays */
        "la   t0, hart_ids\n"
        "add  t0, t0, t4\n"
        "lwu  t1, 0(t0)\n"
        "bne  t1, a0, 9f\n" /* the slot names another hart */
        "la   t0, smp_slot\n"
        "add  t0, t0, t4\n"
        "li   t1, %[arrived]\n"
        "amoswap.w.aqrl t1, t1, (t0)\n"
        "li   t2, %[open]\n"
        "bne  t1, t2, 9f\n" /* too late: the boot CPU gave up on us */

        "csrw sscratch, zero\n" /* no U-mode context yet */

        /* SUM: APs skip init_cpu(), and kernel handlers touch user VAs. */
        "li   t0, 0x40000\n" /* SSTATUS_SUM bit */
        "csrs sstatus, t0\n"

        /* Boot CPU's page tables; the identity map keeps this PA code alive. */
        "la   t2, boot_satp_val\n"
        "ld   t2, 0(t2)\n"
        "csrw satp, t2\n"
        "sfence.vma\n"

        /* "la" yields PAs here; add t3 for the high VA. */
        "la   t3, kern_va_offset\n"
        "ld   t3, 0(t3)\n" /* t3 = KERNEL_VIRT_BASE */

        "la   t0, __strap_entry\n"
        "add  t0, t0, t3\n"
        "csrw stvec, t0\n"

        "la   t0, ksys_stack\n"
        "add  t0, t0, t3\n" /* ksys_stack VA */
        "slli t1, a1, 3\n"  /* t1 = cpu * 8 */
        "add  t0, t0, t1\n"
        "ld   sp, 0(t0)\n" /* sp = ksys_stack[cpu] */

        /* pc_cpu was filled by kernel_entry before this AP was released. */
        "la   t0, pcpu_array\n"
        "add  t0, t0, t3\n"            /* pcpu_array VA */
        "slli t1, a1, %[pcpu_shift]\n" /* t1 = cpu * sizeof(struct pcpu) */
        "add  tp, t0, t1\n"            /* tp = &pcpu_array[cpu] */

        /* The PA -> VA switch point. */
        "la   t0, cpu_idle\n"
        "add  t0, t0, t3\n" /* VA of cpu_idle */
        "mv   a0, a1\n"
        "jr   t0\n" /* jump; a0 = cpu */

        /* Parked; interrupts are off. */
        "9: wfi\n"
        "   j 9b\n" ::[pcpu_shift] "i"(__builtin_ctz(sizeof(struct pcpu))),
        [ncpu] "i"(PROCESSORS_MAX), [arrived] "i"(SMP_SLOT_ARRIVED),
        [open] "i"(SMP_SLOT_OPEN));
}

#include <atomic.h>

/* For an atomic store use _smp_xchg / _smp_xchg_ul and discard the result. */
/* The void forms are relaxed AMOs, the _value forms .aqrl ones returning the
 * old value. atomic_sub and atomic_clr_value have no kernel caller (roottask
 * and libc use their own).
 */
#define ATOMIC_VOID(name, type, op, arg)                                       \
    void name(volatile type *loc, type v)                                     \
    {                                                                          \
        (void) op(loc, arg, __ATOMIC_RELAXED);                                 \
    }
#define ATOMIC_VALUE(name, op, arg)                                            \
    unsigned name(volatile unsigned *loc, unsigned v)                          \
    {                                                                          \
        return op(loc, arg, __ATOMIC_SEQ_CST);                                 \
    }

ATOMIC_VOID(atomic_or, unsigned, __atomic_fetch_or, v)
ATOMIC_VOID(atomic_clr, unsigned, __atomic_fetch_and, ~v)
ATOMIC_VOID(atomic_add, unsigned, __atomic_fetch_add, v)
ATOMIC_VOID(atomic_or_64, unsigned long, __atomic_fetch_or, v)
ATOMIC_VOID(atomic_clr_64, unsigned long, __atomic_fetch_and, ~v)
ATOMIC_VALUE(atomic_add_value, __atomic_fetch_add, v)
ATOMIC_VALUE(atomic_sub_value, __atomic_fetch_sub, v)
ATOMIC_VALUE(atomic_or_value, __atomic_fetch_or, v)

unsigned long _mux_smp_cmpxchg_ul(volatile unsigned long *loc,
                                  unsigned long old,
                                  unsigned long new)
{
    unsigned long prev, tmp;
    __asm__ volatile(
        "1: lr.d.aq %0, (%2)\n"
        "   bne %0, %3, 2f\n"
        "   sc.d.rl %1, %4, (%2)\n"
        "   bnez %1, 1b\n"
        "2:"
        : "=&r"(prev), "=&r"(tmp)
        : "r"(loc), "r"(old), "r"(new)
        : "memory");
    return prev;
}

static uint64_t timer_base_cycle;
static uint64_t timer_base_nsec;
/* Seqlock (odd = update in progress) over the timer_base pair:
 * arch_timer_now_ns runs on every hart for CLOCK_MONOTONIC, and a torn pair
 * would make it jump. Disabling interrupts covers only the same hart.
 */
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
    return nsec + timebase_scale_fast(r_time() - cyc, qtp->ns_mult,
                                       qtp->ns_pre);
}

/* A delta in ns as timer ticks: rounded up so the timer never fires early,
 * clamped before the round-up so a huge delta cannot wrap, and at least 1.
 */
static uint64_t timer_delta_cycles(struct qtime_entry *qtp, uint64_t delta_ns)
{
    uint64_t cycles =
        timebase_ns_to_ticks_up(delta_ns, qtp->cyc_mult, qtp->cyc_pre,
                                qtp->cycles_per_sec);

    return cycles ? cycles : 1;
}

/* When timer_expiry() hits its per-IRQ fire cap, come back this soon instead
 * of a full tick. Far above the ~1-cycle livelock window described in
 * arch_timer_program_next, so an interrupted kernel call still advances.
 */
#define TIMER_BACKLOG_DELTA_NS 100000ULL
extern volatile uint8_t timer_backlog;

/* Idle sleep cap: a liveness backstop that rescues a missed cross-hart
 * reschedule IPI within 50 ms (about 20 interrupts/s on a quiet hart).
 */
#define IDLE_MAX_SLEEP_NS 50000000ULL

static void arch_timer_program_next(struct qtime_entry *qtp, int idle)
{
    uint64_t delta_ns = qtp->nsec_inc;
    uint64_t next;

    /* Idle: sleep to the composite deadline (clock_next_deadline), capped at
     * IDLE_MAX_SLEEP_NS, instead of the nsec_inc heartbeat.
     */
    if (idle) {
        uint64_t now = arch_timer_now_ns(qtp);
        uint64_t horizon = now + IDLE_MAX_SLEEP_NS;

        next = clock_next_deadline(qtp, get_cpunum(), NULL, NULL);
        if (next == ~(uint64_t) 0 || next > horizon)
            next = horizon;
        /* Overdue: a bounded short delta, not a near-zero one (see below). */
        delta_ns = next > now ? next - now : TIMER_BACKLOG_DELTA_NS;
        atomic_or_64(&qtp->flags, QTIME_FLAG_TICKLESS);
        timer_set_next(
            timebase_deadline(r_time(), timer_delta_cycles(qtp, delta_ns)));
        return;
    }

    if (get_cpunum() == boot_cpunum) {
        uint64_t now = arch_timer_now_ns(qtp);
        timer_next_deadline(&next);
        /* Trim to a deadline only while it is in the future. Do NOT arm a
         * near-zero delta for an overdue one: clock_handler() rearms before
         * its in_kernel_context() bailout, so mid-kernel-call it would re-fire
         * before the call advances (a livelock). An overdue deadline met
         * inside a kernel call is instead expired at the call's exit
         * (clock_catch_up). Met outside one (an IPI_CLOCK_LOAD taken in user
         * mode, which also clears a pending tick), it gets the bounded short
         * delta the idle path uses, not a whole tick.
         */
        if (next != ~(uint64_t) 0 && next > now && next - now < delta_ns)
            delta_ns = next - now;
        if (next != ~(uint64_t) 0 && next <= now && in_kernel_context() &&
            qtp->timer_scale == -9)
            atomic_store_explicit(&clock_boot_missed, 1, memory_order_release);
        else if (next != ~(uint64_t) 0 && next <= now && qtp->timer_scale == -9 &&
                 delta_ns > TIMER_BACKLOG_DELTA_NS)
            delta_ns = TIMER_BACKLOG_DELTA_NS;
        if (timer_backlog && delta_ns > TIMER_BACKLOG_DELTA_NS)
            delta_ns = TIMER_BACKLOG_DELTA_NS;
    }

    /* qtp->flags is shared by every CPU: atomic RMW, not a plain store. */
    atomic_clr_64(&qtp->flags, QTIME_FLAG_TICKLESS);
    timer_set_next(
        timebase_deadline(r_time(), timer_delta_cycles(qtp, delta_ns)));
}

int arch_timer_reload(struct qtime_entry *qtp)
{
    if (!kopt.disable_timer)
        arch_timer_program_next(qtp, 0);
    return 1; /* must stay 1 or clock_handler bails out */
}

/* Called from clock_resolution(). */
int arch_timer_load(struct qtime_entry *qtp)
{
    if (!kopt.disable_timer) {
        /* On a resolution change the timer is already live: keep interrupts
         * off so the same-CPU ISR sees neither a half-updated base nor an
         * un-reprogrammed compare. The seqlock covers other harts.
         */
        unsigned long sie = interrupt_save();

        atomic_fetch_add_explicit(&timer_base_seq, 1u, memory_order_release);
        atomic_thread_fence(memory_order_release);
        timer_base_cycle = r_time();
        timer_base_nsec = qtp->nsec;
        atomic_thread_fence(memory_order_release);
        atomic_fetch_add_explicit(&timer_base_seq, 1u, memory_order_release);
        arch_timer_program_next(qtp, 0);
        w_sie(r_sie() | SIE_STIE);
        interrupt_restore(sie);
    }
    return 1;
}

void rdecl cpu_debug_attach_brkpts(debug_t *dep)
{
    (void) dep;
}

void rdecl cpu_debug_detach_brkpts(debug_t *dep)
{
    (void) dep;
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

void cpu_console_write(const char *s, unsigned long n)
{
    sbi_dbcn_write(s, n);
}

void cpu_board_interrupt_init(void)
{
    extern void plic_init(void), plic_inithart(void);
    plic_init();
    plic_inithart();
}
