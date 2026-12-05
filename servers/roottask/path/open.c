/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "externs.h"
#include <fcntl.h>
#include <dirent.h>
#include <devctl/common.h>
#include "path-node.h"
#include "path-object.h"
#include "path.h"
#include <sys/path-registry.h>

struct open_entry {
    struct open_entry *next;
    struct open_entry **prev;
    node_t *node;
    uint64_t entry_generation;
    int rcvid;
    int check_generation;
    int deferred; /* parked behind another op on the node (IOSERV_NOREPLY) */
    int unlink;   /* an unlink: owns NODE_FLAG_UNLINKING while pending */
    ioserv_context_t *ctp; /* context of the request this entry stands for */
    /* The object the open works on, referenced from the time it was chosen
     * under path_mutex until the reply is sent (the reply can point into it, as
     * a symlink's does): a detach can come at any point once the mutex is
     * released, and would otherwise free it under the open.
     */
    path_object_t *held;
};

static soul_t open_souls INITSOUL(-1, struct open_entry, 2, 8, ~0);
static struct open_entry *pending_opens;


struct node_ocb {
    struct node_entry *node;
    off_t offset;

    /* What the open found on the node, for node_stat: the object can be
     * unlinked, or replaced, while the descriptor stays open.
     */
    int object_type; /* OBJECT_* of the node's first object, or OBJECT_NONE */
    bool is_dir;
    off_t symlink_size;
};

int devmem_check_perm(ioserv_context_t *ctp,
                      mode_t mode,
                      uid_t uid,
                      gid_t gid,
                      mode_t check);

static int node_read(ioserv_context_t *ctp, io_read_t *msg, void *vocb)
{
    struct node_entry *node;
    unsigned size;
    struct dirent *d;
    struct node_ocb *ocb = vocb;
    unsigned nbytes;
    off_t skip;

    /* Our NAME objects always return 0 bytes like a dev null. The type is the
     * one the open found: the object itself can be unlinked, and freed, while
     * the descriptor stays open.
     */
    if (ocb->object_type == OBJECT_NAME) {
        _IO_SET_READ_NBYTES(ctp, 0);
        return IOSERV_PTR(ctp, NULL, 0);
    }

    /* Lock access to the node so that it's children don't get deleted as we're
     * walking the list.
     */
    path_node_access(ocb->node);

    /* Need to be able to handle a seek here too ... */
    if (!(node = ocb->node->child)) {
        path_node_complete(ocb->node);
        return EBADF;
    }
    skip = ocb->offset;

    size = min_uint((unsigned) msg->i.nbytes, ctp->msg_max_size);
    d = (struct dirent *) (void *) msg;
    nbytes = offsetof(struct dirent, d_name) + 1;

    /* If we are in a valid proc maintained directory, we want to make sure that
     * we don't actually display any of the hidden entries used for cwd
     * operations. -- also in the open code
     */
    while (nbytes < size && node && node != (struct node_entry *) -1) {
        if (node->child_objects || node->object) {
            if (skip <= 0) {
                size_t nmlen = strlen(node->name);
                if ((nbytes + nmlen) >= size) {
                    break;
                }
                memset(d, 0, sizeof(struct dirent));
                d->d_namelen = (uint16_t) nmlen;
                d->d_reclen = (uint16_t) ((offsetof(struct dirent, d_name) +
                                           nmlen + 1 + 7) &
                                          ~(size_t) 7);
                memcpy(d->d_name, node->name,
                       nmlen + 1); /* '\0' guaranteed to be copied */
                d->d_ino = (ino_t) node;
                nbytes += d->d_reclen;
                d = (struct dirent *) ((char *) d + d->d_reclen);
                ocb->offset++;
            }
            skip--;
        }
        node = node->sibling;
    }

    path_node_complete(ocb->node);

    nbytes -= (int) (offsetof(struct dirent, d_name) + 1);

    _IO_SET_READ_NBYTES(ctp, nbytes);
    return IOSERV_PTR(ctp, msg, nbytes);
}

