/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "externs.h"
#include "private.h"
#include "root-process.h"
#include <limits.h>
#include <sys/rtmux-core.h>
#include "spawn-fd-policy.h"
#include <sys/spawn-action-wire.h>
#include <sys/spawn-limits.h>

extern int ProcessCapMint(pid_t pid, uint32_t rights, rtmux_cap_t *cap);


/* Mint the key that lets the loader's _IO_DUP for one parent fd pass
 * _ioserv_access. The key covers the exact bytes the loader will send and is
 * bound to the requesting loader thread, so it authorizes only that dup. Seed 0
 * makes the kernel pick a fresh random thread key, so only one entry may be
 * keyed per call (a second would overwrite the first's thread key).
 */
static int spawn_key_entry(int rcvid,
                           pid_t ppid,
                           struct _proc_spawn_fd_info *ent)
{
    io_dup_t d;
    iov_t iov;

    spawn_dup_init(&d, ppid, ent->srcnd, ent->scoid, ent->coid,
                   ent->endpoint_cap);
    SETIOV(&iov, &d, offsetof(struct _io_dup, key));
    return msg_key_data_r(rcvid, RTMUX_KEYDATA_CALCULATE, 0, &ent->key, &iov,
                          1);
}

/* Scramble the loader thread's message key once loading ends, so a key minted
 * for it cannot be replayed by whatever that thread runs next.
 */
static void spawn_key_revoke(int rcvid)
{
    unsigned junk;

    (void) msg_key_data_r(rcvid, RTMUX_KEYDATA_CALCULATE, 0, &junk, NULL, 0);
}

/* Does the spawn request that created this child let its fd `base` inherit the
 * parent's fd `parent_fd`? Mirrors the loader's own selection so the key
 * service cannot be asked for anything the parent's fdmap did not offer; the
 * decision lives in spawn-fd-policy.h.
 *
 * Return value: EOK if it does, EACCES if the request does not offer it, EBADF
 * if it offers the fd only while it is live and inheritable and it no longer
 * is: another thread of the parent closed it, or closed it and opened another
 * in its place, after the loader's scan found it.
 */
static int spawn_fd_permitted(struct loader_context *lcp,
                              int base,
                              int parent_fd)
{
    const int32_t *list = (const int32_t *) ((const char *) &lcp->msg.spawn.i +
                                             sizeof lcp->msg.spawn.i);
    struct _server_info si;

    switch (spawn_fd_offer(lcp->msg.spawn.i.nfds, list,
                           (uint32_t) lcp->msg.spawn.i.parms.flags, base,
                           parent_fd)) {
    case SPAWN_OFFER_YES:
        return EOK;
    case SPAWN_OFFER_SCAN:
        /* Still the fd the scan found, and still one the child may inherit:
         * inheritable as it stands, or not dead and the source of one of the
         * request's file actions.
         */
        if (connect_server_info(lcp->ctx.ppid, (uint64_t) parent_fd, &si) !=
            parent_fd)
            return EBADF;
        return spawn_fd_scan_ok(si.flags, loader_action_source(lcp, parent_fd))
                   ? EOK
                   : EBADF;
    default:
        return EACCES;
    }
}

/* get_fdinfo — gather connection info for the fds a child should inherit.
 *
 * Either walks an explicit fd list (when nfds != 0) or scans the caller's open
 * fds, resolving each to its server's connection details (nd / pid / chid /
 * coid / scoid). Skips dead and (optionally) close-on-exec descriptors.
 *
 * Parameters:
 *   rcvid      : the loader thread's request, which the entries are keyed for
 *   pid        : process whose fds are being inspected
 *   base       : starting fd index / output base index
 *   fdinfo_max : capacity of pfdinfo[]
 *   pfdinfo    : output array of per-fd connection info
 *   nfds       : count for the explicit-list case (0 = scan)
 *   pfd        : explicit fd list (used when nfds != 0)
 *   flags      : _PROC_SPAWN_FD_* flags
 * Return value: number of entries filled in, or -1 on error (errno set).
 */
