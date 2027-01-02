/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/* test.h — shared declarations for the syscall test suite. */

#ifndef _RTMUX_TEST_H
#define _RTMUX_TEST_H

#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <sys/types.h>
#include "outcome.h"

int loader_fd_baseline(void);
int timer_overdue(void);
int loader_fd_baseline_probe(const char *which);

struct pshared_region {
    pthread_mutex_t mtx;
    pthread_cond_t cv;
    volatile long counter;
    volatile int state;
};
#define PSHARED_SHM_NAME "/rtmux-pshared-mtx"
#define PSHARED_ITERS 300
#define PSHARED_ITERS_ARG "300"

/* Counters behind the hooks below (report.c). */
extern struct test_counts suite_counts;

void test_ok(const char *name);
void test_fail(const char *name, const char *detail);
void check(int cond, const char *name, const char *detail);

/* A known failure: `expected` is its stable id, `observed` the id seen now
 * (NULL when the case passed). Matching is a GAP; a pass or another failure is
 * a FAIL.
 */
void test_gap(const char *name, const char *anchor, const char *expected, const char *observed);
/* A case that did not run; the reason is mandatory. */
void test_skip(const char *name, const char *reason);

void test_timers(void);
void test_stdio_exit(void);
int stdio_exit_child(const char *what);
void test_cputime(void);
void test_rlimit_cpu_kill_stall(void);
void test_nanosleep_1ns_storm(void);
int rlimit_cpu_child(void);
int rlimit_cpu_gated_child(const char *ready, const char *go);
int stack_guard_child(int worker, int quiet);
void *stack_guard_worker(void *arg);
int stack_guard_join_kill_child(void);
void test_worker_fault_join_kill(void);
int stack_guard_exit_kill_child(void);
void test_worker_fault_exit_kill(void);
size_t stack_mapped_size(void);
void test_stack_cache(void);
void test_map_churn(void);
void test_pipe_list_churn(void);
int pipe_churn_child(void);
int stack_cache_child(void);
int stack_cache_exit_child(void);
int stack_cache_hold_child(void);
int stack_cache_churn_child(void);
int rlimit_inherit_child(void);
int rlimit_inherit_grandchild(void);
void test_mutex_owner_death(void);
void named_sem_timedwait_loop(int n);
void sync_path_cost(void);
void create_phase(void);
void test_sync(void);
void test_pi_owned_turnstiles(void);
void test_pi_two_mutex_cycle_detects_deadlock(void);
void test_cond_reacquire_cycle(void);
void test_cond_reacquire_above_ceiling(void);
void test_cancel_before_block(void);
void test_block_kill_cancel(void);
void test_prio_loan(void);
int sync_pi_large_pid_child(void);
void test_printf(void);
void test_setjmp(void);
void test_time(void);
void test_strftime(void);
void test_qsort(void);
void test_getopt(void);
void test_env(void);
void test_malloc_stats(void);
int env_cases_child(int report_fd);
int env_expect_child(const char *assignment);
void test_signals(void);
void test_orphan_hup(void);
int orphan_leaf_child(const char *what, const char *name);
int orphan_mid_child(const char *what, const char *name);
void test_exec_path_max(void);
int path_max_exec_child(const char *what);
void test_jobctl_stop_continue(void);
void test_vfs(void);
void test_perm(void);
void test_pci_owner(void);
void test_name_owner(void);
void test_vi_save_shm(void);
void test_vi_save_ext4(void);
void test_native_file_io(void);
void test_native_io_boundaries(void);
void test_io_reply_count(void);
int spawn_echo_child(const char *tag);
int spawn_bigargs_child(int argc, char *argv[]);
void test_posix_cap_boundary(void);
int posix_cap_boundary_child(void);
void test_notifications(void);
void test_serial_unblock(void);
int tty_reader_parked(pid_t pid, int tty, int coid, long ms);
void test_tty_owner(void);
void test_tty_session(const char *dev, void (*inject_byte)(int));
/* Ask roottask to take the terminal on fd: 0 or an errno. */
int tty_revoke(int fd);
int tty_owner_role(int argc, char **argv);
void test_tty_discipline(int fd, void (*inject_byte)(int));
void test_serial_poll(void);
void serial_inject(int c);
void test_sigthread_prio_stable(void);
int serial_priority_spinner(void);
void test_console_poll(void);
void test_device_identity(const char *second_mount);
void console_inject(int c);
void sleep_ms(long ms);
int serial_unblock_child(int announce);
int serial_receive_intr(void);
int notification_clamp_child(const char *mode,
                             const char *pid_arg,
                             const char *chid_arg);
