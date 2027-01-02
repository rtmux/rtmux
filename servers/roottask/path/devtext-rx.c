/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * devtext-rx.c - console input through the console UART's interrupt.
 *
 * An interrupt service thread (IST) moves each byte into a FIFO as it arrives,
 * and the /dev/text watcher in devtext.c takes them from there. The UART is the
 * first ns16550 in hwinfo, the one board.c takes as the console. The firmware
 * set it up and still transmits through it for SBI, so only IER is written; the
 * baud rate, line control and FIFO stay as the firmware left them. The firmware
 * polls LSR to transmit, which on a 16550 clears latched receive errors, so
 * they are not reported.
 *
 * Once the IST runs it is the only reader of the UART's receive side. When
 * hwres gives the UART to a driver (dev-serial-8250 on QEMU virt drives the
 * same one), or the IST cannot go on, devtext.c reads SBI again.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "externs.h"
#include "devtext-rx.h"
#include <limits.h>
#include <stdatomic.h>
#include <sched.h>
#include <hw/hwinfo-lookup.h>
#include <sys/byte-fifo.h>
#include <sys/priority-bands.h>
#include <arch/plic-vector.h>

/* 8250 registers, as register numbers before reg-shift. */
#define UART_RBR 0
#define UART_IER 1
#define UART_IER_RDI 0x01 /* receive data available */
#define UART_LSR 5
#define UART_LSR_DR 0x01 /* data ready */

#define RX_FIFO_SIZE 1024
_Static_assert(BYTE_FIFO_SIZE_OK(RX_FIFO_SIZE),
               "the console RX FIFO size must be a power of two");

/* At most this many bytes per drain, so a line that never goes quiet cannot
 * hold the IST: it unmasks and the level-triggered interrupt comes again.
 */
#define RX_DRAIN_MAX 256

static struct {
    volatile uint8_t *regs;
    paddr_t phys; /* the mapped page */
    unsigned shift;
    int vector;
} rx_uart;

enum { RX_POLL, RX_IRQ, RX_OFF };
static _Atomic int rx_state;

/* Set up before the IST publishes RX_IRQ; touched only after RX_IRQ is seen. */
static struct byte_fifo rx_fifo;
static _Atomic unsigned rx_dropped;

/* 0, or RX_MARK_VALID | the value of rx_fifo.in at the latest flush. */
#define RX_MARK_VALID (1ULL << 32)
static _Atomic uint64_t rx_mark;

static void (*rx_wake)(void);
static void (*rx_quiesce)(void);

/* One 8 KiB malloc class block: malloc adds an 8-byte header to the request. */
#define RX_IST_STACK (8192 - 8)

static uint8_t rx_read(unsigned reg)
{
    return rx_uart.regs[reg << rx_uart.shift];
}

static void rx_write(unsigned reg, uint8_t val)
{
    rx_uart.regs[reg << rx_uart.shift] = val;
}

/* Move what the receive FIFO holds into rx_fifo; true when it held any. Bytes
 * that find rx_fifo full are dropped and counted, never left to stall the line.
 * Each byte is put as it is read, so a flush misses at most the one in hand.
 */
static bool rx_drain(void)
{
    unsigned n = 0;
    uint8_t c;

    while (n < RX_DRAIN_MAX && (rx_read(UART_LSR) & UART_LSR_DR)) {
        c = rx_read(UART_RBR);
        n++;
        if (!byte_fifo_put(&rx_fifo, &c, 1))
            atomic_fetch_add_explicit(&rx_dropped, 1, memory_order_relaxed);
    }
    return n != 0;
}

static void *rx_ist(void *arg)
{
    struct sched_param sp = {.sched_priority = RTMUX_PRIO_DEVICE_IST};
    int expect = RX_POLL;
    int iid = -1;

    /* Outlives the IST for a watcher that saw RX_IRQ just before it ended: the
     * kernel does not free a stack it did not allocate.
     */
    uint8_t buf[RX_FIFO_SIZE];

    (void) arg;
    if (__sched_set(0, 0, SCHED_RR, &sp) == -1 ||
        thread_ctl(RTMUX_TCTL_IO, 0) == -1) {
        root_log("devtext: console RX thread setup failed (%d)\n", errno);
        goto out;
    }

    /* Kept masked until the first drain. EINVAL where there is no PLIC. */
    iid = interrupt_attach_thread(rx_uart.vector, RTMUX_INTR_FLAGS_NO_UNMASK);
    if (iid == -1) {
        root_log("devtext: console RX interrupt %d unavailable (%d)\n",
                 rx_uart.vector, errno);
        goto out;
    }
    byte_fifo_init(&rx_fifo, buf, RX_FIFO_SIZE);
    if (!atomic_compare_exchange_strong_explicit(&rx_state, &expect, RX_IRQ,
                                                 memory_order_release,
                                                 memory_order_relaxed))
        goto out;

    /* A reader that saw RX_POLL may still be in an SBI read: wait it out, so
     * that a byte is not taken both there and from RBR.
     */
    rx_quiesce();

    /* Not read-modify-write: a transmit or line status enable the firmware left
     * would keep the level asserted with nothing here to clear it.
     */
    rx_write(UART_IER, UART_IER_RDI);
    root_log("devtext: console RX on interrupt %d\n", rx_uart.vector);

    for (;;) {
        if (atomic_load(&rx_state) != RX_IRQ) {
            root_log("devtext: console UART given to a driver, polling SBI\n");
            break;
        }
        if (rx_drain())
            rx_wake();
        if (interrupt_wait(RTMUX_INTR_WAIT_FLAGS_UNMASK, NULL) == -1 &&
            errno != EINTR) {
            root_log("devtext: console RX wait failed (%d), polling SBI\n",
                     errno);
            expect = RX_IRQ;
            if (atomic_compare_exchange_strong(&rx_state, &expect, RX_OFF))
                rx_write(UART_IER, 0);
            break;
        }
    }

out:
    if (iid != -1)
        (void) interrupt_detach(iid);
    rx_wake();
    /* A __thread_create thread has no return address: end it explicitly. */
    (void) thread_destroy_r(0, -1, NULL);
    return NULL;
}

