/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "externs.h"
#include "private.h"
#include "root-process.h"
#include <devctl/tty.h>
#include <stdatomic.h>
#include <sys/procmsg.h>

/* setsid, with pgrp_mutex held: no group or session changes under it. */
static int session_setsid(ioserv_context_t *ctp, session_t **old)
{
    root_proc_info_t qinfo;
    root_process_t *tmp = root_proc(ctp->info.pid);
    session_t *sep;

    /* POSIX: EPERM when the caller's pid names a process group, even one whose
     * only members are others now. Groups are their members
     * (proc_pgrp_session), so this is not "the caller's own group id equals its
     * pid". Asked before the caller's slot is locked: the scan locks each slot
     * in turn.
     */
    if (proc_pgrp_session(ctp->info.pid, NULL) == EOK) {
        return EPERM;
    }

    if (!root_proc_lock(ctp->info.pid)) {
        return EL2HLT;
    }
    if (process_query_info(ctp->info.pid, &qinfo) != EOK) {
        return proc_error(ESRCH, ctp->info.pid);
    }
    /* Must not already be a session leader */
    if (qinfo.flags & RTMUX_FLG_PROC_SLEADER) {
        return proc_error(EPERM, ctp->info.pid);
    }

    /* Session struct lives in roottask heap end-to-end now. */
    if (!(sep = malloc(sizeof *sep))) {
        return proc_error(ENOMEM, ctp->info.pid);
    }

    /* The group the caller leads from now on; pgrp_mutex keeps another from
     * taking the id between the check above and this.
     */
    if (proc_pgrp_new(ctp->info.pid) != EOK) {
        free(sep);
        return proc_error(EPERM, ctp->info.pid);
    }
    memset(sep, 0, sizeof(*sep));
    sep->links = 1;
    sep->leader = ctp->info.pid;
    sep->pgrp = sep->fd = -1;
    *old = tmp->session; /* the caller drops its link, outside pgrp_mutex */
    (void) ProcessFlagsOp(ctp->info.pid, RTMUX_FLG_PROC_SLEADER, 0);
    tmp->session = sep;
    ctp->status = ctp->info.pid;

    root_proc_unlock(ctp->info.pid);
    return EOK;
}

/* A binding is reserved by server pid before sending OPENFD. Keep it on this
 * list through the final unbind reply, even after the last process slot has
 * disappeared. Only short list operations hold the mutex.
 */
static pthread_mutex_t tty_bind_mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t tty_changed = PTHREAD_COND_INITIALIZER;
static session_t *tty_sessions;

/* The last line generation handed to a terminal server: one for each binding
 * that ended, never reused, for every terminal.
 */
static _Atomic uint32_t tty_generation;

void proc_tty_init(void)
{
    root_mutex_init_pi(&tty_bind_mutex);
}

static void tty_unlist(session_t *sep)
{
    session_t **link = &tty_sessions;
    while (*link && *link != sep)
        link = &(*link)->tty_next;
    if (*link)
        *link = sep->tty_next;
    sep->tty_next = NULL;
    sep->tty_server = 0;
}

/* One queued operation per session permits a normal detach followed by a
 * rebind, without parking the dispatch pool behind an unresponsive server. A
 * reference held by the caller keeps sep alive across the timed wait.
 */
