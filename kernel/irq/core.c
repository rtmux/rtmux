/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <core/globals.h>
#include <trace/events.h>

/* Map a public vector to an internal level, following cascade controllers.
 * Return value: the level, or -1 with EINVAL set on act (when non-NULL).
 */
int rdecl get_interrupt_level(thread_t *act, unsigned vector)
{
    unsigned level;
    int cascade;
    unsigned i;
    unsigned hops = 0;
    struct intrinfo_entry *iip;

    if (vector >= RTMUX_INTR_CLASS_SYNTHETIC && vector <= RTMUX_HOOK_LAST)
        return HOOK_TO_LEVEL(vector);
    for (;;) {
        iip = intrinfoptr;
        level = 0;
        i = 0;
        for (;;) {
            if (i >= intrinfo_num)
                goto bad;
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
                pcpu_array[0].pc_alive)
                goto bad;
            return (int) level;
        }

        /* A cascaded level: use the secondary controller's first vector. More
         * hops than controllers means the platform table has a cycle.
         */
        if (++hops > intrinfo_num)
            goto bad;
        vector = interrupt_level[cascade].info->vector_base;
    }
bad:
    if (act)
        kcall_err(act, EINVAL);
    return -1;
}

/* No-op handler for PREATTACH levels. */
static const struct sigevent *dummy_handler(void *dummy, int id)
{
    return NULL;
}

/* Plus two leaves the "-1" slot open for error reporting. */
#define NUM_HOOK_RTNS ((RTMUX_HOOK_LAST + 2) & ~RTMUX_INTR_CLASS_SYNTHETIC)

/* Build interrupt_level[] at boot; leading slots are the synthetic hooks. */
void rdecl interrupt_init()
{
    unsigned i;
    struct intrinfo_entry *iip;
    unsigned short level_base;
    unsigned num_external_levels;
    intr_level_t *ilp;

    num_external_levels = 0;
    iip = intrinfoptr;
    for (i = 0; i < intrinfo_num; ++i, ++iip)
        num_external_levels += iip->num_vectors;
    interrupt_level = _scalloc((num_external_levels + NUM_HOOK_RTNS) *
                               sizeof(*interrupt_level));
    interrupt_level += NUM_HOOK_RTNS; /* Point at first external level */

    /* Every level starts masked once. */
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
    cpu_interrupt_init(num_external_levels);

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
        if (interrupt_level[i].config & INTR_CONFIG_FLAG_PREATTACH)
            (void) interrupt_attach(i, dummy_handler, NULL, 0);
    }
}

/* Admit a new attachment to a level and find the link it publishes at (head, or
 * tail with FLAGS_END). An EXCLUSIVE attachment needs a level with no other
 * occupant, and nothing joins a level holding an exclusive one (EBUSY). The
 * PREATTACH placeholder is no occupant but counts toward INTR_LEVEL_ATTACH_MAX
 * (EAGAIN). Callers hold intr_attach_slock, or run single-hart at boot.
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

/* Link a built attachment into its level queue. The trap handler walks the
 * queue locklessly through this pointer (an address dependency), so a release
 * store is all it needs to see every field set.
 */
static void interrupt_level_publish(interrupt_t **owner, interrupt_t *itp)
{
    itp->next = *owner;
    __atomic_store_n(owner, itp, __ATOMIC_RELEASE);
}

/* Build an attachment for interrupt_attach_commit(), doing every allocation so
 * the commit under intr_attach_slock allocates nothing. Kinds (itp->kind):
 *   handler: kernel-internal ISR (clock_handler, trace);
 *   thread (no handler, no event): IST woken from interrupt_wait();
 *   event: the trap handler delivers a copy of *event inline through
 *          sigevent_deliver_inline(); the caller allows only SIGEV_NONE,
 *          SIGEV_NOTIFICATION and SIGEV_UNBLOCK.
 * The calling thread's process owns it. Takes no lock.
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

        /* Reserve a notification soul so trap-time delivery is allocation-free
         * (§15); fail the attach rather than drop a wakeup later.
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
        itp->kind = handler ? INTR_KIND_HANDLER : INTR_KIND_THREAD;
        memset(&itp->event, 0, sizeof(itp->event));
    }

    /* No owner hart yet; interrupt_attach_kcall records it before unmasking. */
    itp->owner_hart = 0xFF;
    cpu_intr_attach(itp, act);
    return itp;
}

