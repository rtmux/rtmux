/*
 * RTMux libc — internal signal-state API.
 *
 * RTMux's kernel does not deliver signals; signals are restored as a pure
 * user-space abstraction on top of the per-process notification channel. Every
 * RTMux process already has a "system thread" (see
 * lib/libc/$ARCH/syschan-init.c) that listens on that channel. This header is
 * the contract between three parties:
 *
 *   - the system thread, which calls __libc_signal_notification_recv()
 *     when a _NOTIFICATION_CODE_SIGNAL notification arrives;
 *
 *   - sigaction() / sigprocmask() / raise() / kill() in lib/libc/posix/,
 *     which read and edit the table;
 *
 *   - libc startup (__libc_signal_init), called once before main().
 *
 * The table itself lives in rtmux/signal-state.c and is process-wide. All edits
 * take a single libc-private mutex; handlers run with the mutex *released* so
 * they can safely call back into sigaction(), sigprocmask(), raise(), kill()
 * and friends without deadlocking.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef _RTMUX_LIBC_SIGNAL_STATE_H
#define _RTMUX_LIBC_SIGNAL_STATE_H

#include <signal.h>
#include <stdint.h>
#include <sys/cdefs.h>
#include <sys/types.h>

/* Initialize the table to defaults (SIG_DFL everywhere, empty mask, empty
 * pending). Called once from crt0 / syschan_init startup.
 */
void __libc_signal_init(void) __hidden;
_Noreturn void __libc_signal_exit(int signo) __hidden;

/* What an exec passes on to the new image: the signals ignored, blocked and
 * pending now. The first two are taken up at startup (see AT_RTMUX_SIGMASK);
 * the pending ones come back through roottask as signals. From exec_begin until
 * exec_end, which a failed exec calls, no signal is delivered.
 */
void __libc_signal_exec_begin(sigset_t *ignored,
                              sigset_t *blocked,
                              sigset_t *pending) __hidden;
void __libc_signal_exec_end(void) __hidden;
void __libc_signal_exec_inherit(uint64_t ignored, uint64_t blocked) __hidden;

/* What posix_spawn passes on (see PSPAWN_EXT_SIGSTATE): the signals whose
 * disposition is SIG_IGN, and the calling thread's mask. No signal is held.
 */
void __libc_signal_spawn_state(sigset_t *ignored, sigset_t *mask) __hidden;

/* Act on the signals roottask kept for this image until it registered its
 * system channel (signal n at bit n of sigs, sent last by sender), before the
 * system thread is created and before main: no handler is installed yet. A stop
 * among them is left for the system thread, and the call returns nonzero; once
 * the caller has created that thread, __libc_signal_carried_wait waits for the
 * stop to take effect. An image whose system thread cannot start exits before
 * main instead.
 */
int __libc_signal_carried(uint64_t sigs, pid_t sender) __hidden;
void __libc_signal_carried_wait(void) __hidden;

/* The system thread brackets each receive on the system channel with these, so
 * that an exec can stop it from taking a signal it would not live to deliver.
 * recv_exit is passed the code of the notification received (0: none).
 */
void __libc_signal_recv_enter(void) __hidden;
void __libc_signal_recv_exit(int code) __hidden;
void __libc_signal_recv_gone(void) __hidden;

/* The system channel, named before the system thread starts: a thread on its
 * way out posts __LIBC_SYS_WAKE_CODE on it to bring the system thread back to
 * __libc_signal_recv_enter.
 */
void __libc_signal_recv_chan(int chid) __hidden;

/* pthread_exit, before the thread's cleanups and after its destructors (see
 * thread_exit_mark in signal-state.c).
 */
void __libc_signal_thread_exit_begin(void) __hidden;
void __libc_signal_thread_exit(void) __hidden;

/* Called by the system thread when a _NOTIFICATION_CODE_SIGNAL notification is
 * received. Updates pending, runs the handler asynchronously from the system
 * thread if the signal is unblocked.
 */
void __libc_signal_notification_recv(int signo, pid_t sender) __hidden;

/* Called by the system thread with the signals roottask kept for want of room
 * on the system channel (signal n at bit n, one sender for all), which it takes
 * on the kept-signal notice; each is received as by the call above.
 */
void __libc_signal_kept(uint64_t sigs, pid_t sender) __hidden;

