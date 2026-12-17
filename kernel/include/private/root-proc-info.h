/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * __KSYS_PRIV_PROC_QUERY layout, shared by kernel/ext/query.c and roottask: the
 * kernel copies process_t fields roottask cannot read (kernel heap is PTE_U=0).
 */

#ifndef _SYS_ROOT_PROC_INFO_H
#define _SYS_ROOT_PROC_INFO_H

#include <sys/types.h>
#include <sys/siginfo.h>
#include <sys/rtmux-core.h> /* struct _cred_info */
#include <sys/resource.h>   /* RLIM_NLIMITS */
#include <cap-table.h>
#include <stdint.h>

typedef struct root_proc_info {
    pid_t pid;
    pid_t parent_pid;
    pid_t pgrp;
    uint32_t flags;
    uint32_t num_active_threads;
    uint32_t num_total_threads;
    uint8_t terming_priority;
    uint8_t process_priority;
    bool may_set_priv_priority;
    bool may_map_phys_ram; /* holds the physical memory authority */

    /* The kernel trace ring, first and last byte, for a holder of the trace
     * authority; both 0 without the authority or a ring.
     */
    uint64_t trace_ring_start;
    uint64_t trace_ring_end;

    /* Session summary. sess_leader is always the session id: that of the system
     * session, roottask, for a process with no session.
     */
    pid_t sess_leader;
    pid_t sess_pgrp;
    int32_t sess_fd;

    void *session; /* roottask-owned session_t, in roottask user VA */
    uintptr_t base_addr;
    uintptr_t boundary_addr;
    uint64_t max_cpu_time;

    /* proc_wait folds a reaped child's times into its parent. */
    uint64_t running_time;
    uint64_t system_time;
    uint64_t kids_running_time;
    uint64_t kids_system_time;

    bool has_memory; /* prp->memory != NULL */
    uint32_t pad2;

    /* Pointers only tested for presence, never dereferenced by the caller. */
    void *sys_chp;
    void *lcp;

    /* Copied under vec_slock, so each soft/hard pair is consistent; written
     * through ProcessSetRlimit.
     */
    unsigned long rlimit_vals_soft[RLIM_NLIMITS];
    unsigned long rlimit_vals_hard[RLIM_NLIMITS];
    void *ocb_list; /* set through process_set_ocb_list */
    siginfo_t siginfo;
    struct _cred_info cred; /* process_t.cred->info */
} root_proc_info_t;

/* The resources PROC_SET_RLIMIT can change, shared so roottask and the kernel
 * agree: CPU (tick), DATA and AS (roottask map time), NTHR (thread create).
 */
static inline int rlimit_settable(int resource)
{
    return resource == RLIMIT_CPU || resource == RLIMIT_DATA ||
           resource == RLIMIT_AS || resource == RLIMIT_NTHR;
}

struct kcall_args_proc_set_rlimit {
    pid_t pid;
    int resource;
    uint64_t cur;
    uint64_t max;
};

/* ret is EOK, or ESRCH if pid is gone; info is a U-mode buffer. */
struct kcall_args_proc_query {
    pid_t pid;
    root_proc_info_t *info;
    int ret;
};

struct kcall_args_proc_cap_stats {
    pid_t pid;
    rtmux_cap_stats_t *stats;
    int ret;
};

struct kcall_args_proc_endpoint_cap {
    pid_t pid;
    uint32_t coid;
    rtmux_cap_t cap;
    uint32_t rights;
    int ret;
};

/* Mint a PROCESS cap over pid into the caller's endpoint_caps; rights is a
 * nonzero subset of RTMUX_CAP_PROCESS_ALL.
 */
struct kcall_args_proc_cap_mint {
    pid_t pid;
    uint32_t rights;
    rtmux_cap_t cap;
    int ret;
};

#endif /* _SYS_ROOT_PROC_INFO_H */
