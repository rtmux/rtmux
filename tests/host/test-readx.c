/*
 * Host-side test for _readx (lib/libc/support/readx.c): its reply fills xdata
 * and then the caller's buffer, so the count it returns is bounded by their
 * sum, and a sum above INT32_MAX (the bound read keeps, within the kernel's
 * 32-bit receive length) is refused unsent. Built
 * with the RTMux headers against the stub msg_sendv below.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/iomsg.h>
#include <sys/rtmux-core.h>
#include <unistd.h>

static int test_errno;
static int status;       /* what the next send answers */
static int status_errno; /* its errno when status is -1 */
static int sends;
static int failures;

int *__get_errno_ptr(void)
{
    return &test_errno;
}

int msg_sendv(int coid,
              const struct iovec *siov,
              int sparts,
              const struct iovec *riov,
              int rparts)
{
    (void) coid;
    (void) siov;
    (void) sparts;
    (void) riov;
    (void) rparts;
    sends++;
    if (status == -1)
        test_errno = status_errno;
    return status;
}

static char buf[64], xdata[8];

/* _readx of nbytes with xdatalen bytes of xdata, answered s (with errno se
 * when -1), returns want with errno err after calls sends.
 */
static void expect(size_t nbytes,
                   size_t xdatalen,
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
    test_errno = ENOTTY; /* a marker no case sets */
    got = _readx(3, buf, nbytes, 0, xdata, xdatalen);
    if (got != want || test_errno != err || sends != calls) {
        printf("readx-test: FAIL nbytes=%zu xdatalen=%zu status=%d: got %zd "
               "errno %d after %d sends, want %zd errno %d after %d\n",
               nbytes, xdatalen, s, got, test_errno, sends, want, err, calls);
        failures++;
    }
}

int main(void)
{
    const size_t n = 16, x = sizeof xdata;

    expect(n, x, (int) (n + x), 0, (ssize_t) (n + x), ENOTTY, 1);
    expect(n, x, (int) (n + x) + 1, 0, -1, EIO, 1);
    expect(n, x, INT32_MAX, 0, -1, EIO, 1);
    expect(n, x, -2, 0, -1, EIO, 1);
    expect(n, x, 5, 0, 5, ENOTTY, 1);
    expect(n, x, 0, 0, 0, ENOTTY, 1);
    expect(n, x, -1, ESTALE, -1, ESTALE, 1);
    /* A sum that wraps, or that exceeds INT32_MAX, is refused unsent. */
    expect(SIZE_MAX - 3, x, 0, 0, -1, EINVAL, 0);
    /* nbytes within INT32_MAX, the sum wrapping to zero. */
    expect(INT32_MAX, SIZE_MAX - INT32_MAX + 1, 0, 0, -1, EINVAL, 0);
    expect((size_t) INT32_MAX - x + 1, x, 0, 0, -1, EINVAL, 0);
    expect((size_t) INT32_MAX + 1, 0, 0, 0, -1, EINVAL, 0);
    /* Above the kernel's 32-bit receive length, though within SSIZE_MAX. */
    expect((size_t) UINT32_MAX + 1 - x, x, 0, 0, -1, EINVAL, 0);
    /* A sum of exactly INT32_MAX is sent. */
    expect((size_t) INT32_MAX - x, x, 0, 0, 0, ENOTTY, 1);
    if (failures)
        return 1;
    printf("readx-test: PASS\n");
    return 0;
}
