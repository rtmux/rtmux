/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <sys/wait.h>
#include <sys/wait-ops.h>
#include <private/root-proc-info.h>
#include "externs.h"
#include "private.h"
#include "root-process.h"
#include "root-mutex.h"

#define ROOT_WAIT_OPT_MASK \
    (WEXITED | WUNTRACED | WCONTINUED | WNOHANG | WNOWAIT | RTMUX_WTRAPPED)
#define WAIT_CHILD_PID_COUNT 256

soul_t wait_souls INITSOUL(-1, struct wait_entry, 2, 8, ~0);

/* A list of a parent's children that needs no heap: what wait_list_children
 * takes when the heap has no buffer large enough, one caller at a time. It has
 * room for a child in every process slot. Its mutex comes after the parent's
 * process lock and before the locks the caller's probes, reaps and replies take
 * (session_lock, pgtab_lock, ioserv's handle table lock, the allocator's): a
 * caller with no heap waits for another that had none either, for one list's
 * probes. It inherits priority (proc_wait_boot).
 */
static pthread_mutex_t wait_reserve_mutex = PTHREAD_MUTEX_INITIALIZER;
static pid_t wait_reserve[ROOT_PROCESS_MAX];

void proc_wait_boot(void)
{
    root_mutex_init_pi(&wait_reserve_mutex);
}

#ifdef CONFIG_DEBUG_INJECT
/* The parent whose next recheck lists its children as one with more children
 * than the first snapshot holds and no heap for a larger one would, or 0; and
 * the last parent that took it (_PROC_JOBCTL_DEBUG, PGRP_DEBUG_WAIT_LIST_FAIL).
 */
static _Atomic pid_t wait_list_fail_pid;
static _Atomic pid_t wait_list_taken_pid;

/* Arm pid once it has a wait queued, so that the recheck the arm is for finds
 * one (EBUSY until then; 0 disarms), or with -pid ask whether a recheck of
 * pid's children took the arm: EOK if one did, EBUSY if not.
 */
int proc_wait_list_fail_arm(pid_t pid)
{
    bool queued;

    if (pid == INT32_MIN)
        return EINVAL;
    if (pid < 0)
        return atomic_load(&wait_list_taken_pid) == -pid ? EOK : EBUSY;
    if (pid > 0) {
        if (!root_proc_lock(pid))
            return ESRCH;

        /* Under the lock, so no recheck drains the queue in between. An arm
         * that fails leaves none behind from an earlier one.
         */
        queued = root_proc(pid)->wap != NULL;
        atomic_store(&wait_list_fail_pid, queued ? pid : 0);
        root_proc_unlock(pid);
        return queued ? EOK : EBUSY;
    }
    atomic_store(&wait_list_fail_pid, 0);
    return EOK;
}

/* Whether this allocation for pid's children fails: true once for an armed pid,
 * which disarms it.
 */
static bool wait_list_fails(pid_t pid)
{
    pid_t armed = pid;

    if (pid <= 0 ||
        !atomic_compare_exchange_strong(&wait_list_fail_pid, &armed, 0))
        return false;
    atomic_store(&wait_list_taken_pid, pid);
    return true;
}
#else
#define wait_list_fails(pid) false
#endif

/* wait_unblock — io-unblock handler for a thread blocked in wait().
 *
 * Removes the matching wait_entry from the process's wait list and replies
 * EINTR to the blocked thread. Also called without msg from wait_close_ocb() to
 * tear down on close.
 *
 * Parameters:
 *   ctp : I/O service context for the unblock
 *   msg : the unblock notification, or NULL when called on close
 *   ocb : open control block (unused)
 * Return value: IOSERV_NOREPLY.
 */
static int wait_unblock(ioserv_context_t *ctp,
                        io_notification_t *msg,
                        void *ocb)
{
    process_t *prp;
    struct _msg_info info;
    pid_t pid;
    root_proc_info_t qinfo;

    pid = ctp->info.pid;

    if ((prp = root_proc_lock(pid))) {
        /* msg will be NULL if we're called from wait_close_ocb() */
        if (msg && ((msg_info(ctp->rcvid, &info) == -1) ||
                    !(info.flags & RTMUX_MI_UNBLOCK_REQ))) {
            root_proc_unlock(pid);
            return IOSERV_NOREPLY;
        }

        /* prp lives in kernel heap (PTE_U=0) — fetch flags via the
         * process_query_info snapshot rather than dereferencing here.
         */
        if (process_query_info(pid, &qinfo) == EOK &&
            (qinfo.flags & (RTMUX_FLG_PROC_LOADING | RTMUX_FLG_PROC_TERMING)) ==
                0) {
            struct wait_entry *p, **pp;
            root_process_t *tmp = root_proc(pid);

            for (pp = &tmp->wap; (p = *pp); pp = &p->next) {
                if (p->rcvid == ctp->rcvid) {
                    *pp = p->next;

                    if (!tmp->wap) {
                        (void) ioserv_unbind(&ctp->info);
                    }
                    msg_error(ctp->rcvid, EINTR);
                    proc_object_free(&wait_souls, p);
                    break;
                }
            }
        }
        root_proc_unlock(pid);
    }
    return IOSERV_NOREPLY;
}

