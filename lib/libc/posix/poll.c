/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * (c) 2026 RTMux contributors
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <string.h>
#include <pthread.h>
#include <time.h>
#include <sys/poll.h>
#include <sys/stat.h>
#include <sys/iomsg.h>
#include <sys/siginfo.h>
#include <sys/rtmux-core.h>

#include <posix.h>
#include "signal-state.h"
#include "timeout-arm.h"

/* Ask a descriptor's I/O service which of the requested conditions are
 * currently satisfied, using the _IO_NOTIFY "poll and disarm" action, and map
 * the result to revents. A service with no notify handler answers ENOSYS; a
 * regular file or directory is genuinely always ready, so it satisfies the
 * requested read/write events at once. Any other ENOSYS descriptor is not
 * pollable, so report POLLERR rather than a false always-ready that would
 * provoke a blocking read. A bad descriptor is POLLNVAL. POLLERR/POLLNVAL are
 * reported regardless of the requested events. The POLL action also disarms any
 * notification a prior _NOTIFY_ACTION_CONDARM left on the descriptor, so this
 * doubles as the disarm pass after a blocking wait. A service reports the
 * output-only POLLHUP/POLLERR conditions (e.g. a pipe read end whose writer
 * closed) through the extended flags field, folded into revents here. A service
 * that runs out of memory answering is neither ready nor in error: that returns
 * -1, and poll() fails with EAGAIN rather than report a false POLLERR. Send fd
 * an _IO_NOTIFY of action for the conditions behind events: input, output, and
 * out-of-band data for POLLPRI. A coid of -1 asks for no notification; any
 * other names the connection a pulse goes to.
 */
static int poll_notify(int fd,
                       int action,
                       short events,
                       int coid,
                       io_notify_t *msg)
{
    unsigned cond = 0;

    if (events & POLLIN)
        cond |= (unsigned) _NOTIFY_COND_INPUT;
    if (events & POLLOUT)
        cond |= (unsigned) _NOTIFY_COND_OUTPUT;
    if (events & POLLPRI)
        cond |= (unsigned) _NOTIFY_COND_OBAND;

    memset(msg, 0, sizeof *msg);
    msg->i.type = _IO_NOTIFY;
    msg->i.combine_len = sizeof msg->i;
    msg->i.action = action;
    msg->i.flags = cond;
    if (coid == -1)
        SIGEV_NONE_INIT(&msg->i.event);
    else /* Priority -1: the pulse inherits the receiver's priority. */
        SIGEV_NOTIFICATION_INIT(&msg->i.event, coid, -1, 0, 0);
    return msg_sendnc(fd, &msg->i, sizeof msg->i, &msg->o, sizeof msg->o);
}

/* The revents a notify reply reports for the requested events. The service
 * reports the output-only hangup and error conditions regardless of the
 * request.
 */
static short poll_reply_revents(const io_notify_t *msg, short events)
{
    unsigned sat = msg->o.flags;
    short revents = 0;

    if ((events & POLLIN) && (sat & (unsigned) _NOTIFY_COND_INPUT))
        revents |= POLLRDNORM;
    if ((events & POLLOUT) && (sat & (unsigned) _NOTIFY_COND_OUTPUT))
        revents |= POLLOUT;
    if ((events & POLLPRI) && (sat & (unsigned) _NOTIFY_COND_OBAND))
        revents |= POLLPRI;
    revents |= (short) (msg->o.flags_exten & (unsigned) (POLLHUP | POLLERR));
    return revents;
}

/* The revents of fd, whose service has no readiness notification (ENOSYS). Only
 * a regular file or directory is genuinely always ready, and only for reading
 * and writing; other descriptors are not pollable yet.
 */
static short poll_unnotified_revents(int fd, short events)
{
    struct stat st;
    short revents = 0;

    if (fstat(fd, &st) != 0 || (!S_ISREG(st.st_mode) && !S_ISDIR(st.st_mode)))
        return POLLERR;
    if (events & POLLIN)
        revents |= POLLRDNORM;
    if (events & POLLOUT)
        revents |= POLLOUT;
    return revents;
}