static int node_lseek(ioserv_context_t *ctp, io_lseek_t *msg, void *vocb)
{
    struct node_ocb *ocb = vocb;

    /* The only seek offset we support is to reset the file to 0 */
    if (msg->i.whence != SEEK_SET || msg->i.offset != 0) {
        return ENOSYS;
    }

    ocb->offset = 0;
    if (msg->i.combine_len & _IO_COMBINE_FLAG) {
        return EOK;
    }

    msg->o = (uint64_t) ocb->offset;
    return IOSERV_PTR(ctp, &msg->o, sizeof msg->o);
}


static int node_close_ocb(ioserv_context_t *ctp, void *reserved, void *vocb)
{
    struct node_ocb *ocb = vocb;

    path_node_detach(ocb->node);
    _sfree(ocb, sizeof *ocb);
    return EOK;
}

static int node_devctl(ioserv_context_t *ctp, io_devctl_t *msg, void *vocb)
{
    union {
        int oflag;
        int mountflag;
    } *data = (void *) (msg + 1);
    unsigned nbytes = 0;

    switch ((unsigned) msg->i.devctl_cmd) {
    case DEVCTL_GET_FLAGS:
        data->oflag = O_RDONLY;
        nbytes = sizeof data->oflag;
        break;

    case DEVCTL_SET_FLAGS:
        break;

    case DEVCTL_GET_MOUNT_FLAGS: {
        data->mountflag = 0;
        nbytes = sizeof data->mountflag;
        break;
    }

    default:
        return IOSERV_DEFAULT;
    }

    if (nbytes) {
        msg->o.ret_val = 0;
        return IOSERV_PTR(ctp, &msg->o, sizeof msg->o + nbytes);
    }
    return EOK;
}

#ifdef CONFIG_DEBUG_INJECT
/* A node named <tag>MS holds a request on it for MS milliseconds, so a test can
 * have a second operation arrive while the first is in a window that is
 * otherwise a matter of luck: rtmux-open-stall-MS holds each open once it is
 * registered, rtmux-stat-stall-MS each stat of an opened node,
 * rtmux-create-stall-MS a creator that found no shared memory object of the
 * name, rtmux-create-held-MS one that has attached its object. Only a
 * CONFIG_DEBUG_INJECT image has this.
 */
static int debug_hold(const char *name, const char *tag)
{
    size_t len = strlen(tag);
    unsigned long ms;

    if (strncmp(name, tag, len) != 0)
        return 0;
    ms = strtoul(name + len, NULL, 10);
    if (ms > 5000)
        ms = 5000;
    (void) nanosleep(
        &(struct timespec) {.tv_nsec = (long) (ms % 1000) * 1000000L,
                            .tv_sec = (time_t) (ms / 1000)},
        NULL);
    return 1;
}

static void debug_stall(const node_t *nop, const char *tag)
{
    (void) debug_hold(nop->name, tag);
}

int path_debug_hold(const char *path, const char *tag)
{
    const char *slash = strrchr(path, '/');

    return debug_hold(slash ? slash + 1 : path, tag);
}

/* A node named <tag>* fails each such request on it with err, so a test can
 * have a combined message fail after its open bound an OCB: rtmux-stat-fail-*
 * fails each stat of an opened node with EIO.
 */
static int debug_fail(const node_t *nop, const char *tag, int err, int ret)
{
    return strncmp(nop->name, tag, strlen(tag)) == 0 ? err : ret;
}
#else
int path_debug_hold(const char *path, const char *tag)
{
    (void) path;
    (void) tag;
    return 0;
}

#define debug_stall(nop, tag) ((void) 0)
#define debug_fail(nop, tag, err, ret) (ret)
#endif

