/*
 * lkl-fsd-sync-test - O_SYNC and O_DSYNC writes through lkl-fsd.
 *
 * Runs inside the lkl-fsd-flush scenario (no periodic write-back) after ext4 is
 * mounted at /fs/root, or with "fail" inside lkl-fsd-flush-fail, where every
 * NVMe FLUSH fails. For a write(), a pwrite() and a native WRITE on an O_SYNC
 * open, an O_DSYNC open and an open given O_DSYNC by F_SETFL, it checks:
 *   - the write is answered after a sync: dev-nvme's FLUSH counter has risen,
 *     and /stats counts one LKL call, as for a plain write: the write itself
 *     syncs (pwritev2 with RWF_SYNC or RWF_DSYNC);
 *   - a plain write, and one after F_SETFL clears O_DSYNC, causes no FLUSH;
 *   - with "fail", each flagged write fails EIO, its byte stays in the file,
 *     and the descriptor offset has not moved, as on Linux.
 * Without "fail" it also checks that a flagged pwrite() to a file another
 * descriptor left with dirty pages syncs only the range it wrote, as Linux
 * does: the LKL kernel writes no more to the disk for it behind DIRTY_KIB KiB
 * of dirty pages than behind none, where a sync of the whole file would write
 * them all under lkl-fsd's admission lock. It prints the time each such write
 * took, the lock hold it bounds, but does not gate on it under emulation.
 * And that a flagged pwrite() too large for lkl-fsd's receive buffer, which it
 * writes a chunk at a time, makes one LKL call per chunk and leaves none of
 * the chunks dirty.
 * It cannot tell fsync from fdatasync: on this disk an O_SYNC and an O_DSYNC
 * overwrite in place each send one FLUSH, a journal commit included. Nor can it
 * tell a sync after the write from one before it whose result the write passes
 * on: only a power cut would show that order, which lkl-fsd's write routes
 * keep. Prints one PASS/FAIL line and exits non-zero on any failure so the init
 * chain gates on it.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <devctl.h>
#include <devctl/common.h>
#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/iomsg.h>
#include <sys/rtmux-core.h>
#include <time.h>
#include <unistd.h>

#include "../../../userland/dev-nvme/nvme-devctl.h"

#define DISK "/dev/nvme0n1"
#define DIR "/fs/root/"

static int fails;
static bool failing; /* every FLUSH fails ("fail") */

/* err: the errno of the call that gave got, taken right after it; 0 if got is
 * no call's result or the call did not fail.
 */
static void check(bool ok, const char *what, const char *how, long got,
                  long want, int err)
{
    if (ok) {
        printf("  ok   %s %s\n", how, what);
    } else if (err != 0) {
        printf("  FAIL %s %s (got %ld, want %ld, errno=%d)\n", how, what, got,
               want, err);
        fails++;
    } else {
        printf("  FAIL %s %s (got %ld, want %ld)\n", how, what, got, want);
        fails++;
    }
}

/* A native WRITE of one byte at offset 0; 1 on success, else -1 and errno. */
static int native_write1(int fd, char c)
{
    _Alignas(struct _io_native_write) unsigned char
        buf[sizeof(struct _io_native_write) + 1];
    struct _io_native_write *wr = (struct _io_native_write *) (void *) buf;

    memset(buf, 0, sizeof buf);
    wr->hdr.msg.type = _IO_MSG;
    wr->hdr.msg.combine_len = (uint16_t) sizeof buf;
    wr->hdr.msg.protocol = _IOMSG_RTMUX_NATIVE;
    wr->hdr.msg.subtype = _IO_NATIVE_WRITE;
    wr->hdr.version = _IO_NATIVE_VERSION;
    wr->nbytes = 1;
    wr->data[0] = (unsigned char) c;
    return msg_send(fd, buf, sizeof buf, NULL, 0);
}

/* The value of key in lkl-fsd's /stats, or -1. */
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
    for (p = text; p && *p;) {
        char *nl = strchr(p, '\n');

        if (strncmp(p, key, klen) == 0 && p[klen] == ' ')
            return strtoll(p + klen + 1, NULL, 10);
        p = nl ? nl + 1 : NULL;
    }
    return -1;
}