static short poll_query(int fd, short events)
{
    io_notify_t msg;

    if (poll_notify(fd, _NOTIFY_ACTION_POLL, events, -1, &msg) == -1) {
        if (errno == EBADF)
            return POLLNVAL;
        if (errno == ENOMEM)
            return -1;
        if (errno != ENOSYS)
            return POLLERR;
        return poll_unnotified_revents(fd, events);
    }
    return poll_reply_revents(&msg, events);
}

/* Non-blocking pass: set every descriptor's revents and return the ready count.
 * A negative descriptor is ignored. Because poll_query issues the POLL action,
 * this also disarms any notification still armed from a prior wait. Every
 * descriptor is visited even after a service runs out of memory, so none is
 * left armed; the pass then returns -1 with errno set to EAGAIN. With keep_err,
 * a descriptor whose revents held an arm's POLLERR or POLLNVAL and that the
 * query finds not ready keeps that error: a failed arm cannot be waited on, so
 * the wait must report it rather than retry it without blocking.
 */
static int poll_collect(struct pollfd *fds, nfds_t nfds, int keep_err)
{
    int ready = 0, nomem = 0;
    nfds_t i;

    for (i = 0; i < nfds; i++) {
        short revents, armerr = 0;

        if (keep_err)
            armerr = fds[i].revents & (short) (POLLERR | POLLNVAL);
        fds[i].revents = 0;
        if (fds[i].fd < 0)
            continue;
        revents = poll_query(fds[i].fd, fds[i].events);
        if (revents == -1) {
            nomem = 1;
            continue;
        }
        if (!revents)
            revents = armerr;
        fds[i].revents = revents;
        if (revents)
            ready++;
    }
    if (nomem) {
        errno = EAGAIN; /* POSIX: internal allocation failed */
        return -1;
    }
    return ready;
}

static int poll_scan(struct pollfd *fds, nfds_t nfds)
{
    return poll_collect(fds, nfds, 0);
}

/* Cancellation cleanup for a wait: poll is a cancellation point, and a thread
 * cancelled while blocked never reaches the disarm pass, so its arms would stay
 * on the descriptors and later fire at a connection the process has reused.
 */
struct poll_set {
    struct pollfd *fds;
    nfds_t nfds;
};

static void poll_disarm(void *arg)
{
    const struct poll_set *set = arg;
    int saved = errno;

    (void) poll_scan(set->fds, set->nfds);
    errno = saved;
}

/* The private channel a wait receives readiness pulses on. */
struct poll_chan {
    int chid;
    int coid;
};

/* Leaves errno as it was, so a caller's result survives the release. */
static void poll_chan_release(void *arg)
{
    const struct poll_chan *ch = arg;
    int saved = errno;

    if (ch->coid != -1)
        __connect_detach((uint64_t) ch->coid);
    if (ch->chid != -1)
        (void) channel_destroy(ch->chid);
    errno = saved;
}

/* Arm a readiness notification on fd that delivers a pulse to coid when a
 * requested condition later becomes satisfied. _NOTIFY_ACTION_CONDARM arms only
 * if nothing is satisfied yet: the service answers EAGAIN once armed, or
 * replies with the already-satisfied conditions (no arm, no pulse) if the
 * descriptor is ready now.
 *
 * Returns the satisfied revents (non-zero, fd not armed), 0 (armed, a pulse
 * will follow, or never ready: a file with no notification that the events ask
 * nothing of), or POLLNVAL/POLLERR on error. A service with no notification is
 * answered as poll_query answers it, so an arm and the scan after it agree. A
 * service that could not record the arm (ENOMEM) returns -1: the descriptor is
 * neither ready nor in error, so poll() must fail with EAGAIN rather than
 * report a condition.
 */
