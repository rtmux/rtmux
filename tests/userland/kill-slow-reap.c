/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * kill-slow-reap — a process that is slow to reap must not hold up other
 * requests about it.
 *
 * Roottask ends a process by marking its exit and destroying its threads. A
 * thread that a message transfer holds cannot be destroyed yet, and the pass
 * is made again every millisecond until it can. Those passes used to run with
 * the process lock held, so every other request that names the process (a
 * kill, a wait, a getpgid) waited for the transfer as well.
 *
 * The victim, a child of this binary, naps until it is killed. The debug fault
 * injection makes roottask's pass at destroying its threads report, for
 * SLOW_REAP_HOLD_MS, that one is still held, as a pass does while a message
 * transfer holds a thread. A second thread sends the victim SIGKILL meanwhile,
 * and once the victim's exit has begun (roottask marked it terminating under
 * its lock, and is in or about to start its passes) the main thread times
 * kill(victim, 0), a request that takes the victim's lock. It must answer well
 * inside the hold. The victim must still be reaped as SIGKILL once the hold is
 * over.
 *
 * exit_thread_report (--exit-thread-report) and exit_never_dying
 * (--exit-never-dying) hold one thread of a victim in a condition wait out of
 * its exit's reach. The first holds it past the pass count at which roottask
 * reports a slow exit, and requires the report to name that thread and its
 * wait. The second holds it for good: roottask must give up passing after its
 * bound, answer the kill, and leave the exit to its retry timer, which must
 * reap the victim once the hold is lifted.
 *
 * lost_death_notice (--lost-death-notice) drops the notification roottask is due
 * when a killed victim's last thread is gone: roottask's reaper must find the
 * victim, count one lost notice and end it, and leave a live process alone. It
 * then holds the reap of a second victim's last thread for longer than the
 * reaper takes to be sure: that one is only slow, and nothing may be counted.
 *
 * Needs CONFIG_DEBUG_INJECT (skipped without it).
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <devctl.h>
#include <devctl/proc.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <spawn.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/procfs.h>
#include <sys/states.h>
#include <sys/wait.h>

#include "test-util.h"

/* The probe must start at least a quarter of the hold before the hold ends, so
 * that an answer that waited for the hold's end takes longer than the limit. On
 * a host with a quarter of a CPU for the guest, the probe has started 1.2 s
 * after the arm and taken 0.2 s to be answered.
 */
#define SLOW_REAP_HOLD_MS 3000
#define SLOW_REAP_PROBE_LIMIT_MS 750 /* a quarter of the hold */
#define SLOW_REAP_WAIT_MS 5000

static uint64_t sr_now_ms(void)
{
    return test_mono_ns() / 1000000ULL;
}

/* The state of thread tid of process pid, or -1. */
static int sr_thread_state(pid_t pid, int tid)
{
    int fd = test_proc_open(pid), state;

    if (fd < 0)
        return -1;
    state = test_tid_state(fd, tid);
    (void) close(fd);
    return state;
}

/* --slow-reap-child: nap until killed. */
int slow_reap_child(void)
{
    for (;;)
        sleep_ms(5);
}

struct sr_call {
    int id; /* the pid to kill */
    atomic_int done;
    int rc;
    uint64_t ms; /* how long the call took */
};

static void *sr_killer(void *raw)
{
    struct sr_call *c = raw;
    uint64_t t0 = sr_now_ms();

    c->rc = kill((pid_t) c->id, SIGKILL) == 0 ? 0 : errno;
    c->ms = sr_now_ms() - t0;
    atomic_store(&c->done, 1);
    return NULL;
}

static int sr_wait(atomic_int *flag)
{
    for (int i = 0; i < SLOW_REAP_WAIT_MS && !atomic_load(flag); i++)
        sleep_ms(1);
    return atomic_load(flag) != 0;
}

