/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <core/globals.h>
#include <user-slice.h>

/* Interrupt territory. Live kcalls: 55, 57, 58, 59, 60.
 *
 * Shared kernel state touched:
 *   - interrupt_vector (global vector_t, indexed by id)
 *   - interrupt_level[level].queue (global linked list per level)
 *   - interrupt_t fields (next, thread, level, handler, area, flags)
 *   - Per-thread flags / state for the IST wait path
 *   - PLIC mask/unmask via cpu_intr_{mask,unmask} (HW MMIO)
 *
 * intr_attach_slock serializes every non-interrupt access: each kcall here
 * takes it before it looks up or links an entry and keeps it until it has
 * finished with that entry, so the exclusive-attachment check, the queue
 * insertion, the vector growth, detach and the mask/unmask lookups see one
 * order. The trap handler walks the level queues without it (release-published
 * links, intrevent_flush before free; see kernel/irq/core.c).
 */

static int interrupt_attach_authorized(thread_t *act, uint32_t intr)
{
    if (intr < RTMUX_INTR_CLASS_SYNTHETIC || intr > RTMUX_HOOK_LAST)
        return (act->flags & RTMUX_FLG_THR_IOPRIV) ? EOK : EPERM;

    /* Synthetic interrupts require IRQ capability; loading children hold every
     * cap transiently, so exclude that window.
     */
    if (act->process->flags & RTMUX_FLG_PROC_LOADING)
        return EPERM;

    return (act->process->priv_caps & RTMUX_PRIV_CAP_IRQ) ? EOK : EPERM;
}

/* Map a kcall's public vector to the level it may attach to or mask.
 *
 * A synthetic hook vector maps to a negative level below the -1 error slot.
 * Such a level takes only a kernel callback (trace_event calls its handler),
 * which no kcall attachment has, and the attach and mask paths index
 * interrupt_level[] with an unsigned level, so a hook level is EINVAL here.
 * Parameters:
 *   act  : calling thread (receives the errno)
 *   intr : public interrupt vector
 * Return value: the level, or -1 with the errno set on the caller.
 */
static int interrupt_kcall_level(thread_t *act, uint32_t intr)
{
    int level = get_interrupt_level(act, intr);

    if (level < -1) {
        kcall_err(act, EINVAL);
        return -1;
    }
    return level;
}

/* Attach the caller to an interrupt level: the body both attach kcalls share.
 *
 * Checks the level, builds the entry without intr_attach_slock, then under the
 * lock admits and publishes it, pins the PLIC source to this hart and, unless
 * RTMUX_INTR_FLAGS_NO_UNMASK is set, unmasks the level. The unmask drops every
 * mask in one step, still under the lock, so a sibling cannot detach this entry
 * and reattach or mask the level in between, and the interrupts-off window does
 * not grow with the mask count. Parameters:
 *   act   : calling thread
 *   level : internal interrupt level
 *   event : sigevent for an event attachment (kernel copy), or NULL for an IST
 *   flags : RTMUX_INTR_FLAGS_*
 *   cpup  : receives the owner hart
 * Return value: the attachment id, or -1 with the errno set on the caller.
 */
