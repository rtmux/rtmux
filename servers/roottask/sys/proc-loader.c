/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <align.h>
#include <stdlib.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <exec-path.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <string.h>
#include <termios.h>
#include <sys/stat.h>
#include <sys/mount.h>
#include <sys/rtmux-core.h>
#include <sys/pathmsg.h>
#include <sys/spawn-action-wire.h>
#include <sys/spawn-limits.h>
#include <sys/loader-fd.h>

#include <devctl/common.h>

#include "bootstrap-manifest.h"
#include "loader-end.h"
#include "externs.h"
#include "root-process.h"
#include "root-log.h"
#include "spawn-fd-policy.h"

static const char default_shell_path[] = "/bin/sh";

/* Close every fd the caller's fdmap marked SPAWN_FDCLOSED, before loader_fd()
 * rebuilds inheritance. This runs early (before open_exe()/elf_load_hook());
 * that is safe today only because the loader's ELF fd is transient and closed
 * before loader_fd(), so it never survives into the child. Ordering trap: any
 * loader step added between here and loader_fd() that opens a *persistent*
 * descriptor could land on one of these just-closed low fd numbers and silently
 * re-populate an fd the caller asked to close — move this preclose adjacent to
 * loader_fd() if that ever happens.
 */
static void loader_preclose_fdmap(struct loader_context *lcp)
{
    int32_t *pfd;

    if (lcp->msg.spawn.i.nfds == 0)
        return;

    pfd = (int32_t *) ((char *) &lcp->msg.spawn.i + sizeof lcp->msg.spawn.i);
    for (unsigned i = 0; i < lcp->msg.spawn.i.nfds; i++) {
        if (pfd[i] == SPAWN_FDCLOSED)
            (void) close((int) i);
    }
}

/* Make the child's working directory cwd[len], the absolute path posix_spawn()
 * computed from its chdir/fchdir file actions. The parent checked the
 * directory; this runs as the child, so proc updates the child's cwd.
 *
 * Returns EOK or an errno for the spawn to fail with.
 */
static int loader_chdir(const char *cwd, uint16_t len)
{
    if (len < 2 || cwd[0] != '/' || memchr(cwd, '\0', len) != cwd + len - 1)
        return EINVAL;
    return __chdir_send(cwd) == 0 ? EOK : errno;
}

extern void *_mmap2(void *addr,
                    size_t len,
                    int prot,
                    int flags,
                    int fd,
                    off64_t off,
                    unsigned align,
                    unsigned preload,
                    void **base,
                    size_t *size);

/* set_signal() removed — signal subsystem eliminated */

/* Give the load up with `code`, which loader_exit hands to the spawner, and
 * leave the line for its log. For the loader thread, with its context in a
 * variable named lcp. Not for use once _PROC_SPAWN_DONE has been sent: the
 * context is no longer this loader's.
 */
#define LOADER_EXIT(code)                  \
    do {                                   \
        if (!lcp->ctx.exit_line)           \
            lcp->ctx.exit_line = __LINE__; \
        _exit(code);                       \
    } while (0)

/* Record the helper operation only when its error will leave the loader. */
#define LOADER_FAILURE(err) (lcp->ctx.exit_line = __LINE__, (err))

/* A terminal loader error, sampled separately by errno so ordinary denied
 * spawns do not consume the allocation or bad-descriptor diagnostics.
 */
static void loader_exit_note(const struct loader_context *lcp,
                             pid_t pid,
                             int signo,
                             int error)
{
    static atomic_uint nfail, ninval, ndenied, nbadfd, nnomem;
    unsigned n;

    if (signo) {
        if ((n = root_warn_due(&nfail)))
            root_warn(
                "spawn: loader of pid %d (parent %d) %s %d (failure "
                "%u): reported as %s\n",
                (int) pid, (int) lcp->ctx.ppid,
                signo > 0 ? "died of signal" : "left no exit record,", signo, n,
                strerror(error));
        return;
    }
    atomic_uint *counter;
    switch (error) {
    case EINVAL:
        counter = &ninval;
        break;
    case ENOMEM:
        counter = &nnomem;
        break;
    case EACCES:
        counter = &ndenied;
        break;
    case EBADF:
        counter = &nbadfd;
        break;
    default:
        return;
    }
    if ((n = root_warn_due(counter)))
        root_warn(
            "spawn: loader of pid %d parent %d tid %d rcvid %#x "
            "proc-loader.c:%d errno %d (failure %u)\n",
            pid, lcp->ctx.ppid, lcp->ctx.request_tid, (unsigned) lcp->ctx.rcvid,
            lcp->ctx.exit_line, error, n);
}

/* loader_exit — runs when a child died during loading (failed to exec, fault,
 * etc.). Pulls prp->lcp via process_query_info (lcp is a roottask-user-VA
 * pointer that the kernel just copied through, so the deref below is safe) and
 * clears it via the new process_clear_lcp kernel extension. prp pointer is
 * opaque now — caller passes pid_t.
 *
 * Return value: 1 if a spawn request was still waiting and has just been
 * answered with an error (the parent never learns this pid, so nobody will wait
 * for it), else 0.
 */
int loader_exit(ioserv_context_t *ctp, union proc_msg_union *msg, pid_t pid)
{
    struct loader_context *lcp;
    root_proc_info_t qinfo;
    int r, replied = 0;

    (void) ctp;
    (void) msg;

    if (process_query_info(pid, &qinfo) != EOK)
        return 0;
    lcp = (struct loader_context *) qinfo.lcp;
    if (!lcp)
        return 0;

    if (lcp->ctx.rcvid != -1) {
        /* qinfo.siginfo is roottask's record of an exit when there is one
         * (root_process_t), else the fault the kernel recorded.
         */
        int signo = loader_end(&qinfo.siginfo, &r);

        loader_exit_note(lcp, pid, signo, r);
        msg_error(lcp->ctx.rcvid, r);
        replied = 1;
    }

    /* A test can hold the context here, its spawner answered and free to exit
     * (CONFIG_DEBUG_INJECT), so that a second notice for pid arrives inside.
     */
    proc_pgrp_window(PGRP_WINDOW_LOADER_EXIT);
    loader_context_free(lcp);
    (void) process_clear_lcp(pid);
    return replied;
}

/* Ask the proc service for the key that authorizes this loader thread's dup of
 * one parent fd. The reply entry carries the parent's connection and a key over
 * the exact _IO_DUP bytes; the service refuses anyone but a child's own loader.
 * Parameters:
 *   parent_fd : the fd in the parent to inherit
 *   child_fd  : the fd number it takes in the child
 *   ent       : the entry filled from the reply
 * Return value: EOK, or an errno.
 */
static int loader_dup_key(struct loader_context *lcp,
                          int parent_fd,
                          int child_fd,
                          struct _proc_spawn_fd_info *ent)
{
    proc_spawn_fd_t spawnfd;
    int32_t list = parent_fd;
    iov_t siov[2], riov[2];

