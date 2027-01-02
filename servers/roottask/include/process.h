/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <stdbool.h>

/* command.c */
int roottask_command(ioserv_context_t *ctp, sys_cmd_t *msg);

/* sync.c */
int root_sync_all(int bounded);

/* console.c */
int roottask_console_msg(ioserv_context_t *ctp, sys_console_t *msg);

/* sysconf.c */
int roottask_sysconf_msg(ioserv_context_t *ctp, sys_conf_t *msg);
int roottask_sysconf_set(pid_t pid,
                         unsigned cmd,
                         int name,
                         long value,
                         const char *str);
void roottask_sysconf_destroy(pid_t pid);
long roottask_sc_pagesize(int name);

/* ids.c */
int proc_getsetid(ioserv_context_t *ctp, proc_getsetid_t *msg);

void proc_dispatch_init(void);

/* loader-context.c */
int loader_context_alloc(pid_t owner,
                         unsigned msgsize,
                         int state,
                         struct loader_context **lcpp,
                         int *share_class);
int loader_share_await(pid_t owner, int k, uint64_t *until);
size_t loader_context_bytes(void);
unsigned loader_context_failures(void);
void loader_context_free(struct loader_context *lcp);
void loader_thread_attr(struct _thread_attr *attr,
                        struct loader_context *lcp,
                        ioserv_context_t *ctp);

/* group.c */
int proc_setpgid(ioserv_context_t *ctp, proc_setpgid_t *msg);

/* spawn.c */
int proc_spawn_with_actions(ioserv_context_t *ctp,
                            void *msg,
                            const unsigned char *actions,
                            unsigned bytes,
                            int *share_class);
int proc_spawn(ioserv_context_t *ctp, void *vmsg);

/* exec.c */
int proc_exec_swap(ioserv_context_t *ctp, struct loader_context *lcp);

/* posix-spawn.c */
int proc_pspawn(ioserv_context_t *ctp, void *vmsg);

/* coredump.c */
int proc_coredump(message_context_t *ctp,
                  int code,
                  unsigned flags,
                  void *handle);

/* stack.c */
int proc_stack(message_context_t *ctp, int code, unsigned flags, void *handle);

/* resource.c */
int proc_msg_resource(ioserv_context_t *ctp, void *msg);

/* session.c */
int proc_msg_session(ioserv_context_t *ctp, proc_session_t *msg);

/* event.c */
#define PROC_EVENT_PATHSPACE 0x00000002U
#define PROC_EVENT_SYSCONF 0x00010000U
#define PROC_EVENT_CONFSTR 0x00020000U
#define PROC_EVENT_PRIVILEGED 0xffff0000U

void proc_event_destroy(pid_t pid);
int proc_event(ioserv_context_t *ctp, proc_event_t *msg);
void proc_event_trigger(unsigned flags);

/* umask.c */
int proc_umask(ioserv_context_t *ctp, proc_umask_t *msg);

/* wait.c Whether the request rcvid names is still the one this thread received
 * under it (msg_info into info, which may be NULL).
 */
bool proc_request_current(int rcvid, struct _msg_info *info);
struct wait_entry;
int proc_wait_check(pid_t prp_pid,
                    pid_t parent_pid,
                    struct wait_entry *wap,
                    int event);
int proc_wait(ioserv_context_t *ctp, proc_wait_t *msg);
void proc_wait_recheck(pid_t parent_pid, pid_t gone_pid);
void proc_wait_drop_stops(pid_t parent_pid, pid_t pid);
int proc_stop_or_continue(message_context_t *ctp,
                          int code,
                          unsigned flags,
                          void *handle);
int proc_nozombie(pid_t pid, int status, bool spawned);

/* system-channel.c */
int proc_syschan(ioserv_context_t *ctp, proc_syschan_t *msg);

/* detach.c */
int proc_detach(ioserv_context_t *ctp, proc_detach_t *msg);
int proc_phys_contain(ioserv_context_t *ctp, proc_phys_contain_t *msg);

/* signal.c */
int proc_signal(ioserv_context_t *ctp, proc_kill_t *msg);

/* Job control (proc/jobctl.c). The server argument is the pid of the terminal
 * server asking: ROOTTASK_PID for /dev/text, the driver's pid otherwise.
 */
int proc_msg_jobctl(ioserv_context_t *ctp, proc_jobctl_t *msg);
int proc_jobctl_query(pid_t server, pid_t pid, struct _proc_jobctl_reply *out);
int proc_jobctl_signal_fg(pid_t server, pid_t sid, int signo);
int proc_jobctl_signal_bg(pid_t server, pid_t pid, int signo);
int proc_jobctl_setpgrp(pid_t server, pid_t pid, pid_t pgrp);

/* Process groups are tracked by their members (group.c). proc_pgrp_session
 * finds a group's session while it has a member, a zombie included.
 * proc_pgrp_lock serializes every change of a process's group or session
 * (setpgid, setsid, the inheritance at spawn) and is taken before any process
 * slot lock; the group table has a lock of its own, below the slot locks, so
 * that a reap can leave its group with one held.
 */
int proc_pgrp_session(pid_t pgrp, pid_t *sid);
void proc_pgrp_lock(void);
void proc_pgrp_unlock(void);
int proc_pgrp_boot(pid_t pid);
int proc_pgrp_inherit(pid_t child, pid_t parent);
int proc_pgrp_new(pid_t pid);
void proc_pgrp_reap(pid_t pid);