static const ioserv_ops_t proc_wait_funcs = {
    .nfuncs = IOSERV_IO_NFUNCS,
    .unblock = wait_unblock,
};

/* Return -1
 *     This prp can never match the criteria
 * Return 0
 *     This prp does not currently match the criteria
 * Return WNOHANG
 *     An error with wap, reply was done (i.e. a thread unblocked)
 * Return non-zero W?????
 *     This prp matched and a reply was done (i.e. a thread unblocked); WEXITED
 *     when the wait took the exit, which no other wait can then have
 */
/* Whether pid, a child a wait found, has begun its exit (exit_begun), so that
 * it stops and continues no more. Read without its lock: a slot released
 * meanwhile (the child reaped) or claimed again reads as ending too, the tag
 * read after the flag, which the release leaves set until it zeroes the slot
 * after clearing the tag.
 */
static bool wait_child_ending(pid_t pid)
{
    root_process_t *tmp = root_proc(pid);

    return __atomic_load_n(&tmp->exit_begun, __ATOMIC_ACQUIRE) ||
           __atomic_load_n(&tmp->pid, __ATOMIC_ACQUIRE) != pid;
}

/* Reply siginfo to wap's thread, and unbind the parent's wait handle when wap
 * is the last wait queued on it: false if the thread is gone and got nothing.
 */
static bool wait_reply(struct wait_entry *wap,
                       pid_t parent_pid,
                       siginfo_t siginfo)
{
    root_process_t *parent_tmp = root_proc(parent_pid);
    struct _msg_info info;

    if (msg_info(wap->rcvid, &info) == -1)
        return false;
    if (!parent_tmp->wap || (parent_tmp->wap == wap && !wap->next))
        (void) ioserv_unbind(&info);
    if (info.flags & RTMUX_MI_ENDIAN_DIFF) {
        ENDIAN_SWAP32(&siginfo.si_signo);
        ENDIAN_SWAP32(&siginfo.si_code);
        ENDIAN_SWAP32(&siginfo.si_errno);
        ENDIAN_SWAP32(&siginfo.si_pid);
        ENDIAN_SWAP32(&siginfo.si_status);
        ENDIAN_SWAP32(&siginfo.si_utime);
        ENDIAN_SWAP32(&siginfo.si_stime);
    }
    return msg_reply(wap->rcvid, 0, &siginfo, sizeof siginfo) != -1;
}

#ifdef CONFIG_DEBUG_INJECT
/* PGRP_DEBUG_WAIT_TAKE_GATE: a wait that took the armed child's stop or
 * continue record stops at gate 1, before it finalizes the report. The child's
 * stop and continue reports that were wholly recorded (jc_state), and their
 * notices handled (proc_stop_or_continue), are counted from the arm.
 */
static struct proc_gate proc_wait_take_gate = {.gates = 1};

/* Each count with the pid it counts for in its upper half, so one made for a
 * pid armed before cannot land on a later arm's count.
 */
static _Atomic uint64_t wait_take_reports;
static _Atomic uint64_t wait_take_notices;
#define WAIT_TAKE_TAG(pid) ((uint64_t) (uint32_t) (pid) << 32)

/* Count a report (jc_state) or a notice of the armed child. */
void proc_wait_take_count(pid_t pid, bool notice)
{
    _Atomic uint64_t *count = notice ? &wait_take_notices : &wait_take_reports;
    uint64_t v = atomic_load(count);

    while ((pid_t) (v >> 32) == pid &&
           !atomic_compare_exchange_weak(count, &v, v + 1))
        ;
}

/* Arm as proc_gate_arm, the counts from zero. */
int proc_wait_take_arm(int arg)
{
    if (arg > 0) {
        atomic_store(&wait_take_reports, WAIT_TAKE_TAG(arg));
        atomic_store(&wait_take_notices, WAIT_TAKE_TAG(arg));
    }
    return proc_gate_arm(&proc_wait_take_gate, arg);
}

/* As proc_gate_stage for 1 and 0; -n, n from 1 to 15, succeeds once n reports
 * were recorded, -(16 + n) once n notices were handled (EBUSY until then); -16
 * names no count.
 */
