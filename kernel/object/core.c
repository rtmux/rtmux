/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <core/globals.h>


static void vthread_free(struct rcu_head *head)
{
    struct vthread_soul *soul =
        (void *) ((char *) head - offsetof(struct vthread_soul, rcu));
    object_free(NULL, &vthread_souls, soul);
}

/* A last connection drop in force_ready can wait out the grace period
 * protecting its lookup. Hold the soul through the entire wake. The retiring
 * owner closes admission, and the last wake queues the callback.
 */
#define VTHREAD_RETIRED (1U << 31)

bool vthread_wake_pin(vthread_t *vthp)
{
    struct vthread_soul *soul = (void *) vthp;
    unsigned refs = __atomic_load_n(&soul->wake_refs, __ATOMIC_RELAXED);

    while (!(refs & VTHREAD_RETIRED)) {
        if (__atomic_compare_exchange_n(&soul->wake_refs, &refs, refs + 1,
                                        false, __ATOMIC_ACQUIRE,
                                        __ATOMIC_RELAXED))
            return true;
    }
    return false;
}

/* Exactly one transition reaches retired with zero admitted wakes. */
static void vthread_finish_retirement(struct vthread_soul *soul)
{
    kspinlock_lock(&vthread_slock);
    CRASHCHECK(!service_retire_pins);
    --service_retire_pins;
    kspinlock_unlock(&vthread_slock);
    rcu_sched_defer(&soul->rcu, vthread_free);
}

void vthread_wake_unpin(vthread_t *vthp)
{
    struct vthread_soul *soul = (void *) vthp;
    unsigned refs = __atomic_fetch_sub(&soul->wake_refs, 1, __ATOMIC_ACQ_REL);
    if (refs == VTHREAD_RETIRED + 1)
        vthread_finish_retirement(soul);
}

void vthread_retire(vthread_t *vthp)
{
    struct vthread_soul *soul = (void *) vthp;
    CRASHCHECK(TYPE_MASK(vthp->type) != TYPE_VTHREAD);
    CRASHCHECK(vector_lookup(&vthread_vector, vthp->un.remote.vtid) == vthp);
    if (__atomic_fetch_or(&soul->wake_refs, VTHREAD_RETIRED,
                          __ATOMIC_ACQ_REL) == 0)
        vthread_finish_retirement(soul);
}

/* Fixed-size kernel objects come from per-type soul lists; a freed object goes
 * back on its list for reuse. Aligned souls allocate "align" extra and keep the
 * raw pointer just below the aligned one (SAVED_PTR).
 */

#define ALIGN_PTR(ptr, align) \
    (void **) (((uintptr_t) (ptr) + (align)) & ~((uintptr_t) (align) - 1))
#define SAVED_PTR(ptr) (*(void **) ((uintptr_t) ptr - sizeof(void *)))

/* Debug: assert the caller may touch the soul freelist. */
static inline void object_alloc_context_check(void)
{
#ifndef NDEBUG
    {
        unsigned ik;

#if CONFIG_PROCESSORS_MAX > 1
        interrupt_disable();
        ik = get_inkernel();
        if ((ik & INKERNEL_NOW) && !(ik & INKERNEL_LOCK) &&
            ((ik >> 24) == get_cpunum())) {
            crash();
        }

        /* Unnested: the fire path allocates from inside the trap dispatch. */
        if (pcpu_array[0].pc_alive) {
            interrupt_enable_unnested();
        }
#else
        ik = get_inkernel();
        if ((ik != 0) && !(ik & INKERNEL_LOCK) && (ik != 1)) {
            crash();
        }
#endif
    }
#endif
}

/* Pop only while more than reserved_floor souls are free; grow from the heap
 * only if may_grow (unsafe on the fire path). bypass_limit skips the per-type
 * ceiling but still bills lip->cur so object_free stays balanced.
 */
static void *object_alloc_common(process_t *prp,
                                 soul_t *soulp,
                                 uint32_t reserved_floor,
                                 bool may_grow,
                                 bool bypass_limit)
{
    void **ptr;
    limits_t *lip;
    int type = soulp->type;

    object_alloc_context_check();

    lip = prp ? prp->limits : NULL;

    for (;;) {
        unsigned long iflags = kspinlock_lock_irqsave(&soul_slock);

        if (!bypass_limit && lip && lip->cur[type] >= lip->max[type] &&
            (prp->flags & RTMUX_FLG_PROC_NO_LIMITS) == 0) {
            kspinlock_unlock_irqrestore(&soul_slock, iflags);
            return NULL;
        }

        if ((soulp->total - soulp->used) > reserved_floor &&
            (ptr = soulp->next)) {
            soulp->next = *ptr;
            *ptr = NULL;
            if (lip)
                ++lip->cur[type];

            if (soulp->highwater <= ++soulp->used)
                soulp->highwater = soulp->used;

            /* Every 100 allocations the highwater becomes the retained min */
            if (++soulp->counter >= 100) {
                soulp->newmin = soulp->highwater;
                soulp->highwater = soulp->min;
                soulp->counter = 0;
            }
            kspinlock_unlock_irqrestore(&soul_slock, iflags);
            break;
        }

        kspinlock_unlock_irqrestore(&soul_slock, iflags);
        if (!may_grow || !object_grow(soulp))
            return NULL;
    }

    if (soulp->align) {
        void **aligned_ptr;

        aligned_ptr = ALIGN_PTR(ptr, soulp->align);
        SAVED_PTR(aligned_ptr) = ptr;
#ifndef NDEBUG
        if ((uintptr_t) aligned_ptr & (soulp->align - 1))
            crash();
#endif
        return aligned_ptr;
    }
    return ptr;
}

