/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef _ROOTTASK_ROOT_PROCESS_H
#define _ROOTTASK_ROOT_PROCESS_H

#include <generated/autoconf.h>
#include <pthread.h>
#include <sys/types.h>
#include <sys/siginfo.h>
#include <private/root-proc-info.h>
#include <stdbool.h>
#include <stdint.h>
#include <cap-table.h>

/* Forward decls. node_t and vector_t are defined in kernel/include/objects.h
 * (roottask pulls that header in for the kernel-half process_t shape). struct
 * wait_entry is roottask-internal, declared in proc/private.h.
 */
struct node_entry;   /* node_t */
struct vector_entry; /* vector_t */
struct wait_entry;
struct proc_mux_lock;       /* servers/roottask/sys/support.c — opaque */
struct conf_entry;          /* servers/roottask/sys/sysconf.c */
struct hwres_process_state; /* servers/roottask/sys/hwres-*.c */

/* Forward decls for the mm fields we hold per-process. Definitions are in
 * servers/roottask/include/as.h and path-object.h.
 */
struct mm_as;
struct mm_map;
union path_object;
typedef union path_object path_object_t;

/* Where proc_terminate's cleanup of a process stands: root_process_t.cleanup.
 */
enum root_cleanup {
    ROOT_CLEANUP_NONE,
    ROOT_CLEANUP_RUNNING,
    ROOT_CLEANUP_DONE
};

#include "mm-map-head.h"

/* The most default-size thread stacks one process keeps cached: two cover a
 * create+join loop and a pair of workers, and bound the memory a process holds
 * for them to two stacks (2 x (512 KiB + guard page)). The cache is a pool of
 * ROOT_STACK_CACHE_PROCS records, not a field of every slot below: roottask's
 * image is carved from the kernel heap, and 4096 slots of cache would cost it
 * 192 KiB.
 */
#define ROOT_STACK_CACHE_MAX 2
#define ROOT_STACK_CACHE_PROCS 64

/* root_process_t
 *
 * Roottask-side per-process state. Fields here used to live in
 * kernel/include/objects.h's "process_t", parked there back when roottask
 * shared the kernel address space. None of these fields are read or written by
 * the kernel; they are entirely roottask-internal state about the process.
 *
 * With the kernel heap mapped PTE_U=0, U-mode roottask cannot dereference a
 * kernel-allocated process_t at all. Moving these fields into a roottask-owned,
 * roottask-VA struct removes one whole class of cross-boundary deref.
 *
 * Storage: a fixed-size array "root_process[]" of ROOT_PROCESS_MAX entries in
 * roottask's BSS, indexed by PINDEX(pid) = (pid & 0xfff). This matches the
 * kernel's PID_MASK in macros.h: every live process has a unique slot index,
 * and slots are reused across pid generations.
 *
 * The "pid" field of each slot is a sanity tag — it stores the full pid (gen |
 * index) of whichever process currently occupies the slot, or 0 when the slot
 * is free. Callers should verify before trusting slot contents on a stale-pid
 * path.
 */
