/*
 * Shared part of the user-space serial drivers: the /dev/ser1 I/O service and
 * its terminal line discipline, the raw RX ring, the interrupt service thread
 * and the start of the service. The driver keeps the UART: its MMIO delegation
 * and mapping, set-up, RX drain and TX (see serial.h).
 *
 * The file-scope static state assumes one dispatch thread: ser_read, ser_notify
 * and rx_notification_handler run serially through the same dispatcher. The IST
 * is the only producer of the raw RX ring and the dispatch thread its only
 * consumer.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <unistd.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/iomsg.h>
#include <sys/ioserv.h>
#include <sys/ioserv-tty.h>
#include <sys/dispatch.h>
#include <sys/priority-bands.h>
#include <sys/rtmux-core.h>
#include <sys/procmsg.h>
#include <signal.h>
#include <termios.h>
#include <sys/ioserv-ldisc.h>
#include <devctl/common.h>
#include <devctl/tty.h>
#include <sys/ioserv-devctl.h>
#include "serial.h"

/* Notification code used by the IST to notify the dispatch thread. */
#define NOTIFICATION_CODE_RX (_NOTIFICATION_CODE_MINAVAIL + 1)

#define RTMUX_SERIAL_RXBUF_SIZE 256

/* The raw RX ring: the IST writes bytes with rxbuf_put(); the dispatch thread
 * consumes them through rxbuf_get() before the line discipline cooks them.
 */
static uint8_t rxbuf[RTMUX_SERIAL_RXBUF_SIZE];
static volatile unsigned rx_head;
static volatile unsigned rx_tail;

static int rxbuf_get(void)
{
    uint8_t c;

    if (rx_head == rx_tail)
        return -1;
    c = rxbuf[rx_tail % RTMUX_SERIAL_RXBUF_SIZE];
    rx_tail++;
    return c;
}

void rxbuf_put(uint8_t c)
{
    unsigned next = rx_head + 1;

    if ((next - rx_tail) <= RTMUX_SERIAL_RXBUF_SIZE) {
        rxbuf[rx_head % RTMUX_SERIAL_RXBUF_SIZE] = c;
        rx_head = next;
    }
}

static const char *serial_name; /* the driver's, for its messages */
static int uart_vector;         /* the UART's interrupt vector */
static int notification_coid;   /* the connection the IST notifies through */

static struct termios ser_termios;
static pid_t ser_pgrp;
static pid_t ser_sid; /* leader of the session this is the terminal of, or 0 */
static struct tty_owner ser_owner; /* who may read from or control the line */

/* The one parked reader. pending_scoid names its client connection, so a
 * disconnect (synthesized _IO_CLOSE) can drop a reader that died while parked;
 * pending_coid names the open it read from, so closing another open of the same
 * client leaves it parked. All three are -1 when no reader is parked.
 */
static int pending_rcvid = -1;
static int pending_scoid = -1;
static int pending_coid = -1;
static void *pending_ocb; /* the open the parked reader read through */

static struct ioserv_ldisc ser_input;
static struct tty_read_clock pending_clock;
static unsigned pending_size;
static timer_t read_timer; /* VTIME expiry; see ser_create_read_timer */

/* Armed readiness notifications (_IO_NOTIFY), one list per condition. Like the
 * rings, the lists are only touched by the dispatch thread, which also runs
 * rx_notification_handler: that serialization is the lock that keeps arming and
 * the RX edge from racing. Every condition fires on a single byte.
 */
static ioserv_notify_t ser_notify_lists[IOSERV_NOTIFY_COUNT];

/* Ask roottask a job control question about a client (see sys/procmsg.h).
 * Returns 0 or an errno; *out is filled for _PROC_JOBCTL_QUERY.
 */
static int ser_jobctl(unsigned subtype,
                      pid_t pid,
                      int arg,
                      struct _proc_jobctl_reply *out)
{
    struct _proc_jobctl msg;
    struct _proc_jobctl_reply rep;

    memset(&msg, 0, sizeof msg);
    msg.type = _PROC_JOBCTL;
    msg.subtype = (uint16_t) subtype;
    msg.pid = pid;
    msg.arg = arg;
    /* ipc-send: dev-serial -> roottask-core */
    if (msg_sendnc(ROOTTASK_COID, &msg, sizeof msg, &rep, sizeof rep) == -1)
        return errno;
    if (out)
        *out = rep;
    return 0;
}

