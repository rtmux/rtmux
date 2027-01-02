/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * Backing storage for the process slots — the roottask-side per-process state
 * that holds fields previously parked in the kernel-half process_t (root, cwd,
 * events, wap).
 *
 * See servers/roottask/include/root-process.h for the rationale.
 */

#include <stdbool.h>
#include <stddef.h>
#include <string.h>
#include <stdlib.h>   /* free() — for tmp->debug_name */
#include <sys/mman.h> /* PROT_* for roottask_mmap_anon_user */
#include "externs.h"
#include "root-process.h"
#include "root-mutex.h"

/* The first chunk, for roottask's own slot and the system's first processes:
 * boot has no allocator yet when it claims that slot.
 */
static root_process_t root_process_first[ROOT_CHUNK_SLOTS];
root_process_t *root_process_chunk[ROOT_CHUNKS];
root_process_t root_process_absent;

unsigned root_slot_top;

/* Serializes slot init against slot fini. The kernel frees a pid's index when
 * it destroys the process, which is before roottask calls root_process_fini for
 * it, so a new process can be created at the same index (pid + 4096) while the
 * old generation's fini is still running. Without this lock that fini, having
 * already seen its own tag, clears the slot out from under the new process's
 * init and leaves a live process whose roottask tag is 0.
 */
static pthread_mutex_t slot_lock = PTHREAD_MUTEX_INITIALIZER;

/* Guards every root_process_t.session pointer, and so the life of a session
 * reached through a slot: a leaf lock, so that a reader may hold any other
 * lock, and nothing is taken under it. Each store goes through
 * root_session_swap, or root_process_clear for a released slot, and the link a
 * slot held on the session it replaced is dropped only after the store, so a
 * session read under this lock is alive until it is released. The session's own
 * fields are kept consistent by pgrp_mutex and the terminal claim, not by this
 * lock. Process queries cannot take slot_lock instead: teardown holds it while
 * it frees memory objects, whose locks a query's caller may hold. Every process
 * query takes it, so it inherits priority (root_process_init, for roottask's
 * slot) like pgrp_mutex: a real-time client's query must not wait out a
 * preempted lower-priority holder.
 */
static pthread_mutex_t session_lock = PTHREAD_MUTEX_INITIALIZER;

/* Guards every root_process_t.siginfo, the status a wait reports: a leaf lock,
 * taken for each write of it and for a wait's check-and-take of a stop or
 * continue, which holds only the parent's lock while the writers hold the
 * child's. It inherits priority as session_lock does.
 */
static pthread_mutex_t record_lock = PTHREAD_MUTEX_INITIALIZER;

void root_proc_record_lock(void)
{
    root_mutex_lock(&record_lock);
}

void root_proc_record_unlock(void)
{
    pthread_mutex_unlock(&record_lock);
}

/* Take pid's stop or continue record, code: true, with it in *out, if it is
 * still the record, cleared as reported (a stop or continue is reported once);
 * false if another (the exit's, a later stop or continue, or one of a later
 * process in the slot: si_pid names the whole pid) replaced it.
 */
bool root_proc_record_take(pid_t pid, int code, siginfo_t *out)
{
    siginfo_t *si = &root_proc(pid)->siginfo;
    bool same;

    root_mutex_lock(&record_lock);
    same = si->si_signo == SIGCHLD && si->si_code == code && si->si_pid == pid;
    if (same) {
        *out = *si;
        si->si_signo = 0;
    }
    pthread_mutex_unlock(&record_lock);
    return same;
}

/* Guards every root_process_t.debug_name pointer; a leaf lock (nothing else is
 * taken while it is held).
 */
static pthread_mutex_t name_lock = PTHREAD_MUTEX_INITIALIZER;

void root_proc_name_set(root_process_t *tmp, char *name)
{
    char *old;

    pthread_mutex_lock(&name_lock);
    old = tmp->debug_name;
    tmp->debug_name = name;
    pthread_mutex_unlock(&name_lock);
    free(old);
}

