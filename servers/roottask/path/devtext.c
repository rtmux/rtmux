/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "root-mutex.h"
#include <sys/ioserv-ldisc.h>
#include "externs.h"
#include <fcntl.h>
#include <limits.h>
#include <stdalign.h>
#include <stdatomic.h>
#include <sys/poll.h>
#include <termios.h>
#include <sys/ioserv-tty.h>
#include <sys/ioserv-devctl.h>
#include <devctl/common.h>
#include <devctl/tty.h>
#include <sys/procmsg.h>
#include "pinode.h"
#include "devtext-rx.h"

/* Both locks inherit priority; devtext_init() sets them up. The watcher thread
 * runs below the dispatch workers and takes text_mutex each time it wakes, so
 * with a plain mutex a preempted watcher stalls every worker that closes
 * /dev/text, and each blocked worker makes the pool start another.
 *
 * text_mutex guards the typed-ahead ring, the armed notifications and the
 * termios state. text_out_mutex orders console output only, and no path writes
 * to the console while holding text_mutex, so a worker that closes or polls the
 * device never waits for a console write.
 */
static pthread_mutex_t text_mutex;
static pthread_mutex_t text_out_mutex;

/* Write to the console in order with every other writer. */
static void text_console_write(const char *buf, size_t len)
{
    root_mutex_lock(&text_out_mutex);
    root_console_write(buf, len);
    pthread_mutex_unlock(&text_out_mutex);
}

static dev_t text_devno;

/* Terminal state for /dev/console (minimal termios support for early userland)
 */
static struct termios text_termios;
static _Atomic pid_t text_pgrp;
/* Leader of the session this is the terminal of, or 0. */
static _Atomic pid_t text_sid;
static struct tty_owner text_owner; /* who may read or control it */

/* A copy of the terminal state, taken under text_mutex: tcsetattr writes the
 * termios on any thread, so a read of it is made under the same lock. *hangups,
 * when not NULL, gets the number of times the line was hung up: a reader that
 * waits sees one that came and went while it slept.
 */
static unsigned text_hangups;

static struct termios text_attr(unsigned *hangups)
{
    struct termios t;

    root_mutex_lock(&text_mutex);
    t = text_termios;
    if (hangups)
        *hangups = text_hangups;
    pthread_mutex_unlock(&text_mutex);
    return t;
}

/* 0 when a client of effective uid euid may read from or control the terminal
 * through ocb, else the errno to reply: EIO or denied (ioserv_tty_access).
 */
static int text_access(const void *ocb, uid_t euid, int denied)
{
    int err;

    root_mutex_lock(&text_mutex);
    err = ioserv_tty_access(&text_owner, ocb, euid, denied);
    pthread_mutex_unlock(&text_mutex);
    return err;
}

/* Job control gate for a read (is_write = 0) or a write (is_write = 1) by the
 * caller. Only the caller's controlling terminal is policed, and only for a
 * background process; a write is policed only under TOSTOP, which lflag (the
 * c_lflag the caller read under the lock) says.
 *
 * A background read gets EIO when its group is orphaned or it blocks/ignores
 * SIGTTIN; otherwise the group is sent SIGTTIN and the read fails with EINTR. A
 * write gets the same with SIGTTOU, except that a blocked/ignored SIGTTOU lets
 * it through.
 *
 * Returns EOK to proceed, else the errno to reply.
 */
static int text_jobctl_gate(ioserv_context_t *ctp, int is_write, tcflag_t lflag)
{
    struct _proc_jobctl_reply q;
    unsigned hold = is_write ? _JOBCTL_HOLD_TTOU : _JOBCTL_HOLD_TTIN;

    if (is_write && !(lflag & TOSTOP))
        return EOK;
    if (proc_jobctl_query(ROOTTASK_PID, ctp->info.pid, &q) != EOK ||
        !(q.flags & _JOBCTL_CTTY) || (q.flags & _JOBCTL_FG))
        return EOK;
    if (is_write && (q.flags & hold))
        return EOK;
    if ((q.flags & _JOBCTL_ORPHAN) || (q.flags & hold))
        return EIO;
    (void) proc_jobctl_signal_bg(ROOTTASK_PID, ctp->info.pid,
                                 is_write ? SIGTTOU : SIGTTIN);
    return EINTR;
}

