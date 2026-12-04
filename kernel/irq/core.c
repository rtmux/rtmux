/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <core/globals.h>
#include <trace/events.h>

/* Translate a public interrupt vector to an internal interrupt level.
 *
 * Handles synthetic hook vectors directly, otherwise walks the intrinfo tables
 * to map the vector to a level, following cascade controllers and rejecting
 * disallowed levels. Parameters:
 *   act    : active thread to receive an errno on failure (may be NULL)
 *   vector : public interrupt vector number
 * Return value: the internal level, or -1 on error.
 */
int rdecl get_interrupt_level(thread_t *act, unsigned vector)
{
    unsigned level;
    int cascade;
    unsigned i;
    unsigned hops = 0;
    struct intrinfo_entry *iip;

    if (vector >= RTMUX_INTR_CLASS_SYNTHETIC && vector <= RTMUX_HOOK_LAST) {
        /* A valid hook routine */
        return HOOK_TO_LEVEL(vector);
    }
    for (;;) {
        iip = intrinfoptr;
        level = 0;
        i = 0;
        for (;;) {
            if (i >= intrinfo_num) {
                /* out of range number */
                if (act)
                    kcall_err(act, EINVAL);
                return -1;
            }
            if (vector >= iip->vector_base &&
                vector < (iip->vector_base + iip->num_vectors))
                break;
            level += iip->num_vectors;
            ++i;
            ++iip;
        }
        level += vector - iip->vector_base;
        cascade = interrupt_level[level].cascade_level;
        if (cascade < 0) {
            if ((interrupt_level[level].config & INTR_CONFIG_FLAG_DISALLOWED) &&
                pcpu_array[0].pc_alive) {
                if (act)
                    kcall_err(act, EINVAL);
                return -1;
            }
            return (int) level;
        }

        /* Guy wanted a cascaded interrupt level. Give him the first one of the
         * secondary controller instead. A cascade chain cannot visit more
         * controllers than exist, so more hops than that means the platform
         * table has a cycle.
         */
        if (++hops > intrinfo_num) {
            if (act)
                kcall_err(act, EINVAL);
            return -1;
        }
        vector = interrupt_level[cascade].info->vector_base;
    }
}

/* No-op interrupt handler used for pre-attached levels. Parameters:
 *   dummy : unused handler area
 *   id    : unused interrupt id
 * Return value: always NULL.
 */
static const struct sigevent *dummy_handler(void *dummy, int id)
{
    return NULL;
}

/* The plus two is because we have to leave the "-1" slot open for error
 * reporting.
 */
#define NUM_HOOK_RTNS ((RTMUX_HOOK_LAST + 2) & ~RTMUX_INTR_CLASS_SYNTHETIC)

/* Build the interrupt-level table at boot.
 *
 * Allocates interrupt_level[] (with leading slots reserved for synthetic
 * hooks), initializes each level from its intrinfo entry, wires up the cascade
 * controllers, and pre-attaches the dummy handler to any level flagged
 * PREATTACH.
 */
void rdecl interrupt_init()
{
    unsigned i;
    struct intrinfo_entry *iip;
    unsigned short level_base;
    unsigned num_external_levels;
    intr_level_t *ilp;

    num_external_levels = 0;
    iip = intrinfoptr;
    for (i = 0; i < intrinfo_num; ++i, ++iip) {
        num_external_levels += iip->num_vectors;
    }
    interrupt_level = _scalloc((num_external_levels + NUM_HOOK_RTNS) *
                               sizeof(*interrupt_level));
    interrupt_level += NUM_HOOK_RTNS; /* Point at first external level */

    /* Set the mask count of all interrupt levels to one, point at appropriate
     * info entry.
     */
    level_base = 0;
    iip = intrinfoptr;
    for (i = 0; i < num_external_levels; ++i) {
        if (i >= (level_base + iip->num_vectors)) {
            level_base = (unsigned short) (level_base + iip->num_vectors);
            ++iip;
        }
        ilp = &interrupt_level[i];
        ilp->info = iip;
        ilp->cascade_level = -1;
        ilp->level_base = level_base;
        ilp->mask_count = 1;
        ilp->config =
            (unsigned short) (iip->config ? iip->config(_syspage_ptr, iip,
                                                        (int) (i - level_base))
                                          : 0);
    }
    /* Generate the interrupt handlers */
    cpu_interrupt_init(num_external_levels);

    /* Initialize the cascaded entries */
    level_base = 0;
    iip = intrinfoptr;
    for (i = 0; i < intrinfo_num; ++i, ++iip) {
        int level = get_interrupt_level(NULL, iip->cascade_vector);

        if (level != -1) {
            ilp = &interrupt_level[level];
            ilp->cascade_level = (signed short) level_base;
            (void) ilp->info->unmask(_syspage_ptr,
                                     (int) (level - ilp->level_base));
            ilp->mask_count = 0;
        }
        level_base = (unsigned short) (level_base + iip->num_vectors);
    }
    for (i = 0; i < num_external_levels; ++i) {
        if (interrupt_level[i].config & INTR_CONFIG_FLAG_PREATTACH) {
            (void) interrupt_attach(i, dummy_handler, NULL, 0);
        }
    }
}

