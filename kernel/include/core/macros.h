/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * Macros that are private to the kernel itself.
 *
 * SMP kernel serialization uses the global "inkernel" variable as both state
 * tracker and mutex.
 */

/* Process / message IDs */

#define PID_MASK 0xfff
#define PINDEX(pid) ((pid) & PID_MASK)

#define MTINDEX(mid) ((unsigned) (mid) >> 16)
#define MCINDEX(mid) ((unsigned) (mid) & 0xffff)

/* Scheduler dispatching */

/* The dispatch ready queue stores LINK3_NODE pointers; each node lives inside
 * its owning thread_t as the dedicated "link3_link" field (kept disjoint from
 * the PRIL_ENTRY_FIELDS at the head of thread_t so the sync_slock-protected
 * PRIL writes and the sched_slock-protected dispatch writes never collide).
 * DISPATCH_THP() back-converts the head LINK3_NODE* to its enclosing thread_t*.
 */
#define DISPATCH_THP(dpp, pri) link3_to_thread((dpp)->ready[pri].head)
#define DISPATCH_LST(dpp, pri) ((dpp)->ready[pri])

/* Queue a thread at the head or the tail of priority list pri, recording pri as
 * its queue priority (thread_t.qprio). Its removal, and the ready bits, go by
 * qprio, not by its priority: that can change while the thread is queued (a
 * waker reads it, then the thread's priority moves before the enqueue), and a
 * removal from the list named by the new priority leaves the old list's head,
 * tail and bit wrong.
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

/* Take thp off the list it is queued on, clearing that list's ready bit when it
 * empties.
 */
#define DISPATCH_UNLINK(dpp, thp)                                      \
    {                                                                  \
        LINK3_REM(DISPATCH_LST(dpp, (thp)->qprio), &(thp)->link3_link, \
                  thread_t);                                           \
        if (!DISPATCH_THP(dpp, (thp)->qprio)) {                        \
            DISPATCH_CLR(dpp, thp);                                    \
            DISPATCH_HINT_CLR(dpp, thp);                               \
        }                                                              \
    }

/* Per-CPU sched-lock helpers. Each per-CPU dispatch instance carries its own
 * kspinlock_t lock. Same-CPU dispatch ops use the _LOCAL form; cross-CPU ops
 * pass the target dpp explicitly. Multi-dpp sequences must acquire locks in
 * ascending dpp-pointer order (= ascending hart_id) to avoid deadlock —
 * lock_debug doesn't enforce ordering across same-class locks.
 */
#define LOCAL_DPP (get_pcpu()->pc_dispatch)

/* Dispatch locks. sched_lock/sched_unlock (core/globals.h) also count the
 * nesting, so IPIs sent under a dispatch lock reach SBI after the outermost
 * unlock (send_ipi).
 */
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

/* Lock-free: whether anything is queued at all, for a stealer to skip an empty
 * remote queue without taking its lock. Racy by design: a thread queued just
 * after the peek is found by the kick that queueing sends, or the next scan.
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
/* Steal hints: let a steal scan pass over a remote queue it cannot take a
 * thread from without locking it, as DISPATCH_ANY does for an empty one.
 *
 * steal_harts is a superset of the harts some queued thread may run on (the
 * union of ~runmask). An enqueue adds its thread's harts; a dequeue leaves
 * them, since another queued thread may share them, until the queue empties
 * (zero) or a steal scan that took nothing has walked every queued thread under
 * the lock and stores the exact union. steal_hipri is the highest queue
 * priority (qprio), kept exact on each enqueue and on each priority list that
 * empties. steal_seq counts the enqueues, and steal_futile[cpu].q[src] records
 * the steal_seq at which a scan by cpu walked the queue of src and found
 * nothing at or above a priority, so that a mix the other two do not filter (a
 * high thread pinned elsewhere above a low one cpu may run) is not locked again
 * by cpu until the next enqueue. A scan that passed over a thread for a reason
 * that can lapse without an enqueue (still current on its old hart, not yet
 * READY, a priority above its list) records nothing. dispatch_hint_runmask()
 * adds the harts of a runmask widened while its thread is queued, and counts as
 * an enqueue (set_runmask's call kicks as one too).
 *
 * Only the holder of the queue's lock writes them (steal_futile[cpu] is cpu's
 * own), so it reads them plainly. The scans read them relaxed and racily, then
 * recheck under the lock what they find. Each enqueue stores them before it
 * posts the reschedule or kick IPI (a release RMW of the target's pc_ipicmds,
 * send_ipi), and ipi_handler takes the commands with an acquire exchange before
 * that hart's next scan: the hart an enqueue wakes sees its hints. Another hart
 * may read older ones and pass over the thread; that is the race the empty peek
 * already accepts, closed by the woken hart or the next scan. An enqueue that
 * wakes nobody leaves the thread to an idle hart's next wakeup, as it did
 * before the hints. A hart queueing the thread it displaces on its own queue
 * tells, through switched_away, the hart running the lowest priority below it,
 * when there is one.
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

/* Store a new harts hint, skipping the store (and the cache line's invalidation
 * in the readers) when it is unchanged, as it is for every enqueue of a thread
 * whose harts the hint already holds.
 */