typedef struct root_process_entry {
    pid_t pid; /* full pid; 0 = slot free */
    /* From here to parent_pid the members belong to the slot, not to the
     * process in it: root_process_clear leaves them.
     */
    struct proc_mux_lock *lock; /* roottask-side process mux —
                                 * lazily allocated by acquire_lock
                                 * (see servers/roottask/sys/support.c).
                                 * Was process_t.lock; moved here
                                 * because the lock state is purely
                                 * roottask-managed and the kernel
                                 * never observes it.
                                 */
    /* Address-space rwlock state, used to serialize roottask-side ops on a
     * process's address_t (mmap / munmap / fault / etc.). Used to live in
     * adp->rwlock and adp->fault_owner, but the kernel never observed them —
     * purely roottask-managed coordination. A request that took it may outlive
     * the process, and releasing the slot must not free a lock somebody holds
     * or waits for.
     */
    unsigned rwlock_lock;

    /* Raised as a process claims the slot (proc_slot_tag), and by each exec as
     * it drops the old image's address space and as it installs the new one,
     * under the address-space write lock. A request that let go of that lock
     * can so tell whether the address space it worked on is still there
     * (proc_slot_image_same), even if a later process has the same pid.
     */
    uint32_t exec_gen;
    unsigned long fault_owner; /* write-lock holder serving a fault */

    pid_t parent_pid; /* parent at spawn; stale once
                       * the kernel reparents the child,
                       * so only a fallback for
                       * root_proc_lock_parent
                       */
#ifdef CONFIG_DEBUG_INJECT
    unsigned privatize_frees;
    unsigned fail_undo_split;
    unsigned msync_discard; /* PGRP_DEBUG_MSYNC_DISCARD */
#endif
    struct node_entry *root;       /* roottask namespace root dir */
    struct node_entry *cwd;        /* roottask namespace current dir */
    struct vector_entry *events;   /* proc_event vector */
    struct wait_entry *wap;        /* proc_wait list head */
    struct conf_entry *conf_table; /* sysconf/confstr table head */
    struct hwres_process_state *hwres_state; /* hwres per-process state */
    uint32_t umask; /* file-creation mask — roottask-only */
    /* DMA/MMIO containment: once a process self-restricts (via
     * _PROC_PHYS_CONTAIN) this seals its address space — every further
     * specific-address MAP_PHYS is refused (MAP_ANON DMA buffers are
     * unaffected). Irreversible; roottask-only. Default false => no
     * containment, historic behavior.
     */
    bool phys_contained;

    /* Set at spawn when the image is listed in the bootstrap capability
     * manifest (a system server). kill(-1) skips such processes.
     */
    bool system;

    /* proc_jobctl_orphan_exit has counted this process's exit against the group
     * links it held. Under pgrp_mutex. Kept here, in the padding after system,
     * so the table of every slot does not grow.
     */
    unsigned char orphan_gone;

    /* A stop it reported it was about to take (_JOBCTL_STOPPING) and has not
     * yet continued from: proc_jobctl_orphan_exit counts it as stopped even
     * before the stop takes effect. Read under the process lock; set under it
     * and pgrp_mutex, which orders the stop against an exit's orphan pass, and
     * cleared by the continue under the process lock alone (an exit that still
     * sees it hangs up a process just continued, which is harmless).
     */
    unsigned char jc_stopping;

    /* Address-space content (the user-VA mm_map list, anon backing object,
     * rlimit accounting, temp-map scratch). These fields used to live in struct
     * mm_as (kernel-allocated address_t), where the kernel never read them —
     * see kernel/mm/mcreate.c:24-27, "roottask tracks ranges for user mmap; the
     * kernel has no business in that bookkeeping". With heap PTE_U=0, U-mode
     * roottask cannot deref the kernel-allocated adp at all, so the fields move
     * here. struct mm_as shrinks to just "cpu" (kernel-side pgdir/asid).
     */
    struct mm_map_head map;
    struct {
        uintptr_t vmem;
        uintptr_t data;
        uintptr_t stack;
        uintptr_t memlock;
        uintptr_t rss;
    } rlimit;
    path_object_t *anon;

    /* The memory-handle table: both reached only under memcap.c's mutex,
     * through a slot tagged with the owner. See servers/roottask/mem/memcap.c.
     */
    rtmux_cap_table_t mem_caps;
    rtmux_cap_slot_t *mem_cap_slots;

    /* Cached pointer to the kernel-allocated address_t for this process. The
     * kernel sets this via __KSYS_PRIV_PROCESS_GET_ADP after mcreate; U-mode
     * roottask never DEREFERENCES adp (heap is PTE_U=0) — it just passes the
     * pointer value to kernel extensions (pte_map, pte_prot, …) that need it
     * for adp->cpu.pgdir on the kernel side.
     */
    struct mm_as *adp;

    /* POSIX session / process-group / fault siginfo.
     *
     * These are POSIX policy state — a microkernel has no business looking at
     * them. They lived in process_t back when the proc service and kernel
     * shared an address space and "connect_client_info" could cheaply bundle
     * the session id into its reply; with U-mode roottask that's no longer
     * free, and the RTMux ABI for "_client_info" has dropped "sid" /
     * "BKGND_PGRP" (see connect.c).
     *
     *   pgrp          — POSIX process-group id; default = pid.
     *   session       — roottask-allocated session_t (libc malloc'd).
     *                   Shared between processes via session->links.
     *   siginfo       — fault / exit info reported via wait().  Filled
     *                   on faults (deliver_fault) and exits (proc_exit).
     */
    pid_t pgrp;
    struct session_entry *session;
    siginfo_t siginfo;

    /* The process's place in the group table (proc/group.c): whether it is
     * counted in group pgrp, and which incarnation of that group, so that
     * leaving never takes a count from a later group of the same id. Changed
     * under the group table's lock; pgrp_member is set once the process has
     * entered its first group and cleared when it is reaped.
     */
    uint32_t pgrp_gen;
    unsigned char pgrp_member;

    /* The process has itself replaced its image (exec). The only thing it
     * affects is setpgid, which POSIX refuses from the parent after that; a
     * spawned child that has not exec'd stays movable.
     */
    unsigned char execed;

    /* proc_exit_begin_locked has started this process's exit: the status wait()
     * reports is decided and nobody starts a second one; proc_terminate also
     * sets it, for an exit the kernel began, before its unmap. Written and
     * tested under root_proc_lock(pid); pq_zero also reads it without that
     * lock, with an atomic load, as a hint.
     */
    unsigned char exit_begun;

    /* Where proc_terminate's cleanup of the process stands (enum root_cleanup).
     * Two notices can ask for it: the last thread's, and the reap notice
     * kext_process_destroy posts for a NOZOMBIE or zombie child when its parent
     * is destroyed. Only the first runs the cleanup. Written and tested under
     * root_proc_lock(pid).
     */
    unsigned char cleanup;

    /* The process's SIGCHLD disposition (_JOBCTL_CHLD_* bits), as its libc
     * reports it through _PROC_JOBCTL_STATE; cleared at exec, after which the
     * new image reports what it inherits.
     */
    unsigned char chld_hold;

    /* The process's parent ignored SIGCHLD or set SA_NOCLDWAIT when it began to
     * exit: no wait collects it, and it is reaped once cleaned up. Set under
     * root_proc_lock(pid) before its exit status is visible.
     */
    bool reap_unwaited;

    /* Job control: which of SIGTTIN/SIGTTOU the process blocks or ignores
     * (_JOBCTL_HOLD_* bits), as its libc reports through _PROC_JOBCTL_STATE. A
     * terminal server reads it to choose between EIO and a stop signal.
     */
    uint32_t tty_hold;

    /* Signals sent to the process before its libc registered the system channel
     * they are delivered on (_PROC_SYSCHAN, early in crt0), or that the channel
     * had no room for, and every one sent after those: bit signo of early_sigs
     * is set, and early_sender is the last sender (see signal_post_locked).
     * proc_syschan hands them over in its reply once the channel exists, or
     * when the process registers it again on the kept-signal notice, except a
     * kept SIGKILL, which ends the process instead. Under root_proc_lock(pid).
     * early_sender comes first so that it shares a word with tty_hold.
     */
    pid_t early_sender;
    uint64_t early_sigs;

    /* Executable path saved at _PROC_SPAWN_DEBUG time. Read by:
     *   - servers/roottask/path/procfs.c (DEVCTL_PROC_MAPDEBUG_BASE,
     * /proc/PID/name)
     *   - servers/roottask/mem/as/mapinfo.c (mapdebug path stamp)
     * Stored roottask-side because the path is POSIX namespace state and /proc
     * name readers have to reach it from U-mode. Used to live as
     * "prp->debug_name" in the kernel heap (PTE_U=0 made it unreadable from
     * U-mode roottask); the kernel-side diagnostic readers in shutdown.c /
     * event.c / stall-detector.c gracefully degrade to "?" without it.
     *
     * Lifecycle: strdup'd at spawn time, free'd in root_process_fini. Only
     * touched through the root_proc_name_* helpers below, under their lock.
     */
    char *debug_name;
} root_process_t;

