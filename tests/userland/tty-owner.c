/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * tty-owner: who may read from or control a terminal, and what the end of a
 * login takes back from it.
 *
 * The owner checks run in the plain suite against /dev/text, which the init
 * session holds. The session cases take a terminal over, so they run in the
 * serial-unblock mode, once on the console and once on the serial line, where
 * the harness types the bytes the cases ask for.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <devctl.h>
#include <devctl/proc.h>
#include <devctl/tty.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioserv-tty.h>
#include <sys/poll.h>
#include <sys/procfs.h>
#include <sys/procmsg.h>
#include <sys/rtmux-core.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <termios.h>
#include <unistd.h>

#include "test.h"

#define OWNER_UID 1000
#define OTHER_UID 1001
#define CONSOLE_DEV "/dev/text"

/* The descriptors the session fixture hands down. */
enum {
    FD_REPORT = 5,  /* every member writes its findings here */
    FD_LEADER = 6,  /* the leader waits here for the word to log out */
    FD_LEFT = 7,    /* the left-over process waits here for each check */
    FD_TERMINAL = 8 /* the terminal, as the leader opened it */
};

/* One finding of a session member: what, and the result and errno it saw. */
struct finding {
    char what;
    int value;
    int err;
};

static void report(char what, int value, int err)
{
    struct finding f = {.what = what, .value = value, .err = err};

    (void) !write(FD_REPORT, &f, sizeof f);
}

/* The errno of a call that returns -1 on failure, or 0. */
static int err_of(long rc)
{
    return rc == -1 ? errno : 0;
}

static int set_owner_errno(int fd)
{
    struct tty_owner owner = {.uid = OWNER_UID, .gid = OWNER_UID};

    return devctl(fd, DEVCTL_TTY_SET_OWNER, &owner, sizeof owner, NULL);
}

static int revoke(int fd)
{
    proc_session_t msg;

    memset(&msg, 0, sizeof msg);
    msg.i.type = _PROC_SESSION;
    msg.i.event = _PROC_SESSION_TTY_REVOKE;
    msg.i.id = fd;
    return err_of(msg_sendnc(ROOTTASK_COID, &msg.i, sizeof msg.i, 0, 0));
}

static int become(uid_t uid)
{
    return setgid((gid_t) uid) != 0 || setuid(uid) != 0 ? -1 : 0;
}

static int read_ready(int fd)
{
    struct pollfd p = {.fd = fd, .events = POLLIN};

    return poll(&p, 1, 0) == 1 && (p.revents & POLLIN);
}

/* Child: a user, uid, who does not hold the terminal, opening it. Returns 0, or
 * the number of the first check that failed.
 */
static int stranger(const char *dev, uid_t uid)
{
    struct termios t;
    int fd;

    if (become(uid) != 0)
        return 1;
    if (open(dev, O_RDONLY | O_NOCTTY) != -1 || errno != EACCES)
        return 2;
    if (open(dev, O_RDWR | O_NOCTTY) != -1 || errno != EACCES)
        return 3;
    if ((fd = open(dev, O_WRONLY | O_NOCTTY)) < 0)
        return 4;
    if (write(fd, "tty-owner: anybody may write\n", 29) != 29)
        return 5;
    if (tcgetattr(fd, &t) != 0)
        return 6;
    if (tcsetattr(fd, TCSANOW, &t) != -1 || errno != EPERM)
        return 7;
    if (tcsetattr(fd, TCSAFLUSH, &t) != -1 || errno != EPERM)
        return 8;
    if (tcflush(fd, TCIFLUSH) != -1 || errno != EPERM)
        return 9;
    if (tcflow(fd, TCOON) != -1 || errno != EPERM)
        return 10;
    if (tcsendbreak(fd, 0) != -1 || errno != EPERM)
        return 11;
    if (set_owner_errno(fd) != EPERM)
        return 12;
    if (revoke(fd) != EPERM)
        return 13;
    return 0;
}

/* Child: another user with a descriptor root opened for reading, on
 * FD_TERMINAL.
 */