#define DISPATCH_HINT_STORE_HARTS(dpp, harts)                             \
    do {                                                                  \
        uint32_t _hh = (harts);                                           \
        if ((dpp)->steal_harts != _hh)                                    \
            __atomic_store_n(&(dpp)->steal_harts, _hh, __ATOMIC_RELAXED); \
    } while (0)

/* A scan by cpu for prio or above took the lock of src's queue and nothing
 * else: when it walked every queued thread (full), leave the exact harts union
 * behind, and when nothing it passed over can change without an enqueue
 * (settled), its own record.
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

/* After thp's priority list emptied: an empty queue drops the harts and
 * priority hints, and the top list emptying lowers the priority hint to the
 * next non-empty list.
 */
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

/* Bit sets
 *
 * Signal macros removed — signal subsystem eliminated. Bit-test macros retained
 * for fltset_t (debugger fault sets).
 */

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

/* FPU save areas
 *
 * Low-order bits of fpudata are overloaded in the SMP case.
 */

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

/* The call runs again from its entry. What a transfer saved to resume from
 * (xfer_begin_call) is kept for exactly that entry, so the mark is set here,
 * where no restart can forget it.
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

/* NEED_PREEMPT — mid-kernel-extension-loop yield-check.
 *
 * Reads the per-CPU "pc_pending_preempt_prio" sentinel (written by
 * "sigevent_deliver_inline" and "intrevent_preemption") and the "need_to_run"
 * flag. Used by long-running kernel extension loops (xfer copy, async-msg
 * flush, timer batch fire, debug iter, misc iter) to KCALL_RESTART when a
 * higher-priority thread has been made runnable.
 */
#define NEED_PREEMPT(act) \
    (((act)->priority < get_pcpu()->pc_pending_preempt_prio) || need_to_run)

/* Preempt a kernel call if necessary.
 *
 * Kernel-call bodies do not disable preemption around themselves. Preemption
 * protection is provided by the kspinlocks (kspinlock_lock disables IRQs via
 * interrupt_lock). KSYS_PREEMPT just records the restart and returns.
 */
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

/* Check for an immediate timeout */
#define IMTO(thp, state)                        \
    (((thp)->timeout_flags & (1 << (state))) && \
     ((thp)->timeout_flags & RTMUX_FLG_TIMEOUT_IMMEDIATE))

/* Check for a pending thread cancel */
#define PENDCAN(flags)                                                \
    (((flags) & (PTHREAD_CANCEL_DISABLE | PTHREAD_CANCEL_PENDING)) == \
     PTHREAD_CANCEL_PENDING)

/* Thread-state bit sets */

#define STATE_CANCEL_BITS                                                \
    ((1 << STATE_SEND) | (1 << STATE_RECEIVE) | (1 << STATE_REPLY) |     \
     (1 << STATE_SIGSUSPEND) | (1 << STATE_SIGWAITINFO) |                \
     (1 << STATE_NANOSLEEP) | (1 << STATE_CONDVAR) | (1 << STATE_JOIN) | \
     (1 << STATE_INTR) | (1 << STATE_SEM))

#define STATE_CANCELABLE(thp)                     \
    (((1 << (thp)->state) & STATE_CANCEL_BITS) && \
     KTYPE(thp) != __KSYS_MSG_SENDVNC)

/* States RTMUX_TCTL_INTERRUPT may break with EINTR: the blocked message,
 * condvar, semaphore, sleep and join waits. A mutex wait, a sigsuspend or
 * sigwaitinfo wait (libc-level here), an interrupt wait and a network send are
 * never interrupted by it.
 */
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

