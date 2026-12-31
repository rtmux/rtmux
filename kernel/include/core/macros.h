/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/* Macros private to the kernel. */

/* Process / message IDs */

#define PID_MASK 0xfff
#define PINDEX(pid) ((pid) & PID_MASK)

#define MTINDEX(mid) ((unsigned) (mid) >> 16)
#define MCINDEX(mid) ((unsigned) (mid) & 0xffff)

/* Scheduler dispatching */

/* Ready queues link thread_t.link3_link (see its field comment). */
#define DISPATCH_THP(dpp, pri) link3_to_thread((dpp)->ready[pri].head)
#define DISPATCH_LST(dpp, pri) ((dpp)->ready[pri])

/* Queue thp on list pri, recording pri in thp->qprio. Removal and the ready
 * bits go by qprio, since thp's priority may change while it is queued.
 */
#define DISPATCH_LINK_END(dpp, pri, thp)                \
    {                                                   \
        LINK3_HDR *_dlq = &DISPATCH_LST(dpp, pri);      \
        (thp)->qprio = (uint8_t) (pri);                 \
        LINK3_END(*_dlq, &(thp)->link3_link, thread_t); \
        DISPATCH_HINT_LINK(dpp, thp);                   \
    }
#define DISPATCH_LINK_BEG(dpp, pri, thp)                \
    {                                                   \
        LINK3_HDR *_dlq = &DISPATCH_LST(dpp, pri);      \
        (thp)->qprio = (uint8_t) (pri);                 \
        LINK3_BEG(*_dlq, &(thp)->link3_link, thread_t); \
        DISPATCH_HINT_LINK(dpp, thp);                   \
    }

#define DISPATCH_UNLINK(dpp, thp)                                      \
    {                                                                  \
        LINK3_REM(DISPATCH_LST(dpp, (thp)->qprio), &(thp)->link3_link, \
                  thread_t);                                           \
        if (!DISPATCH_THP(dpp, (thp)->qprio)) {                        \
            DISPATCH_CLR(dpp, thp);                                    \
            DISPATCH_HINT_CLR(dpp, thp);                               \
        }                                                              \
    }

/* Dispatch locks. Several are taken in ascending hart order, which lock_debug
 * does not check. sched_lock/sched_unlock count the nesting, so IPIs sent under
 * a dispatch lock reach SBI after the outermost unlock (send_ipi).
 */
#define LOCAL_DPP (get_pcpu()->pc_dispatch)
#define SCHED_LOCK_LOCAL() sched_lock(&LOCAL_DPP->lock)
#define SCHED_UNLOCK_LOCAL() sched_unlock(&LOCAL_DPP->lock)
#define SCHED_LOCK(dpp) sched_lock(&(dpp)->lock)
#define SCHED_UNLOCK(dpp) sched_unlock(&(dpp)->lock)

#if NUM_PRI <= 8

#define DISPATCH_HIGHEST_PRI(dpp) (byte_log2[(dpp)->lo])
#define DISPATCH_ANY(dpp) __atomic_load_n(&(dpp)->lo, __ATOMIC_RELAXED)
#define DISPATCH_ISSET(dpp, pri) ((dpp)->lo & (1 << pri))
#define DISPATCH_SET_BITS(dpp, thp)     \
    {                                   \
        (dpp)->lo |= 1 << (thp)->qprio; \
    }
#define DISPATCH_CLR(dpp, thp)             \
    {                                      \
        (dpp)->lo &= ~(1 << (thp)->qprio); \
    }

#elif NUM_PRI <= 8 * 8

#define DISPATCH_HI(dpp) byte_log2[(dpp)->hi]
#define DISPATCH_LO(dpp) byte_log2[(dpp)->lo[DISPATCH_HI(dpp)]]
#define DISPATCH_HIGHEST_PRI(dpp) ((DISPATCH_HI(dpp) << 3) | DISPATCH_LO(dpp))
#define DISPATCH_ANY(dpp) __atomic_load_n(&(dpp)->hi, __ATOMIC_RELAXED)
#define DISPATCH_ISSET(dpp, pri) ((dpp)->lo[pri >> 3] & (1 << (pri & 7)))

#define DISPATCH_SET_BITS(dpp, thp)               \
    {                                             \
        register unsigned hi = (thp)->qprio >> 3; \
        (dpp)->hi |= 1 << hi;                     \
        (dpp)->lo[hi] |= 1 << ((thp)->qprio & 7); \
    }

#define DISPATCH_CLR(dpp, thp)                                  \
    {                                                           \
        register unsigned hi = (thp)->qprio >> 3;               \
        if (((dpp)->lo[hi] &= ~(1 << ((thp)->qprio & 7))) == 0) \
            (dpp)->hi &= ~(1 << hi);                            \
    }

#elif NUM_PRI <= 8 * 8 * 8

#define DISPATCH_HI(dpp) byte_log2[(dpp)->hi]
#define DISPATCH_MID(dpp) byte_log2[(dpp)->mid[DISPATCH_HI(dpp)]]
#define DISPATCH_LO(dpp) \
    byte_log2[(dpp)->lo[DISPATCH_HI(dpp)][DISPATCH_MID(dpp)]]
#define DISPATCH_HIGHEST_PRI(dpp) \
    ((DISPATCH_HI(dpp) << 6) | (DISPATCH_MID(dpp) << 3) | DISPATCH_LO(dpp))

/* Lock-free and racy: a thread queued after the peek is found by the kick its
 * enqueue sends, or by the next scan.
 */
#define DISPATCH_ANY(dpp) __atomic_load_n(&(dpp)->hi, __ATOMIC_RELAXED)
#define DISPATCH_ISSET(dpp, pri) \
    ((dpp)->lo[pri >> 6][(pri >> 3) & 7] & (1 << (pri & 7)))