static int inheritor(void)
{
    struct termios t;
    char c;

    if (become(OTHER_UID) != 0)
        return 1;
    if (read(FD_TERMINAL, &c, 1) != -1 || errno != EACCES)
        return 2;
    if (tcgetattr(FD_TERMINAL, &t) != 0)
        return 3;
    if (tcsetattr(FD_TERMINAL, TCSANOW, &t) != -1 || errno != EPERM)
        return 4;
    if (tcflush(FD_TERMINAL, TCIFLUSH) != -1 || errno != EPERM)
        return 5;
    if (!read_ready(FD_TERMINAL))
        return 6; /* a refused read does not block, so poll says so */
    if (set_owner_errno(FD_TERMINAL) != EPERM)
        return 7;
    return 0;
}

/* Child of a session that takes another user's terminal: this user cannot read
 * it under its other name either. Waits on FD_LEADER for the binding.
 */
static int ctty_stranger(void)
{
    char go;

    if (read(FD_LEADER, &go, 1) != 1)
        return 4;
    if (become(OTHER_UID) != 0)
        return 1;
    errno = 0;
    if (open("/dev/tty", O_RDONLY | O_NOCTTY) != -1 || errno != EACCES) {
        printf("tty-owner: /dev/tty read open: errno %d\n", errno);
        fflush(stdout);
        return 2;
    }
    if (open("/dev/tty", O_WRONLY | O_NOCTTY) < 0)
        return 3;
    return 0;
}

/* Spawn this binary as argv[1] = role, with terminal on FD_TERMINAL when it is
 * not -1, and the session fixture's pipes when given. flags are posix_spawn's.
 */
static pid_t spawn_role(const char *role,
                        const char *arg,
                        int terminal,
                        const int *pipes,
                        short flags)
{
    char *argv[] = {"syscall_testing", (char *) role, (char *) arg, NULL};
    posix_spawn_file_actions_t fa;
    posix_spawnattr_t attr;
    pid_t pid = -1;
    int err;

    if (posix_spawn_file_actions_init(&fa) != 0)
        return -1;
    if (posix_spawnattr_init(&attr) != 0) {
        posix_spawn_file_actions_destroy(&fa);
        return -1;
    }
    err = posix_spawnattr_setflags(&attr, flags);
    if (!err && terminal != -1)
        err = posix_spawn_file_actions_adddup2(&fa, terminal, FD_TERMINAL);
    for (int i = 0; !err && pipes && i < 3; i++)
        err = posix_spawn_file_actions_adddup2(&fa, pipes[i], FD_REPORT + i);
    if (!err)
        err = posix_spawn(&pid, "/bin/syscall_testing", &fa, &attr, argv, NULL);
    posix_spawnattr_destroy(&attr);
    posix_spawn_file_actions_destroy(&fa);
    errno = err;
    return err ? -1 : pid;
}

static void check_exit(pid_t pid, const char *name)
{
    char why[48];
    int status = 0;

    if (pid < 0 || waitpid(pid, &status, 0) != pid) {
        test_fail(name, strerror(errno));
        return;
    }
    snprintf(why, sizeof why, "failed check %d (status 0x%x)",
             WIFEXITED(status) ? WEXITSTATUS(status) : -1, status);
    check(WIFEXITED(status) && WEXITSTATUS(status) == 0, name, why);
}

/* /proc names the process's session and group, which ps shows. */
static void check_proc_ids(void)
{
    procfs_info info = {0};
    int fd = open("/proc/self", O_RDONLY);
    char why[64];

    if (fd < 0 || devctl(fd, DEVCTL_PROC_INFO, &info, sizeof info, NULL) != 0) {
        test_fail("tty_owner /proc info", strerror(errno));
    } else {
        snprintf(why, sizeof why, "sid %d pgrp %d", (int) info.sid,
                 (int) info.pgrp);
        check(info.sid == getsid(0) && info.pgrp == getpgrp(),
              "tty_owner /proc names the session and group", why);
    }
    if (fd >= 0)
        close(fd);
}

/* The console the suite's session holds, so its holder is root. */
void test_tty_owner(void)
{
    struct stat st;
    int fd;

    check_proc_ids();
    check(stat(CONSOLE_DEV, &st) == 0 && (st.st_mode & 07777) == 0620 &&
              st.st_uid == 0,
          "tty_owner console is 0620 and root's", NULL);
    check_exit(spawn_role("--tty-nonholder", CONSOLE_DEV, -1, NULL, 0),
               "tty_owner another user cannot read or control the console");
    fd = open(CONSOLE_DEV, O_RDWR | O_NOCTTY);
    if (fd < 0) {
        test_fail("tty_owner console open", strerror(errno));
        return;
    }
    check_exit(spawn_role("--tty-inheritor", NULL, fd, NULL, 0),
               "tty_owner an inherited descriptor is checked on every use");
    check(set_owner_errno(fd) == EPERM, "tty_owner only roottask sets the owner",
          "root itself must get EPERM");
    close(fd);
}

