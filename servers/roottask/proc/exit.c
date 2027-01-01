/*
 * exit.c — handle _PROC_EXIT message from a dying process.
 *
 * Called by the proc service dispatch loop when a process sends _PROC_EXIT
 * (from _exit()). The pool thread performs all cleanup directly — no terminator
 * thread is created in the dying process.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <stdatomic.h>
#include <sys/rtmux-core.h>
#include <stdbool.h>
#include <stdlib.h>
#include "externs.h"
#include <sys/procmsg.h>
#include <private/root-proc-info.h>
#include "private.h"
#include "root-process.h"
#include "as.h"
#include "root-mutex.h"

/* Mark pid to be reaped unwaited if its parent ignores SIGCHLD or set
 * SA_NOCLDWAIT (POSIX: no zombie, and a wait blocks until the last such child
 * is gone, then fails with ECHILD). Under root_proc_lock(pid), before the exit
 * status becomes visible to a wait, so that no wait collects it. Its callers
 * call it once, as the exit begins: a parent that changes its disposition
 * meanwhile gets either outcome, but not both.
 */
static void exit_mark_unwaited(pid_t pid)
{
    root_process_t *tmp = root_proc(pid);
    pid_t ppid = tmp->parent_pid;
    root_process_t *parent;

    if (ppid <= 0)
        return;
    parent = root_proc(ppid);
    if (parent && __atomic_load_n(&parent->pid, __ATOMIC_RELAXED) == ppid &&
        (__atomic_load_n(&parent->chld_hold, __ATOMIC_RELAXED) &
         (_JOBCTL_CHLD_IGN | _JOBCTL_CHLD_NOCLDWAIT)))
        __atomic_store_n(&tmp->reap_unwaited, true, __ATOMIC_RELEASE);
}

/* proc_exit_begin_locked — start the exit of process pid, once.
 *
 * Records the status wait() will report, marks the process terminating and
 * steers every one of its threads to self-reap; the last thread out raises the
 * notification on which proc_terminate frees the process's resources. The
 * status goes into root_process_t.siginfo because kext_proc_exit_mark ignores
 * the value it is given and proc_terminate would otherwise report 0. It needs
 * nothing from the process itself, so it serves a process that asked to exit
 * (proc_exit), one roottask ends without asking it (SIGKILL, signal.c), one
 * whose exec failed, and exec's loader shell. The first caller decides the
 * status: a process already on its way out is left as it is, so an _exit that
 * was queued behind a SIGKILL, or the reverse, cannot change what wait()
 * reports. Called with root_proc_lock(pid) held.
 *
 * Only the marking happens here. Destroying the threads can take a while: a
 * pass is made again for as long as a thread is held by a message transfer or
 * is on its way into a stop. That is proc_exit_finish's job, which the caller
 * runs after it has dropped the lock, so that other requests about the process
 * are not kept waiting meanwhile. Parameters:
 *   pid       : the process
 *   status    : the exit code, or the signal number when by_signal
 *   by_signal : nonzero if the process is ended by a signal
 * Return value: 1 if this call started the exit, and the caller must run
 * proc_exit_finish(pid); 0 if the exit had started already.
 */
int proc_exit_begin_locked(pid_t pid, int status, int by_signal)
{
    root_process_t *tmp = root_proc(pid);

    if (tmp->exit_begun)
        return 0;
    exit_mark_unwaited(pid);
    /* Also read without the lock, as a hint (pq_zero). */
    __atomic_store_n(&tmp->exit_begun, 1, __ATOMIC_RELAXED);
    root_proc_record_lock();
    tmp->siginfo.si_signo = SIGCHLD;
    tmp->siginfo.si_code = by_signal ? CLD_KILLED : CLD_EXITED;
    tmp->siginfo.si_status = status;
    tmp->siginfo.si_pid = pid;
    root_proc_record_unlock();
    (void) ProcessExitMark(pid, status);
    return 1;
}

/* The slowest proc_exit_finish so far, how many took over 100 ms, and the
 * proc_terminate runs that found the process's cleanup claimed by another, for
 * /sys/kstats (exit.reap_max_ns, exit.reap_over_100ms, exit.terminate_repeats).
 */
static _Atomic uint64_t exit_reap_max_ns;
static _Atomic uint64_t exit_reap_over_100ms;
static _Atomic uint64_t exit_terminate_repeats;

/* A pass count at which a slow exit is first reported, with its threads. */
#define EXIT_PASSES_REPORTED 100

/* The passes proc_exit_finish makes before it leaves the exit to the retry
 * timer: about 10 s at one pass a millisecond.
 */
#define EXIT_PASSES_MAX 10000

/* How often an exit left to the retry timer gets another pass. */
#define EXIT_RETRY_NS 100000000ULL

/* The most threads one report of a slow exit lists: the threads still there
 * after 100 passes are those held up, which are few, and the bound keeps a
 * process with many threads from flooding the log ring.
 */
#define EXIT_REPORT_LINES 64

