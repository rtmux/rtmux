/*
 * RTMux libc — process-wide signal table and dispatcher.
 *
 * Implements the user-space half of the two-thread signal model. All state
 * lives in this translation unit; the only outside hooks are the functions
 * declared in <signal-state.h>.
 *
 * Concurrency model
 *
 * One libc-private mutex ("signal_lock") protects the entire table. Two parties
 * contend for it:
 *   - the system thread, calling __libc_signal_notification_recv() when a
 *     notification arrives on the per-process system channel;
 *   - any application thread, calling sigaction / sigprocmask /
 *     raise / kill.
 * Handlers are *always* invoked with the lock released, so they can re-enter
 * the public sig* API without deadlocking.
 *
 * Interrupting blocked calls
 *
 * A blocking libc wrapper registers its thread (__libc_wait_enter) for the
 * duration of the kernel call. After a handler installed without SA_RESTART
 * returns, deliver_one picks ONE registered waiter, the lowest tid that has not
 * already been chosen, and breaks its wait with
 * thread_ctl(RTMUX_TCTL_INTERRUPT), so the call returns EINTR. A handler with
 * SA_RESTART interrupts only a call that is never restarted: poll, select
 * without a mask and the sleeps, registered with __libc_wait_enter_any, and
 * pselect and ppoll, which a signal wakes through their own channel
 * (pselect_coid) instead. Any other call just keeps blocking. The mask is
 * process-wide, so a blocked signal never reaches deliver_one and interrupts
 * nobody; it does so when unblocked. Only threads already inside a wrapper when
 * the signal is delivered are eligible: a handler installed while a call is
 * already blocked does not interrupt it. poll registers for its whole wait,
 * deferred between its receives: a delivery that finds no other waiter then
 * only marks it, and the next receive fails with EINTR before it blocks.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "signal-state.h"

#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <unistd.h>
#include <string.h>
#include <errno.h>
#include <stdlib.h>
#include <time.h>
#include <sys/rtmux-core.h>
#include <sys/procmsg.h>

#define LIBC_NSIG MAXSIG /* table size — covers all of [1, MAXSIG] */

/* sigset_t access helpers. RTMux's sigset_t is { uint32_t bits[2]; }, 1-indexed
 * (signo 1 lives in bit 0 of bits[0]).
 */
#define SIGSET_BITS ((unsigned) sizeof(((sigset_t *) 0)->bits[0]) * 8)

static inline int sigset_test(const sigset_t *s, int signo)
{
    unsigned i = (unsigned) (signo - 1);
    return (s->bits[i / SIGSET_BITS] >> (i % SIGSET_BITS)) & 1U;
}

static inline void sigset_set(sigset_t *s, int signo)
{
    unsigned i = (unsigned) (signo - 1);
    s->bits[i / SIGSET_BITS] |= 1U << (i % SIGSET_BITS);
}

static inline void sigset_clr(sigset_t *s, int signo)
{
    unsigned i = (unsigned) (signo - 1);
    s->bits[i / SIGSET_BITS] &= ~(1U << (i % SIGSET_BITS));
}

static inline int sigset_empty(const sigset_t *s)
{
    return s->bits[0] == 0 && s->bits[1] == 0;
}

/* The table. Static-initialized so that any sigaction() call before
 * pthread_mutex_init runs (impossible in practice — but principled) finds a
 * usable mutex.
 */
static struct {
    struct sigaction handlers[LIBC_NSIG + 1]; /* index 1..LIBC_NSIG */
    sigset_t mask;
    sigset_t pending;

    /* Sender of the pending (or last coalesced) instance of each signal; for a
     * coalesced standard signal the last sender wins. Guarded by lock.
     */
    pid_t pending_pid[LIBC_NSIG + 1];
    pthread_mutex_t lock;
    pthread_cond_t wait;
    int pselect_coid;
    unsigned delivered;

    /* Interruptible-wait registry (see signal-state.h). `waiters` and
     * `wait_seq` are guarded by lock. `intr_armed` counts the handlers that can
     * interrupt a blocked call (real handler, no SA_RESTART), and `catch_armed`
     * the real handlers, which can interrupt a call that is never restarted;
     * both are written under lock and read lock-free by the enter calls so that
     * I/O costs one atomic load while nothing could interrupt it. `wait_any`
     * counts the registrations in `waiters` made with __libc_wait_enter_any,
     * guarded by lock: a handler with SA_RESTART interrupts only those.
     */
    libc_waiter_t *waiters;
    unsigned wait_seq;
    int wait_any;
    int intr_armed;
    int catch_armed;

    /* Job control. `stopped` is written only by the system thread (stop and
     * continue are both done there). While it is set the system thread keeps
     * `lock` locked: the other threads are held at arbitrary points, and one
     * stopped inside the table would otherwise keep the system thread from ever
     * taking SIGCONT. `tty_hold` is the _JOBCTL_HOLD_* bits last reported to
     * roottask, and `chld_hold` the _JOBCTL_CHLD_* bits, guarded by lock.
     */
    int stopped;
    int stop_req; /* a default stop picked by drain() on the system thread */
    int carrying; /* __libc_signal_carried is draining, before the system
                   * thread exists: a stop is left in stop_req for it
                   */
    unsigned tty_hold;
    unsigned chld_hold;
    pthread_t sys_tid; /* the system thread, once it runs */

