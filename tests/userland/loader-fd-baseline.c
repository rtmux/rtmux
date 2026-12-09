/* SPDX-License-Identifier: Apache-2.0 */

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/rtmux-core.h>
#include <sys/wait.h>
#include <unistd.h>

#include "test.h"

extern char **environ;

enum {
    PROBE_EMPTY = 61,
    PROBE_PRESENT = 62,
    PROBE_ERROR = 63,
};

/* Dispatched at the start of main, before test code opens any descriptors.
 * Checking at first scan does not prove startup never closed a descriptor.
 */
int loader_fd_baseline_probe(const char *which)
{
    struct _server_info info;
    int coid;

    if (which[0] == '-' && which[1] == '\0') {
        int reported;

        errno = 0;
        coid = connect_server_info(0, 0, &info);
        if (coid == -1 && errno != EINVAL)
            return PROBE_ERROR;
        reported = coid != -1 && !((unsigned) coid & RTMUX_SIDE_CHANNEL);

        /* The vector count is at most UINT16_MAX - 1. Check those slots and
         * the next index too, so the fixture has no off-by-one gap.
         */
        for (int fd = 0; fd < (int) UINT16_MAX; fd++) {
            errno = 0;
            if (fcntl(fd, F_GETFD) != -1)
                return reported && fd == coid ? PROBE_PRESENT : PROBE_ERROR;
            if (errno != EBADF)
                return PROBE_ERROR;
        }
        return reported ? PROBE_ERROR : PROBE_EMPTY;
    }

    char *end;
    long fd = strtol(which, &end, 10);

    if (*which == '\0' || *end != '\0' || fd < 0 || fd >= RTMUX_SIDE_CHANNEL)
        return PROBE_ERROR;
    coid = connect_server_info(0, (uint64_t) fd, &info);
    if (coid == (int) fd)
        return PROBE_PRESENT;
    return coid == -1 && errno != EINVAL ? PROBE_ERROR : PROBE_EMPTY;
}

static int run_probe(const char *which, int expected)
{
    char *argv[] = {"syscall_testing", "--loader-fd-baseline-probe", (char *) which, NULL};
    pid_t child;
    int status, rc;

    rc = posix_spawn(&child, "/bin/syscall_testing", NULL, NULL, argv, environ);
    if (rc != EOK)
        return rc;
    if (!test_waitpid_ms(child, &status, 10000)) {
        (void) kill(child, SIGKILL);
        (void) test_waitpid_ms(child, &status, 5000);
        return ETIMEDOUT;
    }
    return WIFEXITED(status) && WEXITSTATUS(status) == expected ? EOK : EPROTO;
}

static int set_cloexec_on_ordinary_fds(void)
{
    struct _server_info info;
    unsigned base = 0;
    int coid, flags;

    for (;;) {
        errno = 0;
        coid = connect_server_info(0, base, &info);
        if (coid == -1)
            return errno == EINVAL ? EOK : EIO;
        if ((unsigned) coid & RTMUX_SIDE_CHANNEL)
            return EOK;
        if ((unsigned) coid < base || (flags = fcntl(coid, F_GETFD)) == -1 ||
            fcntl(coid, F_SETFD, flags | FD_CLOEXEC) == -1 ||
            (flags = fcntl(coid, F_GETFD)) == -1 || (flags & FD_CLOEXEC) == 0)
            return EIO;
        base = (unsigned) coid + 1;
    }
}

/* Run as a dedicated, single-threaded process; do not alter a suite's fds. */
int loader_fd_baseline(void)
{
    static const char *const keys[] = {"loader.fds", "loader.fd_calls"};
    struct _server_info info;
    long before[2], after[2];
    int control = -1, flags, rc = EIO;
    const char *stage = "initial descriptor sweep";
    char target[16];

    /* With all other ordinary fds CLOEXEC, this known non-global descriptor
     * must be the one counted by the control spawn.
     */
    if (set_cloexec_on_ordinary_fds() != EOK)
        goto out;
    stage = "positive control setup";
    control = open("/sys/kstats", O_RDONLY);
    if (control == -1 || connect_server_info(0, (uint64_t) control, &info) != control ||
        ((unsigned) info.chid & RTMUX_GLOBAL_CHANNEL) ||
        (flags = fcntl(control, F_GETFD)) == -1 ||
        fcntl(control, F_SETFD, flags & ~FD_CLOEXEC) == -1 ||
        kstats_sample(-1, keys, before, 2) != 0)
        goto out;
    (void) snprintf(target, sizeof target, "%d", control);
    stage = "positive control counters";
    if (run_probe(target, PROBE_PRESENT) != EOK ||
        kstats_sample(-1, keys, after, 2) != 0 || after[0] < before[0] ||
        after[1] < before[1] || after[0] - before[0] != 1 ||
        after[1] - before[1] != 4)
        goto out;
    printf("loader_fd_control: fds=%ld counted_calls=%ld\n", after[0] - before[0],
           after[1] - before[1]);
    stage = "positive enumeration probe";
    if (run_probe("-", PROBE_PRESENT) != EOK)
        goto out;
    stage = "close control descriptor";
    if (close(control) != 0)
        goto out;
    control = -1;

    /* Take the first snapshot before the sweep so even a retained descriptor
     * opened by the snapshot is covered.  No other thread changes this table.
     */
    stage = "zero baseline snapshot and descriptor sweep";
    if (kstats_sample(-1, keys, before, 2) != 0 ||
        set_cloexec_on_ordinary_fds() != EOK)
        goto out;
    stage = "zero descriptor probe and snapshot";
    if (run_probe("-", PROBE_EMPTY) != EOK || kstats_sample(-1, keys, after, 2) != 0)
        goto out;
    printf("loader_zero_fd: fds=%ld counted_calls=%ld\n", after[0] - before[0],
           after[1] - before[1]);
    stage = "zero descriptor counter delta";
    if (after[0] != before[0] || after[1] != before[1])
        goto out;
    rc = EOK;
out:
    if (control != -1)
        (void) close(control);
    if (rc != EOK)
        fprintf(stderr, "loader_zero_fd: failed %s\n", stage);
    return rc == EOK ? EXIT_SUCCESS : EXIT_FAILURE;
}
