/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * priv-args.h -- argument blocks of the private kernel calls (priv-calls.h).
 *
 * Roottask fills one in and passes its address to syscall_priv(); the kernel
 * handler reads it and writes the out fields back. Both sides include this one
 * definition, so neither can move a field the other still reads.
 * scripts/check-kcall-layouts.py compares the two images' debug info of every
 * block here.
 */

#ifndef _KER_PRIV_ARGS_H
#define _KER_PRIV_ARGS_H

#include "as.h" /* struct mm_pte_manipulate, struct vaddr_range */

/* Read by the handlers in kernel/ext/as-memcpy.c. */
struct kcall_args_as_memcpy {
    pid_t target_pid;
    void *target_va;    /* user VA in target's as */
    void *roottask_buf; /* kernel-direct-map VA */
    size_t len;
    int direction; /* 0 = read from target, 1 = write to target */
};

struct kcall_args_kpage_zero {
    paddr_t paddr;
    size_t len;
};

struct kcall_args_kpage_merge {
    paddr_t paddr;
    const uint8_t *base;
    const uint8_t *new;
    size_t len;
};

/* Read by the handlers in kernel/ext/cred.c. */
struct kcall_args_cred_get {
    pid_t pid;
    struct _cred_info *cip;
};

struct kcall_args_cred_set {
    pid_t pid;
    struct _cred_info *cip;
};

/* Read by the handlers in kernel/ext/debug.c. */
struct kcall_args_debug_process {
    pid_t pid;
    int tid;
    union rtmux_debug_data *data;
    enum rtmux_debug_request request;
};

struct kcall_args_debug_attach {
    pid_t pid;
    unsigned flags;
};

struct kcall_args_debug_detach {
    pid_t pid;
};

/* Read by the handlers in kernel/ext/exit.c. */
struct kext_destroy_args {
    process_t *prp;
    int id;
    int result;
};

struct kcall_args_proc_destroy_chancons {
    pid_t pid;
    int type_filter; /* TYPE_CHANNEL or TYPE_CONNECTION */
};

struct kcall_args_proc_destroy_fdcons {
    pid_t pid;
};

/* Read by the handlers in kernel/ext/manipulate.c. Roottask's blob
 * (mem/mm-pte.c); state is unused: one page size only.
 */
struct pte_manip {
    struct mm_pte_manipulate data;
    unsigned state;
    uintptr_t mapped;
};

/* Read by the handlers in kernel/ext/mm-xboundary.c. */
struct kcall_args_register_mm {
    struct pa_restrict **restrict_proc_pp;
    struct cpu_mm_as **pgtbl_list_pp;
};

/* Read by the handlers in kernel/ext/pa.c. */
struct kcall_args_pa_init {
    unsigned colors;
    paddr_t last_paddr_out;
    struct pa_restrict *restrict_proc_out;
    struct pa_restrict *restrict_user_out;
    struct vaddr_range system_heap_vaddr_out;
};

struct kcall_args_pa_free_paddr {
    paddr_t p;
    paddr_t s;
    paddr_t resv_size;
};

struct kcall_args_pa_sizes {
    memsize_t used;
    memsize_t free_unreserved;
    memsize_t reserved;
    memsize_t total;
    memsize_t largest_free_run;
    unsigned flags; /* in: PA_SIZES_LARGEST_RUN to have largest_free_run */
};
_Static_assert(sizeof(memsize_t) == sizeof(uint64_t),
               "physical-size query ABI requires 64-bit sizes");
_Static_assert(offsetof(struct kcall_args_pa_sizes, largest_free_run) == 32 &&
                   offsetof(struct kcall_args_pa_sizes, flags) == 40,
               "physical-size query ABI layout changed");
#define PA_SIZES_LARGEST_RUN 1U

/* Read by the handlers in kernel/ext/process.c. */
struct kcall_args_process_create {
    pid_t parent_pid;
    void *lcp;

    int exec; /* the child only carries an exec's new image to its parent */

    /* Written before SETKSTATUS, so roottask never dereferences the new
     * kernel-half process_t.
     */
    struct mm_as *adp_out; /* out: prp->memory, cached by roottask */
    pid_t pid_out;
};

struct kcall_args_process_startup {
    pid_t pid;
    int start;
    uint64_t priv_caps;
};

struct kcall_args_proc_set_spawn {
    pid_t pid;
    uintptr_t initial_ip;
    uintptr_t initial_sp;
    unsigned spawn_flags_in;
    unsigned spawn_flags_out;
};