/* Ordinary allocation: honours prp's limit, keeps soulp->reserved back. */
void *rdecl object_alloc(process_t *prp, soul_t *soulp)
{
#ifdef CONFIG_DEBUG_INJECT
    /* Ordinary allocation only: object_alloc_reserved never fails this way. */
    if (inject_should_fail_alloc(prp, soulp))
        return NULL;
    inject_soul_grow_check(prp, soulp);
#endif
    return object_alloc_common(prp, soulp, soulp->reserved, true, false);
}

/* Fire-path SIGEV_NOTIFICATION delivery: draws the reserve down, never grows
 * the heap, and skips the ceiling (paid at object_reserve). Cannot fail while a
 * matching object_reserve is outstanding.
 */
void *rdecl object_alloc_reserved(process_t *prp, soul_t *soulp)
{
    return object_alloc_common(prp, soulp, 0, false, true);
}

/* Raise the reserved floor by one free soul, growing the pool if needed (kcall
 * context, at SIGEV_NOTIFICATION source attach) so the fire path cannot fail.
 */
bool rdecl object_reserve(soul_t *soulp)
{
    for (;;) {
        unsigned long iflags = kspinlock_lock_irqsave(&soul_slock);

        if ((soulp->total - soulp->used) > soulp->reserved) {
            ++soulp->reserved;
            kspinlock_unlock_irqrestore(&soul_slock, iflags);
            return true;
        }
        kspinlock_unlock_irqrestore(&soul_slock, iflags);
        if (!object_grow(soulp))
            return false;
    }
}

void rdecl object_unreserve(soul_t *soulp)
{
    unsigned long iflags = kspinlock_lock_irqsave(&soul_slock);

    if (soulp->reserved)
        --soulp->reserved;
    kspinlock_unlock_irqrestore(&soul_slock, iflags);
}

/* n object_unreserve calls in one critical section. */
void rdecl object_unreserve_n(soul_t *soulp, unsigned n)
{
    unsigned long iflags = kspinlock_lock_irqsave(&soul_slock);

    soulp->reserved = soulp->reserved > n ? soulp->reserved - n : 0;
    kspinlock_unlock_irqrestore(&soul_slock, iflags);
}


/* soul_slock held */
static void limits_uncharge_locked(process_t *prp, soul_t *soulp)
{
    limits_t *lip = prp ? prp->limits : NULL;

    if (lip && --lip->cur[soulp->type] == ~0U)
        crash();
}

/* Return the soul to the heap if the list is over its minimum or it came from
 * the critical pool; else zero it (unless SOUL_NOCLEAR) and relink it.
 */
