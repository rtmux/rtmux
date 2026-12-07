/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * How vi writes a file. Kept apart from the editor so that a host test and a
 * guest test can drive it.
 */

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "vi-save.h"

#define VI_SAVE_LINKS 8
#define VI_SAVE_TRIES 100
#define VI_SAVE_CHUNK 1024
#define VI_SAVE_BUSY_TRIES 2000
#define VI_SAVE_BUSY_NS (5 * 1000 * 1000)

/* A server that handles one request at a time refuses another with EAGAIN
 * without acting on it. Whether to ask again, after a pause.
 */
static int busy(unsigned *tries)
{
    struct timespec pause = {.tv_nsec = VI_SAVE_BUSY_NS};

    if (errno != EAGAIN || ++*tries >= VI_SAVE_BUSY_TRIES)
        return 0;
    (void) nanosleep(&pause, NULL);
    errno = EAGAIN;
    return 1;
}

/* Repeat a call for as long as it fails for a busy server. */
#define WHILE_BUSY(failed)                                \
    for (unsigned tries_ = 0; (failed) && busy(&tries_);) \
    continue

static int ask_stat(const char *path, struct stat *st)
{
    int rc;

    WHILE_BUSY((rc = stat(path, st)) != 0);
    return rc;
}

static int remove_file(const char *path)
{
    int rc;

    WHILE_BUSY((rc = unlink(path)) != 0);
    return rc;
}

/* Length of the directory part of path, including its final slash. */
static size_t dir_length(const char *path)
{
    const char *slash = strrchr(path, '/');

    return slash ? (size_t) (slash - path) + 1 : 0;
}

/* The file to replace: renaming over a symbolic link would replace the link, so
 * follow it to what it names.
 */
static int follow_links(const char *path, char *target, size_t size)
{
    char link[PATH_MAX];
    struct stat st;

    if (strlen(path) >= size) {
        errno = ENAMETOOLONG;
        return -1;
    }
    strcpy(target, path);
    for (int i = 0; i < VI_SAVE_LINKS; i++) {
        ssize_t n;
        size_t keep;
        int rc;

        WHILE_BUSY((rc = lstat(target, &st)) != 0);
        if (rc != 0)
            return errno == ENOENT ? 0 : -1;
        if (!S_ISLNK(st.st_mode))
            return 0;
        WHILE_BUSY((n = readlink(target, link, sizeof link)) < 0);
        if (n < 0)
            return -1;
        keep = n > 0 && link[0] == '/' ? 0 : dir_length(target);
        if ((size_t) n >= sizeof link || keep + (size_t) n >= size) {
            errno = ENAMETOOLONG;
            return -1;
        }
        memcpy(target + keep, link, (size_t) n);
        target[keep + (size_t) n] = '\0';
    }
    errno = ELOOP;
    return -1;
}

/* Whether target, the links of path followed here, names what the filesystem
 * holding them finds through path. A server resolves a link stored in its
 * volume within that volume, so one with an absolute target leads somewhere
 * else than the name read back here.
 *
 * Returns 0, 1 when neither finds anything yet, or -1 with errno set.
 */
static int leads_there(const char *path, const char *target)
{
    struct stat through, direct;

    if (strcmp(path, target) == 0)
        return 0;
    if (ask_stat(path, &through) != 0) {
        if (errno != ENOENT)
            return -1;
        if (ask_stat(target, &direct) != 0)
            return errno == ENOENT ? 1 : -1;
    } else {
        if (ask_stat(target, &direct) != 0)
            return -1;
        if (through.st_dev == direct.st_dev && through.st_ino == direct.st_ino)
            return 0;
    }
    errno = EXDEV;
    return -1;
}

/* Create the file at path. With exact set it gets mode as it is: the umask is
 * lifted for the one open, not for a pause between two of them.
 */
static int open_new(const char *path, mode_t mode, int exact)
{
    mode_t mask = 0;
    int fd, err;

    if (exact)
        mask = umask(0);

    /* ipc-send: utils ->
     * roottask-fsio,roottask-core,romfs,lkl-fsd,lkl-netd,dev-nvme,dev-serial,pipe,logger-ring
     */
    fd = open(path, O_WRONLY | O_CREAT | O_EXCL, mode);
    err = errno;
    if (exact)
        (void) umask(mask);
    errno = err;
    return fd;
}

