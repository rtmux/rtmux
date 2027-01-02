/*
 * Host-side test for internal/include/sys/byte-fifo.h: empty and full, copies
 * split across the end of the buffer, FIFO order, short puts on a full FIFO,
 * skipping, peeking, unpublished writes, 2-byte tokens, initialization, and
 * indices that wrap past UINT_MAX.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <assert.h>
#include <limits.h>
#include <stdio.h>

#include "../../internal/include/sys/byte-fifo.h"

#define SIZE 16

static uint8_t storage[SIZE];

static void reset(struct byte_fifo *f, unsigned start)
{
    *f = (struct byte_fifo) BYTE_FIFO_INIT(storage);
    atomic_store(&f->in, start);
    atomic_store(&f->out, start);
    memset(storage, 0xee, sizeof storage);
}

static unsigned fill(const struct byte_fifo *f)
{
    return atomic_load(&f->in) - atomic_load(&f->out);
}

static void test_empty(unsigned start)
{
    struct byte_fifo f;
    uint8_t c = 0x55;

    reset(&f, start);
    assert(byte_fifo_get(&f, &c, 1) == 0);
    assert(c == 0x55);
    assert(byte_fifo_get(&f, &c, 0) == 0);
    assert(byte_fifo_put(&f, &c, 0) == 0);
    assert(fill(&f) == 0);
}

static void test_full(unsigned start)
{
    struct byte_fifo f;
    uint8_t in[SIZE + 5], out[SIZE + 5];

    reset(&f, start);
    for (unsigned i = 0; i < sizeof in; i++)
        in[i] = (uint8_t) (i + 1);
    assert(byte_fifo_put(&f, in, sizeof in) == SIZE);
    assert(fill(&f) == SIZE);

    /* Full: a single byte is refused too. */
    assert(byte_fifo_put(&f, in, 1) == 0);
    assert(fill(&f) == SIZE);

    assert(byte_fifo_get(&f, out, sizeof out) == SIZE);
    for (unsigned i = 0; i < SIZE; i++)
        assert(out[i] == in[i]);
    assert(fill(&f) == 0);
    assert(byte_fifo_get(&f, out, 1) == 0);
}

/* Partial puts and gets that straddle the end of the buffer keep the order. */
static void test_order(unsigned start)
{
    struct byte_fifo f;
    unsigned next_in = 0, next_out = 0;

    reset(&f, start);
    for (unsigned round = 0; round < 200; round++) {
        uint8_t buf[SIZE];
        size_t want = 1 + (round * 7) % SIZE, n;

        for (size_t i = 0; i < want; i++)
            buf[i] = (uint8_t) (next_in + i);
        n = byte_fifo_put(&f, buf, want);
        assert(n == (want < SIZE - (next_in - next_out)
                         ? want
                         : SIZE - (next_in - next_out)));
        next_in += (unsigned) n;

        want = 1 + (round * 5) % SIZE;
        n = byte_fifo_get(&f, buf, want);
        assert(n == (want < next_in - next_out ? want : next_in - next_out));
        for (size_t i = 0; i < n; i++)
            assert(buf[i] == (uint8_t) (next_out + i));
        next_out += (unsigned) n;
        assert(fill(&f) == next_in - next_out);
    }
}

/* in crosses UINT_MAX in the middle of one put, out in the middle of a get. */
static void test_index_wrap(void)
{
    struct byte_fifo f;
    uint8_t buf[SIZE];

    reset(&f, UINT_MAX - 2);
    for (unsigned i = 0; i < 10; i++)
        buf[i] = (uint8_t) (0xa0 + i);
    assert(byte_fifo_put(&f, buf, 10) == 10);
    assert(atomic_load(&f.in) == 7);
    assert(fill(&f) == 10);
    assert(byte_fifo_get(&f, buf, 4) == 4);
    assert(buf[0] == 0xa0 && buf[3] == 0xa3);
    assert(atomic_load(&f.out) == UINT_MAX + 2u);
    assert(byte_fifo_put(&f, buf, SIZE) == SIZE - 6);
    assert(fill(&f) == SIZE);
    assert(byte_fifo_get(&f, buf, 6) == 6);
    assert(buf[0] == 0xa4 && buf[5] == 0xa9);
}

