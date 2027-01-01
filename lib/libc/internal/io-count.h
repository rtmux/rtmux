/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * The byte count a service answers a read or write with. Header-only, as the
 * dynamic loader's shims include it too and link no libc object for it.
 */

#ifndef _RTMUX_LIBC_IO_COUNT_H
#define _RTMUX_LIBC_IO_COUNT_H

#include <errno.h>
#include <stddef.h>
#include <sys/types.h>

/* r is the status a read or write of asked bytes got from its service: -1 (a
 * failure, errno as the send left it), or the bytes the service says it moved.
 * The kernel clamps that count only when the reply is sent with parts, so a
 * write's count and a read answered with a status alone arrive as the service
 * sent them. A count above asked would have the caller advance past its buffer
 * (stdio keeps it as the bytes in its buffer, or as the bytes written), and a
 * negative one other than -1 is no count at all: both fail EIO, the service's
 * fault. -1 and a count within asked are returned unchanged.
 */
static inline ssize_t __libc_io_count(ssize_t r, size_t asked)
{
    if (r == -1 || (r >= 0 && (size_t) r <= asked))
        return r;
    errno = EIO;
    return -1;
}

#endif
