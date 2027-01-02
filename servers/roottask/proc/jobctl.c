/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * Job control: stop/continue state and the terminal servers' view of sessions.
 *
 * A process stops and continues itself (its libc system thread holds and
 * releases the other threads) and reports each transition here, so roottask can
 * set RTMUX_FLG_PROC_STOPPED / RTMUX_FLG_PROC_CONTINUED and the siginfo that
 * waitpid() reports.
 *
 * A terminal server (/dev/text inside roottask, dev-serial as a process) asks
 * the group, session, and orphan questions here. Nothing is cached: every
 * answer is computed from the current process, group, and session state. A
 * server is trusted only for sessions whose controlling terminal it serves, so
 * a plain process cannot use these calls to signal an arbitrary group.
 */

#include "externs.h"
#include "private.h"
#include "root-process.h"
#include <stdlib.h>
#include <sys/procmsg.h>

#define JC_DEAD PROC_DEAD_FLAGS

int proc_snapshot(pid_t pid, struct proc_snap *s)
{
    root_proc_info_t qinfo;

    if (!root_proc_lock(pid))
        return ESRCH;
    if (process_query_info(pid, &qinfo) != EOK) {
        root_proc_unlock(pid);
        return ESRCH;
    }
    s->ppid = qinfo.parent_pid;
    s->pgrp = qinfo.pgrp;
    s->sid = qinfo.sess_leader;
    s->fg = qinfo.sess_pgrp;
    s->fd = qinfo.sess_fd;
    s->flags = qinfo.flags;
    s->tty_hold = __atomic_load_n(&root_proc(pid)->tty_hold, __ATOMIC_RELAXED);
    s->orphan_gone = root_proc(pid)->orphan_gone;
    s->jc_stopping = root_proc(pid)->jc_stopping;
    root_proc_unlock(pid);
    return EOK;
}

/* Pid of the server behind roottask's terminal descriptor fd, or 0. */
static pid_t jc_tty_server(int fd)
{
    struct _server_info info;

    if (fd < 0 || connect_server_info(0, (uint64_t) fd, &info) != fd)
        return 0;
    return info.pid;
}

/* Snapshot pid as a link of the group graph: a process whose exit has not been
 * counted yet (orphan_gone, read under its lock), other than pid 1. Pid 1 is
 * where the kernel moves the children of a reaped parent, so counting it would
 * make the outcome depend on whether a parent that exited was reaped yet.
 */
static bool jc_link_snapshot(pid_t pid, struct proc_snap *s)
{
    return pid > 0 && pid != ROOTTASK_PID && proc_snapshot(pid, s) == EOK &&
           !s->orphan_gone;
}

/* Whether pid is in session sid, read from roottask's own slot (no kernel
 * call): a cheap filter ahead of a snapshot. Group and session change only
 * under pgrp_mutex, so it is exact for a caller that holds it.
 */
static bool jc_in_session(pid_t pid, pid_t sid, pid_t *pgrp)
{
    pid_t psid = 0;

    *pgrp = 0;
    if (pid <= 0)
        return false;
    root_process_ids(pid, &psid, pgrp);
    return psid == sid;
}

/* Whether the group pgrp of session sid has no member whose parent is in a
 * different group of the same session (POSIX 3.299 "orphaned process group").
 * Members and parents count while they are links (jc_link_snapshot).
 */
static int jc_orphaned(pid_t pgrp, pid_t sid)
{
    for (unsigned i = 0; i < root_slot_limit(); i++) {
        pid_t pid = root_slot_pid(i), g;
        struct proc_snap m, p;

        if (!jc_in_session(pid, sid, &g) || g != pgrp ||
            !jc_link_snapshot(pid, &m))
            continue;
        if (m.pgrp == pgrp && m.sid == sid && jc_link_snapshot(m.ppid, &p) &&
            p.sid == sid && p.pgrp != pgrp)
            return 0;
    }
    return 1;
}

/* Post signo to pid if it is still a live member of group pgrp in session sid,
 * and neither pid 1 nor a system server.
 *
 * Returns 1 if it was posted, else 0.
 */
