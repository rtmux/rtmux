/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * signals-test.c — exercise the libc signal API.
 *
 * Covers the two-thread signal model:
 * - sigaction round-trip
 * - signal() returns previous handler
 * - raise() runs the handler synchronously before returning
 * - sigprocmask(SIG_BLOCK) holds a raised signal until unblock
 * - kill(getpid(), sig) uses the in-process self-signal path
 * - signals deliverable at once run in order, lowest first in each pass
 * - pthread_sigmask shares that one process-wide mask, returning errno direct
 * - pthread_kill collapses to process-wide delivery (no per-thread target)
 * - cross-process kill(): credential checks, pgrp targets, signal 0, killpg
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <setjmp.h>
#include <semaphore.h>
#include <signal.h>
#include <spawn.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/poll.h>
#include <sys/select.h>
#include <sys/stat.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <sys/states.h>
#include <sys/rtmux-core.h>
#include <sys/procmsg.h>
#include <devctl.h>
#include <devctl/tty.h>
#include <termios.h>

#include "test.h"
#include "test-util.h"
#include "inject-reap.h"

/* Handlers can only safely touch volatile sig_atomic_t under POSIX. */
static volatile sig_atomic_t flag_usr1;
static volatile sig_atomic_t flag_usr2;
static volatile sig_atomic_t handler_signo;

static void catch_usr1(int sig)
{
    handler_signo = sig;
    flag_usr1 = 1;
}

static void catch_usr2(int sig)
{
    handler_signo = sig;
    flag_usr2 = 1;
}

/* sigaction round-trip: install a handler, read it back, install a different
 * one, verify the previous one was returned.
 */
static void test_sigaction_roundtrip(void)
{
    struct sigaction act, oact;

    memset(&act, 0, sizeof(act));
    act.sa_handler = catch_usr1;
    sigemptyset(&act.sa_mask);
    act.sa_flags = 0;

    check(sigaction(SIGUSR1, &act, NULL) == 0, "sigaction install SIGUSR1",
          "non-zero return");

    memset(&oact, 0, sizeof(oact));
    check(sigaction(SIGUSR1, NULL, &oact) == 0, "sigaction query SIGUSR1",
          "non-zero return");
    check(oact.sa_handler == catch_usr1, "sigaction round-trip handler matches",
          "handler differs");

    /* Restore SIG_DFL */
    act.sa_handler = SIG_DFL;
    check(sigaction(SIGUSR1, &act, &oact) == 0, "sigaction reset to SIG_DFL",
          "non-zero return");
    check(oact.sa_handler == catch_usr1, "sigaction returns previous handler",
          "previous handler not returned");
}

/* SIGKILL and SIGSTOP must be rejected by sigaction with EINVAL. */
static void test_sigaction_uncatchable(void)
{
    struct sigaction act;
    int rc;

    memset(&act, 0, sizeof(act));
    act.sa_handler = catch_usr1;

    errno = 0;
    rc = sigaction(SIGKILL, &act, NULL);
    check(rc == -1 && errno == EINVAL, "sigaction SIGKILL rejected with EINVAL",
          "wrong rc/errno");

    errno = 0;
    rc = sigaction(SIGSTOP, &act, NULL);
    check(rc == -1 && errno == EINVAL, "sigaction SIGSTOP rejected with EINVAL",
          "wrong rc/errno");
}

/* raise(): the handler runs synchronously, before raise() returns. */
static void test_raise(void)
{
    struct sigaction act;

    memset(&act, 0, sizeof(act));
    act.sa_handler = catch_usr1;
    sigaction(SIGUSR1, &act, NULL);

    flag_usr1 = 0;
    handler_signo = 0;

    check(raise(SIGUSR1) == 0, "raise(SIGUSR1) returns 0", "non-zero");
    check(flag_usr1 == 1, "raise: handler ran before return", "flag not set");
    check(handler_signo == SIGUSR1, "raise: handler saw correct signo",
          "wrong signo");

    act.sa_handler = SIG_DFL;
    sigaction(SIGUSR1, &act, NULL);
}

/* signal() returns the previous handler. */
static void test_signal_returns_prev(void)
{
    void (*prev)(int);

    /* Install catch_usr2 first */
    prev = signal(SIGUSR2, catch_usr2);
    check(prev != SIG_ERR, "signal() install ok", "SIG_ERR");

    /* Replace with catch_usr1; should return catch_usr2 */
    prev = signal(SIGUSR2, catch_usr1);
    check(prev == catch_usr2, "signal() returns previous handler",
          "wrong prev handler");

    /* Reset to SIG_DFL */
    signal(SIGUSR2, SIG_DFL);
}

/* sigprocmask: block SIGUSR1, raise it, verify handler did NOT run. Then
 * unblock and verify the handler runs as we drain pending.
 */
static void test_sigprocmask_block(void)
{
    struct sigaction act;
    sigset_t mask, oldmask;

    memset(&act, 0, sizeof(act));
    act.sa_handler = catch_usr1;
    sigaction(SIGUSR1, &act, NULL);

    sigemptyset(&mask);
    sigaddset(&mask, SIGUSR1);

    check(sigprocmask(SIG_BLOCK, &mask, &oldmask) == 0,
          "sigprocmask BLOCK SIGUSR1", "non-zero return");

    flag_usr1 = 0;
    raise(SIGUSR1);
    check(flag_usr1 == 0, "raise blocked: handler did NOT run", "flag set");

    /* Unblock — handler should drain immediately */
    check(sigprocmask(SIG_UNBLOCK, &mask, NULL) == 0,
          "sigprocmask UNBLOCK SIGUSR1", "non-zero return");
    check(flag_usr1 == 1, "unblock: pending handler drained", "flag not set");

    /* Restore original mask */
    sigprocmask(SIG_SETMASK, &oldmask, NULL);
    act.sa_handler = SIG_DFL;
    sigaction(SIGUSR1, &act, NULL);
}

/* kill(getpid(), SIGUSR2): self-signals use the same in-process dispatcher as
 * raise(), avoiding starvation behind a higher-priority caller.
 */
static void test_kill_self(void)
{
    struct sigaction act;
    memset(&act, 0, sizeof(act));
    act.sa_handler = catch_usr2;
    sigaction(SIGUSR2, &act, NULL);

    flag_usr2 = 0;
    handler_signo = 0;

    check(kill(getpid(), SIGUSR2) == 0, "kill(getpid, SIGUSR2) ok",
          "non-zero return");

    check(flag_usr2 == 1, "kill: self handler ran before return",
          "flag not set");
    check(handler_signo == SIGUSR2, "kill: handler saw SIGUSR2", "wrong signo");

    act.sa_handler = SIG_DFL;
    sigaction(SIGUSR2, &act, NULL);
}

/* The order handlers run in: each pass over what is pending goes upwards from
 * the signal delivered last, and a lower one that became deliverable meanwhile
 * waits for the next pass.
 */
static volatile sig_atomic_t order_ran[8], order_count;

static void order_handler(int sig)
{
    if (order_count < (int) (sizeof order_ran / sizeof order_ran[0]))
        order_ran[order_count] = sig;
    order_count++;

    /* Held back by this handler's mask, deliverable once it returns. */
    if (sig == SIGUSR1)
        (void) raise(SIGHUP);
}

static void order_check(const int *want, int n, const char *name)
{
    char got[96] = "ran:";
    int same = order_count == n;

    for (int i = 0; i < order_count && i < (int) (sizeof order_ran / sizeof order_ran[0]);
         i++) {
        size_t len = strlen(got);

        same = same && order_ran[i] == want[i];
        snprintf(got + len, sizeof got - len, " %d", (int) order_ran[i]);
    }
    check(same, name, got);
}

static void test_delivery_order(void)
{
    static const int sigs[] = {SIGHUP, SIGUSR1, SIGUSR2, 32, 33, MAXSIG};
    static const int lower[] = {SIGUSR1, SIGUSR2, SIGHUP};
    enum { NSIGS = sizeof sigs / sizeof sigs[0] };
    struct sigaction act, old[NSIGS];
    sigset_t mask, oldmask;

    memset(&act, 0, sizeof act);
    sigemptyset(&mask);
    for (int i = 0; i < NSIGS; i++)
        sigaddset(&mask, sigs[i]);
    act.sa_mask = mask;
    act.sa_handler = order_handler;
    for (int i = 0; i < NSIGS; i++)
        (void) sigaction(sigs[i], &act, &old[i]);
    (void) sigprocmask(SIG_BLOCK, &mask, &oldmask);

    order_count = 0;
    (void) raise(SIGUSR2);
    (void) raise(SIGUSR1);
    (void) sigprocmask(SIG_UNBLOCK, &mask, NULL);
    order_check(lower, 3, "order: a lower signal a handler raised waits for the next pass");

    /* Without SIGUSR1, whose handler raises another. */
    {
        static const int rest[] = {SIGHUP, SIGUSR2, 32, 33, MAXSIG};
        enum { NREST = sizeof rest / sizeof rest[0] };

        (void) sigprocmask(SIG_BLOCK, &mask, NULL);
        order_count = 0;
        for (int i = NREST; i-- > 0;)
            (void) raise(rest[i]);
        check(order_count == 0, "order: blocked signals stay pending", "one ran");
        (void) sigprocmask(SIG_UNBLOCK, &mask, NULL);
        order_check(rest, NREST, "order: signals unblocked at once run lowest first");
    }

    (void) sigprocmask(SIG_SETMASK, &oldmask, NULL);
    for (int i = 0; i < NSIGS; i++)
        (void) sigaction(sigs[i], &old[i], NULL);
}

/* pthread_sigmask operates on RTMux's single process-wide mask — the same state
 * sigprocmask touches — and reports failure by returning the error number
 * directly rather than through errno.
 */
static void test_pthread_sigmask(void)
{
    struct sigaction act;
    sigset_t mask, oldmask, cur;
    int rc;

    memset(&act, 0, sizeof(act));
    act.sa_handler = catch_usr1;
    sigaction(SIGUSR1, &act, NULL);

    sigemptyset(&mask);
    sigaddset(&mask, SIGUSR1);

    check(pthread_sigmask(SIG_BLOCK, &mask, &oldmask) == 0,
          "pthread_sigmask BLOCK SIGUSR1", "non-zero return");

    flag_usr1 = 0;
    raise(SIGUSR1);
    check(flag_usr1 == 0, "pthread_sigmask block: handler did NOT run",
          "flag set");

    /* The mask is process-global: sigprocmask observes what pthread_sigmask
     * set, proving they share one mask rather than a per-thread copy.
     */
    sigprocmask(SIG_BLOCK, NULL, &cur);
    check(sigismember(&cur, SIGUSR1) == 1,
          "pthread_sigmask shares the process mask with sigprocmask",
          "mask not shared");

    check(pthread_sigmask(SIG_UNBLOCK, &mask, NULL) == 0,
          "pthread_sigmask UNBLOCK SIGUSR1", "non-zero return");
    check(flag_usr1 == 1, "pthread_sigmask unblock: pending drained",
          "flag not set");

    /* pthread convention: the error number is the return value, not -1. */
    rc = pthread_sigmask(-1, &mask, NULL);
    check(rc == EINVAL, "pthread_sigmask bad how returns EINVAL directly",
          "wrong return");

    sigprocmask(SIG_SETMASK, &oldmask, NULL);
    act.sa_handler = SIG_DFL;
    sigaction(SIGUSR1, &act, NULL);
}

/* pthread_kill collapses to process-wide delivery (RTMux has no per-thread
 * signal target), so pthread_kill(self, sig) runs the handler like raise(). sig
 * == 0 is a validity probe that delivers nothing; bad arguments return the
 * error number directly.
 */
static void test_pthread_kill(void)
{
    struct sigaction act;

    memset(&act, 0, sizeof(act));
    act.sa_handler = catch_usr2;
    sigaction(SIGUSR2, &act, NULL);

    flag_usr2 = 0;
    handler_signo = 0;

    check(pthread_kill(pthread_self(), SIGUSR2) == 0,
          "pthread_kill(self, SIGUSR2) returns 0", "non-zero return");
    check(flag_usr2 == 1, "pthread_kill: handler ran (process-wide delivery)",
          "flag not set");
    check(handler_signo == SIGUSR2, "pthread_kill: handler saw SIGUSR2",
          "wrong signo");

    /* sig == 0 probes validity without delivering a signal. */
    flag_usr2 = 0;
    check(pthread_kill(pthread_self(), 0) == 0,
          "pthread_kill(self, 0) validity probe returns 0", "non-zero return");
    check(flag_usr2 == 0, "pthread_kill(self, 0) delivered nothing", "flag set");

    check(pthread_kill(pthread_self(), MAXSIG + 1) == EINVAL,
          "pthread_kill bad signo returns EINVAL", "wrong return");
    check(pthread_kill((pthread_t) 0, SIGUSR2) == ESRCH,
          "pthread_kill non-positive id returns ESRCH", "wrong return");

    act.sa_handler = SIG_DFL;
    sigaction(SIGUSR2, &act, NULL);
}

static void test_signal_set_helpers(void)
{
    sigset_t set;

    errno = 0;
    check(sigfillset(&set) == 0, "sigfillset", "expected success");
    check(sigismember(&set, SIGUSR1) == 1, "sigismember(filled, SIGUSR1)",
          "expected member");
    check(sigdelset(&set, SIGUSR1) == 0, "sigdelset(SIGUSR1)",
          "expected success");
    check(sigismember(&set, SIGUSR1) == 0, "sigismember(deleted, SIGUSR1)",
          "expected non-member");

    errno = 0;
    check(sigdelset(&set, 0) == -1 && errno == EINVAL, "sigdelset(0)",
          "expected EINVAL");
    errno = 0;
    check(sigismember(&set, 0) == -1 && errno == EINVAL, "sigismember(0)",
          "expected EINVAL");
}


/* cross-process kill() */

#define KILL_UID 1000
#define KILL_LOOPS 1500 /* x 10 ms: hard cap so a lost stop cannot hang */

static volatile sig_atomic_t kill_usr1, kill_usr2;

static void kill_catch(int sig)
{
    if (sig == SIGUSR1)
        kill_usr1++;
    else
        kill_usr2++;
}

static sem_t *kill_sem(const char *tag, int idx, int create)
{
    char name[40];

    snprintf(name, sizeof name, "/kc-%s-%d", tag, idx);
    if (create)
        (void) sem_unlink(name);
    return sem_open(name, create ? O_CREAT : 0, 0600, 0);
}

/* Create or post a named semaphore without leaking the descriptor: each
 * sem_open holds an fd, and later tests expect low fd numbers to be free.
 */
static void kill_sem_create(const char *tag, int idx)
{
    sem_t *s = kill_sem(tag, idx, 1);

    if (s != SEM_FAILED)
        (void) sem_close(s);
}

static void kill_post(const char *tag, int idx)
{
    sem_t *s = kill_sem(tag, idx, 0);

    if (s != SEM_FAILED) {
        (void) sem_post(s);
        (void) sem_close(s);
    }
}

static void kill_sem_drop(const char *tag, int idx)
{
    char name[40];

    snprintf(name, sizeof name, "/kc-%s-%d", tag, idx);
    (void) sem_unlink(name);
}

static pid_t kill_spawn(int idx, int uid, int pgid);

/* Victim: --kill-child idx uid pgid. pgid < 0 keeps the inherited group, 0
 * starts a new one, > 0 joins it. Group leader (pgid -2) calls setsid() and
 * sends kill(0, SIGUSR2) when "go" is posted.
 */
static int kill_victim(int idx, uid_t uid, pid_t pgid)
{
    struct sigaction sa;
    sem_t *ready = kill_sem("ready", idx, 0), *ack = kill_sem("ack", idx, 0);
    sem_t *stop = kill_sem("stop", idx, 0), *go = kill_sem("go", idx, 0);
    int seen1 = 0, seen2 = 0;

    if (ready == SEM_FAILED || ack == SEM_FAILED || stop == SEM_FAILED ||
        go == SEM_FAILED)
        return 100;
    pid_t members[2] = {-1, -1};

    if (pgid == -2) {
        /* Group leader: own session and group, then two members that inherit
         * both from it.
         */
        if (setsid() < 0)
            return 104;
        for (int m = 0; m < 2; m++)
            if ((members[m] = kill_spawn(3 + m, 0, -1)) < 0)
                return 105;
    } else if (pgid > 0 && setpgid(0, pgid) != 0) {
        return 101;
    }
    if (uid != 0 && (setgid(uid) != 0 || setuid(uid) != 0))
        return 102;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = kill_catch;
    if (sigaction(SIGUSR1, &sa, NULL) != 0 || sigaction(SIGUSR2, &sa, NULL) != 0)
        return 103;
    (void) sem_post(ready);

    for (int i = 0; i < KILL_LOOPS; i++) {
        while (seen1 < kill_usr1 || seen2 < kill_usr2) {
            seen1 = kill_usr1 > seen1 ? seen1 + 1 : seen1;
            seen2 = kill_usr2 > seen2 ? seen2 + 1 : seen2;
            (void) sem_post(ack);
        }
        if (sem_trywait(go) == 0)
            (void) kill(0, SIGUSR2);
        if (sem_trywait(stop) == 0)
            break;
        sleep_ms(10);
    }
    if (pgid == -2) {
        /* The members must each have run two SIGUSR1 and one SIGUSR2 too. */
        for (int m = 0; m < 2; m++) {
            int st = 0;

            kill_post("stop", 3 + m);
            if (waitpid(members[m], &st, 0) != members[m] || !WIFEXITED(st) ||
                WEXITSTATUS(st) != 21)
                return 106;
        }
    }
    return 10 * kill_usr1 + kill_usr2;
}

/* Sender: --kill-sender root_pid victim_pid. Runs as uid 1000. */
static int kill_sender(pid_t root_pid, pid_t same_uid_pid)
{
    if (setgid(KILL_UID) != 0 || setuid(KILL_UID) != 0)
        return 1;
    errno = 0;
    if (kill(root_pid, SIGUSR1) != -1 || errno != EPERM)
        return 2;
    errno = 0;
    if (kill(root_pid, 0) != -1 || errno != EPERM)
        return 3;
    if (kill(same_uid_pid, 0) != 0)
        return 4;
    errno = 0;
    if (kill(same_uid_pid, NSIG) != -1 || errno != EINVAL)
        return 5;
    errno = 0;
    if (kill(getpid(), -1) != -1 || errno != EINVAL)
        return 6;
    errno = 0;
    if (kill(-30000, 0) != -1 || errno != ESRCH)
        return 7;
    errno = 0;
    if (killpg(-1, SIGUSR1) != -1 || errno != EINVAL)
        return 8;
    /* A process with no group of its own signals only itself with kill(0). */
    if (kill(0, 0) != 0)
        return 10;
    /* Broadcast: reaches the same-uid sibling, never root or a server. */
    if (kill(-1, SIGUSR1) != 0)
        return 9;
    return 0;
}

static int si_sender(pid_t target);
static int si_prio_child(void);

static int eintr_remote_child(bool pin, int parent_coid);
static int eintr_one_child(int report_fd);
static int jc_child(int argc, char **argv);
static int wait_many_child(void);
static int wait_reserve_child(void);
static int wait_dead_child(int report_fd);
static int wait_stop_killed_child(void);
static int wait_two_child(void);
static int wait_detach_child(void);
static int mask_scope_child(const char *mode);
static int detach_37_child(void);
static int cont_twice_child(void);
static int exec_wait_old(void);
static int exec_wait_new(pid_t zombie, pid_t live, long tid);
static int waitid_bad_args(int with_child);

int kill_child(int argc, char **argv)
{
    if (argc == 3 && !strcmp(argv[1], "--kill-termination")) {
        if (!strcmp(argv[2], "exit"))
            _exit(128 + SIGTERM);
        if (!strcmp(argv[2], "term")) {
            kill_post("terminate", 0);
            sleep(5);
            return 2;
        }
        if (!strcmp(argv[2], "raise"))
            raise(SIGUSR1);
        if (!strcmp(argv[2], "ignore") || !strcmp(argv[2], "catch")) {
            sigset_t set;
            sigemptyset(&set);
            sigaddset(&set, SIGABRT);
            sigprocmask(SIG_BLOCK, &set, NULL);
            signal(SIGABRT, !strcmp(argv[2], "ignore") ? SIG_IGN : catch_usr1);
            abort();
        }
        return 2;
    }
    if (argc == 3 && !strcmp(argv[1], "--kill-eintr-one"))
        return eintr_one_child(atoi(argv[2]));
    if (argc == 3 && !strcmp(argv[1], "--kill-eintr"))
        return eintr_remote_child(false, atoi(argv[2]));
    if (argc == 3 && !strcmp(argv[1], "--kill-eintr-pinned"))
        return eintr_remote_child(true, atoi(argv[2]));
    if (argc == 2 && !strcmp(argv[1], "--kill-wait-many"))
        return wait_many_child();
    if (argc == 2 && !strcmp(argv[1], "--kill-wait-reserve"))
        return wait_reserve_child();
    if (argc == 3 && !strcmp(argv[1], "--kill-wait-dead"))
        return wait_dead_child(atoi(argv[2]));
    if (argc == 2 && !strcmp(argv[1], "--kill-wait-sleeper")) {
        sleep(30); /* killed with its group long before */
        return 0;
    }
    if (argc == 2 && !strcmp(argv[1], "--kill-cont-twice"))
        return cont_twice_child();
    if (argc == 2 && !strcmp(argv[1], "--kill-exec-wait"))
        return exec_wait_old();
    if (argc == 5 && !strcmp(argv[1], "--kill-exec-wait-new"))
        return exec_wait_new((pid_t) atoi(argv[2]), (pid_t) atoi(argv[3]),
                             atol(argv[4]));
    if (argc == 3 && !strcmp(argv[1], "--kill-mask-scope"))
        return mask_scope_child(argv[2]);
    if (argc == 2 && !strcmp(argv[1], "--kill-wait-detach"))
        return wait_detach_child();
    if (argc == 2 && !strcmp(argv[1], "--kill-detach-37"))
        return detach_37_child();
    if (argc == 2 && !strcmp(argv[1], "--kill-wait-two"))
        return wait_two_child();
    if (argc == 2 && !strcmp(argv[1], "--kill-wait-stop"))
        return wait_stop_killed_child();
    if (argc == 3 && !strcmp(argv[1], "--kill-waitid-args"))
        return waitid_bad_args(atoi(argv[2]));
    if (argc >= 3 && !strcmp(argv[1], "--kill-jc"))
        return jc_child(argc, argv);
    if (argc == 5 && !strcmp(argv[1], "--kill-child"))
        return kill_victim(atoi(argv[2]), (uid_t) atoi(argv[3]), atoi(argv[4]));
    if (argc == 3 && !strcmp(argv[1], "--kill-sigsender"))
        return si_sender(atoi(argv[2]));
    if (argc == 3 && !strcmp(argv[1], "--kill-sigprio"))
        return si_prio_child();
    if (argc == 4 && !strcmp(argv[1], "--kill-sender"))
        return kill_sender(atoi(argv[2]), atoi(argv[3]));
    return -1;
}

static pid_t kill_spawn(int idx, int uid, int pgid)
{
    char a[16], b[16], c[16];
    char *argv[] = {"syscall_testing", "--kill-child", a, b, c, NULL};
    pid_t pid;

    snprintf(a, sizeof a, "%d", idx);
    snprintf(b, sizeof b, "%d", uid);
    snprintf(c, sizeof c, "%d", pgid);
    kill_sem_create("ready", idx);
    kill_sem_create("ack", idx);
    kill_sem_create("stop", idx);
    kill_sem_create("go", idx);
    if (posix_spawn(&pid, "/bin/syscall_testing", NULL, NULL, argv, NULL) != 0)
        return -1;
    return pid;
}

static int kill_wait_sem(const char *tag, int idx, int ms)
{
    struct timespec dl;
    sem_t *s = kill_sem(tag, idx, 0);

    if (s == SEM_FAILED)
        return 0;
    (void) clock_gettime(CLOCK_REALTIME, &dl);
    dl.tv_sec += ms / 1000;
    dl.tv_nsec += (long) (ms % 1000) * 1000000L;
    if (dl.tv_nsec >= 1000000000L) {
        dl.tv_sec++;
        dl.tv_nsec -= 1000000000L;
    }
    int ok = sem_timedwait(s, &dl) == 0;

    (void) sem_close(s);
    return ok;
}

/* Stop a victim and return its exit code (10 * usr1 + usr2), or -1. */
static int kill_reap(int idx, pid_t pid)
{
    int status = 0;

    if (pid < 0)
        return -1;
    kill_post("stop", idx);
    if (waitpid(pid, &status, 0) != pid || !WIFEXITED(status))
        return -1;
    return WEXITSTATUS(status);
}

static void kill_cleanup(int first, int last)
{
    static const char *const tags[] = {"ready", "ack", "stop", "go"};

    for (int i = first; i <= last; i++)
        for (size_t t = 0; t < 4; t++)
            kill_sem_drop(tags[t], i);
}

/* job control: stop/continue, controlling terminal, background access */

/* A process stops and continues itself (its system thread holds the other
 * threads) and reports each change to roottask, which sets
 * RTMUX_FLG_PROC_STOPPED/CONTINUED and the siginfo waitpid(WUNTRACED |
 * WCONTINUED) reads. The terminal servers police a background process on its
 * controlling terminal with EIO or SIGTTIN/SIGTTOU + EINTR.
 *
 * Children: --kill-jc MODE ARG. "spin" posts a tick every few ms so the parent
 * can tell whether it runs; the others are the terminal fixtures. A child
 * announces itself and its progress on named semaphores (index JC_IDX).
 */

#define JC_IDX 9
#define JC_SPIN_LOOPS 1000 /* x 5 ms: hard cap so a lost stop cannot hang */
#define JC_WAIT_MS 5000

static volatile sig_atomic_t jc_cont, jc_tstp;

static void jc_catch_cont(int sig)
{
    (void) sig;
    jc_cont = 1;
}

static void jc_catch_tstp(int sig)
{
    (void) sig;
    jc_tstp++;
}

/* Wait for pid to report a state change, polling so a lost one cannot hang the
 * suite.
 *
 * Returns the waitpid() result, 0 on timeout.
 */
