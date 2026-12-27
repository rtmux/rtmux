/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef KERNEL_VECTOR_HOST_TEST
#include <core/globals.h>
#endif

#if defined(CONFIG_LOCK_DEBUG) && !defined(KERNEL_VECTOR_HOST_TEST)
static void vector_check_locked(const vector_t *vec, const char *op)
{
    if (vec->lock && vec->lock->owner_hart != get_cpunum()) {
        kprintf("%s: vector %p mutated without its lock %s\n", op,
                (const void *) vec, vec->lock->spin.name);
        crash();
    }
}
#define CHECK_VEC_LOCKED(v) vector_check_locked((v), __func__)
#else
#define CHECK_VEC_LOCKED(v) ((void) 0)
#endif

/* Whether a slot is on the free list; both bits set is a hidden one. */
#define VEC_IS_FREE(slot) (((uintptr_t) (slot) & 3) == 1)

#if defined(CONFIG_DEBUG_VECTOR) && !defined(NDEBUG)
static void check_vec(vector_t *vec)
{
    unsigned i, nfree, nused;
    uintptr_t n;
    void **ptr;

    for (i = nfree = nused = 0; i < vec->nentries; ++i) {
        n = (uintptr_t) VEC(vec, i);
        if (VEC_IS_FREE(n)) {
            ++nfree;
            for (ptr = vec->free; VECAND(ptr, ~3UL);
                 ptr = *(void **) VECAND(ptr, ~3UL)) {
                if (VECAND(ptr, ~3UL) == VECAND(n, ~3UL)) {
                    break;
                }
            }
            if (!ptr) {
                crash();
            }
        } else if (n == 0) {
            ++nfree;
        } else {
            ++nused;
            for (ptr = vec->free; VECAND(ptr, ~3UL);
                 ptr = *(void **) VECAND(ptr, ~3UL)) {
                if (VECAND(ptr, ~3UL) == VECAND(n, ~3UL)) {
                    crash();
                }
            }
        }
    }

    if (nused + nfree != vec->nentries) {
        crash();
    }

    if (nfree != vec->nfree) {
        crash();
    }

    ptr = vec->free;
    while (VECAND(ptr, ~3UL)) {
        n = (uintptr_t) ptr;
        ptr = (void **) (n & ~3UL);
        ptr = *ptr;
        if ((n & 1) == 0) {
            crash();
        }
    }
}

#define CHECK_VEC(v) check_vec(v)
#else
#define CHECK_VEC(v)
#endif

/* Lock-free lookups (lookup_rcvid, lookup_pid_rcu, mutex owner) race a grow.
 * The size is read with acquire before the array, and a grow publishes the
 * array before the size, so any size read names only slots the array read
 * holds. The slot is a dependent load and needs no fence; the array stays
 * allocated for the caller's RCU-sched read section (vector_retire).
 *
 * Slot id of vec as stored, or a free-list mark (bit 0) if there is none. NULL
 * would give both callers the same result, but the mark keeps vector_lookup2
 * compiled as it was: one flag test sends an absent slot and a free slot down
 * the same NULL return, where NULL costs it a separate path.
 */
static inline void *vector_slot(vector_t *vec, unsigned id)
{
    void **slots;

    if (__builtin_expect(
            !vec || id >= __atomic_load_n(&vec->nentries, __ATOMIC_ACQUIRE), 0))
        return (void *) 1;
    slots = rcu_dereference(vec->vector);
    return __atomic_load_n(&slots[id], __ATOMIC_RELAXED);
}

void *rdecl vector_lookup(vector_t *vec, unsigned id)
{
    void *ptr = vector_slot(vec, id);

    return ((uintptr_t) ptr & 3) ? NULL : ptr;
}


/* As vector_lookup, but a flagged slot counts (returned with the bit masked).
 */
void *rdecl vector_lookup2(vector_t *vec, unsigned id)
{
    void *ptr = vector_slot(vec, id);

    return ((uintptr_t) ptr & 1) ? NULL : VECAND(ptr, ~3);
}


/* As vector_lookup2, but with found, the first object at or after id, whose
 * index goes there. The size and the array are read once, in the order
 * vector_slot needs: a walk that raced a grow sees the old array to its end.
 */
void *rdecl vector_search(vector_t *vec, unsigned id, unsigned *found)
{
    unsigned nentries;
    void **slots;

    if (!vec)
        return NULL;
    nentries = __atomic_load_n(&vec->nentries, __ATOMIC_ACQUIRE);
    slots = rcu_dereference(vec->vector);
    for (; id < nentries; id++) {
        void *ptr = __atomic_load_n(&slots[id], __ATOMIC_RELAXED);

        ptr = ((uintptr_t) ptr & 1) ? NULL : VECAND(ptr, ~3UL);
        if (!found)
            return ptr;
        if (ptr) {
            *found = id;
            return ptr;
        }
    }
    return NULL;
}