    /* Exec (see __libc_signal_exec_begin). `exec_hold` counts the threads that
     * are asking roottask for an exec; while it is non-zero no signal is
     * delivered, each one stays pending. The other three say where the system
     * thread is: `sys_idle` at its receive, where it may be interrupted;
     * `sys_parked` waiting on `exec_wait` for the exec to fail, having received
     * nothing it has not accounted for; `sys_handling` inside a handler. All
     * guarded by lock.
     */
    int exec_hold;
    int sys_idle;
    int sys_parked;
    int sys_handling;
    sigset_t sys_added; /* what such handlers added to the mask */
    pthread_cond_t exec_wait;
} state = {
    .lock = PTHREAD_MUTEX_INITIALIZER,
    .wait = PTHREAD_COND_INITIALIZER,
    .exec_wait = PTHREAD_COND_INITIALIZER,
    .pselect_coid = -1,
};

/* Default-action policy. POSIX defines five categories; we collapse them into
 * terminate / ignore / stop (no core dumps). SIGKILL and SIGSTOP are
 * uncatchable by definition and never reach this table; SIGSTOP and SIGCONT act
 * before it (see __libc_signal_notification_recv).
 */
/* Whether a signal's default action is to ignore it.
 *
 * Parameters:
 *   signo : signal number
 * Return value: 1 if the default action is ignore, 0 if terminate.
 */
static int default_is_ignore(int signo)
{
    switch (signo) {
    case SIGCHLD:
    case SIGURG:
    case SIGWINCH:
    case SIGCONT: /* continues the process first, see jobctl_cont_locked */
        return 1;
    default:
        return 0;
    }
}

/* Whether a signal's default action is to stop the process. */
static int default_is_stop(int signo)
{
    return signo == SIGSTOP || signo == SIGTSTP || signo == SIGTTIN ||
           signo == SIGTTOU;
}

/* Whether a signal's default action is to end the process. */
static int default_is_exit(int signo)
{
    return !default_is_ignore(signo) && !default_is_stop(signo);
}

/* Tell roottask about this process's job control state. Roottask records it for
 * waitpid() and for the terminal servers; there is nothing to do when it is
 * unreachable, and roottask itself has no one to tell.
 */
static int jobctl_report(int event, int arg2)
{
    struct _proc_jobctl msg;

    if (getpid() == ROOTTASK_PID)
        return 0;
    memset(&msg, 0, sizeof msg);
    msg.type = _PROC_JOBCTL;
    msg.subtype = _PROC_JOBCTL_STATE;
    msg.arg = event;
    msg.arg2 = arg2;
    return msg_sendnc(ROOTTASK_COID, &msg, sizeof msg, 0, 0);
}

/* Send signo to this process through roottask, as a kill of another process
 * would. For a stop or continue request that came in on an application thread
 * (raise, kill of oneself, a sigprocmask that unblocked a stop signal): only
 * the system thread may hold the others, as it is the one thread that must stay
 * runnable to take SIGCONT. And for a signal raised while an exec is being
 * asked for, which must reach the new image.
 *
 * Returns 0 when posted.
 */
static int post_via_roottask(int signo)
{
    proc_kill_t msg;

    msg.i.type = _PROC_KILL;
    msg.i.zero = 0;
    msg.i.pid = (int32_t) getpid();
    msg.i.signo = (int32_t) signo;
    return msg_sendnc(ROOTTASK_COID, &msg.i, sizeof msg.i, 0, 0);
}

/* Stop the process: hold every other thread (this one, the system thread, stays
 * runnable to receive SIGCONT and SIGKILL), then report it so
 * waitpid(WUNTRACED) sees the stop only once it has taken effect. Runs on the
 * system thread with state.lock held, which it keeps until the process is
 * continued (see the comment on `stopped`): no other thread can be inside the
 * table when held, and those waiting for the lock are stopped waiting. The
 * syscall-testing fixture defines this to hold a stop between taking effect and
 * its report; a program without it pays one test.
 */
extern void __rtmux_test_jobctl_held(int signo) __attribute__((weak));

static int jobctl_stop_locked(int signo)
{
    /* Roottask takes note of the stop before the threads are held, under the
     * lock an exit takes to find the groups it orphans: either that exit counts
     * this process as stopped and continues its group, or the stop comes after
     * it, into an orphaned group, where roottask refuses a terminal stop
     * (ECANCELED). Any other failure lets the stop go ahead, as before.
     */
    if (jobctl_report(_JOBCTL_STOPPING, signo) == -1 && errno == ECANCELED)
        return 0;
    state.stopped = 1;
    (void) thread_ctl_r(RTMUX_TCTL_THREADS_HOLD, NULL);
    if (__rtmux_test_jobctl_held)
        __rtmux_test_jobctl_held(signo);
    (void) jobctl_report(_JOBCTL_STOPPED, signo);
    return 1;
}

/* Continue a stopped process and release state.lock, which the stop kept.
 * Roottask is told first: it clears the stopped flag, which the kernel insists
 * on before it lets the threads go. System thread only.
 */
static void jobctl_cont_locked(void)
{
    (void) jobctl_report(_JOBCTL_CONTINUED, SIGCONT);
    (void) thread_ctl_r(RTMUX_TCTL_THREADS_CONT, NULL);
    state.stopped = 0;
    pthread_mutex_unlock(&state.lock);
}

/* Whether a signal can be caught, blocked, or ignored.
 *
 * Parameters:
 *   signo : signal number
 * Return value: 1 if signo is SIGKILL or SIGSTOP (uncatchable), else 0.
 */
static int signo_uncatchable(int signo)
{
    /* SIGKILL and SIGSTOP cannot be caught, blocked, or ignored. */
    return signo == SIGKILL || signo == SIGSTOP;
}

