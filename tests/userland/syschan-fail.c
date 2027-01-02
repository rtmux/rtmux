/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * syschan_start_failure: an image whose system thread cannot start ends before
 * main with status 127, and says which step failed on its standard error.
 *
 * Libc's start-up creates the system channel, registers it with roottask, and
 * creates the system thread that takes every signal. An image without that
 * thread could take no signal, and those carried over its exec would be lost. A
 * helper is spawned that reports from main, waits on its standard input, then
 * execs /bin/true; in between the debug fault injection (fail-alloc) arms the
 * failure of the helper's next allocation from the channel or the thread pool,
 * which the new image's start-up is the next to make. A start-up that ignored
 * the failure would run main and exit 0.
 *
 * signal_kept_when_full: a signal whose notification the system channel has no
 * room for is kept, not lost, and reaches the process once it takes signals
 * again. A helper's SIGUSR1 handler holds its system thread, the one receiver
 * of its channel; the failure of the helper's next notification allocation is
 * armed and SIGUSR2 sent, which then has no receiver waiting and no soul to be
 * queued with. Once the handler is let go, the helper's SIGUSR2 handler must
 * run. A roottask that drops the signal gives no SIGUSR2 at all.
 */

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdbool.h>
#include <spawn.h>
#include <stdio.h>
#include <string.h>
#include <sys/poll.h>
#include <sys/wait.h>
#include <unistd.h>

#include "test.h"

extern char **environ;

/* How long a step of the helper may take before it is killed. */
#define SYSCHAN_WAIT_MS 10000

/* --syschan-exec: say it is running main, wait for the parent's byte, then exec
 * /bin/true. Until it is in main its own start-up could take the armed failure.
 */
int syschan_exec_child(void)
{
    char *argv[] = {"true", NULL};
    char c;

    if (write(STDERR_FILENO, "r", 1) != 1 || read(STDIN_FILENO, &c, 1) != 1)
        return 125;
    (void) execv("/bin/true", argv);
    return 126;
}

/* --signal-full-child: SIGUSR1's handler says 'h' and waits for the parent's
 * byte, holding the system thread; SIGUSR2's says '2'. Main says 'r' once both
 * are installed and waits for the parent to end it.
 */
static void signal_full_hold(int signo)
{
    char c;

    (void) signo;
    if (write(STDERR_FILENO, "h", 1) == 1)
        (void) read(STDIN_FILENO, &c, 1);
}

static void signal_full_second(int signo)
{
    (void) signo;
    (void) write(STDERR_FILENO, "2", 1);
}

int signal_full_child(void)
{
    struct sigaction hold = {.sa_handler = signal_full_hold};
    struct sigaction second = {.sa_handler = signal_full_second};

    if (sigaction(SIGUSR1, &hold, NULL) != 0 ||
        sigaction(SIGUSR2, &second, NULL) != 0 ||
        write(STDERR_FILENO, "r", 1) != 1)
        return 125;
    for (;;)
        (void) pause();
}

/* Spawn the helper run as mode with its standard input reading *gate and its
 * standard error writing *err: 0, or the error that stopped it.
 */
static int syschan_spawn(const char *mode, pid_t *pid, int *gate, int *err)
{
    char *argv[] = {"syscall_testing", (char *) mode, NULL};
    posix_spawn_file_actions_t fa;
    int in[2], out[2], rc;

    if (pipe(in) != 0)
        return errno;
    if (pipe(out) != 0) {
        rc = errno;
        (void) close(in[0]);
        (void) close(in[1]);
        return rc;
    }

    /* The parent's ends stay out of the helper, whose own copy of the gate's
     * writer would keep it from seeing the gate close, and out of the inject
     * helpers spawned next.
     */
    (void) fcntl(in[1], F_SETFD, FD_CLOEXEC);
    (void) fcntl(out[0], F_SETFD, FD_CLOEXEC);
    rc = posix_spawn_file_actions_init(&fa);
    if (rc == 0) {
        /* The child's ends are closed once moved, unless already in place,
         * each before the next move, which may reuse its number.
         */
        if ((rc = posix_spawn_file_actions_adddup2(&fa, in[0], STDIN_FILENO)) ||
            (in[0] != STDIN_FILENO &&
             (rc = posix_spawn_file_actions_addclose(&fa, in[0]))) ||
            (rc = posix_spawn_file_actions_adddup2(&fa, out[1],
                                                   STDERR_FILENO)) ||
            (out[1] != STDERR_FILENO &&
             (rc = posix_spawn_file_actions_addclose(&fa, out[1]))))
            ;
        else
            rc = posix_spawn(pid, "/bin/syscall_testing", &fa, NULL, argv,
                             environ);
        (void) posix_spawn_file_actions_destroy(&fa);
    }
    (void) close(in[0]);
    (void) close(out[1]);
    if (rc != 0) {
        (void) close(in[1]);
        (void) close(out[0]);
        return rc;
    }
    *gate = in[1];
    *err = out[0];
    return 0;
}

/* Read fd into buf, NUL-terminated, to its end, each read given SYSCHAN_WAIT_MS
 * to become ready: the exit status can come before the helper's descriptors are
 * closed.
 */
