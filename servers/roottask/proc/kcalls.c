/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Roottask-side privileged-call wrappers.
 *
 * Each wrapper packs its arguments into a kernel-call payload and enters the
 * kernel via syscall_priv(kext_*, &args). syscall_priv is the privileged-
 * callback escape: from U-mode roottask the libc weak stub at
 * lib/libc/riscv/syscalls.c traps via ECALL into ksys_call_table[__KSYS_PRIV]
 * -> ksys_priv(act, kap), which checks priv_caps and runs the kext_* body. A
 * caller without the matching cap cannot invoke these handlers, even by
 * guessing the sub-ID.
 *
 * The kext_* bodies live in kernel/ext/{bind,reparent,exit, process}.c; their
 * addresses are resolved against the kernel symbol table by the ELF loader at
 * roottask-load time.
 */

#include "externs.h"
#include "as.h"
#include "root-process.h"

/* Body declarations — defined under kernel/ext/, addresses resolved against the
 * kernel symbol table.
 */

/* process_bind — bind the calling roottask thread to a target process's address
 * space (pid 0 unbinds). Switches the active satp so roottask code can run with
 * the target process's page tables. Parameters:
 *   pid : target process pid, or 0 to unbind
 * Return value: the pid bound (0 after an unbind), or a negative errno.
 */
int process_bind(pid_t pid)
{
    return (int) (syscall_priv(__KSYS_PRIV_PROCESS_BIND, &pid));
}

struct reparent_args {
    pid_t pid;
};

/* process_reparent — reparent a process to pid 1 ("stay resident"). Parameters:
 *   pid : the process, generation included
 * Return value: EOK, or ESRCH when the process is gone, is being destroyed, or
 *               is already being reparented by another call.
 */
int process_reparent(pid_t pid)
{
    struct reparent_args args = {.pid = pid};
    int rc = (int) syscall_priv(__KSYS_PRIV_REPARENT, &args);

    return rc < 0 ? -rc : rc;
}

struct kext_destroy_args {
    process_t *prp;
    int id;
    int result;
};

/* teardown_call — run a teardown kernel extension until it stops asking for a
 * retry. It returns EAGAIN while a thread of the process is held by a
 * message-delivery claim it could not wait out, or is still on its way into a
 * stop; either clears within a transfer, and the other party may need this
 * hart, so sleep rather than yield (a yield only lets equal priorities run).
 * Parameters:
 *   op   : the __KSYS_PRIV_* teardown call
 *   arg  : its argument
 *   what : name for the warning when it keeps waiting
 * Return value: the call's final result.
 */
static int teardown_call(int op, void *arg, const char *what)
{
    static const struct timespec ts = {.tv_sec = 0, .tv_nsec = 1000000};
    unsigned tries = 0;
    int rc;

    while ((rc = (int) syscall_priv(op, arg)) == -EAGAIN) {
        if (++tries % 1000 == 0)
            root_warn("%s: teardown still waiting after %u retries\n", what,
                      tries);
        (void) nanosleep(&ts, NULL);
    }
    return rc;
}

/* process_threads_destroy — one pass at destroying every thread of a process.
 * Parameters:
 *   prp : opaque kernel-VA pointer to the target process, valid under
 *         root_proc_lock
 * Return value: EOK, or EAGAIN when a thread could not be destroyed yet (see
 * teardown_call) and the pass must be made again later; proc_exit_finish makes
 * it, without the process lock.
 */
int process_threads_destroy(process_t *prp)
{
    int rc = (int) syscall_priv(__KSYS_PRIV_EXIT_DESTROY_THREADS, prp);

    return rc < 0 ? -rc : rc;
}

/* process_exit_thread_info — describe the first thread of a dying process at or
 * after slot info->index (kext_exit_thread_info). Parameters:
 *   info : prp (valid under root_proc_lock) and index in; the thread out
 * Return value: EOK, or ESRCH when no thread is left from that slot on.
 */
int process_exit_thread_info(struct kcall_args_exit_thread_info *info)
{
    int rc = (int) syscall_priv(__KSYS_PRIV_EXIT_THREAD_INFO, info);

    return rc < 0 ? -rc : rc;
}

