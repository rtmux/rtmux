/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * serial-unblock: a reader parked in dev-serial-8250 that dies must not strand
 * the driver. The harness (init + scripts/qemu-regress.sh) starts the driver,
 * and writes to the UART each byte the guest asks for with serial_inject().
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <devctl.h>
#include <devctl/proc.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <sys/poll.h>
#include <signal.h>
#include <stdint.h>
#include <sched.h>
#include <spawn.h>
#include <stdio.h>
#include <string.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>
#include <sys/path-registry.h>
#include <sys/procfs.h>
#include <sys/rtmux-core.h>
#include <sys/wait.h>

#include "test-util.h"

#define SERIAL_DEV "/dev/ser1"
#define SERIAL_BYTE 'x'
#define SERIAL_ERR_EXIT 100 /* child open()/read() failed */
#define SERIAL_EIO_EXIT 102 /* its line was taken from under the read */
#define SERIAL_READER_FD 10 /* what the child reads its line through */

static volatile sig_atomic_t spinner_continued;

static void spinner_cont(int signo)
{
    (void) signo;
    spinner_continued = 1;
}

/* Foreground job for the single-hart serial preemption test. On a missed
 * interrupt the watchdog returns a normal status, distinguishable from SIGINT.
 */
int serial_priority_spinner(void)
{
    struct sched_param sp = {.sched_priority = 15};
    struct timespec start, now;
    /* The shell hands the terminal to the job after posix_spawn returns. */
    pid_t group = getpgrp();

    (void) signal(SIGCONT, spinner_cont);
    for (int i = 0; tcgetpgrp(STDIN_FILENO) != group; ++i) {
        if (i == 1000)
            return 1;
        sleep_ms(1);
    }
    /* The shell sends the job SIGCONT once it holds the terminal. The system
     * thread (tid 2, the only other thread here) takes it at the job's starting
     * priority, and a terminal signal queued meanwhile on its fixed-priority
     * channel lends it nothing, so a spin begun then would keep the ^C from it
     * until the spin ends. Spin only once SIGCONT is handled and that thread is
     * back in its receive; without job control no SIGCONT comes.
     */
    for (int i = 0; !spinner_continued && i < 1000; ++i)
        sleep_ms(1);
    (void) test_thread_blocked(2, STATE_RECEIVE);
    if (sched_setscheduler(0, SCHED_FIFO, &sp) < 0 ||
        clock_gettime(CLOCK_MONOTONIC, &start) != 0)
        return 1;
    puts("serial priority spinner ready");
    fflush(stdout);
    do {
        if (clock_gettime(CLOCK_MONOTONIC, &now) != 0)
            return 1;
    } while (now.tv_sec - start.tv_sec < 5);
    return 2;
}

/* Child: park one raw read on the serial device. Exits with the byte read, or
 * SERIAL_ERR_EXIT (open) / SERIAL_ERR_EXIT + 1 (read) on failure.
 */
int serial_unblock_child(int announce)
{
    char c;
    int fd = open(SERIAL_DEV, O_RDWR);

    if (fd < 0)
        return SERIAL_ERR_EXIT;
    if (fd != SERIAL_READER_FD) {
        if (dup2(fd, SERIAL_READER_FD) < 0)
            return SERIAL_ERR_EXIT;
        close(fd);
        fd = SERIAL_READER_FD;
    }
    if (announce) {
        printf("serial-unblock: PARKED\n");
        fflush(stdout);
    }
    errno = 0;
    if (read(fd, &c, 1) != 1) {
        int err = errno;

        printf("serial-unblock: read failed errno=%d\n", err);
        fflush(stdout);
        return err == EIO ? SERIAL_EIO_EXIT : SERIAL_ERR_EXIT + 1;
    }
    return (unsigned char) c;
}

/* Ask the harness to write byte c to the UART. It reads the request from the
 * console log, so the byte arrives within about a second.
 */
static void inject(const char *tag, int *seq, int c)
{
    printf("%s-inject: %d %02x\n", tag, (*seq)++, (unsigned) (unsigned char) c);
    fflush(stdout);
}

void serial_inject(int c)
{
    static int seq;

    inject("serial", &seq, c);
}

/* The same for a byte meant for the console (/dev/text), asked for before the
 * serial driver starts. Its sequence is separate, because it is asked for by a
 * separate syscall_testing run.
 */
void console_inject(int c)
{
    static int seq;

    inject("console", &seq, c);
}

static pid_t spawn_reader(int announce)
{
    char *argv[] = {"syscall_testing", "--serial-unblock-child",
                    announce ? "announce" : "quiet", NULL};
    pid_t pid;

    if (posix_spawn(&pid, "/bin/syscall_testing", NULL, NULL, argv, NULL))
        return -1;
    return pid;
}

