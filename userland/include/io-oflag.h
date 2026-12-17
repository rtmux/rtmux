/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * The open flags an I/O service reports for DEVCTL_GET_FLAGS (fcntl F_GETFL).
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef _USERLAND_IO_OFLAG_H
#define _USERLAND_IO_OFLAG_H

#include <fcntl.h>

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

#endif /* _USERLAND_IO_OFLAG_H */
