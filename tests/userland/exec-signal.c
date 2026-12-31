/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/* exec-signal — a signal sent to a process that is exec'ing is not lost.
 *
 * A signal is a notification on the system channel of the image that runs when
 * it is sent, and an exec ends that image: its system thread, its channel and
 * its libc's pending set. Whatever was sent and not delivered has to reach the
 * new image. Five cases, each with a child of this binary:
 *
 * - exec_keeps_pending: the child blocks SIGUSR1, raises it, and execs. The
 *   new image unblocks it and must die of it. Nothing races here: the signal is
 *   in libc's pending set when the exec is asked for.
 * - exec_chain_holds_signal: the child blocks SIGUSR1, says so (a shared
 *   memory object named after it, sized once the signal is blocked), and
 *   execs XSIG_CHAIN_LEN times in a row; the parent sends SIGUSR1 once it has
 *   heard, so somewhere along the chain. The last image unblocks it and must
 *   die of it, so the signal survived every exec after the one it arrived in.
 *   (A signal sent before the block would end the child at once, and pass the
 *   case without any exec.)
 * - exec_loop_takes_sigterm: the child execs itself for ever with SIGTERM at
 *   its default; the parent sends one SIGTERM at a different moment each round.
 *   The child must die of SIGTERM, whichever point of an exec the signal met:
 *   the old image's system thread, the queue of a channel about to be
 *   destroyed, or the gap before the new image has a channel.
 * - exec_carried_before_main: each image's system thread is held for good
 *   before its first receive (XSIG_HOLD_ENV), so the SIGTERM the parent sends
 *   the first image stays on its channel while that image execs. The exec
 *   carries it, and the next image must die of it before its main runs: an
 *   image that reaches main says so, which fails the case even when the
 *   signal ends that image afterwards.
 * - start_stop_then_cont and start_stop_cont_discarded: SIGTSTP sent as soon as
 *   the child is spawned, likely before it has a channel, stops it before main;
 *   SIGCONT then lets it run to its end. Sent with a SIGCONT straight after,
 *   the stop is discarded and the child never stops. The child has a group of
 *   its own, which this process keeps from being orphaned: a SIGTSTP to an
 *   orphaned group is discarded.
 *
 * A child that survives exits with a status of its own, and a child that is
 * not reaped in XSIG_GIVE_UP_MS fails the case; it is then killed until it
 * goes, so that it does not outlive the test.
 */

#include <errno.h>
#include <stdbool.h>
#include <fcntl.h>
#include <signal.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include "test.h"

#define XSIG_CHAIN_LEN 8     /* execs in the chain */
#define XSIG_LOOP_ROUNDS 40  /* children that are sent SIGTERM while exec'ing */
#define XSIG_LOOP_MAX "4000" /* execs after which a looping child gives up */
#define XSIG_GIVE_UP_MS 30000 /* a chain of execs is slow on a loaded host */
#define XSIG_SURVIVED 3 /* the signal did not arrive in the last image */
#define XSIG_RAN_OUT 4  /* a looping child was never signalled */
#define XSIG_NO_EXEC 5  /* exec itself failed */
#define XSIG_NO_ACK 6   /* the parent never said it sent the signal */
#define XSIG_NO_HOLD 7  /* the system thread was not held */
#define XSIG_EARLY 8    /* the signal reached the image it was sent to */
#define XSIG_HOLD_ENV "XSIG_SYSTHRD_HOLD"

/* libc asks this on the startup thread, before main and before the system
 * thread exists (syschan-init.c): with XSIG_HOLD_ENV set, which in this suite
 * only the --xsig-carry child's environment has, the system thread never
 * receives (set by hand, it holds every image of this binary). libc does not
 * ask with a stop to carry out. Whether it held is noted for the child to
 * check.
 */
static int xsig_held;

int __rtmux_test_systhrd_hold(void)
{
    xsig_held = getenv(XSIG_HOLD_ENV) != NULL;
    return xsig_held;
}

