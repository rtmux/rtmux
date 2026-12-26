/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * Program paths up to PATH_MAX: an absolute path of about 600 bytes, and a
 * relative one that climbs from a cwd that deep (/usr/share/deep, a fixture of
 * the /usr image) back to /bin/true, so that the loader joins the two to about
 * 660 bytes, run through execv and posix_spawn; a path over PATH_MAX fails
 * ENAMETOOLONG. An empty path names no file: execv and posix_spawn fail ENOENT
 * (posix_spawnp is checked in vfs.c).
 */

#include <errno.h>
#include <limits.h>
#include <spawn.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <sys/wait.h>

#include "test.h"

/* The deep fixture directory of scripts/mkusr.sh. */
#define PM_PART "/d%02d-abcdefghijklmnopqrstuvwxyzabcdefghijklmnopqrstuvw"
#define PM_DEPTH 11

#define PM_LONG 600 /* bytes of the long absolute path, about */

/* "/bin/./././.../true", as long as fits in size bytes (at least 10). */
static void pm_padded_true(char *out, size_t size)
{
    size_t n = 4;

    memcpy(out, "/bin", 4);
    while (n + 2 + sizeof "/true" <= size) {
        memcpy(out + n, "/.", 2);
        n += 2;
    }
    memcpy(out + n, "/true", 6);
}

static void pm_deep_dir(char *out, size_t size)
{
    size_t n = (size_t) snprintf(out, size, "/usr/share/deep");

    for (int i = 1; i <= PM_DEPTH && n < size; i++)
        n += (size_t) snprintf(out + n, size - n, PM_PART, i);
}

/* From the deep directory back up to / and down to bin/true. */
static void pm_up_true(char *out, size_t size)
{
    size_t n = 0;

    for (int i = 0; i < PM_DEPTH + 3 && n + 3 < size; i++)
        n += (size_t) snprintf(out + n, size - n, "../");
    (void) snprintf(out + n, size - n, "bin/true");
}

/* --path-max-exec PATH: execv PATH, which should run /bin/true. Exits as true
 * does, or with the errno of the failed exec.
 */
int path_max_exec_child(const char *path)
{
    char *argv[] = {"true", NULL};

    (void) execv(path, argv);
    return errno;
}

/* Run prog with argv, in the deep directory if deep, and check that it exits
 * with want: 0 when it ran /bin/true, else the errno its exec failed with.
 */
static void pm_case(const char *name, const char *prog, char *const argv[],
                    bool deep, int want)
{
    posix_spawn_file_actions_t fa;
    char dir[PATH_MAX], detail[96];
    int status = 0, rc;
    pid_t pid;

    if (posix_spawn_file_actions_init(&fa) != 0) {
        test_fail(name, "file actions could not be made");
        return;
    }
    if (deep) {
        pm_deep_dir(dir, sizeof dir);
        if (posix_spawn_file_actions_addchdir(&fa, dir) != 0) {
            (void) posix_spawn_file_actions_destroy(&fa);
            test_fail(name, "addchdir failed");
            return;
        }
    }
    rc = posix_spawn(&pid, prog, &fa, NULL, argv, NULL);
    (void) posix_spawn_file_actions_destroy(&fa);
    if (rc != 0) {
        test_fail(name, strerror(rc));
        return;
    }
    if (!test_waitpid_ms(pid, &status, 10000)) {
        (void) test_kill_reap_ms(pid, &status, 5000);
        test_fail(name, "the child did not end");
        return;
    }
    (void) snprintf(detail, sizeof detail, "status 0x%x, want exit %d (%s)",
                    status, want, want ? strerror(want) : "ran");
    check(WIFEXITED(status) && WEXITSTATUS(status) == want, name, detail);
}

/* Through the --path-max-exec child, which execs path. */
static void pm_exec_case(const char *name, const char *path, bool deep,
                         int want)
{
    char *argv[] = {"syscall_testing", "--path-max-exec", (char *) path, NULL};

    pm_case(name, "/bin/syscall_testing", argv, deep, want);
}

void test_exec_path_max(void)
{
    char *argv[] = {"true", NULL};
    char abs[PM_LONG + 1], over[PATH_MAX + 10], up[64], dir[PATH_MAX];
    pid_t pid = (pid_t) -1;

    /* An image made before the fixture was added lacks it. */
    pm_deep_dir(dir, sizeof dir);
    if (access(dir, X_OK) != 0) {
        test_fail("the deep directory fixture is in /usr",
                  "missing: delete build/images/nvme.img to rebuild it");
        return;
    }
    pm_padded_true(abs, sizeof abs);
    pm_padded_true(over, sizeof over);
    pm_up_true(up, sizeof up);

    pm_exec_case("execv of a 600-byte absolute path runs", abs, false, 0);
    pm_exec_case("execv relative from a 600-byte cwd runs", up, true, 0);
    pm_exec_case("execv of a path over PATH_MAX fails ENAMETOOLONG", over,
                 false, ENAMETOOLONG);
    pm_exec_case("execv of an empty path fails ENOENT", "", false, ENOENT);
    pm_case("posix_spawn of a 600-byte absolute path runs", abs, argv, false,
            0);
    pm_case("posix_spawn relative from a 600-byte cwd runs", up, argv, true,
            0);
    check(posix_spawn(&pid, "", NULL, NULL, argv, NULL) == ENOENT &&
              pid == (pid_t) -1,
          "posix_spawn of an empty path fails ENOENT", "expected no child");
}
