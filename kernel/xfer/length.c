/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <limits.h>
#include <unistd.h>
#include <setjmp.h>
#include <core/globals.h>

/* Total length of a vector, clamped at cap so a short transfer does not read a
 * long vector to its end and one huge entry cannot wrap the int result.
 */
int xferlen_upto(thread_t *thp, iov_t *iov, int parts, size_t cap)
{
    size_t len;
    int status;
    jmp_buf env;

    if (parts < 0) {
        return (int) PARTS_TO_LEN(parts);
    }
#ifndef NDEBUG
    if (thp->as_prp && thp->as_prp != pcpu_array[get_cpunum()].pc_as_prp) {
        crash();
    }
#endif

    SET_XFER_ENV(&env);
    if ((status = xfer_setjmp(*GET_XFER_ENV()))) {
        /* A fault longjmps here with the fault handler still armed. */
        SET_XFER_HANDLER(0);
        return status;
    }

    SET_XFER_HANDLER(&xfer_fault_handlers);

    len = 0;
    while (parts > 0 && len < cap) {
        size_t n = GETIOVLEN(iov);

        len += n < cap - len ? n : cap - len;
        ++iov;
        --parts;
    }

    SET_XFER_HANDLER(0);

    return len > (size_t) INT_MAX ? INT_MAX : (int) len;
}

int xferlen(thread_t *thp, iov_t *iov, int parts)
{
    return xferlen_upto(thp, iov, parts, SIZE_MAX);
}