/* Unblock SIGUSR1 and wait for it: a pending one ends the process inside
 * sigprocmask, one still on its way within the wait.
 */
static int xsig_unblock_and_wait(void)
{
    sigset_t set;

    sigemptyset(&set);
    sigaddset(&set, SIGUSR1);
    (void) sigprocmask(SIG_UNBLOCK, &set, NULL);
    sleep_ms(1500);
    return XSIG_SURVIVED;
}

/* --xsig-chain N: exec N more times, then take the signal. */
int exec_signal_chain(const char *count)
{
    int n = atoi(count);
    char next[16];
    char *argv[] = {"syscall_testing", "--xsig-chain", next, NULL};

    if (n <= 0)
        return xsig_unblock_and_wait();
    snprintf(next, sizeof next, "%d", n - 1);
    (void) execv("/bin/syscall_testing", argv);
    return XSIG_NO_EXEC;
}

/* --xsig-loop N: exec for ever (N times at most), with every signal at its
 * default. An early mode: each image execs before it sends a message, so on
 * one hart its system thread, which runs only once the startup thread blocks,
 * has received nothing; a signal left on its channel is carried to the next
 * image, which must act on it before it can exec again.
 */
int exec_signal_loop(const char *count)
{
    int n = atoi(count);
    char next[16];
    char *argv[] = {"syscall_testing", "--xsig-loop", next, NULL};

    if (n <= 0)
        return XSIG_RAN_OUT;
    snprintf(next, sizeof next, "%d", n - 1);
    (void) execv("/bin/syscall_testing", argv);
    return XSIG_NO_EXEC;
}

/* The object a child sizes once it has blocked SIGUSR1. */
static void xsig_ready_name(char *buf, size_t len, pid_t pid)
{
    (void) snprintf(buf, len, "/xsig-ready-%d", (int) pid);
}

/* The size of fd's object, or -1. */
static long xsig_size(int fd)
{
    struct stat st;

    return fstat(fd, &st) == 0 ? (long) st.st_size : -1;
}

/* Grow fd's object to len bytes. */
static int xsig_grow(int fd, long len)
{
    struct flock space;

    memset(&space, 0, sizeof space);
    space.l_whence = SEEK_SET;
    space.l_len = len;
    return fcntl(fd, F_ALLOCSP, &space);
}

/* Wait up to XSIG_GIVE_UP_MS for fd's object to reach len bytes; the size last
 * read.
 */
static long xsig_wait_size(int fd, long len)
{
    long size = xsig_size(fd);

    for (int ms = 0; size < len && ms < XSIG_GIVE_UP_MS; ms += 2) {
        sleep_ms(2);
        size = xsig_size(fd);
    }
    return size;
}

/* The object a --xsig-carry child and its parent share, which the parent makes
 * empty: 1 byte once the first image is in main, 2 once the parent sent
 * SIGTERM, 3 once a later image is in main, which it must not reach.
 */
#define XSIG_CARRY_READY 1
#define XSIG_CARRY_SENT 2
#define XSIG_CARRY_LATER 3

static void xsig_early_handler(int signo)
{
    (void) signo;
    _exit(XSIG_EARLY);
}

/* --xsig-carry NAME: an early mode. The first image says it is in main, waits
 * for the parent to have sent SIGTERM, which its held system thread leaves on
 * the channel, and execs; a later image says it got to main.
 */
int exec_signal_carry(const char *shm)
{
    char *argv[] = {"syscall_testing", "--xsig-carry", (char *) shm, NULL};
    long size;
    int fd;

    /* Only the first image finds the object empty, as the parent made it. */
    if ((fd = shm_open(shm, O_RDWR, 0)) < 0 || (size = xsig_size(fd)) < 0)
        return XSIG_NO_EXEC;
    if (size != 0) {
        (void) xsig_grow(fd, XSIG_CARRY_LATER);
        return XSIG_SURVIVED;
    }

    /* Without the hold the signal could end this image, which the case would
     * take for the next one's; a handler, which the exec resets, says so.
     */
    if (!xsig_held)
        return XSIG_NO_HOLD;
    (void) signal(SIGTERM, xsig_early_handler);
    if (xsig_grow(fd, XSIG_CARRY_READY) == -1)
        return XSIG_NO_EXEC;
    if (xsig_wait_size(fd, XSIG_CARRY_SENT) < XSIG_CARRY_SENT)
        return XSIG_NO_ACK;
    (void) close(fd);
    (void) execv("/bin/syscall_testing", argv);
    return XSIG_NO_EXEC;
}

