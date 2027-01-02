/*
 * Host-side test for the serial service's raw RX ring
 * (userland/dev-serial-common/rx-ring.h).
 *
 * The ring must report empty and full, drop the byte put into a full ring, and
 * keep the bytes in order across the wrap of its free-running indices. The last
 * case runs the producer and the consumer on two threads, as the interrupt
 * thread and the dispatch thread do; built with ThreadSanitizer it must run
 * without a report, and over a copy of the header with every acquire and
 * release weakened to relaxed it must get one (run-serial-rx-ring-tsan.sh).
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <limits.h>
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>

#include "rx-ring.h"

#if defined(__SANITIZE_THREAD__)
#define TSAN_BUILD 1
#elif defined(__has_feature)
#if __has_feature(thread_sanitizer)
#define TSAN_BUILD 1
#endif
#endif
#ifndef TSAN_BUILD
#define TSAN_BUILD 0
#endif

#define CHECK(c)                                                             \
    do {                                                                     \
        if (!(c)) {                                                          \
            fprintf(stderr, "test-serial-rx-ring: line %d: %s\n", __LINE__, \
                    #c);                                                     \
            exit(1);                                                         \
        }                                                                    \
    } while (0)

/* The byte sent as the seq-th of a stream; 251 is prime, so the pattern does
 * not repeat with the ring size.
 */
static uint8_t pattern(unsigned long seq)
{
    return (uint8_t) (seq % 251);
}

static void ring_start(struct rx_ring *r, unsigned index)
{
    r->head = index;
    r->tail = index;
}

static void test_empty(void)
{
    static struct rx_ring r;

    CHECK(rx_ring_get(&r) == -1);
    CHECK(rx_ring_put(&r, 'a') == 0);
    CHECK(rx_ring_get(&r) == 'a');
    CHECK(rx_ring_get(&r) == -1);
}

/* Fill the ring from index start, check that one more byte is dropped, then
 * drain it and check that the dropped byte never comes out.
 */
static void test_full(unsigned start)
{
    static struct rx_ring r;

    ring_start(&r, start);
    for (unsigned i = 0; i < RX_RING_SIZE; i++)
        CHECK(rx_ring_put(&r, pattern(i)) == 0);
    CHECK(rx_ring_put(&r, 0xff) == -1);
    CHECK(r.head - r.tail == RX_RING_SIZE);
    for (unsigned i = 0; i < RX_RING_SIZE; i++)
        CHECK(rx_ring_get(&r) == pattern(i));
    CHECK(rx_ring_get(&r) == -1);
    /* The slot the dropped byte would have taken is reusable. */
    CHECK(rx_ring_put(&r, 0x5a) == 0);
    CHECK(rx_ring_get(&r) == 0x5a);
    CHECK(rx_ring_get(&r) == -1);
}

/* 100 000 bytes in order, put and got in bursts of changing length, from
 * indices that wrap at UINT_MAX part way through.
 */
static void test_wrap(void)
{
    static struct rx_ring r;
    const unsigned long total = 100000;
    const unsigned start = UINT_MAX - 50000;
    unsigned long sent = 0, got = 0;
    unsigned burst = 1;

    ring_start(&r, start);
    while (got < total) {
        for (unsigned i = 0; i < burst && sent < total; i++) {
            if (rx_ring_put(&r, pattern(sent)) != 0)
                break;
            sent++;
        }
        for (unsigned i = 0; i < (burst * 7) % RX_RING_SIZE + 1 && got < sent; i++) {
            int c = rx_ring_get(&r);
            CHECK(c == pattern(got));
            got++;
        }
        burst = burst * 5 % (RX_RING_SIZE + 3) + 1;
    }
    CHECK(rx_ring_get(&r) == -1);
    CHECK(r.head == (unsigned) (start + total));
    CHECK(r.head < start); /* the indices did wrap */
}

#define THREAD_BYTES 1000000UL
/* Enough to reuse every slot many times, so a freed slot's handoff is run. */
_Static_assert(THREAD_BYTES >= 16UL * RX_RING_SIZE,
               "the threaded case must wrap the ring");

static struct rx_ring shared;

static void *producer(void *arg)
{
    (void) arg;
    for (unsigned long seq = 0; seq < THREAD_BYTES; seq++)
        while (rx_ring_put(&shared, pattern(seq)) != 0)
            sched_yield();
    return NULL;
}

/* The producer and the consumer on two threads, the indices wrapping part way
 * through; the consumer checks every byte.
 */
static void test_threads(void)
{
    pthread_t tid;

    ring_start(&shared, UINT_MAX - THREAD_BYTES / 2);
    CHECK(pthread_create(&tid, NULL, producer, NULL) == 0);
    for (unsigned long seq = 0; seq < THREAD_BYTES; seq++) {
        int c;
        while ((c = rx_ring_get(&shared)) < 0)
            sched_yield();
        if (c != pattern(seq)) {
            fprintf(stderr, "test-serial-rx-ring: byte %lu is %d, not %d\n",
                    seq, c, pattern(seq));
            exit(1);
        }
    }
    CHECK(pthread_join(tid, NULL) == 0);
    CHECK(rx_ring_get(&shared) == -1);
}

int main(void)
{
    /* Tells run-serial-rx-ring-tsan.sh that the test started, and whether
     * under ThreadSanitizer.
     */
    printf("serial-rx-ring-test: start%s\n", TSAN_BUILD ? " (tsan)" : "");
    fflush(stdout);
    test_empty();
    test_full(0);
    test_full(UINT_MAX - RX_RING_SIZE / 2);
    test_wrap();
    test_threads();
    printf("serial-rx-ring-test: OK\n");
    return 0;
}
