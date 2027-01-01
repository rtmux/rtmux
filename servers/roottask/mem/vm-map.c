/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <sys/mman.h>
#include <sys/trace.h>
#include <hwres-types.h>
#include "as.h"
#include "mm-internal.h"
#include "pa-pq.h"
#include "root-process.h"

#define VM_MAP_HWRES_COUNT 16

static int (*const fs_check[])(const ioserv_ops_t *,
                               mem_map_t *,
                               void *,
                               path_object_t **) = {devmem_check,
                                                    devzero_check};

static int phys_range_in_hwres(pid_t pid,
                               paddr64_t start,
                               paddr64_t end,
                               int type)
{
    hwres_range_t list[VM_MAP_HWRES_COUNT];
    int idx = 0;

    for (;;) {
        int num = hwres_proc_query_pid(pid, list, NUM_ELTS(list), idx, type);

        if (num <= 0)
            return 0;
        idx += num;
        for (int i = 0; i < num; i++) {
            if (list[i].start <= start && end <= list[i].end)
                return 1;
        }
    }
}

int contained_phys_map_ok(pid_t pid, paddr64_t start, uint64_t len)
{
    paddr64_t end;

    if (!root_proc(pid)->phys_contained)
        return EOK;

    if (len == 0 || UINT64_MAX - start < len)
        return EINVAL;
    end = ROUNDUP(start + len, __PAGESIZE) - 1;
    if (end < start)
        return EINVAL;
    if (phys_range_in_hwres(pid, start, end, HWRES_MEMORY) ||
        phys_range_in_hwres(pid, start, end, HWRES_PCI_MEMORY))
        return EOK;
    return EPERM;
}

int contained_object_ok(pid_t pid, const path_object_t *obp)
{
    struct pa_quantum *pq;
    int status = EOK;

    if (!root_proc(pid)->phys_contained || !obp ||
        obp->hdr.type != OBJECT_MEM_SHARED ||
        (obp->mem.mm.flags & (SHMCTL_PHYS | SHMCTL_ANON | MM_SHMEM_IFS)) !=
            SHMCTL_PHYS)
        return EOK;
    for (pq = obp->mem.mm.pmem; pq && status == EOK; pq = pa_pq_inuse_next(pq))
        status = contained_phys_map_ok(pid, pa_quantum_to_paddr(pq),
                                       NQUANTUM_TO_LEN(pa_pq_run(pq)));
    return status;
}

struct phys_span {
    uint64_t first, last;
};

/* walk_asinfo callback: stop, with 0, at a RAM entry that overlaps the span. */
static int span_misses_ram(struct asinfo_entry *as, char *name, void *data)
{
    const struct phys_span *span = data;

    (void) name;
    return as->start > span->last || as->end < span->first;
}

/* The pages [start, start + len) touches. False when it is empty or its end
 * does not fit.
 */
static bool phys_pages(uint64_t start, uint64_t len, struct phys_span *span)
{
    if (len == 0 || len > UINT64_MAX - start ||
        start + len > UINT64_MAX - (__PAGESIZE - 1))
        return false;
    span->first = ROUNDDOWN(start, __PAGESIZE);
    span->last = ROUNDUP(start + len, __PAGESIZE) - 1;
    return true;
}

/* Whether [start, start + len), rounded out to pages, is device space: it lies
 * within physical addresses and touches no RAM. The asinfo "memory" entry, and
 * with it the memory hardware resource, spans the whole physical space, and not
 * every device window has an entry of its own, so RAM is what is excluded.
 */
static bool phys_range_is_device(uint64_t start, uint64_t len)
{
    struct phys_span span;

    return phys_pages(start, len, &span) && span.last <= last_paddr &&
           walk_asinfo("ram", span_misses_ram, &span) != 0;
}