/* Job control gate for a read (is_write = 0) or a write (is_write = 1) by the
 * client. Only the client's controlling terminal is policed, and only for a
 * background process; a write is policed only under TOSTOP.
 *
 * A background read gets EIO when its group is orphaned or it blocks/ignores
 * SIGTTIN; otherwise the group is sent SIGTTIN and the read fails with EINTR. A
 * write gets the same with SIGTTOU, except that a blocked/ignored SIGTTOU lets
 * it through.
 *
 * Returns 0 to proceed, else the errno to reply.
 */
static int ser_jobctl_gate(pid_t pid, int is_write)
{
    struct _proc_jobctl_reply q;
    unsigned hold = is_write ? _JOBCTL_HOLD_TTOU : _JOBCTL_HOLD_TTIN;

    if (is_write && !(ser_termios.c_lflag & TOSTOP))
        return 0;
    if (ser_jobctl(_PROC_JOBCTL_QUERY, pid, 0, &q) != 0 ||
        !(q.flags & _JOBCTL_CTTY) || (q.flags & _JOBCTL_FG))
        return 0;
    if (is_write && (q.flags & hold))
        return 0;
    if ((q.flags & _JOBCTL_ORPHAN) || (q.flags & hold))
        return EIO;
    (void) ser_jobctl(_PROC_JOBCTL_SIGBG, pid, is_write ? SIGTTOU : SIGTTIN,
                      NULL);
    return EINTR;
}

static void serial_flush_input(void);
static void ser_finish_read(void);

/* A termios signal character typed on a terminal that has a session: echo it,
 * drop what was typed ahead (unless NOFLSH), and signal the session's
 * foreground group.
 *
 * Returns nonzero when c was consumed as a signal.
 */
static int ser_signal_char(int c)
{
    int sig = 0;

    if (!ser_sid || !(ser_termios.c_lflag & ISIG) || c <= 0 || c > 0xff)
        return 0;
    if (c == ser_termios.c_cc[VINTR])
        sig = SIGINT;
    else if (c == ser_termios.c_cc[VQUIT])
        sig = SIGQUIT;
    else if (c == ser_termios.c_cc[VSUSP])
        sig = SIGTSTP;
    if (!sig)
        return 0;
    if ((ser_termios.c_lflag & ECHO) && c < ' ') {
        tx_byte('^');
        tx_byte((uint8_t) (c + '@'));
    }
    if (!(ser_termios.c_lflag & NOFLSH))
        serial_flush_input();

    /* roottask unbinds a session that ends. A failure here may only mean that
     * it has not finished binding this one, so the claim stays.
     *
     * kext_signal_deliver picks the priority the group is signalled at, but
     * roottask handles this request at the priority it is sent at. The
     * character can be drained while this thread serves a client's request at
     * that client's priority, the foreground job's own write among them, and a
     * roottask thread at the job's priority never runs while a job spins at it,
     * so the signal would not even be posted. Send at the interrupt thread's
     * priority, as the interrupt path does.
     *
     * Only the base is raised, and only when the thread runs below that
     * priority now (sched_curpriority, its effective priority). A SchedSet
     * keeps a client's request loan (thread_end_notification_loan in
     * kernel/include/thread-prio.h ends only a notification's), so restoring
     * the base cannot leave a request below its client. It does end a
     * notification loan, and the RX notification (rx_notification_handler)
     * lends RTMUX_PRIO_DEVICE_IST: there the thread already runs at that
     * priority, and setting the base would end the loan and finish the RX work
     * at the base once restored.
     */
    {
        struct sched_param own, ist = {.sched_priority = RTMUX_PRIO_DEVICE_IST};
        int policy = __sched_get(0, 0, &own);
        int raised = policy != -1 &&
                     own.sched_curpriority < RTMUX_PRIO_DEVICE_IST &&
                     __sched_set(0, 0, SCHED_RR, &ist) != -1;

        (void) ser_jobctl(_PROC_JOBCTL_SIGFG, ser_sid, sig, NULL);
        if (raised)
            (void) __sched_set(0, 0, policy, &own);
    }
    return 1;
}

static void serial_termios_init(void)
{
    ioserv_tty_cooked(&ser_termios);
}

/* 0 when the sender may read from or control the line through ocb, else the
 * errno to reply: EIO or denied (ioserv_tty_access).
 */
