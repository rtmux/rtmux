/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <devctl/proc.h>
#include "mm-internal.h"
#ifdef CONFIG_DEBUG_INJECT
#include "root-process.h"
#endif


int shmem_create(path_object_t *obp, void *d)
{
    mem_map_t *msg = d;
    int r;

    /* RUSH3: Interface break */
    obp->mem.pm.mtime = time(0);
    /* RUSH2: Need a way to inherit/modify the restrict list. */
    obp->mem.mm.restriction = restrict_user;
    obp->mem.mm.pmem_cache = NULL; /* start at head */
    obp->shmem.vaddr = VA_INVALID;
    if (msg) {
        if (msg->i.flags & MAP_ANON) {
            if (msg->i.flags & MAP_PHYS) {
                obp->mem.mm.flags =
                    SHMCTL_ANON | SHMCTL_PHYS | MM_SHMEM_SPECIAL;
            }
            if (msg->i.flags & MM_MAP_NOX64K) {
                obp->mem.mm.flags |= SHMCTL_NOX64K | MM_SHMEM_SPECIAL;
            }
            path_object_clone(obp);
            proc_mux_lock(&obp->mem.mm.mux);
            r = root_vm_ops.resize(obp, msg->i.len);
            proc_mux_unlock(&obp->mem.mm.mux);
            path_object_unclone(obp);
            if (r != EOK)
                return r;
        } else if (msg->i.flags & MAP_PHYS) {
            obp->mem.mm.size = (off64_t) msg->i.len;
            obp->mem.mm.flags = MM_SHMEM_SPECIAL | SHMCTL_PHYS | MM_SHMEM_IFS;
            path_object_clone(obp);
            proc_mux_lock(&obp->mem.mm.mux);
            r = root_vm_ops.memobj_phys(obp, (paddr_t) msg->i.offset);
            proc_mux_unlock(&obp->mem.mm.mux);
            path_object_unclone(obp);
            if (r != EOK)
                return r;
        } else {
            crash();
        }
    }
    return EOK;
}


int shmem_done(path_object_t *obp)
{
    if (obp->mem.mm.refs)
        return 0;
    int rc = root_vm_ops.resize(obp, 0);
#ifdef CONFIG_DEBUG_INJECT
    if (rc == EOK && obp->hdr.type == OBJECT_MEM_SHARED &&
        obp->shmem.private_copy_pid && !obp->mem.mm.pmem) {
        root_process_t *tmp = root_proc(obp->shmem.private_copy_pid);
        if (tmp->pid == obp->shmem.private_copy_pid)
            __atomic_fetch_add(&tmp->privatize_frees, 1, __ATOMIC_RELAXED);
    }
#else
    (void) rc;
#endif
    return 1;
}


size_t shmem_name(path_object_t *obp, size_t max, char *dest)
{
    return path_object_pathname(obp, max, dest);
}


int shmem_devctl(ioserv_context_t *ctp, io_devctl_t *msg, path_object_t *obp)
{
    union {
        unsigned ptr;
        devctl_mem_object memobj;
    } *data = (void *) (msg + 1);
    struct _client_info info;
    paddr64_t end;
    int r;
    unsigned saved_flags;
    off64_t saved_size;
    unsigned saved_special;

    switch ((unsigned) msg->i.devctl_cmd) {
    case DEVCTL_MEM_OBJECT_SET:
        r = 0;
        if (connect_client_info(ctp->info.scoid, &info, 0) == -1) {
            r = -1;
        } else if (!proc_isaccess(0, &ctp->info) &&
                   ((data->memobj.flags & (SHMCTL_ANON | SHMCTL_PHYS)) ==
                    SHMCTL_PHYS)) {
            /* Should check permissions on /dev/mem, but this more restrictive
             * "must be root" check will do for now..
             */
            r = -1;
        } else {
            /* An object over physical memory the caller names itself: refuse it
             * before the object changes.
             */
            if ((data->memobj.flags & (SHMCTL_ANON | SHMCTL_PHYS)) ==
                SHMCTL_PHYS) {
                uint64_t start = (uint64_t) data->memobj.offset;
                uint64_t len = (uint64_t) data->memobj.size;
                int status = contained_phys_map_ok(ctp->info.pid, start, len);

                if (status != EOK)
                    return status;
                status = phys_map_allowed(ctp->info.pid, start, len);
                if (status != EOK)
                    return status;
                /* So is one whose range cannot be taken or is not in pages. */
                end = ROUNDUP(start + len, __PAGESIZE) - 1;
                if ((len & (root_vm_ops.pagesize - 1)) ||
                    (start & (root_vm_ops.pagesize - 1)) || end < start ||
                    end > last_paddr) {
                    msg->o.ret_val = -1;
                    return IOSERV_PTR(ctp, &msg->o, sizeof msg->o);
                }
            }
            memobj_lock(obp);
            saved_flags = obp->mem.mm.flags;
            saved_size = obp->mem.mm.size;
            saved_special = obp->shmem.special;
            if ((obp->mem.mm.flags & MM_SHMEM_SPECIAL) || obp->mem.mm.pmem) {
                r = -1;
            } else if ((obp->mem.mm.flags &
                        (SHMCTL_PHYS | SHMCTL_GLOBAL | SHMCTL_HAS_SPECIAL)) &&
                       (info.cred.euid != 0)) {
                r = -1;
            } else {
                obp->mem.mm.flags |=
                    (data->memobj.flags & SHMCTL_FLAG_MASK) | MM_SHMEM_SPECIAL;
                obp->shmem.special = data->memobj.special;
                if (obp->mem.mm.flags & SHMCTL_ANON) {
                    if ((obp->mem.mm.flags & (SHMCTL_PHYS | SHMCTL_LAZY)) ==
                        (SHMCTL_PHYS | SHMCTL_LAZY)) {
                        /* Asking for lazy allocation of physically contiguous
                         * memory doesn't make sense
                         */
                        r = -1;
                    } else if (data->memobj.size > ~(size_t) 0) {
                        r = -1;
                    } else if (root_vm_ops.resize(obp, data->memobj.size) !=
                               EOK) {
                        r = -1;
                    }
                } else if ((obp->mem.mm.flags & SHMCTL_PHYS) &&
                           !(data->memobj.size & (root_vm_ops.pagesize - 1)) &&
                           !(data->memobj.offset &
                             (root_vm_ops.pagesize - 1))) {
                    /* Set our memobj to be the offset and size specified */
                    obp->mem.mm.size = (off64_t) data->memobj.size;
                    end = ROUNDUP((uint64_t) data->memobj.offset +
                                      data->memobj.size,
                                  __PAGESIZE) -
                          1;
                    if ((end < (uint64_t) data->memobj.offset) ||
                        (end > last_paddr)) {
                        r = -1;
                    } else if (root_vm_ops.memobj_phys(
                                   obp, (paddr_t) data->memobj.offset) != EOK) {
                        r = -1;
                    }
                    if (r)
                        obp->mem.mm.size = saved_size;
                } else {
                    r = -1;
                }

                /* A request that failed leaves the object as it was: not marked
                 * special, so a later SET is not refused for it.
                 */
                if (r) {
                    obp->mem.mm.flags = saved_flags;
                    obp->shmem.special = saved_special;
                }
            }
            memobj_unlock(obp);

            /* A size given to an object that is mapped already: make the
             * mappings of its new pages.
             */
            vm_grow_drain(obp);
        }
        msg->o.ret_val = r;
        break;
    default:
        return IOSERV_DEFAULT;
    }
    return IOSERV_PTR(ctp, &msg->o, sizeof msg->o);
}