/* Admit a new attachment to a level and find where it links in.
 *
 * Walks the level queue once, counting the attachments and noting an exclusive
 * one. An attachment that asks for RTMUX_INTR_FLAGS_EXCLUSIVE needs a level
 * with no other occupant, and no attachment joins a level that already holds an
 * exclusive one; either conflict is EBUSY. The placeholder a PREATTACH level
 * carries from boot is no occupant, though it counts toward the limit of
 * INTR_LEVEL_ATTACH_MAX entries per level (EAGAIN). Callers hold
 * intr_attach_slock, or run single-hart at boot. Parameters:
 *   ilp    : level being attached to
 *   flags  : RTMUX_INTR_FLAGS_* of the new attachment
 *   ownerp : receives the link to publish at (head, or tail with FLAGS_END)
 * Return value: EOK, EBUSY or EAGAIN.
 */
static int interrupt_level_admit(intr_level_t *ilp,
                                 unsigned flags,
                                 interrupt_t ***ownerp)
{
    interrupt_t **owner = &ilp->queue;
    interrupt_t *itp;
    unsigned count = 0;
    unsigned occupants = 0;

    while ((itp = *owner)) {
        if (itp->flags & RTMUX_INTR_FLAGS_EXCLUSIVE)
            return EBUSY;
        if (itp->handler != dummy_handler)
            ++occupants;
        ++count;
        owner = &itp->next;
    }
    if (occupants && (flags & RTMUX_INTR_FLAGS_EXCLUSIVE))
        return EBUSY;
    if (count >= INTR_LEVEL_ATTACH_MAX)
        return EAGAIN;
    *ownerp = (flags & RTMUX_INTR_FLAGS_END) ? owner : &ilp->queue;
    return EOK;
}

/* Link a fully built attachment into its level queue.
 *
 * The trap handler walks the queue with no lock and reaches the new entry
 * through the pointer stored here, an address dependency, so a release store of
 * that pointer is all it needs to see every field set. Parameters:
 *   owner : link to store the entry at (from interrupt_level_admit)
 *   itp   : the new attachment
 */
static void interrupt_level_publish(interrupt_t **owner, interrupt_t *itp)
{
    itp->next = *owner;
    __atomic_store_n(owner, itp, __ATOMIC_RELEASE);
}

/* Build a new attachment for a level, ready for interrupt_attach_commit().
 *
 * Does every allocation an attachment needs, so the commit under
 * intr_attach_slock allocates nothing (a full interrupt_vector is grown with
 * the lock dropped). Three kinds, recorded in itp->kind for the trap handler:
 *   kernel callback (handler): kernel-internal ISR (clock_handler, trace);
 *   no callback, no event: IST model, the calling thread is woken from
 *                          interrupt_wait() when the interrupt fires;
 *   event: the trap handler delivers a copy of "*event" inline through
 *          sigevent_deliver_inline(), with no softirq or workqueue handoff.
 *          The caller has rejected every kind but SIGEV_NONE,
 *          SIGEV_NOTIFICATION and SIGEV_UNBLOCK, which the trap path delivers.
 * The calling thread's process owns the attachment (cleanup on exit). Takes no
 * lock. Parameters:
 *   level   : internal interrupt level
 *   handler : kernel callback, or NULL
 *   area    : callback argument
 *   event   : sigevent to deliver (copied), or NULL
 *   flags   : RTMUX_INTR_FLAGS_*
 * Return value: the attachment, or NULL with the errno set on the caller.
 */