int disconnect_under_alloc_failure(void);
int waitpid_reused_waiter(void);
int pipe_write_alloc_failure(void);
int thread_create_alloc_failure(void);
struct stall_watch {
    pid_t pid;
    pid_t last_pid; /* child spawned by the last start, even after reaping */
    int events, release;
};
int stall_watch_start(struct stall_watch *, const char *site);
int stall_watch_start_spin(struct stall_watch *, const char *site);
int stall_watch_go(struct stall_watch *);
void stall_watch_release(struct stall_watch *);
void stall_watch_finish(struct stall_watch *);
int stall_watch_entered(struct stall_watch *);
/* Asked of a watcher once its site is entered and before its release, so that
 * nothing spawns while the hart is held: clear the grace-period wait counts
 * (INJECT_OP_RCU_STALL_WAITS), or wait, up to INJECT_SPIN_MAX_MS, until one
 * such wait has found the held hart. True when the watcher did.
 */
bool stall_watch_rcu_reset(struct stall_watch *);
bool stall_watch_rcu_waited(struct stall_watch *);
/* A pid no process has: a stall armed for it disarms the site. */
#define INJECT_PID_NONE "2147483647"
int inject_run(const char *a1, const char *a2, const char *a3);
int inject_run4(const char *a1, const char *a2, const char *a3, const char *a4);
/* One counter of INJECT_OP_XFER_STATS; -1 if it could not be read. */
int inject_xfer_stat(unsigned counter);
int inject_rcu_stall_waits(int hart, bool reset);
int inject_rcu_stall_waits_all(bool reset);
struct inject_serve {
    pid_t pid;
    int to, from;
};
int inject_serve_start(struct inject_serve *);
/* The same helper, confined to the harts of runmask (0: any). */
int inject_serve_start_on(struct inject_serve *, unsigned runmask);
void inject_serve_send(struct inject_serve *, const char *line);
bool inject_serve_line(struct inject_serve *, char *buf, size_t n);
int inject_serve_cmd(struct inject_serve *, const char *fmt, ...);
int inject_serve_stat(struct inject_serve *, const char *cmd, const char *key);
bool inject_serve_release_ended(struct inject_serve *,
                                const char *site,
                                unsigned ms);
void inject_serve_stop(struct inject_serve *);
/* Wait (up to 3 s) until thread tid of this process is in state (a STATE_*
 * of sys/states.h).
 */
int test_thread_blocked(pthread_t tid, int state);
bool test_child_blocked(pid_t pid, int state, int ms);
/* Whether thread tid of this process has sent a request on coid and waits for
 * its answer (SEND or REPLY on coid), within three seconds.
 */
bool test_thread_sent(pthread_t tid, int coid);
int test_chan_open(unsigned flags, int *chid, int *coid);
int test_wait_flag(atomic_int *flag, int want, int ms);
/* Spawn "syscall_testing mode" with a pipe on its stdin, which it stays alive
 * on until *hold is closed, and one on its stdout, whose read end is *rfd (or
 * closed, if rfd is NULL). Returns its pid, or -1.
 */
pid_t pipe_spawn(const char *mode, int *hold, int *rfd);
/* Reap pid as waitpid with no options does, retrying when a caught signal
 * interrupts the wait.
 */
pid_t test_waitpid(pid_t pid, int *status);
/* Reap pid within ms milliseconds, polling with WNOHANG: true, with *status,
 * once it was reaped; false on timeout or another error, the child left as is.
 */
bool test_waitpid_ms(pid_t pid, int *status, int ms);
/* SIGKILL pid, then test_waitpid_ms. */
bool test_kill_reap_ms(pid_t pid, int *status, int ms);
/* Read len bytes from fd, each read given timeout_ms to become ready (0: one
 * look): true once all came, false on a timeout, end of file or an error.
 */
bool test_read_full(int fd, void *buf, size_t len, int timeout_ms);
/* Receive every notification queued on chid, each receive given timeout_ns;
 * one a caught signal interrupts is retried. Returns how many came, the first
 * one's value in *first unless first is NULL; errno says what ended it,
 * ETIMEDOUT once the channel stayed empty.
 */
