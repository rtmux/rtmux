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
#include "cpucfg.h"

#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <unistd.h>
#include <stddef.h>
#include <string.h>
#include <errno.h>
#include <stdlib.h>
#include <time.h>
#include <sys/rtmux-core.h>
#include <sys/storage.h>
#include <sys/procmsg.h>

/* Weak: a jump compares cleanup records with these, and a program that has no
 * pselect or select has none of their records, and need not link either.
 */
#pragma weak __libc_poll_psel_cancel
#pragma weak __libc_select_cancel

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

/* The bit of a thread's TLS flags word that marks it on its way out
 * (thread_exit_mark). The word is zeroed when the thread is made, so no thread
 * starts with it, and libc keeps it above the PTHREAD_* bits the kernel reads
 * and sets there.
 */
#define LIBC_TLS_LEAVING 0x80000000U

/* The table. Static-initialized so that any sigaction() call before
 * pthread_mutex_init runs (impossible in practice — but principled) finds a
 * usable mutex.
 */
static struct {
    struct sigaction handlers[LIBC_NSIG + 1]; /* index 1..LIBC_NSIG */

    /* The signal mask. `scopes` the pselect waits, handler runs and jumps'
     * holds open now, oldest first, each with its own edits (libc_mask_scope_t;
     * a hold's count for no mask, and what it holds is added over the rest
     * while its jump walks); `mask` the mask in force, kept as they change:
     * worked out again from them and mask_base (mask_compute), or, as a scope
     * whose edits are each the latest opens with no jump's hold open, set from
     * it (scope_open). All guarded by lock.
     */
    sigset_t mask;
    libc_mask_scope_t *scopes;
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
    int sys_gone;   /* the system thread ended, or the image has none */
    int sys_wanted; /* a thread on its way out left it to deliver */
    int sys_chid;   /* the system channel */
    int sys_coid;   /* this image's connection to it, once one is needed */
    int sys_posted; /* a wake is posted on it and not received yet */
    int sys_handling;
    pthread_cond_t exec_wait;
} state = {
    .lock = PTHREAD_MUTEX_INITIALIZER,
    .wait = PTHREAD_COND_INITIALIZER,
    .exec_wait = PTHREAD_COND_INITIALIZER,
    .pselect_coid = -1,
    .sys_chid = -1,
    .sys_coid = -1,
};

/* What sigprocmask asks outside a handler, and each signal's last edit's place
 * in the order of that signal's edits (mask_seq_next). Apart from the table, so
 * that they take no initialized data. Guarded by state.lock.
 */
static libc_mask_edits_t mask_base;
static uint16_t mask_last_seq[LIBC_NSIG];

/* A jump's hold (__libc_signal_jump): its scope's edits are the last of each
 * signal by the scopes the jump leaves, closed what those of them closed in its
 * walk blocked, which a cancel of the walk hands on, and held what it blocks
 * after every scope while the walk runs.
 */
struct jump_hold {
    libc_mask_scope_t scope;
    libc_mask_edits_t closed;
    sigset_t held;
};

static struct jump_hold *jump_hold_of(const libc_mask_scope_t *sc)
{
    return (struct jump_hold *) ((uintptr_t) sc -
                                 offsetof(struct jump_hold, scope));
}

/* Take SIGKILL and SIGSTOP out of s: no mask blocks them. */
static inline void sigset_clr_uncatchable(sigset_t *s)
{
    sigset_clr(s, SIGKILL);
    sigset_clr(s, SIGSTOP);
}

/* The scopes that count for a mask (mask_of): every one but a jump's hold,
 * whose edits are only carried; with own set, only self's.
 */
static int scope_counts(const libc_mask_scope_t *sc, int own, pthread_t self)
{
    return sc->kind != LIBC_SCOPE_HOLD &&
           (!own || pthread_equal(sc->owner, self));
}

/* The mask the edits give: each signal as the base or the scope open that named
 * it last asked, whatever order the scopes opened in, so that a later change
 * wins, made outside any handler or in one that began before; what a jump's
 * hold holds is added after all of them. With own set, only the calling
 * thread's scopes count, holds not: the mask it would have alone. Caller holds
 * state.lock.
 */
static void mask_of(sigset_t *m, int own)
{
    const libc_mask_scope_t *sc;
    pthread_t self = own ? pthread_self() : 0;
    sigset_t held = {0}, edited = {0};

    *m = mask_base.val;
    if (!state.scopes)
        return;
    for (sc = state.scopes; sc; sc = sc->next) {
        int counts = scope_counts(sc, own, self);

        for (int i = 0; i < 2; i++) {
            if (!own && sc->kind == LIBC_SCOPE_HOLD)
                held.bits[i] |= jump_hold_of(sc)->held.bits[i];
            if (counts)
                edited.bits[i] |= sc->edits.edited.bits[i];
        }
    }

    /* Before the holds are added, only a signal some scope named can differ
     * from the base.
     */
    for (int i = 0; i < 2; i++) {
        for (uint32_t left = edited.bits[i], bit = 0; left; left >>= 1, bit++) {
            unsigned n = (unsigned) i * SIGSET_BITS + bit;
            uint16_t last = mask_base.seq[n];
            uint32_t on = mask_base.val.bits[i] & (1u << bit);

            if (!(left & 1))
                continue;
            for (sc = state.scopes; sc; sc = sc->next) {
                if ((sc->edits.edited.bits[i] & (1u << bit)) &&
                    sc->edits.seq[n] > last && scope_counts(sc, own, self)) {
                    last = sc->edits.seq[n];
                    on = sc->edits.val.bits[i] & (1u << bit);
                }
            }

            m->bits[i] = (m->bits[i] & ~(1u << bit)) | on;
        }
    }
    for (int i = 0; i < 2; i++)
        m->bits[i] |= held.bits[i];
}