/* process_timer_destroy — destroy one timer of a process. Parameters:
 *   prp : opaque kernel-VA pointer to the target process
 *   id  : timer id to destroy
 * Return value: kernel result of the timer-destroy operation.
 */
int process_timer_destroy(process_t *prp, int id)
{
    struct kext_destroy_args args = {.prp = prp, .id = id};
    syscall_priv(__KSYS_PRIV_TIMER_DESTROY, &args);
    return args.result;
}

/* process_connect_detach — detach one connection of a process. Parameters:
 *   prp  : opaque kernel-VA pointer to the target process
 *   coid : connection id to detach
 * Return value: kernel result of the connection-detach operation.
 */
int process_connect_detach(process_t *prp, int coid)
{
    struct kext_destroy_args args = {.prp = prp, .id = coid};
    syscall_priv(__KSYS_PRIV_CONNECT_DETACH, &args);
    return args.result;
}

struct kcall_args_process_create {
    pid_t parent_pid;
    void *lcp;
    int exec;

    /* Mirrors kernel/ext/process.c::kcall_args_process_create. The kernel
     * writes adp_out and pid_out before SETKSTATUS so the roottask side never
     * has to deref the freshly-created kernel-half process_t.
     */
    struct mm_as *adp_out;
    pid_t pid_out;
};

/* process_create — create a new process under a given parent.
 *
 * The kernel half (kext_process_create) allocates the process_t, sets up its
 * address space, and returns the new pid + as pointer via the kcall_args struct
 * so roottask never dereferences the freshly-created kernel-half process_t.
 * This wrapper then claims the roottask-side per-process slot, inherits parent
 * state (umask), and finishes the roottask-half memory setup via
 * as_mcreate_pid.
 *
 * Parameters:
 *   parent_pid : pid of the creating process
 *   lcp        : loader context to associate with the new process
 *   exec       : non-zero if the child only carries the new image of an exec
 *   out_pid    : if non-NULL, receives the new process's pid (0 on error)
 * Return value: kernel-VA process_t pointer, or (process_t *)-1 on failure.
 */
static process_t *process_create_locked(pid_t parent_pid,
                                        void *lcp,
                                        int exec,
                                        pid_t *out_pid)
{
    struct kcall_args_process_create data;
    process_t *prp;
    pid_t new_pid;

    data.parent_pid = parent_pid;
    data.lcp = lcp;
    data.exec = exec;
    data.adp_out = NULL;
    data.pid_out = 0;

    prp = (process_t *) syscall_priv(__KSYS_PRIV_PROCESS_CREATE, &data);

    /* The raw kcall returns -errno on failure. A valid process pointer is also
     * in the high half, so test the errno range before using pid_out. pid 0 in
     * thread_create would start the loader inside roottask.
     */
    if (!prp || (uintptr_t) prp >= (uintptr_t) -256L) {
        errno = prp ? (int) -(intptr_t) prp : ENOMEM;
        if (out_pid)
            *out_pid = 0;
        return (process_t *) -1;
    }

    /* Claim the roottask-side per-process slot before any code path that writes
     * root_proc(pid)->X. pid + adp come back via the kcall_args struct (kernel
     * writes them before SETKSTATUS), so we never deref the kernel-allocated
     * process_t here.
     */
    new_pid = data.pid_out;
    root_process_init(new_pid, parent_pid);
    root_proc(new_pid)->adp = data.adp_out;

    /* Inherit roottask-side per-process state from the parent. These used to be
     * inherited inside kext_process_create (umask=parent-> umask) but now live
     * in root_process_t, so the kernel can no longer see them. Inheritance is
     * roottask bookkeeping — done here.
     */
    if (parent_pid != 0) {
        root_process_t *parent_tmp = root_proc(parent_pid);
        root_process_t *child_tmp = root_proc(new_pid);
        child_tmp->umask = parent_tmp->umask;

        /* A parent whose slot no longer holds its pid is exiting and has been
         * cleared: the child is contained then, not free. The flag itself is
         * set by the parent's _PROC_PHYS_CONTAIN under its address-space lock,
         * which this path does not take: a spawn racing the seal of a
         * multi-threaded parent gets either state, as it would by running a
         * moment earlier or later.
         */
        child_tmp->phys_contained =
            parent_tmp->pid != parent_pid ||
            __atomic_load_n(&parent_tmp->phys_contained, __ATOMIC_RELAXED);
    }

    /* Kernel mm_mcreate has set up adp + cpu pgdir. Fill in the roottask-half
     * (mm_map_head, anon backing object, rlimits) in root_process_t — as_mmap
     * needs root_proc(pid)->map.{start,end} populated before any user mmap can
     * succeed.
     */
    if (as_mcreate_pid(new_pid) != EOK) {
        /* Roll back via the regular destroy path. The kernel half already has
         * an address space (mm_mcreate), and process destroy asserts it is
         * gone, so shut it down first, under the ROOTTASK_PID write lock that
         * process_create holds, the way proc_exit does. process_destroy_call
         * releases the roottask slot once the kernel half is gone.
         */
        (void) process_destroy_all(new_pid);
        while (process_shutdown(prp, 0) == -1 && errno == EAGAIN)
            ;
        (void) process_destroy_call(new_pid);
        if (out_pid)
            *out_pid = 0;
        return (process_t *) -1;
    }
    if (out_pid)
        *out_pid = new_pid;
    return prp;
}