void root_proc_name_move(root_process_t *dst, root_process_t *src)
{
    char *old;

    pthread_mutex_lock(&name_lock);
    old = dst->debug_name;
    dst->debug_name = src->debug_name;
    src->debug_name = NULL;
    pthread_mutex_unlock(&name_lock);
    free(old);
}

char *root_proc_name_dup(pid_t pid)
{
    root_process_t *tmp = root_proc(pid);
    char *copy = NULL;

    pthread_mutex_lock(&name_lock);
    if (tmp->debug_name)
        copy = strdup(tmp->debug_name);
    pthread_mutex_unlock(&name_lock);
    return copy;
}

bool root_proc_name_copy(pid_t pid, char *buf, size_t size)
{
    root_process_t *tmp = root_proc(pid);
    bool named;

    pthread_mutex_lock(&name_lock);
    named = tmp->debug_name != NULL;
    if (named && size > 0) {
        const char *nul = memchr(tmp->debug_name, '\0', size - 1);
        size_t n = nul ? (size_t) (nul - tmp->debug_name) : size - 1;

        memcpy(buf, tmp->debug_name, n);
        buf[n] = '\0';
    }
    pthread_mutex_unlock(&name_lock);
    return named;
}

#ifdef CONFIG_DEBUG_INJECT
static void root_process_query_stall_reach(pid_t pid);

/* Take session_lock for an operation on pid's slot. A debug image first tries
 * it, so that one which finds a stalled query of pid holding it is noted.
 */
static void session_lock_for(pid_t pid)
{
    if (pthread_mutex_trylock(&session_lock) == EOK)
        return;
    root_process_query_stall_reach(pid);
    root_mutex_lock(&session_lock);
}
#else
#define session_lock_for(pid) root_mutex_lock(&session_lock)
#endif

/* Make sep the session of p, and return the one it had, whose link passes to
 * the caller.
 */
session_t *root_session_swap(root_process_t *p, session_t *sep)
{
    session_t *old;

    session_lock_for(p->pid);
    old = p->session;
    p->session = sep;
    pthread_mutex_unlock(&session_lock);
    return old;
}

/* Zero the slot of pid, whose tag the caller has already cleared
 * (proc_slot_tag, the one way the tag changes), from parent_pid on: what lies
 * before it is the tag and the members that belong to the slot. The session
 * pointer is taken in the same hold of session_lock, so it goes only after the
 * tag: a query that still finds the tag finds the owner's session with its
 * group.
 *
 * Returns that session, whose link passes to the caller.
 */
static session_t *root_process_clear(root_process_t *tmp, pid_t pid)
{
    size_t head = offsetof(root_process_t, parent_pid);
    session_t *sep;

    session_lock_for(pid);
    sep = tmp->session;
    root_mutex_lock(&record_lock); /* siginfo goes with the rest */
    memset((char *) tmp + head, 0, sizeof(*tmp) - head);
    pthread_mutex_unlock(&record_lock);
    pthread_mutex_unlock(&session_lock);
    return sep;
}

/* Transfer the old generation's session reference to the caller while slot_lock
 * still protects the tag. Terminal release may send IPC and runs after the
 * caller unlocks.
 */
static session_t *root_process_release(root_process_t *tmp)
{
    pid_t pid = tmp->pid;

    root_proc_name_set(tmp, NULL);
    proc_pgrp_reap(pid);
    memcap_process_fini(tmp);
    proc_wait_free_slot(tmp);
    proc_slot_tag(tmp, 0);
    return root_process_clear(tmp, pid);
}

#ifdef CONFIG_DEBUG_INJECT
/* Whether a new chunk is refused its memory, and whether one was since the last
 * arm (_PROC_JOBCTL_DEBUG, PGRP_DEBUG_SLOT_CHUNK_FAIL).
 */