/* An exit left to the retry timer. */
struct exit_retry {
    struct exit_retry *next;
    pid_t pid;
};

/* The exits left to the retry timer, and whether the timer runs: once armed it
 * fires every EXIT_RETRY_NS until the list is empty. Both are under
 * exit_retry_mutex, which is never taken with a process lock held (the timer's
 * passes take process locks under it). exit_retry_timer is -1 without a timer.
 */
static pthread_mutex_t exit_retry_mutex = PTHREAD_MUTEX_INITIALIZER;
static struct exit_retry *exit_retry_list;
static bool exit_retry_running;
static int exit_retry_timer = -1;

void proc_exit_reap_stats(uint64_t *max_ns,
                          uint64_t *over_100ms,
                          uint64_t *terminate_repeats)
{
    *max_ns = atomic_load(&exit_reap_max_ns);
    *over_100ms = atomic_load(&exit_reap_over_100ms);
    *terminate_repeats = atomic_load(&exit_terminate_repeats);
}

static void exit_reap_account(uint64_t ns)
{
    uint64_t max = atomic_load(&exit_reap_max_ns);

    while (ns > max &&
           !atomic_compare_exchange_weak(&exit_reap_max_ns, &max, ns))
        ;
    if (ns > 100000000u)
        atomic_fetch_add(&exit_reap_over_100ms, 1);
}

/* Log the threads of process pid that its exit has not destroyed yet: tid,
 * state, last kernel call, flags, and what each waits on (the object of a
 * message or other kernel wait, the sync object of a mutex, condvar or
 * semaphore wait). Called with root_proc_lock(pid) held, which keeps prp.
 * Parameters:
 *   pid : the process
 *   prp : its kernel process, from root_proc_lock
 */
static void exit_report_threads(pid_t pid, process_t *prp)
{
    struct kcall_args_exit_thread_info info = {.prp = prp};
    unsigned n;

    for (n = 0; n < EXIT_REPORT_LINES && process_exit_thread_info(&info) == EOK;
         n++, info.index++)
        root_warn(
            "exit: pid %d: tid %u state %u syscall %d flags 0x%x "
            "iflags 0x%x blocked_on 0x%llx sync 0x%llx\n",
            (int) pid, info.tid, info.state, info.syscall, info.flags,
            info.internal_flags, (unsigned long long) info.blocked_on,
            (unsigned long long) info.sync_key);
    if (n == EXIT_REPORT_LINES && process_exit_thread_info(&info) == EOK)
        root_warn("exit: pid %d: more threads from slot %u\n", (int) pid,
                  info.index);
}

/* Leave the exit of process pid to the retry timer, starting the timer if it is
 * not running. Called without the process lock.
 *
 * Return value: 0, or -1 when the exit could not be left to it (no memory, or
 * the timer would not start); the caller then goes on passing itself.
 */
static int exit_retry_add(pid_t pid)
{
    struct _itimer value = {.nsec = EXIT_RETRY_NS,
                            .interval_nsec = EXIT_RETRY_NS};
    struct exit_retry *er = malloc(sizeof *er);
    int rc = 0;

    if (!er)
        return -1;
    er->pid = pid;
    pthread_mutex_lock(&exit_retry_mutex);
    if (!exit_retry_running) {
        if (__timer_settime((timer_t) exit_retry_timer, 0, &value, NULL) == 0) {
            exit_retry_running = true;
        } else {
            root_warn("exit: cannot start the retry timer (%d)\n", errno);
            rc = -1;
        }
    }
    if (rc == 0) {
        er->next = exit_retry_list;
        exit_retry_list = er;
    }
    pthread_mutex_unlock(&exit_retry_mutex);
    if (rc)
        free(er);
    return rc;
}

/* proc_exit_retry — the retry timer's notification: one destroy pass for each
 * exit proc_exit_finish left to it. An exit whose threads are gone, or whose
 * process is (a pid names one process: a slot reused under a new generation
 * fails the lock), leaves the list; the timer stops once it is empty.
 */
static int proc_exit_retry(message_context_t *ctp,
                           int code,
                           unsigned flags,
                           void *handle)
{
    static const struct _itimer off;
    struct exit_retry **pp, *er;

    (void) ctp;
    (void) code;
    (void) flags;
    (void) handle;
    pthread_mutex_lock(&exit_retry_mutex);
    for (pp = &exit_retry_list; (er = *pp);) {
        process_t *prp = root_proc_lock(er->pid);
        int rc = prp ? process_threads_destroy(prp) : ESRCH;

        if (prp)
            root_proc_unlock(er->pid);
        if (rc == EAGAIN) {
            pp = &er->next;
            continue;
        }
        if (prp && rc == EOK)
            root_warn("exit: pid %d: threads destroyed on a retry\n",
                      (int) er->pid);
        else if (prp)
            root_warn("exit: pid %d: retry pass failed (%d), given up\n",
                      (int) er->pid, rc);
        *pp = er->next;
        free(er);
    }
    if (!exit_retry_list && exit_retry_running &&
        __timer_settime((timer_t) exit_retry_timer, 0, &off, NULL) == 0)
        exit_retry_running = false;
    pthread_mutex_unlock(&exit_retry_mutex);
    return 0;
}