/* Window a CONFIG_DEBUG_INJECT image can hold open, so that a test can put a
 * second operation inside a race; arm one with _PROC_JOBCTL_DEBUG.
 */
#ifdef CONFIG_DEBUG_INJECT
void proc_pgrp_window(unsigned where);
void proc_pgrp_loader_window(unsigned where, pid_t parent);
int proc_pgrp_window_arm(unsigned where, unsigned ms, pid_t caller);
int vm_fd_relocked_query(int arg);          /* PGRP_DEBUG_FDMEM_RELOCKED */
int vm_map_hold_arm(pid_t pid, bool early); /* PGRP_DEBUG_MAP_HOLD(_EARLY) */
int vm_map_hold_state(pid_t pid);           /* PGRP_DEBUG_MAP_HELD */
int proc_exit_unmap_fail_arm(pid_t pid);
int proc_exit_reap_arm(pid_t pid);      /* PGRP_DEBUG_EXIT_REAP */
int proc_wait_list_fail_arm(pid_t pid); /* PGRP_DEBUG_WAIT_LIST_FAIL */
/* Debug gates (struct proc_gate, root-process.h). */
struct proc_gate;
extern struct proc_gate proc_exit_mark_gate; /* PGRP_DEBUG_EXIT_MARK_* */
int proc_gate_arm(struct proc_gate *g, int arg);
int proc_gate_stage(struct proc_gate *g, int stage);
void proc_gate_hold(struct proc_gate *g, pid_t pid, int n);
void proc_gate_mark(struct proc_gate *g, pid_t pid, int n);
bool proc_gate_first(struct proc_gate *g, pid_t pid);
int proc_wait_take_arm(int arg);                /* PGRP_DEBUG_WAIT_TAKE_GATE */
int proc_wait_take_stage(int stage);            /* PGRP_DEBUG_WAIT_TAKE_STAGE */
extern struct proc_gate proc_wait_entry_gate;   /* PGRP_DEBUG_WAIT_ENTRY_* */
extern struct proc_gate proc_rlimit_entry_gate; /* PGRP_DEBUG_RLIMIT_ENTRY_* */
extern struct proc_gate procfs_waitstop_gate;   /* PGRP_DEBUG_WAITSTOP_* */
void proc_wait_take_count(pid_t pid, bool notice);
#define wait_take_count(pid, notice) proc_wait_take_count(pid, notice)
void proc_exit_reap_meet(pid_t pid);
int proc_spawn_no_loader_arm(pid_t pid); /* PGRP_DEBUG_SPAWN_NO_LOADER */
int root_process_query_stall_arm(int arg, pid_t caller); /* QUERY_STALL */
void root_process_query_stall_claim(pid_t pid, pid_t client);
int mem_write_fail_arm(int stage);
bool mem_write_fails(int stage);
int mm_sync_fail_arm(int stage); /* PGRP_DEBUG_MSYNC_FAIL */
#else
#define mem_write_fails(stage) false
#define proc_pgrp_window(where) ((void) 0)
#define proc_pgrp_loader_window(where, parent) ((void) 0)
#define root_process_query_stall_claim(pid, client) ((void) 0)
#define wait_take_count(pid, notice) ((void) 0)
#endif

/* session.c: a process's link on its session ends, and with the last one the
 * session's terminal is let go.
 */
void proc_tty_init(void);
void proc_session_unref(session_t *sep);
session_t *proc_session_leader_link(pid_t pid);
void proc_session_leader_hangup(session_t *sep, pid_t pid);
void proc_jobctl_hangup(pid_t sid, pid_t fg);
void proc_jobctl_orphan_exit(pid_t pid);
session_t *root_session_link_of(pid_t pid, pid_t *sid, pid_t *pgid);
void root_process_ids(pid_t pid, pid_t *sid, pid_t *pgrp);
pid_t root_process_parent(pid_t pid);

/* exit.c */
int proc_exit(ioserv_context_t *ctp, union proc_msg_union *msg);
void proc_exit_reap_stats(uint64_t *max_ns,
                          uint64_t *over_100ms,
                          uint64_t *terminate_repeats);
int proc_terminate(message_context_t *ctp,
                   int code,
                   unsigned flags,
                   void *handle);
void proc_terminate_pid(pid_t pid);

/* reaper.c */
void proc_reaper_pass(void);
uint64_t proc_reaper_lost(void);
int ProcessExitMark(pid_t pid, int exit_status);
int ProcessDestroyChancons(pid_t pid, int type_filter);
int ProcessDestroyFdcons(pid_t pid);
int ProcessClearPls(pid_t pid);
int process_clear_lcp(pid_t pid);
pid_t ProcessIndexToPid(unsigned *index);
int process_set_ocb_list(pid_t pid, void *head);
int ProcessExitFinalize(pid_t pid);
int ProcessFlagsOp(pid_t pid, uint32_t set, uint32_t clear);
int ProcessSetRlimit(pid_t pid, int resource, uint64_t cur, uint64_t max);
int process_set_spawn(pid_t pid,
                      uintptr_t initial_ip,
                      uintptr_t initial_sp,
                      unsigned *flags);
int ProcessListChildren(pid_t parent_pid,
                        pid_t *out_pids,
                        size_t max_pids,
                        size_t *out_count);
int ProcessWaitFinalize(pid_t child_pid,
                        pid_t parent_pid,
                        int match,
                        int *ret_match,
                        int *send_term_notification,
                        unsigned *terming_priority);
int ProcessNozombieMark(pid_t pid);