static int get_fdinfo(int rcvid,
                      pid_t pid,
                      int base,
                      int fdinfo_max,
                      struct _proc_spawn_fd_info *pfdinfo,
                      int nfds,
                      int *pfd,
                      int flags)
{
    struct _server_info sinfo;
    int max = fdinfo_max;
    int fd;

    root_trace("get_fdinfo: pid=%d base=%d max=%d nfds=%d flags=0x%x\n", pid,
               base, fdinfo_max, nfds, flags);

    if (nfds != 0) {
        /* given fd list */
        for (; nfds-- && max > 0; pfd++, base++) {
            if ((fd = *pfd) != SPAWN_FDCLOSED) {
                root_trace(
                    "get_fdinfo: list fd=%d connect_server_info(pid=%d)...\n",
                    fd, pid);
                if (connect_server_info(pid, (uint64_t) fd, &sinfo) != fd ||
                    (sinfo.flags & RTMUX_FLG_COF_DEAD)) {
                    errno = EBADF;
                    return -1;
                }

                pfdinfo->fd = base;
                pfdinfo->nd = sinfo.nd;
                pfdinfo->srcnd = RTMUX_LOCAL_NODE;
                pfdinfo->pid = sinfo.pid;
                pfdinfo->chid = sinfo.chid;
                pfdinfo->scoid = sinfo.scoid;
                pfdinfo->coid = sinfo.coid;
                pfdinfo->endpoint_cap = sinfo.endpoint_cap;
                if ((errno = spawn_key_entry(rcvid, pid, pfdinfo)) != EOK) {
                    return -1;
                }
                pfdinfo++;
                max--;
            }
        }
    } else {
        root_trace("get_fdinfo: scanning fds for pid=%d from base=%d\n", pid,
                   base);
        while (connect_server_info(pid, (uint64_t) base, &sinfo) != -1 &&
               !((unsigned) sinfo.coid & RTMUX_SIDE_CHANNEL)) {
            root_trace(
                "get_fdinfo: found fd=%d coid=%d pid=%d chid=%d scoid=0x%x "
                "flags=0x%x\n",
                base, sinfo.coid, sinfo.pid, sinfo.chid, sinfo.scoid,
                sinfo.flags);
            if (!((sinfo.flags & RTMUX_FLG_COF_DEAD) ||
                  ((sinfo.flags & RTMUX_FLG_COF_CLOEXEC) &&
                   (flags & _PROC_SPAWN_FD_NOCLOEXC)))) {
                pfdinfo->fd = sinfo.coid;
                pfdinfo->nd = sinfo.nd;
                pfdinfo->srcnd = RTMUX_LOCAL_NODE;
                pfdinfo->pid = sinfo.pid;
                pfdinfo->chid = sinfo.chid;
                pfdinfo->coid = sinfo.coid;
                pfdinfo->scoid = sinfo.scoid;
                pfdinfo->endpoint_cap = sinfo.endpoint_cap;
                if ((errno = spawn_key_entry(rcvid, pid, pfdinfo)) != EOK) {
                    return -1;
                }
                pfdinfo++;
                if (--max <= 0) {
                    break;
                }
            }
            base = sinfo.coid + 1;
        }
    }

    return fdinfo_max - max;
}

/* proc_spawn — handle a _PROC_SPAWN message and its sub-protocol.
 *
 * Drives the multi-step spawn handshake by message subtype:
 *   SPAWN_START  : create the child, copy the message, start the loader
 *   SPAWN_DEBUG  : record the executable name for /proc
 *   SPAWN_FD     : return inherited-fd connection info to the loader
 *   SPAWN_ARGS   : stream argv/env from the originator to the loader
 *   SPAWN_EXEC   : perform the exec() image swap
 *   SPAWN_DONE   : finish startup and reply to the originator
 *
 * Parameters:
 *   ctp  : I/O service context (ctp->info.pid = spawning process)
 *   vmsg : the spawn message
 * Return value: a IOSERV_* status code, or an errno on failure.
 */
int proc_spawn(ioserv_context_t *ctp, void *vmsg)
{
    return proc_spawn_with_actions(ctp, vmsg, NULL, 0, NULL);
}

/* libc recognizes /proc/self/fd/N as an open through an existing fd. Such a
 * pathname names an input just as explicitly as a dup action.
 */
