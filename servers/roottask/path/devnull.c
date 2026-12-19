/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <fcntl.h>
#include <devctl/common.h>
#include <sys/ioserv-devctl.h>
#include "externs.h"
#include "pinode.h"

static dev_t null_devno;

static int null_read(ioserv_context_t *ctp, io_read_t *msg, void *ocb)
{
    uintptr_t ioflag = (uintptr_t) ocb;

    if (!(ioflag & _IO_FLAG_RD)) {
        return EBADF;
    }
    switch (msg->i.xtype & _IO_XTYPE_MASK) {
    case _IO_XTYPE_NONE:
    case _IO_XTYPE_OFFSET:
        break;
    default:
        /* We don't handle this xtype, return error */
        return ENOSYS;
    }
    _IO_SET_READ_NBYTES(ctp, 0);
    return EOK;
}

static int null_write(ioserv_context_t *ctp, io_write_t *msg, void *ocb)
{
    uintptr_t ioflag = (uintptr_t) ocb;

    if (!(ioflag & _IO_FLAG_WR)) {
        return EBADF;
    }
    switch (msg->i.xtype & _IO_XTYPE_MASK) {
    case _IO_XTYPE_NONE:
    case _IO_XTYPE_OFFSET:
        break;
    default:
        /* We don't handle this xtype, return error */
        return ENOSYS;
    }
    _IO_SET_WRITE_NBYTES(ctp, msg->i.nbytes);
    return EOK;
}

/* The stat of an empty character device anybody may read and write: /dev/null,
 * and /dev/zero, /dev/tty and /dev/std* with their own inode and device number.
 */
int devnull_stat_fill(ioserv_context_t *ctp,
                      io_stat_t *msg,
                      ino_t ino,
                      dev_t devno)
{
    memset(&msg->o, 0x00, sizeof msg->o);
    msg->o.st_ino = ino;
    msg->o.st_size = 0;
    msg->o.st_ctime = msg->o.st_mtime = msg->o.st_atime = time(0);
    msg->o.st_mode = 0666 | S_IFCHR;
    msg->o.st_nlink = 1;
    msg->o.st_dev = (ctp->info.srcnd << RTMUX_NODE_BITS) | path_devno;
    msg->o.st_rdev = (ctp->info.srcnd << RTMUX_NODE_BITS) | devno;
    return IOSERV_PTR(ctp, &msg->o, sizeof msg->o);
}

static int null_stat(ioserv_context_t *ctp, io_stat_t *msg, void *ocb)
{
    (void) ocb;
    return devnull_stat_fill(ctp, msg, PINO_NULL, null_devno);
}

/* The open flags, and nothing else, for /dev/null and /dev/zero. */
int devnull_devctl(ioserv_context_t *ctp, io_devctl_t *msg, void *ocb)
{
    int oflag;

    switch ((unsigned) msg->i.devctl_cmd) {
    case DEVCTL_GET_FLAGS:
        oflag = io_oflag((unsigned) (uintptr_t) ocb, ~0u);
        return ioserv_devctl_reply(ctp, msg, &oflag, sizeof oflag);

    case DEVCTL_SET_FLAGS:
        return EOK;

    default:
        return ENOSYS;
    }
}

/* _IO_NOTIFY: reads and writes never block, so input and output are always
 * ready. /dev/zero shares this, the devctl, _IO_OPENFD and the open.
 */
int devnull_notify(ioserv_context_t *ctp, io_notify_t *msg, void *ocb)
{
    (void) ocb;
    return ioserv_notify_ready(ctp, msg, 0);
}

int devnull_openfd(ioserv_context_t *ctp, io_openfd_t *msg, void *ocb)
{
    uintptr_t source = (uintptr_t) ocb;
    uintptr_t requested = msg->i.ioflag;

    if (msg->i.xtype != _IO_OPENFD_NONE)
        return ENOSYS;
    if ((requested & _IO_FLAG_MASK & ~source) != 0)
        return EACCES;
    if (ioserv_open_bind(ctp, (void *) requested, 0) == -1)
        return errno;
    return EOK;
}

static const ioserv_ops_t null_io_funcs = {
    .nfuncs = IOSERV_IO_NFUNCS,
    .read = null_read,
    .write = null_write,
    .stat = null_stat,
    .devctl = devnull_devctl,
    .notify = devnull_notify,
    .openfd = devnull_openfd,
};

static int null_open(ioserv_context_t *ctp,
                     io_open_t *msg,
                     void *extra,
                     void *reserved)
{
    if (ioserv_open_bind(ctp, (void *) (uintptr_t) msg->connect.ioflag, 0) ==
        -1) {
        return errno;
    }
    return EOK;
}

const ioserv_connect_ops_t devnull_connect_funcs = {
    .nfuncs = IOSERV_CONNECT_NFUNCS,
    .open = null_open,
};

void devnull_init(void)
{
    ioserv_attach(dpp, NULL, "/dev/null", 0, 0, &devnull_connect_funcs,
                  &null_io_funcs, 0);
    hwres_proc_devno("dev", &null_devno, -1, 0);
}
