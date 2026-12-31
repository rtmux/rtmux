/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "externs.h"
#include "path-node.h"
#include "path-object.h"
#include "path.h"
#include "root-process.h"

#include <stdatomic.h>
#include <sys/path-registry.h>

/* Mark flags for quicker searching later */
static void object_set_flags(node_t *nop, path_object_t *obp)
{
    switch (obp->hdr.type) {
    case OBJECT_SERVER:
        if (!(obp->hdr.flags & NAMESPACE_FLAG_DIR)) {
            nop->flags |= NODE_FLAG_NOCHILD;
        }
        break;
    case OBJECT_PROC_SYMLINK:
        nop->flags |= NODE_FLAG_NONSERVER;
        break;
    default:
        nop->flags |= NODE_FLAG_NONSERVER | NODE_FLAG_NOCHILD;
        break;
    }
}

static void node_entry_bump(node_t *nop)
{
    if (++nop->entry_generation == 0)
        nop->entry_generation++;
}

/* Allocate node entry if necessary, then link object to it. The first objects
 * marked BEFORE of AFTER will win out over later objects marked the same way.
 * If no position reqested the object will be before other objects not marked as
 * BEFORE. The child_count field will be incremented on all ancestors to allow
 * the scaning routine to stop early when checking for objects.
 */
static path_object_t *object_attach(pid_t creator_pid,
                                    node_t *nop,
                                    const char *path,
                                    int type,
                                    unsigned flags,
                                    void *data,
                                    const struct path_info *owner,
                                    int *errp)
{
    path_object_t *obp, *p, **pp;
    int admit;

    if (errp)
        *errp = ENOMEM;

    /* Create the node in the pathname space */
    if (!(nop = path_node_lookup(nop, path,
                                 PATH_LOOKUP_ATTACH | PATH_LOOKUP_CREATE, 0))) {
        return 0;
    }

    obp = object_create(type, data, creator_pid);
    if (!obp) {
        path_node_detach(nop);
        return 0;
    }

    CRASHCHECK(obp->hdr.node || obp->hdr.len < sizeof obp->hdr);
    obp->hdr.flags = (uint16_t) flags;

    /* Grab a mutex */
    pthread_mutex_lock(&path_mutex);

    /* One shared memory object to a name: two creators can both have found it
     * absent.
     */
    admit = EOK;
    if (obp->hdr.type == OBJECT_MEM_SHARED) {
        if (owner) {
            obp->mem.pm.uid = owner->uid;
            obp->mem.pm.gid = owner->gid;
            obp->mem.pm.mode = owner->mode;
            obp->mem.pm.creating = 1;
        }
        for (p = nop->object; p; p = p->hdr.next) {
            if (p->hdr.type == OBJECT_MEM_SHARED)
                admit = EEXIST;
        }
    }

    /* One name_attach name to a node as well: two attaches can both have passed
     * path_name_free_stale.
     */
    if (obp->hdr.type == OBJECT_NAME) {
        for (p = nop->object; p; p = p->hdr.next) {
            if (p->hdr.type == OBJECT_NAME)
                admit = EEXIST;
        }
    }
    if (admit == EOK)
        admit = namespace_account_object_admit(creator_pid, obp->hdr.type);
    if (admit != EOK) {
        pthread_mutex_unlock(&path_mutex);
        if (errp)
            *errp = admit;
        path_node_detach(nop);
        object_done(obp);
        return NULL;
    }

    /* Find requested location and link object to node */
    pp = &nop->object;

    if (obp->hdr.type != OBJECT_PROC_SYMLINK) {
        for (; (p = *pp); pp = &p->hdr.next) {
            /* PROC SYMLINKS come before everything */
            if (p->hdr.type == OBJECT_PROC_SYMLINK) {
                continue;
            }

            /* Skip after all object marked BEFORE */
            if (!(p->hdr.flags & NAMESPACE_FLAG_BEFORE)) {
                /* If it wasn't requested to be AFTER link here */
                if (!(obp->hdr.flags & NAMESPACE_FLAG_AFTER)) {
                    break;
                }

                /* Always go before an object marked AFTER */
                if (p->hdr.flags & NAMESPACE_FLAG_AFTER) {
                    break;
                }
            }
        }
    }

    /* Link it to the node */
    obp->hdr.node = nop;
    obp->hdr.next = *pp;
    *pp = obp;
    node_entry_bump(nop);

    /* Set reference count to two - one for the pointer that we're storing in
     * the node, and one for the pointer that the function is returning.
     */
    obp->hdr.refs = 2;

    /* Mark flags for quicker searching later */
    object_set_flags(nop, obp);

    /* Increment child_object count in all ancesters */
    while (nop->parent != nop && (nop = nop->parent)) {
        nop->child_objects++;
    }

    /* Account while the mutex is still held — otherwise a concurrent detach
     * (and its destroy decrement) can overtake this create increment, leaving
     * the destroy as a clamp-at-zero no-op and this create inflating the
     * counter for an object that no longer exists.
     */
    namespace_account_object_create(creator_pid, obp->hdr.type);
    namespace_version_bump();

    /* Free the mutex */
    pthread_mutex_unlock(&path_mutex);

    /* Diagnostic: log every successful attach. Visible at -v (roottask_loglevel
     * >= 1). Type-name table mirrors the enum in
     * servers/roottask/include/path-object.h:21-30. pid is the process that
     * owns the I/O service (roottask itself for the built-in /dev/null /dev/tty
     * /sys/X set; an external pid for serial drivers and other I/O services).
     */
    {
        static const char *const type_names[] = {
            [OBJECT_NONE] = "none",         [OBJECT_SERVER] = "server",
            [OBJECT_NAME] = "name",         [OBJECT_PROC_SYMLINK] = "symlink",
            [OBJECT_MEM_ANON] = "mem-anon", [OBJECT_MEM_SHARED] = "mem-shared",
            [OBJECT_MEM_FD] = "mem-fd",     [OBJECT_MEM_TYPED] = "mem-typed",
        };
        const char *tname =
            (obp->hdr.type < (int) (sizeof(type_names) / sizeof(*type_names)) &&
             type_names[obp->hdr.type])
                ? type_names[obp->hdr.type]
                : "?";
        root_dbg("namespace: attached %s '%s' (pid=%d, flags=0x%x)\n", tname,
                 path ? path : "<null>", (int) creator_pid, flags);
    }

    return obp;
}


