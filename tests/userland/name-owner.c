/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/* name_owner: a sticky name (name_attach) belongs to the process that attached
 * it. Another unprivileged process may not unlink it (EPERM), its owner may,
 * and when the owner exits without detaching, roottask takes the name away, so
 * the service started again attaches the same name.
 *
 * The owners run as uid 1000 and the intruder as uid 1001, children of this
 * root process: a root caller could unlink any name.
 */

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/dispatch.h>
#include <sys/wait.h>
#include <unistd.h>

#include "test.h"

#define NAME_OWNER "rtmux-name-owner"
#define NAME_OWNER_PATH "/dev/name/local/" NAME_OWNER
#define NAME_OWNER_WAIT_MS 10000

/* syscall_testing --name-owner-child OP NAME. OP hold: attach NAME as uid
 * 1000, write 'r' to stdout, wait for a byte on stdin, then detach it (exit 0
 * iff the detach succeeds). OP leave: attach NAME as uid 1000 and exit without
 * detaching it (exit 0 iff the attach succeeds). OP unlink: as uid 1001, exit
 * 0 iff unlinking NAME fails with EPERM.
 */
int name_owner_child(const char *op, const char *name)
{
    char path[128];
    name_attach_t *att;
    char c = 'r';

    snprintf(path, sizeof path, "/dev/name/local/%s", name);
    if (!strcmp(op, "unlink")) {
        if (setgid(1001) != 0 || setuid(1001) != 0)
            return 2;
        errno = 0;
        return unlink(path) == -1 && errno == EPERM ? 0 : 3;
    }
    if (setgid(1000) != 0 || setuid(1000) != 0)
        return 2;
    if (!(att = name_attach(NULL, name, 0)))
        return 4;
    if (!strcmp(op, "leave"))
        return 0;
    if (write(STDOUT_FILENO, &c, 1) != 1 || read(STDIN_FILENO, &c, 1) < 0)
        return 5;
    return name_detach(att, 0) == 0 ? 0 : 6;
}

/* Spawn the child for OP, with its stdin and stdout on in and out when they
 * are not -1. Returns the pid, or -1.
 */
static pid_t name_owner_spawn(const char *op, int in, int out)
{
    char *argv[] = {"syscall_testing", "--name-owner-child", (char *) op,
                    NAME_OWNER, NULL};
    posix_spawn_file_actions_t fa;
    pid_t pid = -1;
    int rc = posix_spawn_file_actions_init(&fa);

    if (rc != 0)
        return -1;
    if (in != -1)
        rc = posix_spawn_file_actions_adddup2(&fa, in, STDIN_FILENO);
    if (rc == 0 && out != -1)
        rc = posix_spawn_file_actions_adddup2(&fa, out, STDOUT_FILENO);
    if (rc == 0)
        rc = posix_spawn(&pid, "/bin/syscall_testing", &fa, NULL, argv, NULL);
    posix_spawn_file_actions_destroy(&fa);
    return rc == 0 ? pid : -1;
}

/* The child's exit status, or -1 if it did not exit within the bound. */
static int name_owner_reap(pid_t pid)
{
    int status;

    if (pid == -1)
        return -1;
    if (!test_waitpid_ms(pid, &status, NAME_OWNER_WAIT_MS)) {
        (void) test_kill_reap_ms(pid, &status, NAME_OWNER_WAIT_MS);
        return -1;
    }
    return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}

static int name_owner_run(const char *op)
{
    return name_owner_reap(name_owner_spawn(op, -1, -1));
}

void test_name_owner(void)
{
    int to[2] = {-1, -1}, from[2] = {-1, -1};
    char detail[96], c = 0;
    name_attach_t *att;
    pid_t holder;
    int rc;

    if (geteuid() != 0)
        return; /* the children change their uid */
    /* The parent's ends are close-on-exec, or every child keeps the write end
     * of the holder's stdin open, the holder among them, and its read never
     * sees end of file.
     */
    if (pipe(to) != 0 || pipe(from) != 0 ||
        fcntl(to[1], F_SETFD, FD_CLOEXEC) == -1 ||
        fcntl(from[0], F_SETFD, FD_CLOEXEC) == -1) {
        test_fail("name_owner pipes", strerror(errno));
        goto out;
    }
    holder = name_owner_spawn("hold", to[0], from[1]);
    (void) close(to[0]);
    (void) close(from[1]);
    to[0] = from[1] = -1;
    if (holder == -1 || read(from[0], &c, 1) != 1 || c != 'r') {
        test_fail("name_owner holder attach", "no ready byte from the owner");
        (void) close(to[1]);
        to[1] = -1;
        (void) name_owner_reap(holder);
        goto out;
    }

    rc = name_owner_run("unlink");
    snprintf(detail, sizeof detail, "intruder exit %d", rc);
    check(rc == 0, "name_owner another user's unlink of a sticky name is EPERM",
          detail);

    /* The owner's detach is an unlink of the name: it still exists. */
    (void) close(to[1]);
    to[1] = -1;
    rc = name_owner_reap(holder);
    snprintf(detail, sizeof detail, "owner exit %d", rc);
    check(rc == 0, "name_owner the owner detaches its sticky name", detail);

    /* An owner that exits holding the name, then the service started again:
     * its attach succeeds only if the first one's name was reaped.
     */
    rc = name_owner_run("leave");
    snprintf(detail, sizeof detail, "first owner exit %d", rc);
    check(rc == 0, "name_owner an owner attaches and exits", detail);
    rc = name_owner_run("leave");
    snprintf(detail, sizeof detail, "restarted owner exit %d", rc);
    check(rc == 0, "name_owner a restarted owner attaches the same name",
          detail);

    /* The restarted owner's exit reaped the name as well. */
    errno = 0;
    att = name_attach(NULL, NAME_OWNER, 0);
    snprintf(detail, sizeof detail, "errno=%d", att ? 0 : errno);
    check(att != NULL, "name_owner the name is free after its owner exits",
          detail);
    if (att)
        (void) name_detach(att, 0);

out:
    for (int i = 0; i < 2; i++) {
        if (to[i] != -1)
            (void) close(to[i]);
        if (from[i] != -1)
            (void) close(from[i]);
    }
    (void) unlink(NAME_OWNER_PATH);
}