/* Soul lists. Designated so an added soul_t field cannot silently shift the
 * initializers (a=type, b=size, c=min seed, d=flags, e=align; every other
 * field, including reserved/counter/total, zero-inits).
 */

#define INITSOUL(a, b, c, d, e) \
    = {.type = (a),             \
       .size = (b),             \
       .min = (c),              \
       .highwater = (c),        \
       .flags = (d),            \
       .align = (e)}

/* Access thread register fields */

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

/* Thread stack manipulation */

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

/* Misc kernel helpers */

/* Used to force an EOK status on return from a kernel routine */
#define ENOERROR (-1L)

/* Convert a hook vector number to an interrupt level */
#define HOOK_TO_LEVEL(vector) \
    (-(int) (((vector) + 2) & ~RTMUX_INTR_CLASS_SYNTHETIC))

/* inkernel state manipulation
 *
 * INKERNEL_NOW / INKERNEL_LOCK are not set on the active path. INKERNEL_EXIT is
 * used by kernel_exit as a re-entry guard. INKERNEL_SPECRET is superseded by
 * the per-CPU in_specret state — it remains only so entry.c's
 * set_inkernel_init() and a few diagnostic readers (trace/events.h,
 * stall-detector.c) keep compiling.
 */

#ifndef INKERNEL_BITS_SHIFT
#define INKERNEL_BITS_SHIFT 4
#endif

#define INKERNEL_INTRMASK ((1 << INKERNEL_BITS_SHIFT) - 1)
#define INKERNEL_EXIT (0x0001 << INKERNEL_BITS_SHIFT)
#define INKERNEL_SPECRET (0x0002 << INKERNEL_BITS_SHIFT)
#define INKERNEL_LOCK (0x0004 << INKERNEL_BITS_SHIFT)
#define INKERNEL_NOW (0x0008 << INKERNEL_BITS_SHIFT)

#define get_inkernel() inkernel

/* Restore interrupt depth (byte 0) only — the owner/flag bytes are unused, so
 * this is a plain byte store.
 */
#define set_inkernel(val) (*(volatile uint8_t *) &inkernel = (uint8_t) (val))
/* Full 32-bit write — only for initialization before SMP is active. */
#define set_inkernel_init(val) (inkernel = (val))

#ifndef atomic_order

/* atomic_order() makes sure that the compiler doesn't re-order things across
 * the given statement.
 */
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

/* specret_kernel / unspecret_kernel stamp the per-CPU in_specret flag. It is
 * the cross-subsystem signal — fault handlers (core.c) and specialret-loop
 * guards (special-return.c) read it to decide whether to take the specret-aware
 * branch.
 *
 * "inspecret" (single global int) is read only by the diagnostic block at
 * special-return.c that prints which flag is currently being processed.
 */
#define specret_kernel() (get_pcpu()->pc_in_specret = 1)
#define unspecret_kernel() (get_pcpu()->pc_in_specret = 0, inspecret = 0)

#ifndef CONDITION_CYCLES
#define CONDITION_CYCLES(c) ((unsigned long) c)
#endif

/* Pointer range checks */

/* A range whose end wraps past UINTPTR_MAX would slip through WITHIN_BOUNDARY
 * (the wrapped end lands below the boundary), so reject the wrap explicitly —
 * the same guard WR_PROBE_PTR carries.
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

/* Access-probe a user extent, returning EFAULT rather than faulting the kernel.
 *
 * The preceding RD_VERIFY_PTR / WR_VERIFY_PTR only bounds the address from
 * above, so NULL and in-range unmapped addresses reach the probe. Recovery
 * lives in xfer_probe; see the banner there. Statement macros with an embedded
 * return, matching RD_VERIFY_PTR, so every call site must sit in a kcall
 * returning an errno. thp is ignored — recovery is per-hart state, not
 * per-thread — but is still taken so call sites keep pairing with RD_VERIFY_PTR
 * unchanged.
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

/* WR_PROBE_OPT is deliberately absent. It expanded to nothing, and nothing on
 * any arch ever defined it, so its nine call sites read as "range-checked and
 * probed" while being range-checked only: NULL and every in-range unmapped
 * address reached a raw store with no fault handler armed. That is the same
 * unprivileged panic the probe macros were made fault-safe to close, hidden
 * behind a name that looked like a check. All nine now use WR_PROBE_INT (or
 * xfer_probe where the site cannot return). Do not reintroduce it: an optional
 * probe is not a probe.
 */

/* Time / force / configuration constants */

#define RTMUX_BILLION 1000000000UL
#define RTMUX_MILLION 1000000UL