interrupt_t *rdecl
interrupt_attach_prepare(unsigned level,
                         const struct sigevent *(*handler)(void *area, int id),
                         void *area,
                         const struct sigevent *event,
                         unsigned flags)
{
    interrupt_t *itp;
    thread_t *act = get_active_thread(get_cpunum());

    if (!(itp = object_alloc(act->process, &interrupt_souls))) {
        kcall_err(act, EAGAIN);
        return NULL;
    }

    itp->thread = act;
    itp->level = level;
    itp->handler = handler;
    itp->area = area;
    itp->flags = flags;
    itp->nresv = 0;
    if (event) {
        itp->kind = INTR_KIND_EVENT;
        itp->event = *event;

        /* Reserve one notification soul so SIGEV_NOTIFICATION delivery from the
         * trap handler is allocation-free (§15). Only this event kind queues a
         * notification; SIGEV_UNBLOCK does not. Fail the attach rather than
         * risk a dropped wakeup under memory pressure later.
         */
        if (SIGEV_GET_TYPE(event) == SIGEV_NOTIFICATION) {
            if (!object_reserve(&notification_souls)) {
                object_free(act->process, &interrupt_souls, itp);
                kcall_err(act, EAGAIN);
                return NULL;
            }
            itp->nresv = 1;
        }
    } else {
        /* "event" is zeroed so the trap handler can ignore it for THREAD and
         * HANDLER attachments.
         */
        itp->kind = handler ? INTR_KIND_HANDLER : INTR_KIND_THREAD;
        memset(&itp->event, 0, sizeof(itp->event));
    }

    /* Per-hart pinning: initialized to "no owner" here; the kcall path
     * (interrupt_attach_kcall) records the owning hart after the commit but
     * before it performs the explicit unmask.
     */
    itp->owner_hart = 0xFF;
    cpu_intr_attach(itp, act);
    return itp;
}

/* Check whether a level would admit a new attachment now.
 *
 * The kcalls call this before interrupt_attach_prepare(), so a conflict reports
 * EBUSY even when the allocation would fail; interrupt_attach_commit() checks
 * again under the lock, which is the check that counts. Parameters:
 *   level : internal interrupt level
 *   flags : RTMUX_INTR_FLAGS_* of the new attachment
 * Return value: EOK, EBUSY or EAGAIN.
 */
int rdecl interrupt_attach_check(unsigned level, unsigned flags)
{
    interrupt_t **owner;
    int err;

    kspinlock_lock(&intr_attach_slock);
    err = interrupt_level_admit(&interrupt_level[level], flags, &owner);
    kspinlock_unlock(&intr_attach_slock);
    return err;
}

/* Free an attachment that interrupt_attach_prepare() built but that was never
 * published (or whose commit failed). Takes no lock. Parameters:
 *   itp : the unpublished attachment
 */
void rdecl interrupt_attach_discard(interrupt_t *itp)
{
    if (itp->nresv)
        object_unreserve(&notification_souls);
    object_free(itp->thread->process, &interrupt_souls, itp);
}

/* Admit and publish a prepared attachment.
 *
 * Applies the exclusive and attach-limit checks (interrupt_level_admit), takes
 * an interrupt_vector id and links the entry into its level queue. The caller
 * holds intr_attach_slock across this call and every later use of the entry, or
 * runs single-hart at boot. On failure nothing is published and the caller
 * frees the entry with interrupt_attach_discard() after dropping the lock.
 * Should interrupt_vector be full, the lock is dropped while it grows
 * (vector_grow) and the checks are made again, so the caller relies on nothing
 * it read under the lock before this call. Parameters:
 *   itp : attachment from interrupt_attach_prepare()
 * Return value: the attachment id, or -1 with the errno set on the caller.
 */
int rdecl interrupt_attach_commit(interrupt_t *itp)
{
    interrupt_t **owner;
    thread_t *act = itp->thread;
    kspinlock_t *lock = pcpu_array[0].pc_alive ? &intr_attach_slock : NULL;
    int id;
    int err;

    for (;;) {
        err = interrupt_level_admit(&interrupt_level[itp->level], itp->flags,
                                    &owner);
        if (err != EOK) {
            kcall_err(act, err);
            return -1;
        }
        if ((id = vector_add(&interrupt_vector, itp, 0)) != -1)
            break;
        if (lock)
            kspinlock_unlock(lock);
        err = vector_grow(&interrupt_vector, 0, lock);
        if (lock)
            kspinlock_lock(lock);
        if (err) {
            kcall_err(act, EAGAIN);
            return -1;
        }
    }
    itp->id = id;
    PROC_FLG_SET(act->process, RTMUX_FLG_PROC_CHECK_INTR);
    interrupt_level_publish(owner, itp);

    /* Last, once the entry is on its level queue: a detach or teardown may
     * claim it as soon as it is on the owner's list (kernel/irq/owner.c).
     */
    interrupt_proc_link(act->process, itp);
    return id;
}

/* interrupt_attach — attach a kernel handler to an interrupt level at boot.
 *
 * For the boot callers (interrupt_init's PREATTACH levels, clock_init); the
 * kcalls use prepare, commit and discard themselves. Once the boot hart is
 * alive the commit and the first-attachment test run under intr_attach_slock,
 * so a caller that is not the only hart cannot race a kcall attach or detach;
 * before then no lock is taken (its unlock would enable interrupts). Unmasks
 * the level on its first attachment unless RTMUX_INTR_FLAGS_NO_UNMASK is set.
 * Parameters:
 *   level   : internal interrupt level
 *   handler : kernel callback
 *   area    : callback argument
 *   flags   : RTMUX_INTR_FLAGS_*
 * Return value: the attachment id, or -1 on error.
 */
