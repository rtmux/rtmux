/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef VM_H
#define VM_H

#include <path-object.h>

/* vm-init.c */
void vm_init(void);
int vm_resize(path_object_t *obp, size_t size);
extern const struct object_funcs mem_funcs;

/* mem/as/resize.c, each called with no object or address-space lock held.
 * vm_grow grows an object and makes its existing mappings reach the new pages;
 * vm_grow_drain makes the mappings of the growths that paths holding locks
 * queued.
 */
int vm_grow(path_object_t *obp, size_t size);
void vm_grow_drain(path_object_t *grown);

/* The same for what a range of a process maps (as/resize.c). */
void vm_grow_drain_range(pid_t pid, uint32_t gen, uintptr_t vaddr, size_t len);

/* Growing write, under the object lock throughout. */
int vm_write_reserve(path_object_t *obp, size_t end);
void vm_write_finish(path_object_t *obp, bool commit);

/* The process a MAP is made in, and what the request holds of it. A file MAP
 * lets go of the address-space write lock, and a peer's MAP of the process lock
 * too, while it asks the file's server (vm_open_fd). A relock that fails, the
 * target gone or a peer's requester no longer allowed to change it, leaves prp
 * NULL, and the request then holds neither lock.
 */
struct vm_map_target {
    pid_t pid;
    process_t *prp;
    bool peer_locked; /* holds the process lock too, for a peer's MAP */
};

/* vm-init.c */
int vm_peer_map_relock(pid_t self, pid_t pid, process_t **prpp);

/* vm-map.c */
void vm_map_peer_unlock(struct vm_map_target *target);
int vm_find_object(ioserv_context_t *ctp,
                   struct vm_map_target *target,
                   int fd,
                   mem_map_t *msg,
                   path_object_t **obpp);
int vm_map(ioserv_context_t *ctp,
           struct vm_map_target *target,
           mem_map_t *msg,
           path_object_t **grownp);
int vm_handle(ioserv_context_t *ctp,
              pid_t prp_pid,
              process_t *prp,
              mem_handle_t *msg);

/* memcap.c: its lock, set up at boot. */
void memcap_init(void);

/* The object behind a memory handle of the caller, locked and with a reference
 * that the caller drops (path_object_done) after unlocking it.
 */
int memcap_lookup_map(ioserv_context_t *ctp,
                      uint64_t handle,
                      unsigned prot,
                      path_object_t **obpp,
                      uint32_t *flagsp);

/* vm-ctrl.c */
int vm_ctrl(pid_t prp_pid, process_t *prp, mem_ctrl_t *msg);

/* vm-info.c */
int vm_info(ioserv_context_t *ctp,
            pid_t prp_pid,
            process_t *prp,
            mem_info_t *msg);

/* vm-offset.c */
int vm_offset(ioserv_context_t *ctp,
              pid_t prp_pid,
              process_t *prp,
              mem_offset_t *msg);

/* vm-debug-info.c */
int vm_debug_info(ioserv_context_t *ctp,
                  pid_t prp_pid,
                  process_t *prp,
                  mem_debug_info_t *msg);

/* vm-fd.c */
void vm_fd_init(void);
int vm_open_fd(ioserv_context_t *ctp,
               struct vm_map_target *target,
               mem_map_t *msg,
               path_object_t **obp);
int vm_fd_compact(void);
unsigned vm_fd_zombie_count(void);
unsigned vm_fd_object_count(void);
#ifdef CONFIG_DEBUG_INJECT
unsigned vm_fd_debug_setname_done(void);
#endif
unsigned long vm_fd_private_map_count(void);
unsigned long vm_fd_private_map_msg_count(void);
struct vm_fd_precheck_stats {
    uint64_t samples;
    uint64_t steps;
    uint64_t ticks;
    uint64_t max_ticks;
    uint64_t hold_segments;
    uint64_t hold_ticks;
    uint64_t hold_max_ticks;
    uint64_t hold_clock_backwards;
    unsigned object_peak;
    unsigned zombie_peak;
    unsigned hold_valid;
    unsigned max_steps;
    unsigned max_vector;
    unsigned max_nodes;
    unsigned valid;
};
void vm_fd_precheck_stats(struct vm_fd_precheck_stats *out);
unsigned vm_fd_handoff_count(void);
unsigned vm_fd_stranded_count(void);
void vm_fd_describe(char *buf, size_t len);
int vm_fd_setname(path_object_t *obp, char *name);

/* vm-support.c — adp lock state migrated to root_process_t; signatures take
 * pid_t directly so callers no longer need to deref a kernel-half process_t to
 * reach it. Was process_t *.
 */
int rdecl proc_rlock_adp(pid_t pid);
int rdecl proc_wlock_adp(pid_t pid);
int rdecl proc_wlock_adp_of(pid_t pid, uint32_t gen);
uint32_t rdecl proc_slot_gen(pid_t pid);
bool rdecl proc_slot_image_same(pid_t pid, uint32_t gen);
int rdecl proc_trywlock_adp(pid_t pid);
void rdecl proc_wait_adp(pid_t pid);
int rdecl proc_unlock_adp(pid_t pid);
int rdecl proc_rlock_promote_adp(pid_t pid);
void rdecl proc_rlock_upgrade_adp(pid_t pid);
void rdecl proc_lock_owner_mark(pid_t pid);

int vm_tymem_open(const char *path,
                  int oflags,
                  path_object_t **obpp,
                  pid_t creator_pid);
void vm_tymem_close(path_object_t *obp);

#endif