static int tty_claim(session_t *sep, pid_t server)
{
    struct timespec deadline;
    int rc = EOK;

    pthread_mutex_lock(&tty_bind_mutex);
    if (sep->tty_changing) {
        if (sep->tty_waiter || clock_gettime(CLOCK_REALTIME, &deadline) < 0) {
            rc = EBUSY;
            goto out;
        }
        deadline.tv_sec++;
        sep->tty_waiter = true;
        while (sep->tty_changing && rc == EOK)
            rc = pthread_cond_timedwait(&tty_changed, &tty_bind_mutex,
                                        &deadline);
        sep->tty_waiter = false;
        if (rc != EOK)
            goto out;
    }
    if (server) {
        if (sep->tty_dead) {
            rc = ESRCH;
            goto out;
        }
        if (sep->fd != -1) {
            struct _server_info info;
            if (connect_server_info(0, (uint64_t) sep->fd, &info) == sep->fd) {
                rc = EPERM;
                goto out;
            }
            (void) connect_detach_r((uint64_t) sep->fd);
            sep->fd = -1;
            tty_unlist(sep);
        }
        for (session_t *other = tty_sessions; other; other = other->tty_next) {
            if (other->tty_server == server) {
                rc = EPERM;
                goto out;
            }
        }
        sep->tty_server = server;
        sep->tty_next = tty_sessions;
        tty_sessions = sep;
    }
    sep->tty_changing = true;
out:
    pthread_mutex_unlock(&tty_bind_mutex);
    return rc;
}

static void tty_finish(session_t *sep)
{
    pthread_mutex_lock(&tty_bind_mutex);
    if (sep->tty_server && sep->fd == -1)
        tty_unlist(sep);
    sep->tty_changing = false;
    if (sep->tty_waiter)
        pthread_cond_broadcast(&tty_changed);
    pthread_mutex_unlock(&tty_bind_mutex);
}

/* Reserve a spare dispatch worker, trying for about a second: letting a
 * terminal go is not left undone for a shortage that passes. 0, or -1.
 */
static int tty_reserve(void)
{
    static const struct timespec nap = {.tv_nsec = 1000000};

    for (int tries = 0;; tries++) {
        if (proc_thread_pool_reserve() == 0)
            return 0;
        if (tries == 1000)
            return -1;
        (void) nanosleep(&nap, NULL);
    }
}

/* Take the terminal behind fd back from its session and close fd: root holds it
 * again, and no session has it. With ended, the line also moves to a new
 * generation, so that what the session had open on it can no longer read or
 * control it; only root letting its own terminal go keeps the generation.
 * reserved: the caller holds a spare dispatch worker; else one is waited for a
 * while here. 0, or an errno when a server that is still there did not take the
 * line back: fd is then left open, so that it can be tried again.
 */
static int tty_release(int fd, bool reserved, bool ended)
{
    struct tty_owner owner = {0};
    pid_t none = 0;
    int err = 0;

    if (!reserved && tty_reserve() != 0)
        return EAGAIN; /* neither devctl nor close can send without one */
    if (ended)
        owner.gen = atomic_fetch_add(&tty_generation, 1) + 1;
    /* The holder first: nobody reads the line between the two. */
    if (_devctl(fd, DEVCTL_TTY_SET_OWNER, &owner, sizeof owner, 0) == -1 &&
        errno != ESRCH && errno != EBADF)
        err = errno;
    if (!err) {
        (void) _devctl(fd, DEVCTL_TTY_SET_SID, &none, sizeof none, 0);
        close(fd);
    } else {
        root_warn("session: cannot take a terminal back (errno %d)\n", err);
    }
    if (!reserved)
        proc_thread_pool_reserve_done();
    return err;
}

/* Put back the terminal fd that could not be taken from sep. */
static void tty_restore(session_t *sep, int fd)
{
    proc_pgrp_lock();
    sep->fd = fd;
    proc_pgrp_unlock();
}

/* From here on no terminal is bound for sep, whose leader is ending. */
static void session_set_dead(session_t *sep)
{
    pthread_mutex_lock(&tty_bind_mutex);
    sep->tty_dead = true;
    pthread_mutex_unlock(&tty_bind_mutex);
}

static bool session_dead(session_t *sep)
{
    bool dead;

    pthread_mutex_lock(&tty_bind_mutex);
    dead = sep->tty_dead;
    pthread_mutex_unlock(&tty_bind_mutex);
    return dead;
}