int proc_wait_take_stage(int stage)
{
    if (stage >= 0)
        return proc_gate_stage(&proc_wait_take_gate, stage);
    if (stage < -31 || stage == -16)
        return EINVAL;
    _Atomic uint64_t *count =
        stage >= -15 ? &wait_take_reports : &wait_take_notices;
    int n = stage >= -15 ? -stage : -stage - 16;

    return n > 0 && (uint32_t) atomic_load(count) >= (uint32_t) n ? EOK : EBUSY;
}

/* Under the parent's lock. */
#define wait_take_gate(pid) proc_gate_hold(&proc_wait_take_gate, pid, 1)

/* PGRP_DEBUG_WAIT_ENTRY_GATE: the armed pid's first wait request since the arm
 * stops at gate 1 before it takes its process's lock, and at gate 2 once it was
 * found current or not, the lock still held; later ones pass.
 */
struct proc_gate proc_wait_entry_gate = {.gates = 2};

/* Gate 1 of the pid's first request (the one that finds no gate reached since
 * the arm); true if this was it. No lock is held.
 */
static bool wait_entry_gate(pid_t pid)
{
    int none = 0;

    if (atomic_load(&proc_wait_entry_gate.pid) != pid ||
        !atomic_compare_exchange_strong(&proc_wait_entry_gate.reached, &none,
                                        1))
        return false;
    proc_gate_hold(&proc_wait_entry_gate, pid, 1);
    return true;
}

#define wait_entry_checked(pid, first) \
    ((first) ? proc_gate_hold(&proc_wait_entry_gate, pid, 2) : (void) 0)
#else
#define wait_take_gate(pid) ((void) 0)
#define wait_entry_gate(pid) false
#define wait_entry_checked(pid, first) ((void) (first))
#endif

/* Whether the request rcvid names is still the one this thread received under
 * it. A request held up across its process's exec names, once the thread that
 * sent it is gone, whichever thread of the new image reuses its number: that
 * one must not get this request's answer, nor have it queued. Under the
 * process's lock, which the exec holds until the new image can run, so a
 * request that is current here stays its sender's until the lock is released.
 */
static bool wait_request_current(int rcvid)
{
    struct _msg_info info;

    return msg_info(rcvid, &info) != -1 && !(info.flags & RTMUX_MI_STALE);
}

/* Answer the caller's own request with status, as the dispatcher would, but
 * before the process's lock is released (wait_request_current), then release
 * it.
 */
static int wait_answer(ioserv_context_t *ctp, int status, pid_t pid)
{
    (void) proc_status(ctp, status);
    return proc_error(IOSERV_NOREPLY, pid);
}

/* proc_wait_check — test one child against a waiter's criteria and, if it
 * matches, unblock the waiter with the child's exit status.
 *
 * Takes pid_t (not process_t*) so the caller never dereferences the
 * kernel-allocated process_t (heap PTE_U=0). All reads come from the
 * process_query_info snapshot; the terminal writes (clear WAITINFO, set
 * WAITDONE, fold cpu times) happen kernel-side via ProcessWaitFinalize, and a
 * reported stop or continue clears its si_signo here, in root_proc.
 *
 * See the return-value legend in the comment block above.
 */