#define DISPATCH_SET_BITS(dpp, thp)                      \
    {                                                    \
        register unsigned hi = (thp)->qprio >> 6;        \
        register unsigned mid = ((thp)->qprio >> 3) & 7; \
        (dpp)->hi |= 1 << hi;                            \
        (dpp)->mid[hi] |= 1 << mid;                      \
        (dpp)->lo[hi][mid] |= 1 << ((thp)->qprio & 7);   \
    }

#define DISPATCH_CLR(dpp, thp)                                               \
    {                                                                        \
        register unsigned hi = (thp)->qprio >> 6;                            \
        register unsigned mid = ((thp)->qprio >> 3) & 7;                     \
        if (((dpp)->lo[hi][mid] &= (uint8_t) ~(1u << ((thp)->qprio & 7))) == \
            0)                                                               \
            if (((dpp)->mid[hi] &= (uint8_t) ~(1u << mid)) == 0)             \
                (dpp)->hi &= (uint8_t) ~(1u << hi);                          \
    }

#else
#error NUM_PRI too high
#endif

/* Mark thp's list non-empty; its queue priority may raise the steal hint. */
#define DISPATCH_SET(dpp, thp)       \
    {                                \
        DISPATCH_SET_BITS(dpp, thp); \
        DISPATCH_HINT_SET(dpp, thp); \
    }

#if CONFIG_PROCESSORS_MAX > 1
/* Steal hints let a scan skip a remote queue it cannot take from without
 * locking it.
 *
 * steal_harts is a superset of the harts some queued thread may run on (union
 * of ~runmask): an enqueue adds to it; it shrinks only when the queue empties
 * or a futile full scan stores the exact union. steal_hipri is the exact
 * highest qprio. steal_seq counts enqueues; steal_futile[cpu].q[src] records
 * the steal_seq and priority at which cpu's scan of src found nothing, so cpu
 * does not lock it again before the next enqueue. A scan that passed over a
 * thread for a reason that can lapse without an enqueue records nothing.
 * dispatch_hint_runmask() counts as an enqueue.
 *
 * Only the queue-lock holder writes them (steal_futile[cpu] is cpu's own).
 * Scans read them relaxed and recheck under the lock. An enqueue stores them
 * before its IPI (release RMW of pc_ipicmds), and ipi_handler takes the
 * commands with acquire, so the woken hart sees them; other harts may miss
 * them, the same race the empty peek accepts.
 */
#define DISPATCH_HINT_HARTS(dpp) \
    __atomic_load_n(&(dpp)->steal_harts, __ATOMIC_RELAXED)
#define DISPATCH_HINT_HIPRI(dpp) \
    ((int) __atomic_load_n(&(dpp)->steal_hipri, __ATOMIC_RELAXED))
#define DISPATCH_HINT_SEQ(dpp) \
    __atomic_load_n(&(dpp)->steal_seq, __ATOMIC_RELAXED)

/* Whether a scan for cpu at priority prio or above (-1: any) may find a thread
 * on dpp, the queue of src.
 */
#define DISPATCH_HINT_MAY_STEAL(dpp, src, cpu, prio)    \
    ((DISPATCH_HINT_HARTS(dpp) & (1u << (cpu))) != 0 && \
     DISPATCH_HINT_HIPRI(dpp) >= (prio) &&              \
     ((prio) < steal_futile[cpu].q[src].at ||           \
      steal_futile[cpu].q[src].seq != DISPATCH_HINT_SEQ(dpp)))

/* Skip an unchanged store to spare the readers' cache line. */
#define DISPATCH_HINT_STORE_HARTS(dpp, harts)                             \
    do {                                                                  \
        uint32_t _hh = (harts);                                           \
        if ((dpp)->steal_harts != _hh)                                    \
            __atomic_store_n(&(dpp)->steal_harts, _hh, __ATOMIC_RELAXED); \
    } while (0)

/* A scan by cpu for prio or above locked src's queue and took nothing: store
 * the exact harts union if it walked every thread (full), and its own record if
 * nothing it passed over can change without an enqueue (settled).
 */
#define DISPATCH_HINT_FUTILE(dpp, src, cpu, prio, full, harts, settled) \
    do {                                                                \
        if (full)                                                       \
            DISPATCH_HINT_STORE_HARTS(dpp, harts);                      \
        if (settled) {                                                  \
            steal_futile[cpu].q[src].seq = (dpp)->steal_seq;            \
            steal_futile[cpu].q[src].at = (prio);                       \
        }                                                               \
    } while (0)
#define DISPATCH_HINT_LINK(dpp, thp)                                          \
    do {                                                                      \
        __atomic_store_n(&(dpp)->steal_seq, (dpp)->steal_seq + 1,             \
                         __ATOMIC_RELAXED);                                   \
        DISPATCH_HINT_STORE_HARTS(dpp, (dpp)->steal_harts | ~(thp)->runmask); \
    } while (0)
#define DISPATCH_HINT_SET(dpp, thp)                             \
    do {                                                        \
        if ((thp)->qprio > (dpp)->steal_hipri)                  \
            __atomic_store_n(&(dpp)->steal_hipri, (thp)->qprio, \
                             __ATOMIC_RELAXED);                 \
    } while (0)

/* After thp's priority list emptied. */
#define DISPATCH_HINT_CLR(dpp, thp)                                      \
    do {                                                                 \
        if (!DISPATCH_ANY(dpp)) {                                        \
            __atomic_store_n(&(dpp)->steal_harts, 0u, __ATOMIC_RELAXED); \
            __atomic_store_n(&(dpp)->steal_hipri, (uint8_t) 0,           \
                             __ATOMIC_RELAXED);                          \
        } else if ((thp)->qprio == (dpp)->steal_hipri) {                 \
            __atomic_store_n(&(dpp)->steal_hipri,                        \
                             (uint8_t) DISPATCH_HIGHEST_PRI(dpp),        \
                             __ATOMIC_RELAXED);                          \
        }                                                                \
    } while (0)