int phys_map_allowed(pid_t pid, uint64_t start, uint64_t len)
{
    struct phys_span span;
    root_proc_info_t info;

    if (phys_range_is_device(start, len))
        return EOK;
    if (!phys_pages(start, len, &span) || span.last > last_paddr)
        return EINVAL;

    /* RAM: the physical memory authority names any of it, and the trace
     * authority its ring.
     */
    if (process_query_info(pid, &info) != EOK)
        return EPERM;
    if (info.may_map_phys_ram)
        return EOK;
    if (info.trace_ring_end && span.first >= info.trace_ring_start &&
        span.last <= info.trace_ring_end)
        return EOK;
    return EPERM;
}

/* Whether a MAP in process pid, requested by process requester, may name the
 * physical range [start, start + len): within what each of them holds if it is
 * contained, and within the requester's authority.
 */
static int named_range_ok(pid_t pid,
                          pid_t requester,
                          uint64_t start,
                          uint64_t len)
{
    int status = contained_phys_map_ok(pid, start, len);

    if (status == EOK)
        status = contained_phys_map_ok(requester, start, len);
    return status == EOK ? phys_map_allowed(requester, start, len) : status;
}

/* Which physical addresses a MAP may reach, however it names them. MAP_PHYS
 * (which a /dev/mem descriptor implies) gives them by offset, and so does typed
 * memory unless it allocates: a given range and an allocatable mapping take the
 * pages at the offset as they are. An allocation from a pool outside system RAM
 * does the same with whatever the pool covers, so the whole pool has to be the
 * requester's to name; only one from system RAM gets pages that roottask owns
 * and initializes. MAP_ANON memory names nothing.
 * Return value: EOK, EINVAL or EPERM.
 */
static int map_phys_names_ok(ioserv_context_t *ctp,
                             pid_t pid,
                             const path_object_t *object,
                             const mem_map_t *msg)
{
    const struct pa_restrict *rp;
    uint32_t flags = msg->i.flags;
    int status = EOK;

    if (!object || object->hdr.type != OBJECT_MEM_TYPED) {
        if ((flags & (MAP_PHYS | MAP_ANON)) != MAP_PHYS) {
            status = contained_object_ok(pid, object);
            return status == EOK ? contained_object_ok(ctp->info.pid, object)
                                 : status;
        }
    } else if (flags & (IMAP_TYMEM_ALLOCATE | IMAP_TYMEM_ALLOCATE_CONTIG)) {
        if (!(object->mem.mm.flags & MM_MEM_RDB))
            return EOK;
        if (!proc_isaccess(0, &ctp->info))
            return EPERM;
        for (rp = object->mem.mm.restriction; rp && status == EOK;
             rp = rp->next)
            status = named_range_ok(pid, ctp->info.pid, rp->start,
                                    rp->end - rp->start + 1);
        return status;
    }
    return named_range_ok(pid, ctp->info.pid, (uint64_t) msg->i.offset,
                          msg->i.len);
}

/* Find the memory object backing an mmap fd.
 *
 * First offers the fd to the filesystem-specific checkers (devmem, devzero). If
 * none claims it, falls through to vm_open_fd for generic file mapping.
 *
 * The open is found and the object referenced under mem_ocb_lock: a close of
 * the fd meanwhile, by another thread of the caller or by the exit of a killed
 * caller, would free the open and drop its reference, the last one of an
 * unlinked shared object, before memobj_lock took its own. The checks neither
 * block nor take locks.
 *
 * Returns the object locked when one is found. Parameters:
 *   ctp     : I/O service context of the requesting client
 *   target  : the process a MAP is made in (NULL for a query)
 *   fd      : the fd to map
 *   msg     : the client's mmap request (may be NULL for a query)
 *   obpp    : OUT — receives the memory object (possibly NULL)
 * Return value: EOK on success, or an errno on failure.
 */