static short poll_arm(int fd, short events, int coid)
{
    io_notify_t msg;

    if (poll_notify(fd, _NOTIFY_ACTION_CONDARM, events, coid, &msg) == -1) {
        if (errno == EAGAIN) /* armed; a pulse will wake the poll */
            return 0;
        if (errno == EBADF)
            return POLLNVAL;
        if (errno == ENOMEM)
            return -1;
        if (errno == ENOSYS)
            return poll_unnotified_revents(fd, events);
        return POLLERR;
    }
    return poll_reply_revents(&msg, events);
}

/* Arm every waitable descriptor, filling revents for any already ready.
 * Returns the ready count, or -1 when a service could not record an arm.
 */
static int poll_arm_all(struct pollfd *fds, nfds_t nfds, int coid)
{
    int ready = 0;
    nfds_t i;

    for (i = 0; i < nfds; i++) {
        short revents;

        fds[i].revents = 0;
        if (fds[i].fd < 0)
            continue;
        revents = poll_arm(fds[i].fd, fds[i].events, coid);
        if (revents == -1)
            return -1;
        fds[i].revents = revents;
        if (revents)
            ready++;
    }
    return ready;
}

/* True once the monotonic clock has reached the deadline. */
static int poll_deadline_passed(const struct timespec *deadline)
{
    struct timespec now;

    clock_gettime(CLOCK_MONOTONIC, &now);
    return now.tv_sec > deadline->tv_sec ||
           (now.tv_sec == deadline->tv_sec && now.tv_nsec >= deadline->tv_nsec);
}

/* The syscall-testing fixture defines this to consume the readiness a wait saw
 * before the wait collects it; a program without it pays one test.
 */
extern void __rtmux_test_poll_ready(struct pollfd *fds, nfds_t nfds)
    __attribute__((weak));

/* Block until a descriptor becomes ready or the timeout elapses. Arms a
 * SIGEV_NOTIFICATION on each not-ready descriptor pointing at a private
 * channel, then waits on that channel with a receive timeout. A pulse re-runs
 * the level-triggered scan; a timeout returns 0; a signal returns -1/EINTR.
 * timeout_ms == -1 blocks indefinitely. With no waitable descriptor (nfds 0 or
 * all negative) it degenerates to a pure timed/indefinite wait.
 *
 * A caught signal reaches the wait one of two ways. A pselect or ppoll wait (w
 * NULL) gets a pulse on coid from the signal's delivery (pselect_coid). A plain
 * poll passes the deferred waiter it registered (see poll): a delivery during a
 * receive breaks it with EINTR, and one while the wait arms or collects, whose
 * sends must not be broken, makes the next receive fail with EINTR before it
 * blocks; poll reports one found as the wait ran out.
 */