#else
#define DISPATCH_HINT_MAY_STEAL(dpp, src, cpu, prio) 1
#define DISPATCH_HINT_FUTILE(dpp, src, cpu, prio, full, harts, settled) \
    ((void) (harts), (void) (settled))
#define DISPATCH_HINT_LINK(dpp, thp) ((void) 0)
#define DISPATCH_HINT_SET(dpp, thp) ((void) 0)
#define DISPATCH_HINT_CLR(dpp, thp) ((void) 0)
#endif

/* Bit sets (fltset_t) */

#define BITSET_INDEX(n) (((n) - 1) >> 5)
#define BITSET_BIT(n) (1u << (((n) - 1) & 0x1f))
#define BITSET_TST(set, n) ((set).bits[BITSET_INDEX(n)] & BITSET_BIT(n))

/* Vectors */

#define VECP(ptr, vec, index) \
    (((uintptr_t) ((ptr) = (vec)->vector[index]) & 3) ? NULL : (ptr))
#define VECP2(ptr, vec, index)                               \
    (((uintptr_t) ((ptr) = (vec)->vector[index]) & 1) ? NULL \
                                                      : VECAND((ptr), ~3UL))
#define VEC(vec, index) ((vec)->vector[index])
#define VECAND(ptr, bits) ((void *) ((uintptr_t) (bits) & (uintptr_t) (ptr)))
#define VECOR(ptr, bits) ((void *) ((bits) | (uintptr_t) (ptr)))

/* FPU save areas: SMP overloads the low bits of fpudata. */

#if PROCESSORS_MAX > 8
#define FPUDATA_CPUMAX PROCESSORS_MAX
#else
#define FPUDATA_CPUMAX 8
#endif

#define FPUDATA_ALIGN (FPUDATA_CPUMAX << 1)
#define FPUDATA_MASK (~(uintptr_t) (FPUDATA_ALIGN - 1))
#define FPUDATA_INUSE(ptr) ((uintptr_t) ptr & FPUDATA_BUSY)
#define FPUDATA_CPU(ptr) ((uintptr_t) ptr & FPUDATA_CPUMASK)

#if defined(WANT_SMP_MACROS) || CONFIG_PROCESSORS_MAX > 1
#define FPUDATA_BUSY (FPUDATA_ALIGN >> 1)
#define FPUDATA_CPUMASK ((FPUDATA_ALIGN >> 1) - 1)
#define FPUDATA_PTR(ptr) ((void *) ((uintptr_t) ptr & FPUDATA_MASK))
#else
#define FPUDATA_BUSY 0
#define FPUDATA_CPUMASK 0
#define FPUDATA_PTR(ptr) (ptr)
#endif

/* Kernel-call restart / preemption */

/* The call runs again from its entry; the transfer resume mark is set here so
 * no restart can forget it (xfer_begin_call).
 */
#define KCALL_RESTART(act)                                                  \
    {                                                                       \
        CRASHCHECK(TYPE_MASK(act->type) != TYPE_THREAD);                    \
        KSYS_RESTORE_KCALL_C_ARGS(act);                                     \
        SETKTYPE((act), _TRACE_GETSYSCALL((act)->syscall));                 \
        SETKIP(act, KIP(act) - KSYS_ENTRY_SIZE);                            \
        (act)->xfer_resume =                                                \
            (uint16_t) (_TRACE_GETSYSCALL((unsigned) (act)->syscall) + 1U); \
        (act)->xfer_resume_sp = (uintptr_t) KSP(act);                       \
    }

/* Whether a long kernel loop should KCALL_RESTART for a higher-priority thread
 * made runnable.
 */
#define NEED_PREEMPT(act) \
    (((act)->priority < get_pcpu()->pc_pending_preempt_prio) || need_to_run)

/* Whether a reschedule is posted on act for its next kernel exit: a wake on
 * this hart of a higher-priority thread, a reschedule IPI or the end of a
 * timeslice. NEED_PREEMPT does not see it.
 */
#define RESCHED_POSTED(act)                                            \
    (atomic_load_explicit(&(act)->async_flags, memory_order_relaxed) & \
     (RTMUX_ATF_TIMESLICE | RTMUX_ATF_SMP_RESCHED))

/* Whether a long kernel loop that can come back gives way to a thread its hart
 * has to switch to: either of the two above.
 */
#define GIVE_WAY_DUE(act) (NEED_PREEMPT(act) || RESCHED_POSTED(act))

/* Record a restart and return if preemption is due. */
#define KSYS_PREEMPT(act, err) \
    if (NEED_PREEMPT(act)) {   \
        KCALL_RESTART(act);    \
        return err;            \
    }

#define KEXT_PREEMPT(act)    \
    if (NEED_PREEMPT(act)) { \
        KCALL_RESTART(act);  \
        return;              \
    }

#define SPECRET_PREEMPT(act)                                     \
    if ((act)->priority < get_pcpu()->pc_pending_preempt_prio) { \
        unspecret_kernel();                                      \
        return;                                                  \
    }

#define IMTO(thp, state)                        \
    (((thp)->timeout_flags & (1 << (state))) && \
     ((thp)->timeout_flags & RTMUX_FLG_TIMEOUT_IMMEDIATE))

#define PENDCAN(flags)                                                \
    (((flags) & (PTHREAD_CANCEL_DISABLE | PTHREAD_CANCEL_PENDING)) == \
     PTHREAD_CANCEL_PENDING)

#define STATE_CANCEL_BITS                                                \
    ((1 << STATE_SEND) | (1 << STATE_RECEIVE) | (1 << STATE_REPLY) |     \
     (1 << STATE_SIGSUSPEND) | (1 << STATE_SIGWAITINFO) |                \
     (1 << STATE_NANOSLEEP) | (1 << STATE_CONDVAR) | (1 << STATE_JOIN) | \
     (1 << STATE_INTR) | (1 << STATE_SEM))

#define STATE_CANCELABLE(thp)                     \
    (((1 << (thp)->state) & STATE_CANCEL_BITS) && \
     KTYPE(thp) != __KSYS_MSG_SENDVNC)