static int action_source_fd(const struct spawn_action_record *r,
                            const char *path)
{
    static const char prefix[] = "/proc/self/fd/";
    if (r->type == posix_file_action_type_DUP ||
        r->type == posix_file_action_type_FCHDIR)
        return r->fd;
    if (r->type != posix_file_action_type_OPEN ||
        strncmp(path, prefix, sizeof prefix - 1))
        return -1;
    path += sizeof prefix - 1;
    if (*path < '0' || *path > '9')
        return -1;
    unsigned fd = 0;
    do {
        fd = fd * 10 + (unsigned) (*path++ - '0');
        if (fd >= UINT16_MAX)
            return -1;
    } while (*path >= '0' && *path <= '9');
    return *path ? -1 : (int) fd;
}

/* Validate the entire byte stream before creating a child. The second pass
 * fills the descriptor bitmap next to the immutable action records.
 */
static int action_sources(const unsigned char *actions,
                          unsigned bytes,
                          unsigned char *bits,
                          unsigned *size)
{
    size_t left = bytes;
    while (left) {
        struct spawn_action_record r;
        const char *path;
        int err = spawn_action_next(&actions, &left, &r, &path);
        if (err)
            return err;
        int fd = action_source_fd(&r, path);
        if (fd >= 0) {
            unsigned i = (unsigned) fd / 8;
            if (*size <= i)
                *size = i + 1;
            if (bits)
                bits[i] |= (unsigned char) (1U << ((unsigned) fd % 8));
        }
    }
    return EOK;
}

#ifdef CONFIG_DEBUG_INJECT
/* The pid whose next spawn gets no loader thread and posts no cleanup notice,
 * or 0 (_PROC_JOBCTL_DEBUG, PGRP_DEBUG_SPAWN_NO_LOADER).
 */
static _Atomic pid_t spawn_no_loader_pid;
/* The last spawner that took it. */
static _Atomic pid_t spawn_no_loader_taken_pid;

/* Arm pid (0 disarms), or with -pid ask whether a spawn by pid took the arm:
 * EOK if one did, EBUSY if not.
 */
int proc_spawn_no_loader_arm(pid_t pid)
{
    if (pid == INT32_MIN)
        return EINVAL;
    if (pid < 0)
        return atomic_load(&spawn_no_loader_taken_pid) == -pid ? EOK : EBUSY;
    atomic_store(&spawn_no_loader_pid, pid);
    return EOK;
}

static bool spawn_no_loader(pid_t pid)
{
    pid_t armed = pid;

    if (pid <= 0 ||
        !atomic_compare_exchange_strong(&spawn_no_loader_pid, &armed, 0))
        return false;
    atomic_store(&spawn_no_loader_taken_pid, pid);
    return true;
}
#else
#define spawn_no_loader(pid) false
#endif

/* share_class: NULL, or where loader_context_alloc says which class the spawner
 * is over its share of, instead of waiting (see proc_pspawn).
 */
