/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/* The end of a close, shared by libc and the dynamic loader. */

#ifndef _RTMUX_LIBC_CLOSE_FD_H
#define _RTMUX_LIBC_CLOSE_FD_H

#include <errno.h>
#include <stdint.h>
#include <sys/rtmux-core.h>

/* POSIX_CLOSE_RESTART is 0: there is no way to restart an interrupted close, so
 * fd is detached whatever the service answered (err, its errno or EOK). A close
 * the service answers EINTR fails EINPROGRESS, never EINTR; the service sees
 * the detach. A caught signal does not interrupt a close: it registers no wait.
 *
 * Returns 0, or -1 with errno set.
 */
static inline int __close_detach(int fd, int err)
{
    int derr = connect_detach_r((uint64_t) fd);

    if (derr != EOK && err == EOK)
        err = derr < 0 ? -derr : derr;
    if (err == EINTR)
        err = EINPROGRESS;
    else if (err == EAGAIN) /* also EWOULDBLOCK, which close may not return */
        err = EIO;
    if (err == EOK)
        return 0;
    errno = err;
    return -1;
}

#endif