/* States RTMUX_TCTL_INTERRUPT may break with EINTR. */
#define STATE_INTERRUPT_BITS                                             \
    ((1 << STATE_SEND) | (1 << STATE_RECEIVE) | (1 << STATE_REPLY) |     \
     (1 << STATE_NANOSLEEP) | (1 << STATE_CONDVAR) | (1 << STATE_JOIN) | \
     (1 << STATE_SEM))

#define STATE_INTERRUPTIBLE(thp)                     \
    (((1 << (thp)->state) & STATE_INTERRUPT_BITS) && \
     KTYPE(thp) != __KSYS_MSG_SENDVNC)

#define STATE_LAZY_RESCHED_BITS \
    ((1 << STATE_REPLY) | (1 << STATE_WAITPAGE) | (1 << STATE_STACK))

#define STATE_LAZY_RESCHED(thp) ((1 << (thp)->state) & STATE_LAZY_RESCHED_BITS)

/* Mutex sync_t owner field */
#define SYNC_OWNER_BITS(pid, tid) \
    (((unsigned) (pid) << 16 | ((unsigned) (tid) + 1)) & ~RTMUX_SYNC_WAITING)

#define SYNC_OWNER(thp) SYNC_OWNER_BITS((thp)->process->pid, (thp)->tid)

#define SYNC_PINDEX(owner) \
    PINDEX(((unsigned) (owner) & ~RTMUX_SYNC_WAITING) >> 16)

#define SYNC_TID(owner) ((int) ((unsigned) (owner) & 0xffffU) - 1)

/* Soul lists, designated so a new soul_t field cannot shift the initializers.
 */
#define INITSOUL(a, b, c, d, e) \
    = {.type = (a),             \
       .size = (b),             \
       .min = (c),              \
       .highwater = (c),        \
       .flags = (d),            \
       .align = (e)}

#define KTYPE(thp) REGTYPE(&(thp)->reg)
#define KSTATUS(thp) REGSTATUS(&(thp)->reg)
#define KIP(thp) REGIP(&(thp)->reg)
#define KSP(thp) REGSP(&(thp)->reg)

#define SETKTYPE(thp, v) SETREGTYPE(&(thp)->reg, v)
#define SETKSTATUS(thp, v) SETREGSTATUS(&(thp)->reg, v)
#define SETKSP(thp, v) SETREGSP(&(thp)->reg, v)
#define SETKIP(thp, v) SETREGIP(&(thp)->reg, v)

static inline unsigned msg_deferred_status(thread_t *thp)
{
    return TYPE_MASK(thp->type) == TYPE_VTHREAD ? thp->un.remote.deferred_status
                                                : (unsigned) KSTATUS(thp);
}

#ifndef SETKIP_FUNC
#define SETKIP_FUNC(thp, v) SETKIP(thp, v)
#endif