/* Session member: a read parked on the foreground, left behind by the logout
 * that follows. It ignores the SIGHUP, so that only the terminal ends the read.
 * It reports its pid before it reads.
 */
static int parked_reader(char what)
{
    char c = 0;
    ssize_t n;

    (void) signal(SIGHUP, SIG_IGN);
    report('i', what, (int) getpid());
    report('r', what, 0);
    n = read(FD_TERMINAL, &c, 1);
    report(what, n == 1 ? (unsigned char) c : (int) n, err_of(n));
    return 0;
}

static void *drop_user(void *arg)
{
    pid_t pid = getpid();

    (void) arg;
    if (tty_reader_parked(pid, FD_TERMINAL, FD_TERMINAL, 5000))
        report('r', 'd', 0);
    (void) become(OTHER_UID);
    report('u', (int) getuid(), 0);
    return NULL;
}

/* A read parked as root whose process then becomes another user, on the thread
 * the check looks at: the first one reads.
 */
static int dropping_reader(void)
{
    pthread_t th;
    char c = 0;
    ssize_t n;

    if (pthread_create(&th, NULL, drop_user, NULL) != 0)
        return 1;
    n = read(FD_TERMINAL, &c, 1);
    report('D', n == 1 ? (unsigned char) c : (int) n, err_of(n));
    (void) pthread_join(th, NULL);
    return 0;
}

static volatile sig_atomic_t hup_seen, cont_seen;

static void on_hup(int sig)
{
    if (sig == SIGHUP)
        hup_seen = 1;
    else
        cont_seen = 1;
}

/* Session member: in the foreground group, stopped when the hangup comes. */
static int hup_catcher(void)
{
    struct sigaction sa;

    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_hup;
    if (sigaction(SIGHUP, &sa, NULL) != 0 || sigaction(SIGCONT, &sa, NULL) != 0)
        return 1;
    (void) raise(SIGSTOP);
    for (int i = 0; i < 2000 && !(hup_seen && cont_seen); i++)
        sleep_ms(10);
    report('H', hup_seen, 0);
    report('C', cont_seen, 0);
    return 0;
}

/* A new session cannot have the line through what the old one left open. */
static int rebinder(void)
{
    report('B', 0, err_of(tcsetsid(FD_TERMINAL, getpid())));
    return 0;
}

/* Session member: a background process that outlives its session's leader. Each
 * byte on FD_LEFT asks it to try the terminal again.
 */
static int left_over(void)
{
    struct termios t;
    char go, c;
    ssize_t n;

    (void) signal(SIGTTOU, SIG_IGN);
    report('r', 'l', 0);
    while (read(FD_LEFT, &go, 1) == 1 && go != 'q') {
        report('p', 0, err_of(tcsetpgrp(FD_TERMINAL, getpgrp())));
        n = read(FD_TERMINAL, &c, 1);
        report('o', (int) n, err_of(n));
        if (tcgetattr(FD_TERMINAL, &t) != 0)
            t.c_lflag = 0;
        report('a', 0, err_of(tcsetattr(FD_TERMINAL, TCSANOW, &t)));
        report('f', 0, err_of(tcflush(FD_TERMINAL, TCIFLUSH)));
        report('y', read_ready(FD_TERMINAL), 0);
        if (go == 'b') {
            pid_t pid =
                spawn_role("--tty-rebind", NULL, FD_TERMINAL,
                           (int[]) {FD_REPORT, FD_LEADER, FD_LEFT},
                           POSIX_SPAWN_SETSID);
            if (pid < 0 || waitpid(pid, NULL, 0) != pid)
                report('B', -1, errno);
        }
        report('d', go, 0);
    }
    return 0;
}

/* A pipe whose descriptors are clear of the numbers the fixture hands down, and
 * which no child gets unless it is handed one.
 */
static int high_pipe(int *fds)
{
    int low[2];

    if (pipe(low) != 0)
        return -1;
    for (int i = 0; i < 2; i++) {
        fds[i] = fcntl(low[i], F_DUPFD_CLOEXEC, 20);
        close(low[i]);
    }
    return fds[0] < 0 || fds[1] < 0 ? -1 : 0;
}