/* 0x80000000 — sign bit of a 32-bit unsigned int. */
#define _TOPBIT32 (~0u ^ (~0u >> 1))
#define _FORCE_SET_ERROR _TOPBIT32
#define _FORCE_KILL_SELF (_TOPBIT32 >> 1)
#define _FORCE_NO_UNBLOCK (_TOPBIT32 >> 2)

/* The wake is a cancel: the call that ends the wait, or that marks the unblock
 * of a reply wait for its server to end, posts RTMUX_ATF_CANCEL before the
 * thread can run; any other call posts nothing.
 */
#define _FORCE_CANCEL (_TOPBIT32 >> 3)
#define _FORCE_LOCAL_TIMEOUT (_TOPBIT32 >> 4)

#define _FORCE_RETIRE_VTHREAD (_TOPBIT32 >> 5)

/* If another _FORCE_* flag is added, be sure to add it to _FORCE_BITS below and
 * make sure that dispatch.c is recompiled so that we properly mask all these
 * bits off before passing the errno to kcall_err().
 */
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

/* Default multiplier of ticksize to round-robin interval */
#define RTMUX_RR_INTERVAL_MUL_DEFAULT 4
/* Actual multiplier of ticksize to round-robin interval */
#define RTMUX_RR_INTERVAL_MUL rr_interval_mul

/* Decode the negative-parts encoding: a message vector with a negative part
 * count is a single buffer whose length is the magnitude of that count.
 *
 * Widening before the negation is the whole point. The counts arrive as int32
 * syscall arguments and reach xferlen() before any XFER_IOV_LIMIT check, so
 * -parts is evaluated on a value the caller chose; at INT32_MIN that negation
 * is undefined, and -O2 without -fwrapv lets the compiler assume it cannot
 * happen and drop range checks downstream. Negating in int64 is defined for
 * every input.
 *
 * One caveat this does not fix: xferlen() returns int, so a single buffer of
 * exactly 2 GiB still cannot be represented in its return value. That is a
 * pre-existing limit of the interface, not of this macro.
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

/* How long one kernel entry of a stepped transfer may spend on its vectors and
 * its copy before it saves where it stands and restarts the call. The prelude
 * of the call (lookup, claim) and two pieces of work come on top, so the budget
 * is well under the 250 us a path may take (docs/rt-budgets.md).
 */
#define XFER_BUDGET_US 100

/* Work a stepped transfer does between two looks at the clock: iov entries
 * stepped over, bytes copied, or (XFER_SUM_ENTRIES) entries of an array
 * totalled and checked, which is far less work each. The budget runs from the
 * first look, so a kernel entry does one such piece before it and overruns it
 * by one at most. map_xfer maps no more than a piece per call.
 */
#define XFER_STEP_ENTRIES 64
#define XFER_STEP_BYTES (8 * 1024)
#define XFER_SUM_ENTRIES 512

/* A pending preemption is looked for at the end of every piece; the clock,
 * which costs a trap to the SBI on some targets, only once XFER_STEP_BYTES
 * bytes or this many entries have gone by since it was last read.
 */
#define XFER_CLOCK_ENTRIES 512

/* xferiov stopped at its work budget; map_xfer stopped skipping iov entries */
#define XFER_YIELD 0x04
#define XFER_MAP_YIELD (-2)

/* msg_readv or msg_writev has arranged for the kernel call to run again: the
 * iov check or the copy used up its step. Returned by the call bodies, and by
 * xfermsg_bounded() as XFER_RESTART, after the cursor is saved. It must differ
 * from ENOERROR (-1), which a body returns when the call is over: the wrappers
 * drop the saved resume state for that and keep it for this.
 */
#define XFER_CALL_RESTART (-3)
#define XFER_RESTART 0x08

#define XFER_SRC_CHECK 0x01
#define XFER_DST_CHECK 0x02

/* Thread internal_flags */

/* MSG_DELIVERY is a claim that force_ready must defer to, and it does so only
 * with CONFIG_SMP_MSGOPT. A kernel for several harts without it would let a
 * timeout or a teardown unlink a thread that another hart is copying to.
 */
#if defined(CONFIG_SMP) && CONFIG_PROCESSORS_MAX > 1 && \
    !defined(CONFIG_SMP_MSGOPT)
#error \
    "an SMP kernel needs CONFIG_SMP_MSGOPT: force_ready ignores transfer claims without it"
#endif

