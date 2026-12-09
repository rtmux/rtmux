/*
 * Test the real kstats_read with injected seek and read results.
 * SPDX-License-Identifier: Apache-2.0
 */
#include <sys/types.h>
#include <unistd.h>
#include <errno.h>
#include <stdio.h>
#include <string.h>

static int mode, calls;
static off_t fake_seek(int fd, off_t off, int whence)
{
    (void) fd;
    (void) off;
    (void) whence;
    if (mode == 1) {
        errno = EIO;
        return -1;
    }
    return 0;
}
static ssize_t fake_read(int fd, void *buf, size_t count)
{
    (void) fd;
    (void) count;
    calls++;
    if (mode == 4 && calls == 1) {
        errno = EINTR;
        return -1;
    }
    if (mode == 5 && calls == 2) {
        errno = EINTR;
        return -1;
    }
    if (mode == 2 || (mode == 3 && calls == 2)) {
        errno = EIO;
        return -1;
    }
    if (calls == 1 || (mode == 4 && calls == 2)) {
        memcpy(buf, "abc", 3);
        return 3;
    }
    return 0;
}
#define lseek fake_seek
#define read fake_read
#include "kstats-read.inc"

#define REQUIRE(cond)                                                   \
    do {                                                                \
        if (!(cond)) {                                                  \
            fprintf(stderr, "kstats read test failed at line %d: %s\n", \
                    __LINE__, #cond);                                   \
            return 1;                                                   \
        }                                                               \
    } while (0)
int main(void)
{
    char buf[16];
    errno = 0;
    REQUIRE(kstats_read(0, buf, 0) == -1 && errno == EINVAL);
    mode = 0;
    calls = 0;
    buf[0] = 'x';
    REQUIRE(kstats_read(0, buf, 1) == 0 && !buf[0] && !calls);
    mode = 1;
    calls = 0;
    strcpy(buf, "old");
    REQUIRE(kstats_read(0, buf, sizeof buf) == -1 && !buf[0]);
    mode = 2;
    calls = 0;
    strcpy(buf, "old");
    REQUIRE(kstats_read(0, buf, sizeof buf) == -1 && !buf[0]);
    mode = 3;
    calls = 0;
    strcpy(buf, "old");
    REQUIRE(kstats_read(0, buf, sizeof buf) == -1 && !buf[0]);
    mode = 0;
    calls = 0;
    REQUIRE(kstats_read(0, buf, sizeof buf) == 3 && !strcmp(buf, "abc"));
    mode = 4;
    calls = 0;
    REQUIRE(kstats_read(0, buf, sizeof buf) == 3 && !strcmp(buf, "abc"));
    mode = 5;
    calls = 0;
    REQUIRE(kstats_read(0, buf, sizeof buf) == 3 && !strcmp(buf, "abc"));
    puts("kstats read fault controls: PASS");
    return 0;
}