/* Take the terminal of sep, which the caller has claimed, back from it and move
 * the line to a new generation. With ended_leader, the pid of the session's
 * leader that has ended, the foreground group is hung up too (SIGHUP, then
 * SIGCONT for its stopped members). reserved: the caller holds a spare dispatch
 * worker; else one is waited for a while. 0, or an errno when the line could
 * not be taken: the binding then stays, for a later revoke or the session's
 * last member to take. Ends the claim.
 */
static int session_take_tty(session_t *sep, pid_t ended_leader, bool reserved)
{
    pid_t fg;
    int fd, err = EOK;

    proc_pgrp_lock();
    fd = sep->fd;
    fg = sep->pgrp;
    sep->fd = -1;
    proc_pgrp_unlock();
    if (fd >= 0 && (err = tty_release(fd, reserved, true)) != 0)
        tty_restore(sep, fd);
    tty_finish(sep);
    if (fd >= 0 && ended_leader)
        proc_jobctl_hangup(ended_leader, fg);
    return err;
}

/* Reopen what the client's descriptor id, described by info, is open on, asking
 * its server for ioflag in the client's name. The new descriptor, or an errno
 * negated.
 */
static int tty_openfd(ioserv_context_t *ctp,
                      const struct _server_info *info,
                      int id,
                      unsigned ioflag)
{
    io_openfd_t msg;
    int fd, err;

    fd = connect_attach(info->nd, info->pid, info->chid, 0, 0);
    if (fd == -1)
        return -errno;
    /* send the openfd message (no share flags) */
    memset(&msg.i, 0, sizeof msg.i);
    msg.i.type = _IO_OPENFD;
    msg.i.combine_len = sizeof msg.i;
    msg.i.ioflag = ioflag;
    msg.i.xtype = _IO_OPENFD_NONE;
    msg.i.info = *info;
    msg.i.info.nd = ctp->info.srcnd;
    msg.i.info.pid = ctp->info.pid;
    msg.i.info.coid = id;

    /* ipc-send: roottask-fsio -> romfs,lkl-fsd,dev-nvme,pipe */
    if (msg_sendnc(fd, &msg.i, sizeof msg.i, 0, 0) == -1) {
        err = errno;
        connect_detach_r((uint64_t) fd);
        return -err;
    }
    if (_devctl(fd, DEVCTL_TTY_ISATTY, 0, 0, 0) == -1) {
        close(fd);
        return -ENOTTY;
    }
    return fd;
}

/* Probes, each a session asking a server about a terminal before reserving it,
 * and kept listed until its request is over: the calls that follow go to the
 * same server. A server that does not answer keeps one worker for a session,
 * and this many for one user.
 */
#define TTY_PROBES_MAX 8
struct tty_probe {
    session_t *sep;
    uid_t uid;
    struct tty_probe *next;
};
static struct tty_probe *tty_probes;

/* probe no longer stands for its session, which may be about to be freed. */
static void tty_probe_forget(struct tty_probe *probe)
{
    pthread_mutex_lock(&tty_bind_mutex);
    probe->sep = NULL;
    pthread_mutex_unlock(&tty_bind_mutex);
}

/* Take probe off the list, if it is on it. */
static void tty_probe_end(struct tty_probe *probe)
{
    struct tty_probe **link;

    pthread_mutex_lock(&tty_bind_mutex);
    for (link = &tty_probes; *link && *link != probe; link = &(*link)->next)
        ;
    if (*link)
        *link = probe->next;
    pthread_mutex_unlock(&tty_bind_mutex);
}

/* Whether the leader of probe->sep may bind the terminal on its descriptor id:
 * it is one, and open for reading. Asked before the server's terminal is
 * reserved, which then no request for anything else can hold up, and without
 * reserving the session, whose own terminal stays free to be taken while a
 * server is slow. 0 or an errno: EPERM for a session that has a terminal, EBUSY
 * while it has a probe listed, EAGAIN while its user has TTY_PROBES_MAX. probe
 * stays listed until tty_probe_end.
 */