int test_kill_slow_reap(void)
{
    static const char name[] = "kill_slow_reap";
    char *argv[] = {"syscall_testing", "--slow-reap-child", NULL};
    char detail[192];
    struct sr_call killer = {0};
    struct inject_serve srv;
    pthread_t tk;
    uint64_t t_arm, t0, probe_ms;
    int status = 0, reaped = 0;
    bool gone = false, in_hold;
    pid_t pid;

    if (inject_run("alloc-status", NULL, NULL) != 0)
        return TC_EXIT_SKIP;
    if (inject_serve_start(&srv) != 0) {
        test_fail(name, "injection helper failed");
        return 0;
    }
    if (posix_spawn(&pid, "/bin/syscall_testing", NULL, NULL, argv, NULL) !=
        0) {
        test_fail(name, "spawn of the victim failed");
        inject_serve_stop(&srv);
        return 0;
    }

    /* The victim's threads are destroyed at once; the hold makes roottask
     * take it that one is not, and pass again, until the hold ends. A helper
     * that is running arms it: on a slow host the start and the end of a new
     * one can take as long as the hold.
     */
    t_arm = sr_now_ms(); /* the hold ends SLOW_REAP_HOLD_MS after it, or later */
    if (inject_serve_cmd(&srv, "hold-exit-destroy %d %d", (int) pid,
                         SLOW_REAP_HOLD_MS) != 0) {
        test_fail(name, "arm failed");
        goto out;
    }
    killer.id = pid;
    if (pthread_create(&tk, NULL, sr_killer, &killer) != 0) {
        test_fail(name, "killer thread failed");
        goto out;
    }

    /* Thread status fails once the kill has marked the victim terminating,
     * which roottask does under the victim's lock before it drops the lock for
     * its passes; those go on until the hold ends. Ask about the victim
     * then, early enough that a probe waiting for the hold's end would take
     * longer than the limit; a probe too late to tell fails the case.
     */
    while (!gone && sr_now_ms() - t_arm < SLOW_REAP_HOLD_MS) {
        gone = sr_thread_state(pid, 1) == -1;
        if (!gone)
            sleep_ms(1);
    }
    t0 = sr_now_ms();
    in_hold = gone && t0 + SLOW_REAP_PROBE_LIMIT_MS <= t_arm + SLOW_REAP_HOLD_MS;
    (void) kill(pid, 0);
    probe_ms = sr_now_ms() - t0;

    (void) sr_wait(&killer.done);
    (void) pthread_join(tk, NULL);
    for (int i = 0; i < SLOW_REAP_WAIT_MS && !reaped; i += 2) {
        reaped = waitpid(pid, &status, WNOHANG) == pid;
        if (!reaped)
            sleep_ms(2);
    }
    (void) snprintf(detail, sizeof detail,
                    "kill(victim, 0) took %llu ms, %llu ms into a %d ms hold "
                    "(limit %d, exit %s), the SIGKILL %llu ms, kill "
                    "errno %d, victim %s, status 0x%x",
                    (unsigned long long) probe_ms,
                    (unsigned long long) (t0 - t_arm), SLOW_REAP_HOLD_MS,
                    SLOW_REAP_PROBE_LIMIT_MS, gone ? "begun" : "not seen",
                    (unsigned long long) killer.ms,
                    killer.rc, reaped ? "reaped" : "not reaped", status);
    printf("  INFO  %s: %s\n", name, detail);
    check(in_hold && probe_ms < SLOW_REAP_PROBE_LIMIT_MS && killer.rc == 0 && reaped &&
              WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL,
          name, detail);
    inject_serve_stop(&srv);
    return 0;
out:
    (void) kill(pid, SIGKILL);
    (void) waitpid(pid, &status, 0);
    inject_serve_stop(&srv);
    return 0;
}

/* The held-thread cases. The report hold outlasts the 100 passes after which
 * roottask reports a slow exit; the never-dying hold lasts until it is lifted,
 * and roottask must give up after its 10000 passes, about 10 s (more under
 * emulation).
 */
#define EXIT_HOLD_REPORT_MS "2000"
#define EXIT_HOLD_REPORT_NS 2000000000ULL
#define EXIT_REPORT_LIMIT_NS (EXIT_HOLD_REPORT_NS + 5000000000ULL)
#define EXIT_GIVE_UP_WAIT_MS 120000
#define EXIT_RETRY_WAIT_NS 2000000000ULL
#define EXIT_LOG_BYTES (4 * 1024 * 1024) /* over any log ring size used */
#define EXIT_LOG_TRIES 5

/* --exit-hold-child: start a thread that waits on a condition nobody signals,
 * write its pthread_t to fd 4, and nap until killed.
 */
static pthread_mutex_t eh_mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t eh_cond = PTHREAD_COND_INITIALIZER;

