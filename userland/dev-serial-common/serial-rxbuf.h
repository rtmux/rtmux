/*
 * Shared raw RX ring for user-space serial drivers.
 *
 * The IST writes bytes with rxbuf_push(); the dispatch thread consumes bytes
 * through rxbuf_get() before the terminal line discipline cooks them.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef RTMUX_DEVC_COMMON_SERIAL_RXBUF_H
#define RTMUX_DEVC_COMMON_SERIAL_RXBUF_H

#include <stdint.h>
#include <stdatomic.h>

#define RTMUX_SERIAL_RXBUF_SIZE 256

static uint8_t rxbuf[RTMUX_SERIAL_RXBUF_SIZE];
static _Atomic unsigned rx_head;
static _Atomic unsigned rx_tail;

static inline int rxbuf_empty(void)
{
    return atomic_load_explicit(&rx_head, memory_order_acquire) ==
           atomic_load_explicit(&rx_tail, memory_order_relaxed);
}

static int rxbuf_get(void)
{
    unsigned tail = atomic_load_explicit(&rx_tail, memory_order_relaxed);
    uint8_t c;

    if (tail == atomic_load_explicit(&rx_head, memory_order_acquire))
        return -1;
    c = rxbuf[tail % RTMUX_SERIAL_RXBUF_SIZE];
    atomic_store_explicit(&rx_tail, tail + 1, memory_order_release);
    return c;
}

static void rxbuf_push(uint8_t c)
{
    unsigned head = atomic_load_explicit(&rx_head, memory_order_relaxed);
    unsigned next = head + 1;
    unsigned tail = atomic_load_explicit(&rx_tail, memory_order_acquire);

    if ((next - tail) <= RTMUX_SERIAL_RXBUF_SIZE) {
        rxbuf[head % RTMUX_SERIAL_RXBUF_SIZE] = c;
        atomic_store_explicit(&rx_head, next, memory_order_release);
    }
}

#endif