int vm_find_object(ioserv_context_t *ctp,
                   struct vm_map_target *target,
                   int fd,
                   mem_map_t *msg,
                   path_object_t **obpp)
{
    struct _msg_info info;
    void *handle = NULL;
    const ioserv_ops_t *funcs = NULL;
    int i;
    int status;
    path_object_t *object;

    /* defends against invalid coid/fd range, vm_open_fd() will do validation
     * for those coid/fds which are within range.
     */
    if (fd < 0) {
        return EBADF;
    }

    info = ctp->info;
    info.coid = fd;
    object = NULL;

    mem_ocb_lock();
    if (ioserv_binding_find(&info, &funcs, &handle) == 0) {
        i = 0;
        for (;;) {
            status = fs_check[i](funcs, msg, handle, &object);
            if (status == -2) {
                /* File system recognized it, but wants root_vm_ops to treat it
                 * like a normal device
                 */
                funcs = NULL;
                object = NULL;
                break;
            }
            if (status == EOK)
                break;
            if (status != -1) {
                mem_ocb_unlock();
                return status;
            }
            ++i;
            if (i >= NUM_ELTS(fs_check)) {
                /* No filesystem-specific handler recognized this fd. Fall
                 * through to vm_open_fd for generic file mapping.
                 */
                funcs = NULL;
                break;
            }
        }
        if (object) {
            /* A debug window, the mutex held: a close sent meanwhile waits for
             * its end, as it waits for the clone without one.
             */
            if (msg)
                proc_pgrp_loader_window(PGRP_WINDOW_MAP_FD_OBJECT,
                                        ctp->info.pid);
            path_object_clone(object);
        }
    }
    mem_ocb_unlock();

    if (object) {
        memobj_lock(object);
        path_object_done(object); /* the lock holds one */
    }

    /* RUSH3: If msg is absent, we'd really like to query the memory mapped
     * RUSH3: file code to see if 'fd' is still open and pointing at RUSH3: a
     * memory mapped file, without creating one if it doesn't exist
     */
    if (!funcs && msg) {
        if (proc_thread_pool_reserve() != 0) {
            return EAGAIN;
        }
        status = vm_open_fd(ctp, target, msg, &object);
        proc_thread_pool_reserve_done();
    } else {
        status = EOK;
    }
    *obpp = object;
    return status;
}

/* Drop the process lock of a MAP's target, held when another process makes the
 * MAP in its address space (_MEM_PEER), once the object is resolved and before
 * its pages are filled. The address-space write lock, held from here to the end
 * of the MAP, is enough to keep the target: its exit takes it (proc_terminate)
 * before it unmaps and shuts the process down, and an exec before it drops the
 * old address space. Holding the process lock as well kept a SIGKILL of the
 * target, which needs it to start the exit, waiting for the whole fill, so the
 * fill's exit check (pq_zero) never saw the exit begin. Asking a file's server
 * for the object (vm_open_fd) drops it before the exchange and comes back with
 * the address-space lock alone.
 */
void vm_map_peer_unlock(struct vm_map_target *target)
{
    if (target->peer_locked) {
        root_proc_unlock(target->pid);
        target->peer_locked = false;
    }
}

/* Service a _MEM_MAP request: validate, resolve the object, and map it.
 *
 * Normalizes the requested flags/protection, resolves anonymous, physical, or
 * fd-backed objects, then calls the active root VM mmap hook (retrying after a
 * compaction on transient ENOMEM/EAGAIN). Emits a trace event when
 * instrumentation is enabled and replies with the resulting address and real
 * size. Parameters:
 *   ctp     : I/O service context of the requesting client
 *   target  : the process the MAP is made in, its address-space lock held;
 *             a peer's process lock is dropped once the object is resolved,
 *             or before a file's server is asked for it (vm_map_peer_unlock).
 *             prp NULL on return: no lock is held (vm_open_fd)
 *   msg     : the mmap request / reply buffer
 *   grownp  : OUT — set to a reference on the object when a growth of it may
 *             still have mappings to make (vm_grow_drain), else left alone
 * Return value: a IOSERV_PTR reply on success, or an errno on failure.
 */
