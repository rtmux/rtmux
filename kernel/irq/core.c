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
 * intr_attach_slock allocates nothing but a possible vector growth. Three
 * kinds, recorded in itp->kind for the trap handler:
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
 * Parameters:
 *   itp : attachment from interrupt_attach_prepare()
 * Return value: the attachment id, or -1 with the errno set on the caller.
 */
int rdecl interrupt_attach_commit(interrupt_t *itp)
{
    interrupt_t **owner;
    thread_t *act = itp->thread;
    int id;
    int err;

    err =
        interrupt_level_admit(&interrupt_level[itp->level], itp->flags, &owner);
    if (err != EOK) {
        kcall_err(act, err);
        return -1;
    }
    if ((id = vector_add(&interrupt_vector, itp, 0)) == -1) {
        kcall_err(act, EAGAIN);
        return -1;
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
    first = interrupt_level[level].queue == NULL;
    id = interrupt_attach_commit(itp);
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
static void interrupt_detach_unlink(interrupt_t *itp)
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

/* Free an attachment that interrupt_detach_unlink() took out.
 *
 * Waits for in-flight interrupt handlers that may still hold the entry, then
 * frees it. Called without intr_attach_slock: the entry is reachable by no one
 * else, and intrevent_flush() briefly enables interrupts. Parameters:
 *   prp : owning process (used to bill the freed object)
 *   itp : the unlinked attachment
 */
static void interrupt_reap(process_t *prp, interrupt_t *itp)
{
    /* flush out the interrupt queues to make sure there's nothing pending
     * that's still pointing at the interrupt_t object
     */
    intrevent_flush();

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

/* Report whether a thread of prp can take over a dying thread's attachment.
 *
 * It must be a published entry of prp->threads that is not STATE_DEAD. A dying
 * thread is STATE_DEAD (unready) and flags its slot before its own exit walk
 * takes intr_attach_slock, so a thread seen live here, under that lock, walks
 * every slot after this retarget and releases or passes the attachment in turn.
 * A flagged slot that is not STATE_DEAD is a thread counted active that has not
 * yet run its birth (thread_create flags it after counting it, and the thread
 * clears the flag when it first runs): it can no longer fail to be made, so it
 * takes the attachment, or a process left with only such threads would lose it.
 * An unflagged CREATING thread is refused: it is not counted yet, and a create
 * that fails at that point frees it with no exit walk. The caller holds
 * intr_attach_slock and prp->vec_slock. Parameters:
 *   thp     : a published entry of prp->threads
 *   flagged : non-zero when its slot is flagged
 *   dying   : the thread giving the attachment up
 * Return value: non-zero when thp may take it.
 */
static int interrupt_heir_ok(thread_t *thp, int flagged, thread_t *dying)
{
    return thp != dying &&
           __atomic_load_n(&thp->state, __ATOMIC_ACQUIRE) != STATE_DEAD &&
           (flagged ||
            !(__atomic_load_n(&thp->internal_flags, __ATOMIC_ACQUIRE) &
              RTMUX_ITF_CREATING));
}

/* Pick the thread a dying thread's RTMUX_INTR_FLAGS_PROCESS attachment passes
 * to: the first thread of prp that interrupt_heir_ok() takes. prp->valid_thp is
 * not used: it can be NULL while threads are starting, or a thread exiting at
 * the same time that has already walked past the slot. The caller holds
 * intr_attach_slock and prp->vec_slock (interrupt_detach_owned). Parameters:
 *   prp   : the process
 *   dying : the thread giving the attachment up
 * Return value: the heir, or NULL when no thread can take it.
 */
thread_t *rdecl interrupt_heir_locked(process_t *prp, thread_t *dying)
{
    for (unsigned i = 0; i < prp->threads.nentries; ++i) {
        uintptr_t slot = (uintptr_t) VEC(&prp->threads, i);
        thread_t *thp = VECAND(slot, ~(uintptr_t) 3);

        if (thp && !(slot & 1) &&
            interrupt_heir_ok(thp, (slot & 2) != 0, dying))
            return thp;
    }
    return NULL;
}

/* Release an interrupt entry already claimed off its owner's list
 * (kernel/irq/owner.c), so it is released once: unlink it under
 * intr_attach_slock, which serializes it with every attach, detach, mask and
 * query, then flush in-flight handlers and free it with the lock dropped.
 * Parameters:
 *   prp : owning process (used to bill the freed object)
 *   itp : the claimed entry
 */
void rdecl interrupt_release(process_t *prp, interrupt_t *itp)
{
    kspinlock_lock(&intr_attach_slock);
    interrupt_detach_unlink(itp);
    kspinlock_unlock(&intr_attach_slock);
    interrupt_reap(prp, itp);
}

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