static int poll_wait_channel(struct pollfd *fds,
                             nfds_t nfds,
                             int timeout_ms,
                             int chid,
                             int coid,
                             libc_waiter_t *w)
{
    struct poll_set set = {.fds = fds, .nfds = nfds};
    struct timespec deadline;
    int ready, err = 0, scanned = 0;

    if (timeout_ms >= 0) {
        clock_gettime(CLOCK_MONOTONIC, &deadline);
        deadline.tv_sec += timeout_ms / 1000;
        deadline.tv_nsec += (long) (timeout_ms % 1000) * 1000000L;
        if (deadline.tv_nsec >= 1000000000L) {
            deadline.tv_sec++;
            deadline.tv_nsec -= 1000000000L;
        }
    }

    pthread_cleanup_push(poll_disarm, &set);
    for (;;) {
        struct _notification pulse;
        int rc;

        pthread_testcancel(); /* a retry below may not reach the receive */
        ready = poll_arm_all(fds, nfds, coid);
        if (ready < 0) {
            err = EAGAIN; /* POSIX: internal allocation failed */
            break;
        }
        if (ready > 0) {
            if (__rtmux_test_poll_ready)
                __rtmux_test_poll_ready(fds, nfds);

            /* Disarm and collect now: readiness another reader consumed since
             * the arm saw it is no event, so the wait goes on to its deadline
             * instead of returning 0 early. (A reader can still take it after
             * this scan, before the caller reads.) An arm that failed keeps its
             * error, or a service that refuses the arm but answers the query
             * would spin this loop without ever blocking.
             */
            ready = poll_collect(fds, nfds, 1);
            if (ready < 0)
                err = EAGAIN;
            if (ready != 0 ||
                (timeout_ms >= 0 && poll_deadline_passed(&deadline))) {
                scanned = 1;
                break;
            }

            /* A racer that keeps taking the readiness must not hold off a
             * signal caught meanwhile.
             */
            if (w && __libc_wait_caught(w)) {
                scanned = 1; /* disarmed by the collect; EINTR below */
                break;
            }
            continue;
        }
        if (timeout_ms >= 0 && poll_deadline_passed(&deadline))
            break;

        /* Before arming the timeout (see signal-state.h). */
        if (w && __libc_wait_block(w))
            break; /* EINTR below, unless the scan finds one ready */
        if (timeout_ms >= 0) {
            int trc = __libc_timeout_arm(CLOCK_MONOTONIC, RTMUX_TIMEOUT_RECEIVE,
                                         (uint64_t) timespec2nsec(&deadline));
            if (trc != EOK) {
                /* Arming the receive timeout failed: clear any half-set
                 * per-thread timeout state and report the error rather than
                 * masking it as a spurious timeout.
                 */
                (void) __timer_timeout_r(CLOCK_MONOTONIC, 0, NULL, NULL, NULL);
                if (w)
                    __libc_wait_defer(w);
                err = trc;
                ready = -1;
                break;
            }
        }
        rc = msg_receive(chid, &pulse, sizeof pulse, NULL);
        if (w)
            __libc_wait_defer(w);
        (void) __timer_timeout_r(CLOCK_MONOTONIC, 0, NULL, NULL, NULL);

        if (rc == -1) {
            /* Unblocked without a pulse: the receive timeout fired or a signal
             * arrived. Treat it as a timeout when the timer reports ETIMEDOUT
             * or the monotonic deadline has passed; otherwise it is a signal
             * and poll must fail with EINTR.
             */
            if (timeout_ms >= 0 &&
                (errno == ETIMEDOUT || poll_deadline_passed(&deadline)))
                break;
            err = EINTR;
            ready = -1;
            break;
        }
        if (pulse.code == __LIBC_PSELECT_WAKE_CODE) {
            err = EINTR;
            ready = -1;
            break;
        }

        /* A readiness pulse arrived; loop to re-scan (level-triggered) and, if
         * a racer already consumed the readiness, re-arm and keep waiting.
         */
    }
    pthread_cleanup_pop(0);

    /* Disarm every armed descriptor. On success poll_scan also collects the
     * authoritative ready set; on an error exit its result is discarded (and it
     * may clobber errno, so the saved code is applied last).
     */
    if (scanned)
        ; /* collected in the loop */
    else if (ready < 0)
        (void) poll_scan(fds, nfds);
    else if ((ready = poll_scan(fds, nfds)) < 0)
        err = EAGAIN;
    if (err)
        errno = err;
    return ready;
}

/* Make the private channel. A fixed-priority channel: a delivered readiness
 * pulse must not drag the polling thread down to the pulse's (process) priority
 * on wake.
 *
 * Returns 0, or -1 with errno set.
 */
static int poll_chan_create(struct poll_chan *ch)
{
    ch->coid = -1;
    if ((ch->chid = channel_create(RTMUX_FLG_CHF_FIXED_PRIORITY)) == -1)
        return -1;
    ch->coid = connect_attach(0, 0, ch->chid, RTMUX_SIDE_CHANNEL, 0);
    if (ch->coid == -1) {
        int saved = errno;

        (void) channel_destroy(ch->chid);
        errno = saved;
        return -1;
    }
    return 0;
}

