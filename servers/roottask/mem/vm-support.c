/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <sys/procmsg.h>
#include "as.h"
#include "root-process.h"

/* RUSH3: Should we stick with the one condvar, or have one per as? RUSH3:
 * Having only one reduces the number of sync objects that the RUSH3: kernel has
 * to keep track of, at the cost of possibly more roottask RUSH3: threads waking
 * up when we pthread_cond_broadcast(). On the other RUSH3: hand, we probably
 * don't have too many times where we have multiple RUSH3: threads blocked
 * waiting for multiple as_regions.
 */

/* RUSH3: However, if we _do_ use one condvar per as, we can keep track RUSH3:
 * if there are any threads requesting R/W locks (similar to RUSH3:
 * _PROMOTE_REQ) and use that information in the unlock code to RUSH3: sometimes
 * do a pthread_cond_signal() rather than broadcast RUSH3: (when there are write
 * requests, but no read). That would allow us RUSH3: to avoid waking up a whack
 * of threads for no purpose.
 */

/* Static mutex: PRIO_NONE until kernel turnstiles provide real PI. */
static pthread_mutex_t mm_mux = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t mm_cond = PTHREAD_COND_INITIALIZER;

static void mm_mutex_lock_checked(const char *op,
                                  pid_t pid,
                                  root_process_t *tmp)
{
    int r = pthread_mutex_lock(&mm_mux);

    if (r != EOK) {
        root_err(
            "%s: pthread_mutex_lock(mm_mux) pid=%d r=%d owner=%lx "
            "tls_owner=%lx count=%lx rwlock=%x\n",
            op, (int) pid, r, mm_mux.owner, __tls()->__owner, mm_mux.count,
            tmp ? tmp->rwlock_lock : 0);
        crash();
    }
}

/* R/W lock we use a single 32-bit unsigned for this. the bottom 28 bits are
 * used as reader count top bits are a writer lock and promotion request
 *
 * The lock makes no attempt at fairness, and probably should not be used for
 * heavily contested resources.
 */

#define _RLOCK_MASK 0x0fffffffU
#define _WLOCK_BIT 0x10000000U
#define _PROMOTE_REQ 0x20000000
#define _PENDING 0x80000000U


/* Address-space rwlock primitives.
 *
 * The lock state (rwlock_lock + fault_owner) is pure roottask state and lives
 * in root_process_t; the kernel only inspects the page directory and never
 * observes these locks.
 *
 * Functions take pid_t directly — every caller has the pid in scope from the
 * surrounding root_proc_lock.
 */

/* Acquire a read lock on a process's address space.
 *
 * Waits while a writer holds the lock, then bumps the reader count. Parameters:
 *   pid : process whose address-space rwlock to acquire
 * Return value: 0 on success.
 */
int rdecl proc_rlock_adp(pid_t pid)
{
    root_process_t *tmp = root_proc(pid);
    int r;

    mm_mutex_lock_checked("proc_rlock_adp", pid, tmp);
    /* RUSH3: Should this wait for the _PROMOTE_REQ bit to be off as well? */
    while (tmp->rwlock_lock & _WLOCK_BIT) {
        tmp->rwlock_lock |= _PENDING;
        r = pthread_cond_wait(&mm_cond, &mm_mux);
        CRASHCHECK(r != EOK);
        CRASHCHECK((mm_mux.owner & ~RTMUX_SYNC_WAITING) != __tls()->__owner);
    }

    tmp->rwlock_lock++;
    if (tmp->rwlock_lock & _WLOCK_BIT)
        crash();

    CRASHCHECK((mm_mux.owner & ~RTMUX_SYNC_WAITING) != __tls()->__owner);
    r = pthread_mutex_unlock(&mm_mux);
    CRASHCHECK(r != EOK);
    return 0;
}


/* Acquire a write lock on a process's address space.
 *
 * Waits until the lock is fully unlocked (no readers, no writer), then takes
 * the writer bit. Parameters:
 *   pid : process whose address-space rwlock to acquire
 * Return value: 0 on success.
 */
