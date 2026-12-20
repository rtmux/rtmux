/*
 * Host-side test for pa_pq_in_array (kernel/include/private/pa-pq-op.h), the
 * check that decides whether a quantum pointer roottask hands kext_pa_pq_op or
 * kext_pa_free_info lies in the kernel's quanta array.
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
    return 0;
}
