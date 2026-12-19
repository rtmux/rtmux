/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * RISC-V S-mode trap handler (C part), called from trap.S for every S-mode
 * trap. The argument is a CPU_REGISTERS frame on the kernel stack (the
 * thread_t.reg layout). An ecall that reschedules copies it to act->reg and
 * kernel_exit restores from there; interrupts and error returns restore
 * straight from the frame.
 */

#include <core/globals.h>
#include <rt-heap.h>
#include <cpu-inline.h>
#include <sbi.h>
#include <arch/fault.h>
#include <sv39-lookup.h> /* PTE_*, PX, PTE2PA, cpu_pte_lookup */
#include <page-refresh.h>
#include <stdatomic.h>
#ifdef CONFIG_DEBUG_INJECT
#include <private/inject.h> /* inject_spin_begin/end */
#endif

static const char *scause_name(uint64_t cause)
{
    switch (cause) {
    case RISCV_EXC_INSN_MISALIGNED:
        return "instruction address misaligned";
    case RISCV_EXC_INSN_ACCESS_FAULT:
        return "instruction access fault";
    case RISCV_EXC_ILLEGAL_INSN:
        return "illegal instruction";
    case RISCV_EXC_BREAKPOINT:
        return "breakpoint";
    case RISCV_EXC_LOAD_MISALIGNED:
        return "load address misaligned";
    case RISCV_EXC_LOAD_ACCESS_FAULT:
        return "load access fault";
    case RISCV_EXC_STORE_MISALIGNED:
        return "store address misaligned";
    case RISCV_EXC_STORE_ACCESS_FAULT:
        return "store access fault";
    case RISCV_EXC_ECALL_U:
        return "ecall from U-mode";
    case RISCV_EXC_ECALL_S:
        return "ecall from S-mode";
    case RISCV_EXC_INSN_PAGE_FAULT:
        return "instruction page fault";
    case RISCV_EXC_LOAD_PAGE_FAULT:
        return "load page fault";
    case RISCV_EXC_STORE_PAGE_FAULT:
        return "store page fault";
    default:
        return "unknown";
    }
}

/* user_fault_past_end — whether a U-mode page fault at va hit a page that is
 * mapped but past the end of the object it maps (PTE_SW_BUS), which POSIX mmap
 * makes SIGBUS rather than SIGSEGV. satp still names the faulting process's
 * page table, whose tables are freed only with the process, so the read-only
 * walk is safe without the as lock; a mark that changes under it decides only
 * which of the two signals a fault that has already happened gets.
 */
static int user_fault_past_end(uintptr_t va)
{
    pagetable_t pgdir =
        (pagetable_t) PA_TO_VA((r_satp() & PTE_PPN_MASK) << PGSHIFT);

    return va < MAXVA && sv39_past_end(pgdir, va);
}

/* user_fault_stale — whether a page fault at user va found an entry that now
 * allows the access, so a local fence is all it needs and the access is
 * retried. A MAP that only filled empty slots fences just the hart that made
 * it (ksys_manipulate), and Sv39 lets another hart running the address space
 * keep the invalid entry it read before. The walk is the read-only one
 * user_fault_past_end makes; A is set on every user entry and D on every
 * writable one that is not tracked (prot_to_pte_bits), so an entry that allows
 * the access cannot fault again once fenced; a tracked one takes its D here. An
 * S-mode access counts only with SUM set, the one way the kernel touches user
 * pages (xfer); an S-mode fetch never does. A store to a tracked entry whose
 * write access a page refresh holds (PTE_SW_WP) breaks the mark under as_slock
 * (page_refresh_break), which gives the entry PTE_W and PTE_D and fails the
 * refresh, and is retried with no wait; an entry remapped meanwhile is left as
 * it is then, and the retry takes it so.
 */
static int user_fault_stale(uintptr_t va, uint64_t scause, uint64_t sstatus)
{
    pagetable_t pgdir =
        (pagetable_t) PA_TO_VA((r_satp() & PTE_PPN_MASK) << PGSHIFT);
    uint64_t need = PTE_V | PTE_U | PTE_A;
    const uint64_t trk = PTE_V | PTE_U | PTE_A | PTE_R | PTE_W | PTE_SW_TRK;
    int level;
    pte_t *pte;
    pte_t e;

    if ((sstatus & SSTATUS_SPP) &&
        (!(sstatus & SSTATUS_SUM) || scause == RISCV_EXC_INSN_PAGE_FAULT))
        return 0;
    if (scause == RISCV_EXC_INSN_PAGE_FAULT)
        need |= PTE_X;
    else if (scause == RISCV_EXC_STORE_PAGE_FAULT)
        need |= PTE_W | PTE_D;
    else
        need |= PTE_R;
    if (va >= MAXVA)
        return 0;
    pte = sv39_lookup_leaf(pgdir, va, &level, &e);
    if (!pte)
        return 0;
    if (scause == RISCV_EXC_STORE_PAGE_FAULT && level == 0 &&
        pte_refresh_marked(e)) {
        /* One as_slock hold and one compare-and-swap. A kernel store through a
         * user address made with as_slock held by this hart, such as
         * ext_vaddrinfo's into the caller's kernel call arguments, breaks the
         * mark without taking it again (as_slock.owner_hart): the hold already
         * keeps the refresh between its check and its restore off.
         */
        if (as_slock.owner_hart == get_cpunum()) {
            (void) page_refresh_break(pte, PTE_W | PTE_D);
        } else {
            unsigned long sie = kspinlock_lock_irqsave(&as_slock);

            (void) page_refresh_break(pte, PTE_W | PTE_D);
            kspinlock_unlock_irqrestore(&as_slock, sie);
        }
        sfence_vma();
        return 1;
    }
    if (scause == RISCV_EXC_STORE_PAGE_FAULT && level == 0 && (e & trk) == trk &&
        !(e & PTE_D)) {
        /* The first store to a tracked page since it was cleaned: record it in
         * PTE_D and go on. Only an entry that is valid, user, accessed and
         * writable, and marked tracked, takes it; whoever changed or removed
         * the entry meanwhile wins, as the compare says.
         */
        while ((e & trk) == trk && !(e & PTE_D) &&
               !__atomic_compare_exchange_n(pte, &e, e | PTE_D, 0,
                                            __ATOMIC_ACQ_REL, __ATOMIC_RELAXED))
            ;
        /* PTE_D comes before the store it records, for a hart that reads the
         * bytes and then the entry (roottask's snapshot_page): neither the
         * release above nor the flush below orders the two.
         */
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
        sfence_vma();
        return 1;
    }
    if ((e & need) != need)
        return 0;
    sfence_vma();
    return 1;
}

/* Verbose U-mode fault report (CONFIG_UMODE_VERBOSE_FAULT_REPORT): beyond
 * deliver_fault()'s one-line summary, enough to tell a wild data pointer (fault
 * IP stable) from control-flow corruption (fault IP wanders). Read-only, and
 * every user access is validated through cpu_pte_lookup() first, so the dump
 * cannot itself fault.
 */