int vm_map(ioserv_context_t *ctp,
           struct vm_map_target *target,
           mem_map_t *msg,
           path_object_t **grownp)
{
    void *addr = NULL; /* as traced when the map fails */
    size_t size;
    int status;
    path_object_t *object = NULL;
    size_t pg_offset;
    pid_t pid;
    int handle_backed = 0;
    uint32_t handle_flags = 0;
    pid = target->pid;

    switch (msg->i.flags & MAP_TYPE) {
    case 0:
        if (msg->i.flags & MAP_ANON) {
            /* Anonymous mappings without an explicit sharing type are private.
             */
            msg->i.flags |= MAP_PRIVATE;
        } else {
            return EINVAL;
        }
        break;
    case MM_MAP_PRIVATEANON:
        msg->i.flags =
            (msg->i.flags & ~(uint32_t) MAP_TYPE) | (MAP_ANON | MAP_PRIVATE);
        break;
    default:
        break;
    }
    if (msg->i.len == 0) {
        return EINVAL;
    }
    if (msg->i.prot & ~(uint32_t) PROT_MASK) {
        return EINVAL;
    }

    /* Protection bits belong in prot, never flags (PROT_NOCACHE included);
     * MAP_SYSRAM is a status indicator, and the reserved and page-mapping
     * status bits are set internally. A caller may pass none of them.
     */
    if (msg->i.flags & (PROT_MASK | MAP_SYSRAM | MAP_RESERVMASK | MM_PG_MASK)) {
        return EINVAL;
    }
    if (msg->i.mem_handle != 0) {
        if (msg->i.fd != NOFD || (msg->i.flags & (MAP_ANON | MAP_PHYS)))
            return EINVAL;
        status = memcap_lookup_map(ctp, msg->i.mem_handle, msg->i.prot, &object,
                                   &handle_flags);
        if (status != EOK)
            return status;
        msg->i.flags |= handle_flags;
        handle_backed = 1;
    }
    if (!handle_backed && (msg->i.fd == NOFD) && !(msg->i.flags & MAP_PHYS)) {
        msg->i.flags |= MAP_ANON;
    }
    if (msg->i.flags & MAP_ANON) {
        if (msg->i.fd != NOFD) {
            return EINVAL;
        }
    } else if (msg->i.flags & MAP_PHYS) {
        if (!proc_isaccess(0, &ctp->info)) {
            /* This is the test for MAP_PRIVATE mappings. The test for
             * MAP_PHYS|MAP_SHARED should check permissions on /dev/mem, but
             * this more restrictive "must be root" check will do for now..
             */
            return EPERM;
        }
        if (msg->i.fd != NOFD) {
            return EINVAL;
        }
    } else if (!handle_backed) {
        status = vm_find_object(ctp, target, msg->i.fd, msg, &object);
        if (status != EOK)
            return status;

        /* A growth of the object, such as a file found to have grown, counts in
         * grow_busy until its mappings are made, which needs the object lock
         * still held here. Hand it to the caller to wait for once its locks are
         * dropped.
         */
        if (object &&
            __atomic_load_n(&object->mem.mm.grow_busy, __ATOMIC_ACQUIRE))
            *grownp = path_object_clone(object);
    }

    /* Which physical addresses the mapping may name, checked after fd and
     * handle resolution, so that a /dev/mem or typed memory object (whose flags
     * come from there) cannot slip past.
     *
     * DMA/MMIO containment is part of it: once an address space has
     * self-restricted (_PROC_PHYS_CONTAIN), only the ranges it claimed may be
     * named by address. An LKL domain maps all of its device MMIO up front
     * during hardware discovery and needs no more afterward, so this confines a
     * later-compromised domain to the register windows it already holds.
     * MAP_ANON DMA buffers stay exempt (their MAP_ANON is still set here; it is
     * only stripped below).
     */
    status = map_phys_names_ok(ctp, pid, object, msg);
    if (status != EOK) {
        if (object)
            memobj_unlock(object);
        if (handle_backed)
            path_object_done(object);
        return status;
    }

    if (!object &&
        ((msg->i.flags & (MAP_ANON | MAP_TYPE)) == (MAP_ANON | MAP_SHARED))) {
        /* An anonymous shared object. Its backing that finds no memory takes
         * back the thread stacks other processes keep (reserve_pages), but not
         * pid's: this request holds pid's address-space lock, which that
         * reclaim only tries. Holding it, give pid's own back here and create
         * the object once more, for want of memory for its backing only: a size
         * no object can have, or roottask's own heap out of room (ENOBUFS),
         * fails again whatever is given back.
         */
        object = object_create(OBJECT_MEM_SHARED, msg, pid);
        if (!object && errno == ENOMEM && as_stack_cache_purge(pid) != 0)
            object = object_create(OBJECT_MEM_SHARED, msg, pid);
        if (!object) {
            return ENOMEM;
        }
        msg->i.flags &= ~(uint32_t) (MAP_ANON | MAP_PHYS);
        memobj_lock(object);
    }

    if (proc_thread_pool_reserve() != 0) {
        if (object) {
            memobj_unlock(object);
            if (handle_backed)
                path_object_done(object);
        }
        return EAGAIN;
    }

    vm_map_peer_unlock(target);
    status = root_vm_ops.mmap(pid, target->prp, msg->i.addr, msg->i.len,
                              (int) msg->i.prot, (int) msg->i.flags, object,
                              (uint64_t) msg->i.offset, msg->i.align,
                              msg->i.preload, msg->i.fd, &addr, &size);

    /* Out of memory: ask for compaction and report the failure. There is no
     * swap device, so the call is not tried again, and the address-space lock
     * is kept: the process may be ending and could not be looked up again.
     */
    if (status == ENOMEM || status == EAGAIN)
        (void) vm_fd_compact();

#if defined(CONFIG_INSTRUMENTATION)
    {
        iov_t iov[7];
        int iovcnt = 0;
        /* Overwrite the incoming address, we wipe it out shortly anyway */
        msg->i.addr = (uintptr_t) addr;
        SETIOV(iov + iovcnt, &pid, sizeof(pid));
        iovcnt++;
        SETIOV(iov + iovcnt, &msg->i.addr,
               sizeof(msg->i.addr) + sizeof(msg->i.len));
        iovcnt++;
        SETIOV(iov + iovcnt, &msg->i.flags, sizeof(msg->i.flags));
        iovcnt++;
        /* Wide mode only */
        SETIOV(iov + iovcnt, &msg->i.prot, sizeof(msg->i.prot));
        iovcnt++;
        SETIOV(iov + iovcnt, &msg->i.fd, sizeof(msg->i.fd));
        iovcnt++;
        SETIOV(iov + iovcnt, &msg->i.align,
               sizeof(msg->i.align) + sizeof(msg->i.offset));
        iovcnt++;
        if (object && object->hdr.type == OBJECT_MEM_FD && object->fdmem.name) {
            SETIOV(iov + iovcnt, object->fdmem.name,
                   strlen(object->fdmem.name));
            iovcnt++;
        }
        (void) kext_add_trace_event_iov(_TRACE_SYSTEM_C, RTMUX_TRACE_SYS_MMAP,
                                        iov, iovcnt);
    }
#endif

    proc_thread_pool_reserve_done();

    /* The mapping, if made, holds the object now. If not, this frees one
     * created above: the lock was its only reference.
     */
    if (object)
        memobj_unlock(object);
    if (handle_backed)
        path_object_done(object);

    if (status)
        return status;

    msg->o.addr = (uintptr_t) addr;
    pg_offset = (uintptr_t) addr % root_vm_ops.pagesize;
    msg->o.real_size = size + pg_offset;
    msg->o.real_addr = msg->o.addr - pg_offset;

    return IOSERV_PTR(ctp, &msg->o, sizeof msg->o);
}
