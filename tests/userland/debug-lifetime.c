/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/* Debugger attachment across process teardown.
 *
 * Opening /proc/<pid>/as for writing attaches a kernel debugger object to the
 * target; closing it detaches. Either side can die first. A target that exits
 * or is killed with a debugger still attached must be torn down without
 * tripping the process-destroy invariant, and must release the debugger and
 * its breakpoints; the descriptor left open on the dead target must fail
 * cleanly and close without effect. A debugger owner that dies must detach,
 * and a target it had stopped must run again (run-on-last-close).
 *
 * Each case counts debug and breakpoint souls in /sys/kstats before and after,
 * so a leaked debugger object fails the case even when nothing crashes.
 */

#include <devctl.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <spawn.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/poll.h>
#include <sys/procfs.h>
#include <sys/procmsg.h>
#include <sys/debug.h>
#include <sys/rtmux-core.h>
#include <sys/states.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "test-util.h"
#include "../../kernel/include/debug.h"
#include "../../kernel/include/private/priv-calls.h"

/* Bytes a target fixture answers on its stdout. */
#define TARGET_READY 'T'
#define TARGET_PONG 'R'

/* Bytes an owner fixture writes once it has attached. */
#define OWNER_ATTACHED 'A'
#define OWNER_FAILED 'E'
#define OWNER_WAKED 'W' /* its DEVCTL_PROC_WAITSTOP failed with ESRCH */

struct child {
    pid_t pid;
    int in;  /* write end of the child's stdin */
    int out; /* read end of the child's stdout */
};

/* Target fixture: announce, then answer each 'P' with a pong until EOF or an
 * 'X', which exits 0. A stopped target does not answer.
 */
int debug_lifetime_target_child(void)
{
    char byte = TARGET_READY;

    if (write(STDOUT_FILENO, &byte, 1) != 1)
        return 1;
    while (read(STDIN_FILENO, &byte, 1) == 1) {
        if (byte == 'X')
            return 0;
        byte = TARGET_PONG;
        if (write(STDOUT_FILENO, &byte, 1) != 1)
            return 1;
    }
    return 0;
}

static void *edge_worker(void *raw)
{
    atomic_ulong *laps = raw;

    for (;;) {
        atomic_fetch_add(laps, 1);
        sleep_ms(1);
    }
    return NULL;
}

#define EDGE_QUIET_MS 500 /* long enough to call a fixture stopped */

/* Debugger-edge fixture: a second thread counts laps. The ready byte is
 * followed by that thread's tid. Then answer each command: 'C' whether the
 * second thread advances ('1' as soon as it laps, '0' when it has not in
 * EDGE_QUIET_MS), 'H' and 'U' hold and continue it with thread_ctl ('1' on
 * success). A stopped fixture does not answer.
 */
int debug_edge_child(const char *name)
{
    static atomic_ulong local;
    atomic_ulong *laps = name ? test_shm_page(name, 0) : &local;
    pthread_t worker;
    char byte = TARGET_READY, tid;

    if (!laps || pthread_create(&worker, NULL, edge_worker, laps) != 0)
        return 1;
    tid = (char) worker;
    if (write(STDOUT_FILENO, &byte, 1) != 1 ||
        write(STDOUT_FILENO, &tid, 1) != 1)
        return 1;
    while (read(STDIN_FILENO, &byte, 1) == 1) {
        if (byte == 'C') {
            unsigned long from = atomic_load(laps);
            uint64_t t0 = test_mono_ns();

            while (atomic_load(laps) == from &&
                   test_mono_ns() - t0 < EDGE_QUIET_MS * 1000000ULL)
                sleep_ms(1);
            byte = atomic_load(laps) != from ? '1' : '0';
        } else
            byte = thread_ctl(byte == 'H' ? RTMUX_TCTL_ONE_THREAD_HOLD
                                          : RTMUX_TCTL_ONE_THREAD_CONT,
                              (void *) (uintptr_t) worker) == -1
                       ? '0'
                       : '1';
        if (write(STDOUT_FILENO, &byte, 1) != 1)
            return 1;
    }
    return 0;
}

/* Spinner fixture for the stop window: run on hart 3 only, announce, then
 * spin in user mode, so a stop reaches the thread on its way back to user mode
 * and the held hart is one nothing else needs.
 */
int debug_stop_spin_child(void)
{
    volatile unsigned long spins = 0;
    char byte = TARGET_READY;

    if (test_pin_mask(8) != 0 || write(STDOUT_FILENO, &byte, 1) != 1)
        return 1;
    for (;;)
        spins++;
}

/* Owner fixture: attach to the target named by argv[2] as a debugger and
 * report. argv[3] says what next: "run" leaves the target running, "stop"
 * stops it first, "wait" then blocks in DEVCTL_PROC_WAITSTOP and reports when
 * that returns. Then wait to be killed.
 */
int debug_lifetime_owner_child(int argc, char *argv[])
{
    char path[48], byte = OWNER_FAILED;
    procfs_status st = {0};
    int fd;

    if (argc != 4)
        return 1;
    snprintf(path, sizeof path, "/proc/%s/as", argv[2]);
    fd = open(path, O_RDWR);
    if (fd >= 0 && (strcmp(argv[3], "stop") ||
                    devctl(fd, DEVCTL_PROC_STOP, &st, sizeof st, NULL) == EOK))
        byte = OWNER_ATTACHED;
    if (write(STDOUT_FILENO, &byte, 1) != 1)
        return 1;
    if (byte == OWNER_ATTACHED && !strcmp(argv[3], "wait")) {
        /* The descriptor names the connection the wait blocks on. */
        if (write(STDOUT_FILENO, &fd, sizeof fd) != sizeof fd)
            return 1;
        byte = devctl(fd, DEVCTL_PROC_WAITSTOP, &st, sizeof st, NULL) == ESRCH
                   ? OWNER_WAKED
                   : OWNER_FAILED;
        if (write(STDOUT_FILENO, &byte, 1) != 1)
            return 1;
    }
    for (;;)
        (void) pause();
}

static bool spawn_child(struct child *c, char *argv[])
{
    int in[2] = {-1, -1}, out[2] = {-1, -1};
    posix_spawn_file_actions_t fa;
    bool ok = false;

    c->pid = -1;
    c->in = c->out = -1;
    if (pipe(in) || pipe(out))
        goto out;
    if (posix_spawn_file_actions_init(&fa))
        goto out;
    if (!posix_spawn_file_actions_adddup2(&fa, in[0], STDIN_FILENO) &&
        !posix_spawn_file_actions_adddup2(&fa, out[1], STDOUT_FILENO) &&
        !posix_spawn_file_actions_addclose(&fa, in[1]) &&
        !posix_spawn_file_actions_addclose(&fa, out[0]) &&
        !posix_spawn(&c->pid, "/bin/syscall_testing", &fa, NULL, argv, NULL))
        ok = true;
    posix_spawn_file_actions_destroy(&fa);
out:
    if (in[0] >= 0)
        (void) close(in[0]);
    if (out[1] >= 0)
        (void) close(out[1]);
    if (ok) {
        c->in = in[1];
        c->out = out[0];
    } else {
        c->pid = -1;
        if (in[1] >= 0)
            (void) close(in[1]);
        if (out[0] >= 0)
            (void) close(out[0]);
    }
    return ok;
}

static bool spawn_target(struct child *c)
{
    char *argv[] = {"syscall_testing", "--debug-lifetime-target", NULL};
    char byte;

    return spawn_child(c, argv) && test_read_full(c->out, &byte, 1, 5000) &&
           byte == TARGET_READY;
}

/* Ping the target; true if it answers within timeout_ms. */
static bool target_answers(const struct child *c, int timeout_ms)
{
    char byte = 'P';

    return write(c->in, &byte, 1) == 1 && test_read_full(c->out, &byte, 1, timeout_ms) &&
           byte == TARGET_PONG;
}

/* Reap c with a bound, so a teardown that hangs fails the case rather than the
 * whole run. Returns the wait status, or -1 if the child did not go.
 */
static int reap_child(struct child *c, int timeout_ms)
{
    int status = -1;

    if (c->pid <= 0 || !test_waitpid_ms(c->pid, &status, timeout_ms))
        return -1;
    c->pid = -1;
    return status;
}

static void child_close(struct child *c)
{
    if (c->pid > 0) {
        (void) kill(c->pid, SIGKILL);
        (void) reap_child(c, 5000);
    }
    if (c->in >= 0)
        (void) close(c->in);
    if (c->out >= 0)
        (void) close(c->out);
    c->in = c->out = -1;
}

struct soul_base {
    long debug;
    long breakpt;
};

static long soul_field(const char *buf, const char *pool)
{
    char key[48];
    const char *p;

    snprintf(key, sizeof key, "\nsoul.%s.used=", pool);
    return (p = strstr(buf, key)) ? strtol(p + strlen(key), NULL, 10) : -1;
}

/* One read of /sys/kstats for both counts. */
static struct soul_base souls_now(void)
{
    static char buf[32768];
    size_t total = 1;
    ssize_t n;
    int fd = open("/sys/kstats", O_RDONLY);

    buf[0] = '\n'; /* so the first line matches a "\n"-prefixed key too */
    if (fd < 0)
        return (struct soul_base) {-1, -1};
    while (total < sizeof buf - 1 &&
           (n = read(fd, buf + total, sizeof buf - 1 - total)) > 0)
        total += (size_t) n;
    (void) close(fd);
    buf[total] = '\0';
    return (struct soul_base) {soul_field(buf, "debug"),
                               soul_field(buf, "breakpt")};
}

/* Wait for the debug and breakpoint souls to come back to base; roottask's
 * teardown of a reaped target or owner can still be finishing.
 */
static bool souls_back(struct soul_base base, char *detail, size_t len)
{
    struct soul_base now = {0};

    for (int i = 0; i < 200; ++i) {
        now = souls_now();
        if (now.debug == base.debug && now.breakpt == base.breakpt)
            return base.debug >= 0 && base.breakpt >= 0;
        sleep_ms(10);
    }
    snprintf(detail, len, "debug souls %ld -> %ld, breakpoint souls %ld -> %ld",
             base.debug, now.debug, base.breakpt, now.breakpt);
    return false;
}

