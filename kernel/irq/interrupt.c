/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <core/globals.h>
#include <user-slice.h>

/* Interrupt kcalls. intr_attach_slock serializes every non-interrupt access:
 * each kcall holds it from looking up or linking an entry until it is done with
 * it. The trap handler walks the level queues without it (release-published
 * links, intrevent_flush before free; see kernel/irq/core.c).
 */

/* EINVAL for unknown flags, else whether act may attach to intr (EPERM). */
static int interrupt_attach_authorized(thread_t *act,
                                       uint32_t intr,
                                       uint32_t flags)
{
    if (flags & ~(uint32_t) RTMUX_INTR_FLAGS_ALL)
        return EINVAL;
    if (intr < RTMUX_INTR_CLASS_SYNTHETIC || intr > RTMUX_HOOK_LAST)
        return (act->flags & RTMUX_FLG_THR_IOPRIV) ? EOK : EPERM;

    /* Synthetic interrupts require IRQ capability; loading children hold every
     * cap transiently, so exclude that window.
     */
    if (act->process->flags & RTMUX_FLG_PROC_LOADING)
        return EPERM;

    return (act->process->priv_caps & RTMUX_PRIV_CAP_IRQ) ? EOK : EPERM;
}

/* Map a kcall's vector to a level. A synthetic hook maps below the -1 error
 * slot and takes only kernel callbacks, so it is EINVAL here.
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

/* The body both attach kcalls share: build the entry unlocked, then under
 * intr_attach_slock publish it, pin the PLIC source to this hart and (unless
 * NO_UNMASK) drop every mask in one step, so a sibling cannot detach and
 * reattach or mask in between. event is NULL for an IST.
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

    /* Keep a fixed delivery CPU supplied by the controller; otherwise claim the
     * attaching CPU. Publish the owner before unmasking the source.
     */
    cpu = itp->owner_hart != 0xff ? itp->owner_hart : get_cpunum();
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

/* #55 interrupt_attach_thread: attach the caller as the vector's IST. */
int kdecl
ksys_interrupt_attach_thread(thread_t *act,
                             struct kcall_args_interrupt_attach_thread *kap)
{
    unsigned cpu;
    int level, id, err;

    if ((err = interrupt_attach_authorized(act, kap->intr, kap->flags)) != EOK)
        return err;
    if ((level = interrupt_kcall_level(act, kap->intr)) == -1)
        return ENOERROR;

    id = interrupt_attach_kcall(act, (unsigned) level, NULL, kap->flags, &cpu);
    if (id >= 0) {
        /* Set the return value before set_runmask() can move the IST. */
        SETKSTATUS(act, id);

        /* Pin the IST to the owner hart after the source is live: set_runmask()
         * may move act off this CPU, and ready_default routes a ready(IST) from
         * any hart onto the owner hart's queue.
         */
        (void) set_runmask(act, 1U << cpu);
    }
    return ENOERROR;
}


/* #56 __interrupt_attach_event: the trap handler delivers a copy of *event
 * inline through sigevent_deliver_inline(). Only SIGEV_NOTIFICATION,
 * SIGEV_UNBLOCK and SIGEV_NONE are accepted; the trap side would drop any other
 * kind (SIGEV_THREAD cannot create a thread in trap context). The caller's
 * runmask is left alone: the receiver is an independent thread.
 */
int kdecl
ksys_interrupt_attach_event(thread_t *act,
                            struct kcall_args_interrupt_attach_event *kap)
{
    struct sigevent event;
    unsigned cpu;
    int level, id, status;

    if ((status = interrupt_attach_authorized(act, kap->intr, kap->flags)))
        return status;
    if (!kap->event)
        return EINVAL;
    if (user_slice_get(act, &event, kap->event, sizeof(event)))
        return EFAULT;
    if (!sigevent_inline_ok(&event) || sigevent_register_check(&event) != EOK)
        return EINVAL;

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

    /* Only an entry on the caller's own list is detached, looked up and claimed
     * in one step under its vec_slock. An occupied slot not on the list is
     * EPERM and is not read (it may be mid-release); that includes an id whose
     * attach has not linked it yet (the attach links last).
     */
    if (interrupt_detach_entry(act->process, (unsigned) kap->id) == EOK)
        return EOK;
    return vector_lookup(&interrupt_vector, (unsigned) kap->id) ? EPERM : ESRCH;
}


