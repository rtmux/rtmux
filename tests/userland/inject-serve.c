/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <fcntl.h>
#include <spawn.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/procmsg.h>
#include <sys/wait.h>

#include "inject-serve.h"

/* A persistent "inject serve" helper: inject commands for a test that holds a
 * hart, while no process may be spawned or reaped. On failure k holds no pipe
 * and no helper.
 */
int inject_serve_start(struct inject_serve *k)
{
    return inject_serve_start_on(k, 0);
}

int inject_serve_start_on(struct inject_serve *k, unsigned runmask)
{
    int in[2], out[2];
    posix_spawn_file_actions_t fa;
    char *argv[] = {"inject", "serve", NULL};
    int rc;

    k->pid = -1;
    k->to = k->from = -1;
    if (pipe(in))
        return -2;
    if (pipe(out)) {
        close(in[0]);
        close(in[1]);
        return -2;
    }
    (void) fcntl(in[1], F_SETFD, FD_CLOEXEC);
    (void) fcntl(out[0], F_SETFD, FD_CLOEXEC);
    rc = posix_spawn_file_actions_init(&fa);
    if (!rc) {
        rc = posix_spawn_file_actions_adddup2(&fa, in[0], 0);
        if (!rc)
            rc = posix_spawn_file_actions_adddup2(&fa, out[1], 1);
        if (!rc && !runmask)
            rc = posix_spawn(&k->pid, "/bin/inject", &fa, NULL, argv, NULL);
        posix_spawn_file_actions_destroy(&fa);
    }
    if (!rc && runmask) {
        /* posix_spawn has no attribute for a run mask. */
        struct inheritance inherit = {.flags = SPAWN_EXPLICIT_CPU,
                                      .runmask = runmask};
        int fd_map[] = {in[0], out[1], STDERR_FILENO};

        k->pid = rtmux_spawn("/bin/inject", 3, fd_map, &inherit, argv, NULL);
        rc = k->pid == -1 ? errno : 0;
    }
    close(in[0]);
    close(out[1]);
    if (rc) {
        close(in[1]);
        close(out[0]);
        k->pid = -1;
        return rc;
    }
    k->to = in[1];
    k->from = out[0];
    return 0;
}

/* Send one line to the helper. */
void inject_serve_send(struct inject_serve *k, const char *line)
{
    (void) write(k->to, line, strlen(line));
}

/* Read one reply line from the helper into buf. */
bool inject_serve_line(struct inject_serve *k, char *buf, size_t n)
{
    size_t i = 0;
    char c;

    while (i + 1 < n && read(k->from, &c, 1) == 1) {
        if (c == '\n') {
            buf[i] = '\0';
            return true;
        }
        buf[i++] = c;
    }
    buf[i] = '\0';
    return false;
}

/* Run one inject command line in the helper; its exit status. */
int inject_serve_cmd(struct inject_serve *k, const char *fmt, ...)
{
    char line[160];
    va_list ap;

    va_start(ap, fmt);
    vsnprintf(line, sizeof line - 1, fmt, ap);
    va_end(ap);
    strcat(line, "\n");
    inject_serve_send(k, line);
    /* A command may print lines of its own before its status. */
    while (inject_serve_line(k, line, sizeof line)) {
        char *end;
        long status = strtol(line, &end, 10);

        if (end != line && !*end)
            return (int) status;
    }
    return -1;
}

/* Run cmd, a statistics command that prints key=N and then its status, in the
 * helper; N, or -1 if it could not be read.
 */
int inject_serve_stat(struct inject_serve *k, const char *cmd, const char *key)
{
    char line[64];
    size_t len = strlen(key);
    int n = -1;

    snprintf(line, sizeof line, "%s\n", cmd);
    inject_serve_send(k, line);
    /* A failed read prints only the status line: do not wait for another. */
    if (inject_serve_line(k, line, sizeof line) && !strncmp(line, key, len)) {
        n = atoi(line + len);
        (void) inject_serve_line(k, line, sizeof line); /* the status line */
    }
    return n;
}

void inject_serve_stop(struct inject_serve *k)
{
    close(k->to);
    close(k->from);
    if (k->pid > 0)
        (void) waitpid(k->pid, NULL, 0);
}
