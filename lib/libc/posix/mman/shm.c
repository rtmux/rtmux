/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ftype.h>
#include <sys/mman.h>
#include <unistd.h>

#include "connect.h"

#define SHM_PREFIX "/dev/shmem"

/* One rule for every shm name: a slash, then one component that is not empty,
 * "." or "..". POSIX leaves a further slash implementation-defined; refusing it
 * keeps every object that shm_open can create removable by shm_unlink.
 */
static int shm_name_ok(const char *path)
{
    if (!path || path[0] != '/' || path[1] == '\0' || strchr(path + 1, '/') ||
        strcmp(path, "/.") == 0 || strcmp(path, "/..") == 0) {
        errno = EINVAL;
        return 0;
    }
    return 1;
}

/* Close-on-exec, as POSIX has it. */
int shm_open(const char *path, int oflag, mode_t mode)
{
    if (!shm_name_ok(path))
        return -1;
    return _connect_object(path, SHM_PREFIX, mode, oflag | O_CLOEXEC,
                           _FTYPE_SHMEM, 0, 0, NULL);
}

int shm_unlink(const char *path)
{
    char *full;

    if (!shm_name_ok(path))
        return -1;
    full = malloc(sizeof(SHM_PREFIX) + strlen(path));
    if (!full) {
        errno = ENOMEM;
        return -1;
    }
    (void) strcpy(full, SHM_PREFIX);
    (void) strcat(full, path);
    {
        int ret = unlink(full);
        free(full);
        return ret;
    }
}