static pid_t jc_wait(pid_t pid, int *st, int opts, int ms)
{
    pid_t r = 0;

    for (int t = 0; t < ms / 10; t++) {
        r = waitpid(pid, st, opts | WNOHANG);
        if (r < 0 && errno == EINTR)
            r = 0; /* an interrupted poll spends its turn of the budget */
        if (r != 0)
            return r;
        sleep_ms(10);
    }
    return 0;
}

static int jc_ticks(sem_t *tick)
{
    int n = 0;

    while (sem_trywait(tick) == 0)
        n++;
    return n;
}

/* Child: tick until told to stop. argv mode "spin" keeps default dispositions
 * except for a SIGCONT handler; "spinhard" ignores SIGTSTP, blocks and ignores
 * SIGCONT and blocks everything else too, to show that SIGSTOP and SIGCONT
 * still act; "spinhandler" catches SIGTSTP.
 */
static int jc_spin(const char *mode)
{
    struct sigaction sa;
    sigset_t all;
    sem_t *ready = kill_sem("jcready", JC_IDX, 0);
    sem_t *tick = kill_sem("jctick", JC_IDX, 0);
    sem_t *stop = kill_sem("jcstop", JC_IDX, 0);

    if (ready == SEM_FAILED || tick == SEM_FAILED || stop == SEM_FAILED)
        return 100;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = jc_catch_cont;
    if (!strcmp(mode, "spinhard"))
        sa.sa_handler = SIG_IGN;
    if (sigaction(SIGCONT, &sa, NULL) != 0)
        return 101;
    if (!strcmp(mode, "spinhard")) {
        sa.sa_handler = SIG_IGN;
        if (sigaction(SIGTSTP, &sa, NULL) != 0)
            return 102;
        sigfillset(&all);
        if (sigprocmask(SIG_SETMASK, &all, NULL) != 0)
            return 103;
    } else if (!strcmp(mode, "spinhandler")) {
        sa.sa_handler = jc_catch_tstp;
        if (sigaction(SIGTSTP, &sa, NULL) != 0)
            return 102;
    }
    (void) sem_post(ready);
    for (int i = 0; i < JC_SPIN_LOOPS; i++) {
        (void) sem_post(tick);
        if (sem_trywait(stop) == 0)
            break;
        sleep_ms(10);
    }
    return 10 * (int) jc_cont + (int) jc_tstp;
}

/* SIGUSR1's handler for "readblock": a read with SIGTTIN blocked by the
 * handler's mask, its errno in jc_mask_err (-1 if it read).
 */
static int jc_mask_fd = -1;
static volatile sig_atomic_t jc_mask_err, jc_mask_ran;

static void jc_mask_read(int sig)
{
    char c;

    (void) sig;
    jc_mask_err = read(jc_mask_fd, &c, 1) < 0 ? errno : -1;
    jc_mask_ran = 1;
}

static int jc_tty_open(void)
{
    return open("/dev/tty", O_RDWR | O_NONBLOCK | O_NOCTTY);
}

/* Wait here until SIGCONT's handler ran, i.e. until the parent continued us. */
static int jc_await_cont(void)
{
    for (int n = 0; n < JC_WAIT_MS / 10 && !jc_cont; n++)
        sleep_ms(10);
    return jc_cont ? 0 : 1;
}

/* Hold the child until the parent has seen its continue reported: waitpid()
 * reports an exit before a continue, so a child that left at once would hide
 * it.
 */
static void jc_linger(void)
{
    sem_t *stop = kill_sem("jcstop", JC_IDX, 0);
    struct timespec dl;

    if (stop == SEM_FAILED)
        return;
    (void) clock_gettime(CLOCK_REALTIME, &dl);
    dl.tv_sec += JC_WAIT_MS / 1000;
    (void) sem_timedwait(stop, &dl);
    (void) sem_close(stop);
}

/* Child on the terminal, in a group of its own (so in the background). */
static int jc_tty_child(const char *mode)
{
    struct sigaction sa;
    sigset_t set;
    sem_t *intr = kill_sem("jcintr", JC_IDX, 0);
    char c;
    int fd = jc_tty_open();
    int err;
    ssize_t r;

    if (fd < 0 || intr == SEM_FAILED)
        return 100;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = jc_catch_cont;
    if (sigaction(SIGCONT, &sa, NULL) != 0)
        return 101;

    if (!strcmp(mode, "read")) {
        /* Background read: SIGTTIN and EINTR, and once the group is foreground
         * and we are continued the read goes through (no input: EAGAIN). The
         * stop takes hold asynchronously, possibly before the next line, so
         * announce first and look at the result once continued.
         */
        (void) sem_post(intr);
        r = read(fd, &c, 1);
        err = errno;
        if (jc_await_cont())
            return 11;
        if (r != -1 || err != EINTR)
            return 10;
        r = read(fd, &c, 1);
        err = r == -1 && errno == EAGAIN ? 0 : 12;
        jc_linger();
        return err;
    }
    if (!strcmp(mode, "readblock")) {
        /* SIGTTIN ignored, then blocked: EIO and no signal either way. */
        sa.sa_handler = SIG_IGN;
        if (sigaction(SIGTTIN, &sa, NULL) != 0)
            return 20;
        r = read(fd, &c, 1);
        if (r != -1 || errno != EIO)
            return 21;
        sa.sa_handler = SIG_DFL;
        if (sigaction(SIGTTIN, &sa, NULL) != 0)
            return 22;
        sigemptyset(&set);
        sigaddset(&set, SIGTTIN);
        if (sigprocmask(SIG_BLOCK, &set, NULL) != 0)
            return 23;
        r = read(fd, &c, 1);
        if (r != -1 || errno != EIO)
            return 24;

        /* Blocked only by a handler's mask, while the handler runs: the
         * terminal must see the hold as well.
         */
        if (sigprocmask(SIG_UNBLOCK, &set, NULL) != 0)
            return 25;
        jc_mask_fd = fd;
        sa.sa_handler = jc_mask_read;
        sa.sa_mask = set;
        if (sigaction(SIGUSR1, &sa, NULL) != 0 || raise(SIGUSR1) != 0)
            return 26;
        for (int n = 0; n < JC_WAIT_MS / 10 && !jc_mask_ran; n++)
            sleep_ms(10);
        return jc_mask_ran && jc_mask_err == EIO ? 0 : 27;
    }
    if (!strcmp(mode, "write")) {
        /* Zero-length writes reach the gate without printing anything. Without
         * TOSTOP a background write is allowed; the parent sets it for the
         * rest: SIGTTOU and EINTR, then through once SIGTTOU is ignored.
         */
        struct termios t;

        if (tcgetattr(fd, &t) != 0)
            return 30;
        if (!(t.c_lflag & TOSTOP))
            return write(fd, "", 0) == 0 ? 0 : 31;
        (void) sem_post(intr);
        r = write(fd, "", 0);
        err = errno;
        if (jc_await_cont())
            return 33;
        if (r != -1 || err != EINTR)
            return 32;
        sa.sa_handler = SIG_IGN;
        if (sigaction(SIGTTOU, &sa, NULL) != 0)
            return 34;
        err = write(fd, "", 0) == 0 ? 0 : 35;
        jc_linger();
        return err;
    }
    if (!strcmp(mode, "orphan")) {
        /* Our parent has exited, so this group has no link to the rest of the
         * session: reads fail with EIO instead of stopping us.
         */
        sem_t *go = kill_sem("jcgo", JC_IDX, 0);
        struct timespec dl;

        if (go == SEM_FAILED)
            return 40;
        (void) clock_gettime(CLOCK_REALTIME, &dl);
        dl.tv_sec += JC_WAIT_MS / 1000;
        if (sem_timedwait(go, &dl) != 0)
            return 41;
        r = read(fd, &c, 1);
        if (r != -1 || errno != EIO)
            return 42;
        (void) sem_post(intr);
        return 0;
    }
    return 99;
}

static pid_t jc_spawn(const char *mode, int newgrp)
{
    char *argv[] = {"syscall_testing", "--kill-jc", (char *) mode, NULL};
    posix_spawnattr_t attr;
    pid_t pid;
    int rc;

    posix_spawnattr_init(&attr);
    if (newgrp) {
        posix_spawnattr_setpgroup(&attr, 0);
        posix_spawnattr_setflags(&attr, POSIX_SPAWN_SETPGROUP);
    }
    rc = posix_spawn(&pid, "/bin/syscall_testing", NULL, &attr, argv, NULL);
    posix_spawnattr_destroy(&attr);
    return rc == 0 ? pid : -1;
}

/* Middle process of the orphan fixture: start the group leader in a group of
 * its own, then exit, leaving that group orphaned.
 */
static int jc_orphan_parent(void)
{
    sem_t *spawned = kill_sem("jcspawned", JC_IDX, 0);

    if (spawned == SEM_FAILED || jc_spawn("orphan", 1) < 0)
        return 1;
    (void) sem_post(spawned);
    return 0;
}

/* A new session has no controlling terminal; it cannot take another session's
 * terminal, and a raw tcsetpgrp on a terminal that is not its own fails.
 * argv[3] names a terminal known to belong to the suite's own session.
 */
static int jc_session_child(const char *owned)
{
    pid_t pg = getpid();
    int fd;

    if (setsid() < 0)
        return 1;
    errno = 0;
    if (open("/dev/tty", O_RDWR | O_NOCTTY) != -1 || errno != ENXIO)
        return 2;
    if (!owned || !*owned)
        return 0;
    if ((fd = open(owned, O_RDWR | O_NOCTTY)) < 0)
        return 3;
    if (devctl(fd, DEVCTL_TTY_SET_PGRP, &pg, sizeof pg, NULL) != ENOTTY)
        return 4;
    errno = 0;
    if (tcsetsid(fd, pg) != -1 || errno != EPERM)
        return 5;
    return 0;
}

/* Children of test_jobctl_staged_stop. A SIGUSR1 handler, run on the system
 * thread, sends this process a default SIGTSTP: "staged-exit" blocks it and
 * SIGVTALRM (a higher number) in the handler's mask and sends both, so that
 * the drain after the handler takes the stop first and then reaches SIGVTALRM,
 * whose handler ends the system thread; "staged-exec" leaves SIGTSTP unblocked
 * and execs as "staged-execd" from the handler, after the stop was taken out
 * of pending. Either way the process must stop. "staged-cont" blocks SIGTSTP,
 * sends it and then SIGCONT, which discards it: the process must not stop.
 */
static int jc_staged_exec, jc_staged_cont; /* the mode, parsed by jc_staged */
static sem_t *jc_staged_done = SEM_FAILED;   /* "staged-cont": handler done */

static void jc_staged_usr1(int sig)
{
    char *argv[] = {"syscall_testing", "--kill-jc", "staged-execd", NULL};

    (void) sig;
    (void) kill(getpid(), SIGTSTP);
    if (jc_staged_exec) {
        (void) execv("/bin/syscall_testing", argv);
        _exit(110);
    }
    (void) kill(getpid(), jc_staged_cont ? SIGCONT : SIGVTALRM);
    if (jc_staged_cont && jc_staged_done != SEM_FAILED)
        (void) sem_post(jc_staged_done);
}

static void jc_staged_vtalrm(int sig)
{
    (void) sig;
    pthread_exit(NULL);
}

static int jc_staged(const char *mode)
{
    struct sigaction sa;
    sem_t *ready = kill_sem("jcready", JC_IDX, 0);

    if (ready == SEM_FAILED)
        return 100;
    jc_staged_exec = !strcmp(mode, "staged-exec");
    jc_staged_cont = !strcmp(mode, "staged-cont");
    if (jc_staged_cont &&
        (jc_staged_done = kill_sem("jcgo", JC_IDX, 0)) == SEM_FAILED)
        return 104;
    if (strcmp(mode, "staged-execd") != 0) {
        memset(&sa, 0, sizeof sa);
        sa.sa_handler = jc_staged_vtalrm;
        if (sigaction(SIGVTALRM, &sa, NULL) != 0)
            return 101;
        sa.sa_handler = jc_staged_usr1;
        if (!jc_staged_exec) {
            sigaddset(&sa.sa_mask, SIGTSTP);
            sigaddset(&sa.sa_mask, SIGVTALRM);
        }
        if (sigaction(SIGUSR1, &sa, NULL) != 0)
            return 102;
    }
    (void) sem_post(ready);

    /* Killed by the parent, stopped or not; the cap keeps a lost kill from
     * leaving it behind.
     */
    for (int i = 0; i < JC_SPIN_LOOPS; i++)
        sleep_ms(5);
    return 103;
}

static int jc_child(int argc, char **argv)
{
    const char *mode = argv[2];

    if (!strncmp(mode, "staged", 6))
        return jc_staged(mode);
    if (!strncmp(mode, "spin", 4))
        return jc_spin(mode);
    if (!strcmp(mode, "orphan-parent"))
        return jc_orphan_parent();
    if (!strcmp(mode, "session"))
        return jc_session_child(argc > 3 ? argv[3] : NULL);
    return jc_tty_child(mode);
}

static void jc_sems_create(void)
{
    static const char *const tags[] = {"jcready", "jctick", "jcstop", "jcintr",
                                       "jcgo", "jcspawned"};

    for (size_t t = 0; t < sizeof tags / sizeof tags[0]; t++)
        kill_sem_create(tags[t], JC_IDX);
}

static void jc_sems_drop(void)
{
    static const char *const tags[] = {"jcready", "jctick", "jcstop", "jcintr",
                                       "jcgo", "jcspawned"};

    for (size_t t = 0; t < sizeof tags / sizeof tags[0]; t++)
        kill_sem_drop(tags[t], JC_IDX);
}

/* A default stop the system thread takes out of pending is carried out, even
 * when a handler that runs after it ends the system thread or execs, and one a
 * later SIGCONT discards is not (see jc_staged). The child has a group of its
 * own, kept from being orphaned.
 */
static void test_jobctl_staged_stop(const char *mode, int stops,
                                    const char *name)
{
    int st = 0;
    pid_t pid;

    jc_sems_create();
    pid = jc_spawn(mode, 1);
    if (pid < 0 || !kill_wait_sem("jcready", JC_IDX, JC_WAIT_MS)) {
        test_fail(name, "child did not start");
        goto out;
    }
    check(kill(pid, SIGUSR1) == 0, "jobctl staged stop SIGUSR1",
          "kill must succeed");
    if (stops)
        check(jc_wait(pid, &st, WUNTRACED, JC_WAIT_MS) == pid &&
                  WIFSTOPPED(st) && WSTOPSIG(st) == SIGTSTP,
              name, "the stop must take effect");
    else
        /* Once the handler that sent both has returned (jcgo). */
        check(kill_wait_sem("jcgo", JC_IDX, JC_WAIT_MS) &&
                  jc_wait(pid, &st, WUNTRACED | WCONTINUED, 300) == 0,
              name, "a stop the later SIGCONT discarded must not take effect");
out:
    if (pid > 0) {
        (void) kill(pid, SIGKILL);
        (void) jc_wait(pid, &st, 0, JC_WAIT_MS);
    }
    jc_sems_drop();
}

/* Stop and continue a process that has no terminal: waitpid reports both once,
 * the stopped process runs nothing, and SIGSTOP/SIGCONT act whatever the mask
 * and dispositions say. The child has a group of its own, which this process
 * keeps from being orphaned: a SIGTSTP to an orphaned group is discarded.
 */
static void test_jobctl_stop(const char *mode, const char *name, int signo)
{
    int st = 0, ticks;
    pid_t pid, waited = -1;
    sem_t *tick = SEM_FAILED;

    jc_sems_create();
    pid = jc_spawn(mode, 1);
    if (pid < 0 || !kill_wait_sem("jcready", JC_IDX, JC_WAIT_MS)) {
        test_fail(name, "child did not start");
        goto out;
    }
    tick = kill_sem("jctick", JC_IDX, 0);
    if (tick == SEM_FAILED) {
        test_fail(name, "tick semaphore");
        goto out;
    }
    sleep_ms(10);
    sleep_ms(10);
    check(jc_ticks(tick) > 0, "jobctl child runs", "the child must tick");

    check(kill(pid, signo) == 0, "jobctl stop signal", "kill must succeed");
    if (!strcmp(mode, "spinhard")) {
        /* Blocked and ignored SIGTSTP does nothing; SIGSTOP below still stops.
         */
        check(jc_wait(pid, &st, WUNTRACED, 300) == 0,
              "jobctl ignored SIGTSTP does not stop",
              "an ignored stop signal must not stop the process");
        check(kill(pid, SIGSTOP) == 0, "jobctl SIGSTOP", "kill must succeed");
        signo = SIGSTOP;
    }
    check(jc_wait(pid, &st, WUNTRACED, JC_WAIT_MS) == pid && WIFSTOPPED(st) &&
              WSTOPSIG(st) == signo,
          name, "waitpid(WUNTRACED) must report the stop signal");
    (void) jc_ticks(tick);
    for (int i = 0; i < 10; i++)
        sleep_ms(10);
    ticks = jc_ticks(tick);
    check(ticks == 0, "jobctl stopped child runs nothing",
          "a stopped process must not execute");
    check(jc_wait(pid, &st, WUNTRACED, 50) == 0,
          "jobctl stop reported once",
          "a second waitpid(WUNTRACED) must not see the same stop");

    check(kill(pid, SIGCONT) == 0, "jobctl SIGCONT", "kill must succeed");
    check(jc_wait(pid, &st, WCONTINUED, JC_WAIT_MS) == pid && WIFCONTINUED(st),
          "jobctl continue reported",
          "waitpid(WCONTINUED) must report the continue");
    for (int i = 0; i < 20 && !(ticks = jc_ticks(tick)); i++)
        sleep_ms(10);
    check(ticks > 0, "jobctl continued child runs again",
          "a continued process must execute");

    if (!strcmp(mode, "spin")) {
        /* A stopped process still dies to SIGKILL. */
        check(kill(pid, SIGSTOP) == 0 &&
                  jc_wait(pid, &st, WUNTRACED, JC_WAIT_MS) == pid &&
                  WIFSTOPPED(st) && WSTOPSIG(st) == SIGSTOP,
              "jobctl stop again", "waitpid must report SIGSTOP after the continue");
        int rc = kill(pid, SIGKILL);
        waited = jc_wait(pid, &st, 0, JC_WAIT_MS);
        check(rc == 0 && waited == pid &&
                  WIFSIGNALED(st) && WTERMSIG(st) == SIGKILL,
              "jobctl SIGKILL ends a stopped process",
              "the stopped process must be reaped, not stay stopped");
    } else {
        kill_post("jcstop", JC_IDX);
        waited = jc_wait(pid, &st, 0, JC_WAIT_MS);
        check(waited == pid && WIFEXITED(st) && WEXITSTATUS(st) == 0,
              "jobctl child exits", "the child must exit with status zero");
    }
out:
    if (pid > 0 && waited != pid) {
        if (jc_wait(pid, &st, 0, 10) == 0) {
            (void) kill(pid, SIGKILL);
            if (jc_wait(pid, &st, 0, JC_WAIT_MS) != pid)
                test_fail(name, "child cleanup timed out or waitpid failed");
        }
    }
    if (tick != SEM_FAILED)
        (void) sem_close(tick);
    jc_sems_drop();
}

/* SIGTSTP with a handler runs it instead of stopping. */
static void test_jobctl_handler(void)
{
    int st = 0;
    pid_t pid;

    jc_sems_create();
    pid = jc_spawn("spinhandler", 0);
    if (pid < 0 || !kill_wait_sem("jcready", JC_IDX, JC_WAIT_MS)) {
        test_fail("jobctl handler fixture", "child did not start");
        jc_sems_drop();
        return;
    }
    check(kill(pid, SIGTSTP) == 0, "jobctl handled SIGTSTP", "kill must succeed");
    check(jc_wait(pid, &st, WUNTRACED, 300) == 0,
          "jobctl caught SIGTSTP does not stop",
          "a caught stop signal must run its handler, not stop");
    check(kill(pid, SIGSTOP) == 0 &&
              jc_wait(pid, &st, WUNTRACED, JC_WAIT_MS) == pid && WIFSTOPPED(st),
          "jobctl SIGSTOP with a handler installed", "SIGSTOP always stops");
    (void) kill(pid, SIGCONT);
    check(jc_wait(pid, &st, WCONTINUED, JC_WAIT_MS) == pid && WIFCONTINUED(st),
          "jobctl SIGCONT with a handler installed", "SIGCONT always continues");
    kill_post("jcstop", JC_IDX);
    check(jc_wait(pid, &st, 0, JC_WAIT_MS) == pid && WIFEXITED(st) &&
              WEXITSTATUS(st) == 11,
          "jobctl handlers ran",
          "SIGTSTP handler and SIGCONT handler each ran once");
    jc_sems_drop();
}

/* Make child the foreground group, continue it, and expect it to finish with
 * status 0. The suite is then in the background; it ignores SIGTTOU (the POSIX
 * way for a background tcsetpgrp to succeed) to take the terminal back.
 */
static int jc_finish_in_foreground(int fd, pid_t pid, const char *name)
{
    int st = 0, ok;

    ok = tcsetpgrp(fd, pid) == 0 && tcgetpgrp(fd) == pid;
    check(ok, name, "the foreground group must be settable to the child's");
    (void) kill(pid, SIGCONT);
    check(jc_wait(pid, &st, WCONTINUED, JC_WAIT_MS) == pid && WIFCONTINUED(st),
          "jobctl terminal child continued", "waitpid(WCONTINUED)");
    kill_post("jcstop", JC_IDX);
    return jc_wait(pid, &st, 0, JC_WAIT_MS) == pid && WIFEXITED(st)
               ? WEXITSTATUS(st)
               : -1;
}

static void jc_take_back(int fd)
{
    struct sigaction ign, old;

    memset(&ign, 0, sizeof ign);
    ign.sa_handler = SIG_IGN;
    (void) sigaction(SIGTTOU, &ign, &old);
    check(tcsetpgrp(fd, getpgrp()) == 0 && tcgetpgrp(fd) == getpgrp(),
          "jobctl background tcsetpgrp with SIGTTOU ignored",
          "a background caller that ignores SIGTTOU may set the group");
    (void) sigaction(SIGTTOU, &old, NULL);
}

/* The controlling-terminal half. Runs only when the suite is the foreground
 * group of its controlling terminal, as when started from init or a shell.
 */
static void test_jobctl_tty(void)
{
    static const char *const names[] = {"/dev/text", "/dev/ser1"};
    char owned[16] = "";
    struct termios t, saved;
    int st = 0, fd = open("/dev/tty", O_RDWR | O_NOCTTY);
    pid_t pid, mid;
    int termios_saved;

    if (fd < 0 || !isatty(fd) || tcgetpgrp(fd) != getpgrp()) {
        char why[192];

        snprintf(why, sizeof why,
                 "tty fixtures unavailable: fd %d, isatty %d, tcgetpgrp %d, getpgrp %d, errno %d",
                 fd, fd >= 0 ? isatty(fd) : -1, fd >= 0 ? tcgetpgrp(fd) : -1,
                 (int) getpgrp(), errno);
        test_skip("jobctl tty fixtures", why);
        if (fd >= 0)
            close(fd);
        return;
    }

    /* tcsetpgrp: the group must exist in the caller's session (checked by the
     * libc call and, for a raw devctl, by the terminal server itself).
     */
    check(tcsetpgrp(fd, getpgrp()) == 0 && tcgetpgrp(fd) == getpgrp(),
          "jobctl tcsetpgrp round trip", "the foreground group must round trip");
    errno = 0;
    check(tcsetpgrp(fd, 1000000) == -1 && errno == EPERM,
          "jobctl tcsetpgrp unknown group", "EPERM for a group that is absent");
    {
        pid_t bogus[] = {1000000, 1};

        for (size_t i = 0; i < sizeof bogus / sizeof bogus[0]; i++) {
            check(devctl(fd, DEVCTL_TTY_SET_PGRP, &bogus[i], sizeof bogus[i],
                         NULL) == EPERM,
                  "jobctl raw SET_PGRP outside the session",
                  "the terminal server must refuse a foreign group itself");
        }
    }
    check(tcgetpgrp(fd) == getpgrp(), "jobctl refused SET_PGRP kept the group",
          "a refused set must not change the foreground group");

    /* A terminal known to be ours, for the session fixture. */
    for (size_t i = 0; i < sizeof names / sizeof names[0]; i++) {
        int f = open(names[i], O_RDWR | O_NOCTTY);

        if (f >= 0 && tcgetpgrp(f) == getpgrp())
            snprintf(owned, sizeof owned, "%s", names[i]);
        if (f >= 0)
            close(f);
    }
    {
        char *argv[] = {"syscall_testing", "--kill-jc", "session", owned, NULL};
        pid_t s;

        check(posix_spawn(&s, "/bin/syscall_testing", NULL, NULL, argv, NULL) ==
                      0 &&
                  waitpid(s, &st, 0) == s && WIFEXITED(st) &&
                  WEXITSTATUS(st) == 0,
              "jobctl new session (no /dev/tty, no stolen terminal)",
              "a new session must see ENXIO from /dev/tty, ENOTTY from a raw "
              "tcsetpgrp, and EPERM taking a terminal that is in use");
    }

    jc_sems_create();

    /* Background read: SIGTTIN and EINTR; foreground and continued it works. */
    pid = jc_spawn("read", 1);
    if (pid < 0 || !kill_wait_sem("jcintr", JC_IDX, JC_WAIT_MS)) {
        test_fail("jobctl background read", "child did not report EINTR");
    } else {
        check(jc_wait(pid, &st, WUNTRACED, JC_WAIT_MS) == pid &&
                  WIFSTOPPED(st) && WSTOPSIG(st) == SIGTTIN,
              "jobctl background read stops with SIGTTIN",
              "a background read must fail EINTR and stop the group");
        check(jc_finish_in_foreground(fd, pid, "jobctl tcsetpgrp to a child") ==
                  0,
              "jobctl read as foreground after SIGCONT",
              "the continued foreground child must read without error");
        jc_take_back(fd);
    }

    /* SIGTTIN blocked (also by a running handler's mask) or ignored: EIO, and
     * no stop.
     */
    pid = jc_spawn("readblock", 1);
    {
        pid_t r = pid > 0 ? jc_wait(pid, &st, WUNTRACED, JC_WAIT_MS) : -1;
        const char *what = "no change, status";
        int v = st;
        char why[96];

        if (r == pid && WIFSTOPPED(st)) {
            what = "stopped by";
            v = WSTOPSIG(st);
        } else if (r == pid && WIFEXITED(st)) {
            what = "exit";
            v = WEXITSTATUS(st);
        }
        snprintf(why, sizeof why,
                 "an ignored or blocked SIGTTIN must give EIO: %s %d", what, v);
        check(r == pid && WIFEXITED(st) && WEXITSTATUS(st) == 0,
              "jobctl background read EIO when SIGTTIN is held", why);
        if (pid > 0 && (r != pid || WIFSTOPPED(st))) {
            (void) kill(pid, SIGKILL);
            (void) jc_wait(pid, &st, 0, JC_WAIT_MS);
        }
    }

    /* Orphaned group: EIO. The middle process exits, orphaning its child. */
    jc_sems_drop();
    jc_sems_create();
    mid = jc_spawn("orphan-parent", 0);
    if (mid < 0 || !kill_wait_sem("jcspawned", JC_IDX, JC_WAIT_MS) ||
        jc_wait(mid, &st, 0, JC_WAIT_MS) != mid) {
        test_fail("jobctl orphaned group", "fixture did not start");
    } else {
        /* The orphan is not our child any more: it reports EIO on jcintr. */
        kill_post("jcgo", JC_IDX);
        check(kill_wait_sem("jcintr", JC_IDX, JC_WAIT_MS),
              "jobctl orphaned group read EIO",
              "a background read in an orphaned group must fail EIO");
    }

    /* TOSTOP: a background write stops with SIGTTOU, or goes through. */
    termios_saved = tcgetattr(fd, &saved) == 0;
    if (termios_saved) {
        pid = jc_spawn("write", 1);
        check(pid > 0 && jc_wait(pid, &st, WUNTRACED, JC_WAIT_MS) == pid &&
                  WIFEXITED(st) && WEXITSTATUS(st) == 0,
              "jobctl background write without TOSTOP",
              "a background write is allowed unless TOSTOP is set");

        t = saved;
        t.c_lflag |= TOSTOP;
        check(tcsetattr(fd, TCSANOW, &t) == 0, "jobctl set TOSTOP", "tcsetattr");
        jc_sems_drop();
        jc_sems_create();
        pid = jc_spawn("write", 1);
        if (pid < 0 || !kill_wait_sem("jcintr", JC_IDX, JC_WAIT_MS)) {
            test_fail("jobctl background write under TOSTOP", "no EINTR");
        } else {
            check(jc_wait(pid, &st, WUNTRACED, JC_WAIT_MS) == pid &&
                      WIFSTOPPED(st) && WSTOPSIG(st) == SIGTTOU,
                  "jobctl background write stops with SIGTTOU",
                  "TOSTOP: a background write must fail EINTR and stop");
            (void) kill(pid, SIGCONT);
            check(jc_wait(pid, &st, WCONTINUED, JC_WAIT_MS) == pid &&
                      WIFCONTINUED(st),
                  "jobctl background write child continued",
                  "waitpid(WCONTINUED)");
            kill_post("jcstop", JC_IDX);
            check(jc_wait(pid, &st, 0, JC_WAIT_MS) == pid && WIFEXITED(st) &&
                      WEXITSTATUS(st) == 0,
                  "jobctl background write with SIGTTOU ignored",
                  "ignoring SIGTTOU lets a background write through");
        }
        (void) tcsetattr(fd, TCSANOW, &saved);
    }
    jc_sems_drop();
    check(tcgetpgrp(fd) == getpgrp(), "jobctl foreground group restored",
          "the suite must be left as the foreground group");
    close(fd);
}