/* The session leader of the fixture, as login is: it opens the terminal, takes
 * the identity of uid, takes the terminal, starts its jobs and waits to be told
 * to log out.
 */
static int leader(const char *dev, uid_t uid, int jobs)
{
    int pipes[3] = {FD_REPORT, FD_LEADER, FD_LEFT};
    struct termios raw;
    char go;
    pid_t stranger_pid = -1;
    int gate[2];
    int fd = open(dev, O_RDWR | O_NOCTTY);

    if (fd < 0 || (fd != FD_TERMINAL && dup2(fd, FD_TERMINAL) < 0)) {
        report('!', 1, errno);
        return 1;
    }
    if (fd != FD_TERMINAL)
        close(fd);
    if (tcgetattr(FD_TERMINAL, &raw) != 0) {
        report('!', 2, errno);
        return 1;
    }
    ioserv_tty_cooked(&raw);
    raw.c_lflag &= ~(tcflag_t) (ICANON | ECHO);
    if (tcsetattr(FD_TERMINAL, TCSANOW, &raw) != 0) {
        report('!', 3, errno);
        return 1;
    }
    if (jobs & 8) {
        /* Spawned while still root, so that it can become a third user. */
        if (high_pipe(gate) != 0 ||
            (stranger_pid = spawn_role(
                 "--tty-ctty-stranger", NULL, -1,
                 (int[]) {FD_REPORT, gate[0], gate[0]}, 0)) < 0) {
            report('!', 8, errno);
            return 1;
        }
    }
    if (become(uid) != 0 || tcsetsid(FD_TERMINAL, getpid()) != 0) {
        report('!', 4, errno);
        return 1;
    }
    if (jobs & 8) {
        int status = 0;

        if (write(gate[1], "g", 1) != 1 ||
            waitpid(stranger_pid, &status, 0) != stranger_pid) {
            report('!', 9, errno);
            return 1;
        }
        report('t', WIFEXITED(status) ? WEXITSTATUS(status) : -1, 0);
    }
    if (jobs & 1 &&
        spawn_role("--tty-parked", "P", FD_TERMINAL, pipes, 0) < 0) {
        report('!', 5, errno);
        return 1;
    }
    if (jobs & 2) {
        pid_t hup = spawn_role("--tty-hup", NULL, FD_TERMINAL, pipes, 0);
        int status = 0;

        if (hup < 0 || waitpid(hup, &status, WUNTRACED) != hup ||
            !WIFSTOPPED(status) ||
            spawn_role("--tty-leftover", NULL, FD_TERMINAL, pipes,
                       POSIX_SPAWN_SETPGROUP) < 0) {
            report('!', 6, errno);
            return 1;
        }
        report('r', 'h', 0);
    }
    if (jobs & 4 &&
        spawn_role("--tty-parked", "Q", FD_TERMINAL, pipes, 0) < 0) {
        report('!', 7, errno);
        return 1;
    }
    report('r', 'L', 0);
    (void) !read(FD_LEADER, &go, 1);
    return 0;
}

/* The findings read so far, by what they are about. */
static struct finding found[128];
static int nfound, taken[128];

/* The next finding about what not yet taken, waiting up to ms for it. */
static int expect(int fd, char what, struct finding *out, int ms)
{
    for (;;) {
        struct pollfd p = {.fd = fd, .events = POLLIN};

        for (int i = 0; i < nfound; i++) {
            if (!taken[i] && found[i].what == what) {
                taken[i] = 1;
                *out = found[i];
                return 1;
            }
            if (!taken[i] && found[i].what == '!') {
                taken[i] = 1;
                printf("  tty-owner fixture step %d failed: %s\n",
                       found[i].value, strerror(found[i].err));
            }
        }
        if (nfound == (int) (sizeof found / sizeof found[0]) || ms <= 0)
            return 0;
        if (poll(&p, 1, 10) == 1 &&
            read(fd, &found[nfound], sizeof found[0]) == sizeof found[0])
            nfound++;
        else
            ms -= 10;
    }
}

static int expect_ready(int fd, int members)
{
    struct finding f;

    while (members--) {
        if (!expect(fd, 'r', &f, 10000))
            return 0;
    }
    return 1;
}

