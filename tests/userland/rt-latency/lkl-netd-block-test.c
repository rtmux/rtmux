/*
 * lkl-netd-block-test - blocking reads and writes of lkl-netd data sockets.
 *
 * A read or write that finds its socket not ready must not hold lkl-netd's
 * admission lock while it waits: the server parks it and answers it when the
 * socket is ready, so other requests are served meanwhile. The peer is the
 * lkl-netd-poll host helper at 10.0.2.2:
 *
 *   8004 idle    accepts, reads and says nothing
 *   8009 slow    sends "hello" ten seconds after accept
 *   8010 sink    accepts and never reads
 *   8013 echo    (UDP) sends each datagram back; answers "?max" with the
 *                length of the largest one since the last "?max"
 *
 * Cases: a read that blocks ten seconds and then gets the bytes the host sent,
 * while /net/stats and a second connection answer within 50 ms and an
 * O_NONBLOCK read of a silent socket fails EAGAIN within 50 ms; a parked read
 * that a signal interrupts, one that a "close" of the slot ends, and one that
 * closing its descriptor ends while a duplicate keeps the open; and a
 * write that blocks on a full send buffer until a signal, which then reports
 * what it sent; and datagrams of 512, 1500, 4096 and 65507 bytes echoed whole
 * through a connected UDP slot, with one of 65508 refused with EMSGSIZE and
 * not sent.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "../outcome.h"

#define PORT_IDLE 8004
#define PORT_SLOW 8009
#define PORT_SINK 8010
#define PORT_ECHO 8013
#define DGRAM_MAX 65507
#define STATS "/net/stats"
#define SLOW_MS 10000
#define QUICK_MS 50

static struct test_counts counts;

static long now_ms(void)
{
    struct timespec ts;

    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000L + ts.tv_nsec / 1000000L;
}

static void nap_ms(long ms)
{
    struct timespec ts = {.tv_sec = ms / 1000,
                          .tv_nsec = (ms % 1000) * 1000000};

    nanosleep(&ts, NULL);
}

/* Record a timed result; err is the errno of the call it judges, which for an
 * op is the op thread's, not this thread's.
 */
static void check_err(const char *name, int ok, long ms, long limit_ms, int err)
{
    char detail[96];

    printf("  INFO %s took %ld ms\n", name, ms);
    if (ok) {
        tc_ok(&counts, name);
        return;
    }
    snprintf(detail, sizeof detail, "%ld ms (limit %ld), errno %d", ms,
             limit_ms, err);
    tc_fail(&counts, name, detail);
}

static void check(const char *name, int ok, long ms, long limit_ms)
{
    check_err(name, ok, ms, limit_ms, errno);
}

struct sock {
    int ctl;
    int data;
};

/* A new slot of proto ("tcp" or "udp"), connected to the peer's port, its data
 * file opened with oflag.
 */
static int sock_open_proto(struct sock *s, const char *proto, int port,
                           int oflag)
{
    char id[16], path[48], cmd[64];
    ssize_t n;
    int fd;

    s->ctl = s->data = -1;
    snprintf(path, sizeof path, "/net/%s/clone", proto);
    fd = open(path, O_RDONLY);
    if (fd < 0)
        return -1;
    n = read(fd, id, sizeof id - 1);
    close(fd);
    if (n <= 0)
        return -1;
    id[n] = '\0';
    id[strcspn(id, "\r\n")] = '\0';
    snprintf(path, sizeof path, "/net/%s/%s/ctl", proto, id);
    s->ctl = open(path, O_WRONLY);
    snprintf(cmd, sizeof cmd, "connect 10.0.2.2 %d\n", port);
    if (s->ctl < 0 || write(s->ctl, cmd, strlen(cmd)) < 0)
        goto fail;
    snprintf(path, sizeof path, "/net/%s/%s/data", proto, id);
    s->data = open(path, oflag);
    if (s->data >= 0)
        return 0;
fail:
    if (s->ctl >= 0) {
        int err = errno;

        (void) write(s->ctl, "close\n", 6); /* free the slot for later cases */
        close(s->ctl);
        errno = err;
    }
    s->ctl = -1;
    return -1;
}

static int sock_open(struct sock *s, int port, int oflag)
{
    return sock_open_proto(s, "tcp", port, oflag);
}

