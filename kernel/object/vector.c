/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef KERNEL_VECTOR_HOST_TEST
#include <core/globals.h>
#endif

/* A vector whose mutators share a lock (vector_set_lock) is checked to be
 * mutated only by the hart that holds it.
 */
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

#if defined(CONFIG_DEBUG_VECTOR) && !defined(NDEBUG)
static void check_vec(vector_t *vec)
{
    unsigned i, nfree, nused;
    uintptr_t n;
    void **ptr;

    for (i = nfree = nused = 0; i < vec->nentries; ++i) {
        n = (uintptr_t) VEC(vec, i);
        if (n & 1) {
            ++nfree;
            /* Must be in free list */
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
            /* Must NOT be in free list */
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

/* A grow replaces the slot array (vector_add) while lookups that take no lock
 * run on other harts: lookup_rcvid, lookup_pid_rcu, the owner lookup of a
 * contended mutex. Such a lookup reads the size with acquire before the array,
 * and a grow publishes the array before the size, so a size that includes the
 * new slots comes with the array that has them; an older size with either array
 * names only slots both hold. The slot is a dependent load of the array pointer
 * and needs no fence of its own. The array read stays allocated for the rest of
 * the caller's RCU-sched read section (vector_retire).
 */
void *rdecl vector_lookup(vector_t *vec, unsigned id)
{
    void **slots;
    void *ptr;

    if (!vec || id >= __atomic_load_n(&vec->nentries, __ATOMIC_ACQUIRE))
        return NULL;
    slots = rcu_dereference(vec->vector);
    ptr = __atomic_load_n(&slots[id], __ATOMIC_RELAXED);
    return ((uintptr_t) ptr & 3) ? NULL : ptr;
}


/* As vector_lookup, but a slot with the flag bit set still counts (its object
 * is returned with the bit masked). Safe without the vector's lock the same
 * way.
 */
void *rdecl vector_lookup2(vector_t *vec, unsigned id)
{
    void **slots;
    void *ptr;

    if (!vec || id >= __atomic_load_n(&vec->nentries, __ATOMIC_ACQUIRE))
        return NULL;
    slots = rcu_dereference(vec->vector);
    ptr = __atomic_load_n(&slots[id], __ATOMIC_RELAXED);
    return ((uintptr_t) ptr & 1) ? NULL : VECAND(ptr, ~3);
}


void *rdecl vector_search(vector_t *vec, unsigned id, unsigned *found)
{
    void *ptr;

    if (vec && (vec->nfree < vec->nentries)) {
        while (id < vec->nentries) {
            ptr = VECP2(ptr, vec, id);
            if (found) {
                if (ptr) {
                    *found = id;
                } else {
                    id++;
                    continue;
                }
            }
            return ptr;
        }
    }
    return NULL;
}


/* A slot array a grow replaced waits out an RCU-sched grace period before it is
 * freed: a lookup that takes no lock may still be reading it. Freed at once,
 * the array went back to the heap under such a lookup, which then found a live
 * thread or connection missing. A reply whose rcvid lookup missed so was lost
 * (ESRCH to the server, its client left reply-blocked for good), and a
 * contended mutex whose owner lookup missed was failed as having a dead owner.
 *
 * Every slot array is allocated with room for this record after its last slot,
 * where no reader looks (a lookup never indexes past nentries), so retiring an
 * array needs no memory and cannot fail.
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

/* Free the nentries-slot array a grow just replaced once every lookup that
 * could still be reading it is done (rcu_sched_defer).
 */
static void vector_retire(void **slots, unsigned nentries)
{
    struct vector_trailer *tr = (struct vector_trailer *) &slots[nentries];

    tr->nentries = nentries;
    rcu_sched_defer(&tr->rcu, vector_array_free);
}


/* The bottom bit of a pointer in the vector table vec->vector[n] is used as
 * follows:
 *
 * 0 - A regular pointer (this assumes all pointers are 4 byte aligned) 1 - On
 * the free list which runs through the vector (vec->free)
 *
 * The next bit may be used as a flag for various purposes. Thread vectors use
 * it to indicate a destroyed thread which has not been joined while connections
 * use it to indicate close on exec. A caller may pass object with that flag
 * already set, so the slot is never visible to vector_lookup without it.
 *
 * vector_add, vector_rem and vector_flag of one vector must be serialized by
 * one lock (the vector's, see vector_set_lock); lookups need not take it. A
 * grow copies the slot array and then publishes the copy, so a slot or flag a
 * mutator without that lock stores into the old array between the two is lost:
 * the copy, which every later lookup reads, never has it.
 */
int rdecl vector_add(vector_t *vec, void *object, unsigned index)
{
    unsigned nentries, inc;
    void *ptr, *optr, **prev, **cur;
    ptrdiff_t adjust;

    CHECK_VEC_LOCKED(vec);
    /* all objects must be 32-bit aligned; bit 1 is the caller's flag */
    if (VECAND(object, 1)) {
        crash();
    }
    /* Look for a free spot starting at index. */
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

    /* No free spot so we must grow the vector. Max it out at 65K-1. */
    if (vec->nentries == VECTOR_MAX) {
        return -1;
    }

    if (index >= vec->nentries) {
        nentries = index + 1; /* Grow to what was asked. */
    } else {
        nentries = (unsigned) vec->nentries +
                   ((unsigned) vec->nentries + 4) / 4; /* Grow by 25% */
    }

    /* Always start out with a vector capable of handling at least 8 entries to
     * avoid memory fragmentation
     */
    if (nentries < 8) {
        nentries = 8;
    }

    if (nentries > VECTOR_MAX) {
        nentries = VECTOR_MAX;
    }

    /* Note: since we need to fix up the entries, we cannot simply realloc a
     * bigger vector as this leave the vectors inconsistent (think timers firing
     * from the clock handler) See PR 24407. The old array, if any, outlives
     * this call (vector_retire).
     */
    optr = vec->vector;
    ptr = _scalloc(VECTOR_ARRAY_BYTES(nentries));

    if (!ptr) {
        return -1;
    }
    if (optr)
        memcpy(ptr, optr, vec->nentries * sizeof(void *));
    inject_vector_grow_window(vec);

    /* Since we always allocate a new vector, we must fixup the freelist since
     * it runs through it.
     */
    adjust = (char *) ptr - (char *) optr;

#ifndef NDEBUG
    if (adjust & 0x03L)
        crash();
#endif

    for (prev = &vec->free; VECAND(*prev, ~3); prev = VECAND(*prev, ~3)) {
        *(intptr_t *) prev += adjust;
    }

    /* Publish the filled array; a lookup that took the old one keeps reading it
     * until the grace period frees it, and finds every slot it had.
     */
    __atomic_store_n(&vec->vector, ptr, __ATOMIC_RELEASE);
    if (optr)
        vector_retire(optr, vec->nentries);

    /* Link all the new slots in the extended vector. Bottom bit indicates it is
     * on the free list.
     */
    *prev = VECOR(cur = &vec->vector[vec->nentries], 1);
    for (inc = nentries - vec->nentries; --inc; ++cur) {
        *cur = VECOR(cur + 1, 1);
    }
    *cur = VECOR(NULL, 1);

    /* Update the vector info for the new size and possible location. */
    vec->nfree += (uint16_t) (nentries - vec->nentries);
    __atomic_store_n(&vec->nentries, (uint16_t) nentries, __ATOMIC_RELEASE);

    /* Now that we have grown the vector the add can't fail! */
    return object ? vector_add(vec, object, index) : (int) index;
}


void *rdecl vector_rem(vector_t *vec, unsigned index)
{
    void *ptr, **vecp;

    CHECK_VEC_LOCKED(vec);
    /* Verify index is range and that the entry is not already free. */
    if (index >= vec->nentries || VECAND(ptr = VEC(vec, index), 1)) {
        return NULL;
    }

    ptr = VECAND(ptr, ~3);

    vecp = &VEC(vec, (int) index - 1);
    if (!VECAND(vec->free, ~3) || vecp < (void **) VECAND(vec->free, ~3)) {
        /* Simple case is returning to the start of the list. */
        vecp = &vec->free;
    } else {
        /* Scan backwards for the insertion point (this cannot fail)! */
        while (VECAND(*vecp, 1) == 0) {
            --vecp;
        }
    }

    VEC(vec, index) = *vecp;
    *vecp = VECOR(&VEC(vec, index), 1);
    ++vec->nfree;

    CHECK_VEC(vec);
    return ptr;
}


/* Set (flag 1) or clear (0) the flag bit of a used slot. It is a store into the
 * array like those of vector_add and vector_rem, so it is made under the
 * vector's lock too: a grow that copied the array before it would lose it (see
 * vector_add).
 */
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


void rdecl vector_free(vector_t *vec)
{
    if (vec->vector)
        _sfree(vec->vector, VECTOR_ARRAY_BYTES(vec->nentries));
    vec->nentries = vec->nfree = 0;
    vec->vector = NULL;
}
