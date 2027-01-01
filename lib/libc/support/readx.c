/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <limits.h>
#include <unistd.h>
#include <sys/iomsg.h>
#include <sys/uio.h>
#include "io-count.h"

ssize_t _readx(int fd,
               void *buff,
               size_t nbytes,
               unsigned xtype,
               void *xdata,
               size_t xdatalen)
{
    iov_t iov[2];
    struct _io_read msg;

    /* The reply fills xdata, then buff: a count is good up to their sum. A sum
     * above INT32_MAX is refused before the request is sent, as read refuses
     * such an nbytes: the kernel holds a receive length in 32 bits, and the sum
     * can neither overflow size_t nor exceed SSIZE_MAX within that bound.
     */
    if (nbytes > INT32_MAX || xdatalen > INT32_MAX - nbytes) {
        errno = EINVAL;
        return -1;
    }

    msg.type = _IO_READ;
    msg.combine_len = sizeof msg;
    msg.nbytes = nbytes;
    msg.xtype = (uint16_t) xtype;
    msg.zero = 0;

    SETIOV(iov + 1, buff, nbytes);
    SETIOV(iov + 0, xdata, xdatalen);

    return __libc_io_count(
        msg_sendv(fd, (void *) &msg, -(int) sizeof msg, iov, 2),
        nbytes + xdatalen);
}