static void sock_close(struct sock *s)
{
    if (s->data >= 0)
        close(s->data);
    if (s->ctl >= 0)
        close(s->ctl);
    s->data = s->ctl = -1;
}

/* A read or write of fd in a thread, timed. */
struct op {
    int fd;
    int write;
    char *buf;
    size_t len;
    ssize_t got;
    int err;
    long ms;
    pthread_t tid;
};

static void *op_run(void *arg)
{
    struct op *op = arg;
    long t0 = now_ms();

    ssize_t got = op->write ? write(op->fd, op->buf, op->len)
                            : read(op->fd, op->buf, op->len);

    op->err = got < 0 ? errno : 0;
    op->ms = now_ms() - t0;
    __atomic_store_n(&op->got, got, __ATOMIC_RELEASE);
    return NULL;
}

static int op_start(struct op *op)
{
    op->got = -2;
    return pthread_create(&op->tid, NULL, op_run, op);
}

static bool op_running(struct op *op)
{
    return __atomic_load_n(&op->got, __ATOMIC_ACQUIRE) == -2;
}

/* Join op, interrupting it first if it is still blocked after limit_ms, so a
 * server that never answers fails the case instead of hanging the test.
 */
static void op_wait(struct op *op, long limit_ms)
{
    long t0 = now_ms();

    while (op_running(op) && now_ms() - t0 < limit_ms)
        nap_ms(50);
    if (op_running(op))
        pthread_kill(op->tid, SIGALRM);
    pthread_join(op->tid, NULL);
}

static void on_alarm(int sig)
{
    (void) sig;
}

/* Send SIGALRM to the thread of op, which a handler without SA_RESTART lets
 * interrupt its blocked read or write.
 */
static void op_interrupt(struct op *op)
{
    pthread_kill(op->tid, SIGALRM);
}

static void case_slow(void)
{
    struct sock slow, idle;
    char buf[16] = {0}, stats[1536];
    struct op op = {.buf = buf, .len = sizeof buf - 1};
    long t0, ms;
    ssize_t n;
    int fd;

    if (sock_open(&slow, PORT_SLOW, O_RDWR) != 0) {
        tc_fail(&counts, "slow-connect", strerror(errno));
        return;
    }
    op.fd = slow.data;
    int err = op_start(&op);

    if (err != 0) {
        tc_fail(&counts, "slow-thread", strerror(err));
        sock_close(&slow);
        return;
    }
    nap_ms(1000); /* the reader is parked by now */

    t0 = now_ms();
    fd = open(STATS, O_RDONLY);
    n = fd >= 0 ? read(fd, stats, sizeof stats) : -1;
    if (fd >= 0)
        close(fd);
    ms = now_ms() - t0;
    check("stats-during-blocked-read", n > 0 && ms < QUICK_MS, ms, QUICK_MS);

    t0 = now_ms();
    n = sock_open(&idle, PORT_IDLE, O_RDWR | O_NONBLOCK);
    ms = now_ms() - t0;
    check("second-connection-during-blocked-read", n == 0 && ms < QUICK_MS, ms,
          QUICK_MS);
    if (n == 0) {
        t0 = now_ms();
        n = read(idle.data, stats, sizeof stats);
        ms = now_ms() - t0;
        check("nonblock-open-read-eagain", n < 0 && errno == EAGAIN &&
                  ms < QUICK_MS, ms, QUICK_MS);
        t0 = now_ms();
        n = fcntl(idle.data, F_SETFL, 0);
        if (n == 0)
            n = fcntl(idle.data, F_SETFL, O_NONBLOCK);
        if (n == 0)
            n = read(idle.data, stats, sizeof stats);
        ms = now_ms() - t0;
        check("nonblock-fcntl-read-eagain", n < 0 && errno == EAGAIN &&
                  ms < QUICK_MS, ms, QUICK_MS);
        sock_close(&idle);
    }

    op_wait(&op, SLOW_MS + 5000);
    check_err("blocked-read-gets-late-bytes",
          op.got == 5 && memcmp(buf, "hello", 5) == 0 &&
              op.ms >= SLOW_MS - 1500,
          op.ms, SLOW_MS, op.err);
    sock_close(&slow);
}