static int attach(pid_t pid)
{
    char path[48];

    snprintf(path, sizeof path, "/proc/%d/as", (int) pid);
    return open(path, O_RDWR);
}

/* Stop the target and plant one breakpoint on its text, so the teardown has a
 * stopped target and a breakpoint object to release.
 */
static bool stop_with_breakpoint(int fd)
{
    procfs_status st = {0};
    procfs_break brk = {0};

    if (devctl(fd, DEVCTL_PROC_STOP, &st, sizeof st, NULL) != EOK)
        return false;
    brk.type = _DEBUG_BREAK_EXEC;
    brk.addr = (uintptr_t) debug_lifetime_target_child;
    return devctl(fd, DEVCTL_PROC_BREAK, &brk, sizeof brk, NULL) == EOK;
}

/* The target goes with the debugger still attached: by its own exit, or
 * killed after the debugger stopped it. Its teardown must not crash, must not
 * hang on the stop, and must free the debugger before the descriptor closes.
 */
static void target_exit_case(bool killed)
{
    const char *name = killed ? "debugger-stopped target killed while attached"
                              : "target exits with a debugger attached";
    struct soul_base base = souls_now();
    struct child t;
    char detail[128] = "fixture failed";
    procfs_status st = {0};
    bool ok = false;
    int fd = -1, status;

    if (!spawn_target(&t))
        goto out;
    if ((fd = attach(t.pid)) < 0) {
        snprintf(detail, sizeof detail, "attach failed: %s", strerror(errno));
        goto out;
    }
    if (killed) {
        if (!stop_with_breakpoint(fd)) {
            snprintf(detail, sizeof detail, "stop or breakpoint refused");
            goto out;
        }
        (void) kill(t.pid, SIGKILL);
    } else if (write(t.in, "X", 1) != 1) {
        goto out;
    }
    status = reap_child(&t, 10000);
    if (status == -1 || (killed ? !WIFSIGNALED(status) : !WIFEXITED(status))) {
        snprintf(detail, sizeof detail, "target not reaped (status %#x)",
                 (unsigned) status);
        goto out;
    }
    if (!souls_back(base, detail, sizeof detail))
        goto out;

    /* The descriptor names a process that is gone. */
    if (devctl(fd, DEVCTL_PROC_STATUS, &st, sizeof st, NULL) == EOK) {
        snprintf(detail, sizeof detail, "status on the reaped target succeeded");
        goto out;
    }
    ok = close(fd) == 0;
    fd = -1;
    if (!ok)
        snprintf(detail, sizeof detail, "close after target exit failed");
    else
        ok = souls_back(base, detail, sizeof detail);
out:
    if (fd >= 0)
        (void) close(fd);
    child_close(&t);
    check(ok, name, detail);
}

/* The debugger owner dies holding the attachment, with the target running or
 * stopped by it. The target must be detached: it answers again, a new
 * debugger can attach, and the debugger object is freed.
 */
static void owner_death_case(bool stopped)
{
    const char *name = stopped ? "owner death resumes the target it stopped"
                               : "owner death detaches a running target";
    struct soul_base base = souls_now();
    struct child t, o = {.pid = -1, .in = -1, .out = -1};
    char pidbuf[16], detail[128] = "fixture failed", byte = 0;
    char *argv[] = {"syscall_testing", "--debug-lifetime-owner", pidbuf,
                    stopped ? "stop" : "run", NULL};
    bool ok = false;
    int fd = -1;

    if (!spawn_target(&t))
        goto out;
    snprintf(pidbuf, sizeof pidbuf, "%d", (int) t.pid);
    if (!spawn_child(&o, argv) || !test_read_full(o.out, &byte, 1, 5000) ||
        byte != OWNER_ATTACHED) {
        snprintf(detail, sizeof detail, "owner did not attach (%#x)",
                 (unsigned) (unsigned char) byte);
        goto out;
    }
    if (stopped && target_answers(&t, 300)) {
        snprintf(detail, sizeof detail, "stopped target still answered");
        goto out;
    }
    (void) kill(o.pid, SIGKILL);
    if (reap_child(&o, 10000) == -1) {
        snprintf(detail, sizeof detail, "owner not reaped");
        goto out;
    }
    if (!souls_back(base, detail, sizeof detail))
        goto out;

    /* A stopped target also has the ping sent above still pending. */
    if (!target_answers(&t, 5000) ||
        (stopped && !test_read_full(t.out, &byte, 1, 5000))) {
        snprintf(detail, sizeof detail, "target did not run after owner death");
        goto out;
    }
    if ((fd = attach(t.pid)) < 0) {
        snprintf(detail, sizeof detail, "reattach failed: %s", strerror(errno));
        goto out;
    }
    (void) close(fd);
    fd = -1;
    ok = write(t.in, "X", 1) == 1 && WIFEXITED(reap_child(&t, 10000));
    if (!ok)
        snprintf(detail, sizeof detail, "target did not exit");
    else
        ok = souls_back(base, detail, sizeof detail);
out:
    if (fd >= 0)
        (void) close(fd);
    child_close(&o);
    child_close(&t);
    check(ok, name, detail);
}

/* A debugger blocked waiting for the target to stop must be answered when the
 * target dies instead.
 */
static void waitstop_target_death_case(void)
{
    const char *name = "waiting debugger is answered when the target dies";
    struct soul_base base = souls_now();
    struct child t, o = {.pid = -1, .in = -1, .out = -1};
    char pidbuf[16], detail[128] = "fixture failed", byte = 0;
    char *argv[] = {"syscall_testing", "--debug-lifetime-owner", pidbuf,
                    "wait", NULL};
    bool ok = false;
    int coid = -1, status;

    if (!spawn_target(&t))
        goto out;
    snprintf(pidbuf, sizeof pidbuf, "%d", (int) t.pid);
    if (!spawn_child(&o, argv) || !test_read_full(o.out, &byte, 1, 5000) ||
        byte != OWNER_ATTACHED ||
        !test_read_full(o.out, &coid, sizeof coid, 5000)) {
        snprintf(detail, sizeof detail, "owner did not attach");
        goto out;
    }
    if (!thread_blocks_on(o.pid, coid)) {
        snprintf(detail, sizeof detail, "owner did not block in waitstop");
        goto out;
    }
    (void) kill(t.pid, SIGKILL);
    status = reap_child(&t, 10000);
    if (status == -1 || !WIFSIGNALED(status)) {
        snprintf(detail, sizeof detail, "target not reaped (status %#x)",
                 (unsigned) status);
        goto out;
    }
    if (!test_read_full(o.out, &byte, 1, 5000) || byte != OWNER_WAKED) {
        snprintf(detail, sizeof detail, "waitstop %s",
                 byte == OWNER_FAILED ? "failed with another error"
                                      : "still blocked");
        goto out;
    }
    (void) kill(o.pid, SIGKILL);
    ok = reap_child(&o, 10000) != -1 && souls_back(base, detail, sizeof detail);
out:
    child_close(&o);
    child_close(&t);
    check(ok, name, detail);
}

/* The debugger closes while the target it stopped is a zombie nobody has
 * waited for. The close must not reap it: the parent still gets the status.
 */
static void zombie_detach_case(void)
{
    const char *name = "detach from a stopped zombie keeps its wait status";
    struct soul_base base = souls_now();
    struct child t;
    char detail[128] = "fixture failed";
    siginfo_t si;
    bool ok = false, zombie = false;
    int fd = -1, status = -1;
    pid_t reaped;

    if (!spawn_target(&t))
        goto out;
    if ((fd = attach(t.pid)) < 0 || !stop_with_breakpoint(fd)) {
        snprintf(detail, sizeof detail, "attach, stop or breakpoint failed");
        goto out;
    }
    (void) kill(t.pid, SIGKILL);
    for (int i = 0; i < 1000 && !zombie; ++i) {
        memset(&si, 0, sizeof si);
        zombie = waitid(P_PID, (id_t) t.pid, &si,
                        WEXITED | WNOWAIT | WNOHANG) == 0 &&
                 si.si_pid == t.pid;
        if (!zombie)
            sleep_ms(10);
    }
    if (!zombie) {
        snprintf(detail, sizeof detail, "target never became a zombie");
        goto out;
    }
    (void) close(fd);
    fd = -1;
    sleep_ms(200); /* room for a reap the detach might set off */
    reaped = waitpid(t.pid, &status, WNOHANG);
    if (reaped != t.pid || !WIFSIGNALED(status)) {
        snprintf(detail, sizeof detail, "wait after detach: %d %s (status %#x)",
                 (int) reaped, reaped < 0 ? strerror(errno) : "",
                 (unsigned) status);
        if (reaped < 0 && errno == ECHILD)
            t.pid = -1; /* nothing left for child_close to reap */
        goto out;
    }
    t.pid = -1;
    ok = souls_back(base, detail, sizeof detail);
out:
    if (fd >= 0)
        (void) close(fd);
    child_close(&t);
    check(ok, name, detail);
}

/* A debugger that asked for kill-on-last-close closes while the target is
 * stopped: the target is killed, as by SIGKILL, rather than left stopped.
 */
static void kill_on_close_case(void)
{
    const char *name = "kill-on-last-close detach kills the stopped target";
    struct soul_base base = souls_now();
    struct child t;
    char detail[128] = "fixture failed";
    uint32_t flags;
    bool ok = false;
    int fd = -1, status;

    if (!spawn_target(&t))
        goto out;
    if ((fd = attach(t.pid)) < 0)
        goto out;
    flags = _DEBUG_FLAG_KLC;
    if (devctl(fd, DEVCTL_PROC_SET_FLAG, &flags, sizeof flags, NULL) != EOK)
        goto out;
    flags = _DEBUG_FLAG_RLC;
    if (devctl(fd, DEVCTL_PROC_CLEAR_FLAG, &flags, sizeof flags, NULL) != EOK ||
        !stop_with_breakpoint(fd)) {
        snprintf(detail, sizeof detail, "flag, stop or breakpoint refused");
        goto out;
    }
    (void) close(fd);
    fd = -1;
    status = reap_child(&t, 10000);
    if (status == -1 || !WIFSIGNALED(status) || WTERMSIG(status) != SIGKILL) {
        snprintf(detail, sizeof detail, "target not killed (status %#x)",
                 (unsigned) status);
        goto out;
    }
    ok = souls_back(base, detail, sizeof detail);
out:
    if (fd >= 0)
        (void) close(fd);
    child_close(&t);
    check(ok, name, detail);
}

