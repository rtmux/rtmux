/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * dev-serial-pl011 — PL011 UART serial driver for RTMux
 *
 * User-space I/O service that registers /dev/ser1. The hardware-specific code
 * owns MMIO and the RX drain. The interrupt thread and service are shared.
 *
 * Usage: dev-serial-pl011 (foreground; start with &)
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <time.h>
#include <sys/mman.h>
#include <sys/rtmux-core.h>
#include <sys/virtio-mmio-msg.h>
#include <arch/plic-vector.h>
#include "../dev-serial-common/serial.h"

#define DBGPRINT_LITERAL(s) dbgprint((s), sizeof(s) - 1)

/* PL011 register offsets, all 32-bit MMIO. */
#define DR 0x00
#define FR 0x18
#define LCRH 0x2c
#define CR 0x30
#define IMSC 0x38
#define ICR 0x44
#define RXFE (1U << 4)
#define TXFF (1U << 5)
#define BUSY (1U << 3)
#define RX_IRQ ((1U << 4) | (1U << 6))
static volatile uint32_t *uart_base;

static uint32_t uart_read(unsigned offset)
{
    return uart_base[offset / 4];
}
static void uart_write(unsigned offset, uint32_t value)
{
    uart_base[offset / 4] = value;
#if defined(__aarch64__)
    __asm__ volatile("dsb sy" ::: "memory");
#else
    __sync_synchronize();
#endif
}

static void uart_hw_init(void)
{
    uart_write(IMSC, 0);

    /* Keep the firmware's baud divisor. Disable FIFO so a single received byte
     * raises RX rather than waiting for a FIFO threshold.
     */
    uart_write(LCRH, 3U << 5); /* eight data bits, no parity, one stop bit */
    uart_write(ICR, 0x7ff);
    uart_write(CR, (1U << 9) | (1U << 8) | 1U);
    uart_write(IMSC, RX_IRQ);
}
int uart_drain_rx(void)
{
    int drained = 0;
    /* A byte arriving after the empty check must keep its pending IRQ. */
    uart_write(ICR, RX_IRQ);
    while (!(uart_read(FR) & RXFE)) {
        rxbuf_put((uint8_t) uart_read(DR));
        drained = 1;
    }
    return drained;
}
void tx_byte(uint8_t c)
{
    while (uart_read(FR) & TXFF)
        ;
    uart_write(DR, c);
}
void tx_drain(void)
{
    while (uart_read(FR) & BUSY)
        ;
}
int tx_break(void)
{
    struct timespec delay = {.tv_nsec = 300000000};
    uint32_t lcr;
    tx_drain();
    lcr = uart_read(LCRH);
    uart_write(LCRH, lcr | 1U);
    (void) nanosleep(&delay, NULL);
    uart_write(LCRH, lcr);
    return EOK;
}

static int serial_delegate_mmio(unsigned long *phys_addr, int *irq)
{
    struct rtmux_resource_handle h;
    int rc = rtmux_delegate_device(RTMUX_DEVICE_PL011, 0x1000,
                                   RTMUX_DELEGATE_ANY_BASE, &h);

    if (rc != EOK)
        return rc;
    *phys_addr = (unsigned long) h.base;
    *irq = h.irq_vector;
    return EOK;
}

/* main */
int main(void)
{
    unsigned long phys_addr = 0;
    int irq = -1;
    if (serial_delegate_mmio(&phys_addr, &irq) != EOK) {
        DBGPRINT_LITERAL("dev-serial-pl011: no delegated UART MMIO\n");
        return 1;
    }
    if (phys_addr == 0 || irq < 0) {
        DBGPRINT_LITERAL("dev-serial-pl011: invalid delegated UART MMIO\n");
        return 1;
    }

    /* Map UART MMIO registers */
    uart_base = mmap(0, 0x1000, PROT_READ | PROT_WRITE | PROT_NOCACHE,
                     MAP_PHYS | MAP_SHARED, NOFD, (off_t) phys_addr);
    if (uart_base == MAP_FAILED) {
        DBGPRINT_LITERAL("dev-serial-pl011: mmap failed\n");
        rtmux_hwres_release_range(phys_addr, 0x1000, RTMUX_HWRES_MEMORY);
        return 1;
    }

    /* Initialize UART hardware */
    uart_hw_init();
    return serial_serve("dev-serial-pl011", PLIC_VECTOR_BASE + irq, true);
}
