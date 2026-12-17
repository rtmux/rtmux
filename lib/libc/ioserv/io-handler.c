/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <stddef.h>
#include <sys/rtmux-core.h>
#include <atomic.h>
#include <sys/ioserv-private.h>
#include "internal.h"

/* The fixed input header of each I/O message type, which its handler reads
 * without checking the length. An _IO_NOTIFY needs only the fields up to the
 * event, unless it asks for the extended ones (_NOTIFY_COND_EXTEN), which the
 * poll path then reads: _ioserv_msg_fits() requires them all. Types not listed
 * need the common header alone.
 */
static const uint16_t _ioserv_hdr_size[] = {
    [_IO_CONNECT - _IO_BASE] = offsetof(struct _io_connect, path),
    [_IO_READ - _IO_BASE] = sizeof(struct _io_read),
    [_IO_WRITE - _IO_BASE] = sizeof(struct _io_write),
    [_IO_STAT - _IO_BASE] = sizeof(struct _io_stat),
    [_IO_NOTIFY - _IO_BASE] = offsetof(struct _io_notify, service_data),
    [_IO_DEVCTL - _IO_BASE] = sizeof(struct _io_devctl),
    [_IO_PATHCONF - _IO_BASE] = sizeof(struct _io_pathconf),
    [_IO_LSEEK - _IO_BASE] = sizeof(struct _io_lseek),
    [_IO_CHMOD - _IO_BASE] = sizeof(struct _io_chmod),
    [_IO_CHOWN - _IO_BASE] = sizeof(struct _io_chown),
    [_IO_UTIME - _IO_BASE] = sizeof(struct _io_utime),
    [_IO_OPENFD - _IO_BASE] = sizeof(struct _io_openfd),
    [_IO_FDINFO - _IO_BASE] = sizeof(struct _io_fdinfo),
    [_IO_LOCK - _IO_BASE] = sizeof(struct _io_lock),
    [_IO_SPACE - _IO_BASE] = sizeof(struct _io_space),
    [_IO_MMAP - _IO_BASE] = sizeof(struct _io_mmap),
    [_IO_MSG - _IO_BASE] = sizeof(struct _io_msg),
    [_IO_DUP - _IO_BASE] = sizeof(struct _io_dup),
    [_IO_SYNC - _IO_BASE] = sizeof(struct _io_sync),
};

/* Whether room bytes hold msg's common header and the fixed header of its type,
 * so that no handler reads past what the client sent.
 */
int _ioserv_msg_fits(const ioserv_msg_t *msg, size_t room)
{
    unsigned idx;

    if (room < sizeof(struct _io_combine))
        return 0;
    idx = (unsigned) msg->type - _IO_BASE;
    if (idx >= sizeof _ioserv_hdr_size / sizeof _ioserv_hdr_size[0])
        return 1;
    if (room < _ioserv_hdr_size[idx])
        return 0;
    return msg->type != _IO_NOTIFY ||
           !((unsigned) msg->notify.i.flags & _NOTIFY_COND_EXTEN) ||
           room >= sizeof(struct _io_notify);
}

/* Whether the message at ctp->offset is a lone _IO_NOTIFY that the service
 * asked to dispatch without the object lock (IOSERV_OPS_NOTIFY_UNLOCKED). A
 * lone message is at offset 0 and carries no combine flag.
 */
static int _ioserv_notify_unlocked(const ioserv_context_t *ctp,
                                   const ioserv_msg_t *msg,
                                   const struct binding *binding)
{
    return msg->type == _IO_NOTIFY && ctp->offset == 0 &&
           !(msg->combine.combine_len & _IO_COMBINE_FLAG) && binding->funcs &&
           (binding->funcs->flags & IOSERV_OPS_NOTIFY_UNLOCKED);
}

static void _ioserv_unlock(ioserv_context_t *ctp, struct binding *binding)
{
    _ioserv_func_t func;

    if ((func = _ioserv_io_func(binding->funcs, _IO_RSVD_UNLOCK_OCB))) {
        (void) func(ctp, 0, binding->ocb);
    }
}

int _ioserv_io_handler(ioserv_context_t *ctp,
                       ioserv_msg_t *msg,
                       struct binding *binding)
{
    int n;
    int locked;

    /* Although all threads who would get a reference to binding via same coid
     * are blocked, should still atomic this since another thread could get a
     * reference via duped coid.
     */
    atomic_add(&binding->count, 1);
    _ioserv_handle(&ctp->info, 0, _IOSERV_HANDLE_UNLOCK);

    locked = 0;
    ctp->id = binding->id;
    n = EBADMSG;
    for (;;) {
        int rcvid;
        int combine;
        _ioserv_func_t func;

        /* msg is advanced by a client-influenced combine length at the end of
         * the loop, so compute the sub-message displacement at full pointer
         * width. A narrowing (int) bounds check could wrap a past-the-end
         * pointer back into range; compare the wide value before trusting it.
         */
        long off = (char *) msg - (char *) ctp->msg;

        if (off < 0 || off >= (long) ctp->info.msglen) {
            break;
        }
        ctp->offset = (int) off;

        ctp->size = (int) (ctp->info.msglen - (unsigned) ctp->offset);
        if (!_ioserv_msg_fits(msg, (size_t) ctp->size))
            break;
        rcvid = ctp->rcvid;
        combine = 0;
        if (msg->combine.combine_len & _IO_COMBINE_FLAG) {
            combine = msg->combine.combine_len & ~_IO_COMBINE_FLAG;

            /* combine_len is a client-supplied sub-message length. One larger
             * than the bytes received, or too short for its own header, is
             * malformed: refuse it rather than let a handler read past the
             * message into the context buffer.
             */
            if (combine > ctp->size || !_ioserv_msg_fits(msg, (size_t) combine))
                break;
            ctp->size = combine;
            ctp->rcvid = 0;
        }

        func = _ioserv_io_func(binding->funcs, msg->type);

        switch (msg->type) {
        case _IO_CLOSE:
            /* Pass in the binding we're working on as a hint. If it doesn't
             * match, it was already removed (and possible replaced) while we
             * were unlocked.
             */
            if (_ioserv_handle(&ctp->info, binding,
                               _IOSERV_HANDLE_REMOVE_LOCK) != (void *) -1) {
                if (locked) {
                    _ioserv_unlock(ctp, binding);
                    locked = 0;
                }
                n = func ? func(ctp, msg, binding->ocb) : EOK;
                atomic_sub(&binding->count, 1);
            }
            combine = 0;
            break;

        default:
            if (func) {
                _ioserv_func_t lock;

                if (!locked && !_ioserv_notify_unlocked(ctp, msg, binding) &&
                    (lock =
                         _ioserv_io_func(binding->funcs, _IO_RSVD_LOCK_OCB))) {
                    int rcvid2 = ctp->rcvid;

                    ctp->rcvid = rcvid;
                    if ((n = lock(ctp, 0, binding->ocb)) != EOK) {
                        break;
                    }
                    ctp->rcvid = rcvid2;
                    locked = 1;
                }
                n = func(ctp, msg, binding->ocb);
            } else {
                n = ENOSYS;
            }
            break;
        }

        ctp->rcvid = rcvid;
        if (combine == 0 || n != EOK) {
            break;
        }

        ctp->status = 0;
        msg = (ioserv_msg_t *) ((char *) msg + combine);
        n = EBADMSG;
    }

    if (locked) {
        _ioserv_unlock(ctp, binding);
    }
    _ioserv_close_handler(ctp, binding);
    return n;
}