static int jc_post_member(pid_t pid,
                          pid_t pgrp,
                          pid_t sid,
                          int signo,
                          pid_t sender)
{
    root_proc_info_t qinfo;
    int n = 0;

    /* Pid 1 and system servers take no terminal signal: it must not take them
     * down along with the jobs.
     */
    if (pid <= 0 || pid == ROOTTASK_PID)
        return 0;

    /* Post under the lock so the channel cannot go away with the process. */
    if (!root_proc_lock(pid))
        return 0;
    if (root_proc(pid)->system) {
        root_proc_unlock(pid);
        return 0;
    }

    /* Still a member, now that the lock is held: a signal may be kept for a
     * process that has not registered its system channel yet
     * (signal_post_locked), so one that left the group meanwhile must not get
     * it.
     */
    if (process_query_info(pid, &qinfo) == EOK && !(qinfo.flags & JC_DEAD) &&
        qinfo.pgrp == pgrp && qinfo.sess_leader == sid) {
        signal_post_locked(pid, signo, sender);
        n = 1;
    }
    root_proc_unlock(pid);
    return n;
}

/* Post signo to every live member of group pgrp in session sid, except pid 1
 * and system servers: a terminal signal must not take them down along with the
 * jobs.
 *
 * Returns the number of members signalled.
 */
static int jc_signal_group(pid_t pgrp, pid_t sid, int signo, pid_t sender)
{
    int n = 0;

    /* A stop signal is posted to an orphaned group too: a member that catches
     * it runs its handler, and one left to the default action is refused the
     * stop when it reports it (jc_stopping), as POSIX 2.4.3 discards it.
     */
    for (unsigned i = 0; i < root_slot_limit(); i++) {
        pid_t pid = root_slot_pid(i), g;

        if (!jc_in_session(pid, sid, &g) || g != pgrp)
            continue;

        n += jc_post_member(pid, pgrp, sid, signo, sender);
    }
    return n;
}

/* The groups one exit may have orphaned, sorted by pgrp, and what the table
 * pass found for each. Used only under pgrp_mutex, by one exit at a time.
 */
struct jc_cand {
    pid_t pgrp;
    unsigned char linked;  /* a member has a parent elsewhere in the session */
    unsigned char stopped; /* a live member is stopped */
};
static struct jc_cand jc_cand[ROOT_PROCESS_MAX];

static int jc_cand_cmp(const void *a, const void *b)
{
    pid_t x = ((const struct jc_cand *) a)->pgrp;
    pid_t y = ((const struct jc_cand *) b)->pgrp;

    return (x > y) - (x < y);
}

/* The entry of pgrp in the sorted jc_cand[0..n), or NULL. */
static struct jc_cand *jc_cand_find(pid_t pgrp, unsigned n)
{
    struct jc_cand key = {.pgrp = pgrp};

    return bsearch(&key, jc_cand, n, sizeof jc_cand[0], jc_cand_cmp);
}

/* proc_jobctl_orphan_exit: pid has begun to exit. POSIX _exit: a process group
 * the exit orphans, with a stopped member, is sent SIGHUP and then SIGCONT.
 * Only a link through pid can have been cut: its own group, which pid kept from
 * being orphaned if its parent is in another group of the session, and the
 * group of each child of pid in another group of the session. Called with no
 * lock held, before pid is reaped, while its children still name it.
 *
 * Exits are counted one at a time under pgrp_mutex, which every change of a
 * group or session takes too, so membership holds from the check to the
 * signals. A process stops counting as a link once its own exit has been
 * counted (orphan_gone), not when it is marked dead: of two linked processes
 * that exit at once, the second counted sees the first gone and finds the group
 * it orphans, and a zombie's link, already counted, cannot hang a group up
 * again. Each pass visits the table once; the kernel is asked only about pid's
 * children (picked out by the parent their slots record) and about the members
 * of the groups found, so an exit that orphans nothing costs no query per
 * process of the session.
 */