int rdecl interrupt_attach(unsigned level,
                           const struct sigevent *(*handler)(void *area,
                                                             int id),
                           void *area,
                           unsigned flags)
{
    interrupt_t *itp;
    int locked = pcpu_array[0].pc_alive;
    int first;
    int id;

    if (!(itp = interrupt_attach_prepare(level, handler, area, NULL, flags)))
        return -1;
    if (locked)
        kspinlock_lock(&intr_attach_slock);
    id = interrupt_attach_commit(itp);
    first = interrupt_level[level].queue == itp && !itp->next;
    if (id != -1 && first && handler && !(flags & RTMUX_INTR_FLAGS_NO_UNMASK))
        (void) interrupt_unmask_count(level, NULL, UINT_MAX);
    if (locked)
        kspinlock_unlock(&intr_attach_slock);
    if (id == -1) {
        interrupt_attach_discard(itp);
        return -1;
    }
    return id;
}

static inline int interrupt_mask_locked(unsigned level, interrupt_t *itp);

/* Unlink an attachment from interrupt_vector and its level queue.
 *
 * Masks the level (and clears any per-hart PLIC owner) if it was the last
 * attachment, otherwise undoes the masks a TRK_MSK attachment still holds, then
 * unlinks the entry. The caller holds intr_attach_slock, so no other attach,
 * detach, lookup or vector walk sees the entry once this returns; the trap
 * handler still may, until interrupt_reap() has flushed it. Parameters:
 *   itp : the attachment, already claimed off its owner's list
 */
void rdecl interrupt_unlink_locked(interrupt_t *itp)
{
    bool last = false;

    /* Remove the entry from the interrupt vector. */
    if (vector_rem(&interrupt_vector, (unsigned) itp->id) != itp)
        crash();

    /* If no more handlers, disable the interrupt. It should be done before
     * removing the itp from the interrupt table
     */
    if (!interrupt_level[itp->level].queue->next &&
        (interrupt_level[itp->level].queue == itp)) {
#ifdef CONFIG_INSTRUMENTATION
        if (HOOK_TO_LEVEL(RTMUX_HOOK_TRACE) == itp->level) {
            /* If a tracelogger daemon was attached and was not logging in
             * ringmode, then stop tracing.
             */
            if (!trace_masks.ring_mode) {
                trace_masks.main_flags = 0;
            }
        }
#endif

        /* Mask, reset the count and unlink in one intr_slock section, the one
         * interrupt_mask_claim reads the queue and counts its mask in: a claim
         * then sees either the entry and the count it masks, or the empty queue
         * with the level masked once, and holds its mask back.
         */
        interrupt_lock(&intr_slock);
        (void) interrupt_mask_locked(itp->level, NULL);
        interrupt_level[itp->level].mask_count = 1;
        itp->mask_count = 0;
        LINK1_REM(interrupt_level[itp->level].queue, itp, interrupt_t);
        intrspin_release(&intr_slock);
        interrupt_enable_unnested();
        last = true;
        /* Per-hart pinning: drop the recorded owner so a subsequent re-attach
         * of this PLIC source starts from a clean slate. Weak-linked: on
         * non-PLIC arches the symbol is absent and the call is skipped.
         */
        {
            extern __attribute__((weak)) void plic_clear_owner_hart(int irq);
            if (plic_clear_owner_hart) {
                int irq = (int) itp->level -
                          (int) interrupt_level[itp->level].level_base;
                plic_clear_owner_hart(irq);
            }
        }
    } else if (itp->flags & RTMUX_INTR_FLAGS_TRK_MSK) {
        /* If we've been keeping track of how many times an attach point has
         * masked a level, undo those masks now, in one step: the count has no
         * cap and the lock keeps interrupts off.
         */
        (void) interrupt_unmask_count(itp->level, itp, itp->mask_count);
    }

    /* Remove interrupt handler from the interrupt table. NOTE: We're assuming
     * that LINK1_REM is unlinking atomicly
     */
    if (!last)
        LINK1_REM(interrupt_level[itp->level].queue, itp, interrupt_t);
}

/* Free an attachment that interrupt_unlink_locked() took out, once an
 * intrevent_flush() after the unlink has waited out the handlers that could
 * still hold it. Called without intr_attach_slock: the entry is reachable by no
 * one else. Parameters:
 *   prp : owning process (used to bill the freed object)
 *   itp : the unlinked, flushed attachment
 */