/* A second debugger opens a target the first one has stopped. The open must
 * fail with EBUSY, and its failure must leave the first attachment alone: the
 * target stays stopped until the first descriptor closes.
 */
static void second_debugger_case(void)
{
    const char *name = "second debugger open fails and keeps the first";
    struct soul_base base = souls_now();
    struct child t;
    char detail[128] = "fixture failed";
    procfs_status st = {0};
    bool ok = false;
    int fd = -1, fd2, err;

    if (!spawn_target(&t))
        goto out;
    if ((fd = attach(t.pid)) < 0 ||
        devctl(fd, DEVCTL_PROC_STOP, &st, sizeof st, NULL) != EOK) {
        snprintf(detail, sizeof detail, "attach or stop failed");
        goto out;
    }
    fd2 = attach(t.pid);
    err = errno;
    if (fd2 >= 0) {
        (void) close(fd2);
        snprintf(detail, sizeof detail, "second open succeeded");
        if (target_answers(&t, 500))
            strncat(detail, " and its close resumed the target",
                    sizeof detail - strlen(detail) - 1);
        goto out;
    }
    if (err != EBUSY) {
        snprintf(detail, sizeof detail, "second open: %s, want EBUSY",
                 strerror(err));
        goto out;
    }
    if (target_answers(&t, 300)) {
        snprintf(detail, sizeof detail, "target runs after the refused open");
        goto out;
    }
    /* Run-on-last-close: the first descriptor still owns the debugger, so
     * closing it is what lets the target run.
     */
    ok = close(fd) == 0;
    fd = -1;
    if (!ok) {
        snprintf(detail, sizeof detail, "close of the first debugger failed");
        goto out;
    }
    if (!(ok = target_answers(&t, 5000)))
        snprintf(detail, sizeof detail, "target stays stopped after close");
    else
        ok = souls_back(base, detail, sizeof detail);
out:
    if (fd >= 0)
        (void) close(fd);
    child_close(&t);
    check(ok, name, detail);
}

/* A debugger that asked for neither run- nor kill-on-last-close closes while
 * the target is stopped: no debugger owns the stop any more, so the target runs
 * again rather than staying stopped where no later debugger can resume it.
 */
static void no_close_flag_case(void)
{
    const char *name = "detach with neither close flag resumes the target";
    struct soul_base base = souls_now();
    struct child t;
    char detail[128] = "fixture failed", byte = 0;
    procfs_status st = {0};
    uint32_t flags = _DEBUG_FLAG_RLC;
    bool ok = false;
    int fd = -1;

    if (!spawn_target(&t))
        goto out;
    if ((fd = attach(t.pid)) < 0 ||
        devctl(fd, DEVCTL_PROC_CLEAR_FLAG, &flags, sizeof flags, NULL) != EOK ||
        devctl(fd, DEVCTL_PROC_STOP, &st, sizeof st, NULL) != EOK) {
        snprintf(detail, sizeof detail, "attach, flag or stop refused");
        goto out;
    }
    if (target_answers(&t, 300)) {
        snprintf(detail, sizeof detail, "stopped target still answered");
        goto out;
    }
    (void) close(fd);
    fd = -1;

    /* The ping sent above is still pending. */
    if (!target_answers(&t, 5000) || !test_read_full(t.out, &byte, 1, 5000)) {
        snprintf(detail, sizeof detail, "target stayed stopped after detach");
        goto out;
    }
    ok = write(t.in, "X", 1) == 1 && WIFEXITED(reap_child(&t, 10000));
    if (!ok)
        snprintf(detail, sizeof detail, "target did not exit");
    else
        ok = souls_back(base, detail, sizeof detail);
out:
    if (fd >= 0)
        (void) close(fd);
    child_close(&t);
    check(ok, name, detail);
}

static void *pipe_reader(void *raw)
{
    char byte;

    (void) read(*(int *) raw, &byte, 1);
    return NULL;
}

/* A write descriptor on the process itself attaches no debugger, so it cannot
 * freeze a thread: a freeze is a debugger's, and one taken with no debugger
 * attached could land after a detach thawed the process and leave the thread
 * frozen for good.
 */
static void freeze_without_debugger_case(void)
{
    const char *name = "freeze and thaw need an attached debugger";
    char detail[128] = "fixture failed";
    pthread_t tid;
    bool ok = false, started = false, blocked = false;
    int fd = -1, pfd[2] = {-1, -1}, rc;

    if (pipe(pfd) != 0 || (fd = attach(getpid())) < 0)
        goto out;
    if (pthread_create(&tid, NULL, pipe_reader, &pfd[0]) != 0)
        goto out;
    started = true;
    /* A freeze of a ready or running thread fails with EINVAL on any kernel,
     * so the result only counts when the reader was in the same blocked state
     * before and after the freeze: its pipe wait, which nothing ends here.
     */
    for (int i = 0; i < 500 && !ok; ++i) {
        int before, after;

        before = test_tid_state(fd, (int) tid);
        if (before < 0 || before == STATE_RUNNING || before == STATE_READY) {
            sleep_ms(10);
            continue;
        }
        blocked = true;
        rc = devctl(fd, DEVCTL_PROC_FREEZETHREAD, &tid, sizeof tid, NULL);
        if (rc == EOK) {
            (void) devctl(fd, DEVCTL_PROC_THAWTHREAD, &tid, sizeof tid, NULL);
            snprintf(detail, sizeof detail, "freeze: EOK, want EINVAL");
            break;
        }
        after = test_tid_state(fd, (int) tid);
        if (after != before)
            continue;
        ok = rc == EINVAL;
        if (!ok) {
            snprintf(detail, sizeof detail, "freeze: %s, want EINVAL",
                     strerror(rc));
            break;
        }
        rc = devctl(fd, DEVCTL_PROC_THAWTHREAD, &tid, sizeof tid, NULL);
        ok = rc == EINVAL;
        if (!ok) {
            snprintf(detail, sizeof detail, "thaw: %s, want EINVAL",
                     strerror(rc));
            break;
        }
    }
    if (!ok && !blocked)
        snprintf(detail, sizeof detail, "reader thread did not block");
out:
    if (started) {
        (void) write(pfd[1], "X", 1);
        (void) pthread_join(tid, NULL);
    }
    if (fd >= 0)
        (void) close(fd);
    if (pfd[0] >= 0)
        (void) close(pfd[0]);
    if (pfd[1] >= 0)
        (void) close(pfd[1]);
    check(ok, name, detail);
}

/* Thread 1 of the process a read-only /proc descriptor names, or false. */
static bool first_thread(int fd, procfs_status *st)
{
    *st = (procfs_status) {.tid = 1};
    return devctl(fd, DEVCTL_PROC_TIDSTATUS, st, sizeof *st, NULL) == EOK;
}

/* True if a thread after thread 1 (the libc system thread, say) is
 * STATE_STOPPED, or cannot be read: the stall can be taken by any thread of
 * the target. ESRCH ends the list.
 */
static bool later_thread_stopped(int fd)
{
    for (pthread_t tid = 2; tid < 64;) {
        procfs_status st = {.tid = tid};
        int rc = devctl(fd, DEVCTL_PROC_TIDSTATUS, &st, sizeof st, NULL);

        if (rc == ESRCH || (rc == EOK && st.tid < tid))
            return false;
        if (rc != EOK)
            return true;
        if (st.state == STATE_STOPPED)
            return true;
        tid = st.tid + 1;
    }
    return false;
}

/* True once thread 1 no longer reads as stopped (neither a pending stop nor
 * STATE_STOPPED), within ms: a continue has taken its stop off.
 */
static bool stop_taken_off(int fd, int ms)
{
    procfs_status st;

    for (int waited = 0; waited < ms; waited += 5) {
        if (first_thread(fd, &st) && !(st.flags & _DEBUG_FLAG_STOPPED))
            return true;
        sleep_ms(5);
    }
    return false;
}

/* Polls waitpid(options) for pid for up to ms; the status, or -1. */
static int wait_report(pid_t pid, int options, int ms)
{
    int status;

    for (int waited = 0; waited < ms; waited += 5) {
        pid_t r = waitpid(pid, &status, options | WNOHANG);

        if (r == pid)
            return status;
        if (r < 0)
            return -1;
        sleep_ms(5);
    }
    return -1;
}

/* The debugger's stop request: DEVCTL_PROC_STOP answers once the target is
 * stopped, which a lost continue can postpone for good, so it is made from a
 * thread of its own, started before any hold.
 */
struct stop_request {
    int fd;
    atomic_int go;
    atomic_bool released;
};

static void *stop_requester(void *raw)
{
    struct stop_request *r = raw;
    procfs_status st = {0};

    while (!atomic_load(&r->go))
        sleep_ms(1);
    if (atomic_load(&r->go) > 0) {
        int rc = devctl(r->fd, DEVCTL_PROC_STOP, &st, sizeof st, NULL);

        if (atomic_exchange(&r->released, true))
            (void) close(r->fd);
        return (void *) (intptr_t) rc;
    }
    return NULL;
}

/* How long the stop is held, and by when after the stop request the continue
 * must have been seen to land: the hold starts after the request.
 */
#define STOP_HOLD_MS 3000
#define STOP_LAND_MS 2000

static long stop_clock_ms(const struct timespec *ts)
{
    return ts->tv_sec * 1000L + ts->tv_nsec / 1000000L;
}

static long stop_phase_ms(void)
{
    struct timespec now;

    return clock_gettime(CLOCK_MONOTONIC, &now) == 0 ? stop_clock_ms(&now) : -1;
}