static void test_skip(unsigned start)
{
    struct byte_fifo f;
    uint8_t buf[SIZE];
    unsigned mark;

    reset(&f, start);
    for (unsigned i = 0; i < 6; i++)
        buf[i] = (uint8_t) i;
    assert(byte_fifo_put(&f, buf, 6) == 6);
    mark = atomic_load(&f.in);
    buf[0] = 0x77;
    assert(byte_fifo_put(&f, buf, 1) == 1);

    /* The bytes before the mark go; the one put after it stays. */
    byte_fifo_skip_to(&f, mark);
    assert(fill(&f) == 1);
    assert(byte_fifo_get(&f, buf, SIZE) == 1 && buf[0] == 0x77);

    /* A mark the consumer has already passed does not move out back. */
    byte_fifo_skip_to(&f, mark);
    assert(atomic_load(&f.out) == mark + 1);
    byte_fifo_skip_to(&f, mark - 3);
    assert(atomic_load(&f.out) == mark + 1);
    assert(fill(&f) == 0);

    /* A position past in is refused, one equal to in empties the FIFO. */
    assert(byte_fifo_put(&f, buf, 4) == 4);
    mark = atomic_load(&f.in);
    byte_fifo_skip_to(&f, mark + 1);
    assert(fill(&f) == 4);
    byte_fifo_skip_to(&f, mark + SIZE);
    assert(fill(&f) == 4);
    byte_fifo_skip_to(&f, mark - 2);
    assert(fill(&f) == 2);
    byte_fifo_skip_to(&f, mark);
    assert(fill(&f) == 0 && atomic_load(&f.out) == mark);
    byte_fifo_skip_to(&f, mark);
    assert(atomic_load(&f.out) == mark);
}

/* Room and length track every put, get, prepare, finish and skip. */
static void test_room_len(unsigned start)
{
    struct byte_fifo f;
    uint8_t buf[SIZE] = {0};

    reset(&f, start);
    assert(byte_fifo_room(&f) == SIZE && byte_fifo_len(&f) == 0);
    assert(byte_fifo_put(&f, buf, 5) == 5);
    assert(byte_fifo_room(&f) == SIZE - 5 && byte_fifo_len(&f) == 5);
    byte_fifo_in_prepare(&f, 0, buf, SIZE - 5);
    assert(byte_fifo_room(&f) == SIZE - 5 && byte_fifo_len(&f) == 5);
    byte_fifo_in_finish(&f, SIZE - 5);
    assert(byte_fifo_room(&f) == 0 && byte_fifo_len(&f) == SIZE);
    assert(byte_fifo_skip(&f, 3) == 3);
    assert(byte_fifo_room(&f) == 3 && byte_fifo_len(&f) == SIZE - 3);
    assert(byte_fifo_get(&f, buf, SIZE) == SIZE - 3);
    assert(byte_fifo_room(&f) == SIZE && byte_fifo_len(&f) == 0);
}

/* Copies out at any offset, across the end of the buffer, consume nothing. */
static void test_out_prepare(unsigned start)
{
    struct byte_fifo f;
    uint8_t in[SIZE], out[SIZE];
    size_t advance = (SIZE - 3 - start) & (SIZE - 1);

    reset(&f, start);
    for (unsigned i = 0; i < SIZE; i++)
        in[i] = (uint8_t) (0x30 + i);

    /* Move out to the buffer's last 3 bytes, so the data wraps after them. */
    assert(byte_fifo_put(&f, in, advance) == advance);
    assert(byte_fifo_skip(&f, advance) == advance);
    assert((atomic_load(&f.out) & (SIZE - 1)) == SIZE - 3);
    assert(byte_fifo_put(&f, in, 12) == 12);

    for (size_t off = 0; off <= 12; off++) {
        size_t n;

        memset(out, 0, sizeof out);
        n = byte_fifo_out_prepare(&f, off, out, 4);
        assert(n == (off + 4 <= 12 ? 4 : 12 - off));
        for (size_t i = 0; i < n; i++)
            assert(out[i] == in[off + i]);
    }
    assert(byte_fifo_out_prepare(&f, 13, out, 4) == 0);
    assert(byte_fifo_out_prepare(&f, 0, out, SIZE) == 12);
    assert(byte_fifo_out_prepare(&f, 3, out, 0) == 0);
    assert(byte_fifo_len(&f) == 12);

    /* A skip moves the base of the offsets, and frees at most what is there. */
    assert(byte_fifo_skip(&f, 5) == 5);
    assert(byte_fifo_out_prepare(&f, 0, out, 1) == 1 && out[0] == in[5]);
    assert(byte_fifo_skip(&f, SIZE) == 7);
    assert(byte_fifo_len(&f) == 0 && byte_fifo_skip(&f, 1) == 0);
    assert(byte_fifo_out_prepare(&f, 0, out, 1) == 0);
}