static _Atomic bool chunk_fail, chunk_failed;

/* Refuse memory to every new chunk (1) until disarmed (0), or with -1 ask
 * whether one was refused since: EOK if so, EBUSY if not.
 */
int root_process_chunk_fail_arm(int arg)
{
    if (arg == -1)
        return atomic_load(&chunk_failed) ? EOK : EBUSY;
    if (arg != 0 && arg != 1)
        return EINVAL;
    if (arg)
        atomic_store(&chunk_failed, false);
    atomic_store(&chunk_fail, arg != 0);
    return EOK;
}

static bool chunk_refused(void)
{
    if (!atomic_load(&chunk_fail))
        return false;
    atomic_store(&chunk_failed, true);
    return true;
}
#else
#define chunk_refused() false
#endif

/* Add the chunk of slot i if it is missing. The memory comes straight from the
 * kernel, not from roottask's fixed heap, which 4096 processes would fill, and
 * takes no lock of roottask: process creation calls this with roottask's
 * address space locked for writing, which also makes it the only caller at a
 * time.
 * Return value: EOK, or ENOMEM with the chunk still missing.
 */
static int root_process_chunk_get(unsigned i)
{
    root_process_t **entry = &root_process_chunk[i / ROOT_CHUNK_SLOTS];
    size_t size = sizeof root_process_first;
    uintptr_t va = (uintptr_t) root_process_first;

    if (*entry)
        return EOK;
    if (i >= ROOT_CHUNK_SLOTS) {
        if (chunk_refused() ||
            roottask_mmap_anon_user(size, PROT_READ | PROT_WRITE, &va) != EOK)
            return ENOMEM;
        memset((void *) va, 0, size);
    }
    __atomic_store_n(entry, (root_process_t *) va, __ATOMIC_RELEASE);
    return EOK;
}

/* Claim and initialize the process slot for a pid.
 *
 * Clears any stale state left by a previous generation and records the pid and
 * its parent. Parameters:
 *   pid        : the process id whose slot to initialize
 *   parent_pid : the parent's pid (0 for roottask itself)
 * Return value: EOK, or ENOMEM when the slot has no memory and is not claimed
 * (never for roottask itself).
 */
int root_process_init(pid_t pid, pid_t parent_pid)
{
    root_process_t *tmp;

    /* Boot claims roottask's slot first, before anything has taken
     * session_lock: make it inherit priority then, not over a lock in use.
     */
    if (pid == ROOTTASK_PID) {
        root_mutex_init_pi(&session_lock);
        root_mutex_init_pi(&record_lock);
        proc_wait_boot();
    }

    session_t *sep = NULL;
    int status = root_process_chunk_get(ROOT_PINDEX(pid));

    if (status != EOK)
        return status;
    tmp = root_proc(pid);

    /* Wipe stale process state; the proc-mux lock belongs to the slot. A
     * previous generation whose fini has not run yet leaves its group first, or
     * its count would never end.
     */
    pthread_mutex_lock(&slot_lock);
    if (tmp->pid)
        sep = root_process_release(tmp);
    if (ROOT_PINDEX(pid) >= root_slot_top)
        __atomic_store_n(&root_slot_top, ROOT_PINDEX(pid) + 1,
                         __ATOMIC_RELEASE);
    proc_slot_tag(tmp, pid);
    tmp->parent_pid = parent_pid;
    tmp->pgrp = pid;
    pthread_mutex_unlock(&slot_lock);
    if (sep)
        proc_session_unref(sep);
    return EOK;
}

/* The process group of p. A slot starts in its own group (root_process_init),
 * so the pid fallback only covers a slot that was never initialized.
 */
pid_t root_process_pgrp(const root_process_t *p)
{
    return p->pgrp ? p->pgrp : p->pid;
}