/* Poll for exit for up to ms; returns the waitpid() result (0 = running). */
static pid_t wait_for(pid_t pid, int *status, long ms)
{
    pid_t r;

    for (; (r = waitpid(pid, status, WNOHANG)) == 0 && ms > 0; ms -= 10)
        sleep_ms(10);
    return r;
}

/* Wait, for ms at most, until the first thread of pid is reply blocked on the
 * server behind tty through its descriptor coid, in a block that began after
 * the monotonic time after_ns (0: any) and has lasted held_ms or more: parked
 * in a read of the line, so bytes injected from now on reach a reader that
 * already waits for them. A block that began after an event is a read made
 * since; one that lasted is no short wait on the server while the line is set
 * up, which looks the same.
 */
struct parked_want {
    struct _server_info si;
    int coid;
    uint64_t after_ns, held_ns;
};

static int parked_match(const procfs_status *st, const void *arg)
{
    const struct parked_want *w = arg;

    return st->state == STATE_REPLY && st->blocked.connect.coid == w->coid &&
           st->blocked.connect.pid == w->si.pid && st->blocked.connect.chid == w->si.chid &&
           test_mono_ns() - w->after_ns > st->nsec_since_block &&
           st->nsec_since_block >= w->held_ns;
}

static int reader_parked(pid_t pid, int tty, int coid, long ms, uint64_t after_ns,
                         long held_ms)
{
    struct parked_want w = {.coid = coid,
                            .after_ns = after_ns,
                            .held_ns = (uint64_t) held_ms * 1000000ULL};
    int found, fd;

    if (connect_server_info(0, (uint64_t) tty, &w.si) != tty)
        return 0;
    if ((fd = test_proc_open(pid)) < 0)
        return 0;
    found = test_tid_wait(fd, 1, (int) ms, parked_match, &w);
    close(fd);
    return found;
}

int tty_reader_parked(pid_t pid, int tty, int coid, long ms)
{
    return reader_parked(pid, tty, coid, ms, 0, 0);
}

/* Wait, for ms at most, until the first thread of pid has been in n naps
 * (STATE_NANOSLEEP) of 200 ms or more, one in progress now counting as the
 * first. getty takes a nap of a second or more after it has reported a line it
 * cannot take or a hangup, so this is how the cases know the report is out; the
 * 10 ms naps between its tries at taking a line are too short to count. Fixed
 * pauses stood in for this before, and a getty that a loaded host ran late was
 * killed, or found its line, before it said what the runner counts. Two naps
 * with a gap too short to sample between them are told apart by the time the
 * thread has been blocked, which starts again with each.
 */
static bool getty_napped(pid_t pid, int n, long ms)
{
    uint64_t t0 = test_mono_ns(), last = 0;
    bool counted = false;
    int fd, seen = 0;

    if ((fd = test_proc_open(pid)) < 0)
        return false;
    while (seen < n && test_mono_ns() - t0 < (uint64_t) ms * 1000000ULL) {
        procfs_status st;

        if (test_tid_status(fd, 1, &st) != EOK)
            break;
        if (st.state != STATE_NANOSLEEP || st.nsec_since_block < last)
            counted = false; /* out of the nap, or in a new one */
        last = st.state == STATE_NANOSLEEP ? st.nsec_since_block : 0;
        if (st.state == STATE_NANOSLEEP && !counted && last >= 200000000ULL) {
            counted = true;
            seen++;
        }
        if (seen < n)
            sleep_ms(10);
    }
    close(fd);
    return seen >= n;
}

/* getty does not end over a line it cannot take, whether it cannot open it or
 * it is no terminal: whoever started it would hand the console to a shell.
 */
static void test_getty_keeps_trying(void)
{
    static const char *const lines[] = {"/dev/null", "/dev/no-such-line"};
    static const char *const names[] = {
        "getty goes on trying a line that is no terminal",
        "getty goes on trying a line it cannot open"};
    int status = 0, err;
    pid_t pid;

    /* The runner sees to it that each says why. */
    puts("getty trying begin");
    fflush(stdout);
    for (int i = 0; i < 2; i++) {
        char *argv[] = {"getty", (char *) lines[i], NULL};

        if ((err = posix_spawn(&pid, "/sbin/getty", NULL, NULL, argv, NULL))) {
            test_fail(names[i], strerror(err));
            continue;
        }
        check(wait_for(pid, &status, 3000) == 0, names[i], "it ended");
        check(getty_napped(pid, 1, 10000), names[i], "it never said why");
        if (waitpid(pid, &status, WNOHANG) == 0) {
            kill(pid, SIGKILL);
            waitpid(pid, &status, 0);
        }
    }
    puts("getty trying end");
    fflush(stdout);
}