path_object_t *path_object_attach(pid_t creator_pid,
                                  node_t *nop,
                                  const char *path,
                                  int type,
                                  unsigned flags,
                                  void *data,
                                  int *errp)
{
    return object_attach(creator_pid, nop, path, type, flags, data, NULL, errp);
}

path_object_t *path_shmem_attach(pid_t creator_pid,
                                 const char *path,
                                 const struct path_info *owner,
                                 int *errp)
{
    return object_attach(creator_pid, 0, path, OBJECT_MEM_SHARED, 0, 0, owner,
                         errp);
}

int path_shmem_join(path_object_t *obp)
{
    int joined = 0;

    pthread_mutex_lock(&path_mutex);
    if (obp->mem.pm.abandoned) {
        joined = -1;
    } else if (obp->mem.pm.creating) {
        obp->mem.pm.creating++;
        joined = 1;
    }
    pthread_mutex_unlock(&path_mutex);
    return joined;
}

static void object_detach_unlock(path_object_t *obp);

void path_shmem_settle(path_object_t *obp, int opened)
{
    pthread_mutex_lock(&path_mutex);
    obp->mem.pm.kept |= opened != 0;
    if (--obp->mem.pm.creating == 0 && !obp->mem.pm.kept) {
        obp->mem.pm.abandoned = 1;
        object_detach_unlock(obp);
        return;
    }
    pthread_mutex_unlock(&path_mutex);
}

/* Take obp off its node's list. Caller holds path_mutex and releases the node
 * link that the object held.
 */
static node_t *object_unlink_node(path_object_t *obp)
{
    path_object_t *p, **pp;
    node_t *nop, *anc;
#ifndef NDEBUG
    bool found = false;
#endif

    nop = obp->hdr.node;
    obp->hdr.node = NULL;

    /* Unset these flags, they will be reset in the loop below */
    nop->flags &= (uint16_t) ~(NODE_FLAG_NONSERVER | NODE_FLAG_NOCHILD);

    /* Scan the objects to remove this one */
    for (pp = &nop->object; (p = *pp); pp = &p->hdr.next) {
        if (p == obp) {
#ifndef NDEBUG
            found = true;
#endif
            node_entry_bump(nop);
            if (!(p = *pp = p->hdr.next)) {
                break;
            }
        }
        /* Mark flags for quicker searching later */
        object_set_flags(nop, p);
    }
#ifndef NDEBUG
    if (!found)
        crash();
#endif

    /* Decrement child_object count on all ancestors */
    anc = nop;
    while (anc->parent != anc && (anc = anc->parent)) {
        CRASHCHECK(anc->child_objects == 0);
        anc->child_objects--;
    }
    return nop;
}