/* Whether c is one of the termios signal characters, and which signal it
 * raises. The character must be enabled (not _POSIX_VDISABLE) and ISIG set.
 */
static int text_signal_char(int c)
{
    if (!(text_termios.c_lflag & ISIG) || c <= 0 || c > 0xff)
        return 0;
    if (c == text_termios.c_cc[VINTR])
        return SIGINT;
    if (c == text_termios.c_cc[VQUIT])
        return SIGQUIT;
    if (c == text_termios.c_cc[VSUSP])
        return SIGTSTP;
    return 0;
}


/* Typed-ahead input. A terminal signal character must be noticed when typed,
 * even while no process is reading (a foreground job that does not read can
 * still be interrupted), so a watcher thread moves what arrives into this ring
 * for the next reader, acting on signal characters as it goes. Both sides run
 * under text_mutex, which keeps the characters in order.
 */
static struct ioserv_ldisc text_input;

/* Armed readiness notifications (_IO_NOTIFY), under text_mutex like the ring.
 * The watcher thread moves input into the ring and wakes a poller once a read
 * can return.
 */
static ioserv_notify_t text_notify_lists[IOSERV_NOTIFY_COUNT];

/* Posted by the console RX interrupt thread when input arrives and when it
 * stops, when hwres hands the UART to a driver, by a flush with the RX
 * interrupt, by a read or termios change that makes room for a stalled pump,
 * and, while the console is polled, when a poller arms.
 */
static sync_t text_watch_sem;

/* Static stack: the watcher is made with __thread_create before the message
 * pool runs, as pthread_create cannot get a stack from a roottask worker.
 */
#define TEXT_WATCHER_STACK 8192
static alignas(16) char text_watcher_stack[TEXT_WATCHER_STACK];

/* The next byte typed, or -1, under text_mutex. While the RX interrupt thread
 * reads the UART, nothing else may.
 */
static int text_getc(void)
{
    int c = devtext_rx_getc();

    if (c < 0 && !devtext_rx_irq())
        c = root_console_getchar();
    return c;
}

/* Set under text_mutex when text_pump() stopped on a full ring. With the RX
 * interrupt only the watcher takes what is left in the FIFO, so the reader that
 * makes room posts it.
 */
static bool text_pump_stalled;

static bool text_input_full(void)
{
    return text_input.head - text_input.tail > TTY_QUEUE - TTY_LINE;
}

static inline void text_watch_post(void)
{
    (void) sync_sem_post_r(&text_watch_sem);
}

/* Wait for a post, at most ms milliseconds unless ms is 0. */
static void text_watch_wait(long ms)
{
    uint64_t to = (uint64_t) ms * 1000000ULL;
    int ret;

    /* The thread was created with its timeout timer, so arming cannot fail;
     * waiting without the timeout could last forever.
     */
    if (ms && __timer_timeout_r(CLOCK_MONOTONIC, RTMUX_TIMEOUT_SEM, NULL, &to,
                                NULL) < 0)
        crash();
    ret = sync_sem_wait_r(&text_watch_sem, 0);

    /* A wait that did not block leaves the timeout armed. */
    if (ms)
        (void) __timer_timeout_r(CLOCK_MONOTONIC, 0, NULL, NULL, NULL);
    if (ret != EOK && ret != -ETIMEDOUT && ret != -EINTR)
        crash();
}

/* Under text_mutex, after the ring shrinks. */
static void text_pump_resume(void)
{
    if (text_pump_stalled && !text_input_full()) {
        text_pump_stalled = false;
        text_watch_post();
    }
}

/* Drop the bytes typed and not yet taken, under text_mutex, after emptying the
 * ring. With the RX interrupt thread this misses bytes still in the UART's FIFO
 * and the one the IST holds, which it queues after the flush, and the watcher
 * is posted to free the discarded space now.
 */
static void text_drop_typed(void)
{
    if (devtext_rx_irq()) {
        devtext_rx_flush();
        text_pump_stalled = false;
        text_watch_post();
    } else {
        while (root_console_getchar() >= 0)
            ;
    }
}

/* Drain available console input through the line discipline. Deliver signal
 * characters to the foreground group and emit echo outside text_mutex.
 */