/* The session id of p: its session's leader, or the system session's, which
 * roottask leads, for a process with no session (none has one after startup:
 * boot gives roottask that session and every process inherits one,
 * root_process_boot_session). root_process_query_policy applies the same rule
 * to root_proc_info_t.sess_leader, so getsid, setpgid, kill and the job-control
 * checks cannot disagree.
 */
static pid_t root_session_leader(const root_process_t *p)
{
    pid_t sid;

    root_mutex_lock(&session_lock);
    sid = p->session ? p->session->leader : ROOTTASK_PID;
    pthread_mutex_unlock(&session_lock);
    return sid;
}

/* Whether p's session holds a terminal; its leader in *sid when it does. */
bool root_session_tty(const root_process_t *p, pid_t *sid)
{
    bool bound;

    root_mutex_lock(&session_lock);
    bound = p->session && p->session->fd >= 0;
    if (bound)
        *sid = p->session->leader;
    pthread_mutex_unlock(&session_lock);
    return bound;
}

/* Record pgrp as the foreground group of p's session; with bound, only if the
 * session still holds a terminal.
 */
void root_session_set_fg(const root_process_t *p, pid_t pgrp, bool bound)
{
    root_mutex_lock(&session_lock);
    if (p->session && (!bound || p->session->fd >= 0))
        p->session->pgrp = pgrp;
    pthread_mutex_unlock(&session_lock);
}

/* Report the session and process group ids of process pid, read together under
 * slot_lock. Both are left alone for a process that no longer owns its slot.
 */
void root_process_ids(pid_t pid, pid_t *sid, pid_t *pgrp)
{
    const root_process_t *p = root_proc(pid);

    pthread_mutex_lock(&slot_lock);
    if (p->pid == pid) {
        *sid = root_session_leader(p);
        *pgrp = root_process_pgrp(p);
    }
    pthread_mutex_unlock(&slot_lock);
}

/* The parent process pid was created for, as root_process_init recorded it,
 * read under slot_lock; 0 for a process that no longer owns its slot. Stale
 * once the kernel reparents pid (when that parent is reaped), so only a filter
 * that the caller confirms against the kernel's record.
 */
pid_t root_process_parent(pid_t pid)
{
    const root_process_t *p = root_proc(pid);
    pid_t ppid = 0;

    if (pid <= 0)
        return 0;
    pthread_mutex_lock(&slot_lock);
    if (p->pid == pid)
        ppid = p->parent_pid;
    pthread_mutex_unlock(&slot_lock);
    return ppid;
}

#ifdef CONFIG_DEBUG_INJECT
#include <limits.h>
#include <pthread.h>
#include <stdbool.h>
#include <time.h>

/* PGRP_DEBUG_QUERY_STALL state, under query_stall_mutex: the armed pid, or 0,
 * and the process that armed it; the pid and thread of the query that claimed
 * the arm; and the pid of the last query that stalled, whether it still does,
 * whether it holds session_lock while it does, and whether the reap reached the
 * slot meanwhile: an operation on the slot found session_lock taken while the
 * stall held it, or the stall saw the session change. A claim names one thread,
 * of a request from the arming process, so no other query of the pid, such as
 * the exit cleanup's, takes the stall.
 */
static pthread_mutex_t query_stall_mutex = PTHREAD_MUTEX_INITIALIZER;
static pid_t query_stall_armed, query_stall_armer;
static pid_t query_stall_claimed;
static pthread_t query_stall_claimer;
static pid_t query_stall_taken;
static bool query_stall_active, query_stall_locked, query_stall_reached;

int root_process_query_stall_arm(int arg, pid_t caller)
{
    int rc = EOK;

    if (arg == INT_MIN)
        return EINVAL;
    pthread_mutex_lock(&query_stall_mutex);
    if (arg < 0) {
        if (query_stall_taken != -arg)
            rc = EBUSY;
        else if (query_stall_active)
            rc = EINPROGRESS;
        else if (!query_stall_reached)
            rc = EALREADY;
    } else {
        query_stall_claimed = 0;
        query_stall_taken = 0;
        query_stall_reached = false;
        query_stall_armed = (pid_t) arg;
        query_stall_armer = caller;
    }
    pthread_mutex_unlock(&query_stall_mutex);
    return rc;
}