/* Open the line anew in place of *fd, which getty's taking it left dead. */
static void reopen_line(int *fd)
{
    int fresh = open(SERIAL_DEV, O_RDWR | O_NOCTTY);

    if (fresh < 0) {
        test_fail("reopen the serial line", strerror(errno));
        return;
    }
    close(*fd);
    *fd = fresh;
}

/* Read getty's output from out, copying it to the console, until it has
 * prompted "login: " or ms pass. Returns 1 once the prompt is seen.
 */
static int getty_relay_prompt(int out, long ms)
{
    static const char prompt[] = "login: ";
    struct pollfd pfd = {.fd = out, .events = POLLIN};
    size_t matched = 0;
    char c;

    for (; ms > 0; ms -= 20) {
        if (poll(&pfd, 1, 20) <= 0)
            continue;
        while (read(out, &c, 1) == 1) {
            (void) fputc(c, stdout);
            matched = c == prompt[matched] ? matched + 1 : c == prompt[0];
            if (matched == sizeof prompt - 1) {
                fflush(stdout);
                return 1;
            }
            if (poll(&pfd, 1, 0) <= 0)
                break;
        }
    }
    fflush(stdout);
    return 0;
}

/* Copy what is left of getty's output to the console, up to end of file. */
static void getty_relay_rest(int out)
{
    char buf[128];
    ssize_t n;

    fflush(stdout);
    while ((n = read(out, buf, sizeof buf)) > 0)
        (void) fwrite(buf, 1, (size_t) n, stdout);
    fflush(stdout);
}

/* getty's output goes through a pipe and on to the console, so the runner can
 * still count its banner and errors, and the case can see its prompt.
 */
static void test_getty_hangup(int *fd, const struct termios *saved)
{
    struct termios hung = *saved;
    posix_spawn_file_actions_t fa;
    char *argv[] = {"getty", NULL};
    int status, rc, out[2] = {-1, -1};
    pid_t pid;

    if (cfsetospeed(&hung, B0) != 0) {
        test_fail("getty set B0", strerror(errno));
        return;
    }
    puts("getty B0 begin");
    fflush(stdout);
    rc = pipe(out) == 0 ? posix_spawn_file_actions_init(&fa) : errno;
    if (!rc) {
        rc = posix_spawn_file_actions_adddup2(&fa, *fd, STDIN_FILENO);
        if (!rc)
            rc = posix_spawn_file_actions_adddup2(&fa, out[1], STDOUT_FILENO);
        if (!rc)
            rc = posix_spawn_file_actions_addclose(&fa, out[0]);
        if (!rc)
            rc = posix_spawn(&pid, "/sbin/getty", &fa, NULL, argv, NULL);
        posix_spawn_file_actions_destroy(&fa);
    }
    if (out[1] >= 0)
        close(out[1]);
    if (rc) {
        test_fail("getty hangup spawn", strerror(rc));
    } else {
        /* getty prompts only after it has taken the line and reset it, and
         * then its one request on the line is the read. Its isatty() and
         * fstat() before that are requests on the line too, which a check of
         * the line alone could take for the read.
         */
        check(getty_relay_prompt(out[0], 5000) &&
                  tty_reader_parked(pid, *fd, STDIN_FILENO, 5000),
              "getty reads the line", NULL);
        /* getty took the line, so it is hung up through a new descriptor. */
        reopen_line(fd);
        rc = tcsetattr(*fd, TCSANOW, &hung);
        /* Quiet until getty has reported the hangup: both print here. */
        check(rc == 0 && getty_napped(pid, 1, 10000), "getty set B0", NULL);
        check(kill(pid, SIGKILL) == 0, "getty waits on hung-up line", NULL);
        waitpid(pid, &status, 0);
        getty_relay_rest(out[0]);
    }
    if (out[0] >= 0)
        close(out[0]);
    puts("getty B0 end");
    check(tcsetattr(*fd, TCSANOW, saved) == 0, "getty restore serial line",
          NULL);
}

/* getty takes the line from a reader that waits on it, and takes it again when
 * it is taken from under its prompt. It gives the line cooked settings before
 * it reads, so raw ones are restored after.
 */