/* Hold the target's thread after it has decided to take a stop and before it
 * publishes STATE_STOPPED (STALL_STOP), and continue the target in that
 * window: by SIGCONT after a SIGSTOP, or by a debugger run after a debugger
 * stop. Once the hold is over the thread must run on: a continue that it
 * missed leaves it stopped with nothing pending to resume it.
 *
 * The continue is seen to land when the thread no longer reads as stopped,
 * which a fixed kernel shows only once the continue took the pending stop off,
 * and that must happen before the hold can have ended on its own. The result
 * is read only after the hold has surely ended, released or not. The inject
 * helper, the target and the stop thread start before the hold, and the helper
 * takes the arm and the release: no process is spawned or reaped while the
 * hart is held.
 *
 * Returns STOP_WINDOW_PASS, STOP_WINDOW_LATE when the continue was not seen
 * before the hold could have ended but the thread runs after it (the attempt
 * proves nothing either way: something on the continue's path waited for the
 * held hart), or STOP_WINDOW_FAIL, with detail filled in.
 */
enum stop_window_result { STOP_WINDOW_PASS, STOP_WINDOW_LATE, STOP_WINDOW_FAIL };

static enum stop_window_result stop_window_attempt(bool debugger, int attempt,
                                                   char *detail,
                                                   size_t detail_len)
{
    char *argv[] = {"syscall_testing", "--debug-stop-spin", NULL};
    struct inject_serve srv = {.pid = -1, .to = -1, .from = -1};
    static struct stop_request req;
    struct child t = {.pid = -1, .in = -1, .out = -1};
    struct timespec asked_at, held_at, observed_at;
    char byte = 0;
    bool serving, armed = false, held = false, landed = false, runs = false;
    bool requester = false, stranded = false;
    long land_ms, held_ms, stopped_ms = -1, conted_ms = -1;
    long ready_at = -1, stop_return = -1, stop_seen = -1, cont_call = -1;
    long cont_return = -1, cont_seen = -1, clear_seen = -1, observation_end = -1;
    long release_return = -1, checked_at = -1, reaped_at = -1;
    pid_t target_pid = -1;
    int rcu_waits = -1;
    bool counted = false;
    int fd = -1, rfd = -1, run_rc = EOK, state = -1;
    procfs_status st;
    pthread_t req_tid;
    char path[48];

    req = (struct stop_request) {.fd = -1};
    snprintf(detail, detail_len, "fixture failed");
    serving = inject_serve_start(&srv) == 0;
    if (!serving || !spawn_child(&t, argv) || !test_read_full(t.out, &byte, 1, 5000) ||
        byte != TARGET_READY)
        goto out;
    target_pid = t.pid;
    if (!debugger)
        ready_at = stop_phase_ms();
    snprintf(path, sizeof path, "/proc/%d/as", (int) t.pid);
    if ((rfd = open(path, O_RDONLY)) < 0)
        goto out;
    if (debugger) {
        if ((fd = attach(t.pid)) < 0)
            goto out;
        req.fd = fd;
        requester = pthread_create(&req_tid, NULL, stop_requester, &req) == 0;
        if (!requester)
            goto out;
    }
    counted = inject_rcu_stall_waits_all(true) >= 0;
    armed = true;
    if (inject_serve_cmd(&srv, "stall-stop %d %d", (int) t.pid,
                         STOP_HOLD_MS) != 0)
        goto out;
    (void) clock_gettime(CLOCK_MONOTONIC, &asked_at);
    if (debugger)
        atomic_store(&req.go, 1);
    else {
        if (kill(t.pid, SIGSTOP) != 0)
            goto out;
        stop_return = stop_phase_ms();
    }
    held = inject_serve_cmd(&srv, "site-wait stop") == 0;
    (void) clock_gettime(CLOCK_MONOTONIC, &held_at);
    held_ms = stop_clock_ms(&held_at) - stop_clock_ms(&asked_at);
    if (!held) {
        snprintf(detail, detail_len, "the stop was never held");
        goto out;
    }
    if (debugger) {
        procfs_run run = {0};

        run_rc = devctl(fd, DEVCTL_PROC_RUN, &run, sizeof run, NULL);
        landed = run_rc == EOK;
    } else {
        /* SIGCONT is taken once the stop has been reported. */
        int st = wait_report(t.pid, WUNTRACED, STOP_LAND_MS);

        if (st != -1 && WIFSTOPPED(st)) {
            int rc;

            stop_seen = stop_phase_ms();
            if (stop_seen >= 0)
                stopped_ms = stop_seen - stop_clock_ms(&asked_at);
            cont_call = stop_phase_ms();
            rc = kill(t.pid, SIGCONT);

            cont_return = stop_phase_ms();
            if (rc == 0) {
                st = wait_report(t.pid, WCONTINUED, STOP_LAND_MS);
                landed = st != -1 && WIFCONTINUED(st);
                if (landed) {
                    cont_seen = stop_phase_ms();
                    if (cont_seen >= 0)
                        conted_ms = cont_seen - stop_clock_ms(&asked_at);
                }
            }
        }
    }
    landed = landed && stop_taken_off(rfd, STOP_LAND_MS);
    (void) clock_gettime(CLOCK_MONOTONIC, &observed_at);
    /* Use the same sample for the timeline and the ms_since deadline. */
    land_ms = (observed_at.tv_sec - asked_at.tv_sec) * 1000L +
              (observed_at.tv_nsec - asked_at.tv_nsec) / 1000000L;
    observation_end = stop_clock_ms(&observed_at);
    if (landed)
        clear_seen = observation_end;
    landed = landed && land_ms < STOP_LAND_MS;

    /* Read the outcome even after a continue that did not land: a refused
     * debugger run is one way to lose it. The hold began before held_at, so
     * it is over by then even if the release did not reach it.
     */
    (void) inject_serve_cmd(&srv, "site-release stop");
    if (!debugger)
        release_return = stop_phase_ms();
    long left = STOP_HOLD_MS + 500 - ms_since(&held_at);

    if (left > 0)
        sleep_ms(left);
    if (first_thread(rfd, &st))
        state = st.state;
    stranded = later_thread_stopped(rfd);
    if (!debugger)
        checked_at = stop_phase_ms();
    runs = (state == STATE_RUNNING || state == STATE_READY) && !stranded;
    rcu_waits = counted ? inject_rcu_stall_waits_all(false) : -1;
    snprintf(detail, detail_len,
             "continue %s %ld ms after the stop (held %ld, stop seen %ld, "
             "continue seen %ld; run status %d), thread state %d after the "
             "hold%s, %d RCU waits on a held hart",
             landed ? "landed" : "not seen to land", land_ms,
             held_ms, stopped_ms, conted_ms, run_rc, state,
             stranded ? ", another thread left stopped" : "", rcu_waits);
    printf("stop_window: %s: %s\n", debugger ? "run" : "sigcont", detail);
out:
    if (serving) {
        if (armed && !held)
            (void) inject_serve_cmd(&srv, "stall-stop 2147483647 1");
        (void) inject_serve_cmd(&srv, "site-release stop");
    }
    if (requester && !atomic_load(&req.go))
        atomic_store(&req.go, -1);
    if (t.pid > 0) {
        (void) kill(t.pid, SIGKILL);
        (void) reap_child(&t, 10000);
        if (!debugger && t.pid <= 0)
            reaped_at = stop_phase_ms();
    }

    /* A target that is still there may never answer the stop request. */
    if (requester && t.pid <= 0)
        (void) pthread_join(req_tid, NULL);
    else if (requester)
        (void) pthread_detach(req_tid);
    if (rfd >= 0)
        (void) close(rfd);
    if (fd >= 0)
        (void) close(fd);
    child_close(&t);
    if (srv.to >= 0)
        inject_serve_stop(&srv);

    /* Another attempt with this target still there would prove nothing. */
    if (t.pid > 0) {
        snprintf(detail + strlen(detail), detail_len - strlen(detail),
                 "; the target was not reaped");
        return STOP_WINDOW_FAIL;
    }
    /* Controller observations on one clock. A missing observation is -1. */
    if (!held || !runs)
        return STOP_WINDOW_FAIL;
    if (landed)
        return STOP_WINDOW_PASS;
    if (!debugger)
        printf("stop_window: sigcont LATE attempt=%d pid=%d monotonic_ms "
               "ready=%ld sigstop_call=%ld sigstop_return=%ld hold_seen=%ld "
               "wuntraced_seen=%ld sigcont_call=%ld sigcont_return=%ld "
               "wcontinued_seen=%ld clear_seen=%ld observation_end=%ld "
               "release_return=%ld post_hold_checked=%ld reaped=%ld\n",
               attempt, (int) target_pid, ready_at, stop_clock_ms(&asked_at),
               stop_return, stop_clock_ms(&held_at), stop_seen, cont_call,
               cont_return, cont_seen, clear_seen, observation_end, release_return,
               checked_at, reaped_at);
    return STOP_WINDOW_LATE;
}

/* A late attempt is tried again, up to three times in all: a continue that is
 * held up until the hold ends cannot show whether one landing inside it is
 * kept. A thread left stopped fails at once.
 */
static void stop_window_case(bool debugger)
{
    const char *name = debugger ? "debugger run in the stop window resumes"
                                : "SIGCONT in the stop window resumes";
    enum stop_window_result r = STOP_WINDOW_LATE;
    char detail[256];
    int late = 0;

    while (late < 3 &&
           (r = stop_window_attempt(debugger, late + 1, detail, sizeof detail)) ==
               STOP_WINDOW_LATE)
        late++;
    if (r == STOP_WINDOW_LATE)
        snprintf(detail + strlen(detail), sizeof detail - strlen(detail),
                 "; the continue never landed inside the hold in %d attempts",
                 late);
    else if (late)
        printf("stop_window: %s needed %d late attempts first\n",
               debugger ? "run" : "sigcont", late);
    check(r == STOP_WINDOW_PASS, name, detail);
}

#define PARK_HOLD_MS "2000"
#define PARK_RUN_MS 5000 /* longer than the hold */

/* Stop-park fixture: receive on a channel of its own, named to the parent after
 * the ready byte. Each thing received is answered with a byte on stdout.
 */