/* 4096 = PID_MASK+1, matching kernel/include/core/macros.h's PINDEX(). Bumping
 * this requires a coordinated bump of PID_MASK on the kernel side.
 */
#define ROOT_PROCESS_MAX 4096
#define ROOT_PINDEX(pid) ((unsigned) (pid) & 0xfff)

extern root_process_t root_process[ROOT_PROCESS_MAX];

/* Resolve a pid to its root_process_t slot.
 *
 * Returns the slot pointer unconditionally; the slot may belong to a different
 * generation if the caller is racing process death.
 */
static inline root_process_t *root_proc(pid_t pid)
{
    return &root_process[ROOT_PINDEX(pid)];
}

/* One past the highest slot a process has ever claimed: a walk of the table
 * ends there. It only grows, and it grows before the slot is tagged, so a walk
 * that asks again at each step meets every process a walk of all slots would.
 * The kernel gives a new process the lowest free index, so this is about the
 * most processes there have been at once.
 */
extern unsigned root_slot_top;

static inline unsigned root_slot_limit(void)
{
    return __atomic_load_n(&root_slot_top, __ATOMIC_ACQUIRE);
}

/* The pid that slot i of root_process[] is tagged with, or 0, read without a
 * lock, for a walk of the table: only a hint, which root_proc_lock(pid)
 * confirms.
 */
static inline pid_t root_slot_pid(unsigned i)
{
    return __atomic_load_n(&root_process[i].pid, __ATOMIC_RELAXED);
}

/* cleanup of pid's slot (enum root_cleanup) read without root_proc_lock(pid),
 * as a hint.
 */