static int ser_access(ioserv_context_t *ctp, const void *ocb, int denied)
{
    return ioserv_tty_access(&ser_owner, ocb,
                             ioserv_tty_client_uid(ctp->info.scoid), denied);
}

static int ser_open(ioserv_context_t *ctp,
                    io_open_t *msg,
                    void *handle,
                    void *extra)
{
    void *ocb = ioserv_tty_ocb(msg->connect.ioflag, ser_owner.gen);
    int err;

    (void) handle;
    (void) extra;
    if ((msg->connect.ioflag & _IO_FLAG_RD) &&
        (err = ser_access(ctp, ocb, EACCES)) != 0)
        return err;
    if (ioserv_open_bind(ctp, ocb, 0) == -1)
        return errno;
    return EOK;
}

static void ser_pump(void)
{
    int c;
    while (ser_input.head - ser_input.tail <= TTY_QUEUE - TTY_LINE &&
           (c = rxbuf_get()) >= 0) {
        struct tty_echo echo;
        if (ser_signal_char(c))
            continue;
        ioserv_ldisc_feed(&ser_input, &ser_termios, (unsigned char) c, &echo);
        for (unsigned i = 0; i < echo.repeat; i++)
            for (unsigned j = 0; j < echo.len; j++)
                tx_byte((uint8_t) echo.bytes[j]);
    }
}

/* Create the timer that ends a timed read, before the first request is served.
 * The kernel holds an event's priority to that of the thread that creates it,
 * and the expiry must arrive at the interrupt thread's priority, so the caller
 * runs at that priority for the create.
 *
 * Returns 0 or an errno.
 */
static int ser_create_read_timer(void)
{
    struct sched_param own, ist = {.sched_priority = RTMUX_PRIO_DEVICE_IST};
    struct sigevent ev;
    int policy, err = 0;

    if ((policy = __sched_get(0, 0, &own)) == -1 ||
        __sched_set(0, 0, SCHED_RR, &ist) == -1)
        return errno;
    SIGEV_NOTIFICATION_INIT(&ev, notification_coid, RTMUX_PRIO_DEVICE_IST,
                            NOTIFICATION_CODE_RX, 0);
    if (timer_create(CLOCK_MONOTONIC, &ev, &read_timer) == -1)
        err = errno;
    if (__sched_set(0, 0, policy, &own) == -1 && !err)
        err = errno;
    return err;
}

static int ser_arm_read(uint64_t deadline)
{
    if (!deadline)
        return 0;
    struct itimerspec spec = {0};
    spec.it_value.tv_sec = (time_t) (deadline / 1000000000);
    spec.it_value.tv_nsec = (long) (deadline % 1000000000);
    return timer_settime(read_timer, TIMER_ABSTIME, &spec, NULL) ? errno : 0;
}

/* Forget the parked reader. A nonzero err is replied to it; zero means the
 * reader is gone (or already answered), so nothing is sent and the rcvid is
 * never used again.
 */
static void ser_cancel_pending(int err)
{
    int rcvid = pending_rcvid;

    pending_rcvid = -1;
    pending_scoid = -1;
    pending_coid = -1;
    if (err && rcvid != -1)
        msg_error(rcvid, err);
}

/* Drop the parked reader if it can no longer take a byte: its rcvid is dead or
 * reused by another client (EOK, no reply), or it was signalled (EINTR).
 * Returns nonzero while a live reader is still parked.
 */
static int ser_pending_live(void)
{
    struct _msg_info info;

    if (pending_rcvid == -1)
        return 0;
    if (msg_info(pending_rcvid, &info) == -1 || info.scoid != pending_scoid) {
        ser_cancel_pending(0);
        return 0;
    }
    if (info.flags & RTMUX_MI_UNBLOCK_REQ) {
        ser_cancel_pending(EINTR);
        return 0;
    }
    return 1;
}

/* Answer a parked reader that may no longer take the line's input: its open is
 * from a binding that has ended, or it is no longer root or the holder, by the
 * credentials it has now.
 */
static void ser_check_pending(void)
{
    int err;

    if (!ser_pending_live())
        return;
    err = ioserv_tty_access(&ser_owner, pending_ocb,
                            ioserv_tty_client_uid(pending_scoid), EACCES);
    if (err)
        ser_cancel_pending(err);
}