static int tty_probe(ioserv_context_t *ctp,
                     struct tty_probe *probe,
                     const struct _server_info *info,
                     int id)
{
    session_t *sep = probe->sep;
    struct tty_probe *p;
    struct _server_info bound;
    int fd, n = 0, status = EOK;

    pthread_mutex_lock(&tty_bind_mutex);
    if (!sep->tty_changing && sep->fd != -1 &&
        connect_server_info(0, (uint64_t) sep->fd, &bound) == sep->fd)
        status = EPERM;
    for (p = tty_probes; p && status == EOK; p = p->next) {
        if (p->sep == sep)
            status = EBUSY;
        else if (p->uid == probe->uid && ++n == TTY_PROBES_MAX)
            status = EAGAIN;
    }
    if (status == EOK) {
        probe->next = tty_probes;
        tty_probes = probe;
    }
    pthread_mutex_unlock(&tty_bind_mutex);
    if (status != EOK)
        return status;

    fd = tty_openfd(ctp, info, id, _IO_FLAG_RD | _IO_FLAG_WR);
    if (fd < 0)
        return -fd;
    close(fd);
    return EOK;
}

/* Drop one link on a session. The last drop lets go of the terminal, if one is
 * bound, while the session still holds it, so that a session that binds the
 * terminal next is not unbound by this one's message, and frees the session. No
 * lock held.
 */
void proc_session_unref(session_t *sep)
{
    if (atomic_sub_value(&sep->links, 1) != 1)
        return;
    if (sep->fd >= 0) {
        int fd = sep->fd;
        sep->fd = -1;
        /* Nothing is left to try again from. */
        if (tty_release(fd, false, true) != 0)
            (void) connect_detach_r((uint64_t) fd);
        tty_finish(sep);
    }
    free(sep);
}

/* TCSETSID: bind the caller's session to the terminal on descriptor id, or (id
 * -1) let it go.
 */
