/*
 * lkl-fsd-append-test - O_APPEND and the live file size through lkl-fsd.
 *
 * Runs inside the lkl-fsd-tree scenario after ext4 is mounted at /fs/root.
 * Checks, on the plain I/O route and the native route:
 *   - pwrite() at an offset on an O_APPEND descriptor writes there, leaving the
 *     size and the descriptor offset alone, and a following write() appends;
 *   - F_SETFL clearing O_APPEND makes write() land at the offset again;
 *   - a reader opened before a second descriptor appends sees the new bytes,
 *     SEEK_END and fstat report the new size;
 *   - /stats counts one LKL call per small non-append write, two per small
 *     append write (one more for each further 64 KiB piece of a large one).
 * Prints one PASS/FAIL line and exits non-zero on any failure so the init chain
 * gates on it.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/iomsg.h>
#include <sys/rtmux-core.h>
#include <sys/stat.h>
#include <unistd.h>

#define PATH "/fs/root/append.txt"
#define GROW 100 /* bytes the second descriptor appends */
#define COUNTED 10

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

static void native_hdr(struct _io_native_hdr *hdr, uint16_t subtype, size_t len)
{
    memset(hdr, 0, len);
    hdr->msg.type = _IO_MSG;
    hdr->msg.combine_len = (uint16_t) len;
    hdr->msg.protocol = _IOMSG_RTMUX_NATIVE;
    hdr->msg.subtype = subtype;
    hdr->version = _IO_NATIVE_VERSION;
}

/* A native WRITE of n bytes at offset; replies with the count. */
static int native_write(int fd, uint64_t offset, const void *data, uint32_t n)
{
    _Alignas(struct _io_native_write) unsigned char
        buf[sizeof(struct _io_native_write) + 64];
    struct _io_native_write *wr = (struct _io_native_write *) (void *) buf;
    size_t total = sizeof(*wr) + n;

    if (n > sizeof(buf) - sizeof(*wr))
        return -1;
    native_hdr(&wr->hdr, _IO_NATIVE_WRITE, total);
    wr->offset = offset;
    wr->nbytes = n;
    memcpy(wr->data, data, n);
    return msg_send(fd, buf, total, NULL, 0);
}

/* A native READ of n bytes at offset into a zeroed buf. */
static int native_read(int fd, uint64_t offset, void *buf, uint32_t n)
{
    struct _io_native_read rd;

    native_hdr(&rd.hdr, _IO_NATIVE_READ, sizeof(rd));
    rd.offset = offset;
    rd.nbytes = n;
    memset(buf, 0, n);
    return msg_send(fd, &rd, sizeof(rd), buf, n);
}

static off_t native_size(int fd)
{
    struct _io_native_stat msg;
    struct stat st;

    native_hdr(&msg.hdr, _IO_NATIVE_STAT, sizeof(msg));
    if (msg_send(fd, &msg, sizeof(msg), &st, sizeof(st)) != EOK)
        return -1;
    return st.st_size;
}

static off_t file_size(int fd)
{
    struct stat st;

    return fstat(fd, &st) == 0 ? st.st_size : -1;
}

static int byte_at(int fd, off_t pos)
{
    unsigned char c;

    return pread(fd, &c, 1, pos) == 1 ? c : -1;
}

/* The value of key in /stats, or -1. */
static long long stats_value(const char *key)
{
    char text[2048], *p;
    size_t klen = strlen(key);
    ssize_t n;
    int fd = open("/stats", O_RDONLY);

    if (fd < 0)
        return -1;
    n = read(fd, text, sizeof(text) - 1);
    close(fd);
    if (n <= 0)
        return -1;
    text[n] = '\0';
    for (p = text; p && *p; p = strchr(p, '\n') ? strchr(p, '\n') + 1 : NULL)
        if (strncmp(p, key, klen) == 0 && p[klen] == ' ')
            return strtoll(p + klen + 1, NULL, 10);
    return -1;
}

/* LKL calls count writes of one byte made (pwrite at 0 when positioned, else
 * write, which appends when fd has O_APPEND); -1 if /stats lacks the counters
 * or counted another number of writes. Assumes nothing else writes meanwhile.
 */
static long calls_for_writes(int fd, int count, int positioned)
{
    long long w0 = stats_value("writes"), c0 = stats_value("write_lkl_calls");
    long long w1, c1;

    if (w0 < 0 || c0 < 0)
        return -1;
    for (int i = 0; i < count; i++)
        if ((positioned ? pwrite(fd, "c", 1, 0) : write(fd, "c", 1)) != 1)
            return -1;
    w1 = stats_value("writes");
    c1 = stats_value("write_lkl_calls");
    if (w1 - w0 != count)
        return -1;
    return (long) (c1 - c0);
}