    memset(&spawnfd, 0, sizeof spawnfd);
    spawnfd.i.type = _PROC_SPAWN;
    spawnfd.i.subtype = _PROC_SPAWN_FD;
    spawnfd.i.base = child_fd;
    spawnfd.i.ppid = lcp->ctx.ppid;
    spawnfd.i.flags = _PROC_SPAWN_FD_LIST;
    spawnfd.i.nfds = 1;
    SETIOV(siov + 0, &spawnfd.i, sizeof spawnfd.i);
    SETIOV(siov + 1, &list, sizeof list);
    SETIOV(riov + 0, &spawnfd.o, sizeof spawnfd.o);
    SETIOV(riov + 1, ent, sizeof *ent);
    /* ipc-send: roottask-fsio -> roottask-core */
    if (msg_sendv(ROOTTASK_COID, siov, 2, riov, 2) == -1) {
        return errno;
    }
    return spawnfd.o.nfds == 1 ? EOK : EBADF;
}

/* Loading is abandoned after fd keys were minted: have the proc service
 * scramble this thread's key before it exits.
 */
static void loader_revoke_key(struct loader_context *lcp)
{
    proc_spawn_fd_t spawnfd;
    iov_t siov;

    memset(&spawnfd, 0, sizeof spawnfd);
    spawnfd.i.type = _PROC_SPAWN;
    spawnfd.i.subtype = _PROC_SPAWN_FD;
    spawnfd.i.ppid = lcp->ctx.ppid;
    spawnfd.i.flags = _PROC_SPAWN_FD_REVOKE;
    SETIOV(&siov, &spawnfd.i, sizeof spawnfd.i);
    /* ipc-send: roottask-fsio -> roottask-core */
    (void) msg_sendv(ROOTTASK_COID, &siov, 1, NULL, 0);
}

/* Parent fds the loaders tried to dup into children through their servers, and
 * the kernel calls loader_fd made for them (the lookup that found the fd, the
 * attach, the dup key and, unless the key or the cap check failed, the
 * _IO_DUP): the loader.fds and loader.fd_calls keys of /sys/kstats.
 */
static atomic_ulong loader_fds;
static atomic_ulong loader_fd_calls;

static void loader_fd_note(unsigned calls)
{
    atomic_fetch_add_explicit(&loader_fds, 1, memory_order_relaxed);
    atomic_fetch_add_explicit(&loader_fd_calls, calls, memory_order_relaxed);
}

void loader_fd_stats(unsigned long *fds, unsigned long *calls)
{
    *fds = atomic_load_explicit(&loader_fds, memory_order_relaxed);
    *calls = atomic_load_explicit(&loader_fd_calls, memory_order_relaxed);
}

/* Get the fd list that needs duplicating, either from the explicit spawn fd
 * array or by walking the parent's inherited descriptors. connect_server_info()
 * supplies each server endpoint, and dup messages ask those servers to attach
 * the child-side fds.
 */
static int loader_fd(struct loader_context *lcp)
{
    struct _server_info info;
    int *pfd, fd2, fd, nfds, i_nfds;
    enum { _FD_SPAWN_LIST, _FD_SPAWN_NOCLOEXC } type;
    struct _proc_spawn_fd_info ent;
    int parent_fd;

    type = _FD_SPAWN_NOCLOEXC;
    pfd = NULL;

    nfds = i_nfds = lcp->msg.spawn.i.nfds;
    if (nfds != 0) {
        type = _FD_SPAWN_LIST;
        pfd = (int *) ((char *) &lcp->msg.spawn.i + sizeof lcp->msg.spawn.i);
    }

    fd = -1;
    errno = EMFILE;
    parent_fd = -1;

    while (1) {
        switch (type) {
        case _FD_SPAWN_LIST:
            if (++fd >= nfds) {
                if (lcp->msg.spawn.i.parms.flags & SPAWN_FD_SCAN_TAIL) {
                    type = _FD_SPAWN_NOCLOEXC;
                    fd = nfds - 1;
                    nfds = i_nfds = 0;
                    pfd = NULL;
                    continue;
                }
                return EOK;
            }
            CRASHCHECK(!pfd);
            if ((fd2 = *(pfd++)) == SPAWN_FDCLOSED) {
                continue;
            }
            if ((connect_server_info(lcp->ctx.ppid, (uint64_t) fd2, &info) !=
                 fd2) ||
                (info.flags & RTMUX_FLG_COF_DEAD)) {
                return LOADER_FAILURE(EBADF);
            }
            info.flags = 0;

            /* A remote-node fd cannot be inherited: the roottask fd-info
             * service only answers one local fd per request from the child's
             * own loader, so a remote query never worked.
             */
            if (RTMUX_NODE_CMP(info.nd, RTMUX_LOCAL_NODE) != 0)
                return ENOTSUP;
            parent_fd = fd2;
            break;

        case _FD_SPAWN_NOCLOEXC:
            root_trace("loader_fd: connect_server_info(ppid=%d, fd=%d)...\n",
                       lcp->ctx.ppid, fd + 1);
            if (connect_server_info(lcp->ctx.ppid, (uint64_t) ++fd, &info) ==
                    -1 ||
                ((fd = info.coid) & (int) RTMUX_SIDE_CHANNEL)) {
                root_trace("loader_fd: no more fds (fd=%d), done\n", fd);
                return EOK;
            }
            root_trace(
                "loader_fd: found fd=%d nd=%d pid=%d chid=%d scoid=0x%x "
                "flags=0x%x\n",
                fd, info.nd, info.pid, info.chid, info.scoid, info.flags);
            if (!spawn_fd_scan_ok(info.flags, loader_action_source(lcp, fd))) {
                continue;
            }
            if (RTMUX_NODE_CMP(info.nd, RTMUX_LOCAL_NODE) != 0)
                return ENOTSUP;
            parent_fd = fd;
            break;

        default:
            crash();
        }

        root_trace(
            "loader_fd: connect_attach(nd=%d, pid=%d, chid=%d, fd=%d, "
            "flags=0x%x)\n",
            info.nd, info.pid, info.chid, fd, info.flags);
        if (connect_attach(info.nd, info.pid, info.chid, (unsigned) fd,
                           info.flags) != fd) {
            return LOADER_FAILURE(errno);
        }

        if (!((unsigned) info.chid & RTMUX_GLOBAL_CHANNEL)) {
            unsigned calls = 3; /* the lookup, the attach and the key */
            int err;

            /* A test can hold either window open (CONFIG_DEBUG_INJECT) to close
             * and reopen the parent's fd inside it.
             */
            proc_pgrp_loader_window(PGRP_WINDOW_LOADER_KEY, lcp->ctx.ppid);
            int site = __LINE__;
            err = loader_dup_key(lcp, parent_fd, fd, &ent);

            /* The parent's other threads run on: one can close the fd, or close
             * it and open another at its number, after the lookup above. The
             * kernel revokes an fd's endpoint cap when it is closed, and caps
             * are generation-tagged (rtmux_cap_make), so a reopened fd reads
             * back another cap. The key reply names the parent's fd as it is
             * now: its cap must be the one this fd was attached for.
             */
            if (err == EOK && ent.endpoint_cap != info.endpoint_cap) {
                site = __LINE__;
                err = EBADF;
            }
            if (err == EOK) {
                io_dup_t msgdup;

                spawn_dup_init(&msgdup, lcp->ctx.ppid, ent.srcnd, ent.scoid,
                               ent.coid, ent.endpoint_cap);
                msgdup.i.key = ent.key;
                root_trace("loader_fd: msg_send DUP fd=%d scoid=0x%x coid=%d\n",
                           fd, info.scoid, info.coid);
                proc_pgrp_loader_window(PGRP_WINDOW_LOADER_DUP, lcp->ctx.ppid);

                /* The server finds the parent's binding when the dup arrives,
                 * and a close and reopen after the key reply can have replaced
                 * it. The dup names the cap checked above, so the server copies
                 * the binding only if it is still that one and refuses another
                 * with EBADF, in the same lookup (_ioserv_dup_handler, through
                 * which every I/O server takes _IO_DUP; a server that did not
                 * would need the old lookup after the dup back). A binding set
                 * without a known cap (the parent's cap table was full at its
                 * open) is not checked and is dup'd as before.
                 */
                calls++;
                /* ipc-send: roottask-fsio -> romfs,lkl-fsd,dev-nvme,pipe */
                site = __LINE__;
                if (msg_send(fd, &msgdup.i, sizeof msgdup.i, 0, 0) == -1)
                    err = errno;
            }
            loader_fd_note(calls);

            /* A scanned fd closed meanwhile was not there to inherit: the child
             * goes without it, as if the close came before the spawn. An fd the
             * spawn request named still fails the spawn.
             */
            if (err == EBADF && type == _FD_SPAWN_NOCLOEXC) {
                (void) connect_detach_r((uint64_t) fd);
                continue;
            }
            if (err != EOK) {
                lcp->ctx.exit_line = site;
                return err;
            }
        }
    }
}

