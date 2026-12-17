/*
 * toolbox getty - login banner/name reader applet.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "toolbox.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioserv-tty.h>
#include <sys/procmsg.h>
#include <sys/rtmux-core.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

#define GETTY_LOGIN_PATH "/bin/login"
#define GETTY_NAME_MAX 32

/* A line lost within this many seconds of being taken was lost rapidly: getty
 * then waits twice as long as the last time before it takes it again.
 */
#define GETTY_HELD_S 60
#define GETTY_BACKOFF_MAX_S 32

static void getty_banner(void)
{
    fputs("RTMux\n\n", stdout);
    fflush(stdout);
}

/* getty_read_name: somebody took the line, which getty has to take again. */
#define GETTY_RETAKE (-2)
/* getty_read_name: the line was longer than any name. */
#define GETTY_TOO_LONG (-3)

/* The length of the name read into buf; -1 when somebody else is reading the
 * line, GETTY_RETAKE or GETTY_TOO_LONG.
 */
static int getty_read_name(char *buf, size_t bufsz)
{
    size_t len;
    int too_long;

    int reported = 0;
    for (;;) {
        memset(buf, 0, bufsz); /* see toolbox_drop_line_tail */
        if (fgets(buf, (int) bufsz, stdin))
            break;
        int err = errno;
        int eof = feof(stdin);
        clearerr(stdin);
        if (!eof && err == EINTR)
            continue;
        if (!eof && err == EIO)
            return GETTY_RETAKE;
        if (!reported || (!eof && err == EBUSY)) {
            fprintf(stderr, "getty: %s\n", eof ? "end of file" : strerror(err));
            reported = 1;
        }
        if (!eof && err == EBUSY)
            return -1;
        struct timespec delay = {.tv_sec = 1};
        while (nanosleep(&delay, &delay) < 0 && errno == EINTR)
            continue;
    }

    /* The rest of a line too long for buf is no next name. */
    too_long = toolbox_drop_line_tail(stdin, buf, bufsz);

    /* A read that fails part of the way still hands over what came first: that
     * is no name.
     */
    if (ferror(stdin)) {
        int err = errno;

        clearerr(stdin);
        return err == EIO ? GETTY_RETAKE : 0;
    }
    if (too_long)
        return GETTY_TOO_LONG;
    len = strlen(buf);
    while (len > 0 && (buf[len - 1] == '\n' || buf[len - 1] == '\r'))
        buf[--len] = '\0';
    return (int) len;
}

static int getty_name_is_valid(const char *name)
{
    if (name[0] == '\0' || name[0] == '-')
        return 0;
    for (const char *p = name; *p != '\0'; p++) {
        if (!isalnum((unsigned char) *p) && *p != '_' && *p != '.' && *p != '-')
            return 0;
    }
    return 1;
}

/* The terminal getty serves: its pathname, which each login gets a new open of,
 * and which of standard input, output and error are that terminal.
 */
struct getty_line {
    const char *path; /* NULL: standard input is not a terminal */
    unsigned fds;     /* bit n: descriptor n is the terminal */
};

static void getty_open_line(const char *path, struct getty_line *line)
{
    struct stat in, other;
    int fd;

    line->path = path;
    line->fds = 1u << STDIN_FILENO | 1u << STDOUT_FILENO | 1u << STDERR_FILENO;
    if (path) {
        /* A session of getty's own, which never takes a controlling terminal:
         * the line is each login's. Nothing is redirected to it before it has
         * been taken, so what keeps it from being taken can still be said.
         */
        setsid();
        return;
    }

    line->path = ttyname(STDIN_FILENO);
    if (!line->path || fstat(STDIN_FILENO, &in) != 0) {
        line->path = NULL;
        return;
    }
    for (fd = STDOUT_FILENO; fd <= STDERR_FILENO; fd++) {
        if (fstat(fd, &other) != 0 || !S_ISCHR(other.st_mode) ||
            other.st_rdev != in.st_rdev)
            line->fds &= ~(1u << fd);
    }
}