/* --xsig-child WHAT: set the signal state up, say so, then exec. */
int exec_signal_child(const char *what)
{
    char shm[32];
    int fd;
    char *chain[] = {"syscall_testing", "--xsig-chain", NULL, NULL};
    char len[16];
    sigset_t set;

    sigemptyset(&set);
    sigaddset(&set, SIGUSR1);
    if (sigprocmask(SIG_BLOCK, &set, NULL) != 0)
        return XSIG_NO_EXEC;
    xsig_ready_name(shm, sizeof shm, getpid());
    if ((fd = shm_open(shm, O_RDWR | O_CREAT, 0600)) < 0 ||
        xsig_grow(fd, 1) == -1)
        return XSIG_NO_EXEC;
    (void) close(fd);
    if (!strcmp(what, "pending")) {
        (void) raise(SIGUSR1);
        snprintf(len, sizeof len, "0");
    } else {
        snprintf(len, sizeof len, "%d", XSIG_CHAIN_LEN);
    }
    chain[2] = len;
    (void) execv("/bin/syscall_testing", chain);
    return XSIG_NO_EXEC;
}

/* Wait for pid for at most XSIG_GIVE_UP_MS. Returns 1 with *status set, or 0
 * after killing a child that would not go.
 */
static int xsig_reap(pid_t pid, int *status)
{
    for (int ms = 0; ms < XSIG_GIVE_UP_MS; ms += 2) {
        if (waitpid(pid, status, WNOHANG) == pid)
            return 1;
        sleep_ms(2);
    }
    for (int tries = 0; tries < 2000; tries++) {
        (void) kill(pid, SIGKILL);
        sleep_ms(5);
        if (waitpid(pid, status, WNOHANG) == pid)
            break;
    }
    return 0;
}

/* Spawn a child of this binary with the two arguments. Returns 0 or an errno.
 */
static int xsig_spawn_env(pid_t *pid,
                          const char *mode,
                          const char *arg,
                          bool own_group,
                          char *const envp[])
{
    char *argv[] = {"syscall_testing", (char *) mode, (char *) arg, NULL};
    posix_spawnattr_t attr;
    int rc;

    (void) posix_spawnattr_init(&attr);
    if (own_group) {
        (void) posix_spawnattr_setpgroup(&attr, 0);
        (void) posix_spawnattr_setflags(&attr, POSIX_SPAWN_SETPGROUP);
    }
    rc = posix_spawn(pid, "/bin/syscall_testing", NULL, &attr, argv, envp);
    (void) posix_spawnattr_destroy(&attr);
    return rc;
}

static int xsig_spawn(pid_t *pid, const char *mode, const char *arg,
                      bool own_group)
{
    return xsig_spawn_env(pid, mode, arg, own_group, NULL);
}

/* Describe how a child ended, for a failure. */
static void xsig_describe(char *buf, size_t len, int reaped, int status)
{
    if (!reaped)
        (void) snprintf(buf, len, "not reaped in %d ms", XSIG_GIVE_UP_MS);
    else if (WIFSIGNALED(status))
        (void) snprintf(buf, len, "killed by signal %d", WTERMSIG(status));
    else
        (void) snprintf(buf, len, "exited %d (%d: the signal was lost)",
                        WEXITSTATUS(status), XSIG_SURVIVED);
}

/* One child that must die of SIGUSR1 after its execs; the parent sends it
 * send_after_ms after the child has blocked it, or leaves it to the child (-1).
 */
