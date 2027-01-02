/*
 * The raw RX ring of the serial service: a single-producer, single-consumer
 * byte ring between the interrupt thread, which puts the bytes it drains from
 * the UART, and the dispatch thread, which gets them for the line discipline.
 * The two may run on different harts.
 *
 * The indices run free and wrap at UINT_MAX; a slot is the index modulo the
 * size, which stays continuous across that wrap only when the size is a power
 * of two. Each side owns one index: it reads its own relaxed, loads the other's
 * with acquire before it touches a slot, and publishes its own with release
 * after. The release of rx_head after the slot store, paired with the
 * consumer's acquire, keeps the consumer from reading a slot before the byte
 * lands; the release of rx_tail after the slot load, paired with the producer's
 * acquire, keeps the producer from overwriting a slot the consumer has not yet
 * read (tests/litmus/serial-rx-mp.litmus and serial-rx-reuse.litmus).
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef DEV_SERIAL_COMMON_RX_RING_H
#define DEV_SERIAL_COMMON_RX_RING_H

#include <limits.h>
#include <stdint.h>

#ifndef RTMUX_SERIAL_RXBUF_SIZE
#define RTMUX_SERIAL_RXBUF_SIZE 256
#endif
#define RX_RING_SIZE (RTMUX_SERIAL_RXBUF_SIZE)

/* The fill level head - tail must also reach the size without wrapping. */
_Static_assert(RX_RING_SIZE > 0 && (RX_RING_SIZE & (RX_RING_SIZE - 1)) == 0 &&
                   RX_RING_SIZE <= UINT_MAX / 2 + 1,
               "RTMUX_SERIAL_RXBUF_SIZE must be a nonzero power of two");

struct rx_ring {
    uint8_t buf[RX_RING_SIZE];
    unsigned head; /* written by the producer only */
    unsigned tail; /* written by the consumer only */
};

/* Producer: queue c.
 *
 * Returns 0, or -1 when the ring is full and c is dropped.
 */
static inline int rx_ring_put(struct rx_ring *r, uint8_t c)
{
    unsigned head = __atomic_load_n(&r->head, __ATOMIC_RELAXED);
    unsigned tail = __atomic_load_n(&r->tail, __ATOMIC_ACQUIRE);

    if (head - tail >= RX_RING_SIZE)
        return -1;
    r->buf[head % RX_RING_SIZE] = c;
    __atomic_store_n(&r->head, head + 1, __ATOMIC_RELEASE);
    return 0;
}

/* Consumer: the oldest byte, or -1 when the ring is empty. */
static inline int rx_ring_get(struct rx_ring *r)
{
    unsigned tail = __atomic_load_n(&r->tail, __ATOMIC_RELAXED);
    unsigned head = __atomic_load_n(&r->head, __ATOMIC_ACQUIRE);
    uint8_t c;

    if (head == tail)
        return -1;
    c = r->buf[tail % RX_RING_SIZE];
    __atomic_store_n(&r->tail, tail + 1, __ATOMIC_RELEASE);
    return c;
}

#endif /* DEV_SERIAL_COMMON_RX_RING_H */