/* Create a new file beside target. With exact set the file gets `mode` as it
 * is, whatever the umask.
 */
static int create_beside(const char *target,
                         mode_t mode,
                         int exact,
                         char *temp,
                         size_t size)
{
    int fd = -1;

    for (unsigned i = 0; i < VI_SAVE_TRIES; i++) {
        int n = snprintf(temp, size, "%.*s.vi-save-%ld-%u",
                         (int) dir_length(target), target, (long) getpid(), i);

        if (n < 0 || (size_t) n >= size) {
            errno = ENAMETOOLONG;
            return -1;
        }
        WHILE_BUSY((fd = open_new(temp, mode, exact)) < 0);
        if (fd >= 0 || errno != EEXIST)
            break;
    }
    return fd;
}

/* Make the rename durable. A filesystem that cannot sync a directory, or one
 * the caller may not open, is left as it is.
 */
static int sync_directory(const char *target)
{
    char dir[PATH_MAX];
    size_t len = dir_length(target);
    int fd, rc, err = 0;

    if (len == 0) {
        strcpy(dir, ".");
    } else {
        memcpy(dir, target, len);
        dir[len] = '\0';
    }

    /* ipc-send: utils ->
     * roottask-fsio,roottask-core,romfs,lkl-fsd,lkl-netd,dev-nvme,dev-serial,pipe,logger-ring
     */
    WHILE_BUSY((fd = open(dir, O_RDONLY)) < 0);
    if (fd < 0)
        return errno == EACCES ? 0 : -1;
    WHILE_BUSY((rc = fsync(fd)) != 0);
    if (rc != 0 && errno != EINVAL && errno != ENOSYS && errno != ENOTSUP)
        err = errno;
    (void) close(fd);
    if (err) {
        errno = err;
        return -1;
    }
    return 0;
}

/* The mode a replacement may have when the file it replaces had mode and the
 * new one has another owner or group. Another group must get nobody access that
 * they did not have: the old group's members now count as others, and the new
 * group's members were among the others or the old group, so both classes keep
 * only what both had. The old owner falls into one of them, so under another
 * owner neither keeps more than the owner had. A set-id bit does not pass to
 * another id.
 */
static mode_t handed_over(mode_t mode, int new_owner, int new_group)
{
    if (new_owner) {
        mode_t owner = (mode >> 6) & S_IRWXO;

        mode &= (mode_t) ~S_ISUID;
        mode &= (mode_t) ~(S_IRWXG | S_IRWXO) | (owner << 3) | owner;
    }
    if (new_group) {
        mode_t both = (mode >> 3) & mode & S_IRWXO;

        mode &= (mode_t) ~(S_ISGID | S_IRWXG | S_IRWXO);
        mode |= (both << 3) | both;
    }
    return mode;
}

/* Create the replacement of the file old describes with the mode it may have.
 * What owner and group a new file gets is the filesystem's choice: expect the
 * caller's, look, and make it once more where that calls for another mode. A
 * first file that cannot be removed fails the save rather than be left behind
 * by one that reports success.
 */
static int create_replacement(const char *target,
                              const struct stat *old,
                              char *temp,
                              size_t size)
{
    mode_t kept = old->st_mode & 07777;
    mode_t mode =
        handed_over(kept, geteuid() != old->st_uid, getegid() != old->st_gid);

    for (int again = 0;; again = 1) {
        struct stat made;
        mode_t allowed;
        int fd, rc, err;

        fd = create_beside(target, mode, 1, temp, size);
        if (fd < 0)
            return -1;
        WHILE_BUSY((rc = fstat(fd, &made)) != 0);
        err = rc == 0 ? EPERM : errno;
        if (rc == 0) {
            allowed = handed_over(kept, made.st_uid != old->st_uid,
                                  made.st_gid != old->st_gid);
            if (mode == allowed)
                return fd;
        }
        (void) close(fd);
        if (remove_file(temp) != 0 && rc == 0)
            return -1;
        if (rc != 0 || again) {
            errno = err;
            return -1;
        }
        mode = allowed;
    }
}

