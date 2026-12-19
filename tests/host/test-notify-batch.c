/*
 * Host-side test for the first pollfd batch of _ioserv_notify_handler
 * (lib/libc/ioserv/notify-handler.c).
 *
 * The receive buffer keeps the pollfds of an earlier, longer notify past the
 * bytes a short one delivered. The handler must take its first batch from the
 * received length, read the rest from the sender, and refuse a sender whose
 * message ends before its nfds instead of reading it again forever. The IPC
 * calls and the binding lookup are stubbed.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "../../lib/libc/ioserv/notify-handler.c"

#define BUF_FDS 8
#define STALE_FD 900

static union {
    ioserv_msg_t msg;
    unsigned char bytes[sizeof(struct _io_notify) + BUF_FDS * sizeof(struct pollfd)];
} buf;

/* The sender's message: header then its pollfds. */
static struct pollfd sender_fds[BUF_FDS];
static int sender_nfds;
static int looked_up[64];
static int nlooked;
static int reads;

int msg_read_r(int rcvid, void *dst, int bytes, int offset)
{
    int have = (int) (sizeof(struct _io_notify) + (size_t) sender_nfds * sizeof(struct pollfd));

    (void) rcvid;
    assert(++reads < 16); /* a sender cut short must not be read forever */
    if (offset >= have)
        return 0;
    if (bytes > have - offset)
        bytes = have - offset;
    memcpy(dst,
           (const unsigned char *) sender_fds + (offset - (int) sizeof(struct _io_notify)),
           (size_t) bytes);
    return bytes;
}

/* What each write-back sent: where, and the fds of its entries. */
static struct {
    int offset, n;
    int fd[BUF_FDS];
} writes[8];
static int nwrites;

int msg_write(int rcvid, const void *src, int bytes, int offset)
{
    const struct pollfd *p = src;

    (void) rcvid;
    assert(nwrites < (int) (sizeof writes / sizeof writes[0]));
    assert(bytes % (int) sizeof(struct pollfd) == 0);
    writes[nwrites].offset = offset;
    writes[nwrites].n = bytes / (int) sizeof(struct pollfd);
    assert(writes[nwrites].n <= BUF_FDS);
    for (int i = 0; i < writes[nwrites].n; i++)
        writes[nwrites].fd[i] = p[i].fd;
    nwrites++;
    return bytes;
}

static struct binding the_binding;

void *_ioserv_handle(struct _msg_info *info, void *handle, enum _ioserv_handle_type type)
{
    (void) handle;
    (void) type;
    assert(nlooked < (int) (sizeof looked_up / sizeof looked_up[0]));
    looked_up[nlooked++] = info->coid;
    return &the_binding;
}

int _ioserv_io_handler(ioserv_context_t *ctp, ioserv_msg_t *msg, struct binding *binding)
{
    (void) ctp;
    (void) binding;
    msg->notify.o.flags = 0;
    return 0;
}

/* The sender sends nfds_sent pollfds, of which the receive took nfds_got. */
static int run_got(int nfds_claimed, int nfds_sent, int nfds_got)
{
    ioserv_context_t ctp;
    struct pollfd *fds = (struct pollfd *) (&buf.msg.notify.i + 1);

    /* An earlier notify filled the buffer. */
    for (int i = 0; i < BUF_FDS; i++)
        fds[i] = (struct pollfd){.fd = STALE_FD + i, .events = POLLIN | RTMUX_POLL_RESERVED};

    sender_nfds = nfds_sent;
    for (int i = 0; i < nfds_sent; i++)
        sender_fds[i] = (struct pollfd){.fd = 10 + i, .events = POLLIN | RTMUX_POLL_RESERVED};
    memset(&buf.msg.notify.i, 0, sizeof buf.msg.notify.i);
    buf.msg.notify.i.type = _IO_NOTIFY;
    buf.msg.notify.i.action = _NOTIFY_ACTION_POLL;
    buf.msg.notify.i.flags = _NOTIFY_COND_EXTEN;
    buf.msg.notify.i.nfds = nfds_claimed;
    memcpy(fds, sender_fds, (size_t) nfds_sent * sizeof *fds);

    memset(&ctp, 0, sizeof ctp);
    ctp.msg_max_size = sizeof buf;
    ctp.info.msglen =
        (uint32_t) (sizeof(struct _io_notify) + (size_t) nfds_got * sizeof(struct pollfd));
    ctp.info.srcmsglen =
        (uint32_t) (sizeof(struct _io_notify) + (size_t) nfds_sent * sizeof(struct pollfd));
    nlooked = 0;
    reads = 0;
    nwrites = 0;
    return _ioserv_notify_handler(&ctp, &buf.msg);
}

static int run(int nfds_claimed, int nfds_sent)
{
    return run_got(nfds_claimed, nfds_sent, nfds_sent);
}

int main(void)
{
    int rc;

    /* All pollfds arrived: one batch, every one looked up, nothing stale. */
    rc = run(3, 3);
    assert(rc != EBADMSG && reads == 0 && nlooked == 3);
    for (int i = 0; i < 3; i++)
        assert(looked_up[i] == 10 + i);

    /* nfds past the message: the stale tail is never taken for pollfds. */
    rc = run(5, 2);
    for (int i = 0; i < nlooked; i++) {
        if (looked_up[i] >= STALE_FD) {
            fprintf(stderr, "notify-batch: stale pollfd %d looked up\n", looked_up[i]);
            return 1;
        }
    }
    assert(nlooked == 2 && rc == EBADMSG);

    /* All sent, part received: the rest is read from the sender, and each
     * batch is written back at its own place.
     */
    {
        const int reply = (int) sizeof buf.msg.notify.o;

        rc = run_got(6, 6, 3);
        assert(rc != EBADMSG && reads == 1 && nlooked == 6);
        for (int i = 0; i < 6; i++)
            assert(looked_up[i] == 10 + i);
        assert(nwrites == 2);
        for (int w = 0; w < 2; w++) {
            assert(writes[w].offset == reply + 3 * w * (int) sizeof(struct pollfd));
            assert(writes[w].n == 3);
            for (int i = 0; i < 3; i++)
                assert(writes[w].fd[i] == 10 + 3 * w + i);
        }
    }

    /* A header with no pollfd at all. */
    rc = run(4, 0);
    assert(nlooked == 0 && rc == EBADMSG);

    /* An empty set (nfds 0) in a header-only message is whole: nothing is
     * read from the sender and the reply carries no pollfd.
     */
    rc = run(0, 0);
    assert(rc != EBADMSG && reads == 0 && nlooked == 0 && nwrites == 0);
    return 0;
}
