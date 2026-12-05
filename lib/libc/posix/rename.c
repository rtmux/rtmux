/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * Rename within one filesystem server. A server only sees names relative to its
 * mount, so the old name is resolved first: a rename connect without extra data
 * returns the server that holds it and the name relative to that server. The
 * rename connect for the new name then goes to that server alone, carrying the
 * relative old name; a new name that resolves anywhere else is EXDEV. Neither
 * name falls back to a server covered by another mount.
 */

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <sys/iomsg.h>
#include <sys/stat.h>
#include <unistd.h>

#include <posix.h>
#include "connect.h"

static bool ends_in_dot(const char *path)
{
    size_t end = strlen(path), start;

    while (end > 0 && path[end - 1] == '/')
        end--;
    for (start = end; start > 0 && path[start - 1] != '/'; start--)
        ;
    return (end - start == 1 && path[start] == '.') ||
           (end - start == 2 && path[start] == '.' && path[start + 1] == '.');
}

/* Find the server holding path, without following a final symbolic link, and
 * the path relative to that server's mount.
 */
static int rename_source(const char *path,
                         struct _io_connect_entry *entry,
                         char *rel,
                         size_t relsz)
{
    struct _connect_ctrl ctrl;
    struct _io_connect msg;
    int fd;

    memset(&ctrl, 0, sizeof ctrl);
    ctrl.base = RTMUX_SIDE_CHANNEL;
    ctrl.send = msg_sendvnc;
    ctrl.msg = &msg;
    ctrl.entry = entry;
    ctrl.flags = FLAG_SET_ENTRY | FLAG_NO_PREFIX | FLAG_NO_COVERED;
    ctrl.path = rel;
    ctrl.pathsize = (int) relsz;
    rel[0] = '\0';

    memset(&msg, 0, sizeof msg);
    msg.subtype = _IO_CONNECT_RENAME;
    msg.mode = S_IFLNK;
    msg.ioflag = O_NOCTTY;

    if ((fd = _connect_ctrl(&ctrl, path, 0, NULL)) == -1)
        return -1;
    __connect_detach((uint64_t) fd);

    if (ctrl.pathsize == 0) {
        errno = ENAMETOOLONG;
        return -1;
    }
    if (!strcmp(rel, "/")) {
        errno = EBUSY; /* a mount point */
        return -1;
    }
    return 0;
}

/* The rename connect for the new name, sent to the old name's server only. */
static int rename_target(const char *path,
                         struct _io_connect_entry *entry,
                         const char *rel)
{
    struct _connect_ctrl ctrl;
    struct _io_connect msg;
    int fd;

    memset(&ctrl, 0, sizeof ctrl);
    ctrl.base = RTMUX_SIDE_CHANNEL;
    ctrl.send = msg_sendvnc;
    ctrl.msg = &msg;
    ctrl.entry = entry;
    ctrl.flags = FLAG_TEST_ENTRY | FLAG_NO_COVERED;
    ctrl.extra = rel;

    memset(&msg, 0, sizeof msg);
    msg.subtype = _IO_CONNECT_RENAME;
    msg.mode = S_IFLNK;
    msg.ioflag = O_NOCTTY;
    msg.extra_len = (uint16_t) (strlen(rel) + 1);

    if ((fd = _connect_ctrl(&ctrl, path, 0, NULL)) == -1) {
        /* The new name resolves to another server than the old one. */
        if (errno == ENXIO)
            errno = EXDEV;
        return -1;
    }
    __connect_detach((uint64_t) fd);
    return ctrl.status;
}

int rename(const char *old, const char *new)
{
    struct _io_connect_entry entry;
    char rel[PATH_MAX + 1];

    if (!old || !new) {
        errno = EFAULT;
        return -1;
    }
    if (!*old || !*new) {
        errno = ENOENT;
        return -1;
    }
    if (ends_in_dot(old) || ends_in_dot(new)) {
        errno = EINVAL;
        return -1;
    }
    if (rename_source(old, &entry, rel, sizeof rel) != 0)
        return -1;
    return rename_target(new, &entry, rel);
}

int renameat(int olddirfd, const char *old, int newdirfd, const char *new)
{
    char oldbuf[PATH_MAX + 1], newbuf[PATH_MAX + 1];

    if (!old || !new) {
        errno = EFAULT;
        return -1;
    }
    if (olddirfd != AT_FDCWD && old[0] != '/') {
        if (!*old) {
            errno = ENOENT;
            return -1;
        }
        if (__atfd_abspath(olddirfd, old, oldbuf, sizeof oldbuf) != 0)
            return -1;
        old = oldbuf;
    }
    if (newdirfd != AT_FDCWD && new[0] != '/') {
        if (!*new) {
            errno = ENOENT;
            return -1;
        }
        if (__atfd_abspath(newdirfd, new, newbuf, sizeof newbuf) != 0)
            return -1;
        new = newbuf;
    }
    return rename(old, new);
}
