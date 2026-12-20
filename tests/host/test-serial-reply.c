/*
 * Host-side test for the serial driver's reply-then-consume rule.
 *
 * The window between the liveness check and the reply (a reader dying there)
 * cannot be hit on demand from a guest test, so this compiles the shared
 * serial service and stubs the IPC calls: a failed msg_reply must leave the
 * cooked byte for the next reader, a successful one must consume it. It also
 * drives the _IO_NOTIFY handler: readiness is level-sensitive, an arm is woken
 * once by input, a repeated entry asking for nothing keeps it, and a close
 * drops it. The shared notification lists (lib/libc/ioserv/notify-list.c) are
 * linked in. Last, who may read or control the line: only roottask names the
 * holder, a new generation ends the parked read and what older opens could do,
 * and every control call is checked.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <assert.h>
#include <stdio.h>

#include <stdint.h>

#include "serial.c"

/* The caller's scheduling, and what it was while the read timer was created: an
 * event priority is held to its creator's.
 */
static int sched_policy = SCHED_FIFO, sched_priority = RTMUX_PRIO_SERVER;
static int created_priority, created_event_priority;

int __sched_get(pid_t pid, int tid, struct sched_param *param)
{
    (void) pid;
    (void) tid;
    param->sched_priority = sched_priority;
    return sched_policy;
}

int __sched_set(pid_t pid,
                int tid,
                int policy,
                const struct sched_param *param)
{
    (void) pid;
    (void) tid;
    sched_policy = policy;
    sched_priority = param->sched_priority;
    return 0;
}

int timer_create(clockid_t id, struct sigevent *event, timer_t *timer)
{
    (void) id;
    created_priority = sched_priority;
    created_event_priority = event->sigev_priority;
    *timer = 1;
    return 0;
}

int timer_settime(timer_t timer,
                  int flags,
                  const struct itimerspec *spec,
                  struct itimerspec *old)
{
    (void) timer;
    (void) flags;
    (void) spec;
    (void) old;
    return 0;
}

static int reply_result;      /* what the stubbed msg_reply returns */
static int reply_calls;
static int reply_byte = -1;

void tx_byte(uint8_t c) { (void) c; }
void tx_drain(void) {}
int tx_break(void) { return EOK; }

/* The driver start-up (serial_serve and its interrupt thread) is not driven
 * here; these only let it link.
 */
int uart_drain_rx(void) { return 0; }
void dbgprintf(const char *fmt, ...) { (void) fmt; }
int thread_ctl(int cmd, void *data) { (void) cmd, (void) data; return -1; }
int interrupt_attach_thread(int intr, unsigned flags)
{
    (void) intr, (void) flags;
    return -1;
}
int interrupt_wait(int flags, const uint64_t *timeout)
{
    (void) flags, (void) timeout;
    return -1;
}
int __interrupt_unmask(int intr, int id) { (void) intr, (void) id; return -1; }
int msg_send_notification(int coid, int priority, int code, int value)
{
    (void) coid, (void) priority, (void) code, (void) value;
    return -1;
}
dispatch_t *dispatch_create(void) { return NULL; }
dispatch_context_t *dispatch_context_alloc(dispatch_t *dpp)
{
    (void) dpp;
    return NULL;
}
dispatch_context_t *dispatch_block(dispatch_context_t *ctp) { return ctp; }
int dispatch_handler(dispatch_context_t *ctp) { (void) ctp; return -1; }
int ioserv_attach(dispatch_t *dpp,
                  ioserv_attr_t *attr,
                  const char *path,
                  enum _file_type file_type,
                  unsigned flags,
                  const ioserv_connect_ops_t *connect_ops,
                  const ioserv_ops_t *io_ops,
                  IOSERV_HANDLE_T *handle)
{
    (void) dpp, (void) attr, (void) path, (void) file_type, (void) flags;
    (void) connect_ops, (void) io_ops, (void) handle;
    return -1;
}
int ioserv_devino(int id, dev_t *pdevno, ino_t *pino)
{
    (void) id, (void) pdevno, (void) pino;
    return -1;
}
int message_connect(dispatch_t *dpp, int flags) { (void) dpp, (void) flags; return -1; }
int notification_attach(dispatch_t *dpp,
                        int flags,
                        int code,
                        int (*func)(message_context_t *, int, unsigned, void *),
                        void *handle)
{
    (void) dpp, (void) flags, (void) code, (void) func, (void) handle;
    return -1;
}
int rtmux_detach(int status) { (void) status; return -1; }