struct kcall_args_process_exec {
    unsigned op;
    pid_t ppid;         /* BEGIN, COMMIT: the process that called exec */
    int lrcvid;         /* BEGIN, COMMIT: rcvid of the shell's loader thread */
    int crcvid;         /* BEGIN, COMMIT: rcvid of the exec caller */
    pid_t shell_pid;    /* BEGIN, QUIESCE: the shell */
    uint64_t priv_caps; /* COMMIT: authority the new image is started with */
};

struct kcall_args_process_shutdown {
    process_t *prp;
    int exec;
};

struct kcall_args_thread_tls {
    struct _thread_local_storage *tls;
    uintptr_t stackaddr;
    size_t stacksize;
    size_t guardsize;
    uintptr_t esp;
};

struct reparent_args {
    pid_t pid;
};

struct kext_signal_args {
    pid_t pid;
    int signo;
    pid_t sender_pid;
};

/* Read by the handlers in kernel/ext/query.c. */
struct kcall_args_query_object {
    unsigned type;
    unsigned index1;
    int subtype;
    unsigned index2;
    unsigned *next;
    void *objbuf;
    size_t objsize;
    unsigned restarts;
};

struct kcall_args_chan_has_recv {
    pid_t pid;
    int chid;
    int *out;
    int ret;
};

struct kcall_args_proc_register_syschan {
    pid_t pid;
    int chid;
};

struct kcall_args_proc_syschan_detach {
    pid_t pid;
    pid_t sender;  /* out: sender of the last queued signal, 0 if none */
    uint64_t sigs; /* out: bit n is set when signal n was queued */
};

struct kcall_args_proc_list_children {
    pid_t parent_pid;
    pid_t *out_pids;
    size_t max_pids;
    size_t *out_count;
};

struct kcall_args_proc_wait_finalize {
    pid_t child_pid;
    pid_t parent_pid;
    int match;     /* in: WEXITED / WUNTRACED / RTMUX_WTRAPPED / WCONTINUED */
    int ret_match; /* out: possibly downgraded to WNOWAIT */
    int send_term_notification; /* out: 1 if caller should notify term */
    unsigned terming_priority;  /* out: priority of that notification */
};

struct kcall_args_proc_nozombie_mark {
    pid_t pid;
    int signo;
    int code;
    pid_t si_proc_pid;
    int status;
};

struct kcall_args_proc_exit_mark {
    pid_t pid;
    int exit_status;
};

struct kcall_args_proc_index_to_pid {
    unsigned index;
    pid_t pid_out;
};

struct kcall_args_proc_set_ocb_list {
    pid_t pid;
    void *head;
};

struct kcall_args_proc_exit_finalize {
    pid_t pid;
};

struct kcall_args_proc_flags_op {
    pid_t pid;
    uint32_t flags_set;
    uint32_t flags_clear;
    uint32_t flags_after; /* out: new value of prp->flags */
};

struct kcall_args_root_mmap_phys_user {
    paddr_t paddr;
    size_t size;
    int prot;
    uintptr_t vaddr; /* in/out: 0 = let kernel pick; else fixed */
    int ret;
};

struct kcall_args_root_mmap_anon_user {
    size_t size;
    int prot;
    uintptr_t vaddr; /* out: chosen vaddr */
    int ret;
};

/* Read by the handlers in kernel/ext/register.c. */
struct kcall_args_register_pool_stack {
    void *vaddr;
    size_t size;
};

/* Read by the handlers in kernel/ext/stack.c. */
struct kcall_args_stack_cont {
    pid_t pid;
    int tid;
    int err;
    struct _thread_attr *attr;
};

struct kcall_args_stack_wait_info {
    union sigval value;
    pid_t *ppid;
    int *ptid;
    struct _thread_attr *attr;
};

/* Read by the handlers in kernel/ext/trace.c. */
struct kcall_args_trace_args {
    int ev_class;
    int ev_code;
    int iov_cnt;
    iov_t *iovs;
};

/* Read by the handlers in kernel/ext/vaddrinfo.c. */
struct args_vaddrinfo {
    off64_t off;
    paddr_t paddr;
    process_t *prp;
    uintptr_t vaddr;
    struct mm_map *mm;
    int init;
    int found;
    unsigned pg_offset;
    size_t len;
};

/* Read by the handlers in kernel/sync/core.c. */
struct kcall_args_synchash_rem {
    paddr_t addr;
    path_object_t *obp;
    paddr_t start;
    paddr_t end;
    process_t *prp;
    void *vaddr;
};

#endif /* _KER_PRIV_ARGS_H */