int test_drain_notifications(int chid, uint64_t timeout_ns, int *first);
/* Milliseconds since start (CLOCK_MONOTONIC). */
long ms_since(const struct timespec *start);
/* Arm a roottask debug window (_PROC_JOBCTL_DEBUG, CONFIG_DEBUG_INJECT): where
 * is a PGRP_WINDOW_* site, ms how long the next operation there is held; with
 * PGRP_WINDOW_ACTIVE, whether window ms is open now. 1 on success. The loader_fd
 * windows (LOADER_KEY, LOADER_DUP) serve only spawns by, and queries from, the
 * arming process.
 */
int test_window_arm(unsigned where, unsigned ms);
/* Whether roottask reached window where, armed with test_window_arm, within
 * tries looks 5 ms apart.
 */
bool test_window_held(unsigned where, int tries);
/* Send _PROC_JOBCTL_DEBUG (arg, arg2) to roottask: EOK or the errno. */
int test_jobctl_debug(unsigned arg, int arg2);
/* test_jobctl_debug repeated while it answers EBUSY, for up to ms: EOK, or
 * its last answer.
 */
int test_jobctl_debug_until(unsigned arg, int arg2, int ms);
void test_receive_within(uint64_t ns);
/* CLOCK_MONOTONIC in ns. */
uint64_t test_mono_ns(void);
/* Sleep ns without libc's nanosleep, which would register as a signal waiter
 * (and take libc's signal lock to do so).
 */
void test_nap_ns(uint64_t ns);
/* One zeroed page of shared memory by name, mapped read-write: created afresh
 * (a stale one removed first) when create, else opened. NULL on failure.
 */
void *test_shm_page(const char *name, int create);
/* Start fn(arg) on a thread with its own policy and priority, not inherited.
 * Returns the pthread error.
 */
int test_start_thread(pthread_t *tid, int policy, int prio, void *(*fn)(void *), void *arg);
int test_reply_claim(void);
int test_long_send_destroy(void);
int test_kill_slow_reap(void);
int test_exit_thread_report(void);
int test_exit_never_dying(void);
int test_lost_death_notice(void);
int exit_hold_child(void);
int test_exit_unmap_failure(void);
int test_wait_exit_once(void);
int test_wait_list_reserve(void);
int test_wait_continue_twice(void);
int test_wait_exec_reuse(void);
int test_rlimit_exec_reuse(void);
int query_reap_race(void);
bool proc_zombie_within(pid_t pid, int ms);
int exit_reap_race(void);
int syschan_start_failure(void);
int syschan_exec_child(void);
int signal_kept_when_full(void);
int signal_full_child(void);
int exit_unmap_child(void);
int slow_reap_child(void);
int test_xfer_resume(void);
int test_cap_step(void);
int test_cap_sweep(void);
int cap_sweep_holder(const char *pid_arg, const char *chid_arg);
int test_rcvid_reuse(void);
int test_remote_ipc(bool ordinary);
void test_reply_fault(void);
int test_pin_mask(unsigned mask);
int condloan_create(pthread_t *tid, int prio, void *(*fn)(void *), void *arg);
int sched_set_error_after_lowering(void);
void loan_busy_return(void);
int loan_settle_context(void);
void runmask_inherit_move(void);
int sched_set_error_while_migrating(void);
int condvar_reacquire_alloc_failure(void);
int mutex_waiting_republish(void);
int mutex_handoff_loan(void);
int mutex_waiting_withdrawn(void);
int pi_stale_cycle(void);
int pi_gone_cycle(void);
int sync_unmap_window(void);
int condvar_interrupt_stale(void);
int wait_rewait(void);
int wake_kind_claim(void);
int timer_fire_stale(void);
int timer_free_held(void);
int timer_settime_window(void);
int timer_destroy_window(void);
void test_timer_target_lifecycle(void);
int exit_heir_window(void);
int exit_heir_child(void);
int exit_flag_window(void);
int exit_flag_child(void);
int conn_teardown_window(void);
int event_window(void);
int detach_window(void);
int detach_divert_child(const char *pid_arg, const char *chid_arg);
int client_gone(void);
int client_gone_child(const char *pid_arg, const char *chid_arg,
                      const char *mode);