int msg_info(int rcvid, struct _msg_info *info)
{
    (void) rcvid;
    memset(info, 0, sizeof *info);
    info->scoid = 7;
    return 0;
}

static int error_rcvid = -1;
static int error_code;

int msg_error(int rcvid, int err)
{
    error_rcvid = rcvid;
    error_code = err;
    return 0;
}

/* Not reached: the one _IO_OPENFD driven here is refused. */
int ioserv_open_bind(ioserv_context_t *ctp,
                     IOSERV_OCB_T *ocb,
                     const ioserv_ops_t *io_ops)
{
    (void) ctp;
    (void) ocb;
    (void) io_ops;
    return -1;
}

static uid_t client_uid; /* the effective uid of whoever sends */

int connect_client_info(int scoid, struct _client_info *info, int ngroups)
{
    (void) scoid;
    (void) ngroups;
    memset(info, 0, sizeof *info);
    info->cred.euid = client_uid;
    return 0;
}

/* The job-control query goes to roottask; no session is bound in this test, so
 * the stub answers like a roottask with nothing to report, or with the error in
 * jobctl_error.
 */
static int jobctl_error;

int msg_sendnc(int coid, const void *smsg, size_t sbytes, void *rmsg, size_t rbytes)
{
    (void) coid;
    (void) smsg;
    (void) sbytes;
    if (jobctl_error) {
        errno = jobctl_error;
        return -1;
    }
    if (rmsg)
        memset(rmsg, 0, rbytes);
    return 0;
}

static int host_errno;
int *__get_errno_ptr(void)
{
    return &host_errno;
}

int msg_reply(int rcvid, int status, const void *msg, int bytes)
{
    (void) rcvid;
    (void) status;
    assert(bytes == 1);
    reply_byte = *(const unsigned char *) msg;
    reply_calls++;
    return reply_result;
}

static int deliver_calls;
static int deliver_rcvid = -1;

int msg_deliver_event(int rcvid, const struct sigevent *event)
{
    (void) event;
    deliver_rcvid = rcvid;
    deliver_calls++;
    return 0;
}

/* One _IO_NOTIFY from client thread rcvid on open coid; returns the handler's
 * status and leaves the satisfied conditions in *sat.
 */
static int notify(int rcvid, int coid, int action, unsigned cond, unsigned *sat)
{
    ioserv_context_t ctp;
    io_notify_t msg;
    int rc;

    memset(&ctp, 0, sizeof ctp);
    memset(&msg, 0, sizeof msg);
    ctp.rcvid = rcvid;
    ctp.info.scoid = 7;
    ctp.info.coid = coid;
    msg.i.type = _IO_NOTIFY;
    msg.i.action = action;
    msg.i.flags = cond;
    SIGEV_NOTIFICATION_INIT(&msg.i.event, 5, -1, 0, 0);
    rc = ser_notify(&ctp, &msg, NULL);
    *sat = msg.o.flags;
    return rc;
}

static void close_open(int coid)
{
    ioserv_context_t ctp;

    memset(&ctp, 0, sizeof ctp);
    ctp.info.scoid = 7;
    ctp.info.coid = coid;
    (void) ser_close_dup(&ctp, NULL, NULL);
}

/* Nodes on the input list: all of them, or only those still armed. */
static int input_nodes(int armed_only)
{
    const ioserv_notify_event_t *e;
    int n = 0;

    for (e = ser_notify_lists[IOSERV_NOTIFY_INPUT].list; e; e = e->next)
        if (!armed_only || SIGEV_GET_TYPE(&e->event) != SIGEV_NONE)
            n++;
    return n;
}