int proc_spawn_with_actions(ioserv_context_t *ctp,
                            void *vmsg,
                            const unsigned char *actions,
                            unsigned bytes,
                            int *share_class)
{
    struct loader_context *lcp;
    struct _thread_attr attr;
    int status;
    bool injected;
    process_t *prp;
    unsigned msgsize;
    pid_t ppid = ctp->info.pid;
    union msg_s {
        proc_spawn_t spawn;
        proc_spawn_args_t spawn_args;
        proc_spawn_debug_t spawn_debug;
        proc_spawn_fd_t spawn_fd;
        proc_spawn_done_t spawn_done;
        proc_spawn_dir_t spawn_dir;
    } *msg = vmsg;

    if (ctp->info.flags & RTMUX_MI_ENDIAN_DIFF) {
        ENDIAN_SWAP16(&msg->spawn.i.subtype);
        switch (msg->spawn.i.subtype) {
        case _PROC_SPAWN_START:
            ENDIAN_SWAP16(&msg->spawn.i.searchlen);
            ENDIAN_SWAP16(&msg->spawn.i.pathlen);
            ENDIAN_SWAP32(&msg->spawn.i.parms.flags);
            ENDIAN_SWAP32(&msg->spawn.i.parms.pgroup);
            ENDIAN_SWAP32(&msg->spawn.i.parms.sigmask.bits[0]);
            ENDIAN_SWAP32(&msg->spawn.i.parms.sigmask.bits[1]);
            ENDIAN_SWAP32(&msg->spawn.i.parms.sigdefault.bits[0]);
            ENDIAN_SWAP32(&msg->spawn.i.parms.sigdefault.bits[1]);
            ENDIAN_SWAP32(&msg->spawn.i.parms.sigignore.bits[0]);
            ENDIAN_SWAP32(&msg->spawn.i.parms.sigignore.bits[1]);
            ENDIAN_SWAP32(&msg->spawn.i.parms.sigpending.bits[0]);
            ENDIAN_SWAP32(&msg->spawn.i.parms.sigpending.bits[1]);
            ENDIAN_SWAP32(&msg->spawn.i.parms.stack_max);
            ENDIAN_SWAP32(&msg->spawn.i.parms.policy);
            ENDIAN_SWAP32(&msg->spawn.i.parms.runmask);
            ENDIAN_SWAP32(&msg->spawn.i.parms.param.sched_priority);
            ENDIAN_SWAP32(&msg->spawn.i.parms.param.sched_curpriority);
            ENDIAN_SWAP16(&msg->spawn.i.nfds);
            ENDIAN_SWAP16(&msg->spawn.i.nargv);
            ENDIAN_SWAP16(&msg->spawn.i.narge);
            ENDIAN_SWAP16(&msg->spawn.i.cwdlen);
            ENDIAN_SWAP32(&msg->spawn.i.nbytes);
            break;
        case _PROC_SPAWN_FD:
            ENDIAN_SWAP16(&msg->spawn_fd.i.flags);
            ENDIAN_SWAP16(&msg->spawn_fd.i.nfds);
            ENDIAN_SWAP32(&msg->spawn_fd.i.base);
            ENDIAN_SWAP32(&msg->spawn_fd.i.ppid);
            break;
        default:
            return ENOTSUP;
        }
    }

    switch (msg->spawn.i.subtype) {
    case _PROC_SPAWN_START: {
        size_t off, len;

        if (ctp->info.msglen < sizeof(struct _proc_spawn))
            return EMSGSIZE;

        /* ARG_MAX, before anything is sized from the request: this is the only
         * bound on a native request's arguments, which the loader copies to the
         * child's stack.
         */
        if (!spawn_args_fit(msg->spawn.i.nbytes, msg->spawn.i.nargv,
                            msg->spawn.i.narge))
            return E2BIG;
        off = sizeof(struct _proc_spawn);
        if (spawn_add_size(&off, msg->spawn.i.searchlen) != EOK ||
            spawn_add_size(&off, msg->spawn.i.cwdlen) != EOK ||
            spawn_add_size(&off, msg->spawn.i.pathlen) != EOK ||
            spawn_add_size(
                &off, (size_t) msg->spawn.i.nfds * sizeof(int32_t)) != EOK ||
            spawn_add_size(&off, msg->spawn.i.nbytes) != EOK)
            return E2BIG;
        if (off > ctp->info.srcmsglen)
            return EMSGSIZE;
        if (off > SPAWN_MSG_MAX)
            return E2BIG;
        msgsize = (unsigned) off;

        /* Keep only the head when the arguments were not all received; the
         * loader then fetches them from the sender (_PROC_SPAWN_ARGS). A
         * message proc_pspawn() rebuilt is all here and is kept whole.
         */
        if (msgsize > sizeof(lcp->msg) && msgsize > ctp->info.msglen) {
            msgsize -= (unsigned) msg->spawn.i.nbytes;
            if (msgsize < sizeof(lcp->msg)) {
                msgsize = (unsigned) sizeof(lcp->msg);
            }
        }

        unsigned bitmap = 0;
        status = action_sources(actions, bytes, NULL, &bitmap);
        if (status)
            return status;
        if (bytes > UINT_MAX - msgsize || bitmap > UINT_MAX - msgsize - bytes)
            return E2BIG;
        /* EAGAIN when no context can be had; the cause is logged there. */
        status = loader_context_alloc(
            ctp->info.pid, msgsize + bytes + bitmap,
            LC_SPAWN |
                ((ctp->info.flags & RTMUX_MI_ENDIAN_DIFF) ? LC_CROSS_ENDIAN
                                                          : 0),
            &lcp, share_class);
        if (status != EOK)
            return status;

        if (bytes) {
            unsigned char *copy = (unsigned char *) &lcp->msg + msgsize;
            memcpy(copy, actions, bytes);
            memset(copy + bytes, 0, bitmap);
            (void) action_sources(copy, bytes, copy + bytes, &bitmap);
            lcp->ctx.msgsize = msgsize;
            lcp->ctx.action_bytes = bytes;
            lcp->ctx.action_source_bytes = bitmap;
        }
        lcp->ctx.flags = msg->spawn.i.parms.flags;
        ppid = lcp->ctx.ppid = ctp->info.pid;
        if (msgsize <= (unsigned) ctp->info.msglen) {
            memcpy(&lcp->msg, msg, msgsize);
        } else {
            memcpy(&lcp->msg, msg, (len = (size_t) ctp->info.msglen));
            /* The head (fd map, cwd, path) must arrive whole. */
            if (msg_read(ctp->rcvid, (char *) &lcp->msg + len,
                         (int) (msgsize - len),
                         (int) len) != (int) (msgsize - len)) {
                loader_context_free(lcp);
                return EFAULT;
            }
        }
        lcp->ctx.rcvid = ctp->rcvid;
        lcp->ctx.request_tid = ctp->info.tid;

        /* Unused: the child's signal mask and ignored set reach it through its
         * auxiliary vector (loader_signal_aux).
         */
        memset(&lcp->ctx.mask, 0, sizeof(lcp->ctx.mask));

        {
            pid_t new_pid = 0;
            prp = lcp->ctx.process = process_create(
                ppid, lcp, (lcp->ctx.flags & SPAWN_EXEC) != 0, &new_pid);
            if (prp == (void *) -1) {
                int err = errno ? errno : EAGAIN;

                static atomic_uint failures;
                if (root_warn_due(&failures))
                    root_warn(
                        "spawn: process_create pid %d tid %d rcvid %#x "
                        "errno %d\n",
                        ppid, ctp->info.tid, (unsigned) ctp->rcvid, err);
                loader_context_free(lcp);
                return err;
            }
            lcp->ctx.pid = new_pid;

            /* A parent that ended meanwhile has no namespace to inherit; the
             * child's loader then finds none and fails.
             */
            if ((prp = root_proc_lock(ppid))) {
                root_process_t *parent_tmp = root_proc(ppid);
                root_process_t *child_tmp = root_proc(new_pid);
                if (parent_tmp->root) {
                    child_tmp->root = path_node_clone(parent_tmp->root);
                    child_tmp->cwd = path_node_clone(parent_tmp->cwd);
                }

                root_proc_unlock(ppid);
            }
        }

        loader_thread_attr(&attr, lcp, ctp);
        prp = lcp->ctx.process;
        root_trace("proc_spawn: SPAWN_START pid=%d loader=%p lcp=%p\n",
                   lcp->ctx.pid, loader_load, lcp);
        injected = spawn_no_loader(ppid);
        if ((status = injected ? -EAGAIN
                               : thread_create_r(lcp->ctx.pid, loader_load, lcp,
                                                 &attr)) < 0) {
            /* The child has no thread to end it. proc_terminate passes over a
             * process that is LOADING but not ending, so start its exit with
             * the errno as its status: the cleanup the notice below runs then
             * answers the spawn with that errno (loader_exit) and reaps the
             * child, whose pid the parent never learns.
             */
            pid_t child = lcp->ctx.pid;
            static atomic_uint nfail;
            unsigned n = root_warn_due(&nfail);
            int ending = 0;

            if (n)
                root_warn(
                    "spawn: no loader thread for pid %d (failure %u): "
                    "parent %d tid %d rcvid %#x errno %d\n",
                    (int) lcp->ctx.pid, n, ppid, ctp->info.tid,
                    (unsigned) ctp->rcvid, -status);
            if (root_proc_lock(child)) {
                (void) proc_exit_begin_locked(child, -status, 0);
                ending = 1;
                root_proc_unlock(child);
            }

            /* Without the notice nothing else ever runs the cleanup (the child
             * has no thread whose end would post one): run it here. It answers
             * the spawn and reaps the child, or finds a run already under way
             * that does.
             */
            if ((injected || msg_send_notification_r(
                                 ROOTTASK_COID, attr.sched_param.sched_priority,
                                 PROC_CODE_TERM, child) < 0) &&
                ending)
                proc_terminate_pid(child);
            return ending ? IOSERV_NOREPLY : -status;
        }
        return IOSERV_NOREPLY;
    }

    case _PROC_SPAWN_DEBUG: {
        void *ps_result = process_startup(ctp->info.pid, 0, 0);

        /* process_startup returns -errno cast to void* on failure (any
         * kext_process_startup error path through kcall_err). A NULL || -1
         * check misses that range, so a kernel ENOSYS (returned as 0xFF..FFA7)
         * would fall through and get dereferenced. Treat any value in [-256,
         * -1] as failure.
         */
        if (ctp->info.nd != RTMUX_LOCAL_NODE || !ps_result ||
            (uintptr_t) ps_result >= (uintptr_t) -256L) {
            break;
        }
        /* Stash the executable path in root_proc(pid)->debug_name. Used by:
         *   - DEVCTL_PROC_MAPDEBUG_BASE in servers/roottask/path/procfs.c.
         *   - /proc/<pid>/name virtual file (same source).
         *   - servers/roottask/mem/as/mapinfo.c, which stamps the
         *     mapdebug.path of the primary text/data segment.
         *
         * The kernel-side base_addr / kdebug.* writes that used to live here
         * are gone: there is no kernel debugger wired in RTMux right now.
         *
         * Return EOK directly (NOT via proc_error: that would root_proc_unlock
         * a pid we never locked, crashing on the NULL slot).
         */
        {
            const char *name = msg->spawn_debug.i.name;
            const size_t off = offsetof(struct _proc_spawn_debug, name);
            char *dup = NULL;

            /* name is the client's flexible tail: copy it only when it is
             * NUL-terminated within the bytes received, as vm_debug_info checks
             * its path.
             */
            if (ctp->info.msglen > off &&
                memchr(name, '\0', ctp->info.msglen - off))
                dup = strdup(name);
            if (dup)
                root_proc_name_set(root_proc(ctp->info.pid), dup);

            /* A missing name is non-fatal: /proc name readers fall back to
             * "(n/a)" for this process; the spawn itself proceeds.
             */
        }
        return EOK;
    }

        /* In remote spawn, when the fd map is too big to be passed at one shot
         * by remote spawn, the remote loader will send this msg to ask for more
         * fd map. In local spawn, when fds are from another network node, the
         * loader will send this message to get fdinfo.
         */
    case _PROC_SPAWN_FD: {
        int nfds, max, offer;

        /* Only a child's own loader may ask, only about its parent, only while
         * it is still inheriting fds, and only for one fd the parent's spawn
         * request offered. The reply names the parent's connection and carries
         * a key that authorizes a dup of it. A scanned fd the parent no longer
         * has is EBADF, not a refusal: the loader skips it.
         */
        if (ctp->info.nd != RTMUX_LOCAL_NODE)
            return EACCES;
        lcp = process_startup(ctp->info.pid, 0, 0);
        if (!lcp || (uintptr_t) lcp >= (uintptr_t) -256L ||
            lcp->ctx.ppid != msg->spawn_fd.i.ppid)
            return EACCES;
        if (msg->spawn_fd.i.flags & _PROC_SPAWN_FD_REVOKE) {
            spawn_key_revoke(ctp->rcvid);
            return EOK;
        }
        if (!spawn_fd_request_ok(lcp->ctx.fds_done, msg->spawn_fd.i.flags,
                                 msg->spawn_fd.i.nfds, ctp->info.msglen))
            return EACCES;
        offer = spawn_fd_permitted(
            lcp, msg->spawn_fd.i.base,
            *(int32_t *) ((char *) &msg->spawn_fd + sizeof msg->spawn_fd.i));
        if (offer != EOK)
            return offer;

        root_trace(
            "SPAWN_FD: msg.ppid=%d msg.nfds=%d msg.base=%d msg.flags=0x%x\n",
            msg->spawn_fd.i.ppid, msg->spawn_fd.i.nfds, msg->spawn_fd.i.base,
            msg->spawn_fd.i.flags);

        nfds = 0;
        max = msg->spawn_fd.i.nfds;
        ctp->iov[1].iov_base =
            (char *) &msg->spawn_fd.i + sizeof msg->spawn_fd.i;
        if (msg->spawn_fd.i.flags & _PROC_SPAWN_FD_LIST) {
            nfds = max;
            ctp->iov[1].iov_base = (char *) ctp->iov[1].iov_base +
                                   (unsigned) nfds * sizeof(int32_t);
        }
        /* One entry per call: each key overwrites the thread's key. */
        max = min(
            max, (int) ((ctp->msg_max_size - ((uintptr_t) ctp->iov[1].iov_base -
                                              (uintptr_t) &msg->spawn_fd)) /
                        sizeof(struct _proc_spawn_fd_info)));
        max = min(max, 1);
        nfds = get_fdinfo(
            ctp->rcvid, msg->spawn_fd.i.ppid, msg->spawn_fd.i.base, max,
            ctp->iov[1].iov_base, nfds,
            (int *) ((char *) &msg->spawn_fd + sizeof msg->spawn_fd.i),
            msg->spawn_fd.i.flags);
        if (nfds == -1) {
            return errno;
        }
        msg->spawn_fd.o.flags = 0;
        if (nfds >= max) {
            msg->spawn_fd.o.flags = _PROC_SPAWN_FDREPLY_MORE;
        }
        msg->spawn_fd.o.nfds = (uint16_t) nfds;

        ctp->iov[0].iov_base = (char *) &msg->spawn_fd.o;
        ctp->iov[0].iov_len = sizeof msg->spawn_fd.o;
        ctp->iov[1].iov_len =
            (unsigned) nfds * sizeof(struct _proc_spawn_fd_info);
        if (ctp->info.flags & RTMUX_MI_ENDIAN_DIFF) {
            ENDIAN_SWAP16(&msg->spawn_fd.o.flags);
            ENDIAN_SWAP16(&msg->spawn_fd.o.nfds);
        }
        return IOSERV_NPARTS(2);
    }

    case _PROC_SPAWN_ARGS:
        if (ctp->info.nd == RTMUX_LOCAL_NODE &&
            (lcp = process_startup(ctp->info.pid, 0, 0)) &&
            (uintptr_t) lcp < (uintptr_t) -256L) {
            char *buff = (char *) (&msg->spawn_args.i + 1);
            unsigned off = 0;
            unsigned len;
            int n;

            while (msg->spawn_args.i.nbytes) {
                len = min(msg->spawn_args.i.nbytes, 512u);
                /* A short read means the sender's message ended early. */
                n = msg_read(lcp->ctx.rcvid, buff, (int) len,
                             (int) msg->spawn_args.i.offset);
                if (n != (int) len)
                    return n == -1 ? errno : EFAULT;
                if (msg_write(ctp->rcvid, buff, (int) len, (int) off) == -1)
                    return errno;
                off += len;
                msg->spawn_args.i.offset += len;
                msg->spawn_args.i.nbytes -= len;
            }
            return EOK;
        }
        break;

    case _PROC_SPAWN_EXEC:
        root_trace("SPAWN_EXEC: pid=%d nd=%d\n", ctp->info.pid, ctp->info.nd);
        if (ctp->info.nd != RTMUX_LOCAL_NODE)
            break;
        spawn_key_revoke(ctp->rcvid);

        /* The loader context names the process that called exec; it exists only
         * while this process is still loading.
         */
        lcp = process_startup(ctp->info.pid, 0, 0);
        if (!lcp || (uintptr_t) lcp >= (uintptr_t) -256L ||
            !(lcp->ctx.flags & SPAWN_EXEC)) {
            root_trace("SPAWN_EXEC: not the loader of an exec\n");
            break;
        }
        lcp->ctx.fds_done = 1;
        lcp->ctx.state = LC_EXEC_SWAP;
        return proc_exec_swap(ctp, lcp);


    case _PROC_SPAWN_DONE: {
        uint64_t caps = 0;

        root_trace("proc_spawn: SPAWN_DONE from pid=%d\n", ctp->info.pid);
        if (ctp->info.nd != RTMUX_LOCAL_NODE) {
            break;
        }
        spawn_key_revoke(ctp->rcvid);
        process_bind(ctp->info.pid);

        /* Commit the child's bootstrap capabilities. The loader resolved them
         * from the absolute path it opened and stashed them on the loader
         * context (see proc-loader.c), so the grant binds to the trusted
         * read-only image rather than a caller-supplied name. Fetch the context
         * to read that grant, then start the child with it. The kernel rechecks
         * the grant against roottask's own caps at the start commit; an
         * unlisted image gets none.
         */
        lcp = process_startup(ctp->info.pid, 0, 0);
        if (lcp && (uintptr_t) lcp < (uintptr_t) -256L) {
            lcp->ctx.fds_done = 1;
            caps = lcp->ctx.grant_caps;
            root_proc(ctp->info.pid)->system = lcp->ctx.grant_system != 0;
        }
        lcp = process_startup(ctp->info.pid, 1, caps);
        process_bind(0);
        if (!lcp) {
            break;
        }
        if ((uintptr_t) lcp >= (uintptr_t) -256L) {
            /* The commit failed (EAGAIN: no credential for the saved IDs): the
             * loader exits with it.
             */
            return (int) -(intptr_t) lcp;
        }

        /* The start is committed and the loader has handed over: a SIGKILL kept
         * meanwhile acts now. Not after a failed commit, when the thread is
         * still the loader.
         */
        signal_loaded(ctp->info.pid);
        if (lcp->ctx.flags & SPAWN_PROC_CAP) {
            rtmux_cap_t pcap = 0;

            /* Mint a process cap over the child into this proc service's own
             * endpoint table, then carry it to the parent as an _IO_NATIVE
             * reply transfer; msg_replyv installs it into the parent's table
             * and rewrites the id to the parent-local handle. The reply status
             * stays the child pid, so a caller that did not set SPAWN_PROC_CAP
             * sees no change. The transfer is a copy, so this service keeps its
             * own copy; that copy is revoked when the child dies (the process
             * teardown fan-out walks every table), so it is bounded, not
             * leaked.
             */
            if (ProcessCapMint(ctp->info.pid, RTMUX_CAP_PROCESS_ALL, &pcap) ==
                EOK) {
                struct _io_native_hdr hdr;
                iov_t riov;

                memset(&hdr, 0, sizeof hdr);
                hdr.msg.type = _IO_MSG;
                hdr.msg.protocol = _IOMSG_RTMUX_NATIVE;
                hdr.version = _IO_NATIVE_VERSION;

                /* A reply that carries a payload has its positive status
                 * clamped to the reply length, so the child pid cannot ride the
                 * status here; carry it in the payload instead and reply status
                 * EOK.
                 */
                hdr.request_id = (uint64_t) ctp->info.pid;
                hdr.nxfers = 1;
                hdr.xfers[0].id = pcap;
                hdr.xfers[0].rights = RTMUX_CAP_PROCESS_ALL;

                /* Best-effort: if the parent table is full the cap is dropped
                 * and the reply still delivers the pid, never an error.
                 */
                hdr.xfers[0].flags = _IO_NATIVE_CAP_XFER_OPTIONAL;
                SETIOV(&riov, &hdr, sizeof hdr);
                msg_replyv(lcp->ctx.rcvid, EOK, &riov, 1);
                loader_context_free(lcp);
                return EOK;
            }

            /* Mint failed (no cap created): fall through to the plain reply, so
             * the parent still gets the child pid, just without a cap.
             */
        }
        msg_replyv(lcp->ctx.rcvid, ctp->info.pid, 0, 0);
        loader_context_free(lcp);
        return EOK;
    }

    default:
        break;
    }
    return ENOSYS;
}
