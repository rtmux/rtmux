/* SPDX-License-Identifier: Apache-2.0 */

/* How an LKL block device makes writes durable, with fsync() stubbed. */

#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

static int stub_error;
static int stub_calls;

static int stub_fsync(int fd)
{
    (void) fd;
    stub_calls++;
    if (!stub_error)
        return 0;
    errno = stub_error;
    return -1;
}

#define fsync stub_fsync
#include "blk-flush.h"

/* The lines written to stderr since it was pointed at log. */
static int log_lines(FILE *log)
{
    int lines = 0;
    int ch;

    fflush(stderr);
    rewind(log);
    while ((ch = fgetc(log)) != EOF)
        lines += ch == '\n';
    return lines;
}

int main(void)
{
    static const int errors[] = {EIO, ENOSYS, ENOTSUP, EOPNOTSUPP};
    FILE *log = tmpfile();
    int saved = dup(STDERR_FILENO);
    bool ro_ok, rw_ok;
    int ro_calls, lines, passed = 0;

    assert(log && saved >= 0 && dup2(fileno(log), STDERR_FILENO) >= 0);

    /* A read-only disk has nothing to flush. */
    stub_error = EIO;
    ro_ok = lkl_blk_flush(3, O_RDONLY);
    ro_calls = stub_calls;

    stub_error = 0;
    rw_ok = lkl_blk_flush(3, O_RDWR);

    /* Every failure of a writable disk's fsync() fails the request, however
     * often it comes.
     */
    for (int round = 0; round < 2; round++) {
        for (unsigned i = 0; i < sizeof errors / sizeof errors[0]; i++) {
            stub_error = errors[i];
            passed += lkl_blk_flush(3, i % 2 ? O_WRONLY : O_RDWR);
        }
    }
    lines = log_lines(log);
    assert(dup2(saved, STDERR_FILENO) >= 0);

    assert(ro_ok && ro_calls == 0);
    assert(rw_ok && stub_calls == 9);
    assert(passed == 0);
    assert(lines == 1);
    puts("lkl-blk-flush-test: ok");
    return 0;
}