static int ser_read(ioserv_context_t *ctp, io_read_t *msg, void *ocb)
{
    unsigned ioflag = ioserv_tty_ioflag(ocb);
    int c;

    if (!(ioflag & _IO_FLAG_RD))
        return EBADF;
    if ((c = ser_access(ctp, ocb, EACCES)) != 0)
        return c;

    if (msg->i.xtype & _IO_XFLAG_NONBLOCK)
        ioflag |= O_NONBLOCK;
    if (msg->i.xtype & _IO_XFLAG_BLOCK)
        ioflag &= ~(unsigned) O_NONBLOCK;

    switch (msg->i.xtype & _IO_XTYPE_MASK) {
    case _IO_XTYPE_NONE:
        break;
    default:
        return ENOSYS;
    }

    if (!msg->i.nbytes) {
        _IO_SET_READ_NBYTES(ctp, 0);
        return EOK;
    }

    if (ioserv_tty_hung_up(&ser_termios)) { /* end of file */
        _IO_SET_READ_NBYTES(ctp, 0);
        return EOK;
    }
    if ((c = ser_jobctl_gate(ctp->info.pid, 0)) != 0)
        return c;

    /* At most TTY_QUEUE bytes, so it fits an unsigned. */
    unsigned size =
        (unsigned) (msg->i.nbytes < TTY_QUEUE ? msg->i.nbytes : TTY_QUEUE);
    if (size > ctp->msg_max_size)
        size = (unsigned) ctp->msg_max_size;
    struct tty_read_clock clock = {0};
    unsigned consume;
    ser_pump();
    c = ioserv_ldisc_read(&ser_input, &ser_termios, &clock, ioserv_tty_now(),
                          ioflag & O_NONBLOCK, (char *) msg, size, &consume);
    if (c >= 0) {
        ser_input.tail += consume;
        _IO_SET_READ_NBYTES(ctp, c);
        return c ? IOSERV_PTR(ctp, msg, c) : EOK;
    }
    if (ioflag & O_NONBLOCK)
        return EAGAIN;
    if (ser_pending_live())
        return EBUSY;
    if ((c = ser_arm_read(clock.deadline)) != 0)
        return c;
    pending_size = size;
    pending_clock = clock;
    pending_rcvid = ctp->rcvid;
    pending_scoid = ctp->info.scoid;
    pending_coid = ctp->info.coid;
    pending_ocb = ocb;
    return IOSERV_NOREPLY;
}

static int ser_write(ioserv_context_t *ctp, io_write_t *msg, void *ocb)
{
    unsigned ioflag = ioserv_tty_ioflag(ocb);
    size_t header = sizeof msg->i;
    size_t payload;
    char *data;
    int err;

    if (!(ioflag & _IO_FLAG_WR))
        return EBADF;

    switch (msg->i.xtype & _IO_XTYPE_MASK) {
    case _IO_XTYPE_NONE:
        break;
    default:
        return ENOSYS;
    }

    if ((err = ioserv_tty_write_err(&ser_termios)) != 0)
        return err;
    if ((err = ser_jobctl_gate(ctp->info.pid, 1)) != 0)
        return err;

    /* Reject malformed writes and clamp to the received payload size.
     * msg->i.nbytes is caller-supplied, so a short message claiming a longer
     * write must not expose stale bytes in the dispatch buffer.
     */
    if (msg->i.nbytes < 0 || ctp->info.msglen < header)
        return EINVAL;
    payload = ctp->info.msglen - header;
    if ((size_t) msg->i.nbytes > payload)
        msg->i.nbytes = (int32_t) payload;

    data = (char *) (&msg->i) + header;
    for (int i = 0; i < msg->i.nbytes; i++) {
        char c = data[i];

        if ((ser_termios.c_oflag & (OPOST | ONLCR)) == (OPOST | ONLCR) &&
            c == '\n') {
            tx_byte('\r');
        }
        tx_byte((uint8_t) c);
    }

    _IO_SET_WRITE_NBYTES(ctp, msg->i.nbytes);
    return EOK;
}

static dev_t ser_devno;
static ino_t ser_inode;

static int ser_stat(ioserv_context_t *ctp, io_stat_t *msg, void *ocb)
{
    (void) ocb;
    memset(&msg->o, 0, sizeof msg->o);
    msg->o.st_dev = msg->o.st_rdev = ser_devno;
    msg->o.st_ino = ser_inode;
    msg->o.st_size = 1;
    msg->o.st_ctime = msg->o.st_mtime = msg->o.st_atime = time(0);
    msg->o.st_mode = 0620 | S_IFCHR;
    msg->o.st_uid = ser_owner.uid;
    msg->o.st_gid = ser_owner.gid;
    msg->o.st_nlink = 1;
    return IOSERV_PTR(ctp, &msg->o, sizeof msg->o);
}

