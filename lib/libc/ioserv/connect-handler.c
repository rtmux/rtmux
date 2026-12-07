/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <atomic.h>
#include <align.h>
#include <errno.h>
#include <pthread.h>
#include <stddef.h>
#include <sys/iomsg.h>
#include <sys/ioserv-private.h>
#include <sys/rtmux-core.h>
#include "internal.h"

static inline void *align_msg(void *base, size_t offset, size_t len)
{
    return (char *) base + lib_align_up_size(offset + len, RTMUX_MSG_ALIGN);
}

typedef int (*_ioserv_connect_func_t)(ioserv_context_t *ctp,
                                      ioserv_msg_t *msg,
                                      void *handle,
                                      void *extra);

/* The extra data of a rename is the old name: none, or a string that ends
 * within the bytes received.
 */
static int rename_extra(const ioserv_context_t *ctp,
                        const ioserv_msg_t *msg,
                        void **extra)
{
    size_t len = msg->connect.extra_len;
    size_t off = (size_t) ((const char *) *extra - (const char *) msg);
    size_t received = ctp->info.msglen < ctp->msg_max_size ? ctp->info.msglen
                                                           : ctp->msg_max_size;

    if (len == 0) {
        *extra = NULL;
        return 1;
    }
    return off <= received && len <= received - off &&
           ((const char *) *extra)[len - 1] == '\0';
}

int _ioserv_connect_handler(ioserv_context_t *ctp, ioserv_msg_t *msg)
{
    struct link *link;
    const ioserv_connect_ops_t *funcs;

    /* path_len is a client-supplied length. The bytes after the fixed
     * _io_connect header hold path_len path bytes and then any combine or extra
     * payload, so ctp->size, the combine sub-message pointer, and the extra
     * pointer are all derived from it. Reject a connect whose fixed header plus
     * claimed path does not fit in the bytes actually received: a forged
     * path_len larger than the message would otherwise push those derived
     * pointers past the receive buffer (the io handler offset guard truncates
     * the 64-bit displacement to int and lets it through). The arithmetic stays
     * in size_t so a 32-bit path_len cannot overflow it.
     */
    if (offsetof(struct _io_connect, path) + msg->open.connect.path_len >
        ctp->info.msglen) {
        return EBADMSG;
    }

    if (!(link = _ioserv_link_query((int) msg->open.connect.handle, 1))) {
        return ENOENT;
    }

    ctp->id = link->id;

    if (!(funcs = link->connect_funcs)) {
        _ioserv_link_return(link, 1);
        return IOSERV_DEFAULT;
    }

    /* msg_key_data verification goes here!!! */

    /* An open on an id the client still has bound here: a binding from an open
     * the client gave up on (a timeout or a signal) and that is still running,
     * so its failed reply has not closed it yet. Refuse it before this open
     * runs, so it does nothing, with EADDRINUSE, which an open does not fail
     * with: libc sends the connect again on another id for that answer alone.
     * If the earlier open binds after the check, this one's bind fails EINVAL
     * with its open done, and that is not sent again (an O_EXCL or O_TRUNC open
     * must not run twice).
     */
    switch (msg->open.connect.subtype) {
    case _IO_CONNECT_OPEN:
    case _IO_CONNECT_COMBINE:
    case _IO_CONNECT_COMBINE_CLOSE:
        if (_ioserv_handle(&ctp->info, 0, _IOSERV_HANDLE_FIND) != (void *) -1) {
            _ioserv_link_return(link, 1);
            return EADDRINUSE;
        }
        break;
    default:
        break;
    }

    ctp->offset = 0;
    switch (msg->open.connect.subtype) {
    case _IO_CONNECT_COMBINE:
    case _IO_CONNECT_COMBINE_CLOSE: {
        int n;
        int subtype;
        struct binding *binding;
        ioserv_msg_t *combined;

        if (!funcs->open) {
            _ioserv_link_return(link, 1);
            return ENOSYS;
        }

        /* Fake up an open message */
        subtype = msg->open.connect.subtype;
        ctp->size = (int) (offsetof(struct _io_connect, path) +
                           msg->open.connect.path_len);

        pthread_setspecific(_ioserv_thread_key, link);
        n = funcs->open(ctp, (io_open_t *) &msg->open.connect, link->handle, 0);

        if ((link = pthread_getspecific(_ioserv_thread_key))) {
            pthread_setspecific(_ioserv_thread_key, NULL);
            _ioserv_link_return(link, 1);
        }

        if (n != EOK || ((unsigned) ctp->status & _IO_CONNECT_RET_FLAG)) {
            return n;
        }
        if ((binding = (struct binding *) _ioserv_handle(
                 &ctp->info, 0, _IOSERV_HANDLE_FIND_LOCK)) == (void *) -1) {
            return EBADF;
        }
        atomic_add(&binding->count, 1);

        if (msg->open.connect.extra_len >= sizeof(struct _io_combine)) {
            /* Call the combined message passing the opened OCB */
            ctp->status = 0;
            combined = (ioserv_msg_t *) align_msg(
                msg, offsetof(struct _io_connect, path),
                msg->open.connect.path_len);
            n = _ioserv_io_handler(ctp, combined, binding);
            /* _ioserv_io_handler unlocks so reacquire */
            if (_ioserv_handle(&ctp->info, 0, _IOSERV_HANDLE_FIND_LOCK) ==
                (void *) -1) {
                _ioserv_close_handler(ctp, binding);
                return EBADF;
            }
        }

        /* Finish the transaction calling the close message, but ignore its
         * return value. A combine whose combined message failed keeps its
         * binding here; _ioserv_handler closes it before the error is sent, as
         * for any request that bound and failed. A combined message no handler
         * took (IOSERV_DEFAULT) is answered ENOSYS here: passed out, it would
         * reach the dispatch's other_func as if it were the connect.
         */
        if (n == IOSERV_DEFAULT)
            n = ENOSYS;
        if (subtype == _IO_CONNECT_COMBINE_CLOSE &&
            _ioserv_handle(&ctp->info, 0, _IOSERV_HANDLE_FIND) != (void *) -1) {
            int status = ctp->status;

            _ioserv_close_binding(ctp, msg, binding);
            ctp->status = status;
        } else
            _ioserv_handle(&ctp->info, 0, _IOSERV_HANDLE_UNLOCK);

        _ioserv_close_handler(ctp, binding);
        return n;
    }
    default:
        if ((unsigned) (msg->connect.subtype - _IO_CONNECT_OPEN) <
            funcs->nfuncs) {
            int status;
            _ioserv_connect_func_t func;

            if ((func = *(((_ioserv_connect_func_t *) (&funcs->open)) +
                          msg->connect.subtype - _IO_CONNECT_OPEN))) {
                void *extra = align_msg(msg, offsetof(struct _io_connect, path),
                                        msg->open.connect.path_len);

                ctp->size = (int) ctp->info.msglen;

                if (msg->connect.subtype == _IO_CONNECT_RENAME &&
                    !rename_extra(ctp, msg, &extra)) {
                    _ioserv_link_return(link, 1);
                    return EBADMSG;
                }

                pthread_setspecific(_ioserv_thread_key, link);
                status = func(ctp, msg, link->handle, extra);

                if ((link = pthread_getspecific(_ioserv_thread_key))) {
                    pthread_setspecific(_ioserv_thread_key, NULL);
                    _ioserv_link_return(link, 1);
                }

                return status;
            }
        }
        _ioserv_link_return(link, 1);
        break;
    }
    return IOSERV_DEFAULT;
}
