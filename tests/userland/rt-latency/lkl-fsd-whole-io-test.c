/*
 * lkl-fsd-whole-io-test - reads and writes larger than one receive buffer.
 *
 * Runs inside the lkl-fsd-tree scenario after ext4 is mounted at /fs/root. A
 * regular-file read or write may return short only at an error, a signal or end
 * of file, so one write() of 1 MiB must write it all and one read() must read
 * it back, though lkl-fsd receives a request into a buffer of about 1.5 KiB.
 * Also checked: a read across end of file returns exactly the bytes left, a
 * pwrite() and pread() at an offset move every byte, and a native READ fills
 * the whole reply buffer. Prints the time to read 16 MiB in 1 MiB reads, then
 * one PASS/FAIL line, and exits non-zero on any failure so the init chain gates
 * on it.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/iomsg.h>
#include <sys/rtmux-core.h>
#include <unistd.h>

#include "probe-util.h"

#define PATH "/fs/root/whole-io.bin"
#define BIG (1024 * 1024)
#define TAIL 1000      /* bytes left after the offset of the end-of-file read */
#define MID 100000     /* offset of the positioned transfer */
#define MID_LEN 200000 /* its length */
#define NATIVE_LEN 300000
#define TIMED_READS 16

static unsigned char out[BIG], in[BIG];
static int fails;

static void check(int ok, const char *name, long got, long want)
{
    if (ok) {
        printf("  ok   %s\n", name);
    } else {
        printf("  FAIL %s (got %ld, want %ld, errno=%d)\n", name, got, want,
               errno);
        fails++;
    }
}

/* A native READ: the reply fills the buffer; there is no count. */
static int native_read(int fd, uint64_t offset, void *buf, uint32_t n)
{
    struct _io_native_read rd;

    memset(&rd, 0, sizeof(rd));
    rd.hdr.msg.type = _IO_MSG;
    rd.hdr.msg.combine_len = sizeof(rd);
    rd.hdr.msg.protocol = _IOMSG_RTMUX_NATIVE;
    rd.hdr.msg.subtype = _IO_NATIVE_READ;
    rd.hdr.version = _IO_NATIVE_VERSION;
    rd.offset = offset;
    rd.nbytes = n;
    return msg_send(fd, &rd, sizeof(rd), buf, n);
}

int main(void)
{
    long long total = 0;
    uint64_t t0;
    ssize_t n;
    int fd;

    for (size_t i = 0; i < BIG; i++)
        out[i] = (unsigned char) (i * 131 + (i >> 9));
    fd = open(PATH, O_RDWR | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) {
        printf("  FAIL open %s (errno=%d)\nlkl-fsd-whole-io-test: FAIL\n", PATH,
               errno);
        return 1;
    }

    n = write(fd, out, BIG);
    check(n == BIG, "one 1 MiB write() writes it all", (long) n, BIG);

    memset(in, 0, sizeof(in));
    n = pread(fd, in, BIG, 0);
    check(n == BIG && memcmp(in, out, BIG) == 0,
          "one 1 MiB read() reads it back", (long) n, BIG);

    memset(in, 0, sizeof(in));
    n = pread(fd, in, 4 * TAIL, BIG - TAIL);
    check(n == TAIL && memcmp(in, out + BIG - TAIL, TAIL) == 0,
          "a read across end of file returns the bytes left", (long) n, TAIL);

    memset(out + MID, 0x5a, MID_LEN);
    n = pwrite(fd, out + MID, MID_LEN, MID);
    check(n == MID_LEN, "a pwrite() at an offset writes it all", (long) n,
          MID_LEN);
    n = read(fd, in, BIG); /* the descriptor is still at end of file */
    check(n == 0, "a pwrite() leaves the descriptor offset", (long) n, 0);
    n = pread(fd, in, BIG, 0);
    check(n == BIG && memcmp(in, out, BIG) == 0,
          "a pread() reads the file with the positioned write", (long) n, BIG);

    memset(in, 0, sizeof(in));
    errno = 0;
    n = native_read(fd, MID, in, NATIVE_LEN);
    check(n == EOK && memcmp(in, out + MID, NATIVE_LEN) == 0,
          "a native READ fills the whole reply buffer", (long) n, EOK);

    /* Time the same 16 MiB however short each transfer comes back, so a run
     * without whole transfers gives the figure to compare: fill the file in a
     * loop first, then read it in a loop.
     */
    for (off_t at = 0; at < BIG;) {
        n = pwrite(fd, out + at, (size_t) (BIG - at), at);
        if (n <= 0)
            break;
        at += n;
    }
    t0 = read_time();
    for (int i = 0; i < TIMED_READS; i++) {
        off_t at = 0;

        while (at < BIG) {
            n = pread(fd, in, (size_t) (BIG - at), at);
            if (n <= 0)
                break;
            at += n;
            total += n;
        }
    }
    printf("  INFO read %lld bytes in 1 MiB pread() calls in %lld us\n", total,
           (long long) (ticks_to_ns(read_time() - t0, cycles_per_sec()) /
                        1000));
    check(total == (long long) TIMED_READS * BIG,
          "the timed reads move every byte", (long) total,
          (long) TIMED_READS * BIG);

    close(fd);
    (void) unlink(PATH);
    if (fails == 0) {
        printf("lkl-fsd-whole-io-test: PASS\n");
        return 0;
    }
    printf("lkl-fsd-whole-io-test: FAIL (%d)\n", fails);
    return 1;
}