static void case_signal(void)
{
    struct sock s;
    char buf[16];
    struct op op = {.buf = buf, .len = sizeof buf};

    if (sock_open(&s, PORT_IDLE, O_RDWR) != 0) {
        tc_fail(&counts, "signal-connect", strerror(errno));
        return;
    }
    op.fd = s.data;
    if (op_start(&op) != 0) {
        tc_fail(&counts, "signal-thread", "pthread_create failed");
    } else {
        nap_ms(500);
        op_interrupt(&op);
        pthread_join(op.tid, NULL);
        check_err("signal-ends-blocked-read", op.got < 0 && op.err == EINTR &&
                  op.ms < 2000, op.ms, 2000, op.err);
    }
    sock_close(&s);
}

static void case_close(void)
{
    struct sock s;
    char buf[16];
    struct op op = {.buf = buf, .len = sizeof buf};
    long t0;

    if (sock_open(&s, PORT_IDLE, O_RDWR) != 0) {
        tc_fail(&counts, "close-connect", strerror(errno));
        return;
    }
    op.fd = s.data;
    if (op_start(&op) != 0) {
        tc_fail(&counts, "close-thread", "pthread_create failed");
    } else {
        nap_ms(500);
        t0 = now_ms();
        if (write(s.ctl, "close\n", 6) != 6)
            op_interrupt(&op);
        op_wait(&op, 2000);
        check_err("slot-close-ends-blocked-read",
              op.got < 0 && op.err == ENOTCONN && now_ms() - t0 < 2000,
              now_ms() - t0, 2000, op.err);
    }
    sock_close(&s);
}

static void case_dup_close(void)
{
    struct sock s;
    char buf[16];
    struct op op = {.buf = buf, .len = sizeof buf};
    long t0;
    int keep;

    if (sock_open(&s, PORT_IDLE, O_RDWR) != 0) {
        tc_fail(&counts, "dup-close-connect", strerror(errno));
        return;
    }
    keep = dup(s.data);
    op.fd = s.data;
    if (keep < 0)
        tc_fail(&counts, "dup-close-dup", strerror(errno));
    else if (op_start(&op) != 0)
        tc_fail(&counts, "dup-close-thread", "pthread_create failed");
    else {
        nap_ms(500);
        t0 = now_ms();
        close(s.data);
        s.data = -1;
        op_wait(&op, 100); /* not ended by the close: end it to report */
        check_err("descriptor-close-ends-blocked-read",
              op.got < 0 && op.err == EBADF && now_ms() - t0 < 2000,
              now_ms() - t0, 2000, op.err);
    }
    if (keep >= 0)
        close(keep);
    sock_close(&s);
}

/* Send len bytes as one datagram and read the echo back into back, which holds
 * more than len. Returns the echo's length, or -1 with errno set. A read that
 * gets nothing in 5 s is interrupted (op_wait), and fails EINTR.
 */
static ssize_t dgram_echo(int fd, const char *out, size_t len, char *back,
                          size_t room)
{
    struct op op = {.fd = fd, .buf = back, .len = room};
    ssize_t n = write(fd, out, len);

    if (n < 0)
        return -1;
    if ((size_t) n != len) {
        errno = EMSGSIZE;
        return -1;
    }
    if (op_start(&op) != 0)
        return -1;
    op_wait(&op, 5000);
    errno = op.err;
    return op.got;
}