#ifdef CONFIG_UMODE_VERBOSE_FAULT_REPORT
#define FAULT_STACK_SCAN_BYTES 4096 /* how far up the stack to sieve   */
#define FAULT_STACK_SCAN_MAX 32     /* cap on candidate ret addrs      */

/* Print the PTE state of user va under label what; returns the leaf (0 if none). */
static uint64_t fault_pte_decode(pagetable_t pgdir,
                                 uintptr_t va,
                                 const char *what)
{
    int level;
    pte_t pv;

    if (!cpu_pte_lookup(pgdir, va, &level, &pv)) {
        /* Also a leaf the hardware faults on (W without R, misaligned superpage). */
        kprintf("  %-4s %lx  UNMAPPED or invalid leaf\n", what,
                (unsigned long) va);
        return 0;
    }
    kprintf("  %-4s %lx  pa=%lx [%c%c%c%c%c%c%c%c]\n", what, (unsigned long) va,
            (unsigned long) sv39_leaf_paddr(pv, level, va, NULL),
            (pv & PTE_V) ? 'V' : '-', (pv & PTE_R) ? 'R' : '-',
            (pv & PTE_W) ? 'W' : '-', (pv & PTE_X) ? 'X' : '-',
            (pv & PTE_U) ? 'U' : '-', (pv & PTE_G) ? 'G' : '-',
            (pv & PTE_A) ? 'A' : '-', (pv & PTE_D) ? 'D' : '-');
    return pv;
}

/* Diagnostic dump for a fatal user fault; caller guarantees act && act->process. */
static void dump_umode_fault(thread_t *act, uint64_t scause)
{
    CPU_REGISTERS *r = &act->reg;
    process_t *prp = act->process;
    uintptr_t ip = (uintptr_t) r->pc;
    uintptr_t sp = (uintptr_t) r->gpr[RISCV_REG_SP];
    uintptr_t stval = (uintptr_t) r_stval();
    uint64_t satp = r_satp();
    uint64_t pgdir_pa = (satp & ((1UL << 44) - 1)) << 12;
    pagetable_t pgdir = (pagetable_t) (pgdir_pa + KERNEL_VIRT_BASE);
    uintptr_t a;
    int n;

    kprintf("\n=== U-mode fault: pid=%d tid=%d scause=%lu (%s) ===\n",
            prp ? prp->pid : -1, act->tid, (unsigned long) scause,
            scause_name(scause));

    fault_pte_decode(pgdir, ip, "ip");
    fault_pte_decode(pgdir, stval, "addr");

    kprintf("  ra:%lx sp:%lx gp:%lx tp:%lx\n",
            (unsigned long) r->gpr[RISCV_REG_RA],
            (unsigned long) r->gpr[RISCV_REG_SP],
            (unsigned long) r->gpr[RISCV_REG_GP],
            (unsigned long) r->gpr[RISCV_REG_TP]);
    kprintf("  s0:%lx s1:%lx s2:%lx s3:%lx\n",
            (unsigned long) r->gpr[RISCV_REG_FP],
            (unsigned long) r->gpr[RISCV_REG_S1],
            (unsigned long) r->gpr[RISCV_REG_S2],
            (unsigned long) r->gpr[RISCV_REG_S3]);
    kprintf("  a0:%lx a1:%lx a2:%lx a3:%lx\n",
            (unsigned long) r->gpr[RISCV_REG_A0],
            (unsigned long) r->gpr[RISCV_REG_A1],
            (unsigned long) r->gpr[RISCV_REG_A2],
            (unsigned long) r->gpr[RISCV_REG_A3]);
    kprintf("  a4:%lx a5:%lx a6:%lx a7:%lx\n",
            (unsigned long) r->gpr[RISCV_REG_A4],
            (unsigned long) r->gpr[RISCV_REG_A5],
            (unsigned long) r->gpr[RISCV_REG_A6],
            (unsigned long) r->gpr[RISCV_REG_A7]);

    /* -O2 userland has no frame pointer: sieve [sp, sp+N) for words pointing
     * into an executable user page. Each word is read only after its page is
     * confirmed mapped and readable.
     */
    kprintf("  stack-scan from sp (X-mapped words = candidate ret addrs):\n");
    n = 0;
    for (a = sp; a < sp + FAULT_STACK_SCAN_BYTES && n < FAULT_STACK_SCAN_MAX;
         a += 8) {
        pte_t se, we;
        uint64_t w;

        if (!cpu_pte_lookup(pgdir, a, NULL, &se) ||
            (se & (PTE_V | PTE_R | PTE_U)) != (PTE_V | PTE_R | PTE_U))
            continue;
        w = *(volatile uint64_t *) a;
        if (w == 0 || w >= KERNEL_VIRT_BASE)
            continue;
        if (cpu_pte_lookup(pgdir, (uintptr_t) w, NULL, &we) &&
            (we & (PTE_V | PTE_X | PTE_U)) == (PTE_V | PTE_X | PTE_U)) {
            kprintf("    [sp+%-4lu] %lx\n", (unsigned long) (a - sp),
                    (unsigned long) w);
            n++;
        }
    }
    kprintf("=== end fault dump ===\n");
}
#endif /* CONFIG_UMODE_VERBOSE_FAULT_REPORT */

/* Supervisor software interrupt: run the pending IPI commands. */
static void ipi_handler(void)
{
    unsigned cpu = get_cpunum();

    pcpu_array[cpu].pc_ipi_handler_count++;

    /* Clear SSIP before reading ipicmds, or a wakeup can be lost. */
    w_sip(r_sip() & ~SIP_SSIP);

    uint32_t cmds = atomic_exchange_explicit(&pcpu_array[cpu].pc_ipicmds, 0,
                                             memory_order_acquire);
    if (cmds == 0)
        return;

    if (cmds & IPI_TLB_FLUSH) {
        /* Snapshot the request ticket before the sfence so the ack only covers
         * stores from requesters whose ticket we already observed — cumulative
         * ordering then guarantees the sfence flushes them. A later request
         * (req past the snapshot) simply waits for the next pass. Counters are
         * monotonic; the requester uses serial-number comparison so wraparound
         * is harmless.
         */
        unsigned req = atomic_load_explicit(&pcpu_array[cpu].pc_tlb_flush_req,
                                            memory_order_acquire);
        __asm__ volatile("sfence.vma" ::: "memory");
        atomic_store_explicit(&pcpu_array[cpu].pc_tlb_flush_done, req,
                              memory_order_release);
    }

    if ((cmds & IPI_CLOCK_LOAD) && !kopt.disable_timer)
        (void) arch_timer_reload(qtimeptr); /* honor the dynamic deadline */

    if (cmds & IPI_PARKIT) {
        uint64_t bit = 1ULL << cpu;
        __atomic_store_n(&pcpu_array[cpu].pc_alive, false, __ATOMIC_RELEASE);
        __atomic_and_fetch(&online_cpu_mask, ~bit, __ATOMIC_RELEASE);
        __atomic_and_fetch(&legal_cpu_bitmask, ~bit, __ATOMIC_RELEASE);
        for (;;)
            __asm__ volatile("wfi");
    }

    if (cmds & IPI_CRASH) {
        /* A sibling is crashing: snapshot state and join the rendezvous, so no
         * dispatch here trips over broken state during the dump. No return.
         */
        crash_quiesce_self();
    }

    if (cmds & IPI_TLB_SAFE) {
        extern void set_safe_as(unsigned cpu);
        set_safe_as(cpu);
    }

    /* IPI_RESCHED: an idle hart re-evaluates once wfi returns, but a hart in
     * a U-mode thread would sret straight back and strand the readied thread,
     * so mark it for the trap-return dispatch gate; resched() re-checks
     * priority. IPI_TIMESLICE and IPI_CHECK_INTR need only the wfi wakeup.
     */
#ifdef CONFIG_DEBUG_INJECT
    if (cmds & IPI_DEBUG_SPIN) {
        /* Busy-wait with interrupts off so this hart looks stalled;
         * UINT32_MAX hangs for ever.
         */
        uint32_t ms = pcpu_array[cpu].pc_inject_spin_ms;
        uint64_t per_ms = qtimeptr->cycles_per_sec / 1000;
        uint64_t end = r_time() + (uint64_t) ms * per_ms;

        /* Tell intrevent_flush's debug watchdog this stall is deliberate. */
        inject_spin_begin();
        if (pcpu_array[cpu].pc_inject_hold_console)
            kprintf_inject_hold(ms);
        else
            while (ms == UINT32_MAX || r_time() < end)
                ;
        inject_spin_end();
    }
#endif
    if (cmds & IPI_RESCHED) {
        thread_t *cur = get_active_thread(cpu);
        if (cur)
            atomic_fetch_or_explicit(&cur->async_flags, RTMUX_ATF_SMP_RESCHED,
                                     memory_order_release);
    }
}