/* Wait until the reader that reported its pid is parked in the driver. */
static void expect_parked(int fd, int terminal, const char *name)
{
    struct finding f;

    check(expect(fd, 'i', &f, 5000) &&
              tty_reader_parked((pid_t) f.err, terminal, FD_TERMINAL, 5000),
          name, "the reader never blocked in its read");
}

static void expect_errno(int fd,
                         char what,
                         int a,
                         int b,
                         const char *name)
{
    struct finding f;
    char why[64];

    if (!expect(fd, what, &f, 5000)) {
        test_fail(name, "no answer");
        return;
    }
    snprintf(why, sizeof why, "value %d errno %d", f.value, f.err);
    check(f.err == a || f.err == b, name, why);
}

static void left_over_checks(int fd, int left, char go, const char *when)
{
    struct finding f;
    char name[96], why[64];

    if (write(left, &go, 1) != 1) {
        test_fail("tty_session ask the left-over process", strerror(errno));
        return;
    }
    snprintf(name, sizeof name, "tty_session %s: tcsetpgrp refused", when);
    expect_errno(fd, 'p', ENOTTY, EPERM, name);
    snprintf(name, sizeof name, "tty_session %s: a read ends at once", when);
    if (expect(fd, 'o', &f, 5000)) {
        snprintf(why, sizeof why, "value %d errno %d", f.value, f.err);
        check(f.err == EIO || f.value == 0, name, why);
    } else {
        test_fail(name, "the read is still waiting");
    }
    snprintf(name, sizeof name, "tty_session %s: tcsetattr refused", when);
    expect_errno(fd, 'a', EIO, EIO, name);
    snprintf(name, sizeof name, "tty_session %s: tcflush refused", when);
    expect_errno(fd, 'f', EIO, EIO, name);
    snprintf(name, sizeof name, "tty_session %s: poll does not wait", when);
    check(expect(fd, 'y', &f, 5000) && f.value == 1, name, NULL);
    if (go == 'b') {
        snprintf(name, sizeof name,
                 "tty_session %s: no session takes the line with it", when);
        expect_errno(fd, 'B', EIO, EIO, name);
    }
    snprintf(name, sizeof name, "tty_session %s: checks done", when);
    check(expect(fd, 'd', &f, 15000), name, NULL);
}

/* The line's owner becomes uid. A wait for a leader can return while its exit
 * is still under way, so the change is waited for.
 */
static void expect_owner(const char *dev, uid_t uid, const char *name)
{
    struct stat st = {0};
    char why[64];
    int rc = -1;

    for (int i = 0; i < 500; i++) {
        rc = stat(dev, &st);
        if (rc == 0 && st.st_uid == uid)
            break;
        sleep_ms(10);
    }

    snprintf(why, sizeof why, "uid %u mode 0%o", (unsigned) st.st_uid,
             (unsigned) st.st_mode & 07777);
    check(rc == 0 && st.st_uid == uid && (st.st_mode & 07777) == 0620, name,
          why);
}

/* Tell the leader to log out and wait for it. */
static void log_out(pid_t pid, int word, const char *name)
{
    if (write(word, "q", 1) != 1)
        test_fail(name, strerror(errno));
    check_exit(pid, name);
}

/* A read parked by root, whose process then drops to another user, gets
 * nothing that is typed afterwards.
 */
static void check_dropping_reader(const char *dev,
                                  const int *rep,
                                  void (*inject)(int))
{
    struct termios t;
    struct finding f;
    char why[64];
    int fd = open(dev, O_RDWR | O_NOCTTY);
    pid_t pid;

    if (fd < 0 || tcgetattr(fd, &t) != 0) {
        test_fail("tty_session dropping reader setup", strerror(errno));
        goto out;
    }
    t.c_lflag &= ~(tcflag_t) (ICANON | ECHO);
    if (tcsetattr(fd, TCSAFLUSH, &t) != 0) {
        test_fail("tty_session dropping reader setup", strerror(errno));
        goto out;
    }
    pid = spawn_role("--tty-dropper", NULL, fd,
                     (int[]) {rep[1], rep[0], rep[0]}, 0);
    if (pid < 0 || !expect(rep[0], 'u', &f, 10000) || f.value != OTHER_UID) {
        test_fail("tty_session dropping reader", "did not change user");
        goto out;
    }
    inject('z');
    if (expect(rep[0], 'D', &f, 20000)) {
        snprintf(why, sizeof why, "value %d errno %d", f.value, f.err);
        check(f.err == EACCES,
              "tty_session a parked reader that changed user gets nothing", why);
    } else {
        test_fail("tty_session a parked reader that changed user gets nothing",
                  "still waiting");
        (void) kill(pid, SIGKILL);
    }
    (void) waitpid(pid, NULL, 0);
    /* The answer may come before the byte: wait for it, and take it, so that it
     * is there for root and for nothing that runs later.
     */
    {
        struct pollfd typed = {.fd = fd, .events = POLLIN};
        char c = 0;

        check(poll(&typed, 1, 20000) == 1 && read(fd, &c, 1) == 1 && c == 'z',
              "tty_session the byte stays for who may read", NULL);
    }
out:
    if (fd >= 0)
        close(fd);
}