static int node_stat(ioserv_context_t *ctp, io_stat_t *msg, void *vocb)
{
    struct node_ocb *ocb = vocb;
    int ret = EOK;

    memset(&msg->o, 0x00, sizeof msg->o);
    msg->o.st_ino = INODE_XOR(ocb->node);
    msg->o.st_ctime = msg->o.st_mtime = msg->o.st_atime = time(0);
    msg->o.st_dev = (ctp->info.srcnd << RTMUX_NODE_BITS) | path_devno;
    msg->o.st_rdev = 0;

    debug_stall(ocb->node, "rtmux-stat-stall-");

    /* The file is what the open found, as for any open descriptor: an unlink of
     * the node (or of its entries) is not held back once the open is complete,
     * and can come before this stat (a combined one too) or while the
     * descriptor is open.
     */
    if (ocb->is_dir) {
        msg->o.st_nlink = 2;
        msg->o.st_mode = S_IFDIR | 0555;
    } else if (ocb->object_type == OBJECT_PROC_SYMLINK) {
        msg->o.st_size = ocb->symlink_size;
        msg->o.st_nlink = 1;
        msg->o.st_mode = S_IFLNK | 0777;
    } else if (ocb->object_type == OBJECT_NAME) {
        msg->o.st_nlink = 1;
        msg->o.st_mode = S_IFNAM | 0666;
    } else {
        ret = ENOSYS;
    }
    ret = debug_fail(ocb->node, "rtmux-stat-fail-", EIO, ret);
    return ret == EOK ? IOSERV_PTR(ctp, &msg->o, sizeof msg->o) : ret;
}

static const ioserv_ops_t node_funcs = {
    .nfuncs = IOSERV_IO_NFUNCS,
    .read = node_read,
    .close_ocb = node_close_ocb,
    .stat = node_stat,
    .devctl = node_devctl,
    .lseek = node_lseek,
};


/* Operations parked behind a finished one wait on the finished operation's
 * context, in ctp->post, until its handler has sent the reply: a connect that
 * carries combined messages (a stat, then a close) runs them after the open
 * returns, so restarting a parked operation from the open ran it between the
 * open and its combined messages. A finished open's own entry waits there too
 * while it holds its object, which is released once the reply is out. Only the
 * thread that owns the context touches the list, and it needs no allocation, so
 * nothing can fail between taking an entry off pending_opens and its restart. A
 * restarted operation can park others in turn; the loop drains those too.
 */
void path_open_resume(ioserv_context_t *ctp)
{
    struct open_entry *todo;

    while ((todo = ctp->post)) {
        bool tried = false, reserved = false;

        ctp->post = NULL;
        while (todo) {
            struct open_entry *next = todo->next;

            if (todo->held) {
                path_object_done(todo->held);
            } else {
                /* The pool reservation is a latency aid, not a requirement: on
                 * failure (low memory) the parked operations are restarted all
                 * the same. Without one, unrelated operations may wait for this
                 * thread if no other is free.
                 */
                if (!tried) {
                    tried = true;
                    reserved = proc_thread_pool_reserve() == 0;
                }
                errno = 0;
                if (ioserv_msg_again(ctp, todo->rcvid) == -1)
                    msg_error(todo->rcvid, errno ? errno : EIO);
            }
            proc_object_free(&open_souls, todo);
            todo = next;
        }
        if (reserved)
            proc_thread_pool_reserve_done();
    }
}