static int session_tcsetsid(ioserv_context_t *ctp, proc_session_t *msg)
{
    struct _server_info info;
    struct tty_probe probe = {0};
    session_t *sep;
    pid_t sid, pgid;
    int fd;
    int status = EOK;
    root_proc_info_t qinfo;
    struct _client_info cred;

    /* Pin the session while the group lock excludes setsid and the slot lock
     * still protects the reference from a departing process.
     */
    proc_pgrp_lock();
    sep = root_session_link_of(ctp->info.pid, &sid, &pgid);
    if (!sep || sid != ctp->info.pid || sid != msg->i.sid) {
        status = EPERM;
    } else if (!root_proc_lock(ctp->info.pid)) {
        status = ESRCH;
    } else {
        status = process_query_info(ctp->info.pid, &qinfo);
        if (status == EOK && !(qinfo.flags & RTMUX_FLG_PROC_SLEADER))
            status = EPERM;
        root_proc_unlock(ctp->info.pid);
    }
    proc_pgrp_unlock();
    if (status != EOK)
        goto unref;
    if (connect_client_info(ctp->info.scoid, &cred, 0) == -1) {
        status = errno;
        goto unref;
    }
    if (proc_thread_pool_reserve() != 0) {
        status = EAGAIN;
        goto unref;
    }

    if (msg->i.id == -1) {
        status = tty_claim(sep, 0);
        if (status != EOK)
            goto done;
        fd = sep->fd;
        sep->fd = -1;
        proc_pgrp_window(PGRP_WINDOW_DETACH);
        if (fd >= 0) {
            status =
                tty_release(fd, true, cred.cred.euid != 0 || sep->tty_uid != 0);
            if (status != EOK)
                tty_restore(sep, fd);
        }
        goto finish;
    }

    if (connect_server_info(ctp->info.pid, (uint64_t) msg->i.id, &info) !=
        msg->i.id) {
        status = EBADF;
        goto done;
    }
    probe.sep = sep;
    probe.uid = cred.cred.euid;
    status = tty_probe(ctp, &probe, &info, msg->i.id);
    if (status != EOK)
        goto done;
    status = tty_claim(sep, info.pid);
    if (status != EOK)
        goto done;
    /* Again, now that nothing else can bind or take the terminal. */
    fd = tty_openfd(ctp, &info, msg->i.id, _IO_FLAG_RD | _IO_FLAG_WR);
    if (fd < 0) {
        status = -fd;
        goto finish;
    }

    if (_devctl(fd, DEVCTL_TTY_SET_SID, &sep->leader, sizeof sep->leader, 0) ==
        -1) {
        status = errno;
        close(fd);
        goto finish;
    }
    /* The terminal is the leader's user's while the binding lasts. */
    {
        struct tty_owner owner = {.uid = cred.cred.euid, .gid = cred.cred.egid};

        if (_devctl(fd, DEVCTL_TTY_SET_OWNER, &owner, sizeof owner, 0) == -1) {
            status = errno;
            if (tty_release(fd, true, false) != 0)
                (void) connect_detach_r((uint64_t) fd);
            goto finish;
        }
    }
    /* The foreground group is what tcsetpgrp records, under pgrp_mutex. */
    sep->tty_uid = cred.cred.euid;
    proc_pgrp_lock();
    sep->fd = fd;
    sep->pgrp = sep->leader; /* Posix.1 7.1.1.3: the leader's group leads */
    proc_pgrp_unlock();

    /* The leader ended while the server was being asked, and its hangup may
     * have given up waiting for this binding.
     */
    if (session_dead(sep)) {
        status = ESRCH;
        session_take_tty(sep, sep->leader, true);
        goto done;
    }
finish:
    tty_finish(sep);
done:
    proc_thread_pool_reserve_done();
unref:
    if (sep) {
        /* Dropping the last link may free sep, and may ask the server to let
         * the terminal go: the user stays charged for that, the session no
         * longer.
         */
        tty_probe_forget(&probe);
        proc_session_unref(sep);
    }
    tty_probe_end(&probe);
    return status;
}

/* The leader of sep, process leader, is ending. Its terminal, if it has one, is
 * taken back. No binding is made for the session from here on, and one under
 * way is waited out and taken back too, for about ten seconds. No lock held.
 */
static void session_hangup(session_t *sep, pid_t leader)
{
    static const struct timespec nap = {.tv_nsec = 1000000};
    int rc, waited = 0;

    session_set_dead(sep);

    /* A claim that times out has itself waited a second. */
    while ((rc = tty_claim(sep, 0)) != EOK && waited < 10000) {
        waited += rc == ETIMEDOUT ? 1000 : 1;
        (void) nanosleep(&nap, NULL);
    }
    if (rc != EOK) {
        root_warn("session: pid %d: its terminal stays busy (%d)\n",
                  (int) leader, rc);
        return;
    }
    (void) session_take_tty(sep, leader, false);
}

/* proc_session_leader_link: a link on the session that process pid leads, or
 * NULL when it leads none. For proc_session_leader_hangup, which drops it.
 */
session_t *proc_session_leader_link(pid_t pid)
{
    pid_t sid, pgid;
    session_t *sep = root_session_link_of(pid, &sid, &pgid);

    if (sep && (sid != pid || pid == ROOTTASK_PID)) {
        proc_session_unref(sep);
        sep = NULL;
    }
    /* Before the parent can hear of the exit: a revoke then knows it. */
    if (sep)
        session_set_dead(sep);
    return sep;
}

/* proc_session_leader_hangup: the leader of sep, process pid, has ended: end
 * the session's hold on its terminal, and drop the link. It sends to the
 * terminal's server, so it comes after the rest of the leader's cleanup, which
 * a server that does not answer then holds up no part of. No lock held.
 */