int remote_pin_window(void);
int attach_races(void);
int remote_pin_service_child(const char *pid_arg, const char *chid_arg);
int attach_souls(void);
int attach_held_grace(void);
int cred_alloc_failure(void);
void timer_exit_scan(void);
void test_thread_exit(void);
int thread_exit_child(void);
int exit_counted_window(void);
int exit_counted_child(void);
int create_window(void);
int create_window_child(void);
int exit_func_window(void);
int exit_func_child(void);
int sync_kill_handoff(void);
int block_request_race(void);
int dispatch_window(void);
int dup_reopen(void);
int dup_reopen_child(const char *fdarg);
int dup_reopen_interferer(void);
int loader_exit_twice(void);
int loader_exit_child(void);
int loader_no_thread(void);
void test_slot_chunk(void);
int slot_chunk_fail(void);
int remote_ipc_child(const char *pidarg, const char *chidarg);
int remote_ipc_server_child(const char *pidarg, const char *chidarg);
int k65_windows(void);
int boot_tick_catch_up(void);
int ns_open_deferral(void);
int ns_stat_unlink(void);
int ns_open_detach(void);
void test_ioserv_lost_reply_binding(void);
int test_ioserv_lost_reply_unblock(void);
int pte_partial_map(void);
int pte_privatize_child(const char *mode);
int pte_split_child(void);
int pte_bad_child(bool lead);
void test_tlb_flush(void);
void test_shm_past_end(void);
int shm_past_end_child(const char *what);
void test_sticky_reload(void);
void test_msync_failed_write(void);
void test_msync_store_after_async(void);
int msync_fail_child(const char *what);
void test_mmap_ident_fallback(void);
void test_mmap_reply_foreign_coid(void);
void test_fdmem_scan_occupancy(void);
void test_fdmem_scan_saturation(void);
void test_sticky_open_errors(void);
int test_write_undo_touch(void);
int test_write_undo(void);
void test_shared_offset(void);
int test_file_offset(void);
void test_failed_shared_map(void);
int test_sticky_cleaner_window(void);
int test_object_release(void);
int test_map_close(void);
int object_release_child(const char *what);
void test_memcap_contend(void);
int sticky_reload_child(const char *what);
int anon_map_failure(void);
int cow_privatize_failure(void);
int loader_share_child(size_t bytes);
int loader_hold_child(int n);
void test_loader_context_hold(void);
void test_loader_share_gate(void);
void test_loader_context_share(void);
/* /sys/kstats, one key=value a line (docs/kstats.md). kstats_read rereads a
 * snapshot from the start of fd into buf, NUL-terminated, and returns its
 * length or -1; kstats_get is the value of key in a snapshot, or -1 when no
 * line starts with "key=". kstats_lookup reads one snapshot into buf and looks
 * key up; kstats_value does the same in a static buffer, so only from one
 * thread at a time.
 */
int kstats_read(int fd, char *buf, size_t cap);
long kstats_get(const char *snap, const char *key);
int kstats_sample(int fd, const char *const *keys, long *out, int n);
/* kstats_sample until both snapshot-valid keys, at those indexes, read 1. */
int kstats_sample_valid(int fd, const char *const *keys, long *out, int n,
                        int valid_a, int valid_b);
long kstats_lookup(const char *key, char *buf, size_t cap);
long kstats_value(const char *key);
/* A gauge read outside a soak census (docs/kstats.md, "Soak census"), whose
 * descriptors and connections would otherwise land in it: kstats_quiet reads
 * the n keys into out from one snapshot, on fd or a fresh open when fd < 0,
 * taken while no census sample is held and accepted only if none began during
 * it. With no soak running it is one plain read. 0, or -1 when /sys/kstats
 * could not be read, a key is missing, or no census-free read came in 10 s.
 * kstats_wait polls key with kstats_quiet until it is want (at_least: want or
 * more): 0, or -1 if it was not within 5 s; *v is the last value read.
 */
int kstats_quiet(int fd, const char *const *keys, long *out, int n);
int kstats_wait(int fd, const char *key, long want, int at_least, long *v);
/* The soak's census sequence (soak.c): odd while a census sample is held,
 * advanced by two each sample. NULL when no soak runs beside this process.
 */
const _Atomic uint64_t *soak_census_seq(void);
/* The census page's supervisor is gone, or seq is no longer the mapped page:
 * the census is treated as absent (1), else 0; a page whose owner is gone is
 * unlinked. soak_census_reset drops the cached mapping.
 * soak_census_fixture(1) leaves a page owned by the caller with the sequence
 * odd, (0) removes it: for the stale-page case in notifications.c.
 */
int soak_census_stale(const _Atomic uint64_t *seq);
void soak_census_reset(void);
int soak_census_fixture(int make);
/* Around a case that takes the system's memory on purpose: no census sample is
 * taken between the two (soak.c), or after 25 s at the latest. Not nested;
 * nothing happens with no soak running.
 */