/* Claim an arm for pid for the calling thread, which is about to query pid for
 * a request from process client.
 */
void root_process_query_stall_claim(pid_t pid, pid_t client)
{
    pthread_mutex_lock(&query_stall_mutex);
    if (pid && query_stall_armed == pid && query_stall_armer == client) {
        query_stall_armed = 0;
        query_stall_claimed = pid;
        query_stall_claimer = pthread_self();
    }
    pthread_mutex_unlock(&query_stall_mutex);
}

/* Note that an operation on pid's slot found session_lock taken: during a stall
 * of a query of pid that holds the lock, the stall is what holds it.
 */
static void root_process_query_stall_reach(pid_t pid)
{
    pthread_mutex_lock(&query_stall_mutex);
    if (query_stall_active && query_stall_locked && query_stall_taken == pid)
        query_stall_reached = true;
    pthread_mutex_unlock(&query_stall_mutex);
}

/* Stall the claiming thread's query of pid between its read of the session and
 * its reads through it, until p's session changes or two seconds pass: a slot
 * teardown in that window is what clearing the session under a reader would
 * show, and ending on the change makes the reads that follow land after it. The
 * stall holds session_lock, so a teardown that takes it waits out the bound, as
 * does every other query and session change.
 */
static void root_process_query_stall(pid_t pid,
                                     const root_process_t *p,
                                     bool locked)
{
    session_t *seen = __atomic_load_n(&p->session, __ATOMIC_RELAXED);
    struct timespec now, end;
    bool mine;

    pthread_mutex_lock(&query_stall_mutex);
    mine = pid && query_stall_claimed == pid &&
           query_stall_claimer == pthread_self();
    if (mine) {
        query_stall_claimed = 0;
        query_stall_taken = pid;
        query_stall_active = true;
        query_stall_locked = locked;
    }
    pthread_mutex_unlock(&query_stall_mutex);
    if (!mine)
        return;

    /* Nap on the raw timer, not nanosleep, which registers an interruptible
     * wait that may take libc's signal lock under this leaf lock.
     */
    (void) clock_gettime(CLOCK_MONOTONIC, &end);
    end.tv_sec += 2;
    do {
        uint64_t ns = 10000000ULL;

        (void) __timer_timeout_r(CLOCK_MONOTONIC, RTMUX_TIMEOUT_NANOSLEEP, NULL,
                                 &ns, NULL);
        (void) clock_gettime(CLOCK_MONOTONIC, &now);
    } while (__atomic_load_n(&p->session, __ATOMIC_RELAXED) == seen &&
             (now.tv_sec < end.tv_sec ||
              (now.tv_sec == end.tv_sec && now.tv_nsec < end.tv_nsec)));
    pthread_mutex_lock(&query_stall_mutex);
    if (__atomic_load_n(&p->session, __ATOMIC_RELAXED) != seen)
        query_stall_reached = true;
    query_stall_active = false;
    pthread_mutex_unlock(&query_stall_mutex);
}
#else
#define root_process_query_stall(pid, p, locked) ((void) 0)
#endif

/* Fill info's process-group, siginfo and session fields for process pid from
 * its slot. The session is read, and read through, under session_lock, so it
 * cannot be swapped out and freed in between, by the slot's teardown or by
 * setsid. A process that no longer owns its slot is reported in its own group
 * of the system session, as by root_session_link_of.
 */