static void plain_append(void)
{
    int fd = open(PATH, O_RDWR | O_CREAT | O_TRUNC | O_APPEND, 0644);
    int flags;

    if (fd < 0) {
        check(0, "open O_APPEND", -1, 0);
        return;
    }
    check(write(fd, "abc", 3) == 3, "write appends abc", file_size(fd), 3);
    check(pwrite(fd, "X", 1, 0) == 1, "pwrite at 0 on O_APPEND", 0, 1);
    check(byte_at(fd, 0) == 'X', "pwrite changed byte 0", byte_at(fd, 0), 'X');
    check(file_size(fd) == 3, "pwrite left the size", file_size(fd), 3);
    check(lseek(fd, 0, SEEK_CUR) == 3, "pwrite left the offset",
          (long) lseek(fd, 0, SEEK_CUR), 3);
    check(write(fd, "d", 1) == 1 && byte_at(fd, 3) == 'd' &&
              file_size(fd) == 4,
          "a write after the pwrite appends", file_size(fd), 4);

    flags = fcntl(fd, F_GETFL);
    check(flags >= 0 && fcntl(fd, F_SETFL, flags & ~O_APPEND) == 0,
          "F_SETFL clears O_APPEND", flags, 0);
    check(lseek(fd, 0, SEEK_SET) == 0 && write(fd, "Y", 1) == 1 &&
              byte_at(fd, 0) == 'Y' && file_size(fd) == 4,
          "without O_APPEND a write lands at the offset", byte_at(fd, 0), 'Y');
    check(fcntl(fd, F_SETFL, flags) == 0 && write(fd, "e", 1) == 1 &&
              byte_at(fd, 4) == 'e' && file_size(fd) == 5,
          "O_APPEND set again appends", file_size(fd), 5);

    /* Native route: an O_APPEND open appends, F_SETFL turns it off. */
    check(native_write(fd, 0, "n", 1) == 1 && byte_at(fd, 5) == 'n' &&
              file_size(fd) == 6,
          "native write on O_APPEND appends", file_size(fd), 6);
    check(fcntl(fd, F_SETFL, flags & ~O_APPEND) == 0 &&
              native_write(fd, 1, "Z", 1) == 1 && byte_at(fd, 1) == 'Z' &&
              file_size(fd) == 6,
          "native write without O_APPEND lands at its offset", byte_at(fd, 1),
          'Z');
    close(fd);
}

/* One reader per probe, all opened before the second descriptor appends: a
 * probe that refreshed the cached size must not let a later one pass.
 */
enum { R_FSTAT, R_SEEK, R_READ, R_NSTAT, R_NREAD, READERS };

static void live_size(void)
{
    char grow[GROW], got[GROW * 2];
    int r[READERS], w;
    off_t base;
    long pos;

    for (int i = 0; i < GROW; i++)
        grow[i] = (char) ('A' + i % 26);
    for (int i = 0; i < READERS; i++)
        r[i] = open(PATH, O_RDONLY);
    w = open(PATH, O_WRONLY | O_APPEND);
    base = file_size(r[R_FSTAT]);
    if (w < 0 || base < 0 || r[R_SEEK] < 0 || r[R_READ] < 0 ||
        r[R_NSTAT] < 0 || r[R_NREAD] < 0) {
        check(0, "open the readers and the appender", w, 0);
        return;
    }
    check(write(w, grow, GROW) == GROW, "second descriptor appends", 0, GROW);
    check(file_size(r[R_FSTAT]) == base + GROW, "fstat sees the new size",
          file_size(r[R_FSTAT]), base + GROW);
    pos = (long) lseek(r[R_SEEK], 0, SEEK_END);
    check(pos == base + GROW, "SEEK_END lands at the new size", pos,
          base + GROW);
    check(lseek(r[R_READ], base, SEEK_SET) == base &&
              read(r[R_READ], got, sizeof(got)) == GROW &&
              memcmp(got, grow, GROW) == 0,
          "a reader opened before reads the appended bytes", 0, GROW);
    pos = (long) native_size(r[R_NSTAT]);
    check(pos == base + GROW, "native STAT sees the new size", pos,
          base + GROW);
    check(native_read(r[R_NREAD], (uint64_t) base, got, GROW) == EOK &&
              memcmp(got, grow, GROW) == 0,
          "native READ returns the appended bytes", 0, GROW);
    for (int i = 0; i < READERS; i++)
        close(r[i]);
    close(w);
}

static void counted(void)
{
    int fd = open(PATH, O_WRONLY);
    long per;

    if (fd < 0) {
        check(0, "open for the counters", -1, 0);
        return;
    }
    per = calls_for_writes(fd, COUNTED, 1);
    check(per == COUNTED, "one LKL call per non-append write", per, COUNTED);
    close(fd);
    fd = open(PATH, O_WRONLY | O_APPEND);
    per = fd < 0 ? -1 : calls_for_writes(fd, COUNTED, 0);
    check(per == 2 * COUNTED, "two LKL calls per append write", per,
          2 * COUNTED);
    if (fd >= 0)
        close(fd);
}

int main(void)
{
    printf("lkl-fsd-append-test: BEGIN\n");
    plain_append();
    live_size();
    counted();
    (void) unlink(PATH);
    if (fails == 0) {
        printf("lkl-fsd-append-test: PASS\n");
        return 0;
    }
    printf("lkl-fsd-append-test: FAIL (%d)\n", fails);
    return 1;
}