static void test_getty_takes_line(int *fd, const struct termios *raw)
{
    char *argv[] = {"getty", SERIAL_DEV, NULL};
    pid_t pid, reader;
    int status = 0, seen, err;
    uint64_t asked;
    char why[64];

    reader = spawn_reader(0);
    if (reader <= 0) {
        test_fail("getty takes the line", "spawn reader");
        return;
    }
    check(tty_reader_parked(reader, *fd, SERIAL_READER_FD, 20000),
          "getty takes the line: a reader waits", NULL);
    if ((err = posix_spawn(&pid, "/sbin/getty", NULL, NULL, argv, NULL))) {
        test_fail("getty takes the line", strerror(err));
        kill(reader, SIGKILL);
        waitpid(reader, &status, 0);
        return;
    }
    seen = wait_for(reader, &status, 10000) == reader;
    snprintf(why, sizeof why, "reaped %d status 0x%x", seen, status);
    check(seen && WIFEXITED(status) && WEXITSTATUS(status) == SERIAL_EIO_EXIT,
          "getty takes the line from a waiting reader", why);
    if (!seen) {
        kill(reader, SIGKILL);
        waitpid(reader, &status, 0);
    }
    /* getty prints its banner and prompt on the line itself here, so they
     * cannot be watched for: a wait of 200 ms in one request tells its read
     * apart from the isatty() and fstat() it asks the line before taking it,
     * so what the case prints next does not land inside the banner.
     */
    check(reader_parked(pid, *fd, STDIN_FILENO, 5000, 0, 200),
          "getty waits at its prompt", NULL);

    /* Part of a name, handed over by ^D: getty has it and reads on. The runner
     * sees to it that no login asks for its password.
     */
    puts("getty retake begin");
    fflush(stdout);
    asked = test_mono_ns();
    serial_inject('r');
    serial_inject('o');
    serial_inject(4);
    /* getty's read returns the two bytes at ^D, and the line has no end yet:
     * it reads on, in a read begun after the bytes were asked for.
     */
    check(reader_parked(pid, *fd, STDIN_FILENO, 10000, asked, 0),
          "getty has part of a name and reads on", NULL);
    reopen_line(fd);
    err = tty_revoke(*fd);
    check(err == 0, "the line is taken from under getty", strerror(err));
    /* It starts over after a nap of a second once its read fails, and then
     * stays in the read of its new prompt: a read begun after the nap, which
     * a wait while the line is set up does not last as long as. The read the
     * revoke failed began before the time is taken, and getty reads again only
     * after its nap; taken once the nap is seen, the time could fall after a
     * nap that had already ended, and after the new read with it.
     */
    asked = test_mono_ns();
    seen = getty_napped(pid, 1, 10000);
    check(seen && reader_parked(pid, *fd, STDIN_FILENO, 10000, asked, 200) &&
              waitpid(pid, &status, WNOHANG) == 0,
          "getty takes the line again and waits at a new prompt", NULL);
    puts("getty retake end");
    fflush(stdout);
    kill(pid, SIGKILL);
    waitpid(pid, &status, 0);
    reopen_line(fd);
    check(tcsetattr(*fd, TCSANOW, raw) == 0, "getty restore raw serial line",
          NULL);
}

/* Say why once for each time the line is lost to the same cause: a line named
 * by a link that comes and goes.
 */
static void test_getty_says_again(void)
{
    static const char link_path[] = "/tmp/getty-line";
    char *argv[] = {"getty", (char *) link_path, NULL};
    int status = 0, fd, err;
    pid_t pid;

    (void) unlink(link_path);
    /* The runner counts what it says: once before, and once after. */
    puts("getty again begin");
    fflush(stdout);
    if ((err = posix_spawn(&pid, "/sbin/getty", NULL, NULL, argv, NULL))) {
        test_fail("getty says the cause again", strerror(err));
        return;
    }
    /* Until getty has found no line there and said so. */
    check(getty_napped(pid, 1, 20000), "getty says again: no line at first",
          NULL);
    fd = open(SERIAL_DEV, O_RDWR | O_NOCTTY);
    check(fd >= 0 && namespace_symlink(SERIAL_DEV, link_path) == 0,
          "getty says again: the line appears", strerror(errno));
    /* In one read for half a second: a wait on the server while the line is
     * set up looks the same.
     */
    check(fd >= 0 && reader_parked(pid, fd, STDIN_FILENO, 10000, 0, 500),
          "getty says again: getty has the line", NULL);
    puts("getty again held");
    fflush(stdout);
    /* getty's taking the line left the descriptor opened before it dead. */
    if (fd >= 0)
        reopen_line(&fd);
    check(unlink(link_path) == 0 && tty_revoke(fd) == 0,
          "getty says again: the line goes", strerror(errno));
    /* And to find it gone again: getty backs off once it has lost the line,
     * then says why it cannot take it and naps again.
     */
    check(getty_napped(pid, 2, 20000), "getty says again: the line is gone",
          NULL);
    puts("getty again end");
    fflush(stdout);
    kill(pid, SIGKILL);
    waitpid(pid, &status, 0);
    if (fd >= 0)
        close(fd);
}