#define RTMUX_ITF_MSG_DELIVERY 0x01U
#define RTMUX_ITF_MSG_FORCE_RDY 0x02U

/* A deliverer (a send, a notification) that has just unlinked receiver thp from
 * its channel's receive queue, under the channel lock, says so here: from then
 * until the deliverer readies it, with the lock dropped, thp is still in
 * STATE_RECEIVE but on no queue. force_ready takes a receiver's blocked_on for
 * the channel whose queue it is on, so it must stop naming one in the step that
 * unlinks it.
 */
#define RECEIVER_TAKEN(thp)                                           \
    do {                                                              \
        __atomic_store_n(&(thp)->blocked_on, NULL, __ATOMIC_RELEASE); \
        IPC_BLK(thp);                                                 \
    } while (0)

#define RTMUX_ITF_NET_UNBLOCK 0x04U /* for vthread only */
#define RTMUX_ITF_SSTEP_SUSPEND 0x08U

/* SPECRET_PENDING: some other thread needs this thread's data for specialret().
 * It is set for a sending thread when a message or notification is sent that
 * causes RCVINFO or SHORT_MSG to be set in the receiver's flags. It is not used
 * when SHORT_MSG is set in a reply, since the thread that receives the reply
 * does not depend on the thread sending the reply.
 */
#define RTMUX_ITF_SPECRET_PENDING 0x10U

/* WAIT_PENDING: this thread is mid-transition into a sync wait state (sem_wait,
 * condvar_wait, mutex_lock-block). Set after pril_add to the wait list, cleared
 * after unready(). Wakers (sync_wakeup, force_ready) that observe a candidate
 * with this flag set must spin-wait until clear before pril_rem-and-ready,
 * otherwise they race the unready and either CRASHCHECK on "thp == active" in
 * ready_default or drop the wakeup. Modelled on RTMUX_ITF_MSG_DELIVERY (the
 * SMP_XFER guard in fastmsg.c).
 */
#define RTMUX_ITF_WAIT_PENDING 0x20U

#define RTMUX_ITF_UNBLOCK_QUEUED 0x40U
#define RTMUX_ITF_RCVNOTIFICATION 0x80U

/* NATIVE_REPLY: the thread has opted in (thread_ctl RTMUX_TCTL_NATIVE_REPLY) to
 * a native capability header in the replies to its requests. ksys_msg_replyv
 * parses a reply as a struct _io_native_hdr, and installs the capabilities it
 * names, only while this bit is set on the client; otherwise the reply bytes
 * are opaque data. The client sets and clears the bit on itself, around the
 * request, so the replier never decides how its own payload is interpreted.
 */
#define RTMUX_ITF_NATIVE_REPLY 0x100U

/* Claimed (atomic_or_value) by the one teardown path that readies a parked
 * stopped thread so it self-reaps; see exit_ready_stopped in ext/exit.c.
 */
#define RTMUX_ITF_EXIT_READIED 0x200U

/* SchedSet on the caller itself sets DEFER_DISPLACE so adjust_priority only
 * records the change, sets YIELD_TAIL and posts RTMUX_ATF_SMP_RESCHED;
 * resched() at kernel_exit switches after the trap handler stores the status.
 * Both bits are owned by the thread itself.
 */
#define RTMUX_ITF_DEFER_DISPLACE 0x400U
#define RTMUX_ITF_YIELD_TAIL 0x800U

/* CANCEL_POSTED: a cancel this thread can act on is pending in its TLS. Set by
 * the canceller, and brought up to date from the TLS by the thread itself at
 * the start of each kernel call while it is set (thread_cancel_posted_refresh).
 * The TLS is user memory, which the hart that blocks the thread cannot read, so
 * this bit is what it tests once the thread is displaced (block_recheck_arm).
 */
#define RTMUX_ITF_CANCEL_POSTED 0x1000U

/* CREATING: thread_create has put the thread in its process's thread vector and
 * is still setting it up. Until its creator readies it the thread is
 * STATE_DEAD, which thread_destroy would take for an exited thread and free
 * under the creator; it flags such a thread to kill itself instead. Set under
 * vec_slock in the step that adds the thread, cleared by the creator once the
 * thread is readied.
 */
#define RTMUX_ITF_CREATING 0x2000U