static void test_notify(void)
{
    unsigned sat;

    serial_flush_input();

    /* Output never waits; idle input arms and answers EAGAIN. */
    assert(notify(10, 3, _NOTIFY_ACTION_CONDARM, _NOTIFY_COND_OUTPUT, &sat) !=
               EAGAIN &&
           sat == _NOTIFY_COND_OUTPUT);
    assert(notify(10, 3, _NOTIFY_ACTION_CONDARM, _NOTIFY_COND_INPUT, &sat) ==
           EAGAIN);
    assert(input_nodes(1) == 1);

    /* A repeated entry for the descriptor asking for nothing keeps the arm. */
    assert(notify(10, 3, _NOTIFY_ACTION_CONDARM, 0, &sat) == EAGAIN);
    assert(input_nodes(1) == 1);

    /* A byte wakes the poller once and disarms it. */
    rxbuf_put('p');
    rx_notification_handler(NULL, 0, 0, NULL);
    assert(deliver_calls == 1 && deliver_rcvid == 10);
    assert(input_nodes(1) == 0);

    /* Data already queued is reported at once: no arm, no notification. */
    assert(notify(11, 3, _NOTIFY_ACTION_CONDARM, _NOTIFY_COND_INPUT, &sat) !=
               EAGAIN &&
           (sat & _NOTIFY_COND_INPUT));
    assert(input_nodes(1) == 0);
    serial_flush_input();

    /* A partial canonical line is not readable; its newline makes it so. */
    ser_termios.c_lflag |= ICANON;
    assert(notify(12, 3, _NOTIFY_ACTION_CONDARM, _NOTIFY_COND_INPUT, &sat) ==
           EAGAIN);
    rxbuf_put('q');
    rx_notification_handler(NULL, 0, 0, NULL);
    assert(deliver_calls == 1 && input_nodes(1) == 1);
    rxbuf_put('\n');
    rx_notification_handler(NULL, 0, 0, NULL);
    assert(deliver_calls == 2 && deliver_rcvid == 12);
    ser_termios.c_lflag &= ~(tcflag_t) ICANON;
    serial_flush_input();

    /* The POLL pass disarms; a close drops only its own open's arms. */
    assert(notify(13, 3, _NOTIFY_ACTION_CONDARM, _NOTIFY_COND_INPUT, &sat) ==
           EAGAIN);
    (void) notify(13, 3, _NOTIFY_ACTION_POLL, _NOTIFY_COND_INPUT, &sat);
    assert(sat == 0 && input_nodes(1) == 0);
    assert(notify(14, 3, _NOTIFY_ACTION_CONDARM, _NOTIFY_COND_INPUT, &sat) ==
           EAGAIN);
    assert(notify(15, 4, _NOTIFY_ACTION_CONDARM, _NOTIFY_COND_INPUT, &sat) ==
           EAGAIN);
    assert(input_nodes(1) == 2);
    close_open(4);
    assert(input_nodes(1) == 1 &&
           ser_notify_lists[IOSERV_NOTIFY_INPUT].list->coid == 3);
    close_open(3);
    assert(input_nodes(0) == 0);

    /* The poll pass and a ready reply allocate nothing, so they cannot fail
     * with ENOMEM: only recording an arm does.
     */
    assert(notify(16, 5, _NOTIFY_ACTION_POLL, _NOTIFY_COND_INPUT, &sat) !=
               ENOMEM &&
           input_nodes(0) == 0);
    assert(notify(16, 5, _NOTIFY_ACTION_CONDARM, _NOTIFY_COND_OUTPUT, &sat) !=
               EAGAIN &&
           sat == _NOTIFY_COND_OUTPUT &&
           ser_notify_lists[IOSERV_NOTIFY_OUTPUT].list == NULL);

    /* A disarmed arm no longer counts as a waiter. */
    assert(notify(17, 5, _NOTIFY_ACTION_CONDARM, _NOTIFY_COND_INPUT, &sat) ==
           EAGAIN);
    assert(ioserv_notify_armed(ser_notify_lists, IOSERV_NOTIFY_INPUT, 1));
    (void) notify(17, 5, _NOTIFY_ACTION_POLL, _NOTIFY_COND_INPUT, &sat);
    assert(!ioserv_notify_armed(ser_notify_lists, IOSERV_NOTIFY_INPUT, 1));
    close_open(5);
    assert(input_nodes(0) == 0);
    rxbuf_put('r');
    rx_notification_handler(NULL, 0, 0, NULL);
    assert(deliver_calls == 2);
    serial_flush_input();
}

static void park_reader(void)
{
    pending_size = 1;
    pending_rcvid = 42;
    pending_scoid = 7;
    pending_coid = 3;
}