int proc_wait_check(pid_t prp_pid,
                    pid_t parent_pid,
                    struct wait_entry *wap,
                    int match)
{
    struct _msg_info info;
    root_proc_info_t qinfo;
    int send_term_notification = 0;
    unsigned terming_priority = 0;
    int ret_match;
    siginfo_t siginfo;
    bool unwaited, has_status;
    int rec_code;

    if (process_query_info(prp_pid, &qinfo) != EOK) {
        return -1;
    }

    /* A child reaped unwaited (its parent ignored SIGCHLD or set SA_NOCLDWAIT
     * when it began to exit) never reports its exit, but keeps a wait for it
     * waiting until it is gone (proc_wait_recheck).
     */
    unwaited =
        __atomic_load_n(&root_proc(prp_pid)->reap_unwaited, __ATOMIC_ACQUIRE);

    /* The flag is set before the status is visible, but the slot it is read
     * from is cleared once the child is reaped: a status seen with the flag
     * clear counts only if the child is still there after the flag was read. A
     * child detached (proc_detach) left this parent in the hold that gave its
     * status: one a stale list still names gives no exit here.
     */
    has_status = !unwaited && (qinfo.flags & RTMUX_FLG_PROC_WAITINFO) &&
                 qinfo.parent_pid == parent_pid;
    if (has_status && process_query_info(prp_pid, &qinfo) != EOK)
        return -1;

    /* A stop or continue is reported from its own record. The flag outlives it:
     * a stopped child that is killed keeps STOPPED while the exit replaces the
     * record, and reporting that as a stop would hand the waiter the kill and
     * clear it, so the exit would read as a clean one.
     */
    rec_code = qinfo.siginfo.si_signo == SIGCHLD ? qinfo.siginfo.si_code : 0;

    /* Check if this prp matched the requested group */
    switch (wap->idtype) {
    case P_ALL:
        break;

    case P_PID:
        if (qinfo.pid != wap->id) {
            return -1;
        }
        break;

    case P_PGID:
        if (qinfo.pgrp != wap->id) {
            return -1;
        }
        break;

    default: /* proc_wait refuses any other idtype before it gets here */
        return -1;
    }

    if (match) {
        /* Check for match, if parent is ignoring SIGCHLD, are we the last
         * child?
         */
        match &= wap->options;
        /* Have we already responded with exit code? */
        if (!has_status) {
            match &= ~WEXITED;
        }
        if (rec_code != CLD_STOPPED)
            match &= ~WUNTRACED;
        if (rec_code != CLD_CONTINUED)
            match &= ~WCONTINUED;
    } else {
        /* Check if the requested prp currently matches any options */
        if ((wap->options & RTMUX_WTRAPPED) &&
            (qinfo.flags &
             (RTMUX_FLG_PROC_DEBUG_STOPPED | RTMUX_FLG_PROC_PTRACED)) ==
                (RTMUX_FLG_PROC_DEBUG_STOPPED | RTMUX_FLG_PROC_PTRACED)) {
            match = RTMUX_WTRAPPED;
        } else if ((wap->options & WEXITED) && has_status) {
            match = WEXITED;
        } else if ((wap->options & WCONTINUED) &&
                   (qinfo.flags & RTMUX_FLG_PROC_CONTINUED) &&
                   rec_code == CLD_CONTINUED) {
            match = WCONTINUED;
        } else if ((wap->options & WUNTRACED) &&
                   (qinfo.flags & RTMUX_FLG_PROC_STOPPED) &&
                   rec_code == CLD_STOPPED) {
            match = WUNTRACED;
        }
    }

    /* If no options matched, check if it could ever match options */
    if (match == 0) {
        int options = wap->options;

        /* A child whose exit has begun stops and continues no more, before the
         * kernel marks it: a wait for those alone that comes after the exit's
         * sweep (proc_wait_drop_stops) must not queue.
         */
        if ((qinfo.flags & (RTMUX_FLG_PROC_ZOMBIE | RTMUX_FLG_PROC_TERMING)) ||
            wait_child_ending(prp_pid)) {
            options &= ~(WUNTRACED | RTMUX_WTRAPPED | WCONTINUED);
        }
        if ((qinfo.flags & (RTMUX_FLG_PROC_ZOMBIE | RTMUX_FLG_PROC_WAITINFO)) ==
            RTMUX_FLG_PROC_ZOMBIE) {
            options &= ~WEXITED;
        }
        if (qinfo.flags & RTMUX_FLG_PROC_NOZOMBIE) {
            options &= ~WEXITED;
        }
        if (qinfo.flags & RTMUX_FLG_PROC_WAITDONE) {
            options &= ~WEXITED;
        }
        if (!(qinfo.flags & RTMUX_FLG_PROC_PTRACED)) {
            options &= ~RTMUX_WTRAPPED;
        }
        if (unwaited) {
            options |= wap->options & WEXITED;
        }
        if ((options & (WEXITED | WUNTRACED | RTMUX_WTRAPPED | WCONTINUED)) ==
            0) {
            return -1;
        }
        return 0;
    }

    /* A waiter whose thread is gone (destroyed while it waited, which sends no
     * unblock) must not consume the status: drop it, and leave the status to
     * the next waiter.
     */
    if (msg_info(wap->rcvid, &info) == -1)
        return WNOHANG;

    /* Only an exit is finalized, which may downgrade what is reported. */
    ret_match = match;

    /* A child collected here is gone from its group, and reads as reaped
     * (WAITDONE, so its /proc/<pid>/wait handles read stale), before its waiter
     * is told, so that what the waiter does next (join that group, ask for it,
     * read a handle) sees it as ended. One that is only looked at (WNOWAIT)
     * stays a member, a zombie. The reply sends the qinfo snapshot.
     */
    if (!(wap->options & WNOWAIT)) {
        /* A stop or continue is reported once. Its siginfo must not outlive the
         * report, or the next waiter would see the same event and a later fault
         * would be masked by it. It is taken only if it is still the record: a
         * kill, or a later stop or continue, that replaced it since qinfo was
         * read is left in place, and the wait goes on for it.
         */
        if (match == WUNTRACED || match == WCONTINUED) {
            if (!root_proc_record_take(prp_pid, rec_code, &qinfo.siginfo))
                return 0;
            wait_take_gate(prp_pid);
        }

        /* An exit is taken once, in the kernel. One another wait took since
         * qinfo was read is not this one's to report, and the child has nothing
         * more to give; nor has one already gone (ESRCH). A stop or continue
         * has nothing kernel-side to finalize: its record is the report.
         */
        if (match == WEXITED) {
            int finalized =
                ProcessWaitFinalize(prp_pid, parent_pid, match, &ret_match,
                                    &send_term_notification, &terming_priority);
            if (finalized != EOK || !ret_match)
                return -1;
            proc_pgrp_reap(prp_pid);
        }
    }

    siginfo = qinfo.siginfo;
    if (siginfo.si_signo != SIGCHLD) {
        if (qinfo.flags & RTMUX_FLG_PROC_COREDUMP) {
            siginfo.si_code = CLD_DUMPED;
        } else {
            siginfo.si_code = CLD_KILLED;
        }
        siginfo.si_status = siginfo.si_signo;
        siginfo.si_pid = qinfo.pid;
        siginfo.si_signo = SIGCHLD;
    }

    /* A waiter gone since the check above, which is narrow, still took what it
     * was given: a taken exit is not offered again.
     */
    if (!wait_reply(wap, parent_pid, siginfo))
        root_warn("proc_wait_check: msg_info() failed, errno=%d\n", errno);

    /* A WNOWAIT report leaves the status in place to be reported again. */
    if (wap->options & WNOWAIT) {
        return WNOWAIT;
    }
    if (send_term_notification) {
        msg_send_notification(ROOTTASK_COID, (int) terming_priority,
                              PROC_CODE_TERM, prp_pid);
    }
    return ret_match;
}