static int complete_open(struct open_entry *oep, int ret)
{
    node_t *nop;
    struct open_entry *chk;
    struct open_entry *next;

    nop = oep->node;
    path_node_access(nop);
    LINK2_REM(oep);
    if (nop->flags & NODE_FLAG_DEFERRED) {
        /* Find all the deferred operations for this node. */
        chk = pending_opens;
        while (chk) {
            next = chk->next;

            /* Restart only the operations that were parked behind another op on
             * this node. An entry that is not deferred belongs to an operation
             * still running on another roottask thread: it owns its entry and
             * will complete it itself. Stealing it here replayed the request a
             * second time and freed the entry under its owner, whose later
             * LINK2_REM then corrupted pending_opens and dropped the parked
             * operations, so their clients waited in MsgSend forever.
             */
            if (chk->node == nop && chk->deferred) {
                LINK2_REM(chk);
                chk->next = oep->ctp->post;
                oep->ctp->post = chk;
            }
            chk = next;
        }
        nop->flags &= (uint16_t) ~NODE_FLAG_DEFERRED;
    }

    /* Only the unlink clears its flag, and in the same hold of path_mutex that
     * removes its entry: a second unlink starting between the two would have
     * its flag cleared under it, and an open would then pass the check while
     * that unlink detaches the node.
     */
    if (oep->unlink)
        nop->flags &= (uint16_t) ~NODE_FLAG_UNLINKING;
    if (oep->held && oep->held->hdr.type == OBJECT_PROC_SYMLINK) {
        /* The symlink reply points into the object: keep it to the reply. */
        oep->next = oep->ctp->post;
        oep->ctp->post = oep;
        oep = NULL;
    }
    path_node_complete(nop);
    path_node_detach(nop);
    if (oep) {
        if (oep->held)
            path_object_done(oep->held);
        proc_object_free(&open_souls, oep);
    }
    return ret;
}

static int open_entry_stale(struct open_entry *oep)
{
    int stale;

    if (!oep->check_generation)
        return 0;

    path_node_access(oep->node);
    stale = oep->node->entry_generation != oep->entry_generation;
    path_node_complete(oep->node);
    return stale;
}


static int reply_redirect(ioserv_context_t *ctp,
                          io_open_t *msg,
                          path_object_t *obp)
{
    unsigned eflag;
    struct _io_connect_link_reply *linkp = (void *) msg;
    struct _server_info *info = (void *) (linkp + 1);

    _IO_SET_CONNECT_RET(ctp, _IO_CONNECT_RET_MSG);
    eflag = msg->connect.eflag;

    memset(linkp, 0x00, sizeof *linkp);
    memset(info, 0x00, sizeof *info);

    linkp->eflag = (uint8_t) eflag;
    linkp->path_len =
        0; /* This is key, no message stream comes after the info! */

    /* All we need for the new fd is the nd/pid/chid trio */
    info->nd = obp->server.nd;
    info->pid = obp->server.pid;
    info->chid = obp->server.chid;

    return IOSERV_PTR(ctp, msg, sizeof *linkp + sizeof *info);
}


enum { PATH_SERVICE_OPEN, PATH_SERVICE_CREAT, PATH_SERVICE_LS };
static int service_error(io_open_t *msg, int action)
{
    if (action != PATH_SERVICE_OPEN) {
        switch (msg->connect.file_type) {
        case _FTYPE_ANY:
            break;
        case _FTYPE_FILE:
        case _FTYPE_SHMEM:
        case _FTYPE_NAME:
            break;
        case _FTYPE_SOCKET:
            if (action != PATH_SERVICE_CREAT)
                return (ENOSYS);
            break;
        default:
            return (ENOSYS);
        }
    } else if (msg->connect.file_type != _FTYPE_ANY) {
        return (ENOSYS);
    }
    return (ENOENT);
}

/* The second connect of a rename: give the object named old the name in the
 * connect path. Only shared memory objects move.
 */
static int rename_shmem(ioserv_context_t *ctp, io_open_t *msg, const char *old)
{
    struct _client_info info;
    int err;

    if (!path_shmem_name(old))
        return EROFS;
    if (!path_shmem_name(msg->connect.path))
        return EXDEV;
    err = ioserv_client_info(ctp, &info, NGROUPS_MAX);
    if (err != EOK)
        return err;
    return path_shmem_rename(old, msg->connect.path,
                             (msg->connect.eflag & _IO_CONNECT_EFLAG_DIR) != 0,
                             &info);
}

#define SHMEM_CREATE_TRIES 8

