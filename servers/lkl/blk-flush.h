/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/* How an LKL block device makes what was written to it durable. */
#ifndef LKL_BLK_FLUSH_H
#define LKL_BLK_FLUSH_H

#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

/* Flush the disk behind fd, whose open flags are flags: true once what was
 * written is durable. A read-only disk has nothing to flush. On a writable one
 * every fsync() failure is the request's failure, a server that cannot sync
 * included: it has made nothing durable. The first of those is logged.
 */
static inline bool lkl_blk_flush(int fd, int flags)
{
    static bool logged;
    int err;

    if ((flags & O_ACCMODE) == O_RDONLY || fsync(fd) == 0)
        return true;
    err = errno;
    if ((err == ENOSYS || err == ENOTSUP || err == EOPNOTSUPP) &&
        !__atomic_exchange_n(&logged, true, __ATOMIC_RELAXED))
        fprintf(stderr, "lkl: block device cannot flush: %s\n", strerror(err));
    return false;
}

#endif /* LKL_BLK_FLUSH_H */
