/* SPDX-License-Identifier: Apache-2.0 */
/*
 * The kernel's memmove and memcpy (kernel/startup/lib/mem.c), which move whole
 * words where both ends share alignment: every pair of alignments with every
 * length through the byte head, the words and the byte tail, apart from each
 * other and overlapping by every distance in both directions. Each copy is
 * compared, over the whole buffer, with what a copy through a second buffer
 * gives, so a byte changed outside the destination shows too.
 */
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* The functions under test, beside the host's own. */
#define memset kernel_memset
#define memcmp kernel_memcmp
#define memmove kernel_memmove
#define memcpy kernel_memcpy
#define memccpy kernel_memccpy
#define strncmp kernel_strncmp
#define strncpy kernel_strncpy
#define strlen kernel_strlen
#define strcmp kernel_strcmp
#define strcpy kernel_strcpy
#include "../../kernel/startup/lib/mem.c"
#undef memset
#undef memcmp
#undef memmove
#undef memcpy
#undef memccpy
#undef strncmp
#undef strncpy
#undef strlen
#undef strcmp
#undef strcpy

#define GUARD 32
#define SMALL 80
#define LARGE 4104
#define BUF_MAX (2 * (GUARD + 8 + LARGE) + GUARD)

typedef void *copy_fn(void *, const void *, size_t);

static _Alignas(64) unsigned char fill[BUF_MAX], buf[BUF_MAX], want[BUF_MAX];
static unsigned copies;

static void check(const char *name, copy_fn *fn, size_t to, size_t from, size_t len)
{
    size_t size = (to > from ? to : from) + len + GUARD;
    void *ret;

    if (size > BUF_MAX) {
        fprintf(stderr, "test-kernel-copy: %zu bytes do not fit\n", size);
        exit(1);
    }
    memcpy(buf, fill, size);
    memcpy(want, fill, size);
    memcpy(want + to, fill + from, len);
    ret = fn(buf + to, buf + from, len);
    copies++;
    if (ret != buf + to) {
        fprintf(stderr, "test-kernel-copy: %s returned the wrong pointer\n", name);
        exit(1);
    }
    for (size_t i = 0; i < size; i++) {
        if (buf[i] != want[i]) {
            fprintf(stderr,
                    "test-kernel-copy: %s of %zu bytes from %zu to %zu: byte %zu "
                    "is %#x, not %#x\n",
                    name, len, from, to, i, buf[i], want[i]);
            exit(1);
        }
    }
}

/* Each pair of alignments, each end below the other in turn. */
static void check_apart(size_t len)
{
    size_t far = (GUARD + 8 + len + GUARD + 7) & ~(size_t) 7;

    for (size_t a = 0; a < 8; a++) {
        for (size_t b = 0; b < 8; b++) {
            check("memcpy", kernel_memcpy, GUARD + a, far + b, len);
            check("memcpy", kernel_memcpy, far + a, GUARD + b, len);
            check("memmove", kernel_memmove, GUARD + a, far + b, len);
            check("memmove", kernel_memmove, far + a, GUARD + b, len);
        }
    }
}

/* Every source alignment, the destination up to reach bytes to either side. */
static void check_overlap(size_t len, size_t reach)
{
    for (size_t a = 0; a < 8; a++) {
        for (size_t by = 0; by <= reach; by++) {
            check("memmove", kernel_memmove, GUARD + a, GUARD + a + by, len);
            check("memmove", kernel_memmove, GUARD + a + by, GUARD + a, len);
        }
    }
}

int main(void)
{
    static const size_t large[] = {255, 256, 1000, 2048, 4095, 4096, LARGE};
    uint32_t x = 1;

    /* No period a misplaced copy could hide in. */
    for (size_t i = 0; i < BUF_MAX; i++) {
        x = x * 1103515245u + 12345u;
        fill[i] = (unsigned char) (x >> 16);
    }

    for (size_t len = 0; len <= SMALL; len++) {
        check_apart(len);
        check_overlap(len, len + 1);
    }
    for (size_t i = 0; i < sizeof large / sizeof *large; i++) {
        check_apart(large[i]);
        check_overlap(large[i], 24);
    }
    printf("test-kernel-copy: %u copies ok\n", copies);
    return 0;
}