void proc_jobctl_orphan_exit(pid_t pid)
{
    root_proc_info_t qself;
    struct proc_snap p;
    pid_t sid, pgrp;
    unsigned n = 0, u = 0;
    int sigs[] = {SIGHUP, SIGCONT};

    proc_pgrp_lock();
    if (!root_proc_lock(pid))
        goto out;
    root_proc(pid)->orphan_gone = 1;
    if (process_query_info(pid, &qself) != EOK) {
        root_proc_unlock(pid);
        goto out;
    }
    root_proc_unlock(pid);
    sid = qself.sess_leader;
    pgrp = qself.pgrp;
    if (sid <= 0)
        goto out;
    if (jc_link_snapshot(qself.parent_pid, &p) && p.sid == sid &&
        p.pgrp != pgrp)
        jc_cand[n++] = (struct jc_cand) {.pgrp = pgrp};

    /* The children of pid in other groups of the session. The parent a slot
     * records (root_process_parent) names every child of pid, as a child is
     * reparented only when its parent is reaped, which pid is not yet; it can
     * also name a child of an earlier process with pid's number, which the
     * snapshot weeds out. So only pid's children are queried.
     */
    for (unsigned i = 0; i < root_slot_limit(); i++) {
        pid_t cpid = root_slot_pid(i), g;
        struct proc_snap c;

        if (cpid <= 0 || root_process_parent(cpid) != pid ||
            !jc_in_session(cpid, sid, &g) || g == pgrp ||
            !jc_link_snapshot(cpid, &c))
            continue;
        if (c.ppid == pid && c.sid == sid && c.pgrp != pgrp)
            jc_cand[n++] = (struct jc_cand) {.pgrp = c.pgrp};
    }
    if (n == 0)
        goto out;
    qsort(jc_cand, n, sizeof jc_cand[0], jc_cand_cmp);
    for (unsigned k = 0; k < n; k++)
        if (u == 0 || jc_cand[u - 1].pgrp != jc_cand[k].pgrp)
            jc_cand[u++] = jc_cand[k];

    /* One pass over the members of every candidate group. */
    for (unsigned i = 0; i < root_slot_limit(); i++) {
        pid_t mpid = root_slot_pid(i), g;
        struct proc_snap m, q;
        struct jc_cand *e;

        if (!jc_in_session(mpid, sid, &g) || !(e = jc_cand_find(g, u)) ||
            !jc_link_snapshot(mpid, &m))
            continue;
        if ((m.flags & RTMUX_FLG_PROC_STOPPED || m.jc_stopping) &&
            !(m.flags & JC_DEAD))
            e->stopped = 1;

        /* pid itself is no link any more (orphan_gone). */
        if (!e->linked && m.ppid != pid && jc_link_snapshot(m.ppid, &q) &&
            q.sid == sid && q.pgrp != m.pgrp)
            e->linked = 1;
    }

    /* Keep only the groups found orphaned and stopped. */
    n = u;
    u = 0;
    for (unsigned k = 0; k < n; k++)
        if (!jc_cand[k].linked && jc_cand[k].stopped)
            jc_cand[u++] = jc_cand[k];

    /* SIGHUP to every member of those groups, then SIGCONT, one pass each. */
    for (unsigned s = 0; u > 0 && s < sizeof sigs / sizeof sigs[0]; s++) {
        for (unsigned i = 0; i < root_slot_limit(); i++) {
            pid_t mpid = root_slot_pid(i), g;

            if (jc_in_session(mpid, sid, &g) && jc_cand_find(g, u))
                (void) jc_post_member(mpid, g, sid, sigs[s], pid);
        }
    }
out:
    proc_pgrp_unlock();
}

/* proc_jobctl_hangup: the session led by sid lost its terminal when its leader
 * ended: send its foreground group fg SIGHUP, and SIGCONT so that a stopped
 * member gets to act on it.
 */
void proc_jobctl_hangup(pid_t sid, pid_t fg)
{
    if (fg <= 0)
        return;
    (void) jc_signal_group(fg, sid, SIGHUP, sid);
    (void) jc_signal_group(fg, sid, SIGCONT, sid);
}

/* proc_jobctl_query — describe client pid's standing on the terminal that
 * server serves.
 *
 * _JOBCTL_CTTY is set only when pid's session has that server's terminal as its
 * controlling terminal; the others are meaningful only then.
 *
 * Returns ESRCH when pid is gone.
 */
int proc_jobctl_query(pid_t server, pid_t pid, struct _proc_jobctl_reply *out)
{
    struct proc_snap c;
    int rc;

    if ((rc = proc_snapshot(pid, &c)) != EOK)
        return rc;
    out->pgrp = c.pgrp;
    out->sid = c.sid;
    out->fg_pgrp = c.sid && c.fd >= 0 ? c.fg : 0;
    out->flags = 0;
    if (!c.sid || server == 0 || jc_tty_server(c.fd) != server)
        return EOK;
    out->flags |= _JOBCTL_CTTY;
    if (c.pgrp == c.fg)
        out->flags |= _JOBCTL_FG;
    else if (jc_orphaned(c.pgrp, c.sid)) /* only a background group matters */
        out->flags |= _JOBCTL_ORPHAN;
    out->flags |= c.tty_hold;
    return EOK;
}