/* Two logins of one user on dev, one after the other, with what the first left
 * behind watched across both. inject types a byte on the terminal. The caller's
 * session loses the terminal if it had it.
 */
void test_tty_session(const char *dev, void (*inject)(int))
{
    int rep[2], word[2], word2[2], left[2];
    struct finding f;
    struct termios saved;
    pid_t first, second;
    char why[64];
    int fd, err, other = -1;

    printf("[tty-session %s]\n", dev);
    nfound = 0;
    memset(taken, 0, sizeof taken);
    fd = open(dev, O_RDWR | O_NOCTTY);
    if (fd < 0 || tcgetattr(fd, &saved) != 0) {
        test_fail("tty_session open", strerror(errno));
        return;
    }
    err = revoke(fd);
    check(err == 0, "tty_session root takes the line over", strerror(err));
    close(fd);
    expect_owner(dev, 0, "tty_session a line nobody holds is root's");

    if (high_pipe(rep) != 0 || high_pipe(word) != 0 || high_pipe(word2) != 0 ||
        high_pipe(left) != 0) {
        test_fail("tty_session pipes", strerror(errno));
        return;
    }
    first = spawn_role("--tty-login1", dev, -1,
                       (int[]) {rep[1], word[0], left[0]}, POSIX_SPAWN_SETSID);
    if (first < 0 || !expect_ready(rep[0], 4)) {
        test_fail("tty_session first login", "the fixture did not start");
        goto out;
    }
    if (expect(rep[0], 't', &f, 0)) {
        snprintf(why, sizeof why, "failed check %d", f.value);
        check(f.value == 0,
              "tty_session /dev/tty refuses another user's read open", why);
    } else {
        test_fail("tty_session /dev/tty refuses another user's read open",
                  "no answer");
    }
    other = open(dev, O_WRONLY | O_NOCTTY);
    expect_parked(rep[0], other, "tty_session the reader parks");
    expect_owner(dev, OWNER_UID, "tty_session the line is the login's user's");
    check_exit(spawn_role("--tty-stranger", dev, -1, NULL, 0),
               "tty_session another user cannot read a held line");
    check(!expect(rep[0], 'P', &f, 0), "tty_session the reader is waiting",
          NULL);

    log_out(first, word[1], "tty_session first logout");
    expect_owner(dev, 0, "tty_session the line is root's after logout");
    if (expect(rep[0], 'P', &f, 5000)) {
        snprintf(why, sizeof why, "value %d errno %d", f.value, f.err);
        check(f.err == EIO || f.value == 0,
              "tty_session logout ends the parked read", why);
    } else {
        test_fail("tty_session logout ends the parked read", "still waiting");
    }
    check(expect(rep[0], 'H', &f, 25000) && f.value == 1,
          "tty_session logout hangs up the foreground group", "no SIGHUP");
    check(expect(rep[0], 'C', &f, 5000) && f.value == 1,
          "tty_session logout continues the foreground group", "no SIGCONT");
    left_over_checks(rep[0], left[1], 'b', "after logout");

    second = spawn_role("--tty-login2", dev, -1,
                        (int[]) {rep[1], word2[0], left[0]},
                        POSIX_SPAWN_SETSID);
    if (second < 0 || !expect_ready(rep[0], 2)) {
        test_fail("tty_session second login of the user", "did not start");
        goto out;
    }
    expect_parked(rep[0], other, "tty_session the new reader parks");
    inject('n');
    if (expect(rep[0], 'Q', &f, 20000)) {
        snprintf(why, sizeof why, "value %d errno %d", f.value, f.err);
        check(f.value == 'n', "tty_session the new login's reader gets the byte",
              why);
    } else {
        test_fail("tty_session the new login's reader gets the byte",
                  "no byte");
    }
    left_over_checks(rep[0], left[1], 'c', "during the next login");
    log_out(second, word2[1], "tty_session second logout");
    expect_owner(dev, 0, "tty_session the line is root's after both");
    check_dropping_reader(dev, rep, inject);
out:
    (void) !write(left[1], "q", 1);
    for (int i = 0; i < 2; i++) {
        close(rep[i]);
        close(word[i]);
        close(word2[i]);
        close(left[i]);
    }
    if (other >= 0)
        close(other);
    fd = open(dev, O_RDWR | O_NOCTTY);
    if (fd >= 0) {
        (void) tcflush(fd, TCIFLUSH);
        (void) tcsetattr(fd, TCSANOW, &saved);
        close(fd);
    }
}