static inline unsigned char root_proc_cleanup(pid_t pid)
{
    return __atomic_load_n(&root_proc(pid)->cleanup, __ATOMIC_RELAXED);
}

/* exit_begun of pid's slot read without root_proc_lock(pid), as a hint: an
 * atomic load, so that it pairs with the locked write.
 */
static inline bool root_proc_exit_begun(pid_t pid)
{
    return __atomic_load_n(&root_proc(pid)->exit_begun, __ATOMIC_RELAXED);
}

/* Make sep the session of p and return the one it replaced, whose link passes
 * to the caller: every store of the pointer goes through this. Under the same
 * lock as the swap: whether p's session holds a terminal (its leader in *sid),
 * and the record of its foreground group.
 */
bool root_session_tty(const root_process_t *p, pid_t *sid);
void root_session_set_fg(const root_process_t *p, pid_t pgrp, bool bound);
struct session_entry *root_session_swap(root_process_t *p,
                                        struct session_entry *sep);

/* The lock of every slot's siginfo record (root-process.c), and a wait's take
 * of a stop or continue record under it.
 */
void root_proc_record_lock(void);
void root_proc_record_unlock(void);
bool root_proc_record_take(pid_t pid, int code, siginfo_t *out);

/* The one rule for a process group: a process that joined none is in its own.
 */
pid_t root_process_pgrp(const root_process_t *p);

void root_process_init(pid_t pid, pid_t parent_pid); /* claim slot at create */
void root_process_boot_session(pid_t pid); /* give pid a session it leads */

/* Release the slot at destroy; the caller drops the session returned. */
struct session_entry *root_process_fini(pid_t pid);
void proc_slot_tag(root_process_t *tmp, pid_t pid); /* vm-support.c */
void proc_slot_new_image(pid_t pid);                /* vm-support.c */
void proc_slot_hold(pid_t pid,
                    unsigned which,
                    unsigned bits,
                    int rcvid); /* vm-support.c */
void memcap_process_fini(root_process_t *tmp);
void proc_wait_free_slot(root_process_t *tmp); /* proc/wait.c */
void proc_wait_boot(void);                     /* proc/wait.c */
unsigned proc_wait_entries(void);              /* proc/wait.c */

/* debug_name access. Spawn, exec and slot release replace or free the name
 * while /proc readers run on other threads, so every access goes through these
 * under one lock; readers get a private copy.
 *   root_proc_name_set  : install <name> (owned from now on, may be NULL) and
 *                         free the old one
 *   root_proc_name_move : hand src's name to dst, freeing dst's old one
 *   root_proc_name_dup  : a malloc'd copy, or NULL when unnamed or out of
 * memory root_proc_name_copy : copy into buf (truncating to size); false if
 * unnamed
 */
void root_proc_name_set(root_process_t *tmp, char *name);
void root_proc_name_move(root_process_t *dst, root_process_t *src);
char *root_proc_name_dup(pid_t pid);
bool root_proc_name_copy(pid_t pid, char *buf, size_t size);

/* root_proc_info_t — see kernel/include/private/root-proc-info.h for the shared
 * struct layout. Populated by process_query_info (a PRIV kernel extension that
 * copies the requested fields out kernel-side).
 *
 * Not every process_t field is mirrored — only the ones roottask code paths
 * actually inspect. When a new field is needed, add it to the struct and to
 * kext_proc_query() in kernel/ext/query.c; never expose the raw kernel pointer.
 *
 * The snapshot is consistent at the moment of the kernel extension call.
 * Callers holding root_proc_lock(pid) get the snapshot they expect; callers
 * that don't lock may race with concurrent kernel updates to flags, threads,
 * etc.
 *
 * Returns EOK on success or ESRCH if the pid no longer maps to a live
 * process_t.
 */
int process_query_info(pid_t pid, root_proc_info_t *info);
void root_process_query_policy(pid_t pid, root_proc_info_t *info);

/* Kernel object-pool gauges for /sys/kstats; see
 * kernel/include/private/kstats.h.
 */
struct kcall_args_soul_stats;
int soul_stats(struct kcall_args_soul_stats *args);

#ifdef CONFIG_DEBUG_INJECT
/* A debug gate: an armed pid is held at each of its gates (1 to gates) it
 * reaches until a test opens that gate or PROC_GATE_MS pass (proc_gate_*,
 * proc/exit.c).
 */
struct proc_gate {
    int gates;
    _Atomic pid_t pid;
    _Atomic int reached;
    _Atomic int open;
    _Atomic bool timed_out;
};
#endif

#endif /* _ROOTTASK_ROOT_PROCESS_H */