static void object_free_track_heap_common(process_t *prp,
                                          soul_t *soulp,
                                          void *ptr,
                                          bool *heap_returned,
                                          uint64_t *cache_clear_cycles,
                                          uint64_t *cache_link_cycles)
{
    uint64_t t0, t1, t2;
    bool skip_clear;
    unsigned long iflags;

    if (heap_returned)
        *heap_returned = false;
    if (cache_clear_cycles)
        *cache_clear_cycles = 0;
    if (cache_link_cycles)
        *cache_link_cycles = 0;

    if (soulp->align) {
        ptr = SAVED_PTR(ptr);
    }

    /* crit_sfree takes alloc_slock (MEMPART), nested under soul_slock; the heap
     * free never re-enters the soul allocator. irqsave because frees also run
     * from trap context.
     */
    iflags = kspinlock_lock_irqsave(&soul_slock);

    limits_uncharge_locked(prp, soulp);

    --soulp->used;
    skip_clear = (soulp->flags & SOUL_NOCLEAR) &&
                 (soulp != &thread_souls ||
                  TYPE_MASK(((thread_t *) ptr)->type) == TYPE_THREAD);

    /* Never shrink below the realtime reserve: after a heap return the free
     * count is total - 1 - used (used already decremented).
     */
    if (!(soulp->flags & SOUL_NOFREE) &&
        (soulp->total - 1 - soulp->used) >= soulp->reserved) {
#ifdef CONFIG_DEBUG_POISON_FREE
        /* Counted out now; the heap gets it when it leaves quarantine */
        if (soulp == &thread_souls) {
            --soulp->total;
            bool evicted = poison_free_soul(ptr, soulp->size + soulp->align);

            kspinlock_unlock_irqrestore(&soul_slock, iflags);
            if (heap_returned)
                *heap_returned = evicted;
            return;
        }
#endif
        if ((soulp->total > soulp->newmin)) {
            /* The heap's unbounded free-list walk runs after soul_slock is
             * released (the block is on no list meanwhile). A caller with
             * interrupts already off frees under the lock: the heap's plain
             * lock would re-enable them at its outermost release.
             */
            --soulp->total;
            if (!iflags)
                _sfree(ptr, soulp->size + soulp->align);
            kspinlock_unlock_irqrestore(&soul_slock, iflags);
            if (iflags)
                _sfree(ptr, soulp->size + soulp->align);
            if (heap_returned)
                *heap_returned = true;
            return;
        }
        if (crit_sfree(ptr, soulp->size + soulp->align)) {
            --soulp->total;
            kspinlock_unlock_irqrestore(&soul_slock, iflags);
            if (heap_returned)
                *heap_returned = true;
            return;
        }
    }
    if (cache_clear_cycles || cache_link_cycles) {
        if (skip_clear) {
            t0 = t1 = cpu_clock_ticks();
        } else {
            t0 = cpu_clock_ticks();
            memset(ptr, 0, soulp->size + soulp->align);
            t1 = cpu_clock_ticks();
        }
        *(void **) ptr = soulp->next;
        soulp->next = ptr;
        t2 = cpu_clock_ticks();
        if (cache_clear_cycles)
            *cache_clear_cycles = skip_clear ? 0 : t1 - t0;
        if (cache_link_cycles)
            *cache_link_cycles = t2 - t1;
    } else {
        if (!skip_clear)
            memset(ptr, 0, soulp->size + soulp->align);
        *(void **) ptr = soulp->next;
        soulp->next = ptr;
    }
    kspinlock_unlock_irqrestore(&soul_slock, iflags);
}

void rdecl object_free_track_heap(process_t *prp,
                                  soul_t *soulp,
                                  void *ptr,
                                  bool *heap_returned)
{
    object_free_track_heap_common(prp, soulp, ptr, heap_returned, NULL, NULL);
}

void rdecl object_free_track_heap_detail(process_t *prp,
                                         soul_t *soulp,
                                         void *ptr,
                                         bool *heap_returned,
                                         uint64_t *cache_clear_cycles,
                                         uint64_t *cache_link_cycles)
{
    object_free_track_heap_common(prp, soulp, ptr, heap_returned,
                                  cache_clear_cycles, cache_link_cycles);
}

void rdecl object_free(process_t *prp, soul_t *soulp, void *ptr)
{
    object_free_track_heap(prp, soulp, ptr, NULL);
}

/* object_free's limit uncharge, for a soul later freed with no process. */
void rdecl object_uncharge(process_t *prp, soul_t *soulp)
{
    unsigned long iflags = kspinlock_lock_irqsave(&soul_slock);

    limits_uncharge_locked(prp, soulp);
    kspinlock_unlock_irqrestore(&soul_slock, iflags);
}



/* Add one heap soul to the free list (seeding to min on first growth). True
 * means only that the list grew: another CPU may pop the soul first, so no
 * pointer is returned.
 */
bool rdecl object_grow(soul_t *soulp)
{
    void **ptr;
    unsigned num;

    /* Record the seed under soul_slock so only one CPU seeds; the recursive
     * growths and _scalloc run without it.
     */
    {
        unsigned long iflags = kspinlock_lock_irqsave(&soul_slock);
        bool seed = (soulp->newmin == 0);

        if (seed)
            soulp->newmin = soulp->min;
        kspinlock_unlock_irqrestore(&soul_slock, iflags);

        /* min - 1 growths plus this one; counting down to 1 keeps min 0 from
         * wrapping.
         */
        if (seed) {
            for (num = soulp->min; num > 1; num--) {
                (void) object_grow(soulp);
            }
        }
    }

    /* The per-CPU override beats SOUL_CRITICAL (kernel/include/lock.h) */
    {
        uint8_t override = pcpu_array[get_cpunum()].pc_soul_alloc_override;
        bool critical = (soulp->flags & SOUL_CRITICAL) != 0;
        if (override == SOUL_OVERRIDE_NONCRITICAL)
            critical = false;
        else if (override == SOUL_OVERRIDE_CRITICAL)
            critical = true;
        if (critical)
            alloc_critical++;
        ptr = _scalloc(soulp->size + soulp->align);
        if (critical)
            alloc_critical--;
    }

    if (!ptr)
        return false;

    {
        unsigned long iflags = kspinlock_lock_irqsave(&soul_slock);

        ++soulp->total;
        *ptr = soulp->next;
        soulp->next = ptr;
        kspinlock_unlock_irqrestore(&soul_slock, iflags);
    }

    return true;
}