/* Common tail of the S-mode preempt path and the U-mode trap-return dispatch
 * gates. kernel_exit drops in_kcall before __kernel_restore, so the dispatched
 * thread runs with in_kcall == 0.
 */
static void __attribute__((noreturn)) enter_dispatch_exit(void)
{
    in_kcall_inc();
    in_kcall_phase(IN_KCALL_PHASE_DISPATCH);
    kernel_exit();
}

/* An interrupt handler can dispatch a ready thread on this hart. In that case
 * the interrupted frame can already belong to a thread running elsewhere.
 * Never restore it directly or read its status after handling the interrupt.
 */
static void interrupt_return(CPU_REGISTERS *interrupted, bool from_user)
{
    if (from_user) {
        unsigned cpu = get_cpunum();
        thread_t *cur = get_active_thread(cpu);
        bool same = cur && &cur->reg == interrupted;
        bool pending = atomic_load_explicit(&prio_defer_pending[cpu],
                                            memory_order_relaxed);
        unsigned resched =
            same ? atomic_load_explicit(&cur->async_flags,
                                        memory_order_acquire) &
                       (RTMUX_ATF_TIMESLICE | RTMUX_ATF_SMP_RESCHED)
                 : 0;

        /* A sampled return is decided without the preemption sentinel, so that
         * nothing but the queued settle can send it to the dispatcher. The
         * sentinel stays set for kernel_exit to consume.
         */
        bool sampled = same && pending && !resched && inject_busy_gate(cur);
        bool dispatch = !same ||
                        (!sampled && pcpu_array[cpu].pc_pending_preempt_prio) ||
                        pending || resched;
        if (sampled)
            inject_busy_return(dispatch);
        if (dispatch)
            enter_dispatch_exit();
    }
}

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
    return IN_KCALL_PHASE_PRIV;
}

/* User FP state is saved at every trap from U-mode in which the thread dirtied
 * it, not at switch-out: the scheduler links a preempted thread onto a run
 * queue before it marks the next one running, so another hart could dispatch it
 * before a switch-out hook ran. The kernel never executes FP instructions, so
 * the registers still hold the thread's values, and stay live (FS=Clean).
 */
static inline void fpu_trap_save(CPU_REGISTERS *regs)
{
    if (!(regs->sstatus & SSTATUS_SPP) &&
        (regs->sstatus & SSTATUS_FS) == SSTATUS_FS_DIRTY) {
        thread_t *thp = get_active_thread(get_cpunum());

        if (thp && thp->fpudata) {
            cpu_fpu_save(FPUDATA_PTR(thp->fpudata));
            regs->sstatus =
                (regs->sstatus & ~(uint64_t) SSTATUS_FS) | SSTATUS_FS_CLEAN;
        }
    }
}

/* RV64D FP major opcodes and CSR accesses to fflags/frm/fcsr. The ABI has no C
 * extension, so a 16-bit encoding is never FP here.
 */
static int insn_is_fp(uint32_t insn)
{
    switch (insn & 0x7f) {
    case 0x07: /* FLW/FLD */
    case 0x27: /* FSW/FSD */
    case 0x43:
    case 0x47:
    case 0x4b:
    case 0x4f:
    case 0x53: /* OP-FP */
        return 1;
    case 0x73: { /* SYSTEM: CSR access to fflags(1), frm(2), fcsr(3) */
        uint32_t csr = insn >> 20;

        uint32_t f3 = (insn >> 12) & 7;

        return f3 != 0 && f3 != 4 && csr >= 1 && csr <= 3;
    }
    default:
        return 0;
    }
}

/* First FP instruction since this thread last lost the FP registers: allocate
 * its save area if it has none (only a boot-made thread; thread_create
 * allocates the rest zeroed), load it, own this hart's registers, and retry.
 * Returns 0 (illegal instruction) if not an FP use or out of memory.
 */
static int fpu_first_use(thread_t *thp, CPU_REGISTERS *regs)
{
    unsigned cpu = get_cpunum();
    uint32_t insn = (uint32_t) r_stval();
    FPU_REGISTERS *fp;

    /* Only a thread with FP disabled can be taking a first-use trap; with FS
     * already on, an illegal FP encoding would otherwise retry forever.
     */
    if ((regs->sstatus & SSTATUS_FS) != SSTATUS_FS_OFF)
        return 0;
    if (!insn && xfer_memcpy(&insn, (void *) (uintptr_t) regs->pc,
                             sizeof insn) != 0)
        return 0;
    if (!insn_is_fp(insn))
        return 0;

    fp = FPUDATA_PTR(thp->fpudata);
    if (!fp) {
        if (!(fp = object_alloc(NULL, &fpu_souls))) { /* uncharged */
            KPRINTF_RATELIMITED("fpu_souls exhausted pid=%d tid=%u\n",
                                thp->process->pid, thp->tid);
            return 0;
        }
        memset(fp, 0, sizeof *fp);
    }
    cpu_fpu_restore(fp);
    pcpu_array[cpu].pc_active_fpu = thp;
    thp->fpudata = (FPU_REGISTERS *) ((uintptr_t) fp | cpu);
    regs->sstatus =
        (regs->sstatus & ~(uint64_t) SSTATUS_FS) | SSTATUS_FS_CLEAN;
    return 1;
}

