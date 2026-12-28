/*
 * The serial IST produces bytes and the dispatch thread consumes them.
 * Exercise the shared ring at capacity, across unsigned wrap, and concurrently.
 * SPDX-License-Identifier: Apache-2.0
 */
#include <assert.h>
#include <limits.h>
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <unistd.h>
#include "serial-rxbuf.h"

#define COUNT 1000000U

static void *produce(void *unused)
{
    (void) unused;
    for (unsigned i = 0; i < COUNT; i++) {
        while (atomic_load_explicit(&rx_head, memory_order_relaxed) -
               atomic_load_explicit(&rx_tail, memory_order_acquire) ==
               RTMUX_SERIAL_RXBUF_SIZE)
            sched_yield();
        rxbuf_push((uint8_t) i);
    }
    return NULL;
}

int main(void)
{
    pthread_t producer;

    alarm(30);
    atomic_store(&rx_head, UINT_MAX - 127U);
    atomic_store(&rx_tail, UINT_MAX - 127U);
    assert(rxbuf_empty());
    assert(rxbuf_get() == -1);
    for (unsigned i = 0; i < RTMUX_SERIAL_RXBUF_SIZE; i++)
        rxbuf_push((uint8_t) i);
    rxbuf_push(42); /* A full ring drops the new byte, preserving unread bytes. */
    for (unsigned i = 0; i < RTMUX_SERIAL_RXBUF_SIZE; i++)
        assert(rxbuf_get() == (uint8_t) i);
    assert(rxbuf_empty());
    assert(rxbuf_get() == -1);

    assert(pthread_create(&producer, NULL, produce, NULL) == 0);
    for (unsigned i = 0; i < COUNT; i++) {
        int c;
        while ((c = rxbuf_get()) == -1)
            sched_yield();
        assert(c == (uint8_t) i);
    }
    assert(pthread_join(producer, NULL) == 0);
    assert(rxbuf_empty());
    puts("serial-rxbuf: PASS");
    return 0;
}