/* Early admit check, so a conflict reports EBUSY even when the allocation would
 * fail; the check under the lock in interrupt_attach_commit() counts.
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

/* Free a prepared attachment that was never published. Takes no lock. */
void rdecl interrupt_attach_discard(interrupt_t *itp)
{
    if (itp->nresv)
        object_unreserve(&notification_souls);
    object_free(itp->thread->process, &interrupt_souls, itp);
}

/* Admit and publish a prepared attachment. The caller holds intr_attach_slock
 * across this and every later use of the entry, or runs single-hart at boot; on
 * failure nothing is published and the caller discards the entry after
 * unlocking. A full interrupt_vector is grown with the lock dropped and the
 * checks repeated, so the caller may rely on nothing it read before the call.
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

    /* Last: a detach may claim it once it is on the owner's list. */
    interrupt_proc_link(act->process, itp);
    return id;
}

/* Attach a kernel handler at boot (PREATTACH levels, clock_init). Once the boot
 * hart is alive this runs under intr_attach_slock; before then no lock is taken
 * (its unlock would enable interrupts). Unmasks the level on its first
 * attachment unless RTMUX_INTR_FLAGS_NO_UNMASK is set.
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

/* Unlink a claimed attachment from interrupt_vector and its level queue,
 * masking the level if it was the last one, else undoing a TRK_MSK entry's
 * masks. The caller holds intr_attach_slock; the trap handler may still see the
 * entry until interrupt_reap() has flushed it.
 */
void rdecl interrupt_unlink_locked(interrupt_t *itp)
{
    bool last = false;

    if (vector_rem(&interrupt_vector, (unsigned) itp->id) != itp)
        crash();

    /* Last handler: mask before unlinking. */
    if (!interrupt_level[itp->level].queue->next &&
        (interrupt_level[itp->level].queue == itp)) {
        /* Mask, reset the count and unlink in one intr_slock section, the one
         * interrupt_mask_claim reads the queue in: a claim sees either the
         * entry, or the empty queue with the level masked once.
         */
        interrupt_lock(&intr_slock);
        (void) interrupt_mask_locked(itp->level, NULL);
        interrupt_level[itp->level].mask_count = 1;
        itp->mask_count = 0;
        LINK1_REM(interrupt_level[itp->level].queue, itp, interrupt_t);
        intrspin_release(&intr_slock);
        interrupt_enable_unnested();
        last = true;
        /* Drop the per-hart PLIC owner (weak: absent without a PLIC). */
        {
            extern __attribute__((weak)) void plic_clear_owner_hart(int irq);
            if (plic_clear_owner_hart) {
                int irq = (int) itp->level -
                          (int) interrupt_level[itp->level].level_base;
                plic_clear_owner_hart(irq);
            }
        }
    } else if (itp->flags & RTMUX_INTR_FLAGS_TRK_MSK) {
        /* Undo this entry's masks in one step: the count has no cap. */
        (void) interrupt_unmask_count(itp->level, itp, itp->mask_count);
    }

    /* Assumes LINK1_REM unlinks atomically for the lockless trap walk. */
    if (!last)
        LINK1_REM(interrupt_level[itp->level].queue, itp, interrupt_t);
}

/* Free an unlinked attachment once an intrevent_flush() has waited out the
 * handlers that could hold it. Called without intr_attach_slock.
 */
void rdecl interrupt_free(process_t *prp, interrupt_t *itp)
{
    if (itp->nresv)
        object_unreserve(&notification_souls);

    /* With no handler, "area" is a kernel-allocated sigevent. */
    if (!itp->handler)
        _sfree(itp->area, sizeof(struct sigevent));
    object_free(prp, &interrupt_souls, itp);
}

/* Flush in-flight handlers, then free an unlinked attachment. Called without
 * intr_attach_slock, as intrevent_flush() briefly enables interrupts.
 */
void rdecl interrupt_reap(process_t *prp, interrupt_t *itp)
{
    intrevent_flush();
    interrupt_free(prp, itp);
}