/* How many times, and how often, a delivery re-offers the interrupt to a chosen
 * waiter that has registered but not yet blocked in the kernel (the kernel
 * answers EAGAIN until it does). Tuning: the window is the few instructions
 * between __libc_wait_enter() and the blocking kcall (with a timeout arm for a
 * timed wait), so one retry normally suffices; 16 x 100 us rides out a
 * preemption of the waiter by a higher priority thread. Past it the waiter
 * simply keeps waiting (a handler ran, the call was not interrupted). The
 * kernel also answers EAGAIN for a stable uninterruptible state (a mutex wait),
 * so the bound doubles as the limit on how long the signal thread spends on
 * such a target.
 */
#define LIBC_INTR_RETRY_MAX 16
#define LIBC_INTR_RETRY_NS 100000ULL

/* Whether a handler is installed: it can interrupt a call that is never
 * restarted.
 */
static int handler_catches(const struct sigaction *sa)
{
    return sa->sa_handler != SIG_DFL && sa->sa_handler != SIG_IGN;
}

/* Whether a handler installed with these flags can interrupt any blocked call.
 */
static int handler_interrupts(const struct sigaction *sa)
{
    return handler_catches(sa) && !(sa->sa_flags & SA_RESTART);
}

/* Recompute intr_armed and catch_armed from the table. Caller holds state.lock.
 */
static void intr_rearm(void)
{
    int i, n = 0, c = 0;

    for (i = 1; i <= LIBC_NSIG; i++) {
        n += handler_interrupts(&state.handlers[i]);
        c += handler_catches(&state.handlers[i]);
    }
    __atomic_store_n(&state.intr_armed, n, __ATOMIC_RELEASE);
    __atomic_store_n(&state.catch_armed, c, __ATOMIC_RELEASE);
}

/* Register the calling thread as interruptibly blocked, if a handler that can
 * interrupt its call is installed: one that catches at all for a call any
 * caught signal ends (any), else one without SA_RESTART.
 */
static void wait_register(libc_waiter_t *w, int any, int deferred)
{
    w->tid = 0;
    if (!__atomic_load_n(any ? &state.catch_armed : &state.intr_armed,
                         __ATOMIC_ACQUIRE))
        return;

    w->hit = 0;
    w->any = any;
    w->deferred = deferred;
    w->tid = (int) pthread_self();
    pthread_mutex_lock(&state.lock);
    w->seq = ++state.wait_seq;
    w->next = state.waiters;
    state.waiters = w;
    state.wait_any += any;
    pthread_mutex_unlock(&state.lock);
}

/* Register the calling thread as interruptibly blocked (see signal-state.h). */
void __libc_wait_enter(libc_waiter_t *w)
{
    wait_register(w, 0, 0);
}

/* The same, for a call that any caught signal ends, SA_RESTART or not. */
void __libc_wait_enter_any(libc_waiter_t *w)
{
    wait_register(w, 1, 0);
}

/* The same, deferred, for a call that blocks more than once (see
 * signal-state.h).
 */
void __libc_wait_enter_deferred(libc_waiter_t *w)
{
    wait_register(w, 1, 1);
}

/* Leave the deferred state to block: nonzero if a delivery chose w meanwhile. A
 * waiter that found no handler to register for does so now, so a handler
 * installed since the call began can interrupt this block, as it could a call
 * that registers for each block.
 */
int __libc_wait_block(libc_waiter_t *w)
{
    int caught;

    if (!w->tid) {
        wait_register(w, 1, 0);
        return 0;
    }
    pthread_mutex_lock(&state.lock);
    caught = w->hit;
    if (!caught)
        w->deferred = 0;
    pthread_mutex_unlock(&state.lock);
    return caught;
}

/* Whether a delivery chose deferred w: for a call that goes on without
 * blocking.
 */
int __libc_wait_caught(libc_waiter_t *w)
{
    int caught;

    if (!w->tid)
        return 0;
    pthread_mutex_lock(&state.lock);
    caught = w->hit;
    pthread_mutex_unlock(&state.lock);
    return caught;
}

/* Back to the deferred state once the block returned. A delivery that chose w
 * while it blocked leaves it caught (hit): one that has not interrupted it yet,
 * or one whose interrupt a wake-up that came first made void (the block then
 * returned without EINTR).
 */
void __libc_wait_defer(libc_waiter_t *w)
{
    int saved_errno;

    if (!w->tid)
        return;
    saved_errno = errno; /* the block's errno must survive */
    pthread_mutex_lock(&state.lock);
    w->deferred = 1;
    pthread_mutex_unlock(&state.lock);
    errno = saved_errno;
}

/* Unregister a registered w, returning whether a delivery chose it. */
static int wait_unregister(libc_waiter_t *w)
{
    libc_waiter_t **pp;
    int saved_errno, hit;

    saved_errno = errno; /* the wrapped call's errno must survive */

    pthread_mutex_lock(&state.lock);
    for (pp = &state.waiters; *pp; pp = &(*pp)->next) {
        if (*pp == w) {
            *pp = w->next;
            state.wait_any -= w->any;
            break;
        }
    }
    hit = w->hit;
    pthread_mutex_unlock(&state.lock);
    w->tid = 0;
    errno = saved_errno;
    return hit;
}

/* Unregister; after this returns no delivery will touch w. */
void __libc_wait_exit(libc_waiter_t *w)
{
    if (w->tid)
        (void) wait_unregister(w);
}

/* The same, for a deferred waiter: nonzero if a delivery chose it (only a
 * deferred waiter can be left so).
 */
int __libc_wait_exit_hit(libc_waiter_t *w)
{
    return w->tid ? wait_unregister(w) : 0;
}

/* Drop every registration of a thread that is exiting or was cancelled. tid
 * must be the calling thread's own (the lock-free early return relies on it).
 */