/* Discard unread input: any partial canonical line, the cooked buffer, and
 * whatever raw bytes are still queued. Output is transmitted synchronously, so
 * there is no output queue to flush.
 */
static void serial_flush_input(void)
{
    while (rxbuf_get() >= 0)
        ;
    ser_input.editing = 0;
    ser_input.tail = ser_input.head;
}

/* roottask gave the line a holder. A parked reader that may no longer take its
 * input is answered first. A new generation also drops the input the binding
 * that ended left unread, and wakes the pollers it armed.
 */
static void ser_set_owner(const struct tty_owner *set)
{
    int moved = ioserv_tty_set_owner(&ser_owner, set);

    ser_check_pending();
    if (moved) {
        serial_flush_input();
        ioserv_tty_wake_all(ser_notify_lists);
    }
}

static int ser_devctl(ioserv_context_t *ctp, io_devctl_t *msg, void *ocb)
{
    union {
        int oflag;
        int qsel;
        int flow;
        struct termios tios;
        pid_t pgrp;
        struct tty_owner owner;
    } *data = (void *) (msg + 1);
    unsigned ioflag = ioserv_tty_ioflag(ocb);
    size_t nbytes = 0;
    int err;

    /* What changes the line, or its input, is the holder's. */
    if (ioserv_tty_holder_cmd(msg->i.devctl_cmd) &&
        (err = ser_access(ctp, ocb, EPERM)) != 0)
        return err;

    switch (msg->i.devctl_cmd) {
    case DEVCTL_GET_FLAGS:
        data->oflag = io_oflag(ioflag, ~0u);
        nbytes = sizeof data->oflag;
        break;
    case DEVCTL_SET_FLAGS:
        return ENOSYS;
    case DEVCTL_TTY_ISATTY:
        break;
    case DEVCTL_TTY_GET_ATTR:
        memcpy(data, &ser_termios, sizeof(struct termios));
        nbytes = sizeof(struct termios);
        break;
    case DEVCTL_TTY_SET_ATTR:
    case DEVCTL_TTY_SET_ATTR_DRAIN:
    case DEVCTL_TTY_SET_ATTR_FLUSH:
        if (!ioserv_devctl_sent(ctp, msg, sizeof(struct termios)))
            return EINVAL;
        int flush = msg->i.devctl_cmd == DEVCTL_TTY_SET_ATTR_FLUSH;
        if (flush)
            serial_flush_input();
        ioserv_ldisc_set(&ser_input, &ser_termios,
                         (const struct termios *) data, flush);
        memcpy(&ser_termios, data, sizeof(struct termios));
        pending_clock = (struct tty_read_clock) {0};
        ioserv_tty_hangup_wake(ser_notify_lists, &ser_termios);

        /* A reader parked on a line that is now hung up gets end of file. */
        if (ioserv_tty_hung_up(&ser_termios) && ser_pending_live()) {
            int rcvid = pending_rcvid;

            ser_cancel_pending(0);
            (void) msg_reply(rcvid, 0, NULL, 0);
        } else {
            ser_finish_read();
        }
        break;
    case DEVCTL_TTY_GET_PGRP:
        *(pid_t *) data = ser_pgrp;
        nbytes = sizeof(pid_t);
        break;
    case DEVCTL_TTY_GET_SID:
        *(pid_t *) data = ser_sid;
        nbytes = sizeof(pid_t);
        break;
    case DEVCTL_TTY_SET_PGRP: {
        pid_t pgrp;

        if (!ioserv_devctl_sent(ctp, msg, sizeof(pid_t)))
            return EINVAL;

        /* Roottask checks that this is the caller's controlling terminal and
         * that the group is in the caller's session, and records it.
         */
        pgrp = *(pid_t *) data;
        if ((err = ser_jobctl(_PROC_JOBCTL_SETPGRP, ctp->info.pid, pgrp,
                              NULL)) != 0)
            return err;
        ser_pgrp = pgrp;
        break;
    }
    case DEVCTL_TTY_SET_SID:
        /* Roottask binds the terminal to a session; the leader's group leads
         * (POSIX 7.1.1.3). Nobody else may rebind it.
         */
        if (ctp->info.pid != ROOTTASK_PID)
            return EPERM;
        if (!ioserv_devctl_sent(ctp, msg, sizeof(pid_t)) || *(pid_t *) data < 0)
            return EINVAL; /* 0 unbinds the terminal */
        ser_sid = ser_pgrp = *(pid_t *) data;
        break;
    case DEVCTL_TTY_SET_OWNER:
        if (ctp->info.pid != ROOTTASK_PID)
            return EPERM; /* only roottask says who holds the line */
        if (!ioserv_devctl_sent(ctp, msg, sizeof data->owner))
            return EINVAL;
        ser_set_owner(&data->owner);
        break;
    case DEVCTL_TTY_FLUSH:
        if (!ioserv_devctl_sent(ctp, msg, sizeof data->qsel))
            return EINVAL;
        if (data->qsel == TCIFLUSH || data->qsel == TCIOFLUSH)
            serial_flush_input();
        break;
    case DEVCTL_TTY_DRAIN:
        /* tx_byte only guarantees FIFO space, not that the last byte has left
         * the wire, so block on the driver until the transmitter is idle.
         */
        tx_drain();
        break;
    case DEVCTL_TTY_SENDBREAK:
        return tx_break();
    case DEVCTL_TTY_FLOW:
        if (!ioserv_devctl_sent(ctp, msg, sizeof data->flow))
            return EINVAL;
        switch (data->flow) {
        case TCIOFF:
            tx_byte(ser_termios.c_cc[VSTOP]);
            break;
        case TCION:
            tx_byte(ser_termios.c_cc[VSTART]);
            break;
        case TCOOFF:
        case TCOON:
            /* Serial writes are transmitted synchronously through tx_byte();
             * there is no service-side output queue to suspend or resume.
             */
            break;
        default:
            return EINVAL;
        }
        break;
    default:
        return ENOSYS;
    }

    return nbytes ? ioserv_devctl_reply(ctp, msg, data, nbytes) : EOK;
}