/* From a shell of a login: start a login in a session of its own while the line
 * is this session's. It cannot take the line, so it must end there. The harness
 * types the password.
 */
static int held_login(void)
{
    char *argv[] = {"login", "root", NULL};
    posix_spawnattr_t attr;
    int status = 0, err;
    pid_t pid;

    if (posix_spawnattr_init(&attr) != 0 ||
        posix_spawnattr_setflags(&attr, POSIX_SPAWN_SETSID) != 0)
        return 2;
    err = posix_spawn(&pid, "/bin/login", NULL, &attr, argv, NULL);
    if (err || waitpid(pid, &status, 0) != pid)
        return 2;
    printf("tty-held-login: status %d\n",
           WIFEXITED(status) ? WEXITSTATUS(status) : -1);
    return 0;
}

/* From a shell of a login on the console, left in the background: wait for the
 * logout, then try the console again. Its verdict is written there, which
 * anybody may.
 */
static int console_left_over(void)
{
    pid_t sid = getsid(0);
    int fd = open(CONSOLE_DEV, O_RDWR | O_NOCTTY);
    int pgrp_err, read_err;
    ssize_t n;
    char c;

    (void) signal(SIGTTOU, SIG_IGN);
    if (fd < 0 || setpgid(0, 0) != 0) {
        printf("tty-left-over: setup failed: %s\n", strerror(errno));
        return 1;
    }
    puts("tty-left-over: waiting");
    fflush(stdout);
    while (getsid(sid) == sid)
        sleep_ms(50);
    sleep_ms(500);
    pgrp_err = err_of(tcsetpgrp(fd, getpgrp()));
    n = read(fd, &c, 1);
    read_err = err_of(n);
    printf("tty-left-over: %s (tcsetpgrp errno %d, read %d errno %d)\n",
           (pgrp_err == ENOTTY || pgrp_err == EPERM) &&
                   (n == 0 || read_err == EIO)
               ? "PASS"
               : "FAIL",
           pgrp_err, (int) n, read_err);
    return 0;
}

/* The helpers this file runs this binary for: argv[1] is the role. Returns -1
 * for an argument that is none of them.
 */
int tty_owner_role(int argc, char **argv)
{
    const char *role = argc > 1 ? argv[1] : "";
    const char *arg = argc > 2 ? argv[2] : "";

    if (!strcmp(role, "--tty-stranger"))
        return stranger(arg, OTHER_UID);
    if (!strcmp(role, "--tty-nonholder"))
        return stranger(arg, OWNER_UID);
    if (!strcmp(role, "--tty-inheritor"))
        return inheritor();
    if (!strcmp(role, "--tty-parked"))
        return parked_reader(arg[0]);
    if (!strcmp(role, "--tty-ctty-stranger"))
        return ctty_stranger();
    if (!strcmp(role, "--tty-dropper"))
        return dropping_reader();
    if (!strcmp(role, "--tty-hup"))
        return hup_catcher();
    if (!strcmp(role, "--tty-leftover"))
        return left_over();
    if (!strcmp(role, "--tty-rebind"))
        return rebinder();
    if (!strcmp(role, "--tty-login1"))
        return leader(arg, OWNER_UID, 1 | 2 | 8);
    if (!strcmp(role, "--tty-login2"))
        return leader(arg, OWNER_UID, 4);
    if (!strcmp(role, "--tty-held-login"))
        return held_login();
    if (!strcmp(role, "--tty-console-left-over"))
        return console_left_over();
    return -1;
}