/* proc_exit_init — set up the retry timer of proc_exit_finish. Without it, an
 * exit is never left to the timer: proc_exit_finish passes until it is done.
 */
void proc_exit_init(void)
{
    struct sigevent event;
    int code = notification_attach(dpp, MSG_FLAG_ALLOC_NOTIFICATION, 0,
                                   proc_exit_retry, NULL);

    SIGEV_NOTIFICATION_INIT(&event, ROOTTASK_COID, -1, code, 0);
    if (code == -1 ||
        (exit_retry_timer = __timer_create(CLOCK_MONOTONIC, &event)) == -1)
        root_warn("exit: no retry timer (%d): slow exits are not bounded\n",
                  errno);
}

#ifdef CONFIG_DEBUG_INJECT
/* A gate left shut opens after this long. */
#define PROC_GATE_MS 5000

/* PGRP_DEBUG_EXIT_MARK_GATE: proc_terminate stops at gates before (1) and after
 * (2) the exit mark it makes.
 */
struct proc_gate proc_exit_mark_gate = {.gates = 2};

/* arg > 0 arms that pid with every gate shut, -n opens gate n (up to g->gates),
 * 0 disarms (every gate opens).
 */
int proc_gate_arm(struct proc_gate *g, int arg)
{
    if (arg < -g->gates)
        return EINVAL;
    if (arg < 0) {
        atomic_store(&g->open, -arg);
        return EOK;
    }
    atomic_store(&g->reached, 0);
    atomic_store(&g->open, 0);
    atomic_store(&g->timed_out, false);
    atomic_store(&g->pid, arg);
    return EOK;
}

/* EOK once the armed pid reached gate stage, EBUSY until then; stage 0 asks
 * whether every gate held until it was opened (ETIMEDOUT if one gave up). A
 * stage the gate does not have is EINVAL.
 */
int proc_gate_stage(struct proc_gate *g, int stage)
{
    if (stage < 0 || stage > g->gates)
        return EINVAL;
    if (stage == 0)
        return atomic_load(&g->timed_out) ? ETIMEDOUT : EOK;
    return atomic_load(&g->reached) >= stage ? EOK : EBUSY;
}

/* Hold pid at gate n until it is opened or the gate disarmed. */
void proc_gate_hold(struct proc_gate *g, pid_t pid, int n)
{
    static const struct timespec ts = {.tv_sec = 0, .tv_nsec = 1000000};
    int reached;

    if (atomic_load(&g->pid) != pid)
        return;

    /* Not back below a stage marked since (proc_gate_mark). */
    reached = atomic_load(&g->reached);
    while (reached < n &&
           !atomic_compare_exchange_weak(&g->reached, &reached, n))
        ;
    for (int ms = 0; atomic_load(&g->pid) == pid && atomic_load(&g->open) < n;
         ms++) {
        if (ms == PROC_GATE_MS) {
            atomic_store(&g->timed_out, true);
            return;
        }
        (void) nanosleep(&ts, NULL);
    }
}

/* pid came to stage n (after n - 1) while held at gate n - 1. */
void proc_gate_mark(struct proc_gate *g, pid_t pid, int n)
{
    int before = n - 1;

    if (atomic_load(&g->pid) == pid)
        (void) atomic_compare_exchange_strong(&g->reached, &before, n);
}

/* Gate 1 of pid's first request since g was armed (the one that finds no gate
 * reached), held there; true if this was it.
 */
bool proc_gate_first(struct proc_gate *g, pid_t pid)
{
    int none = 0;

    if (atomic_load(&g->pid) != pid ||
        !atomic_compare_exchange_strong(&g->reached, &none, 1))
        return false;
    proc_gate_hold(g, pid, 1);
    return true;
}

/* No lock is held. */
#define exit_mark_gate(pid, n) proc_gate_hold(&proc_exit_mark_gate, pid, n)
#else
#define exit_mark_gate(pid, n) ((void) 0)
#endif

#ifdef CONFIG_DEBUG_INJECT
/* PGRP_DEBUG_EXIT_REAP: the armed pid, how far its exit and its destroy have
 * come, and the pid of the last pass that held the lock, negated if the kernel
 * lost the process meanwhile.
 */
enum { REAP_IDLE, REAP_DESTROYING, REAP_LOCKED };
#define REAP_MEET_MS 2000
#define REAP_HOLD_MS 100

static _Atomic pid_t reap_armed;
static _Atomic pid_t reap_result;
static _Atomic int reap_stage;