void __libc_wait_purge(int tid)
{
    libc_waiter_t **pp;

    /* This thread's own records were linked under the lock, so an empty list
     * seen here cannot hide one of them.
     */
    if (!__atomic_load_n(&state.waiters, __ATOMIC_ACQUIRE))
        return;
    pthread_mutex_lock(&state.lock);
    for (pp = &state.waiters; *pp;) {
        if ((*pp)->tid == tid) {
            state.wait_any -= (*pp)->any;
            *pp = (*pp)->next;
        } else {
            pp = &(*pp)->next;
        }
    }
    pthread_mutex_unlock(&state.lock);
}

/* Whether the registration (w, seq) is still in the list. Lock held. */
static int waiter_present(const libc_waiter_t *w, unsigned seq)
{
    const libc_waiter_t *p;

    for (p = state.waiters; p; p = p->next)
        if (p == w)
            return p->seq == seq;
    return 0;
}

/* Pause the calling thread for ns nanoseconds. Raw timer, not nanosleep(): that
 * wrapper would register the caller as an interruptible waiter.
 */
static void signal_nap(uint64_t ns)
{
    (void) __timer_timeout_r(CLOCK_MONOTONIC, RTMUX_TIMEOUT_NANOSLEEP, NULL,
                             &ns, NULL);
}

/* After a handler ran: break the lowest-tid registered waiter out of its
 * blocked call with EINTR, among those registered with __libc_wait_enter_any
 * only when the handler has SA_RESTART (restart), and a deferred one only when
 * no other is eligible. One waiter per signal. Caller holds state.lock; it is
 * dropped only for the retry pauses and is held on return.
 *
 * The kernel call is made with state.lock held and only while the waiter is
 * still registered and not deferred. A waiter unregisters, and defers, under
 * the same lock, so the interrupt can never land after it left the wrapped call
 * (or its block) and blocked somewhere that does not expect EINTR. A deferred
 * waiter is marked caught instead, and fails at its next block. thread_ctl
 * never blocks, so holding the lock is bounded.
 */
static void interrupt_one_waiter(int restart)
{
    libc_waiter_t *p, *w = NULL;
    unsigned seq;
    int tid, i;

    /* A call blocked now goes before a deferred one, which is between its
     * blocks and might finish without blocking again.
     */
    for (p = state.waiters; p; p = p->next) {
        if (p->hit || !(p->any || !restart))
            continue;
        if (!w || (w->deferred && !p->deferred) ||
            (w->deferred == p->deferred && p->tid < w->tid))
            w = p;
    }
    if (!w)
        return;
    w->hit = 1;
    if (w->deferred)
        return;
    tid = w->tid;
    seq = w->seq;

    for (i = 0; i < LIBC_INTR_RETRY_MAX; i++) {
        int r = thread_ctl_r(RTMUX_TCTL_INTERRUPT, (void *) (intptr_t) tid);

        if ((r < 0 ? -r : r) != EAGAIN)
            return; /* EOK: interrupted; ESRCH: the thread is gone */

        /* Registered but not blocked in the kernel yet: pause and re-offer. */
        pthread_mutex_unlock(&state.lock);
        signal_nap(LIBC_INTR_RETRY_NS);
        pthread_mutex_lock(&state.lock);
        if (!waiter_present(w, seq))
            return; /* the call ended on its own */
        if (w->deferred)
            return; /* its block ended: it fails at the next one */
    }
    /* Gave up: let a later signal choose this waiter again. */
    w->hit = 0;
}

/* Reset the process-wide signal table to its initial state: every handler
 * SIG_DFL, empty mask, no pending signals.
 */
void __libc_signal_init(void)
{
    int i;

    /* sigaction[0] is unused (no signal 0).  All others SIG_DFL. */
    for (i = 0; i <= LIBC_NSIG; i++) {
        state.handlers[i].sa_handler = SIG_DFL;
        state.handlers[i].sa_flags = 0;
        sigemptyset(&state.handlers[i].sa_mask);
    }
    sigemptyset(&state.mask);
    sigemptyset(&state.pending);
    memset(state.pending_pid, 0, sizeof state.pending_pid);
    intr_rearm();
}

static void drain(void);

/* Exec and signals
 *
 * An exec ends the old image's threads, the system thread among them, and
 * roottask moves the signals still queued on the system channel over to the new
 * image. What that leaves is a signal the system thread has taken off the
 * channel and not finished with, and the pending set, both of which live in
 * this table and die with the image. So a thread asks for an exec only once the
 * system thread can hold no such signal:
 *
 *   - exec_hold is raised; from then on a signal the system thread receives is
 *     left pending instead of delivered, and the system thread parks before
 *     its next receive, so it takes nothing more off the channel;
 *   - the caller waits until the system thread is parked, breaking it out of
 *     its receive if that is where it is. A system thread inside a handler is
 *     not waited for (the handler may be waiting for the caller): the signal it
 *     is handling is delivered, and it parks when the handler returns. One on
 *     its way to end the process for a default action is waited for, and the
 *     wait ends with the process;
 *   - the pending set read after that is complete, and goes to roottask with
 *     the request.
 *
 * If the exec fails the hold is dropped, the system thread goes back to its
 * receive, and what was held is delivered.
 */

/* Carry out a default stop drain() left in stop_req. System thread, with the
 * lock held, which the stop keeps until SIGCONT.
 *
 * Returns whether it stopped.
 */
static int take_stop_req_locked(void)
{
    int sig = state.stop_req;

    if (!sig)
        return 0;
    state.stop_req = 0;
    return jobctl_stop_locked(sig);
}

