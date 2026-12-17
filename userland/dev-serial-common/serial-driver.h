/*
 * Shared part of a user-space serial driver: the interrupt service thread, and
 * the start of the service: attach /dev/ser1, start the IST, detach from the
 * parent and run the dispatch loop. The UART's MMIO delegation and mapping, its
 * set-up and its RX drain stay in the driver.
 *
 * The including driver includes serial-service.h first, and defines:
 *   SERIAL_NAME                     its name, a string literal
 *   DBGPRINT_LITERAL(s)             write the literal s to the debug console
 *   static int notification_coid;   the connection the IST notifies through
 *   static int uart_vector;         the UART's interrupt vector
 *   static int uart_drain_rx(void); move the RX FIFO into the receive buffer
 *                                   (rxbuf_put), nonzero when it held any
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef RTMUX_DEVC_COMMON_SERIAL_DRIVER_H
#define RTMUX_DEVC_COMMON_SERIAL_DRIVER_H

#include <pthread.h>
#include <sched.h>
#include <stdlib.h>
#include <sys/priority-bands.h>
#include <sys/dispatch.h>
#include <sys/ioserv.h>
#include <sys/rtmux-core.h>

/* The interrupt service thread: drain the RX FIFO into the receive buffer and
 * wake the dispatch thread, once before the first unmask and again after every
 * interrupt. It returns, leaving /dev/ser1 with no RX, when it cannot be given
 * its priority, I/O privilege or the UART's interrupt.
 */
static void *serial_ist(void *arg)
{
    struct sched_param sp = {.sched_priority = RTMUX_PRIO_DEVICE_IST};
    int iid;

    (void) arg;
    if (__sched_set(0, 0, SCHED_RR, &sp) == -1) {
        DBGPRINT_LITERAL("serial: cannot set interrupt thread priority\n");
        return NULL;
    }

    /* The IST needs I/O privilege for interrupt_attach_thread/interrupt_wait.
     */
    if (thread_ctl(RTMUX_TCTL_IO, 0) == -1) {
        DBGPRINT_LITERAL(SERIAL_NAME ": thread_ctl IO failed\n");
        return NULL;
    }

    iid = interrupt_attach_thread(uart_vector, 0);
    if (iid == -1) {
        DBGPRINT_LITERAL(SERIAL_NAME ": interrupt_attach_thread failed\n");
        return NULL;
    }

    /* Drain once before first unmask; UART state and notification channel are
     * initialized before the interrupt source can fire.
     */
    if (uart_drain_rx())
        msg_send_notification(notification_coid, RTMUX_PRIO_DEVICE_IST,
                              NOTIFICATION_CODE_RX, 0);
    __interrupt_unmask(uart_vector, iid);

    for (;;) {
        interrupt_wait(0, NULL);
        (void) uart_drain_rx();
        msg_send_notification(notification_coid, RTMUX_PRIO_DEVICE_IST,
                              NOTIFICATION_CODE_RX, 0);
        __interrupt_unmask(uart_vector, iid);
    }

    return NULL;
}

/* Serve /dev/ser1 on a UART whose hardware is set up.
 *
 * Returns 1 if serving could not start; does not return otherwise.
 */
static int serial_serve(void)
{
    dispatch_t *dpp;
    dispatch_context_t *dctp;
    pthread_t ist_tid;
    int ser_id;

    serial_termios_init();

    dpp = dispatch_create();
    if (!dpp) {
        DBGPRINT_LITERAL(SERIAL_NAME ": dispatch_create failed\n");
        return 1;
    }

    ser_id = ioserv_attach(dpp, NULL, "/dev/ser1", _FTYPE_ANY, 0,
                           &ser_connect_funcs, &ser_io_funcs, NULL);
    if (ser_id == -1 || ioserv_devino(ser_id, &ser_devno, &ser_inode) == -1) {
        DBGPRINT_LITERAL(SERIAL_NAME ": ioserv_attach failed\n");
        return 1;
    }

    /* The side-channel connection the IST notifies through. */
    notification_coid = message_connect(dpp, MSG_FLAG_SIDE_CHANNEL);
    if (notification_coid == -1) {
        DBGPRINT_LITERAL(SERIAL_NAME ": message_connect failed\n");
        return 1;
    }

    if (ser_create_read_timer() != 0) {
        DBGPRINT_LITERAL(SERIAL_NAME ": read timer create failed\n");
        return 1;
    }

    notification_attach(dpp, 0, NOTIFICATION_CODE_RX, rx_notification_handler,
                        NULL);

    if (pthread_create(&ist_tid, NULL, serial_ist, NULL) != 0) {
        DBGPRINT_LITERAL(SERIAL_NAME ": pthread_create failed\n");
        return 1;
    }

    /* Detach from parent after initialization is complete. */
    rtmux_detach(EXIT_SUCCESS);

    dctp = dispatch_context_alloc(dpp);
    if (!dctp) {
        DBGPRINT_LITERAL(SERIAL_NAME ": dispatch_context_alloc failed\n");
        return 1;
    }
    for (;;) {
        dctp = dispatch_block(dctp);
        if (dctp)
            dispatch_handler(dctp);
    }
}

#endif