/* Every child of parent_pid in the reserve, which *pids is set to: EOK with the
 * reserve held, ESRCH if the parent is gone, or EAGAIN if it is full. The
 * kernel frees a process's slot before it takes it off its parent's list, so a
 * list in teardown can hold more children than there are slots for a while, and
 * a full reserve may have left one out. A recheck that meets one leaves its
 * waits queued, as one with no list at all did: that needs a parent holding
 * every other slot while more of its children are in teardown.
 */
static int wait_list_reserve(pid_t parent_pid, pid_t **pids, size_t *nchildren)
{
    int err = EOK;

    root_mutex_lock(&wait_reserve_mutex);
    if (ProcessListChildren(parent_pid, wait_reserve, ROOT_PROCESS_MAX,
                            nchildren) != EOK)
        err = ESRCH;
    else if (*nchildren == ROOT_PROCESS_MAX)
        err = EAGAIN;
    if (err) {
        pthread_mutex_unlock(&wait_reserve_mutex);
        return err;
    }
    *pids = wait_reserve;
    return EOK;
}

/* Every child of parent_pid, in *pids: buf when its count entries hold them,
 * else a heap buffer, or the reserve when the heap has none large enough;
 * wait_children_done gives it back. A snapshot that fills its buffer may have
 * left children out, and one of them may be the child a waiter asks for (a
 * spurious ECHILD) or a zombie it would take: take it again in a buffer twice
 * the size until one has room to spare. A parent has fewer children than there
 * are pids, so this ends.
 *
 * The heap failing is no error: a wait that ended for that (an error no caller
 * could act on but by asking again) or a recheck that gave up (leaving a wait
 * no child can answer queued for good) would be wrong. EAGAIN is left for a
 * reserve that is full (wait_list_reserve). With no_heap the heap is not tried,
 * as if it had failed (PGRP_DEBUG_WAIT_LIST_FAIL).
 * Return value: EOK, ESRCH if the parent is gone, or EAGAIN.
 */
static int wait_list_children(pid_t parent_pid,
                              pid_t *buf,
                              size_t count,
                              bool no_heap,
                              pid_t **pids,
                              size_t *nchildren)
{
    *pids = buf;
    for (;;) {
        if (ProcessListChildren(parent_pid, *pids, count, nchildren) != EOK) {
            if (*pids != buf)
                free(*pids);
            return ESRCH;
        }
        if (*nchildren < count)
            return EOK;
        if (*pids != buf)
            free(*pids);
        count *= 2;
        if (no_heap || !(*pids = malloc(count * sizeof **pids)))
            return wait_list_reserve(parent_pid, pids, nchildren);
    }
}

/* Give back the list wait_list_children put in pids, buf being the caller's. */
static void wait_children_done(pid_t *pids, const pid_t *buf)
{
    if (pids == wait_reserve)
        pthread_mutex_unlock(&wait_reserve_mutex);
    else if (pids != buf)
        free(pids);
}