/* Authority: _PROC_JOBCTL's group operations are for the terminal server of a
 * session's controlling terminal. An ordinary process must not be able to stop
 * or signal a group, nor change a foreground group, through them.
 */
static int jc_raw(unsigned subtype, pid_t pid, int arg, int arg2,
                  struct _proc_jobctl_reply *rep)
{
    struct _proc_jobctl msg;
    struct _proc_jobctl_reply r;

    memset(&msg, 0, sizeof msg);
    msg.type = _PROC_JOBCTL;
    msg.subtype = (uint16_t) subtype;
    msg.pid = pid;
    msg.arg = arg;
    msg.arg2 = arg2;
    errno = 0;
    if (msg_sendnc(ROOTTASK_COID, &msg, sizeof msg, &r, sizeof r) == -1)
        return errno;
    if (rep)
        *rep = r;
    return 0;
}

static void test_jobctl_authority(void)
{
    struct _proc_jobctl_reply rep;
    int st = 0, ticks;
    pid_t pid;
    sem_t *tick;

    jc_sems_create();
    pid = jc_spawn("spin", 0);
    tick = kill_sem("jctick", JC_IDX, 0);
    if (pid < 0 || !kill_wait_sem("jcready", JC_IDX, JC_WAIT_MS) ||
        tick == SEM_FAILED) {
        test_fail("jobctl authority", "child did not start");
        if (pid > 0) {
            (void) kill(pid, SIGKILL);
            (void) jc_wait(pid, &st, 0, JC_WAIT_MS);
        }
        jc_sems_drop();
        return;
    }
    check(jc_raw(_PROC_JOBCTL_SIGBG, pid, SIGTTIN, 0, NULL) == EPERM,
          "jobctl SIGBG refused from a non-server",
          "only the terminal server of the session may signal a group");
    check(jc_raw(_PROC_JOBCTL_SIGFG, getpgrp(), SIGINT, 0, NULL) == ESRCH,
          "jobctl SIGFG refused from a non-server",
          "a process that does not serve the terminal must signal nobody");
    check(jc_raw(_PROC_JOBCTL_SIGFG, getpgrp(), SIGKILL, 0, NULL) == EINVAL,
          "jobctl SIGFG only the termios signals",
          "SIGFG must refuse a signal no terminal character raises");
    check(jc_raw(_PROC_JOBCTL_SETPGRP, pid, getpgrp(), 0, NULL) == ENOTTY,
          "jobctl SETPGRP refused from a non-server",
          "only the terminal server may change a foreground group");
    check(jc_raw(_PROC_JOBCTL_QUERY, pid, 0, 0, &rep) == 0 &&
              !(rep.flags & _JOBCTL_CTTY),
          "jobctl QUERY claims no terminal for a non-server",
          "a client's standing is reported only to its terminal's server");
    check(jc_raw(_PROC_JOBCTL_STATE, 0, 99, 0, NULL) == EINVAL,
          "jobctl STATE rejects an unknown event", "EINVAL");
    check(jc_raw(99, 0, 0, 0, NULL) == ENOSYS,
          "jobctl rejects an unknown subtype", "ENOSYS");

    /* None of that may have stopped the child. */
    (void) jc_ticks(tick);
    for (int i = 0; i < 5; i++)
        sleep_ms(10);
    ticks = jc_ticks(tick);
    check(ticks > 0 && jc_wait(pid, &st, WUNTRACED, 50) == 0,
          "jobctl refused requests left the child running",
          "a refused group operation must not stop or signal anyone");
    kill_post("jcstop", JC_IDX);
    (void) jc_wait(pid, &st, 0, JC_WAIT_MS);
    (void) sem_close(tick);
    jc_sems_drop();
}

void test_jobctl_stop_continue(void)
{
    test_jobctl_stop("spin", "jobctl SIGTSTP stops, waitpid(WUNTRACED)", SIGTSTP);
    test_jobctl_staged_stop("staged-exit", 1,
                            "jobctl staged stop survives an exiting handler");
    test_jobctl_staged_stop("staged-exec", 1,
                            "jobctl stop raised in a handler survives exec");
    test_jobctl_staged_stop("staged-cont", 0,
                            "jobctl SIGCONT discards a stop held by a handler");
    test_jobctl_stop("spinhard", "jobctl SIGSTOP stops a blocked process",
                     SIGTSTP);
}

static volatile sig_atomic_t chld_seen;

static void chld_count(int signo)
{
    (void) signo;
    chld_seen++;
}

static int chld_set(void (*handler)(int), int flags)
{
    struct sigaction sa;

    memset(&sa, 0, sizeof sa);
    sa.sa_handler = handler;
    sa.sa_flags = flags;
    sigemptyset(&sa.sa_mask);
    return sigaction(SIGCHLD, &sa, NULL);
}

/* SA_NOCLDSTOP: a child's stop and continue run no SIGCHLD handler, and
 * waitpid(WUNTRACED) and WCONTINUED still report both. Then the same stop
 * without the flag runs the handler, which shows the handler would have seen
 * one.
 */
static void test_sigchld_nocldstop(void)
{
    const char *name = "SA_NOCLDSTOP: no SIGCHLD for a stop or continue";
    int st = 0;
    pid_t pid, waited = -1;

    jc_sems_create();
    pid = jc_spawn("spin", 1);
    if (pid < 0 || !kill_wait_sem("jcready", JC_IDX, JC_WAIT_MS)) {
        test_fail(name, "child did not start");
        goto out;
    }
    if (chld_set(chld_count, SA_NOCLDSTOP) != 0) {
        test_fail(name, "sigaction failed");
        goto out;
    }
    chld_seen = 0;
    check(kill(pid, SIGSTOP) == 0 &&
              jc_wait(pid, &st, WUNTRACED, JC_WAIT_MS) == pid && WIFSTOPPED(st),
          "SA_NOCLDSTOP: waitpid(WUNTRACED) reports the stop",
          "the stop must still be reported to waitpid");
    check(kill(pid, SIGCONT) == 0 &&
              jc_wait(pid, &st, WCONTINUED, JC_WAIT_MS) == pid &&
              WIFCONTINUED(st),
          "SA_NOCLDSTOP: waitpid(WCONTINUED) reports the continue",
          "the continue must still be reported to waitpid");
    sleep_ms(200);
    check(chld_seen == 0, name, "the SIGCHLD handler ran for a stop or continue");

    if (chld_set(chld_count, 0) != 0) {
        test_fail(name, "sigaction failed");
        goto out;
    }
    chld_seen = 0;
    check(kill(pid, SIGSTOP) == 0 &&
              jc_wait(pid, &st, WUNTRACED, JC_WAIT_MS) == pid && WIFSTOPPED(st),
          "SIGCHLD control: the stop is reported", "waitpid must report the stop");
    for (int i = 0; i < JC_WAIT_MS / 10 && !chld_seen; i++)
        sleep_ms(10);
    check(chld_seen > 0, "SIGCHLD control: a stop runs the handler",
          "without SA_NOCLDSTOP a stop must raise SIGCHLD");
    (void) kill(pid, SIGKILL);
    waited = jc_wait(pid, &st, 0, JC_WAIT_MS);
out:
    if (pid > 0 && waited != pid && !test_kill_reap_ms(pid, &st, JC_WAIT_MS))
        test_fail(name, "child cleanup timed out or waitpid failed");
    (void) chld_set(SIG_DFL, 0);
    jc_sems_drop();
}

struct chld_waiter {
    pid_t pid;
    pid_t got;
    int err;
    int done;
};

static void *chld_wait_thread(void *arg)
{
    struct chld_waiter *w = arg;
    int st;

    w->got = waitpid(w->pid, &st, 0);
    w->err = errno;
    __atomic_store_n(&w->done, 1, __ATOMIC_RELEASE);
    return NULL;
}

/* SIGCHLD set to SIG_IGN, or SA_NOCLDWAIT, set after the spawn (it counts when
 * the child exits). With blocked, a waitpid blocked on the child fails with
 * ECHILD once it is gone; without, the child exits with nobody waiting and
 * leaves no zombie, so that a later waitpid fails with ECHILD too.
 */
static void test_sigchld_reap(const char *name,
                              void (*handler)(int),
                              int flags,
                              int blocked)
{
    /* Static: a waiter left blocked by a failure is detached, and may write
     * here after this returns.
     */
    static struct chld_waiter w;
    pthread_t thr;
    struct stat sb;
    char path[32], what[96];
    int st, gone = 0, started = 0;
    pid_t pid;

    if (__atomic_load_n(&w.pid, __ATOMIC_ACQUIRE) > 0 &&
        !__atomic_load_n(&w.done, __ATOMIC_ACQUIRE)) {
        test_fail(name, "an earlier waiter is still blocked");
        return;
    }
    memset(&w, 0, sizeof w);
    jc_sems_create();
    pid = jc_spawn("spin", 1);
    if (pid < 0 || !kill_wait_sem("jcready", JC_IDX, JC_WAIT_MS)) {
        test_fail(name, "child did not start");
        goto out;
    }
    if (chld_set(handler, flags) != 0) {
        test_fail(name, "sigaction failed");
        goto out;
    }
    if (blocked) {
        w.pid = pid;
        if (pthread_create(&thr, NULL, chld_wait_thread, &w) != 0) {
            test_fail(name, "pthread_create failed");
            goto out;
        }
        started = 1;
        snprintf(what, sizeof what, "%s: waitpid blocks while it runs", name);

        /* Blocked in roottask; the margin after it is for roottask to queue the
         * wait, which no state shows, so that the reap below finds it queued
         * rather than failing a later wait at its start. It makes that likely,
         * not certain: a wait that comes after the reap fails with ECHILD at
         * its start and passes too.
         */
        check(test_thread_blocked(thr, STATE_REPLY) &&
                  !__atomic_load_n(&w.done, __ATOMIC_ACQUIRE),
              what, "waitpid must block in roottask while the child runs");
        sleep_ms(100);
    }

    kill_post("jcstop", JC_IDX);
    snprintf(path, sizeof path, "/proc/%d", (int) pid);
    for (int i = 0; i < JC_WAIT_MS / 10 && !gone; i++) {
        gone = stat(path, &sb) != 0 && errno == ENOENT;
        if (!gone)
            sleep_ms(10);
    }
    if (blocked) {
        for (int i = 0; i < JC_WAIT_MS / 10 &&
                        !__atomic_load_n(&w.done, __ATOMIC_ACQUIRE);
             i++)
            sleep_ms(10);
        snprintf(what, sizeof what, "%s: the blocked waitpid fails with ECHILD",
                 name);
        check(__atomic_load_n(&w.done, __ATOMIC_ACQUIRE) && w.got == -1 &&
                  w.err == ECHILD,
              what, "a waitpid blocked on the child must fail with ECHILD");
    } else {
        snprintf(what, sizeof what, "%s: no zombie in /proc", name);
        check(gone, what, "the child must leave no zombie in /proc");
        snprintf(what, sizeof what, "%s: a later waitpid fails with ECHILD",
                 name);
        errno = 0;
        check(waitpid(pid, &st, WNOHANG) == -1 && errno == ECHILD, what,
              "waitpid for the reaped child must fail with ECHILD");
    }
out:
    (void) chld_set(SIG_DFL, 0);
    if (started) {
        if (__atomic_load_n(&w.done, __ATOMIC_ACQUIRE))
            (void) pthread_join(thr, NULL);
        else
            (void) pthread_detach(thr);
    }
    if (pid > 0 && !gone)
        (void) test_kill_reap_ms(pid, &st, JC_WAIT_MS);
    jc_sems_drop();
}

static void test_sigchld_flags(void)
{
    test_sigchld_nocldstop();
    test_sigchld_reap("SIGCHLD SIG_IGN", SIG_IGN, 0, 0);
    test_sigchld_reap("SIGCHLD SIG_IGN", SIG_IGN, 0, 1);
    test_sigchld_reap("SA_NOCLDWAIT", chld_count, SA_NOCLDWAIT, 0);
    test_sigchld_reap("SA_NOCLDWAIT", chld_count, SA_NOCLDWAIT, 1);
}

static void test_jobctl(void)
{
    test_sigchld_flags();
    test_jobctl_stop_continue();
    test_jobctl_handler();
    test_jobctl_authority();
    test_jobctl_tty();
}

static void test_kill_cross_uid(void)
{
    char a[16], b[16];
    char *argv[] = {"syscall_testing", "--kill-sender", a, b, NULL};
    pid_t root_v, user_v, sender;
    int status = -1;

    root_v = kill_spawn(0, 0, -1);
    user_v = kill_spawn(1, KILL_UID, -1);
    if (root_v < 0 || user_v < 0 || !kill_wait_sem("ready", 0, 5000) ||
        !kill_wait_sem("ready", 1, 5000)) {
        test_fail("kill_cross_uid fixture", "victims did not start");
        return;
    }
    snprintf(a, sizeof a, "%d", (int) root_v);
    snprintf(b, sizeof b, "%d", (int) user_v);
    if (posix_spawn(&sender, "/bin/syscall_testing", NULL, NULL, argv, NULL)) {
        test_fail("kill_cross_uid spawn", strerror(errno));
        return;
    }
    check(waitpid(sender, &status, 0) == sender && WIFEXITED(status) &&
              WEXITSTATUS(status) == 0,
          "kill_cross_uid sender checks (EPERM, sig0, EINVAL, ESRCH, broadcast)",
          "an unprivileged sender must be refused cross-uid kill and signal 0");
    check(kill_wait_sem("ack", 1, 3000), "kill_broadcast_unpriv reaches same uid",
          "broadcast must reach the uid-1000 victim");
    check(kill_reap(0, root_v) == 0, "kill_broadcast_unpriv spares root",
          "the root victim must not run a handler");
    check(kill_reap(1, user_v) == 10, "kill_broadcast_unpriv same-uid once",
          "the uid-1000 victim must run SIGUSR1 exactly once");
    kill_cleanup(0, 1);
}

static void test_kill_pgrp(void)
{
    pid_t leader;

    /* The parent creates every semaphore; the leader spawns members 3 and 4. */
    for (int i = 3; i <= 4; i++) {
        kill_sem_create("ready", i);
        kill_sem_create("ack", i);
        kill_sem_create("stop", i);
        kill_sem_create("go", i);
    }
    leader = kill_spawn(2, 0, -2);
    if (leader < 0 || !kill_wait_sem("ready", 2, 5000) ||
        !kill_wait_sem("ready", 3, 5000) || !kill_wait_sem("ready", 4, 5000)) {
        char why[48];

        snprintf(why, sizeof why, "group did not start (leader rc %d)",
                 kill_reap(2, leader));
        test_fail("kill_pgrp fixture", why);
        kill_cleanup(2, 4);
        return;
    }
    check(kill(-leader, SIGUSR1) == 0, "kill_pgrp kill(-pgrp)", "must deliver");
    check(killpg(leader, SIGUSR1) == 0, "killpg_basic", "must deliver");
    for (int i = 2; i <= 4; i++)
        check(kill_wait_sem("ack", i, 3000) && kill_wait_sem("ack", i, 3000),
              "kill_pgrp member acknowledged twice", "missing delivery");
    /* kill(0, SIGUSR2) from the leader reaches the whole group. */
    kill_post("go", 2);
    for (int i = 2; i <= 4; i++)
        check(kill_wait_sem("ack", i, 3000), "kill_zero member acknowledged",
              "kill(0) must reach every group member");
    check(kill_reap(2, leader) == 21,
          "kill_pgrp exactly once per signal, all three members",
          "each member: two SIGUSR1 and one SIGUSR2");
    kill_cleanup(2, 4);
}


/* siginfo sender and handler priority */

static volatile pid_t si_got_pid;
static volatile int si_got_code;
static volatile int si_got_prio[2];
static volatile sig_atomic_t si_hits;

static void si_handler(int sig, siginfo_t *si, void *ctx)
{
    struct sched_param sp;
    int pol;

    (void) sig;
    (void) ctx;
    si_got_pid = si->si_pid;
    si_got_code = si->si_code;
    if (pthread_getschedparam(pthread_self(), &pol, &sp) == 0 && si_hits < 2)
        si_got_prio[si_hits] = sp.sched_priority;
    si_hits++;
}

static int si_install(void)
{
    struct sigaction sa;

    memset(&sa, 0, sizeof sa);
    sa.sa_sigaction = si_handler;
    sa.sa_flags = SA_SIGINFO;
    return sigaction(SIGUSR1, &sa, NULL);
}

static void si_wait(int hits)
{
    for (int i = 0; i < 500 && si_hits < hits; i++)
        sleep_ms(10);
}

/* Child fixtures. --kill-sigsender pid: signal pid once and exit.
 * --kill-sigprio: install the SA_SIGINFO handler, announce ready, wait for two
 * signals, and exit 0 only if the handler ran at this process's own priority
 * both times (20, set by the spawner).
 */
static int si_sender(pid_t target)
{
    return kill(target, SIGUSR1) == 0 ? 0 : 1;
}

static int si_prio_child(void)
{
    sem_t *ready = kill_sem("sigready", 0, 0), *ack = kill_sem("sigack", 0, 0);

    if (ready == SEM_FAILED || ack == SEM_FAILED || si_install() != 0)
        return 100;
    (void) sem_post(ready);
    for (int n = 1; n <= 2; n++) {
        si_wait(n);
        (void) sem_post(ack);
    }
    if (si_hits != 2 || si_got_prio[0] != 20 || si_got_prio[1] != 20)
        printf("signal priority: hits=%d observed=%d,%d\n", (int) si_hits,
               (int) si_got_prio[0], (int) si_got_prio[1]);
    return si_hits == 2 && si_got_prio[0] == 20 && si_got_prio[1] == 20
               ? 0
               : 1 + (si_got_prio[0] != 20) + 2 * (si_got_prio[1] != 20);
}

static pid_t si_spawn(const char *flag, const char *arg, int prio)
{
    char *argv[] = {"syscall_testing", (char *) flag, (char *) arg, NULL};
    posix_spawnattr_t attr;
    struct sched_param sp = {.sched_priority = prio};
    pid_t pid;
    int rc;

    posix_spawnattr_init(&attr);
    if (prio) {
        posix_spawnattr_setschedpolicy(&attr, SCHED_FIFO);
        posix_spawnattr_setschedparam(&attr, &sp);
        posix_spawnattr_setflags(
            &attr, POSIX_SPAWN_SETSCHEDULER | POSIX_SPAWN_SETSCHEDPARAM);
    }
    rc = posix_spawn(&pid, "/bin/syscall_testing", NULL, &attr, argv, NULL);
    posix_spawnattr_destroy(&attr);
    return rc == 0 ? pid : -1;
}

static void test_si_raise(void)
{
    si_hits = 0;
    check(si_install() == 0, "si_raise install", "sigaction failed");
    (void) raise(SIGUSR1);
    check(si_hits == 1 && si_got_pid == getpid() && si_got_code == SI_USER,
          "si_raise: si_pid is the raiser, si_code SI_USER", "wrong siginfo");
}

static void test_si_pid_large(void)
{
    pid_t child;
    int status;

    /* Pids advance by 4096 per exit, so after a few spawns they exceed 2^15
     * (the old encoding kept 16 bits of sender pid).
     */
    for (int i = 0; i < 10; i++) {
        char *argv[] = {"true", NULL};
        pid_t p;

        if (posix_spawn(&p, "/bin/true", NULL, NULL, argv, NULL) == 0)
            (void) waitpid(p, &status, 0);
    }
    si_hits = 0;
    si_got_pid = 0;
    check(si_install() == 0, "si_pid_large install", "sigaction failed");
    char arg[16];

    snprintf(arg, sizeof arg, "%d", (int) getpid());
    child = si_spawn("--kill-sigsender", arg, 0);
    if (child < 0) {
        test_fail("si_pid_large spawn", strerror(errno));
        return;
    }
    (void) waitpid(child, &status, 0);
    si_wait(1);
    check(si_hits == 1 && si_got_pid == child && child > 0x7fff,
          "si_pid_large: si_pid equals a sender pid above 2^15",
          "sender pid was truncated or lost");
}

void test_sigthread_prio_stable(void)
{
    pid_t child;
    int status = -1;

    int ceiling = sched_get_priority_max(SCHED_FIFO);
    if (ceiling > 0) {
        struct sched_param param = {.sched_priority = ceiling + 1};
        posix_spawnattr_t attr;
        char *argv[] = {"true", NULL};
        posix_spawnattr_init(&attr);
        posix_spawnattr_setschedpolicy(&attr, SCHED_FIFO);
        posix_spawnattr_setschedparam(&attr, &param);
        posix_spawnattr_setflags(&attr, POSIX_SPAWN_SETSCHEDULER);
        int rc = posix_spawn(&child, "/bin/true", NULL, &attr, argv, NULL);
        if (rc == 0)
            (void) waitpid(child, NULL, 0);
        posix_spawnattr_destroy(&attr);
        check(rc == EPERM, "spawn refuses priority above the caller's ceiling",
              "the loader must apply the final image and caller limits");
    }
    kill_sem_create("sigready", 0);
    kill_sem_create("sigack", 0);
    child = si_spawn("--kill-sigprio", "x", 20);
    if (child < 0 || !kill_wait_sem("sigready", 0, 5000)) {
        test_fail("sigthread_prio_stable fixture", "child did not start");
        return;
    }
    (void) kill(child, SIGUSR1);
    (void) kill_wait_sem("sigack", 0, 3000);
    (void) kill(child, SIGUSR1);
    (void) kill_wait_sem("sigack", 0, 3000);
    check(waitpid(child, &status, 0) == child && WIFEXITED(status) &&
              WEXITSTATUS(status) == 0,
          "sigthread_prio_stable: handler stays at FIFO/20 on both deliveries",
          "handler priority changed after a signal");
    kill_sem_drop("sigready", 0);
    kill_sem_drop("sigack", 0);
}

/* caught signal interrupts a blocked call with EINTR (Q35) */

enum eintr_kind {
    EK_READ,
    EK_NANOSLEEP,
    EK_CLOCK_NANOSLEEP,
    EK_SLEEP,
    EK_SEM,
    EK_COND,
    EK_WAITPID,
    EK_POLL,
    EK_POLL_SLEEP /* poll with no descriptor: a plain timed wait */
};

static struct {
    int kind;
    int fds[2];
    sem_t sem;
    pthread_mutex_t mu;
    pthread_cond_t cv;
    pid_t child;
    volatile int started;
    volatile int done;
    volatile long ret;
    volatile int err;
    volatile long rem_ns; /* nanosleep remainder, -1 when not reported */
    volatile unsigned sleep_rem;
    volatile char byte;
    int poll_ms; /* EK_POLL and EK_POLL_SLEEP timeout */
} ej;

static volatile sig_atomic_t eintr_hits;

static void eintr_handler(int sig)
{
    (void) sig;
    eintr_hits++;
}