void rdecl interrupt_free(process_t *prp, interrupt_t *itp)
{
    /* Release the notification-soul reservation this source took at attach. */
    if (itp->nresv)
        object_unreserve(&notification_souls);

    /* Release the interrupt entry. If no handler we also release "area" which
     * points to a kernel allocated sigevent
     */
    if (!itp->handler) {
        _sfree(itp->area, sizeof(struct sigevent));
    }
    object_free(prp, &interrupt_souls, itp);
}

/* Free an attachment that interrupt_unlink_locked() took out: wait for
 * in-flight interrupt handlers that may still hold the entry, then free it.
 * Called without intr_attach_slock, as intrevent_flush() briefly enables
 * interrupts. Parameters:
 *   prp : owning process (used to bill the freed object)
 *   itp : the unlinked attachment
 */
void rdecl interrupt_reap(process_t *prp, interrupt_t *itp)
{
    intrevent_flush();
    interrupt_free(prp, itp);
}

/* Pick the thread a dying thread's RTMUX_INTR_FLAGS_PROCESS attachment passes
 * to: the first thread of prp that thread_heir_ok() takes, the rule every exit
 * hand-over applies. prp->valid_thp is not used: it can be NULL while threads
 * are starting, or a thread exiting at the same time that has already walked
 * past the slot. The caller holds intr_attach_slock and prp->vec_slock
 * (interrupt_detach_owned). Parameters:
 *   prp   : the process
 *   dying : the thread giving the attachment up
 * Return value: the heir, or NULL when no thread can take it.
 */
thread_t *rdecl interrupt_heir_locked(process_t *prp, thread_t *dying)
{
    for (unsigned i = 0; i < prp->threads.nentries; ++i) {
        thread_t *thp;

        /* VECP2 leaves the tagged slot in thp and returns it untagged. */
        if (!(thp = VECP2(thp, &prp->threads, i)) || thp == dying)
            continue;
        if (thread_heir_ok(thp, dying))
            return thp;
        inject_irq_heir_passed(prp);
    }
    return NULL;
}

/* Claim the wait of an IST that waits in interrupt_wait, or else mark it
 * pending for its next wait.
 *
 * A remote force_ready may be ending the wait: the loser keeps the interrupt
 * pending. If the IST has moved on to a new wait meanwhile, claim that one, or
 * it could sleep with the interrupt pending. The mark is followed by a fence
 * and a second look: an IST on another hart (one an exit handed the attachment
 * to is not pinned to this one) may have entered its wait after the first look
 * and checked for the mark before it was set; interrupt_wait fences its state
 * store before that check, so one of the two sees the other. An IST seen
 * waiting then has the mark taken back and its wait claimed, unless it took the
 * mark itself. Parameters:
 *   target  : the IST
 *   here    : the thread active on this hart, which is never claimed
 *   process : the interrupt came through a process-wide attachment, which the
 *             mark or the claim records for target's exit
 * Return value: true when the wait was claimed; the caller readies target.
 */
static bool interrupt_ist_claim(thread_t *target,
                                const thread_t *here,
                                bool process)
{
    bool marked = false;

    for (;;) {
        uint32_t wait_seq = thread_wake_seq(target);

        if (target == here ||
            __atomic_load_n(&target->state, __ATOMIC_ACQUIRE) != STATE_INTR) {
            if (marked)
                return false;

            /* Not for the thread this delivery interrupted: it cannot wait
             * while the hold keeps its hart.
             */
            if (target != here) {
                inject_irq_mark_stall(target);
                inject_take_race(target, TAKE_RACE_MARK);
            }
            intr_mark_pending(target, process);
            marked = true;
            cpu_smp_mb();
            continue;
        }
        if (marked) {
            unsigned had;

            inject_take_race(target, TAKE_RACE_TAKE_BACK);
            had = intr_take_pending(target);
            if (!had)
                return false; /* the IST took the mark */

            /* The mark's bits say what it holds now: this delivery's, with any
             * other that joined it, or a later one's alone when the IST took
             * this delivery's meanwhile.
             */
            process = had & RTMUX_FLG_THR_INTR_PROCESS;
            inject_take_race(target, TAKE_RACE_TOOK_BACK);
        }
        marked = false;
        if (thread_wake_claim_blocked(target, wait_seq, STATE_INTR,
                                      THREAD_WAIT_INTR)) {
            intr_note_woken(target, process);
            return true;
        }
        if (thread_wake_seq(target) == wait_seq) {
            uint32_t seq;

            /* Another waker holds the wait seen, or has ended it and the IST
             * may be in its next with the same count (the count moves at the
             * wake, not as a wait opens): mark, fence, and look again only at a
             * wait open now, which is claimed with the mark taken back. One
             * still held by its waker (which may be the code this delivery
             * interrupted) is readied by it, and the IST finds the mark at its
             * next wait; one the IST opens after the fence sees the mark.
             */
            inject_take_race(target, TAKE_RACE_LOST);
            intr_mark_pending(target, process);
            marked = true;
            cpu_smp_mb();
            seq = thread_wake_seq(target);
            if (__atomic_load_n(&target->wake_token, __ATOMIC_ACQUIRE) !=
                thread_wake_token(seq, THREAD_WAIT_INTR))
                return false;
        }
    }
}