/* Each edit's place in the order of its signal's edits is a 15-bit count of
 * that signal's, renumbered before it runs out: only the order among the edits
 * of one signal by the base and the scopes open counts, so they are given the
 * ranks 1, 2, ... in their order, and the count goes on from the highest; edits
 * that share a place keep sharing one. The top bit marks one ranked already
 * while that is done. It is done by the edit of the signal that finds its count
 * at LIBC_MASK_SEQ_MAX, and takes time quadratic in the number of scopes open.
 * Only with LIBC_MASK_SEQ_MAX distinct places of one signal's edits in use at
 * once (records open that name it, a jump hold's closed record among them;
 * records that share a place take one) does it free none: that signal's count
 * then stays at the top, and its later edits share the last place, where the
 * one mask_of meets first counts (the base, then the scopes in the order they
 * opened), whether or not it is the latest. Other signals' counts go on.
 */
#define LIBC_MASK_SEQ_MAX 0x7fffu
#define LIBC_MASK_SEQ_RANKED 0x8000u

/* Whether e named signal n + 1: its place is read only then. */
static int mask_named(const libc_mask_edits_t *e, unsigned n)
{
    return (e->edited.bits[n / SIGSET_BITS] >> (n % SIGSET_BITS)) & 1;
}

/* Point *low at signal n + 1's edit in e if that is not ranked yet and the
 * earliest so far.
 */
static void mask_seq_lowest(libc_mask_edits_t *e, unsigned n, uint16_t **low)
{
    uint16_t *at = &e->seq[n];

    if (mask_named(e, n) && !(*at & LIBC_MASK_SEQ_RANKED) &&
        (!*low || *at < **low))
        *low = at;
}

static void mask_seq_unmark(libc_mask_edits_t *e, unsigned n)
{
    if (mask_named(e, n))
        e->seq[n] &= (uint16_t) ~LIBC_MASK_SEQ_RANKED;
}

static __noinline void mask_seq_renumber(unsigned n)
{
    unsigned rank = 0, prev = 0;
    libc_mask_scope_t *sc;

    for (;;) {
        uint16_t *low = NULL;

        mask_seq_lowest(&mask_base, n, &low);
        for (sc = state.scopes; sc; sc = sc->next) {
            mask_seq_lowest(&sc->edits, n, &low);
            if (sc->kind == LIBC_SCOPE_HOLD)
                mask_seq_lowest(&jump_hold_of(sc)->closed, n, &low);
        }
        if (!low)
            break;

        /* Edits in one place keep sharing one; past the last place, the rest
         * share it.
         */
        if (*low != prev && rank < LIBC_MASK_SEQ_MAX)
            rank++;
        prev = *low;
        *low = (uint16_t) (LIBC_MASK_SEQ_RANKED | rank);
    }
    mask_seq_unmark(&mask_base, n);
    for (sc = state.scopes; sc; sc = sc->next) {
        mask_seq_unmark(&sc->edits, n);
        if (sc->kind == LIBC_SCOPE_HOLD)
            mask_seq_unmark(&jump_hold_of(sc)->closed, n);
    }
    mask_last_seq[n] = (uint16_t) rank;
}

/* The place of the next edit of signal n + 1, after every one made of it. With
 * LIBC_MASK_SEQ_MAX parts of the mask open at once that named it, renumbering
 * leaves no room: its edits from then on share the last place (see
 * LIBC_MASK_SEQ_MAX). Caller holds state.lock.
 */
static uint16_t mask_seq_next(unsigned n)
{
    if (mask_last_seq[n] >= LIBC_MASK_SEQ_MAX)
        mask_seq_renumber(n);
    if (mask_last_seq[n] < LIBC_MASK_SEQ_MAX)
        mask_last_seq[n]++;
    return mask_last_seq[n];
}

/* Record in e the edit sigprocmask's how and set ask: SIG_BLOCK and SIG_UNBLOCK
 * name the signals in set; SIG_SETMASK names every signal, or with own (the
 * calling thread's own mask, mask_of) those it changes in own, so that putting
 * back a mask saved before names only what changed since. e is the base or a
 * scope open, or one not open yet that has no edits.
 *
 * Returns 1 when each edit is now the latest of its signal, in a place of its
 * own (not the last, which a saturated count shares; see LIBC_MASK_SEQ_MAX).
 * Caller holds state.lock.
 */
static int mask_edit(libc_mask_edits_t *e,
                     int how,
                     const sigset_t *set,
                     const sigset_t *own)
{
    int alone = 1;

    for (int i = 0; i < 2; i++) {
        uint32_t named = set->bits[i], all;

        if (how == SIG_SETMASK)
            named = own ? own->bits[i] ^ set->bits[i] : ~0u;
        all = named;
        if (how == SIG_UNBLOCK)
            e->val.bits[i] &= ~named;
        else
            e->val.bits[i] = (e->val.bits[i] & ~named) | (set->bits[i] & named);

        /* Each named signal's place, in a walk that steps over a byte naming
         * none and ends past the highest.
         */
        for (unsigned bit = 0; named; named >>= 1, bit++) {
            unsigned n = (unsigned) i * SIGSET_BITS + bit;

            if (!(named & 0xffu)) {
                named >>= 7;
                bit += 7;
                continue;
            }
            if (named & 1) {
                e->seq[n] = mask_seq_next(n);
                alone &= e->seq[n] < LIBC_MASK_SEQ_MAX;
            }
        }

        /* Named once placed: a renumbering in mask_seq_next reads the places of
         * the signals e names, and this one's was not set yet.
         */
        e->edited.bits[i] |= all;
    }
    return alone;
}

/* Carry into e each edit of from (only those that block, with blocks_only set)
 * that is later than e's of the same signal, in its place in the order: as
 * though e had made it then. Caller holds state.lock.
 */
static void mask_carry(libc_mask_edits_t *e,
                       const libc_mask_edits_t *from,
                       int blocks_only)
{
    for (int i = 0; i < 2; i++) {
        uint32_t left = from->edited.bits[i];

        if (blocks_only)
            left &= from->val.bits[i];
        for (unsigned bit = 0; left; left >>= 1, bit++) {
            unsigned n = (unsigned) i * SIGSET_BITS + bit;
            uint32_t b = 1u << bit;

            if (!(left & 1) ||
                ((e->edited.bits[i] & b) && from->seq[n] <= e->seq[n]))
                continue;
            e->seq[n] = from->seq[n];
            e->edited.bits[i] |= b;
            e->val.bits[i] = (e->val.bits[i] & ~b) | (from->val.bits[i] & b);
        }
    }
}