static void eintr_install(int flags)
{
    struct sigaction sa;

    memset(&sa, 0, sizeof sa);
    sa.sa_handler = eintr_handler;
    sa.sa_flags = flags;
    (void) sigaction(SIGUSR1, &sa, NULL);
    eintr_hits = 0;
}

static void eintr_uninstall(void)
{
    struct sigaction sa;

    memset(&sa, 0, sizeof sa);
    sa.sa_handler = SIG_DFL;
    (void) sigaction(SIGUSR1, &sa, NULL);
}

static void *eintr_worker(void *arg)
{
    struct timespec ts = {.tv_sec = 30}, rem = {0, 0};
    char b = 0;

    (void) arg;
    ej.started = 1;
    errno = 0;
    switch (ej.kind) {
    case EK_READ:
        ej.ret = read(ej.fds[0], &b, 1);
        ej.byte = b;
        break;
    case EK_NANOSLEEP:
        ej.ret = nanosleep(&ts, &rem);
        ej.rem_ns = (long) rem.tv_sec * 1000000000L + rem.tv_nsec;
        break;
    case EK_CLOCK_NANOSLEEP: /* returns the error number; errno stays 0 */
        ej.ret = clock_nanosleep(CLOCK_MONOTONIC, 0, &ts, &rem);
        ej.rem_ns = (long) rem.tv_sec * 1000000000L + rem.tv_nsec;
        break;
    case EK_SLEEP:
        ej.sleep_rem = sleep(30);
        ej.ret = 0;
        break;
    case EK_SEM:
        ej.ret = sem_wait(&ej.sem);
        break;
    case EK_COND:
        pthread_mutex_lock(&ej.mu);
        ej.ret = pthread_cond_wait(&ej.cv, &ej.mu);
        pthread_mutex_unlock(&ej.mu);
        break;
    case EK_WAITPID:
        ej.ret = waitpid(ej.child, NULL, 0);
        break;
    case EK_POLL: {
        struct pollfd pfd = {.fd = ej.fds[0], .events = POLLIN};

        ej.ret = poll(&pfd, 1, ej.poll_ms);
        break;
    }
    case EK_POLL_SLEEP:
        ej.ret = poll(NULL, 0, ej.poll_ms);
        break;
    }
    ej.err = errno;
    __atomic_store_n(&ej.done, 1, __ATOMIC_RELEASE);
    return NULL;
}

static int eintr_wait_done(int ms)
{
    for (int i = 0; i < ms / 10 && !__atomic_load_n(&ej.done, __ATOMIC_ACQUIRE);
         i++)
        sleep_ms(10);
    return __atomic_load_n(&ej.done, __ATOMIC_ACQUIRE);
}

/* The state a worker of the given kind blocks in: a pipe read and waitpid wait
 * for a server's reply, the others in the kernel's own wait.
 */
static int eintr_state(int kind)
{
    switch (kind) {
    case EK_NANOSLEEP:
    case EK_CLOCK_NANOSLEEP:
    case EK_SLEEP:
    case EK_POLL_SLEEP:
        return STATE_NANOSLEEP;
    case EK_SEM:
        return STATE_SEM;
    case EK_COND:
        return STATE_CONDVAR;
    case EK_POLL:
        return STATE_RECEIVE;
    default:
        return STATE_REPLY;
    }
}

/* Start a worker of the given kind and wait until it is blocked in the call. A
 * fixed pause used to stand in for that wait, and a worker a loaded host held
 * off longer took the signal before it blocked: the handler ran, nothing was
 * interrupted, and the worker then blocked for good.
 */
static pthread_t eintr_start(int kind)
{
    pthread_t t;

    ej.started = 0;
    ej.done = 0;
    ej.ret = 0;
    ej.err = 0;
    ej.byte = 0;
    ej.sleep_rem = 0;
    ej.kind = kind;
    ej.rem_ns = -1;
    if (pthread_create(&t, NULL, eintr_worker, NULL) != 0)
        return 0;
    for (int i = 0; i < 100 && !ej.started; i++)
        sleep_ms(10);
    if (!test_thread_blocked(t, eintr_state(kind)))
        printf("eintr fixture: worker of kind %d not seen blocked in state %d\n",
               kind, eintr_state(kind));
    return t;
}

static void eintr_reset_pipe(void)
{
    ej.fds[0] = ej.fds[1] = -1;
    (void) pipe(ej.fds);
}

static void eintr_close_pipe(void)
{
    close(ej.fds[0]);
    close(ej.fds[1]);
}

static void test_eintr_read_pipe(void)
{
    pthread_t t;

    eintr_reset_pipe();
    eintr_install(0);
    t = eintr_start(EK_READ);
    check(t != 0, "eintr_read_pipe fixture", "pthread_create failed");
    (void) kill(getpid(), SIGUSR1);
    check(eintr_wait_done(2000) && ej.ret == -1 && ej.err == EINTR,
          "eintr_read_pipe: caught SIGUSR1 breaks read() with EINTR",
          "read() was not interrupted");
    check(eintr_hits == 1, "eintr_read_pipe: handler ran once", "handler count");
    if (!ej.done)
        (void) write(ej.fds[1], "x", 1);
    if (t)
        pthread_join(t, NULL);
    eintr_uninstall();
    eintr_close_pipe();
}

/* A sleep is never restarted, so any caught signal ends it, a handler with
 * SA_RESTART too, as POSIX has it for nanosleep, clock_nanosleep and sleep.
 * Each sleeps 30 s and is signalled 100 ms after it blocked: about 29.9 s are
 * left (sleep: 29 whole seconds).
 */
static void test_eintr_nanosleep(void)
{
    static const int flags[] = {0, SA_RESTART};
    pthread_t t;

    for (unsigned f = 0; f < sizeof flags / sizeof flags[0]; f++) {
        const char *restart = flags[f] ? " under SA_RESTART" : "";
        char name[96];

        eintr_install(flags[f]);
        t = eintr_start(EK_NANOSLEEP);
        sleep_ms(100);
        (void) kill(getpid(), SIGUSR1);
        snprintf(name, sizeof name, "eintr_nanosleep: nanosleep()%s returns EINTR",
                 restart);
        check(eintr_wait_done(2000) && ej.ret == -1 && ej.err == EINTR, name,
              "not interrupted");
        if (t)
            pthread_join(t, NULL);
        snprintf(name, sizeof name,
                 "eintr_nanosleep: nanosleep()%s leaves about 29.9 s", restart);
        check(ej.rem_ns > 29000000000L && ej.rem_ns < 29950000000L, name,
              "bad remainder");

        t = eintr_start(EK_CLOCK_NANOSLEEP);
        sleep_ms(100);
        (void) kill(getpid(), SIGUSR1);
        snprintf(name, sizeof name,
                 "eintr_nanosleep: clock_nanosleep()%s returns EINTR", restart);
        check(eintr_wait_done(2000) && ej.ret == EINTR, name, "not interrupted");
        if (t)
            pthread_join(t, NULL);
        snprintf(name, sizeof name,
                 "eintr_nanosleep: clock_nanosleep()%s leaves about 29.9 s",
                 restart);
        check(ej.rem_ns > 29000000000L && ej.rem_ns < 29950000000L, name,
              "bad remainder");

        t = eintr_start(EK_SLEEP);
        sleep_ms(100);
        (void) kill(getpid(), SIGUSR1);
        snprintf(name, sizeof name,
                 "eintr_sleep: sleep()%s returns the 29 unslept seconds", restart);
        check(eintr_wait_done(2000) && ej.sleep_rem == 29, name,
              "sleep() was not interrupted, or the count is off");
        if (t)
            pthread_join(t, NULL);
        eintr_uninstall();
    }
}

static void test_eintr_sem_wait(void)
{
    pthread_t t;

    (void) sem_init(&ej.sem, 0, 0);
    eintr_install(0);
    t = eintr_start(EK_SEM);
    (void) kill(getpid(), SIGUSR1);
    check(eintr_wait_done(2000) && ej.ret == -1 && ej.err == EINTR,
          "eintr_sem_wait: sem_wait() returns EINTR", "not interrupted");
    if (!ej.done)
        (void) sem_post(&ej.sem);
    if (t)
        pthread_join(t, NULL);
    eintr_uninstall();
    (void) sem_destroy(&ej.sem);
}

/* pthread_cond_wait never reports EINTR: the interrupt is a spurious wakeup. */
static void test_eintr_cond_wait(void)
{
    pthread_t t;

    pthread_mutex_init(&ej.mu, NULL);
    pthread_cond_init(&ej.cv, NULL);
    eintr_install(0);
    t = eintr_start(EK_COND);
    (void) kill(getpid(), SIGUSR1);
    check(eintr_wait_done(2000) && ej.ret == 0,
          "eintr_cond_wait: spurious wakeup returns 0, not EINTR",
          "cond_wait stayed blocked or returned an error");
    if (!ej.done) {
        pthread_mutex_lock(&ej.mu);
        pthread_cond_signal(&ej.cv);
        pthread_mutex_unlock(&ej.mu);
    }
    if (t)
        pthread_join(t, NULL);
    eintr_uninstall();
}

/* A plain poll() waits on a private channel for readiness pulses: a caught
 * signal must still end it with EINTR, with no timeout and with one, and so
 * must it end a poll with no descriptor, which is a plain timed wait. poll is
 * never restarted, so a handler with SA_RESTART ends either.
 */
static void test_eintr_poll(void)
{
    static const struct {
        int kind, timeout;
    } legs[] = {{EK_POLL, -1}, {EK_POLL, 30000}, {EK_POLL_SLEEP, 30000}};
    static const int flags[] = {0, SA_RESTART};
    pthread_t t;

    for (unsigned f = 0; f < sizeof flags / sizeof flags[0]; f++) {
        for (unsigned i = 0; i < sizeof legs / sizeof legs[0]; i++) {
            const char *restart = flags[f] ? " under SA_RESTART" : "";
            char name[96];

            eintr_reset_pipe();
            eintr_install(flags[f]);
            ej.poll_ms = legs[i].timeout;
            t = eintr_start(legs[i].kind);
            (void) kill(getpid(), SIGUSR1);
            if (legs[i].kind == EK_POLL_SLEEP)
                snprintf(name, sizeof name,
                         "eintr_poll: poll with no descriptor%s returns EINTR",
                         restart);
            else
                snprintf(name, sizeof name,
                         "eintr_poll: poll(timeout %d)%s returns EINTR",
                         legs[i].timeout, restart);
            check(eintr_wait_done(2000) && ej.ret == -1 && ej.err == EINTR,
                  name, "not interrupted");
            if (!ej.done)
                (void) write(ej.fds[1], "x", 1);
            if (t)
                pthread_join(t, NULL);
            eintr_uninstall();
            eintr_close_pipe();
        }
    }
}

/* SA_RESTART: the handler runs but the read keeps blocking and later gets data.
 */
static void test_restart_read(void)
{
    pthread_t t;

    eintr_reset_pipe();
    eintr_install(SA_RESTART);
    t = eintr_start(EK_READ);
    (void) kill(getpid(), SIGUSR1);
    for (int i = 0; i < 20 && eintr_hits == 0; i++)
        sleep_ms(10);
    check(eintr_hits == 1 && !ej.done,
          "restart_read: SA_RESTART handler ran and read() kept blocking",
          "read() returned early");
    (void) write(ej.fds[1], "z", 1);
    check(eintr_wait_done(2000) && ej.ret == 1 && ej.byte == 'z',
          "restart_read: read() later returns the data", "wrong result");
    if (t)
        pthread_join(t, NULL);
    eintr_uninstall();
    eintr_close_pipe();
}

/* A blocked signal is not delivered, so its waiter is not interrupted until the
 * signal is unblocked. (The mask is process-wide, see pthread-sigmask.c.)
 */
static void test_eintr_masked_thread(void)
{
    pthread_t t;
    sigset_t set;

    sigemptyset(&set);
    sigaddset(&set, SIGUSR1);
    eintr_reset_pipe();
    eintr_install(0);
    (void) sigprocmask(SIG_BLOCK, &set, NULL);
    t = eintr_start(EK_READ);
    (void) kill(getpid(), SIGUSR1);
    for (int i = 0; i < 10; i++)
        sleep_ms(10);
    check(!ej.done && eintr_hits == 0,
          "eintr_masked_thread: a blocked signal does not interrupt the waiter",
          "waiter was interrupted while the signal was blocked");
    (void) sigprocmask(SIG_UNBLOCK, &set, NULL);
    check(eintr_wait_done(2000) && ej.ret == -1 && ej.err == EINTR,
          "eintr_masked_thread: unblocking delivers it and interrupts the waiter",
          "waiter not interrupted after unblock");
    if (!ej.done)
        (void) write(ej.fds[1], "x", 1);
    if (t)
        pthread_join(t, NULL);
    eintr_uninstall();
    eintr_close_pipe();
}

/* One signal interrupts one waiter: the lowest tid. */
static int one_fds[2];
static int one_entered[2], one_ret[2], one_err[2], one_done[2];

static void *eintr_one_reader(void *arg)
{
    long i = (long) arg;
    char b;

    errno = 0;
    __atomic_store_n(&one_entered[i], 1, __ATOMIC_RELEASE);
    one_ret[i] = (int) read(one_fds[0], &b, 1);
    one_err[i] = errno;
    __atomic_store_n(&one_done[i], 1, __ATOMIC_RELEASE);
    return NULL;
}

static int one_wait_done(int i)
{
    for (int n = 0;
         n < 200 && !__atomic_load_n(&one_done[i], __ATOMIC_ACQUIRE); n++)
        sleep_ms(10);
    return __atomic_load_n(&one_done[i], __ATOMIC_ACQUIRE);
}

static void one_cleanup_reason(char *detail, size_t size, const char *fmt, ...)
{
    size_t used = strlen(detail);
    va_list ap;

    if (used && used + 2 < size) {
        detail[used++] = ',';
        detail[used++] = ' ';
    }
    va_start(ap, fmt);
    vsnprintf(detail + used, size - used, fmt, ap);
    va_end(ap);
}

static int eintr_one_child(int report_fd)
{
    struct sigaction sa = {.sa_handler = eintr_handler}, old;
    pthread_t t[2] = {0};
    int started = 0, done[2] = {0}, low = -1;
    int sent = -1, send_err = 0;
    bool close_before_join;
    char detail[512] = "";

    if (pipe(one_fds) != 0) {
        snprintf(detail, sizeof detail, "pipe errno=%d", errno);
        goto report;
    }
    bool installed = sigaction(SIGUSR1, &sa, &old) == 0;
    if (!installed) {
        snprintf(detail, sizeof detail, "sigaction errno=%d", errno);
        goto release_readers;
    }
    eintr_hits = 0;
    for (long i = 0; i < 2; i++) {
        one_entered[i] = one_done[i] = 0;
        int rc = pthread_create(&t[i], NULL, eintr_one_reader, (void *) i);
        if (rc != 0) {
            snprintf(detail, sizeof detail, "reader %ld create=%d started=%d",
                     i, rc, started);
            goto release_readers;
        }
        started++;
        for (int n = 0;
             n < 200 && !__atomic_load_n(&one_entered[i], __ATOMIC_ACQUIRE);
             n++)
            sleep_ms(10);

        /* After the marker the worker's only request is read's registered
         * _IO_READ. The empty pipe holds that reply until signal or cleanup.
         */
        if (!__atomic_load_n(&one_entered[i], __ATOMIC_ACQUIRE) ||
            !test_thread_blocked(t[i], STATE_REPLY)) {
            snprintf(detail, sizeof detail,
                     "reader %ld tid=%d entered=%d reply not observed", i, t[i],
                     __atomic_load_n(&one_entered[i], __ATOMIC_ACQUIRE));
            goto release_readers;
        }
    }

    low = t[0] < t[1] ? 0 : 1;

    /* Self-kill runs the handler and attempts the interrupt before returning.
     * The selected reader can still need CPU time to publish its result.
     */
    sent = kill(getpid(), SIGUSR1);
    send_err = sent < 0 ? errno : 0;
    (void) one_wait_done(low);
    for (int i = 0; i < 2; i++)
        done[i] = __atomic_load_n(&one_done[i], __ATOMIC_ACQUIRE);
    if (sent != 0 || eintr_hits != 1 || !done[low] || done[1 - low] ||
        one_ret[low] != -1 || one_err[low] != EINTR)
        snprintf(detail, sizeof detail,
                 "low tid=%d kill=%d errno=%d hits=%d, "
                 "tid=%d done=%d, tid=%d done=%d before EOF",
                 t[low], sent, send_err, (int) eintr_hits, t[0], done[0], t[1],
                 done[1]);

release_readers:
    /* Give each started reader time to finish after last-writer close. If EOF
     * fails to release one, close_dup can release its queued read.
     */
    close_before_join = close(one_fds[1]) != 0;
    if (close_before_join) {
        one_cleanup_reason(detail, sizeof detail, "writer close errno=%d", errno);
    } else {
        for (int i = 0; i < started; i++) {
            if (!one_wait_done(i)) {
                one_cleanup_reason(detail, sizeof detail,
                                   "tid=%d timed out after writer close", t[i]);
                close_before_join = true;
            }
        }
    }
    if (close_before_join && close(one_fds[0]) != 0)
        one_cleanup_reason(detail, sizeof detail, "reader close errno=%d", errno);
    for (int i = 0; i < started; i++) {
        /* Process exit owns any reader still outstanding. Its static result
         * slot stays live and this child opens no fds after fallback close.
         */
        if (!one_wait_done(i)) {
            one_cleanup_reason(detail, sizeof detail,
                               "outstanding tid=%d after reader close", t[i]);
            continue;
        }
        int rc = pthread_join(t[i], NULL);
        if (rc != 0)
            one_cleanup_reason(detail, sizeof detail,
                               "tid=%d join=%d, result unavailable", t[i], rc);
        else if (i != low && one_ret[i] != 0)
            one_cleanup_reason(detail, sizeof detail,
                               "tid=%d expected EOF, read=%d errno=%d", t[i],
                               one_ret[i], one_err[i]);
        else if (i == low && done[low] &&
                 (one_ret[i] != -1 || one_err[i] != EINTR))
            one_cleanup_reason(detail, sizeof detail,
                               "tid=%d expected EINTR, read=%d errno=%d", t[i],
                               one_ret[i], one_err[i]);
    }
    if (!close_before_join && close(one_fds[0]) != 0)
        one_cleanup_reason(detail, sizeof detail, "reader close errno=%d", errno);
    if (installed && sigaction(SIGUSR1, &old, NULL) != 0)
        one_cleanup_reason(detail, sizeof detail, "restore sigaction errno=%d",
                           errno);
report:
    if (!detail[0])
        return 0;
    (void) write(report_fd, detail, strlen(detail));
    return 1;
}

static void test_eintr_one_waiter(void)
{
    const char *name =
        "eintr_one_waiter: only the lowest-tid waiter returns EINTR";
    char fd[16], detail[512] = "";
    char *argv[] = {"syscall_testing", "--kill-eintr-one", fd, NULL};
    int report[2], status;
    pid_t child;

    if (pipe(report) != 0) {
        test_fail(name, "report pipe failed");
        return;
    }
    snprintf(fd, sizeof fd, "%d", report[1]);
    int rc = posix_spawn(&child, "/bin/syscall_testing", NULL, NULL, argv, NULL);
    close(report[1]);
    pid_t waited = -1;
    if (rc == 0) {
        do {
            waited = waitpid(child, &status, 0);
        } while (waited < 0 && errno == EINTR);
    }
    if (rc != 0)
        snprintf(detail, sizeof detail, "spawn=%d", rc);
    else if (waited != child)
        snprintf(detail, sizeof detail, "waitpid errno=%d", errno);
    else if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        if (read(report[0], detail, sizeof detail - 1) <= 0)
            snprintf(detail, sizeof detail, "child status=%#x", (unsigned) status);
    }
    close(report[0]);
    check(!detail[0], name, detail);
}

/* waitpid() blocked on a live child (a _PROC_WAIT message to roottask). */
static void test_eintr_waitpid(void)
{
    pthread_t t;
    pid_t child = kill_spawn(7, 0, -1);

    if (child < 0 || !kill_wait_sem("ready", 7, 5000)) {
        test_fail("eintr_waitpid fixture", "child did not start");
        kill_cleanup(7, 7);
        return;
    }
    eintr_install(0);
    ej.child = child;
    t = eintr_start(EK_WAITPID);
    (void) kill(getpid(), SIGUSR1);
    check(eintr_wait_done(2000) && ej.ret == -1 && ej.err == EINTR,
          "eintr_waitpid: waitpid() returns EINTR", "not interrupted");
    (void) kill_reap(7, child);
    if (t)
        pthread_join(t, NULL);
    eintr_uninstall();
    kill_cleanup(7, 7);
}

/* waitpid() whose thread is destroyed while it waits: the destroy ends the
 * wait (an unblock, queued from the thread's reserve, which roottask answers
 * before the thread dies). When the child is killed, the dead waiter must not
 * take its status; the child stays a zombie for the next waitpid.
 */
static void *waitpid_parked(void *arg)
{
    int st;

    (void) waitpid(*(pid_t *) arg, &st, 0);
    return NULL;
}

static void test_waitpid_destroyed_waiter(void)
{
    static const char name[] = "waitpid: a destroyed waiter leaves the status";
    char *argv[] = {"sleep", "30", NULL};
    pthread_t t;
    pid_t child;
    void *ret;
    int st = -1;

    if (posix_spawn(&child, "/bin/sleep", NULL, NULL, argv, NULL) != 0) {
        test_fail(name, "spawn /bin/sleep failed");
        return;
    }
    if (pthread_create(&t, NULL, waitpid_parked, &child) != 0) {
        test_fail(name, "pthread_create failed");
        (void) kill(child, SIGKILL);
        (void) test_waitpid(child, &st);
        return;
    }
    if (!test_thread_blocked(t, STATE_REPLY) ||
        thread_destroy_r((int) t, -1, NULL) != EOK) {
        test_fail(name, "the waiter did not block or could not be destroyed");
        (void) kill(child, SIGKILL);
        (void) pthread_join(t, &ret);
        (void) test_waitpid(child, &st);
        return;
    }

    /* The child ends only now, after the destroy: a short sleep could end first
     * on a loaded host, and the waiter take the status while alive.
     */
    (void) pthread_join(t, &ret);
    (void) kill(child, SIGKILL);
    check(test_waitpid_ms(child, &st, 5000) && WIFSIGNALED(st) &&
              WTERMSIG(st) == SIGKILL,
          name, "the child's status was lost");
}

/* --waitpid-reused-waiter: a thread that reuses a destroyed waiter's number
 * has its rcvid on the same connection, but not its request. A destroy tells
 * roottask (an unblock), which ends the wait. A notice that could not be
 * queued (fail-unblock: no receiver waiting and the pool exhausted) would end
 * the thread at once and leave its wait for child A queued, to answer the new
 * thread's wait for child B when A ends; a thread's reserved notice is always
 * queued. So the new thread still waits once A is killed, A is left a zombie,
 * and B's end reaches the new thread. Return value: TC_EXIT_SKIP without fault
 * injection, else 0.
 */
static pid_t reused_child_b;
static pthread_t reused_tid;
static atomic_int reused_got = -2, reused_go;
static int reused_status;

/* Once let go (reused_go), the thread with the destroyed waiter's number
 * (reused_tid) waits for B; any other ends.
 */
static void *waitpid_reused(void *arg)
{
    (void) arg;
    while (!atomic_load(&reused_go))
        sleep_ms(1);
    if (pthread_self() == reused_tid)
        atomic_store(&reused_got,
                     (int) waitpid(reused_child_b, &reused_status, 0));
    return NULL;
}

int waitpid_reused_waiter(void)
{
    static const char name[] =
        "waitpid: a destroyed waiter's queued wait does not answer its tid's "
        "next";
    static const char *const key = "roottask.wait_entries";
    char *argv[] = {"sleep", "30", NULL};
    char detail[160], pidarg[16];
    pthread_t t, t2, filler[50];
    pid_t a = -1;
    long before = -1, held = -1, queued = -1, destroyed = -1;
    int nfiller = 0;
    bool armed;
    void *ret;
    int st = -1, got;

    if (inject_run("alloc-status", NULL, NULL) != 0)
        return TC_EXIT_SKIP;
    snprintf(pidarg, sizeof pidarg, "%d", (int) getpid());
    reused_child_b = -1;
    if (kstats_quiet(-1, &key, &before, 1) != 0 ||
        posix_spawn(&a, "/bin/sleep", NULL, NULL, argv, NULL) != 0 ||
        posix_spawn(&reused_child_b, "/bin/sleep", NULL, NULL, argv, NULL) !=
            0) {
        test_fail(name, "kstats or spawn failed");
        goto out;
    }
    if (pthread_create(&t, NULL, waitpid_parked, &a) != 0) {
        test_fail(name, "pthread_create failed");
        goto out;
    }

    /* Destroyed once roottask has queued its wait, with an unreserved unblock
     * failing to be queued.
     */
    armed = test_thread_blocked(t, STATE_REPLY) &&
            kstats_wait(-1, key, before + 1, 1, &queued) == 0 &&
            inject_run("fail-unblock", pidarg, NULL) == 0 &&
            thread_destroy_r((int) t, -1, NULL) == EOK;
    (void) inject_run("fail-unblock", INJECT_PID_NONE, NULL);
    if (!armed) {
        test_fail(name, "the first waiter was not queued, inject refused to "
                        "arm, or the waiter was not destroyed");
        (void) kill(a, SIGKILL);
        (void) pthread_join(t, &ret);
        goto out;
    }
    (void) pthread_join(t, &ret); /* frees its number for the next thread */

    /* For the report only: roottask answers the unblock before it frees the
     * wait, so this can still count t's.
     */
    (void) kstats_quiet(-1, &key, &destroyed, 1);

    /* A new thread takes the lowest free number, which is t's only once the
     * kernel has taken t out of its table (that can come after the join) and
     * no lower one is free: a thread that gets another is kept until the end,
     * so the next one made gets a higher number.
     */
    atomic_store(&reused_go, 0);
    atomic_store(&reused_got, -2);
    reused_tid = t;
    for (;;) {
        if (pthread_create(&t2, NULL, waitpid_reused, NULL) != 0) {
            t2 = 0;
            break;
        }
        if (t2 == t || nfiller == 50)
            break;
        filler[nfiller++] = t2;
        if (t2 > t)
            sleep_ms(10); /* t's number is not free yet */
    }
    atomic_store(&reused_go, 1);
    while (nfiller > 0)
        (void) pthread_join(filler[--nfiller], &ret);
    if (t2 != t || !test_thread_blocked(t2, STATE_REPLY) ||
        kstats_wait(-1, key, before + 1, 1, &held) != 0) {
        (void) snprintf(detail, sizeof detail,
                        "tid %d after %d, or the new wait not queued (wait "
                        "entries %ld at start, %ld queued, %ld after the "
                        "destroy, %ld now)",
                        (int) t2, (int) t, before, queued, destroyed, held);
        test_fail(name, detail);
        (void) kill(reused_child_b, SIGKILL);
        if (t2)
            (void) pthread_join(t2, &ret);
        goto out;
    }
    (void) kill(a, SIGKILL);
    sleep_ms(300);
    got = atomic_load(&reused_got);
    if (got != -2) {
        (void) snprintf(detail, sizeof detail,
                        "the wait for %d returned %d when %d ended",
                        (int) reused_child_b, got, (int) a);
        test_fail(name, detail);
        (void) kill(reused_child_b, SIGKILL);
        (void) pthread_join(t2, &ret);
        goto out;
    }
    if (!test_waitpid_ms(a, &st, 5000) || !WIFSIGNALED(st)) {
        test_fail(name, "child A's status was taken");
        (void) kill(reused_child_b, SIGKILL);
        (void) pthread_join(t2, &ret);
        goto out;
    }
    a = -1;
    (void) kill(reused_child_b, SIGKILL);
    (void) pthread_join(t2, &ret);
    got = atomic_load(&reused_got);
    check(got == reused_child_b && WIFSIGNALED(reused_status) &&
              WTERMSIG(reused_status) == SIGKILL,
          name, "B's end did not reach the new waiter");
    if (got == reused_child_b)
        reused_child_b = -1; /* reaped by the new waiter */
out:
    if (a > 0)
        (void) test_kill_reap_ms(a, &st, 5000);
    if (reused_child_b > 0)
        (void) test_kill_reap_ms(reused_child_b, &st, 5000);
    return 0;
}