process_t *process_create(pid_t parent_pid, void *lcp, int exec, pid_t *out_pid)
{
    process_t *prp;
    pid_t pid = 0;

    if (!out_pid)
        out_pid = &pid;

    /* Held across creation so a failed as_mcreate_pid can shut the new address
     * space down; the lock is not recursive, so callers must not hold it.
     */
    proc_wlock_adp(ROOTTASK_PID);
    prp = process_create_locked(parent_pid, lcp, exec, out_pid);
    proc_unlock_adp(ROOTTASK_PID);
    if (prp == (void *) -1 || !prp)
        return prp;

    /* A child starts in its parent's process group and session (a process with
     * no parent, in a group of its own): see proc_pgrp_inherit. Not under the
     * address space lock, which a holder of pgrp_mutex or a slot lock can wait
     * for in turn; the child's first thread is not created yet, so nothing runs
     * in it before this is done.
     */
    if (proc_pgrp_inherit(*out_pid, parent_pid) != EOK) {
        proc_wlock_adp(ROOTTASK_PID);
        (void) process_destroy_all(*out_pid);
        while (process_shutdown(prp, 0) == -1 && errno == EAGAIN)
            ;
        (void) process_destroy_call(*out_pid);
        proc_unlock_adp(ROOTTASK_PID);
        *out_pid = 0;
        errno = EAGAIN;
        return (process_t *) -1;
    }
    return prp;
}

/* process_destroy_all — tear down all of a process's kernel objects.
 * Parameters:
 *   pid : target process pid
 * Return value: EOK on success, errno on failure.
 */
int process_destroy_all(pid_t pid)
{
    return teardown_call(__KSYS_PRIV_PROCESS_DESTROYALL,
                         (void *) (uintptr_t) pid, "process_destroy_all");
}

/* process_destroy_call — destroy the kernel-half process_t and release the
 * roottask-side per-process slot so it can be reused by a future generation.
 * Parameters:
 *   pid : target process pid
 * Return value: EOK on success, errno on failure.
 */
int process_destroy_call(pid_t pid)
{
    int rc;

    /* The kernel refuses (EAGAIN) while a roottask thread is inside a
     * query_object() on this process, or while it is being moved to a new
     * parent (kext_reparent); those windows are short, so yield and retry.
     * Releasing the roottask slot before the kernel half is really gone would
     * strand a live process (see root_proc_lock).
     */
    for (unsigned tries = 0;; tries++) {
        rc = (int) (syscall_priv(__KSYS_PRIV_PROCESS_DESTROY,
                                 (void *) (uintptr_t) pid));
        if ((rc != EAGAIN && rc != -EAGAIN) || tries >= 100000)
            break;
        (void) __sched_yield();
    }

    /* Retries exhausted: the kernel half is still alive, so keep the slot.
     * ESRCH means the pid is stale or another destroy owns the teardown, which
     * may still be running; that destroy releases the slot when it succeeds.
     */
    if (rc == EAGAIN || rc == -EAGAIN)
        root_warn(
            "process destroy: pid %d still refused (EAGAIN) after retries; "
            "left alive\n",
            (int) pid);
    if (rc == EAGAIN || rc == -EAGAIN || rc == ESRCH || rc == -ESRCH)
        return rc;

    /* Release the roottask-side per-process slot once the kernel half is gone.
     * proc_exit has already nulled root/cwd/etc; this just clears the pid tag
     * so the slot is reusable for a future generation.
     */
    root_process_fini(pid);
    return rc;
}