/* dev-nvme's count of FLUSH commands sent, or -1. */
static long long flushes(void)
{
    struct nvme_cache_stats s;
    int fd = open(DISK, O_RDONLY);
    int err = fd < 0 ? errno : devctl(fd, DEVCTL_NVME_CACHE_STATS, &s,
                                      sizeof s, NULL);

    if (fd >= 0)
        close(fd);
    return err == EOK ? (long long) s.flushes : -1;
}

enum route { R_WRITE, R_PWRITE, R_NATIVE };

static const char *const route_name[] = {"write()", "pwrite()", "native write"};

/* One byte through route at offset 0 (write() at the descriptor offset). */
static ssize_t write1(int fd, enum route r, char c)
{
    switch (r) {
    case R_WRITE:
        return write(fd, &c, 1);
    case R_PWRITE:
        return pwrite(fd, &c, 1, 0);
    default:
        return native_write1(fd, c);
    }
}

/* The file at name, made empty; oflag added to the open; with setfl, O_DSYNC
 * then set by F_SETFL. -1 if any step fails.
 */
static int open_file(const char *name, int oflag, bool setfl)
{
    int fd = open(name, O_RDWR | O_CREAT | O_TRUNC | oflag, 0644);
    int fl;

    if (fd >= 0 && setfl &&
        ((fl = fcntl(fd, F_GETFL)) < 0 ||
         fcntl(fd, F_SETFL, fl | O_DSYNC) != 0)) {
        close(fd);
        return -1;
    }
    return fd;
}

/* A flagged write through r on fd, which writes it to an empty file: write() at
 * the descriptor offset, which starts at AT, the others at 0, so a write that
 * moved the offset would show.
 */
#define AT 5

static void synced(int fd, enum route r, const char *how)
{
    off_t pos0 = lseek(fd, AT, SEEK_SET);
    long long f0 = flushes(), c0 = stats_value("write_lkl_calls");
    ssize_t n = write1(fd, r, 's');
    int err = n < 0 ? errno : 0;
    long long f1 = flushes(), c1 = stats_value("write_lkl_calls");
    off_t pos1 = lseek(fd, 0, SEEK_CUR);
    char c = 0;

    if (failing) {
        check(n < 0 && err == EIO, route_name[r], how, (long) n, -1, err);
        check(pread(fd, &c, 1, r == R_WRITE ? AT : 0) == 1 && c == 's',
              "keeps its byte", how, c, 's', 0);
        check(pos0 == AT && pos1 == AT, "leaves the offset", how,
              (long) pos1, AT, 0);
        return;
    }
    check(n == 1, route_name[r], how, (long) n, 1, err);
    check(f0 >= 0 && f1 > f0, "sends a FLUSH", how, (long) (f1 - f0), 1, 0);
    check(c0 >= 0 && c1 - c0 == 1, "makes one LKL call", how,
          (long) (c1 - c0), 1, 0);
}

/* A write through r on fd that must not sync. */
static void unsynced(int fd, enum route r, const char *how)
{
    long long f0 = flushes(), c0 = stats_value("write_lkl_calls");
    ssize_t n = write1(fd, r, 'p');
    int err = n < 0 ? errno : 0;
    long long f1 = flushes(), c1 = stats_value("write_lkl_calls");

    check(n == 1, route_name[r], how, (long) n, 1, err);
    check(f0 >= 0 && f1 == f0, "sends no FLUSH", how, (long) (f1 - f0), 0, 0);
    check(c0 >= 0 && c1 - c0 == 1, "makes one LKL call", how,
          (long) (c1 - c0), 1, 0);
}

/* The dirty data another descriptor leaves behind a flagged write. It stays
 * below the LKL kernel's background write-back threshold (its 16 MiB of memory
 * start that at about 600 KiB), so nothing but the flagged write writes it out:
 * the test checks that before and after it counts.
 */