/* A WNOHANG poll never waits, so a caught signal must not end it with EINTR
 * (POSIX allows EINTR only for a call that waits), nor may it be the waiter a
 * signal picks: a handler without SA_RESTART interrupts one registered waiter,
 * the lowest tid, so a poll that registered took the signal from a read blocked
 * in another thread. This thread polls a live child while a worker blocks in
 * read() and a third thread sends the signal; each round the read must end with
 * EINTR.
 */
#define NOHANG_ROUNDS 20

static atomic_int nohang_fire, nohang_stop;

static void *nohang_signaller(void *arg)
{
    (void) arg;
    for (int r = 1; r <= NOHANG_ROUNDS; r++) {
        while (atomic_load(&nohang_fire) < r && !atomic_load(&nohang_stop))
            sleep_ms(1);
        sleep_ms(5);
        /* Stopped early: no signal may land once the default action is back. */
        if (atomic_load(&nohang_stop))
            break;
        (void) kill(getpid(), SIGUSR1);
    }
    return NULL;
}

static void test_waitpid_nohang_no_eintr(void)
{
    static const char name[] = "waitpid WNOHANG leaves the signal to a blocked read";
    char *argv[] = {"sleep", "30", NULL};
    int st = -1, rc, missed = 0, eintr = 0, other = 0;
    pthread_t sig_t;
    pid_t child;

    if (posix_spawn(&child, "/bin/sleep", NULL, NULL, argv, NULL) != 0) {
        test_fail(name, "spawn /bin/sleep failed");
        return;
    }
    eintr_reset_pipe();
    eintr_install(0);
    atomic_store(&nohang_fire, 0);
    atomic_store(&nohang_stop, 0);
    if ((rc = pthread_create(&sig_t, NULL, nohang_signaller, NULL)) != 0) {
        test_fail(name, strerror(rc));
        goto out;
    }
    for (int r = 1; r <= NOHANG_ROUNDS; r++) {
        pthread_t rd = eintr_start(EK_READ);
        uint64_t end;

        if (!rd) {
            other++;
            break;
        }
        atomic_store(&nohang_fire, r);
        end = test_mono_ns() + 1000000000ULL;

        /* At least one poll per round, of this case's own child: a waitpid(-1)
         * could collect a child an earlier case left behind.
         */
        do {
            pid_t got = waitpid(child, &st, WNOHANG);

            if (got == -1 && errno == EINTR)
                eintr++;
            else if (got != 0)
                other++;
        } while (!eintr_wait_done(0) && test_mono_ns() < end);
        if (!eintr_wait_done(0)) {
            /* Missed: free the read and stop, so no byte or late signal is left
             * for a later round.
             */
            missed++;
            (void) write(ej.fds[1], "x", 1);
            (void) pthread_join(rd, NULL);
            break;
        }
        (void) pthread_join(rd, NULL);
        if (ej.ret != -1 || ej.err != EINTR)
            other++;
    }
    atomic_store(&nohang_stop, 1);
    (void) pthread_join(sig_t, NULL);
    check(missed == 0 && eintr == 0 && other == 0, name,
          missed ? "a WNOHANG poll took the signal meant for a blocked read"
          : eintr ? "a caught signal made a WNOHANG poll fail EINTR"
                  : "a poll of a live child did not return 0, or a fixture failed");
out:
    eintr_uninstall();
    eintr_close_pipe();
    (void) kill(child, SIGKILL);
    (void) test_waitpid(child, &st);
}

/* Every waitpid of a process reaches roottask on its one connection, which
 * holds one unblock binding for all its waiters. A second waiter's bind finds
 * that binding in place, and so does every waiter after a destroyed one, which
 * leaves it behind (run after test_waitpid_destroyed_waiter). Each must still
 * block, and a signal must still interrupt it: one signal takes one waiter, so
 * two signals take both.
 */
static pid_t shared_child[2];
static int shared_ret[2], shared_err[2], shared_done[2];

static void *waitpid_shared(void *arg)
{
    long i = (long) arg;

    errno = 0;
    shared_ret[i] = (int) waitpid(shared_child[i], NULL, 0);
    shared_err[i] = errno;
    __atomic_store_n(&shared_done[i], 1, __ATOMIC_RELEASE);
    return NULL;
}

static int shared_done_count(int want)
{
    int n = 0;

    for (int t = 0; t < 200; t++) {
        n = __atomic_load_n(&shared_done[0], __ATOMIC_ACQUIRE) +
            __atomic_load_n(&shared_done[1], __ATOMIC_ACQUIRE);
        if (n >= want)
            break;
        sleep_ms(10);
    }
    return n;
}

static void test_waitpid_shared_binding(void)
{
    static const char name[] =
        "waitpid: waiters sharing a binding are each interrupted";
    char *argv[] = {"sleep", "30", NULL};
    pthread_t t[2];
    int spawned[2] = {0, 0}, created[2] = {0, 0}, ok = 1, st;

    eintr_install(0);
    for (long i = 0; i < 2 && ok; i++) {
        shared_done[i] = shared_ret[i] = shared_err[i] = 0;
        spawned[i] = posix_spawn(&shared_child[i], "/bin/sleep", NULL, NULL,
                                 argv, NULL) == 0;
        created[i] = spawned[i] &&
                     pthread_create(&t[i], NULL, waitpid_shared, (void *) i) == 0;
        ok = created[i] && test_thread_blocked(t[i], STATE_REPLY);
    }
    if (!ok) {
        test_fail(name, "the waiters did not block");
    } else {
        (void) kill(getpid(), SIGUSR1);
        int first = shared_done_count(1);
        (void) kill(getpid(), SIGUSR1);
        int both = shared_done_count(2);

        check(first == 1 && both == 2 && eintr_hits == 2 &&
                  shared_ret[0] == -1 && shared_err[0] == EINTR &&
                  shared_ret[1] == -1 && shared_err[1] == EINTR,
              name, "a waiter was not interrupted");
    }
    /* A waiter left blocked returns once its child is killed. */
    for (int i = 0; i < 2; i++) {
        if (!spawned[i])
            continue;
        (void) kill(shared_child[i], SIGKILL);
        if (created[i])
            pthread_join(t[i], NULL);
        (void) test_waitpid_ms(shared_child[i], &st, 5000);
    }
    eintr_uninstall();
}

/* waitid with an unknown idtype (one that fits the wire field and one that does
 * not), or with no WEXITED, WSTOPPED or WCONTINUED bit, fails EINVAL, with a
 * live child when with_child. Run in a child of its own, which its parent
 * bounds: a regression would leave the last call waiting. 0 when all do, else
 * the case that did not, 9 when the sleep child could not start.
 */
static int waitid_bad_args(int with_child)
{
    char *argv[] = {"sleep", "30", NULL};
    pid_t child = -1;
    siginfo_t si;
    int rc = 0, st;

    if (with_child && posix_spawn(&child, "/bin/sleep", NULL, NULL, argv, NULL) != 0)
        return 9;
    errno = 0;
    if (waitid((idtype_t) 99, 0, &si, WEXITED) != -1 || errno != EINVAL)
        rc = 1;
    errno = 0;
    if (!rc && (waitid((idtype_t) 65536, 0, &si, WEXITED) != -1 || errno != EINVAL))
        rc = 2;
    errno = 0;
    if (!rc && (waitid(P_ALL, 0, &si, 0) != -1 || errno != EINVAL))
        rc = 3;
    if (child > 0 && !test_kill_reap_ms(child, &st, 5000) && !rc)
        rc = 4;
    return rc;
}

static void test_waitid_bad_args(void)
{
    static const char *const names[] = {
        "waitid: bad arguments fail EINVAL without children",
        "waitid: bad arguments fail EINVAL with a child",
    };

    for (int with = 0; with < 2; with++) {
        char *argv[] = {"syscall_testing", "--kill-waitid-args", with ? "1" : "0", NULL};
        char why[64];
        posix_spawnattr_t attr;
        pid_t child;
        int st = -1, rc;

        /* In a group of its own, so a hung case's sleep child is killed with it
         * rather than left behind for 30 s.
         */
        (void) posix_spawnattr_init(&attr);
        (void) posix_spawnattr_setflags(&attr, POSIX_SPAWN_SETPGROUP);
        rc = posix_spawn(&child, "/bin/syscall_testing", NULL, &attr, argv, NULL);
        (void) posix_spawnattr_destroy(&attr);
        if (rc != 0) {
            test_fail(names[with], "spawn failed");
            continue;
        }
        if (!test_waitpid_ms(child, &st, 10000)) {
            (void) kill(-child, SIGKILL);
            (void) test_kill_reap_ms(child, &st, 5000);
            test_fail(names[with], "a call waited instead of failing");
            continue;
        }
        snprintf(why, sizeof why, "child status 0x%x (1-3 = case, 4 = reap, 9 = spawn)",
                 (unsigned) st);
        check(WIFEXITED(st) && WEXITSTATUS(st) == 0, names[with], why);
    }
}

/* More children than roottask's first snapshot of them holds (256). The newest
 * child heads the list, so the first one spawned is the one a short snapshot
 * leaves out: waiting for it must still find it, not fail ECHILD. Run in a
 * child of its own, so its 257 children and their reaping are its alone.
 */
#define WAIT_MANY 257

static int wait_many_child(void)
{
    static pid_t kids[WAIT_MANY];
    char *argv[] = {"true", NULL};
    int n, st, rc = 0;

    for (n = 0; n < WAIT_MANY; n++)
        if (posix_spawn(&kids[n], "/bin/true", NULL, NULL, argv, NULL) != 0)
            break;
    if (n < WAIT_MANY)
        rc = 99; /* the guest cannot hold that many processes: no test */
    else if (waitpid(kids[0], &st, 0) != kids[0] || !WIFEXITED(st) ||
             WEXITSTATUS(st) != 0)
        rc = 101; /* the oldest child was not found */
    for (int i = rc ? 0 : 1; i < n; i++)
        if (waitpid(kids[i], &st, 0) != kids[i] && !rc)
            rc = 102;
    if (!rc && (waitpid(-1, &st, WNOHANG) != -1 || errno != ECHILD))
        rc = 103; /* a child left over */
    return rc;
}

static _Atomic int wait_reserve_rc = -2;

static void *wait_reserve_waiter(void *arg)
{
    int st;

    wait_reserve_rc =
        waitpid(*(pid_t *) arg, &st, 0) == -1 ? errno : 0; /* ECHILD wanted */
    return NULL;
}

/* The process --kill-wait-reserve runs, with SIGCHLD ignored so that its
 * children are reaped unwaited: a waitpid for one child beside another, then
 * the recheck that the first one's kill makes is armed to list the children
 * with no heap (PGRP_DEBUG_WAIT_LIST_FAIL). The arm takes once the wait is
 * queued, and the kill comes after it. 0 once the wait failed with ECHILD
 * within 5 s and a recheck took the arm, 1 if it was still waiting, 2 if it
 * ended otherwise, 3 if the arm was not taken, 4 or more if the fixture failed.
 */
static int wait_reserve_child(void)
{
    static pid_t gone;
    char *argv[] = {"sleep", "30", NULL};
    pid_t lasting = -1;
    pthread_t t;
    int rc = 4;

    if (signal(SIGCHLD, SIG_IGN) == SIG_ERR ||
        posix_spawn(&lasting, "/bin/sleep", NULL, NULL, argv, NULL) != 0)
        return rc;
    gone = -1;
    if (posix_spawn(&gone, "/bin/sleep", NULL, NULL, argv, NULL) != 0)
        goto out;
    rc = 5;
    if (pthread_create(&t, NULL, wait_reserve_waiter, &gone) != 0)
        goto out;
    rc = 6;
    for (int i = 0; i < 500; i++) {
        int err = test_jobctl_debug(PGRP_DEBUG_WAIT_LIST_FAIL, (int) getpid());

        if (err == EOK) {
            rc = 7;
            break;
        }
        if (err != EBUSY)
            goto out;
        sleep_ms(10);
    }
    if (rc != 7 || kill(gone, SIGKILL) != 0)
        goto out;
    for (int i = 0; i < 500 && wait_reserve_rc == -2; i++)
        sleep_ms(10);
    rc = wait_reserve_rc == -2       ? 1
         : wait_reserve_rc != ECHILD ? 2
         : test_jobctl_debug(PGRP_DEBUG_WAIT_LIST_FAIL, -(int) getpid()) !=
                 EOK
             ? 3
             : 0;
out:
    (void) test_jobctl_debug(PGRP_DEBUG_WAIT_LIST_FAIL, 0);
    (void) kill(lasting, SIGKILL);
    if (gone > 0)
        (void) kill(gone, SIGKILL);
    return rc;
}

/* A wait that only a child reaped unwaited kept waiting fails with ECHILD when
 * that child goes, also when the listing of the parent's other children finds
 * no heap for a larger buffer (more than the first snapshot holds): the list
 * has a reserve it takes then. Without one the recheck gave up and the wait
 * stayed queued for good. A debug-inject stage: the arm needs
 * CONFIG_DEBUG_INJECT.
 */
int test_wait_list_reserve(void)
{
    static const char name[] =
        "waitpid: the recheck lists children with no heap";
    char *argv[] = {"syscall_testing", "--kill-wait-reserve", NULL};
    posix_spawnattr_t attr;
    char why[64];
    pid_t pid;
    int st = 0, rc;

    if ((rc = test_jobctl_debug(PGRP_DEBUG_WAIT_LIST_FAIL, 0)) == ENOSYS)
        return TC_EXIT_SKIP;
    if (rc != EOK) {
        test_fail(name, "fixture: the debug call failed");
        return 1;
    }
    posix_spawnattr_init(&attr);
    posix_spawnattr_setpgroup(&attr, 0);
    posix_spawnattr_setflags(&attr, POSIX_SPAWN_SETPGROUP);
    rc = posix_spawn(&pid, "/bin/syscall_testing", NULL, &attr, argv, NULL);
    posix_spawnattr_destroy(&attr);
    if (rc != 0) {
        test_fail(name, "fixture: spawn");
        return 1;
    }
    if (!test_waitpid_ms(pid, &st, 15000)) {
        (void) kill(-pid, SIGKILL);
        (void) test_kill_reap_ms(pid, &st, 5000);
        test_fail(name, "fixture: the helper did not end");
        return 1;
    }
    snprintf(why, sizeof why, "helper status 0x%x", (unsigned) st);
    check(WIFEXITED(st) && WEXITSTATUS(st) == 0, name, why);
    return WIFEXITED(st) && WEXITSTATUS(st) == 0 ? 0 : 1;
}

/* A process killed with waits queued: roottask must free them with it. */
#define WAIT_DEAD_WAITERS 2

static void *wait_dead_waiter(void *arg)
{
    int st;

    (void) waitpid(*(pid_t *) arg, &st, 0);
    return NULL;
}

/* Spawn /bin/syscall_testing with argv in a process group of its own: its pid,
 * or -1.
 */
static pid_t wait_dead_spawn(char *const argv[])
{
    posix_spawnattr_t attr;
    pid_t pid;
    int rc;

    posix_spawnattr_init(&attr);
    posix_spawnattr_setpgroup(&attr, 0);
    posix_spawnattr_setflags(&attr, POSIX_SPAWN_SETPGROUP);
    rc = posix_spawn(&pid, "/bin/syscall_testing", NULL, &attr, argv, NULL);
    posix_spawnattr_destroy(&attr);
    return rc == 0 ? pid : -1;
}

/* The process --kill-wait-dead runs: a child that sleeps in a group of its own
 * (so it outlives this process, whose waits its exit would otherwise answer),
 * WAIT_DEAD_WAITERS threads blocked in waitpid for it, then its pid written to
 * report_fd (which the sleeper does not inherit) and a sleep that the test's
 * SIGKILL ends.
 */
static int wait_dead_child(int report_fd)
{
    static pid_t sleeper;
    char *argv[] = {"syscall_testing", "--kill-wait-sleeper", NULL};
    pthread_t t[WAIT_DEAD_WAITERS];
    int rc;

    if (fcntl(report_fd, F_SETFD, FD_CLOEXEC) != 0)
        return 100;
    if ((sleeper = wait_dead_spawn(argv)) < 0)
        return 101;
    for (int i = 0; i < WAIT_DEAD_WAITERS; i++) {
        if (pthread_create(&t[i], NULL, wait_dead_waiter, &sleeper) != 0 ||
            !test_thread_blocked(t[i], STATE_REPLY)) {
            rc = 102 + i;
            goto fail;
        }
    }
    if (write(report_fd, &sleeper, sizeof sleeper) != (ssize_t) sizeof sleeper) {
        rc = 110;
        goto fail;
    }
    sleep(30);
    return 0;

fail:
    /* The test never learns the sleeper's pid: end it here, not 30 s on. */
    (void) kill(sleeper, SIGKILL);
    return rc;
}

/* The waits a process has queued when it is killed are freed with it, while the
 * child they wait for lives on: the count of queued waits
 * (roottask.wait_entries) goes back to where it was.
 */
static void test_wait_dead_parent(void)
{
    static const char name[] = "waitpid: a killed waiter's queued waits are freed";
    static const char *const key = "roottask.wait_entries";
    char fdarg[16];
    char *argv[] = {"syscall_testing", "--kill-wait-dead", fdarg, NULL};
    long before = -1, held = -1, after = -1;
    pid_t pid, sleeper = -1;
    bool queued = false, reaped;
    int fds[2], st;
    char why[160];

    if (kstats_quiet(-1, &key, &before, 1) != 0) {
        test_fail(name, "no roottask.wait_entries in /sys/kstats");
        return;
    }
    if (pipe(fds) != 0) {
        test_fail(name, "fixture: pipe");
        return;
    }
    snprintf(fdarg, sizeof fdarg, "%d", fds[1]);
    pid = wait_dead_spawn(argv);
    (void) close(fds[1]); /* the child's death reads as end of file */

    /* A waiter shows as reply-blocked once roottask has its request, which may
     * be before the wait is queued: kstats_wait gives the count time to show
     * both.
     */
    if (pid > 0 && test_read_full(fds[0], &sleeper, sizeof sleeper, 5000))
        queued = kstats_wait(-1, key, before + WAIT_DEAD_WAITERS, 1, &held) == 0;
    reaped = pid > 0 && test_kill_reap_ms(pid, &st, 5000) && WIFSIGNALED(st) &&
             WTERMSIG(st) == SIGKILL;
    bool freed = reaped && kstats_wait(-1, key, before, 0, &after) == 0;

    if (sleeper > 0)
        (void) kill(sleeper, SIGKILL); /* not ours to reap: init's now */
    (void) close(fds[0]);
    snprintf(why, sizeof why, "%squeued waits %ld before, %ld held, %ld after",
             queued && reaped
                 ? ""
                 : "fixture: the waits were not queued, or the waiter not "
                   "reaped: ",
             before, held, after);
    if (!queued || !reaped)
        test_fail(name, why);
    else
        check(freed, name, why);
}

/* waitid(P_PID, pid) with options | WNOHANG until it reports pid, at most ms: 1
 * with *si once it did, 0 if it did not, -1 (errno set) if a call failed.
 */
static int stop_kill_waitid(pid_t pid, int options, siginfo_t *si, int ms)
{
    for (int t = 0; t < ms / 10; t++) {
        memset(si, 0, sizeof *si);
        if (waitid(P_PID, (id_t) pid, si, options | WNOHANG) != 0)
            return -1;
        if (si->si_pid == pid)
            return 1;
        sleep_ms(10);
    }
    return 0;
}

/* A stopped child killed before its stop was collected has ended: a wait for
 * stops alone must not report it (the stop record is gone, replaced by the
 * kill's: it finds nothing, or ECHILD as Linux answers for a child that can
 * report no stop), and must leave the kill for the wait that collects the exit.
 * A stop match on the stale flag used to report the kill as a stop and clear
 * the record, so the exit read as a clean one.
 */
static void test_wait_stop_after_kill(void)
{
    static const char name[] =
        "waitid: a stopped child killed before the stop was collected";
    char *argv[] = {"sleep", "30", NULL};
    siginfo_t si;
    char why[128];
    pid_t pid;
    int st = 0, stop_seen, err;
    bool stopped, dead, reaped;

    if (posix_spawn(&pid, "/bin/sleep", NULL, NULL, argv, NULL) != 0) {
        test_fail(name, "fixture: spawn");
        return;
    }
    stopped = kill(pid, SIGSTOP) == 0 &&
              stop_kill_waitid(pid, WSTOPPED | WNOWAIT, &si, 5000) == 1 &&
              si.si_code == CLD_STOPPED;
    dead = kill(pid, SIGKILL) == 0 &&
           stop_kill_waitid(pid, WEXITED | WNOWAIT, &si, 5000) == 1;
    if (!stopped || !dead) {
        (void) test_kill_reap_ms(pid, &st, 5000);
        test_fail(name, "fixture: the child did not stop, or did not end");
        return;
    }
    stop_seen = stop_kill_waitid(pid, WSTOPPED, &si, 100);
    err = stop_seen < 0 ? errno : 0;
    reaped = test_waitpid_ms(pid, &st, 5000);
    if (!reaped)
        (void) test_kill_reap_ms(pid, &st, 5000);
    snprintf(why, sizeof why,
             "stop wait %d (errno %d, code %d); reaped %d status 0x%x",
             stop_seen, err, si.si_code, reaped, (unsigned) st);
    check((stop_seen == 0 || (stop_seen < 0 && err == ECHILD)) && reaped &&
              WIFSIGNALED(st) &&
              WTERMSIG(st) == SIGKILL,
          name, why);
}

static _Atomic int stop_killed_rc = -2;

static void *stop_killed_waiter(void *arg)
{
    siginfo_t si;

    stop_killed_rc = waitid(P_PID, (id_t) * (pid_t *) arg, &si, WSTOPPED) == 0
                         ? 0
                         : errno;
    return NULL;
}

/* The process --kill-wait-stop runs: a thread blocked in a wait for the stops
 * of a child, which is then killed. 0 once the wait failed with ECHILD within 3
 * s, 1 if it was still waiting, 2 if it ended otherwise, 3 or more if the
 * fixture failed. A thread left waiting ends with this process.
 */
static int wait_stop_killed_child(void)
{
    static pid_t sleeper;
    char *argv[] = {"sleep", "30", NULL};
    pthread_t t;

    if (posix_spawn(&sleeper, "/bin/sleep", NULL, NULL, argv, NULL) !=
        0)
        return 3;
    if (pthread_create(&t, NULL, stop_killed_waiter, &sleeper) != 0 ||
        !test_thread_blocked(t, STATE_REPLY)) {
        (void) kill(sleeper, SIGKILL);
        return 4;
    }
    if (kill(sleeper, SIGKILL) != 0)
        return 5;
    for (int i = 0; i < 300 && stop_killed_rc == -2; i++)
        sleep_ms(10);
    return stop_killed_rc == -2 ? 1 : stop_killed_rc == ECHILD ? 0 : 2;
}

/* A wait for a child's stops alone, already queued when the child is killed,
 * fails with ECHILD: the child can report no stop again. The exit answered only
 * waits for exits, and left this one waiting for good. Run "syscall_testing
 * mode", a helper that checks one case and exits 0 when it holds, within ms
 * (run_kill_helper: 10 s). arg: a further argument for the helper, or NULL.
 */
static void run_kill_helper_ms(const char *name,
                               const char *mode,
                               const char *arg,
                               int ms)
{
    char *argv[] = {"syscall_testing", (char *) mode, (char *) arg, NULL};
    char why[64];
    pid_t pid;
    int st = 0;

    if (posix_spawn(&pid, "/bin/syscall_testing", NULL, NULL, argv, NULL) != 0) {
        test_fail(name, "fixture: spawn");
        return;
    }
    if (!test_waitpid_ms(pid, &st, ms)) {
        (void) test_kill_reap_ms(pid, &st, 5000);
        test_fail(name, "fixture: the helper did not end");
        return;
    }
    snprintf(why, sizeof why, "helper status 0x%x", (unsigned) st);
    check(WIFEXITED(st) && WEXITSTATUS(st) == 0, name, why);
}

static void run_kill_helper(const char *name, const char *mode, const char *arg)
{
    run_kill_helper_ms(name, mode, arg, 10000);
}