static void text_pump(void)
{
    for (;;) {
        int c, sig = 0;
        pid_t sid;
        char echo[2];
        size_t echo_len = 0;

        root_mutex_lock(&text_mutex);
        if (text_input_full()) {
            text_pump_stalled = true;
            pthread_mutex_unlock(&text_mutex);
            return;
        }
        c = text_getc();
        if (c < 0) {
            pthread_mutex_unlock(&text_mutex);
            return;
        }
        /* The session the key was typed to. */
        sid = atomic_load_explicit(&text_sid, memory_order_relaxed);
        if (!sid || !(sig = text_signal_char(c))) {
            struct tty_echo output;
            ioserv_ldisc_feed(&text_input, &text_termios, (unsigned char) c,
                              &output);
            pthread_mutex_unlock(&text_mutex);
            for (unsigned i = 0; i < output.repeat; i++)
                text_console_write(output.bytes, output.len);
            continue;
        }
        if (!(text_termios.c_lflag & NOFLSH)) {
            text_input.tail = text_input.head;
            text_input.editing = 0;

            /* The FIFO holds only what was typed after c: keep it. */
            if (!devtext_rx_irq())
                text_drop_typed();
        }
        if ((text_termios.c_lflag & ECHO) && c < ' ') {
            echo[0] = '^';
            echo[1] = (char) (c + '@');
            echo_len = sizeof echo;
        }
        pthread_mutex_unlock(&text_mutex);
        if (echo_len)
            text_console_write(echo, echo_len);

        /* roottask unbinds a session that ends. A failure here may only mean
         * that it has not finished binding this one, so the claim stays.
         */
        (void) proc_jobctl_signal_fg(ROOTTASK_PID, sid, sig);
    }
}

/* Without the RX interrupt, how often the watcher looks at the SBI console: a
 * poller waiting on it is woken within TEXT_WATCH_ARMED_MS of a key press once
 * the watcher has seen it armed.
 */
#define TEXT_WATCH_MS 50
#define TEXT_WATCH_ARMED_MS 10

/* At most one log line this often about input dropped on a full RX FIFO. */
#define TEXT_DROP_LOG_NS 1000000000ULL

/* Log the bytes the RX FIFO dropped since the last report. Watcher only. */
static void text_report_drops(void)
{
    static unsigned reported;
    static uint64_t last;
    unsigned dropped = devtext_rx_dropped();
    uint64_t now;

    if (dropped == reported)
        return;
    now = ioserv_tty_now();
    if (last && now - last < TEXT_DROP_LOG_NS)
        return;
    root_log("devtext: %u console input bytes dropped\n", dropped - reported);
    reported = dropped;
    last = now;
}

static void *text_watcher(void *arg)
{
    int armed = 0;

    (void) arg;
    for (;;) {
        long ms;

        if (devtext_rx_irq())
            ms = 0;
        else
            ms = armed ? TEXT_WATCH_ARMED_MS : TEXT_WATCH_MS;
        text_watch_wait(ms);
        root_mutex_lock(&text_mutex);
        armed = ioserv_notify_armed(text_notify_lists, IOSERV_NOTIFY_INPUT, 1);
        pthread_mutex_unlock(&text_mutex);

        /* With the interrupt only the watcher takes input, so it takes it even
         * with no session and no poller.
         */
        if (devtext_rx_irq() ||
            atomic_load_explicit(&text_sid, memory_order_relaxed) || armed)
            text_pump();
        text_report_drops();
        root_mutex_lock(&text_mutex);

        /* Look again: pollers may have armed or gone while the lock was
         * dropped, and this decides the wakeup and the next interval.
         */
        armed = ioserv_notify_armed(text_notify_lists, IOSERV_NOTIFY_INPUT, 1);
        if (armed && text_input.head != text_input.tail)
            ioserv_notify_trigger(text_notify_lists, 1, IOSERV_NOTIFY_INPUT);
        pthread_mutex_unlock(&text_mutex);
    }
    return NULL;
}

/* A blocked console read periodically looks for input, which it pumps itself
 * only without the RX interrupt, and checks for cancellation, hangup and the
 * per-read termios deadline.
 */