static void mask_compute(void)
{
    mask_of(&state.mask, 0);
}

/* Open scope on the calling thread, after every one open. latest: each of its
 * edits is the latest of its signal in a place of its own (mask_edit's answer,
 * with nothing edited since), so that the mask in force takes those signals
 * from it and no other changes: with no jump's hold open, whose hold is added
 * over all, that is done without working out the mask again (mask_of). Caller
 * holds state.lock.
 */
static void scope_open(libc_mask_scope_t *scope, int latest)
{
    libc_mask_scope_t **pp = &state.scopes;

    scope->next = NULL;
    scope->owner = pthread_self();
    for (; *pp; pp = &(*pp)->next)
        latest &= (*pp)->kind != LIBC_SCOPE_HOLD;

    /* Atomic: __libc_signal_thread_exit_begin reads the head unlocked. */
    __atomic_store_n(pp, scope, __ATOMIC_RELAXED);
    if (!latest || scope->kind == LIBC_SCOPE_HOLD) {
        mask_compute();
        return;
    }
    for (int i = 0; i < 2; i++) {
        uint32_t ed = scope->edits.edited.bits[i];

        state.mask.bits[i] =
            (state.mask.bits[i] & ~ed) | (scope->edits.val.bits[i] & ed);
    }
}

/* Close scope, wherever it is in the list; one not in it is left alone. Caller
 * holds state.lock.
 */
static int scope_close(libc_mask_scope_t *scope)
{
    libc_mask_scope_t **pp;

    for (pp = &state.scopes; *pp; pp = &(*pp)->next) {
        if (*pp == scope) {
            __atomic_store_n(pp, scope->next, __ATOMIC_RELAXED);
            mask_compute();
            return 1;
        }
    }
    return 0;
}

/* The innermost handler scope of the calling thread, or NULL. Caller holds
 * state.lock.
 */
static libc_mask_scope_t *scope_handler_own(void)
{
    libc_mask_scope_t *sc, *found = NULL;
    pthread_t self = pthread_self();

    for (sc = state.scopes; sc; sc = sc->next)
        if (sc->kind == LIBC_SCOPE_HANDLER && pthread_equal(sc->owner, self))
            found = sc;
    return found;
}

/* Where the calling thread's sigprocmask goes: its innermost handler's edits,
 * or the base's. Caller holds state.lock.
 */
static libc_mask_edits_t *mask_own_edits(void)
{
    libc_mask_scope_t *sc = scope_handler_own();

    return sc ? &sc->edits : &mask_base;
}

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
    memset(&mask_base, 0, sizeof mask_base);
    memset(mask_last_seq, 0, sizeof mask_last_seq);
    sigemptyset(&state.pending);
    memset(state.pending_pid, 0, sizeof state.pending_pid);
    intr_rearm();
}

static void drain(void);
static void leaver_drain(void);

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

/* A SIGCONT discards the stops generated before it and not yet carried out
 * (POSIX 2.4.1): the one staged and the pending ones. Caller holds state.lock.
 */
static void discard_stops_locked(void)
{
    state.stop_req = 0;
    sigset_clr(&state.pending, SIGTSTP);
    sigset_clr(&state.pending, SIGTTIN);
    sigset_clr(&state.pending, SIGTTOU);
}

/* Carry out a default stop drain() left in stop_req. System thread, with the
 * lock held, which the stop keeps until SIGCONT. A stop roottask refuses (an
 * orphaned group) lets drain() go on with what it left pending behind the stop,
 * which may stage another. While an exec is being asked for the stop is left
 * staged: the exec carries it (__libc_signal_exec_begin), or, if it fails, it
 * is taken then.
 *
 * Returns whether it stopped.
 */
static int take_stop_req_locked(void)
{
    int sig;

    while (!state.exec_hold && (sig = state.stop_req) != 0) {
        state.stop_req = 0;
        if (jobctl_stop_locked(sig))
            return 1;
        drain();
    }
    return 0;
}

/* Detach the connection a wake is posted on (leaver_drain), if one was made:
 * before an exec, which would leave it behind counted against the process's
 * descriptors (__libc_signal_exec_begin; a SPAWN_EXEC asked of rtmux_spawn
 * directly, outside libc's exec, leaves it behind), and when the system thread
 * is gone. A wake posted on it stays queued (sys_posted), and the next one
 * needed is posted on a connection made then. Caller holds state.lock.
 */