/* A replaced slot array waits out an RCU-sched grace period: a lock-free lookup
 * may still read it, and a premature free makes it miss live objects (lost
 * replies, mutexes failed for a dead owner). Each array has room for this
 * trailer past its last slot, where no lookup reads, so retiring cannot fail.
 */
struct vector_trailer {
    struct rcu_head rcu;
    unsigned nentries; /* slots in the array that ends here */
};

#define VECTOR_ARRAY_BYTES(n) \
    ((size_t) (n) * sizeof(void *) + sizeof(struct vector_trailer))

static void vector_array_free(struct rcu_head *head)
{
    struct vector_trailer *tr =
        (struct vector_trailer *) ((char *) head -
                                   offsetof(struct vector_trailer, rcu));
    void **slots = (void **) tr - tr->nentries;

    _sfree(slots, VECTOR_ARRAY_BYTES(tr->nentries));
}

static void vector_retire(void **slots, unsigned nentries)
{
    struct vector_trailer *tr = (struct vector_trailer *) &slots[nentries];

    tr->nentries = nentries;
    rcu_sched_defer(&tr->rcu, vector_array_free);
}


/* Slot bit 0 set: on the free list through the vector (vec->free). Bit 1 is the
 * caller's flag (unjoined dead thread, close-on-exec connection) and may be set
 * in object already, so vector_lookup never sees the slot without it. Both set:
 * hidden (vector_hide), on no free list, index taken until vector_rem.
 *
 * vector_add, vector_rem, vector_flag and vector_hide of one vector must hold
 * its lock (vector_set_lock); lookups need not. A store into the old array
 * between a grow's copy and its publication would be lost.
 *
 * vector_add never allocates (the lock keeps interrupts off): with no free slot
 * at or above index it returns -1, and the caller drops the lock, calls
 * vector_grow and retries.
 */
int rdecl vector_add(vector_t *vec, void *object, unsigned index)
{
    void **prev, **cur;

    CHECK_VEC_LOCKED(vec);
    /* all objects must be 32-bit aligned; bit 1 is the caller's flag */
    if (VECAND(object, 1)) {
        crash();
    }
    for (prev = &vec->free; (cur = VECAND(*prev, ~3)); prev = cur) {
        unsigned i = (unsigned) (cur - &vec->vector[0]);

        if (i >= index) {
            *prev = *cur;
            *cur = object;
            --vec->nfree;
            CHECK_VEC(vec);
            return (int) i;
        }
    }
    return -1;
}


/* Under the vector's lock */
static int vector_has_room(const vector_t *vec, unsigned index)
{
    void **cur;

    if (!vec->nfree || index >= vec->nentries)
        return 0;
    for (cur = VECAND(vec->free, ~3); cur; cur = VECAND(*cur, ~3)) {
        if ((unsigned) (cur - &vec->vector[0]) >= index)
            return 1;
    }
    return 0;
}


static unsigned vector_grow_size(unsigned nentries, unsigned index)
{
    unsigned n;

    n = nentries + (nentries + 4) / 4; /* Grow by 25% */
    if (index >= n) {
        n = index + 1; /* Grow to what was asked. */
    }

    /* at least 8, against fragmentation */
    if (n < 8) {
        n = 8;
    }
    if (n > VECTOR_MAX) {
        n = VECTOR_MAX;
    }
    return n;
}


/* Switch vec to the empty nentries-slot array ptr. Under the vector's lock. */
static void vector_install(vector_t *vec, void **ptr, unsigned nentries)
{
    void **optr = vec->vector, **prev, **cur;
    unsigned inc;
    ptrdiff_t adjust;

    CHECK_VEC_LOCKED(vec);

    /* Not realloc: lock-free readers must always see a consistent array */
    if (optr)
        memcpy(ptr, optr, vec->nentries * sizeof(void *));
    inject_vector_grow_window(vec);

    /* Rebase the free list, which runs through the array */
    adjust = (char *) ptr - (char *) optr;

#ifndef NDEBUG
    if (adjust & 0x03L)
        crash();
#endif

    for (prev = &vec->free; VECAND(*prev, ~3); prev = VECAND(*prev, ~3)) {
        *(intptr_t *) prev += adjust;
    }

    __atomic_store_n(&vec->vector, ptr, __ATOMIC_RELEASE);
    if (optr)
        vector_retire(optr, vec->nentries);

    *prev = VECOR(cur = &vec->vector[vec->nentries], 1);
    for (inc = nentries - vec->nentries; --inc; ++cur) {
        *cur = VECOR(cur + 1, 1);
    }
    *cur = VECOR(NULL, 1);

    vec->nfree += (uint16_t) (nentries - vec->nentries);
    __atomic_store_n(&vec->nentries, (uint16_t) nentries, __ATOMIC_RELEASE);
    CHECK_VEC(vec);
}