/* Apply actions on the child's descriptors while its requested credentials and
 * working directory are active. No file is opened in the parent.
 */
static int action_chdir(struct loader_context *lcp, int fd, const char *path)
{
    char dir[PATH_MAX + 1], resolved[PATH_MAX + 1];
    if (fd >= 0) {
        struct stat st;
        if (fstat(fd, &st) < 0)
            return LOADER_FAILURE(errno);
        if (!S_ISDIR(st.st_mode))
            return ENOTDIR;
        if (__atfd_fdinfo_path(fd, dir, sizeof dir) < 0)
            return LOADER_FAILURE(errno);
        if (!__loader_root(resolved, sizeof resolved))
            return LOADER_FAILURE(errno);
        size_t root = strlen(resolved);
        while (root && resolved[root - 1] == '/')
            root--;
        if (strncmp(dir, resolved, root) || (dir[root] && dir[root] != '/'))
            return LOADER_FAILURE(EACCES);
        path = dir[root] ? dir + root : "/";
    }
    if (__chdir_resolve(path, resolved, sizeof resolved) < 0)
        return LOADER_FAILURE(errno);
    if (__chdir_send(resolved) < 0)
        return LOADER_FAILURE(errno);
    return EOK;
}

/* Only this loader thread owns the child's fd table. close() detaches the
 * descriptor even when it reports the service's error.
 */
static int action_close(int fd)
{
    if (__close_fd(fd, 0) >= 0)
        return EOK;
    int err = errno;
    if (fcntl(fd, F_GETFD) < 0 && errno == EBADF)
        return EOK;
    return err;
}

static int action_dup(int source, int target, unsigned flags)
{
    if (fcntl(source, F_GETFD) < 0)
        return errno;
    if (source == target)
        return fcntl(target, F_SETFD, (int) flags) < 0 ? errno : EOK;
    int err = action_close(target);
    if (err)
        return err;
    int fd = __dup_fd(source, target, flags, 0, 0);
    if (fd < 0)
        return errno;
    if (fd == target)
        return EOK;
    (void) __close_fd(fd, 0);
    return EBUSY;
}

static int loader_actions(struct loader_context *lcp, const char *image)
{
    const unsigned char *records =
        (const unsigned char *) &lcp->msg + lcp->ctx.msgsize;
    const unsigned char *cursor = records;
    size_t left = lcp->ctx.action_bytes;
    int has_open = 0, changes_dir = 0;
    struct spawn_action_record r;
    const char *path;
    while (left) {
        int err = spawn_action_next(&cursor, &left, &r, &path);
        if (err)
            return err;
        has_open |= r.type == posix_file_action_type_OPEN;
        changes_dir |= r.type == posix_file_action_type_CHDIR ||
                       r.type == posix_file_action_type_FCHDIR;
    }
    if (has_open && (*image == '/' || !changes_dir)) {
        struct stat st;
        if (stat(image, &st) < 0)
            return LOADER_FAILURE(errno);
    }
    cursor = records;
    left = lcp->ctx.action_bytes;
    while (left) {
        int err = spawn_action_next(&cursor, &left, &r, &path);
        if (err)
            return err;
        switch (r.type) {
        case posix_file_action_type_CLOSE:
            err = action_close(r.fd);
            if (err)
                return LOADER_FAILURE(err);
            break;
        case posix_file_action_type_DUP:
            err = action_dup(r.fd, r.target, 0);
            if (err)
                return LOADER_FAILURE(err);
            break;
        case posix_file_action_type_OPEN: {
            err = action_close(r.target);
            if (err)
                return LOADER_FAILURE(err);
            int fd =
                __loader_open(path, (int) r.flags | O_NOCTTY, (mode_t) r.mode);
            if (fd < 0) {
                return LOADER_FAILURE(errno);
            }
            if (fd != r.target) {
                err = action_dup(fd, r.target,
                                 (r.flags & O_CLOEXEC) ? FD_CLOEXEC : 0);
                int closed = action_close(fd);
                if (err)
                    return LOADER_FAILURE(err); /* action_dup */
                if (closed)
                    return LOADER_FAILURE(closed);
            }
            break;
        }
        case posix_file_action_type_CHDIR:
            err = action_chdir(lcp, -1, path);
            break;
        case posix_file_action_type_FCHDIR:
            err = action_chdir(lcp, r.fd, NULL);
            break;
        }
        if (err)
            return err;
    }
    struct _server_info si;
    int fd = 0;
    while ((fd = connect_server_info(0, (unsigned) fd, &si)) >= 0 &&
           !((unsigned) fd & RTMUX_SIDE_CHANNEL)) {
        if (si.flags & RTMUX_FLG_COF_CLOEXEC) {
            int err = action_close(fd);
            if (err)
                return LOADER_FAILURE(err);
        }
        fd++;
    }
    return EOK;
}

/* Test whether a path names a regular (or named) file the caller may execute.
 * Parameters:
 *   path : the pathname to check
 * Return value: 0 if executable; -1 with errno set otherwise.
 */
static int is_exec(const char *path, int *site)
{
    struct stat st;

    if (stat(path, &st) == -1) {
        *site = __LINE__;
        return -1;
    }

    if (!S_ISREG(st.st_mode) && !S_ISNAM(st.st_mode)) {
        *site = __LINE__;
        errno = EACCES;
        return -1;
    }

    if (access(path, X_OK) == -1) {
        *site = __LINE__;
        return -1;
    }

    return 0;
}

/* Search a colon-separated path list for an executable named "name".
 * Parameters:
 *   name    : the file name to find
 *   path    : colon-separated list of directories to search
 *   buffer  : output buffer for the resolved full path
 *   bufsize : size of buffer
 * Return value: 0 with buffer filled on success; -1 with errno set
 *               (ENOENT, ENAMETOOLONG) otherwise.
 */
