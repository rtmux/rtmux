/*
 * RTMux roottask memory-object capability handles.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <sys/procmsg.h>
#include <sys/rtmux-core.h>
#include "externs.h"
#include "mm-internal.h"
#include "root-mutex.h"
#include "root-process.h"

#define MEMCAP_SLOTS 64U

/* Locking.
 *
 * kernel/cap/table.c guards a table with a ticket spin lock, which is sound in
 * the kernel but not in roottask's preemptible pool threads. Two requests can
 * work on one process's table at once: a peer _MEM_MAP by handle looks the
 * handle up in the caller's table under the peer's address-space lock, while a
 * _MEM_HANDLE or a mapping of its own runs under the caller's. A waiter that
 * spins while the holder is preempted spins forever on one hart if it has the
 * higher priority. So every rtmux_cap_* call on mem_caps is made under
 * memcap_mux, a priority-inheriting mutex: a waiter blocks and lends the holder
 * its priority, and the spin lock inside is never contended.
 *
 * The peer's address-space lock does not keep the caller: it may be killed and
 * reaped, and its slot given to another process, while its request is still
 * being served. So the mutex is not part of a table or of a slot: it lives as
 * long as roottask, and a table is reached only under it, through a slot still
 * tagged with the pid that asked. memcap_process_fini takes a table off its
 * slot under it, after any request inside has left.
 *
 * Order: a process's address-space lock (proc_wlock_adp, of the caller or of a
 * peer), or the lock of root-process.c's slots, before memcap_mux. memcap_mux
 * is a leaf: nothing else is locked, allocated or sent while it is held. Object
 * references are dropped, and memobj_lock is taken, after it is released.
 */
static pthread_mutex_t memcap_mux;

void memcap_init(void)
{
    root_mutex_init_pi(&memcap_mux);
}

static void memcap_unlock(void)
{
    pthread_mutex_unlock(&memcap_mux);
}

/* The slot of process pid with its table, memcap_mux held; NULL, without it,
 * when pid no longer has the slot or has no table.
 */
static root_process_t *memcap_lock(pid_t pid)
{
    root_process_t *tmp = root_proc(pid);

    root_mutex_lock(&memcap_mux);
    if (tmp->pid != pid || !tmp->mem_cap_slots) {
        memcap_unlock();
        return NULL;
    }

    /* A debug window holds the mutex, so that a test can put a second request
     * on this table while the first is inside it.
     */
    proc_pgrp_window(PGRP_WINDOW_MEMCAP);
    return tmp;
}

/* Create the table on a process's first handle.
 *
 * Return value: EOK once pid has one, ESRCH when pid no longer has its slot, or
 * an errno.
 */
static int memcap_ensure(pid_t pid)
{
    root_process_t *tmp = root_proc(pid);
    rtmux_cap_slot_t *slots;
    int status = EOK;

    if (memcap_lock(pid)) {
        memcap_unlock();
        return EOK;
    }
    slots = calloc(MEMCAP_SLOTS, sizeof(*slots));
    if (!slots)
        return ENOMEM;
    root_mutex_lock(&memcap_mux);
    if (tmp->pid != pid) {
        status = ESRCH;
    } else if (!tmp->mem_cap_slots) {
        if (rtmux_cap_table_init(&tmp->mem_caps, slots, MEMCAP_SLOTS) != EOK) {
            status = EINVAL;
        } else {
            tmp->mem_cap_slots = slots;
            slots = NULL;
        }
    }
    memcap_unlock();
    free(slots);
    return status;
}

static unsigned memcap_rights_from_prot(unsigned prot)
{
    unsigned rights = 0;

    if (prot & PROT_READ)
        rights |= RTMUX_CAP_MEM_MAP_READ;
    if (prot & PROT_WRITE)
        rights |= RTMUX_CAP_MEM_MAP_WRITE;
    if (prot & PROT_EXEC)
        rights |= RTMUX_CAP_MEM_MAP_EXEC;
    return rights ? rights : RTMUX_CAP_MEM_MAP_READ;
}

static unsigned memcap_prot_from_rights(unsigned rights)
{
    unsigned prot = 0;

    if (rights & RTMUX_CAP_MEM_MAP_READ)
        prot |= PROT_READ;
    if (rights & RTMUX_CAP_MEM_MAP_WRITE)
        prot |= PROT_WRITE;
    if (rights & RTMUX_CAP_MEM_MAP_EXEC)
        prot |= PROT_EXEC;
    return prot;
}

