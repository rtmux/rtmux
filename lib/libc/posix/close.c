/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <unistd.h>
#include <errno.h>
#include <sys/iomsg.h>

#include <posix.h>
#include <sys/loader-fd.h>
#include "close-fd.h"

int __close_fd(int fd, int track)
{
    io_close_t msg;
    int err;

    msg.i.type = _IO_CLOSE;
    msg.i.combine_len = sizeof msg.i;
    err = msg_send(fd, &msg.i, sizeof msg.i, 0, 0) == -1 ? errno : EOK;

    /* Drop any tracked *at path BEFORE detaching, while this fd number is still
     * reserved -- otherwise a concurrent open() could reuse the number and this
     * forget would clear the new mapping.
     */
    if (track)
        __atfd_forget(fd);
    return __close_detach(fd, err);
}

int close(int fd)
{
    return __close_fd(fd, 1);
}

/* With POSIX_CLOSE_RESTART 0 every flag value behaves as 0. */
int posix_close(int fd, int flag)
{
    (void) flag;
    return __close_fd(fd, 1);
}