static int poll_block(struct pollfd *fds,
                      nfds_t nfds,
                      int timeout_ms,
                      libc_waiter_t *w)
{
    struct poll_chan ch;
    int ready;

    if (poll_chan_create(&ch) == -1)
        return -1;
    pthread_cleanup_push(poll_chan_release, &ch);
    ready = poll_wait_channel(fds, nfds, timeout_ms, ch.chid, ch.coid, w);
    pthread_cleanup_pop(1);
    return ready;
}

/* No descriptor to watch and a finite timeout: a sleep under the deferred
 * waiter w, which any caught signal ends as it ends a wait on descriptors, and
 * which needs no channel.
 *
 * Returns 0 at the timeout, or when a signal caught before it slept is the
 * caller's to report from w; else -1 with errno set (EINTR when one broke the
 * sleep).
 */
static int poll_nap(int timeout_ms, libc_waiter_t *w)
{
    uint64_t ns = (uint64_t) timeout_ms * 1000000U;
    int rc;

    if (__libc_wait_block(w))
        return 0;
    rc = __timer_timeout_r(CLOCK_MONOTONIC, RTMUX_TIMEOUT_NANOSLEEP, NULL, &ns,
                           NULL);
    __libc_wait_defer(w);
    rc = rc < 0 ? -rc : rc;
    if (rc == EOK)
        return 0;
    errno = rc;
    return -1;
}

/* The descriptors with an event left in revents. */
static int poll_count(const struct pollfd *fds, nfds_t nfds)
{
    int n = 0;

    for (nfds_t i = 0; i < nfds; i++)
        if (fds[i].revents)
            n++;
    return n;
}

/* One wait under the deferred waiter w its caller registered: a scan (which
 * also clears every revents), and unless it finds one ready or timeout_ms is 0,
 * a block on a channel of its own, or a sleep when no descriptor is watched and
 * the timeout is finite.
 */
static int poll_registered(struct pollfd *fds,
                           nfds_t nfds,
                           int timeout_ms,
                           libc_waiter_t *w)
{
    int ready = poll_scan(fds, nfds);
    nfds_t i;

    if (ready || timeout_ms == 0)
        return ready;
    for (i = 0; i < nfds && fds[i].fd < 0; i++)
        ;
    if (i == nfds && timeout_ms > 0)
        return poll_nap(timeout_ms, w); /* which checks w before it sleeps */
    if (__libc_wait_caught(w)) /* EINTR, before a channel can fail it */
        return 0;
    return poll_block(fds, nfds, timeout_ms, w); /* negative: no limit */
}

/* End a registered wait: EINTR for a signal caught with nothing ready. */
static int poll_leave(libc_waiter_t *w, int ready)
{
    if (__libc_wait_exit_hit(w) && ready == 0) {
        errno = EINTR;
        return -1;
    }
    return ready;
}

/* A call that may wait on descriptors (or, with none, sleep to its timeout or,
 * with no timeout, wait for a signal alone) registers as a deferred waiter
 * before its first scan, so a signal caught from then on ends it with EINTR
 * unless a descriptor is ready: one caught in a receive breaks it, and one
 * caught as it scans, arms or collects, or as the wait runs out, is found at
 * the next receive or at its end. poll is never restarted, so the registration
 * is one any caught signal ends: a handler with SA_RESTART ends it too, as it
 * ends pselect and ppoll. A cancelled call leaves the registration to
 * pthread_exit's purge.
 */
int poll(struct pollfd *fds, nfds_t nfds, int timeout_ms)
{
    libc_waiter_t w;
    int ready;

    if (timeout_ms < 0) /* POSIX: any negative timeout waits forever */
        timeout_ms = -1;
    if (timeout_ms == 0)
        return poll_scan(fds, nfds);

    __libc_wait_enter_deferred(&w);
    ready = poll_registered(fds, nfds, timeout_ms, &w);
    return poll_leave(&w, ready);
}