static void test_wait_stop_only_killed(void)
{
    static const char name[] = "waitid: a queued stop wait ends when the child is "
                               "killed";
    run_kill_helper(name, "--kill-wait-stop", NULL);
}

static pid_t wait_two_pid;
static _Atomic int wait_two_rc[2] = {-2, -2};

static void *wait_two_waiter(void *arg)
{
    siginfo_t si;

    memset(&si, 0, sizeof si);
    wait_two_rc[(intptr_t) arg] =
        waitid(P_PID, (id_t) wait_two_pid, &si, WEXITED) != 0 ? errno
        : si.si_code == CLD_KILLED && si.si_status == SIGKILL  ? 0
                                                          : EPROTO;
    return NULL;
}

/* The process --kill-wait-two runs: two threads wait for the exit of one child,
 * both queued (roottask.wait_entries counts them) before it is killed. 0 once
 * one took the exit and the other failed with ECHILD within 5 s, 1 if one still
 * waits, 2 if they ended otherwise, 3 or more if the fixture failed. A thread
 * left waiting ends with this process.
 */
static int wait_two_child(void)
{
    static const char *const key = "roottask.wait_entries";
    char *argv[] = {"sleep", "30", NULL};
    long before = -1, held = -1;
    pthread_t t[2];
    int a, b;

    if (kstats_quiet(-1, &key, &before, 1) != 0 ||
        posix_spawn(&wait_two_pid, "/bin/sleep", NULL, NULL, argv, NULL) != 0)
        return 3;
    for (intptr_t i = 0; i < 2; i++) {
        if (pthread_create(&t[i], NULL, wait_two_waiter, (void *) i) != 0 ||
            !test_thread_blocked(t[i], STATE_REPLY)) {
            (void) kill(wait_two_pid, SIGKILL);
            return 4;
        }
    }
    if (kstats_wait(-1, key, before + 2, 1, &held) != 0 ||
        kill(wait_two_pid, SIGKILL) != 0) {
        (void) kill(wait_two_pid, SIGKILL);
        return 5;
    }
    for (int i = 0; i < 500 && (wait_two_rc[0] == -2 || wait_two_rc[1] == -2);
         i++)
        sleep_ms(10);
    a = wait_two_rc[0];
    b = wait_two_rc[1];
    if (a == -2 || b == -2)
        return 1;
    return (a == 0 && b == ECHILD) || (a == ECHILD && b == 0) ? 0 : 2;
}

/* Two waits queued for one child's exit: one takes it, and the other fails with
 * ECHILD. The exit went to the first before the child was a zombie, which the
 * exit could not tell from a wait that only looked, so it went on, and the
 * second stayed queued for good once the child was reaped.
 */
static void test_wait_two_waiters(void)
{
    static const char name[] =
        "waitid: a second wait for a taken exit fails with ECHILD";
    run_kill_helper(name, "--kill-wait-two", NULL);
}

/* An exit is taken by one wait only. One that _exit began is marked again when
 * its cleanup runs (proc_terminate); a wait that took it before that mark must
 * not see it offered once more after it. The exit is held at gates before and
 * after that mark (PGRP_DEBUG_EXIT_MARK_GATE): taken at the first, and looked
 * for again at the second. A debug-inject stage: the gates need
 * CONFIG_DEBUG_INJECT.
 */
int test_wait_exit_once(void)
{
    static const char name[] = "waitid: an exit taken before its second mark is "
                               "not reported again";
    char *argv[] = {"sleep", "1", NULL};
    char why[96];
    siginfo_t first, again;
    bool held, gone;
    pid_t pid;
    int rc, err = 0;

    if ((rc = test_jobctl_debug(PGRP_DEBUG_EXIT_MARK_GATE, 0)) == ENOSYS)
        return TC_EXIT_SKIP;
    if (rc != EOK || posix_spawn(&pid, "/bin/sleep", NULL, NULL, argv, NULL)) {
        test_fail(name, "fixture: arm or spawn");
        return 1;
    }
    memset(&first, 0, sizeof first);
    memset(&again, 0, sizeof again);
    rc = 1;
    if (test_jobctl_debug(PGRP_DEBUG_EXIT_MARK_GATE, (int) pid) != EOK ||
        test_jobctl_debug_until(PGRP_DEBUG_EXIT_MARK_STAGE, 1, 5000) != EOK) {
        test_fail(name, "fixture: the exit did not reach the first gate");
        goto out;
    }
    if (waitid(P_PID, (id_t) pid, &first, WEXITED | WNOHANG) != 0 ||
        first.si_pid != pid) {
        test_fail(name, "fixture: the exit was not there to take");
        goto out;
    }
    (void) test_jobctl_debug(PGRP_DEBUG_EXIT_MARK_GATE, -1);
    if (test_jobctl_debug_until(PGRP_DEBUG_EXIT_MARK_STAGE, 2, 5000) != EOK) {
        test_fail(name, "fixture: the exit did not reach the second gate");
        goto out;
    }
    if (waitid(P_PID, (id_t) pid, &again, WEXITED | WNOHANG) != 0)
        err = errno;
    held = test_jobctl_debug(PGRP_DEBUG_EXIT_MARK_STAGE, 0) == EOK;
    (void) test_jobctl_debug(PGRP_DEBUG_EXIT_MARK_GATE, 0);

    /* The exit taken before the child was a zombie still frees it. */
    gone = inject_wait_reaped(pid);
    snprintf(why, sizeof why,
             "second wait: errno %d, pid %d code %d; gates held %d; freed %d",
             err, (int) again.si_pid, again.si_code, held, gone);
    rc = !((err == ECHILD || (err == 0 && again.si_pid == 0)) && held && gone);
    check(rc == 0, name, why);
    return rc;
out:
    (void) test_jobctl_debug(PGRP_DEBUG_EXIT_MARK_GATE, 0);
    (void) test_kill_reap_ms(pid, NULL, 2000);
    return rc;
}

/* A job-control report the caller sends about itself (_PROC_JOBCTL_STATE), from
 * its own thread, so that one held in roottask holds no other.
 */
static void *cont_twice_report(void *arg)
{
    (void) jc_raw(_PROC_JOBCTL_STATE, 0, (int) (intptr_t) arg, 0, NULL);
    return NULL;
}

/* The process --kill-cont-twice runs: for each byte on stdin it reports a
 * continue about itself, 'c' one it waits out and 'C' one from a thread of its
 * own that it does not wait for, and answers 'k'; it exits once stdin closes.
 * The reports change no thread: they only stand for the ones its continues
 * would send.
 */
static int cont_twice_child(void)
{
    pthread_t t;
    char c;

    while (read(0, &c, 1) == 1) {
        void *event = (void *) (intptr_t) _JOBCTL_CONTINUED;

        if (c == 'c')
            (void) cont_twice_report(event);
        else if (pthread_create(&t, NULL, cont_twice_report, event) != 0)
            return 3;
        if (write(1, "k", 1) != 1)
            return 4;
    }
    return 0;
}

static pid_t cont_twice_pid;
static _Atomic int cont_twice_rc = -2;
static siginfo_t cont_twice_si;

static void *cont_twice_waiter(void *arg)
{
    (void) arg;
    cont_twice_rc =
        waitid(P_PID, (id_t) cont_twice_pid, &cont_twice_si, WCONTINUED) == 0
            ? 0
            : errno;
    return NULL;
}

/* Send the child byte c and read its 'k'. */
static bool cont_twice_send(int hold, int rfd, char c)
{
    char k;

    return write(hold, &c, 1) == 1 && test_read_full(rfd, &k, 1, 5000) &&
           k == 'k';
}

/* A continue is reported once per continue. A wait that took one finished it
 * (ProcessWaitFinalize) by clearing the child's continued flag, which a second
 * continue reported meanwhile had set again: that continue was then never
 * reported, its record left without the flag a wait matches. The wait is held
 * at a gate (PGRP_DEBUG_WAIT_TAKE_GATE) after it took the first continue, while
 * the child reports a second. In life a stop comes between the two, which
 * clears the flag the second sets again; it is left out, as the notice of a
 * stop waits for the parent's lock the gate holds, with the child's held. A
 * debug-inject stage: the gate needs CONFIG_DEBUG_INJECT.
 */
int test_wait_continue_twice(void)
{
    static const char name[] =
        "waitid: a continue reported while one is being taken is reported";
    static const char *const steps[] = {
        "gate",        "first continue",  "its notice",          "waiter",
        "the wait held", "second continue", "its report recorded",
    };
    siginfo_t again;
    int hold, rfd, rc = 1, step = 0, err = 0, code = 0;
    bool held = false, second = false;
    pthread_t t;
    char why[160];

    if (test_jobctl_debug(PGRP_DEBUG_WAIT_TAKE_GATE, 0) == ENOSYS)
        return TC_EXIT_SKIP;
    cont_twice_pid = pipe_spawn("--kill-cont-twice", &hold, &rfd);
    if (cont_twice_pid < 0) {
        test_fail(name, "fixture: spawn");
        return 1;
    }

    /* The first continue's notice (-17: one handled, which comes after its
     * report) is handled before the wait is held: it takes the child's lock,
     * then the parent's, which the gate holds, and would keep the second
     * continue's report from the child's lock meanwhile. -2: two reports
     * recorded, flags included.
     */
    if ((err = test_jobctl_debug(PGRP_DEBUG_WAIT_TAKE_GATE, cont_twice_pid)) !=
            EOK ||
        (step = 1, !cont_twice_send(hold, rfd, 'c')) ||
        (step = 2, err = test_jobctl_debug_until(PGRP_DEBUG_WAIT_TAKE_STAGE, -17,
                                          3000)) != EOK ||
        (step = 3, err = pthread_create(&t, NULL, cont_twice_waiter, NULL)) !=
            0 ||
        (step = 4, err = test_jobctl_debug_until(PGRP_DEBUG_WAIT_TAKE_STAGE, 1,
                                          5000)) != EOK ||
        (step = 5, !cont_twice_send(hold, rfd, 'C')) ||
        (step = 6, err = test_jobctl_debug_until(PGRP_DEBUG_WAIT_TAKE_STAGE, -2,
                                          3000)) != EOK) {
        (void) test_jobctl_debug(PGRP_DEBUG_WAIT_TAKE_GATE, 0);
        snprintf(why, sizeof why, "fixture: %s failed (%d)", steps[step], err);
        test_fail(name, why);
        goto out;
    }

    /* The second continue is wholly recorded, its flag set: let the first wait
     * finish.
     */
    (void) test_jobctl_debug(PGRP_DEBUG_WAIT_TAKE_GATE, -1);
    for (int i = 0; i < 300 && cont_twice_rc == -2; i++)
        sleep_ms(10);
    held = test_jobctl_debug(PGRP_DEBUG_WAIT_TAKE_STAGE, 0) == EOK;
    (void) test_jobctl_debug(PGRP_DEBUG_WAIT_TAKE_GATE, 0);
    if (cont_twice_rc != -2)
        code = cont_twice_si.si_code;

    /* The second continue's notice may still be waking the parent's waits. */
    for (int i = 0; i < 100 && !second; i++) {
        memset(&again, 0, sizeof again);
        second = waitid(P_PID, (id_t) cont_twice_pid, &again,
                        WCONTINUED | WNOHANG) == 0 &&
                 again.si_pid == cont_twice_pid &&
                 again.si_code == CLD_CONTINUED;
        if (!second)
            sleep_ms(10);
    }
    snprintf(why, sizeof why,
             "first wait rc %d code %d; gate held %d; second continue %s",
             cont_twice_rc, code, held, second ? "reported" : "lost");
    rc = !(cont_twice_rc == 0 && code == CLD_CONTINUED && held && second);
    check(rc == 0, name, why);
out:
    (void) close(hold); /* the child exits */
    (void) close(rfd);
    (void) test_kill_reap_ms(cont_twice_pid, NULL, 2000);
    return rc;
}

/* What the new image of --kill-exec-wait reports on stdout. */
struct exec_wait_report {
    pid_t got;     /* what its thread's wait for the live child returned */
    int tid_same;  /* that thread had the number of the old image's waiter */
    int zombie_ok; /* the zombie was still there to reap afterwards */
};

static pid_t exec_wait_target;
static _Atomic pid_t exec_wait_got = -2;

static void *exec_wait_thread(void *arg)
{
    int st;

    (void) arg;
    exec_wait_got = waitpid(exec_wait_target, &st, 0);
    return NULL;
}

static void *exec_rlimit_thread(void *arg)
{
    struct rlimit rl;

    (void) arg;
    (void) getrlimit(RLIMIT_NOFILE, &rl); /* ended by the exec */
    return NULL;
}

/* The process --kill-exec-wait runs: it starts a child that exits at once and
 * one that sleeps, reports both pids, and on 'g' from stdin starts a thread
 * waiting for the first ('r': one asking for a limit instead); on 'x' it execs
 * into --kill-exec-wait-new, passing the pids and that thread's number.
 */
static int exec_wait_old(void)
{
    char *live_argv[] = {"syscall_testing", "--kill-wait-sleeper", NULL};
    char *zombie_argv[] = {"true", NULL};
    pid_t pids[2];
    siginfo_t si;
    pthread_t t;
    char c, a[16], b[16], n[24];

    /* The first is a zombie before its pid is reported. */
    if (posix_spawn(&pids[0], "/bin/true", NULL, NULL, zombie_argv, NULL) !=
            0 ||
        waitid(P_PID, (id_t) pids[0], &si, WEXITED | WNOWAIT) != 0 ||
        posix_spawn(&pids[1], "/bin/syscall_testing", NULL, NULL, live_argv,
                    NULL) != 0)
        return 3;
    if (write(1, pids, sizeof pids) != sizeof pids)
        return 4;
    if (read(0, &c, 1) != 1 || (c != 'g' && c != 'r'))
        return 5;
    exec_wait_target = pids[0];
    if (pthread_create(&t, NULL, c == 'g' ? exec_wait_thread : exec_rlimit_thread,
                       NULL) != 0)
        return 6;
    if (read(0, &c, 1) != 1 || c != 'x')
        return 7;
    snprintf(a, sizeof a, "%d", (int) pids[0]);
    snprintf(b, sizeof b, "%d", (int) pids[1]);
    snprintf(n, sizeof n, "%ld", (long) t);
    char *argv[] = {"syscall_testing", "--kill-exec-wait-new", a, b, n, NULL};

    (void) execv("/bin/syscall_testing", argv);
    return 8;
}

/* The new image: a thread waits for the live child; once it returns, look for
 * the zombie with WNOHANG and report.
 */
static int exec_wait_new(pid_t zombie, pid_t live, long tid)
{
    struct exec_wait_report r = {0};
    pthread_t t;
    int st;

    exec_wait_target = live;
    if (pthread_create(&t, NULL, exec_wait_thread, NULL) != 0)
        return 9;
    (void) pthread_join(t, NULL);
    r.got = exec_wait_got;
    r.tid_same = (long) t == tid;
    r.zombie_ok = waitpid(zombie, &st, WNOHANG) == zombie;
    return write(1, &r, sizeof r) == sizeof r ? 0 : 11;
}

/* The fixture of the exec reuse cases: the child of --kill-exec-wait (pids: its
 * zombie and live children), whose old image's request (cmd) is held at gate's
 * stage 1 while the process execs and the new image's thread of the same number
 * queues a wait for the live child. keys[0] is roottask.wait_entries; counts[]
 * gets each key's value before the exec.
 */
struct exec_reuse {
    pid_t pid, pids[2];
    int hold, rfd;
};

static bool exec_reuse_start(const char *name, unsigned gate, unsigned stage,
                             char cmd,
                             const char *const *keys, long *counts, int nkeys,
                             struct exec_reuse *x)
{
    static const char *const steps[] = {
        "spawn", "pids",  "gate", "old request", "the request held",
        "count", "exec", "new waiter queued",
    };
    int step = 0, err = 0;
    long now = -1;
    char why[96];

    x->pids[0] = x->pids[1] = -1;
    x->pid = pipe_spawn("--kill-exec-wait", &x->hold, &x->rfd);
    if (x->pid >= 0 &&
        (step = 1, test_read_full(x->rfd, x->pids, sizeof x->pids, 5000)) &&
        (step = 2, err = test_jobctl_debug(gate, x->pid)) == EOK &&
        (step = 3, write(x->hold, &cmd, 1) == 1) &&
        (step = 4, err = test_jobctl_debug_until(stage, 1, 5000)) == EOK &&
        (step = 5, kstats_quiet(-1, keys, counts, nkeys) == 0) &&
        (step = 6, write(x->hold, "x", 1) == 1) &&
        (step = 7, kstats_wait(-1, keys[0], counts[0] + 1, 1, &now) == 0))
        return true;
    (void) test_jobctl_debug(gate, 0);
    snprintf(why, sizeof why, "fixture: %s failed (%d)", steps[step], err);
    test_fail(name, why);
    return false;
}

static void exec_reuse_end(struct exec_reuse *x)
{
    int st;

    if (x->pids[1] > 0)
        (void) kill(x->pids[1], SIGKILL);
    if (x->hold >= 0)
        (void) close(x->hold);
    if (x->rfd >= 0)
        (void) close(x->rfd);
    if (x->pid > 0)
        (void) test_kill_reap_ms(x->pid, &st, 2000);
}

/* A wait answers only the thread that asked. A waitpid request that roottask
 * received from a thread of the old image and that is held up across the whole
 * exec names, by its rcvid, whichever thread of the new image reuses that
 * thread's number; that one must not get the old request's answer. The old
 * image's wait for a zombie child is held before roottask takes the process's
 * lock (PGRP_DEBUG_WAIT_ENTRY_GATE) while the process execs and the new image's
 * thread of the same number queues a wait for a live child; the held request
 * then finds the zombie. A debug-inject stage: the gate needs
 * CONFIG_DEBUG_INJECT.
 */
int test_wait_exec_reuse(void)
{
    static const char name[] =
        "waitpid: a wait held across exec does not answer the new image";
    static const char *const keys[] = {"roottask.wait_entries"};
    struct exec_wait_report r = {-1, 0, 0};
    struct exec_reuse x = {.hold = -1, .rfd = -1};
    long before = -1;
    int rc = 1;
    bool held, checked, got;
    char why[200];

    if (test_jobctl_debug(PGRP_DEBUG_WAIT_ENTRY_GATE, 0) == ENOSYS)
        return TC_EXIT_SKIP;
    if (!exec_reuse_start(name, PGRP_DEBUG_WAIT_ENTRY_GATE,
                          PGRP_DEBUG_WAIT_ENTRY_STAGE, 'g', keys, &before, 1,
                          &x))
        goto out;

    /* The new image's wait is queued. The roottask thread that queued it goes
     * back to receive, which ends its serving the request; until then the
     * kernel refuses another thread's answer to it anyway, and the stale answer
     * this looks for would not be given: let it get there. Then let the old
     * request go on, through its check (gate 2), which it leaves with the
     * process's lock held. The live child's death answers its parent's waits
     * under that lock, so after the old request is done with it.
     */
    sleep_ms(100);
    (void) test_jobctl_debug(PGRP_DEBUG_WAIT_ENTRY_GATE, -2);
    checked = test_jobctl_debug_until(PGRP_DEBUG_WAIT_ENTRY_STAGE, 2, 5000) == EOK;
    held = test_jobctl_debug(PGRP_DEBUG_WAIT_ENTRY_STAGE, 0) == EOK;
    (void) test_jobctl_debug(PGRP_DEBUG_WAIT_ENTRY_GATE, 0);
    (void) kill(x.pids[1], SIGKILL);
    got = test_read_full(x.rfd, &r, sizeof r, 5000);
    snprintf(why, sizeof why,
             "new image's wait got %d (live child %d, zombie %d); same thread "
             "number %d; zombie still there %d; gates held %d, passed %d; "
             "report %d",
             (int) r.got, (int) x.pids[1], (int) x.pids[0], r.tid_same,
             r.zombie_ok, held, checked, got);
    /* A thread of another number would make the case vacuous. */
    rc = !(got && r.tid_same && r.got == x.pids[1] && r.zombie_ok && held &&
           checked);
    check(rc == 0, name, why);
out:
    exec_reuse_end(&x);
    return rc;
}

/* The same for any other request the dispatcher answers. The old image's
 * getrlimit is held before roottask takes the process's lock
 * (PGRP_DEBUG_RLIMIT_ENTRY_GATE) while the process execs and the new image's
 * thread of the same number queues a wait for a live child; the held request
 * then takes the lock and its answer must not end that wait. Its refusal is
 * counted (ipc.reply_stale_gen_refusals), which tells when it is done. A
 * debug-inject stage.
 */
int test_rlimit_exec_reuse(void)
{
    static const char name[] =
        "getrlimit: an answer held across exec does not end the new image's "
        "wait";
    static const char *const keys[] = {"roottask.wait_entries",
                                       "ipc.reply_stale_gen_refusals"};
    struct exec_wait_report r = {-1, 0, 0};
    struct exec_reuse x = {.hold = -1, .rfd = -1};
    long counts[2] = {-1, -1}, refused = -1;
    int rc = 1;
    bool held, got, counted;
    char why[224];

    if (test_jobctl_debug(PGRP_DEBUG_RLIMIT_ENTRY_GATE, 0) == ENOSYS)
        return TC_EXIT_SKIP;
    if (!exec_reuse_start(name, PGRP_DEBUG_RLIMIT_ENTRY_GATE,
                          PGRP_DEBUG_RLIMIT_ENTRY_STAGE, 'r', keys, counts, 2,
                          &x))
        goto out;

    /* As in test_wait_exec_reuse: let the thread that queued the new wait go
     * back to receive, then let the held request go on.
     */
    sleep_ms(100);
    (void) test_jobctl_debug(PGRP_DEBUG_RLIMIT_ENTRY_GATE, -1);
    counted = kstats_wait(-1, keys[1], counts[1] + 1, 1, &refused) == 0;
    held = test_jobctl_debug(PGRP_DEBUG_RLIMIT_ENTRY_STAGE, 0) == EOK;
    (void) test_jobctl_debug(PGRP_DEBUG_RLIMIT_ENTRY_GATE, 0);
    (void) kill(x.pids[1], SIGKILL);
    got = test_read_full(x.rfd, &r, sizeof r, 5000);
    snprintf(why, sizeof why,
             "new image's wait got %d (live child %d); same thread number %d; "
             "gate held %d; %s %ld to %ld; report %d",
             (int) r.got, (int) x.pids[1], r.tid_same, held, keys[1],
             counts[1], refused, got);

    /* The refusal is the held answer's: only then has the wait been passed the
     * answer and the case shown anything.
     */
    rc = !(got && r.tid_same && r.got == x.pids[1] && held && counted);
    check(rc == 0, name, why);
out:
    exec_reuse_end(&x);
    return rc;
}

/* The process --kill-detach-37 runs: on a byte from stdin it detaches with
 * status 37, says so on stdout, and exits once stdin closes.
 */
static int detach_37_child(void)
{
    char c;

    if (read(0, &c, 1) != 1 || rtmux_detach(37) != 0)
        return 3;
    if (write(1, "D", 1) != 1)
        return 4;
    while (read(0, &c, 1) > 0)
        ;
    return 0;
}

static pid_t wait_detach_pid;
static _Atomic int wait_detach_rc = -2;
static siginfo_t wait_detach_si;

static void *wait_detach_waiter(void *arg)
{
    (void) arg;
    wait_detach_rc = waitid(P_PID, (id_t) wait_detach_pid, &wait_detach_si,
                            WEXITED) == 0
                         ? 0
                         : errno;
    return NULL;
}

/* The process --kill-wait-detach runs: a thread waits for a child's exit, and
 * the child then detaches with status 37 and stays: released once the wait is
 * queued (roottask.wait_entries). 0 once the wait reported CLD_EXITED with
 * status 37 for that child within 5 s and the child was still there, 1 if it
 * still waited, 2 if it reported something else, 3 or more if the fixture
 * failed.
 */
static int wait_detach_child(void)
{
    static const char *const key = "roottask.wait_entries";
    long before = -1, held = -1;
    int hold, rfd, rc = 4;
    pthread_t t;
    char c;

    wait_detach_pid = pipe_spawn("--kill-detach-37", &hold, &rfd);
    if (wait_detach_pid < 0)
        return 3;
    if (kstats_quiet(-1, &key, &before, 1) != 0 ||
        pthread_create(&t, NULL, wait_detach_waiter, NULL) != 0 ||
        !test_thread_blocked(t, STATE_REPLY) ||
        kstats_wait(-1, key, before + 1, 1, &held) != 0 ||
        write(hold, "g", 1) != 1)
        goto out;
    for (int i = 0; i < 500 && wait_detach_rc == -2; i++)
        sleep_ms(10);
    if (wait_detach_rc == -2)
        rc = 1;
    else if (wait_detach_rc != 0 || wait_detach_si.si_code != CLD_EXITED ||
             wait_detach_si.si_status != 37 ||
             wait_detach_si.si_pid != wait_detach_pid)
        rc = 2;
    else
        rc = test_read_full(rfd, &c, 1, 5000) && c == 'D' ? 0 : 5;
out:
    (void) close(hold); /* the child exits */
    (void) close(rfd);
    return rc;
}

/* A child that detaches with a wait for its exit queued: the wait reports
 * CLD_EXITED with the detach status (37), for a child that lives on. Before, it
 * was given the child's wait record, which a live child has none of, and read
 * CLD_KILLED with signal 0.
 */
static void test_wait_detach_status(void)
{
    static const char name[] =
        "waitid: a detaching child's waiter gets its status";
    run_kill_helper(name, "--kill-wait-detach", NULL);
}

static void test_wait_many_children(void)
{
    static const char name[] =
        "waitpid: the oldest of more than 256 children is found";
    char *argv[] = {"syscall_testing", "--kill-wait-many", NULL};
    char why[64];
    pid_t child;
    int st = -1;

    /* Its 257 children, alive at once, would read as some 200 leaked processes
     * in a soak lap's census (proc.count, docs/kstats.md).
     */
    if (test_in_laps) {
        test_skip(name, "not inside a lap run: its children would read as a leak");
        return;
    }
    if (posix_spawn(&child, "/bin/syscall_testing", NULL, NULL, argv, NULL) !=
        0) {
        test_fail(name, "spawn failed");
        return;
    }
    if (!test_waitpid_ms(child, &st, 120000)) {
        (void) kill(child, SIGKILL);
        (void) test_waitpid_ms(child, &st, 5000);
        test_fail(name, "the child did not finish");
        return;
    }
    if (WIFEXITED(st) && WEXITSTATUS(st) == 99) {
        test_skip(name, "the guest cannot hold 257 live children");
        return;
    }
    snprintf(why, sizeof why, "child status 0x%x (100+ = step)", (unsigned) st);
    check(WIFEXITED(st) && WEXITSTATUS(st) == 0, name, why);
}