static void *eh_waiter(void *arg)
{
    (void) arg;
    (void) pthread_mutex_lock(&eh_mutex);
    for (;;)
        (void) pthread_cond_wait(&eh_cond, &eh_mutex);
    return NULL;
}

int exit_hold_child(void)
{
    pthread_t t;
    char buf[16];
    int n;

    if (pthread_create(&t, NULL, eh_waiter, NULL) != 0)
        return 4;
    n = snprintf(buf, sizeof buf, "%d\n", (int) t);
    if (write(4, buf, (size_t) n) != n)
        return 5;
    for (;;)
        sleep_ms(5);
}

/* Spawn the hold child and learn its waiting thread, once that thread is in
 * its condition wait. Return the child's pid, or -1 with nothing left behind.
 */
static pid_t eh_spawn(int *tid)
{
    char *argv[] = {"syscall_testing", "--exit-hold-child", NULL};
    posix_spawn_file_actions_t fa;
    char buf[16] = {0};
    int p[2], status, ok = 0;
    pid_t pid = -1;

    if (pipe(p) != 0)
        return -1;
    if (posix_spawn_file_actions_init(&fa) == 0) {
        if (posix_spawn_file_actions_adddup2(&fa, p[1], 4) != 0 ||
            posix_spawn(&pid, "/bin/syscall_testing", &fa, NULL, argv, NULL) !=
                0)
            pid = -1;
        (void) posix_spawn_file_actions_destroy(&fa);
    }
    (void) close(p[1]);

    /* A child that stalls before it writes must fail the case, not hang it:
     * wait at most 10 s for the line.
     */
    if (pid != -1 && fcntl(p[0], F_SETFL, O_NONBLOCK) == 0) {
        ssize_t n;

        for (int i = 0; (n = read(p[0], buf, sizeof buf - 1)) < 0 &&
                        errno == EAGAIN && i < 1000;
             i++)
            sleep_ms(10);
        if (n <= 0)
            buf[0] = '\0';
    }
    if (pid != -1 && buf[0] && (*tid = atoi(buf)) > 0) {
        for (int i = 0; i < 300 && !ok; i++) {
            ok = sr_thread_state(pid, *tid) == STATE_CONDVAR;
            if (!ok)
                sleep_ms(10);
        }
    }
    (void) close(p[0]);
    if (!ok && pid != -1) {
        (void) kill(pid, SIGKILL);
        (void) waitpid(pid, &status, 0);
        pid = -1;
    }
    return pid;
}

/* Read the whole of /sys/log into a buffer the caller frees, or NULL. A read
 * that fails (the ring wrapped past the reader) starts the read over.
 */
char *eh_read_log(void)
{
    char *buf = malloc(EXIT_LOG_BYTES + 1);

    for (int tries = 0; buf && tries < EXIT_LOG_TRIES; tries++) {
        size_t total = 0;
        ssize_t n = 0;
        int fd = open("/sys/log", O_RDONLY);

        if (fd < 0)
            break;
        while (total < EXIT_LOG_BYTES &&
               (n = read(fd, buf + total, EXIT_LOG_BYTES - total)) > 0)
            total += (size_t) n;
        (void) close(fd);
        if (n >= 0) {
            buf[total] = '\0';
            return buf;
        }
    }
    free(buf);
    return NULL;
}

/* Copy into out the last line of log that starts with prefix (after the
 * logger's tag), without its newline; 1 if there is one.
 */
static int eh_log_line(const char *log, const char *prefix, char *out,
                       size_t len)
{
    const char *hit = NULL;

    for (const char *p = log; (p = strstr(p, prefix)); p++)
        hit = p;
    if (!hit)
        return 0;
    (void) snprintf(out, len, "%.*s", (int) strcspn(hit, "\r\n"), hit);
    return 1;
}

/* The number after key in line, in base; 1 if there is one. */
static int eh_field(const char *line, const char *key, int base,
                    unsigned long long *val)
{
    const char *p = strstr(line, key);
    char *end;

    if (!p)
        return 0;
    p += strlen(key);
    *val = strtoull(p, &end, base);
    return end != p;
}

/* A slow exit's report must list the thread it waits for. The victim's waiting
 * thread is held out of the exit's reach for EXIT_HOLD_REPORT_MS, past the
 * 100th pass, at which roottask logs every thread the exit has left: tid,
 * state, kernel call, flags and what it waits on. The line for the held thread
 * must be there, in its condition wait with its sync object, and the victim
 * must be reaped as SIGKILL and gone once the hold ends: not before half of it
 * has passed, and within 5 s of its end.
 */