static int searchpath(const char *name,
                      const char *path,
                      char *buffer,
                      size_t bufsize,
                      int *site)
{
    int saved = ENOENT, saved_site = 0;
    while (name && *name && path) {
        int candidate_site = __LINE__;
        int rc = exec_path_candidate(&path, name, buffer, bufsize, false);
        if (rc == EOK) {
            if (is_exec(buffer, &candidate_site) == 0)
                return 0;
            rc = errno;
        }
        if (!exec_path_continue(rc, &saved)) {
            saved = rc;
            saved_site = candidate_site;
            break;
        }
        if (rc == saved)
            saved_site = candidate_site;
    }
    *site = saved_site;
    *buffer = 0;
    errno = saved;
    return -1;
}

/* Build the new process's initial stack contents: argv, envp, and the aux
 * vector.
 *
 * Lays the argument and environment strings, the AT_EXEFILE entry, and the
 * argv/envp pointer arrays out at the top of the child's stack, fetching the
 * argument bytes via a _PROC_SPAWN_ARGS message if they did not fit inline.
 * When an interpreter is involved, its name (and optional argument) replace
 * argv[0] appropriately. Updates lcp->ctx.start.start_sp to the final stack
 * pointer. Parameters:
 *   lcp         : loader context for the child
 *   p           : pointer to the inline argv/envp string block
 *   exefile     : the executable name to record as AT_EXEFILE
 *   interp_name : interpreter name, or NULL if none
 *   interp_arg  : interpreter argument, or NULL if none
 */
static void loader_args(struct loader_context *lcp,
                        const char *p,
                        const char *exefile,
                        char *interp_name,
                        char *interp_arg)
{
    char *aux_exefile;
    const char **arg, *orig_exefile;
    char *strings;
    int naux;
    auxv_t *auxv;
    size_t exelen;
    size_t arg_bytes;
    int ninterp = 0;
    size_t interplen = 0, interp_name_len = 0, interp_arg_len = 0;

    int skip_arg0 = 0;

    p += strlen(p) + 1;

    orig_exefile = NULL;
    if (interp_name) {
        orig_exefile = exefile;
        exefile = interp_name;
        interplen = interp_name_len = strlen(interp_name) + 1;
        interplen += strlen(orig_exefile) + 1;
        ninterp = 2;
    }

    if (interp_arg) {
        interp_arg_len = strlen(interp_arg) + 1;
        interplen += interp_arg_len;
        ninterp++;
    }

    arg_bytes = lcp->msg.spawn.i.nbytes;
    arg_bytes += interplen;

#ifdef STACK_GROWS_UP
#error STACK_GROWS_UP not supported
#endif
    /* strings is also top of stack */
    exelen = strlen(exefile) + 1;
    aux_exefile = (char *) lcp->ctx.start.start_sp - exelen;
    strcpy(aux_exefile, exefile);
    if (exefile[0] != '/') {
        int cwd_len;

        /* lcp->ctx.pid is the child's pid, set by proc_spawn before the loader
         * runs. ctx.process is the kernel-VA process_t pointer — opaque to
         * U-mode roottask (heap PTE_U=0).
         */
        root_process_t *tmp = root_proc(lcp->ctx.pid);

        /* not a full path, tack the CWD at the front */
        cwd_len = tmp->cwd ? path_node_fullpath(tmp->cwd, NULL, 0) : 0;
        if (cwd_len > 0) {
            int real_len;

            aux_exefile -= cwd_len;
            real_len = path_node_fullpath(tmp->cwd, aux_exefile, cwd_len);
            if (real_len > 0) {
                if (real_len < cwd_len) {
                    /* The first path_node_fullpath() can overestimate the
                     * length of the CWD during path normalization. If that
                     * happens, slide things up.
                     */
                    memmove(aux_exefile + 1, aux_exefile, (size_t) real_len);
                    ++aux_exefile;
                }
                /* Add a path separator between the CWD and exefile */
                aux_exefile[real_len - 1] = '/';
            }
        }
    }
    strings = aux_exefile - arg_bytes;

    if (interp_name) {
        strcpy(strings, interp_name);
        if (interp_arg) {
            strcpy(strings + interp_name_len, interp_arg);
        }
        CRASHCHECK(!orig_exefile);
        strcpy(strings + interp_name_len + interp_arg_len, orig_exefile);
    }

    /* can only modify "p" and "nbytes". The arguments are inline when the
     * context holds them all: proc_spawn() keeps a whole message that ends
     * exactly at the last argument byte.
     */
    if (lcp->ctx.msgsize - (p - lcp->msg.filler) >= lcp->msg.spawn.i.nbytes) {
        memcpy(strings + interplen, p, lcp->msg.spawn.i.nbytes);
    } else {
        proc_spawn_args_t args;

        args.i.type = _PROC_SPAWN;
        args.i.subtype = _PROC_SPAWN_ARGS;
        args.i.nbytes = (uint32_t) lcp->msg.spawn.i.nbytes;
        args.i.offset = (uintptr_t) p - (uintptr_t) &lcp->msg;
        args.i.zero = 0;
        /* ipc-send: roottask-fsio -> roottask-core */
        if (msg_send(ROOTTASK_COID, &args.i, sizeof args.i, strings + interplen,
                     args.i.nbytes) == -1) {
            LOADER_EXIT(errno);
        }
    }

    /* The request must hold a NUL-terminated string for every argument and
     * environment entry it counts. The walk below hands out one pointer per
     * count and does not look at the last string, so with fewer strings than
     * that a pointer would lead into the executable path above them, past what
     * ARG_MAX counted.
     */
    {
        const char *q = strings + interplen;
        size_t have = 0;

        for (; q < aux_exefile; q++)
            have += *q == '\0';
        if (have < (size_t) lcp->msg.spawn.i.nargv + lcp->msg.spawn.i.narge)
            LOADER_EXIT(EINVAL);
    }

    /* count the size of the aux vector */
    for (naux = 1, auxv = lcp->ctx.start.aux; auxv->a_type != AT_NULL;
         auxv++, naux++) {
        /* nothing to do */
    }
    auxv[1] = auxv[0];
    auxv->a_type = AT_EXEFILE;
    auxv->a_un.a_ptr = aux_exefile;
    naux++;

    /* find start of args, must include argc and 2 terminating null pointers */
    arg = (const char **) ((((uintptr_t) strings & ~(sizeof *arg - 1)) -
                            ((unsigned) ninterp + lcp->msg.spawn.i.nargv +
                             lcp->msg.spawn.i.narge +
                             (unsigned) naux *
                                 (sizeof *lcp->ctx.start.aux / sizeof *arg) +
                             3) *
                                sizeof *arg) &
                           ~(STACK_ALIGNMENT - 1));
    lcp->ctx.start.start_sp = (uintptr_t) arg;
    if ((*(unsigned long *) arg = lcp->msg.spawn.i.nargv) == 0) {
        LOADER_EXIT(EINVAL);
    }

    /* account for the interpreter and its arg if they are present */
    if (ninterp) {
        *(unsigned long *) arg +=
            (unsigned) (ninterp - 1); /* -1 is because we skip argv[0] */
    }
    arg++;

    for (p = strings;;) {
        *arg++ = p;

        if (lcp->msg.spawn.i.nargv) {
            if (ninterp) {
                ninterp--;
                if (ninterp == 0) {
                    /* we have to skip argv[0] because it isn't the correct
                     * argv[0]. the correct argv[0] (i.e. with a full path) is
                     * stored in orig_exefile and is accounted for by "ninterp".
                     */
                    skip_arg0 = 1;
                    lcp->msg.spawn.i.nargv--;
                }
            } else {
                lcp->msg.spawn.i.nargv--;
            }

            if (lcp->msg.spawn.i.nargv == 0) {
                *arg++ = 0;
            }
        }

        if (lcp->msg.spawn.i.nargv == 0) {
            if (lcp->msg.spawn.i.narge == 0) {
                *arg++ = 0;
                break;
            } else {
                lcp->msg.spawn.i.narge--;
            }
        }

    redo:
        while (*p++ != '\0') {
            if (p > aux_exefile) {
                LOADER_EXIT(EINVAL);
            }
        }
        if ((char *) arg > strings) {
            LOADER_EXIT(EINVAL);
        }
        if (skip_arg0) { /* this makes us skip over two strings */
            skip_arg0 = 0;
            goto redo;
        }
    }
    memcpy(arg, lcp->ctx.start.aux,
           sizeof *lcp->ctx.start.aux * (unsigned) naux);
}

