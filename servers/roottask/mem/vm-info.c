/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <sys/memmsg.h>
#include "mm-internal.h"

/* The typed-memory flags of fd, open on obp, in *flags: EOK, or EBADF once fd
 * no longer names obp (closed, or open again on something else, after
 * vm_find_object let it go). The open is read under mem_ocb_lock.
 */
static int get_flags(ioserv_context_t *ctp,
                     int fd,
                     path_object_t *obp,
                     unsigned *flags)
{
    struct _msg_info info;
    void *handle;
    const ioserv_ops_t *funcs;
    path_object_t *object = NULL;
    mem_map_t msg;
    int r;

    info = ctp->info;
    info.coid = fd;

    mem_ocb_lock();
    if (ioserv_binding_find(&info, &funcs, &handle) != 0) {
        mem_ocb_unlock();
        return EBADF;
    }
    msg.i.flags = 0;
    r = devmem_check(funcs, &msg, handle, &object);
    r = r == -1 || object != obp ? EBADF : EOK;
    mem_ocb_unlock();
    if (r != EOK)
        return r;
    *flags = msg.i.flags;
    return EOK;
}


int vm_info(ioserv_context_t *ctp,
            pid_t prp_pid,
            process_t *prp,
            mem_info_t *msg)
{
    path_object_t *obp;
    int r;
    unsigned flags;
    paddr_t size;

    if (msg->i.fd != NOFD) {
        r = vm_find_object(ctp, NULL, msg->i.fd, NULL, &obp);
        switch (r) {
        case EOK:
            if (obp)
                break;
            /* fall through */
        case ENOTSUP:
            r = ENODEV;
            /* fall through */
        default:
            return r;
        }
        switch (obp->hdr.type) {
        case OBJECT_MEM_TYPED:
            if (get_flags(ctp, msg->i.fd, obp, &flags) != EOK) {
                memobj_unlock(obp);
                return EBADF;
            }
            if (flags & IMAP_TYMEM_ALLOCATE) {
                tymem_free_info(obp, &size, NULL);
            } else if (flags & IMAP_TYMEM_ALLOCATE_CONTIG) {
                tymem_free_info(obp, NULL, &size);
            } else {
                size = 0;
            }
            memset(&msg->o, 0x00, sizeof msg->o);
            msg->o.info.posix_tmi_length = size;
            memobj_unlock(obp);
            return IOSERV_PTR(ctp, &msg->o, sizeof msg->o);
        default:
            break;
        }

        memobj_unlock(obp);
        return ENODEV;
    }
    if (!(msg->i.flags & MAP_ANON)) {
        switch (msg->i.flags & MAP_TYPE) {
        case MM_MAP_PRIVATEANON:
        case MAP_PRIVATE:
            break;
        case MAP_SHARED:
            return EINVAL;
        default:
            break;
        }
    }
    if (msg->i.flags & MAP_PHYS) {
        /* @@@ Don't support returning largest chuck yet */
        return EINVAL;
    }

    memset(&msg->o, 0x00, sizeof msg->o);
    msg->o.info.posix_tmi_length = pa_free_size();
    return IOSERV_PTR(ctp, &msg->o, sizeof msg->o);
}