int test_exit_thread_report(void)
{
    static const char name[] = "exit_thread_report";
    char victim[16], tidarg[16], prefix[48], line[192], detail[320];
    int tid = 0, status = 0, reaped, have_line = 0, want_state = 0;
    bool gone = false;
    uint64_t t0, ended_ms;
    char *log;
    pid_t pid;

    if (inject_run("alloc-status", NULL, NULL) != 0)
        return TC_EXIT_SKIP;
    if ((pid = eh_spawn(&tid)) == -1) {
        test_fail(name, "the victim's thread never reached its wait");
        return 0;
    }
    snprintf(victim, sizeof victim, "%d", (int) pid);
    snprintf(tidarg, sizeof tidarg, "%d", tid);
    if (inject_run4("hold-exit-thread", victim, tidarg, EXIT_HOLD_REPORT_MS) !=
        0) {
        test_fail(name, "arm failed");
        (void) kill(pid, SIGKILL);
        (void) waitpid(pid, &status, 0);
        return 0;
    }
    /* The exit must be over, the victim reaped and gone, within the hold
     * and a margin: a hold that did not end by itself would keep it.
     */
    t0 = sr_now_ms();
    (void) kill(pid, SIGKILL);
    reaped = kb_reap(pid, &status, EXIT_REPORT_LIMIT_NS);
    while (reaped && !(gone = kb_process_gone(pid)) &&
           (sr_now_ms() - t0) * 1000000ULL <= EXIT_REPORT_LIMIT_NS)
        sleep_ms(5);
    ended_ms = sr_now_ms() - t0;
    if (!gone) {
        /* A failure, but leave nothing behind. */
        (void) inject_run4("hold-exit-thread", "0", "0", "0");
        if (!reaped)
            (void) kb_reap(pid, &status, 20000000000ULL);
    }
    snprintf(prefix, sizeof prefix, "exit: pid %d: tid %d ", (int) pid, tid);
    if ((log = eh_read_log())) {
        have_line = eh_log_line(log, prefix, line, sizeof line);
        free(log);
    }
    if (have_line) {
        unsigned long long state = 0, sync = 0, any;

        /* Every field, the thread in its condition wait on its sync object. */
        want_state = eh_field(line, " state ", 10, &state) &&
                     eh_field(line, " syscall ", 10, &any) &&
                     eh_field(line, " flags 0x", 16, &any) &&
                     eh_field(line, " iflags 0x", 16, &any) &&
                     eh_field(line, " blocked_on 0x", 16, &any) &&
                     eh_field(line, " sync 0x", 16, &sync) &&
                     state == STATE_CONDVAR && sync != 0;
    }
    (void) snprintf(detail, sizeof detail,
                    "victim %s, %s %llu ms after the kill (limit %llu), "
                    "status 0x%x; %s%s",
                    reaped ? "reaped" : "not reaped",
                    gone ? "gone" : "still there",
                    (unsigned long long) ended_ms,
                    (unsigned long long) (EXIT_REPORT_LIMIT_NS / 1000000),
                    status,
                    have_line ? "report: " : "no report line for the thread",
                    have_line ? line : "");
    printf("  INFO  %s: %s\n", name, detail);
    check(reaped && gone &&
              ended_ms * 1000000ULL <= EXIT_REPORT_LIMIT_NS &&
              ended_ms * 1000000ULL >= EXIT_HOLD_REPORT_NS / 2 &&
              WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL &&
              have_line && want_state,
          name, detail);
    return 0;
}

struct eh_kill {
    pid_t pid;
    atomic_int done;
    int rc;
    uint64_t ms;
};

static void *eh_killer(void *raw)
{
    struct eh_kill *k = raw;
    uint64_t t0 = sr_now_ms();

    k->rc = kill(k->pid, SIGKILL) == 0 ? 0 : errno;
    k->ms = sr_now_ms() - t0;
    atomic_store(&k->done, 1);
    return NULL;
}