/* Take the line at path from whichever session holds it, if one does: the one
 * that started getty, or what an earlier login left. Whatever was open on it
 * before can then no longer read it. Only roottask can, and only root may ask.
 * It is named by a new open each time it is asked: getty's own descriptors may
 * be dead, by an earlier taking of the line or with the server that served
 * them, and a binding that ends while getty waits leaves the last one dead too.
 */
static int getty_revoke(const char *path)
{
    static const struct timespec nap = {.tv_nsec = 10000000};
    proc_session_t msg = {0};
    int err = 0;

    msg.i.type = _PROC_SESSION;
    msg.i.event = _PROC_SESSION_TTY_REVOKE;
    for (int tries = 0;; tries++) {
        /* ipc-send: utils ->
         * roottask-fsio,roottask-core,romfs,lkl-fsd,lkl-netd,dev-nvme,dev-serial,pipe,logger-ring
         */
        int fd = open(path, O_RDWR | O_NOCTTY);

        if (fd < 0) {
            err = errno;
        } else {
            msg.i.id = fd;
            /* ipc-send: utils -> roottask-core */
            err = msg_sendnc(ROOTTASK_COID, &msg.i, sizeof msg.i, 0, 0) == 0
                      ? 0
                      : errno;
            (void) close(fd);
        }

        /* A binding is changing, one ended after the open, or there is no
         * worker to spare.
         */
        if ((err != EBUSY && err != EAGAIN && err != EIO) || tries == 500)
            break;
        (void) nanosleep(&nap, NULL);
    }
    errno = err;
    return err ? -1 : 0;
}

/* The cause last reported for a line that could not be had; 0 once it has been.
 */
static int getty_last_failure;

/* Say why the line could not be had, keeping errno: -1. */
static int getty_failed(const char *what)
{
    int err = errno;

    /* Once for each cause: getty tries again every second. */
    if (err != getty_last_failure)
        fprintf(stderr, "getty: %s: %s\n", what, strerror(err));
    getty_last_failure = err;
    errno = err;
    return -1;
}

/* A clean line for the next login: no session holds it, getty's descriptors are
 * new ones (those from before the last login ended can no longer read it), the
 * settings are cooked ones whatever was left, and nothing typed ahead stays.
 */
static int getty_take_line(const struct getty_line *line)
{
    struct termios cooked;
    int fd;

    if (!line->path)
        return 0;
    if (getty_revoke(line->path) != 0)
        return getty_failed("cannot take the line");

    /* ipc-send: utils ->
     * roottask-fsio,roottask-core,romfs,lkl-fsd,lkl-netd,dev-nvme,dev-serial,pipe,logger-ring
     */
    fd = open(line->path, O_RDWR | O_NOCTTY);
    if (fd < 0)
        return getty_failed(line->path);
    for (int i = STDIN_FILENO; i <= STDERR_FILENO; i++) {
        if (line->fds & 1u << i && fd != i)
            dup2(fd, i);
    }
    if (fd > STDERR_FILENO)
        close(fd);
    clearerr(stdin);

    ioserv_tty_cooked(&cooked);
    if (tcsetattr(STDIN_FILENO, TCSANOW, &cooked) != 0 ||
        tcflush(STDIN_FILENO, TCIFLUSH) != 0)
        return getty_failed("cannot reset the line");
    getty_last_failure = 0;
    return 0;
}

/* getty -r: make path as clean for whoever opens it next as for a login, taking
 * it from whatever session still holds it, as a login can once the getty that
 * started it is gone.
 */
static int getty_release(const char *path)
{
    struct getty_line line = {.path = path, .fds = 1u << STDIN_FILENO};

    /* ipc-send: utils ->
     * roottask-fsio,roottask-core,romfs,lkl-fsd,lkl-netd,dev-nvme,dev-serial,pipe,logger-ring
     */
    int fd = open(path, O_RDWR | O_NOCTTY);

    if (fd < 0 || dup2(fd, STDIN_FILENO) < 0) {
        perror(path);
        return 1;
    }
    if (!isatty(STDIN_FILENO)) {
        fprintf(stderr, "getty: %s: not a terminal\n", path);
        return 1;
    }
    return getty_take_line(&line) == 0 ? 0 : 1;
}