/* Synchronous in-thread dispatch. Used by kill() of the caller and
 * pthread_kill() of another thread: runs the registered handler from the
 * calling thread, under the standard POSIX semantics (block sig during the
 * handler unless SA_NODEFER).
 */
int __libc_signal_raise(int signo) __hidden;

/* raise() and pthread_kill() of the caller: as __libc_signal_raise, and the
 * signal's handler runs before it returns also on a thread on its way out of
 * pthread_exit.
 */
int __libc_signal_raise_own(int signo) __hidden;

/* abort()'s first SIGABRT: as __libc_signal_raise_own, delivered when the
 * caller's own mask lets it through, even if another thread's scope (a handler
 * run, a pselect wait) blocks it.
 */
int __libc_signal_raise_abort(void) __hidden;

/* Real implementations the public sig* shims delegate to. They take the
 * libc-private signal lock for the duration.
 */
int __libc_sigaction(int signo,
                     const struct sigaction *act,
                     struct sigaction *oact) __hidden;
int __libc_sigprocmask(int how, const sigset_t *set, sigset_t *oset) __hidden;
int __libc_signal_pause(void) __hidden;

/* Interruptible-wait registry. A blocking libc wrapper (read, write, nanosleep,
 * sem_wait, ...) brackets its kernel call with
 * __libc_wait_enter()/__libc_wait_exit() on a libc_waiter_t that lives on its
 * own stack. While registered, the thread can be broken out of the call with
 * EINTR when a signal with a handler installed without SA_RESTART is delivered
 * (one waiter per signal: the lowest-tid registered thread). A call that is
 * never restarted (poll, select without a mask, and the sleeps) enters with
 * __libc_wait_enter_any instead, and any caught signal ends it, SA_RESTART or
 * not. When no such handler exists the bracket is a single atomic load.
 *
 * A wrapper that arms a kernel timeout for its call registers first: the
 * registration can block on the signal-state lock, and the kernel ends an armed
 * timeout on the wake from any blocking, that one included, so the call would
 * then wait with no deadline.
 */
typedef struct libc_waiter {
    struct libc_waiter *next;
    int tid;      /* 1-based pthread_t; 0 = not registered */
    unsigned seq; /* identity across a re-registration at the same address */
    int hit;      /* chosen by a delivery; do not choose it again */
    int any;      /* SA_RESTART does not spare it */
    int deferred; /* between blocks: a delivery records, does not interrupt */
} libc_waiter_t;

void __libc_wait_enter(libc_waiter_t *w) __hidden;
void __libc_wait_enter_any(libc_waiter_t *w) __hidden;
void __libc_wait_exit(libc_waiter_t *w) __hidden;

/* A call that blocks more than once, with work between the blocks that must not
 * take an interrupt (poll: its arm and collect are sends to the servers),
 * registers once for the whole call with __libc_wait_enter_deferred, as
 * __libc_wait_enter_any but deferred. A delivery that chooses a deferred waiter
 * (one only when no blocked waiter is eligible) only marks it hit. Before each
 * block the call takes __libc_wait_block: nonzero means a signal was caught
 * since the call began, and the call fails with EINTR; otherwise the waiter is
 * interruptible until __libc_wait_defer, which the call takes once the block
 * returns. Like registering, both take the signal-state lock: a kernel timeout
 * for the block is armed after __libc_wait_block and disarmed after
 * __libc_wait_defer. __libc_wait_exit_hit then says whether the waiter was
 * caught, so a call that ends otherwise (a timeout) can report the signal
 * instead, and __libc_wait_caught says so for a call that goes round again
 * without blocking. A call that found no handler installed registers at its
 * next __libc_wait_block: a signal the new handler catches before then does not
 * end it, as for any call already under way.
 */
void __libc_wait_enter_deferred(libc_waiter_t *w) __hidden;
int __libc_wait_block(libc_waiter_t *w) __hidden;
int __libc_wait_caught(libc_waiter_t *w) __hidden;
int __libc_wait_exit_hit(libc_waiter_t *w) __hidden;
void __libc_wait_defer(libc_waiter_t *w) __hidden;

/* A nanosleep-style timed sleep, registered with __libc_wait_enter_any: a sleep
 * is never restarted, so any caught signal ends it.
 *
 * Returns EOK or a positive errno (see nanosleep.c).
 */