/* Deliver one interrupt to an IST: wake it if it waits in interrupt_wait, or
 * else mark it pending for its next wait (interrupt_ist_claim). Callable from
 * trap context (the PLIC dispatch) and from a kernel call holding no spinlock.
 * Parameters:
 *   target  : the IST
 *   here    : the thread active on this hart, which is never woken
 *   process : the interrupt came through a process-wide attachment
 */
void rdecl interrupt_ist_wake(thread_t *target,
                              const thread_t *here,
                              bool process)
{
    if (interrupt_ist_claim(target, here, process))
        ready(target);
}

/* Pass to the thread that now holds moved an interrupt the dispatch left
 * pending on dying.
 *
 * interrupt_detach_owned moved process-wide attachments of dying, moved among
 * them, to heir. A dispatch on another hart that loaded dying as the
 * attachment's thread before the move marks dying pending after it, and the
 * interrupt would be lost with dying: the level stays masked with the claim
 * taken, and heir never wakes. The caller's flush after the move has waited out
 * every such dispatch; then a pending interrupt on dying, whether from it or
 * from one dying never waited for, and one whose wake dying never took to user
 * mode (RTMUX_ITF_INTR_WOKEN: a kill landed between the wake and the return),
 * is taken off dying. Only one of a process-wide attachment is passed on: one
 * of an attachment of dying's own ends with that attachment. Interrupts are not
 * counted, so a wake not taken and a mark are delivered once, to the thread
 * that holds moved now (or, if moved is gone, another process-wide IST
 * attachment heir still holds). The thread is found, and its wait claimed or
 * the interrupt marked on it, under the locks a further hand-over takes: if
 * that thread is exiting too, its own replay, which follows its hand-over,
 * passes the mark on again. The thread is pinned first, and a claimed one is
 * readied once the locks are dropped. heir is only compared, never read. An id
 * is a reusable vector index, so a detach and a process-wide attach that reuse
 * both the soul and the index between the move and this lookup take the
 * interrupt instead. Called with no lock held, after an intrevent_flush that
 * followed the move. Parameters:
 *   prp   : the process
 *   dying : the thread the attachments moved from
 *   heir  : the thread they moved to
 *   moved : one IST attachment that moved, looked up again by address and id
 *   id    : its id
 */
void rdecl interrupt_heir_replay(process_t *prp,
                                 thread_t *dying,
                                 thread_t *heir,
                                 interrupt_t *moved,
                                 int id)
{
    /* An interrupt dying never took to user mode counts too: its wait was
     * claimed, or it took a pending one, and it died before the call returned.
     */
    unsigned pending = intr_take_pending(dying);
    unsigned woken = __atomic_fetch_and(
        &dying->internal_flags, ~RTMUX_ITF_INTR_WOKEN_ALL, __ATOMIC_ACQ_REL);
    interrupt_t *itp, *found = NULL;
    thread_t *to = NULL;
    bool claimed = false;

    if (!(pending & RTMUX_FLG_THR_INTR_PROCESS) &&
        !(woken & RTMUX_ITF_INTR_WOKEN_PROCESS))
        return;

    kspinlock_lock(&intr_attach_slock);
    kspinlock_lock(&prp->vec_slock);
    for (itp = prp->interrupts; itp; itp = INTR_SOUL(itp)->proc_next) {
        if (itp->kind != INTR_KIND_THREAD || !itp->thread)
            continue;
        if (itp == moved && itp->id == id &&
            (itp->flags & RTMUX_INTR_FLAGS_PROCESS)) {
            found = itp;
            break;
        }
        if (!found && itp->thread == heir &&
            (itp->flags & RTMUX_INTR_FLAGS_PROCESS))
            found = itp;
    }
    if (found) {
        to = found->thread;
        if (tthread_pin(to) == EOK) {
            claimed =
                interrupt_ist_claim(to, get_active_thread(get_cpunum()), true);
        } else {
            /* A saturated pin count: no wake, only the mark. */
            intr_mark_pending(to, true);
            to = NULL;
        }
    }
    kspinlock_unlock(&prp->vec_slock);
    kspinlock_unlock(&intr_attach_slock);
    if (to) {
        if (claimed)
            ready(to);
        tthread_unpin(to);
    }
}

#ifdef CONFIG_DEBUG_INJECT
/* Deliver an interrupt of attachment id of prp to its IST, as the dispatch of
 * its source would (INJECT_OP_FIRE_IST). intrevent_flush does not wait for it,
 * so the IST must be kept from exiting meanwhile. The caller holds prp
 * (RCU-sched).
 */
