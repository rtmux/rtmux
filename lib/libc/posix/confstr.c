/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <unistd.h>
#include <errno.h>
#include <sys/rtmux-core.h>
#include <sys/conf.h>
#include <sys/sysmsg.h>
#include <inttypes.h>
#include <limits.h>
#include <minmax.h>

/* Ask roottask for the value of name: *value is the size of str on entry and
 * the value's full length (NUL included) on return. One reply carries what fits
 * a message, so a longer value is fetched in further requests, each from where
 * the bytes so far end, until str holds min(*value, length) bytes. A value
 * whose length changes between requests is read again from the start, a few
 * times at most; one that never reads whole is reported as no value.
 */
static int _confstr_get(int name, long *value, char *str)
{
    long size = *value, got = 0, total = -1;
    int restarts = 4, changed;
    sys_conf_t msg;
    iov_t iov[2];

    for (;;) {
        msg.i.type = _SYS_CONF;
        msg.i.subtype = _SYS_SUB_GET;
        msg.i.cmd = _CONF_STR;
        msg.i.name = name;
        msg.i.offset = (int32_t) got;
        msg.i.value = size - got;
        SETIOV(iov + 0, &msg.o, sizeof msg.o);
        SETIOV(iov + 1, str ? str + got : NULL, (size_t) (size - got));
        if (msg_sendvnc_r(ROOTTASK_COID, (iov_t *) &msg.i,
                          -(ssize_t) sizeof msg.i, iov, 2)) {
            return -1;
        }
        if (msg.o.match == -1)
            return -1;
        changed = got && msg.o.value != total;
        total = msg.o.value;
        if (changed) {
            if (--restarts == 0)
                return -1;
            got = 0;
            continue;
        }
        got += min_long((long) msg.o.chunk, size - got);
        if (got >= size || got >= total)
            break;
        if (!msg.o.chunk || got > INT32_MAX)
            return -1;
    }

    *value = total;
    return msg.o.match;
}

static long _confstr_table[] = {
    [0] = _CONF_LINK_FCN,
    [1] = (intptr_t) _confstr_get,
};

size_t confstr(int name, char *buff, size_t len)
{
    /* The request carries the size as a signed long; clamp rather than wrap. */
    long size = len > LONG_MAX ? LONG_MAX : (long) len;

    /* POSIX: an invalid name is EINVAL (return 0). RTMux's valid _CS_ names are
     * the standard _CS_PATH.._CS_ARCHITECTURE and the vendor-reserved range
     * at/above _CS_VENDOR; _CS_NONE, negatives, and the gap between the two
     * ranges are invalid. A valid but unseeded name still returns 0, with no
     * errno -- so this is what lets confstr distinguish the two. Keep the
     * ranges in sync with the _CS_ constants in <confname.h>.
     */
    if (name <= _CS_NONE || (name > _CS_ARCHITECTURE && name < _CS_VENDOR)) {
        errno = EINVAL;
        return 0;
    }

    if (_conf_get(_confstr_table, name, &size, buff) == -1) {
        size = 0;
    }

    if (buff && len && (size_t) size >= len)
        buff[len - 1] = '\0';
    return (size_t) size;
}