/* The system thread calls this before every receive on the system channel. */
void __libc_signal_recv_enter(void)
{
    /* While the process is stopped the system thread keeps the lock, and no
     * other thread runs to ask for an exec.
     */
    if (state.stopped)
        return;
    pthread_mutex_lock(&state.lock);
    state.sys_tid = pthread_self();

    /* A stop the image was started with (__libc_signal_carried): carried out
     * before anything newer is received, as it was sent first. The lock is kept
     * until SIGCONT, as for any stop.
     */
    if (take_stop_req_locked())
        return;
    if (state.exec_hold) {
        state.sys_parked = 1;
        while (state.exec_hold)
            (void) sync_condvar_wait_r((sync_t *) &state.exec_wait,
                                       (sync_t *) &state.lock);
        state.sys_parked = 0;
    }
    state.sys_idle = 1;
    pthread_mutex_unlock(&state.lock);
}

/* The system thread calls this when it stops receiving for good (its receive
 * failed): an exec must not wait for a thread that will never park.
 */
void __libc_signal_recv_gone(void)
{
    if (state.stopped)
        return;
    pthread_mutex_lock(&state.lock);
    state.sys_tid = 0;
    state.sys_idle = 0;
    pthread_mutex_unlock(&state.lock);
}

/* The system thread calls this when its receive returns, whatever it returned:
 * past this point it is not interrupted.
 */
void __libc_signal_recv_exit(void)
{
    if (state.stopped)
        return;
    pthread_mutex_lock(&state.lock);
    state.sys_idle = 0;
    pthread_mutex_unlock(&state.lock);
}

/* Prepare for an exec and report the signal state it carries into the new
 * image: the signals that are ignored, the ones that are blocked, and the ones
 * that are pending. Handlers do not survive an exec, so a caught signal is in
 * none of the first two. Every call is paired with __libc_signal_exec_end() if
 * the exec returns. Parameters:
 *   ignored : out — the signals whose disposition is SIG_IGN
 *   blocked : out — the blocked set
 *   pending : out — the signals received and not delivered
 */
void __libc_signal_exec_begin(sigset_t *ignored,
                              sigset_t *blocked,
                              sigset_t *pending)
{
    int signo;

    sigemptyset(ignored);
    pthread_mutex_lock(&state.lock);
    state.exec_hold++;

    /* No system thread has run (sys_tid is 0): it parks at its first receive.
     * The caller is the system thread, in a handler: it is receiving nothing.
     */
    while (state.sys_tid && pthread_self() != state.sys_tid &&
           !state.sys_parked && !state.sys_handling) {
        /* With the lock held and sys_idle set, the system thread is in its
         * receive or on its way in or out of it, and nowhere else that an
         * interrupt could break.
         */
        if (state.sys_idle)
            (void) thread_ctl_r(RTMUX_TCTL_INTERRUPT,
                                (void *) (intptr_t) state.sys_tid);
        pthread_mutex_unlock(&state.lock);
        signal_nap(LIBC_INTR_RETRY_NS);
        pthread_mutex_lock(&state.lock);
    }

    /* A handler on the system thread has its own blocks in the mask; an exec
     * from another thread meanwhile keeps the mask without them, but with what
     * any thread has blocked since the handler began. One from the handler
     * itself keeps the mask it runs with.
     */
    *blocked = state.mask;
    if (state.sys_handling && pthread_self() != state.sys_tid) {
        blocked->bits[0] &= ~state.sys_added.bits[0];
        blocked->bits[1] &= ~state.sys_added.bits[1];
    }

    /* A signal held while the system thread was being parked, unblocked in the
     * mask the new image starts with and at its default action of ending the
     * process, ends it now: it arrived before the exec, and carried along it
     * would be held again by an image that execs before its own system thread
     * can take it, for as long as the images keep exec'ing. A caught one is
     * carried: the new image may install a handler for it first.
     */
    for (signo = 1; signo <= LIBC_NSIG; signo++) {
        if (sigset_test(&state.pending, signo) &&
            !sigset_test(blocked, signo) &&
            state.handlers[signo].sa_handler == SIG_DFL &&
            default_is_exit(signo)) {
            pthread_mutex_unlock(&state.lock);
            __libc_signal_exit(signo);
        }
        if (state.handlers[signo].sa_handler == SIG_IGN)
            sigset_set(ignored, signo);
    }
    *pending = state.pending;
    pthread_mutex_unlock(&state.lock);
}

/* The exec failed: let signals through again, and deliver what was held. */
void __libc_signal_exec_end(void)
{
    pthread_mutex_lock(&state.lock);
    if (--state.exec_hold == 0) {
        (void) pthread_cond_broadcast(&state.exec_wait);
        drain();
    }
    pthread_mutex_unlock(&state.lock);
}

static void hold_report(void);

/* Start the table the way an exec left it, from the two words the loader passes
 * (see AT_RTMUX_SIGMASK): bit n-1 of a word is signal n. Called once, right
 * after __libc_signal_init(), before any thread but the first exists.
 * Parameters:
 *   ignored : signals to start with SIG_IGN
 *   blocked : signals to start blocked
 */
void __libc_signal_exec_inherit(uint64_t ignored, uint64_t blocked)
{
    int signo;

    pthread_mutex_lock(&state.lock);
    for (signo = 1; signo <= LIBC_NSIG; signo++) {
        uint64_t bit = (uint64_t) 1 << (signo - 1);

        if ((ignored & bit) && !signo_uncatchable(signo))
            state.handlers[signo].sa_handler = SIG_IGN;
        if ((blocked & bit) && !signo_uncatchable(signo))
            sigset_set(&state.mask, signo);
    }
    intr_rearm();
    hold_report();
    pthread_mutex_unlock(&state.lock);
}