void proc_session_leader_hangup(session_t *sep, pid_t pid)
{
    session_hangup(sep, pid);
    proc_session_unref(sep);
}

/* Whether the leader of sep has begun to exit, or is gone. */
static bool session_leader_ending(session_t *sep)
{
    root_proc_info_t qinfo;

    return session_dead(sep) ||
           process_query_info(sep->leader, &qinfo) != EOK ||
           (qinfo.flags & (RTMUX_FLG_PROC_TERMING | RTMUX_FLG_PROC_ZOMBIE));
}

/* Move the terminal behind fd, which no session has bound, to a new generation
 * all the same: what an earlier binding left open on it, or a release that
 * failed with nothing left to retry from, ends here. The terminal of server is
 * reserved meanwhile. Called with tty_bind_mutex held, which it drops, and a
 * spare worker reserved. Consumes fd. 0 or an errno.
 */
static int tty_revoke_unbound(pid_t server, int fd)
{
    session_t hold = {
        .links = 1, .fd = -1, .tty_server = server, .tty_changing = true};
    int err;

    hold.tty_next = tty_sessions;
    tty_sessions = &hold;
    pthread_mutex_unlock(&tty_bind_mutex);
    err = tty_release(fd, true, true);
    if (err != 0)
        close(fd);
    tty_finish(&hold);
    return err;
}

/* TTY_REVOKE: take the terminal on the caller's descriptor id from the session
 * that holds it, if one does, and move it to a new generation, so that a new
 * session can have it and nothing opened before can read it. Root only. A
 * living session is not signalled: it is the caller's own as often as not
 * (getty under init). One whose leader is ending is hung up as its exit would,
 * since a wait for the leader can return before that exit got here. EBUSY while
 * a binding of that terminal is changing. EIO for a descriptor that an ended
 * binding left behind.
 */
static int session_tty_revoke(ioserv_context_t *ctp, proc_session_t *msg)
{
    struct _server_info info;
    session_t *sep;
    uint32_t links = 0;
    pid_t ended = 0;
    int fd, status;

    if (!proc_isaccess(0, &ctp->info))
        return EPERM;
    if (connect_server_info(ctp->info.pid, (uint64_t) msg->i.id, &info) !=
        msg->i.id)
        return EBADF;
    if (proc_thread_pool_reserve() != 0)
        return EAGAIN;

    fd = tty_openfd(ctp, &info, msg->i.id, 0);
    if (fd < 0) {
        status = -fd;
        goto done;
    }

    pthread_mutex_lock(&tty_bind_mutex);
    for (sep = tty_sessions; sep && sep->tty_server != info.pid;
         sep = sep->tty_next)
        ;
    if (!sep) {
        status = tty_revoke_unbound(info.pid, fd);
        goto done;
    }

    /* A listed session is not freed while the lock is held, but its last link
     * may be gone: then it is letting the terminal go itself.
     */
    if (!sep->tty_changing) {
        links = __atomic_load_n(&sep->links, __ATOMIC_RELAXED);
        while (links && !__atomic_compare_exchange_n(
                            &sep->links, &links, links + 1, false,
                            __ATOMIC_ACQ_REL, __ATOMIC_RELAXED))
            ;
    }
    if (links)
        sep->tty_changing = true;
    pthread_mutex_unlock(&tty_bind_mutex);
    close(fd);
    if (!links) {
        status = EBUSY;
        goto done;
    }

    if (session_leader_ending(sep)) {
        session_set_dead(sep);
        ended = sep->leader;
    }
    status = session_take_tty(sep, ended, true);
    proc_session_unref(sep);
done:
    proc_thread_pool_reserve_done();
    return status;
}

/* SETPGRP: record group id as the foreground group of the session led by sid,
 * for a terminal server. pgrp_mutex held, so that the group cannot lose its
 * last member to another session between the check and the record.
 */
