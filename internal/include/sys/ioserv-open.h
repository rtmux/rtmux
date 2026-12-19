/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * What the open handlers of the I/O services share: which connect messages are
 * opens, and the flags an open is granted.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef RTMUX_SYS_IOSERV_OPEN_H
#define RTMUX_SYS_IOSERV_OPEN_H

#include <stdbool.h>
#include <sys/iomsg.h>

/* Whether the connect in msg opens the object: a plain open, or one combined
 * with an I/O message (and a close). A service that only opens refuses the
 * other subtypes (link, unlink, readlink and rename) with ENOSYS.
 */
static inline bool ioserv_open_is_open(const io_open_t *msg)
{
    return msg->connect.subtype == _IO_CONNECT_OPEN ||
           msg->connect.subtype == _IO_CONNECT_COMBINE ||
           msg->connect.subtype == _IO_CONNECT_COMBINE_CLOSE;
}

/* The ioflag the open in msg is granted: its flags, with only the access bits
 * the resolver allowed (connect.access).
 */
static inline unsigned ioserv_open_ioflag(const io_open_t *msg)
{
    return msg->connect.ioflag &
           (~(unsigned) _IO_FLAG_MASK | msg->connect.access);
}

#endif /* RTMUX_SYS_IOSERV_OPEN_H */