int interrupt_ist_fire(process_t *prp, int id)
{
    interrupt_t *itp;
    thread_t *to = NULL;
    bool process = false;

    kspinlock_lock(&intr_attach_slock);
    kspinlock_lock(&prp->vec_slock);
    for (itp = prp->interrupts; itp; itp = INTR_SOUL(itp)->proc_next) {
        if (itp->kind != INTR_KIND_THREAD || !itp->thread || itp->id != id)
            continue;
        if (tthread_pin(itp->thread) == EOK) {
            to = itp->thread;
            process = itp->flags & RTMUX_INTR_FLAGS_PROCESS;
        }
        break;
    }
    kspinlock_unlock(&prp->vec_slock);
    kspinlock_unlock(&intr_attach_slock);
    if (!to)
        return ESRCH;
    interrupt_ist_wake(to, get_active_thread(get_cpunum()), process);
    tthread_unpin(to);
    return EOK;
}
#endif

/* Snapshot one attachment for _QUERY_INTERRUPT.
 *
 * Finds the attachment at or after index under intr_attach_slock, which keeps
 * the vector, the entry and its thread stable, and copies what procfs reads
 * into a kernel buffer; the caller copies it out after this returns.
 * Parameters:
 *   index     : first interrupt_vector slot to look at
 *   found     : receives the slot found, or NULL to look at index only
 *   snap      : receives the snapshot, or NULL for a presence check; its
 *               event is the registered one of an event attachment, the
 *               kernel-allocated one in "area", or zeroed
 * Return value: the attachment (as a presence token only), or NULL.
 */
void *rdecl interrupt_query_snapshot(unsigned index,
                                     unsigned *found,
                                     struct interrupt_query_entry *snap)
{
    interrupt_t *iep;

    if (snap)
        memset(snap, 0, sizeof(*snap)); /* padding too: it is copied out */
    kspinlock_lock(&intr_attach_slock);
    iep = vector_search(&interrupt_vector, index, found);
    if (iep && snap) {
        intr_level_t *ilp = &interrupt_level[iep->level];

        snap->info.handler = iep->handler;
        snap->info.area = iep->area;
        snap->info.flags = iep->flags;
        snap->info.level = iep->level;
        snap->info.mask_count = iep->mask_count;
        snap->info.id = iep->id;
        snap->info.fire_count = iep->fire_count;
        snap->info.cpu = iep->cpu;
        if (iep->kind == INTR_KIND_EVENT) {
            snap->event = iep->event;
        } else if (!iep->handler && iep->area) {
            snap->event = *(struct sigevent *) iep->area;
        }
        snap->pid = iep->thread->process->pid;
        snap->tid = (int) (iep->thread->tid + 1);
        snap->vector = ilp->info->vector_base + iep->level - ilp->level_base;
    }
    kspinlock_unlock(&intr_attach_slock);
    return iep;
}

/* Take one mask on a level inside an intr_slock section.
 *
 * Increments the level's (and optionally the entry's) mask count, masks the
 * hardware on the 0->1 transition, and broadcasts the mask to other harts when
 * the controller requires it. The caller holds intr_slock. Parameters:
 *   level : internal interrupt level
 *   itp   : entry whose per-attach mask count to bump (may be NULL)
 * Return value: the level's new mask count.
 */
static inline int interrupt_mask_locked(unsigned level, interrupt_t *itp)
{
    intr_level_t *ilp = &interrupt_level[level];

    if (itp) {
        ++itp->mask_count;
    }
    if (ilp->mask_count++ == 0) {
        (void) ilp->info->mask(_syspage_ptr, (int) (level - ilp->level_base));
#if CONFIG_PROCESSORS_MAX > 1
        if (pcpu_array[boot_cpunum].pc_alive &&
            ilp->info->flags & INTR_FLAG_SMP_BROADCAST_MASK) {
            unsigned mycpu = get_cpunum();
            uint64_t online = cpu_online_snapshot();

            for (unsigned cpu = 0; cpu < num_processors; ++cpu) {
                if (cpu != mycpu && cpu_in_mask(online, cpu))
                    SENDIPI(cpu, IPI_INTR_MASK);
            }
        }
#endif
    }
    return ilp->mask_count;
}

