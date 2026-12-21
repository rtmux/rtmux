/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <limits.h>
#include <sys/iomsg.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include "externs.h"

/* Have the next send of this thread wait at most wait_ns, which is not 0, for
 * its server, to receive the request and to answer it. Past it the send fails
 * with ETIMEDOUT, and the server's late answer finds the request gone
 * (RTMUX_TIMEOUT_NO_UNBLOCK: the server is not waited for to let it go).
 */
static int server_wait_arm(uint64_t wait_ns)
{
    return __timer_timeout(
        CLOCK_MONOTONIC,
        RTMUX_TIMEOUT_SEND | RTMUX_TIMEOUT_REPLY | RTMUX_TIMEOUT_NO_UNBLOCK,
        NULL, &wait_ns, NULL);
}

/* After such a send failed: one refused before it blocked leaves the timer
 * armed.
 *
 * Return value: the flags of __timer_timeout, or -1. Keeps errno.
 */
static int server_wait_disarm(void)
{
    int err = errno;
    int flags = __timer_timeout(CLOCK_MONOTONIC, 0, NULL, NULL, NULL);

    errno = err;
    return flags;
}

/* Read file bytes at an absolute offset into a list of buffers.
 *
 * Issues _IO_READ messages with _IO_XTYPE_OFFSET so each message is independent
 * of the connection's mutable seek position. The buffers take consecutive file
 * bytes, so one message can fill several of them; a short reply resends for the
 * rest from where it stopped, and a zero-byte reply (end of file) ends the
 * read. Parameters:
 *   fd   : the file descriptor (connection) to read from
 *   iov  : destination buffers, filled in order; at most PROC_READV_MAX of
 *          them and INT_MAX bytes in all
 *   niov : number of entries in iov
 *   off  : absolute file offset of the first byte of iov[0]
 *   nmsg : if not NULL, incremented once per message sent
 *   wait_ns : if not 0, the most the message may wait for the server
 *          (server_wait_arm); past it the read fails with ETIMEDOUT. Only one
 *          message is sent: a short reply is returned as it is.
 *   strict : a reply that claims more bytes than were asked for fails the read
 *          (EIO), as its count cannot be trusted for the rest; else it is cut
 *          to what was asked. The kernel cuts the count of a reply that
 *          carries data to the room given, so only a reply of the count alone
 *          (msg_reply with no bytes) can claim more.
 * Return value: the number of bytes read, or -1 with errno set on failure.
 */
static ssize_t proc_readv_wait(int fd,
                               const iov_t *iov,
                               int niov,
                               off64_t off,
                               unsigned *nmsg,
                               uint64_t wait_ns,
                               bool *local_expired,
                               bool strict)
{
    struct offset_read {
        struct _io_read read;
        struct _xtype_offset offset;
    } msg;
    iov_t riov[PROC_READV_MAX];
    iov_t siov;
    size_t want, received;
    ssize_t got;
    int first;

    if (local_expired)
        *local_expired = false;
    if (niov < 0 || niov > PROC_READV_MAX) {
        errno = EINVAL;
        return -1;
    }
    want = 0;
    for (int i = 0; i < niov; i++) {
        riov[i] = iov[i];
        /* A reply's byte count is an int: no read may ask for more. */
        if (GETIOVLEN(&riov[i]) > (size_t) INT_MAX - want) {
            errno = EINVAL;
            return -1;
        }
        want += GETIOVLEN(&riov[i]);
    }
    if (off < 0 || (uint64_t) want > (uint64_t) INT64_MAX - (uint64_t) off) {
        errno = EINVAL;
        return -1;
    }

    msg.read.type = _IO_READ;
    msg.read.combine_len = sizeof msg;
    msg.read.xtype = _IO_XTYPE_OFFSET;
    msg.read.zero = 0;
    SETIOV(&siov, &msg, sizeof msg);
    received = 0;
    first = 0;

    while (received < want) {
        size_t left;

        /* Skip the buffers already filled; riov[first] may be part filled. */
        while (GETIOVLEN(&riov[first]) == 0)
            first++;
        msg.read.nbytes = want - received;
        msg.offset.offset = off + (off64_t) received;
        if (nmsg)
            (*nmsg)++;
        if (wait_ns && server_wait_arm(wait_ns) == -1)
            return -1;
        /* ipc-send: roottask-fsio -> romfs,lkl-fsd,dev-nvme,pipe */
        got = msg_sendv(fd, &siov, 1, riov + first, niov - first);
        if (got == -1) {
            int err = errno;

            if (wait_ns) {
                int flags = server_wait_disarm();

                if (local_expired && flags >= 0)
                    *local_expired = (flags & RTMUX_TIMEOUT_LOCAL_EXPIRED) != 0;
            }
            root_dbg(
                "proc_readv: msg_sendv(fd=%d, nbytes=%zu, off=%lld) "
                "FAILED errno=%d\n",
                fd, msg.read.nbytes, (long long) msg.offset.offset, err);
            errno = err;
            return -1;
        }
        if (got == 0)
            break;
        if ((size_t) got > msg.read.nbytes) {
            if (strict) {
                errno = EIO;
                return -1;
            }
            got = (ssize_t) msg.read.nbytes;
        }
        received += (size_t) got;
        if (wait_ns)
            break; /* the caller asks again for the rest, when it wants it */

        /* Advance the buffer list past the bytes this reply delivered. */
        for (left = (size_t) got; left > 0; first++) {
            size_t len = GETIOVLEN(&riov[first]);

            if (len > left) {
                SETIOV(&riov[first],
                       (uint8_t *) GETIOVBASE(&riov[first]) + left, len - left);
                break;
            }
            left -= len;
            SETIOV(&riov[first], GETIOVBASE(&riov[first]), 0);
        }
    }

    return (ssize_t) received;
}