/* Parse a "#!" interpreter line from the head of a file. Parameters:
 *   fd     : open file descriptor to read from
 *   pname  : out — set to the interpreter name (points into buf)
 *   arg    : out — set to the optional interpreter argument, or NULL
 *   buf    : caller buffer the first line is read into
 *   buflen : size of buf
 * Return value: EOK if a valid "#!" line was parsed; ENOEXEC if the
 *               file does not begin with a usable "#!" line.
 */
static int try_hash_bang(int fd,
                         char **pname,
                         char **arg,
                         char *buf,
                         int buflen)
{
    ssize_t numread;
    char *ptr = buf;

    *pname = NULL; /* initialize these two */
    *arg = NULL;

    numread = proc_read(fd, buf, buflen, 0);
    if (numread <= 3) { /* need at least #! characters */
        return ENOEXEC;
    }

    if (ptr[0] != '#' || ptr[1] != '!') {
        return ENOEXEC;
    }
    ptr += 2;

    /* skip whitespace after the #! */
    while (ptr < (buf + numread) && (*ptr == ' ' || *ptr == '\t')) {
        ptr++;
    }

    /* If this condition is true it means the first line was just "#!\n". The
     * spec says this is not valid. We could be nice and interpret it to be the
     * same as "#!/bin/sh" but we won't do that for now.
     */
    if (ptr >= (buf + numread) || *ptr == '\n') {
        return ENOEXEC;
    }

    /* interpreter name starts here */
    *pname = ptr;

    /* find the end of the interpeter name */
    while (ptr < (buf + numread) && *ptr != ' ' && *ptr != '\t' &&
           *ptr != '\n') {
        ptr++;
    }

    if (ptr >= (buf + numread)) { /* hmmm, interpreter name was too long... */
        return ENOEXEC;
    }

    if (*ptr == '\n') { /* The interpreter path ends at the newline. */
        *ptr = '\0';
        return EOK;
    }

    *ptr++ = '\0'; /* Terminate the interpreter path and parse its arguments. */

    /* skip whitespace after the #! */
    while (ptr < (buf + numread) && (*ptr == ' ' || *ptr == '\t')) {
        ptr++;
    }

    if (ptr >= (buf + numread) || *ptr == '\n') { /* there was nothing else */
        return EOK;
    }

    *arg = ptr;
    /* find the end of the interpeter name */
    while (ptr < (buf + numread) && *ptr != '\n') {
        ptr++;
    }

    if (ptr >= (buf + numread)) {
        ptr--;
    }
    if (*ptr == '\n' || *ptr == ' ' || *ptr == '\t') {
        ptr--;
        while (*ptr == ' ' || *ptr == '\t') {
            ptr--;
        }
        ptr++;
    }

    *ptr = '\0'; /* null terminate the arg */

    return EOK;
}

#ifdef CONFIG_DEBUG_INJECT
/* A spawn of a path that ends in rtmux-loader-fault makes its loader store
 * through a null pointer, so a test can see what a faulting loader reports to
 * the spawner. Only a CONFIG_DEBUG_INJECT image has this.
 */
static void loader_debug_fault(const char *path)
{
    static const char tag[] = "rtmux-loader-fault";
    size_t len = strlen(path);

    if (len >= sizeof tag - 1 && !strcmp(path + len - (sizeof tag - 1), tag)) {
        /* Read the address at run time: gcc warns about a constant one. */
        volatile uintptr_t bad = 16;

        *(volatile int *) bad = 0;
    }
}
#else
#define loader_debug_fault(path) ((void) 0)
#endif

/* Open an executable for loading and stat it.
 *
 * Tries the real uid/gid first, falling back to the effective ids, and clears
 * the setuid/setgid bits if the containing filesystem is mounted nosuid. On any
 * error it returns -1 with errno set, for the caller to give the load up.
 * Parameters:
 *   name  : pathname of the executable
 *   statp : out — stat of the opened file
 * Return value: the open file descriptor, or -1.
 */
static int open_exe(const char *name, struct stat *statp, int *site)
{
    int fd;
    unsigned flags;

    /* ipc-send: roottask-fsio -> romfs,lkl-fsd,dev-nvme,pipe */
    fd = open(name, O_RDONLY);
    if (fd == -1) {
        *site = __LINE__;
        if (errno == EBUSY)
            errno = ETXTBSY;
        return -1;
    }
    if (fstat(fd, statp) == -1) {
        *site = __LINE__;
        int err = errno == EBUSY ? ETXTBSY : errno;

        /* The caller only sees -1, so a descriptor whose stat failed is closed
         * here.
         */
        (void) close(fd);
        errno = err;
        return -1;
    }

    /* Honour the MOUNT_NOSUID qualifier by knocking down these bits (affects
     * local/internal processing only). If filesystem does not support this
     * probe, assume that MOUNT_NOSUID is disabled.
     */
    if ((statp->st_mode & (S_ISUID | S_ISGID)) &&
        _devctl(fd, DEVCTL_GET_MOUNT_FLAGS, &flags, sizeof(flags), 0) == EOK &&
        (flags & _MOUNT_NOSUID)) {
        statp->st_mode &= ~(mode_t) (S_ISUID | S_ISGID);
    }
    return fd;
}

#define BOOT_IMAGE_HASH_FNV_OFFSET 1469598103934665603ULL
#define BOOT_IMAGE_HASH_FNV_PRIME 1099511628211ULL

static int boot_image_hash_fd(int fd, uint64_t *hashp)
{
    unsigned char buf[512];
    uint64_t hash = BOOT_IMAGE_HASH_FNV_OFFSET;
    off_t save;

    save = lseek(fd, 0, SEEK_CUR);
    if (save == (off_t) -1)
        return errno;
    if (lseek(fd, 0, SEEK_SET) == (off_t) -1)
        return errno;
    for (;;) {
        ssize_t n = read(fd, buf, sizeof(buf));

        if (n < 0)
            return errno;
        if (n == 0)
            break;
        for (ssize_t i = 0; i < n; i++) {
            hash ^= buf[i];
            hash *= BOOT_IMAGE_HASH_FNV_PRIME;
        }
    }
    if (lseek(fd, save, SEEK_SET) == (off_t) -1)
        return errno;
    *hashp = hash;
    return EOK;
}

