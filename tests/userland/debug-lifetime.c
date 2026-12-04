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
#include <sys/poll.h>
#include <sys/procfs.h>
#include <sys/debug.h>
#include <sys/rtmux-core.h>
#include <sys/states.h>
#include <sys/wait.h>
#include <time.h>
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
bool thread_blocks_on(pid_t pid, int coid)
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
    if (!target_answers(&t, 5000) || !read_byte(t.out, &byte, 5000)) {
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

/* The scheduling state of thread tid of the process fd's /proc file is open
 * on, or -1.
 */
static int thread_state(int fd, pthread_t tid)
{
    procfs_status st = {.tid = tid};

    if (devctl(fd, DEVCTL_PROC_TIDSTATUS, &st, sizeof st, NULL) != EOK ||
        st.tid != tid)
        return -1;
    return st.state;
}

/* A write descriptor on the process itself attaches no debugger, so it cannot
 * freeze a thread: a freeze is a debugger's, and one taken with no debugger
 * attached could land after a detach thawed the process and leave the thread
 * frozen for good.
 */
static void freeze_without_debugger_case(void)
{
    const char *name = "freeze needs an attached debugger";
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

        before = thread_state(fd, tid);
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
        after = thread_state(fd, tid);
        if (after != before)
            continue;
        ok = rc == EINVAL;
        if (!ok) {
            snprintf(detail, sizeof detail, "freeze: %s, want EINVAL",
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
};

static void *stop_requester(void *raw)
{
    struct stop_request *r = raw;
    procfs_status st = {0};

    while (!atomic_load(&r->go))
        sleep_ms(1);
    if (atomic_load(&r->go) > 0)
        (void) devctl(r->fd, DEVCTL_PROC_STOP, &st, sizeof st, NULL);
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
    if (!serving || !spawn_child(&t, argv) || !read_byte(t.out, &byte, 5000) ||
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
 * Returns true, judging nothing, if retry is allowed and the SIGCONT took
 * longer than the hold to return, so that it never met the held wake.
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
    uint64_t sent_at;
    long cont_ms = -1;
    pthread_t waker;
    char byte = 0, name[96], detail[200];

    snprintf(name, sizeof name, "SIGCONT %s a %s parks a stop resumes once",
             parked ? "after" : "before", send ? "timed send" : "pulse");
    w = (struct park_waker) {.coid = -1, .send = send, .rc = -2};
    serving = inject_serve_start(&srv) == 0;
    if (!serving || !spawn_child(&t, argv) || !read_byte(t.out, &byte, 5000) ||
        byte != TARGET_READY)
        goto out;
    if (!read_full(t.out, &chid, sizeof chid, 5000) ||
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
    atomic_store(&w.go, 1);
    held = inject_serve_cmd(&srv, "site-wait %s", site) == 0;
    if (!held)
        goto out;
    sent_at = test_mono_ns();
    continued = kill(t.pid, SIGCONT) == 0;
    cont_ms = (long) ((test_mono_ns() - sent_at) / 1000000ULL);
    ran = continued && read_byte(t.out, &byte, PARK_RUN_MS) && byte == 'R';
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
             "stopped %d, held %d, continued %d in %ld ms, continue waited %d, "
             "ran %d, readied %d times; wake rc %d errno %d",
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
    (void) test_pin_mask(~0U);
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
    if (old_sigpipe != SIG_ERR)
        (void) signal(SIGPIPE, old_sigpipe);
}