int rdecl proc_wlock_adp(pid_t pid)
{
    root_process_t *tmp = root_proc(pid);
    int r;

    mm_mutex_lock_checked("proc_wlock_adp", pid, tmp);
    while (tmp->rwlock_lock != 0) {
        tmp->rwlock_lock |= _PENDING;
        r = pthread_cond_wait(&mm_cond, &mm_mux);
        CRASHCHECK(r != EOK);
        CRASHCHECK((mm_mux.owner & ~RTMUX_SYNC_WAITING) != __tls()->__owner);
    }
    tmp->rwlock_lock = _WLOCK_BIT;

    CRASHCHECK((mm_mux.owner & ~RTMUX_SYNC_WAITING) != __tls()->__owner);
    r = pthread_mutex_unlock(&mm_mux);
    CRASHCHECK(r != EOK);
    return 0;
}


/* Retag a slot as it is claimed (pid) or released (0): under the mutex of the
 * address-space locks, so that proc_wlock_adp_of reads the tag and takes the
 * lock in one step. A claim also raises exec_gen. Parameters:
 *   tmp : the slot
 *   pid : its new owner, or 0
 */
void rdecl proc_slot_tag(root_process_t *tmp, pid_t pid)
{
    int r;

    mm_mutex_lock_checked("proc_slot_tag", pid, tmp);

    /* Atomic: table walks read the tag with no lock (root_slot_pid). */
    __atomic_store_n(&tmp->pid, pid, __ATOMIC_RELAXED);
    if (pid)
        tmp->exec_gen++;
    r = pthread_mutex_unlock(&mm_mux);
    CRASHCHECK(r != EOK);
}

/* Raise pid's exec_gen: its address space is being replaced. Called holding the
 * address-space write lock; the mutex of the address-space locks is what a
 * waiter in proc_wlock_adp_of reads it under.
 */
void proc_slot_new_image(pid_t pid)
{
    root_process_t *tmp = root_proc(pid);
    int r;

    mm_mutex_lock_checked("proc_slot_new_image", pid, tmp);
    tmp->exec_gen++;
    r = pthread_mutex_unlock(&mm_mux);
    CRASHCHECK(r != EOK);
}

/* Set pid's SIGTTIN/SIGTTOU or SIGCHLD bits (root_process_t.tty_hold or
 * chld_hold, for which = _JOBCTL_TTYMASK or _JOBCTL_CHLDMASK), under the mutex
 * exec holds when it sets them for the new image (rcvid -1). A report from a
 * thread (its rcvid) counts only while that thread still waits on that report:
 * exec destroys the old image's other threads before it sets them, so a report
 * one of them sent cannot land on the new image after that, even where a new
 * thread has the old one's id and so its rcvid.
 */
void proc_slot_hold(pid_t pid, unsigned which, unsigned bits, int rcvid)
{
    root_process_t *tmp = root_proc(pid);
    struct _proc_jobctl m;
    int r;

    CRASHCHECK(which != _JOBCTL_TTYMASK && which != _JOBCTL_CHLDMASK);
    mm_mutex_lock_checked("proc_slot_hold", pid, tmp);
    if (rcvid == -1 ||
        (msg_read(rcvid, &m, sizeof m, 0) == (ssize_t) sizeof m &&
         m.type == _PROC_JOBCTL && m.subtype == _PROC_JOBCTL_STATE &&
         m.arg == (int) which && (unsigned) m.arg2 == bits)) {
        if (which == _JOBCTL_TTYMASK)
            __atomic_store_n(&tmp->tty_hold,
                             bits & (_JOBCTL_HOLD_TTIN | _JOBCTL_HOLD_TTOU),
                             __ATOMIC_RELAXED);
        else
            __atomic_store_n(&tmp->chld_hold,
                             (unsigned char) (bits & _JOBCTL_CHLD_MASK),
                             __ATOMIC_RELAXED);
    }
    r = pthread_mutex_unlock(&mm_mux);
    CRASHCHECK(r != EOK);
}