/* proc_jobctl_signal_fg — signal the foreground group of the session led by
 * sid, for a terminal character (VINTR, VQUIT, VSUSP) typed on server's
 * terminal.
 *
 * Returns ESRCH when no such session is bound to that terminal.
 */
int proc_jobctl_signal_fg(pid_t server, pid_t sid, int signo)
{
    struct proc_snap l;
    int n;

    /* Only what the termios signal characters raise. */
    if ((signo != SIGINT && signo != SIGQUIT && signo != SIGTSTP) || sid <= 0)
        return EINVAL;
    /* Any live member names the session; the leader may be gone. */
    for (unsigned i = 0; i < root_slot_limit(); i++) {
        pid_t pid = root_slot_pid(i);

        if (pid == 0 || proc_snapshot(pid, &l) != EOK || l.sid != sid ||
            (l.flags & JC_DEAD) || jc_tty_server(l.fd) != server)
            continue;

        /* The foreground group lives in the session, which every member shares,
         * so the first live member is enough.
         */
        n = jc_signal_group(l.fg, sid, signo, 0);
        return n ? EOK : ESRCH;
    }
    return ESRCH;
}

/* proc_jobctl_signal_bg — send SIGTTIN or SIGTTOU to the group of background
 * client pid. Refused for any other signal and for a client that is not a
 * background member of a session controlled by server's terminal.
 */
int proc_jobctl_signal_bg(pid_t server, pid_t pid, int signo)
{
    struct _proc_jobctl_reply q;
    int rc;

    if (signo != SIGTTIN && signo != SIGTTOU)
        return EINVAL;
    if ((rc = proc_jobctl_query(server, pid, &q)) != EOK)
        return rc;
    if (!(q.flags & _JOBCTL_CTTY) || (q.flags & _JOBCTL_FG))
        return EPERM;
    return jc_signal_group(q.pgrp, q.sid, signo, 0) ? EOK : ESRCH;
}

/* proc_jobctl_setpgrp — tcsetpgrp() as seen by the terminal server: record pgrp
 * as the foreground group of client pid's session.
 *
 * ENOTTY: the terminal is not the client's controlling terminal. EPERM: pgrp is
 * not a group of the client's session. A background client that neither blocks
 * nor ignores SIGTTOU gets EIO when its group is orphaned, else SIGTTOU and
 * EINTR; a process still loading (spawned to take the terminal) is exempt.
 */
int proc_jobctl_setpgrp(pid_t server, pid_t pid, pid_t pgrp)
{
    struct _proc_jobctl_reply q;
    struct proc_snap c;
    pid_t gsid;
    int rc;

    if (pgrp <= 0)
        return EINVAL;
    if ((rc = proc_snapshot(pid, &c)) != EOK)
        return rc;
    if ((rc = proc_jobctl_query(server, pid, &q)) != EOK)
        return rc;
    if (!(q.flags & _JOBCTL_CTTY))
        return ENOTTY;

    if (proc_pgrp_session(pgrp, &gsid) != EOK || gsid != q.sid)
        return EPERM;

    if (!(q.flags & _JOBCTL_FG) && !(c.flags & RTMUX_FLG_PROC_LOADING) &&
        !(q.flags & _JOBCTL_HOLD_TTOU)) {
        if (q.flags & _JOBCTL_ORPHAN)
            return EIO;
        (void) jc_signal_group(q.pgrp, q.sid, SIGTTOU, 0);
        return EINTR;
    }

    /* Record the new foreground group on the session; every member shares it.
     * The group was checked against the session before the signal above could
     * be sent, and either may have changed since (the group's last member left
     * for a session of its own, or the client did): check again, and record,
     * with pgrp_mutex held, which every such change takes. Members read it
     * under their own lock, so take the client's.
     */
    proc_pgrp_lock();
    if (!root_proc_lock(pid)) {
        proc_pgrp_unlock();
        return ESRCH;
    }
    {
        root_process_t *tmp = root_proc(pid);
        pid_t sid;

        if (!root_session_tty(tmp, &sid) || sid != q.sid)
            rc = ENOTTY;
        else if (proc_pgrp_session(pgrp, &gsid) != EOK || gsid != q.sid)
            rc = EPERM;
        else
            root_session_set_fg(tmp, pgrp, false);
    }
    root_proc_unlock(pid);
    proc_pgrp_unlock();
    return rc;
}