/* A pselect wait: its channel and the scope of its signal mask. */
struct poll_psel {
    struct poll_chan ch;
    libc_mask_scope_t scope;
    unsigned seq;
};

/* Cancellation cleanup, also run by a jump past the wait (setjmp.c): give the
 * process back its signal mask and the pselect wake slot, which would otherwise
 * stay claimed by a dead thread, and the channel.
 */
void __libc_poll_psel_cancel(void *arg)
{
    struct poll_psel *ps = arg;

    __libc_signal_pselect_drop(ps->ch.coid, &ps->scope);
    poll_chan_release(&ps->ch);
}

/* A poll wait, under sigmask if it is not NULL, that more (if not NULL) may
 * extend by further waits. The mask stays in place across all of them: a
 * handler run for one it lets through is reported to the whole wait as it
 * returns (by its wake, when it has a channel, and the delivery count the end
 * of the wait reads), and one it blocks is not taken between two. A later
 * change of the mask by another thread wins over it either way, letting a
 * signal through or blocking one (signal-state.c, mask_of). Without a mask the
 * waits share one deferred registration, as a single poll has, so a signal
 * caught between two ends the next with EINTR instead of being forgotten by the
 * time it blocks.
 */
int __poll_pselect(struct pollfd *fds,
                   nfds_t nfds,
                   int timeout_ms,
                   const sigset_t *sigmask,
                   __poll_more_t more,
                   void *arg)
{
    struct poll_psel ps = {.ch = {.chid = -1, .coid = -1}};
    int ready, saved, rc;

    if (!sigmask) {
        libc_waiter_t w;

        if (!more)
            return poll(fds, nfds, timeout_ms);
        __libc_wait_enter_deferred(&w);
        for (;;) {
            ready = poll_registered(fds, nfds, timeout_ms, &w);
            if (ready < 0 || (ready == 0 && __libc_wait_caught(&w)))
                break;
            if ((rc = more(fds, nfds, ready, arg, &timeout_ms)) <= 0) {
                /* more may have dropped what it does not report: count what is
                 * left, so a signal caught meanwhile is not hidden.
                 */
                if (rc < 0)
                    ready = -1;
                else if (ready > 0)
                    ready = poll_count(fds, nfds);
                break;
            }
        }
        return poll_leave(&w, ready);
    }
    if (timeout_ms < 0)
        timeout_ms = -1;

    if ((timeout_ms != 0 || more) && poll_chan_create(&ps.ch) == -1)
        return -1;

    /* From before the mask is set until it is put back: either may deliver a
     * signal whose handler ends the thread or jumps past here.
     */
    pthread_cleanup_push(__libc_poll_psel_cancel, &ps);
    if (__libc_signal_pselect_begin(sigmask, ps.ch.coid, &ps.scope, &ps.seq) ==
        -1) {
        saved = errno;
        ready = -1;
        goto out;
    }
    for (;;) {
        ready = poll_scan(fds, nfds);
        if (ready == 0 && timeout_ms != 0)
            ready = poll_wait_channel(fds, nfds, timeout_ms, ps.ch.chid,
                                      ps.ch.coid, NULL);
        if (ready < 0 || !more)
            break;
        if ((rc = more(fds, nfds, ready, arg, &timeout_ms)) <= 0) {
            if (rc < 0)
                ready = -1;
            break;
        }
        if (timeout_ms < 0)
            timeout_ms = -1;
    }
    saved = errno;
    if (__libc_signal_pselect_end(ps.ch.coid, &ps.scope, ps.seq)) {
        saved = EINTR;
        ready = -1;
    }
out:
    pthread_cleanup_pop(0);
    errno = saved;
    poll_chan_release(&ps.ch);
    return ready;
}