int __libc_sleep(clockid_t clock_id,
                 int flags,
                 uint64_t ns,
                 uint64_t *remaining) __hidden;

/* Unlink every registration of this thread. A cancelled or exiting thread
 * leaves its wrapped call without returning through it, so its on-stack record
 * would otherwise dangle in the list. Called from pthread_exit().
 */
void __libc_wait_purge(int tid) __hidden;

#define __LIBC_PSELECT_WAKE_CODE 1

/* Negative, so that no other process can send it (only the channel's own may),
 * and none of the kernel's _NOTIFICATION_CODE_* values.
 */
#define __LIBC_SYS_WAKE_CODE (-64)

/* What one part of the signal mask (the base, or a scope) asked of each signal,
 * bit n-1 for signal n: blocked or not (val), of the signals it named (edited),
 * and when it last named each (seq, in the order of the edits of that signal by
 * every part, each signal with a count of its own; a scope's is read only for
 * one it named, so a handler's run need not clear it, the base's, cleared at
 * start, for any). The mask in force takes each signal from the part that named
 * it last, and then adds what an open jump's hold blocks (signal-state.c,
 * mask_of).
 */
typedef struct libc_mask_edits {
    sigset_t val;
    sigset_t edited;
    uint16_t seq[MAXSIG];
} libc_mask_edits_t;

/* A scope of the signal mask: a pselect's wait or a handler's run, on the
 * thread that owns it. The process keeps one mask, so each scope keeps only its
 * own edits of it, and the mask in force is worked out from the base's and
 * those of the scopes open (signal-state.c, mask_compute): a scope may end
 * before one opened after it, on another thread, taking away only its own
 * edits, not one made later by another thread. The record lives on its owner's
 * stack while it is open.
 */
typedef struct libc_mask_scope {
    struct libc_mask_scope *next;
    pthread_t owner;
    enum {
        LIBC_SCOPE_HANDLER, /* a handler's run */
        LIBC_SCOPE_PSELECT, /* a pselect's wait */
        LIBC_SCOPE_HOLD,    /* a jump's: held only; its edits count for no
                             * mask
                             */
    } kind;
    libc_mask_edits_t edits; /* a pselect's mask, named whole as it opens; a
                              * handler's mask, and what its sigprocmask names;
                              * what a cancel or a jump carries on to it; a
                              * hold's: what its jump carries on
                              */
} libc_mask_scope_t;

int __libc_signal_pselect_begin(const sigset_t *set,
                                int coid,
                                libc_mask_scope_t *scope,
                                unsigned *seq) __hidden;
int __libc_signal_pselect_end(int coid,
                              libc_mask_scope_t *scope,
                              unsigned seq) __hidden;

/* The end of a pselect's wait whose thread is leaving it (cancelled, or jumped
 * past it): as __libc_signal_pselect_end, but nothing is reported to the wait,
 * a scope that is not open is ignored, and what its end lets through is
 * delivered as after any scope its thread left (signal-state.c,
 * scope_left_drain).
 */
void __libc_signal_pselect_drop(int coid, libc_mask_scope_t *scope) __hidden;

/* The calling thread's own mask: the base and its own scopes (what sigsetjmp
 * saves), not another thread's pselect or handler.
 */
void __libc_signal_own_mask(sigset_t *set) __hidden;


/* A jump of the calling thread to the frame whose stack pointer is sp: drop the
 * cancellation cleanups of the frames below it from the list, so none is left
 * on a dead frame, running, innermost first, only those that give back a
 * handler's mask or a pselect's or select's wait, as a cancel there would (a
 * jump out of pthread_cleanup_push's scope runs none of the caller's, as
 * before; POSIX leaves it undefined); then the thread's mask is set to saved, a
 * mask sigsetjmp saved, if not NULL, else the last edits of the frames left are
 * kept, each in its place in the order, so that an edit made after one of them
 * wins over it. While the frames are left, the thread's own mask at the jump
 * and saved stay blocked.
 */
void __libc_signal_jump(const void *sp, const sigset_t *saved) __hidden;

/* pselect's cleanup (poll.c) and select's (select.c), which a jump past the
 * wait runs.
 */
void __libc_poll_psel_cancel(void *arg) __hidden;
void __libc_select_cancel(void *pfds) __hidden;

#endif /* _RTMUX_LIBC_SIGNAL_STATE_H */
