/*
 * SPDX-License-Identifier: Apache-2.0
 *
 * Exercise the real libc allocator over the real roottask heap with bounded,
 * successful 248-byte allocations, the largest request that fits the 256-byte
 * allocator block an fd object uses. This is a host behavior control; the RV64
 * ELF layout is checked separately and this is not an occupancy measurement.
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mallocstats.h>

#include "heap-stats.h"
#include "malloc-core.h"

_Static_assert(sizeof(void *) == 8 && sizeof(long) == 8,
               "fdmem allocation control requires an LP64 host");

enum { SAMPLES = 64, REQUEST = 248, MIN_BLOCK = 256 };

static int compare_ptrs(const void *a, const void *b)
{
    uintptr_t x = *(const uintptr_t *) a;
    uintptr_t y = *(const uintptr_t *) b;

    return (x > y) - (x < y);
}

int main(void)
{
    void *blocks[SAMPLES];
    uintptr_t addresses[SAMPLES];
    struct roottask_heap_stats before, after;
    struct __rtmux_mallocstats stats_before, stats_after;

    __crt_mallocstats(&stats_before);
    roottask_heap_stats(&before);
    for (unsigned i = 0; i < SAMPLES; i++) {
        blocks[i] = __crt_malloc(REQUEST);
        if (!blocks[i]) {
            fprintf(stderr, "fdmem-allocation: bounded allocation failed\n");
            return 1;
        }
        addresses[i] = (uintptr_t) blocks[i];
    }
    roottask_heap_stats(&after);
    __crt_mallocstats(&stats_after);
    if (stats_after.bytes_in_use - stats_before.bytes_in_use !=
        (unsigned long long) SAMPLES * REQUEST) {
        fprintf(stderr, "fdmem-allocation: unexpected usable-size class\n");
        return 1;
    }
    if (after.used <= before.used) {
        fprintf(stderr, "fdmem-allocation: no roottask backing recorded\n");
        return 1;
    }
    qsort(addresses, SAMPLES, sizeof addresses[0], compare_ptrs);
    for (unsigned i = 1; i < SAMPLES; i++) {
        if (addresses[i] - addresses[i - 1] < MIN_BLOCK) {
            fprintf(stderr, "fdmem-allocation: 248-byte blocks overlap the "
                            "documented 256-byte spacing\n");
            return 1;
        }
    }
    for (unsigned i = 0; i < SAMPLES; i++)
        __crt_free(blocks[i]);
    puts("fdmem-allocation: 64 bounded allocations use distinct blocks at least 256 bytes apart");
    return 0;
}
