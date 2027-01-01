/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <stdlib.h>
#include <unistd.h>
#include <fcntl.h>
#include <string.h>
#include <sys/iomsg.h>
#include <sys/stat.h>
#include <errno.h>

#include <posix.h>

#ifndef PATH_MAX
#define PATH_MAX 1024
#endif

ssize_t readlink(const char *path, char *buf, size_t bufsize)
{
    struct {
        struct _io_connect_link_reply r;
        char path[PATH_MAX + 1];
    } msg;
    const char *nul;
    size_t room, len;
    int fd;

    if ((fd = _connect(RTMUX_SIDE_CHANNEL, path, S_IFLNK, O_NOCTTY, 0,
                       _IO_CONNECT_READLINK, 0, 0, 0, 0, 0, 0, sizeof msg, &msg,
                       0)) == -1) {
        return -1;
    }
    __connect_detach((uint64_t) fd);

    /* path_len is the service's count of target bytes: some count a terminating
     * NUL and some do not, and zero means it sent a string alone. The target is
     * the bytes before any NUL in that count: readlink() returns their number,
     * and adds a NUL after them only when the buffer has room. The scan stays
     * within the reply buffer whatever the service claims: readlink bounds this
     * count to the reply buffer before it scans, and fails ENAMETOOLONG above
     * it.
     */
    room = msg.r.path_len ? msg.r.path_len : sizeof msg.path;
    if (room > sizeof msg.path) {
        errno = ENAMETOOLONG;
        return -1;
    }
    nul = memchr(msg.path, '\0', room);
    len = nul ? (size_t) (nul - msg.path) : room;
    if (len > PATH_MAX) {
        errno = ENAMETOOLONG;
        return -1;
    }

    if (len > bufsize)
        len = bufsize;
    memcpy(buf, msg.path, len);
    if (len < bufsize)
        buf[len] = '\0';
    return (ssize_t) len;
}

ssize_t readlinkat(int dirfd, const char *path, char *buf, size_t bufsize)
{
    char abuf[PATH_MAX + 1];
    const char *rpath = path;

    if (!path) {
        errno = EFAULT;
        return -1;
    }
    if (dirfd != AT_FDCWD && path[0] != '/') {
        if (__atfd_abspath(dirfd, path, abuf, sizeof abuf) != 0)
            return -1;
        rpath = abuf;
    }
    return readlink(rpath, buf, bufsize);
}
