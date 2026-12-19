/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * priv-calls.h -- private kernel/roottask kcall sub-namespace.
 */

#ifndef _KER_PRIV_KCALLS_H
#define _KER_PRIV_KCALLS_H

/* Coarse capability classes for the private kernel/roottask ABI. */
#define RTMUX_PRIV_CAP_SYSTEM (1ULL << 0)
#define RTMUX_PRIV_CAP_VM (1ULL << 1)
#define RTMUX_PRIV_CAP_PTE (1ULL << 2)
#define RTMUX_PRIV_CAP_IPC (1ULL << 3)
#define RTMUX_PRIV_CAP_CRED (1ULL << 4)
#define RTMUX_PRIV_CAP_DEBUG (1ULL << 5)
#define RTMUX_PRIV_CAP_PROCESS (1ULL << 6)
#define RTMUX_PRIV_CAP_PA (1ULL << 7)
#define RTMUX_PRIV_CAP_NOTIFICATION (1ULL << 8)
#define RTMUX_PRIV_CAP_THREAD (1ULL << 9)
#define RTMUX_PRIV_CAP_TIME (1ULL << 10)
#define RTMUX_PRIV_CAP_TRACE (1ULL << 11)
#define RTMUX_PRIV_CAP_SCHED (1ULL << 12)

/* Hardware interrupt ownership: attaching an IST to a real IRQ and taking the
 * IO privilege it needs. A distinct delegable authority, not folded into
 * SYSTEM.
 */
#define RTMUX_PRIV_CAP_IRQ (1ULL << 13)

/* Debug fault injection (CONFIG_DEBUG_INJECT only): stall or hang a hart, fail
 * an allocation. Its own capability so that no server holds it by accident.
 */
#define RTMUX_PRIV_CAP_INJECT (1ULL << 14)
#define RTMUX_PRIV_CAP_ALL ((1ULL << 15) - 1)

/* Process flags the PROC_FLAGS_OP call may set and clear: the bits roottask
 * owns (session leadership, zombie marking, job-control stop and continue, and
 * dropping the coredump mark). The rest, such as LOADING, TERMING and
 * DESTROYALL, belong to kernel paths with their own locking.
 */
#define RTMUX_PRIV_PROC_FLAGS_SET                                              \
    (RTMUX_FLG_PROC_SLEADER | RTMUX_FLG_PROC_ZOMBIE | RTMUX_FLG_PROC_STOPPED | \
     RTMUX_FLG_PROC_CONTINUED)
#define RTMUX_PRIV_PROC_FLAGS_CLEAR                     \
    (RTMUX_FLG_PROC_COREDUMP | RTMUX_FLG_PROC_STOPPED | \
     RTMUX_FLG_PROC_CONTINUED)

/* The GATE column names the Kconfig option a handler is built under:
 * RTMUX_PRIV_IF_<GATE>(handler) is the handler when it is built and NULL when
 * not, which leaves the sub-ID unbound (ENOSYS).
 */
#define RTMUX_PRIV_IF_ALWAYS(fn) fn
#ifdef CONFIG_INSTRUMENTATION
#define RTMUX_PRIV_IF_INSTRUMENTATION(fn) fn
#else
#define RTMUX_PRIV_IF_INSTRUMENTATION(fn) NULL
#endif
#ifdef CONFIG_DEBUG_INJECT
#define RTMUX_PRIV_IF_DEBUG_INJECT(fn) fn
#else
#define RTMUX_PRIV_IF_DEBUG_INJECT(fn) NULL
#endif

/* X(ID, CAP, PHASE, HANDLER, GATE): the single source of truth for private-call
 * IDs, the capability class each requires, the in-kernel-call phase it runs
 * under (its CAP unless a finer one is named), the kernel-side handler and the
 * option it is built under.
 */