int proc_exit_reap_arm(pid_t pid)
{
    pid_t result = atomic_load(&reap_result);

    if (pid == INT32_MIN)
        return EINVAL;
    if (pid < 0)
        return result == -pid ? EOK : result == pid ? ESRCH : EBUSY;
    /* Not on the disarm: its result can still be asked for. */
    if (pid)
        atomic_store(&reap_result, 0);
    atomic_store(&reap_stage, REAP_IDLE);
    atomic_store(&reap_armed, pid);
    return EOK;
}

static bool reap_wait(int stage)
{
    static const struct timespec ts = {.tv_sec = 0, .tv_nsec = 1000000};

    for (int ms = 0; ms < REAP_MEET_MS; ms++) {
        if (atomic_load(&reap_stage) == stage)
            return true;
        (void) nanosleep(&ts, NULL);
    }
    return false;
}

/* The destroy of pid is about to start: let the armed pass take the lock. */
void proc_exit_reap_meet(pid_t pid)
{
    if (atomic_load(&reap_armed) != pid)
        return;
    atomic_store(&reap_stage, REAP_DESTROYING);
    (void) reap_wait(REAP_LOCKED);
}

/* The armed exit's extra pass, which only looks whether the lock keeps the
 * process: a real one would go through the freed process.
 */
static void exit_reap_pass(pid_t pid)
{
    static const struct timespec hold = {.tv_nsec = REAP_HOLD_MS * 1000000L};
    root_proc_info_t info;

    if (atomic_load(&reap_armed) != pid)
        return;
    if (reap_wait(REAP_DESTROYING)) {
        if (root_proc_lock(pid)) {
            atomic_store(&reap_stage, REAP_LOCKED);
            (void) nanosleep(&hold, NULL);
            atomic_store(&reap_result,
                         process_query_info(pid, &info) == EOK ? pid : -pid);
            root_proc_unlock(pid);
        } else {
            atomic_store(&reap_result, -pid);
        }
    }
    atomic_store(&reap_armed, 0);
}
#else
#define exit_reap_pass(pid) ((void) 0)
#endif

/* proc_exit_finish — destroy the threads of a process whose exit
 * proc_exit_begin_locked started, without holding its lock.
 *
 * Each pass takes the process lock, which keeps the kernel's process alive for
 * the call, and drops it before the 1 ms pause that a pass asking to be made
 * again is followed by. The passes end when every thread is gone or the process
 * is: nothing outside the process holds a thread up for longer than one message
 * transfer. An exit still at it after EXIT_PASSES_REPORTED passes is reported
 * with the threads it has left, and again every 1000. After EXIT_PASSES_MAX
 * passes the threads are reported once more and the exit is left to the retry
 * timer, which makes a pass every EXIT_RETRY_NS until they are gone, so that a
 * thread that never dies does not keep this roottask thread, and the request it
 * serves, for ever. The callers (an _exit, a SIGKILL, a /proc kill, a failed
 * exec, a retired loader shell, a kill kept while loading or before the system
 * channel) only start the exit and reply: none uses the process after this
 * returns, so one left to the timer is a process that is still ending, as it is
 * while this runs. The time each call takes goes to /sys/kstats. Parameters:
 *   pid : the process
 */
void proc_exit_finish(pid_t pid)
{
    static const struct timespec ts = {.tv_sec = 0, .tv_nsec = 1000000};
    uint64_t t0 = root_now_ns();
    unsigned tries;

    for (tries = 1;; tries++) {
        process_t *prp = root_proc_lock(pid);
        int rc;

        if (!prp)
            break;
        rc = process_threads_destroy(prp);
        if (rc == EAGAIN &&
            (tries == EXIT_PASSES_REPORTED || tries % 1000 == 0)) {
            root_warn(
                "exit: pid %d: threads still being destroyed after %u "
                "passes\n",
                (int) pid, tries);

            /* Also at each hand-off to the timer, which may take more than one
             * attempt.
             */
            if (tries == EXIT_PASSES_REPORTED || tries >= EXIT_PASSES_MAX)
                exit_report_threads(pid, prp);
        }
        root_proc_unlock(pid);
        if (rc != EAGAIN)
            break;

        /* Without a timer, or should it not start, the passes go on, and the
         * hand-off is tried again with each report rather than each pass, so
         * that a timer that will not start does not log, nor allocate, once a
         * millisecond.
         */
        if (tries >= EXIT_PASSES_MAX && tries % 1000 == 0 &&
            exit_retry_timer != -1 && exit_retry_add(pid) == 0) {
            root_warn("exit: pid %d: left to the retry timer after %u passes\n",
                      (int) pid, tries);
            break;
        }
        (void) nanosleep(&ts, NULL);
    }
    exit_reap_account(root_now_ns() - t0);
    exit_reap_pass(pid);
}

/* proc_exit — handle a _PROC_EXIT message from a dying process.
 *
 * Runs the full teardown sequence directly on the pool thread: mark
 * terminating, destroy threads / events / channels / timers / FDs, release conf
 * vars and resources, unmap memory and shut down the address space, detach
 * namespace nodes, then wake a matching waitpid. Reaps the process if a waiter
 * collected it, else leaves a minimal zombie.
 *
 * Parameters:
 *   ctp : I/O service context (ctp->info.pid = dying process)
 *   msg : the exit message (carries the exit status)
 * Return value: IOSERV_NOREPLY.
 */