int path_open(ioserv_context_t *ctp, io_open_t *msg, void *handle, void *extra)
{
    node_t *nop;
    struct node_ocb *ocb;
    const char *result;
    unsigned long long namespace_version;
    int retry, collisions;
    int vanished;

    if (msg->connect.path_len + sizeof(*msg) >= ctp->msg_max_size) {
        return ENAMETOOLONG;
    }
    if (msg->connect.subtype == _IO_CONNECT_RENAME && extra)
        return rename_shmem(ctp, msg, extra);
    switch (msg->connect.subtype) {
    case _IO_CONNECT_READLINK:
        namespace_stats_roundtrip(NAMESPACE_RT_READLINK);
        break;
    case _IO_CONNECT_UNLINK:
        namespace_stats_roundtrip(NAMESPACE_RT_UNLINK);
        break;
    default:
        namespace_stats_roundtrip(NAMESPACE_RT_OPEN);
        break;
    }

    retry = 0;
    collisions = 0;
    vanished = 0;
again:
    namespace_version = namespace_version_read();
    nop = path_node_lookup(
        0, msg->connect.path,

        /* Break out if we hit non-server object, attach to the node to prevent
         * it's deletion and avoid returning empty nodes (for links, we could
         * probably remove this)
         */
        PATH_LOOKUP_NOSERVER | PATH_LOOKUP_ATTACH | PATH_LOOKUP_NOEMPTIES |
            PATH_LOOKUP_STATS |

            /* When looking up links, ignore the autocreated entries, this isn't
             * perfect, but it avoids the obvious case when we have overlaid two
             * links. It would be better to be able to specify one specific node
             * to lookup as an alternative. Add to the TODO list.
             */
            ((ctp->id == link_root_id) ? PATH_LOOKUP_NOAUTO : 0),
        &result);

    if (nop) {
        path_object_t *o;
        struct open_entry *oep;
        struct open_entry *chk;
        struct node_ocb found = {0};

        if (namespace_version_read() != namespace_version) {
            path_node_detach(nop);
            if (retry++ == 0)
                goto again;
            return ESTALE;
        }

        oep = proc_object_alloc(&open_souls);
        if (!oep) {
            path_node_detach(nop);
            return EAGAIN;
        }
        if (msg->connect.subtype != _IO_CONNECT_UNLINK)
            debug_stall(nop, "rtmux-found-stall-");
        path_node_access(nop);
        o = nop->object;

        /* What node_stat reports if this open binds a node OCB: a node with no
         * object is a directory (one with no entries is refused below), one
         * with an object is while it has entries, unless it is a symlink. An
         * object detached after this point bumps the entry generation, which
         * the stale check before the bind catches.
         */
        found.object_type = o ? o->hdr.type : OBJECT_NONE;
        if (found.object_type == OBJECT_PROC_SYMLINK)
            found.symlink_size = o->symlink.len - 1;
        found.is_dir = found.object_type == OBJECT_NONE ||
                       (found.object_type != OBJECT_PROC_SYMLINK && nop->child);
        LINK2_BEG(pending_opens, oep, struct open_entry);
        oep->node = nop;
        oep->entry_generation = nop->entry_generation;
        oep->rcvid = ctp->rcvid;
        oep->ctp = ctp;
        oep->held = NULL;
        oep->deferred = 0;
        oep->unlink = (msg->connect.subtype == _IO_CONNECT_UNLINK);
        oep->check_generation = (msg->connect.subtype != _IO_CONNECT_UNLINK);
        if (msg->connect.subtype == _IO_CONNECT_UNLINK) {
            nop->flags |= NODE_FLAG_UNLINKING;
        }
        if (nop->flags & NODE_FLAG_UNLINKING) {
            for (chk = pending_opens->next; chk; chk = chk->next) {
                if (chk->node == nop) {
                    /* Somebody (maybe us) is attempting to unlink this node
                     * while somebody else is trying to do something with it -
                     * defer this operation until things are settled.
                     */
                    nop->flags |= NODE_FLAG_DEFERRED;
                    oep->deferred = 1;
                    path_node_complete(nop);
                    path_node_detach(nop);
                    return IOSERV_NOREPLY;
                }
            }
        }

        /* Only look for server/symlink entries (ie non-server) */
        if (ctp->id == link_root_id) {
            if (o && o->hdr.type != OBJECT_PROC_SYMLINK) {
                path_node_complete(nop);
                return complete_open(oep, ENOENT);
            }
        } else {
            /* Only look for non-link entries here */
            while (o && (o->hdr.type == OBJECT_PROC_SYMLINK)) {
                o = o->hdr.next;
            }

            /* If we don't have an object but we still have path then drop out
             * right away since code later on doesn't handle this situation
             */
            if (!o && result[0] != '\0') {
                path_node_complete(nop);
                return complete_open(oep,
                                     service_error(msg, PATH_SERVICE_OPEN));
            }
        }
        if (o)
            oep->held = path_object_clone(o);
        path_node_complete(nop);
        if (msg->connect.subtype != _IO_CONNECT_UNLINK)
            debug_stall(nop, "rtmux-open-stall-");
#ifdef CONFIG_DEBUG_INJECT
        /* A guard for the hold above: object_done marks what it frees in this
         * image, so an object freed under the open shows here instead of being
         * used (ns_open_detach).
         */
        if (o && o->hdr.type == OBJECT_POISONED) {
            root_log("path_open: object %p freed under the open of %s\n",
                     (void *) o, nop->name);
            oep->held = NULL; /* not released again: leaked, poisoned */
            return complete_open(oep, EFAULT);
        }
#endif

        if (o) {
            switch (o->hdr.type) {
            case OBJECT_PROC_SYMLINK:
                if (result[0] == '\0') {
                    if (msg->connect.subtype == _IO_CONNECT_READLINK) {
                        return complete_open(
                            oep, reply_symlink(ctp, 0, &msg->link_reply,
                                               &o->symlink, 0, 0));
                    }
                    if (S_ISLNK(msg->connect.mode) &&
                        !(msg->connect.eflag & _IO_CONNECT_EFLAG_DIR)) {
                        break;
                    }
                }
                return complete_open(
                    oep,
                    reply_symlink(ctp, msg->connect.eflag, &msg->link_reply,
                                  &o->symlink, msg->connect.path, result));

            case OBJECT_MEM_SHARED:
                if ((msg->connect.eflag & _IO_CONNECT_EFLAG_DIR) ||
                    result[0] != '\0') {
                    return complete_open(oep, ENOTDIR);
                }

                if ((msg->connect.subtype != _IO_CONNECT_OPEN) &&
                    (msg->connect.subtype != _IO_CONNECT_COMBINE) &&
                    (msg->connect.subtype != _IO_CONNECT_COMBINE_CLOSE)) {
                    break;
                }

                {
                    /* Only an open that would have made the object itself has a
                     * say in whether it stays. To any other, a creator that
                     * fails is one that unlinked. An exclusive one is refused,
                     * but if the object is abandoned meanwhile the name is free
                     * to make.
                     */
                    int joined = (msg->connect.ioflag & O_CREAT)
                                     ? path_shmem_join(o)
                                     : 0;
                    int status;

                    if (joined < 0) {
                        /* Every open of it failed while this one was on its
                         * way: look the name up again.
                         */
                        (void) complete_open(oep, ENOENT);
                        vanished = 1;
                        if (collisions++ == SHMEM_CREATE_TRIES)
                            return EAGAIN;
                        retry = 0;
                        goto again;
                    }
                    if ((msg->connect.ioflag & (O_CREAT | O_EXCL)) ==
                        (O_CREAT | O_EXCL)) {
                        if (joined)
                            path_shmem_settle(o, 0);
                        return complete_open(oep, EEXIST);
                    }
                    status = mem_open(ctp, msg, o, extra);
                    if (joined)
                        path_shmem_settle(o, status == EOK);
                    return complete_open(oep, status);
                }

            case OBJECT_NAME:
                if (result[0] == '\0' &&
                    msg->connect.file_type == _FTYPE_NAME) {
                    if (open_entry_stale(oep))
                        return complete_open(oep, ESTALE);
                    return complete_open(oep, reply_redirect(ctp, msg, o));
                }
                if (result[0] == '\0') {
                    break;
                }
                return complete_open(oep, ENOENT);

            case OBJECT_SERVER:
                /* The endpoint itself is not a symlink: a readlink landing on
                 * it with no path left is EINVAL, children or not. Check before
                 * the child shortcut so a mount-root readlink doesn't fall
                 * through to service_error()/ENOSYS. A readlink with path
                 * remaining still forwards, so in-filesystem symlinks resolve.
                 */
                if (result[0] == '\0') {
                    if (msg->connect.subtype == _IO_CONNECT_READLINK)
                        return complete_open(oep, EINVAL);
                    if (nop->child)
                        break;
                }
                return complete_open(oep,
                                     service_error(msg, PATH_SERVICE_OPEN));

            default:
                return complete_open(oep, ENOENT);
            }
        }
        switch (msg->connect.subtype) {
        case _IO_CONNECT_READLINK:
            /* No terminal object, but the path node itself exists: a directory
             * node (one with children) is not a symbolic link, so readlink of
             * it is EINVAL per POSIX rather than ENOSYS.
             */
            return complete_open(oep, nop->child ? EINVAL : ENOSYS);

        case _IO_CONNECT_RENAME:
            /* This asks whether the old name is here. Of what the namespace
             * itself holds, only shared memory objects can be renamed.
             */
            return complete_open(oep, o && o->hdr.type == OBJECT_MEM_SHARED &&
                                              path_shmem_name(msg->connect.path)
                                          ? EOK
                                          : EROFS);

        case _IO_CONNECT_UNLINK:
            if (!o) {
                return complete_open(oep, nop->child ? ENOTEMPTY : ENOENT);
            }
            switch (o->hdr.type) {
            case OBJECT_NAME:
            case OBJECT_SERVER:
                if (msg->connect.eflag & _IO_CONNECT_EFLAG_DIR) {
                    return complete_open(
                        oep, (o->server.hdr.flags & NAMESPACE_FLAG_DIR)
                                 ? ENOSYS
                                 : ENOTDIR);
                }
                if (!(o->server.hdr.flags & NAMESPACE_FLAG_STICKY)) {
                    return complete_open(
                        oep, (o->server.hdr.flags & NAMESPACE_FLAG_DIR)
                                 ? EBUSY
                                 : ENOSYS);
                }
                path_object_detach(o);
                return complete_open(oep, EOK);

            case OBJECT_PROC_SYMLINK:
                if (!proc_isaccess(0, &ctp->info)) {
                    return complete_open(oep, EPERM);
                }
                path_object_detach(o);
                return complete_open(oep, EOK);
            case OBJECT_MEM_SHARED:
                /* @@@ We should really have an object callout for this */
                if (o->mem.pm.mode &&
                    devmem_check_perm(ctp, o->mem.pm.mode, o->mem.pm.uid,
                                      o->mem.pm.gid, S_ISUID)) {
                    return complete_open(oep, EPERM);
                }
                path_object_detach(o);
                return complete_open(oep, EOK);
            default:
                break;
            }
            return complete_open(oep, ENOSYS);

        default:
            break;
        }

        /* We don't want to show proc's hidden entries, so if that is all the
         * object that there is then don't allow opening. Also if we have a
         * longer path, we should exit out now since a long path should have
         * matched some sort of object.
         */
        if (!o && nop->child_objects == 0) {
            if (open_entry_stale(oep))
                return complete_open(oep, ESTALE);

            /* The object the lookup found may have left before it was read, by
             * an unlink or a failed creation: an open that may make one looks
             * again.
             */
            if ((msg->connect.ioflag & O_CREAT) &&
                namespace_version_read() != namespace_version &&
                collisions++ < SHMEM_CREATE_TRIES) {
                (void) complete_open(oep, ENOENT);
                vanished = 1;
                retry = 0;
                goto again;
            }
            return complete_open(oep, ENOENT);
        }
        if (service_error(msg, PATH_SERVICE_LS) == ENOSYS) {
            return complete_open(oep, ENOSYS);
        }

        /* A namespace directory node has no writable form: it is bound here for
         * listing (node_funcs carries no write op), so any write intent -- a
         * write access mode or O_TRUNC (write intent even under O_RDONLY) --
         * must fail EISDIR, matching the devmem and cpiofs directory handling,
         * rather than hand back a directory handle that cannot be written.
         */
        if (msg->connect.ioflag & (_IO_FLAG_WR | O_TRUNC)) {
            return complete_open(oep, EISDIR);
        }

        if (!(ocb = _scalloc(sizeof *ocb))) {
            return complete_open(oep, ENOMEM);
        }
        if (open_entry_stale(oep)) {
            _sfree(ocb, sizeof *ocb);
            return complete_open(oep, ESTALE);
        }
        *ocb = found;
        ocb->node = path_node_clone(nop);
        if (ioserv_open_bind(ctp, ocb, &node_funcs) == -1) {
            int err = errno;

            path_node_detach(ocb->node);
            _sfree(ocb, sizeof *ocb);
            return complete_open(oep, err);
        }
        return complete_open(oep, EOK);
    }
    /* !nop at this point */

    if (namespace_version_read() != namespace_version) {
        if (retry++ == 0)
            goto again;
        return ESTALE;
    }

    if (!(msg->connect.ioflag & O_CREAT)) {
        return service_error(msg, PATH_SERVICE_CREAT);
    }

    /* An open sent to an object that has left names no type to make one with:
     * under /dev/shmem it makes what open() makes of a new name.
     */
    if (vanished && msg->connect.file_type == _FTYPE_ANY &&
        !(msg->connect.eflag & _IO_CONNECT_EFLAG_DIR) &&
        path_shmem_name(msg->connect.path))
        msg->connect.file_type = _FTYPE_FILE;

    switch (msg->connect.file_type) {
    case _FTYPE_FILE:
    case _FTYPE_SHMEM: {
        path_object_t *obp;
        int status;
        int attach_err;
        struct path_info owner = {0};

        (void) path_debug_hold(msg->connect.path, "rtmux-create-stall-");
        if ((status = mem_new_owner(ctp, msg, &owner)) != EOK)
            return status;
        if (!(obp = path_shmem_attach(ctp->info.pid, msg->connect.path, &owner,
                                      &attach_err))) {
            /* Another creator got there first: open what it made, unless the
             * name had to be new.
             */
            if (attach_err == EEXIST && !(msg->connect.ioflag & O_EXCL)) {
                if (collisions++ == SHMEM_CREATE_TRIES)
                    return EAGAIN;
                retry = 0;
                goto again;
            }
            return attach_err;
        }
        (void) path_debug_hold(msg->connect.path, "rtmux-create-held-");
        status = mem_open_made(ctp, msg, obp);
        path_shmem_settle(obp, status == EOK);
        path_object_done(obp);
        return status;
    }

    case _FTYPE_TYMEM:
        return tymem_open(ctp, msg, NULL, extra);

    default:
        break;
    }
    return service_error(msg, PATH_SERVICE_OPEN);
}

int path_unlink(ioserv_context_t *ctp,
                io_unlink_t *msg,
                void *handle,
                void *extra)
{
    return path_open(ctp, (io_open_t *) msg, handle, extra);
}

int path_rename(ioserv_context_t *ctp,
                io_rename_t *msg,
                void *handle,
                const char *old)
{
    return path_open(ctp, (io_open_t *) msg, handle, (void *) old);
}

int path_readlink(ioserv_context_t *ctp,
                  io_readlink_t *msg,
                  void *handle,
                  void *extra)
{
    return path_open(ctp, (io_open_t *) msg, handle, extra);
}