/* Pick the heir of a dying thread's RTMUX_INTR_FLAGS_PROCESS attachment: the
 * first thread thread_heir_ok() takes. Not prp->valid_thp: it can be NULL while
 * threads start, or a concurrently exiting thread already past the slot. The
 * caller holds intr_attach_slock and prp->vec_slock.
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

/* Claim the wait of an IST in interrupt_wait, or else mark it pending.
 *
 * A remote force_ready may be ending the wait: the loser keeps the interrupt
 * pending. If the IST moved on to a new wait meanwhile, claim that one, or it
 * could sleep with the interrupt pending. The mark is followed by a fence and a
 * second look: an IST on another hart may have entered its wait after the first
 * look and checked for the mark before it was set; interrupt_wait fences its
 * state store before that check, so one of the two sees the other. An IST seen
 * waiting then has the mark taken back and its wait claimed, unless it took the
 * mark itself. "here" (this hart's thread) is never claimed; "process" says the
 * interrupt came through a process-wide attachment.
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

            /* The mark now holds this delivery's bits with any that joined, or
             * a later one's alone if the IST took this one meanwhile.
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

            /* Another waker holds or ended the wait seen, and the IST may be in
             * its next with the same count (the count moves at the wake): mark,
             * fence, and claim only a wait open now. One still held by its
             * waker is readied by it, and the IST finds the mark at its next
             * wait; one opened after the fence sees the mark.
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

/* Deliver one interrupt to an IST (see interrupt_ist_claim). Callable from trap
 * context and from a kernel call holding no spinlock.
 */
void rdecl interrupt_ist_wake(thread_t *target,
                              const thread_t *here,
                              bool process)
{
    if (interrupt_ist_claim(target, here, process))
        ready(target);
}

/* Pass an interrupt left pending on dying to the thread now holding moved.
 *
 * interrupt_detach_owned moved dying's process-wide attachments (moved among
 * them) to heir. A dispatch on another hart that loaded dying as the thread
 * before the move marks dying pending after it, and the interrupt would be lost
 * with dying (level masked, claim taken, heir never woken). After the caller's
 * flush has waited out such dispatches, a pending mark on dying, or a wake it
 * never took to user mode (RTMUX_ITF_INTR_WOKEN: a kill between the wake and
 * the return), is taken off dying; only a process-wide one is passed on.
 * Interrupts are not counted, so it is delivered once, to the holder of moved
 * (or, if moved is gone, another process-wide IST attachment of heir). The
 * thread is found and claimed or marked under the locks a further hand-over
 * takes, so an exiting holder's own replay passes the mark on again. heir is
 * only compared, never read. An id is a reusable vector index, so a detach and
 * attach reusing both soul and index meanwhile take the interrupt instead.
 * Called with no lock held, after an intrevent_flush that followed the move.
 */