/* A thread that never dies must not keep roottask passing over its exit for
 * ever. The victim's waiting thread is held until this case lifts the hold.
 * The SIGKILL, which roottask answers once it has finished or given up the
 * passes, must come back with the victim still there (its exit status may
 * already be collectable: the exit marks it before the passes), and the give-up
 * logged with the held thread's line. Lifted, the hold must let the retry timer
 * finish the exit: the victim gone within EXIT_RETRY_WAIT_NS of the lift, and
 * reaped as SIGKILL. Nothing else destroys the held thread once the kill has
 * returned. The retry's own log line is printed only when its pass finds the
 * process still there, so it is reported, not required.
 */
int test_exit_never_dying(void)
{
    static const char name[] = "exit_never_dying";
    char victim[16], tidarg[16], prefix[48], line[224] = "", detail[480];
    static struct eh_kill k; /* a detached killer may outlive the case */
    int tid = 0, status = 0, reaped, gave_up = 0, have_line = 0;
    int retried = 0, lifted, gone_early, gone = 0, returned;
    uint64_t t_lift, gone_ms = 0;
    pthread_t tk;
    char *log;
    pid_t pid;

    if (inject_run("alloc-status", NULL, NULL) != 0)
        return TC_EXIT_SKIP;
    if ((pid = eh_spawn(&tid)) == -1) {
        test_fail(name, "the victim's thread never reached its wait");
        return 0;
    }
    snprintf(victim, sizeof victim, "%d", (int) pid);
    snprintf(tidarg, sizeof tidarg, "%d", tid);
    memset(&k, 0, sizeof k);
    k.pid = pid;
    if (inject_run4("hold-exit-thread", victim, tidarg, "0") != 0 ||
        pthread_create(&tk, NULL, eh_killer, &k) != 0) {
        test_fail(name, "arm or killer thread failed");
        (void) inject_run4("hold-exit-thread", "0", "0", "0");
        (void) kill(pid, SIGKILL);
        (void) waitpid(pid, &status, 0);
        return 0;
    }
    for (int i = 0; i < EXIT_GIVE_UP_WAIT_MS / 10 && !atomic_load(&k.done); i++)
        sleep_ms(10);
    returned = atomic_load(&k.done);

    /* Ended before the lift: reaped (its status is there once the kill has
     * marked the exit), and then gone, with time for the cleanup after a
     * reap. A zombie nobody waited for would still be there.
     */
    reaped = 0;
    for (int i = 0; i < 100; i++, sleep_ms(5))
        if (!reaped)
            reaped = waitpid(pid, &status, WNOHANG) == pid;
    gone_early = kb_process_gone(pid);
    snprintf(prefix, sizeof prefix, "exit: pid %d: tid %d ", (int) pid, tid);
    if ((log = eh_read_log())) {
        char gp[96], left[64];
        const char *at;

        /* The give-up reports the threads at its last pass, then leaves the
         * exit to the timer: the thread's line from that report, not the
         * first one.
         */
        snprintf(gp, sizeof gp,
                 "exit: pid %d: threads still being destroyed after 10000 "
                 "passes",
                 (int) pid);
        snprintf(left, sizeof left, "exit: pid %d: left to the retry timer",
                 (int) pid);
        at = strstr(log, gp);
        gave_up = at && strstr(at, left);
        have_line = at && eh_log_line(at, prefix, line, sizeof line);
        free(log);
    }
    t_lift = sr_now_ms();
    lifted = inject_run4("hold-exit-thread", "0", "0", "0") == 0;
    /* The lift ends a kill still passing; one that failed leaves it held. */
    if (returned || lifted)
        (void) pthread_join(tk, NULL);
    else
        (void) pthread_detach(tk);
    /* Reap it as soon as it can be, then see it gone: a child nobody waits
     * for stays as a zombie.
     */
    for (;
         (sr_now_ms() - t_lift) * 1000000ULL <= EXIT_RETRY_WAIT_NS + 20000000000ULL;
         sleep_ms(5)) {
        if (!reaped)
            reaped = waitpid(pid, &status, WNOHANG) == pid;
        if (reaped && (gone = kb_process_gone(pid)))
            break;
    }
    gone_ms = sr_now_ms() - t_lift;
    if ((log = eh_read_log())) {
        char rp[64];

        snprintf(rp, sizeof rp, "exit: pid %d: threads destroyed on a retry",
                 (int) pid);
        retried = strstr(log, rp) != NULL;
        free(log);
    }
    (void) snprintf(detail, sizeof detail,
                    "kill %s after %llu ms (errno %d), victim %s before the "
                    "lift, gone=%d %llu ms after it (lifted=%d), give-up "
                    "%slogged, thread line %s, retry %slogged, reaped=%d "
                    "status 0x%x",
                    returned ? "returned" : "still blocked",
                    (unsigned long long) (returned ? k.ms : 0),
                    returned ? k.rc : -1,
                    gone_early ? "gone" : "there", gone,
                    (unsigned long long) gone_ms, lifted,
                    gave_up ? "" : "not ", have_line ? line : "missing",
                    retried ? "" : "not ", reaped, status);
    printf("  INFO  %s: %s\n", name, detail);
    check(returned && k.rc == 0 && !gone_early && gone &&
              gone_ms * 1000000ULL <= EXIT_RETRY_WAIT_NS && gave_up &&
              have_line && reaped && WIFSIGNALED(status) &&
              WTERMSIG(status) == SIGKILL,
          name, detail);
    return 0;
}