static int interrupt_attach_kcall(thread_t *act,
                                  unsigned level,
                                  const struct sigevent *event,
                                  unsigned flags,
                                  unsigned *cpup)
{
    interrupt_t *itp;
    unsigned cpu;
    int err;
    int id;

    /* A conflict reports EBUSY even when the allocation would fail; the commit
     * checks again under the lock.
     */
    if ((err = interrupt_attach_check(level, flags)) != EOK) {
        kcall_err(act, err);
        return -1;
    }
    if (!(itp = interrupt_attach_prepare(level, NULL, NULL, event, flags)))
        return -1;
    kspinlock_lock(&intr_attach_slock);
    if ((id = interrupt_attach_commit(itp)) < 0) {
        kspinlock_unlock(&intr_attach_slock);
        interrupt_attach_discard(itp);
        return -1;
    }

    /* Per-hart IRQ pinning: claim this hart as the source's owner, then unmask,
     * so SENABLE is routed to the owner hart only.
     */
    cpu = get_cpunum();
    itp->owner_hart = (uint8_t) cpu;
    {
        extern __attribute__((weak)) void plic_set_owner_hart(int irq,
                                                              unsigned hart);
        if (plic_set_owner_hart) {
            int irq = (int) level - (int) interrupt_level[level].level_base;
            plic_set_owner_hart(irq, cpu);
        }
    }
    if (!(flags & RTMUX_INTR_FLAGS_NO_UNMASK))
        (void) interrupt_unmask_count(level, NULL, UINT_MAX);
    kspinlock_unlock(&intr_attach_slock);
    *cpup = cpu;
    return id;
}

/* #55 interrupt_attach_thread — attach the calling thread as an IST.
 *
 * The calling thread becomes the Interrupt Service Thread for the given
 * interrupt vector. It must then call interrupt_wait() in a loop to process
 * interrupts at thread level.
 *
 * The kernel auto-unmasks the interrupt on the first attach (unless
 * RTMUX_INTR_FLAGS_NO_UNMASK is set).
 */
int kdecl
ksys_interrupt_attach_thread(thread_t *act,
                             struct kcall_args_interrupt_attach_thread *kap)
{
    unsigned cpu;
    int level;
    int id;

    if (kap->flags & ~(uint32_t) RTMUX_INTR_FLAGS_ALL)
        return EINVAL;

    if (interrupt_attach_authorized(act, kap->intr) != EOK)
        return EPERM;

    if ((level = interrupt_kcall_level(act, kap->intr)) == -1)
        return ENOERROR;

    id = interrupt_attach_kcall(act, (unsigned) level, NULL, kap->flags, &cpu);
    if (id >= 0) {
        /* Pin the IST thread's runmask to the owner hart, after the source is
         * live: set_runmask() may reschedule act off this CPU, and the IST must
         * not miss its first IRQ. This relies on ready_default's cross-CPU
         * re-target fix (dispatch.c) so ready(IST) from any hart routes the IST
         * onto the owner hart's dispatch queue. set_runmask() takes the
         * "can-run-on" mask (not inverted).
         */
        (void) set_runmask(act, 1U << cpu);

        SETKSTATUS(act, id);
    }
    return ENOERROR;
}


/* #56 __interrupt_attach_event — attach a sigevent to an IRQ.
 *
 * Companion to interrupt_attach_thread (#55): instead of waking the calling
 * thread on each IRQ via interrupt_wait, the kernel delivers a COPY of "*event"
 * inline from trap context via sigevent_deliver_inline() — no intrevent_add /
 * drain round-trip. Accepted sigev_notify kinds: SIGEV_NOTIFICATION,
 * SIGEV_UNBLOCK, SIGEV_NONE. Every other kind is rejected at registration, as
 * the trap-side delivery would drop it: SIGEV_THREAD (thread_create is unsafe
 * in trap context), SIGEV_INTR (an IST attaches with interrupt_attach_thread),
 * the signal kinds and unknown kinds (sigevent_exe refuses them).
 *
 * The calling thread's process is recorded as the owner so per-process cleanup
 * on exit works identically to interrupt_attach_thread. Unlike the thread path
 * it leaves the caller's runmask alone: the event's receiver is an independent
 * thread whose affinity is managed separately.
 */
int kdecl
ksys_interrupt_attach_event(thread_t *act,
                            struct kcall_args_interrupt_attach_event *kap)
{
    struct sigevent event;
    unsigned cpu;
    int level;
    int id;
    int status;

    if (kap->flags & ~(uint32_t) RTMUX_INTR_FLAGS_ALL)
        return EINVAL;