/* Conditions in want satisfied now. Input means a read would return a byte at
 * once: raw bytes are run through the line discipline first, so a partial
 * canonical line is not readable and data that arrived before any poller armed
 * is seen. That pass is what the next read would do anyway, and is bounded by
 * the raw ring; it is skipped when input is not asked about. Output is
 * transmitted synchronously by tx_byte(), with no queue to fill, so a write
 * never parks.
 */
static unsigned ser_ready(unsigned want)
{
    unsigned sat = _NOTIFY_COND_OUTPUT;

    if (ioserv_tty_hung_up(&ser_termios))
        return 0; /* POLLHUP, never writable (POSIX 2.10.6) */
    if (want & _NOTIFY_COND_INPUT) {
        ser_pump();
        if (ser_input.head != ser_input.tail)
            sat |= _NOTIFY_COND_INPUT;
    }
    return sat & want;
}

/* A poller may be waiting for input: wake it once a byte is readable. Callers
 * have just run the raw ring through the line discipline.
 */
static void ser_notify_input(void)
{
    if (ser_input.head != ser_input.tail)
        ioserv_notify_trigger(ser_notify_lists, 1, IOSERV_NOTIFY_INPUT);
}

/* _IO_NOTIFY for poll() and select(). Readiness is level-sensitive: the reply
 * carries what is satisfied now, and a notification is armed only when nothing
 * requested is. A byte that reaches the raw ring after this check raises an RX
 * pulse that this same dispatch thread handles after the arm is recorded, so
 * the edge cannot be lost between the check and the arm. A repeated pollfd
 * entry asking only for conditions a terminal never raises arms only those, and
 * leaves the arm the descriptor's other entry made.
 */
static int ser_notify(ioserv_context_t *ctp, io_notify_t *msg, void *ocb)
{
    unsigned want =
        msg->i.flags & (unsigned) (_NOTIFY_COND_INPUT | _NOTIFY_COND_OUTPUT);
    unsigned ready = 0;

    /* A read that would be refused returns at once, so it is ready, and such a
     * poller is not told when input arrives.
     */
    if ((want & _NOTIFY_COND_INPUT) && ser_access(ctp, ocb, EACCES) != 0) {
        want &= ~(unsigned) _NOTIFY_COND_INPUT;
        ready = _NOTIFY_COND_INPUT;
    }
    return ioserv_notify(ctp, msg, ser_notify_lists, ready | ser_ready(want),
                         ioserv_tty_hup(&ser_termios), NULL);
}