/* COUNTED: a CREATING thread that thread_create has counted in
 * num_active_threads. Past that count the create cannot be rolled back, so the
 * thread will be readied: an exiting sibling may hand it valid_thp, a process
 * timer or a process-wide interrupt attachment (thread_heir_ok). Set with the
 * count under vec_slock, cleared under vec_slock when the thread first runs,
 * and again in its exit hand-over for a thread killed before that clear.
 */
#define RTMUX_ITF_COUNTED 0x4000U

/* INTR_WOKEN: an interrupt_wait of this IST has ended on an interrupt that the
 * thread has not yet taken to user mode: set when a delivery claims its wait,
 * when the wait ends on a pending interrupt as it blocks
 * (block_interrupt_arrived), and when the call takes a pending interrupt at
 * once; cleared by kernel_exit as the thread resumes in user mode, and by a
 * kernel call's direct return to its caller. A thread that dies with it set (a
 * kill that lands before the return) never saw that interrupt, and the
 * hand-over of its process-wide attachment passes it to the heir
 * (interrupt_heir_replay).
 */
#define RTMUX_ITF_INTR_WOKEN 0x8000U
#define RTMUX_ITF_LOCAL_EXPIRED 0x10000U
#define RTMUX_ITF_RESTART_TIMEOUT 0x20000U

/* INTR_WOKEN_PROCESS: with INTR_WOKEN, that interrupt is of a process-wide
 * attachment. Set and cleared with INTR_WOKEN.
 */
#define RTMUX_ITF_INTR_WOKEN_PROCESS 0x40000U
#define RTMUX_ITF_INTR_WOKEN_ALL \
    (RTMUX_ITF_INTR_WOKEN | RTMUX_ITF_INTR_WOKEN_PROCESS)

/* internal_flags is a single 32-bit word whose bits are written from MULTIPLE
 * CPUs concurrently. A thread sets/clears its OWN WAIT_PENDING /
 * RCVNOTIFICATION / SPECRET_PENDING bits (e.g. ksys_msg_receivev clearing
 * WAIT_PENDING after unready, outside chp->lock), while a sender or waker on
 * ANOTHER CPU sets/clears that same thread's MSG_DELIVERY / MSG_FORCE_RDY bits
 * (e.g. a sender claiming a receiver under chp->lock). A plain "|=" / "&= ~"
 * read-modify-write loses the other CPU's update: the classic failure is a
 * sender's MSG_DELIVERY set (read 0x20, write 0x21) racing the receiver's
 * WAIT_PENDING clear (read 0x20, write 0x00) — the sender's store lands last
 * and RESURRECTS WAIT_PENDING, wedging the sender's WAIT_PENDING spin in
 * ksys_msg_sendv forever. All updates therefore go through these atomic helpers
 * (amoor.w / amoand.w on RISC-V). Reads ("& bit" tests) need no helper — an
 * aligned 32-bit load is already atomic.
 */
#define ITF_SET(thp, bits) \
    atomic_or((volatile unsigned *) &(thp)->internal_flags, (unsigned) (bits))
#define ITF_CLR(thp, bits) \
    atomic_clr((volatile unsigned *) &(thp)->internal_flags, (unsigned) (bits))

#define RTMUX_FLG_THR_INTR_MARK \
    (RTMUX_FLG_THR_INTR_PENDING | RTMUX_FLG_THR_INTR_PROCESS)

/* Mark an interrupt pending on the IST thp; process says that it came through a
 * process-wide attachment. Marks are not counted: the one mark stands for every
 * interrupt not yet taken, and is process-wide if any of them was.
 */
static inline void intr_mark_pending(thread_t *thp, bool process)
{
    atomic_or((volatile unsigned *) &thp->flags,
              RTMUX_FLG_THR_INTR_PENDING |
                  (process ? RTMUX_FLG_THR_INTR_PROCESS : 0U));
}

/* Take thp's pending interrupt mark: its bits (RTMUX_FLG_THR_INTR_MARK), or 0
 * when it had none.
 */
static inline unsigned intr_take_pending(thread_t *thp)
{
    return __atomic_fetch_and(&thp->flags, ~RTMUX_FLG_THR_INTR_MARK,
                              __ATOMIC_ACQ_REL) &
           RTMUX_FLG_THR_INTR_MARK;
}

/* A wait of thp ended on an interrupt (RTMUX_ITF_INTR_WOKEN). */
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

/* process_t.flags is written from several paths that hold no common lock: the
 * exit marks it under vec_slock, while the end of a load (kext_process_startup)
 * and a debugger kill write it without. A plain read-modify-write there can
 * undo the exit's TERMING and DESTROYALL, after which nothing stops a thread
 * from being made or started in a process whose address space is going away.
 * These go through the same atomic helpers as the thread flags.
 */