/* proc_wait — handle a _PROC_WAIT message (waitpid / waitid).
 *
 * Enumerates the caller's children and checks each against the wait criteria.
 * If a child already matches, replies immediately; otherwise queues a
 * wait_entry on the process and blocks the caller (unless WNOHANG was
 * requested).
 *
 * Parameters:
 *   ctp : I/O service context (ctp->info.pid = the waiting process)
 *   msg : the wait request (idtype / id / options)
 * Return value: an errno, or a IOSERV_* status code.
 */
int proc_wait(ioserv_context_t *ctp, proc_wait_t *msg)
{
    process_t *prp;
    pid_t locked_pid = 0;
    struct wait_entry *wap, **pwap, waitl;
    int alive;

    /* Snapshot of children pid_t list — kernel-side enumeration via
     * ProcessListChildren replaces the old prp->child / sibling walk which
     * dereferenced the kernel-allocated process_t directly.
     */
    pid_t child_pids[WAIT_CHILD_PID_COUNT];
    pid_t *pids;
    size_t child_count = 0;
    size_t i_child;
    int err;
    bool first, current;

    root_trace("proc_wait: ENTER pid=%d idtype=%d id=%ld options=%x\n",
               ctp->info.pid, msg->i.idtype, (long) msg->i.id, msg->i.options);

    if (ctp->info.flags & RTMUX_MI_ENDIAN_DIFF) {
        ENDIAN_SWAP16(&msg->i.idtype);
        ENDIAN_SWAP32(&msg->i.options);
        ENDIAN_SWAP32(&msg->i.id);
    }

    /* Every answer, a refusal included, is given under the lock, once the
     * request is known to be current (wait_request_current).
     */
    alive = 0;
    locked_pid = ctp->info.pid;
    first = wait_entry_gate(locked_pid);
    if (!(prp = root_proc_lock(locked_pid))) {
        return EL2HLT;
    }
    current = wait_request_current(ctp->rcvid);
    wait_entry_checked(locked_pid, first);
    if (!current)
        return proc_error(IOSERV_NOREPLY, locked_pid);

    /* Refuse what no child could change before looking at the children: an
     * unknown idtype, unknown option bits, and a wait for no state change.
     */
    if ((msg->i.idtype != P_ALL && msg->i.idtype != P_PID &&
         msg->i.idtype != P_PGID) ||
        (msg->i.options & ~ROOT_WAIT_OPT_MASK) ||
        !(msg->i.options & (WEXITED | WSTOPPED | WCONTINUED))) {
        return wait_answer(ctp, EINVAL, locked_pid);
    }
    waitl.rcvid = ctp->rcvid;
    waitl.idtype = msg->i.idtype;
    waitl.options = (short) msg->i.options;
    waitl.id = msg->i.id;

    if ((err = wait_list_children(locked_pid, child_pids,
                                  sizeof child_pids / sizeof child_pids[0],
                                  false, &pids, &child_count)) != EOK) {
        return wait_answer(ctp, err, locked_pid);
    }
    for (i_child = 0; i_child < child_count; i_child++) {
        root_trace("proc_wait: pid=%d checking child=%d\n", ctp->info.pid,
                   pids[i_child]);
        pid_t child = pids[i_child];
        int r = proc_wait_check(child, locked_pid, &waitl, 0);

        switch (r) {
        case 0:
            alive++;
            break;
        case -1:
            break;
        default:
            wait_children_done(pids, child_pids);

            /* A taken exit is gone: waits queued for it alone end. */
            if (r == WEXITED)
                proc_wait_recheck(locked_pid, child);
            return proc_error(IOSERV_NOREPLY, locked_pid);
        }
    }
    wait_children_done(pids, child_pids);

    if (alive == 0) {
        return wait_answer(ctp, ECHILD, locked_pid);
    }

    if (waitl.options & WNOHANG) {
        memset(&msg->o, 0x00, sizeof msg->o);
        return wait_answer(ctp, IOSERV_PTR(ctp, &msg->o, sizeof msg->o),
                           locked_pid);
    }

    /* nothing waiting, so add to queue sorted so pid match has higher priority.
     * No room to queue the wait is EAGAIN, which wait() documents nowhere: an
     * additional error (XSH 2.3) that says the call may be made again, as
     * poll() says for its own allocation failure.
     */
    if (!(wap = proc_object_alloc(&wait_souls))) {
        return wait_answer(ctp, EAGAIN, locked_pid);
    }
    for (pwap = &root_proc(locked_pid)->wap; (waitl.next = *pwap);
         pwap = &waitl.next->next) {
        if (waitl.next->idtype < waitl.idtype) {
            break;
        }
    }
    *wap = waitl;
    *pwap = wap;

    /* A signal reaches wait_unblock through a binding on the connection the
     * request came on. Every wait of a process comes on its one roottask
     * connection, and nothing else binds there, so one binding serves all its
     * waiters: it stays while any is queued, and a waiter dropped without an
     * unblock (its thread destroyed) leaves it behind. A bind that finds one in
     * place (EBUSY) is served by it, the normal case for a second waiter. Any
     * other failure leaves no binding, and nothing could interrupt the waiter:
     * fail it instead.
     */
    ctp->id = root_id;
    if (ioserv_open_bind(ctp, wap, &proc_wait_funcs) == -1 && errno != EBUSY) {
        int err = errno;

        *pwap = wap->next;
        proc_object_free(&wait_souls, wap);
        return wait_answer(ctp, err, locked_pid);
    }
    return proc_error(IOSERV_NOREPLY, locked_pid);
}

