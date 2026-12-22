/*
 * Interface between a user-space serial driver and the shared /dev/ser1 service
 * in serial.c.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef DEV_SERIAL_COMMON_SERIAL_H
#define DEV_SERIAL_COMMON_SERIAL_H

#include <stdbool.h>
#include <stdint.h>

/* Provided by the driver. */
void tx_byte(uint8_t c); /* transmit one byte, waiting for FIFO room */
void tx_drain(void);     /* block until the transmitter is idle */
int tx_break(void);      /* assert a line break; EOK or an errno */

/* Move the RX FIFO into rxbuf_put(); nonzero when it held any. Provided by the
 * driver and called only by the interrupt thread.
 */
int uart_drain_rx(void);

/* Queue a received byte for the dispatch thread; dropped when the ring is full.
 */
void rxbuf_put(uint8_t c);

/* Serve /dev/ser1 on a configured UART. Foreground drivers report READY only
 * after the interrupt thread is ready. Background drivers still serve writes if
 * the interrupt thread cannot start receiving.
 *
 * Return 1 on error.
 */
int serial_serve(const char *name, int vector, bool foreground);

#endif /* DEV_SERIAL_COMMON_SERIAL_H */