#ifdef INTR_CONTEXT_DIAGNOSTICS
/* One writer per slot. Publish only with SIE off, keeping the sequence even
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
        .ist_tid =
            __atomic_load_n(&ctx->ist_tid, __ATOMIC_RELAXED),
    };
}

static void intr_context_publish(unsigned cpu, struct intr_context next)
{
    struct intr_context *ctx = &intr_slots[cpu].ctx;
    atomic_uint *seq = &intr_slots[cpu].seq;
    /* IPI_TLB_SAFE can return from as_switch with SIE set. */
    unsigned long sie = interrupt_save();
    unsigned s = atomic_load_explicit(seq, memory_order_relaxed);

    atomic_store_explicit(seq, s + 1, memory_order_relaxed);
    atomic_thread_fence(memory_order_release);
    __atomic_store_n(&ctx->depth, next.depth, __ATOMIC_RELAXED);
    __atomic_store_n(&ctx->level_plus_one, next.level_plus_one,
                     __ATOMIC_RELAXED);
    __atomic_store_n(&ctx->ist_pid, next.ist_pid, __ATOMIC_RELAXED);
    __atomic_store_n(&ctx->ist_tid, next.ist_tid,
                     __ATOMIC_RELAXED);
    atomic_store_explicit(seq, s + 2, memory_order_release);
    interrupt_restore(sie);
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