void soak_census_hold(void);
void soak_census_release(void);
int pgrp_races(void);
/* A syscall_testing child in mode that says it is running, then stays until
 * *hold is closed (pid, or -1); test_hold_release lets it exit and reaps it.
 */
pid_t test_hold_spawn(const char *mode, int *hold);
void test_hold_release(pid_t pid, int hold);
int pgrp_debug_access(void);
int pgrp_tty_other(void);
int pgrp_tty_leave(void);
int pgrp_exec_hold(void);
void pgrp_exec_eacces(void);
void test_exec(void);
void test_spawn_signal_inherit(void);
int exec_swap_child(const char *what);
int exec_swap_report(const char *arg);
int exec_swap_chain(const char *count);
int pgrp_tty_child(int race);
int disconnect_child(const char *pid_arg, const char *chid_arg);
int client_info_child(const char *pid_arg, const char *chid_arg);
int exec_held_child(const char *pid_arg, const char *chid_arg);
int client_loan_child(const char *pid_arg, const char *chid_arg);
int client_destroy_child(const char *pid_arg, const char *chid_arg);
int nfds_race_child(bool grow);
int long_send_child(const char *pid_arg, const char *chid_arg);
int notification_flood_child(const char *mode, const char *pid_arg,
                              const char *chid_arg);
int notification_lend_window(void);
int pending_loan_held(void);
int send_handoff_window(void);
void fresh_privatizations(void);
void held_loan_move(void);
int send_lend_window(void);
void test_posix_options(void);
int posix_nthr_limit_child(void);
void test_sysconf(void);

/* The initial envp, found after main()'s argv rather than through environ,
 * which libc or a setenv() may have moved. The auxiliary vector follows its
 * NULL terminator.
 */
extern char **test_initial_envp;
/* The umask the suite was started with. */
extern mode_t test_initial_umask;
void test_capgate(void);
void test_devmem_high(void);
int phys_victim_child(void);
int phys_nonroot_child(void);
int phys_holder_child(const char *kernel, const char *frame);
void test_debug_lifetime(void);
int debug_lifetime_target_child(void);
int debug_lifetime_owner_child(int argc, char *argv[]);
int debug_exec_waiter_child(int argc, char *argv[]);
int debug_stop_spin_child(void);
int stop_continue_window(void);
int debug_stop_park_child(void);
int debug_edge_child(const char *name);
int debug_thaw_stop_child(const char *target_arg, const char *tid_arg);
int debug_klc_gap_child(const char *target_arg);
int debug_edges(void);
void test_leak(void);
extern unsigned killspawn_slow_reap_ms;
void test_gauges(void);
void test_exit_unblock(void);
void test_detach_race_laps(int laps);
int killspawn_child(const char *fd_arg);
void test_shared_text(void);
void test_shared_text_disk(void);
int shared_text_child(const char *fd_arg, const char *write_arg);
void test_orphan_send_kill(void);
int gauge_child(int argc, char **argv);
int leak_lap_check(int lap);
/* The kernel object gauges killspawn tracks (thread, connect, channel,
 * process), for another storm to compare before and after.
 */
#define LEAK_GAUGES 4
int leak_gauges_sample(int fd, long *base);
const char *leak_gauges_settle(int fd, const long *base, long *was, long *now);
int crash_storm(int iterations);
#define CRASH_EXITED (-2)   /* crash_storm_child: the child exited, unsignalled */
#define CRASH_UNREAPED (-3) /* crash_storm_child: waitpid failed */
int crash_storm_child(int i, int *status_out, int *err_out);
int rt_abuse(int host_audit);
int rt_abuse_hog(void);
int rt_abuse_critical(void);
int rt_abuse_server(const char *pid_arg, const char *chid_arg, const char *gen_arg);
void leak_suite_delta(int lap, const char *suite);
int leak_census(int fd, char *out, size_t cap);
int soak(long seconds, int laps, int interval_s);
int soak_critical(void);
int run_laps(int laps, long seconds);
/* Set while run_laps runs the suite again and again (laps and soak): a case
 * whose own load would read as a leak in a lap's census may skip then.
 */
extern bool test_in_laps;
/* rt-abuse.c's critical task, which the soak reuses: its priority and period,
 * and one period (sleep until *deadline advanced by a period; returns how late
 * the wake was, in ns).
 */
extern const int rta_crit_prio;
extern const long rta_period_ns;
long rta_next_period(uint64_t *deadline);
/* Their coarse lateness histogram: RTA_HIST_SLOTS counts, by the fixed edges
 * rt-abuse.c lists and one for anything later, and its line, "label: <=Nns:C
 * ... >Nns:C".
 */