struct kcall_args_process_startup {
    pid_t pid;
    int start;
    uint64_t priv_caps;
};

/* process_startup: fetch (and optionally start) a process's loader context
 * during the spawn handshake. Parameters:
 *   pid       : target process pid
 *   start     : non-zero to actually start the process running
 *   priv_caps : capability set to commit onto the child at start; ignored when
 *               start is zero. Must be a subset of the caller's own caps or the
 *               kernel rejects the start with EPERM.
 * Return value: the process's loader-context pointer, or an encoded
 *   error (NULL / value in [-256, -1]) on failure.
 */
void *process_startup(pid_t pid, int start, uint64_t priv_caps)
{
    struct kcall_args_process_startup data;

    data.pid = pid;
    data.start = start;
    data.priv_caps = priv_caps;
    return (void *) syscall_priv(__KSYS_PRIV_PROCESS_STARTUP, &data);
}

/* Mirrors kernel/ext/process.c::kcall_args_process_exec. */
struct kcall_args_process_exec {
    unsigned op;
    pid_t ppid;
    int lrcvid;
    int crcvid;
    pid_t shell_pid;
    uint64_t priv_caps;
};

/* process_exec — one step of the image swap of an exec (see
 * kernel/ext/process.c). Parameters:
 *   op        : EXEC_BEGIN, EXEC_QUIESCE or EXEC_COMMIT
 *   ppid      : the process that called exec
 *   lrcvid    : rcvid of the loader thread of the shell (BEGIN, COMMIT)
 *   crcvid    : rcvid of the thread that called exec (BEGIN, COMMIT)
 *   shell_pid : the shell, the child the new image was loaded into (BEGIN,
 *               QUIESCE)
 *   priv_caps : authority the new image starts with (COMMIT)
 * Return value: EOK on success, -1 on failure (errno set; EAGAIN means a
 *   thread has yet to leave, call again).
 */
int process_exec(unsigned op,
                 pid_t ppid,
                 int lrcvid,
                 int crcvid,
                 pid_t shell_pid,
                 uint64_t priv_caps)
{
    struct kcall_args_process_exec data;
    int r;

    data.op = op;
    data.ppid = ppid;
    data.lrcvid = lrcvid;
    data.crcvid = crcvid;
    data.shell_pid = shell_pid;
    data.priv_caps = priv_caps;
    r = (int) syscall_priv(__KSYS_PRIV_PROCESS_EXEC, &data);

    /* kcall_err() sets SETKSTATUS(thp, -err): -errno on failure. */
    if (r < 0) {
        errno = -r;
        r = -1;
    }
    return r;
}

/* process_shutdown — release a process's address space.
 *
 * The body (kext_process_shutdown) handles the IPI_TLB_SAFE round-trip inline:
 * it sends the IPI to every remote hart still pointing at the dying as, waits
 * for ipicmds[] to clear, drains in-flight message delivery, then proceeds to
 * mdestroy. The wrapper is therefore the usual syscall_priv + errno-conversion
 * shape, with no per-CPU spin in U-mode that would need ipicmds[] /
 * get_active_thread() (kernel-only).
 *
 * Parameters:
 *   prp  : opaque kernel-VA pointer to the target process
 *   exec : non-zero if shutting down for an exec() image replacement
 * Return value: EOK on success, -1 on failure (errno set; EAGAIN means
 *   a remote hart still holds the as — retry).
 */
struct kcall_args_process_shutdown {
    process_t *prp;
    int exec;
};

int process_shutdown(process_t *prp, int exec)
{
    struct kcall_args_process_shutdown data;
    int r;

    data.prp = prp;
    data.exec = exec;
    r = (int) syscall_priv(__KSYS_PRIV_PROCESS_SHUTDOWN, &data);

    /* kcall_err() sets SETKSTATUS(thp, -err), so syscall_priv returns -errno on
     * failure. Convert to the -1 + errno convention callers expect.
     */
    if (r < 0) {
        errno = -r;
        r = -1;
    }
    return r;
}