static void intr_context_mark(unsigned cpu, unsigned depth, int level,
                              const thread_t *ist)
{
    intr_context_publish(cpu, (struct intr_context) {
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
 * holds the entry, a handler's level-queue reads must not move before its
 * increment nor after its decrement: acquire and release give that, each still
 * one amoadd.w.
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

/* C entry for every S-mode trap: interrupts, ecalls, and exceptions. */
void strap_handler_c(CPU_REGISTERS *regs)
{
    uint64_t scause = r_scause();

    fpu_trap_save(regs);

    /* For the monitor kthread: a timer trap's PC shows where the kernel spins. */
    unsigned _mon_cpu = get_cpunum();
    pcpu_array[_mon_cpu].pc_last_kernel_pc = regs->pc;
    pcpu_array[_mon_cpu].pc_last_scause = scause;

    if (scause & (1UL << 63)) {
        struct intr_context outer;
        bool from_user = !(regs->sstatus & SSTATUS_SPP);
        unsigned long _cause_early = scause & ~(1UL << 63);

        /* ipi_handler() is lock-free, so it runs here with SIE off. */
        if (_cause_early == RISCV_INT_SSW) {
            uint8_t heap_ctx = rt_heap_ctx_enter(_mon_cpu, RT_HEAP_CTX_TRAP);

            inkernel_intr_enter(_mon_cpu, &outer);
            ipi_handler();
            inkernel_intr_leave(_mon_cpu, &outer);
            rt_heap_ctx_leave(_mon_cpu, heap_ctx);

            /* SSW skips the dispatch gate below: honor an IPI_RESCHED on a
             * U-mode return here. S-mode returns drain on their own kernel_exit.
             */
            interrupt_return(regs, from_user);
            return;
        }

        /* Charge kernel heap use until the dispatch below is done to the
         * interrupt (rt-heap.h); restored before interrupt_return.
         */
        unsigned long cause = scause & ~(1UL << 63);
        uint8_t heap_ctx = rt_heap_ctx_enter(
            _mon_cpu,
            cause == RISCV_INT_STIMER ? RT_HEAP_CTX_TIMER : RT_HEAP_CTX_TRAP);

        /* Pre-drain pending IPIs: with SIE off no SSW trap fires until sret,
         * and a peer may be spinning on our ack (the IPI_TLB_SAFE round trip
         * in kext_process_shutdown).
         */
        if (atomic_load_explicit(&pcpu_array[_mon_cpu].pc_ipicmds,
                                 memory_order_acquire) != 0) {
            inkernel_intr_enter(_mon_cpu, &outer);
            ipi_handler();
            inkernel_intr_leave(_mon_cpu, &outer);
        }

        inkernel_intr_enter(_mon_cpu, &outer);

        /* The dispatch reads RCU-sched data (the process and thread vectors,
         * threads), and it can run with in_kcall at 0 (an interrupt taken in
         * user mode or in the idle loop): open a read section for
         * rcu_sched_synchronize before the first read. A trap into a kernel
         * call is already counted, and that call cannot leave it meanwhile.
         */
        bool rcu_reader = in_kcall_get_self() == 0;

        if (rcu_reader)
            rcu_sched_reader_enter();

        /* Hold the kspinlock nesting depth for the whole dispatch: handlers
         * wake threads through ready(), whose outermost unlock re-enables SIE,
         * and a nested clock interrupt could overflow timer_expiry's per-hart
         * deferred-fire buffer and lose timeouts. Held, those unlocks are
         * inner and leave SIE off until the trap returns.
         */
        pcpu_array[_mon_cpu].pc_kspin_depth++;
#if defined(CONFIG_INSTRUMENTATION)
        /* Handler locks are inner, so the dispatch is the one IRQ-off window. */
        irqoff_open(LOCK_CLASS_INTREVENT);
#endif

        register unsigned long sp_at_entry __asm__("sp");
        unsigned long saved_sp = sp_at_entry;

        if (cause == RISCV_INT_STIMER) {
            /* Single writer per slot, read cross-hart by the tickless idle
             * diagnostic: relaxed atomics.
             */
            extern _Atomic uint64_t stimer_intr_count[];
            atomic_fetch_add_explicit(&stimer_intr_count[_mon_cpu], 1,
                                      memory_order_relaxed);
#ifdef CONFIG_STALL_DETECTOR
            /* Neighbour watchdog progress mark and check, ahead of the
             * in-kernel short-circuit: a hart spinning in the kernel on the
             * stalled one takes only that minimal path.
             */
            atomic_fetch_add_explicit(&pcpu_array[_mon_cpu].pc_timer_progress,
                                      1, memory_order_relaxed);
            hartwatch_tick();
#endif

            /* In the kernel, only rearm: no C handler code runs. Likewise
             * before pc_alive (set in idle() before any clock handler is
             * attached): boot's kernel_init runs without a kcall, and
             * interrupt_level[0].queue is not built yet.
             */
            if (in_kernel_context() || !pcpu_array[_mon_cpu].pc_alive) {
                if (!kopt.disable_timer)
                    (void) arch_timer_reload(qtimeptr);
            } else {
                /* clock_handler returns NULL; timer_fire delivers inline. */
                intr_level_t *ilp = &interrupt_level[0];
                intr_context_mark(_mon_cpu, outer.depth + 1, 0, NULL);
                interrupt_t *itp = ilp->queue;
                while (itp) {
                    itp->fire_count++;
                    if (itp->handler) {
                        (void) itp->handler(itp->area, itp->id);
                    }
                    itp = itp->next;
                }
            }
        } else if (cause == RISCV_INT_SEXT) {
            extern int plic_claim(void);
            extern void plic_complete(int irq);
            int irq = plic_claim();
            if (irq > 0) {
                /* PLIC vector = PLIC_VECTOR_BASE + irq, as interrupt_attach. */

                int level = get_interrupt_level(NULL, (unsigned) (irq + 32));
                if (level < 0) {
                    plic_complete(irq);
                } else {
                    intr_level_t *ilp = &interrupt_level[level];
                    interrupt_t *itp;

                    /* Claim and mask (priority=0) in one intr_slock section
                     * before any wake: a receiver woken below can unmask at
                     * once on another hart and must find the mask and the
                     * claim. The complete waits for __interrupt_unmask so the
                     * gateway goes InService->Idle, not Pending (a spurious
                     * IRQ). Reading the queue in the same section means a
                     * racing attach is in it or completes this claim.
                     */
                    intr_context_mark(_mon_cpu, outer.depth + 1, level, NULL);
                    itp = interrupt_mask_claim((unsigned) level, irq);

                    while (itp) {
                        itp->fire_count++;
                        _TRACE_IRQ_CLAIM(ilp, itp);

                        /* Every delivery is inline: no deferred-event queue. */
                        if (itp->kind == INTR_KIND_THREAD && itp->thread) {
                            thread_t *target = itp->thread;

                            /* IRQ pinning invariant: the source is SENABLE'd
                             * only on the owner hart and the IST's runmask
                             * pins it there, so target is active here or
                             * blocked in STATE_INTR on this hart. The IST
                             * dispatch trace fires from ksys_interrupt_wait
                             * (docs/irq-contract.md).
                             */
                            intr_context_mark(_mon_cpu, outer.depth + 1,
                                              level, target);
                            inject_irq_target_stall(itp, target);
                            interrupt_ist_wake(
                                target, get_active_thread(get_cpunum()),
                                itp->flags & RTMUX_INTR_FLAGS_PROCESS);
                            intr_context_mark(_mon_cpu, outer.depth + 1,
                                              level, NULL);
                        } else if (itp->kind == INTR_KIND_EVENT) {
                            /* SIGEV_THREAD is rejected at registration. */
                            sigevent_deliver_inline(&itp->event, itp->thread,
                                                    itp->nresv);
                        }
                        if (itp->thread)
                            inject_irq_dispatch_stall(itp->thread->process);

                        /* INTR_KIND_HANDLER is never on a PLIC vector. */
                        itp = itp->next;
                    }
                } /* else (level >= 0) */
            }
        }
        {
            register unsigned long sp_now __asm__("sp");
            if (sp_now != saved_sp) {
                kprintf(
                    "INTR BUG: sp changed! cause=%lu "
                    "sp_entry=%lx sp_now=%lx\n",
                    cause, saved_sp, sp_now);
                crash();
            }
        }

#ifndef NDEBUG
        /* Nothing in the dispatch may turn interrupts back on: a nested timer
         * interrupt would stack fires past the deferred-fire buffer and lose
         * them. Code a handler reaches uses interrupt_enable_unnested.
         */
        if (intr_get()) {
            kprintf("INTR BUG: interrupts enabled in dispatch cause=%lu\n",
                    cause);
            crash();
        }
#endif

#if defined(CONFIG_INSTRUMENTATION)
        irqoff_close();
#endif
        pcpu_array[_mon_cpu].pc_kspin_depth--;
        if (rcu_reader)
            rcu_sched_reader_exit();
        inkernel_intr_leave(_mon_cpu, &outer);
        rt_heap_ctx_leave(_mon_cpu, heap_ctx);

        /* On a U-mode return, dispatch through kernel_exit for an inline
         * higher-priority wakeup (pc_pending_preempt_prio) or a pending
         * TIMESLICE/SMP_RESCHED: a CPU-bound U-mode thread makes no kcall to
         * drain the flag, so its slice would never end. S-mode returns drain
         * on their own kernel_exit.
         */
        interrupt_return(regs, from_user);
        return;
    }

    /* An S-mode ecall comes from cpu_force_thread_destroyall() pointing a
     * roottask thread's PC at kcallptr.
     */
    if (RISCV_EXC_IS_ECALL(scause)) {
        /* Clamp before narrowing, so a number with high bits set is refused
         * as out of range instead of aliasing a live call.
         */
        uint64_t a7 = regs->gpr[RISCV_REG_A7];
        unsigned num = a7 < __KSYS_BAD ? (unsigned) a7 : __KSYS_BAD;
        int from_smode = (scause == RISCV_EXC_ECALL_S);

        union kcall_args kargs;
        memset(&kargs, 0, sizeof(kargs));
        uint64_t *kap = (uint64_t *) &kargs;
        kap[0] = regs->gpr[RISCV_REG_A0];
        kap[1] = regs->gpr[RISCV_REG_A1];
        kap[2] = regs->gpr[RISCV_REG_A2];
        kap[3] = regs->gpr[RISCV_REG_A3];
        kap[4] = regs->gpr[RISCV_REG_A4];
        kap[5] = regs->gpr[RISCV_REG_A5];

#ifdef CONFIG_TRACE_SYSCALLS
        /* An out-of-range number is reported, rate-limited, below. */
        if (num != __KSYS_DBGPRINT && num != __KSYS_BAD) {
            static const char *const _knames[] = {
                [0] = "nop",
                [1] = "trace_event",
                [2] = "priv",
                [3] = "dbgprint",
                [7] = "cpupage_get",
                [8] = "cpupage_set",
                [10] = "msg_current",
                [11] = "msg_sendv",
                [12] = "msg_sendvnc",
                [13] = "msg_error",
                [14] = "msg_recv",
                [15] = "msg_replyv",
                [16] = "msg_readv",
                [17] = "msg_writev",
                [18] = "msg_rdwr",
                [19] = "msg_info",
                [20] = "send_notification",
                [21] = "deliver_ev",
                [22] = "msg_keydata",
                [23] = "msg_readiov",
                [24] = "msg_rcvnotification",
                [25] = "msg_verify_ev",
                [35] = "ch_create",
                [36] = "ch_destroy",
                [39] = "con_attach",
                [40] = "con_detach",
                [41] = "con_srvinfo",
                [42] = "con_cliinfo",
                [43] = "con_flags",
                [46] = "thr_create",
                [47] = "thr_destroy",
                [48] = "thr_destroyall",
                [49] = "thr_detach",
                [50] = "thr_join",
                [52] = "thr_ctl",
                [65] = "clock_time",
                [67] = "clock_period",
                [70] = "timer_cre",
                [71] = "timer_del",
                [72] = "timer_set",
                [75] = "timer_timeout",
                [78] = "sync_create",
                [79] = "sync_destroy",
                [80] = "mtx_lock",
                [81] = "mtx_unlock",
                [82] = "cv_wait",
                [83] = "cv_signal",
                [84] = "sem_post",
                [85] = "sem_wait",
                [88] = "sched_get",
                [89] = "sched_set",
                [90] = "sched_yield",
            };
            const char *_nm =
                (num < sizeof(_knames) / sizeof(_knames[0]) && _knames[num])
                    ? _knames[num]
                    : "?";
            kprintf("ecall: %-14s(%3u) a0=%lx a1=%lx a2=%lx\n", _nm, num,
                    regs->gpr[RISCV_REG_A0], regs->gpr[RISCV_REG_A1],
                    regs->gpr[RISCV_REG_A2]);
        }
#endif

        /* Routes the timer trap to its minimal path (in_kernel_context()).
         * kernel_exit decrements on success; the error returns below do.
         */
        in_kcall_inc();

        /* For a U-mode ecall regs is &act->reg (sscratch held it since
         * __kernel_restore), which, unlike _actives[cpu], cannot lag: a
         * block() fallback can clear that slot shortly before the ecall. An
         * S-mode ecall has a stack frame, and _actives is coherent there.
         */
        thread_t *act;
        if (from_smode) {
            act = get_active_thread(get_cpunum());
        } else {
            act = (thread_t *) ((char *) regs -
                                __builtin_offsetof(thread_t, reg));
        }

        /* Do NOT self-heal _actives[cpu] from act: its state may not be
         * RUNNING yet, which trips unready()'s invariant. Cross-CPU readers of
         * _actives tolerate brief lag.
         */

        if (!act->process) {
            /* Mid-teardown on another CPU: drop it from pc_curthread so
             * kernel_exit idles instead of restoring a soul about to be freed
             * (the "__kernel_restore PC=0!" FATAL).
             */
            kprintf(
                "ecall: cpu %u thread tid=%u has NULL process "
                "(teardown race), redispatching\n",
                get_cpunum(), act->tid);
            set_active_thread(get_cpunum(), NULL);
            kernel_exit();
        }

        if (from_smode) {
            /* Keep SUM so handlers reach user memory, and FS. */
            act->reg = *regs;
            act->reg.sstatus = SSTATUS_SPP | SSTATUS_SPIE | SSTATUS_SUM |
                               (regs->sstatus & SSTATUS_FS);
        }

        act->reg.pc += 4;

        /* What a stepped transfer saved resumes only into the restart of the
         * call that saved it.
         */
        xfer_begin_call(act, num);

        /* After advancing the PC, so the ecall is not retried forever. */
        if (num >= __KSYS_BAD) {
            KPRINTF_RATELIMITED("ecall: invalid syscall %lx from sepc=%lx\n",
                                (unsigned long) a7,
                                (unsigned long) (act->reg.pc - 4));
            SETKSTATUS(act, -ENOSYS); /* kcall_err()'s encoding */
            lookup_rcvid_release();
            in_kcall_dec();
            return;
        }

        act->syscall = (int32_t) num;
        if (num == __KSYS_PRIV) {
            __atomic_store_n(&pcpu_array[get_cpunum()].pc_syscall,
                             priv_call_phase((unsigned) kap[0]),
                             __ATOMIC_RELEASE);
        } else {
            __atomic_store_n(&pcpu_array[get_cpunum()].pc_syscall, (int) num,
                             __ATOMIC_RELEASE);
        }
        SETREGSTATUS(&act->reg, 0);
        REGTYPE(&act->reg) = num;

        /* A stale KCALL_ERR_SET makes ksys_sync_condvar_wait return unblocked. */
        if (act->flags & (RTMUX_FLG_THR_KCALL_ERR_SET | RTMUX_FLG_THR_BUFF_MSG))
            atomic_clr(&act->flags,
                       (RTMUX_FLG_THR_KCALL_ERR_SET | RTMUX_FLG_THR_BUFF_MSG));

        /* Keep the word a blocking hart reads about a pending cancel true. */
        if (act->internal_flags & RTMUX_ITF_CANCEL_POSTED)
            thread_cancel_posted_refresh(act);

        /* For KCALL_RESTART: a0 gets overwritten with the status. */
        act->kcall_c_args[0] = kap[0];
        act->kcall_c_args[1] = kap[1];
        act->kcall_c_args[2] = kap[2];
        act->kcall_c_args[3] = kap[3];
        act->kcall_c_args[4] = kap[4];
        act->kcall_c_args[5] = kap[5];

        /* Per-kernel-call cost span: handler only, before any switch; act is
         * never dereferenced on the way out (trace/events.h).
         */
        unsigned kcall_tr = _TRACE_KCALL_ARMED(num);
        uint32_t kcall_pid = kcall_tr ? _TRACE_KCALL_PID(act) : 0U;
        uint32_t kcall_tid = kcall_tr ? _TRACE_KCALL_TID(act) : 0U;
        uint64_t kcall_t0 = _TRACE_KCALL_TICKS(kcall_tr);
        int ret = ksys_call_table[num](act, &kargs);
        _TRACE_KCALL_EMIT(kcall_pid, kcall_tid, num, kcall_t0);

        /* Close any lookup_rcvid RCU section the body left open (idempotent). */
        lookup_rcvid_release();

        if (ret == ENOERROR) {
            kernel_exit();
        }

        /* A displaced caller already published its status and may now be
         * running on another hart. Check ownership before touching its frame.
         * A deferred yield still owns the frame until kernel_exit. */
        bool displaced = get_active_thread(get_cpunum()) != act ||
                         act->state != STATE_RUNNING;
        if (!displaced)
            SETKSTATUS(act, -(long) ret);
        bool switch_pending =
            displaced || (act->internal_flags & RTMUX_ITF_YIELD_TAIL) != 0;

        inject_note_sched_return(act, switch_pending);

        /* A timer due on the boot hart (clock_catch_up) or a queued priority
         * update (MsgCurrent) is settled by kernel_exit before U-mode resumes.
         */

        if (!from_smode &&
            (clock_catch_up_due(get_cpunum()) ||
             atomic_load_explicit(&prio_defer_pending[get_cpunum()],
                                  memory_order_relaxed)))
            switch_pending = true;
        if (switch_pending) {
            kernel_exit();
        }

        /* Resuming without kernel_exit: an interrupt the call returns with is
         * the thread's now.
         */
        if (act->internal_flags & RTMUX_ITF_INTR_WOKEN)
            ITF_CLR(act, RTMUX_ITF_INTR_WOKEN_ALL);

        /* S-mode: regs is the caller's stack frame, a different copy from
         * act->reg, so it needs the return value too.
         */
        if (from_smode)
            regs->gpr[RISCV_REG_A0] = (uint64_t) (-(long) ret);
        in_kcall_dec();
        return;
    }

    /* xfer recovery: only for a user stval; a kernel-address fault under an
     * xfer handler is a kernel bug and falls through to the crash dump.
     */
    if (RISCV_EXC_IS_PAGE_FAULT(scause)) {
        unsigned cpu = get_cpunum();
        const struct fault_handlers *fh = pcpu_array[cpu].pc_xfer_handlers;

        /* An entry filled since this hart cached it invalid: fence, retry. */
        if (user_fault_stale(r_stval(), scause, regs->sstatus))
            return;
        if (fh && fh->fault) {
            uint64_t fault_addr = r_stval();
            if (fault_addr < KERNEL_VIRT_BASE) {
                /* Rate-limited: any process can reach this on demand. */
                thread_t *act = get_active_thread(cpu);
                unsigned flags = RISCV_EXC_IS_STORE(scause) ? SIGCODE_STORE : 0;

                KPRINTF_RATELIMITED(
                    "XFER fault: cpu=%u sepc=%lx stval=%lx scause=%lu "
                    "(%s) flags=%x pid=%d tid=%u\n",
                    cpu, (unsigned long) r_sepc(), (unsigned long) fault_addr,
                    scause, scause_name(scause), flags,
                    (act && act->process) ? act->process->pid : -1,
                    act ? act->tid : 0U);
                fh->fault(act, &act->reg, flags); /* longjmps */
            }
            kprintf(
                "XFER BUG: page fault at kernel VA %lx during xfer "
                "(sepc=%lx scause=%lu)\n",
                (unsigned long) fault_addr, (unsigned long) r_sepc(), scause);
        }
    }

    if (!(regs->sstatus & SSTATUS_SPP)) {
        thread_t *act = get_active_thread(get_cpunum());
        if (act && act->process) {
            int signo, code;

            switch (scause) {
            case RISCV_EXC_INSN_MISALIGNED:
                signo = SIGBUS;
                code = BUS_ADRALN;
                break;
            case RISCV_EXC_INSN_ACCESS_FAULT:
                signo = SIGSEGV;
                code = SEGV_ACCERR;
                break;
            case RISCV_EXC_ILLEGAL_INSN: {
                uint8_t heap_ctx =
                    rt_heap_ctx_enter(_mon_cpu, RT_HEAP_CTX_TRAP);
                int fp = fpu_first_use(act, regs);

                rt_heap_ctx_leave(_mon_cpu, heap_ctx);
                if (fp)
                    return;
                signo = SIGILL;
                code = ILL_ILLOPC;
                break;
            }
            case RISCV_EXC_LOAD_MISALIGNED:
            case RISCV_EXC_STORE_MISALIGNED:
                signo = SIGBUS;
                code = BUS_ADRALN;
                break;
            case RISCV_EXC_LOAD_ACCESS_FAULT:
            case RISCV_EXC_STORE_ACCESS_FAULT:
                signo = SIGSEGV;
                code = SEGV_ACCERR;
                break;
            case RISCV_EXC_INSN_PAGE_FAULT:
            case RISCV_EXC_LOAD_PAGE_FAULT:
            case RISCV_EXC_STORE_PAGE_FAULT:
                if (user_fault_past_end(r_stval())) {
                    signo = SIGBUS;
                    code = BUS_ADRERR;
                } else {
                    signo = SIGSEGV;
                    code = SEGV_MAPERR;
                }
                break;
            default:
                signo = SIGILL;
                code = ILL_ILLOPC;
                break;
            }

            int code_signo = signo | (code << 8) | (FLTPAGE << 16);

#ifdef CONFIG_UMODE_VERBOSE_FAULT_REPORT
            {
                /* Own rate limit: a crash loop must not buy a dump per fault. */
                static struct kprintf_ratelimit dump_rl;

                if (kprintf_rl_admit(&dump_rl, NULL, NULL))
                    dump_umode_fault(act, scause);
            }
#endif

            in_kcall_inc();
            in_kcall_phase(IN_KCALL_PHASE_FAULT);
            usr_fault(code_signo, act, r_stval());
            kernel_exit();
        }
    }

    /* S-mode exception (or a U-mode one with no thread): dump and halt. */
    uint64_t sepc = r_sepc();
    uint64_t stval = r_stval();

    /* Already in a crash dump: a one-line marker, then the rendezvous. */
    crash_recursive_check(scause, sepc, stval);

    /* Until crash_rendezvous(), kprintf on this CPU goes to a private staging
     * buffer; one elected printer dumps every CPU's in id order.
     */
    kprintf_crash_mode_on();

    int from_umode = !(regs->sstatus & SSTATUS_SPP);
    thread_t *act = get_active_thread(get_cpunum());

    /* act may be a freed soul poisoned with 0x6d, which survives a NULL check;
     * a live soul is 8-aligned and >= KERNEL_VIRT_BASE, so range-check each
     * deref rather than fault again and lose the original crash.
     */
    int act_ok = act && ((uintptr_t) act & 7) == 0 &&
                 (uintptr_t) act >= KERNEL_VIRT_BASE;
    process_t *aprp = act_ok ? act->process : NULL;
    int proc_ok = aprp && ((uintptr_t) aprp & 7) == 0 &&
                  (uintptr_t) aprp >= KERNEL_VIRT_BASE;
    kprintf("\n*** trap from %s on cpu %d (act=%p tid%d pid%d%s) ***\n",
            from_umode ? "U-mode" : "S-mode", get_cpunum(), (void *) act,
            act_ok ? (int) act->tid : -1, proc_ok ? (int) aprp->pid : -1,
            (act_ok && !proc_ok) ? " <ACT FREED/POISON>" : "");

    kprintf("  scause: %lu (%s)\n", scause, scause_name(scause));
    kprintf("  sepc:   0x%lx\n", sepc);
    kprintf("  stval:  0x%lx\n", stval);

    if (scause == RISCV_EXC_LOAD_PAGE_FAULT ||
        scause == RISCV_EXC_STORE_PAGE_FAULT ||
        scause == RISCV_EXC_INSN_PAGE_FAULT) {
        uint64_t satp = r_satp();
        uint64_t pgdir_pa = (satp & ((1UL << 44) - 1)) << 12;
        pagetable_t pgdir = (pagetable_t) (pgdir_pa + KERNEL_VIRT_BASE);
        int level;
        pte_t leaf;
        if (!cpu_pte_lookup(pgdir, (uintptr_t) stval, &level, &leaf)) {
            unsigned l2_idx = (unsigned) ((stval >> 30) & 0x1ff);
            unsigned l1_idx = (unsigned) ((stval >> 21) & 0x1ff);
            unsigned long l2e = (unsigned long) pgdir[l2_idx];

            kprintf("  pgwalk: va=%lx UNMAPPED or invalid leaf "
                    "(pgdir@%p L2[%u]=%lx)\n",
                    (unsigned long) stval, pgdir, l2_idx, l2e);

            /* An L2 leaf's PPN names memory, not an L1 table. */
            if ((l2e & PTE_V) && !sv39_is_leaf(l2e)) {
                pagetable_t l1 =
                    (pagetable_t) ((PTE2PA(l2e)) + KERNEL_VIRT_BASE);
                unsigned long l1e = (unsigned long) l1[l1_idx];
                kprintf("  pgwalk:   L1@%p[%u]=%lx\n", l1, l1_idx, l1e);
                if ((l1e & PTE_V) && !sv39_is_leaf(l1e)) {
                    pagetable_t l0 =
                        (pagetable_t) ((PTE2PA(l1e)) + KERNEL_VIRT_BASE);
                    unsigned l0_idx = (unsigned) ((stval >> 12) & 0x1ff);
                    unsigned long l0e = (unsigned long) l0[l0_idx];
                    kprintf("  pgwalk:   L0@%p[%u]=%lx\n", l0, l0_idx, l0e);

                    /* Neighbours: a guard page is an isolated zero. */
                    for (int d = -2; d <= 2; d++) {
                        if (d == 0)
                            continue;
                        int idx = (int) l0_idx + d;
                        if (idx < 0 || idx >= 512)
                            continue;
                        kprintf("  pgwalk:   L0[%d]=%lx\n", idx,
                                (unsigned long) l0[idx]);
                    }
                }
            }
        } else {
            unsigned long pv = (unsigned long) leaf;
            kprintf("  pgwalk: va=%lx pte=%lx pa=%lx [%c%c%c%c%c%c%c%c]\n",
                    (unsigned long) stval, pv,
                    (unsigned long) sv39_leaf_paddr(pv, level, stval, NULL),
                    (pv & PTE_V) ? 'V' : '-', (pv & PTE_R) ? 'R' : '-',
                    (pv & PTE_W) ? 'W' : '-', (pv & PTE_X) ? 'X' : '-',
                    (pv & PTE_U) ? 'U' : '-', (pv & (1UL << 5)) ? 'G' : '-',
                    (pv & (1UL << 6)) ? 'A' : '-',
                    (pv & (1UL << 7)) ? 'D' : '-');
        }
    }
    kprintf("  ra:     0x%lx\n", regs->gpr[RISCV_REG_RA]);
    kprintf("  sp:     0x%lx\n", regs->gpr[RISCV_REG_SP]);
    kprintf("  gp:     0x%lx\n", regs->gpr[RISCV_REG_GP]);
    kprintf("  tp:     0x%lx\n", regs->gpr[RISCV_REG_TP]);
    kprintf("  s0:     0x%lx\n", regs->gpr[RISCV_REG_FP]);
    kprintf("  s1:     0x%lx\n", regs->gpr[RISCV_REG_S1]);
    kprintf("  a0:     0x%lx  a1: 0x%lx  a2: 0x%lx\n", regs->gpr[RISCV_REG_A0],
            regs->gpr[RISCV_REG_A1], regs->gpr[RISCV_REG_A2]);
    kprintf("  a3:     0x%lx  a4: 0x%lx  a5: 0x%lx\n", regs->gpr[RISCV_REG_A3],
            regs->gpr[RISCV_REG_A4], regs->gpr[RISCV_REG_A5]);
    kprintf("  a6:     0x%lx  a7: 0x%lx\n", regs->gpr[RISCV_REG_A6],
            regs->gpr[RISCV_REG_A7]);
    kprintf("  t0:     0x%lx  t1: 0x%lx  t2: 0x%lx\n", regs->gpr[RISCV_REG_T0],
            regs->gpr[RISCV_REG_T1], regs->gpr[RISCV_REG_T2]);
    kprintf("  t3:     0x%lx  t4: 0x%lx  t5: 0x%lx  t6: 0x%lx\n",
            regs->gpr[RISCV_REG_T3], regs->gpr[RISCV_REG_T4],
            regs->gpr[RISCV_REG_T5], regs->gpr[RISCV_REG_T6]);
    kprintf("  satp:   0x%lx\n", r_satp());
    kprintf("  sstatus:0x%lx (saved)\n", regs->sstatus);

    /* An S-mode page fault often means a ret to a clobbered saved ra: dump the
     * kernel stack from sp up to ksys_stack[cpu] (capped at 16 KiB), tagging
     * slots that look like pointers or sentinels.
     */
    if (!from_umode && (scause == RISCV_EXC_LOAD_PAGE_FAULT ||
                        scause == RISCV_EXC_STORE_PAGE_FAULT ||
                        scause == RISCV_EXC_INSN_PAGE_FAULT)) {
        uint64_t sp_v = regs->gpr[RISCV_REG_SP];
        uint64_t tp_v = regs->gpr[RISCV_REG_TP];
        uint64_t bad_ra = regs->gpr[RISCV_REG_RA];
        uint64_t klo = KERN_SP_LO;
        uint64_t khi = KERN_SP_HI;

        unsigned cpu = get_cpunum();
        uint64_t top = (uint64_t) ksys_stack[cpu];
        uint64_t cap = sp_v + 0x4000UL;
        uint64_t end_v;
        if (top >= klo && top < khi && top > sp_v) {
            end_v = top < cap ? top : cap;
        } else {
            end_v = cap;
        }

        if (sp_v >= klo && sp_v < khi && end_v > sp_v) {
            kprintf(
                "\n--- kstack window [sp..end] cpu=%u sp=%lx end=%lx top=%lx "
                "tp=%lx (window=%lu bytes) ---\n",
                cpu, sp_v, end_v, top, tp_v, end_v - sp_v);
            uint64_t *p = (uint64_t *) sp_v;
            uint64_t *end = (uint64_t *) end_v;
            unsigned off = 0;
            while (p < end) {
                uint64_t v = *p;
                const char *tag = "    ";
                if (v == bad_ra)
                    tag = "<RA "; /* matches faulting ra */
                else if (v == tp_v)
                    tag = "<TP "; /* equals tp */
                else if (v == top)
                    tag = "<TOP"; /* equals stack top */
                else if (v == 0x40116)
                    tag = "<116"; /* old fingerprint */
                else if (v >= klo && v < khi)
                    tag = "<k  "; /* kernel pointer */
                else if (v != 0 && v < 0x100000000UL)
                    tag = "<u  "; /* low VA / user-ish */
                kprintf("  sp+0x%-4x %p  %016lx %s\n", off, (void *) p, v, tag);
                p++;
                off += 8;
            }
            kprintf("--- end kstack window ---\n");

            /* The 64 bytes below sp hold the trap frame head. */
            kprintf("--- 64 bytes below sp (trap-frame head) ---\n");
            uint64_t *q = (uint64_t *) (sp_v - 64);
            for (int i = 0; i < 8; i++) {
                kprintf("  sp-0x%02x %p  %016lx\n", 64 - i * 8, (void *) q, *q);
                q++;
            }
            kprintf("--- end below-sp ---\n");

            /* Slots pointing into kernel text: plausible saved RAs. */
            kprintf("--- saved-RA candidates in window ---\n");

            extern char _text_start[], _text_end[];
            uint64_t txt_lo = (uint64_t) _text_start;
            uint64_t txt_hi = (uint64_t) _text_end;
            p = (uint64_t *) sp_v;
            off = 0;
            while (p < (uint64_t *) end_v) {
                uint64_t v = *p;
                if (v >= txt_lo && v < txt_hi) {
                    kprintf("  sp+0x%-4x %016lx (kernel text)\n", off, v);
                }
                p++;
                off += 8;
            }
            kprintf("--- end RA candidates ---\n");
        } else {
            kprintf(
                "\n[kstack dump skipped: sp out of kernel range or "
                "no valid window (sp=%lx end=%lx top=%lx tp=%lx)]\n",
                sp_v, end_v, top, tp_v);
        }
    }

    /* The last trace events before the crash (CONFIG_INSTRUMENTATION). */
    {
        extern void tr_dump_to_console(void);
        tr_dump_to_console();
    }

    crash_rendezvous();
}