#define RTA_HIST_SLOTS 10
void rta_histogram_add(unsigned long *hist, long late_ns);
void rta_histogram_print(const char *label, const unsigned long *hist);

/* Malformed-user-pointer test helpers, shared by the negative suites.
 *
 * TEST_KERNEL_ADDR is canonical Sv39 supervisor space, above every user
 * boundary_addr, so a kernel range check must reject it outright.
 * test_unmapped_user_addr returns an address that is inside the user half (so
 * it passes a range check) but unmapped (so only an access probe can catch it),
 * or NULL if the mapping could not be arranged.
 */
#define TEST_KERNEL_ADDR 0xffffffc000000000UL

void *test_unmapped_user_addr(void);

void test_trace_negative(void);
void test_spawn_concurrent(void);
void test_spawn_contract(void);
void test_sysfs_open_stress(void);
void test_proc_wait_handle_stale_after_reap(void);
void test_loader_fault(void);
void test_spawn_loader_einval_log(void);
void test_spawn_concurrent_arg_max(void);
void test_spawn_heap_gate(void);
void test_spawn_arg_max(void);
int exec_arg_max_child(void);
void test_spawn_actions(void);
void test_orphan_exit(void);
int orphan_exit_mid(void);
void test_spawn_storm(unsigned residents);
void test_spawn_ocb_storm(unsigned laps);
void test_kill_busy(void);
void test_yield_steal(void);
void test_kill_busy_normal(void);
void test_exec_signal(void);
int exec_signal_child(const char *what);
int exec_signal_chain(const char *count);
int exec_signal_loop(const char *count);
int exec_signal_carry(const char *shm);
int kill_busy_child(void);
int kill_resolve_child(void);
int kill_map_child(void);
int kill_file_server(const char *mode);
int kb_reap(pid_t pid, int *status, uint64_t limit_ns);
bool kb_process_gone(pid_t pid);
/* Whether thread 1 of pid becomes REPLY-blocked on coid within 5 s. */
bool thread_blocks_on(pid_t pid, int coid);
int kill_file_map_child(void);
int kill_file_map_shared_child(void);
int kill_slot_map_child(void);
int kill_map_exec_held_child(const char *kind);
int kill_map_exec_probe_child(const char *kind);
int kill_file_map_exec_child(void);
int kill_exec_ack_child(void);
int kill_peer_map_child(const char *pid_arg, const char *how);
void test_kill_map(void);
void test_kill_file_read_hold(void);
char *eh_read_log(void); /* the whole of /sys/log, to free, or NULL */
void test_kill_create(void);
void test_kill_create_join(void);
void test_exec_abandon(void);
void test_spawn_exec_time(void);
void test_nanosleep_1ns_storm_hog(void);
int kill_thread_loop_child(void);
int kill_create_once_child(void);
int kill_stuck_handler_child(void);
void test_user_ptr_negative(void);
void test_sync_gone(void);
int sync_two_page(void);
int capgate_child_connect(const char *chid_arg);
int capgate_child_holder(const char *pid_arg,
                         const char *chid_arg,
                         const char *gchid_arg);
int capgate_child_record(const char *pid_arg,
                         const char *chid_arg,
                         const char *gchid_arg,
                         const char *mode);
int capgate_child_global_destroy(const char *chid_arg);
int capgate_child_global_leak(void);
int capgate_child_dup_attack(int argc, char **argv);
int capgate_child_dup_replay(const char *hex);
int capgate_child_keydata(void);
int capgate_child_pa_sizes(void);
int capgate_child_pa_pq_range(void);
void test_pa_pq_range(void);
int capgate_child_pa_alloc_restrict(void);
void test_pa_alloc_restrict(void);
int capgate_child_query_buffer(void);
void test_query_object_buffer(bool require_private);
int capgate_child_debug_attach(const char *target_arg);
void test_debug_attach_flags(void);
int capgate_child_flag_table(void);
void test_kcall_flag_table(void);
void test_kcall_flag_table_private(bool require_private);
int nvme_raw_child(void);
int name_owner_child(const char *op, const char *name);
int sys_log_child(void);
void test_sys_log_wrap(void);
int fp_isolation_child(void);
int cancel_tls_child(void);
int kill_child(int argc, char **argv);

/* --keydata-cap: the msg_key_data checks that need fault injection. */
void test_keydata_cap_holder(void);

#endif
