/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * readdir-inject: an LD_PRELOAD object that ends one directory stream early,
 * for the readdir failure tests of the toolbox applets. READDIR_INJECT is
 * "MODE:PATH". The stream opendir(PATH) returns gives one entry, then ends:
 *
 *   eio    libc's first entry, then NULL with errno EIO, a failure;
 *   end    an entry named ".", which every walker skips without touching
 *          errno, returned with errno set to EIO as a stale value; then NULL
 *          with errno left alone, a clean end.
 *
 * Each time it ends a stream it appends the mode's name and a newline to the
 * file READDIR_INJECT_MARK names, if set, so a test can tell the end was its.
 * Every other stream and call goes to libc's own opendir and readdir, looked up
 * with dlsym. It is linked with lld, as libc.so is.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <sys/rtmux-ident.h>
#include <dirent.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

RTMUX_IDENT(RTMUX_TYPE_SHLIB, 0, 1);

enum inject_mode { INJECT_EIO, INJECT_END };

static DIR *(*libc_opendir)(const char *);
static struct dirent *(*libc_readdir)(DIR *);
static DIR *target;
static enum inject_mode mode;
static int given;

static int libc_bind(void)
{
    void *libc;

    if (libc_opendir && libc_readdir)
        return 0;
    libc = dlopen("libc.so", RTLD_LAZY);
    if (!libc)
        return -1;
    libc_opendir = (DIR * (*) (const char *) ) dlsym(libc, "opendir");
    libc_readdir = (struct dirent * (*) (DIR *) ) dlsym(libc, "readdir");
    return libc_opendir && libc_readdir ? 0 : -1;
}

/* Whether path is the one READDIR_INJECT names, with *m its mode. */
static int inject_target(const char *path, enum inject_mode *m)
{
    const char *spec = getenv("READDIR_INJECT");
    const char *colon;

    if (!spec || !(colon = strchr(spec, ':')) || strcmp(colon + 1, path))
        return 0;
    if (colon - spec != 3)
        return 0;
    if (!strncmp(spec, "eio", 3))
        *m = INJECT_EIO;
    else if (!strncmp(spec, "end", 3))
        *m = INJECT_END;
    else
        return 0;
    return 1;
}

/* Record an end in READDIR_INJECT_MARK, leaving errno as it was. */
static void inject_mark(void)
{
    const char *path = getenv("READDIR_INJECT_MARK");
    const char *line = mode == INJECT_EIO ? "eio\n" : "end\n";
    int err = errno, fd;

    if (path && (fd = open(path, O_WRONLY | O_CREAT | O_APPEND, 0600)) >= 0) {
        (void) write(fd, line, 4);
        (void) close(fd);
    }
    errno = err;
}

DIR *opendir(const char *path)
{
    enum inject_mode m;
    DIR *dp;

    if (libc_bind()) {
        errno = ENOSYS;
        return NULL;
    }
    dp = libc_opendir(path);
    if (dp && inject_target(path, &m)) {
        target = dp;
        mode = m;
        given = 0;
    } else if (dp == target) {
        target = NULL; /* the old target was closed and its DIR reused */
    }
    return dp;
}

struct dirent *readdir(DIR *dp)
{
    static union {
        struct dirent d;
        char bytes[sizeof(struct dirent) + 8];
    } dot = {.d = {.d_ino = 1, .d_reclen = sizeof dot, .d_namelen = 1}};
    struct dirent *de;

    if (libc_bind()) {
        errno = ENOSYS;
        return NULL;
    }
    if (!dp || dp != target)
        return libc_readdir(dp);
    if (given) {
        inject_mark();
        if (mode == INJECT_EIO)
            errno = EIO;
        return NULL;
    }
    if (mode == INJECT_END) {
        given = 1;
        dot.d.d_name[0] = '.'; /* a flexible array has no initializer */
        errno = EIO;
        return &dot.d;
    }
    de = libc_readdir(dp);
    if (de)
        given = 1;
    return de;
}