static int memcap_find_fd_object(ioserv_context_t *ctp,
                                 int fd,
                                 unsigned rights,
                                 path_object_t **obpp,
                                 uint32_t *flagsp)
{
    struct _msg_info info;
    const ioserv_ops_t *funcs;
    path_object_t *object = NULL;
    mem_map_t probe;
    void *handle;
    int status;

    if (fd < 0)
        return EBADF;

    info = ctp->info;
    info.coid = fd;
    funcs = ioserv_binding_funcs(ctp, &info);
    if (!funcs)
        return EBADF;
    handle = ioserv_ocb(ctp, &info);

    memset(&probe, 0, sizeof(probe));
    probe.i.type = _MEM_MAP;
    probe.i.fd = fd;
    probe.i.flags = MAP_SHARED;
    probe.i.prot = memcap_prot_from_rights(rights);

    status = devmem_check(funcs, &probe, handle, &object);
    if (status == EACCES && object && object->hdr.type == OBJECT_MEM_TYPED &&
        (rights & RTMUX_CAP_MEM_MAP_WRITE) == 0) {
        /* Typed-memory opens in this tree can carry POSIX O_RDONLY as a zero
         * access mode in the OCB even though the fd is a valid read mapping
         * authority. Preserve the write-denial path, but allow read-only caps.
         */
        status = EOK;
    }
    if (status == -1)
        status = devzero_check(funcs, &probe, handle, &object);
    if (status == -1)
        return ENODEV;
    if (status != EOK)
        return status;
    if (!object)
        return ENODEV;

    *obpp = object;
    if (flagsp)
        *flagsp = probe.i.flags &
                  (IMAP_OCB_RDONLY | IMAP_TYMEM_ALLOCATE |
                   IMAP_TYMEM_ALLOCATE_CONTIG | IMAP_TYMEM_MAP_ALLOCATABLE);
    return EOK;
}

int vm_handle(ioserv_context_t *ctp,
              pid_t prp_pid,
              process_t *prp,
              mem_handle_t *msg)
{
    root_process_t *tmp;
    path_object_t *object = NULL;
    void *dead = NULL;
    uint32_t flags;
    rtmux_cap_t cap;
    int status;

    (void) prp;

    switch (msg->i.subtype) {
    case _MEM_HANDLE_CREATE:
        if ((msg->i.rights & ~RTMUX_CAP_MEM_MAP_ALL) != 0 || msg->i.rights == 0)
            return EINVAL;
        flags = 0;
        status = memcap_find_fd_object(ctp, msg->i.fd, msg->i.rights, &object,
                                       &flags);
        if (status != EOK)
            return status;
        status = memcap_ensure(prp_pid);
        if (status != EOK)
            return status;
        path_object_clone(object);
        status = ESRCH;
        if ((tmp = memcap_lock(prp_pid)) != NULL) {
            status = rtmux_cap_alloc_context(&tmp->mem_caps, object, flags,
                                             msg->i.rights, &cap);
            memcap_unlock();
        }
        if (status != EOK) {
            path_object_done(object);
            return status;
        }
        msg->o.handle = cap;
        return IOSERV_PTR(ctp, &msg->o, sizeof(msg->o));

    case _MEM_HANDLE_CLOSE:
        if (!(tmp = memcap_lock(prp_pid)))
            return EBADF;
        status = rtmux_cap_revoke(&tmp->mem_caps, msg->i.handle, &dead);
        memcap_unlock();
        if (dead)
            path_object_done(dead);
        return status == EOK ? EOK : EBADF;

    default:
        return EINVAL;
    }
}

int memcap_lookup_map(ioserv_context_t *ctp,
                      uint64_t handle,
                      unsigned prot,
                      path_object_t **obpp,
                      uint32_t *flagsp)
{
    root_process_t *tmp;
    uint64_t context = 0;
    void *dead = NULL;
    void *object = NULL;
    unsigned rights;
    int status;

    rights = memcap_rights_from_prot(prot);
    if (!(tmp = memcap_lock(ctp->info.pid)))
        return EBADF;
    status = rtmux_cap_lookup_pin_context(&tmp->mem_caps, handle, rights,
                                          &object, &context);
    if (status == EOK) {
        /* Keep the object by a reference of its own rather than by the pin, so
         * that the table is not needed again once memobj_lock has waited, and a
         * close of the handle meanwhile cannot free it under the caller.
         */
        path_object_clone(object);
        dead = rtmux_cap_unpin(&tmp->mem_caps, handle);
    }
    memcap_unlock();
    if (status != EOK)
        return EBADF;

    if (dead)
        path_object_done(dead);
    memobj_lock(object);
    *obpp = object;
    if (flagsp)
        *flagsp = (uint32_t) context;
    return EOK;
}

void memcap_process_fini(root_process_t *tmp)
{
    rtmux_cap_slot_t *slots;

    root_mutex_lock(&memcap_mux);
    slots = tmp->mem_cap_slots;
    tmp->mem_cap_slots = NULL;
    memcap_unlock();
    if (!slots)
        return;

    /* Reads slot fields without memcap_mux or the cap table lock, which is only
     * sound here: the table is off its slot, so no lookup, revoke, or transfer
     * can still reach it. Anywhere else, go through the rtmux_cap_* API.
     */
    for (uint32_t i = 1; i < MEMCAP_SLOTS; i++) {
        if ((slots[i].state == RTMUX_CAP_LIVE ||
             slots[i].state == RTMUX_CAP_REVOKING) &&
            slots[i].object)
            path_object_done(slots[i].object);
    }
    free(slots);
}