/* Bytes copied in stay invisible, at any offset and in any order, until one
 * finish hands them all over.
 */
static void test_in_prepare_finish(unsigned start)
{
    struct byte_fifo f;
    uint8_t buf[SIZE];

    reset(&f, start);
    assert(byte_fifo_put(&f, "ab", 2) == 2);
    assert(byte_fifo_skip(&f, 2) == 2);

    /* Last part first, then the start: position, not call order, counts. */
    byte_fifo_in_prepare(&f, 4, "efghijklmnop", 12);
    byte_fifo_in_prepare(&f, 0, "abcd", 4);
    assert(byte_fifo_len(&f) == 0);
    assert(byte_fifo_get(&f, buf, SIZE) == 0);
    assert(byte_fifo_out_prepare(&f, 0, buf, SIZE) == 0);

    /* Bytes copied in past what is published stay hidden. */
    byte_fifo_in_finish(&f, 10);
    assert(byte_fifo_len(&f) == 10);
    assert(byte_fifo_get(&f, buf, SIZE) == 10);
    assert(memcmp(buf, "abcdefghij", 10) == 0);
    byte_fifo_in_finish(&f, 6);
    assert(byte_fifo_get(&f, buf, SIZE) == 6);
    assert(memcmp(buf, "klmnop", 6) == 0);

    /* A finish of nothing changes nothing. */
    byte_fifo_in_finish(&f, 0);
    assert(byte_fifo_len(&f) == 0 && byte_fifo_room(&f) == SIZE);
}

/* 16-bit tokens stored as 2 bytes each: a line goes in one token at a time and
 * is published whole, then is read token by token and consumed in pairs. With
 * an odd start some tokens straddle the end of the buffer.
 */
static void test_tokens(unsigned start)
{
    struct byte_fifo f;
    uint16_t tok;

    reset(&f, start);
    for (unsigned round = 0; round < 50; round++) {
        size_t n = 1 + round % (SIZE / 2);

        assert(byte_fifo_room(&f) >= 2 * n);
        for (size_t i = 0; i < n; i++) {
            tok = (uint16_t) (0x100 * round + i + 0x8000);
            byte_fifo_in_prepare(&f, 2 * i, &tok, sizeof tok);
            assert(byte_fifo_len(&f) == 0);
        }
        byte_fifo_in_finish(&f, 2 * n);
        assert(byte_fifo_len(&f) == 2 * n);
        for (size_t i = 0; i < n; i++) {
            assert(byte_fifo_out_prepare(&f, 2 * i, &tok, sizeof tok) ==
                   sizeof tok);
            assert(tok == (uint16_t) (0x100 * round + i + 0x8000));
        }
        assert(byte_fifo_out_prepare(&f, 2 * n, &tok, sizeof tok) == 0);
        byte_fifo_out_finish(&f, 2 * n);
        assert(byte_fifo_len(&f) == 0 && byte_fifo_room(&f) == SIZE);
    }
}

static void test_init(void)
{
    static uint8_t other[SIZE * 2];
    struct byte_fifo f;
    uint8_t buf[SIZE * 2];

    memset(&f, 0x5a, sizeof f);
    byte_fifo_init(&f, other, sizeof other);
    assert(fill(&f) == 0 && f.mask == sizeof other - 1);
    for (unsigned i = 0; i < sizeof buf; i++)
        buf[i] = (uint8_t) i;
    assert(byte_fifo_put(&f, buf, sizeof buf) == sizeof buf);
    assert(byte_fifo_get(&f, buf, sizeof buf) == sizeof buf);
    assert(buf[0] == 0 && buf[sizeof buf - 1] == sizeof buf - 1);
}

int main(void)
{
    static const unsigned starts[] = {0, 5, UINT_MAX - 3, UINT_MAX};

    for (unsigned i = 0; i < sizeof starts / sizeof starts[0]; i++) {
        test_empty(starts[i]);
        test_full(starts[i]);
        test_order(starts[i]);
        test_skip(starts[i]);
        test_room_len(starts[i]);
        test_out_prepare(starts[i]);
        test_in_prepare_finish(starts[i]);
        test_tokens(starts[i]);
    }
    test_index_wrap();
    test_init();
    printf("byte-fifo: all tests passed\n");
    return 0;
}