static void sys_coid_drop_locked(void)
{
    if (state.sys_coid != -1) {
        (void) connect_detach_r((uint64_t) state.sys_coid);
        state.sys_coid = -1;
    }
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
    for (;;) {
        if (take_stop_req_locked())
            return;
        if (state.exec_hold) {
            state.sys_parked = 1;
            while (state.exec_hold)
                (void) sync_condvar_wait_r((sync_t *) &state.exec_wait,
                                           (sync_t *) &state.lock);
            state.sys_parked = 0;
        }

        /* What a thread on its way out left to deliver (leaver_drain); the
         * handlers run unlocked, so the stop and exec tests come again.
         */
        if (!state.sys_wanted)
            break;
        state.sys_wanted = 0;
        drain();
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
    state.sys_gone = 1;

    /* A stop staged by a handler that ended this thread (pthread_exit) is not
     * taken: it goes back to pending, as an exec sends it, and so does what
     * drain_sync left pending behind it, delivered here.
     */
    if (state.stop_req) {
        sigset_set(&state.pending, state.stop_req);
        state.stop_req = 0;
        state.sys_wanted = 1;
    }

    /* From here a thread on its way out defers nothing (drain_sync), and posts
     * no wake; what one left for this thread before, it runs on its way.
     */
    sys_coid_drop_locked();
    if (state.sys_wanted) {
        state.sys_wanted = 0;
        drain();
    }
    pthread_mutex_unlock(&state.lock);
}

/* The system thread calls this when its receive returns, whatever it returned:
 * past this point it is not interrupted. code is that of the notification it
 * received, or 0: a wake (leaver_drain) taken lets the next request post
 * another, which this thread, on its way to __libc_signal_recv_enter, cannot
 * miss either.
 */
void __libc_signal_recv_exit(int code)
{
    /* Stopped, this thread holds the lock already. */
    if (!state.stopped)
        pthread_mutex_lock(&state.lock);
    if (code == __LIBC_SYS_WAKE_CODE)
        state.sys_posted = 0;
    if (state.stopped)
        return;
    state.sys_idle = 0;
    pthread_mutex_unlock(&state.lock);
}

/* Prepare for an exec and report the signal state it carries into the new
 * image: the signals that are ignored, the ones that are blocked, and the ones
 * that are pending. Handlers do not survive an exec, so a caught signal is not
 * among the ignored; the blocked set is the caller's mask, whatever the
 * dispositions. Every call is paired with __libc_signal_exec_end() if the exec
 * returns. Parameters:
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
    if (state.exec_hold++ == 0)
        sys_coid_drop_locked();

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

    /* The new image starts with the caller's mask: the base and the caller's
     * own scopes (a handler it runs, with what that handler blocked), not
     * another thread's handler or pselect.
     */
    mask_of(blocked, 1);

    /* A signal held while the system thread was being parked, unblocked in the
     * mask the new image starts with and at its default action of ending the
     * process, ends it now: it arrived before the exec, and carried along it
     * would be held again by an image that execs before its own system thread
     * can take it, for as long as the images keep exec'ing. A caught one is
     * carried: the new image may install a handler for it first; so is one
     * another thread's scope blocks now, which a failed exec leaves pending.
     */
    for (signo = 1; signo <= LIBC_NSIG; signo++) {
        if (sigset_test(&state.pending, signo) &&
            !sigset_test(blocked, signo) && !sigset_test(&state.mask, signo) &&
            state.handlers[signo].sa_handler == SIG_DFL &&
            default_is_exit(signo)) {
            pthread_mutex_unlock(&state.lock);
            __libc_signal_exit(signo);
        }
        if (state.handlers[signo].sa_handler == SIG_IGN)
            sigset_set(ignored, signo);
    }

    /* A stop drain() staged and the system thread has not taken yet is the new
     * image's to carry out. It stays staged, not taken while the exec is held
     * (take_stop_req_locked), so the old image does not stop as well, and a
     * failed exec still has it taken ahead of what else is pending.
     */
    *pending = state.pending;
    if (state.stop_req)
        sigset_set(pending, state.stop_req);
    pthread_mutex_unlock(&state.lock);
}

/* The exec failed: let signals through again, and deliver what was held. */
void __libc_signal_exec_end(void)
{
    pthread_mutex_lock(&state.lock);
    if (--state.exec_hold == 0) {
        (void) pthread_cond_broadcast(&state.exec_wait);

        /* A wake left to the interrupt while the exec was asked for. */
        if (state.sys_wanted)
            leaver_drain();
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
            sigset_set(&mask_base.val, signo);
    }
    mask_compute();
    intr_rearm();
    hold_report();
    pthread_mutex_unlock(&state.lock);
}

/* A handler's run: its scope, its action, and whether the system thread runs
 * it.
 */
struct handler_run {
    libc_mask_scope_t scope;
    const struct sigaction *sa;
    int on_sys;
};

/* The end of a handler's run, returned from or left (handler_left): close its
 * scope, and tell the calls that wait for a signal to be caught. Caller holds
 * state.lock.
 */
static void handler_end_locked(struct handler_run *run)
{
    const struct sigaction *sa = run->sa;

    state.sys_handling -= run->on_sys;
    scope_close(&run->scope);
    hold_report();
    state.delivered++;

    /* The pselect waiting now, before interrupt_one_waiter may drop the lock
     * and a pselect that began after this delivery takes the slot.
     */
    if (state.pselect_coid != -1)
        (void) msg_send_notification(state.pselect_coid, -1,
                                     __LIBC_PSELECT_WAKE_CODE, 0);
    pthread_cond_signal(&state.wait);

    /* A handler with SA_RESTART interrupts only a call registered with
     * __libc_wait_enter_any: with none registered there is no list to walk.
     */
    if (handler_catches(sa) && (!(sa->sa_flags & SA_RESTART) || state.wait_any))
        interrupt_one_waiter(!!(sa->sa_flags & SA_RESTART));
}

/* Whether the calling thread is on its way out (thread_exit_mark). */
static int leaving_self(void)
{
    return (__atomic_load_n(&LIBC_TLS()->__flags, __ATOMIC_RELAXED) &
            LIBC_TLS_LEAVING) != 0;
}

/* pthread_exit, before the thread's cleanups run (the begin) and after its
 * thread-specific data destructors (the end). A thread that leaves with a
 * handler or a pselect of its own still open (a cancel, or pthread_exit in a
 * handler) is on its way out with code still to run that a handler run on it
 * might wait for, or that might wait for the handler: from begin to end it
 * delivers nothing (drain, leaver_drain), and the other threads take what is
 * pending, as for a signal it blocks, the system thread woken for what only
 * this thread let through (at its next receive; one not started yet: its
 * first). With no system thread, or when it is the system thread, the thread
 * delivers as before. The mark is a bit of the thread's own TLS flags word
 * (LIBC_TLS_LEAVING), so any number of threads can be on their way out at once,
 * and the mark ends with the thread whatever ends it.
 */
static __attribute__((noinline)) void thread_exit_mark(void)
{
    pthread_t self = pthread_self();
    int own = 0;

    pthread_mutex_lock(&state.lock);
    for (const libc_mask_scope_t *sc = state.scopes; sc; sc = sc->next)
        own |= pthread_equal(sc->owner, self);
    if (own && !state.sys_gone && !pthread_equal(state.sys_tid, self))
        atomic_or(&LIBC_TLS()->__flags, LIBC_TLS_LEAVING);
    pthread_mutex_unlock(&state.lock);
}