void rdecl interrupt_heir_replay(process_t *prp,
                                 thread_t *dying,
                                 thread_t *heir,
                                 interrupt_t *moved,
                                 int id)
{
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
/* INJECT_OP_FIRE_IST: deliver attachment id's interrupt as its dispatch would.
 * intrevent_flush does not wait for this, so the IST is pinned. The caller
 * holds prp (RCU-sched).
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

/* Snapshot the attachment at or after index for _QUERY_INTERRUPT under
 * intr_attach_slock (which keeps the entry and its thread stable); the caller
 * copies it out afterwards. found NULL looks at index only; snap NULL is a
 * presence check.
 *
 * Return value: the attachment (a presence token), or NULL.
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

/* Send ipi to every other online hart when the level's controller asks for a
 * broadcast (flag) of a mask change.
 */
static inline void interrupt_broadcast(const intr_level_t *ilp,
                                       unsigned flag,
                                       int ipi)
{
#if CONFIG_PROCESSORS_MAX > 1
    if (pcpu_array[boot_cpunum].pc_alive && (ilp->info->flags & flag)) {
        unsigned mycpu = get_cpunum();
        uint64_t online = cpu_online_snapshot();

        for (unsigned cpu = 0; cpu < num_processors; ++cpu) {
            if (cpu != mycpu && cpu_in_mask(online, cpu))
                SENDIPI(cpu, ipi);
        }
    }
#else
    (void) ilp;
    (void) flag;
    (void) ipi;
#endif
}

/* Take one mask on a level (and itp, if non-NULL); the hardware is masked on
 * 0->1, broadcast to other harts if the controller needs it. Caller holds
 * intr_slock.
 *
 * Return value: the level's new mask count.
 */
static inline int interrupt_mask_locked(unsigned level, interrupt_t *itp)
{
    intr_level_t *ilp = &interrupt_level[level];

    if (itp)
        ++itp->mask_count;
    if (ilp->mask_count++ == 0) {
        (void) ilp->info->mask(_syspage_ptr, (int) (level - ilp->level_base));
        interrupt_broadcast(ilp, INTR_FLAG_SMP_BROADCAST_MASK, IPI_INTR_MASK);
    }
    return ilp->mask_count;
}

/* Record a controller claim, mask its level and read the level queue in one
 * intr_slock section: the PLIC dispatch's entry to the level.
 *
 * With the claim recorded under the same section as the mask, the unmask that
 * drops this mask is the one that completes this claim. An attachment is
 * published before the section that unmasks its level, so the queue read here
 * holds every attachment whose unmask came first, and one unmasked later finds
 * this claim recorded and completes it. Read outside the section, the queue
 * could be stale and a new attachment would wait on a level this dispatch
 * masked.
 *
 * Return value: the level queue head, for the dispatch to walk.
 */
interrupt_t *rdecl interrupt_mask_claim(unsigned level, int irq)
{
    extern __attribute__((weak)) void plic_record_claim(int irq);
    intr_level_t *ilp = &interrupt_level[level];
    interrupt_t *queue;

    inject_irq_claim_stall(ilp);
    interrupt_lock(&intr_slock);
    if (plic_record_claim)
        plic_record_claim(irq);
    queue = ilp->queue;

    /* No attachment: a detach after the claim left the level masked once.
     * Counting this mask too would leave a NO_UNMASK attachment's first unmask
     * short of the hardware; the next unmask to zero completes the claim.
     */
    if (queue || ilp->mask_count == 0)
        (void) interrupt_mask_locked(level, NULL);

    intrspin_release(&intr_slock);
    interrupt_enable_unnested();
    return queue;
}

/* Mask a level; see interrupt_mask_locked(). */
int rdecl interrupt_mask(unsigned level, interrupt_t *itp)
{
    int new;

    interrupt_lock(&intr_slock);
    new = interrupt_mask_locked(level, itp);
    intrspin_release(&intr_slock);
    interrupt_enable_unnested();
    return new;
}

/* Drop up to n masks from a level (and itp, if non-NULL) in one interrupts-off
 * section, unmasking (and broadcasting) at zero; n = UINT_MAX unmasks outright.
 *
 * Return value: the level's new mask count.
 */
int rdecl interrupt_unmask_count(unsigned level, interrupt_t *itp, unsigned n)
{
    intr_level_t *ilp = &interrupt_level[level];
    int new;

    /* don't enable/disable interrupts during kernel initialization */
    if (pcpu_array[0].pc_alive)
        interrupt_lock(&intr_slock);
    if (itp)
        itp->mask_count -= n < itp->mask_count ? n : itp->mask_count;
    if (ilp->mask_count == 0 || n == 0) {
        /* already unmasked, or nothing to drop */
    } else if (ilp->mask_count > n) {
        ilp->mask_count = (unsigned short) (ilp->mask_count - n);
    } else {
        (void) ilp->info->unmask(_syspage_ptr, (int) (level - ilp->level_base));
        interrupt_broadcast(ilp, INTR_FLAG_SMP_BROADCAST_UNMASK,
                            IPI_INTR_UNMASK);
        ilp->mask_count = 0;
    }
    new = ilp->mask_count; /* snarf before intrs enabled, avoid races */
    if (pcpu_array[0].pc_alive) {
        intrspin_release(&intr_slock);
        interrupt_enable_unnested();
    }
    return new;
}

/* Drop one mask; see interrupt_unmask_count(). */
int rdecl interrupt_unmask(unsigned level, interrupt_t *itp)
{
    return interrupt_unmask_count(level, itp, 1);
}
