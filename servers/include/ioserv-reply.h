/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * Reply builders shared by the servers' I/O handlers: directory entries for a
 * readdir reply and the _IO_FDINFO reply, both built in place in the receive
 * buffer, and the positions an _IO_READ reads at and an _IO_LSEEK moves to.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef SERVERS_IOSERV_REPLY_H
#define SERVERS_IOSERV_REPLY_H

#include <align.h>
#include <dirent.h>
#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <sys/iomsg.h>
#include <sys/ioserv.h>
#include <sys/ioserv-devctl.h>
#include <sys/types.h>
#include <unistd.h>

/* Append one directory entry for name (namelen bytes, no NUL needed) to the
 * readdir reply at buf, which holds max bytes of which *used are taken. The
 * record is zeroed first, so its padding and the fields left unset never carry
 * bytes of an earlier message in the receive buffer.
 *
 * Returns 0, or -1 with nothing written when the record does not fit.
 */
static inline int ioserv_dirent_add(void *buf,
                                    size_t max,
                                    size_t *used,
                                    ino_t ino,
                                    off_t offset,
                                    const char *name,
                                    size_t namelen)
{
    size_t reclen =
        lib_align_up_size(offsetof(struct dirent, d_name) + namelen + 1, 8);
    struct dirent *de;

    if (reclen > max || *used > max - reclen)
        return -1;
    de = (struct dirent *) (void *) ((char *) buf + *used);
    memset(de, 0, reclen);
    de->d_ino = ino;
    de->d_offset = offset;
    de->d_reclen = (uint16_t) reclen;
    de->d_namelen = (uint16_t) namelen;
    memcpy(de->d_name, name, namelen);
    *used += reclen;
    return 0;
}

/* Reply to _IO_FDINFO for a descriptor at path. The path is copied up to the
 * client's path_len, clamped to the room left in the receive buffer, and the
 * status carries its full length with the NUL, so a client can tell it was cut
 * short. path_len is a signed client field: a negative one is refused.
 */
static inline int ioserv_fdinfo_reply(ioserv_context_t *ctp,
                                      io_fdinfo_t *msg,
                                      uint32_t mode,
                                      uint64_t offset,
                                      uint64_t size,
                                      const char *path)
{
    size_t room = ioserv_msg_room(ctp);
    size_t len = strlen(path) + 1;
    size_t cap, copy;

    if (msg->i.path_len < 0)
        return EINVAL;
    if (room < sizeof msg->o)
        return EMSGSIZE;
    cap = room - sizeof msg->o;
    if ((size_t) msg->i.path_len < cap)
        cap = (size_t) msg->i.path_len;
    copy = cap < len ? cap : len;

    /* i and o share the buffer: path_len is read above, before this clears. */
    memset(&msg->o, 0, sizeof msg->o);
    msg->o.info.mode = mode;
    msg->o.info.offset = offset;
    msg->o.info.size = size;
    memcpy(&msg->o + 1, path, copy);
    _IO_SET_FDINFO_LEN(ctp, (int) len);
    return IOSERV_PTR(ctp, &msg->o, sizeof msg->o + copy);
}

/* Where the _IO_READ in msg reads: at the offset of the open file description
 * (_IO_XTYPE_NONE), *at_offset set, or at the offset that rides after the
 * header (_IO_XTYPE_OFFSET), into *pos. A short message must not supply stale
 * receive-buffer bytes as the position.
 *
 * Returns EOK; EBADMSG when the offset was not received, EINVAL for a negative
 * one, ENOSYS for any other xtype.
 */
static inline int ioserv_read_at(const ioserv_context_t *ctp,
                                 const io_read_t *msg,
                                 bool *at_offset,
                                 off_t *pos)
{
    const struct _xtype_offset *xoff;

    switch (msg->i.xtype & _IO_XTYPE_MASK) {
    case _IO_XTYPE_NONE:
        *at_offset = true;
        return EOK;
    case _IO_XTYPE_OFFSET:
        xoff = (const void *) (&msg->i + 1);
        if ((size_t) ctp->size < sizeof msg->i + sizeof *xoff)
            return EBADMSG;
        if (xoff->offset < 0)
            return EINVAL;
        *at_offset = false;
        *pos = (off_t) xoff->offset;
        return EOK;
    default:
        return ENOSYS;
    }
}

/* The offset the _IO_LSEEK in msg moves an open file description at cur, of a
 * file of size bytes, to: into *pos. The client's offset is added in off_t,
 * where overflow is undefined and a wrapped sum could pass the negative check.
 *
 * Returns EOK; EOVERFLOW when the sum does not fit, EINVAL for an unknown
 * whence or a negative offset, *pos untouched.
 */
static inline int ioserv_seek_pos(const io_lseek_t *msg,
                                  off_t cur,
                                  off_t size,
                                  off_t *pos)
{
    off_t newpos;

    switch (msg->i.whence) {
    case SEEK_SET:
        newpos = (off_t) msg->i.offset;
        break;
    case SEEK_CUR:
        if (__builtin_add_overflow(cur, (off_t) msg->i.offset, &newpos))
            return EOVERFLOW;
        break;
    case SEEK_END:
        if (__builtin_add_overflow(size, (off_t) msg->i.offset, &newpos))
            return EOVERFLOW;
        break;
    default:
        return EINVAL;
    }
    if (newpos < 0)
        return EINVAL;
    *pos = newpos;
    return EOK;
}

/* Reply to an _IO_LSEEK in msg that moved the offset to pos: with it, or,
 * within a combined message (lseek and then read), with nothing, as the next
 * message replies.
 */
static inline int ioserv_seek_reply(ioserv_context_t *ctp,
                                    io_lseek_t *msg,
                                    off_t pos)
{
    if (msg->i.combine_len & _IO_COMBINE_FLAG)
        return EOK;
    msg->o = (uint64_t) pos;
    return IOSERV_PTR(ctp, &msg->o, sizeof msg->o);
}

#endif