static uint64_t loader_sigset_word(const sigset_t *set)
{
    return ((uint64_t) set->bits[1] << 32) | set->bits[0];
}

/* Publish the signals the spawn asks the new image to start blocked or ignored
 * as auxiliary vector entries; the new image's libc takes them up before
 * main(). This is how an exec passes the two sets on. Appended to the entries
 * the ELF loader made, before the argument block is laid out.
 */
static void loader_signal_aux(struct loader_context *lcp)
{
    auxv_t *auxv = lcp->ctx.start.aux;
    unsigned long flags = lcp->msg.spawn.i.parms.flags;
    int n = 0;

    while (auxv[n].a_type != AT_NULL)
        n++;
    if (flags & SPAWN_SETSIGMASK) {
        auxv[n].a_type = AT_RTMUX_SIGMASK;
        auxv[n++].a_un.a_val =
            (long) loader_sigset_word(&lcp->msg.spawn.i.parms.sigmask);
    }
    if (flags & SPAWN_SETSIGIGN) {
        auxv[n].a_type = AT_RTMUX_SIGIGN;
        auxv[n++].a_un.a_val =
            (long) loader_sigset_word(&lcp->msg.spawn.i.parms.sigignore);
    }
    auxv[n].a_type = AT_NULL;
    auxv[n].a_un.a_val = 0;
}

/* The loader has temporary bootstrap authority. Apply a scheduling request only
 * after resolving the image grant, with the limits of the parent and the final
 * image. Returning the error here wakes the blocked spawner.
 */
static int loader_schedule(struct loader_context *lcp)
{
    struct inheritance *parms = &lcp->msg.spawn.i.parms;
    struct _sched_info limits;
    int policy = RTMUX_SCHED_NOCHANGE;
    if (!(parms->flags &
          (POSIX_SPAWN_SETSCHEDULER | POSIX_SPAWN_SETSCHEDPARAM)))
        return EOK;
    if (parms->flags & POSIX_SPAWN_SETSCHEDULER) {
        policy = parms->policy;
        if (policy < SCHED_FIFO || policy > SCHED_SPORADIC)
            return EINVAL;
    }
    if (parms->param.sched_priority <= 0)
        return EINVAL;
    if (__sched_info(0, SCHED_RR, &limits) == -1)
        return errno;
    if (parms->param.sched_priority > limits.priority_priv) {
        root_proc_info_t parent;
        if (!(lcp->ctx.grant_caps & RTMUX_PRIV_CAP_SCHED) ||
            process_query_info(lcp->ctx.ppid, &parent) != EOK ||
            !parent.may_set_priv_priority)
            return EPERM;
    }
    return __sched_set(0, 0, policy, &parms->param) == -1 ? errno : EOK;
}

/* Loader thread for posix_spawn(): turn a spawn request into a running process
 * image.
 *
 * Resolves the executable (honouring SPAWN_SEARCH_PATH, setsid, setpgid,
 * runmask, and uid/gid handling), loads it with elf_load_hook (falling back to
 * a "#!" interpreter or the default shell on ENOEXEC), maps and initializes the
 * stack, builds argv/envp/aux via loader_args, duplicates inherited fds,
 * publishes the entry point and stack pointer to the kernel, and finally
 * replies _PROC_SPAWN_DONE / _PROC_SPAWN_EXEC to the proc service. Any failure
 * _exit()s the loader thread with an errno that the parent's spawn observes.
 * Parameters:
 *   parm : the loader_context describing the spawn
 * Return value: NULL (never reached — the thread always _exit()s).
 */