/* This will remove an object from its neighbouring objects, then unlink from
 * the node. The object must be freed by the calling routine after the unlink.
 * An object already taken off its node, as by a rename over one whose creation
 * is still failing, is left alone. Take obp out of the namespace. Called with
 * path_mutex held, which it releases.
 */
static void object_detach_unlock(path_object_t *obp)
{
    node_t *nop;
    pid_t creator;
    int type;

    if (!obp->hdr.node) {
        pthread_mutex_unlock(&path_mutex);
        return;
    }

    creator = obp->hdr.creator;
    type = obp->hdr.type;
    nop = object_unlink_node(obp);

    /* Account before releasing the mutex — pairs with the inside-mutex
     * accounting in path_object_attach so concurrent create/destroy on the same
     * node can't reorder into a phantom counter.
     */
    namespace_account_object_destroy(creator, type);
    namespace_version_bump();

    /* Free the mutex */
    pthread_mutex_unlock(&path_mutex);

    /* Now release the node */
    path_node_detach(nop);

    /* Detach the object */
    path_object_done(obp);
}

void path_object_detach(path_object_t *obp)
{
    /* Grab a mutex */
    pthread_mutex_lock(&path_mutex);
    object_detach_unlock(obp);
}

/* The first sticky NAME or SERVER object under root that pid created, in a
 * depth-first walk of the subtrees that hold objects. Caller holds path_mutex.
 */
static path_object_t *sticky_find(node_t *root, pid_t pid)
{
    node_t *nop = root;

    for (;;) {
        for (path_object_t *obp = nop->object; obp; obp = obp->hdr.next) {
            if ((obp->hdr.type == OBJECT_NAME ||
                 obp->hdr.type == OBJECT_SERVER) &&
                (obp->hdr.flags & NAMESPACE_FLAG_STICKY) &&
                obp->hdr.creator == pid)
                return obp;
        }
        if (nop->child && nop->child_objects) {
            nop = nop->child;
            continue;
        }
        while (nop != root && !nop->sibling)
            nop = nop->parent;
        if (nop == root)
            return NULL;
        nop = nop->sibling;
    }
}

/* Whether the creator of a sticky name is gone or on its way out. The exit sets
 * TERMING (ProcessExitMark) when it begins, which is also when waitpid starts
 * to report it.
 */
bool path_sticky_creator_gone(pid_t pid)
{
    root_proc_info_t qinfo;

    return process_query_info(pid, &qinfo) != EOK ||
           (qinfo.flags & (RTMUX_FLG_PROC_TERMING | RTMUX_FLG_PROC_DESTROYALL |
                           RTMUX_FLG_PROC_ZOMBIE));
}

/* Before a name_attach of path: EEXIST if path holds a NAME object, else EOK. A
 * sticky NAME whose creator has begun to exit does not count, and is taken away
 * here: its exit reaps it too (path_object_reap_sticky), but only after waitpid
 * has reported the exit, so a service restarted at once can get here first.
 */
int path_name_free_stale(const char *path)
{
    node_t *nop = path_node_lookup(0, path, PATH_LOOKUP_ATTACH, 0);

    if (!nop)
        return EOK;
    for (;;) {
        path_object_t *obp, *stale = NULL;
        int held = 0;

        pthread_mutex_lock(&path_mutex);
        for (obp = nop->object; obp; obp = obp->hdr.next) {
            if (obp->hdr.type != OBJECT_NAME)
                continue;
            if ((obp->hdr.flags & NAMESPACE_FLAG_STICKY) &&
                path_sticky_creator_gone(obp->hdr.creator)) {
                stale = obp;
                break;
            }
            held = 1;
        }
        if (!stale) {
            pthread_mutex_unlock(&path_mutex);
            path_node_detach(nop);
            return held ? EEXIST : EOK;
        }
        object_detach_unlock(stale);
    }
}

/* Process exit: take away the sticky names pid created. A sticky link has no
 * connection whose close removes it, and it names the creator's channel, which
 * the exit has destroyed; left behind it would answer opens with a dead
 * endpoint and keep a restarted service from attaching the name again. The walk
 * runs only for a creator the accounting says still holds objects.
 */
