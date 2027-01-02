/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * devtext-rx.h - console input through the console UART's interrupt, for
 * devtext.c.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef DEVTEXT_RX_H
#define DEVTEXT_RX_H

#include <stdbool.h>

/* Start the interrupt thread when hwinfo has an ns16550 it can drive. wake is
 * called after it queues input, when it stops and when hwres hands the UART to
 * a driver; it may run on any thread. quiesce is called once, from the
 * interrupt thread, when it has taken the UART and before it first reads it; it
 * must return only after any SBI console read that began before has ended. Call
 * once, after vm_init() and before the message pool starts.
 */
void devtext_rx_init(void (*wake)(void), void (*quiesce)(void));

/* The next queued byte, or -1, as well while devtext_rx_irq() is false. Its
 * callers are the FIFO's one consumer, so they must be serialized.
 */
int devtext_rx_getc(void);

/* Have the next devtext_rx_getc() skip every byte queued so far. Only once
 * devtext_rx_irq() has returned true. Flushes must be serialized with each
 * other, or an older mark can replace a newer one; a flush may run at the same
 * time as devtext_rx_getc(), which then skips at its next call.
 */
void devtext_rx_flush(void);

/* Whether the interrupt thread owns the UART now: then nothing else may read
 * it, the SBI console must not be read for input, and input comes through the
 * FIFO. Once false after being true, it stays false, and what the FIFO still
 * holds is not taken.
 */
bool devtext_rx_irq(void);

/* Bytes dropped so far because the FIFO was full. */
unsigned devtext_rx_dropped(void);

#endif /* DEVTEXT_RX_H */