/* Text on its way to the new file. */
struct output {
    int fd;
    size_t len;
    char data[VI_SAVE_CHUNK];
};

static int drain(struct output *out)
{
    for (size_t done = 0; done < out->len;) {
        ssize_t n;

        WHILE_BUSY((n = write(out->fd, out->data + done, out->len - done)) < 0);
        if (n <= 0) {
            if (n == 0)
                errno = ENOSPC;
            return -1;
        }
        done += (size_t) n;
    }
    out->len = 0;
    return 0;
}

static int append(struct output *out, const char *data, size_t len)
{
    while (len > 0) {
        size_t n = sizeof out->data - out->len;

        if (n == 0) {
            if (drain(out) != 0)
                return -1;
            continue;
        }
        if (n > len)
            n = len;
        memcpy(out->data + out->len, data, n);
        out->len += n;
        data += n;
        len -= n;
    }
    return 0;
}

int vi_save_file(const char *path,
                 size_t count,
                 vi_save_line_t line,
                 const void *arg,
                 const char **what)
{
    char target[PATH_MAX], temp[PATH_MAX];
    struct output out = {0};
    struct stat st;
    int exists, dangling, rc, err;

    *what = "open";
    if (follow_links(path, target, sizeof target) != 0)
        return -1;
    *what = "follow link";
    dangling = leads_there(path, target);
    if (dangling < 0)
        return -1;
    *what = "open";
    exists = ask_stat(target, &st) == 0;
    if (!exists && errno != ENOENT)
        return -1;
    if (exists) {
        if (!S_ISREG(st.st_mode)) {
            errno = S_ISDIR(st.st_mode) ? EISDIR : EINVAL;
            return -1;
        }
        /* Replacing a file takes the right to write it, as writing it did. */
        WHILE_BUSY((rc = access(target, W_OK)) != 0);
        if (rc != 0)
            return -1;
        out.fd = create_replacement(target, &st, temp, sizeof temp);
    } else {
        out.fd = create_beside(target, 0666, 0, temp, sizeof temp);
    }
    if (out.fd < 0)
        return -1;

    *what = "write";
    for (size_t i = 0; i < count; i++) {
        const char *data;
        size_t len;

        line(arg, i, &data, &len);
        if (append(&out, data, len) != 0 || append(&out, "\n", 1) != 0)
            goto fail;
    }
    *what = "flush";
    if (drain(&out) != 0)
        goto fail;
    *what = "sync";
    WHILE_BUSY((rc = fsync(out.fd)) != 0);
    if (rc != 0)
        goto fail;
    *what = "close";
    rc = close(out.fd);
    out.fd = -1;
    if (rc != 0)
        goto fail;
    *what = "rename";
    WHILE_BUSY((rc = rename(temp, target)) != 0);
    if (rc != 0)
        goto fail;

    /* Only now that the file exists can a link to nothing be told apart from
     * one that leads elsewhere. Take the file away again if opening is shown
     * not to find it; a check that merely failed leaves it.
     */
    *what = "follow link";
    if (dangling) {
        int leads = leads_there(path, target);

        if (leads != 0) {
            err = leads < 0 ? errno : ENOENT;
            if (err == EXDEV)
                remove_file(target);
            errno = err;
            return -1;
        }
    }
    *what = "directory sync";
    return sync_directory(target);

fail:
    err = errno;
    if (out.fd >= 0)
        (void) close(out.fd);
    remove_file(temp);
    errno = err;
    return -1;
}

int vi_read_chunk(FILE *fp, char *chunk, size_t size)
{
    size_t len = 0;
    int c;

    while (len < size && (c = getc(fp)) != EOF) {
        if (c == '\0') {
            errno = EILSEQ;
            return -1;
        }
        chunk[len++] = (char) c;
        if (c == '\n')
            break;
    }
    return (int) len;
}