/* Tell the parent a child stopped or continued: SIGCHLD, as for an exit, unless
 * the parent set SA_NOCLDSTOP or ignores SIGCHLD. waitpid(WUNTRACED) and
 * WCONTINUED still report the change.
 */
static void jc_notify_parent(pid_t pid)
{
    struct proc_snap c, p;

    if (proc_snapshot(pid, &c) != EOK || c.ppid <= 0 ||
        proc_snapshot(c.ppid, &p) != EOK || (p.flags & JC_DEAD))
        return;
    if (root_proc_lock(c.ppid)) {
        root_proc_info_t qinfo;

        /* A parent between images, with no system channel for the moment, gets
         * it when it registers one (signal_post_locked).
         */
        if (!(__atomic_load_n(&root_proc(c.ppid)->chld_hold, __ATOMIC_RELAXED) &
              (_JOBCTL_CHLD_IGN | _JOBCTL_CHLD_NOCLDSTOP)) &&
            process_query_info(c.ppid, &qinfo) == EOK &&
            !(qinfo.flags & JC_DEAD))
            signal_post_locked(c.ppid, SIGCHLD, pid);
        root_proc_unlock(c.ppid);
    }
}

/* pid is about to stop on signo (_JOBCTL_STOPPING), with its threads still
 * running. Under pgrp_mutex, which an exit holds to find the groups it orphans,
 * so the two are ordered: an exit counted before this has already orphaned the
 * group, and a terminal stop then is refused (POSIX 2.4.3), whether the
 * terminal or kill() sent it; an exit counted after it sees the stop coming
 * (jc_stopping) and sends the group SIGHUP and SIGCONT, which reach the process
 * once it has stopped. The stop takes effect, as far as the groups are
 * concerned, when it is accepted here: the process holds its threads straight
 * after the reply. A setsid() another of its threads makes in between can still
 * move it into an orphaned group, as one a thread makes during a group stop can
 * on Linux. SIGSTOP is never refused.
 *
 * The group and session are read from roottask's own slot, exact under
 * pgrp_mutex (jc_in_session); the mark is set under the process lock too, with
 * the liveness check, so it never lands in a slot since given to another
 * process.
 *
 * Returns EOK to go ahead, ECANCELED to stay running, or ESRCH.
 */
static int jc_stopping(pid_t pid, int signo)
{
    root_proc_info_t qinfo;
    pid_t sid = 0, pgrp = 0;
    int rc = ESRCH;

    proc_pgrp_lock();
    root_process_ids(pid, &sid, &pgrp);
    if ((signo == SIGTSTP || signo == SIGTTIN || signo == SIGTTOU) && sid > 0 &&
        jc_orphaned(pgrp, sid)) {
        rc = ECANCELED;
    } else if (root_proc_lock(pid)) {
        if (process_query_info(pid, &qinfo) == EOK &&
            !(qinfo.flags & JC_DEAD)) {
            root_proc(pid)->jc_stopping = 1;
            rc = EOK;
        }
        root_proc_unlock(pid);
    }
    proc_pgrp_unlock();
    return rc;
}

/* Record a stop or continue the process reported about itself, then wake the
 * parent's waiters (WUNTRACED / WCONTINUED) through the PROC_CODE_STOP/CONT
 * notification handler.
 */
