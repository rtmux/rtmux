/*
 * Host-side test for __libc_io_count, the bound libc and the dynamic loader
 * put on the byte count a service answers a read or write with.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include "io-count.h"

static int failures;

/* r for a request of asked bytes gives want, and errno afterwards is err. */
static void expect(ssize_t r, size_t asked, ssize_t want, int err)
{
    ssize_t got;

    errno = ENOTTY; /* a marker no case sets */
    got = __libc_io_count(r, asked);
    if (got != want || errno != err) {
        printf("io-count-test: FAIL r=%zd asked=%zu: got %zd errno %d, want "
               "%zd errno %d\n",
               r, asked, got, errno, want, err);
        failures++;
    }
}

int main(void)
{
    const size_t asked = 16;

    expect(-1, asked, -1, ENOTTY); /* the caller's errno is kept */
    expect(0, asked, 0, ENOTTY);
    expect(5, asked, 5, ENOTTY);
    expect((ssize_t) asked, asked, (ssize_t) asked, ENOTTY);
    expect((ssize_t) asked + 1, asked, -1, EIO);
    expect(INT32_MAX, asked, -1, EIO);
    expect(-2, asked, -1, EIO);
    expect(INT32_MIN, asked, -1, EIO);
    expect(0, 0, 0, ENOTTY);
    expect(1, 0, -1, EIO);
    /* A request above SSIZE_MAX bounds nothing the count can say. */
    expect(SSIZE_MAX, (size_t) SSIZE_MAX + 1, SSIZE_MAX, ENOTTY);
    expect(SSIZE_MAX, SIZE_MAX, SSIZE_MAX, ENOTTY);
    expect(-2, SIZE_MAX, -1, EIO);
    expect(SSIZE_MAX, (size_t) SSIZE_MAX - 1, -1, EIO);
    if (failures)
        return 1;
    printf("io-count-test: PASS\n");
    return 0;
}