/* The exec generation of pid's slot, for a request to stamp itself with. */
uint32_t rdecl proc_slot_gen(pid_t pid)
{
    root_process_t *tmp = root_proc(pid);
    uint32_t gen;
    int r;

    mm_mutex_lock_checked("proc_slot_gen", pid, tmp);
    gen = tmp->exec_gen;
    r = pthread_mutex_unlock(&mm_mux);
    CRASHCHECK(r != EOK);
    return gen;
}

/* Whether pid's slot holds the process image that had exec generation gen, and
 * its exit has not begun. Called with mm_mux held: the tag is read under the
 * mutex it changes under (proc_slot_tag), and a slot is cleared only after its
 * tag, so the three answers describe one owner. An exit that has had the
 * address space marked itself before it took the lock, so a later holder sees
 * the mark.
 */
static bool slot_image_live(const root_process_t *tmp, pid_t pid, uint32_t gen)
{
    return tmp->pid == pid && tmp->exec_gen == gen &&
           !root_proc_exit_begun(pid);
}

/* slot_image_live for a caller that holds the address-space write lock, which
 * keeps an exec from replacing the image and the exit from unmapping it.
 */
bool rdecl proc_slot_image_same(pid_t pid, uint32_t gen)
{
    root_process_t *tmp = root_proc(pid);
    bool same;
    int r;

    mm_mutex_lock_checked("proc_slot_image_same", pid, tmp);
    same = slot_image_live(tmp, pid, gen);
    r = pthread_mutex_unlock(&mm_mux);
    CRASHCHECK(r != EOK);
    return same;
}

/* Take the write lock of process pid for a request that holds no lock of it,
 * and so may find its slot released and given to another process, its image
 * replaced, or its exit begun, while it waits. The lock state belongs to the
 * slot and outlives its owners (root_process_clear), so the slot's tag and
 * exec_gen are what say whose address space the lock covers: the lock is taken
 * only while they, which change under the same mutex (proc_slot_tag,
 * proc_slot_new_image), are still pid and gen. An exit keeps both until the
 * process is reaped, well after it has destroyed the address space, so the lock
 * is refused once it has begun. Parameters:
 *   pid : process whose address-space rwlock to acquire
 *   gen : exec_gen of the image the request is for
 * Return value: EOK with the lock held, or ESRCH without it.
 */
int rdecl proc_wlock_adp_of(pid_t pid, uint32_t gen)
{
    root_process_t *tmp = root_proc(pid);
    int ret = ESRCH;
    int r;

    mm_mutex_lock_checked("proc_wlock_adp_of", pid, tmp);
    while (slot_image_live(tmp, pid, gen) && tmp->rwlock_lock != 0) {
        tmp->rwlock_lock |= _PENDING;
        r = pthread_cond_wait(&mm_cond, &mm_mux);
        CRASHCHECK(r != EOK);
        CRASHCHECK((mm_mux.owner & ~RTMUX_SYNC_WAITING) != __tls()->__owner);
    }
    if (slot_image_live(tmp, pid, gen)) {
        tmp->rwlock_lock = _WLOCK_BIT;
        ret = EOK;
    }

    CRASHCHECK((mm_mux.owner & ~RTMUX_SYNC_WAITING) != __tls()->__owner);
    r = pthread_mutex_unlock(&mm_mux);
    CRASHCHECK(r != EOK);
    return ret;
}

/* Wait until no request holds a process's address space, without taking it. For
 * a caller that holds no lock of the process and so may find its slot given to
 * another process by the time it would let go of a lock it took. Parameters:
 *   pid : process whose address-space rwlock to wait for
 */