/* The reaper is sure after two passes five seconds apart; a loaded host adds.
 * The hold is the longest there is, and spans two passes.
 */
#define LN_LIMIT_NS 30000000000ULL
#define LN_HOLD_MS 10000

static pid_t ln_spawn(void)
{
    char *argv[] = {"syscall_testing", "--slow-reap-child", NULL};
    pid_t pid;

    return posix_spawn(&pid, "/bin/syscall_testing", NULL, NULL, argv, NULL) == 0
               ? pid
               : -1;
}

/* Kill pid; the ms until it was reaped as SIGKILL and gone, or -1. */
static long ln_kill(pid_t pid)
{
    uint64_t t0 = sr_now_ms();
    int status = 0;

    (void) kill(pid, SIGKILL);
    if (!kb_reap(pid, &status, LN_LIMIT_NS) || !WIFSIGNALED(status) ||
        WTERMSIG(status) != SIGKILL)
        return -1;
    while (!kb_process_gone(pid)) {
        if ((sr_now_ms() - t0) * 1000000ULL > LN_LIMIT_NS)
            return -1;
        sleep_ms(5);
    }
    return (long) (sr_now_ms() - t0);
}

int test_lost_death_notice(void)
{
    static const char lost_name[] = "a process whose death notice is lost is ended";
    static const char slow_name[] = "a slow reap is not taken for a lost notice";
    char arg[16], ms[16], detail[160];
    long before, after, took;
    pid_t pid, live;
    int taken, alive;

    if (inject_run("alloc-status", NULL, NULL) != 0)
        return TC_EXIT_SKIP;

    before = kstats_value("exit.lost_notices");
    live = ln_spawn();
    pid = ln_spawn();
    snprintf(arg, sizeof arg, "%d", (int) pid);
    if (before < 0 || live == -1 || pid == -1 ||
        inject_run("drop-death-notice", arg, NULL) != 0) {
        test_fail(lost_name, "fixture: no counter, victim or arm");
        if (pid != -1)
            (void) ln_kill(pid);
    } else {
        took = ln_kill(pid);
        taken = inject_run("drop-death-notice", "0", NULL) == 0;
        after = kstats_value("exit.lost_notices");
        alive = waitpid(live, NULL, WNOHANG) == 0 && !kb_process_gone(live);
        snprintf(detail, sizeof detail,
                 "gone after %ld ms, notice %s, counted %ld, other process %s",
                 took, taken ? "dropped" : "not dropped", after - before,
                 alive ? "alive" : "gone");
        printf("  INFO  %s: %s\n", lost_name, detail);
        check(took >= 0 && taken && after == before + 1 && alive, lost_name, detail);
    }

    before = kstats_value("exit.lost_notices");
    if (live != -1) {
        snprintf(arg, sizeof arg, "%d", (int) live);
        snprintf(ms, sizeof ms, "%d", LN_HOLD_MS);
        if (inject_run("hold-reap", arg, ms) != 0) {
            test_fail(slow_name, "fixture: arm failed");
            (void) ln_kill(live);
        } else {
            took = ln_kill(live);
            after = kstats_value("exit.lost_notices");
            snprintf(detail, sizeof detail, "gone after %ld ms of a %d ms hold, counted %ld",
                     took, LN_HOLD_MS, after - before);
            printf("  INFO  %s: %s\n", slow_name, detail);
            check(took >= LN_HOLD_MS * 3 / 4 && after == before, slow_name, detail);
        }
    }
    return 0;
}