static int jc_state(pid_t pid, int event, int arg)
{
    root_process_t *tmp = root_proc(pid);
    int stopped = event == _JOBCTL_STOPPED;
    root_proc_info_t qinfo;

    if (!root_proc_lock(pid))
        return ESRCH;

    /* A report racing with exit must not stamp a stop onto a process that is
     * dying: proc_terminate discards stale stop siginfo only once, so one
     * written after it would make waitpid() report a stop for a zombie.
     */
    if (process_query_info(pid, &qinfo) != EOK || (qinfo.flags & JC_DEAD)) {
        root_proc_unlock(pid);
        return ESRCH;
    }
    root_proc_record_lock();
    tmp->siginfo.si_signo = SIGCHLD;
    tmp->siginfo.si_code = stopped ? CLD_STOPPED : CLD_CONTINUED;
    tmp->siginfo.si_status = stopped ? arg : SIGCONT;
    tmp->siginfo.si_pid = pid;
    root_proc_record_unlock();

    /* Continuing must clear the flag first: the kernel refuses to release the
     * threads of a stopped process. Set under the lock, with the liveness
     * check, so exit cannot interleave.
     */
    if (stopped)
        (void) ProcessFlagsOp(pid, RTMUX_FLG_PROC_STOPPED,
                              RTMUX_FLG_PROC_CONTINUED);
    else
        (void) ProcessFlagsOp(pid, RTMUX_FLG_PROC_CONTINUED,
                              RTMUX_FLG_PROC_STOPPED);
    if (!stopped)
        tmp->jc_stopping = 0;
    wait_take_count(pid, false);
    root_proc_unlock(pid);
    (void) msg_send_notification(
        ROOTTASK_COID, -1, stopped ? PROC_CODE_STOP : PROC_CODE_CONT, pid);
    jc_notify_parent(pid);
    return EOK;
}

#ifdef CONFIG_DEBUG_INJECT
/* The three debug requests about counters and arms in the caller's slot
 * (PGRP_DEBUG_PRIVATIZE_FREES, PGRP_DEBUG_UNDO_SPLIT,
 * PGRP_DEBUG_MSYNC_DISCARD). Its process lock is held across them, and its exit
 * has not begun: the exit's cleanup needs the lock, so the caller cannot be
 * reaped, and the slot given to another process, between the look at the tag
 * and the change.
 */
static int jc_debug_own_slot(pid_t caller, int arg, int arg2)
{
    root_process_t *tmp = root_proc(caller);
    int rc = EOK;

    if (!root_proc_lock(caller))
        return ESRCH;
    if (tmp->exit_begun) {
        rc = ESRCH;
    } else if (arg == PGRP_DEBUG_PRIVATIZE_FREES) {
        if (__atomic_exchange_n(&tmp->privatize_frees, 0, __ATOMIC_RELAXED) !=
            (unsigned) arg2)
            rc = EBUSY;
    } else if (arg2 != 0 && arg2 != 1) {
        rc = EINVAL;
    } else if (arg == PGRP_DEBUG_MSYNC_DISCARD) {
        __atomic_store_n(&tmp->msync_discard, (unsigned) arg2,
                         __ATOMIC_RELAXED);
    } else {
        __atomic_store_n(&tmp->fail_undo_split, (unsigned) arg2,
                         __ATOMIC_RELAXED);
    }
    root_proc_unlock(caller);
    return rc;
}
#endif