/* One devctl of cmd through ocb from process pid, carrying size bytes of data.
 */
static int control(pid_t pid,
                   void *ocb,
                   unsigned cmd,
                   const void *data,
                   size_t size)
{
    static union {
        io_devctl_t msg;
        char bytes[256];
    } u;
    ioserv_context_t ctp;

    memset(&ctp, 0, sizeof ctp);
    memset(&u, 0, sizeof u);
    ctp.rcvid = 30;
    ctp.info.scoid = 7;
    ctp.info.coid = 3;
    ctp.info.pid = pid;
    ctp.size = (int) (sizeof u.msg + size);
    u.msg.i.devctl_cmd = cmd;
    u.msg.i.nbytes = (int32_t) size;
    memcpy(&u.msg + 1, data, size);
    return ser_devctl(&ctp, &u.msg, ocb);
}

static void test_owner(void)
{
    void *old = ioserv_tty_ocb(_IO_FLAG_RD | _IO_FLAG_WR, 0);
    void *now = ioserv_tty_ocb(_IO_FLAG_RD | _IO_FLAG_WR, 2);
    struct tty_owner user = {.uid = 1000, .gid = 1000};
    struct tty_owner next = {.uid = 1000, .gid = 1000, .gen = 2};
    struct termios t = ser_termios;
    int queue = TCIFLUSH;
    io_openfd_t openfd;
    ioserv_context_t ctp;
    unsigned sat;

    /* Only roottask says who holds the line. */
    client_uid = 0;
    assert(control(ROOTTASK_PID + 100, old, DEVCTL_TTY_SET_OWNER, &user,
                   sizeof user) == EPERM);
    assert(ser_owner.uid == 0);
    (void) control(ROOTTASK_PID, old, DEVCTL_TTY_SET_OWNER, &user, sizeof user);
    assert(ser_owner.uid == 1000);

    /* Another user is refused every control call, the holder none. */
    client_uid = 1001;
    assert(control(100, old, DEVCTL_TTY_SET_ATTR, &t, sizeof t) == EPERM);
    assert(control(100, old, DEVCTL_TTY_SET_ATTR_DRAIN, &t, sizeof t) == EPERM);
    assert(control(100, old, DEVCTL_TTY_SET_ATTR_FLUSH, &t, sizeof t) == EPERM);
    assert(control(100, old, DEVCTL_TTY_FLUSH, &queue, sizeof queue) == EPERM);
    assert(control(100, old, DEVCTL_TTY_FLOW, &queue, sizeof queue) == EPERM);
    assert(control(100, old, DEVCTL_TTY_SENDBREAK, &queue, sizeof queue) ==
           EPERM);
    client_uid = 1000;
    assert(control(100, old, DEVCTL_TTY_FLUSH, &queue, sizeof queue) != EPERM);

    /* A new generation answers the parked read, drops unread input and wakes the
     * armed poller; the old open can do nothing more, even for the same user.
     */
    serial_flush_input();
    assert(notify(20, 3, _NOTIFY_ACTION_CONDARM, _NOTIFY_COND_INPUT, &sat) ==
           EAGAIN);
    park_reader();
    client_uid = 1000; /* the parked reader's */
    pending_ocb = old;
    error_rcvid = -1;
    deliver_rcvid = -1;
    (void) control(ROOTTASK_PID, old, DEVCTL_TTY_SET_OWNER, &next, sizeof next);
    assert(pending_rcvid == -1 && error_rcvid == 42 && error_code == EIO);
    assert(deliver_rcvid == 20);
    assert(control(100, old, DEVCTL_TTY_SET_ATTR, &t, sizeof t) == EIO);
    assert(control(100, old, DEVCTL_TTY_FLUSH, &queue, sizeof queue) == EIO);
    assert(control(100, now, DEVCTL_TTY_FLUSH, &queue, sizeof queue) != EIO);
    /* notify() polls through a generation 0 open: a read of it would be
     * refused at once, so it is ready.
     */
    assert(notify(21, 3, _NOTIFY_ACTION_CONDARM, _NOTIFY_COND_INPUT, &sat) !=
               EAGAIN &&
           (sat & _NOTIFY_COND_INPUT));

    /* Nor can it be made new through _IO_OPENFD. */
    memset(&ctp, 0, sizeof ctp);
    memset(&openfd, 0, sizeof openfd);
    openfd.i.ioflag = _IO_FLAG_RD;
    openfd.i.xtype = _IO_OPENFD_NONE;
    assert(ser_openfd(&ctp, &openfd, old) == EIO);
    ctp.info.pid = ROOTTASK_PID; /* binding a session with it */
    assert(ser_openfd(&ctp, &openfd, old) == EIO);

    /* A parked reader who is no longer permitted is answered on a change of
     * holder within one generation too.
     */
    park_reader();
    client_uid = 1000; /* the parked reader's */
    pending_ocb = now;
    user.uid = 1001;
    (void) control(ROOTTASK_PID, now, DEVCTL_TTY_SET_OWNER, &user, sizeof user);
    assert(pending_rcvid == -1 && error_code == EACCES);

    /* A reader that changes user while parked gets nothing typed afterwards. */
    client_uid = 1001;
    park_reader();
    pending_ocb = now;
    client_uid = 1002;
    error_code = 0;
    reply_calls = 0;
    rxbuf_put('s');
    rx_notification_handler(NULL, 0, 0, NULL);
    assert(pending_rcvid == -1 && error_code == EACCES && reply_calls == 0);
    assert(ser_input.head != ser_input.tail);
    serial_flush_input();

    /* A new open for reading from an old one is checked, unless roottask binds
     * the line with it, which may add writing to a read-only open.
     */
    openfd.i.ioflag = _IO_FLAG_RD;
    memset(&ctp, 0, sizeof ctp);
    ctp.info.pid = 100;
    assert(ser_openfd(&ctp, &openfd, now) == EACCES);
    openfd.i.ioflag = _IO_FLAG_RD | _IO_FLAG_WR;
    assert(ser_openfd(&ctp, &openfd, ioserv_tty_ocb(_IO_FLAG_RD, 2)) == EACCES);
    ctp.info.pid = ROOTTASK_PID;
    client_uid = 0;
    assert(ser_openfd(&ctp, &openfd, ioserv_tty_ocb(_IO_FLAG_RD, 2)) != EACCES);
    assert(ser_openfd(&ctp, &openfd, ioserv_tty_ocb(_IO_FLAG_WR, 2)) == EACCES);

    /* A signal key that finds no session yet, as before roottask has finished a
     * binding, leaves the line claimed for it.
     */
    ser_sid = 7;
    ser_termios.c_lflag |= ISIG;
    jobctl_error = ESRCH;
    assert(ser_signal_char(ser_termios.c_cc[VINTR]));
    assert(ser_sid == 7);
    jobctl_error = 0;
    ser_sid = 0;
}

