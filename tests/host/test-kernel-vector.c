/* SPDX-License-Identifier: Apache-2.0 */
/*
 * The slot array a grow replaces (kernel/object/vector.c) must stay readable,
 * holding every slot it had, until an RCU-sched grace period has passed: a
 * lookup that takes no lock (lookup_rcvid, lookup_pid_rcu, a mutex owner
 * lookup) can be reading it on another hart. Freed at once, it went back to the
 * heap under such a lookup, which then missed a live thread or connection and
 * lost a reply. The allocator here records every free, and poisons the memory
 * it frees, so a premature free shows.
 */
#include <assert.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define KERNEL_VECTOR_HOST_TEST
#define rdecl
#define crash() assert(0)
#define VECTOR_MAX (0xffff - 1) /* kernel/include/core/macros.h */
#define VECP(ptr, vec, index) \
    (((uintptr_t) ((ptr) = (vec)->vector[index]) & 3) ? NULL : (ptr))
#define VECP2(ptr, vec, index)                               \
    (((uintptr_t) ((ptr) = (vec)->vector[index]) & 1) ? NULL \
                                                      : VECAND((ptr), ~3UL))
#define VEC(vec, index) ((vec)->vector[index])
#define VECAND(ptr, bits) ((void *) ((uintptr_t) (bits) & (uintptr_t) (ptr)))
#define VECOR(ptr, bits) ((void *) ((bits) | (uintptr_t) (ptr)))
#define rcu_dereference(ptr) (ptr) /* kernel/include/rcu.h, one hart here */

typedef struct vector_entry { /* kernel/include/objects.h */
    uint16_t nentries;
    uint16_t nfree;
    void *free;
    void **vector;
} vector_t;

/* kernel/include/rcu.h; a grace period ends when the test says so. */
struct rcu_head {
    struct rcu_head *next;
    void (*free)(struct rcu_head *head);
};

static struct rcu_head *deferred;
static int deferrals;

static void rcu_sched_defer(struct rcu_head *head, void (*fn)(struct rcu_head *))
{
    head->free = fn;
    head->next = deferred;
    deferred = head;
    deferrals++;
}

static void grace_period_end(void)
{
    struct rcu_head *head = deferred;

    deferred = NULL;
    while (head) {
        struct rcu_head *next = head->next;

        head->free(head);
        head = next;
    }
}

static int allocs, frees;
static void *last_freed;
static size_t last_freed_size;

static void *_smalloc(size_t size)
{
    allocs++;
    return malloc(size);
}

static void *_scalloc(size_t size)
{
    void *p = _smalloc(size);

    return p ? memset(p, 0, size) : NULL;
}

static void _sfree(void *p, size_t size)
{
    last_freed = p;
    last_freed_size = size;
    memset(p, 0xa5, size); /* a reader of freed memory finds garbage */
    free(p);
    frees++;
}

#include "../../kernel/object/vector.c"

static int objects[64] __attribute__((aligned(8)));

int main(void)
{
    vector_t vec = {0};
    void **old;
    unsigned old_n;

    /* The first grow has no array to retire. */
    for (int i = 0; i < 8; i++)
        assert(vector_add(&vec, &objects[i], 0) == i);
    assert(vec.nentries == 8 && !deferred);

    /* Fill it, then make it grow: the old array is retired, not freed. */
    old = vec.vector;
    old_n = vec.nentries;
    frees = 0;
    assert(vector_add(&vec, &objects[8], 0) == 8);
    assert(vec.vector != old && vec.nentries > 8 && frees == 0);
    assert(deferrals == 1 && deferred);
    for (int i = 0; i < 8; i++) {
        assert(old[i] == &objects[i]); /* still what a lookup found there */
        assert(vector_lookup(&vec, (unsigned) i) == &objects[i]);
    }
    assert(vector_lookup(&vec, 8) == &objects[8]);

    /* The grace period's end frees it, and only it, with its trailer. */
    grace_period_end();
    assert(frees == 1 && last_freed == old &&
           last_freed_size == VECTOR_ARRAY_BYTES(old_n));
    while (vec.nfree) {
        static int n = 9;

        assert(vector_add(&vec, &objects[n], 0) == n);
        n++;
    }
    grace_period_end();
    vector_free(&vec);
    assert(allocs == frees);
    printf("kernel-vector-test: OK\n");
    return 0;
}