    if (interrupt_attach_authorized(act, kap->intr) != EOK)
        return EPERM;

    if (!kap->event)
        return EINVAL;
    if (user_slice_get(act, &event, kap->event, sizeof(event)))
        return EFAULT;
    if (!sigevent_inline_ok(&event) || sigevent_register_check(&event) != EOK)
        return EINVAL;

    /* Likewise a notification the delivery could never carry out. */
    if ((status = sigevent_notification_target(&event)) != EOK)
        return status;
    sigevent_prio_clamp(act, &event);

    if ((level = interrupt_kcall_level(act, kap->intr)) == -1)
        return ENOERROR;

    id =
        interrupt_attach_kcall(act, (unsigned) level, &event, kap->flags, &cpu);
    if (id >= 0)
        SETKSTATUS(act, id);
    return ENOERROR;
}


/* #57 interrupt_detach — detach an interrupt handler by id. */
int kdecl ksys_interrupt_detach(thread_t *act,
                                struct kcall_args_interrupt_detach *kap)
{
    if (!(act->flags & RTMUX_FLG_THR_IOPRIV))
        return EPERM;

    /* Only an entry on the caller's own list is detached, and the lookup and
     * the claim are one step under its vec_slock: an id another process holds
     * is not on it, and one this process's teardown or another detach claimed
     * meanwhile is gone from it. An occupied slot that is not on the list is
     * EPERM; its entry is not read, since it may be mid-release. That includes
     * an id of the caller's own whose attach has not linked it yet: the attach
     * links last (interrupt_proc_link), so the id is not detachable before the
     * attach call that returns it has finished.
     */
    if (interrupt_detach_entry(act->process, (unsigned) kap->id) == EOK)
        return EOK;
    return vector_lookup(&interrupt_vector, (unsigned) kap->id) ? EPERM : ESRCH;
}


/* Find the attachment a mask or unmask kcall names.
 *
 * An id that names no attachment (-1, or an empty slot) leaves only the level
 * count to change. A named attachment must be the caller's process's and on the
 * level given: its per-attachment mask count is what a TRK_MSK detach later
 * undoes on its own level. The caller holds intr_attach_slock. Parameters:
 *   act   : calling thread
 *   id    : attachment id from the kcall
 *   level : internal level the kcall names
 *   itpp  : receives the attachment, or NULL
 * Return value: EOK, EPERM for another process's attachment, or EINVAL for one
 * on another level.
 */
static int interrupt_mask_target(thread_t *act,
                                 uint32_t id,
                                 unsigned level,
                                 interrupt_t **itpp)
{
    interrupt_t *itp = vector_lookup(&interrupt_vector, id);

    if (itp) {
        if (itp->thread->process != act->process)
            return EPERM;
        if (itp->level != level)
            return EINVAL;
    }
    *itpp = itp;
    return EOK;
}


/* #59 __interrupt_mask — mask an interrupt level via PLIC. */
int kdecl ksys_interrupt_mask(thread_t *act,
                              struct kcall_args_interrupt_mask *kap)
{
    int status;
    interrupt_t *itp;
    int err;
    int level;

    if (!(act->flags & RTMUX_FLG_THR_IOPRIV))
        return EPERM;

    if ((level = interrupt_kcall_level(act, kap->intr)) == -1)
        return ENOERROR;

    kspinlock_lock(&intr_attach_slock);
    if ((err = interrupt_mask_target(act, kap->id, (unsigned) level, &itp))) {
        kspinlock_unlock(&intr_attach_slock);
        return err;
    }
    status = interrupt_mask((unsigned) level, itp);
    kspinlock_unlock(&intr_attach_slock);
    /* Only now release a held dispatch: the count above was read inside it. */
    inject_irq_mask_seen(act->process);
    if (status == -1)
        kcall_err(act, EINVAL);
    SETKSTATUS(act, status);
    return ENOERROR;
}