void *loader_load(void *parm)
{
    struct loader_context *lcp = parm;
    const char *p, *search;
    int fd;
    int status;
    uid_t uid;
    gid_t gid;
    struct stat statl;
    char *buffer; /* the resolved program path, PATH_MAX + 1 bytes */
    void *base;
    size_t size;
    char *interp_name = NULL, *interp_arg = NULL;
    char linebuf[128]; /* for the '#!' test */
    int needs_secure;
    int resetids;
    unsigned prealloc;
    size_t argspace;

    lcp->ctx.tid = pthread_self();
    resetids = (lcp->msg.spawn.i.parms.flags & POSIX_SPAWN_RESETIDS) != 0;

    /* SignalProcmask removed — signal subsystem eliminated */

    switch (lcp->msg.spawn.i.parms.flags & SPAWN_ALIGN_MASK) {
    case SPAWN_ALIGN_DEFAULT:
        status = 0;
        break;
    case SPAWN_ALIGN_FAULT:
        status = 1;
        break;
    case SPAWN_ALIGN_NOFAULT:
        status = -1;
        break;
    default:
        LOADER_EXIT(EINVAL);
    }
    (void) thread_ctl(RTMUX_TCTL_ALIGN_FAULT, &status);

    /* SPAWN_SETSIGMASK and SPAWN_SETSIGIGN reach the new image as auxiliary
     * vector entries (loader_signal_aux). SPAWN_SETSIGDEF needs nothing here:
     * the new image starts with every signal at SIG_DFL but those in sigignore,
     * from which posix_spawn has already taken sigdefault.
     */

    if ((fd = connect_attach(0, ROOTTASK_PID, ROOTTASK_CHID, ROOTTASK_COID,
                             0)) == -1) {
        LOADER_EXIT(errno);
    } else if (fd != ROOTTASK_COID) {
        LOADER_EXIT(EL3HLT);
    }

    if (lcp->msg.spawn.i.parms.flags & SPAWN_SETSID) {
        if (setsid() == -1) {
            LOADER_EXIT(errno);
        }
    }

    if (lcp->msg.spawn.i.parms.flags & SPAWN_EXPLICIT_CPU) {
        unsigned runmask = lcp->msg.spawn.i.parms.runmask;
        struct {
            struct _thread_runmask hdr;
            unsigned mask[2];
        } thread_runmask = {
            .hdr = {.size = 1U},
        };

        /* Verify specified runmask is valid */
        if ((runmask & LEGAL_CPU_BITMASK) == 0) {
            LOADER_EXIT(EINVAL);
        }
        thread_runmask.mask[0] = runmask;
        thread_runmask.mask[1] = runmask;
        if (thread_ctl(RTMUX_TCTL_RUNMASK_GET_AND_SET_INHERIT,
                       &thread_runmask) == -1) {
            LOADER_EXIT(errno);
        }
    }

    if (lcp->msg.spawn.i.parms.flags & SPAWN_SETGROUP) {
        if (setpgid(getpid(), lcp->msg.spawn.i.parms.pgroup) == -1) {
            LOADER_EXIT(errno);
        }
    }

    /* fd_map[nfds], search[searchlen], cwd[cwdlen], path[], then argv/env */
    p = (const char *) &lcp->msg.spawn.i +
        (sizeof lcp->msg.spawn.i + lcp->msg.spawn.i.nfds * sizeof(int32_t));
    search = p;
    p += lcp->msg.spawn.i.searchlen;

    /* File actions run after the attributes: the chdir ones end here. */
    if (lcp->msg.spawn.i.cwdlen &&
        (status = loader_chdir(p, lcp->msg.spawn.i.cwdlen)) != EOK)
        LOADER_EXIT(status);
    p += lcp->msg.spawn.i.cwdlen;
    loader_preclose_fdmap(lcp);

    /* proc_spawn set saved_user_id to 0, so this will work... */
    uid = getuid();
    gid = getgid();

    /* RESETIDS gives the child its real IDs before its file actions and the
     * lookup of the executable, as an execve the child made would see them.
     */
    if (resetids && (setegid(gid) < 0 || seteuid(uid) < 0))
        LOADER_EXIT(errno);
    if (lcp->ctx.action_bytes) {
        status = loader_fd(lcp);
        if (!status)
            status = loader_actions(lcp, p);
        if (status) {
            loader_revoke_key(lcp);
            LOADER_EXIT(status);
        }
    }
    (void) setreuid(geteuid(), 0);
    (void) setregid(getegid(), getgid());

    loader_debug_fault(p);

    /* On the heap, not this thread's small stack, which the ELF loader and the
     * interpreter lookup below need.
     */
    if (!(buffer = lcp->ctx.path = malloc(PATH_MAX + 1)))
        LOADER_EXIT(ENOMEM);
    if (lcp->msg.spawn.i.parms.flags & SPAWN_SEARCH_PATH) {
        if (searchpath(p, search, buffer, PATH_MAX + 1, &lcp->ctx.exit_line) ==
            -1) {
            LOADER_EXIT(errno);
        }
    } else {
        if (is_exec(p, &lcp->ctx.exit_line) == -1) {
            LOADER_EXIT(errno);
        } else if (*p != '/') {
            /* A cwd too long for the buffer makes the path too long too. */
            if (!getcwd(buffer, PATH_MAX + 1))
                LOADER_EXIT(errno == ERANGE ? ENAMETOOLONG : errno);
            size_t len = strlen(buffer);
            if (len && buffer[len - 1] == '/')
                len--;
            if (len + strlen(p) + 2 > PATH_MAX + 1)
                LOADER_EXIT(ENAMETOOLONG);
            buffer[len++] = '/';
            strcpy(buffer + len, p);
        } else if (!memccpy(buffer, p, '\0', PATH_MAX + 1)) {
            LOADER_EXIT(ENAMETOOLONG);
        }
    }

    if ((fd = open_exe(buffer, &statl, &lcp->ctx.exit_line)) == -1)
        LOADER_EXIT(errno);

    /* Provenance for the bootstrap capability grant: a manifest grant is
     * honored only for an image that physically lives on the read-only boot
     * cpio. Two facts identify it, and both come from the actually-opened fd
     * rather than the caller's namespace, so chroot or bind-mount path tricks
     * cannot forge them. First, the fd's serving process must be roottask
     * itself: cpiofs is a roottask-internal path service, whereas any mounted
     * filesystem, including a root-mounted one carrying an imposter, is a
     * separate server with a different pid that the kernel tracks and the
     * server cannot spoof. Second, among roottask's own services the backing
     * device (statl.st_rdev) must equal the cpio device number, which selects
     * cpiofs over roottask's other devices (devmem, sysfs). An external server
     * can lie about st_rdev but cannot masquerade as roottask's pid, and a
     * roottask-internal service reports its device honestly, so the pair is not
     * forgeable by an unprivileged caller or a root-mounted imposter service.
     * cpiofs_boot_devno is zero until the cpio is registered, which fails the
     * grant closed. The grant itself is bound below, on the direct-ELF path, to
     * the resolved path.
     */
    struct _server_info exec_srv;
    dev_t boot_devno = cpiofs_boot_devno();
    bool exec_on_boot =
        boot_devno != 0 && statl.st_rdev == boot_devno &&
        connect_server_info(0, (uint64_t) fd, &exec_srv) == fd &&
        exec_srv.pid == ROOTTASK_PID;
    uint64_t exec_hash = 0;
    lcp->ctx.grant_caps = 0;
    lcp->ctx.grant_system = 0;

    /* The early check, which fails a listed image whose hash does not match
     * before it is loaded. Only a listed image can be granted anything, so only
     * its hash is read: bootstrap_cap_manifest_listed() and _grant_for() match
     * paths the same way (the manifest host test checks it). Hashing every
     * other boot image would read the whole file on each spawn for nothing,
     * most of a spawn's time under emulation.
     */
    if (exec_on_boot && bootstrap_cap_manifest_listed(buffer)) {
        status = boot_image_hash_fd(fd, &exec_hash);
        if (status != EOK)
            LOADER_EXIT(status);
        status = bootstrap_cap_manifest_grant_for(buffer, exec_hash, NULL);
        if (status != EOK)
            LOADER_EXIT(status);
    }

    lcp->ctx.start.aux[0].a_type = AT_NULL;
    lcp->ctx.start.aux[0].a_un.a_val = 0;

    /* Secure mode compares the image owner with the spawner's real ids. The
     * thread's own real ids were replaced above by setreuid(geteuid(), 0), so
     * use the values captured before that call.
     */
    needs_secure = 0;
    if ((statl.st_mode & S_ISUID) && (statl.st_uid != uid)) {
        needs_secure = 1;
    }
    if ((statl.st_mode & S_ISGID) && (statl.st_gid != gid)) {
        needs_secure = 1;
    }
    if (needs_secure) {
        lcp->ctx.start.aux[0].a_type = AT_LIBPATH;
        lcp->ctx.start.aux[1].a_type = AT_RTMUX_SECURE;
        lcp->ctx.start.aux[1].a_un.a_val = 1;
        lcp->ctx.start.aux[2].a_type = AT_NULL;
        lcp->ctx.start.aux[2].a_un.a_val = 0;
    }
    if ((status = elf_load_hook(fd, buffer, &lcp->ctx.start, &statl,
                                &lcp->msg.spawn.i.parms)) == -1) {
        /* fd is not an ELF executable - see if we should exec interpreter */
        status = try_hash_bang(fd, &interp_name, &interp_arg, linebuf,
                               sizeof(linebuf));
        if (status == ENOEXEC &&
            lcp->msg.spawn.i.parms.flags & SPAWN_CHECK_SCRIPT) {
            /* POSIX 1003.1-2001 requires exec[vl]p to execute a shell as the
             * interpreter for ENOEXEC errors.
             */
            strcpy(linebuf, default_shell_path);
            interp_name = linebuf;
            interp_arg = 0;
            status = EOK;
        }
        close(fd);

        if (status == EOK) {
            if (is_exec(interp_name, &lcp->ctx.exit_line) == -1) {
                LOADER_EXIT(errno);
            }
            if ((fd = open_exe(interp_name, &statl, &lcp->ctx.exit_line)) == -1)
                LOADER_EXIT(errno);
            status = elf_load_hook(fd, interp_name, &lcp->ctx.start, &statl,
                                   &lcp->msg.spawn.i.parms);
        }

        if (status == -1) {
            status = ENOEXEC;
        }
    } else if (status == EOK && exec_on_boot) {
        /* The direct ELF load of the resolved path succeeded; bind the manifest
         * grant to that boot-image path. A load that failed (a segment refused
         * memory, say) keeps its errno for the exit below: the grant's EOK
         * would start the part-loaded image. The script or interpreter fallback
         * above runs a generic interpreter, not the named server, so an image
         * that reaches U-mode through it gets no grant.
         */
        status = bootstrap_cap_manifest_grant_for(buffer, exec_hash,
                                                  &lcp->ctx.grant_caps);
        if (status != EOK) {
            close(fd);
            LOADER_EXIT(status);
        }
        lcp->ctx.grant_system = bootstrap_cap_manifest_listed(buffer);
    }
    if (status != EOK) {
        close(fd);
        LOADER_EXIT(status);
    }
    close(fd);

    if (lcp->msg.spawn.i.parms.flags & SPAWN_SETSTACKMAX) {
        lcp->ctx.start.stacksize = lcp->msg.spawn.i.parms.stack_max;
    }

    if (lcp->ctx.start.stacksize < lcp->ctx.start.stackalloc) {
        lcp->ctx.start.stacksize = lcp->ctx.start.stackalloc;
    }

    /* The argument and environment strings and their vectors are laid out at
     * the top of this stack (loader_args). Add their size, in whole pages, to
     * the mapping and to its populated part, so that they do not come out of
     * the stack the program asked for: ARG_MAX of them would otherwise use up a
     * small stack_max before main() runs. (The executable path, the aux vector
     * and the TLS block are small and still come out of it.)
     */
    argspace =
        lcp->msg.spawn.i.nbytes +
        spawn_arg_pointers(lcp->msg.spawn.i.nargv, lcp->msg.spawn.i.narge);
    if (interp_name) {
        /* a script: its interpreter, the optional argument and its own path */
        argspace +=
            strlen(interp_name) + 1 + strlen(buffer) + 1 + 2 * sizeof(char *);
        if (interp_arg)
            argspace += strlen(interp_arg) + 1 + sizeof(char *);
    }
    argspace = lib_align_up_size(argspace, root_vm_ops.pagesize);
    if (lcp->ctx.start.stacksize > SIZE_MAX - argspace - root_vm_ops.pagesize)
        LOADER_EXIT(E2BIG);
    lcp->ctx.start.stacksize += argspace;
    if (lcp->ctx.flags & PROC_LF_LAZYSTACK) {
        prealloc = 0;
    } else {
        /* stackalloc <= the stacksize checked above: the sum cannot wrap */
        size_t populate = lcp->ctx.start.stackalloc + argspace;

        prealloc = (unsigned) min(populate, (size_t) UINT_MAX);
    }
    if (_mmap2((void *) lcp->ctx.start.stackaddr,
               lcp->ctx.start.stacksize + root_vm_ops.pagesize,
               PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON | MAP_STACK, NOFD,
               root_vm_ops.pagesize, __PAGESIZE, prealloc, &base,
               &size) == MAP_FAILED) {
        LOADER_EXIT(ENOMEM);
    }

    /* Reserve a 16-byte guard at the very top of the stack mapping.
     *
     * Without this, libc functions that take a pointer to their own caller
     * frame (compiler-emitted prologue: "addi s0, sp, N", "sd s0, (N-16)(sp)")
     * end up with "s0" exactly equal to (base + size) — the first VA of
     * whatever follows the stack mapping in the address space. In the logger
     * service's case that's libc.so text at 0x38000000 (mapped R-X) and any
     * later "sd reg, off(s0)" SIGSEGVs on the read-only text.
     *
     * Asking thread_tls to lay TLS / argv / envp / auxv out below "base + size
     * - 16" instead of "base + size" shifts the whole stack initial-content one
     * slot down; the resulting start_sp is far below the guarded top, but the
     * running process's highest possible "s0" value still sits 16 bytes inside
     * writable memory.
     */
    if ((lcp->ctx.start.start_sp = (uintptr_t) thread_tls(
             0, (uintptr_t) base, size, root_vm_ops.pagesize,
             (uintptr_t) base + size - 16)) == (uintptr_t) -1) {
        LOADER_EXIT(errno == EFAULT ? ENOMEM : errno);
    }

    loader_signal_aux(lcp);

    loader_args(lcp, p, buffer, interp_name, interp_arg);

    if (!(lcp->ctx.flags & SPAWN_EXEC) && !lcp->ctx.action_bytes) {
        status = loader_fd(lcp);
        if (status != EOK) {
            loader_revoke_key(lcp);
            LOADER_EXIT(status);
        }
    }

    (void) setregid(getegid(), (statl.st_mode & S_ISGID)
                                   ? statl.st_gid
                                   : (resetids ? gid : getgid()));
    (void) setreuid(uid, (statl.st_mode & S_ISUID)
                             ? statl.st_uid
                             : (resetids ? uid : getuid()));

    if (!(lcp->ctx.flags & SPAWN_EXEC)) {
        if ((lcp->msg.spawn.i.parms.flags & SPAWN_TCSETPGROUP) &&
            isatty(STDIN_FILENO) > 0) {
            if ((lcp->msg.spawn.i.parms.flags & SPAWN_SETSID) &&
                tcsetsid(STDIN_FILENO, getpgrp()) == -1) {
                root_log(
                    "loader: pid %d: cannot bind controlling terminal "
                    "(errno %d)\n",
                    lcp->ctx.pid, errno);
            }
            if (tcsetpgrp(STDIN_FILENO, getpgrp()) == -1) {
                root_log(
                    "loader: pid %d: cannot set foreground group "
                    "(errno %d)\n",
                    lcp->ctx.pid, errno);
            }
        }
    }

    status = loader_schedule(lcp);
    if (status != EOK)
        LOADER_EXIT(status);

    /* Pre-publish initial_ip and initial_sp on the child's prp so
     * kext_process_startup can read them. The kernel heap is PTE_U=0, so U-mode
     * roottask cannot write prp directly; this goes through
     * __KSYS_PRIV_PROC_SET_SPAWN, which also applies the SPAWN_EXEC /
     * SPAWN_NOZOMBIE inheritance rules. lcp->ctx.flags only holds 32-bit
     * SPAWN_* values; narrow safely at the boundary into the kcall_args
     * struct's unsigned field.
     */
    unsigned spawn_flags = (unsigned) lcp->ctx.flags;
    (void) process_set_spawn(lcp->ctx.pid, lcp->ctx.start.start_ip,
                             lcp->ctx.start.start_sp, &spawn_flags);
    lcp->ctx.flags = spawn_flags;

    lcp->msg.spawn_done.i.type = _PROC_SPAWN;
    lcp->msg.spawn_done.i.subtype =
        (lcp->ctx.flags & SPAWN_EXEC) ? _PROC_SPAWN_EXEC : _PROC_SPAWN_DONE;
    SETIOV(lcp->ctx.iov + 0, &lcp->msg.spawn_done.i,
           sizeof lcp->msg.spawn_done.i);
    /* ipc-send: roottask-fsio -> roottask-core */
    msg_sendv(ROOTTASK_COID, lcp->ctx.iov, 1, 0, 0);
    _exit(errno); /* not LOADER_EXIT: the handler may have freed lcp */
    return 0;
}
