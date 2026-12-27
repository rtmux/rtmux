/*
 * Host-side test for the page clear of kext_kpage_zero
 * (kernel/include/page-zero.h).
 *
 * page_zero must leave every byte of its range zero and every byte outside it
 * as it was, whatever the range's alignment and length: the 64-byte passes, the
 * ends memset takes before and after them, and a range too short for one pass.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <stdio.h>
#include <stdlib.h>

#include "page-zero.h"

#define PAGE 4096
#define GUARD 128
#define CHECK(c)                                                        \
    do {                                                                \
        if (!(c)) {                                                     \
            fprintf(stderr, "test-page-zero: line %d: %s\n", __LINE__, \
                    #c);                                                \
            exit(1);                                                    \
        }                                                               \
    } while (0)

/* page_zero stores 8-byte words, so the storage is declared as words and the
 * test fills and reads it through a byte view, which may alias any object.
 */
static _Alignas(64) uint64_t words[(GUARD + 2 * PAGE + GUARD) / sizeof(uint64_t)];
static unsigned char *const buf = (unsigned char *) words;
#define BUF_SIZE sizeof words

/* Fill the buffer with nonzero bytes, clear len bytes at off, and check each
 * byte: zero inside the range, its fill outside it.
 */
static void check_range(size_t off, size_t len)
{
    for (size_t i = 0; i < BUF_SIZE; ++i)
        buf[i] = (unsigned char) (i % 251 + 1);
    page_zero(buf + off, len);
    for (size_t i = 0; i < BUF_SIZE; ++i) {
        if (i >= off && i < off + len) {
            if (buf[i] != 0) {
                fprintf(stderr, "test-page-zero: off %zu len %zu: byte %zu "
                        "not cleared\n", off, len, i);
                exit(1);
            }
        } else if (buf[i] != (unsigned char) (i % 251 + 1)) {
            fprintf(stderr, "test-page-zero: off %zu len %zu: byte %zu "
                    "outside the range changed\n", off, len, i);
            exit(1);
        }
    }
}

int main(void)
{
    unsigned n = 0;

    CHECK((uintptr_t) buf % 64 == 0);

    /* Every start in two steps, every length up to past three steps. */
    for (size_t off = GUARD; off < GUARD + 2 * PAGE_ZERO_STEP; ++off) {
        for (size_t len = 0; len <= 3 * PAGE_ZERO_STEP + 1; ++len, ++n)
            check_range(off, len);
    }

    /* Whole pages, the kernel's case, and a page and its neighbours off by a
     * byte, a word and a step at each end.
     */
    static const size_t offs[] = {0, 1, 7, 8, 63, 64, 65};
    static const size_t lens[] = {PAGE - 64, PAGE - 8, PAGE - 1, PAGE,
                                  PAGE + 1, PAGE + 8, PAGE + 64, 2 * PAGE};

    for (size_t i = 0; i < sizeof offs / sizeof *offs; ++i) {
        for (size_t j = 0; j < sizeof lens / sizeof *lens; ++j, ++n) {
            if (GUARD + offs[i] + lens[j] <= BUF_SIZE)
                check_range(GUARD + offs[i], lens[j]);
        }
    }
    printf("test-page-zero: %u ranges ok\n", n);
    return 0;
}