int debug_stop_park_child(void)
{
    union {
        struct _notification pulse;
        char data[16];
    } buf;
    char byte = TARGET_READY;
    int chid = channel_create(0);

    if (chid == -1 || write(STDOUT_FILENO, &byte, 1) != 1 ||
        write(STDOUT_FILENO, &chid, sizeof chid) != sizeof chid)
        return 1;
    for (;;) {
        int rcvid = msg_receive(chid, &buf, sizeof buf, NULL);

        if (rcvid == -1)
            return 1;
        if (rcvid > 0)
            (void) msg_reply(rcvid, 0, NULL, 0);
        byte = 'R';
        if (write(STDOUT_FILENO, &byte, 1) != 1)
            return 1;
    }
}

struct park_waker {
    int coid;
    bool send; /* a timed send, else a pulse */
    atomic_int go;
    int rc, err;
};

/* Ends the target's receive from hart 2, which then holds its park. */
static void *park_waker_main(void *raw)
{
    struct park_waker *w = raw;
    uint64_t ns = 20000000000ULL;
    char req = 'w';

    (void) test_pin_mask(4);
    while (!atomic_load(&w->go))
        sleep_ms(1);
    if (atomic_load(&w->go) < 0)
        return NULL;
    if (!w->send)
        w->rc =
            msg_send_notification(w->coid, -1, _NOTIFICATION_CODE_MINAVAIL, 1);
    else {
        /* A timed send takes block_and_ready() to hand over to the target. */
        (void) __timer_timeout(CLOCK_MONOTONIC,
                               RTMUX_TIMEOUT_SEND | RTMUX_TIMEOUT_REPLY, NULL,
                               &ns, NULL);
        w->rc = msg_send(w->coid, &req, 1, NULL, 0);
    }
    w->err = w->rc == -1 ? errno : 0;
    return NULL;
}

/* A wake that parks a stopped thread looks at the stop and stores
 * STATE_STOPPED. Hold it on either side of that store and send SIGCONT: the
 * thread must run, readied from the stop exactly once. The wake is a pulse,
 * which parks in ready(), or a timed send, which parks in block_and_ready().
 *
 * Returns true, judging nothing, if retry is allowed and the SIGCONT returned
 * so long after the wake was let go that the hold can have ended before it: the
 * hold was seen late, or the SIGCONT was slow.
 */
static bool stop_park_attempt(bool send, bool parked, bool retry)
{
    char *argv[] = {"syscall_testing", "--debug-stop-park", NULL};
    struct inject_serve srv = {.pid = -1, .to = -1, .from = -1};
    static struct park_waker w;
    struct child t = {.pid = -1, .in = -1, .out = -1};
    const char *site = parked ? "stop-parked" : "stop-park";
    bool serving = false, waking = false, stopped = false, held = false;
    bool continued = false, waited = false, ran = false, missed = false;
    int chid = -1, readies = -1;
    uint64_t go_at;
    long cont_ms = -1;
    pthread_t waker;
    char byte = 0, name[96], detail[200];

    snprintf(name, sizeof name, "SIGCONT %s a %s parks a stop resumes once",
             parked ? "after" : "before", send ? "timed send" : "pulse");
    w = (struct park_waker) {.coid = -1, .send = send, .rc = -2};
    serving = inject_serve_start(&srv) == 0;
    if (!serving || !spawn_child(&t, argv) || !test_read_full(t.out, &byte, 1, 5000) ||
        byte != TARGET_READY)
        goto out;
    if (!test_read_full(t.out, &chid, sizeof chid, 5000) ||
        (w.coid = connect_attach(0, t.pid, chid, RTMUX_SIDE_CHANNEL, 0)) ==
            -1 ||
        !test_child_blocked(t.pid, STATE_RECEIVE, 5000))
        goto out;
    waking = pthread_create(&waker, NULL, park_waker_main, &w) == 0;
    if (!waking || kill(t.pid, SIGSTOP) != 0)
        goto out;
    int report = wait_report(t.pid, WUNTRACED, STOP_LAND_MS);

    stopped = report != -1 && WIFSTOPPED(report);
    if (!stopped || inject_serve_cmd(&srv, "stall-%s %d 1 " PARK_HOLD_MS, site,
                                     (int) t.pid) != 0)
        goto out;
    go_at = test_mono_ns();
    atomic_store(&w.go, 1);
    held = inject_serve_cmd(&srv, "site-wait %s", site) == 0;
    if (!held)
        goto out;
    continued = kill(t.pid, SIGCONT) == 0;
    cont_ms = (long) ((test_mono_ns() - go_at) / 1000000ULL);
    ran = continued && test_read_full(t.out, &byte, 1, PARK_RUN_MS) && byte == 'R';
    waited = inject_serve_cmd(&srv, "site-status %s-waited", site) == 0;
    readies = inject_serve_cmd(&srv, "stop-park-readies %d", parked);
out:
    if (serving) {
        (void) inject_serve_cmd(&srv, "stall-%s 2147483647 1 1", site);
        (void) inject_serve_cmd(&srv, "site-release %s", site);
    }
    if (waking && !atomic_load(&w.go))
        atomic_store(&w.go, -1);
    if (t.pid > 0) {
        (void) kill(t.pid, SIGKILL);
        (void) reap_child(&t, 10000);
    }
    /* The target's end ends a send it never received. */
    if (waking)
        (void) pthread_join(waker, NULL);
    snprintf(detail, sizeof detail,
             "stopped %d, held %d, continued %d %ld ms after the wake, "
             "continue waited %d, ran %d, readied %d times; wake rc %d errno %d",
             stopped, held, continued, cont_ms, waited, ran, readies, w.rc,
             w.err);
    missed = retry && held && continued && !waited && ran && readies == 1 &&
             w.rc == 0 && cont_ms >= atol(PARK_HOLD_MS) / 2;
    printf("stop_park: %s: %s%s\n", name, detail, missed ? ", retried" : "");
    if (!missed)
        check(held && continued && waited && ran && readies == 1 && w.rc == 0,
              name, detail);
    if (w.coid != -1)
        (void) __connect_detach((uint64_t) w.coid);
    child_close(&t);
    if (srv.to >= 0)
        inject_serve_stop(&srv);
    return missed;
}

static void stop_park_case(bool send, bool parked)
{
    for (int tries = 1; stop_park_attempt(send, parked, tries < 5); tries++)
        ;
}

/* --stop-continue-window, a debug-inject stage. */
int stop_continue_window(void)
{
    void (*old_sigpipe)(int);

    if (inject_run("alloc-status", NULL, NULL) != 0)
        return TC_EXIT_SKIP;
    if (sysconf(_SC_NPROCESSORS_ONLN) < 4) {
        test_skip("stop window", "needs four harts");
        return 0;
    }
    old_sigpipe = signal(SIGPIPE, SIG_IGN);
    (void) test_pin_mask(1);
    stop_window_case(false);
    stop_window_case(true);
    for (int i = 0; i < 4; i++)
        stop_park_case(i & 1, i & 2);
    int refused = inject_run("stop-park-readies", "2", NULL);
    char detail[32];

    snprintf(detail, sizeof detail, "exit status %d", refused);
    check(refused == 255, "stop-park-readies refuses an unknown selector",
          detail);
    (void) test_pin_mask(~0U);
    if (old_sigpipe != SIG_ERR)
        (void) signal(SIGPIPE, old_sigpipe);
    return 0;
}

/* The fixture's answer to command, 0 if none came in time. */
static char edge_ask(const struct child *c, char command, int ms)
{
    char byte = 0;

    if (write(c->in, &command, 1) != 1 || !test_read_full(c->out, &byte, 1, ms))
        return 0;
    return byte;
}

static bool edge_spawn_laps(struct child *c, pthread_t *worker, char *name)
{
    char *argv[] = {"syscall_testing", "--debug-edge-target", name, NULL};
    char byte = 0, tid = 0;

    if (!spawn_child(c, argv) || !test_read_full(c->out, &byte, 1, 5000) ||
        byte != TARGET_READY || !test_read_full(c->out, &tid, 1, 5000))
        return false;
    *worker = (pthread_t) (unsigned char) tid;
    return edge_ask(c, 'C', 5000) == '1';
}

static bool edge_spawn(struct child *c, pthread_t *worker)
{
    return edge_spawn_laps(c, worker, NULL);
}

static bool debugger_stop(int fd)
{
    procfs_status st = {0};

    return devctl(fd, DEVCTL_PROC_STOP, &st, sizeof st, NULL) == EOK;
}

static bool debugger_run(int fd)
{
    procfs_run run = {0};

    return devctl(fd, DEVCTL_PROC_RUN, &run, sizeof run, NULL) == EOK;
}

static bool wait_job_stop(pid_t pid)
{
    int report = wait_report(pid, WUNTRACED, STOP_LAND_MS);

    return report != -1 && WIFSTOPPED(report);
}

/* SIGSTOP can arrive before the debugger stops the target or while it is
 * stopped. In the latter case the system thread takes it only after detach.
 */
