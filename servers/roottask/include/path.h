/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef PATH_H
#define PATH_H

#include <path-object.h>

struct object_funcs;

/* path/init.c */
void path_init(void);
int roottask_namespace_link(const char *path,
                            uint32_t nd,
                            pid_t pid,
                            int chid,
                            unsigned handle,
                            enum _file_type file_type,
                            unsigned flags);

/* path/link.c */
extern const struct object_funcs server_funcs;
struct symlink_object;
int reply_symlink(ioserv_context_t *ctp,
                  unsigned eflag,
                  struct _io_connect_link_reply *link,
                  struct symlink_object *symlink,
                  const char *path,
                  const char *tail);
int reply_symlink_text(ioserv_context_t *ctp,
                       unsigned eflag,
                       struct _io_connect_link_reply *link,
                       const char *target,
                       size_t len,
                       const char *path,
                       const char *tail);
int path_link(ioserv_context_t *ctp,
              io_link_t *msg,
              void *handle,
              io_link_extra_t *extra);
int path_node_fullpath(node_t *node, char *path, int pathmax);

/* path/open.c */
int path_open(ioserv_context_t *ctp, io_open_t *msg, void *handle, void *extra);
void path_open_resume(ioserv_context_t *ctp);
int path_unlink(ioserv_context_t *ctp,
                io_unlink_t *msg,
                void *handle,
                void *extra);
int path_rename(ioserv_context_t *ctp,
                io_rename_t *msg,
                void *handle,
                const char *old);
int path_readlink(ioserv_context_t *ctp,
                  io_readlink_t *msg,
                  void *handle,
                  void *extra);

struct node_entry *path_resolve_path(struct node_entry *node,
                                     struct _io_connect *connect,
                                     char *path,
                                     struct node_entry *root,
                                     unsigned extra_lookup_flags);
int path_resolve_servers(ioserv_context_t *ctp,
                         struct node_entry *node,
                         struct _io_connect *connect,
                         const char *path,
                         struct node_entry *root);

/* path/stats.c */
enum namespace_roundtrip_op {
    NAMESPACE_RT_OPEN = 0,
    NAMESPACE_RT_READLINK,
    NAMESPACE_RT_UNLINK,
    NAMESPACE_RT_CHDIR,
    NAMESPACE_RT_CHROOT,
    NAMESPACE_RT_RESOLVE,
    NAMESPACE_RT_ROOT_RESOLVE,
    NAMESPACE_RT_NOPS
};

void namespace_stats_roundtrip(enum namespace_roundtrip_op op);
void namespace_stats_lookup(int uncacheable);
void namespace_version_bump(void);
unsigned long long namespace_version_read(void);
size_t namespace_stats_snapshot(char *buf, size_t cap);

/* sync.c */
#define SYNC_MAX_TARGETS 16
#define SYNC_LABEL_MAX 96

struct sync_target {
    uint32_t nd;
    pid_t pid;
    int chid;
    char label[SYNC_LABEL_MAX];
};

size_t namespace_sync_snapshot(struct sync_target *out, size_t max);

/* accounting.c */
int namespace_account_object_admit(pid_t creator_pid, int type);
void namespace_account_object_create(pid_t creator_pid, int type);
void namespace_account_object_destroy(pid_t creator_pid, int type);
unsigned long long namespace_account_object_count(pid_t creator_pid);
size_t namespace_accounting_snapshot(char *buf, size_t cap);

node_t *path_node_alloc(const char *name, unsigned len);
node_t *path_node_lookup(node_t *nop,
                         const char *path,
                         unsigned flags,
                         const char **result);
void path_node_detach(node_t *nop);
void path_node_detach_flags(node_t *nop, unsigned);
void path_node_access(node_t *node);
void path_node_complete(node_t *node);
node_t *path_node_clone(node_t *node);

/* Nonzero if any object attached to nop carries NAMESPACE_FLAG_UNCACHEABLE.
 * Caller must hold path_mutex (taken implicitly by path_node_lookup or
 * explicitly via path_node_access/complete).
 */
int path_node_is_uncacheable(const node_t *nop);

path_object_t *path_object_attach(pid_t creator_pid,
                                  node_t *nop,
                                  const char *path,
                                  int type,
                                  unsigned flags,
                                  void *data,
                                  int *errp);
void path_object_detach(path_object_t *obp);
void path_object_reap_sticky(pid_t pid);
int path_name_free_stale(const char *path);
bool path_sticky_creator_gone(pid_t pid);

/* The owner and mode a shared memory object made by this open is to have. */
struct path_info;
int mem_new_owner(ioserv_context_t *ctp,
                  const io_open_t *msg,
                  struct path_info *pm);

/* Attach a new shared memory object at path, owned as owner says before any
 * lookup finds it, and marked as being created. NULL with *errp EEXIST where
 * the name already holds one.
 */
path_object_t *path_shmem_attach(pid_t creator_pid,
                                 const char *path,
                                 const struct path_info *owner,
                                 int *errp);

/* An O_CREAT open that found the shared memory object obp joins its creation: 1
 * where obp is still being created, and the open must then be settled; 0 where
 * it is settled already; -1 where it was abandoned and its name is free again.
 */
int path_shmem_join(path_object_t *obp);

/* One open of an object being created, the one that made it or one that joined,
 * has succeeded or not. The last one to end removes the object if none did.
 */
void path_shmem_settle(path_object_t *obp, int opened);

/* In a CONFIG_DEBUG_INJECT image a last component <tag>MS of path holds the
 * caller for MS ms; returns whether it matched. Otherwise nothing matches.
 */
int path_debug_hold(const char *path, const char *tag);
int path_shmem_rename(const char *from,
                      const char *to,
                      int to_dir,
                      const struct _client_info *info);
int path_shmem_name(const char *path);
int path_local_name(const char *path);
int mode_check_access(mode_t mode,
                      uid_t uid,
                      gid_t gid,
                      mode_t check,
                      const struct _client_info *info);
size_t path_object_pathname(path_object_t *obp, size_t max, char *dest);
path_object_t *path_object_clone(path_object_t *);
void path_object_unclone(path_object_t *);
void path_object_done(path_object_t *);
#ifdef CONFIG_DEBUG_INJECT
void path_object_unmapped(path_object_t *);
#endif
/* path_object_done of a mapped file (mem/vm-fd.c). */
bool fdmem_release(path_object_t *);

path_object_t *object_create(int type, void *extra, pid_t creator_pid);
int object_done(path_object_t *);
size_t object_name(path_object_t *, size_t, char *);
int object_devctl(ioserv_context_t *, io_devctl_t *, path_object_t *);

#endif