/* #60 __interrupt_unmask — unmask an interrupt level via PLIC. */
int kdecl ksys_interrupt_unmask(thread_t *act,
                                struct kcall_args_interrupt_unmask *kap)
{
    int status;
    interrupt_t *itp;
    int err;
    int level;

    if (!(act->flags & RTMUX_FLG_THR_IOPRIV))
        return EPERM;

    if ((level = interrupt_kcall_level(act, kap->intr)) == -1)
        return ENOERROR;

    kspinlock_lock(&intr_attach_slock);
    if ((err = interrupt_mask_target(act, kap->id, (unsigned) level, &itp))) {
        kspinlock_unlock(&intr_attach_slock);
        return err;
    }

    /* A level-only unmask of a level with no attachment would enable the source
     * with no handler to take it (and complete a claim no attachment asked
     * for): refuse it. The queue changes only under intr_attach_slock.
     */
    if (!itp && !interrupt_level[level].queue) {
        kspinlock_unlock(&intr_attach_slock);
        return EINVAL;
    }
    status = interrupt_unmask((unsigned) level, itp);
    kspinlock_unlock(&intr_attach_slock);
    if (status == -1)
        kcall_err(act, EINVAL);
    SETKSTATUS(act, status);
    return ENOERROR;
}


/* #58 interrupt_wait — IST blocks here until the trap handler's inline wake
 * delivers an interrupt (act->flags |= RTMUX_FLG_THR_INTR_PENDING).
 *
 * The PENDING-clear is atomic_clr; the wait path uses unready+block
 * (sched_slock-internal in dispatch.c). No additional locking needed in the
 * kcall body: the in-kernel-call preemption fence covers the canstub-redirect
 * and the state mutation prior to block. Walk interrupt_vector and unmask every
 * IRQ level where the calling thread is the registered IST. Used by
 * RTMUX_INTR_WAIT_FLAGS_UNMASK so the IST can collapse the common
 * "__interrupt_unmask(); interrupt_wait();" pair into one syscall.
 *
 * "interrupt_unmask" cascades into the PLIC's per-source unmask callback, which
 * in turn calls plic_complete_deferred — so the deferred-claim recorded by
 * plic_record_claim in the trap path is completed here as well (no separate
 * plic_complete needed).
 *
 * In typical use a thread is attached to one IRQ, so this walk is tiny. If a
 * thread is attached to many IRQs, unmasking all of them is the right semantics
 * — interrupt_wait without an explicit id can't pick which one.
 */
static void interrupt_unmask_for_thread(thread_t *act)
{
    unsigned i;

    /* Each slot is read under intr_attach_slock, which keeps the vector array
     * (an attach elsewhere may reallocate it) and the entry alive; it is
     * retaken per slot so each interrupts-off window stays one slot long.
     */
    for (i = 0;; i++) {
        interrupt_t *itp;

        kspinlock_lock(&intr_attach_slock);
        if (i >= interrupt_vector.nentries) {
            kspinlock_unlock(&intr_attach_slock);
            break;
        }
        itp = vector_lookup(&interrupt_vector, i);
        if (itp && itp->thread == act && itp->kind == INTR_KIND_THREAD) {
            (void) interrupt_unmask(itp->level, itp);
        }
        kspinlock_unlock(&intr_attach_slock);
    }
}

/* #58 interrupt_wait — block the calling IST until its IRQ fires.
 *
 * Returns immediately if RTMUX_FLG_THR_INTR_PENDING is already set; otherwise
 * (optionally unmasking attached levels first) transitions to STATE_INTR and
 * blocks, with a race-close re-check of the pending bit after the state commit.
 * Parameters:
 *   act : the calling (active) thread (the IST)
 *   kap : kcall args (flags: UNMASK / FAST, optional timeout)
 * Return value: EOK on wake; EINVAL for undefined flags; ETIMEDOUT / ENOTSUP /
 * ENOERROR per flags.
 */