void __libc_signal_thread_exit_begin(void)
{
    /* Read unlocked, atomically: a scope of this thread's is only ever made by
     * this thread, so none of them is missed; any other thread's sends it the
     * locked way.
     */
    if (__atomic_load_n(&state.scopes, __ATOMIC_RELAXED))
        thread_exit_mark();
}

void __libc_signal_thread_exit(void)
{
    /* Only this thread reads its mark, so it ends without the lock. */
    if (leaving_self())
        atomic_clr(&LIBC_TLS()->__flags, LIBC_TLS_LEAVING);
}

void __libc_signal_recv_chan(int chid)
{
    state.sys_chid = chid;
}

/* drain() on a thread on its way out left a signal it would run a handler for
 * to the system thread: wake it. sys_wanted is set under the lock, which
 * __libc_signal_recv_enter tests it under, and then a notification is posted on
 * the system channel: a system thread that tested it before finds the
 * notification queued at its receive, however long it was held on the way
 * there, and one that tests it after sees the request. One post serves until
 * the system thread receives it (sys_posted, __libc_signal_recv_exit), so one
 * is queued at a time, and one the system thread no longer needs only takes it
 * round its loop once more. The connection is made at the first wake the image
 * needs, not while an exec is asked for (exec_hold), so a process that never
 * needs one is not charged a descriptor for it. Only if it or the post fails
 * (no descriptor or memory left), or while an exec is asked for (posted once
 * the exec failed, __libc_signal_exec_end), is the system thread interrupted
 * instead, as often as interrupt_one_waiter does: sys_idle is set under the
 * lock before the receive blocks, so an interrupt in between finds no wait
 * (EAGAIN), and past the retries the request waits for the next receive to end.
 * Caller holds state.lock.
 */
static void leaver_drain(void)
{
    state.sys_wanted = 1;

    /* Not for a system thread gone while the caller had the lock dropped:
     * drain_sync runs what was left itself.
     */
    if (state.sys_posted || state.sys_gone)
        return;
    if (state.sys_coid == -1 && state.sys_chid != -1 && !state.exec_hold) {
        int coid =
            connect_attach_r(0, 0, state.sys_chid, RTMUX_SIDE_CHANNEL, 0);

        if (coid >= 0)
            state.sys_coid = coid;
    }

    /* At the lowest priority, so that it is received after every signal queued
     * before it, a stop among them, as those would be without it.
     */
    if (state.sys_coid != -1 &&
        msg_send_notification_r(state.sys_coid, 1, __LIBC_SYS_WAKE_CODE, 0) ==
            EOK) {
        state.sys_posted = 1;
        return;
    }
    for (int n = 0;
         state.sys_wanted && state.sys_idle && n < LIBC_INTR_RETRY_MAX; n++) {
        int r = thread_ctl_r(RTMUX_TCTL_INTERRUPT,
                             (void *) (intptr_t) state.sys_tid);

        if ((r < 0 ? -r : r) != EAGAIN)
            break;
        pthread_mutex_unlock(&state.lock);
        signal_nap(LIBC_INTR_RETRY_NS);
        pthread_mutex_lock(&state.lock);
    }
}

/* A cancel ends scope and then each other scope of its thread, outward: until
 * the last has ended, what scope blocked is carried by the next of them in its
 * place in the order of the edits, so that no other thread delivers through the
 * masks in between; a later edit, of another thread or of a cleanup on this
 * one, still wins over it, as over any. In a jump's walk the hold keeps it, to
 * hand on if the walk is cancelled. Called once scope is closed. Caller holds
 * state.lock.
 */
static void scope_hand_on_locked(const libc_mask_scope_t *scope)
{
    pthread_t self = pthread_self();
    libc_mask_scope_t *sc, *next = NULL;
    const libc_mask_edits_t *blocked = scope->kind == LIBC_SCOPE_HOLD
                                           ? &jump_hold_of(scope)->closed
                                           : &scope->edits;

    for (sc = state.scopes; sc; sc = sc->next) {
        if (sc == scope || !pthread_equal(sc->owner, self))
            continue;
        if (sc->kind == LIBC_SCOPE_HOLD) {
            /* In a jump's walk, whose hold blocks for now. */
            mask_carry(&jump_hold_of(sc)->closed, blocked, 1);
            return;
        }
        next = sc;
    }
    if (next) {
        mask_carry(&next->edits, blocked, 1);
        mask_compute();
    }
}

/* After a scope its thread left: deliver what the close let through, unless the
 * thread is in a jump's walk over the frames it leaves (its hold open), which
 * delivers once it put its mask in place (__libc_signal_jump). Caller holds
 * state.lock.
 */
static void scope_left_drain(void)
{
    pthread_t self = pthread_self();

    for (const libc_mask_scope_t *sc = state.scopes; sc; sc = sc->next)
        if (sc->kind == LIBC_SCOPE_HOLD && pthread_equal(sc->owner, self))
            return;
    drain();
}

/* Close scope, left by its thread (a cancel, a jump). Caller holds state.lock.
 */
static void scope_leave_locked(libc_mask_scope_t *scope)
{
    /* Already closed (a pselect whose restore ran a handler that ended the
     * thread): what it blocked is over, nothing to hand on.
     */
    if (!scope_close(scope))
        return;
    scope_hand_on_locked(scope);
    hold_report();
    scope_left_drain();
}

/* A handler's thread leaving it, cancelled or jumping past it: its scope is
 * closed and what it blocked handed on (scope_hand_on_locked), then the rest is
 * what its return would have done. Takes state.lock.
 */
static void handler_left(void *arg)
{
    struct handler_run *run = arg;

    /* Closed here, so that what it blocked is handed on: handler_end_locked
     * then finds it closed.
     */
    pthread_mutex_lock(&state.lock);
    scope_close(&run->scope);
    scope_hand_on_locked(&run->scope);
    handler_end_locked(run);
    scope_left_drain();
    pthread_mutex_unlock(&state.lock);
}

/* own: abort()'s SIGABRT, which the caller's own mask (mask_of, own) lets
 * through, whatever other threads' scopes block.
 */
