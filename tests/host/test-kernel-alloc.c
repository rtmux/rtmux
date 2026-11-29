/* SPDX-License-Identifier: Apache-2.0 */
/* Exercise the production allocator with a VM callback that consumes the
 * predecessor free-list entry while the outer realloc has dropped its lock. */
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define KERNEL_ALLOC_HOST_TEST
#define _MALLOC_ALIGN 16
#define crash() assert(0)
#define min(a, b) ((a) < (b) ? (a) : (b))
enum heap_choice { HEAP_KER, HEAP_KER_CRIT };
static int alloc_slock, alloc_critical;

static void kspinlock_lock(int *held)
{
    assert(!*held);
    *held = 1;
}

static void kspinlock_unlock(int *held)
{
    assert(*held);
    *held = 0;
}

/* kheap.used_bytes, counted under alloc_slock by the allocator itself. */
static uint64_t used;
#define kheap_held_locked(d) (assert(alloc_slock), used += (uint64_t) (d))

#include "../../kernel/object/alloc.c"

static _Alignas(16) unsigned char arena[512];
static _Alignas(16) unsigned char critical[64];

static size_t grow(size_t n, void **addr)
{
    assert(!alloc_slock && n == 128 + sizeof(struct free_entry));
    void *block = _sreallocfunc(NULL, 0, 32, NULL, HEAP_KER);
    assert(block == arena);
    memset(block, 0xaa, 32);
    *addr = arena + 256;
    return 128;
}

/* A stand-in for _heap_alloc: hand out the next page-sized piece of a fixed
 * region, as the pre-grown reserve does, or report failure once it is used up.
 * The mapping it hands back is free space, not a block: mm_mmap counted it as a
 * block (+) and _heap_alloc takes it back out (kheap_held_adjust(size, -1)),
 * both outside alloc_slock.
 */
static _Alignas(16) unsigned char growth[2 * 256];
static size_t growth_used, grow_calls;

static size_t grow_page(size_t n, void **addr)
{
    size_t size = (n + 255) & ~(size_t) 255;

    assert(!alloc_slock);
    grow_calls++;
    if (growth_used + size > sizeof growth)
        return 0;
    *addr = growth + growth_used;
    growth_used += size;
    used += heap_block(size); /* mm_mmap's block */
    used -= heap_block(size); /* kheap_held_adjust(size, -1) */
    return size;
}

static void check_bytes(const unsigned char *block, int byte)
{
    for (int i = 0; i < 32; i++)
        assert(block[i] == byte);
}

int main(void)
{
    _sreallocfunc(arena, 32, 0, NULL, HEAP_KER);
    memset(arena + 32, 0x55, 32);
    void *new = _sreallocfunc(arena + 32, 32, 128, grow, HEAP_KER);
    assert(new == arena + 256);
    check_bytes(new, 0x55);
    check_bytes(arena, 0xaa);
    assert(_sreallocfunc(NULL, 0, 32, NULL, HEAP_KER) == arena + 32);

    /* A failed grow of a critical block cannot use VM or free its input. */
    memset(critical, 0x55, 32);
    crit_start = (uintptr_t) critical;
    crit_end = crit_start + sizeof critical - 1;
    assert(!_sreallocfunc(critical, 32, 128, grow, HEAP_KER));
    check_bytes(critical, 0x55);
    assert(!alloc_slock);

    /* The held-bytes count changes inside the call, under the lock, in block
     * sizes: once a free returns, the block is no longer counted, so a hart
     * that takes it again cannot make a reader count it twice.
     */
    static _Alignas(16) unsigned char heap[1024];
    uint64_t before;
    void *a, *b;

    crit_start = ~0UL;
    crit_end = 0;
    ksys_free_list = NULL;
    _sreallocfunc(heap, sizeof heap, 0, NULL, HEAP_KER);
    used = 0;
    a = _sreallocfunc(NULL, 0, 40, NULL, HEAP_KER);
    assert(a && used == 48);
    b = _sreallocfunc(NULL, 0, 1, NULL, HEAP_KER);
    assert(b && used == 48 + sizeof(struct free_entry));
    a = _sreallocfunc(a, 40, 100, NULL, HEAP_KER); /* moves: b sits after it */
    assert(a && used == 112 + sizeof(struct free_entry));
    a = _sreallocfunc(a, 100, 60, NULL, HEAP_KER); /* shrinks in place */
    assert(a && used == 64 + sizeof(struct free_entry));
    before = used;
    _sreallocfunc(b, 1, 0, NULL, HEAP_KER);
    assert(used == before - sizeof(struct free_entry));
    b = _sreallocfunc(NULL, 0, 16, NULL, HEAP_KER);
    assert(b && used == before);
    assert(!_sreallocfunc(NULL, 0, 4096, NULL, HEAP_KER)); /* fails: no count */
    assert(used == before);
    _sreallocfunc(b, 16, 0, NULL, HEAP_KER);
    _sreallocfunc(a, 60, 0, NULL, HEAP_KER);
    assert(used == 0 && !alloc_slock);

    /* Growth: with the free list empty, a request maps more memory and counts
     * only its own block; the rest of the mapping joins the free list
     * uncounted, a later request is served from it without growing, and once
     * both are freed nothing is counted. A growth that fails counts nothing.
     */
    ksys_free_list = NULL;
    used = 0;
    a = _sreallocfunc(NULL, 0, 100, grow_page, HEAP_KER); /* a 112 block */
    assert(a == growth && grow_calls == 1 && used == 112);
    b = _sreallocfunc(NULL, 0, 64, grow_page, HEAP_KER);
    assert(b == growth + 112 && grow_calls == 1 && used == 112 + 64);
    void *c = _sreallocfunc(NULL, 0, 200, grow_page, HEAP_KER); /* 208 */
    assert(c == growth + 256 && grow_calls == 2 && used == 112 + 64 + 208);
    assert(!_sreallocfunc(NULL, 0, 200, grow_page, HEAP_KER));
    assert(grow_calls == 3 && used == 112 + 64 + 208);
    _sreallocfunc(a, 100, 0, NULL, HEAP_KER);
    _sreallocfunc(c, 200, 0, NULL, HEAP_KER);
    _sreallocfunc(b, 64, 0, NULL, HEAP_KER);
    assert(used == 0 && !alloc_slock);
    puts("kernel-alloc: PASS");
    return 0;
}
