/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/* map-churn: anonymous and device memory mapped over, unmapped and punched in
 * an order that is random but the same each run, in a window of pages that all
 * belong to the process's one anonymous object. roottask keeps that object's
 * runs as a list and an index of it, both changed by each step; a wrong one
 * would give a mapping another's page, or free a page in use. So each page
 * mapped must read as zero first, and each page kept must hold what was written
 * to it. The device pages (MAP_PHYS) are never touched: they are there for the
 * runs roottask describes itself, which it splits in another way.
 */

#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>

#include "test.h"

#define MC_PAGE 4096UL
#define MC_PAGES 256
#define MC_STEPS 1500
#define MC_RUN 12 /* the most pages a step takes */
#define MC_DEVICE 0x10000000L /* the virt board's UART and what follows it */

enum { MC_FREE = 0, MC_PHYS = 1, MC_TAG = 2 };

static uint32_t mc_seed;

static unsigned mc_rand(unsigned n)
{
    mc_seed = mc_seed * 1664525U + 1013904223U;
    return (mc_seed >> 8) % n;
}

/* Each page kept holds its tag at both ends: the first that does not, or -1. */
static int mc_wrong(const char *base, const uint64_t *tag)
{
    for (int i = 0; i < MC_PAGES; i++) {
        const volatile uint64_t *p =
            (const void *) (base + (size_t) i * MC_PAGE);

        if (tag[i] >= MC_TAG &&
            (p[0] != tag[i] || p[MC_PAGE / sizeof *p - 1] != tag[i]))
            return i;
    }
    return -1;
}

void test_map_churn(void)
{
    static uint64_t tag[MC_PAGES];
    const char *bad = NULL;
    int step, phys = 0;
    char *base = mmap(NULL, MC_PAGES * MC_PAGE, PROT_NONE,
                      MAP_PRIVATE | MAP_ANON, NOFD, 0);

    printf("[map_churn]\n");
    if (base == MAP_FAILED) {
        test_fail("map_churn", "no window");
        return;
    }
    memset(tag, 0, sizeof tag);
    (void) munmap(base, MC_PAGES * MC_PAGE);
    mc_seed = 1;
    for (step = 0; step < MC_STEPS && !bad; step++) {
        unsigned at = mc_rand(MC_PAGES), n = 1 + mc_rand(MC_RUN);
        unsigned what = mc_rand(8);
        char *p = base + at * MC_PAGE;
        size_t len;

        if (n > MC_PAGES - at)
            n = MC_PAGES - at;
        len = n * MC_PAGE;
        if (what < 4) {
            if (munmap(p, len) != 0)
                bad = "munmap failed";
            for (unsigned i = at; i < at + n; i++)
                tag[i] = MC_FREE;
        } else if (what == 4) {
            if (mmap(p, len, PROT_READ | PROT_NOCACHE,
                     MAP_PHYS | MAP_SHARED | MAP_FIXED, NOFD,
                     MC_DEVICE) != p)
                bad = "mmap of device memory failed";
            for (unsigned i = at; i < at + n; i++)
                tag[i] = MC_PHYS;
            phys++;
        } else {
            if (mmap(p, len, PROT_READ | PROT_WRITE,
                     MAP_PRIVATE | MAP_ANON | MAP_FIXED, NOFD, 0) != p) {
                bad = "mmap failed";
                break;
            }
            for (unsigned i = at; i < at + n; i++) {
                uint64_t *q = (void *) (base + i * MC_PAGE);

                if (q[0] || q[MC_PAGE / sizeof *q - 1])
                    bad = "a page mapped was not zero";
                tag[i] = MC_TAG + (uint64_t) step * MC_PAGES + i;
                q[0] = q[MC_PAGE / sizeof *q - 1] = tag[i];
            }
        }
        if (!bad && mc_wrong(base, tag) >= 0)
            bad = "a page kept lost what it held";
    }
    if (munmap(base, MC_PAGES * MC_PAGE) != 0 && !bad)
        bad = "the last munmap failed";
    if (bad) {
        printf("map-churn: step %d\n", step);
        test_fail("map_churn", bad);
    } else {
        printf("map-churn: %d steps, %d of device memory\n", step, phys);
        test_ok("map_churn");
    }
}