/* proc_msg_jobctl — handle a _PROC_JOBCTL message; see sys/procmsg.h. */
int proc_msg_jobctl(ioserv_context_t *ctp, proc_jobctl_t *msg)
{
    pid_t caller = ctp->info.pid;
    pid_t pid = msg->i.pid;
    int arg = msg->i.arg;
    int arg2 = msg->i.arg2;
    int rc;

    switch (msg->i.subtype) {
    case _PROC_JOBCTL_STATE:
        switch (arg) {
        case _JOBCTL_STOPPING:
            return jc_stopping(caller, arg2);
        case _JOBCTL_STOPPED:
        case _JOBCTL_CONTINUED:
            return jc_state(caller, arg, arg2);
        case _JOBCTL_TTYMASK:
        case _JOBCTL_CHLDMASK:
            if (!root_proc_lock(caller))
                return ESRCH;
            proc_slot_hold(caller, (unsigned) arg, (unsigned) arg2, ctp->rcvid);
            root_proc_unlock(caller);
            return EOK;
        default:
            return EINVAL;
        }

    case _PROC_JOBCTL_QUERY:
        if ((rc = proc_jobctl_query(caller, pid, &msg->o)) != EOK)
            return rc;
        return IOSERV_PTR(ctp, &msg->o, sizeof msg->o);

    case _PROC_JOBCTL_SIGFG:
        return proc_jobctl_signal_fg(caller, pid, arg);

    case _PROC_JOBCTL_SIGBG:
        return proc_jobctl_signal_bg(caller, pid, arg);

    case _PROC_JOBCTL_SETPGRP:
        return proc_jobctl_setpgrp(caller, pid, arg);

#ifdef CONFIG_DEBUG_INJECT
    case _PROC_JOBCTL_DEBUG:
        if (!proc_isaccess(0, &ctp->info))
            return EPERM;
        if (arg == PGRP_DEBUG_PRIVATIZE_FREES || arg == PGRP_DEBUG_UNDO_SPLIT ||
            arg == PGRP_DEBUG_MSYNC_DISCARD)
            return jc_debug_own_slot(caller, arg, arg2);
        if ((unsigned) arg == PGRP_DEBUG_EXIT_UNMAP)
            return proc_exit_unmap_fail_arm((pid_t) arg2);
        if ((unsigned) arg == PGRP_DEBUG_REAPED)
            return root_slot_pid(ROOT_PINDEX(arg2)) == (pid_t) arg2 ? EAGAIN
                                                                    : EOK;
        if ((unsigned) arg == PGRP_DEBUG_EXIT_REAP)
            return proc_exit_reap_arm((pid_t) arg2);
        if ((unsigned) arg == PGRP_DEBUG_EXIT_MARK_GATE)
            return proc_gate_arm(&proc_exit_mark_gate, arg2);
        if ((unsigned) arg == PGRP_DEBUG_EXIT_MARK_STAGE)
            return proc_gate_stage(&proc_exit_mark_gate, arg2);
        if ((unsigned) arg == PGRP_DEBUG_WAIT_TAKE_GATE)
            return proc_wait_take_arm(arg2);
        if ((unsigned) arg == PGRP_DEBUG_WAIT_TAKE_STAGE)
            return proc_wait_take_stage(arg2);
        if ((unsigned) arg == PGRP_DEBUG_WAIT_LIST_FAIL)
            return proc_wait_list_fail_arm((pid_t) arg2);
        if ((unsigned) arg == PGRP_DEBUG_WAIT_ENTRY_GATE)
            return proc_gate_arm(&proc_wait_entry_gate, arg2);
        if ((unsigned) arg == PGRP_DEBUG_WAIT_ENTRY_STAGE)
            return proc_gate_stage(&proc_wait_entry_gate, arg2);
        if ((unsigned) arg == PGRP_DEBUG_RLIMIT_ENTRY_GATE)
            return proc_gate_arm(&proc_rlimit_entry_gate, arg2);
        if ((unsigned) arg == PGRP_DEBUG_RLIMIT_ENTRY_STAGE)
            return proc_gate_stage(&proc_rlimit_entry_gate, arg2);
        if ((unsigned) arg == PGRP_DEBUG_WAITSTOP_GATE)
            return proc_gate_arm(&procfs_waitstop_gate, arg2);
        if ((unsigned) arg == PGRP_DEBUG_WAITSTOP_STAGE)
            return proc_gate_stage(&procfs_waitstop_gate, arg2);
        if ((unsigned) arg == PGRP_DEBUG_SPAWN_NO_LOADER)
            return proc_spawn_no_loader_arm((pid_t) arg2);
        if ((unsigned) arg == PGRP_DEBUG_SLOT_CHUNK_FAIL)
            return root_process_chunk_fail_arm(arg2);
        if ((unsigned) arg == PGRP_DEBUG_QUERY_STALL)
            return root_process_query_stall_arm(arg2, caller);
        if ((unsigned) arg == PGRP_DEBUG_WRITE_FAIL)
            return mem_write_fail_arm(arg2);
        if ((unsigned) arg == PGRP_DEBUG_MSYNC_FAIL)
            return mm_sync_fail_arm(arg2);
        if (arg == PGRP_DEBUG_MAP_HOLD || arg == PGRP_DEBUG_MAP_HOLD_EARLY)
            return vm_map_hold_arm((pid_t) arg2,
                                   arg == PGRP_DEBUG_MAP_HOLD_EARLY);
        if (arg == PGRP_DEBUG_MAP_HELD)
            return vm_map_hold_state((pid_t) arg2);
        if (arg == PGRP_DEBUG_FDMEM_RELOCKED)
            return vm_fd_relocked_query(arg2);
        return proc_pgrp_window_arm((unsigned) arg, (unsigned) arg2, caller);
#endif

    default:
        return ENOSYS;
    }
}