void root_process_query_policy(pid_t pid, root_proc_info_t *info)
{
    const root_process_t *p = root_proc(pid);
    session_t *sep = NULL;

    info->pgrp = pid;
    info->sess_leader = ROOTTASK_PID;
    info->sess_pgrp = 0;
    info->sess_fd = -1;
    session_lock_for(pid);
    if (__atomic_load_n(&p->pid, __ATOMIC_RELAXED) == pid) {
        info->pgrp = root_process_pgrp(p);

        /* Most processes have no record: skip the lock for them. One written
         * after this load was written after the query, too.
         */
        if (__atomic_load_n(&p->siginfo.si_signo, __ATOMIC_RELAXED) != 0) {
            root_mutex_lock(&record_lock);
            if (p->siginfo.si_signo != 0)
                info->siginfo = p->siginfo;
            pthread_mutex_unlock(&record_lock);
        }
        sep = p->session;
    }
    root_process_query_stall(pid, p, true);
    if (sep) {
        info->sess_leader = sep->leader;
        info->sess_pgrp = sep->pgrp;
        info->sess_fd = sep->fd;
    }
    pthread_mutex_unlock(&session_lock);
}

/* Take one link on the session of process pid, and report its session id, in
 * one hold of slot_lock, which keeps the group and the session of one owner of
 * the slot together; session_lock keeps the session from being freed between
 * the read and the link. A process that no longer owns its slot, or has no
 * session, is in the system session: NULL, and *sid is roottask's; its group is
 * then its own pid. The caller drops the link with proc_session_unref.
 */
session_t *root_session_link_of(pid_t pid, pid_t *sid, pid_t *pgid)
{
    root_process_t *p = root_proc(pid);
    session_t *sep = NULL;

    *sid = ROOTTASK_PID;
    *pgid = pid;
    pthread_mutex_lock(&slot_lock);
    if (p->pid == pid) {
        /* The group and the session of one owner of the slot, read together. */
        *pgid = root_process_pgrp(p);
        root_mutex_lock(&session_lock);
        if ((sep = p->session)) {
            *sid = sep->leader;
            (void) atomic_add_value(&sep->links, 1);
        }
        pthread_mutex_unlock(&session_lock);
    }
    pthread_mutex_unlock(&slot_lock);
    return sep;
}

/* The system session. It is static, so that creating it cannot fail and no
 * process is ever without a session object. One link is roottask's own; the
 * other is never dropped, so that an unbalanced release cannot free a static
 * object. Roottask never exits, so it is never freed.
 */
static session_t boot_session;

/* Make pid the leader of the system session and of its own group, with no
 * controlling terminal; its children inherit both. Boot does this for roottask,
 * so that the session exists before any process is created; the leader's
 * SLEADER flag is not set, because roottask never calls setsid or setpgid.
 */
void root_process_boot_session(pid_t pid)
{
    root_process_t *tmp = root_proc(pid);

    boot_session.links = 2; /* roottask's, and one that is never dropped */
    boot_session.leader = pid;
    boot_session.pgrp = boot_session.fd = -1;
    (void) root_session_swap(tmp, &boot_session);
    if (proc_pgrp_boot(pid) != EOK)
        crash();
}

/* Release the process slot for a pid.
 *
 * Idempotent: only clears the slot if it still claims this pid, so a double
 * destroy (or a slot already reused) is harmless. Parameters:
 *   pid : the process id whose slot to release
 * Return value: the session the slot named, whose link the caller drops with
 * proc_session_unref once it holds no process lock, or NULL.
 */
session_t *root_process_fini(pid_t pid)
{
    root_process_t *tmp = root_proc(pid);
    session_t *sep = NULL;

    /* Idempotent: callers (proc_exit) sometimes hit the destroy path twice on a
     * swap-during-exit sequence. Only clear if the slot still claims this pid;
     * stale entries belong to whoever took over the slot.
     */
    pthread_mutex_lock(&slot_lock);
    if (tmp->pid == pid)
        sep = root_process_release(tmp);
    pthread_mutex_unlock(&slot_lock);
    return sep;
}