void path_object_reap_sticky(pid_t pid)
{
    node_t *root = root_proc(ROOTTASK_PID)->root;
    path_object_t *obp;

    if (pid == ROOTTASK_PID || !namespace_account_object_count(pid))
        return;
    for (;;) {
        pthread_mutex_lock(&path_mutex);
        if (!(obp = sticky_find(root, pid))) {
            pthread_mutex_unlock(&path_mutex);
            return;
        }
        object_detach_unlock(obp);
    }
}


#define SHMEM_PREFIX "dev/shmem/"
#define NAME_PREFIX "dev/name/local/"

/* Whether path starts with prefix and continues with one or more components,
 * none of them empty, "." or "..".
 */
static int path_under(const char *path, const char *prefix, size_t prefix_len)
{
    if (strncmp(path, prefix, prefix_len) != 0)
        return 0;
    for (path += prefix_len;;) {
        size_t len = strcspn(path, "/");

        if (len == 0 || (len == 1 && path[0] == '.') ||
            (len == 2 && path[0] == '.' && path[1] == '.'))
            return 0;
        if (path[len] == '\0')
            return 1;
        path += len + 1;
    }
}

/* Whether path names something under /dev/shmem, with no empty, "." or ".."
 * component.
 */
int path_shmem_name(const char *path)
{
    return path_under(path, SHMEM_PREFIX, sizeof SHMEM_PREFIX - 1);
}

/* Whether path is a name_attach name: under /dev/name/local, with no empty, "."
 * or ".." component.
 */
int path_local_name(const char *path)
{
    return path_under(path, NAME_PREFIX, sizeof NAME_PREFIX - 1);
}

/* Whether the shared memory object may be taken from its name: as unlink, only
 * by its owner or the superuser.
 */
static int shmem_may_remove(const path_object_t *obp,
                            const struct _client_info *info)
{
    return mode_check_access(obp->mem.pm.mode, obp->mem.pm.uid, obp->mem.pm.gid,
                             S_ISUID, info) == EOK;
}

/* The checks and the move of path_shmem_rename, under path_mutex. *replaced is
 * the object the name held before, taken off its node.
 */
static int shmem_move(node_t *src,
                      node_t *dst,
                      int to_dir,
                      const struct _client_info *info,
                      path_object_t **replaced)
{
    path_object_t *obp = src->object, *old = dst->object;
    node_t *anc;

    if (!obp)
        return src->child_objects ? EROFS : ENOENT;
    if (obp->hdr.type != OBJECT_MEM_SHARED || obp->hdr.next)
        return EROFS;
    if (to_dir)
        return ENOTDIR;
    if (src == dst)
        return EOK;
    if (dst->parent->object &&
        dst->parent->object->hdr.type == OBJECT_MEM_SHARED)
        return ENOTDIR;
    if (!dst->parent->object && !dst->parent->child_objects)
        return ENOENT;
    if (old && (old->hdr.type != OBJECT_MEM_SHARED || old->hdr.next))
        return EROFS;
    if (!old && dst->child_objects)
        return EISDIR;
    if ((src->flags | dst->flags) & NODE_FLAG_UNLINKING)
        return EBUSY;
    /* An open that fails takes away what it was creating, wherever it is. */
    if (obp->mem.pm.creating || (old && old->mem.pm.creating))
        return EBUSY;
    if (!shmem_may_remove(obp, info) || (old && !shmem_may_remove(old, info)))
        return EPERM;

    if (old) {
        namespace_account_object_destroy(old->hdr.creator, old->hdr.type);
        (void) object_unlink_node(old);
        *replaced = old;
    }
    (void) object_unlink_node(obp);
    obp->hdr.node = dst;
    obp->hdr.next = NULL;
    dst->object = obp;
    node_entry_bump(dst);
    object_set_flags(dst, obp);
    for (anc = dst; anc->parent != anc && (anc = anc->parent);)
        anc->child_objects++;
    namespace_version_bump();
    return EOK;
}

/* Give the shared memory object named from the name to, replacing any object
 * that holds it, in one step under path_mutex: a lookup finds the old object or
 * the new one. Both names are relative to the root and under /dev/shmem. With
 * to_dir the new name had a trailing slash.
 */
