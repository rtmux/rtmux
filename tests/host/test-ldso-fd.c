/*
 * Host-side test for the dynamic loader's read, write and pread shims
 * (lib/ldso/fd.c): the count a service answers must not exceed the request.
 * The shims are built with the RTMux headers against the stub msg_send and
 * msg_sendv below; --gc-sections drops the shims this test does not call.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/iomsg.h>
#include <sys/rtmux-core.h>
#include "rtmux-shim.h"

static int test_errno;
static int status;       /* what the next send answers */
static int status_errno; /* its errno when status is -1 */
static int sends;        /* sends either stub received */
static size_t sent_count; /* the byte count the last request carried */
static int failures;

int *__get_errno_ptr(void)
{
    return &test_errno;
}

static int answer(void)
{
    sends++;
    if (status == -1)
        test_errno = status_errno;
    return status;
}

int msg_send(int coid, const void *smsg, size_t sbytes, void *rmsg, size_t rbytes)
{
    const struct _io_read *rd = smsg;

    (void) coid;
    (void) sbytes;
    (void) rmsg;
    sent_count = rd->nbytes == rbytes ? rbytes : (size_t) -1;
    return answer();
}

int msg_sendv(int coid,
              const struct iovec *siov,
              int sparts,
              const struct iovec *riov,
              int rparts)
{
    const struct _io_write *wr = siov[0].iov_base;

    (void) coid;
    (void) riov;
    (void) rparts;
    sent_count = sparts == 2 && wr->nbytes >= 0 &&
                         (size_t) wr->nbytes == siov[1].iov_len
                     ? siov[1].iov_len
                     : (size_t) -1;
    return answer();
}

enum { SHIM_READ, SHIM_WRITE, SHIM_PREAD };
static const char *const shim_name[] = {"read", "write", "pread"};
static char buf[64];

static ssize_t call(int shim, size_t nbytes)
{
    switch (shim) {
    case SHIM_READ:
        return rtmux_ldso_read(3, buf, nbytes);
    case SHIM_WRITE:
        return rtmux_ldso_write(3, buf, nbytes);
    default:
        return rtmux_ldso_pread(3, buf, nbytes, 7);
    }
}

/* The shim given nbytes, answered s (with errno se when -1), returns want
 * with errno err after calls sends.
 */
static void expect(int shim,
                   size_t nbytes,
                   int s,
                   int se,
                   ssize_t want,
                   int err,
                   int calls)
{
    ssize_t got;

    status = s;
    status_errno = se;
    sends = 0;
    sent_count = 0;
    test_errno = ENOTTY; /* a marker no case sets */
    got = call(shim, nbytes);
    if (got != want || test_errno != err || sends != calls ||
        (calls && sent_count != nbytes)) {
        printf("ldso-fd-test: FAIL %s nbytes=%zu status=%d: got %zd errno %d "
               "after %d sends of %zu, want %zd errno %d after %d\n",
               shim_name[shim], nbytes, s, got, test_errno, sends, sent_count,
               want, err, calls);
        failures++;
    }
}

int main(void)
{
    const size_t n = 16;

    for (int shim = SHIM_READ; shim <= SHIM_PREAD; shim++) {
        expect(shim, n, (int) n + 1, 0, -1, EIO, 1);
        expect(shim, n, INT32_MAX, 0, -1, EIO, 1);
        expect(shim, n, -2, 0, -1, EIO, 1);
        expect(shim, n, (int) n, 0, (ssize_t) n, ENOTTY, 1);
        expect(shim, n, 5, 0, 5, ENOTTY, 1);
        expect(shim, n, 0, 0, 0, ENOTTY, 1);
        expect(shim, n, -1, ESTALE, -1, ESTALE, 1);
    }
    /* The wire's count is an int32_t: a larger write is refused unsent. */
    expect(SHIM_WRITE, (size_t) INT32_MAX + 1, 0, 0, -1, EINVAL, 0);
    if (failures)
        return 1;
    printf("ldso-fd-test: PASS\n");
    return 0;
}