#define DIRTY_KIB 384
#define JOURNAL_SLACK (64 * 1024) /* journal blocks a sync may add */
#define CHUNK 65536 /* lkl-fsd's chunk for a payload past its receive buffer */
#define DIRTY_AT CHUNK /* past the flagged write's page */

static char dirty_buf[CHUNK];

static long long now_us(void)
{
    struct timespec ts;

    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long) ts.tv_sec * 1000000 + ts.tv_nsec / 1000;
}

/* A flagged pwrite() of one byte at offset 0, through an open with oflag, of a
 * file a plain descriptor has just left with kib KiB of dirty pages past it.
 * Returns the bytes the LKL kernel wrote to the disk meanwhile, or -1.
 */
static long long behind_dirty(const char *how, int oflag, size_t kib)
{
    const char *name = DIR "sync-dirty.txt";
    int wfd = open_file(name, 0, false), sfd = -1;
    long long f0 = flushes(), b0 = stats_value("lkl_block_write_bytes");
    long long f1, b1, b2 = -1, b3, t0, t1;
    size_t left = kib * 1024;
    ssize_t n = 0;
    int err = 0;

    check(wfd >= 0, "open plain", how, wfd, 0, wfd < 0 ? errno : 0);
    memset(dirty_buf, 'd', sizeof dirty_buf);
    for (off_t at = DIRTY_AT; wfd >= 0 && left > 0;) {
        size_t chunk = left < sizeof dirty_buf ? left : sizeof dirty_buf;

        n = pwrite(wfd, dirty_buf, chunk, at);
        if (n != (ssize_t) chunk)
            break;
        at += (off_t) chunk;
        left -= chunk;
    }
    check(left == 0, "dirties the file", how, (long) left, 0, 0);
    f1 = flushes();
    b1 = stats_value("lkl_block_write_bytes");
    check(f0 >= 0 && b0 >= 0 && f1 == f0 && b1 == b0,
          "leaves the dirty pages unwritten", how, (long) (b1 - b0), 0, 0);
    if (wfd >= 0)
        sfd = open(name, O_RDWR | oflag);
    check(sfd >= 0, "open flagged", how, sfd, 0, sfd < 0 ? errno : 0);
    if (sfd >= 0) {
        t0 = now_us();
        n = pwrite(sfd, "s", 1, 0);
        err = n < 0 ? errno : 0;
        t1 = now_us();
        b2 = stats_value("lkl_block_write_bytes");
        check(n == 1, "pwrite() behind dirty pages", how, (long) n, 1, err);
        printf("  info %s pwrite() behind %zu KiB dirty: %lld bytes to disk, "
               "%lld us\n",
               how, kib, b2 - b1, t1 - t0);
        close(sfd);
        /* Write-back started meanwhile could still be running: wait for it
         * to show.
         */
        nanosleep(&(struct timespec) {.tv_nsec = 200000000}, NULL);
        b3 = stats_value("lkl_block_write_bytes");
        check(b3 == b2, "has no write-back behind it", how, (long) (b3 - b2),
              0, 0);
    }
    if (wfd >= 0)
        close(wfd);
    unlink(name); /* drops what is still dirty, unwritten */
    return n == 1 && b1 >= 0 && b2 >= b1 ? b2 - b1 : -1;
}

/* A flagged pwrite() of BIG_CHUNKS of lkl-fsd's 64 KiB chunks, which arrive in
 * pieces: the payload is larger than its receive buffer.
 */
#define BIG_CHUNKS 4

static char big_buf[BIG_CHUNKS * CHUNK];