static int deliver_one_as(int signo, int own)
{
    struct sigaction sa;
    struct handler_run run;
    sigset_t block;
    pid_t sender;

    /* Its edits' places are read only for the signals it names. */
    run.scope.next = NULL;
    run.scope.kind = LIBC_SCOPE_HANDLER;
    sigemptyset(&run.scope.edits.val);
    sigemptyset(&run.scope.edits.edited);
    run.sa = &sa;
    run.on_sys = 0;

    if (!own && sigset_test(&state.mask, signo)) {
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
             * so once drain() is done (stop_req), and drain() runs no handler
             * after it; any other thread hands the signal over to it. Staged
             * inside a handler, the stop is taken once the handler returns, or
             * carried by an exec it makes (__libc_signal_exec_begin).
             */
            if (getpid() == ROOTTASK_PID)
                return 0;
            if (pthread_self() == state.sys_tid || state.carrying) {
                /* The first stop staged is the one carried out. */
                if (!state.stop_req)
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
     * SA_NODEFER), and any signals listed in sa_mask are also blocked: the
     * handler's scope blocks them, an edit made now, and its return takes it
     * away again, with whatever the handler changed with sigprocmask, and
     * nothing else (a cancel hands its blocks on, a jump its edits).
     */
    block = sa.sa_mask;
    if (!(sa.sa_flags & SA_NODEFER))
        sigset_set(&block, signo);
    sigset_clr_uncatchable(&block);
    scope_open(&run.scope,
               mask_edit(&run.scope.edits, SIG_BLOCK, &block, NULL));

    /* SA_RESETHAND — reset to SIG_DFL before the handler runs */
    if (sa.sa_flags & SA_RESETHAND) {
        state.handlers[signo].sa_handler = SIG_DFL;
        state.handlers[signo].sa_flags = 0;
        sigemptyset(&state.handlers[signo].sa_mask);
        intr_rearm();
    }
    hold_report(); /* the handler's mask, and the reset */

    run.on_sys = pthread_self() == state.sys_tid;
    state.sys_handling += run.on_sys;
    pthread_mutex_unlock(&state.lock);
    pthread_cleanup_push(handler_left, &run);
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
    pthread_cleanup_pop(0);
    pthread_mutex_lock(&state.lock);

    /* If anything became pending and is now unblocked, the caller's drain loop
     * will pick it up.
     */
    handler_end_locked(&run);
    return 1;
}

static int deliver_one(int signo)
{
    return deliver_one_as(signo, 0);
}

/* The lowest signal above after (0 to LIBC_NSIG) that is pending and not
 * blocked, or 0. Caller holds state.lock.
 */
static int next_deliverable(int after)
{
    uint64_t set = (uint64_t) (state.pending.bits[1] & ~state.mask.bits[1])
                       << 32 |
                   (state.pending.bits[0] & ~state.mask.bits[0]);
    int signo = 1;

    if (after)
        set &= ~1ULL << (after - 1);
    if (!set)
        return 0;

    /* Halve down to the lowest bit: rv64g has no instruction that counts
     * trailing zeros, and libc.so does not link libgcc, whose __ctzdi2 the
     * compiler's builtin would call.
     */
    for (int half = 32; half; half >>= 1) {
        if (!(set & ((1ULL << half) - 1))) {
            set >>= half;
            signo += half;
        }
    }
    return signo;
}

/* drain — run any pending signals that aren't blocked. Caller holds the lock.
 * Loops because each delivery might unblock additional signals (mask is
 * restored after handler returns).
 */
static void drain_sync(int sync, int own);

static void drain(void)
{
    drain_sync(0, 0);
}

/* drain(), but signal sync (0: none), which raise() made pending, is delivered
 * first, here, even on a thread on its way out, before anything else can drop
 * the lock and let the system thread take it: raise returns once its handler
 * ran. Another instance of it after that is deferred as any. With own set (an
 * abort), sync goes by the caller's own mask (mask_of, own), whatever other
 * threads' scopes block.
 */
static void drain_sync(int sync, int own)
{
    int progress;
    int signo;
    int leaver;
    int left = 0;

    /* Even behind a stop the system thread staged: raise() returns once its
     * handler ran. The stop is taken when the handler that staged it returns
     * (the first one staged is kept), or goes back to pending if that handler
     * ends the thread (__libc_signal_recv_gone).
     */
    if (sync && !state.exec_hold && sigset_test(&state.pending, sync)) {
        sigset_t m = state.mask;

        /* deliver_one_as takes the instance from pending itself, before it can
         * drop the lock to post a default stop.
         */
        if (own)
            mask_of(&m, 1);
        if (!sigset_test(&m, sync))
            (void) deliver_one_as(sync, own);
    }
    leaver = !state.sys_gone && leaving_self();

    do {
        progress = 0;
        signo = 0;
        for (;;) {
            /* An exec is being asked for: what is pending goes to the new
             * image, or is delivered when the exec fails.
             */
            if (state.exec_hold)
                return;

            /* Read again each time, as a handler can change both sets, but only
             * upwards: a lower signal waits for the next pass, and one left
             * pending below is not found again in this one.
             */
            signo = next_deliverable(signo);
            if (!signo)
                break;

            /* The system thread staged a stop: it takes it once this returns,
             * and what is still pending is delivered after SIGCONT. A handler
             * run first could end the thread, losing the stop. Another thread
             * goes on: the system thread takes the stop when it has the lock.
             */
            if (state.stop_req && pthread_self() == state.sys_tid) {
                progress = 0;
                break;
            }

            /* A thread on its way out runs no handler (thread_exit_mark); a
             * default action, which runs none, it carries out.
             */
            if (leaver && handler_catches(&state.handlers[signo])) {
                left = 1;
                continue;
            }
            if (deliver_one(signo))
                progress = 1;
            else
                /* blocked or ignored — make sure it doesn't loop */
                sigset_clr(&state.pending, signo);
        }
    } while (progress);
    if (left) {
        leaver_drain();

        /* The system thread ended meanwhile (the lock was dropped, by a wake
         * retried or a delivery): nothing takes what was left, so this thread
         * runs it, as any thread does with no receiver.
         */
        if (state.sys_gone)
            drain_sync(0, 0);
    }
}

/* Mark signo pending, from sender. A stop signal discards a pending SIGCONT,
 * and a SIGCONT the stops staged or pending (POSIX 2.4.1, 2.4.3). Caller holds
 * state.lock.
 */
static void pending_add_locked(int signo, pid_t sender)
{
    if (signo == SIGCONT) {
        discard_stops_locked();
    } else if (default_is_stop(signo)) {
        sigset_clr(&state.pending, SIGCONT);
    }
    sigset_set(&state.pending, signo);
    state.pending_pid[signo] = sender;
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

    /* sys_tid is this thread's: __libc_signal_recv_enter set it, locked. */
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
    pending_add_locked(signo, sender);
    drain();
    if (take_stop_req_locked())
        return;
    pthread_mutex_unlock(&state.lock);
}

/* A set of signals roottask kept, signal n at bit n, less the stops a SIGCONT
 * among them cancels. A stop and a SIGCONT both in it came in one set whose
 * order is not known (roottask discards the older of the two whenever it knows
 * which). SIGCONT wins: delivered in turn, the stop would stop the process and
 * the SIGCONT would find nothing to continue, leaving it stopped for good.
 */
static uint64_t kept_resolve(uint64_t sigs)
{
    if (sigs & (1ULL << SIGCONT))
        sigs &= ~((1ULL << SIGSTOP) | (1ULL << SIGTSTP) | (1ULL << SIGTTIN) |
                  (1ULL << SIGTTOU));
    return sigs;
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
 *
 * Returns whether a stop was left.
 */
int __libc_signal_carried(uint64_t sigs, pid_t sender)
{
    int stop;

    if (!sigs)
        return 0;
    sigs = kept_resolve(sigs);
    pthread_mutex_lock(&state.lock);
    for (int signo = 1; signo < NSIG; signo++) {
        if (sigs & (1ULL << signo))
            pending_add_locked(signo, sender);
    }
    state.carrying = 1;
    drain();
    state.carrying = 0;
    stop = state.stop_req != 0;
    pthread_mutex_unlock(&state.lock);
    return stop;
}

/* The signals roottask kept while this image's system channel had no room for
 * them, taken on the kept-signal notice by the system thread, as if they had
 * come on the channel in the notice's place. All but a SIGSTOP are marked
 * pending before any handler runs: roottask no longer holds them, and a handler
 * that execs (or runs while another thread does) must find them in the pending
 * set the exec carries. A SIGSTOP stops the process at once, as when received,
 * with the others pending. A stopped process runs no handler, so there each is
 * received in turn, a SIGCONT last, which continues the process and delivers
 * the others.
 */
void __libc_signal_kept(uint64_t sigs, pid_t sender)
{
    int stop = 0;

    sigs = kept_resolve(sigs);
    if (state.stopped) {
        for (int signo = 1; signo < NSIG; signo++) {
            if (signo != SIGCONT && (sigs & (1ULL << signo)))
                __libc_signal_notification_recv(signo, sender);
        }
        if (sigs & (1ULL << SIGCONT))
            __libc_signal_notification_recv(SIGCONT, sender);
        return;
    }

    pthread_mutex_lock(&state.lock);
    for (int signo = 1; signo < NSIG; signo++) {
        if (!(sigs & (1ULL << signo)))
            continue;
        if (signo == SIGSTOP)
            stop = 1; /* it acts whatever the mask says, as received */
        else
            pending_add_locked(signo, sender);
    }

    /* A SIGSTOP stops the process with the others pending, delivered once it is
     * continued.
     */
    if (stop && jobctl_stop_locked(SIGSTOP))
        return;
    drain();
    if (take_stop_req_locked())
        return;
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
 * are the right thread. own: 0 for kill() of the caller and pthread_kill() of
 * another thread, 1 for raise() and pthread_kill() of the caller (drain_sync),
 * 2 for abort() (by the caller's own mask).
 */
static int signal_raise(int signo, int own)
{
    if (signo < 1 || signo > LIBC_NSIG) {
        errno = EINVAL;
        return -1;
    }

    /* These act on the whole process whatever the mask says, so the system
     * thread takes them like any other process's.
     */
    if ((signo == SIGSTOP || signo == SIGCONT) && getpid() != ROOTTASK_PID) {
        /* A SIGCONT generated now discards a stop already generated and not yet
         * carried out (POSIX 2.4.1), the one staged among them: taken first, it
         * would stop the process after this continue.
         */
        if (signo == SIGCONT) {
            pthread_mutex_lock(&state.lock);
            discard_stops_locked();
            pthread_mutex_unlock(&state.lock);
        }
        return post_via_roottask(signo);
    }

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
    drain_sync(own ? signo : 0, own == 2);
    pthread_mutex_unlock(&state.lock);
    return 0;
}

int __libc_signal_raise(int signo)
{
    return signal_raise(signo, 0);
}

int __libc_signal_raise_own(int signo)
{
    return signal_raise(signo, 1);
}

int __libc_signal_raise_abort(void)
{
    return signal_raise(SIGABRT, 2);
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

/* Change the calling thread's part of the mask, as sigprocmask's how and set
 * (SIGKILL and SIGSTOP taken out): inside a handler the change is the
 * handler's, undone when it returns, as a thread's mask is restored when its
 * handler returns; elsewhere it is the base's. Either way it is the last edit
 * of what it names, which takes effect at once, whatever scopes are open, until
 * a later one; only what a jump's hold blocks while it walks stays blocked.
 * Caller holds state.lock.
 */
static void mask_set_own_locked(int how, const sigset_t *set)
{
    sigset_t nset = *set, own;

    sigset_clr_uncatchable(&nset);
    if (how == SIG_SETMASK)
        mask_of(&own, 1);
    mask_edit(mask_own_edits(), how, &nset, how == SIG_SETMASK ? &own : NULL);
    mask_compute();
}

/* sigprocmask() — real impl. After mutating, drain any newly unblocked pending
 * signals from the calling thread. oset is the caller's own mask, the base and
 * its own scopes: a pselect or a handler of another thread is not in it, so a
 * save and a later SIG_SETMASK of it never make their blocks the base.
 */
int __libc_sigprocmask(int how, const sigset_t *set, sigset_t *oset)
{
    if (set && how != SIG_BLOCK && how != SIG_UNBLOCK && how != SIG_SETMASK) {
        errno = EINVAL;
        return -1;
    }
    pthread_mutex_lock(&state.lock);
    if (oset)
        mask_of(oset, 1);
    if (set) {
        mask_set_own_locked(how, set);
        hold_report();
    }
    /* drain anything that's now unblocked */
    if (!sigset_empty(&state.pending))
        drain();
    pthread_mutex_unlock(&state.lock);
    return 0;
}

/* As sigprocmask's oset, without its drain: sigsetjmp delivers nothing. */
void __libc_signal_own_mask(sigset_t *set)
{
    pthread_mutex_lock(&state.lock);
    mask_of(set, 1);
    pthread_mutex_unlock(&state.lock);
}

/* What a posix_spawn child inherits: the signals ignored now, read under the
 * lock that guards the dispositions, and the calling thread's mask, as
 * sigprocmask reports it. Nothing is held: unlike an exec, the caller goes on.
 */
void __libc_signal_spawn_state(sigset_t *ignored, sigset_t *mask)
{
    sigemptyset(ignored);
    pthread_mutex_lock(&state.lock);
    for (int signo = 1; signo <= LIBC_NSIG; signo++)
        if (state.handlers[signo].sa_handler == SIG_IGN)
            sigset_set(ignored, signo);
    mask_of(mask, 1);
    pthread_mutex_unlock(&state.lock);
}

/* The jump's hold left by a cancel while the scopes are being left. */
static void jump_hold_drop(void *arg)
{
    pthread_mutex_lock(&state.lock);
    scope_leave_locked(arg);
    pthread_mutex_unlock(&state.lock);
}

void __libc_signal_jump(const void *sp, const sigset_t *saved)
{
    struct __cleanup_handler *c = __tls()->__cleanup, rec;
    struct jump_hold jh = {.scope.kind = LIBC_SCOPE_HOLD};
    libc_mask_scope_t *hold = &jh.scope;
    pthread_t self = pthread_self();
    sigset_t with;

    if (!c || (uintptr_t) c >= (uintptr_t) sp) {
        if (saved)
            (void) __libc_sigprocmask(SIG_SETMASK, saved, NULL);
        return;
    }

    /* While the scopes being left end one by one, nothing the thread's own mask
     * blocks as the jump starts, nor saved, is let through: the hold blocks
     * both, after every scope (another thread's blocks end with its scopes).
     * The hold's edits are the last of each signal by the scopes being left, in
     * their places in the order: with no saved mask they are carried on once
     * those ended, so that none wins over a later edit, another thread's or the
     * base's made during the walk.
     */
    pthread_mutex_lock(&state.lock);
    mask_of(&with, 1);
    for (int i = 0; i < 2; i++)
        jh.held.bits[i] = with.bits[i] | (saved ? saved->bits[i] : 0);
    for (libc_mask_scope_t *sc = state.scopes; sc; sc = sc->next)
        if (scope_counts(sc, 1, self) && (uintptr_t) sc < (uintptr_t) sp)
            mask_carry(&hold->edits, &sc->edits, 0);
    rec.__routine = jump_hold_drop;
    rec.__save = hold;
    rec.__next = c;
    __tls()->__cleanup = &rec;
    scope_open(hold, 0);
    hold_report();
    pthread_mutex_unlock(&state.lock);

    /* The stack grows down: a record below sp is on a frame being left. Each is
     * unlinked before it runs, from under this call's own record.
     */
    while ((c = rec.__next) && (uintptr_t) c < (uintptr_t) sp) {
        rec.__next = c->__next;
        if (c->__routine == handler_left ||
            c->__routine == __libc_poll_psel_cancel ||
            c->__routine == __libc_select_cancel)
            c->__routine(c->__save);
    }
    __tls()->__cleanup = rec.__next;

    pthread_mutex_lock(&state.lock);
    scope_close(hold);
    if (saved) {
        mask_set_own_locked(SIG_SETMASK, saved);
    } else {
        mask_carry(mask_own_edits(), &hold->edits, 0);
        mask_compute();
    }
    hold_report();
    if (!sigset_empty(&state.pending))
        drain();
    pthread_mutex_unlock(&state.lock);
}

int __libc_signal_pselect_begin(const sigset_t *set,
                                int coid,
                                libc_mask_scope_t *scope,
                                unsigned *seq)
{
    sigset_t nset = *set;

    memset(scope, 0, sizeof *scope);
    scope->kind = LIBC_SCOPE_PSELECT;
    sigset_clr_uncatchable(&nset);

    pthread_mutex_lock(&state.lock);
    if (coid != -1 && state.pselect_coid != -1) {
        pthread_mutex_unlock(&state.lock);
        errno = EBUSY;
        return -1;
    }

    /* The wait's mask, in place of all the mask before it, but for what a
     * jump's hold blocks while it walks.
     */
    *seq = state.delivered;
    scope_open(scope, mask_edit(&scope->edits, SIG_SETMASK, &nset, NULL));
    hold_report();
    if (coid != -1)
        state.pselect_coid = coid;
    if (!sigset_empty(&state.pending))
        drain();
    pthread_mutex_unlock(&state.lock);
    return 0;
}

void __libc_signal_pselect_drop(int coid, libc_mask_scope_t *scope)
{
    pthread_mutex_lock(&state.lock);
    if (coid != -1 && state.pselect_coid == coid)
        state.pselect_coid = -1;
    scope_leave_locked(scope);
    pthread_mutex_unlock(&state.lock);
}

int __libc_signal_pselect_end(int coid, libc_mask_scope_t *scope, unsigned seq)
{
    int interrupted;

    pthread_mutex_lock(&state.lock);
    interrupted = state.delivered != seq;
    if (coid != -1 && state.pselect_coid == coid)
        state.pselect_coid = -1;
    scope_close(scope);
    hold_report();
    if (!sigset_empty(&state.pending))
        drain();
    pthread_mutex_unlock(&state.lock);
    return interrupted;
}