static void case_dgram(void)
{
    static const size_t sizes[] = {512, 1500, 4096, DGRAM_MAX};
    static char out[DGRAM_MAX + 1], back[DGRAM_MAX + 64];
    struct sock s;
    char name[48], detail[96];
    ssize_t n;

    if (sock_open_proto(&s, "udp", PORT_ECHO, O_RDWR) != 0) {
        tc_fail(&counts, "dgram-connect", strerror(errno));
        return;
    }
    for (size_t i = 0; i < sizeof sizes / sizeof sizes[0]; i++) {
        size_t len = sizes[i];

        for (size_t k = 0; k < len; k++)
            out[k] = (char) (k * 13 + len);
        n = dgram_echo(s.data, out, len, back, sizeof back);
        snprintf(name, sizeof name, "dgram-%zu-whole", len);
        snprintf(detail, sizeof detail, "echo of %zd bytes, errno %d", n,
                 n < 0 ? errno : 0);
        if (n == (ssize_t) len && memcmp(out, back, len) == 0)
            tc_ok(&counts, name);
        else
            tc_fail(&counts, name, detail);
    }

    /* Past the limit nothing is sent: the peer got nothing since this query. */
    n = dgram_echo(s.data, "?max", 4, back, sizeof back);
    if (n <= 0) {
        tc_fail(&counts, "dgram-too-big-unsent", "no answer to ?max");
        sock_close(&s);
        return;
    }
    n = write(s.data, out, DGRAM_MAX + 1);
    snprintf(detail, sizeof detail, "returned %zd, errno %d", n,
             n < 0 ? errno : 0);
    if (n < 0 && errno == EMSGSIZE)
        tc_ok(&counts, "dgram-too-big-emsgsize");
    else
        tc_fail(&counts, "dgram-too-big-emsgsize", detail);
    n = dgram_echo(s.data, "?max", 4, back, sizeof back);
    if (n == 1 && back[0] == '0') {
        tc_ok(&counts, "dgram-too-big-unsent");
    } else {
        /* The answer, or an echo of what the refused write sent instead. */
        snprintf(detail, sizeof detail, "answer of %zd bytes: %.*s", n,
                 n > 0 && n < 8 ? (int) n : 0, back);
        tc_fail(&counts, "dgram-too-big-unsent", detail);
    }
    sock_close(&s);
}

static void case_full(void)
{
    static char chunk[1024];
    struct sock s;
    struct op op = {.buf = chunk, .len = sizeof chunk};
    long sent = 0, t0;
    ssize_t n;

    if (sock_open(&s, PORT_SINK, O_RDWR | O_NONBLOCK) != 0) {
        tc_fail(&counts, "full-connect", strerror(errno));
        return;
    }
    /* Fill the send buffer and the peer's receive buffer, which it never
     * empties, without blocking. The first EAGAIN is not the end: as the peer
     * acknowledges what was in flight and its window grows, room opens again,
     * and a blocking write of one chunk would then just complete. So fill
     * again after each pause of 200 ms until a pause opens no room.
     */
    t0 = now_ms();
    for (;;) {
        long round = 0;

        while ((n = write(s.data, chunk, sizeof chunk)) > 0 &&
               now_ms() - t0 < 20000)
            round += n;
        sent += round;
        if (n >= 0 || errno != EAGAIN || (round == 0 && sent > 0) ||
            now_ms() - t0 >= 20000)
            break;
        nap_ms(200);
    }
    check("nonblock-write-fills-eagain", n < 0 && errno == EAGAIN && sent > 0,
          now_ms() - t0, 20000);
    printf("  INFO filled after %ld bytes\n", sent);
    if (fcntl(s.data, F_SETFL, 0) == 0) {
        op.fd = s.data;
        op.write = 1;
        if (op_start(&op) != 0) {
            tc_fail(&counts, "full-thread", "pthread_create failed");
        } else {
            nap_ms(1000);
            if (op_running(&op))
                tc_ok(&counts, "blocking-write-waits");
            else
                tc_fail(&counts, "blocking-write-waits",
                        "a blocking write on a full buffer returned");
            op_interrupt(&op);
            pthread_join(op.tid, NULL);
            check_err("signal-ends-blocked-write",
                  (op.got < 0 && op.err == EINTR) ||
                      (op.got > 0 && (size_t) op.got < sizeof chunk),
                  op.ms, 3000, op.err);
        }
    } else {
        tc_fail(&counts, "full-fcntl", strerror(errno));
    }
    sock_close(&s);
}

int main(void)
{
    struct sigaction sa = {.sa_handler = on_alarm};

    sigemptyset(&sa.sa_mask);
    sigaction(SIGALRM, &sa, NULL);
    case_slow();
    case_signal();
    case_close();
    case_dup_close();
    case_full();
    case_dgram();
    tc_summary(&counts);
    if (tc_status(&counts, 1)) {
        printf("lkl-netd-block-test: FAIL\n");
        return 1;
    }
    printf("lkl-netd-block-test: PASS\n");
    return 0;
}