static void detach_job_stopped_case(bool job_first)
{
    const char *name = job_first ? "detach from a job-control stopped target"
                                 : "detach with SIGSTOP pending";
    struct child t = {.pid = -1, .in = -1, .out = -1};
    /* A timed-out requester can outlive its case. */
    static struct stop_request requests[2];
    struct stop_request *req = &requests[job_first];
    pthread_t worker, requester;
    void *result;
    char byte = 0, command = 'C';
    char detail[128] = "fixture failed";
    bool ok = false;
    int fd = -1, pfd = -1, quiet = -1, stopped = -1;
    char path[48];

    snprintf(path, sizeof path, "/debug-laps-%d", (int) getpid());
    atomic_ulong *laps = test_shm_page(path, 1);

    if (!laps)
        goto out;
    if (!edge_spawn_laps(&t, &worker, path) || !atomic_load(laps) ||
        (fd = attach(t.pid)) < 0)
        goto out;
    if (job_first && (kill(t.pid, SIGSTOP) != 0 || !wait_job_stop(t.pid)))
        goto out;
    *req = (struct stop_request) {.fd = fd, .go = 1};
    if (pthread_create(&requester, NULL, stop_requester, req) != 0)
        goto out;
    uint64_t ns = (uint64_t) STOP_LAND_MS * 1000000;

    if (__timer_timeout(CLOCK_MONOTONIC, RTMUX_TIMEOUT_JOIN, NULL, &ns, NULL) ==
            -1 ||
        pthread_join(requester, &result) != 0) {
        /* The requester may still need fd. The last user closes it. */
        if (!atomic_exchange(&req->released, true))
            fd = -1;
        (void) pthread_detach(requester);
        snprintf(detail, sizeof detail, "debugger stop did not finish");
        goto out;
    }
    if ((intptr_t) result != EOK)
        goto out;
    if (!job_first && kill(t.pid, SIGSTOP) != 0)
        goto out;
    unsigned long before = atomic_load(laps);

    (void) close(fd);
    fd = -1;
    if (!job_first) {
        if (!wait_job_stop(t.pid))
            goto out;
        before = atomic_load(laps);
    }
    if (write(t.in, &command, 1) != 1)
        goto out;
    /* No answer in EDGE_QUIET_MS alone could be a fixture that was only slow:
     * the thread that answers must be seen stopped, its read done. */
    if ((pfd = test_proc_open(t.pid)) < 0)
        goto out;
    stopped = test_tid_wait_state(pfd, 1, STATE_STOPPED, STOP_LAND_MS);
    quiet = !test_read_full(t.out, &byte, 1, EDGE_QUIET_MS);
    unsigned long moved = atomic_load(laps) - before;

    if (kill(t.pid, SIGCONT) != 0)
        goto out;
    ok = test_read_full(t.out, &byte, 1, 5000) && byte == '1' && stopped && quiet &&
         !moved;
    snprintf(detail, sizeof detail,
             "stopped %d, quiet %d, worker laps %lu, answer after SIGCONT %d",
             stopped, quiet, moved, byte);
out:
    child_close(&t);
    if (fd >= 0)
        (void) close(fd);
    if (pfd >= 0)
        (void) close(pfd);
    if (laps)
        (void) munmap(laps, __PAGESIZE);
    (void) shm_unlink(path);
    check(ok, name, detail);
}

/* A thread frozen by the debugger stays stopped over a run, runs once thawed,
 * and runs after the detach.
 */
static void thaw_after_run_case(void)
{
    const char *name = "thaw after a run resumes the frozen thread";
    struct child t = {.pid = -1, .in = -1, .out = -1};
    pthread_t worker;
    char detail[128] = "fixture failed";
    char frozen = 0, thawed = 0, detached = 0;
    bool ok = false;
    int fd = -1, rc;

    if (!edge_spawn(&t, &worker) || (fd = attach(t.pid)) < 0 ||
        !debugger_stop(fd) ||
        devctl(fd, DEVCTL_PROC_FREEZETHREAD, &worker, sizeof worker, NULL) !=
            EOK ||
        !debugger_run(fd))
        goto out;
    frozen = edge_ask(&t, 'C', 5000);
    rc = devctl(fd, DEVCTL_PROC_THAWTHREAD, &worker, sizeof worker, NULL);
    thawed = edge_ask(&t, 'C', 5000);
    (void) close(fd);
    fd = -1;
    detached = edge_ask(&t, 'C', 5000);
    ok = frozen == '0' && rc == EOK && thawed == '1' && detached == '1';
    snprintf(detail, sizeof detail,
             "worker advances: frozen %c, thawed %c (rc %d), detached %c",
             frozen ? frozen : '-', thawed ? thawed : '-', rc,
             detached ? detached : '-');
out:
    if (fd >= 0)
        (void) close(fd);
    child_close(&t);
    check(ok, name, detail);
}

/* A run from a breakpoint first steps the current thread over it with the
 * others still stopped. A thaw during that step, of a thread frozen or not,
 * leaves them so; a detach lets them all run.
 */
static void detach_step_over_case(void)
{
    const char *name = "detach during a step over a breakpoint";
    struct child t = {.pid = -1, .in = -1, .out = -1};
    pthread_t worker;
    procfs_status st = {.tid = 1};
    procfs_break brk = {0};
    char detail[128] = "fixture failed";
    char stepping = 0, thawed = 0, refrozen = 0, detached = 0;
    bool ok = false;
    int fd = -1;

    if (!edge_spawn(&t, &worker) || (fd = attach(t.pid)) < 0 ||
        !debugger_stop(fd) ||
        devctl(fd, DEVCTL_PROC_TIDSTATUS, &st, sizeof st, NULL) != EOK)
        goto out;
    brk.type = _DEBUG_BREAK_EXEC;
    brk.addr = (uintptr_t) st.ip;
    if (devctl(fd, DEVCTL_PROC_BREAK, &brk, sizeof brk, NULL) != EOK ||
        !debugger_run(fd))
        goto out;
    stepping = edge_ask(&t, 'C', 5000);
    if (devctl(fd, DEVCTL_PROC_THAWTHREAD, &worker, sizeof worker, NULL) != EOK)
        goto out;
    thawed = edge_ask(&t, 'C', 5000);
    if (devctl(fd, DEVCTL_PROC_FREEZETHREAD, &worker, sizeof worker, NULL) !=
            EOK ||
        devctl(fd, DEVCTL_PROC_THAWTHREAD, &worker, sizeof worker, NULL) != EOK)
        goto out;
    refrozen = edge_ask(&t, 'C', 5000);
    (void) close(fd);
    fd = -1;
    detached = edge_ask(&t, 'C', 5000);
    ok = stepping == '0' && thawed == '0' && refrozen == '0' && detached == '1';
out:
    snprintf(detail, sizeof detail,
             "worker advances: during the step %c, thawed %c, frozen and "
             "thawed %c, detached %c",
             stepping ? stepping : '-', thawed ? thawed : '-',
             refrozen ? refrozen : '-', detached ? detached : '-');
    if (fd >= 0)
        (void) close(fd);
    child_close(&t);
    check(ok, name, detail);
}

/* A thaw and a detach release a freeze, not the target's own
 * ONE_THREAD_HOLD on the thread.
 */
static void thaw_held_thread_case(void)
{
    const char *name = "thaw and detach keep a thread's own hold";
    struct child t = {.pid = -1, .in = -1, .out = -1};
    pthread_t worker;
    char detail[128] = "fixture failed";
    char held = 0, thawed = 0, detached = 0, released = 0;
    bool ok = false;
    int fd = -1, freeze = -1, thaw = -1;

    if (!edge_spawn(&t, &worker) || edge_ask(&t, 'H', 5000) != '1' ||
        (held = edge_ask(&t, 'C', 5000)) != '0' || (fd = attach(t.pid)) < 0)
        goto out;
    freeze = devctl(fd, DEVCTL_PROC_FREEZETHREAD, &worker, sizeof worker, NULL);
    thaw = devctl(fd, DEVCTL_PROC_THAWTHREAD, &worker, sizeof worker, NULL);
    thawed = edge_ask(&t, 'C', 5000);
    /* Frozen again, so the detach has a freeze to release. */
    if (devctl(fd, DEVCTL_PROC_FREEZETHREAD, &worker, sizeof worker, NULL) !=
        EOK)
        goto out;
    (void) close(fd);
    fd = -1;
    detached = edge_ask(&t, 'C', 5000);
    if (edge_ask(&t, 'U', 5000) != '1')
        goto out;
    released = edge_ask(&t, 'C', 5000);
    ok = freeze == EOK && thaw == EOK && thawed == '0' && detached == '0' &&
         released == '1';
out:
    snprintf(detail, sizeof detail,
             "freeze %d thaw %d; worker advances: held %c, thawed %c, detached "
             "%c, released %c",
             freeze, thaw, held ? held : '-', thawed ? thawed : '-',
             detached ? detached : '-', released ? released : '-');
    if (fd >= 0)
        (void) close(fd);
    child_close(&t);
    check(ok, name, detail);
}

/* A kill-on-last-close detach leaves the kill to its caller. Until the target
 * is gone no debugger may attach: one that did would hold a process about to
 * die under it. The detach also resolves the stop with every ordinary pin of
 * the target taken (/bin/inject debug-pins). The caller here holds the debug
 * capability and attaches directly (/bin/inject grant-cap), as nothing but
 * roottask does otherwise. Exit status: 0, or the number of the step that
 * failed.
 */
int debug_klc_gap_child(const char *target_arg)
{
    struct {
        pid_t pid;
        unsigned flags;
    } attach_args = {(pid_t) strtol(target_arg, NULL, 0), _DEBUG_FLAG_KLC};
    struct {
        pid_t pid;
        int tid;
        void *data;
        int request;
    } stop_args = {attach_args.pid, 0, NULL, RTMUX_DEBUG_STOP};
    char pidarg[16];
    long first, kill_it, again;

    snprintf(pidarg, sizeof pidarg, "%d", (int) getpid());
    if (inject_run("grant-cap", pidarg, "debug") != 0)
        return 2;
    first = syscall_priv(__KSYS_PRIV_DEBUG_ATTACH, &attach_args);
    if (first != 0 || syscall_priv(__KSYS_PRIV_DEBUG_PROCESS, &stop_args) != 0)
        return 3;
    snprintf(pidarg, sizeof pidarg, "%d", (int) attach_args.pid);
    if (inject_run("debug-pins", "fill", pidarg) != 0)
        return 6;
    kill_it = syscall_priv(__KSYS_PRIV_DEBUG_DETACH, &attach_args.pid);
    if (inject_run("debug-pins", "give", pidarg) != 0)
        return 7;
    again = syscall_priv(__KSYS_PRIV_DEBUG_ATTACH, &attach_args);
    printf("klc_gap: detach returned %ld, attach after it %ld\n", kill_it,
           again);
    fflush(stdout);
    if (kill_it != 1)
        return 4;
    return again == -EBUSY ? 0 : 5;
}