#define RTMUX_PRIV_CALL_LIST(X)                                                \
    X(SHUTDOWN, SYSTEM, SYSTEM, do_shutdown, ALWAYS)                           \
    X(VADDRINFO, VM, VM, ext_vaddrinfo, ALWAYS)                                \
    X(SYSADDR_MAP, VM, VM, sysaddr_map, ALWAYS)                                \
    X(MANIPULATE, PTE, PTE, ksys_manipulate, ALWAYS)                           \
    X(SYNCHASH_REM, SYSTEM, SYSTEM, ksys_synchash_rem, ALWAYS)                 \
    X(REBOOT, SYSTEM, SYSTEM, reboot, ALWAYS)                                  \
    X(CLOCK_START, TIME, TIME, kext_clock_start, ALWAYS)                       \
    X(CONNECT_DETACH, IPC, IPC, kext_connect_detach, ALWAYS)                   \
    X(CRED_DIRTY, CRED, CRED, kext_cred_dirty, ALWAYS)                         \
    X(CRED_GET, CRED, CRED, kext_cred_get, ALWAYS)                             \
    X(CRED_SET, CRED, CRED, kext_cred_set, ALWAYS)                             \
    X(DEBUG_ATTACH, DEBUG, DEBUG, kext_debug_attach, ALWAYS)                   \
    X(DEBUG_DETACH, DEBUG, DEBUG, kext_debug_detach, ALWAYS)                   \
    X(DEBUG_INSTALL, DEBUG, DEBUG, kext_debug_install, ALWAYS)                 \
    X(DEBUG_PROCESS, DEBUG, DEBUG, kext_debug_process, ALWAYS)                 \
    X(EXIT_DESTROY_THREADS, PROCESS, PROCESS, kext_exit_destroy_threads,       \
      ALWAYS)                                                                  \
    X(PA_ALLOC_GIVEN, PA, PA_ALLOC, kext_pa_alloc_given, ALWAYS)               \
    X(PA_FREE, PA, PA_FREE, kext_pa_free, ALWAYS)                              \
    X(PA_FREE_INFO, PA, PA_FREE, kext_pa_free_info, ALWAYS)                    \
    X(PA_FREE_PADDR, PA, PA_FREE, kext_pa_free_paddr, ALWAYS)                  \
    X(PA_FREE_LIST, PA, PA_FREE, kext_pa_free_list, ALWAYS)                    \
    X(PA_INIT, PA, PA_INFO, kext_pa_init, ALWAYS)                              \
    X(PA_START_BACKGROUND, PA, PA_INFO, kext_pa_start_background, ALWAYS)      \
    X(PA_SYSRAM_OVERLAP, PA, PA_INFO, kext_pa_sysram_overlap, ALWAYS)          \
    X(PA_GET_SIZES, PA, PA_INFO, kext_pa_get_sizes, ALWAYS)                    \
    X(PA_QUANTUM_TO_PADDR, PA, PA_XLAT, kext_pa_quantum_to_paddr, ALWAYS)      \
    X(PA_PADDR_TO_QUANTUM, PA, PA_XLAT, kext_pa_paddr_to_quantum, ALWAYS)      \
    X(CON_GETC, SYSTEM, SYSTEM, kext_con_getc, ALWAYS)                         \
    X(REGISTER_MM_HELPERS, VM, VM, kext_register_mm_helpers_kex, ALWAYS)       \
    X(LEGAL_CPU_MASK, SYSTEM, SYSTEM, kext_legal_cpu_mask, ALWAYS)             \
    X(HEARTBEAT, SYSTEM, HEARTBEAT, kext_heartbeat, ALWAYS)                    \
    X(GET_KERN_PGDIR, PTE, PTE, kext_get_kern_pgdir, ALWAYS)                   \
    X(PROCESS_BIND, PROCESS, PROCESS, kext_process_bind, ALWAYS)               \
    X(PROCESS_CREATE, PROCESS, PROCESS, kext_process_create, ALWAYS)           \
    X(PROCESS_DESTROY, PROCESS, PROCESS, kext_process_destroy, ALWAYS)         \
    X(PROCESS_DESTROYALL, PROCESS, PROCESS, kext_process_destroyall, ALWAYS)   \
    X(PROCESS_EXEC, PROCESS, PROCESS, kext_process_exec, ALWAYS)               \
    X(PROCESS_SHUTDOWN, PROCESS, PROCESS, kext_process_shutdown, ALWAYS)       \
    X(PROCESS_STARTUP, PROCESS, PROCESS, kext_process_startup, ALWAYS)         \
    X(QUERY_OBJECT, PROCESS, PROCESS, kext_query_object, ALWAYS)               \
    X(REGISTER_PROC_HOOKS, PROCESS, PROCESS, kext_register_proc_hooks, ALWAYS) \
    X(REPARENT, PROCESS, PROCESS, kext_reparent, ALWAYS)                       \
    X(SELF_PRP, PROCESS, PROCESS, kext_self_prp, ALWAYS)                       \
    X(SIGNAL_DELIVER, NOTIFICATION, NOTIFICATION, kext_signal_deliver, ALWAYS) \
    X(SMP_BRINGUP, SYSTEM, SYSTEM, kext_smp_bringup, ALWAYS)                   \
    X(STACK_CONT, THREAD, THREAD, kext_stack_cont, ALWAYS)                     \
    X(STACK_PURGE, THREAD, THREAD, kext_stack_purge, ALWAYS)                   \
    X(STACK_WAIT_INFO, THREAD, THREAD, kext_stack_wait_info, ALWAYS)           \
    X(THREAD_CTL, THREAD, THREAD, kext_thread_ctl, ALWAYS)                     \
    X(THREAD_TLS, THREAD, THREAD, kext_thread_tls, ALWAYS)                     \
    X(TIMER_DESTROY, TIME, TIME, kext_timer_destroy, ALWAYS)                   \
    X(TRACE, TRACE, TRACE, kext_trace, INSTRUMENTATION)                        \
    X(AS_MEMCPY, VM, VM, kext_as_memcpy, ALWAYS)                               \
    X(REGISTER_POOL_STACK, THREAD, THREAD, kext_register_pool_stack, ALWAYS)   \
    X(QUERY_OBJECT_DONE, PROCESS, PROCESS, kext_query_object_done, ALWAYS)     \
    X(PROC_QUERY, PROCESS, PROCESS, kext_proc_query, ALWAYS)                   \
    X(CHANNEL_HAS_RECEIVERS, IPC, IPC, kext_channel_has_receivers, ALWAYS)     \
    X(MMAP_PHYS_USER, VM, VM, kext_root_mmap_phys_user, ALWAYS)                \
    X(MMAP_ANON_USER, VM, VM, kext_root_mmap_anon_user, ALWAYS)                \
    X(PA_ALLOC_FULL, PA, PA_ALLOC, kext_pa_alloc_full, ALWAYS)                 \
    X(PA_PQ_OP, PA, PA_PQ, kext_pa_pq_op, ALWAYS)                              \
    X(KPAGE_ZERO, PA, PA_ZERO, kext_kpage_zero, ALWAYS)                        \
    X(SELF_ADP, PROCESS, PROCESS, kext_self_adp, ALWAYS)                       \
    X(PROC_SET_SPAWN, PROCESS, PROCESS, kext_proc_set_spawn, ALWAYS)           \
    X(PROC_REGISTER_SYSCHAN, PROCESS, PROCESS, kext_proc_register_syschan,     \
      ALWAYS)                                                                  \
    X(PROC_LIST_CHILDREN, PROCESS, PROCESS, kext_proc_list_children, ALWAYS)   \
    X(PROC_WAIT_FINALIZE, PROCESS, PROCESS, kext_proc_wait_finalize, ALWAYS)   \
    X(PROC_NOZOMBIE_MARK, PROCESS, PROCESS, kext_proc_nozombie_mark, ALWAYS)   \
    X(PROC_EXIT_MARK, PROCESS, PROCESS, kext_proc_exit_mark, ALWAYS)           \
    X(PROC_DESTROY_CHANCONS, PROCESS, PROCESS, kext_proc_destroy_chancons,     \
      ALWAYS)                                                                  \
    X(PROC_DESTROY_FDCONS, PROCESS, PROCESS, kext_proc_destroy_fdcons, ALWAYS) \
    X(PROC_CLEAR_PLS, PROCESS, PROCESS, kext_proc_clear_pls, ALWAYS)           \
    X(PROC_EXIT_FINALIZE, PROCESS, PROCESS, kext_proc_exit_finalize, ALWAYS)   \
    X(PROC_FLAGS_OP, PROCESS, PROCESS, kext_proc_flags_op, ALWAYS)             \
    X(PROC_SET_RLIMIT, PROCESS, PROCESS, kext_proc_set_rlimit, ALWAYS)         \
    X(PROC_CLEAR_LCP, PROCESS, PROCESS, kext_proc_clear_lcp, ALWAYS)           \
    X(PROC_INDEX_TO_PID, PROCESS, PROCESS, kext_proc_index_to_pid, ALWAYS)     \
    X(PROC_SET_OCB_LIST, PROCESS, PROCESS, kext_proc_set_ocb_list, ALWAYS)     \
    X(PROC_CAP_STATS, IPC, IPC, kext_proc_cap_stats, ALWAYS)                   \
    X(PROC_ENDPOINT_CAP, IPC, IPC, kext_proc_endpoint_cap, ALWAYS)             \
    X(PROC_CAP_MINT, PROCESS, PROCESS, kext_proc_cap_mint, ALWAYS)             \
    X(SOUL_STATS, SYSTEM, SYSTEM, kext_soul_stats, ALWAYS)                     \
    X(DEBUG_INJECT, INJECT, INJECT, kext_debug_inject, DEBUG_INJECT)           \
    X(ICACHE_SYNC, PTE, PTE, kext_icache_sync_all, ALWAYS)                     \
    X(PROC_SYSCHAN_DETACH, PROCESS, PROCESS, kext_proc_syschan_detach, ALWAYS) \
    X(MSG_COPY, IPC, IPC, kext_msg_copy, ALWAYS)                               \
    X(EXIT_THREAD_INFO, PROCESS, PROCESS, kext_exit_thread_info, ALWAYS)       \
    X(REPLY_STALE_GEN_REFUSALS, SYSTEM, SYSTEM, kext_reply_stale_gen_refusals, \
      ALWAYS)                                                                  \
    X(KPAGE_MERGE, PA, PA, kext_kpage_merge, ALWAYS)                           \
    X(KPAGE_REFRESH, PTE, PTE, kext_kpage_refresh, ALWAYS)

enum {
#define RTMUX_PRIV_ENUM(id, cap, phase, handler, gate) __KSYS_PRIV_##id,
    RTMUX_PRIV_CALL_LIST(RTMUX_PRIV_ENUM)
#undef RTMUX_PRIV_ENUM
        __KSYS_PRIV_NR
};

/* syscall_priv -- invoke a private kcall by ID.
 *
 * Kernel-side dispatch verifies the ID and the calling process's capability
 * class, then runs the registered handler.
 */
long syscall_priv(int id, void *arg);

#endif /* _KER_PRIV_KCALLS_H */