int main(void)
{
    assert(ser_create_read_timer() == 0);
    assert(created_event_priority == RTMUX_PRIO_DEVICE_IST &&
           created_priority >= created_event_priority);
    assert(sched_policy == SCHED_FIFO && sched_priority == RTMUX_PRIO_SERVER);
    serial_termios_init();
    ser_termios.c_lflag &= ~(tcflag_t) (ICANON | ECHO);

    /* Reply fails: the reader is gone, the byte survives for the next one. */
    park_reader();
    rxbuf_put('a');
    reply_result = -1;
    rx_notification_handler(NULL, 0, 0, NULL);
    assert(reply_calls == 1 && reply_byte == 'a');
    assert(pending_rcvid == -1);
    assert(ser_input.tail != ser_input.head &&
           ser_input.queue[ser_input.tail % TTY_QUEUE] == 'a');

    /* The next reader gets that same byte, and a good reply consumes it. */
    park_reader();
    reply_result = 0;
    rx_notification_handler(NULL, 0, 0, NULL);
    assert(reply_calls == 2 && reply_byte == 'a');
    assert(ser_input.head == ser_input.tail);

    /* A later byte is not skipped or duplicated. */
    park_reader();
    rxbuf_put('b');
    rx_notification_handler(NULL, 0, 0, NULL);
    assert(reply_calls == 3 && reply_byte == 'b');
    assert(ser_input.head == ser_input.tail);

    test_notify();
    test_owner();

    printf("serial-reply: ok\n");
    return 0;
}