static void klc_gap_case(void)
{
    const char *name = "no attach between a kill-on-last-close detach and kill";
    char pidarg[16];
    char *argv[] = {"syscall_testing", "--debug-klc-gap", pidarg, NULL};
    struct child t = {.pid = -1, .in = -1, .out = -1};
    pthread_t worker;
    char detail[128] = "fixture failed";
    pid_t pid = -1;
    int status = -1;
    bool ok = false, killed = false;

    if (!edge_spawn(&t, &worker))
        goto out;
    snprintf(pidarg, sizeof pidarg, "%d", (int) t.pid);
    if (posix_spawn(&pid, "/bin/syscall_testing", NULL, NULL, argv, NULL) != 0)
        goto out;
    if (!test_waitpid_ms(pid, &status, 20000)) {
        (void) test_kill_reap_ms(pid, &status, 5000);
    }
    ok = WIFEXITED(status) && WEXITSTATUS(status) == 0;
    /* An attacher that failed may have left the target's pins taken, which
     * would keep the target from being destroyed.
     */
    if (!ok)
        (void) inject_run("debug-pins", "give", pidarg);
    killed = kill(t.pid, SIGKILL) == 0 && reap_child(&t, 10000) != -1;
    ok = ok && killed;
    snprintf(detail, sizeof detail, "attacher status %#x, target reaped %d",
             (unsigned) status, killed);
out:
    child_close(&t);
    check(ok, name, detail);
}

/* A detach pins its target twice, the second time after the grace period. With
 * every ordinary pin of the target taken (/bin/inject debug-pins), the stopped
 * target must still run again.
 */
static void detach_repin_saturated_case(void)
{
    const char *name = "detach resolves the stop with the pins all taken";
    struct child t = {.pid = -1, .in = -1, .out = -1};
    pthread_t worker;
    char detail[128] = "fixture failed";
    char pidarg[16], detached = 0;
    bool ok = false;
    int fd = -1, given = -1;

    if (!edge_spawn(&t, &worker) || (fd = attach(t.pid)) < 0 ||
        !debugger_stop(fd))
        goto out;
    snprintf(pidarg, sizeof pidarg, "%d", (int) t.pid);
    if (inject_run("debug-pins", "fill", pidarg) != 0)
        goto out;
    (void) close(fd);
    fd = -1;
    given = inject_run("debug-pins", "give", pidarg);
    detached = edge_ask(&t, 'C', 5000);
    ok = given == 0 && detached == '1';
    snprintf(detail, sizeof detail, "pins given back %d, worker advances %c",
             given == 0, detached ? detached : '-');
out:
    if (fd >= 0)
        (void) close(fd);
    child_close(&t);
    check(ok, name, detail);
}

struct thaw_stop {
    struct {
        pid_t pid;
        int tid;
        void *data;
        int request;
    } thaw, stop;
    long thaw_rc, stop_rc;
};

static void *thaw_stop_thawer(void *raw)
{
    struct thaw_stop *s = raw;

    (void) test_pin_mask(2);
    /* A thaw of a thread that is running at the call is refused. */
    for (int i = 0; i < 1000; i++) {
        s->thaw_rc = syscall_priv(__KSYS_PRIV_DEBUG_PROCESS, &s->thaw);
        if (s->thaw_rc == 0)
            break;
        sleep_ms(1);
    }
    return NULL;
}

static void *thaw_stop_stopper(void *raw)
{
    struct thaw_stop *s = raw;

    (void) test_pin_mask(4);
    s->stop_rc = syscall_priv(__KSYS_PRIV_DEBUG_PROCESS, &s->stop);
    return NULL;
}

/* A thaw continues a thread of a running process while the debugger stops that
 * process. Hold the continue after it has found the process running, and stop
 * the process meanwhile: the thread must end up stopped. The caller attaches
 * directly, as in --debug-klc-gap. Exit status: 0, or the number of the step
 * that failed.
 */
int debug_thaw_stop_child(const char *target_arg, const char *tid_arg)
{
    static struct thaw_stop s;
    pid_t target = (pid_t) strtol(target_arg, NULL, 0);
    int tid = (int) strtol(tid_arg, NULL, 0);
    struct {
        pid_t pid;
        unsigned flags;
    } attach_args = {target, 0};
    struct {
        pid_t pid;
        int tid;
        void *data;
        int request;
    } freeze = {target, tid, NULL, RTMUX_DEBUG_FREEZE};
    struct inject_serve srv = {.pid = -1, .to = -1, .from = -1};
    pthread_t thawer, stopper;
    bool thawing = false, stopping = false, held = false, seen = false;
    char pidarg[16];
    long rc = -1;
    int fd = -1, samples = 0, stopped = 0, step;

    s.thaw.pid = s.stop.pid = target;
    s.thaw.tid = tid;
    s.thaw.request = RTMUX_DEBUG_THAW;
    s.stop.request = RTMUX_DEBUG_STOP;
    s.thaw_rc = s.stop_rc = -1;
    snprintf(pidarg, sizeof pidarg, "%d", (int) getpid());
    if (inject_run("grant-cap", pidarg, "debug") != 0)
        return 2;
    if (syscall_priv(__KSYS_PRIV_DEBUG_ATTACH, &attach_args) != 0)
        return 3;
    step = 4;
    if (test_pin_mask(1) != 0 || inject_serve_start(&srv) != 0)
        goto out;
    step = 5;
    /* The thread sleeps between laps, and a freeze needs it off its hart. */
    for (int i = 0; i < 1000 && rc != 0; i++) {
        rc = syscall_priv(__KSYS_PRIV_DEBUG_PROCESS, &freeze);
        if (rc != 0)
            sleep_ms(1);
    }
    if (rc != 0 || inject_serve_cmd(&srv, "stall-thread-cont %d %d 5000",
                                    (int) target, tid) != 0)
        goto out;
    thawing = pthread_create(&thawer, NULL, thaw_stop_thawer, &s) == 0;
    held = thawing && inject_serve_cmd(&srv, "site-wait thread-cont") == 0;
    if (!held)
        goto out;
    stopping = pthread_create(&stopper, NULL, thaw_stop_stopper, &s) == 0;
    /* The stop is noted as it enters thread_stop_request, after it has marked
     * the process and just before it takes thread_stop_slock, which the held
     * continue owns: from here the stop can only go on after the release, so
     * no pause is needed for a stop that would not wait.
     */
    seen =
        stopping && inject_serve_cmd(&srv, "site-wait thread-cont-stop") == 0;
out:
    if (srv.to >= 0) {
        (void) inject_serve_cmd(&srv, "stall-thread-cont 2147483647 1 1");
        (void) inject_serve_cmd(&srv, "site-release thread-cont");
    }
    if (thawing)
        (void) pthread_join(thawer, NULL);
    if (stopping)
        (void) pthread_join(stopper, NULL);
    if (stopping && (fd = test_proc_open(target)) >= 0) {
        /* Both calls have returned; the thread stops once it leaves its hart.
         * Sample from its first stopped reading, or from 1 s, whichever comes
         * first, so that a slow switch is not read as a lost stop.
         */
        (void) test_tid_wait_state(fd, tid, STATE_STOPPED, 1000);
        for (; samples < 20; samples++) {
            int state = test_tid_state(fd, tid);

            if (state < 0)
                break;
            stopped += state == STATE_STOPPED;
            sleep_ms(10);
        }
        (void) close(fd);
    }
    (void) syscall_priv(__KSYS_PRIV_DEBUG_DETACH, &attach_args.pid);
    if (srv.to >= 0)
        inject_serve_stop(&srv);
    printf(
        "thaw_stop: held %d, stop arrived %d, thaw %ld, stop %ld, thread "
        "stopped in %d of %d samples\n",
        held, seen, s.thaw_rc, s.stop_rc, stopped, samples);
    fflush(stdout);
    if (held && seen && s.thaw_rc == 0 && s.stop_rc == 0 && samples == 20 &&
        stopped == samples)
        return 0;
    return held && seen ? 6 : step;
}

static void thaw_stop_case(void)
{
    const char *name = "a stop during a thaw's continue is not taken off";
    char pidarg[16], tidarg[16];
    char *argv[] = {"syscall_testing", "--debug-thaw-stop", pidarg, tidarg,
                    NULL};
    struct child t = {.pid = -1, .in = -1, .out = -1};
    pthread_t worker;
    char detail[128] = "fixture failed";
    char after = 0;
    pid_t pid = -1;
    int status = -1;
    bool ok = false;

    if (!edge_spawn(&t, &worker))
        goto out;
    snprintf(pidarg, sizeof pidarg, "%d", (int) t.pid);
    snprintf(tidarg, sizeof tidarg, "%u", (unsigned) worker);
    if (posix_spawn(&pid, "/bin/syscall_testing", NULL, NULL, argv, NULL) != 0)
        goto out;
    if (!test_waitpid_ms(pid, &status, 20000)) {
        (void) test_kill_reap_ms(pid, &status, 5000);
    }
    after = edge_ask(&t, 'C', 5000);
    ok = WIFEXITED(status) && WEXITSTATUS(status) == 0 && after == '1';
    snprintf(detail, sizeof detail,
             "debugger status %#x, worker advances after the detach %c",
             (unsigned) status, after ? after : '-');
out:
    child_close(&t);
    check(ok, name, detail);
}

/* A debugger's waits name its threads by rcvid, a thread number and a
 * connection slot, which a thread of the same number shares. The fixture parks
 * a thread in DEVCTL_PROC_WAITSTOP on target A, then execs keeping the
 * descriptor. Its new image attaches target B, whose descriptor shares the
 * connection to roottask, and parks a thread of the old waiter's number in a
 * wait for B. A's death, which answers the waits for A, must not answer it.
 */
struct exec_waiter_report {
    int tid_same; /* the new waiter has the old one's number */
    int held;     /* the wait for B still blocked once A was gone */
    pid_t late;   /* what it returned once B was gone too */
};

static int exec_waiter_fd = -1;
static _Atomic pid_t exec_waiter_got;

/* DEVCTL_PROC_WAITSTOP on fd: the pid that stopped, or -errno. */
static pid_t waitstop_pid(int fd)
{
    procfs_status st = {0};
    int err = devctl(fd, DEVCTL_PROC_WAITSTOP, &st, sizeof st, NULL);

    return err == EOK ? st.pid : -err;
}

static void *exec_waiter_wait(void *raw)
{
    (void) raw;
    exec_waiter_got = waitstop_pid(exec_waiter_fd);
    return NULL;
}

