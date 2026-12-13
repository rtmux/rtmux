/*
 * Host-side test for the merge of new bytes into a page that is being stored to
 * (kernel/include/page-merge.h).
 *
 * The rule under test: a byte of the range that equals its byte in base becomes
 * the one in new; every other byte, in the range or out of it, keeps what it
 * has, also when it is stored while the merge runs.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "page-merge.h"

#define PAGE 4096
#define CHECK(c)                                                         \
    do {                                                                 \
        if (!(c)) {                                                      \
            fprintf(stderr, "test-page-merge: line %d: %s\n", __LINE__, \
                    #c);                                                 \
            exit(1);                                                     \
        }                                                                \
    } while (0)

static _Alignas(8) unsigned char page[PAGE + 16];
static unsigned char want[PAGE + 16], base[PAGE], new[PAGE];

/* One merge of random bytes, base and new from few values so that equal bytes
 * are common, against the rule written out byte by byte.
 */
static void random_merge(size_t off, size_t len, int with_base, int with_new)
{
    for (size_t i = 0; i < sizeof page; ++i)
        page[i] = want[i] = (unsigned char) (rand() % 3 * 0x80);
    for (size_t i = 0; i < len; ++i) {
        base[i] = (unsigned char) (rand() % 3 * 0x80);
        new[i] = (unsigned char) (rand() % 256);
        if (page[off + i] == (with_base ? base[i] : 0))
            want[off + i] = with_new ? new[i] : 0;
    }
    CHECK(page_merge(page + off, with_base ? base : NULL, with_new ? new : NULL,
                     len, len) == len);
    CHECK(!memcmp(page, want, sizeof page));
}

static void test_edges(void)
{
    for (size_t off = 0; off < 9; ++off)
        for (size_t len = 0; len < 35; ++len)
            for (int how = 0; how < 4; ++how)
                for (int i = 0; i < 8; ++i)
                    random_merge(off, len, how & 1, how & 2);
    for (int how = 0; how < 4; ++how) {
        random_merge(0, PAGE, how & 1, how & 2);
        random_merge(100, PAGE - 100, how & 1, how & 2);
    }
}

/* Every pair of byte values, beside neighbours that differ, so that no carry or
 * borrow crosses from one byte to the next.
 */
static void test_bytes(void)
{
    for (unsigned cur = 0; cur < 256; ++cur)
        for (unsigned b = 0; b < 256; ++b) {
            /* byte 3 is the pair; the others differ, or are equal */
            uint64_t c = UINT64_C(0xff00ff0000ff00ff) | (uint64_t) cur << 24;
            uint64_t s = UINT64_C(0xff01fe0000fe0100) | (uint64_t) b << 24;
            uint64_t n = UINT64_C(0x1122334455667788), w = 0;

            for (int i = 0; i < 64; i += 8)
                w |= ((c >> i & 0xff) == (s >> i & 0xff) ? n : c) &
                     UINT64_C(0xff) << i;
            CHECK(page_merge_word(c, s, n, ~UINT64_C(0)) == w);
            CHECK(page_merge_word(c, s, n, 0) == c);
        }
}

/* The tries bound the words changed, and the words nothing changes in are
 * free.
 */
static void test_tries(void)
{
    memset(page, 0, sizeof page);
    memset(new, 'n', sizeof new);
    CHECK(page_merge(page, NULL, new, 64, 3) == 24);
    CHECK(page[23] == 'n' && page[24] == 0);
    CHECK(page_merge(page, NULL, new, 64, 5) == 64);
    CHECK(page_merge(page, NULL, new, 64, 0) == 64);
    CHECK(page[63] == 'n' && page[64] == 0);
}

/* A thread stores to every second byte, a byte at a time, while the others are
 * merged: no store is lost and every other byte takes its new value.
 */
static atomic_int round_no, stored;
static int rounds = 3000;

static void *storer(void *arg)
{
    for (int r = 1; r <= rounds; ++r) {
        while (atomic_load(&round_no) != r)
            ;
        for (size_t i = 0; i < PAGE; i += 2)
            __atomic_store_n(&page[i], 's', __ATOMIC_RELAXED);
        atomic_store(&stored, r);
    }
    return arg;
}

static void test_concurrent(void)
{
    pthread_t t;

    CHECK(pthread_create(&t, NULL, storer, NULL) == 0);
    memset(new, 'n', sizeof new);
    for (int r = 1; r <= rounds; ++r) {
        size_t done = 0;

        memset(page, 'b', PAGE);
        memset(base, 'b', PAGE);
        atomic_store(&round_no, r);
        while (done < PAGE)
            done += page_merge(page + done, base + done, new + done,
                               PAGE - done, 64);
        while (atomic_load(&stored) != r)
            ;
        for (size_t i = 0; i < PAGE; ++i)
            CHECK(page[i] == (i & 1 ? 'n' : 's'));
    }
    CHECK(pthread_join(t, NULL) == 0);
}

/* A merge beside a thread that stores to one byte of a word without a pause
 * keeps that byte and writes the others, and a bounded merge always returns. The
 * thread may win for long, so it is stopped should many calls change nothing.
 */
static atomic_int hammer_stop;

static void *hammer(void *arg)
{
    for (unsigned char v = 0; !atomic_load(&hammer_stop); ++v)
        __atomic_store_n(&page[12], v | 0x80, __ATOMIC_RELAXED);
    return arg;
}

static void test_hammered(void)
{
    pthread_t t;
    long stalls = 0;

    memset(page, 'b', PAGE);
    memset(base, 'b', PAGE);
    memset(new, 'n', PAGE);
    page[12] = 0x80;
    CHECK(pthread_create(&t, NULL, hammer, NULL) == 0);
    for (size_t done = 0, n; done < 64; done += n) {
        n = page_merge(page + done, base + done, new + done, 64 - done, 64);
        if (n == 0 && ++stalls == 1000000)
            atomic_store(&hammer_stop, 1);
    }
    atomic_store(&hammer_stop, 1);
    CHECK(pthread_join(t, NULL) == 0);
    for (size_t i = 0; i < 64; ++i)
        CHECK(i == 12 ? page[i] >= 0x80 : page[i] == 'n');
}

int main(void)
{
    test_edges();
    test_bytes();
    test_tries();
    test_concurrent();
    test_hammered();
    return 0;
}