/* deliver_one — run the handler for "signo" if installed and not blocked.
 * Caller MUST hold state.lock; this function drops the lock around the actual
 * handler call and re-acquires before returning.
 *
 * Returns 1 if a handler ran (or default action terminated us, in which case we
 * don't return), 0 if the signal was blocked or ignored.
 */
static int deliver_one(int signo)
{
    struct sigaction sa;
    sigset_t saved_mask;
    pid_t sender;
    int on_sys;

    if (sigset_test(&state.mask, signo)) {
        /* blocked — leave it pending */
        sigset_set(&state.pending, signo);
        return 0;
    }
    sigset_clr(&state.pending, signo);

    sa = state.handlers[signo];
    sender = state.pending_pid[signo];

    if (sa.sa_handler == SIG_IGN)
        return 0;

    if (sa.sa_handler == SIG_DFL) {
        if (default_is_ignore(signo))
            return 0;
        if (default_is_stop(signo)) {
            /* No handler ran. Only the system thread stops the process: it does
             * so once drain() is done (stop_req); any other thread hands the
             * signal over to it.
             */
            if (getpid() == ROOTTASK_PID)
                return 0;
            if (pthread_self() == state.sys_tid || state.carrying) {
                state.stop_req = signo;
            } else {
                pthread_mutex_unlock(&state.lock);
                (void) post_via_roottask(signo);
                pthread_mutex_lock(&state.lock);
            }
            return 0;
        }

        /* Default action = terminate. Drop the lock first so we don't carry it
         * into _exit.
         */
        pthread_mutex_unlock(&state.lock);
        __libc_signal_exit(signo);
    }

    /* Real handler. POSIX: while running, the signal itself is blocked (unless
     * SA_NODEFER), and any signals listed in sa_mask are also blocked. Save the
     * previous mask so we can restore it after the handler returns.
     */
    saved_mask = state.mask;
    {
        sigset_t hmask = sa.sa_mask;
        if (!(sa.sa_flags & SA_NODEFER))
            sigset_set(&hmask, signo);
        /* hmask | mask */
        state.mask.bits[0] |= hmask.bits[0];
        state.mask.bits[1] |= hmask.bits[1];
    }

    /* SA_RESETHAND — reset to SIG_DFL before the handler runs */
    if (sa.sa_flags & SA_RESETHAND) {
        state.handlers[signo].sa_handler = SIG_DFL;
        state.handlers[signo].sa_flags = 0;
        sigemptyset(&state.handlers[signo].sa_mask);
        intr_rearm();
    }
    hold_report(); /* the handler's mask, and the reset */

    on_sys = pthread_self() == state.sys_tid;
    if (on_sys) {
        if (!state.sys_handling++)
            sigemptyset(&state.sys_added);
        state.sys_added.bits[0] |= state.mask.bits[0] & ~saved_mask.bits[0];
        state.sys_added.bits[1] |= state.mask.bits[1] & ~saved_mask.bits[1];
    }
    pthread_mutex_unlock(&state.lock);
    if (sa.sa_flags & SA_SIGINFO) {
        /* No interrupted-thread context exists (handlers run on the system
         * thread), so the ucontext argument is NULL.
         */
        siginfo_t si;

        memset(&si, 0, sizeof si);
        si.si_signo = signo;
        si.si_code = SI_USER;
        si.si_pid = sender;
        sa.sa_sigaction(signo, &si, NULL);
    } else {
        sa.sa_handler(signo);
    }
    pthread_mutex_lock(&state.lock);
    state.sys_handling -= on_sys;

    /* Restore mask. If anything became pending and is now unblocked, the
     * caller's drain loop will pick it up.
     */
    state.mask = saved_mask;
    hold_report();
    state.delivered++;

    /* A handler with SA_RESTART interrupts only a call registered with
     * __libc_wait_enter_any: with none registered there is no list to walk.
     */
    if (handler_catches(&sa) && (!(sa.sa_flags & SA_RESTART) || state.wait_any))
        interrupt_one_waiter(!!(sa.sa_flags & SA_RESTART));
    pthread_cond_signal(&state.wait);
    if (state.pselect_coid != -1)
        (void) msg_send_notification(state.pselect_coid, -1,
                                     __LIBC_PSELECT_WAKE_CODE, 0);
    return 1;
}

/* drain — run any pending signals that aren't blocked. Caller holds the lock.
 * Loops because each delivery might unblock additional signals (mask is
 * restored after handler returns).
 */
static void drain(void)
{
    int progress;
    int signo;

    do {
        progress = 0;
        for (signo = 1; signo <= LIBC_NSIG; signo++) {
            /* An exec is being asked for: what is pending goes to the new
             * image, or is delivered when the exec fails.
             */
            if (state.exec_hold)
                return;
            if (!sigset_test(&state.pending, signo))
                continue;
            if (sigset_test(&state.mask, signo))
                continue;
            if (deliver_one(signo))
                progress = 1;
            else
                /* blocked or ignored — make sure it doesn't loop */
                sigset_clr(&state.pending, signo);
        }
    } while (progress);
}

/* Notification from the system thread. Marks the signal pending and either
 * delivers immediately (unblocked) or leaves it for a future sigprocmask()
 * unblock.
 *
 * Note: handlers invoked from here run on the system thread. Application code
 * that wants in-thread delivery should use raise() (synchronous) or wrap the
 * work in a sigprocmask unblock from the main thread.
 */