static void xsig_usr1_case(const char *name, const char *what, int send_after_ms)
{
    char detail[120], how[80], shm[32];
    int status = 0, reaped, rc, ready = 0;
    pid_t pid;

    if ((rc = xsig_spawn(&pid, "--xsig-child", what, false)) != 0) {
        (void) snprintf(detail, sizeof detail, "spawn failed, errno %d", rc);
        test_fail(name, detail);
        return;
    }
    xsig_ready_name(shm, sizeof shm, pid);
    for (int ms = 0; ms < XSIG_GIVE_UP_MS && !ready; ms += 2) {
        int fd = shm_open(shm, O_RDONLY, 0);

        if (fd >= 0) {
            ready = xsig_size(fd) > 0;
            (void) close(fd);
        }
        if (!ready)
            sleep_ms(2);
    }
    (void) shm_unlink(shm);
    if (!ready) {
        (void) xsig_reap(pid, &status);
        test_fail(name, "the child did not get to block the signal");
        return;
    }
    if (send_after_ms >= 0) {
        sleep_ms(send_after_ms);
        if (kill(pid, SIGUSR1) != 0) {
            (void) snprintf(detail, sizeof detail, "kill failed, errno %d",
                            errno);
            (void) xsig_reap(pid, &status);
            test_fail(name, detail);
            return;
        }
    }
    reaped = xsig_reap(pid, &status);
    xsig_describe(how, sizeof how, reaped, status);
    (void) snprintf(detail, sizeof detail, "the last image: %s", how);
    check(reaped && WIFSIGNALED(status) && WTERMSIG(status) == SIGUSR1, name,
          detail);
}

static void xsig_loop_case(void)
{
    const char *name = "exec_loop_takes_sigterm";
    char detail[160], how[80] = "";
    int lost = 0, errors = 0, first_errno = 0;

    for (int i = 0; i < XSIG_LOOP_ROUNDS; i++) {
        int status = 0, reaped, rc;
        pid_t pid;

        if ((rc = xsig_spawn(&pid, "--xsig-loop", XSIG_LOOP_MAX, false)) != 0) {
            errors++;
            if (!first_errno)
                first_errno = rc;
            continue;
        }

        /* A different point of the child's exec cycle each round. */
        sleep_ms(1 + (i * 7) % 23);
        if (kill(pid, SIGTERM) != 0) {
            errors++;
            if (!first_errno)
                first_errno = errno;
        }
        reaped = xsig_reap(pid, &status);
        if (!(reaped && WIFSIGNALED(status) && WTERMSIG(status) == SIGTERM)) {
            if (!lost++)
                xsig_describe(how, sizeof how, reaped, status);
        }
    }
    (void) snprintf(detail, sizeof detail,
                    "%d children: %d did not die of SIGTERM (first: %s), %d "
                    "spawn or kill errors (first errno %d)",
                    XSIG_LOOP_ROUNDS, lost, lost ? how : "none", errors,
                    first_errno);
    printf("  INFO  %s: %s\n", name, detail);
    check(lost == 0 && errors == 0, name, detail);
}

/* A SIGTERM left on the channel of an image whose system thread has not
 * received yet, and carried by its exec, ends the next image before its main.
 */