/* The wait entries in use: waits queued on their process and not yet answered
 * or dropped, for /sys/kstats (roottask.wait_entries).
 */
unsigned proc_wait_entries(void)
{
    return proc_object_used(&wait_souls);
}

/* Free the waits queued on tmp, unanswered. Exec calls it for the old image,
 * under the process lock before the new image runs: exec destroyed the threads
 * that made them (with no unblock), and a thread of the new image can have
 * one's id and so its rcvid, which an entry left queued would answer; the
 * binding the waits shared stays, as one a destroyed waiter leaves. The slot's
 * release calls it before it clears the slot (root_process_release): the
 * threads of a destroyed process die with no unblock too (wait_unblock passes
 * over a terminating process). The release, not proc_exit beside the other
 * lists a process owns, so that a destroy that skips proc_exit, and the release
 * of a stale generation when the slot is claimed again, free them as well.
 */
void proc_wait_free_slot(root_process_t *tmp)
{
    struct wait_entry *wap;

    while ((wap = tmp->wap)) {
        tmp->wap = wap->next;
        proc_object_free(&wait_souls, wap);
    }
}

/* Unlink the wait *pwap of parent_pid's and fail it with ECHILD, unbinding its
 * waiter once the parent has no other wait queued. Under
 * root_proc_lock(parent_pid).
 */
static void wait_fail_echild(pid_t parent_pid, struct wait_entry **pwap)
{
    struct wait_entry *wap = *pwap;
    struct _msg_info info;

    *pwap = wap->next;
    if (msg_info(wap->rcvid, &info) != -1) {
        if (!root_proc(parent_pid)->wap)
            (void) ioserv_unbind(&info);
        msg_error(wap->rcvid, ECHILD);
    }
    proc_object_free(&wait_souls, wap);
}

/* Fail with ECHILD each wait of parent_pid's for pid alone (P_PID) that does
 * not take its exit: pid is ending, so it reports no stop or continue again.
 * Under root_proc_lock(parent_pid); with no child list to take, it cannot fail
 * as proc_wait_recheck can, nor scan the parent's other children.
 */
void proc_wait_drop_stops(pid_t parent_pid, pid_t pid)
{
    struct wait_entry *wap, **pwap;

    for (pwap = &root_proc(parent_pid)->wap; (wap = *pwap);) {
        if (wap->idtype == P_PID && wap->id == pid && !(wap->options & WEXITED))
            wait_fail_echild(parent_pid, pwap);
        else
            pwap = &wap->next;
    }
}

/* proc_wait_recheck — fail with ECHILD each of parent_pid's queued waits that
 * no child but gone_pid, which has just left it (reaped unwaited, or detached),
 * can still satisfy. A wait is failed with ECHILD when it starts and finds no
 * such child (proc_wait); a child reaped unwaited (SIGCHLD ignored or
 * SA_NOCLDWAIT) kept one waiting instead, so its going is when such a wait must
 * end. Each child is only probed, with no waiter to answer: one that could
 * match keeps the wait, which is answered as before, when that child reports.
 */
void proc_wait_recheck(pid_t parent_pid, pid_t gone_pid)
{
    pid_t child_pids[WAIT_CHILD_PID_COUNT];
    pid_t *pids;
    size_t n = 0;
    struct wait_entry *wap, **pwap;
    bool no_heap;

    if (!root_proc_lock(parent_pid))
        return;

    if (!root_proc(parent_pid)->wap) {
        root_proc_unlock(parent_pid);
        return;
    }

    /* An armed recheck starts with room for one child, so that a child fills it
     * and takes it to the heap, which then fails.
     */
    no_heap = wait_list_fails(parent_pid);
    if (wait_list_children(
            parent_pid, child_pids,
            no_heap ? 1 : sizeof child_pids / sizeof child_pids[0], no_heap,
            &pids, &n) != EOK) {
        root_proc_unlock(parent_pid);
        return;
    }
    for (pwap = &root_proc(parent_pid)->wap; (wap = *pwap);) {
        struct wait_entry probe = *wap;
        int alive = 0;

        /* No rcvid: proc_wait_check returns at its waiter check, before it
         * changes anything, for a child that matches now.
         */
        probe.rcvid = -1;
        for (size_t i = 0; i < n && !alive; i++)
            alive = pids[i] != gone_pid &&
                    proc_wait_check(pids[i], parent_pid, &probe, 0) != -1;
        if (alive) {
            pwap = &wap->next;
            continue;
        }
        wait_fail_echild(parent_pid, pwap);
    }
    wait_children_done(pids, child_pids);
    root_proc_unlock(parent_pid);
}