/* Wait, for ms at most, until getty (pid) has been in one read of its line for
 * 200 ms: at its prompt, past the short waits on the server while it takes the
 * line, which look the same. Each look opens the line afresh, as getty's taking
 * it leaves a descriptor opened before dead. A fixed second, then 200 ms,
 * stood in for this before.
 */
static bool getty_at_prompt(pid_t pid, long ms)
{
    uint64_t end = test_mono_ns() + (uint64_t) ms * 1000000ULL;
    bool parked = false;

    while (!parked && test_mono_ns() < end) {
        int mine = open(SERIAL_DEV, O_RDWR | O_NOCTTY);

        parked = mine >= 0 && reader_parked(pid, mine, STDIN_FILENO, 500, 0, 200);
        if (mine >= 0)
            close(mine);
        if (!parked)
            sleep_ms(10);
    }
    return parked;
}

/* A getty that keeps losing its line waits longer each time before it takes it
 * again, as it must when another getty is after the same line.
 */
static void test_getty_backs_off(void)
{
    char *argv[] = {"getty", SERIAL_DEV, NULL};
    uint64_t waited[3] = {0};
    int taken = 0;
    int status = 0, err, fd = -1;
    pid_t pid;
    char why[80];

    puts("getty backoff begin");
    fflush(stdout);
    if ((err = posix_spawn(&pid, "/sbin/getty", NULL, NULL, argv, NULL))) {
        test_fail("getty backs off", strerror(err));
        return;
    }
    for (int i = 0; i < 3; i++) {
        struct termios t;
        uint64_t from;
        /* Opened once getty reads: its taking the line leaves earlier opens
         * dead.
         */
        int mine = getty_at_prompt(pid, 10000) ? open(SERIAL_DEV, O_RDWR | O_NOCTTY) : -1;

        if (mine < 0) {
            test_fail("getty backs off", "getty is not at its prompt");
            break;
        }
        from = test_mono_ns();
        err = tty_revoke(mine);
        close(mine);
        fd = open(SERIAL_DEV, O_RDWR | O_NOCTTY);
        if (err || fd < 0) {
            test_fail("getty backs off", "cannot take the line from getty");
            break;
        }
        /* Dead once getty has taken the line back. */
        err = 0;
        for (int n = 0; n < 2000 && !err; n++) {
            if (tcgetattr(fd, &t) != 0 || tcflush(fd, TCIFLUSH) != 0)
                err = errno;
            else
                sleep_ms(10);
        }
        waited[i] = (test_mono_ns() - from) / 1000000;
        close(fd);
        if (err != EIO) {
            test_fail("getty backs off", "getty did not take the line back");
            break;
        }
        taken++;
    }
    /* One second, then two, then four. */
    snprintf(why, sizeof why, "taken back %d times, after %u, %u and %u ms",
             taken, (unsigned) waited[0], (unsigned) waited[1],
             (unsigned) waited[2]);
    check(taken == 3 && waited[0] >= 1000 && waited[1] >= 2000 &&
              waited[2] >= 4000 &&
              waited[0] + 1500 <= waited[2] && waited[1] + 1000 <= waited[2],
          "getty waits longer each time it loses its line", why);
    puts("getty backoff end");
    fflush(stdout);
    kill(pid, SIGKILL);
    waitpid(pid, &status, 0);
}

static volatile int second_done;
static volatile int second_rc;

/* Park one read on the second open of the device. */
static void *second_open_reader(void *arg)
{
    char c;

    second_rc = (int) read(*(int *) arg, &c, 1);
    second_done = 1;
    return NULL;
}

/* A read parked on one open must survive the close of another open of the same
 * process, and must still be released by the close of its own open.
 */