/* The seconds to wait before taking a lost line again. *taken is when it was
 * taken and last the wait before this one, 0 where there was none. A line held
 * for GETTY_HELD_S or more starts the wait again at 1; otherwise it doubles, up
 * to GETTY_BACKOFF_MAX_S. Two gettys on one line take it from each other for
 * ever: waiting longer each time leaves the line to one of them, and its user,
 * for a while.
 */
static unsigned getty_backoff(const struct timespec *taken, unsigned last)
{
    struct timespec now;

    if (!last || clock_gettime(CLOCK_MONOTONIC, &now) != 0 ||
        now.tv_sec - taken->tv_sec - (now.tv_nsec < taken->tv_nsec) >=
            GETTY_HELD_S)
        return 1;
    return last < GETTY_BACKOFF_MAX_S / 2 ? 2 * last : GETTY_BACKOFF_MAX_S;
}

/* login in a session of its own, which takes the line once it knows its user.
 */
static int getty_spawn_login(char *name, pid_t *pid)
{
    char *argv[] = {(char *) "login", name, NULL};
    posix_spawnattr_t attr;
    int err;

    if ((err = posix_spawnattr_init(&attr)) != 0)
        return err;
    err = posix_spawnattr_setflags(&attr, POSIX_SPAWN_SETSID);
    if (!err)
        err = posix_spawn(pid, GETTY_LOGIN_PATH, NULL, &attr, argv, NULL);
    (void) posix_spawnattr_destroy(&attr);
    return err;
}

int toolbox_getty_main(int argc, char **argv)
{
    struct getty_line line;
    struct timespec taken = {0};
    unsigned backoff = 0;
    char name[GETTY_NAME_MAX + 1];
    pid_t pid;
    int status, err;

    if (argc == 3 && !strcmp(argv[1], "-r"))
        return getty_release(argv[2]);
    if (argc > 2) {
        fprintf(stderr, "usage: getty [TTY | -r TTY]\n");
        return 1;
    }
    getty_open_line(argc == 2 ? argv[1] : NULL, &line);

    /* ^C and ^\ typed at the prompt must not end getty, should the line still
     * signal its group.
     */
    (void) signal(SIGINT, SIG_IGN);
    (void) signal(SIGQUIT, SIG_IGN);
    (void) signal(SIGTTOU, SIG_IGN);

    /* getty does not end over a line it cannot have for the moment: whoever
     * started it may hand the console to something else.
     */
    for (;;) {
        int n;

        if (getty_take_line(&line) != 0) {
            if (geteuid() != 0)
                return 1; /* only root may take a line */
            sleep(1);
            continue;
        }
        (void) clock_gettime(CLOCK_MONOTONIC, &taken);
        name[0] = '\0';
        getty_banner();

        for (;;) {
            fputs("login: ", stdout);
            fflush(stdout);
            n = getty_read_name(name, sizeof(name));
            if (n == -1)
                return 1;
            if (n == GETTY_RETAKE)
                break;
            if (n == 0)
                continue;
            if (n == GETTY_TOO_LONG || !getty_name_is_valid(name)) {
                fputs("invalid login name\n", stdout);
                continue;
            }
            break;
        }
        if (n == GETTY_RETAKE) {
            backoff = getty_backoff(&taken, backoff);
            sleep(backoff);
            continue;
        }
        /* The line is in use: losing it to this login is no contest. */
        backoff = 0;

        if ((err = getty_spawn_login(name, &pid)) != 0) {
            fprintf(stderr, "%s: %s\n", GETTY_LOGIN_PATH, strerror(err));
            sleep(1);
            continue;
        }
        if (waitpid(pid, &status, 0) < 0) {
            perror("waitpid");
            sleep(1);
        }
    }
}