static void xsig_carry_case(void)
{
    const char *name = "exec_carried_before_main";
    char *envp[] = {XSIG_HOLD_ENV "=1", NULL};
    char detail[160], how[80], shm[48];
    int status = 0, reaped, rc, fd;
    mode_t mask;
    long size;
    pid_t pid;

    /* A fresh object, so that nothing left by an earlier run is read. */
    (void) snprintf(shm, sizeof shm, "/xsig-carry-%d", (int) getpid());
    (void) shm_unlink(shm);
    mask = umask(077); /* the child must be able to open it */
    fd = shm_open(shm, O_RDWR | O_CREAT | O_EXCL, 0600);
    (void) umask(mask);
    if (fd < 0) {
        (void) snprintf(detail, sizeof detail, "shm_open failed, errno %d",
                        errno);
        test_fail(name, detail);
        return;
    }
    if ((rc = xsig_spawn_env(&pid, "--xsig-carry", shm, false, envp)) != 0) {
        (void) snprintf(detail, sizeof detail, "spawn failed, errno %d", rc);
        goto fail;
    }
    if (xsig_wait_size(fd, XSIG_CARRY_READY) != XSIG_CARRY_READY) {
        reaped = xsig_reap(pid, &status);
        xsig_describe(how, sizeof how, reaped, status);
        (void) snprintf(detail, sizeof detail,
                        "the first image did not get to main: %s", how);
        goto fail;
    }
    if (kill(pid, SIGTERM) != 0 || xsig_grow(fd, XSIG_CARRY_SENT) == -1) {
        (void) snprintf(detail, sizeof detail, "kill or grow failed, errno %d",
                        errno);
        (void) xsig_reap(pid, &status);
        goto fail;
    }
    reaped = xsig_reap(pid, &status);
    size = xsig_size(fd);
    (void) close(fd);
    (void) shm_unlink(shm);
    xsig_describe(how, sizeof how, reaped, status);
    (void) snprintf(detail, sizeof detail, "%s; %s", how,
                    size == XSIG_CARRY_SENT    ? "no later image reached main"
                    : size == XSIG_CARRY_LATER ? "a later image reached main"
                                               : "the object could not be read");
    check(reaped && WIFSIGNALED(status) && WTERMSIG(status) == SIGTERM &&
              size == XSIG_CARRY_SENT,
          name, detail);
    return;

fail:
    (void) close(fd);
    (void) shm_unlink(shm);
    test_fail(name, detail);
}

/* A stop sent as soon as a child is spawned, likely before it has a system
 * channel (it is then kept, and handed to the child's libc at registration),
 * stops it; SIGCONT then lets it run to its end. Sent with a SIGCONT straight
 * after, it is discarded and the child is never left stopped.
 */
static void xsig_stop_case(const char *name, bool cont_at_once)
{
    char detail[160], how[80];
    int status = 0, stopped = 0, reaped, rc;
    pid_t pid;

    if ((rc = xsig_spawn(&pid, "--xsig-chain", "0", true)) != 0) {
        (void) snprintf(detail, sizeof detail, "spawn failed, errno %d", rc);
        test_fail(name, detail);
        return;
    }
    if (kill(pid, SIGTSTP) != 0 || (cont_at_once && kill(pid, SIGCONT) != 0)) {
        (void) snprintf(detail, sizeof detail, "kill failed, errno %d", errno);
        (void) xsig_reap(pid, &status);
        test_fail(name, detail);
        return;
    }
    if (!cont_at_once) {
        for (int ms = 0; ms < XSIG_GIVE_UP_MS && !stopped; ms += 2) {
            if (waitpid(pid, &status, WUNTRACED | WNOHANG) == pid)
                stopped = WIFSTOPPED(status) ? 1 : -1;
            else
                sleep_ms(2);
        }
        if (stopped != 1) {
            if (stopped == 0)
                (void) xsig_reap(pid, &status);
            test_fail(name, stopped ? "the child ended instead of stopping"
                                    : "the child never stopped");
            return;
        }
        (void) kill(pid, SIGCONT);
    }
    reaped = xsig_reap(pid, &status);
    xsig_describe(how, sizeof how, reaped, status);
    (void) snprintf(detail, sizeof detail, "the child: %s", how);
    check(reaped && WIFEXITED(status) && WEXITSTATUS(status) == XSIG_SURVIVED,
          name, detail);
}

void test_exec_signal(void)
{
    xsig_usr1_case("exec_keeps_pending", "pending", -1);
    xsig_usr1_case("exec_chain_holds_signal", "chain", 0);
    xsig_loop_case();
    xsig_carry_case();
    xsig_stop_case("start_stop_then_cont", false);
    xsig_stop_case("start_stop_cont_discarded", true);
}