static void test_second_open_survives_close(void)
{
    pthread_t th;
    int fd1 = open(SERIAL_DEV, O_RDWR), fd2 = open(SERIAL_DEV, O_RDWR), i, parked;

    if (fd1 < 0 || fd2 < 0) {
        test_fail("serial_unblock second open", strerror(errno));
        goto out;
    }
    second_done = 0;
    if (pthread_create(&th, NULL, second_open_reader, &fd2) != 0) {
        test_fail("serial_unblock second-open reader thread", strerror(errno));
        goto out;
    }
    /* Parked in its read, or the close below would prove nothing. */
    parked = test_thread_blocked(th, STATE_REPLY);
    close(fd1);
    fd1 = -1;
    sleep_ms(500);
    check(parked && !second_done && test_thread_blocked(th, STATE_REPLY),
          "serial_unblock close of first open keeps second open parked",
          parked ? "read on the second open was dropped by the first open's close"
                 : "the reader never parked");
    close(fd2); /* its own open: must release the reader */
    fd2 = -1;
    for (i = 0; i < 200 && !second_done; i++)
        sleep_ms(10);
    check(second_done, "serial_unblock close of own open releases parked read",
          "reader still blocked after its open was closed");
    if (second_done)
        pthread_join(th, NULL);
out:
    if (fd1 >= 0)
        close(fd1);
    if (fd2 >= 0)
        close(fd2);
}

void test_serial_unblock(void)
{
    struct termios t;
    char why[32];
    int fd, status = 0, early;
    pid_t a, b, reaped;

    printf("[serial-unblock]\n");
    fd = open(SERIAL_DEV, O_RDWR);
    if (fd < 0) {
        test_fail("serial_unblock open", strerror(errno));
        return;
    }
    char terminal[64];
    check(ttyname_r(fd, terminal, sizeof terminal) == 0 &&
              !strcmp(terminal, SERIAL_DEV),
          "ttyname matches serial line", NULL);
    /* Raw, no echo: one injected byte completes a read. */
    if (tcgetattr(fd, &t) != 0) {
        test_fail("serial_unblock tcgetattr", strerror(errno));
        return;
    }
    t.c_lflag &= ~(tcflag_t) (ICANON | ECHO);
    if (tcsetattr(fd, TCSANOW, &t) != 0) {
        test_fail("serial_unblock tcsetattr", strerror(errno));
        return;
    }

    test_tty_discipline(fd, serial_inject);
    test_getty_hangup(&fd, &t);
    test_getty_takes_line(&fd, &t);
    test_getty_keeps_trying();
    test_getty_says_again();
    test_getty_backs_off();
    /* getty left the line cooked. */
    reopen_line(&fd);
    check(tcsetattr(fd, TCSANOW, &t) == 0, "getty restore raw serial line",
          NULL);
    test_second_open_survives_close();

    a = spawn_reader(1);
    check(a > 0, "serial_unblock spawn parked reader", strerror(errno));
    if (a <= 0)
        return;
    check(tty_reader_parked(a, fd, SERIAL_READER_FD, 20000),
          "serial_unblock reader parks in the driver", NULL);
    check(kill(a, SIGKILL) == 0, "serial_unblock kill parked reader", NULL);
    reaped = waitpid(a, &status, 0);
    snprintf(why, sizeof why, "pid=%d status=0x%x", (int) reaped, status);
    check(reaped == a && WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL,
          "serial_unblock reap parked reader", why);

    b = spawn_reader(0);
    check(b > 0, "serial_unblock spawn replacement", strerror(errno));
    if (b <= 0)
        return;
    /* EBUSY would exit at once: it must get as far as a read that waits. */
    early = !tty_reader_parked(b, fd, SERIAL_READER_FD, 20000) ||
            waitpid(b, &status, WNOHANG) != 0;
    check(!early, "serial_unblock replacement stays blocked (no EBUSY)",
          "replacement exited, or never waited, before any byte");
    if (!early) {
        serial_inject(SERIAL_BYTE);
        check(wait_for(b, &status, 20000) == b && WIFEXITED(status) &&
                  WEXITSTATUS(status) == SERIAL_BYTE,
              "serial_unblock replacement got the injected byte",
              "byte lost to the dead reader, or wrong byte");
    }
    /* A reader still running would take bytes meant for later cases. */
    if (waitpid(b, &status, WNOHANG) == 0) {
        kill(b, SIGKILL);
        waitpid(b, &status, 0);
    }
    close(fd);
}

static pid_t tty_program(const char *name, int tty, int *output)
{
    int fds[2], err;
    pid_t pid = -1;
    posix_spawn_file_actions_t fa;
    char *argv[] = {(char *) name, NULL};
    if (pipe(fds) < 0)
        return -1;
    err = posix_spawn_file_actions_init(&fa);
    if (!err) {
        if (!(err = posix_spawn_file_actions_adddup2(&fa, tty, 0)) &&
            !(err = posix_spawn_file_actions_adddup2(&fa, fds[1], 1)) &&
            !(err = posix_spawn_file_actions_addclose(&fa, fds[0])) &&
            !(err = posix_spawn_file_actions_addclose(&fa, fds[1])))
            err = posix_spawn(&pid, name, &fa, NULL, argv, NULL);
        posix_spawn_file_actions_destroy(&fa);
    }
    close(fds[1]);
    if (err) {
        close(fds[0]);
        errno = err;
        return -1;
    }
    *output = fds[0];
    return pid;
}