#define PROC_FLG_SET(prp, bits) \
    atomic_or((volatile unsigned *) &(prp)->flags, (unsigned) (bits))
#define PROC_FLG_CLR(prp, bits) \
    atomic_clr((volatile unsigned *) &(prp)->flags, (unsigned) (bits))

/* Async thread flags (set by the kernel) */

#define RTMUX_ATF_TIMESLICE 0x00000001U
#define RTMUX_ATF_FPUSAVE_ALLOC 0x00000002U
#define RTMUX_ATF_SMP_RESCHED 0x00000004U
#define RTMUX_ATF_SMP_EXCEPTION 0x00000008
#define RTMUX_ATF_WAIT_FOR_KER 0x00000010
#define RTMUX_ATF_WATCHPOINT 0x00000020

/* Cross-hart thread cancel: the owning hart turns it into
 * RTMUX_FLG_THR_CANCELSELF in kernel_exit, so only the owner ever rewrites the
 * thread's registers.
 */
#define RTMUX_ATF_CANCEL 0x00000040
#define RTMUX_ATF_REGCTX_ALLOC 0x40000000
#define RTMUX_ATF_FORCED_KERNEL 0x80000000

/* xfer handler accessors */

#ifdef CONFIG_DEBUG_INJECT
/* Debug builds remember who armed or cleared the handler last, so a handler
 * left armed when a kcall returns can be named (xfer_handler_check_exit).
 */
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

/* The xfer fault-recovery longjmp target. Like the handler table above, this
 * MUST be per-CPU: a fault during xfer_memcpy on hart X has to longjmp back
 * into hart X's own xfer frame. A single global jmp_buf pointer would be
 * clobbered by a concurrent xfer on another hart, and the faulting hart would
 * longjmp into a foreign/stale stack frame -> XFER kernel crash.
 *
 * Kept as a CPU-indexed array (xfer_env[], in core.c) rather than a pcpu field:
 * struct pcpu is held at a power-of-2 size for the AP boot asm and has no spare
 * slot. Same pattern as the per-CPU trace rings.
 */
#define SET_XFER_ENV(env) (xfer_env[get_cpunum()] = (env))
#define GET_XFER_ENV() (xfer_env[get_cpunum()])

/* sync_mutex_lock flags */

#define _MUTEXLOCK_FLAGS_NOCEILING 0x1

/* Notification / signal priority flags */

/* Internal control bits OR'd onto the 8-bit priority on its way to
 * notification_deliver. None may share a bit with the public send options
 * (RTMUX_NOTIFICATION_PRIORITY_ALL): every path builds these from a masked
 * priority and never passes a caller's word through.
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

/* sched_ss_update's drop argument: 0 no drop, SS_DROP_BLOCK a block that has
 * reached the replenishment limit, SS_DROP_EXPIRY the budget found spent.
 */
#define SS_DROP_BLOCK 1
#define SS_DROP_EXPIRY 2

#define IS_SCHED_SS(thp) ((thp)->policy == SCHED_SPORADIC)

/* Note the running time for this thread. This may cause a call to adjust
 * priority, dropping the priority of the thread, so only call it when the
 * actives are stable and thp is on the appropriate priority list. This call
 * will only adjust the priority of the specified thread downward.
 */
#define SS_STOP_RUNNING(thp, preempted)     \
    if (IS_SCHED_SS((thp))) {               \
        sched_ss_block((thp), (preempted)); \
    }

/* The same, for a caller that already holds the dispatch lock and has just
 * blocked thp. adjust_priority takes that lock itself and must not be entered
 * with it held, so a budget-exhausted drop is applied directly: thp is off
 * every ready queue, and only its priority field needs to change.
 */
#define SS_STOP_RUNNING_LOCKED(thp, preempted)          \
    do {                                                \
        if (IS_SCHED_SS((thp))) {                       \
            (thp)->schedinfo.ss_info->sched_locked = 1; \
            sched_ss_block((thp), (preempted));         \
            (thp)->schedinfo.ss_info->sched_locked = 0; \
        }                                               \
    } while (0)

/* Note the time that this thread was first made ready/running. This is used for
 * scheduling the replenishment operations later.
 */
#define SS_MARK_ACTIVATION(thp) \
    if (IS_SCHED_SS((thp))) {   \
        sched_ss_queue((thp));  \
    }

