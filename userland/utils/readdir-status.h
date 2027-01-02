/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef _RTMUX_READDIR_STATUS_H
#define _RTMUX_READDIR_STATUS_H

#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <string.h>

/* The next entry of dp in *de: 1 with an entry, 0 at the end of the directory,
 * and -1 when readdir failed, after printing "who: path: error" while errno
 * still says why. readdir returns NULL both at the end and on a failure, and
 * leaves errno alone at the end, so errno is cleared first.
 */
static inline int readdir_status(DIR *dp,
                                 struct dirent **de,
                                 const char *who,
                                 const char *path)
{
    errno = 0;
    *de = readdir(dp);
    if (*de)
        return 1;
    if (errno == 0)
        return 0;
    fprintf(stderr, "%s: %s: %s\n", who, path, strerror(errno));
    return -1;
}

#endif