/* proc_readv_wait with no bound on the wait for the server. */
ssize_t proc_readv(int fd,
                   const iov_t *iov,
                   int niov,
                   off64_t off,
                   unsigned *nmsg)
{
    return proc_readv_wait(fd, iov, niov, off, nmsg, 0, NULL, false);
}

/* Read up to nbytes at off into buff with one message, which waits at most
 * wait_ns for the server (proc_readv_wait). 0 is the end of the file, and a
 * reply that claims more than nbytes fails it (EIO).
 */
ssize_t proc_read_wait(int fd,
                       void *buff,
                       size_t nbytes,
                       off64_t off,
                       uint64_t wait_ns)
{
    iov_t iov;

    SETIOV(&iov, buff, nbytes);
    return proc_readv_wait(fd, &iov, 1, off, NULL, wait_ns, NULL, true);
}

ssize_t proc_read_wait_ex(int fd,
                          void *buff,
                          size_t nbytes,
                          off64_t off,
                          uint64_t wait_ns,
                          bool *local_expired)
{
    iov_t iov;

    SETIOV(&iov, buff, nbytes);
    return proc_readv_wait(fd, &iov, 1, off, NULL, wait_ns, local_expired,
                           false);
}

/* The end of a call to a server made with server_wait_arm: rc is its result,
 * and a call that failed (not 0) takes the bound back off. 0, or -1 with errno
 * set.
 */
static int server_wait_done(int rc)
{
    if (rc != 0) {
        (void) server_wait_disarm();
        return -1;
    }
    return 0;
}

/* fstat() that waits at most wait_ns, which is not 0, for the server
 * (server_wait_arm).
 */
int proc_fstat_wait(int fd, struct stat *sbuf, uint64_t wait_ns)
{
    if (server_wait_arm(wait_ns) == -1)
        return -1;
    return server_wait_done(fstat(fd, sbuf));
}

/* fdatasync() that waits at most wait_ns, which is not 0, for the server
 * (server_wait_arm). No write is given up this way: the server is not told, and
 * a write it went on with could land over a later one.
 */
int proc_fdatasync_wait(int fd, uint64_t wait_ns)
{
    if (server_wait_arm(wait_ns) == -1)
        return -1;
    return server_wait_done(fdatasync(fd));
}

/* pwrite() that waits at most wait_ns, which is not 0, for the server
 * (server_wait_arm). A write given up this way is not taken back: the server
 * may still store it later, over whatever was written there since.
 */
ssize_t proc_pwrite_wait(int fd,
                         const void *buff,
                         size_t nbytes,
                         off64_t off,
                         uint64_t wait_ns)
{
    ssize_t got;

    if (server_wait_arm(wait_ns) == -1)
        return -1;
    got = pwrite(fd, buff, nbytes, off);
    if (got < 0)
        (void) server_wait_disarm();
    return got;
}

/* Read bytes from a file descriptor at an absolute offset: proc_readv with one
 * buffer. Parameters:
 *   fd     : the file descriptor (connection) to read from
 *   buff   : destination buffer
 *   nbytes : number of bytes requested
 *   off    : absolute file offset to read from
 * Return value: the number of bytes read, or -1 with errno set on
 *               failure.
 */
ssize_t proc_read(int fd, void *buff, ssize_t nbytes, off64_t off)
{
    iov_t iov;

    if (nbytes < 0) {
        errno = EINVAL;
        return -1;
    }
    SETIOV(&iov, buff, nbytes);
    return proc_readv(fd, &iov, 1, off, NULL);
}
