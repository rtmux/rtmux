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

static void getty_banner(void)
{
    fputs("RTMux\n\n", stdout);
    fflush(stdout);
}

static int getty_read_name(char *buf, size_t bufsz)
{
    size_t len;

    int reported = 0;
    while (!fgets(buf, (int) bufsz, stdin)) {
        int err = errno;
        int eof = feof(stdin);
        clearerr(stdin);
        if (!eof && err == EINTR)
            continue;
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

static int getty_open_line(const char *path, struct getty_line *line)
{
    struct stat in, other;
    int fd;

    line->path = path;
    line->fds = 1u << STDIN_FILENO | 1u << STDOUT_FILENO | 1u << STDERR_FILENO;
    if (path) {
        /* A session of getty's own, which never takes a controlling terminal:
         * the line is each login's.
         */
        setsid();

        /* ipc-send: utils ->
         * roottask-fsio,roottask-core,romfs,lkl-fsd,lkl-netd,dev-nvme,dev-serial,pipe,logger-ring
         */
        fd = open(path, O_RDWR | O_NOCTTY);
        if (fd < 0) {
            perror(path);
            return -1;
        }
        if (fd != STDIN_FILENO)
            dup2(fd, STDIN_FILENO);
        if (fd != STDOUT_FILENO)
            dup2(fd, STDOUT_FILENO);
        if (fd != STDERR_FILENO)
            dup2(fd, STDERR_FILENO);
        if (fd > STDERR_FILENO)
            close(fd);
        return 0;
    }

    line->path = ttyname(STDIN_FILENO);
    if (!line->path || fstat(STDIN_FILENO, &in) != 0) {
        line->path = NULL;
        return 0;
    }
    for (fd = STDOUT_FILENO; fd <= STDERR_FILENO; fd++) {
        if (fstat(fd, &other) != 0 || !S_ISCHR(other.st_mode) ||
            other.st_rdev != in.st_rdev)
            line->fds &= ~(1u << fd);
    }
    return 0;
}

/* Take the line from whichever session holds it: the one that started getty, or
 * what an earlier login left. Only roottask can, and only root may ask.
 */
static int getty_revoke(void)
{
    static const struct timespec nap = {.tv_nsec = 10000000};
    proc_session_t msg = {0};

    msg.i.type = _PROC_SESSION;
    msg.i.event = _PROC_SESSION_TTY_REVOKE;
    msg.i.id = STDIN_FILENO;
    for (int tries = 0;; tries++) {
        /* ipc-send: utils -> roottask-core */
        if (msg_sendnc(ROOTTASK_COID, &msg.i, sizeof msg.i, 0, 0) == 0)
            return 0;
        /* A binding is changing, or roottask has no worker to spare. */
        if ((errno != EBUSY && errno != EAGAIN) || tries == 500)
            return -1;
        (void) nanosleep(&nap, NULL);
    }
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
    if (getty_revoke() != 0) {
        perror("getty: cannot take the line");
        return -1;
    }

    /* ipc-send: utils ->
     * roottask-fsio,roottask-core,romfs,lkl-fsd,lkl-netd,dev-nvme,dev-serial,pipe,logger-ring
     */
    fd = open(line->path, O_RDWR | O_NOCTTY);
    if (fd < 0) {
        perror(line->path);
        return -1;
    }
    for (int i = STDIN_FILENO; i <= STDERR_FILENO; i++) {
        if (line->fds & 1u << i && fd != i)
            dup2(fd, i);
    }
    if (fd > STDERR_FILENO)
        close(fd);
    clearerr(stdin);

    ioserv_tty_cooked(&cooked);
    if (tcsetattr(STDIN_FILENO, TCSANOW, &cooked) != 0 ||
        tcflush(STDIN_FILENO, TCIFLUSH) != 0) {
        perror("getty: cannot reset the line");
        return -1;
    }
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
    char name[GETTY_NAME_MAX + 1];
    pid_t pid;
    int status, err;

    if (argc == 3 && !strcmp(argv[1], "-r"))
        return getty_release(argv[2]);
    if (argc > 2) {
        fprintf(stderr, "usage: getty [TTY | -r TTY]\n");
        return 1;
    }
    if (getty_open_line(argc == 2 ? argv[1] : NULL, &line) != 0)
        return 1;

    /* ^C and ^\ typed at the prompt must not end getty, should the line still
     * signal its group.
     */
    (void) signal(SIGINT, SIG_IGN);
    (void) signal(SIGQUIT, SIG_IGN);
    (void) signal(SIGTTOU, SIG_IGN);

    for (;;) {
        if (getty_take_line(&line) != 0)
            return 1;
        name[0] = '\0';
        getty_banner();

        for (;;) {
            int n;

            fputs("login: ", stdout);
            fflush(stdout);
            n = getty_read_name(name, sizeof(name));
            if (n < 0)
                return 1;
            if (n == 0)
                continue;
            if (!getty_name_is_valid(name)) {
                fputs("invalid login name\n", stdout);
                continue;
            }
            break;
        }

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