/* proc_stop_or_continue — PROC_CODE_STOP / PROC_CODE_CONT notification handler.
 *
 * When a process stops or continues, wakes any of its parent's waiters that
 * requested WSTOPPED / WCONTINUED notification.
 *
 * Parameters:
 *   ctp    : message context (notification value = affected pid)
 *   code   : PROC_CODE_STOP or PROC_CODE_CONT
 *   flags  : dispatch flags (unused)
 *   handle : dispatch handle (unused)
 * Return value: 0.
 */
int proc_stop_or_continue(message_context_t *ctp,
                          int code,
                          unsigned flags,
                          void *handle)
{
    union sigval value = ctp->msg->notification.value;
    process_t *prp;
    process_t *parent;
    int type;
    int status;
    struct wait_entry *wap, **pwap;

    if (proc_service_scoid != ctp->msg->notification.scoid) {
        return 0;
    }

    if ((prp = root_proc_lock(value.sival_int))) {
        pid_t prp_pid = value.sival_int;
        pid_t parent_pid = root_proc(prp_pid)->parent_pid;
        if ((parent = root_proc_lock(parent_pid))) {
            type = (code == PROC_CODE_CONT) ? WCONTINUED : WSTOPPED;
            for (pwap = &root_proc(parent_pid)->wap; (wap = *pwap);) {
                if ((status = proc_wait_check(prp_pid, parent_pid, wap, type)) >
                    0) {
                    *pwap = wap->next;
                    proc_object_free(&wait_souls, wap);
                    if (status == type) {
                        break;
                    }
                } else {
                    pwap = &wap->next;
                }
            }
            root_proc_unlock(parent_pid);
        }
        root_proc_unlock(prp_pid);
        wait_take_count(prp_pid, true);
    }
    return 0;
}

/* proc_nozombie — mark a detaching child NOZOMBIE and answer its parent's waits
 * with status as its exit status. Called under root_proc_lock(pid), which an
 * exit begins under; the mark and the answer are made under the parent's lock
 * too, so no wait of the parent sees one without the other (a recheck would
 * fail a wait the answer is for). The child lives on: no kernel wait record is
 * made (a live process with WAITINFO would read as one with an exit to take,
 * and one with WAITDONE as gone). The first wait that does not only look and
 * gets the reply takes it; the rest that only this child could answer fail once
 * it has left (proc_detach's recheck). A child spawned NOZOMBIE has no status
 * to give: no wait could take it. Parameters:
 *   pid     : pid of the detaching child
 *   status  : exit status to report to a waiter
 *   spawned : the child was spawned NOZOMBIE
 * Return value: EOK, or the mark's error (EBUSY: its exit began).
 */
int proc_nozombie(pid_t pid, int status, bool spawned)
{
    siginfo_t si = {.si_signo = SIGCHLD,
                    .si_code = CLD_EXITED,
                    .si_pid = pid,
                    .si_status = status};
    pid_t parent_pid, pgrp;
    struct wait_entry *wap, **pwap;
    int rc;

    (void) root_proc_lock_parent(pid, &parent_pid);
    rc = ProcessNozombieMark(pid);
    if (rc != EOK || spawned) {
        root_proc_unlock(parent_pid);
        return rc;
    }
    pgrp = root_process_pgrp(root_proc(pid));
    for (pwap = &root_proc(parent_pid)->wap; (wap = *pwap);) {
        bool sent, looked;

        if (!(wap->options & WEXITED) ||
            (wap->idtype == P_PID && wap->id != pid) ||
            (wap->idtype == P_PGID && wap->id != pgrp)) {
            pwap = &wap->next;
            continue;
        }
        sent = wait_reply(wap, parent_pid, si);
        looked = wap->options & WNOWAIT;
        *pwap = wap->next;
        proc_object_free(&wait_souls, wap);
        if (sent && !looked)
            break;
    }
    root_proc_unlock(parent_pid);
    return EOK;
}