/* Read from out into data until it holds want bytes, end of file, or ms pass.
 * Returns the bytes held; *eof is set once read returns 0.
 */
static size_t tty_collect(int out, char *data, size_t used, size_t cap, size_t want,
                          int *eof, long ms)
{
    struct pollfd pfd = {.fd = out, .events = POLLIN};

    while (used < want && !*eof && ms > 0) {
        int r = poll(&pfd, 1, 100);

        ms -= 100;
        if (r <= 0)
            continue;
        ssize_t n = read(out, data + used, cap - used);
        if (n == 0)
            *eof = 1;
        else if (n > 0)
            used += (size_t) n;
    }
    return used;
}

/* Describe a cat run that went wrong: the phase, and every byte it wrote. */
static void tty_cat_why(char *why, size_t size, const char *phase, const char *data,
                        size_t used, int eof)
{
    int len = snprintf(why, size, "%s; %zu byte(s)%s:", phase, used, eof ? " then EOF" : "");

    for (size_t i = 0; i < used && len > 0 && (size_t) len + 4 < size; i++)
        len += snprintf(why + len, size - (size_t) len, " %02x",
                        (unsigned) (unsigned char) data[i]);
}

/* cat on the line: "abc" and ^D end its first read with the partial line, and a
 * second ^D on the empty line gives it end of file. Each half is injected only
 * once cat is parked in its read, so neither ^D can meet a reader that has not
 * asked yet, and the output is read until cat closes it.
 */
static void tty_cat(int fd, void (*inject_byte)(int))
{
    int out, status, eof = 0;
    size_t used = 0;
    char data[128], why[160] = "";
    const char *phase = NULL;
    pid_t pid = tty_program("/bin/cat", fd, &out);
    if (pid <= 0) {
        test_fail("spawn terminal cat", strerror(errno));
        return;
    }
    if (!tty_reader_parked(pid, fd, STDIN_FILENO, 5000))
        phase = "cat not parked in its first read within 5 s";
    if (!phase) {
        static const char line[] = "abc\004";
        for (size_t i = 0; i < sizeof line - 1; i++)
            inject_byte(line[i]);
        used = tty_collect(out, data, used, sizeof data, 3, &eof, 10000);
        if (used != 3 || eof || memcmp(data, "abc", 3))
            phase = "abc^D did not give abc within 10 s";
    }
    if (!phase && !tty_reader_parked(pid, fd, STDIN_FILENO, 5000))
        phase = "cat not parked in its second read within 5 s";
    if (!phase) {
        inject_byte(004);
        used = tty_collect(out, data, used, sizeof data, sizeof data, &eof, 10000);
        if (!eof)
            phase = "second ^D did not end the output within 10 s";
        else if (used != 3)
            phase = "bytes after abc";
    }
    if (!phase && (wait_for(pid, &status, 5000) != pid || !WIFEXITED(status) ||
                   WEXITSTATUS(status)))
        phase = "cat did not exit 0 within 5 s of EOF";
    if (phase) {
        tty_cat_why(why, sizeof why, phase, data, used, eof);
        if (waitpid(pid, &status, WNOHANG) == 0) {
            kill(pid, SIGKILL);
            waitpid(pid, &status, 0);
        }
    }
    check(!phase, "cat exits after abc^D^D", why);
    close(out);
}

void test_tty_discipline(int fd, void (*inject_byte)(int))
{
    struct termios saved, t;
    int out, status;
    char data[128];
    if (tcgetattr(fd, &saved) < 0) {
        test_fail("tty discipline setup", strerror(errno));
        return;
    }
    t = saved;
    t.c_lflag |= ICANON | ECHOE;
    t.c_lflag &= ~(tcflag_t) ECHO;
    t.c_cc[VEOF] = 4;
    if (tcsetattr(fd, TCSAFLUSH, &t) < 0) {
        test_fail("tty canonical setup", strerror(errno));
        return;
    }
    tty_cat(fd, inject_byte);

    /* The line's own erase characters: Backspace sends DEL or ^H. */
    static const char edit[] = "ab\177c\bd\n";
    for (size_t i = 0; i < sizeof edit - 1; i++)
        inject_byte(edit[i]);
    struct pollfd pfd = {.fd = fd, .events = POLLIN};
    check(poll(&pfd, 1, 4000) == 1 && read(fd, data, sizeof data) == 3 &&
              !memcmp(data, "ad\n", 3),
          "canonical erase takes DEL and ^H", "expected ad and newline");

    pid_t pid = tty_program("/bin/vi", fd, &out);
    if (pid > 0) {
        struct pollfd paint = {.fd = out, .events = POLLIN};
        size_t used = 0;
        int drew = 0;
        while (used + 1 < sizeof data && poll(&paint, 1, 3000) == 1) {
            ssize_t n = read(out, data + used, sizeof data - 1 - used);
            if (n <= 0)
                break;
            used += (size_t) n;
            data[used] = 0;
            char *query = strstr(data, "\033[6n");
            if (query) {
                drew = query[4] || (poll(&paint, 1, 999) == 1 &&
                                    read(out, data, sizeof data) > 0);
                break;
            }
        }
        check(drew, "vi paints after unanswered size query",
              "no repaint within one second");
        kill(pid, SIGKILL);
        waitpid(pid, &status, 0);
        close(out);
    } else
        test_fail("spawn terminal vi", strerror(errno));
    (void) tcsetattr(fd, TCSAFLUSH, &saved);
}