/* Find the attachment a mask or unmask kcall names (NULL for none: only the
 * level count changes). A named one must be the caller's and on this level,
 * since a TRK_MSK detach undoes its count on its own level. The caller holds
 * intr_attach_slock.
 *
 * Return value: EOK, EPERM or EINVAL.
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


/* Body of #59/#60; the status is the level's new mask count. */
static int interrupt_mask_kcall(thread_t *act,
                                uint32_t intr,
                                uint32_t id,
                                bool unmask)
{
    interrupt_t *itp;
    int err;
    int level;

    if (!(act->flags & RTMUX_FLG_THR_IOPRIV))
        return EPERM;

    if ((level = interrupt_kcall_level(act, intr)) == -1)
        return ENOERROR;

    kspinlock_lock(&intr_attach_slock);
    if ((err = interrupt_mask_target(act, id, (unsigned) level, &itp))) {
        kspinlock_unlock(&intr_attach_slock);
        return err;
    }
    if (!unmask) {
        int count = interrupt_mask((unsigned) level, itp);

        kspinlock_unlock(&intr_attach_slock);
        /* Only now release a held dispatch: the count was read inside it. */
        inject_irq_mask_seen(act->process);
        SETKSTATUS(act, count);
        return ENOERROR;
    }

    /* Refuse a level-only unmask with no attachment: it would enable a source
     * no handler takes. The queue changes only under intr_attach_slock.
     */
    if (!itp && !interrupt_level[level].queue) {
        kspinlock_unlock(&intr_attach_slock);
        return EINVAL;
    }
    err = interrupt_unmask((unsigned) level, itp);
    kspinlock_unlock(&intr_attach_slock);
    SETKSTATUS(act, err);
    return ENOERROR;
}


int kdecl ksys_interrupt_mask(thread_t *act,
                              struct kcall_args_interrupt_mask *kap)
{
    return interrupt_mask_kcall(act, kap->intr, kap->id, false);
}


int kdecl ksys_interrupt_unmask(thread_t *act,
                                struct kcall_args_interrupt_unmask *kap)
{
    return interrupt_mask_kcall(act, kap->intr, kap->id, true);
}


/* Unmask every level where act is the IST (RTMUX_INTR_WAIT_FLAGS_UNMASK). The
 * PLIC unmask callback completes the claim plic_record_claim deferred.
 */
static void interrupt_unmask_for_thread(thread_t *act)
{
    unsigned i;

    /* intr_attach_slock keeps the vector array and entry alive; it is retaken
     * per slot so each interrupts-off window stays one slot long.
     */
    for (i = 0;; i++) {
        interrupt_t *itp;

        kspinlock_lock(&intr_attach_slock);
        if (i >= interrupt_vector.nentries) {
            kspinlock_unlock(&intr_attach_slock);
            break;
        }
        itp = vector_lookup(&interrupt_vector, i);
        if (itp && itp->thread == act && itp->kind == INTR_KIND_THREAD)
            (void) interrupt_unmask(itp->level, itp);
        kspinlock_unlock(&intr_attach_slock);
    }
}

/* #58 interrupt_wait: return at once on a pending mark, else block in
 * STATE_INTR with the pending bit checked again after the state store.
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
        /* Atomic test-and-clear, paired with the wake's atomic_or: only the
         * call that clears the mark returns with it.
         */
        act->timeout_flags = 0;
        CRITICAL_MARK_THREAD(act);

        /* Unmask on the fast path too: UNMASK loops expect it every time. */
        if (unmask_requested)
            interrupt_unmask_for_thread(act);

        /* A kill may land in kernel_exit before the thread takes this
         * interrupt: mark it woken, cleared by the next return to user code.
         */
        intr_note_woken(act, mark & RTMUX_FLG_THR_INTR_PROCESS);
        _TRACE_IST_DISPATCH(NULL, act);
        return EOK;
    }

    /* After the pending check (a pending bit wins) and before STATE_INTR (so a
     * freshly delivered IRQ is claimed through ready()).
     */
    if (unmask_requested)
        interrupt_unmask_for_thread(act);

    /* FAST skips the timeout and IMTO checks. */
    if (!fast) {
        if (kap->timeout)
            return ENOTSUP;
        if (IMTO(act, STATE_INTR))
            return ETIMEDOUT;
    }

    SETKSTATUS(act, 0);
    /* one waker may now end this wait */
    thread_wake_open(act, THREAD_WAIT_INTR);
    act->state = STATE_INTR;
    _TRACE_TH_EMIT_STATE(act, INTR);

    /* Pairs with the mark-then-fence in interrupt_ist_claim: one of the two
     * sees the other, so no mark is left on a sleeping IST.
     */
    cpu_smp_mb();

    /* The final pending-bit check and the switch away must exclude the
     * same-hart PLIC handler throughout.
     */
    block_interrupt_wait();
    _TRACE_IST_DISPATCH(NULL, act);

    /* Leave through kernel_exit even when the IST kept the hart: only it
     * honours a reschedule block_current may have requested.
     */
    return ENOERROR;
}