/* Cross-process: the child's handler runs on its system thread (the signal
 * arrives as a notification), and its blocked reader must still get EINTR.
 */
static void *eintr_remote_reader(void *arg)
{
    char b;

    errno = 0;
    ej.ret = read(ej.fds[0], &b, 1);
    ej.err = errno;
    __atomic_store_n(&ej.done, 1, __ATOMIC_RELEASE);
    return arg;
}

static void *eintr_busy(void *arg)
{
    while (!__atomic_load_n(&ej.done, __ATOMIC_ACQUIRE))
        ;
    return arg;
}

enum { EINTR_REMOTE_PRIO = 20 };

/* sem_timedwait first tries a nonblocking read on the same connection.
 * Only the blocking read arms a reply timeout.
 */
static int eintr_parent_waiting(const procfs_status *st, const void *arg)
{
    return st->state == STATE_REPLY && st->blocked.connect.pid == ROOTTASK_PID &&
           st->blocked.connect.coid == *(const int *) arg &&
           (st->timeout & RTMUX_TIMEOUT_REPLY);
}

static int eintr_remote_child(bool pin, int parent_coid)
{
    sem_t *ready = kill_sem("eready", 0, 0);
    pthread_t t;

    if (ready == SEM_FAILED || pipe(ej.fds) != 0)
        return 100;
    if (pin) {
        long n = sysconf(_SC_NPROCESSORS_ONLN);

        /* An idle hart could steal the worker after it replies to the
         * poster. Keep each other hart busy above its base (10) but
         * below the loan (20). Each thread inherits its hart.
         */
        if (n < 1 || n > 32)
            return 107;
        for (long i = 1; i < n; i++) {
            if (test_pin_mask(1U << i) != 0 ||
                test_start_thread(&t, SCHED_FIFO, 15, eintr_busy, NULL) != EOK)
                return 105;
        }
        if (test_pin_mask(1U) != 0)
            return 106;
    }
    eintr_install(0);
    if (pthread_create(&t, NULL, eintr_remote_reader, NULL) != 0)
        return 101;

    /* The parent signals once ready is posted, so the reader must be parked in
     * read() first; a run of yields did not ensure that on a loaded host. This
     * wait is over before the signal can come, so the main thread's sleeps here
     * cannot take the interrupt.
     */
    if (!test_thread_blocked(t, STATE_REPLY))
        return 104;

    /* An early post would only increment the count, bypassing both replies. */
    int fd = test_proc_open(getppid());
    bool waiting = fd >= 0 &&
                   test_tid_wait(fd, 1, 3000, eintr_parent_waiting, &parent_coid);

    if (fd >= 0)
        (void) close(fd);
    if (!waiting)
        return 108;
    if (pin) {
        struct sched_param sp;

        if (__sched_get(0, 0, &sp) != SCHED_FIFO ||
            sp.sched_priority != EINTR_REMOTE_PRIO)
            return 110;
    }
    if (sem_post(ready) == -1)
        return 109;

    /* Spin, not sleep_ms(): a sleeping main thread would itself be a registered
     * waiter with a lower tid than the reader, and take the interrupt.
     */
    for (int i = 0; i < 5000000 && !__atomic_load_n(&ej.done, __ATOMIC_ACQUIRE);
         i++)
        sched_yield();
    if (!ej.done)
        return 102;
    return ej.ret == -1 && ej.err == EINTR && eintr_hits == 1 ? 0 : 103;
}

static bool eintr_remote_case(const char *name, bool pin)
{
    char coid[16];
    sem_t *sem = kill_sem("eready", 0, 1);
    struct timespec dl;
    pid_t child;
    bool ready, reaped = false;
    int status = -1;

    if (sem == SEM_FAILED) {
        test_fail(name, "could not create eready");
        return true;
    }
    snprintf(coid, sizeof coid, "%d", (int) sem->count);
    child = si_spawn(pin ? "--kill-eintr-pinned" : "--kill-eintr", coid,
                     pin ? EINTR_REMOTE_PRIO : 0);
    if (child < 0) {
        test_fail(name, "spawn failed");
        reaped = true; /* no child left to share "eready" */
        goto out;
    }
    (void) clock_gettime(CLOCK_REALTIME, &dl);
    dl.tv_sec += 5;
    ready = sem_timedwait(sem, &dl) == 0;
    if (!ready)
        goto kill_child;
    sleep_ms(10);
    if (kill(child, SIGUSR1) != 0) {
        char why[96];

        snprintf(why, sizeof why, "kill(SIGUSR1) failed: %s", strerror(errno));
        test_fail(name, why);
        goto kill_child;
    }
    if (!test_waitpid_ms(child, &status, 5000)) {
        test_fail(name, "child did not exit after SIGUSR1");
        goto kill_child;
    }
    reaped = true;
    if (WIFEXITED(status) && WEXITSTATUS(status) == 0) {
        test_ok(name);
    } else if (WIFEXITED(status) && WEXITSTATUS(status) == 102) {
        test_fail(name, "child exhausted its yields waiting for the reader");
    } else {
        char why[64];

        snprintf(why, sizeof why, "child status 0x%x (100+ = fixture step)",
                 (unsigned) status);
        test_fail(name, why);
    }
    goto out;

kill_child:
    if (kill(child, SIGKILL) != 0 && errno != ESRCH)
        test_fail(name, "SIGKILL failed");
    reaped = test_waitpid_ms(child, &status, 5000);
    if (!ready && reaped && WIFEXITED(status) && WEXITSTATUS(status) >= 100) {
        char why[64];

        snprintf(why, sizeof why, "child setup step %d failed",
                 WEXITSTATUS(status));
        test_fail(name, why);
    } else if (!ready) {
        test_fail(name, "child did not signal readiness");
    }
    if (!reaped)
        test_fail(name, "child not reaped within 5 s after SIGKILL");
out:
    (void) sem_close(sem);
    kill_sem_drop("eready", 0);
    return reaped;
}

static void test_eintr_remote(void)
{
    const char *name = "eintr_remote at FIFO 20";
    struct sched_param saved, high = {.sched_priority = EINTR_REMOTE_PRIO};
    int policy;

    if (!eintr_remote_case("eintr_remote: a signal from another process "
                           "interrupts the reader",
                           false)) {
        test_skip(name, "earlier child not reaped; it still shares \"eready\"");
        return;
    }

    /* Guard the FIFO 21 raise in reply_post_and_waiter. With both clients
     * at 20, the worker answers the poster first. If it drops to 10 before
     * answering the waiter, the spinning poster can starve it.
     */
    policy = __sched_get(0, 0, &saved);
    if (policy == -1 || __sched_set(0, 0, SCHED_FIFO, &high) != EOK) {
        test_fail(name, "could not set up scheduling");
        return;
    }
    if (test_pin_mask(1U) != 0) {
        test_fail(name, "could not pin parent");
    } else {
        (void) eintr_remote_case(name, true);
        if (test_pin_mask(~0U) != 0)
            test_fail(name, "could not restore runmask");
    }
    if (__sched_set(0, 0, policy, &saved) != EOK)
        test_fail(name, "could not restore scheduling");
}

/* thread_ctl(RTMUX_TCTL_INTERRUPT) refusals: it only breaks a thread of the
 * caller's own process that is in an interruptible wait.
 */
static void *eintr_mutex_waiter(void *arg)
{
    pthread_mutex_lock((pthread_mutex_t *) arg);
    pthread_mutex_unlock((pthread_mutex_t *) arg);
    __atomic_store_n(&ej.done, 1, __ATOMIC_RELEASE);
    return NULL;
}

static void test_eintr_ctl_negative(void)
{
    pthread_mutex_t m = PTHREAD_MUTEX_INITIALIZER;
    pthread_t t;
    int blocked;

    errno = 0;
    check(thread_ctl(RTMUX_TCTL_INTERRUPT, (void *) 0L) == -1 && errno == EINVAL,
          "eintr_ctl: tid 0 is EINVAL", "wrong result");
    errno = 0;
    check(thread_ctl(RTMUX_TCTL_INTERRUPT, (void *) 100000L) == -1 &&
              errno == ESRCH,
          "eintr_ctl: an unknown tid (e.g. another process's) is ESRCH",
          "wrong result");
    errno = 0;
    check(thread_ctl(RTMUX_TCTL_INTERRUPT, (void *) (long) pthread_self()) ==
                  -1 &&
              errno == EAGAIN,
          "eintr_ctl: the running caller is EAGAIN", "wrong result");

    ej.done = 0;
    pthread_mutex_lock(&m);
    pthread_create(&t, NULL, eintr_mutex_waiter, &m);

    /* The refusal is only shown on a thread already in its mutex wait: a fixed
     * pause let a loaded host try it on one that had not got there.
     */
    blocked = test_thread_blocked(t, STATE_MUTEX);
    errno = 0;
    check(blocked && thread_ctl(RTMUX_TCTL_INTERRUPT, (void *) (long) t) == -1 &&
              errno == EAGAIN && !ej.done,
          "eintr_ctl: a mutex wait is never interrupted (EAGAIN)",
          blocked ? "mutex waiter was disturbed" : "the waiter never blocked on the mutex");
    pthread_mutex_unlock(&m);
    pthread_join(t, NULL);
}

/* SMP race check: one worker blocks and is interrupted 300 times while the
 * signaller races its wake against the block (at CPUS>1 they are on different
 * harts). A lost interrupt would hang the worker, a double wake would corrupt
 * the sem waitlist or hit the force_ready double-unlink guards.
 */
#define EINTR_STRESS_ITERS 300
static volatile int stress_count;

static void *eintr_stress_worker(void *arg)
{
    (void) arg;
    for (int i = 0; i < EINTR_STRESS_ITERS; i++) {
        if (sem_wait(&ej.sem) == -1 && errno == EINTR)
            stress_count++;
    }
    __atomic_store_n(&ej.done, 1, __ATOMIC_RELEASE);
    return NULL;
}

static void test_eintr_stress(void)
{
    pthread_t t;
    int sent = 0;

    (void) sem_init(&ej.sem, 0, 0);
    eintr_install(0);
    stress_count = 0;
    ej.done = 0;
    pthread_create(&t, NULL, eintr_stress_worker, NULL);
    while (!__atomic_load_n(&ej.done, __ATOMIC_ACQUIRE) && sent < 200000) {
        (void) kill(getpid(), SIGUSR1);
        sent++;
        sched_yield();
    }
    check(ej.done && stress_count == EINTR_STRESS_ITERS,
          "eintr_stress: every interrupted sem_wait returned EINTR",
          "lost or extra interrupt");
    if (!ej.done)
        for (int i = 0; i < EINTR_STRESS_ITERS; i++)
            (void) sem_post(&ej.sem);
    pthread_join(t, NULL);
    eintr_uninstall();
    (void) sem_destroy(&ej.sem);
}

/* A thread cancelled inside a wrapped call must leave the waiter list: a stale
 * record would be chosen as the lowest tid and starve the next real waiter.
 */
static void test_eintr_cancel_purge(void)
{
    pthread_t a, b;
    int blocked;

    eintr_reset_pipe();
    eintr_install(0);
    ej.kind = EK_READ;
    ej.done = 0;
    ej.started = 0;
    pthread_create(&a, NULL, eintr_worker, NULL);

    /* Cancelled before it blocked, the reader would never have registered a
     * waiter record, and the purge below would go untested.
     */
    blocked = test_thread_blocked(a, STATE_REPLY);
    (void) pthread_cancel(a);
    pthread_join(a, NULL);
    check(blocked && !ej.done, "eintr_cancel_purge: cancelled reader never returned",
          blocked ? "reader completed instead of being cancelled"
                  : "the reader never blocked in read()");

    b = eintr_start(EK_READ);
    (void) kill(getpid(), SIGUSR1);
    check(eintr_wait_done(2000) && ej.ret == -1 && ej.err == EINTR,
          "eintr_cancel_purge: next waiter is interrupted, not a stale record",
          "stale waiter swallowed the interrupt");
    if (!ej.done)
        (void) write(ej.fds[1], "x", 1);
    if (b)
        pthread_join(b, NULL);
    eintr_uninstall();
    eintr_close_pipe();
}

/* a timed wait that starts while the signal-state lock is held */

/* A timed wait registers as an interruptible waiter, under libc's signal-state
 * lock, once a handler without SA_RESTART is installed. Registering after the
 * timeout is armed lost the timeout when that lock was contended: the wake from
 * the lock ended it, and the wait then blocked with no deadline. Here a
 * low-priority thread reinstalls such a handler in a loop, so it holds the lock
 * most of its time, and a higher one wakes from a raw sleep (which takes no
 * libc lock) at varying points, preempting it, and starts a 100 ms timed wait.
 * Each wait must time out within 1 s; the test thread, above both, ends one
 * that does not. On one hart the old order failed the unnamed semaphore, the
 * condition variable and poll; on four the threads seldom meet. A named
 * semaphore's sem_trywait registers (its read does) before the timeout is
 * armed, which settles the contention first, so its case here only checks that
 * the wait still times out.
 */
enum { TL_SEM, TL_NAMED_SEM, TL_COND, TL_POLL };

#define TL_ROUNDS 24
#define TL_ENOUGH 10
#define TL_LIMIT_MS 1000

static struct {
    volatile int stop, in_sigaction, done;
    uint64_t start_ms; /* atomic: when the current wait began, 0 between */
    int kind, bad, contended;
    sem_t sem, *named;
    pthread_mutex_t mu;
    pthread_cond_t cv;
    int pipefd[2];
} tl;

static void tl_handler(int signo)
{
    (void) signo;
}

static uint64_t tl_now_ms(void)
{
    return test_mono_ns() / 1000000u;
}


static void *tl_hammer(void *arg)
{
    struct sigaction sa;

    (void) arg;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = tl_handler;
    while (!tl.stop) {
        tl.in_sigaction = 1;
        (void) sigaction(SIGUSR2, &sa, NULL);
        tl.in_sigaction = 0;
    }
    return NULL;
}

/* One timed wait with a 100 ms deadline: 0 when it timed out. */
static int tl_wait_once(void)
{
    struct timespec ts;
    int r;

    if (tl.kind == TL_POLL) {
        struct pollfd p = {.fd = tl.pipefd[0], .events = POLLIN};

        return poll(&p, 1, 100) == 0 ? 0 : -1;
    }
    clock_gettime(CLOCK_REALTIME, &ts);
    ts.tv_nsec += 100000000L;
    if (ts.tv_nsec >= 1000000000L) {
        ts.tv_sec++;
        ts.tv_nsec -= 1000000000L;
    }
    if (tl.kind == TL_COND) {
        pthread_mutex_lock(&tl.mu);
        r = pthread_cond_timedwait(&tl.cv, &tl.mu, &ts);
        pthread_mutex_unlock(&tl.mu);
        return r == ETIMEDOUT ? 0 : -1;
    }
    r = sem_timedwait(tl.kind == TL_SEM ? &tl.sem : tl.named, &ts);
    return r == -1 && errno == ETIMEDOUT ? 0 : -1;
}

static void *tl_waiter(void *arg)
{
    (void) arg;
    for (int i = 0; i < TL_ROUNDS && !tl.stop; i++) {
        uint64_t t0;

        test_nap_ns(20000u + (uint64_t) (i % 7) * 13000u);
        tl.contended += tl.in_sigaction;
        t0 = tl_now_ms();
        __atomic_store_n(&tl.start_ms, t0, __ATOMIC_RELEASE);
        if (tl_wait_once() != 0 || tl_now_ms() - t0 >= TL_LIMIT_MS)
            tl.bad = 1;
        __atomic_store_n(&tl.start_ms, 0, __ATOMIC_RELEASE);
        /* Enough waits have started under the lock to have shown the bug. */
        if (tl.bad || tl.contended >= TL_ENOUGH)
            break;
    }
    tl.done = 1;
    return NULL;
}

/* End a wait that outlived its limit. */
static void tl_unblock(void)
{
    if (tl.kind == TL_SEM)
        (void) sem_post(&tl.sem);
    else if (tl.kind == TL_NAMED_SEM)
        (void) sem_post(tl.named);
    else if (tl.kind == TL_POLL)
        (void) !write(tl.pipefd[1], "x", 1);
    else {
        pthread_mutex_lock(&tl.mu);
        pthread_cond_signal(&tl.cv);
        pthread_mutex_unlock(&tl.mu);
    }
}

static void test_timed_wait_lock_held_kind(int kind)
{
    static const char *const names[] = {
        "timed wait: sem_timedwait times out with the signal lock held",
        "timed wait: named sem_timedwait times out with the signal lock held",
        "timed wait: pthread_cond_timedwait times out with the signal lock held",
        "timed wait: poll times out with the signal lock held",
    };
    struct sched_param sp;
    pthread_t hammer, waiter;
    int policy, hung = 0;
    const char *fail = NULL;
    char detail[96];

    memset(&tl, 0, sizeof tl);
    tl.kind = kind;
    tl.pipefd[0] = tl.pipefd[1] = -1;
    if (pthread_getschedparam(pthread_self(), &policy, &sp) != 0 ||
        sem_init(&tl.sem, 0, 0) != 0 ||
        pthread_mutex_init(&tl.mu, NULL) != 0 ||
        pthread_cond_init(&tl.cv, NULL) != 0 || pipe(tl.pipefd) != 0 ||
        (kind == TL_NAMED_SEM &&
         (tl.named = kill_sem("tl", 0, 1)) == SEM_FAILED)) {
        tl.named = NULL;
        fail = "setup failed";
        goto out;
    }
    if (test_start_thread(&hammer, SCHED_FIFO, sp.sched_priority - 2,
                          tl_hammer, NULL) != 0) {
        fail = "could not start the sigaction thread";
        goto out;
    }
    if (test_start_thread(&waiter, SCHED_FIFO, sp.sched_priority - 1,
                          tl_waiter, NULL) != 0) {
        tl.stop = 1;
        pthread_join(hammer, NULL);
        fail = "could not start the waiting thread";
        goto out;
    }

    /* A wake can be lost (a condition signalled before the waiter waits), so a
     * wait found over its limit is woken again on every pass until it ends.
     */
    while (!tl.done) {
        uint64_t start, now;

        test_nap_ns(50000000u);
        start = __atomic_load_n(&tl.start_ms, __ATOMIC_ACQUIRE);
        now = tl_now_ms();
        if (hung || (start != 0 && now > start + TL_LIMIT_MS)) {
            hung = 1;
            tl.stop = 1;
            tl_unblock();
        }
    }
    tl.stop = 1;
    pthread_join(waiter, NULL);
    pthread_join(hammer, NULL);
    snprintf(detail, sizeof detail,
             "%s; %d of the waits began with the lock likely held",
             hung ? "a wait outlived its 100 ms deadline by 1 s"
                  : tl.bad ? "a wait did not time out"
                           : "no wait began while the lock was held",
             tl.contended);
    check(!hung && !tl.bad && tl.contended > 0, names[kind], detail);
out:
    if (fail)
        check(0, names[kind], fail);
    if (tl.named != NULL) {
        (void) sem_close(tl.named);
        kill_sem_drop("tl", 0);
    }
    if (tl.pipefd[0] != -1) {
        close(tl.pipefd[0]);
        close(tl.pipefd[1]);
    }
    (void) sem_destroy(&tl.sem);
    pthread_cond_destroy(&tl.cv);
    pthread_mutex_destroy(&tl.mu);
}

static void test_timed_wait_lock_held(void)
{
    struct sigaction old;

    (void) sigaction(SIGUSR2, NULL, &old);
    test_timed_wait_lock_held_kind(TL_SEM);
    test_timed_wait_lock_held_kind(TL_NAMED_SEM);
    test_timed_wait_lock_held_kind(TL_COND);
    test_timed_wait_lock_held_kind(TL_POLL);
    (void) sigaction(SIGUSR2, &old, NULL);
}

static void test_eintr(void)
{
    test_eintr_read_pipe();
    test_eintr_nanosleep();
    test_eintr_sem_wait();
    test_eintr_cond_wait();
    test_eintr_poll();
    test_restart_read();
    test_eintr_masked_thread();
    test_eintr_one_waiter();
    test_eintr_waitpid();
    test_eintr_remote();
    test_eintr_ctl_negative();
    test_eintr_cancel_purge();
    test_eintr_stress();
    test_timed_wait_lock_held();
}

static void test_signalled_exit(void)
{
    static const struct {
        char *action;
        int signo;
    } cases[] = {{"term", SIGTERM}, {"raise", SIGUSR1},
                 {"ignore", SIGABRT}, {"catch", SIGABRT}, {"exit", 0}};
    for (unsigned i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
        pid_t pid;
        int status;
        char *argv[] = {"syscall_testing", "--kill-termination", cases[i].action, NULL};
        if (cases[i].signo == SIGTERM)
            kill_sem_create("terminate", 0);
        int rc = posix_spawn(&pid, "/bin/syscall_testing", NULL, NULL, argv, NULL);
        if (rc) {
            if (cases[i].signo == SIGTERM)
                kill_sem_drop("terminate", 0);
            test_fail("spawn signal termination child", strerror(rc));
            continue;
        }
        if (cases[i].signo == SIGTERM) {
            int ready = kill_wait_sem("terminate", 0, 3000);
            check(ready && kill(pid, SIGTERM) == 0, "deliver SIGTERM to ready child", NULL);
            kill_sem_drop("terminate", 0);
        }
        pid_t waited = waitpid(pid, &status, 0);
        if (cases[i].signo) {
            check(waited == pid && WIFSIGNALED(status) &&
                      WTERMSIG(status) == cases[i].signo,
                  "wait reports terminating signal", cases[i].action);
        } else {
            check(waited == pid && WIFEXITED(status) &&
                      WEXITSTATUS(status) == 128 + SIGTERM,
                  "wait preserves an ordinary high exit status", NULL);
        }
    }
}

/* The signal mask of a handler, a pselect and a jump out of a handler
 *
 * The process keeps one mask. Each child below ends with what it changed undone
 * and checks that SIGUSR1 and SIGUSR2 are delivered again (exit 0), or exits
 * with the step that went wrong.
 */
static _Atomic int scope_entered, scope_release, scope_returned, scope_runs;
static _Atomic int scope_hits, scope_queued, scope_cleanup_saw;
static _Atomic int scope_cleanups, scope_idle_hold, scope_idle_held;
static _Atomic int scope_nudged, scope_on_worker, scope_saw, scope_leave;
static _Atomic pid_t scope_queued_pid;
static pthread_t scope_main, scope_thread;
static int scope_pipe[2] = {-1, -1};
static sigjmp_buf scope_jmp;

/* Ends the pselect it started during, by making its pipe readable, and is held
 * until that pselect has returned.
 */
static void scope_held_handler(int signo)
{
    (void) signo;
    scope_entered = 1;
    (void) write(scope_pipe[1], "x", 1);
    while (!scope_release)
        sleep_ms(5); /* the parent's watchdog bounds the fixture */
    scope_returned = 1;
}

/* Runs on the thread that unblocked the signal, which is cancelled in it. */
static void scope_cancel_handler(int signo)
{
    (void) signo;
    scope_runs += pthread_equal(pthread_self(), scope_thread);
    scope_entered = 1;
    for (;;)
        (void) sleep(10); /* a cancellation point */
}

static void scope_jump_handler(int signo)
{
    (void) signo;
    scope_runs++;
    if (scope_runs == 1)
        siglongjmp(scope_jmp, 1);
}

static void scope_exit_handler(int signo)
{
    (void) signo;
    scope_runs++;
    pthread_exit(NULL);
}

static void scope_count_handler(int signo)
{
    (void) signo;
    scope_hits++;
}

/* SIGUSR2 queued behind the cancelled handler's mask. */
static void scope_queued_handler(int signo, siginfo_t *si, void *uc)
{
    (void) signo;
    (void) uc;
    scope_queued_pid = si->si_pid;
    scope_queued++;
}

/* Raise SIGUSR1 once the main thread waits in its pselect. */
static void *scope_kill_waiting(void *arg)
{
    (void) arg;
    if (test_thread_blocked(scope_main, STATE_RECEIVE))
        (void) kill(getpid(), SIGUSR1);
    return NULL;
}

/* Block SIGUSR1, raise it, and unblock it: this thread delivers it itself (a
 * signal sent to the own process is taken by the sender).
 */
static void scope_take_here(void)
{
    sigset_t s;

    sigemptyset(&s);
    sigaddset(&s, SIGUSR1);
    (void) sigprocmask(SIG_BLOCK, &s, NULL);
    (void) kill(getpid(), SIGUSR1);
    (void) sigprocmask(SIG_UNBLOCK, &s, NULL);
}

/* The cancelled thread's outer cleanup: the queued SIGUSR2 is delivered while
 * it still runs, not by the thread once its cleanups are done.
 */
static void scope_cleanup_wait(void *arg)
{
    (void) arg;
    scope_cleanups++;
    scope_cleanup_saw = test_wait_flag(&scope_queued, 1, 3000);
}

/* libc calls this on the system thread between marking itself idle and its
 * receive (syschan-init.c). Armed by the "cancel-idle" child, it holds the
 * system thread there once, on its way back from the nudge the child sent it,
 * until the cancelled thread's outer cleanup runs: the wake that thread sent
 * for the signal it left on its way out came while the system thread was not
 * yet blocked, and must still reach it.
 */
void __rtmux_test_systhrd_idle(void)
{
    int expected = 1;

    if (!scope_nudged ||
        !atomic_compare_exchange_strong(&scope_idle_hold, &expected, 0))
        return;
    scope_idle_held = 1;

    /* 2: released by the cleanup, as the case needs; a hold ended by the
     * bound instead would let an interrupt find the receive blocked, and
     * fails the case.
     */
    if (test_wait_flag(&scope_cleanups, 1, 5000))
        scope_idle_held = 2;
}

static void scope_nudge_handler(int signo)
{
    (void) signo;
    scope_nudged++;
}