void rdecl proc_wait_adp(pid_t pid)
{
    root_process_t *tmp = root_proc(pid);
    int r;

    mm_mutex_lock_checked("proc_wait_adp", pid, tmp);
    while (tmp->rwlock_lock & (_WLOCK_BIT | _RLOCK_MASK | _PROMOTE_REQ)) {
        tmp->rwlock_lock |= _PENDING;
        r = pthread_cond_wait(&mm_cond, &mm_mux);
        CRASHCHECK(r != EOK);
        CRASHCHECK((mm_mux.owner & ~RTMUX_SYNC_WAITING) != __tls()->__owner);
    }
    CRASHCHECK((mm_mux.owner & ~RTMUX_SYNC_WAITING) != __tls()->__owner);
    r = pthread_mutex_unlock(&mm_mux);
    CRASHCHECK(r != EOK);
}

/* Take the write lock on a process's address space if it is free, without
 * waiting. Parameters:
 *   pid : process whose address-space rwlock to try
 * Return value: 0 when taken, -1 when another holder has it.
 */
int rdecl proc_trywlock_adp(pid_t pid)
{
    root_process_t *tmp = root_proc(pid);
    int ret = -1;
    int r;

    mm_mutex_lock_checked("proc_trywlock_adp", pid, tmp);
    if ((tmp->rwlock_lock & (_WLOCK_BIT | _RLOCK_MASK | _PROMOTE_REQ)) == 0) {
        tmp->rwlock_lock = _WLOCK_BIT | (tmp->rwlock_lock & _PENDING);
        ret = 0;
    }

    CRASHCHECK((mm_mux.owner & ~RTMUX_SYNC_WAITING) != __tls()->__owner);
    r = pthread_mutex_unlock(&mm_mux);
    CRASHCHECK(r != EOK);
    return ret;
}

/* Promote an already-held read lock to a write lock.
 *
 * Sets the promote-request bit, drops this caller's reader count, and waits for
 * all other readers and any writer to drain before taking the writer bit. Fails
 * if another promotion is already in progress. Parameters:
 *   pid : process whose address-space rwlock to promote
 * Return value: 0 on success, -1 if a promotion is already pending.
 */
int rdecl proc_rlock_promote_adp(pid_t pid)
{
    root_process_t *tmp = root_proc(pid);
    int r;
    int ret;

    mm_mutex_lock_checked("proc_rlock_promote_adp", pid, tmp);

    if (tmp->rwlock_lock & _PROMOTE_REQ) {
        ret = -1;
    } else {
        tmp->rwlock_lock |= _PROMOTE_REQ;
        tmp->rwlock_lock--;
        while ((tmp->rwlock_lock & (_WLOCK_BIT | _RLOCK_MASK)) != 0) {
            tmp->rwlock_lock |= _PENDING;
            r = pthread_cond_wait(&mm_cond, &mm_mux);
            CRASHCHECK(r != EOK);
            CRASHCHECK((mm_mux.owner & ~RTMUX_SYNC_WAITING) !=
                       __tls()->__owner);
        }

        /* Keep _PENDING: a writer that queued while the readers drained (a
         * failed promotion falls back to proc_wlock_adp) is woken only by the
         * unlock that sees it.
         */
        tmp->rwlock_lock = _WLOCK_BIT | (tmp->rwlock_lock & _PENDING);
        ret = 0;
    }

    CRASHCHECK((mm_mux.owner & ~RTMUX_SYNC_WAITING) != __tls()->__owner);
    r = pthread_mutex_unlock(&mm_mux);
    CRASHCHECK(r != EOK);
    return ret;
}

/* Trade the caller's read lock on a process's address space for the write lock.
 * A promotion keeps other writers out while the readers drain; when another
 * promotion is pending, the read lock is dropped and the write lock taken, and
 * the address space may have changed meanwhile. The caller cannot tell which
 * happened, so it looks up again what it found under the read lock. Parameters:
 *   pid : process whose address-space rwlock the caller holds for reading
 */
void rdecl proc_rlock_upgrade_adp(pid_t pid)
{
    int status;

    if (proc_rlock_promote_adp(pid) == 0)
        return;
    proc_unlock_adp(pid);
    status = proc_wlock_adp(pid);
    CRASHCHECK(status == -1);
}

