/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <fcntl.h>
#include <devctl/common.h>
#include "externs.h"
#include "path-object.h"
#include "pinode.h"

static dev_t zero_devno;


static int zero_write(ioserv_context_t *ctp, io_write_t *msg, void *ocb)
{
    unsigned ioflag = (unsigned) (uintptr_t) ocb;

    if (!(ioflag & _IO_FLAG_WR)) {
        return EBADF;
    }

    switch (msg->i.xtype & _IO_XTYPE_MASK) {
    case _IO_XTYPE_NONE:
    case _IO_XTYPE_OFFSET:
        break;
    default:
        /* We don't handle this xtype, return error */
        return EINVAL;
    }
    _IO_SET_WRITE_NBYTES(ctp, msg->i.nbytes);
    return EOK;
}


static int zero_read(ioserv_context_t *ctp, io_read_t *msg, void *ocb)
{
    unsigned ioflag = (unsigned) (uintptr_t) ocb;
    unsigned nbytes;
    unsigned size;
    char *buff;

    if (!(ioflag & _IO_FLAG_RD)) {
        return EBADF;
    }

    /* The zeros go after the header; a sub-message too close to the end of the
     * buffer to hold one would make the room below wrap.
     */
    if (ioserv_msg_room(ctp) <= sizeof(msg->i))
        return EBADMSG;

    /* The reply status is an int: a larger count would read back negative, and
     * the loop below counts in unsigned.
     */
    if (msg->i.nbytes > INT_MAX)
        msg->i.nbytes = INT_MAX;
    /* Find size and start of msg buffer */
    size = (unsigned) (ioserv_msg_room(ctp) - sizeof(msg->i));
    buff = (char *) (&msg->i + 1);

    /* Start writing zeros to client */
    memset(buff, 0x00, nbytes = min_uint(size, (unsigned) msg->i.nbytes));
    SETIOV(ctp->iov + 0, buff, nbytes);
    if ((unsigned) msg->i.nbytes > size) {
        unsigned wr_offset;

        nbytes = (unsigned) msg->i.nbytes;
        wr_offset = 0;
        while (nbytes > size) {
            if ((nbytes -= size) < size) {
                SETIOV(ctp->iov + 0, buff, nbytes);
            }
            wr_offset += size;

            /* use I/O service as it takes care of combined message offsets. */
            if (ioserv_msgwritev(ctp, ctp->iov + 0, 1, (int) wr_offset) == -1) {
                return errno;
            }
        }
        SETIOV(ctp->iov + 0, buff, size);
    }

    _IO_SET_READ_NBYTES(ctp, msg->i.nbytes);
    return IOSERV_NPARTS(1);
}


static int zero_stat(ioserv_context_t *ctp, io_stat_t *msg, void *ocb)
{
    (void) ocb;
    return devnull_stat_fill(ctp, msg, PINO_ZERO, zero_devno);
}

static const ioserv_ops_t zero_io_funcs = {
    .nfuncs = IOSERV_IO_NFUNCS,
    .read = zero_read,
    .write = zero_write,
    .stat = zero_stat,
    .devctl = devnull_devctl,
    .notify = devnull_notify,
    .openfd = devnull_openfd,
};


int devzero_check(const ioserv_ops_t *funcs,
                  mem_map_t *msg,
                  void *handle,
                  path_object_t **pobp)
{
    unsigned ioflag = (unsigned) (uintptr_t) handle;

    if (funcs != &zero_io_funcs) {
        return -1;
    }
    *pobp = NULL;
    if (msg) {
        if ((ioflag & _IO_FLAG_RD) == 0) {
            return EACCES;
        }
        if (((msg->i.flags & MAP_TYPE) == MAP_SHARED) &&
            ((ioflag & _IO_FLAG_WR) == 0)) {
            if (msg->i.prot & PROT_WRITE) {
                /* RUSH3: Is this test needed anymore - as_mmap() should catch
                 * it now
                 */
                return EACCES;
            }
            /* Indicate that we can't allow PROT_WRITE later... */
            msg->i.flags |= IMAP_OCB_RDONLY;
        }
        /* Turn it into anonymous memory. */
        msg->i.flags |= MAP_ANON;
    }
    return EOK;
}


void devzero_init(void)
{
    /* allocate zero directory entry */
    ioserv_attach(dpp, NULL, "/dev/zero", 0, 0, &devnull_connect_funcs,
                  &zero_io_funcs, 0);
    hwres_proc_devno("dev", &zero_devno, -1, 0);
}