static int text_read(ioserv_context_t *ctp, io_read_t *msg, void *ocb)
{
    unsigned ioflag = ioserv_tty_ioflag(ocb);
    unsigned hangups;
    uid_t euid;
    int c;

    if (!(ioflag & _IO_FLAG_RD)) {
        return EBADF;
    }
    euid = ioserv_tty_client_uid(ctp->info.scoid);
    if ((c = text_access(ocb, euid, EACCES)) != 0) {
        return c;
    }

    if (ioflag & O_NONBLOCK) {
        if (msg->i.xtype & _IO_XFLAG_BLOCK) {
            ioflag &= ~(unsigned) O_NONBLOCK;
        }
    } else {
        if (msg->i.xtype & _IO_XFLAG_NONBLOCK) {
            ioflag |= O_NONBLOCK;
        }
    }

    switch (msg->i.xtype & _IO_XTYPE_MASK) {
    case _IO_XTYPE_NONE:
        break;
    default:
        /* We don't handle this xtype, return error */
        return ENOSYS;
    }

    if (!msg->i.nbytes) {
        /* Nothing requested so return EOF */
        _IO_SET_READ_NBYTES(ctp, 0);
        return EOK;
    }

    if ((c = text_jobctl_gate(ctp, 0, 0)) != EOK) {
        return c;
    }

    /* At most the receive buffer, so it fits an unsigned. */
    unsigned size = (unsigned) (msg->i.nbytes < ioserv_msg_room(ctp)
                                    ? msg->i.nbytes
                                    : ioserv_msg_room(ctp));
    struct tty_read_clock clock = {0};
    (void) text_attr(&hangups);
    for (;;) {
        struct _msg_info info;
        uint64_t to;

        /* A line that is hung up, or was since the read began, is at end of
         * file, for a reader that waits too.
         */
        if (!devtext_rx_irq())
            text_pump();
        euid = ioserv_tty_client_uid(ctp->info.scoid);
        root_mutex_lock(&text_mutex);

        /* The binding may have ended, or the reader changed user, while it
         * waited. The binding is asked about under the lock that takes the
         * input, so that the reader takes none of the next one's.
         */
        if ((c = ioserv_tty_access(&text_owner, ocb, euid, EACCES)) != 0) {
            pthread_mutex_unlock(&text_mutex);
            return c;
        }
        if (ioserv_tty_hung_up(&text_termios) || text_hangups != hangups) {
            pthread_mutex_unlock(&text_mutex);
            _IO_SET_READ_NBYTES(ctp, 0);
            return EOK;
        }
        unsigned consume;
        uint64_t now = ioserv_tty_now();
        c = ioserv_ldisc_read(&text_input, &text_termios, &clock, now,
                              ioflag & O_NONBLOCK, (char *) msg, size,
                              &consume);
        text_input.tail += consume;
        text_pump_resume();
        pthread_mutex_unlock(&text_mutex);
        if (c >= 0)
            break;
        if (ioflag & O_NONBLOCK)
            return EAGAIN;
        to = TEXT_WATCH_ARMED_MS * 1000000ULL;
        if (clock.deadline > now && clock.deadline - now < to)
            to = clock.deadline - now;
        (void) __timer_timeout_r(CLOCK_REALTIME, RTMUX_TIMEOUT_NANOSLEEP, 0,
                                 &to, NULL);
        if (msg_info(ctp->rcvid, &info) != -1 &&
            (info.flags & RTMUX_MI_UNBLOCK_REQ)) {
            return EINTR;
        }
    }
    _IO_SET_READ_NBYTES(ctp, c);
    return c ? IOSERV_PTR(ctp, msg, c) : EOK;
}

/* Write handler for /dev/text — emit bytes to the console.
 *
 * Parameters:
 *   ctp : I/O service context
 *   msg : the io_write request (data follows the header)
 *   ocb : open control block holding the io flags
 * Return value: EOK on success, or an errno on failure.
 */
