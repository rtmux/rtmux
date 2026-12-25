/* SPDX-License-Identifier: Apache-2.0 */
/*
 * Host-side tests for the TOD-to-monotonic deadline conversion the timer wheel
 * arms the boot hart with (kernel/time/tod-deadline.h). clock_settime stores
 * nsec_tod_adjust as new TOD minus the counter, so a TOD set below the time
 * since boot wraps it. A future deadline must still map to its monotonic time:
 * mapped to 0, it reads overdue and the idle boot hart polls until it fires.
 */
#include <assert.h>
#include <stdint.h>
#include <stdio.h>

#include "../../kernel/time/tod-deadline.h"

#define SEC 1000000000ULL

int main(void)
{
    /* Ordinary offset: TOD far above the counter. */
    uint64_t adj = 1700000000ULL * SEC - 5 * SEC;
    assert(tod_deadline_mono(adj + 7 * SEC, adj) == 7 * SEC);
    assert(tod_deadline_mono(adj, adj) == 0);
    assert(tod_deadline_mono(3 * SEC, adj) == 0); /* long past */

    /* TOD stepped to 1 s while the counter reads 10 s: adj wraps. */
    uint64_t now = 10 * SEC;
    adj = 1 * SEC - now;
    assert(tod_deadline_mono(2 * SEC, adj) == 11 * SEC);
    assert(tod_deadline_mono(1 * SEC, adj) == now);
    /* A deadline below the new TOD maps below now, so it reads overdue. */
    assert(tod_deadline_mono(0, adj) == now - 1 * SEC);

    /* An offset of zero passes deadlines through, however far out. */
    assert(tod_deadline_mono(42, 0) == 42);
    assert(tod_deadline_mono(0, 0) == 0);
    assert(tod_deadline_mono((1ULL << 63) + 5, 0) == (1ULL << 63) + 5);

    /* Past the end of the counter it stops there rather than wrapping. */
    assert(tod_deadline_mono(~0ULL - 1, adj) == ~0ULL);

    /* It never decreases with the deadline (the timer wheel's slots are
     * sorted by TOD deadline and read in the monotonic timebase), for an
     * ordinary, a zero and a wrapped offset, across both 2^63 boundaries.
     */
    {
        static const uint64_t adjs[] = {1700000000ULL * SEC, 0,
                                        1 * SEC - 10 * SEC};
        static const uint64_t ds[] = {0,
                                      1 * SEC,
                                      1700000000ULL * SEC,
                                      (1ULL << 63) - 1,
                                      1ULL << 63,
                                      (1ULL << 63) + 1700000000ULL * SEC,
                                      ~0ULL - 10 * SEC,
                                      ~0ULL};

        for (unsigned a = 0; a < sizeof adjs / sizeof adjs[0]; a++)
            for (unsigned i = 1; i < sizeof ds / sizeof ds[0]; i++)
                assert(tod_deadline_mono(ds[i - 1], adjs[a]) <=
                       tod_deadline_mono(ds[i], adjs[a]));
    }

    printf("tod-deadline-test: ok\n");
    return 0;
}
