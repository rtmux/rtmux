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
#include <signal.h>
#include <spawn.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/poll.h>
#include <sys/procfs.h>
#include <sys/debug.h>
#include <sys/states.h>
#include <sys/wait.h>
#include <unistd.h>

#include "test.h"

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

/* Read len bytes, each within timeout_ms; 0 if they do not come. */
static int read_full(int fd, void *buf, size_t len, int timeout_ms)
{
    struct pollfd pfd = {.fd = fd, .events = POLLIN};

    for (size_t done = 0; done < len;) {
        ssize_t n;

        if (poll(&pfd, 1, timeout_ms) != 1 || !(pfd.revents & POLLIN))
            return 0;
        if ((n = read(fd, (char *) buf + done, len - done)) <= 0)
            return 0;
        done += (size_t) n;
    }
    return 1;
}

static int read_byte(int fd, char *byte, int timeout_ms)
{
    return read_full(fd, byte, 1, timeout_ms);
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

    return spawn_child(c, argv) && read_byte(c->out, &byte, 5000) &&
           byte == TARGET_READY;
}

/* Ping the target; true if it answers within timeout_ms. */
static bool target_answers(const struct child *c, int timeout_ms)
{
    char byte = 'P';

    return write(c->in, &byte, 1) == 1 && read_byte(c->out, &byte, timeout_ms) &&
           byte == TARGET_PONG;
}

/* Reap c with a bound, so a teardown that hangs fails the case rather than the
 * whole run. Returns the wait status, or -1 if the child did not go.
 */
static int reap_child(struct child *c, int timeout_ms)
{
    int status = -1;

    for (int waited = 0; c->pid > 0; waited += 10) {
        pid_t r = waitpid(c->pid, &status, WNOHANG);

        if (r == c->pid) {
            c->pid = -1;
            break;
        }
        if (r < 0 || waited >= timeout_ms) {
            status = -1;
            break;
        }
        sleep_ms(10);
    }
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
    if (!spawn_child(&o, argv) || !read_byte(o.out, &byte, 5000) ||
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
        (stopped && !read_byte(t.out, &byte, 5000))) {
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

/* True once thread 1 of pid is blocked in a reply on connection coid, read
 * through a descriptor that does not attach.
 */
static bool thread_blocks_on(pid_t pid, int coid)
{
    char path[48];
    bool seen = false;
    int fd;

    snprintf(path, sizeof path, "/proc/%d/as", (int) pid);
    if ((fd = open(path, O_RDONLY)) < 0)
        return false;
    for (int i = 0; i < 500 && !seen; ++i) {
        procfs_status st = {.tid = 1};

        if (devctl(fd, DEVCTL_PROC_TIDSTATUS, &st, sizeof st, NULL) != EOK)
            break;
        seen = st.state == STATE_REPLY && st.blocked.connect.coid == coid;
        if (!seen)
            sleep_ms(10);
    }
    (void) close(fd);
    return seen;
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
    if (!spawn_child(&o, argv) || !read_byte(o.out, &byte, 5000) ||
        byte != OWNER_ATTACHED ||
        !read_full(o.out, &coid, sizeof coid, 5000)) {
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
    if (!read_byte(o.out, &byte, 5000) || byte != OWNER_WAKED) {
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
    if (old_sigpipe != SIG_ERR)
        (void) signal(SIGPIPE, old_sigpipe);
}