/* Release a read or write lock on a process's address space.
 *
 * Drops the writer bit or decrements the reader count as appropriate, clears
 * the fault owner, and broadcasts the condvar if a waiter is pending and the
 * lock is now free. Parameters:
 *   pid : process whose address-space rwlock to release
 * Return value: 0.
 */
int rdecl proc_unlock_adp(pid_t pid)
{
    root_process_t *tmp = root_proc(pid);
    unsigned locked;

    tmp->fault_owner = 0;
    pthread_mutex_lock(&mm_mux);

    locked = tmp->rwlock_lock;
    if (locked & _WLOCK_BIT) {
        locked &= ~_WLOCK_BIT;
    } else {
        unsigned count = (locked & _RLOCK_MASK);

        if (count != 0) {
            locked = (locked & ~_RLOCK_MASK) | (count - 1);
        }
        CRASHCHECK(tmp->fault_owner != 0);
    }
    if ((locked & (_WLOCK_BIT | _RLOCK_MASK | _PENDING)) == _PENDING) {
        locked &= ~_PENDING;
        pthread_cond_broadcast(&mm_cond);
    }
    tmp->rwlock_lock = locked;

    CRASHCHECK((mm_mux.owner & ~RTMUX_SYNC_WAITING) != __tls()->__owner);
    pthread_mutex_unlock(&mm_mux);
    return 0;
}

/* Record the calling thread as the write-lock fault owner.
 *
 * Must be called only while the process's address space is write locked. Stores
 * the caller's owner identity in fault_owner the first time it is set.
 * Parameters:
 *   pid : process whose fault owner to mark
 */
void rdecl proc_lock_owner_mark(pid_t pid)
{
    root_process_t *tmp = root_proc(pid);
    if (!(tmp->rwlock_lock & _WLOCK_BIT)) {
        root_log("proc_lock_owner_mark: pid=%d rwlock=0x%x not WLOCK ra=%p\n",
                 pid, tmp->rwlock_lock, __builtin_return_address(0));
    }
    CRASHCHECK(!(tmp->rwlock_lock & _WLOCK_BIT));
    if (tmp->fault_owner == 0) {
        tmp->fault_owner = __tls()->__owner;
    }
}

/* Lock a memory object, taking a reference for the duration.
 *
 * Clones (ref-counts) the object so it cannot be freed while held, then takes
 * its mutex. Parameters:
 *   obp : memory object to lock
 */
void rdecl memobj_lock(path_object_t *obp)
{
    path_object_clone(obp);
    proc_mux_lock(&obp->mem.mm.mux);
}

/* Conditionally lock a memory object.
 *
 * If the calling thread already holds the object's mutex, returns immediately;
 * otherwise clones the object and takes the mutex like memobj_lock. Parameters:
 *   obp : memory object to lock
 * Return value: 1 if the lock was already held, 0 if newly acquired.
 */
int rdecl memobj_cond_lock(path_object_t *obp)
{
    int had;

    (void) memobj_cond_lock_until(obp, 0, &had);
    return had;
}

/* memobj_cond_lock that waits until end_ns (CLOCK_MONOTONIC) at most, when not
 * 0: ETIMEDOUT past it, with nothing held, else EOK and *had set as
 * memobj_cond_lock returns.
 */
int rdecl memobj_cond_lock_until(path_object_t *obp, uint64_t end_ns, int *had)
{
    struct proc_mux_lock **ml = &obp->mem.mm.mux;

    *had = proc_mux_haslock(ml, 0);
    if (*had)
        return EOK;
    path_object_clone(obp);
    if (!end_ns) {
        proc_mux_lock(ml);
        return EOK;
    }
    if (proc_mux_lock_until(ml, end_ns) != EOK) {
        path_object_done(obp);
        return ETIMEDOUT;
    }
    return EOK;
}


/* Unlock a memory object and release the reference taken at lock time.
 *
 * Parameters:
 *   obp : memory object to unlock
 */
void rdecl memobj_unlock(path_object_t *obp)
{
    VERIFY_OBJ_LOCK(obp);
    proc_mux_unlock(&obp->mem.mm.mux);
    path_object_done(obp);
}