static int text_write(ioserv_context_t *ctp, io_write_t *msg, void *ocb)
{
    unsigned ioflag = (unsigned) (uintptr_t) ocb;
    struct termios t;
    int err;

    if (!(ioflag & _IO_FLAG_WR)) {
        return EBADF;
    }

    switch (msg->i.xtype & _IO_XTYPE_MASK) {
    case _IO_XTYPE_NONE:
        break;
    default:
        /* We don't handle this xtype, return error */
        return ENOSYS;
    }

    t = text_attr(NULL);
    if ((err = ioserv_tty_write_err(&t)) != 0)
        return err;
    if ((err = text_jobctl_gate(ctp, 1, t.c_lflag)) != EOK) {
        return err;
    }

    /* nbytes is a signed int32 copied from the untrusted client. The clamp
     * below only catches a too-large positive value; a negative nbytes would
     * pass it and then sign-extend through (size_t) into a huge length, walking
     * roottask memory past the message buffer (console info-leak, then a fault
     * that takes down pid 1). Reject it up front: writing is not checked.
     */
    if (msg->i.nbytes < 0)
        return EINVAL;

    /* Print only what this message carried: a larger nbytes would echo the
     * stale tail of an earlier client's message from the receive buffer.
     */
    size_t carried = (size_t) ctp->size > sizeof msg->i
                         ? (size_t) ctp->size - sizeof msg->i
                         : 0;
    if ((size_t) msg->i.nbytes > carried)
        msg->i.nbytes = (int32_t) carried;
    text_console_write((char *) (&msg->i) + sizeof msg->i,
                       (size_t) msg->i.nbytes);
    _IO_SET_WRITE_NBYTES(ctp, msg->i.nbytes);
    return EOK;
}

/* Stat handler for /dev/text — fill in a character-device stat buffer.
 *
 * Parameters:
 *   ctp : I/O service context
 *   msg : the io_stat request / reply buffer
 *   ocb : open control block (unused)
 * Return value: a I/O service reply with the stat structure.
 */
static int text_stat(ioserv_context_t *ctp, io_stat_t *msg, void *ocb)
{
    memset(&msg->o, 0x00, sizeof msg->o);
    msg->o.st_ino = PINO_TEXT;
    msg->o.st_size = 1;
    msg->o.st_ctime = msg->o.st_mtime = msg->o.st_atime = time(0);
    msg->o.st_mode = 0620 | S_IFCHR;
    root_mutex_lock(&text_mutex);
    msg->o.st_uid = text_owner.uid;
    msg->o.st_gid = text_owner.gid;
    pthread_mutex_unlock(&text_mutex);
    msg->o.st_nlink = 1;
    msg->o.st_dev = (ctp->info.srcnd << RTMUX_NODE_BITS) | path_devno;
    msg->o.st_rdev = (ctp->info.srcnd << RTMUX_NODE_BITS) | text_devno;
    return IOSERV_PTR(ctp, &msg->o, sizeof msg->o);
}

/* roottask gave the terminal a holder. A new generation also drops the input
 * the binding that ended left unread, and wakes the pollers it armed; a read it
 * left waiting ends when it next looks.
 */
static void text_set_owner(const struct tty_owner *set)
{
    root_mutex_lock(&text_mutex);
    if (ioserv_tty_set_owner(&text_owner, set)) {
        text_input.tail = text_input.head;
        text_input.editing = 0;
        text_drop_typed();
        ioserv_tty_wake_all(text_notify_lists);
    }
    pthread_mutex_unlock(&text_mutex);
}

/* Devctl handler for /dev/text — minimal termios and flag support.
 *
 * Handles the GETFLAGS/SETFLAGS, ISATTY, TCGETATTR/TCSETATTR*,
 * TCGETPGRP/TCSETPGRP, TCGETSID, and TCFLUSH/TCDRAIN/TCFLOW commands.
 * Parameters:
 *   ctp : I/O service context
 *   msg : the io_devctl request / reply buffer (data follows header)
 *   ocb : open control block holding the io flags
 * Return value: a I/O service reply or EOK on success, ENOSYS for unknown
 *               commands.
 */
