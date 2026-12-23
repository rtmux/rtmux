/*
 * Host-side test for pa_pq_in_array and pa_pq_range_in_array
 * (kernel/include/private/pa-pq-op.h), the checks that decide whether a quantum
 * pointer roottask hands kext_pa_pq_op or kext_pa_free_info lies in the
 * kernel's quanta array, and whether a run of quanta from it does.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <assert.h>
#include <stdint.h>

#include "private/pa-pq-op.h"

struct quantum {
    void *a, *b;
    int32_t run;
    uint16_t blk, flags;
};

int main(void)
{
    static struct quantum q[4];
    const uintptr_t base = (uintptr_t) q;
    const size_t sz = sizeof q[0];

    for (int i = 0; i < 4; i++)
        assert(pa_pq_in_array(base, 4, sz, (uintptr_t) &q[i]));

    /* One past the end, below the start (the offset wraps), and mid-element. */
    assert(!pa_pq_in_array(base, 4, sz, (uintptr_t) &q[4]));
    assert(!pa_pq_in_array(base, 4, sz, base - sz));
    assert(!pa_pq_in_array(base, 4, sz, base - 1));
    assert(!pa_pq_in_array(base, 4, sz, (uintptr_t) &q[1] + 4));
    assert(!pa_pq_in_array(base, 4, sz, (uintptr_t) &q[3].flags));

    /* An empty array holds nothing, and a far address is not in it. */
    assert(!pa_pq_in_array(base, 0, sz, base));
    assert(!pa_pq_in_array(base, 4, sz, UINTPTR_MAX & ~(uintptr_t) 7));

    /* A run is in when it ends at or before the end of the array: every start,
     * every length up to what is left.
     */
    for (size_t i = 0; i < 4; i++) {
        for (size_t n = 0; n <= 4 - i; n++)
            assert(pa_pq_range_in_array(base, 4, sz, (uintptr_t) &q[i], n));
        assert(!pa_pq_range_in_array(base, 4, sz, (uintptr_t) &q[i], 4 - i + 1));
    }

    /* The last quantum alone, and one more than it. */
    assert(pa_pq_range_in_array(base, 4, sz, (uintptr_t) &q[3], 1));
    assert(!pa_pq_range_in_array(base, 4, sz, (uintptr_t) &q[3], 2));

    /* A start outside the array or off a boundary is out whatever the length. */
    assert(!pa_pq_range_in_array(base, 4, sz, (uintptr_t) &q[4], 0));
    assert(!pa_pq_range_in_array(base, 4, sz, base - sz, 1));
    assert(!pa_pq_range_in_array(base, 4, sz, base + 1, 1));
    assert(!pa_pq_range_in_array(base, 0, sz, base, 0));

    /* A length that would wrap start + n * sz, or the sum of index and length,
     * is out: no sum is formed.
     */
    assert(!pa_pq_range_in_array(base, 4, sz, base, SIZE_MAX));
    assert(!pa_pq_range_in_array(base, 4, sz, base, SIZE_MAX / sz + 1));
    assert(!pa_pq_range_in_array(base, 4, sz, (uintptr_t) &q[3], SIZE_MAX));
    assert(!pa_pq_range_in_array(base, 4, sz, base, (size_t) 1 << 63));

    /* An array at the top of the address space does not wrap either. */
    assert(pa_pq_range_in_array(UINTPTR_MAX - 4 * sz + 1 - 7, 4, sz,
                                UINTPTR_MAX - 4 * sz + 1 - 7 + 3 * sz, 1));
    assert(!pa_pq_range_in_array(UINTPTR_MAX - 4 * sz + 1 - 7, 4, sz,
                                 UINTPTR_MAX - 4 * sz + 1 - 7 + 3 * sz, 2));
    return 0;
}