int proc_exit(ioserv_context_t *ctp, union proc_msg_union *msg)
{
    struct _proc_exit *ep = (struct _proc_exit *) (void *) &msg->type;
    pid_t pid = ctp->info.pid;
    process_t *prp;
    int started;

    if (ep->by_signal > 1 ||
        (ep->by_signal && (ep->status < 1 || ep->status > MAXSIG)))
        return EINVAL;

    prp = root_proc_lock(pid);
    if (!prp) {
        root_log("proc_exit: pid %d not found\n", pid);
        (void) __msg_error_own(ctp->rcvid, ESRCH);
        return IOSERV_NOREPLY;
    }

    root_trace("proc_exit: pid=%d status=%d\n", pid, ep->status);

    /* rc12 — unified teardown. proc_exit no longer frees ANY resources here. It
     * records the exit status, marks the process terminating, and steers every
     * thread to self-reap. The LAST thread out fires the proc_threads_destroyed
     * notification, and the single resource-cleanup path in proc_terminate then
     * frees events / channels / timers / FDs / conf / hwres / memory / soul and
     * notifies the parent.
     *
     * This deletes the second, duplicated copy of that whole sequence
     * (proc_terminate path-2 was identical) AND the race it caused: the old
     * in-line cleanup freed channels and the address space while threads were
     * still reaping, papered over by the IPI_TLB_SAFE spin-drain in
     * process_shutdown. Now resources are freed strictly after every thread is
     * gone — by causality, not hopeful sequencing.
     */
    started = proc_exit_begin_locked(pid, ep->status, ep->by_signal);

    root_proc_unlock(pid);
    if (started)
        proc_exit_finish(pid);
    return IOSERV_NOREPLY;
}

#ifdef CONFIG_DEBUG_INJECT
/* The pid whose exit next skips its whole-range unmap, as one that failed
 * would, or 0 (_PROC_JOBCTL_DEBUG, PGRP_DEBUG_EXIT_UNMAP).
 */
static _Atomic pid_t exit_unmap_fail_pid;
static _Atomic pid_t exit_unmap_taken_pid; /* the last exit that took it */

/* Arm pid (0 disarms), or with -pid ask whether the exit of pid took the arm:
 * EOK if it did, EBUSY if not.
 */
int proc_exit_unmap_fail_arm(pid_t pid)
{
    if (pid == INT32_MIN)
        return EINVAL;
    if (pid < 0)
        return atomic_load(&exit_unmap_taken_pid) == -pid ? EOK : EBUSY;
    atomic_store(&exit_unmap_fail_pid, pid);
    return EOK;
}

static bool exit_unmap_fails(pid_t pid)
{
    pid_t armed = pid;

    if (pid <= 0 ||
        !atomic_compare_exchange_strong(&exit_unmap_fail_pid, &armed, 0))
        return false;
    atomic_store(&exit_unmap_taken_pid, pid);
    return true;
}
#else
#define exit_unmap_fails(pid) false
#endif

/* proc_terminate_reap — reap a process whose cleanup is done, or leave it a
 * zombie for its parent's wait.
 *
 * waited: the cleanup answered one of the parent's waiters; a run for a later
 * notice passes false. Two runs may both reap: the second destroy fails on the
 * dead pid, which proc_terminate's path 1 and process_destroy_call tolerate.
 * Parameters:
 *   pid  : the process
 *   waited : a waiter was answered with its exit status
 */