void __libc_signal_notification_recv(int signo, pid_t sender)
{
    if (signo < 1 || signo > LIBC_NSIG)
        return;

    state.sys_tid = pthread_self();

    if (getpid() == ROOTTASK_PID && (signo == SIGSTOP || signo == SIGCONT))
        return;

    if (state.stopped) {
        /* We hold state.lock on behalf of the stopped process. Only SIGCONT
         * wakes it and SIGKILL ends it; the rest wait as pending.
         */
        if (signo == SIGKILL)
            __libc_signal_exit(signo);
        if (signo != SIGCONT) {
            if (signo != SIGSTOP) {
                sigset_set(&state.pending, signo);
                state.pending_pid[signo] = sender;
            }
            return;
        }
        jobctl_cont_locked();
    } else if (signo == SIGSTOP) {
        /* SIGSTOP acts whatever the mask and dispositions say. */
        pthread_mutex_lock(&state.lock);
        if (!jobctl_stop_locked(signo))
            pthread_mutex_unlock(&state.lock);
        return;
    }

    pthread_mutex_lock(&state.lock);

    /* A stop signal discards a pending SIGCONT and the reverse (POSIX 2.4.3).
     */
    if (signo == SIGCONT) {
        sigset_clr(&state.pending, SIGTSTP);
        sigset_clr(&state.pending, SIGTTIN);
        sigset_clr(&state.pending, SIGTTOU);
    } else if (default_is_stop(signo)) {
        sigset_clr(&state.pending, SIGCONT);
    }
    sigset_set(&state.pending, signo);
    state.pending_pid[signo] = sender;
    drain();
    if (take_stop_req_locked())
        return;
    pthread_mutex_unlock(&state.lock);
}

/* The signals sent to this image before it had a system channel, among them
 * those an exec carried from the image before (see proc_syschan). They arrive
 * in the registration's reply, before main, rather than on the channel, where
 * one could still be queued when a main that execs at once asks for its exec,
 * to be carried to the next image again. Called before the system thread is
 * created, so that none of them is taken after a newer one it receives. No
 * handler is installed yet, so each is left pending if blocked, or acted on at
 * its disposition here as raise() does: ignored, or ended on. A stop is left in
 * stop_req, for the system thread to carry out before its first receive
 * (__libc_signal_recv_enter), ahead of any SIGCONT sent since.
 */
void __libc_signal_carried(uint64_t sigs, pid_t sender)
{
    if (!sigs)
        return;

    /* A stop and a SIGCONT both here came in one set whose order is not known
     * (roottask discards the older of the two whenever it knows which). SIGCONT
     * wins: delivered in turn, the stop would stop the process and the SIGCONT
     * would find nothing to continue, leaving it stopped for good.
     */
    if (sigs & (1ULL << SIGCONT))
        sigs &= ~((1ULL << SIGSTOP) | (1ULL << SIGTSTP) | (1ULL << SIGTTIN) |
                  (1ULL << SIGTTOU));
    pthread_mutex_lock(&state.lock);
    for (int signo = 1; signo < NSIG; signo++) {
        if (!(sigs & (1ULL << signo)))
            continue;
        sigset_set(&state.pending, signo);
        state.pending_pid[signo] = sender;
    }
    state.carrying = 1;
    drain();
    state.carrying = 0;
    pthread_mutex_unlock(&state.lock);
}

/* Wait until a stop __libc_signal_carried left has taken effect, now that the
 * system thread was created. The system thread takes the stop and holds the
 * other threads under the lock, which it keeps until SIGCONT: a stop_req read
 * as 0 under the lock is one that took effect, the process since continued.
 */
void __libc_signal_carried_wait(void)
{
    for (;;) {
        int left;

        pthread_mutex_lock(&state.lock);
        left = state.stop_req;
        pthread_mutex_unlock(&state.lock);
        if (!left)
            return;
        (void) sched_yield();
    }
}

/* raise() — synchronous in-thread dispatch. No notification needed; we already
 * are the right thread.
 */
int __libc_signal_raise(int signo)
{
    if (signo < 1 || signo > LIBC_NSIG) {
        errno = EINVAL;
        return -1;
    }

    /* These act on the whole process whatever the mask says, so the system
     * thread takes them like any other process's.
     */
    if ((signo == SIGSTOP || signo == SIGCONT) && getpid() != ROOTTASK_PID)
        return post_via_roottask(signo);

    pthread_mutex_lock(&state.lock);
    if (state.exec_hold) {
        /* An exec is being asked for, and the pending set it sends may be read
         * already: send the signal through roottask instead, which keeps it for
         * the new image (or the old one's system thread takes it if the exec
         * fails).
         */
        pthread_mutex_unlock(&state.lock);
        return post_via_roottask(signo);
    }
    sigset_set(&state.pending, signo);
    state.pending_pid[signo] = getpid();
    drain();
    pthread_mutex_unlock(&state.lock);
    return 0;
}

int __libc_signal_pause(void)
{
    unsigned delivered;

    pthread_mutex_lock(&state.lock);
    delivered = state.delivered;
    if (!sigset_empty(&state.pending))
        drain();

    /* Raw condvar wait, not pthread_cond_wait(): that wrapper registers the
     * caller in the waiter list under state.lock, which pause holds here. A
     * caught signal still ends this wait through the cond_signal in
     * deliver_one.
     */
    while (delivered == state.delivered)
        (void) sync_condvar_wait_r((sync_t *) &state.wait,
                                   (sync_t *) &state.lock);
    pthread_mutex_unlock(&state.lock);

    errno = EINTR;
    return -1;
}