static void ser_finish_read(void)
{
    ser_pump();
    ser_check_pending();
    if (ser_pending_live()) {
        char reply[TTY_QUEUE];
        unsigned consume;
        int n = ioserv_ldisc_read(&ser_input, &ser_termios, &pending_clock,
                                  ioserv_tty_now(), 0, reply, pending_size,
                                  &consume);
        if (n >= 0) {
            int rcvid = pending_rcvid;
            ser_cancel_pending(0);
            if (msg_reply(rcvid, n, reply, n) != -1)
                ser_input.tail += consume;
        } else {
            int err = ser_arm_read(pending_clock.deadline);
            if (err)
                ser_cancel_pending(err);
        }
    }
    /* Whatever the reader left is readable by the pollers. */
    ser_notify_input();
}

static int rx_notification_handler(message_context_t *ctp,
                                   int code,
                                   unsigned flags,
                                   void *handle)
{
    (void) ctp;
    (void) code;
    (void) flags;
    (void) handle;
    ser_finish_read();
    return 0;
}

/* A signalled or killed reader parked in ser_read(): reply EINTR if it is the
 * parked one. Any other rcvid is not ours, so leave it to the default action.
 */
static int ser_unblock(ioserv_context_t *ctp, io_notification_t *msg, void *ocb)
{
    (void) msg;
    (void) ocb;

    if (pending_rcvid == -1 || ctp->rcvid != pending_rcvid)
        return IOSERV_DEFAULT;
    ser_cancel_pending(0);
    return EINTR; /* the framework replies it to ctp->rcvid */
}

/* Close of a client open, including the close synthesized when a client process
 * dies. The parked reader is matched by client connection (scoid) and by the
 * open it read from (coid; the OCB is only the open flags), so closing one open
 * leaves a read parked on another open of the same client alone. A match is
 * replied EINTR when still blocked, not left hanging. When the whole client is
 * dying its rcvid is dead and the reply is dropped by the kernel; the msg_info
 * check keeps a reused rcvid from being answered by mistake.
 */
static int ser_close_dup(ioserv_context_t *ctp, io_close_t *msg, void *ocb)
{
    (void) msg;
    (void) ocb;

    if (pending_rcvid != -1 && ctp->info.scoid == pending_scoid &&
        ctp->info.coid == pending_coid) {
        struct _msg_info info;
        int live =
            msg_info(pending_rcvid, &info) != -1 && info.scoid == pending_scoid;

        ser_cancel_pending(live ? EINTR : 0);
    }
    ioserv_notify_remove(ctp, ser_notify_lists);
    return EOK;
}

/* _IO_OPENFD: roottask opens a second connection to the terminal when it makes
 * it a session's controlling terminal (_PROC_SESSION_TCSETSID).
 */
static int ser_openfd(ioserv_context_t *ctp, io_openfd_t *msg, void *ocb)
{
    unsigned requested = msg->i.ioflag;
    unsigned have;

    if (msg->i.xtype != _IO_OPENFD_NONE)
        return ENOSYS;
    have = ioserv_tty_ioflag(ocb);
    if (ctp->info.pid == ROOTTASK_PID)
        have |= _IO_FLAG_WR; /* binding: anybody may write */
    if ((requested & _IO_FLAG_MASK & ~have) != 0)
        return EACCES;

    /* An open from a binding that has ended cannot be made new again, nor bind
     * the line to its session.
     */
    if (ioserv_tty_gen(ocb) < ser_owner.gen)
        return EIO;
    /* A new open for reading, as through /dev/tty, is checked like any. */
    if ((requested & _IO_FLAG_RD) && ctp->info.pid != ROOTTASK_PID) {
        int err = ser_access(ctp, ocb, EACCES);

        if (err)
            return err;
    }
    if (ioserv_open_bind(ctp, ioserv_tty_ocb(requested, ioserv_tty_gen(ocb)),
                         0) == -1)
        return errno;
    return EOK;
}

static const ioserv_ops_t ser_io_funcs = {
    .nfuncs = IOSERV_IO_NFUNCS,
    .read = ser_read,
    .write = ser_write,
    .stat = ser_stat,
    .devctl = ser_devctl,
    .notify = ser_notify,
    .openfd = ser_openfd,
    .unblock = ser_unblock,
    .close_dup = ser_close_dup,
};

static const ioserv_connect_ops_t ser_connect_funcs = {
    .nfuncs = IOSERV_CONNECT_NFUNCS,
    .open = ser_open,
};