static void syschan_drain(int fd, char *buf, size_t size)
{
    struct pollfd p = {.fd = fd, .events = POLLIN};
    size_t n = 0;
    ssize_t r;

    while (n + 1 < size && poll(&p, 1, SYSCHAN_WAIT_MS) == 1 &&
           (r = read(fd, buf + n, size - 1 - n)) > 0)
        n += (size_t) r;
    buf[n] = '\0';
}

int syschan_start_failure(void)
{
    static const struct {
        const char *pool, *step, *line;
    } steps[] = {
        {"channel", "channel_create failed",
         "libc: no system thread: channel_create failed"},
        {"thread", "thread create failed",
         "libc: no system thread: thread create failed"},
    };
    char pidarg[16], name[96], detail[256], err[160];

    if (inject_run("alloc-status", NULL, NULL) != 0)
        return TC_EXIT_SKIP;
    for (size_t i = 0; i < sizeof steps / sizeof steps[0]; i++) {
        int gate = -1, errfd = -1, st = -1, rc, armed = -1, consumed;
        bool gated = false;
        pid_t pid, waited;
        char c = 0;

        snprintf(name, sizeof name,
                 "an image whose start-up %s exits 127 before main",
                 steps[i].step);
        if ((rc = syschan_spawn("--syschan-exec", &pid, &gate, &errfd)) != 0) {
            snprintf(detail, sizeof detail, "the helper did not spawn: %s",
                     strerror(rc));
            test_fail(name, detail);
            continue;
        }
        /* Arm only once the helper is in main, and let it go on. */
        snprintf(pidarg, sizeof pidarg, "%d", (int) pid);
        if (test_read_full(errfd, &c, 1, SYSCHAN_WAIT_MS) && c == 'r') {
            armed = inject_run("fail-alloc", steps[i].pool, pidarg);
            gated = write(gate, "x", 1) == 1;
        }
        if (!gated)
            (void) kill(pid, SIGKILL);
        (void) close(gate);
        if (test_waitpid_ms(pid, &st, SYSCHAN_WAIT_MS))
            waited = pid;
        else
            waited = test_kill_reap_ms(pid, &st, SYSCHAN_WAIT_MS) ? 0 : -1;
        syschan_drain(errfd, err, sizeof err);
        (void) close(errfd);
        consumed = inject_run("alloc-status", "consumed", NULL) == 0;
        (void) inject_run("fail-alloc", steps[i].pool, "2147483647");
        err[strcspn(err, "\n")] = '\0';
        snprintf(detail, sizeof detail,
                 "ready %d, arm %d, failure delivered %d, status 0x%x (want "
                 "exit 127), stderr \"%s\"",
                 gated, armed, consumed, waited == pid ? (unsigned) st : 0U,
                 err);
        check(gated && armed == 0 && consumed && waited == pid &&
                  WIFEXITED(st) && WEXITSTATUS(st) == 127 &&
                  !strcmp(err, steps[i].line),
              name, detail);
    }
    return 0;
}

int signal_kept_when_full(void)
{
    static const char name[] =
        "a signal the system channel has no room for is delivered later";
    int gate = -1, errfd = -1, rc, armed = -1, consumed = 0, st;
    bool held = false, sent = false, released = false, got = false;
    char pidarg[16], detail[256], c = 0;
    pid_t pid;

    if (inject_run("alloc-status", NULL, NULL) != 0)
        return TC_EXIT_SKIP;
    if ((rc = syschan_spawn("--signal-full-child", &pid, &gate, &errfd)) != 0) {
        snprintf(detail, sizeof detail, "the helper did not spawn: %s",
                 strerror(rc));
        test_fail(name, detail);
        return 0;
    }
    snprintf(pidarg, sizeof pidarg, "%d", (int) pid);

    /* Hold the system thread in SIGUSR1's handler, then have the next
     * notification for the helper fail to allocate: SIGUSR2's.
     */
    if (test_read_full(errfd, &c, 1, SYSCHAN_WAIT_MS) && c == 'r' &&
        kill(pid, SIGUSR1) == 0 &&
        test_read_full(errfd, &c, 1, SYSCHAN_WAIT_MS) && c == 'h') {
        held = true;
        armed = inject_run("fail-alloc", "notification", pidarg);
        sent = armed == 0 && kill(pid, SIGUSR2) == 0;
        consumed = inject_run("alloc-status", "consumed", NULL) == 0;
        (void) inject_run("fail-alloc", "notification", INJECT_PID_NONE);
        released = write(gate, "x", 1) == 1;
        got = released && test_read_full(errfd, &c, 1, SYSCHAN_WAIT_MS) &&
              c == '2';
    }
    (void) close(gate);
    (void) test_kill_reap_ms(pid, &st, SYSCHAN_WAIT_MS);
    (void) close(errfd);
    snprintf(detail, sizeof detail,
             "handler held %d, arm %d, kill sent %d, failure delivered %d, "
             "released %d, SIGUSR2 handled %d (last byte '%c')",
             held, armed, sent, consumed, released, got, c ? c : '-');
    check(held && sent && consumed && got, name, detail);
    return 0;
}