/* Which of SIGTTIN/SIGTTOU the process blocks or ignores, as _JOBCTL_HOLD_*
 * bits. Caller holds state.lock.
 */
static unsigned tty_hold_bits(void)
{
    unsigned bits = 0;

    if (sigset_test(&state.mask, SIGTTIN) ||
        state.handlers[SIGTTIN].sa_handler == SIG_IGN)
        bits |= _JOBCTL_HOLD_TTIN;
    if (sigset_test(&state.mask, SIGTTOU) ||
        state.handlers[SIGTTOU].sa_handler == SIG_IGN)
        bits |= _JOBCTL_HOLD_TTOU;
    return bits;
}

/* The SIGCHLD flags roottask acts on, as _JOBCTL_CHLD_* bits: it reaps the
 * children of a process that ignores SIGCHLD or sets SA_NOCLDWAIT as they exit,
 * and sends no SIGCHLD for a child's stop or continue under SA_NOCLDSTOP.
 * Caller holds state.lock.
 */
static unsigned chld_hold_bits(void)
{
    const struct sigaction *sa = &state.handlers[SIGCHLD];
    unsigned bits = 0;

    if (sa->sa_handler == SIG_IGN)
        bits |= _JOBCTL_CHLD_IGN;
    if (sa->sa_flags & SA_NOCLDWAIT)
        bits |= _JOBCTL_CHLD_NOCLDWAIT;
    if (sa->sa_flags & SA_NOCLDSTOP)
        bits |= _JOBCTL_CHLD_NOCLDSTOP;
    return bits;
}

/* Report bits as event if they differ from *sent, the last report roottask
 * took; a failed report is sent again at the next call. The call does not wait
 * on anything this process holds.
 */
static void hold_report_one(int event, unsigned bits, unsigned *sent)
{
    if (bits != *sent && jobctl_report(event, (int) bits) == 0)
        *sent = bits;
}

/* Report what roottask and the terminal servers act on, as far as it changed:
 * the SIGTTIN/SIGTTOU hold, by which the terminal servers choose between EIO
 * and a stop signal, and the SIGCHLD flags. Called after every change of the
 * mask or a disposition, under state.lock.
 */
static void hold_report(void)
{
    hold_report_one(_JOBCTL_TTYMASK, tty_hold_bits(), &state.tty_hold);
    hold_report_one(_JOBCTL_CHLDMASK, chld_hold_bits(), &state.chld_hold);
}

/* sigaction() — real impl. Reject SIGKILL/SIGSTOP per POSIX. */
int __libc_sigaction(int signo,
                     const struct sigaction *act,
                     struct sigaction *oact)
{
    if (signo < 1 || signo > LIBC_NSIG) {
        errno = EINVAL;
        return -1;
    }
    if (act && signo_uncatchable(signo)) {
        errno = EINVAL;
        return -1;
    }

    pthread_mutex_lock(&state.lock);
    if (oact)
        *oact = state.handlers[signo];
    if (act) {
        state.handlers[signo] = *act;
        intr_rearm();
        hold_report();

        /* SIGKILL / SIGSTOP can't even be ignored — but the test above already
         * guards them.
         */
    }
    pthread_mutex_unlock(&state.lock);
    return 0;
}

/* sigprocmask() — real impl. After mutating, drain any newly unblocked pending
 * signals from the calling thread.
 */
int __libc_sigprocmask(int how, const sigset_t *set, sigset_t *oset)
{
    pthread_mutex_lock(&state.lock);
    if (oset)
        *oset = state.mask;
    if (set) {
        sigset_t nset = *set;
        /* SIGKILL / SIGSTOP can never be blocked. */
        sigset_clr(&nset, SIGKILL);
        sigset_clr(&nset, SIGSTOP);

        switch (how) {
        case SIG_BLOCK:
            state.mask.bits[0] |= nset.bits[0];
            state.mask.bits[1] |= nset.bits[1];
            break;
        case SIG_UNBLOCK:
            state.mask.bits[0] &= ~nset.bits[0];
            state.mask.bits[1] &= ~nset.bits[1];
            break;
        case SIG_SETMASK:
            state.mask = nset;
            break;
        default:
            pthread_mutex_unlock(&state.lock);
            errno = EINVAL;
            return -1;
        }
    }
    if (set)
        hold_report();
    /* drain anything that's now unblocked */
    if (!sigset_empty(&state.pending))
        drain();
    pthread_mutex_unlock(&state.lock);
    return 0;
}

int __libc_signal_pselect_begin(const sigset_t *set,
                                int coid,
                                sigset_t *oset,
                                unsigned *seq)
{
    sigset_t nset = *set;

    sigset_clr(&nset, SIGKILL);
    sigset_clr(&nset, SIGSTOP);

    pthread_mutex_lock(&state.lock);
    if (coid != -1 && state.pselect_coid != -1) {
        pthread_mutex_unlock(&state.lock);
        errno = EBUSY;
        return -1;
    }

    *oset = state.mask;
    *seq = state.delivered;
    state.mask = nset;
    hold_report();
    if (coid != -1)
        state.pselect_coid = coid;
    if (!sigset_empty(&state.pending))
        drain();
    pthread_mutex_unlock(&state.lock);
    return 0;
}

int __libc_signal_pselect_end(int coid, const sigset_t *oset, unsigned seq)
{
    int interrupted;

    pthread_mutex_lock(&state.lock);
    interrupted = state.delivered != seq;
    if (coid != -1 && state.pselect_coid == coid)
        state.pselect_coid = -1;
    state.mask = *oset;
    hold_report();
    if (!sigset_empty(&state.pending))
        drain();
    pthread_mutex_unlock(&state.lock);
    return interrupted;
}