static int session_setpgrp(ioserv_context_t *ctp, proc_session_t *msg)
{
    pid_t sid_pid = (pid_t) msg->i.sid;
    pid_t id_pid = (pid_t) msg->i.id;
    root_proc_info_t qinfo;
    session_t *sep;
    pid_t leader, gsid;

    if (!proc_isaccess(0, &ctp->info)) {
        return ENOSYS;
    }
    /* A failed lock holds nothing, so it must not go through proc_error. */
    if (!root_proc_lock(sid_pid)) {
        return EINVAL;
    }
    if (process_query_info(sid_pid, &qinfo) != EOK ||
        !(qinfo.flags & RTMUX_FLG_PROC_SLEADER) ||
        !(sep = root_proc(sid_pid)->session) || sep->fd < 0) {
        return proc_error(EINVAL, sid_pid);
    }
    leader = root_session_leader(root_proc(sid_pid));
    root_proc_unlock(sid_pid);

    /* The group, named by id_pid, is its members: the process it is named for
     * may be gone. The leader's own group (id equal to sid) is the leader's
     * group.
     */
    if (sid_pid != id_pid) {
        if (proc_pgrp_session(id_pid, &gsid) != EOK)
            return EINVAL;
        if (gsid != leader)
            return EPERM;
    }

    /* The session outlives the unlock only while its leader does; look it up
     * again, under the lock, to record the group.
     */
    if (!root_proc_lock(sid_pid))
        return EINVAL;
    sep = root_proc(sid_pid)->session;
    if (sep && sep->fd >= 0)
        sep->pgrp =
            sid_pid == id_pid ? root_process_pgrp(root_proc(sid_pid)) : id_pid;
    root_proc_unlock(sid_pid);
    return EOK;
}

/* proc_msg_session — handle a _PROC_SESSION message.
 *
 * Dispatches the session events: TCSETSID (assign / drop a controlling
 * terminal), TTY_REVOKE (take one from its session), SETSID (create a new
 * session), and SETPGRP (move a process into a process group).
 *
 * Parameters:
 *   ctp : I/O service context (ctp->info.pid = calling process)
 *   msg : the session request (i.event selects the operation)
 * Return value: EOK / an errno, or a IOSERV_* status code.
 */
int proc_msg_session(ioserv_context_t *ctp, proc_session_t *msg)
{
    switch (msg->i.event) {
    case _PROC_SESSION_TCSETSID:
        return session_tcsetsid(ctp, msg);

    case _PROC_SESSION_TTY_REVOKE:
        return session_tty_revoke(ctp, msg);

    case _PROC_SESSION_SETSID: {
        session_t *old = NULL;
        int rc;

        proc_pgrp_lock();
        rc = session_setsid(ctp, &old);
        proc_pgrp_unlock();
        if (old)
            proc_session_unref(old);
        return rc;
    }

    case _PROC_SESSION_SETPGRP: {
        int rc;

        proc_pgrp_lock();
        rc = session_setpgrp(ctp, msg);
        proc_pgrp_unlock();
        return rc;
    }

    case _PROC_SESSION_VALIDATE_PGRP: {
        pid_t pgrp = (pid_t) msg->i.id;
        pid_t gsid;
        root_proc_info_t qinfo;

        if (pgrp <= 0)
            return EINVAL;

        if (!root_proc_lock(ctp->info.pid))
            return EPERM;
        if (process_query_info(ctp->info.pid, &qinfo) != EOK) {
            root_proc_unlock(ctp->info.pid);
            return EPERM;
        }
        root_proc_unlock(ctp->info.pid);

        /* A group exists while it has a member, and must be in the caller's
         * session.
         */
        if (proc_pgrp_session(pgrp, &gsid) != EOK || gsid != qinfo.sess_leader)
            return EPERM;
        return EOK;
    }

    default:
        break;
    }

    return ENOSYS;
}