/* serial_receive_intr: a receive that fails must not end dev-serial-8250. Its
 * dispatch loop once kept the NULL context dispatch_block returns on a failed
 * receive and passed it back on the next pass, which faulted on ctp->dpp, so
 * the first EINTR took the driver down; dispatch_serve blocks again with the
 * same context. The fixture ends the driver's receive with EINTR
 * (/bin/inject poke PID 1 intr: tid 1 is the thread that runs its dispatch
 * loop) a few times and checks that the same driver is back in its receive and
 * still answers on its line. Returns TC_EXIT_SKIP without fault injection or
 * without /dev/ser1.
 */
#define SRI_ROUNDS 3
#define SRI_TRIES 50

int serial_receive_intr(void)
{
    struct _server_info si = {0};
    struct termios t;
    char pid[16], why[96];
    int fd, pfd, done = 0;

    if (inject_run("alloc-status", NULL, NULL) != 0)
        return TC_EXIT_SKIP;
    if ((fd = open(SERIAL_DEV, O_RDWR)) < 0)
        return TC_EXIT_SKIP;
    if (connect_server_info(0, (uint64_t) fd, &si) != fd || si.pid <= 0 ||
        (pfd = test_proc_open(si.pid)) < 0) {
        test_fail("serial_receive_intr driver", strerror(errno));
        close(fd);
        return 0;
    }
    snprintf(pid, sizeof pid, "%d", (int) si.pid);
    /* A poke that finds the thread awake (a notice woke it) is refused with
     * EAGAIN: wait for its receive again and retry.
     */
    for (int i = 0; i < SRI_TRIES && done < SRI_ROUNDS; i++) {
        if (!test_tid_wait_state(pfd, 1, STATE_RECEIVE, 2000))
            break;
        if (inject_run4("poke", pid, "1", "intr") == 0)
            done++;
    }
    snprintf(why, sizeof why, "%d of %d receives interrupted", done,
             SRI_ROUNDS);
    check(done == SRI_ROUNDS, "serial_receive_intr receives interrupted", why);
    /* The state query names the same process by its /proc entry, so it also
     * shows the driver is alive: a kill(pid, 0) on a system process is refused.
     */
    check(test_tid_wait_state(pfd, 1, STATE_RECEIVE, 2000),
          "serial_receive_intr driver back in its receive",
          "driver gone, or its dispatch thread not receiving");
    check(tcgetattr(fd, &t) == 0, "serial_receive_intr driver still answers",
          strerror(errno));
    close(pfd);
    close(fd);
    return 0;
}

/* Own a foreground UART driver for an interactive coverage run. The parent
 * shell can resume using its polling console after the driver is reaped. */
void test_serial_unblock_driver(const char *driver)
{
    char *argv[] = {(char *) driver, NULL};
    pid_t pid = -1;
    int status = 0, ready = 0;
    int rc = posix_spawn(&pid, driver, NULL, NULL, argv, NULL);
    check(rc == 0 && pid > 0, "serial_unblock spawn driver", strerror(rc));
    if (rc != 0 || pid <= 0)
        return;
    for (int i = 0; i < 500; i++) {
        if (access(SERIAL_DEV, F_OK) == 0) {
            ready = 1;
            break;
        }
        sleep_ms(10);
    }
    check(ready, "serial_unblock driver published", "UART service missing");
    if (ready)
        test_serial_unblock();
    rc = kill(pid, SIGKILL);
    check(rc == 0 && waitpid(pid, &status, 0) == pid,
          "serial_unblock driver reaped", "UART driver must release input ownership");
}
