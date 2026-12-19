/* SPDX-License-Identifier: Apache-2.0 */
#include <core/globals.h>
#include <stdatomic.h>
#include <options.h>
#include <aarch64-board.h>
#ifdef CONFIG_ARM64_VIRT
#include <gicv2.h>
#endif
#include <pte-walk.h>
#include <page-refresh.h>
#include <rt-heap.h>
#include <sys/fault.h>
#ifdef CONFIG_DEBUG_INJECT
#include <private/inject.h>
#endif
_Static_assert(sizeof(CPU_REGISTERS) == 816, "AArch64 assembly frame size");
_Static_assert(offsetof(CPU_REGISTERS, pc) == 256 &&
                   offsetof(CPU_REGISTERS, pstate) == 264 &&
                   offsetof(CPU_REGISTERS, tls) == 272 &&
                   offsetof(CPU_REGISTERS, fpu.q) == 288 &&
                   offsetof(CPU_REGISTERS, fpu.fpsr) == 800 &&
                   offsetof(CPU_REGISTERS, fpu.fpcr) == 808,
               "AArch64 assembly frame offsets");
int priv_call_phase(unsigned id)
{
    if (id == __KSYS_PRIV_HEARTBEAT)
        return IN_KCALL_PHASE_HEARTBEAT;
    if (id == __KSYS_PRIV_PA_ALLOC_GIVEN || id == __KSYS_PRIV_PA_ALLOC_FULL)
        return IN_KCALL_PHASE_PRIV_PA_ALLOC;
    if (id == __KSYS_PRIV_PA_FREE || id == __KSYS_PRIV_PA_FREE_INFO ||
        id == __KSYS_PRIV_PA_FREE_PADDR || id == __KSYS_PRIV_PA_FREE_LIST)
        return IN_KCALL_PHASE_PRIV_PA_FREE;
    if (id == __KSYS_PRIV_KPAGE_ZERO)
        return IN_KCALL_PHASE_PRIV_PA_ZERO;
    if (id == __KSYS_PRIV_PA_INIT || id == __KSYS_PRIV_PA_START_BACKGROUND ||
        id == __KSYS_PRIV_PA_SYSRAM_OVERLAP || id == __KSYS_PRIV_PA_GET_SIZES)
        return IN_KCALL_PHASE_PRIV_PA_INFO;
    if (id == __KSYS_PRIV_PA_QUANTUM_TO_PADDR ||
        id == __KSYS_PRIV_PA_PADDR_TO_QUANTUM)
        return IN_KCALL_PHASE_PRIV_PA_XLAT;
    if (id == __KSYS_PRIV_PA_PQ_OP)
        return IN_KCALL_PHASE_PRIV_PA_PQ;

#define PRIV_PHASE_SYSTEM IN_KCALL_PHASE_PRIV_SYSTEM
#define PRIV_PHASE_VM IN_KCALL_PHASE_PRIV_VM
#define PRIV_PHASE_PTE IN_KCALL_PHASE_PRIV
#define PRIV_PHASE_IPC IN_KCALL_PHASE_PRIV_IPC
#define PRIV_PHASE_CRED IN_KCALL_PHASE_PRIV
#define PRIV_PHASE_DEBUG IN_KCALL_PHASE_PRIV
#define PRIV_PHASE_PROCESS IN_KCALL_PHASE_PRIV_PROCESS
#define PRIV_PHASE_PA IN_KCALL_PHASE_PRIV_PA
#define PRIV_PHASE_NOTIFICATION IN_KCALL_PHASE_PRIV
#define PRIV_PHASE_THREAD IN_KCALL_PHASE_PRIV_THREAD
#define PRIV_PHASE_TIME IN_KCALL_PHASE_PRIV
#define PRIV_PHASE_TRACE IN_KCALL_PHASE_PRIV
#define PRIV_PHASE_INJECT IN_KCALL_PHASE_PRIV
#define PRIV_PHASE_ROW(name, cap, handler) \
    if (id == __KSYS_PRIV_##name)          \
        return PRIV_PHASE_##cap;
    RTMUX_PRIV_CALL_LIST(PRIV_PHASE_ROW)
#undef PRIV_PHASE_ROW
#undef PRIV_PHASE_INJECT
#undef PRIV_PHASE_TRACE
#undef PRIV_PHASE_TIME
#undef PRIV_PHASE_THREAD
#undef PRIV_PHASE_NOTIFICATION
#undef PRIV_PHASE_PA
#undef PRIV_PHASE_PROCESS
#undef PRIV_PHASE_DEBUG
#undef PRIV_PHASE_CRED
#undef PRIV_PHASE_IPC
#undef PRIV_PHASE_PTE
#undef PRIV_PHASE_VM
#undef PRIV_PHASE_SYSTEM
    return IN_KCALL_PHASE_PRIV;
}

#ifdef INTR_CONTEXT_DIAGNOSTICS
/* One writer per slot. Publish only with IRQs off, keeping the sequence even
 * throughout dispatch itself so a stopped handler still has a readable row.
 */
static struct {
    _Alignas(64) atomic_uint seq;
    struct intr_context ctx;
} intr_slots[CONFIG_PROCESSORS_MAX];

static struct intr_context intr_context_load(unsigned cpu)
{
    const struct intr_context *ctx = &intr_slots[cpu].ctx;

    return (struct intr_context) {
        .depth = __atomic_load_n(&ctx->depth, __ATOMIC_RELAXED),
        .level_plus_one =
            __atomic_load_n(&ctx->level_plus_one, __ATOMIC_RELAXED),
        .ist_pid = __atomic_load_n(&ctx->ist_pid, __ATOMIC_RELAXED),
        .ist_tid = __atomic_load_n(&ctx->ist_tid, __ATOMIC_RELAXED),
    };
}

static void intr_context_publish(unsigned cpu, struct intr_context next)
{
    struct intr_context *ctx = &intr_slots[cpu].ctx;
    atomic_uint *seq = &intr_slots[cpu].seq;
    /* IPI_TLB_SAFE can return from as_switch with IRQs set. */
    unsigned long flags = interrupt_save();
    unsigned s = atomic_load_explicit(seq, memory_order_relaxed);

    atomic_store_explicit(seq, s + 1, memory_order_relaxed);
    atomic_thread_fence(memory_order_release);
    __atomic_store_n(&ctx->depth, next.depth, __ATOMIC_RELAXED);
    __atomic_store_n(&ctx->level_plus_one, next.level_plus_one,
                     __ATOMIC_RELAXED);
    __atomic_store_n(&ctx->ist_pid, next.ist_pid, __ATOMIC_RELAXED);
    __atomic_store_n(&ctx->ist_tid, next.ist_tid, __ATOMIC_RELAXED);
    atomic_store_explicit(seq, s + 2, memory_order_release);
    interrupt_restore(flags);
}

bool intr_context_sample(unsigned cpu, struct intr_context *sample)
{
    atomic_uint *seq = &intr_slots[cpu].seq;
    unsigned s = atomic_load_explicit(seq, memory_order_acquire);

    if (s & 1)
        return false;
    *sample = intr_context_load(cpu);
    atomic_thread_fence(memory_order_acquire);
    return s == atomic_load_explicit(seq, memory_order_relaxed);
}

static void intr_context_mark(unsigned cpu,
                              unsigned depth,
                              int level,
                              const thread_t *ist)
{
    intr_context_publish(
        cpu, (struct intr_context) {
                 .depth = depth,
                 .level_plus_one = (unsigned) (level + 1),
                 .ist_pid = ist && ist->process ? ist->process->pid : 0,
                 .ist_tid = ist ? ist->tid + 1 : 0,
             });
}
#else
#define intr_context_mark(cpu, depth, level, ist) ((void) 0)
#endif

/* Enter and leave interrupt context on inkernel, the count intrevent_flush
 * waits on before an attachment or thread the handlers use is freed. The flush
 * unlinks, then fences and reads the count; for that to prove no handler still
 * holds the entry, a handler's reads of the level queue must not be performed
 * before its increment, nor after its decrement. Acquire on the increment and
 * release on the decrement order those accesses.
 */
static inline void inkernel_intr_enter(unsigned cpu, struct intr_context *outer)
{
    (void) __atomic_fetch_add(&inkernel, 1, __ATOMIC_ACQUIRE);
    get_pcpu()->pc_intr_depth++;
#ifdef INTR_CONTEXT_DIAGNOSTICS
    *outer = intr_context_load(cpu);
    intr_context_mark(cpu, outer->depth + 1, -1, NULL);
#endif
}

static inline void inkernel_intr_leave(unsigned cpu,
                                       const struct intr_context *outer)
{
#ifdef INTR_CONTEXT_DIAGNOSTICS
    intr_context_publish(cpu, *outer);
#endif
    get_pcpu()->pc_intr_depth--;
    (void) __atomic_fetch_sub(&inkernel, 1, __ATOMIC_RELEASE);
}

/* Retry stale translations, and record the first store to a tracked page. A
 * valid AP read-only mapping without PTE_SW_WRITE remains a real fault.
 */
static bool user_fault_stale(uintptr_t va, unsigned ec, uint64_t esr)
{
    pagetable_t pgdir = PA_TO_VA(cpu_page_table_root());
    int level;
    pte_t e, *pte;
    unsigned need = PTE_U | PTE_R;
    bool store = (ec == 0x24 || ec == 0x25) && (esr & (1UL << 6));

    if (va >= MAXVA || (esr & 63) < 4 || (esr & 63) > 15 || ec == 0x21)
        return false;
    pte = pte_walk_lookup_leaf(pgdir, va, &level, &e);
    if (!pte || !(e & (1UL << 10)))
        return false;
    if (ec == 0x20)
        need = PTE_U | PTE_X;
    else if (store)
        need |= PTE_W;
    if (store && level == 0 && pte_refresh_marked(e)) {
        /* EL0 faults already hold as_slock. An EL1 store through a user address
         * may also have taken it before the fault.
         */
        if (as_slock.owner_hart == get_cpunum()) {
            e = page_refresh_break(pte, PTE_W | PTE_D);
        } else {
            unsigned long flags = kspinlock_lock_irqsave(&as_slock);

            e = page_refresh_break(pte, PTE_W | PTE_D);
            kspinlock_unlock_irqrestore(&as_slock, flags);
        }
    }
    if ((cpu_pte_prot(e) & need) != need)
        return false;
    if (store && level == 0 && (e & PTE_SW_TRK)) {
        const pte_t want = PTE_V | PTE_SW_TRK | PTE_SW_WRITE | (1UL << 6);
        while ((e & want) == want &&
               !__atomic_compare_exchange_n(pte, &e, (e | PTE_D) & ~(1UL << 7),
                                            false, __ATOMIC_ACQ_REL,
                                            __ATOMIC_RELAXED))
            ;
    }
    cpu_tlb_flush();
    return true;
}

static void peripheral_interrupt(unsigned vector)
{
    int level = get_interrupt_level(NULL, vector);
    if (level < 0)
        return;
    intr_level_t *ilp = &interrupt_level[level];

    /* A level remains masked until its owner clears the device and
     * explicitly unmasks it.
     */
    intr_context_mark(get_cpunum(), get_pcpu()->pc_intr_depth, level, NULL);
    interrupt_t *head =
        interrupt_mask_claim((unsigned) level, (int) (vector - 32));
    CRASHCHECK(intr_get());
    for (interrupt_t *itp = head; itp; itp = itp->next) {
        itp->fire_count++;
        _TRACE_IRQ_CLAIM(ilp, itp);
        CRASHCHECK(intr_get());
        if (itp->kind == INTR_KIND_THREAD && itp->thread) {
            thread_t *target = itp->thread;
            intr_context_mark(get_cpunum(), get_pcpu()->pc_intr_depth, level,
                              target);
            inject_irq_target_stall(itp, target);
            interrupt_ist_wake(target, get_active_thread(get_cpunum()),
                               itp->flags & RTMUX_INTR_FLAGS_PROCESS);
            intr_context_mark(get_cpunum(), get_pcpu()->pc_intr_depth, level,
                              NULL);
        } else if (itp->kind == INTR_KIND_EVENT) {
            sigevent_deliver_inline(&itp->event, itp->thread, itp->nresv);
        }
        if (itp->thread)
            inject_irq_dispatch_stall(itp->thread->process);
    }
}

#ifndef CONFIG_ARM64_VIRT
static void peripheral_interrupts(void)
{
    volatile uint32_t *ic = (void *) (KERNEL_VIRT_BASE + 0x3f00b200);
    uint32_t pending[] = {ic[1], ic[2], ic[0] & 0xff};
    for (unsigned bank = 0; bank < 3; bank++) {
        while (pending[bank]) {
            unsigned bit = (unsigned) __builtin_ctz(pending[bank]);
            pending[bank] &= pending[bank] - 1;
            unsigned vector = 32 + bank * 32 + bit;
            peripheral_interrupt(vector);
        }
    }
}
#endif

/* FIQ leaves ESR_EL1 unchanged. Never decode it as a synchronous trap. */
void aarch64_fiq(unsigned offset)
{
    crash("Unexpected AArch64 FIQ at vector 0x%x", offset);
}

void aarch64_exception(CPU_REGISTERS *r, unsigned irq)
{
    unsigned cpu = get_cpunum();
    thread_t *act = get_active_thread(cpu);
    bool user = (r->pstate & 15) == 0;
    uint64_t esr, far;
    __asm__ volatile("mrs %0,esr_el1; mrs %1,far_el1" : "=r"(esr), "=r"(far));
    unsigned ec = (unsigned) (esr >> 26);
    if (user && act)
        act->reg = *r;
    if (irq) {
        struct intr_context outer = {0};
        uint8_t heap_ctx = rt_heap_ctx_enter(cpu, RT_HEAP_CTX_TIMER);
        bool rcu_reader = in_kcall_get_self() == 0;
        inkernel_intr_enter(cpu, &outer);
        if (rcu_reader)
            rcu_sched_reader_enter();

        /* Match the RISC-V IRQ dispatch: nested scheduler unlocks must not
         * enable interrupts before all deferred timer events are delivered.
         */
        pcpu_array[cpu].pc_kspin_depth++;
#if defined(CONFIG_INSTRUMENTATION)
        irqoff_open(LOCK_CLASS_INTREVENT);
#endif
#ifdef CONFIG_ARM64_VIRT
        uint32_t ack = GICC(GICC_IAR);
        unsigned id = ack & 0x3ff;
        bool timer = id == ARM64_TIMER_IRQ;
#else
        uint32_t source =
            *(volatile uint32_t *) (KERNEL_VIRT_BASE + 0x40000060 + cpu * 4);
        if (source & 16) {
            *(volatile uint32_t *) (KERNEL_VIRT_BASE + 0x400000c0 + cpu * 16) =
                ~0U;
            __asm__ volatile("dsb sy" ::: "memory");
        }
        bool timer = source & 8;
#endif
        unsigned cmds = atomic_exchange_explicit(&pcpu_array[cpu].pc_ipicmds, 0,
                                                 memory_order_acquire);
        if (cmds)
            pcpu_array[cpu].pc_ipi_handler_count++;
        if (cmds & IPI_TLB_FLUSH) {
            unsigned req = atomic_load_explicit(
                &pcpu_array[cpu].pc_tlb_flush_req, memory_order_acquire);
            cpu_tlb_flush();
            atomic_store_explicit(&pcpu_array[cpu].pc_tlb_flush_done, req,
                                  memory_order_release);
        }
        if (cmds & IPI_TLB_SAFE) {
            extern void set_safe_as(unsigned);
            set_safe_as(cpu);
        }
        if (cmds & IPI_CLOCK_LOAD)
            arch_timer_reload(qtimeptr);
        if (cmds & IPI_CRASH)
            crash_quiesce_self();
        if (cmds & IPI_PARKIT) {
            uint64_t bit = 1ULL << cpu;
            __atomic_store_n(&pcpu_array[cpu].pc_alive, false,
                             __ATOMIC_RELEASE);
            __atomic_and_fetch(&online_cpu_mask, ~bit, __ATOMIC_RELEASE);
            __atomic_and_fetch(&legal_cpu_bitmask, ~bit, __ATOMIC_RELEASE);
            halt();
        }
#ifdef CONFIG_DEBUG_INJECT
        if (cmds & IPI_DEBUG_SPIN) {
            uint32_t ms = pcpu_array[cpu].pc_inject_spin_ms;
            uint64_t end =
                r_time() + (uint64_t) ms * (qtimeptr->cycles_per_sec / 1000);

            inject_spin_begin();
            if (pcpu_array[cpu].pc_inject_hold_console) {
                kprintf_inject_hold(ms);
            } else {
                while (ms == UINT32_MAX || r_time() < end)
                    ;
            }
            inject_spin_end();
        }
#endif
        if (cmds & IPI_RESCHED) {
            thread_t *cur = get_active_thread(cpu);
            if (cur)
                atomic_fetch_or_explicit(&cur->async_flags,
                                         RTMUX_ATF_SMP_RESCHED,
                                         memory_order_release);
        }
        if (timer) {
            extern _Atomic uint64_t stimer_intr_count[];
            atomic_fetch_add_explicit(&stimer_intr_count[cpu], 1,
                                      memory_order_relaxed);
#ifdef CONFIG_STALL_DETECTOR
            atomic_fetch_add_explicit(&pcpu_array[cpu].pc_timer_progress, 1,
                                      memory_order_relaxed);
            hartwatch_tick();
#endif
            if (in_kernel_context() || !pcpu_array[cpu].pc_alive)
                arch_timer_reload(qtimeptr);
            else {
                for (interrupt_t *itp = interrupt_level[0].queue; itp;
                     itp = itp->next) {
                    itp->fire_count++;
                    if (itp->handler)
                        (void) itp->handler(itp->area, itp->id);
                }
            }
        }
#ifdef CONFIG_ARM64_VIRT
        if (id >= GIC_SPI_BASE && id < GIC_SPURIOUS) {
            interrupt_disable();
            peripheral_interrupt(id);
        }
        /* Complete the full token, including the sender of an SGI. */
        if (id < GIC_SPURIOUS) {
            __asm__ volatile("dsb sy" ::: "memory");
            GICC(GICC_EOIR) = ack;
        }
#else
        if (source & (1U << 8)) {
            interrupt_disable();
            peripheral_interrupts();
        }
#endif
        CRASHCHECK(intr_get());
#if defined(CONFIG_INSTRUMENTATION)
        irqoff_close();
#endif
        pcpu_array[cpu].pc_kspin_depth--;
        if (rcu_reader)
            rcu_sched_reader_exit();
        inkernel_intr_leave(cpu, &outer);
        rt_heap_ctx_leave(cpu, heap_ctx);
        if (user) {
            thread_t *cur = get_active_thread(cpu);
            bool same = cur && cur == act;
            bool pending = atomic_load_explicit(&prio_defer_pending[cpu],
                                                memory_order_relaxed);
            unsigned resched =
                same ? atomic_load_explicit(&cur->async_flags,
                                            memory_order_acquire) &
                           (RTMUX_ATF_TIMESLICE | RTMUX_ATF_SMP_RESCHED)
                     : 0;

            /* Every EL0 interrupt return settles through kernel_exit. */
            if (same && pending && !resched && inject_busy_gate(cur))
                inject_busy_return(true);
            in_kcall_inc();
            in_kcall_phase(IN_KCALL_PHASE_DISPATCH);
            kernel_exit();
        }
        return;
    }
    if (ec == 0x15 && user && act) {
        uint64_t number = r->gpr[8];
        unsigned num = number < __KSYS_BAD ? (unsigned) number : __KSYS_BAD;
        union kcall_args kargs;
        memset(&kargs, 0, sizeof(kargs));
        uintptr_t *kap = (uintptr_t *) &kargs;
        for (unsigned i = 0; i < 6; i++)
            kap[i] = act->kcall_c_args[i] = r->gpr[i];
        in_kcall_inc();
        xfer_begin_call(act, num);
        if (num >= __KSYS_BAD) {
            SETREGSTATUS(&act->reg, -ENOSYS);
            kernel_exit();
        }
        if (act->internal_flags & RTMUX_ITF_CANCEL_POSTED)
            thread_cancel_posted_refresh(act);
        act->syscall = (int) num;
        in_kcall_phase(num == __KSYS_PRIV ? priv_call_phase((unsigned) kap[0])
                                          : (int) num);
        __atomic_store_n(&pcpu_array[cpu].pc_syscall, (int) num,
                         __ATOMIC_RELEASE);
        SETREGSTATUS(&act->reg, 0);
        REGTYPE(&act->reg) = num;
        atomic_clr(&act->flags,
                   RTMUX_FLG_THR_KCALL_ERR_SET | RTMUX_FLG_THR_BUFF_MSG);
        interrupt_enable();

        /* Match the shared RISC-V kcall trace contract: snapshot identity
         * before a handler may reap its caller, and exclude peer wait time.
         */
        unsigned kcall_tr = _TRACE_KCALL_ARMED(num);
        uint32_t kcall_pid = kcall_tr ? _TRACE_KCALL_PID(act) : 0U;
        uint32_t kcall_tid = kcall_tr ? _TRACE_KCALL_TID(act) : 0U;
        uint64_t kcall_t0 = _TRACE_KCALL_TICKS(kcall_tr);
        int ret = ksys_call_table[num](act, &kargs);
        _TRACE_KCALL_EMIT(kcall_pid, kcall_tid, num, kcall_t0);
        lookup_rcvid_release();
        if (ret != ENOERROR) {
            bool displaced =
                get_active_thread(cpu) != act || act->state != STATE_RUNNING;
            if (!displaced)
                SETREGSTATUS(&act->reg, -(long) ret);
            inject_note_sched_return(
                act,
                displaced || (act->internal_flags & RTMUX_ITF_YIELD_TAIL) != 0);
        }
        kernel_exit();
    }
    unsigned fsc = esr & 0x3f;
    bool past_end = false;
    if (user && (ec == 0x20 || ec == 0x24)) {
        /* Break-before-make clears a live PTE under as_slock. Wait for the
         * replacement before deciding to signal an EL0 fault. An EL1 copy
         * fault can already hold a kernel lock and must not take this path.
         */
        unsigned long flags = kspinlock_lock_irqsave(&as_slock);
        bool retry = user_fault_stale(far, ec, esr);
        if (!retry && fsc >= 0x04 && fsc <= 0x07 && far < MAXVA)
            past_end = pte_walk_past_end(PA_TO_VA(cpu_page_table_root()), far);
        kspinlock_unlock_irqrestore(&as_slock, flags);
        if (retry)
            return;
    } else if (ec == 0x25 && user_fault_stale(far, ec, esr)) {
        return;
    }
    if (!user && (ec == 0x25 || ec == 0x21) && far < KERNEL_VIRT_BASE) {
        const struct fault_handlers *fh = pcpu_array[cpu].pc_xfer_handlers;
        if (fh && fh->fault)
            fh->fault(act, r, (esr & (1UL << 6)) ? SIGCODE_STORE : 0);
    }
    if (user && act) {
        KPRINTF_RATELIMITED(
            "AArch64 user fault pid=%d tid=%u pc=%lx far=%lx esr=%lx\n",
            act->process->pid, act->tid, r->pc, far, esr);
        int sig, code, fault;

        switch (ec) {
        case 0x20: /* Instruction abort from EL0 */
        case 0x24: /* Data abort from EL0 */
            if (fsc == 0x21) {
                sig = SIGBUS;
                code = BUS_ADRALN;
                fault = FLTACCESS;
            } else if (past_end) {
                sig = SIGBUS;
                code = BUS_ADRERR;
                fault = FLTPAGE;
            } else {
                sig = SIGSEGV;
                code = fsc >= 0x0c && fsc <= 0x0f ? SEGV_ACCERR : SEGV_MAPERR;
                fault = FLTPAGE;
            }
            break;
        case 0x22: /* PC alignment */
        case 0x26: /* SP alignment */
            sig = SIGBUS;
            code = BUS_ADRALN;
            fault = FLTACCESS;
            far = ec == 0x22 ? r->pc : r->gpr[31];
            break;
        case 0x3c: /* BRK */
            sig = SIGTRAP;
            code = TRAP_BRKPT;
            fault = FLTBPT;
            far = r->pc;
            break;
        default:
            sig = SIGILL;
            code = ILL_ILLOPC;
            fault = FLTILL;
            far = r->pc;
            break;
        }
        in_kcall_inc();
        in_kcall_phase(IN_KCALL_PHASE_FAULT);
        usr_fault(sig | (code << 8) | (fault << 16), act, far);
        kernel_exit();
    }
    kprintf(
        "AArch64 KERNEL FAULT cpu=%u pc=%lx lr=%lx sp=%lx far=%lx esr=%lx\n",
        cpu, r->pc, r->gpr[30], r->gpr[31], far, esr);
    halt();
}
