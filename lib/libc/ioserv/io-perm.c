/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <limits.h>
#include <sys/ioserv.h>
#include <sys/rtmux-core.h>
#include <sys/stat.h>

/* The file access check of POSIX.1-2024 4.5 for the sender of the request in
 * ctp, against a file of this mode (type bits included), owner and group. want
 * is any of S_IROTH, S_IWOTH and S_IXOTH (search on a directory), and
 * IOSERV_PERM_REALIDS to check the real ids instead of the effective ones, as a
 * connect with O_REALIDS asks.
 *
 * Exactly one class of mode bits applies: the owner's if the user matches, else
 * the group's if the group or a supplementary group matches, else the others'.
 * A class that denies is final. The superuser passes every check, except that
 * executing a file that is not a directory needs some execute bit.
 *
 * Return value: EOK, EACCES, or the errno of the client lookup.
 */
int ioserv_check_perm(ioserv_context_t *ctp,
                      mode_t mode,
                      uid_t uid,
                      gid_t gid,
                      unsigned want)
{
    struct _client_info info;
    uid_t euid;
    gid_t egid;
    unsigned shift = 0;
    int status;

    /* The whole supplementary list: the kernel copies no more than asked. */
    status = ioserv_client_info(ctp, &info, NGROUPS_MAX);
    if (status != EOK)
        return status;
    euid = (want & IOSERV_PERM_REALIDS) ? info.cred.ruid : info.cred.euid;
    egid = (want & IOSERV_PERM_REALIDS) ? info.cred.rgid : info.cred.egid;
    want &= S_IRWXO;

    if (euid == 0) {
        if ((want & S_IXOTH) && !S_ISDIR(mode) &&
            !(mode & (S_IXUSR | S_IXGRP | S_IXOTH)))
            return EACCES;
        return EOK;
    }

    if (euid == uid) {
        shift = 6;
    } else if (egid == gid) {
        shift = 3;
    } else {
        for (unsigned i = 0; i < info.cred.ngroups && i < NGROUPS_MAX; i++) {
            if (info.cred.grouplist[i] == gid) {
                shift = 3;
                break;
            }
        }
    }
    return ((mode >> shift) & want) == want ? EOK : EACCES;
}