static int text_devctl(ioserv_context_t *ctp, io_devctl_t *msg, void *ocb)
{
    union {
        int oflag;
        int mountflag;
        int qsel;
        int flow;
        struct termios tios;
        pid_t pgrp;
        struct tty_owner owner;
    } *data = (void *) (msg + 1);
    unsigned ioflag = (unsigned) (uintptr_t) ocb;
    size_t nbytes = 0;
    uid_t euid = (uid_t) -1;
    int err;

    /* What changes the terminal, or its input, is the holder's. The changes
     * made under text_mutex are checked again there.
     */
    if (ioserv_tty_holder_cmd(msg->i.devctl_cmd)) {
        euid = ioserv_tty_client_uid(ctp->info.scoid);
        if ((err = text_access(ocb, euid, EPERM)) != 0)
            return err;
    }

    switch ((unsigned) msg->i.devctl_cmd) {
    case DEVCTL_GET_FLAGS:
        data->oflag = io_oflag(ioflag, ~0u);
        nbytes = sizeof data->oflag;
        break;

    case DEVCTL_SET_FLAGS:
        break;

    case DEVCTL_TTY_ISATTY:
        break;

    case DEVCTL_TTY_GET_ATTR:
        root_mutex_lock(&text_mutex);
        memcpy(data, &text_termios, sizeof(struct termios));
        pthread_mutex_unlock(&text_mutex);
        nbytes = sizeof(struct termios);
        break;

    case DEVCTL_TTY_SET_ATTR:
    case DEVCTL_TTY_SET_ATTR_DRAIN:
    case DEVCTL_TTY_SET_ATTR_FLUSH:
        if (!ioserv_devctl_sent(ctp, msg, sizeof(struct termios)))
            return EINVAL;
        root_mutex_lock(&text_mutex);
        if ((err = ioserv_tty_access(&text_owner, ocb, euid, EPERM)) != 0) {
            pthread_mutex_unlock(&text_mutex);
            return err;
        }
        int flush = msg->i.devctl_cmd == DEVCTL_TTY_SET_ATTR_FLUSH;
        ioserv_ldisc_set(&text_input, &text_termios,
                         (const struct termios *) data, flush);

        /* Without a flush, leaving ICANON drops EOF events, which can make room
         * the stalled watcher must be woken for.
         */
        if (flush)
            text_drop_typed();
        else
            text_pump_resume();
        memcpy(&text_termios, data, sizeof(struct termios));
        ioserv_tty_hangup_wake(text_notify_lists, &text_termios);
        if (ioserv_tty_hung_up(&text_termios))
            text_hangups++;
        pthread_mutex_unlock(&text_mutex);
        break;

    case DEVCTL_TTY_GET_PGRP:
        *(pid_t *) data =
            atomic_load_explicit(&text_pgrp, memory_order_relaxed);
        nbytes = sizeof(pid_t);
        break;

    case DEVCTL_TTY_GET_SID:
        *(pid_t *) data = atomic_load_explicit(&text_sid, memory_order_relaxed);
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
        if ((err = proc_jobctl_setpgrp(ROOTTASK_PID, ctp->info.pid, pgrp)) !=
            EOK)
            return err;
        atomic_store_explicit(&text_pgrp, pgrp, memory_order_relaxed);
        break;
    }

    case DEVCTL_TTY_SET_SID:
        /* Roottask binds the terminal to a session; the leader's group leads
         * (POSIX 7.1.1.3).
         */
        if (ctp->info.pid != ROOTTASK_PID)
            return EPERM; /* only roottask binds the terminal */
        if (!ioserv_devctl_sent(ctp, msg, sizeof(pid_t)) || *(pid_t *) data < 0)
            return EINVAL; /* 0 unbinds the terminal */
        atomic_store_explicit(&text_sid, *(pid_t *) data, memory_order_relaxed);
        atomic_store_explicit(&text_pgrp, *(pid_t *) data,
                              memory_order_relaxed);
        break;

    case DEVCTL_TTY_SET_OWNER:
        if (ctp->info.pid != ROOTTASK_PID)
            return EPERM; /* only roottask says who holds it */
        if (!ioserv_devctl_sent(ctp, msg, sizeof data->owner))
            return EINVAL;
        text_set_owner(&data->owner);
        break;

    case DEVCTL_TTY_FLUSH:
        /* Discard the edited line, queued records and whatever bytes have been
         * received and not yet taken. Output is written synchronously, so an
         * output flush has nothing to discard. nbytes is caller-supplied, so
         * reject a payload too short to hold the queue selector rather than
         * reading past it.
         */
        if (!ioserv_devctl_sent(ctp, msg, sizeof data->qsel))
            return EINVAL;
        if (data->qsel == TCIFLUSH || data->qsel == TCIOFLUSH) {
            root_mutex_lock(&text_mutex);
            if ((err = ioserv_tty_access(&text_owner, ocb, euid, EPERM)) == 0) {
                text_input.tail = text_input.head;
                text_input.editing = 0;
                text_drop_typed();
            }
            pthread_mutex_unlock(&text_mutex);
            if (err)
                return err;
        }
        break;

    case DEVCTL_TTY_DRAIN:
        /* Console output is written synchronously, so anything already written
         * has been transmitted — there is nothing to wait for.
         */
        break;

    case DEVCTL_TTY_SENDBREAK:
        /* The SBI console is not an asynchronous serial line, so POSIX has
         * tcsendbreak() take no action and succeed.
         */
        break;

    case DEVCTL_TTY_FLOW:
        if (!ioserv_devctl_sent(ctp, msg, sizeof data->flow))
            return EINVAL;
        switch (data->flow) {
        case TCIOFF: {
            char ch = (char) text_attr(NULL).c_cc[VSTOP];

            text_console_write(&ch, 1);
            break;
        }
        case TCION: {
            char ch = (char) text_attr(NULL).c_cc[VSTART];

            text_console_write(&ch, 1);
            break;
        }
        case TCOOFF:
        case TCOON:
            /* /dev/text output is synchronous; there is no queued output to
             * suspend or resume.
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

/* _IO_NOTIFY for poll() and select(). Input is ready once a read would return a
 * character at once: without the RX interrupt, what the console holds is moved
 * into the ring first, so a character typed before the poller armed is seen.
 * Output is written synchronously, so it is always ready. The ring is checked
 * and the arm made under text_mutex, which the watcher also takes before it
 * wakes pollers, so a character it queues after the check still finds the arm.
 */
static int text_notify(ioserv_context_t *ctp, io_notify_t *msg, void *ocb)
{
    unsigned trig = _NOTIFY_COND_OUTPUT;
    uid_t euid = ioserv_tty_client_uid(ctp->info.scoid);
    int refused;
    int ret;

    if ((msg->i.flags & (unsigned) _NOTIFY_COND_INPUT) && !devtext_rx_irq())
        text_pump();
    root_mutex_lock(&text_mutex);
    refused = ioserv_tty_access(&text_owner, ocb, euid, EACCES);
    if (ioserv_tty_hung_up(&text_termios)) /* POLLHUP, never writable */
        trig = 0;
    else if (!refused && text_input.head != text_input.tail)
        trig |= _NOTIFY_COND_INPUT;

    /* A read that would be refused returns at once, so it is ready, and such a
     * poller is not told when input arrives.
     */
    if (refused && (msg->i.flags & (unsigned) _NOTIFY_COND_INPUT))
        trig |= _NOTIFY_COND_INPUT;
    ret = ioserv_notify(ctp, msg, text_notify_lists, trig,
                        ioserv_tty_hup(&text_termios), NULL);
    pthread_mutex_unlock(&text_mutex);
    if (ret == EAGAIN && !devtext_rx_irq())
        text_watch_post();
    return ret;
}

/* A closed open takes its arms with it. */
static int text_close_dup(ioserv_context_t *ctp, io_close_t *msg, void *ocb)
{
    (void) msg;
    (void) ocb;
    root_mutex_lock(&text_mutex);
    ioserv_notify_remove(ctp, text_notify_lists);
    pthread_mutex_unlock(&text_mutex);
    return EOK;
}

/* _IO_OPENFD: roottask opens a second connection to the terminal when it makes
 * it a session's controlling terminal (_PROC_SESSION_TCSETSID).
 */
static int text_openfd(ioserv_context_t *ctp, io_openfd_t *msg, void *ocb)
{
    unsigned requested = msg->i.ioflag;
    unsigned have;
    uint32_t gen;

    if (msg->i.xtype != _IO_OPENFD_NONE)
        return ENOSYS;
    have = ioserv_tty_ioflag(ocb);
    if (ctp->info.pid == ROOTTASK_PID)
        have |= _IO_FLAG_WR; /* binding: anybody may write */
    if ((requested & _IO_FLAG_MASK & ~have) != 0)
        return EACCES;

    /* An open from a binding that has ended cannot be made new again, nor bind
     * the terminal to its session.
     */
    root_mutex_lock(&text_mutex);
    gen = text_owner.gen;
    pthread_mutex_unlock(&text_mutex);
    if (ioserv_tty_gen(ocb) < gen)
        return EIO;
    /* A new open for reading, as through /dev/tty, is checked like any. */
    if ((requested & _IO_FLAG_RD) && ctp->info.pid != ROOTTASK_PID) {
        int err =
            text_access(ocb, ioserv_tty_client_uid(ctp->info.scoid), EACCES);

        if (err)
            return err;
    }
    if (ioserv_open_bind(ctp, ioserv_tty_ocb(requested, ioserv_tty_gen(ocb)),
                         0) == -1)
        return errno;
    return EOK;
}

static const ioserv_ops_t text_io_funcs = {
    .nfuncs = IOSERV_IO_NFUNCS,
    .read = text_read,
    .write = text_write,
    .stat = text_stat,
    .devctl = text_devctl,
    .notify = text_notify,
    .openfd = text_openfd,
    .close_dup = text_close_dup,
};

/* Open handler for /dev/text — bind the connection with its io flags.
 *
 * Parameters:
 *   ctp    : I/O service context
 *   msg    : the io_open request
 *   handle : connect handle (unused)
 *   extra  : extra open data (unused)
 * Return value: EOK on success, or errno on bind failure.
 */
static int text_open(ioserv_context_t *ctp,
                     io_open_t *msg,
                     void *handle,
                     void *extra)
{
    uint32_t gen;
    void *ocb;
    int err;

    root_trace("text_open: rcvid=0x%x ioflag=0x%x\n", ctp->rcvid,
               msg->connect.ioflag);
    root_mutex_lock(&text_mutex);
    gen = text_owner.gen;
    pthread_mutex_unlock(&text_mutex);
    ocb = ioserv_tty_ocb(msg->connect.ioflag, gen);
    if ((msg->connect.ioflag & _IO_FLAG_RD) &&
        (err = text_access(ocb, ioserv_tty_client_uid(ctp->info.scoid),
                           EACCES)) != 0) {
        return err;
    }
    if (ioserv_open_bind(ctp, ocb, 0) == -1) {
        root_log("text_open: ioserv_open_bind FAILED errno=%d\n", errno);
        return errno;
    }
    return EOK;
}

static const ioserv_connect_ops_t text_connect_funcs = {
    .nfuncs = IOSERV_CONNECT_NFUNCS,
    .open = text_open,
};

/* Initialize the /dev/text device.
 *
 * Sets up sensible terminal defaults, attaches the I/O service at /dev/text,
 * and allocates its device number.
 */
void devtext_init(void)
{
    /* Priority inheritance: see the comment at text_mutex. */
    root_mutex_init_pi(&text_mutex);
    root_mutex_init_pi(&text_out_mutex);
    ioserv_tty_cooked(&text_termios);

    {
        struct _thread_attr attr;

        if (sync_type_create_r(RTMUX_SYNC_SEM, &text_watch_sem, NULL) != EOK)
            crash();
        memset(&attr, 0, sizeof attr);
        attr.stackaddr = text_watcher_stack;
        attr.stacksize = sizeof text_watcher_stack;
        attr.flags = PTHREAD_CREATE_DETACHED;
        if (__thread_create(0, text_watcher, NULL, &attr) < 0)
            crash();
    }

    ioserv_attach(dpp, NULL, "/dev/text", 0, 0, &text_connect_funcs,
                  &text_io_funcs, 0);
    hwres_proc_devno("dev", &text_devno, -1, 0);
}

static void text_rx_quiesce(void)
{
    root_mutex_lock(&text_mutex);
    pthread_mutex_unlock(&text_mutex);
}

/* Take console input from the UART's interrupt where it can be. After
 * devtext_init(), and after vm_init(): mapping the UART may need a page table.
 */
void devtext_rx_start(void)
{
    devtext_rx_init(text_watch_post, text_rx_quiesce);
}