static void proc_terminate_reap(pid_t pid, bool waited)
{
    /* A child detached NOZOMBIE (rtmux_detach, SPAWN_NOZOMBIE; a child that
     * dies while loading still carries the flag from creation) is never waited
     * for, so marking it ZOMBIE below would pin it until its parent exits.
     * Normal children had the flag cleared at spawn completion.
     */
    root_proc_info_t qinfo;

    /* So is one whose parent ignored SIGCHLD or set SA_NOCLDWAIT. */
    waited = waited ||
             __atomic_load_n(&root_proc(pid)->reap_unwaited, __ATOMIC_ACQUIRE);
    if (!waited && process_query_info(pid, &qinfo) == EOK &&
        (qinfo.flags & RTMUX_FLG_PROC_NOZOMBIE))
        waited = true;

    if (waited) {
        process_destroy_call(pid);
    } else {
        /* No waiter was queued, so the parent either has not called waitpid()
         * yet (it will find the ZOMBIE flag and ask for the reap), or it
         * already did while the cleanup above ran: ProcessExitMark made the
         * exit status visible at the start of the cleanup, and a waitpid() in
         * that window is answered, WAITINFO becomes WAITDONE, and
         * kext_proc_wait_finalize sends no PROC_CODE_TERM because the process
         * is not a zombie yet. Nobody will ask again (WAITDONE hides the child
         * from every later wait), so reap it here. Order matters: set ZOMBIE
         * FIRST, then test WAITDONE. A waiter finalizing before ZOMBIE is set
         * leaves WAITDONE, which the test sees; one finalizing after sees
         * ZOMBIE and sends the notification itself. Both at once only means a
         * second destroy, which fails on the dead pid (proc_terminate path 1
         * and process_destroy_call both tolerate that).
         */
        (void) ProcessFlagsOp(pid, RTMUX_FLG_PROC_ZOMBIE, 0);

        /* A parent destroyed after the check above handed the child to roottask
         * before it was a zombie, so no reap was requested. Roottask never
         * waits for a child, so a zombie it adopted would stay for ever: look
         * again now that ZOMBIE is set and reap it here. The kernel clears
         * ZOMBIE when it takes the reap on itself, so a cleared flag means that
         * is under way and must not be repeated.
         */
        if (process_query_info(pid, &qinfo) == EOK &&
            ((qinfo.flags & RTMUX_FLG_PROC_WAITDONE) ||
             (qinfo.parent_pid == ROOTTASK_PID &&
              (qinfo.flags & RTMUX_FLG_PROC_ZOMBIE)))) {
            process_destroy_call(pid);
        }
    }
}

/* proc_terminate — PROC_CODE_TERM notification handler: checks the sender and
 * runs proc_terminate_pid for the pid the notice names.
 */
int proc_terminate(message_context_t *ctp,
                   int code,
                   unsigned flags,
                   void *handle)
{
    /* Accept PROC_CODE_TERM from two trusted sources:
     *   - roottask's own self-notification (proc_wait / spawn / fork retry)
     *     arrives on proc_service_scoid;
     *   - the kernel's last-thread proc_threads_destroyed notification
     *     (sigevent_notification_roottask) arrives on the system side channel
     *     ROOTTASK_COID.
     * A forged notification from an ordinary client carries neither scoid (its
     * connection's server scoid is an ordinary, non-side-channel id), so the
     * teardown trigger stays unspoofable.
     */
    if (ctp->msg->notification.scoid != proc_service_scoid &&
        ctp->msg->notification.scoid != (int) ROOTTASK_COID)
        return 0;

    proc_terminate_pid(ctp->msg->notification.value.sival_int);
    return 0;
}

/* proc_terminate_pid — what a PROC_CODE_TERM notice for pid runs. A caller that
 * cannot post the notice runs it directly instead.
 *
 * Two entry paths:
 *   1. Zombie reap: parent's waitpid() collected the exit status
 *      (ZOMBIE flag set by proc_exit).  Just call process_destroy_call.
 *   2. Abnormal death: proc_threads_destroyed fired because the
 *      last thread died without going through _exit() / proc_exit
 *      (e.g. ldso failure → DESTROYALL).  Do resource cleanup here
 *      (channels, timers, FDs, memory) then notify the parent.
 */