/* Workers of the "cancel-many" child, and whether SIGUSR2 ran on one. */
#define SCOPE_WORKERS 10
static pthread_t scope_workers[SCOPE_WORKERS];

static void scope_worker_handler(int signo, siginfo_t *si, void *uc)
{
    (void) signo;
    (void) si;
    (void) uc;
    for (int i = 0; i < SCOPE_WORKERS; i++)
        if (pthread_equal(pthread_self(), scope_workers[i]))
            scope_on_worker = 1;
    scope_queued++;
}

/* A worker's outer cleanup: no worker leaves before every one is on its way
 * out, and SIGUSR2 is delivered while they all run.
 */
static void scope_worker_cleanup(void *arg)
{
    (void) arg;
    scope_cleanups++;

    /* Unbounded here, so that no worker judges before the release, whenever
     * it was cancelled; the parent's watchdog bounds the fixture.
     */
    while (!scope_leave)
        sleep_ms(5);
    if (scope_queued)
        scope_saw++;
}

static void *scope_worker_thread(void *arg)
{
    (void) arg;
    pthread_cleanup_push(scope_worker_cleanup, NULL);
    (void) raise(SIGUSR1); /* runs scope_cancel_handler here */
    pthread_cleanup_pop(0);
    return NULL;
}

static void *scope_cancel_thread(void *arg)
{
    (void) arg;
    scope_thread = pthread_self();
    pthread_cleanup_push(scope_cleanup_wait, NULL);
    scope_take_here();
    pthread_cleanup_pop(0);
    return NULL;
}

static void *scope_jump_thread(void *arg)
{
    (void) arg;
    if (sigsetjmp(scope_jmp, 1) == 0)
        scope_take_here();

    /* Left the first run by the jump: a second must still be taken, and a
     * cancel now finds nothing of the run left to clean up.
     */
    (void) kill(getpid(), SIGUSR1);
    scope_entered = 1;
    for (;;)
        (void) sleep(10); /* a cancellation point */
    return NULL;
}

/* SIGUSR1 pending when a pselect lets it through: its setup delivers it here,
 * and the handler ends the thread.
 */
static void *scope_exit_thread(void *arg)
{
    struct timespec ts = {.tv_sec = 1};
    sigset_t s, none;

    (void) arg;
    sigemptyset(&s);
    sigaddset(&s, SIGUSR1);
    sigemptyset(&none);
    (void) sigprocmask(SIG_BLOCK, &s, NULL);
    (void) kill(getpid(), SIGUSR1);
    (void) pselect(0, NULL, NULL, NULL, &ts, &none);
    return NULL; /* not reached */
}

/* abort()'s own handler: the run ends here, passed. */
static void scope_abort_handler(int signo)
{
    (void) signo;
    _exit(0);
}

/* Waits in a pselect that blocks SIGABRT, until the process ends. */
static void *scope_abort_thread(void *arg)
{
    sigset_t pm;

    (void) arg;
    sigemptyset(&pm);
    sigaddset(&pm, SIGABRT);
    for (;;)
        (void) pselect(0, NULL, NULL, NULL, NULL, &pm);
    return NULL; /* not reached */
}

/* 0 if SIGUSR1 and SIGUSR2 are delivered, 20 + the first that is not. */
static int scope_mask_clear(void)
{
    static const int sigs[] = {SIGUSR1, SIGUSR2};
    struct sigaction sa;

    memset(&sa, 0, sizeof sa);
    sigemptyset(&sa.sa_mask);
    sa.sa_handler = scope_count_handler;
    for (size_t i = 0; i < sizeof sigs / sizeof sigs[0]; i++) {
        int before = scope_hits;

        if (sigaction(sigs[i], &sa, NULL) != 0)
            return 19;
        (void) raise(sigs[i]);
        if (scope_hits != before + 1)
            return 20 + sigs[i];
    }
    return 0;
}

/* Two handlers at once, A on one thread and B on another, edit SIGUSR2, which
 * the base blocks: B unblocks it, then A blocks and raises it. A's block is the
 * later edit, so the signal stays pending while A blocks it, though B's scope
 * opened after A's. Each handler's end takes away its own edit only. In
 * order-b B ends first and A's block stays, until A unblocks it. In order-a
 * A's end lets it through, as B's unblock is then the last edit; B's end, after
 * A's, puts back the base's block.
 * order-churn is order-a with enough edits of SIGUSR2 in A, before B's unblock
 * (ending blocked) and again before A's block (ending unblocked), and in a
 * handler nested in A that returns before A's raise, that their count is
 * renumbered each time: B's unblock, after the first, lets a raise through (a
 * count held at its top would let A's scope, opened first, win); without the
 * renumbering a 15-bit or 16-bit count would wrap between B's unblock and A's
 * block and put B's later; and the last renumbering, with the nested edits
 * gone as it returns, has to keep A's block, in the older scope, after B's
 * unblock (signal-state.c, mask_seq_renumber).
 *
 * order-base: an unblock outside any handler, after B blocked, lets the signal
 * through at once. order-jump: B opens before A; a handler nested in A
 * unblocks, B blocks, and the nested one is left by a jump into A that keeps
 * the mask: B's block still wins over what the jump carried into A, until B
 * ends. order-cancel: a handler nested in A blocks, B unblocks, and A's thread
 * is cancelled in the nested one: until A's scope ends too the block is kept,
 * under B's later unblock while that is in force.
 *
 * The process keeps one mask, so what is tested is the order of the edits of
 * it, not a mask per thread: with one, a signal raised on A's thread would stay
 * pending after A's end as well, as its thread still blocks it.
 */
static _Atomic int ord_a_in, ord_b_in, ord_b_done, ord_a_raised, ord_a_saw;
static _Atomic int ord_a_release, ord_b_release, ord_hits, ord_jumped;
static _Atomic int ord_probed;
static _Atomic int ord_in_cleanup, ord_checked;
static int ord_mode;             /* ORD_* */
static uint64_t ord_deadline_ns; /* ord_wait */
#define ORD_WATCHDOG_MS 30000
static sigjmp_buf ord_jmp;

enum { ORD_B, ORD_A, ORD_CHURN, ORD_BASE, ORD_JUMP, ORD_CANCEL };

/* Until flag is set, in a handler: the helper's watchdog bounds the fixture. */
static void ord_await(_Atomic int *flag)
{
    while (!*flag)
        sleep_ms(1);
}

static void ord_count_handler(int signo)
{
    (void) signo;
    ord_hits++;
}

static void ord_mask(int how, int signo)
{
    sigset_t s;

    sigemptyset(&s);
    sigaddset(&s, signo);
    (void) sigprocmask(how, &s, NULL);
}

/* order-churn: pairs edits of SIGUSR2 in A, each a block and an unblock, the
 * last of them how (each signal has a count of its own); 17000 pass the place
 * the count is renumbered at.
 */
static void ord_churn(int pairs, int how)
{
    if (ord_mode != ORD_CHURN)
        return;
    for (int i = 0; i < pairs; i++) {
        ord_mask(how == SIG_BLOCK ? SIG_UNBLOCK : SIG_BLOCK, SIGUSR2);
        ord_mask(how, SIGUSR2);
    }
}

static void ord_a_cleanup(void *arg)
{
    (void) arg;
    ord_in_cleanup = 1;
    ord_await(&ord_checked);
}

/* Nested in A: cancelled in its run (order-cancel), left by a jump into A
 * (order-jump), or returning after the third churn (order-churn), whose edits
 * end with it, before A raises SIGUSR2.
 */
static void ord_inner_handler(int signo)
{
    (void) signo;
    if (ord_mode == ORD_CHURN) {
        ord_churn(17000, SIG_BLOCK); /* its edits end with it */
        return;
    }
    if (ord_mode == ORD_JUMP) {
        ord_mask(SIG_UNBLOCK, SIGUSR2);
        ord_a_in = 1;
        ord_await(&ord_b_done);
        siglongjmp(ord_jmp, 1);
    }
    ord_mask(SIG_BLOCK, SIGUSR2);
    ord_a_in = 1;
    for (;;)
        (void) sleep(10); /* a cancellation point */
}

static void ord_a_handler(int signo)
{
    (void) signo;
    if (ord_mode == ORD_CANCEL) {
        pthread_cleanup_push(ord_a_cleanup, NULL);
        (void) raise(SIGVTALRM);
        pthread_cleanup_pop(0);
        return;
    }
    if (ord_mode == ORD_JUMP) {
        if (sigsetjmp(ord_jmp, 0) == 0)
            (void) raise(SIGVTALRM);
        ord_jumped = 1;
        ord_await(&ord_a_release);
        return;
    }
    ord_churn(32500, SIG_BLOCK);
    ord_a_in = 1;
    ord_await(&ord_b_done);
    if (ord_mode == ORD_CHURN)
        ord_await(&ord_probed);
    ord_churn(17000, SIG_UNBLOCK);
    ord_mask(SIG_BLOCK, SIGUSR2);
    if (ord_mode == ORD_CHURN)
        (void) raise(SIGVTALRM);
    (void) raise(SIGUSR2);
    ord_a_saw = ord_hits;
    ord_a_raised = 1;
    ord_await(&ord_a_release);
    if (ord_mode == ORD_B) {
        ord_a_saw = ord_hits; /* B has ended: still pending */
        ord_mask(SIG_UNBLOCK, SIGUSR2);
    }
}

static void ord_b_handler(int signo)
{
    (void) signo;
    ord_b_in = 1;
    if (ord_mode != ORD_BASE)
        ord_await(&ord_a_in);
    ord_mask(
        ord_mode == ORD_BASE || ord_mode == ORD_JUMP ? SIG_BLOCK : SIG_UNBLOCK,
        SIGUSR2);
    ord_b_done = 1;
    ord_await(&ord_b_release);
}

static void *ord_raise_thread(void *arg)
{
    (void) raise((int) (intptr_t) arg);
    return NULL;
}

/* Until flag is want, in the main thread, by one deadline for the whole mode,
 * set as it starts: well inside the helper's watchdog (ORD_WATCHDOG_MS).
 */
static int ord_wait(_Atomic int *flag, int want)
{
    while (*flag < want && test_mono_ns() < ord_deadline_ns)
        sleep_ms(1);
    return *flag >= want;
}

/* Start a thread that raises signo, and wait for flag: 1 once both are done. */
static int ord_start(pthread_t *t, int signo, _Atomic int *flag)
{
    return pthread_create(t, NULL, ord_raise_thread,
                          (void *) (intptr_t) signo) == 0 &&
           ord_wait(flag, 1);
}

/* Whether SIGUSR2 raised now runs at once (1) or stays pending (0). */
static int ord_raise_runs(void)
{
    int before = ord_hits;

    (void) raise(SIGUSR2);
    return ord_hits != before;
}

static int mask_order_child(const char *mode)
{
    static const char *const names[] = {
        [ORD_B] = "order-b",         [ORD_A] = "order-a",
        [ORD_CHURN] = "order-churn", [ORD_BASE] = "order-base",
        [ORD_JUMP] = "order-jump",   [ORD_CANCEL] = "order-cancel",
    };
    struct sigaction sa;
    pthread_t ta, tb;

    ord_mode = -1;
    for (int i = 0; i < (int) (sizeof names / sizeof names[0]); i++)
        if (!strcmp(mode, names[i]))
            ord_mode = i;
    if (ord_mode < 0)
        return 1;
    ord_deadline_ns = test_mono_ns() + (ORD_WATCHDOG_MS - 5000) * 1000000ULL;
    memset(&sa, 0, sizeof sa);
    sigemptyset(&sa.sa_mask);
    sa.sa_handler = ord_count_handler;
    sa.sa_flags = SA_NODEFER; /* no block of its own, wherever it runs */
    if (sigaction(SIGUSR2, &sa, NULL) != 0)
        return 2;
    sa.sa_flags = 0;
    sa.sa_handler = ord_a_handler;
    if (sigaction(SIGUSR1, &sa, NULL) != 0)
        return 2;
    sa.sa_handler = ord_inner_handler;
    if (sigaction(SIGVTALRM, &sa, NULL) != 0)
        return 2;
    sa.sa_handler = ord_b_handler;
    if (sigaction(SIGALRM, &sa, NULL) != 0)
        return 2;
    if (ord_mode != ORD_BASE && ord_mode != ORD_CANCEL)
        ord_mask(SIG_BLOCK, SIGUSR2);

    if (ord_mode == ORD_BASE) {
        if (!ord_start(&tb, SIGALRM, &ord_b_done))
            return 3;
        if (ord_raise_runs())
            return 4; /* B's block not in force */
        ord_mask(SIG_UNBLOCK, SIGUSR2);
        if (ord_hits != 1)
            return 5; /* the later unblock waited for B's end */
        if (!ord_raise_runs())
            return 6;
        ord_b_release = 1;
        (void) pthread_join(tb, NULL);
        if (!ord_raise_runs())
            return 7;
        return scope_mask_clear();
    }

    if (ord_mode == ORD_JUMP) {
        if (!ord_start(&tb, SIGALRM, &ord_b_in) ||
            !ord_start(&ta, SIGUSR1, &ord_jumped))
            return 3;
        if (ord_raise_runs())
            return 4; /* what the jump carried won over B's later block */
        ord_b_release = 1;
        (void) pthread_join(tb, NULL);
        if (ord_hits != 1)
            return 5; /* the nested unblock was not carried into A */
        ord_a_release = 1;
        (void) pthread_join(ta, NULL);
        if (ord_raise_runs())
            return 6; /* the base's block not back after A's end */
        ord_mask(SIG_UNBLOCK, SIGUSR2);
        if (ord_hits != 2)
            return 7;
        return scope_mask_clear();
    }

    if (!ord_start(&ta, SIGUSR1, &ord_a_in) ||
        !ord_start(&tb, SIGALRM, &ord_b_done))
        return 3;

    /* B's unblock came after A's churned block, in B's later scope: it lets
     * the signal through, as a count held at its top would not (A's scope,
     * opened first, would win the tie).
     */
    if (ord_mode == ORD_CHURN) {
        if (!ord_raise_runs())
            return 9;
        ord_hits = 0;
        ord_probed = 1;
    }

    if (ord_mode == ORD_CANCEL) {
        if (pthread_cancel(ta) != 0)
            return 4;
        if (!ord_wait(&ord_in_cleanup, 1))
            return 3;
        if (!ord_raise_runs())
            return 5; /* B's later unblock lost to the kept block */
        ord_b_release = 1;
        (void) pthread_join(tb, NULL);
        if (ord_raise_runs())
            return 6; /* the nested handler's block not kept */
        ord_checked = 1;
        (void) pthread_join(ta, NULL);

        /* Taken here if the system thread was not woken for it: what is
         * tested is the mask once A's scope ended, not that wake.
         */
        (void) sigprocmask(SIG_BLOCK, NULL, NULL);
        if (!ord_wait(&ord_hits, 2))
            return 7; /* not let through once A's scope ended */
        return scope_mask_clear();
    }

    if (!ord_wait(&ord_a_raised, 1))
        return 3;
    if (ord_a_saw != 0)
        return 4; /* A's later block did not hold it back */
    if (ord_mode == ORD_B) {
        ord_b_release = 1;
        (void) pthread_join(tb, NULL);
        if (ord_hits != 0)
            return 5; /* A's block was lost with B's end */
        ord_a_release = 1;
        (void) pthread_join(ta, NULL);
        if (ord_a_saw != 0 || ord_hits != 1)
            return 6;
        if (ord_raise_runs())
            return 7; /* the base's block not back after A's end */
    } else {
        ord_a_release = 1;
        (void) pthread_join(ta, NULL);
        if (ord_hits != 1)
            return 5; /* B's unblock was lost with A's end */
        if (!ord_raise_runs())
            return 6;
        ord_b_release = 1;
        (void) pthread_join(tb, NULL);
        if (ord_raise_runs())
            return 7; /* the base's block not back after B's end */
    }
    ord_mask(SIG_UNBLOCK, SIGUSR2);
    if (ord_hits != (ord_mode == ORD_B ? 2 : 3))
        return 8;
    return scope_mask_clear();
}

static int mask_scope_child(const char *mode)
{
    struct sigaction sa;
    pthread_t t;

    memset(&sa, 0, sizeof sa);
    sigemptyset(&sa.sa_mask);
    scope_main = pthread_self();
    if (!strncmp(mode, "order-", 6))
        return mask_order_child(mode);
    if (!strcmp(mode, "pselect")) {
        sigset_t pm;
        fd_set rd;

        /* The handler starts during the wait, which blocks SIGUSR2, ends it
         * with the pipe, and returns only once the wait returned.
         */
        sa.sa_handler = scope_held_handler;
        sigemptyset(&pm);
        sigaddset(&pm, SIGUSR2);
        if (pipe(scope_pipe) != 0 || sigaction(SIGUSR1, &sa, NULL) != 0 ||
            pthread_create(&t, NULL, scope_kill_waiting, NULL) != 0)
            return 2;
        FD_ZERO(&rd);
        FD_SET(scope_pipe[0], &rd);
        if (pselect(scope_pipe[0] + 1, &rd, NULL, NULL, NULL, &pm) != 1)
            return 3;
        if (!scope_entered)
            return 4;
        scope_release = 1;
        (void) pthread_join(t, NULL); /* its kill returns with the run ended */
        if (!scope_returned)
            return 5;
        return scope_mask_clear();
    }
    if (!strcmp(mode, "cancel") || !strcmp(mode, "cancel-idle")) {
        struct sigaction qa;

        /* cancel-idle: hold the system thread between marking itself idle
         * and its receive, made to go round by a signal to this process's own
         * group (a kill of the process itself is taken by the sender).
         */
        if (!strcmp(mode, "cancel-idle")) {
            struct sigaction na;

            memset(&na, 0, sizeof na);
            sigemptyset(&na.sa_mask);
            na.sa_handler = scope_nudge_handler;
            scope_idle_hold = 1;
            if (setpgid(0, 0) != 0 || sigaction(SIGURG, &na, NULL) != 0 ||
                kill(0, SIGURG) != 0)
                return 10;
            if (!test_wait_flag(&scope_nudged, 1, 3000) ||
                !test_wait_flag(&scope_idle_held, 1, 3000))
                return 11;
        }

        /* The handler's mask holds SIGUSR2 back; once the handler's thread is
         * cancelled it is delivered, with its sender, and no call of this
         * thread's to deliver it.
         */
        memset(&qa, 0, sizeof qa);
        sigemptyset(&qa.sa_mask);
        qa.sa_sigaction = scope_queued_handler;
        qa.sa_flags = SA_SIGINFO | SA_NODEFER; /* no block of its own */
        sa.sa_handler = scope_cancel_handler;
        sigaddset(&sa.sa_mask, SIGUSR2);
        if (sigaction(SIGUSR2, &qa, NULL) != 0 ||
            sigaction(SIGUSR1, &sa, NULL) != 0 ||
            pthread_create(&t, NULL, scope_cancel_thread, NULL) != 0)
            return 2;
        if (!test_wait_flag(&scope_entered, 1, 3000))
            return 3;
        if (scope_runs != 1)
            return 4; /* not run on the thread that unblocked it */
        (void) raise(SIGUSR2);
        if (scope_queued)
            return 6; /* not held back by the handler's mask */
        if (pthread_cancel(t) != 0 || pthread_join(t, NULL) != 0)
            return 5;
        if (!strcmp(mode, "cancel-idle") && scope_idle_held != 2)
            return 12; /* the hold ended before the wake was sent */
        if (!test_wait_flag(&scope_queued, 1, 3000))
            return 7;
        if (scope_queued_pid != getpid())
            return 8;
        if (!scope_cleanup_saw)
            return 9; /* left to the thread, after its cleanups */
        return scope_mask_clear();
    }
    if (!strcmp(mode, "cancel-many")) {
        struct sigaction qa;

        /* Each worker runs a handler that blocks SIGUSR2 and is cancelled in
         * it, the next only once the one before is in its outer cleanup: the
         * last to leave its handler lets SIGUSR2 through, on its way out, and
         * must leave it to another thread, however many are leaving.
         */
        memset(&qa, 0, sizeof qa);
        sigemptyset(&qa.sa_mask);
        qa.sa_sigaction = scope_worker_handler;
        qa.sa_flags = SA_SIGINFO | SA_NODEFER;
        sa.sa_handler = scope_cancel_handler;
        sa.sa_flags = SA_NODEFER; /* each worker runs its own */
        sigaddset(&sa.sa_mask, SIGUSR2);
        if (sigaction(SIGUSR2, &qa, NULL) != 0 ||
            sigaction(SIGUSR1, &sa, NULL) != 0)
            return 2;
        for (int i = 0; i < SCOPE_WORKERS; i++) {
            scope_entered = 0;
            if (pthread_create(&scope_workers[i], NULL, scope_worker_thread,
                               NULL) != 0)
                return 2;
            if (!test_wait_flag(&scope_entered, 1, 3000))
                return 3;
        }
        (void) raise(SIGUSR2);
        if (scope_queued)
            return 6; /* not held back by the handlers' mask */
        for (int i = 0; i < SCOPE_WORKERS; i++) {
            if (pthread_cancel(scope_workers[i]) != 0)
                return 5;
            if (!test_wait_flag(&scope_cleanups, i + 1, 3000))
                return 4;
        }
        (void) test_wait_flag(&scope_queued, 1, 3000);
        scope_leave = 1;
        for (int i = 0; i < SCOPE_WORKERS; i++)
            if (pthread_join(scope_workers[i], NULL) != 0)
                return 5;
        if (scope_queued != 1)
            return 7;
        if (scope_on_worker)
            return 8; /* run on a thread on its way out */
        if (scope_saw != SCOPE_WORKERS)
            return 9;
        return scope_mask_clear();
    }
    if (!strcmp(mode, "jump")) {
        sa.sa_handler = scope_jump_handler;
        if (sigaction(SIGUSR1, &sa, NULL) != 0 ||
            pthread_create(&t, NULL, scope_jump_thread, NULL) != 0)
            return 2;
        if (!test_wait_flag(&scope_entered, 1, 3000))
            return 3;
        if (scope_runs != 2)
            return 4;
        if (pthread_cancel(t) != 0 || pthread_join(t, NULL) != 0)
            return 5;
        return scope_mask_clear();
    }
    if (!strcmp(mode, "abort")) {
        /* Another thread's wait blocks SIGABRT, not this thread: abort() runs
         * the handler, which ends the run with 0.
         */
        sa.sa_handler = scope_abort_handler;
        if (sigaction(SIGABRT, &sa, NULL) != 0 ||
            pthread_create(&t, NULL, scope_abort_thread, NULL) != 0)
            return 2;
        if (!test_thread_blocked(t, STATE_RECEIVE))
            return 3; /* not in the wait */
        abort();
    }
    if (!strcmp(mode, "pselect-exit")) {
        struct timespec ts = {.tv_sec = 0, .tv_nsec = 10000000};
        sigset_t none;

        sa.sa_handler = scope_exit_handler;
        if (sigaction(SIGUSR1, &sa, NULL) != 0 ||
            pthread_create(&t, NULL, scope_exit_thread, NULL) != 0)
            return 2;
        if (pthread_join(t, NULL) != 0 || scope_runs != 1)
            return 3;
        /* The worker's own block of SIGUSR1 is the process's, and stays. */
        sigemptyset(&none);
        sigaddset(&none, SIGUSR1);
        (void) sigprocmask(SIG_UNBLOCK, &none, NULL);
        /* The ended wait gave back its wake slot: another can wait. */
        sigemptyset(&none);
        if (pselect(0, NULL, NULL, NULL, &ts, &none) != 0)
            return 4;
        return scope_mask_clear();
    }
    return 1;
}

/* A handler that starts during a pselect and ends after it puts back the mask
 * from before both, not the pselect's; a handler whose thread is cancelled in
 * it, or that is left by siglongjmp, leaves no block of its own behind, one
 * that ends its thread from a pselect's setup leaves no wait claimed, and
 * another thread's wait does not keep abort() from its handler.
 */
static void test_signal_mask_scopes(void)
{
    static const char *const modes[][2] = {
        {"pselect",
         "sigmask: a handler ending after a pselect restores the base mask"},
        {"cancel", "sigmask: a handler cancelled in its run leaves no block"},
        {"cancel-idle",
         "sigmask: a wake left on the way out reaches an idle system thread"},
        {"cancel-many",
         "sigmask: any number of threads on their way out leave signals"},
        {"jump", "sigmask: a handler left by siglongjmp leaves no block"},
        {"pselect-exit",
         "sigmask: a thread ended in a pselect's setup leaves no wait"},
        {"abort", "sigmask: another thread's pselect mask spares abort"},
        {"order-b",
         "sigmask: a later block in an older handler holds back its signal"},
        {"order-a",
         "sigmask: ending the later block shows the earlier unblock"},
        {"order-churn",
         "sigmask: the edit order outlives the renumbering of its count"},
        {"order-base", "sigmask: a later unblock outside handlers wins"},
        {"order-jump",
         "sigmask: what a jump keeps does not win over a later block"},
        {"order-cancel",
         "sigmask: a cancel keeps a nested block under a later unblock"},
    };

    for (size_t i = 0; i < sizeof modes / sizeof modes[0]; i++)
        run_kill_helper_ms(
            modes[i][1], "--kill-mask-scope", modes[i][0],
            strncmp(modes[i][0], "order-", 6) ? 10000 : ORD_WATCHDOG_MS);
}

void test_signals(void)
{
    test_signalled_exit();
    test_sigaction_roundtrip();
    test_sigaction_uncatchable();
    test_raise();
    test_signal_returns_prev();
    test_sigprocmask_block();
    test_kill_self();
    test_delivery_order();
    test_pthread_sigmask();
    test_pthread_kill();
    test_signal_set_helpers();
    test_kill_cross_uid();
    test_kill_pgrp();
    test_si_raise();
    test_si_pid_large();
    test_sigthread_prio_stable();
    test_eintr();
    test_waitpid_destroyed_waiter();
    test_waitpid_shared_binding();
    test_waitpid_nohang_no_eintr();
    test_wait_many_children();
    test_wait_dead_parent();
    test_wait_stop_after_kill();
    test_wait_stop_only_killed();
    test_wait_two_waiters();
    test_wait_detach_status();
    test_waitid_bad_args();
    test_signal_mask_scopes();
    test_jobctl();
}