int path_shmem_rename(const char *from,
                      const char *to,
                      int to_dir,
                      const struct _client_info *info)
{
    path_object_t *replaced = NULL;
    node_t *src, *dst;
    int moved, err;

    if (!(src = path_node_lookup(0, from, PATH_LOOKUP_ATTACH, 0)))
        return ENOENT;
    if (!(dst = path_node_lookup(0, to, PATH_LOOKUP_ATTACH | PATH_LOOKUP_CREATE,
                                 0))) {
        path_node_detach(src);
        return ENOMEM;
    }

    pthread_mutex_lock(&path_mutex);
    err = shmem_move(src, dst, to_dir, info, &replaced);
    moved = err == EOK && src != dst;
    pthread_mutex_unlock(&path_mutex);

    /* A moved object takes over the link of the lookup of its new node, and
     * gives up the one it held on the old node.
     */
    path_node_detach(src);
    if (moved)
        path_node_detach(src);
    else
        path_node_detach(dst);
    if (replaced) {
        path_node_detach(dst);
        path_object_done(replaced);
    }
    return err;
}


size_t path_object_pathname(path_object_t *obp, size_t max, char *dest)
{
    int raw_len;

    pthread_mutex_lock(&path_mutex);
    if (obp->hdr.node) {
        raw_len = path_node_fullpath(obp->hdr.node, dest, (int) max);
        if (raw_len < 0) {
            raw_len = 0;
        }
    } else {
        raw_len = 0;
    }
    pthread_mutex_unlock(&path_mutex);
    return (size_t) raw_len;
}


path_object_t *path_object_clone(path_object_t *obp)
{
    atomic_add(&obp->hdr.refs, 1);
    return obp;
}


void path_object_unclone(path_object_t *obp)
{
    atomic_sub(&obp->hdr.refs, 1);
}


/* Drop a reference; the last one frees the object, or retires a mapped file. No
 * other thread can reach an object once its count is 0, so nothing races the
 * free: a name, a handle, an open and the mappings (memref_add) each hold one.
 * A mapped file can still be found by its identity, so its last reference is
 * dropped under the lock of that search (fdmem_release).
 * Return value: whether it was the last.
 */
static bool object_drop(path_object_t *obp)
{
    if (obp->hdr.type == OBJECT_MEM_FD)
        return fdmem_release(obp);
    if (atomic_sub_value(&obp->hdr.refs, 1) != 1)
        return false;
    object_done(obp);
    return true;
}

void path_object_done(path_object_t *obp)
{
    (void) object_drop(obp);
}

#ifdef CONFIG_DEBUG_INJECT
/* path_object_done for an unmap that has let its mapping go. Past a drop that
 * was not the last, others may free the object: a test holds the thread here
 * while they do.
 */
void path_object_unmapped(path_object_t *obp)
{
    pid_t creator = obp->hdr.creator;

    if (!object_drop(obp))
        proc_pgrp_loader_window(PGRP_WINDOW_OBJECT_DROP, creator);
}
#endif


static int dummy_done(path_object_t *o)
{
    return 1;
}

static size_t dummy_name(path_object_t *o, size_t max, char *dst)
{
    if (dst)
        dst[0] = '\0';
    return 0;
}

static int dummy_devctl(ioserv_context_t *ctp,
                        io_devctl_t *msg,
                        path_object_t *obp)
{
    return ENOSYS;
}

extern int server_create(path_object_t *, void *);
extern int server_done(path_object_t *);
extern int symlink_create(path_object_t *, void *);
extern int anmem_create(path_object_t *, void *);
extern int anmem_done(path_object_t *);
extern size_t anmem_name(path_object_t *, size_t, char *);
extern int shmem_create(path_object_t *, void *);
extern int shmem_done(path_object_t *);
extern size_t shmem_name(path_object_t *, size_t, char *);
extern int shmem_devctl(ioserv_context_t *ctp,
                        io_devctl_t *msg,
                        path_object_t *obp);
extern int fdmem_create(path_object_t *, void *);
extern int fdmem_done(path_object_t *);
extern size_t fdmem_name(path_object_t *, size_t, char *);
extern int tymem_create(path_object_t *, void *);
extern int tymem_done(path_object_t *);

struct object_info {
    unsigned len;
    int (*create)(path_object_t *, void *);
    int (*done)(path_object_t *);
    size_t (*name)(path_object_t *, size_t, char *);
    int (*devctl)(ioserv_context_t *ctp, io_devctl_t *msg, path_object_t *obp);
};