static bool waiter_parked(pthread_t t, int coid)
{
    int fd = test_proc_open(getpid());
    bool seen;

    if (fd < 0)
        return false;
    seen = test_tid_wait_coid(fd, (int) t, STATE_REPLY, coid, 5000);
    (void) close(fd);
    return seen;
}

static pid_t waiter_result(_Atomic pid_t *got, int ms)
{
    for (int i = 0; i < ms / 10 && *got == 0; i++)
        sleep_ms(10);
    return *got;
}

/* --debug-exec-waiter A B: the old image; with the descriptor and the waiter's
 * number after them, the new one, which reports 'R' once its wait for B is
 * parked, looks at it again after a byte on stdin says A is gone, and reports
 * its exec_waiter_report after a second says B is.
 */
int debug_exec_waiter_child(int argc, char *argv[])
{
    struct exec_waiter_report r = {0};
    pthread_t t;
    char byte = 'R';
    int fd_b;

    if (argc == 4) {
        char fd_arg[16], tid_arg[24];

        if ((exec_waiter_fd = attach((pid_t) atoi(argv[2]))) < 0)
            return 3;
        if (pthread_create(&t, NULL, exec_waiter_wait, NULL) != 0 ||
            !waiter_parked(t, exec_waiter_fd))
            return 4;

        /* Blocked from the send on; parked once roottask's handler is done,
         * which is well within this.
         */
        sleep_ms(200);
        snprintf(fd_arg, sizeof fd_arg, "%d", exec_waiter_fd);
        snprintf(tid_arg, sizeof tid_arg, "%ld", (long) t);
        char *nargv[] = {"syscall_testing", argv[1], argv[2], argv[3],
                         fd_arg,            tid_arg, NULL};

        (void) execv("/bin/syscall_testing", nargv);
        return 5;
    }
    if (argc != 6)
        return 6;
    if ((fd_b = attach((pid_t) atoi(argv[3]))) < 0)
        return 7;
    exec_waiter_fd = fd_b;
    if (pthread_create(&t, NULL, exec_waiter_wait, NULL) != 0 ||
        !waiter_parked(t, fd_b))
        return 8;
    r.tid_same = (long) t == atol(argv[5]);
    if (write(STDOUT_FILENO, &byte, 1) != 1 ||
        read(STDIN_FILENO, &byte, 1) != 1)
        return 9;

    /* Answered, the thread is no longer blocked on the connection, whether or
     * not it has run since.
     */
    r.held = exec_waiter_got == 0 && waiter_parked(t, fd_b);
    if (write(STDOUT_FILENO, &byte, 1) != 1 ||
        read(STDIN_FILENO, &byte, 1) != 1)
        return 10;
    r.late = waiter_result(&exec_waiter_got, 5000);
    return write(STDOUT_FILENO, &r, sizeof r) == sizeof r ? 0 : 11;
}

static void exec_waiter_case(void)
{
    const char *name = "a debugger's waits do not answer its new image";
    struct child a = {.pid = -1, .in = -1, .out = -1};
    struct child b = {.pid = -1, .in = -1, .out = -1};
    struct child d = {.pid = -1, .in = -1, .out = -1};
    struct exec_waiter_report r = {0};
    char pa[16], pb[16], detail[160] = "fixture failed", byte = 0;
    char *argv[] = {"syscall_testing", "--debug-exec-waiter", pa, pb, NULL};
    bool ok = false;

    if (!spawn_target(&a) || !spawn_target(&b))
        goto out;
    snprintf(pa, sizeof pa, "%d", (int) a.pid);
    snprintf(pb, sizeof pb, "%d", (int) b.pid);
    if (!spawn_child(&d, argv) || !test_read_full(d.out, &byte, 1, 20000) ||
        byte != 'R') {
        snprintf(detail, sizeof detail, "new image not ready (status %#x)",
                 (unsigned) reap_child(&d, 5000));
        goto out;
    }

    /* A is gone: roottask has answered the waits for it once it is reaped.
     * Then B: the new wait ends with ESRCH.
     */
    child_close(&a);
    if (a.pid > 0) {
        snprintf(detail, sizeof detail, "A was not reaped");
        goto out;
    }
    if (write(d.in, "x", 1) != 1 || !test_read_full(d.out, &byte, 1, 10000))
        goto out;
    child_close(&b);
    if (write(d.in, "x", 1) != 1 ||
        !test_read_full(d.out, &r, sizeof r, 10000)) {
        snprintf(detail, sizeof detail, "no report");
        goto out;
    }
    ok = r.tid_same && r.held && r.late == -ESRCH;
    snprintf(detail, sizeof detail,
             "same tid %d, wait for B held %d once A was gone, returned %d "
             "once B was",
             r.tid_same, r.held, (int) r.late);
out:
    child_close(&d);
    child_close(&b);
    child_close(&a);
    check(ok, name, detail);
}

/* An unblock that reaches roottask before the wait it is for is parked finds
 * nothing to fail. The wait is held before roottask takes the target's lock
 * (PGRP_DEBUG_WAITSTOP_GATE) until the unblock its reply timeout asks for has
 * been handled (stage 2); once let go, it must fail rather than stay parked
 * under the thread's rcvid, where the target's death would answer the thread's
 * next wait, one for another target on the same connection.
 */
static int race_fd[2] = {-1, -1};
static _Atomic int race_first = -2;
static _Atomic pid_t race_second;

static void *race_waiter(void *raw)
{
    procfs_status st = {0};
    uint64_t ns = 500000000ULL;

    (void) raw;
    (void) __timer_timeout(CLOCK_MONOTONIC, RTMUX_TIMEOUT_REPLY, NULL, &ns,
                           NULL);
    race_first = devctl(race_fd[0], DEVCTL_PROC_WAITSTOP, &st, sizeof st, NULL);
    race_second = waitstop_pid(race_fd[1]);
    return NULL;
}

static void waitstop_unblock_race_case(void)
{
    const char *name = "an unblock before its wait is parked leaves no wait";
    struct child a = {.pid = -1, .in = -1, .out = -1};
    struct child b = {.pid = -1, .in = -1, .out = -1};
    char detail[160] = "fixture failed";
    pthread_t t;
    bool ok = false, started = false, early, stale, held;
    pid_t got;

    race_first = -2;
    race_second = 0;
    if (!spawn_target(&a) || !spawn_target(&b) ||
        (race_fd[0] = attach(a.pid)) < 0 || (race_fd[1] = attach(b.pid)) < 0 ||
        test_jobctl_debug(PGRP_DEBUG_WAITSTOP_GATE, getpid()) != EOK)
        goto out;
    if (pthread_create(&t, NULL, race_waiter, NULL) != 0)
        goto out;
    started = true;
    if (test_jobctl_debug_until(PGRP_DEBUG_WAITSTOP_STAGE, 1, 5000) != EOK) {
        snprintf(detail, sizeof detail, "the wait was not held");
        goto out;
    }
    if (test_jobctl_debug_until(PGRP_DEBUG_WAITSTOP_STAGE, 2, 3000) != EOK) {
        snprintf(detail, sizeof detail, "no unblock while the wait was held");
        goto out;
    }

    /* An unblock that fails the held wait at once has answered within this;
     * answered, the thread is no longer blocked on A's descriptor.
     */
    sleep_ms(200);
    early = race_first != -2 || !waiter_parked(t, race_fd[0]);
    (void) test_jobctl_debug(PGRP_DEBUG_WAITSTOP_GATE, -1);
    for (int i = 0; i < 500 && race_first == -2; i++)
        sleep_ms(10);
    if (race_first != EINTR && race_first != ETIMEDOUT) {
        snprintf(detail, sizeof detail, "the held wait returned %d",
                 (int) race_first);
        goto out;
    }
    if (!waiter_parked(t, race_fd[1])) {
        snprintf(detail, sizeof detail, "the second wait did not park");
        goto out;
    }
    child_close(&a);
    if (a.pid > 0) {
        snprintf(detail, sizeof detail, "A was not reaped");
        goto out;
    }
    stale = race_second != 0 || !waiter_parked(t, race_fd[1]);
    child_close(&b);
    got = waiter_result(&race_second, 5000);
    held = test_jobctl_debug(PGRP_DEBUG_WAITSTOP_STAGE, 0) == EOK;
    ok = !early && !stale && got == -ESRCH && held;
    snprintf(detail, sizeof detail,
             "failed before the wait went on %d; wait for B answered %d once A "
             "was gone, returned %d once B was; gate held %d",
             early, stale, (int) got, held);
out:
    (void) test_jobctl_debug(PGRP_DEBUG_WAITSTOP_GATE, 0);
    for (int i = 0; i < 2; i++) {
        if (race_fd[i] >= 0)
            (void) close(race_fd[i]);
        race_fd[i] = -1;
    }
    /* A wait still parked ends with ESRCH as its target goes. */
    child_close(&b);
    child_close(&a);
    if (started)
        (void) pthread_join(t, NULL);
    check(ok, name, detail);
}

/* --debug-edges, a debug-inject stage. */
int debug_edges(void)
{
    void (*old_sigpipe)(int);

    if (inject_run("alloc-status", NULL, NULL) != 0)
        return TC_EXIT_SKIP;
    old_sigpipe = signal(SIGPIPE, SIG_IGN);
    klc_gap_case();
    detach_repin_saturated_case();
    thaw_stop_case();
    waitstop_unblock_race_case();
    if (old_sigpipe != SIG_ERR)
        (void) signal(SIGPIPE, old_sigpipe);
    return 0;
}

void test_debug_lifetime(void)
{
    void (*old_sigpipe)(int) = signal(SIGPIPE, SIG_IGN);

    target_exit_case(false);
    target_exit_case(true);
    owner_death_case(false);
    owner_death_case(true);
    waitstop_target_death_case();
    zombie_detach_case();
    kill_on_close_case();
    second_debugger_case();
    no_close_flag_case();
    freeze_without_debugger_case();
    detach_job_stopped_case(true);
    detach_job_stopped_case(false);
    thaw_after_run_case();
    detach_step_over_case();
    thaw_held_thread_case();
    exec_waiter_case();
    if (old_sigpipe != SIG_ERR)
        (void) signal(SIGPIPE, old_sigpipe);
}