/* Give vec a free slot at or above index. Called without lock (vec's mutation
 * lock, or NULL if the caller owns vec outright); the array is allocated before
 * lock is taken and installed under it, and re-sized if another hart grew vec
 * meanwhile.
 *
 * Returns 0 if there was room under lock, -1 if none and no growth possible. A
 * later vector_add may still lose the slot to another hart.
 */
int rdecl vector_grow(vector_t *vec, unsigned index, kspinlock_t *lock)
{
    void **ptr;
    unsigned have, nentries;
    int ret;

    if (index >= VECTOR_MAX)
        return -1; /* past the last slot any vector can have */
    for (;;) {
        have = __atomic_load_n(&vec->nentries, __ATOMIC_ACQUIRE);
        nentries = vector_grow_size(have, index);

        /* NULL is fine if a slot was freed meanwhile */
        ptr = nentries > have ? _scalloc(VECTOR_ARRAY_BYTES(nentries)) : NULL;
        if (lock)
            kspinlock_lock(lock);
        if (vector_has_room(vec, index)) {
            ret = 0;
        } else if (vec->nentries != have) {
            ret = 1; /* grown meanwhile, and still short: size it again */
        } else if (ptr) {
            vector_install(vec, ptr, nentries);
            ptr = NULL;
            ret = 0;
        } else {
            ret = -1; /* no room, and no memory or VECTOR_MAX slots */
        }
        if (lock)
            kspinlock_unlock(lock);
        if (ptr)
            _sfree(ptr, VECTOR_ARRAY_BYTES(nentries));
        if (ret <= 0)
            return ret;
    }
}


/* vector_add under lock, growing outside it while there is no room. */
int rdecl vector_add_grow(vector_t *vec,
                          void *object,
                          unsigned index,
                          kspinlock_t *lock)
{
    int id;

    do {
        if (lock)
            kspinlock_lock(lock);
        id = vector_add(vec, object, index);
        if (lock)
            kspinlock_unlock(lock);
    } while (id == -1 && vector_grow(vec, index, lock) == 0);
    return id;
}


void *rdecl vector_rem(vector_t *vec, unsigned index)
{
    void *ptr, **vecp;

    CHECK_VEC_LOCKED(vec);
    if (index >= vec->nentries || VEC_IS_FREE(ptr = VEC(vec, index))) {
        return NULL;
    }

    ptr = VECAND(ptr, ~3);

    vecp = &VEC(vec, (int) index - 1);
    if (!VECAND(vec->free, ~3) || vecp < (void **) VECAND(vec->free, ~3)) {
        vecp = &vec->free;
    } else {
        /* cannot fail: a free slot precedes vecp */
        while (!VEC_IS_FREE(*vecp)) {
            --vecp;
        }
    }

    VEC(vec, index) = *vecp;
    *vecp = VECOR(&VEC(vec, index), 1);
    ++vec->nfree;

    CHECK_VEC(vec);
    return ptr;
}


/* Under the vector's lock, like every array store (see vector_add). */
int rdecl vector_flag(vector_t *vec, unsigned index, int flag)
{
    void *ptr;

    CHECK_VEC_LOCKED(vec);
    if (index >= vec->nentries || VECAND(ptr = VEC(vec, index), 1)) {
        return -1;
    }

    VEC(vec, index) = flag ? VECOR(ptr, 2) : VECAND(ptr, ~2);

    return 0;
}


/* Hide a used slot from lookups, keeping its index until vector_rem. Under the
 * vector's lock.
 */
void rdecl vector_hide(vector_t *vec, unsigned index)
{
    CHECK_VEC_LOCKED(vec);
    if (index < vec->nentries && !VECAND(VEC(vec, index), 1))
        VEC(vec, index) = VECOR(VEC(vec, index), 3);
}


void rdecl vector_free(vector_t *vec)
{
    if (vec->vector)
        _sfree(vec->vector, VECTOR_ARRAY_BYTES(vec->nentries));
    vec->nentries = vec->nfree = 0;
    vec->vector = NULL;
}