static void big_synced(void)
{
    const char *how = "O_DSYNC";
    int fd = open_file(DIR "sync-big.txt", O_DSYNC, false);
    long long room = stats_value("msg_max_size");
    long long f0 = flushes(), c0 = stats_value("write_lkl_calls");
    long long f1, c1, b1, b2;
    ssize_t n;
    int err;

    check(fd >= 0, "open", how, fd, 0, fd < 0 ? errno : 0);
    if (fd < 0)
        return;
    check(room > 0 && room < (long long) sizeof big_buf,
          "has a receive buffer smaller than the write", how, (long) room,
          (long) sizeof big_buf, 0);
    memset(big_buf, 'b', sizeof big_buf);
    n = pwrite(fd, big_buf, sizeof big_buf, 0);
    err = n < 0 ? errno : 0;
    f1 = flushes();
    c1 = stats_value("write_lkl_calls");
    check(n == (ssize_t) sizeof big_buf, "pwrite() in chunks", how, (long) n,
          (long) sizeof big_buf, err);
    check(f0 >= 0 && f1 > f0, "sends a FLUSH in chunks", how,
          (long) (f1 - f0), 1, 0);
    check(c0 >= 0 && c1 - c0 == BIG_CHUNKS, "makes one LKL call a chunk", how,
          (long) (c1 - c0), BIG_CHUNKS, 0);
    /* Each chunk synced its range: a sync of the file finds nothing to write.
     */
    b1 = stats_value("lkl_block_write_bytes");
    err = fdatasync(fd) == 0 ? 0 : errno;
    b2 = stats_value("lkl_block_write_bytes");
    check(err == 0 && b1 >= 0 && b2 == b1, "leaves no chunk dirty", how,
          (long) (b2 - b1), 0, err);
    close(fd);
}

int main(int argc, char **argv)
{
    static const struct {
        const char *how;
        int oflag;
        bool setfl;
    } opens[] = {
        {"O_SYNC", O_SYNC, false},
        {"O_DSYNC", O_DSYNC, false},
        {"F_SETFL O_DSYNC", 0, true},
    };
    char name[64];

    failing = argc > 1 && !strcmp(argv[1], "fail");
    printf("lkl-fsd-sync-test: BEGIN%s\n", failing ? " fail" : "");
    for (size_t i = 0; i < sizeof opens / sizeof opens[0]; i++) {
        for (enum route r = R_WRITE; r <= R_NATIVE; r++) {
            int fd;

            snprintf(name, sizeof name, DIR "sync-%zu-%d.txt", i, (int) r);
            fd = open_file(name, opens[i].oflag, opens[i].setfl);
            check(fd >= 0, "open", opens[i].how, fd, 0, fd < 0 ? errno : 0);
            if (fd < 0)
                continue;
            synced(fd, r, opens[i].how);
            close(fd);
        }
    }

    /* A plain open, and one whose O_DSYNC F_SETFL took back. The FLUSH counter
     * holds still only without periodic write-back, and "fail" runs with it.
     */
    if (!failing) {
        for (enum route r = R_WRITE; r <= R_NATIVE; r++) {
            int fd = open_file(DIR "sync-plain.txt", 0, false);
            int fl;

            check(fd >= 0, "open", "plain", fd, 0, fd < 0 ? errno : 0);
            if (fd < 0)
                continue;
            unsynced(fd, r, "plain");
            fl = fcntl(fd, F_GETFL);
            check(fl >= 0 && fcntl(fd, F_SETFL, fl | O_DSYNC) == 0 &&
                      fcntl(fd, F_SETFL, fl & ~O_DSYNC) == 0,
                  "F_SETFL clears O_DSYNC", "plain", fl, 0, 0);
            unsynced(fd, r, "O_DSYNC cleared");
            close(fd);
        }

        /* Behind DIRTY_KIB KiB the flagged write may add a few blocks of the
         * journal (the other descriptor's inode updates), not the pages. The
         * first two opens are O_SYNC and O_DSYNC (the third is F_SETFL's).
         */
        for (size_t i = 0; i < 2; i++) {
            long long base = behind_dirty(opens[i].how, opens[i].oflag, 0);
            long long more =
                behind_dirty(opens[i].how, opens[i].oflag, DIRTY_KIB);

            check(base >= 0 && more >= 0 && more - base <= JOURNAL_SLACK,
                  "writes only its range behind dirty pages", opens[i].how,
                  (long) (more - base), 0, 0);
        }
        big_synced();
    }
    if (fails == 0) {
        printf("lkl-fsd-sync-test: PASS\n");
        return 0;
    }
    printf("lkl-fsd-sync-test: FAIL (%d)\n", fails);
    return 1;
}