static const struct object_info obj_info[] = {
    [OBJECT_SERVER] =
        {
            .len = sizeof(struct server_object),
            .create = server_create,
            .done = server_done,
            .name = dummy_name,
            .devctl = dummy_devctl,
        },
    [OBJECT_NAME] =
        {
            .len = sizeof(struct server_object),
            .create = server_create,
            .done = dummy_done,
            .name = dummy_name,
            .devctl = dummy_devctl,
        },
    [OBJECT_PROC_SYMLINK] =
        {
            .create = symlink_create,
            .done = dummy_done,
            .name = dummy_name,
            .devctl = dummy_devctl,
        },
    [OBJECT_MEM_ANON] =
        {
            .len = sizeof(struct mm_object_anon),
            .create = anmem_create,
            .done = anmem_done,
            .name = anmem_name,
            .devctl = dummy_devctl,
        },
    [OBJECT_MEM_SHARED] =
        {
            .len = sizeof(struct mm_object_shared),
            .create = shmem_create,
            .done = shmem_done,
            .name = shmem_name,
            .devctl = shmem_devctl,
        },
    [OBJECT_MEM_FD] =
        {
            .len = sizeof(struct mm_object_fd),
            .create = fdmem_create,
            .done = fdmem_done,
            .name = fdmem_name,
            .devctl = dummy_devctl,
        },
    [OBJECT_MEM_TYPED] =
        {
            .len = sizeof(struct mm_object_typed),
            .create = tymem_create,
            .done = tymem_done,
            .name = dummy_name,
            .devctl = dummy_devctl,
        },
};


/* Make an object of type.
 *
 * Returns it, or NULL with errno saying why: ENOBUFS when roottask's own heap,
 * a fixed arena (heap.c), had no room for it, so that no memory a process gives
 * back would help; otherwise the error of its type's create, ENOMEM when its
 * backing found no memory.
 */
path_object_t *object_create(int type, void *extra, pid_t creator_pid)
{
    const struct object_info *info;
    unsigned len;
    path_object_t *obp;
    int r;

    info = &obj_info[type];
    len = info->len;
    if (len == 0) {
        int create_len = info->create(NULL, extra);
        if (create_len < 0) {
            errno = EINVAL;
            return NULL;
        }
        len = (unsigned) create_len;
        if (len > PATH_MAX_OBJECT_LEN) {
            /* too big to fit into hdr.len. We can simply return because nothing
             * was alloced since we passed NULL for obp
             */
            errno = EINVAL;
            return NULL;
        }
    }
    obp = _scalloc(len);
    if (obp) {
        obp->hdr.type = (uint8_t) type;
        CRASHCHECK(len > PATH_MAX_OBJECT_LEN);
        obp->hdr.len = (uint8_t) len;
        obp->hdr.creator = creator_pid;

        r = info->create(obp, extra);
        if (r != EOK) {
            _sfree(obp, obp->hdr.len);
            obp = NULL;
            errno = r > 0 ? r : EINVAL;
        }
    } else {
        errno = ENOBUFS;
    }
    return obp;
}

#define OBJECT_DONE_INPROGRESS 0x80000000

#ifdef CONFIG_DEBUG_INJECT
/* Freed objects are marked and kept allocated for the next OBJECT_QUARANTINE
 * frees, so that a use after the free reads the mark, not reused memory
 * (path_open checks the type of the object it works on).
 */
#define OBJECT_QUARANTINE 32

static void object_quarantine(path_object_t *obp)
{
    static path_object_t *_Atomic held[OBJECT_QUARANTINE];
    static atomic_uint next;
    unsigned i = atomic_fetch_add(&next, 1) % OBJECT_QUARANTINE;

    obp->hdr.type = OBJECT_POISONED;
    free(atomic_exchange(&held[i], obp));
}
#endif

int object_done(path_object_t *obp)
{
    int r = 0;

#ifdef CONFIG_DEBUG_INJECT
    /* Released again after its free (object_quarantine). */
    CRASHCHECK(obp->hdr.type == OBJECT_POISONED);
#endif
    if (obp->hdr.refs == 0) {
        atomic_or(&obp->hdr.refs, OBJECT_DONE_INPROGRESS);
        r = obj_info[obp->hdr.type].done(obp);
        atomic_clr(&obp->hdr.refs, OBJECT_DONE_INPROGRESS);
        if (r) {
#ifdef CONFIG_DEBUG_INJECT
            object_quarantine(obp);
#else
            free(obp);
#endif
        }
    }
    return r;
}


size_t object_name(path_object_t *obp, size_t max, char *name)
{
    return obj_info[obp->hdr.type].name(obp, max, name);
}


int object_devctl(ioserv_context_t *ctp, io_devctl_t *msg, path_object_t *obp)
{
    return obj_info[obp->hdr.type].devctl(ctp, msg, obp);
}