/* Write "<driver>: what" to the debug console. */
static void serial_log(const char *what)
{
    dbgprintf("%s: %s\n", serial_name, what);
}

static int ist_ready;

/* Drain the RX FIFO into the receive buffer and wake the dispatch thread, once
 * before the first unmask and again after every interrupt.
 */
static void *serial_ist(void *arg)
{
    struct sched_param sp = {.sched_priority = RTMUX_PRIO_DEVICE_IST};
    int iid;

    (void) arg;
    if (__sched_set(0, 0, SCHED_RR, &sp) == -1) {
        dbgprintf("serial: cannot set interrupt thread priority\n");
        goto fail;
    }

    /* The IST needs I/O privilege for interrupt_attach_thread/interrupt_wait.
     */
    if (thread_ctl(RTMUX_TCTL_IO, 0) == -1) {
        serial_log("thread_ctl IO failed");
        goto fail;
    }

    iid = interrupt_attach_thread(uart_vector, 0);
    if (iid == -1) {
        serial_log("interrupt_attach_thread failed");
        goto fail;
    }

    /* Drain once before first unmask; UART state and notification channel are
     * initialized before the interrupt source can fire.
     */
    if (uart_drain_rx())
        msg_send_notification(notification_coid, RTMUX_PRIO_DEVICE_IST,
                              NOTIFICATION_CODE_RX, 0);
    if (__interrupt_unmask(uart_vector, iid) == -1) {
        serial_log("initial interrupt unmask failed");
        goto fail;
    }
    __atomic_store_n(&ist_ready, 1, __ATOMIC_RELEASE);

    for (;;) {
        interrupt_wait(0, NULL);
        (void) uart_drain_rx();
        msg_send_notification(notification_coid, RTMUX_PRIO_DEVICE_IST,
                              NOTIFICATION_CODE_RX, 0);
        __interrupt_unmask(uart_vector, iid);
    }

fail:
    __atomic_store_n(&ist_ready, -1, __ATOMIC_RELEASE);
    return NULL;
}

int serial_serve(const char *name, int vector, bool foreground)
{
    dispatch_t *dpp;
    dispatch_context_t *dctp;
    pthread_t ist_tid;
    int ser_id;

    serial_name = name;
    uart_vector = vector;
    serial_termios_init();

    dpp = dispatch_create();
    if (!dpp) {
        serial_log("dispatch_create failed");
        return 1;
    }

    ser_id = ioserv_attach(dpp, NULL, "/dev/ser1", _FTYPE_ANY, 0,
                           &ser_connect_funcs, &ser_io_funcs, NULL);
    if (ser_id == -1 || ioserv_devino(ser_id, &ser_devno, &ser_inode) == -1) {
        serial_log("ioserv_attach failed");
        return 1;
    }

    /* The side-channel connection the IST notifies through. */
    notification_coid = message_connect(dpp, MSG_FLAG_SIDE_CHANNEL);
    if (notification_coid == -1) {
        serial_log("message_connect failed");
        return 1;
    }

    if (ser_create_read_timer() != 0) {
        serial_log("read timer create failed");
        return 1;
    }

    if (notification_attach(dpp, 0, NOTIFICATION_CODE_RX,
                            rx_notification_handler, NULL) == -1) {
        serial_log("notification_attach failed");
        return 1;
    }

    if (pthread_create(&ist_tid, NULL, serial_ist, NULL) != 0) {
        serial_log("pthread_create failed");
        return 1;
    }

    /* Before the detach, so that the parent still sees this failure. */
    dctp = dispatch_context_alloc(dpp);
    if (!dctp) {
        serial_log("dispatch_context_alloc failed");
        return 1;
    }

    /* Wait up to five seconds for the IST to attach and unmask. */
    for (int i = 0; i < 500 && !__atomic_load_n(&ist_ready, __ATOMIC_ACQUIRE);
         i++) {
        struct timespec delay = {.tv_nsec = 10000000};
        (void) nanosleep(&delay, NULL);
    }
    if (__atomic_load_n(&ist_ready, __ATOMIC_ACQUIRE) != 1)
        return 1;

    if (foreground) {
        serial_log("READY");
    } else {
        rtmux_detach(EXIT_SUCCESS);
    }

    (void) dispatch_serve(dctp);
    dbgprintf("%s: receive failed: %s\n", serial_name, strerror(errno));
    return 1;
}
