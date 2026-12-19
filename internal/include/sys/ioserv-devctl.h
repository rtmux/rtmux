/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * What every I/O service's devctl handler shares: the open flags it reports for
 * DEVCTL_GET_FLAGS (fcntl F_GETFL) and takes from DEVCTL_SET_FLAGS (F_SETFL),
 * and the reply that carries data back.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef RTMUX_SYS_IOSERV_DEVCTL_H
#define RTMUX_SYS_IOSERV_DEVCTL_H

#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <sys/iomsg.h>
#include <sys/ioserv.h>

/* The oflag of an open whose I/O-service ioflag is ioflag: the bits of it in
 * keep, and the access mode. ioflag carries the 1-based _IO_FLAG_RD and
 * _IO_FLAG_WR bits where oflag has O_RDONLY, O_WRONLY or O_RDWR; an open asking
 * for neither reports O_RDONLY rather than the O_ACCMODE that subtracting one
 * from it would leave.
 */
static inline int io_oflag(unsigned ioflag, unsigned keep)
{
    unsigned acc = ioflag & (unsigned) O_ACCMODE;
    unsigned oflag = ioflag & keep & ~(unsigned) O_ACCMODE;

    if (acc != 0)
        oflag |= (acc - 1) & (unsigned) O_ACCMODE;
    return (int) oflag;
}

/* ioflag with the bits F_SETFL may change taken from oflag. */
static inline unsigned io_setflag(unsigned ioflag, int oflag)
{
    return (ioflag & ~(unsigned) O_SETFLAG) |
           ((unsigned) oflag & (unsigned) O_SETFLAG);
}

/* Whether the client sent at least need bytes of data with the devctl in msg,
 * both by its own count and by the bytes received: a handler reads no more than
 * that, so bytes an earlier message left in the receive buffer are never taken
 * for the client's.
 */
static inline bool ioserv_devctl_sent(const ioserv_context_t *ctp,
                                      const io_devctl_t *msg,
                                      size_t need)
{
    return msg->i.nbytes >= 0 && (size_t) msg->i.nbytes >= need &&
           (size_t) ctp->size >= sizeof *msg + need;
}

/* The int the devctl in msg carries as its data (DEVCTL_SET_FLAGS's oflag),
 * into *val.
 *
 * Returns EOK, or EINVAL when the client did not send one.
 */
static inline int ioserv_devctl_int(const ioserv_context_t *ctp,
                                    const io_devctl_t *msg,
                                    int *val)
{
    if (!ioserv_devctl_sent(ctp, msg, sizeof *val))
        return EINVAL;
    memcpy(val, msg + 1, sizeof *val);
    return EOK;
}

/* Reply to the devctl in msg with nbytes of data (which may already sit right
 * after the header, at msg + 1): ret_val EOK and the other reply fields set.
 */
static inline int ioserv_devctl_reply(ioserv_context_t *ctp,
                                      io_devctl_t *msg,
                                      const void *data,
                                      size_t nbytes)
{
    memmove(&msg->o + 1, data, nbytes);
    memset(&msg->o, 0, sizeof msg->o);
    msg->o.ret_val = EOK;
    msg->o.nbytes = (int32_t) nbytes;
    return IOSERV_PTR(ctp, &msg->o, sizeof msg->o + nbytes);
}

#endif /* RTMUX_SYS_IOSERV_DEVCTL_H */