#ifdef STACK_GROWS_UP
#define STACK_INIT(bottom, size) (bottom)
#define STACK_ALLOC(res, new_sp, curr_sp, size)                    \
        (res) = (void *)(curr_sp)),                                         \
        ((new_sp) = ((curr_sp) + (size) + (STACK_ALIGNMENT - 1)) &          \
                    ~(STACK_ALIGNMENT - 1)
#else
#define STACK_INIT(bottom, size) ((bottom) + (size))
#define STACK_ALLOC(res, new_sp, curr_sp, size)                \
    ((new_sp) = ((curr_sp) - (size)) & ~(STACK_ALIGNMENT - 1), \
     (res) = (void *) (new_sp))
#endif

/* Forces an EOK status on return from a kernel routine */
#define ENOERROR (-1L)

/* Convert a hook vector number to an interrupt level */
#define HOOK_TO_LEVEL(vector) \
    (-(int) (((vector) + 2) & ~RTMUX_INTR_CLASS_SYNTHETIC))

/* inkernel state: the INKERNEL_INTRMASK bits count the interrupt handlers in
 * flight; INKERNEL_LOCK and INKERNEL_NOW are set together, only while
 * kernel_init runs.
 */
#ifndef INKERNEL_BITS_SHIFT
#define INKERNEL_BITS_SHIFT 4
#endif

#define INKERNEL_INTRMASK ((1 << INKERNEL_BITS_SHIFT) - 1)
#define INKERNEL_LOCK (0x0004 << INKERNEL_BITS_SHIFT)
#define INKERNEL_NOW (0x0008 << INKERNEL_BITS_SHIFT)

#define get_inkernel() inkernel

/* Full write, before SMP is active only. */
#define set_inkernel_init(val) (inkernel = (val))

#ifndef atomic_order
/* Compiler barrier around a statement. */
#if (defined(__GNUC__) || defined(__ICC))
static __inline__ void __attribute__((__unused__)) atomic_boundary()
{
    asm volatile("" ::: "memory");
}

#define atomic_order(s) (atomic_boundary(), (s), atomic_boundary())
#else
#error atomic_order not defined for compiler
#endif
#endif

/* The per-CPU in_specret flag, read by fault handlers and specialret guards. */
#define specret_kernel() (get_pcpu()->pc_in_specret = 1)
#define unspecret_kernel() (get_pcpu()->pc_in_specret = 0, inspecret = 0)

/* Pointer range checks. A range whose end wraps would pass WITHIN_BOUNDARY, so
 * the wrap is rejected explicitly.
 */
#ifdef CPU_RD_SYSADDR_OK
#define RD_VERIFY_PTR(thp, p, size)                                           \
    if ((uintptr_t) (p) + (size_t) (size) < (uintptr_t) (p) ||                \
        (!WITHIN_BOUNDARY((uintptr_t) (p), (uintptr_t) (p) + (size_t) (size), \
                          (thp)->process->boundary_addr) &&                   \
         !CPU_RD_SYSADDR_OK((thp), (p), (size))))                             \
        return EFAULT;
#else
#define RD_VERIFY_PTR(thp, p, size)                                          \
    if ((uintptr_t) (p) + (size_t) (size) < (uintptr_t) (p) ||               \
        !WITHIN_BOUNDARY((uintptr_t) (p), (uintptr_t) (p) + (size_t) (size), \
                         (thp)->process->boundary_addr))                     \
        return EFAULT;
#endif

#define WR_VERIFY_PTR(thp, p, size)                                          \
    if ((uintptr_t) (p) + (size_t) (size) < (uintptr_t) (p) ||               \
        !WITHIN_BOUNDARY((uintptr_t) (p), (uintptr_t) (p) + (size_t) (size), \
                         (thp)->process->boundary_addr))                     \
        return EFAULT;

#define WR_PROBE_PTR(thp, p, size)                                       \
    (((uintptr_t) (p) + (size_t) (size) >= (uintptr_t) (p)) &&           \
     WITHIN_BOUNDARY((uintptr_t) (p), (uintptr_t) (p) + (size_t) (size), \
                     (thp)->process->boundary_addr))

/* Access-probe a user extent, returning EFAULT from the enclosing kcall rather
 * than faulting the kernel: *_VERIFY_PTR bounds only from above, so NULL and
 * unmapped addresses reach the probe (see xfer_probe). thp is unused.
 */
#define RD_PROBE_INT(thp, p, num)                                           \
    do {                                                                    \
        (void) (thp);                                                       \
        if (xfer_probe((void *) (uintptr_t) (p), (unsigned) (num), 0) != 0) \
            return EFAULT;                                                  \
    } while (0)

#define WR_PROBE_INT(thp, p, num)                                           \
    do {                                                                    \
        (void) (thp);                                                       \
        if (xfer_probe((void *) (uintptr_t) (p), (unsigned) (num), 1) != 0) \
            return EFAULT;                                                  \
    } while (0)

/* Do not reintroduce an optional WR_PROBE_OPT: an optional probe is not one. */

/* Time / force / configuration constants */

#define _TOPBIT32 (~0u ^ (~0u >> 1))
#define _FORCE_SET_ERROR _TOPBIT32
#define _FORCE_KILL_SELF (_TOPBIT32 >> 1)
#define _FORCE_NO_UNBLOCK (_TOPBIT32 >> 2)

/* The wake is a cancel: the call that ends the wait (or marks a reply wait's
 * unblock) posts RTMUX_ATF_CANCEL before the thread can run.
 */
#define _FORCE_CANCEL (_TOPBIT32 >> 3)
#define _FORCE_LOCAL_TIMEOUT (_TOPBIT32 >> 4)

#define _FORCE_RETIRE_VTHREAD (_TOPBIT32 >> 5)

/* Every _FORCE_* flag, masked off before the errno reaches kcall_err(). */
#define _FORCE_BITS                                                            \
    (_FORCE_SET_ERROR | _FORCE_KILL_SELF | _FORCE_NO_UNBLOCK | _FORCE_CANCEL | \
     _FORCE_LOCAL_TIMEOUT | _FORCE_RETIRE_VTHREAD)

/* Smallest ticksize allowed (10 us for now) */
#define RTMUX_TICKSIZE_MIN 10000
/* Largest ticksize allowed */
#define RTMUX_TICKSIZE_MAX (INT_MAX / RTMUX_RR_INTERVAL_MUL)

#ifdef CONFIG_TIMER_HZ
#define RTMUX_TICKSIZE_DEFAULT (1000000000UL / CONFIG_TIMER_HZ)
#else
#define RTMUX_TICKSIZE_DEFAULT 1000000 /* 1 ms (1000 Hz) */
#endif

/* Multiplier of ticksize to round-robin interval */
#define RTMUX_RR_INTERVAL_MUL_DEFAULT 4
#define RTMUX_RR_INTERVAL_MUL rr_interval_mul

/* A negative part count is a single buffer of that magnitude. Negate in int64:
 * the caller chooses the int32, and -INT32_MIN is undefined.
 */
#define PARTS_TO_LEN(_parts) ((size_t) (-(int64_t) (_parts)))

/* Thread name pool object size (not max thread-name length) */
#define THREAD_NAME_FIXED_SIZE 24

#define VECTOR_MAX (0xffff - 1)

/* Max number of attachers to one particular interrupt level */
#define INTR_LEVEL_ATTACH_MAX 32

/* Maximum count for compressing notifications */
#define _NOTIFICATION_COUNT_MAX \
    ((2U << (sizeof(((struct notification_entry *) 0)->count) * 8 - 1)) - 1U)

/* Bits used by xfermsg */

#define XFER_SRC_FAULT 0x01
#define XFER_DST_FAULT 0x02

/* Maximum number of iov entries in one message vector */
#define XFER_IOV_LIMIT ((4 * 1024 * 1024) / 8)

/* Time one kernel entry of a stepped transfer may spend before it saves its
 * place and restarts; with the prelude and two pieces on top it stays well
 * under the 250 us path budget (docs/rt-budgets.md).
 */
#define XFER_BUDGET_US 100

/* Work between two looks at the clock (entries stepped, bytes copied, or
 * entries summed); an entry overruns the budget by one piece at most.
 */
#define XFER_STEP_ENTRIES 64
#define XFER_STEP_BYTES (8 * 1024)
#define XFER_SUM_ENTRIES 512

/* Preemption is checked every piece, the clock (an SBI trap on some targets)
 * only every XFER_STEP_BYTES bytes or this many entries.
 */
#define XFER_CLOCK_ENTRIES 512

/* xferiov stopped at its work budget; map_xfer stopped skipping iov entries */
#define XFER_YIELD 0x04
#define XFER_MAP_YIELD (-2)

/* msg_readv/msg_writev used up its step and saved its cursor; the call runs
 * again (XFER_RESTART from xfermsg_bounded). Must differ from ENOERROR, for
 * which the wrappers drop the resume state.
 */
#define XFER_CALL_RESTART (-3)
#define XFER_RESTART 0x08

/* Thread internal_flags. force_ready defers to MSG_DELIVERY only with
 * CONFIG_SMP_MSGOPT, which SMP therefore needs.
 */
#if defined(CONFIG_SMP) && CONFIG_PROCESSORS_MAX > 1 && \
    !defined(CONFIG_SMP_MSGOPT)
#error \
    "an SMP kernel needs CONFIG_SMP_MSGOPT: force_ready ignores transfer claims without it"
#endif

#define RTMUX_ITF_MSG_DELIVERY 0x01U
#define RTMUX_ITF_MSG_FORCE_RDY 0x02U

/* A deliverer unlinked receiver thp under the channel lock: thp stays in
 * STATE_RECEIVE on no queue until readied, so blocked_on, which force_ready
 * takes for its queue's channel, is cleared in the same step.
 */
#define RECEIVER_TAKEN(thp)                                           \
    do {                                                              \
        __atomic_store_n(&(thp)->blocked_on, NULL, __ATOMIC_RELEASE); \
        IPC_BLK(thp);                                                 \
    } while (0)

#define RTMUX_ITF_NET_UNBLOCK 0x04U /* for vthread only */
#define RTMUX_ITF_SSTEP_SUSPEND 0x08U

/* SPECRET_PENDING: a receiver given RCVINFO or SHORT_MSG still needs this
 * sender's data for specialret() (not set for replies).
 */
#define RTMUX_ITF_SPECRET_PENDING 0x10U

/* WAIT_PENDING: entering a sync wait, from pril_add until after unready().
 * Wakers spin until it clears before pril_rem-and-ready, or they race the
 * unready. ITF_SET is a relaxed amoor, so a later plain store can become
 * visible first. A store a waker reads without the setter's lock (state or
 * blocked_on, as force_ready reads them) must be ordered after the flag: by
 * cpu_smp_mb() after the ITF_SET, or by an unlock between them, whose release
 * is a fence rw,w on RISC-V and so orders the flag before every later store. A
 * lock taken after the flag does not do it: its acquire orders only what
 * follows. The clear is preceded by a fence likewise.
 */
#define RTMUX_ITF_WAIT_PENDING 0x20U

#define RTMUX_ITF_UNBLOCK_QUEUED 0x40U
#define RTMUX_ITF_RCVNOTIFICATION 0x80U

/* NATIVE_REPLY: set by the client on itself (RTMUX_TCTL_NATIVE_REPLY); only
 * then does ksys_msg_replyv parse a reply as struct _io_native_hdr and install
 * its caps, so the replier never decides how its payload is read.
 */
#define RTMUX_ITF_NATIVE_REPLY 0x100U

/* Claimed (atomic_or_value) by the one teardown path that readies a parked
 * stopped thread so it self-reaps; see exit_ready_stopped in ext/exit.c.
 */
#define RTMUX_ITF_EXIT_READIED 0x200U

/* A SchedSet on itself makes adjust_priority only record the change, set
 * YIELD_TAIL and post RTMUX_ATF_SMP_RESCHED; the switch happens at kernel_exit.
 * Both bits are owned by the thread itself.
 */
#define RTMUX_ITF_DEFER_DISPLACE 0x400U
#define RTMUX_ITF_YIELD_TAIL 0x800U

/* CANCEL_POSTED: an actionable cancel is pending in the TLS. Set by the
 * canceller, refreshed by the thread at each kernel call while set; the hart
 * that blocks the thread tests it instead of the TLS (block_recheck_arm).
 */
#define RTMUX_ITF_CANCEL_POSTED 0x1000U

/* CREATING: in the thread vector but not yet readied (STATE_DEAD), so
 * thread_destroy makes it kill itself instead of freeing it. Set under
 * vec_slock with the add, cleared by the creator once readied.
 */
#define RTMUX_ITF_CREATING 0x2000U

/* COUNTED: a CREATING thread counted in num_active_threads; it will be readied,
 * so a sibling's exit may make it heir (thread_heir_ok). Set with the count and
 * cleared at first run (or exit hand-over), under vec_slock.
 */
#define RTMUX_ITF_COUNTED 0x4000U

/* INTR_WOKEN: an interrupt_wait ended on an interrupt not yet taken to user
 * mode; cleared as the thread returns to user. A thread that dies with it set
 * passes that interrupt to its heir (interrupt_heir_replay).
 */
#define RTMUX_ITF_INTR_WOKEN 0x8000U
#define RTMUX_ITF_LOCAL_EXPIRED 0x10000U
#define RTMUX_ITF_RESTART_TIMEOUT 0x20000U

/* With INTR_WOKEN: the interrupt is of a process-wide attachment. */
#define RTMUX_ITF_INTR_WOKEN_PROCESS 0x40000U

/* The special return gave the hart up to a reschedule with its work still
 * pending (thread_specret, on a contended scheduling claim, or a detach
 * finished there that stopped at a checkpoint, detach_settled). kernel_exit
 * takes that reschedule before it runs the special return again, which would
 * otherwise find it pending and give the hart up at once once more.
 */
#define RTMUX_ITF_SPECRET_YIELD 0x80000U

/* The thread holds one notification soul in reserve (object_reserve at its
 * create, given back at its reap), for the unblock its server is told of when a
 * signal, timeout or destroy ends its reply wait: that notice can then always
 * be queued. Without it an undeliverable notice ends the wait at once, and a
 * destroyed thread's number can be reused while its server still holds the
 * request under the same rcvid.
 */
#define RTMUX_ITF_UNBLOCK_RESERVED 0x100000U
#define RTMUX_ITF_INTR_WOKEN_ALL \
    (RTMUX_ITF_INTR_WOKEN | RTMUX_ITF_INTR_WOKEN_PROCESS)

/* internal_flags bits are written from several harts at once (a thread's own
 * WAIT_PENDING beside a sender's MSG_DELIVERY), so a plain read-modify-write
 * loses updates: every write goes through these atomics. Plain reads are fine.
 */
#define ITF_SET(thp, bits) \
    atomic_or((volatile unsigned *) &(thp)->internal_flags, (unsigned) (bits))
#define ITF_CLR(thp, bits) \
    atomic_clr((volatile unsigned *) &(thp)->internal_flags, (unsigned) (bits))

#define RTMUX_FLG_THR_INTR_MARK \
    (RTMUX_FLG_THR_INTR_PENDING | RTMUX_FLG_THR_INTR_PROCESS)

/* Mark an interrupt pending on the IST thp. Marks are not counted: one mark
 * stands for all not yet taken, process-wide if any of them was.
 */
static inline void intr_mark_pending(thread_t *thp, bool process)
{
    atomic_or((volatile unsigned *) &thp->flags,
              RTMUX_FLG_THR_INTR_PENDING |
                  (process ? RTMUX_FLG_THR_INTR_PROCESS : 0U));
}

/* Take thp's pending interrupt mark bits, or 0. */
static inline unsigned intr_take_pending(thread_t *thp)
{
    return __atomic_fetch_and(&thp->flags, ~RTMUX_FLG_THR_INTR_MARK,
                              __ATOMIC_ACQ_REL) &
           RTMUX_FLG_THR_INTR_MARK;
}

static inline void intr_note_woken(thread_t *thp, bool process)
{
    ITF_SET(thp, process ? RTMUX_ITF_INTR_WOKEN_ALL : RTMUX_ITF_INTR_WOKEN);
}

/* Only the owner of the final send completion may publish its origin. */
static inline void send_timeout_completed(thread_t *thp)
{
    if (thp->timeout_flags & RTMUX_TIMEOUT_NO_UNBLOCK)
        ITF_SET(thp, RTMUX_ITF_LOCAL_EXPIRED);
}

/* process_t.flags writers hold no common lock, so all go through atomics
 * (scripts/check-proc-flags.sh).
 */
#define PROC_FLG_SET(prp, bits) \
    atomic_or((volatile unsigned *) &(prp)->flags, (unsigned) (bits))
#define PROC_FLG_CLR(prp, bits) \
    atomic_clr((volatile unsigned *) &(prp)->flags, (unsigned) (bits))

/* Async thread flags (set by the kernel) */
#define RTMUX_ATF_TIMESLICE 0x00000001U
#define RTMUX_ATF_SMP_RESCHED 0x00000004U

/* Cross-hart cancel: the owning hart turns it into CANCELSELF at kernel_exit,
 * so only the owner rewrites the registers.
 */
#define RTMUX_ATF_CANCEL 0x00000040
/* RTMUX_ATF_PRIO_SETTLE 0x00000080 is defined in objects.h, by its setter. */

#ifdef CONFIG_DEBUG_INJECT
/* Name who last armed a handler left armed at kcall return. */
void xfer_handler_trace(const char *file, int line, const void *handler);
void xfer_handler_check_exit(void);
#define SET_XFER_HANDLER(handler)                                         \
    do {                                                                  \
        xfer_handler_trace(__FILE__, __LINE__, (const void *) (handler)); \
        get_pcpu()->pc_xfer_handlers = (handler);                         \
    } while (0)
#else
#define SET_XFER_HANDLER(handler) get_pcpu()->pc_xfer_handlers = handler
#define xfer_handler_check_exit() ((void) 0)
#endif
#define GET_XFER_HANDLER() (get_pcpu()->pc_xfer_handlers)

/* The xfer fault-recovery longjmp target, per CPU. An array, not a pcpu field:
 * struct pcpu must stay a power-of-2 size for the AP boot asm.
 */
#define SET_XFER_ENV(env) (xfer_env[get_cpunum()] = (env))
#define GET_XFER_ENV() (xfer_env[get_cpunum()])

/* Internal control bits OR'd onto the 8-bit priority for notification_deliver.
 * None may share a bit with RTMUX_NOTIFICATION_PRIORITY_ALL.
 */
#define _NOTIFICATION_PRIO_BOOST 0x00004000U
#define _NOTIFICATION_PRIO_UNIQUE 0x08000000U
#define _NOTIFICATION_PRIO_REPLACE 0x10000000U
#define _NOTIFICATION_PRIO_SIGNAL 0x20000000U
#define _NOTIFICATION_PRIO_VTID 0x40000000U
#define _NOTIFICATION_PRIO_HEAD 0x80000000U
#define _NOTIFICATION_PRIO_CONTROL_ALL                        \
    (_NOTIFICATION_PRIO_BOOST | _NOTIFICATION_PRIO_UNIQUE |   \
     _NOTIFICATION_PRIO_REPLACE | _NOTIFICATION_PRIO_SIGNAL | \
     _NOTIFICATION_PRIO_VTID | _NOTIFICATION_PRIO_HEAD)

/* Round-robin scheduling */
#define RR_MAXTICKS (RTMUX_RR_INTERVAL_MUL * 2)
#define RR_FULLTICK (2)
#define RR_PREEMPT_TICK (1)

#define IS_SCHED_RR(thp) \
    (((thp)->policy == SCHED_RR) || ((thp)->policy == SCHED_OTHER))

#define RR_ADD_FULLTICK(thp)                                           \
    if (IS_SCHED_RR((thp))) {                                          \
        (thp)->schedinfo.rr_ticks =                                    \
            ((thp)->schedinfo.rr_ticks <= (RR_MAXTICKS - RR_FULLTICK)) \
                ? (thp)->schedinfo.rr_ticks + RR_FULLTICK              \
                : RR_MAXTICKS;                                         \
    }

#define RR_ADD_PREEMPT_TICK(thp)                                           \
    if (IS_SCHED_RR((thp))) {                                              \
        (thp)->schedinfo.rr_ticks =                                        \
            ((thp)->schedinfo.rr_ticks <= (RR_MAXTICKS - RR_PREEMPT_TICK)) \
                ? (thp)->schedinfo.rr_ticks + RR_PREEMPT_TICK              \
                : RR_MAXTICKS;                                             \
    }

#define RR_RESET_TICK(thp)             \
    if (IS_SCHED_RR((thp))) {          \
        (thp)->schedinfo.rr_ticks = 0; \
    }

#define RR_GET_TICKS(thp) ((thp)->schedinfo.rr_ticks)

/* Sporadic scheduling */

#define IS_SCHED_SS(thp) ((thp)->policy == SCHED_SPORADIC)

/* Note thp's running time; may only lower its priority, so call it with the
 * actives stable and thp on its priority list.
 */
#define SS_STOP_RUNNING(thp, preempted)     \
    if (IS_SCHED_SS((thp))) {               \
        sched_ss_block((thp), (preempted)); \
    }

/* The same under the dispatch lock with thp just blocked: the drop is applied
 * directly, since adjust_priority takes that lock; a raise made meanwhile is
 * settled later (thread_prio_defer_settle).
 */
#define SS_STOP_RUNNING_LOCKED(thp)                     \
    do {                                                \
        if (IS_SCHED_SS((thp))) {                       \
            (thp)->schedinfo.ss_info->sched_locked = 1; \
            sched_ss_block((thp), 0);                   \
            (thp)->schedinfo.ss_info->sched_locked = 0; \
        }                                               \
    } while (0)

/* Note when thp was first made ready, for its replenishments. */
#define SS_MARK_ACTIVATION(thp) \
    if (IS_SCHED_SS((thp))) {   \
        sched_ss_queue((thp));  \
    }

/* Drop a sporadic thread whose budget expired; only the interrupt handler
 * zeroes curr_budget at high priority.
 */
#define SS_CHECK_EXPIRY(thp)                                                \
    if (IS_SCHED_SS((thp)) && (thp)->schedinfo.ss_info->curr_budget == 0 && \
        (thp)->schedinfo.ss_info->org_priority == 0) {                      \
        sched_ss_update((thp), (thp)->schedinfo.ss_info,                    \
                        &((thp)->schedinfo.ss_info->replenishment), true);  \
    }

/* Value of scheduler_type (core/globals.h) */
#define SCHEDULER_TYPE_DEFAULT 0

/* thread_t.sched_flags: critical-event (SIGEV_FLAG_CRITICAL) propagation */
#define CRITICAL_RUN_ACTIVE 0x00000001
/* Thread always runs critical: CRITICAL_RUN_ACTIVE is never cleared. */
#define CRITICAL_RUN_PERMANENT 0x00000002
/* Not all critical time is billed as critical.  Set = bill to crit budget. */
#define CRITICAL_RUN_BILLED 0x00000004

#define CRITICAL_CLEAR(thp)                                              \
    ((thp)->sched_flags &= ~(uint32_t) CRITICAL_RUN_BILLED,              \
     (thp)->sched_flags &= ((thp)->sched_flags & CRITICAL_RUN_PERMANENT) \
                               ? ~0u                                     \
                               : ~(uint32_t) CRITICAL_RUN_ACTIVE)

#define CRITICAL_INHERIT(to_thp, from_thp)                          \
    ((to_thp)->sched_flags =                                        \
         (~(uint32_t) (CRITICAL_RUN_ACTIVE | CRITICAL_RUN_BILLED) & \
          (to_thp)->sched_flags) |                                  \
         ((from_thp)->sched_flags &                                 \
          (CRITICAL_RUN_ACTIVE | CRITICAL_RUN_BILLED)))

#define CRITICAL_MARK_THREAD(thp) ((thp)->sched_flags |= CRITICAL_RUN_ACTIVE)

/* notification_deliver() flags */
#define NOTIFICATION_DELIVER_CRITICAL_FLAG 0x00000001

/* Deliver from the reserved souls (notification_add_reserved). */
#define NOTIFICATION_DELIVER_RESERVED_FLAG 0x00000002

/* From another process: counts against CHANNEL_FOREIGN_NOTIFICATIONS_MAX. */
#define NOTIFICATION_DELIVER_FOREIGN_FLAG 0x00000004

/* Foreign notifications queued per channel; one more is EAGAIN unless it folds
 * into a queued entry (docs/rt-budgets.md).
 */
#define CHANNEL_FOREIGN_NOTIFICATIONS_MAX 256

/* thread_create() flags */
#define THREAD_CREATE_BLOCK_FLAG 0x00000001

/* Inline snap_time(): monotonic from the free-running counter (current across
 * tickless idle); a REALTIME read retries if clock_settime moves the adjust.
 */
#define SNAP_TIME_INLINE(tsp, incl_tod)                            \
    {                                                              \
        uint64_t _adj;                                             \
        do {                                                       \
            _adj = qtimeptr->nsec_tod_adjust;                      \
            (tsp) = arch_timer_now_ns(qtimeptr);                   \
            if ((tsp) == (uint64_t) -1) {                          \
                snap_time_wakeup();                                \
            }                                                      \
        } while ((incl_tod) && _adj != qtimeptr->nsec_tod_adjust); \
        if ((incl_tod)) {                                          \
            (tsp) += _adj;                                         \
        }                                                          \
    }

/* now + rel, pinned at UINT64_MAX: a huge relative time must not wrap into a
 * deadline in the past. One add and one compare on the hot path.
 */
static inline uint64_t timer_rel_deadline(uint64_t now, uint64_t rel)
{
    uint64_t sum;

    return __builtin_add_overflow(now, rel, &sum) ? UINT64_MAX : sum;
}

/* Pril list manipulation (unordered) */
#define LINKPRIL_REM(_object) LINK2_REM((LINK3_NODE *) (_object))

#define LINKPRIL_BEG(_queue, _object, _type) \
    LINK2_BEG(*(LINK3_NODE **) &(_queue), (LINK3_NODE *) (_object), _type)
