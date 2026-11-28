/*
 * dup() — duplicate file descriptor.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <sys/resource.h>
#include <sys/rtmux-core.h>

#include <sys/loader-fd.h>

int dup(int fd)
{
    return fcntl(fd, F_DUPFD, 0);
}

/* Check that an open newfd lies below the soft RLIMIT_NOFILE the kernel
 * enforces on a new descriptor: one above a lowered limit must not be closed
 * when the duplication onto it is bound to fail.
 *
 * Returns 0, or -1 with errno set: EBADF past the limit, the lookup's error
 * when the limit cannot be read.
 */
static int dup2_target_ok(int newfd)
{
    struct rlimit rl;

    if (getrlimit(RLIMIT_NOFILE, &rl) == -1)
        return -1;
    if (rl.rlim_cur != RLIM_INFINITY && (rlim_t) newfd >= rl.rlim_cur) {
        errno = EBADF;
        return -1;
    }
    return 0;
}

int dup2(int oldfd, int newfd)
{
    int fd2;

    /* Validate oldfd exactly as F_DUPFD will — reject -1, side-channel handles,
     * and unknown endpoints — and newfd as a descriptor number, before touching
     * newfd, so a failed dup2 leaves newfd unchanged. (A bare F_GETFD would
     * accept a side-channel oldfd that F_DUPFD later rejects, after newfd had
     * already been closed.) POSIX wants EBADF for an invalid fildes2, where
     * F_DUPFD would say EINVAL, and closing a side-channel newfd would tear
     * down one of the process's own kernel channels.
     */
    if (oldfd == -1 || newfd < 0 ||
        (((unsigned) oldfd | (unsigned) newfd) & RTMUX_SIDE_CHANNEL) ||
        fcntl(oldfd, F_GETFD, 0) == -1) {
        errno = EBADF;
        return -1;
    }
    if (oldfd == newfd)
        return newfd;

    /* Only an open newfd needs the limit read from roottask: closing a free one
     * changes nothing, and the exact duplication refuses a number past the
     * limit with EBADF. The close releases newfd even when it reports an error.
     */
    if (fcntl(newfd, F_GETFD, 0) != -1) {
        if (dup2_target_ok(newfd) == -1)
            return -1;
        (void) close(newfd);
    }

    /* Another thread can take newfd between the close and the duplication.
     * Never hand back a different descriptor as if it were newfd: the exact
     * duplication fails EBUSY for that race, as Linux does.
     */
    if ((fd2 = __dup_fd(oldfd, newfd, 0, 1, 1)) == -1 && errno == EMFILE &&
        fcntl(newfd, F_GETFD, 0) != -1)
        errno = EBUSY; /* the racer took the last free slot, newfd itself */
    return fd2;
}