void proc_terminate_pid(pid_t pid)
{
    process_t *prp;
    session_t *leads;
    pid_t parent_pid = 0;
    bool begun, unwaited;
    int woke = 0;

    if (!(prp = root_proc_lock(pid)))
        return;

    {
        root_proc_info_t qinfo_term;
        if (process_query_info(pid, &qinfo_term) != EOK) {
            root_proc_unlock(pid);
            return;
        }

        if (qinfo_term.flags & RTMUX_FLG_PROC_ZOMBIE) {
            /* Path 1: already cleaned up by proc_exit, just reap */
            root_proc_unlock(pid);
            process_destroy_call(pid);
            root_trace("proc_terminate: pid=%d reaped\n", pid);
            return;
        }

        if (qinfo_term.num_total_threads != 0) {
            /* A thread is alive or still being reaped: the notice sent when the
             * last one is gone runs the cleanup.
             */
            root_proc_unlock(pid);
            return;
        }

        /* Path 2 (rc12): the SOLE resource-cleanup path for both normal exit
         * and abnormal death. All threads are gone (checked above); do the full
         * cleanup. TERMING is EXPECTED here now — normal exit sets it in
         * proc_exit and then only steers threads to self-reap; the last thread
         * out delivered this notification.
         *
         * Skip ONLY a process that is purely mid-load and NOT dying: a
         * genuinely-loading process hasn't reaped its threads, so it would not
         * even reach here (no last-thread notification) — but guard anyway. A
         * process that died DURING load (LOADING set together with
         * TERMING/DESTROYALL) MUST be cleaned up here: its threads are gone
         * (ntot==0), and proc_terminate is now the only path that will do it
         * (the old synchronous proc_exit used to, ignoring LOADING). Cleanup
         * below also runs loader_exit, which replies to the deferred process
         * startup request.
         */
        if ((qinfo_term.flags & RTMUX_FLG_PROC_LOADING) &&
            !(qinfo_term.flags &
              (RTMUX_FLG_PROC_TERMING | RTMUX_FLG_PROC_DESTROYALL))) {
            root_proc_unlock(pid);
            return;
        }
    }

    /* A second notice for a process whose cleanup another run has begun: the
     * reap notice kext_process_destroy posts for a NOZOMBIE or zombie child
     * when its parent is destroyed (it clears ZOMBIE first, so path 1 above
     * misses it), after the child's own last-thread notice. Running the cleanup
     * twice freed a failed load's loader context twice (loader_exit). While the
     * first run is under way, its end reaps the process; once it is done, this
     * notice is what asks for the reap, so it reaps.
     */
    {
        enum root_cleanup st = root_proc(pid)->cleanup;

        if (st != ROOT_CLEANUP_NONE) {
            root_proc_unlock(pid);
            atomic_fetch_add_explicit(&exit_terminate_repeats, 1,
                                      memory_order_relaxed);
            if (st == ROOT_CLEANUP_DONE)
                proc_terminate_reap(pid, false);
            return;
        }
        __atomic_store_n(&root_proc(pid)->cleanup, ROOT_CLEANUP_RUNNING,
                         __ATOMIC_RELAXED);
    }

    root_trace("proc_terminate: pid=%d abnormal cleanup\n", pid);

    /* An exit the kernel began (a fault, DESTROYALL) is marked here too, before
     * the unmap below waits for the address-space lock: a MAP still zeroing
     * pages for the process then stops (pq_zero) instead of holding it. An exit
     * that _exit began has published its status already, and decided there
     * whether a wait may collect it: that stands.
     */
    begun = root_proc(pid)->exit_begun;
    __atomic_store_n(&root_proc(pid)->exit_begun, 1, __ATOMIC_RELAXED);

    /* Stamp prp's kernel-side flags + siginfo (which now lives in
     * root_process_t). Use ProcessExitMark for the kernel half and write
     * root_proc(pid)->siginfo directly here.
     */
    {
        root_process_t *tmp = root_proc(pid);
        root_proc_info_t fault_info;
        bool fault;

        /* A stop or continue nobody collected is not how the process died. With
         * no record left, the kernel's fault is read out of the record's lock
         * (a kernel call).
         */
        root_proc_record_lock();
        if (tmp->siginfo.si_signo == SIGCHLD &&
            (tmp->siginfo.si_code == CLD_STOPPED ||
             tmp->siginfo.si_code == CLD_CONTINUED)) {
            memset(&tmp->siginfo, 0, sizeof tmp->siginfo);
        }
        fault = !tmp->siginfo.si_signo;
        root_proc_record_unlock();
        fault = fault && process_query_info(pid, &fault_info) == EOK &&
                fault_info.siginfo.si_signo != 0;
        root_proc_record_lock();
        if (!tmp->siginfo.si_signo && fault) {
            tmp->siginfo = fault_info.siginfo;
            tmp->siginfo.si_pid = pid;

            /* The kernel's record keeps the fault address where the status
             * goes; this copy is read as an exit record.
             */
            tmp->siginfo.si_status = tmp->siginfo.si_signo;
        }
        if (!tmp->siginfo.si_signo) {
            tmp->siginfo.si_signo = SIGCHLD;
            tmp->siginfo.si_code = CLD_EXITED;
            tmp->siginfo.si_status = 0;
            tmp->siginfo.si_pid = pid;
        }
        root_proc_record_unlock();
        if (!begun)
            exit_mark_unwaited(pid);
        exit_mark_gate(pid, 1);
        (void) ProcessExitMark(pid, tmp->siginfo.si_status);
        exit_mark_gate(pid, 2);
    }

    /* No debugger will see this process stop again, and the waits and arms its
     * own threads made as a debugger go before its connections do.
     */
    procfs_target_gone(pid);
    procfs_client_gone(pid);

    /* Cleanup: channels, timers, FDs, connections */
    proc_event_destroy(pid);

    (void) ProcessDestroyChancons(pid, TYPE_CHANNEL);

    unsigned i = -1U;
    while (query_object(_QUERY_PROCESS, (unsigned) pid, _QUERY_PROCESS_TIMERS,
                        ++i, &i, 0, 0)) {
        process_timer_destroy(prp, (int) i);
    }

    (void) ProcessDestroyFdcons(pid);
    (void) ProcessDestroyChancons(pid, TYPE_CONNECTION);

    roottask_sysconf_destroy(pid);
    hwres_destroy_process(pid);

    /* Unmap memory. prp->memory / prp->flags / prp->pls all live in the gated
     * process_t; pull them via process_query_info and use the existing
     * ProcessClearPls kernel extension for the pls write.
     */
    root_proc_unlock(pid);
    (void) root_proc_lock(pid);
    {
        root_proc_info_t qinfo_unmap;

        if (process_query_info(pid, &qinfo_unmap) == EOK &&
            qinfo_unmap.has_memory) {
            (void) ProcessClearPls(pid);
            if (proc_wlock_adp(pid) != -1) {
                proc_lock_owner_mark(pid);
                /* Whatever this leaves mapped, as_mdestroy_pid unmaps. */
                if (!exit_unmap_fails(pid))
                    (void) root_vm_ops.munmap(pid, prp, 0, ~(size_t) 0, 0);
                as_mdestroy_pid(pid);
                proc_unlock_adp(pid);
            }
            proc_wlock_adp(ROOTTASK_PID);
            while (process_shutdown(prp, 0) == -1 && errno == EAGAIN)
                ;
            proc_unlock_adp(ROOTTASK_PID);
        }
    }
    root_proc_unlock(pid);

    /* Held now, while the slot is surely the process's, for the end. */
    leads = proc_session_leader_link(pid);

    /* A stopped group this exit orphans is hung up, while the children still
     * name this process as their parent (it is reparented when reaped).
     */
    proc_jobctl_orphan_exit(pid);

    while (process_shutdown(prp, 0) == -1 && errno == EAGAIN)
        ;

    /* Detach namespace nodes. A request the process sent before it died can
     * still be on its way through roottask, and reads root and cwd under the
     * process lock: clear them under it too, so that it finds both or neither.
     */
    {
        root_process_t *tmp = root_proc(pid);
        node_t *root = NULL, *cwd = NULL;

        /* A failed lock means the slot is no longer this process's. */
        if (root_proc_lock(pid)) {
            root = tmp->root;
            cwd = tmp->cwd;
            tmp->root = NULL;
            tmp->cwd = NULL;
            root_proc_unlock(pid);
        }
        if (root)
            path_node_detach(root);
        if (cwd)
            path_node_detach(cwd);
    }

    /* Its sticky names go before the parent hears of the exit, so a service the
     * parent starts again finds its name free. No process lock is held: the
     * walk takes path_mutex.
     */
    path_object_reap_sticky(pid);

    /* Notify parent */
    {
        root_process_t *parent_tmp;

        (void) root_proc_lock_parent(pid, &parent_pid);
        parent_tmp = root_proc(parent_pid);

        /* debug_name + TERMING/PRIV flags are kernel-side; lift via the
         * existing ProcessExitFinalize kernel extension.
         */
        (void) ProcessExitFinalize(pid);

        struct wait_entry **pwap, *wap;
        bool taken = false;

        for (pwap = &parent_tmp->wap; (wap = *pwap);) {
            int status = proc_wait_check(pid, parent_pid, wap, WEXITED);
            if (status > 0) {
                *pwap = wap->next;
                proc_object_free(&wait_souls, wap);

                /* Only a waiter that took the status lets the child go: the
                 * exit is taken once (WAITDONE), so the reap below destroys it.
                 * One dropped or failed (WNOHANG) or one that only looked
                 * (WNOWAIT) leaves it for the next.
                 */
                if (status == WEXITED) {
                    taken = true;
                    woke++;
                    break;
                }
            } else {
                pwap = &wap->next;
            }
        }

        /* The waits for this child's stops or continues alone, which it can
         * report no more, fail now; once its exit is taken, so does every wait
         * no other child can answer (a recheck that cannot list the children
         * fails none, so the stop waits go first).
         */
        proc_wait_drop_stops(parent_pid, pid);
        if (taken)
            proc_wait_recheck(parent_pid, pid);
        root_proc_unlock(parent_pid);
    }

    {
        root_proc_info_t qinfo_lcp2;
        if (process_query_info(pid, &qinfo_lcp2) == EOK && qinfo_lcp2.lcp) {
            /* loader_exit clears prp->lcp via process_clear_lcp. A child that
             * died while its spawn was still pending was reported to the parent
             * as an error, with no pid, so nobody can ever wait for it: reap it
             * now instead of leaving a zombie until the parent exits.
             */
            if (loader_exit(NULL, NULL, pid))
                woke++;
        }
    }

    /* Done before the reap: a reap notice from here on reaps it itself. */
    unwaited =
        __atomic_load_n(&root_proc(pid)->reap_unwaited, __ATOMIC_ACQUIRE);
    if (root_proc_lock(pid)) {
        __atomic_store_n(&root_proc(pid)->cleanup, ROOT_CLEANUP_DONE,
                         __ATOMIC_RELAXED);
        root_proc_unlock(pid);
    }
    proc_terminate_reap(pid, woke > 0);

    /* A wait that only this child kept from failing fails now, with ECHILD. */
    if (unwaited && parent_pid > 0)
        proc_wait_recheck(parent_pid, pid);

    /* A session leader takes the session's terminal with it. */
    if (leads)
        proc_session_leader_hangup(leads, pid);

    /* The unmap's write-back may have found a file grown that others map. Their
     * address-space locks, or the file's server, can keep this waiting, which
     * nobody who waits for the process is to wait for.
     */
    vm_grow_drain(NULL);
    root_trace("proc_terminate: pid=%d cleanup done\n", pid);
}