static int rx_find_uart(void)
{
    hwi_tag *dev = hwinfo_find_device("ns16550", NULL);
    hwi_tag *loc, *irq;
    paddr_t off;
    uintptr_t va;

    if (!dev)
        return ENODEV;
    loc = hwinfo_find_tag_after(dev, HWI_TAG_NAME_location);
    irq = hwinfo_find_tag_after(dev, HWI_TAG_NAME_irq);
    if (!loc || !irq || irq->irq.vector > (unsigned) INT_MAX - PLIC_VECTOR_BASE)
        return ENODEV;
    off = (paddr_t) loc->location.base & (__PAGESIZE - 1);
    if (loc->location.addrspace != HWI_ADDRSPACE_MEMORY ||
        loc->location.regshift > 2 ||
        off + ((UART_LSR + 1u) << loc->location.regshift) > __PAGESIZE)
        return ENOTSUP;
    rx_uart.phys = (paddr_t) loc->location.base - off;
    if (roottask_mmap_phys_user(rx_uart.phys, __PAGESIZE,
                                PROT_READ | PROT_WRITE | PROT_NOCACHE, 0,
                                &va) != EOK)
        return ENOMEM;
    rx_uart.regs = (volatile uint8_t *) va + off;
    rx_uart.shift = loc->location.regshift;
    rx_uart.vector = PLIC_VECTOR_BASE + (int) irq->irq.vector;
    return EOK;
}

void devtext_rx_init(void (*wake)(void), void (*quiesce)(void))
{
    struct _thread_attr attr;
    int err = rx_find_uart();
    void *stack;

    if (err != EOK) {
        if (err != ENODEV)
            root_log("devtext: console UART unusable (%d), polling SBI\n", err);
        return;
    }
    rx_wake = wake;
    rx_quiesce = quiesce;

    /* Never freed: the IST cannot free the stack it ends on, and nothing joins
     * it.
     */
    if (!(stack = malloc(RX_IST_STACK))) {
        root_log("devtext: no memory for console RX, polling SBI\n");
        return;
    }
    memset(&attr, 0, sizeof attr);
    attr.stackaddr = stack;
    attr.stacksize = RX_IST_STACK;
    attr.flags = PTHREAD_CREATE_DETACHED;
    if (__thread_create(0, rx_ist, NULL, &attr) < 0) {
        root_log("devtext: no console RX thread, polling SBI\n");
        free(stack);
    }
}

/* hwres gave [start, end] of memory to a process: a driver given the console
 * UART takes its input from here on.
 */
void devtext_rx_claimed(uint64_t start, uint64_t end)
{
    if (!rx_uart.regs || end < rx_uart.phys ||
        start > rx_uart.phys + __PAGESIZE - 1)
        return;
    if (atomic_exchange(&rx_state, RX_OFF) == RX_IRQ)
        rx_wake();
}

int devtext_rx_getc(void)
{
    uint8_t c;

    if (!devtext_rx_irq())
        return -1;
    if (atomic_load_explicit(&rx_mark, memory_order_relaxed)) {
        uint64_t mark =
            atomic_exchange_explicit(&rx_mark, 0, memory_order_acquire);

        if (mark)
            byte_fifo_skip_to(&rx_fifo, (unsigned) mark);
    }
    return byte_fifo_get(&rx_fifo, &c, 1) ? c : -1;
}

/* The acquire of in pairs with the producer's release of it, and the release of
 * the mark with the acquire in devtext_rx_getc(): the consumer then sees an in
 * at least as new as the mark.
 */
void devtext_rx_flush(void)
{
    unsigned in = atomic_load_explicit(&rx_fifo.in, memory_order_acquire);

    atomic_store_explicit(&rx_mark, RX_MARK_VALID | in, memory_order_release);
}

bool devtext_rx_irq(void)
{
    return atomic_load_explicit(&rx_state, memory_order_acquire) == RX_IRQ;
}

unsigned devtext_rx_dropped(void)
{
    return atomic_load_explicit(&rx_dropped, memory_order_relaxed);
}