/* Record a controller claim, mask its level and read the level queue, all in
 * one intr_slock section: the PLIC dispatch's entry to the level.
 *
 * With the claim recorded (plic_record_claim) under the same section as the
 * mask, no unmask can fall between the two: the unmask that drops this mask is
 * the one that completes this claim. An attachment is published before the
 * intr_slock section that unmasks its level, so the queue read here holds every
 * attachment whose unmask came first, and one whose unmask comes later finds
 * this claim recorded and completes it. Read outside the section, the queue
 * could be the empty one a concurrent attach was about to fill, or an entry a
 * detach and reattach then replaced, and the new attachment would wait on a
 * level this dispatch masked. Parameters:
 *   level : internal interrupt level
 *   irq   : controller claim to record
 * Return value: the level queue head, for the dispatch to walk.
 */
interrupt_t *rdecl interrupt_mask_claim(unsigned level, int irq)
{
    extern __attribute__((weak)) void plic_record_claim(int irq);
    intr_level_t *ilp = &interrupt_level[level];
    interrupt_t *queue;

    /* Debug-inject can hold the claim here, taken from the controller but not
     * yet recorded, while a detach or an attach changes the level queue.
     */
    inject_irq_claim_stall(ilp);
    interrupt_lock(&intr_slock);
    if (plic_record_claim)
        plic_record_claim(irq);
    queue = ilp->queue;

    /* No attachment: the last one was detached after the claim was taken, and
     * the detach left the level masked once. Counting this mask too would leave
     * a NO_UNMASK attachment's first unmask short of the hardware, with the
     * claim still outstanding. The level stays masked, and the unmask that next
     * drops its count to zero completes the claim recorded above.
     */
    if (queue || ilp->mask_count == 0)
        (void) interrupt_mask_locked(level, NULL);

    /* Unnested: the PLIC dispatch masks the level from inside the trap handler.
     */
    intrspin_release(&intr_slock);
    interrupt_enable_unnested();
    return queue;
}

/* Mask an interrupt level; see interrupt_mask_locked(). Parameters:
 *   level : internal interrupt level
 *   itp   : entry whose per-attach mask count to bump (may be NULL)
 * Return value: the level's new mask count.
 */
int rdecl interrupt_mask(unsigned level, interrupt_t *itp)
{
    int new;

    interrupt_lock(&intr_slock);
    new = interrupt_mask_locked(level, itp);
    intrspin_release(&intr_slock);
    interrupt_enable_unnested();
    return new;
}

/* Drop n masks from an interrupt level.
 *
 * Takes up to n off the entry's mask count and n off the level's, unmasks the
 * hardware when the level's count reaches zero, and broadcasts the unmask to
 * other harts when the controller requires it. One call does what n
 * interrupt_unmask() calls would, in one interrupts-off section; n = UINT_MAX
 * unmasks the level outright. Parameters:
 *   level : internal interrupt level
 *   itp   : entry whose per-attach mask count to drop (may be NULL)
 *   n     : number of masks to drop
 * Return value: the level's new mask count.
 */
int rdecl interrupt_unmask_count(unsigned level, interrupt_t *itp, unsigned n)
{
    intr_level_t *ilp;
    int new;
    ilp = &interrupt_level[level];
    /* don't enable/disable interrupts during kernel initialization */
    if (pcpu_array[0].pc_alive) {
        interrupt_lock(&intr_slock);
    }

    if (itp) {
        itp->mask_count -= n < itp->mask_count ? n : itp->mask_count;
    }
    if (ilp->mask_count == 0 || n == 0) {
        /* already unmasked, or nothing to drop */
    } else if (ilp->mask_count > n) {
        ilp->mask_count = (unsigned short) (ilp->mask_count - n);
    } else {
        (void) ilp->info->unmask(_syspage_ptr, (int) (level - ilp->level_base));
#if CONFIG_PROCESSORS_MAX > 1
        if (pcpu_array[boot_cpunum].pc_alive &&
            ilp->info->flags & INTR_FLAG_SMP_BROADCAST_UNMASK) {
            unsigned mycpu = get_cpunum();
            uint64_t online = cpu_online_snapshot();

            for (unsigned cpu = 0; cpu < num_processors; ++cpu) {
                if (cpu != mycpu && cpu_in_mask(online, cpu))
                    SENDIPI(cpu, IPI_INTR_UNMASK);
            }
        }
#endif
        ilp->mask_count = 0;
    }
    new = ilp->mask_count; /* snarf before intrs enabled, avoid races */
    /* don't enable/disable interrupts during kernel initialization */
    if (pcpu_array[0].pc_alive) {
        intrspin_release(&intr_slock);
        interrupt_enable_unnested();
    }
    return new;
}

/* Unmask an interrupt level.
 *
 * Drops one mask from the level (and optionally the entry); see
 * interrupt_unmask_count(). Parameters:
 *   level : internal interrupt level
 *   itp   : entry whose per-attach mask count to drop (may be NULL)
 * Return value: the level's new mask count.
 */
int rdecl interrupt_unmask(unsigned level, interrupt_t *itp)
{
    return interrupt_unmask_count(level, itp, 1);
}