/* Since the scheduler can be entered from many points, this macro allows us to
 * check whether the SS thread specified has expired. This call could drop the
 * priority of the thread; any actual code should only execute when the caller
 * is coming through from the interrupt handler, since that is the only place
 * where curr_budget is zero'd at high priority.
 */
#define SS_CHECK_EXPIRY(thp)                                                \
    if (IS_SCHED_SS((thp)) && (thp)->schedinfo.ss_info->curr_budget == 0 && \
        (thp)->schedinfo.ss_info->org_priority == 0) {                      \
        sched_ss_update((thp), (thp)->schedinfo.ss_info,                    \
                        &((thp)->schedinfo.ss_info->replenishment),         \
                        SS_DROP_EXPIRY);                                    \
    }

/* External-scheduler identification Assigned to core/globals.h: scheduler_type
 */

#define SCHEDULER_TYPE_DEFAULT 0

/* Critical-event propagation
 *
 * These flags are read/written across fastmsg, message, event, notification,
 * interrupt, thread and ext/page to carry the "this event originated in an IO
 * interrupt" marker used by the SIGEV_FLAG_CRITICAL mechanism.
 */

/* Values for thread_entry.sched_flags */

/* Is our thread critical now? */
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

/* Allow intrevent_add() to determine whether it's being called from an IO
 * interrupt. (If intrevent_add is called from IO, it will set the
 * SIGEV_FLAG_CRITICAL bit to make the final receiving thread run critical.) Use
 * INTREVENT_FROM_IO(thp) to pass the thp parameter. Example:
 *     intrevent_add(evp, INTREVENT_FROM_IO(thp), 1);
 */
#define INTREVENT_FROM_IO_FLAG 1
#define INTREVENT_FROM_IO(thp) \
    ((thread_t *) ((uintptr_t) (thp) | INTREVENT_FROM_IO_FLAG))

/* Notification-delivery / thread-create flags */

/* Flag options for notification.c::notification_deliver() */
#define NOTIFICATION_DELIVER_CRITICAL_FLAG 0x00000001

/* Deliver from the allocation-free realtime reserve (IRQ/timer sources that
 * reserved a notification soul at attach/create). Selects
 * notification_add_reserved with full-queue coalescing.
 */
#define NOTIFICATION_DELIVER_RESERVED_FLAG 0x00000002

/* The send comes from a process other than the channel's owner: a new entry
 * counts against CHANNEL_FOREIGN_NOTIFICATIONS_MAX.
 */
#define NOTIFICATION_DELIVER_FOREIGN_FLAG 0x00000004

/* How many notifications other processes' sends may have queued on one channel
 * at a time (see docs/rt-budgets.md, "Notification REPLACE and IF_UNIQUE
 * walk"). A send that would queue one more fails with EAGAIN; one that folds
 * into, replaces or matches a queued entry still succeeds.
 */
#define CHANNEL_FOREIGN_NOTIFICATIONS_MAX 256

/* Flag options for lifecycle.c::thread_create() */
#define THREAD_CREATE_BLOCK_FLAG 0x00000001
#define THREAD_CREATE_CRITICAL_FLAG 0x00000002

/* Inline time snapshot */

/* Read the monotonic base from arch_timer_now_ns (free-running cycle counter),
 * not the published qtimeptr->nsec, so the value stays current across a
 * tickless idle gap where the boot CPU has not republished nsec. The monotonic
 * part is inherently consistent, so the old spin against the stable copy is
 * gone; a REALTIME read adds nsec_tod_adjust and retries if a concurrent
 * clock_settime moves it, matching snap_time() so both see a consistent
 * (monotonic, adjust) pair. See snap_time() for the pairing with the timer
 * wheel.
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

/* CPU-specific overrides for spinlock manipulation */

#ifndef CPU_SLOCK_LOCK
#define CPU_SLOCK_LOCK(l) SPINLOCK(l)
#endif
#ifndef CPU_SLOCK_UNLOCK
#define CPU_SLOCK_UNLOCK(l) SPINUNLOCK(l)
#endif

/* Pril list manipulation (unordered)
 *
 * TODO: figure out a better way of handling these later.
 */

#define LINKPRIL_REM(_object) LINK2_REM((LINK3_NODE *) (_object))

#define LINKPRIL_BEG(_queue, _object, _type) \
    LINK2_BEG(*(LINK3_NODE **) &(_queue), (LINK3_NODE *) (_object), _type)