int kdecl ksys_interrupt_wait(thread_t *act,
                              struct kcall_args_interrupt_wait *kap)
{
    unsigned wflags = kap->flags;
    int unmask_requested = (wflags & RTMUX_INTR_WAIT_FLAGS_UNMASK) ? 1 : 0;
    int fast = (wflags & RTMUX_INTR_WAIT_FLAGS_FAST) ? 1 : 0;

    if (wflags & ~(unsigned) RTMUX_INTR_WAIT_FLAGS_ALL)
        return EINVAL;

    if (PENDCAN(tls_flags_load(act))) {
        SETKIP_FUNC(act, act->process->canstub);
        return ENOERROR;
    }

    unsigned mark = intr_take_pending(act);

    if (mark) {
        /* Taken by an atomic test-and-clear, paired with the atomic_or of the
         * trap handler's INTR_KIND_THREAD wake: only the call that clears the
         * mark returns with it. Preserves cross-CPU ordering against other
         * paths that read-modify-write act->flags (force_ready KILLSELF set,
         * exec KCALL_ERR_SET set, etc.).
         */
        act->timeout_flags = 0;
        CRITICAL_MARK_THREAD(act);

        /* If the caller asked us to unmask, do it on the fast-path return too —
         * drivers using "for (;;) interrupt_wait(UNMASK|FAST, NULL)" expect the
         * unmask side-effect every time, not just when we block.
         */
        if (unmask_requested) {
            interrupt_unmask_for_thread(act);
        }

        /* The return may still pass through kernel_exit (a reschedule the call
         * left pending), where a kill can land before the thread takes this
         * interrupt: marked as for a wait that ended on it, and cleared by
         * whichever return to the caller's code comes first.
         */
        intr_note_woken(act, mark & RTMUX_FLG_THR_INTR_PROCESS);
        _TRACE_IST_DISPATCH(NULL, act);
        return EOK;
    }

    /* RTMUX_INTR_WAIT_FLAGS_UNMASK: re-unmask attached IRQ levels before
     * blocking, so the next IRQ can arrive. The interrupt_wait UNMASK flag is
     * the driver's threaded-IRQ re-enable point and subsumes a prior explicit
     * __interrupt_unmask call. Must happen AFTER the INTR_PENDING fast-path
     * check above (so a pending bit still wins) and BEFORE the state transition
     * + block below (so a freshly delivered IRQ sees STATE_INTR and uses
     * ready()).
     */
    if (unmask_requested) {
        interrupt_unmask_for_thread(act);
    }

    /* RTMUX_INTR_WAIT_FLAGS_FAST: skip timeout setup entirely. No timeout
     * pointer is consulted, no IMTO probe is done. Standard path retains
     * existing semantics.
     */
    if (!fast) {
        if (kap->timeout) {
            return ENOTSUP;
        }
        if (IMTO(act, STATE_INTR)) {
            return ETIMEDOUT;
        }
    }

    SETKSTATUS(act, 0);
    /* one waker may now end this wait */
    thread_wake_open(act, THREAD_WAIT_INTR);
    act->state = STATE_INTR;
    _TRACE_TH_EMIT_STATE(act, INTR);

    /* A delivery on another hart that saw the IST not waiting marks it pending,
     * fences and looks at its state again (interrupt_ist_claim): fenced the
     * same way between the state store and the pending check below, one of the
     * two sees the other, and the interrupt is not left marked on an IST that
     * sleeps.
     */
    cpu_smp_mb();

    /* The final pending-bit check and the switch away must exclude the
     * same-hart PLIC handler throughout.
     */
    block_interrupt_wait();
    _TRACE_IST_DISPATCH(NULL, act);

    /* The status is already stored. Leave through kernel_exit also when the IST
     * kept the hart: block_current may have put a thread back on the run list
     * with a reschedule request, which only kernel_exit honours.
     */
    return ENOERROR;
}
