/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/* msync_fail: a page whose write-back fails stays modified.
 *
 * Roottask writes a modified page of a shared file mapping back through the
 * connection it holds to the file's server, and clears the page's modified bit
 * only when the write completed. A child serves one file whose writes the test
 * can fail (EIO) or cut short (half a page), or hold once their bytes are read,
 * and whose size and flush it decides. While a write fails, msync reports the
 * error and the server has stored nothing; once the server recovers, the next
 * msync stores the unchanged page.
 *
 * The rest of the write-back's contract is here too: a file truncated under a
 * dirty mapping gets no write past its new end; a store made while its page's
 * write is in flight is written by the next msync; a flush that fails fails
 * MS_SYNC after the write; and a store after an msync, also one that failed,
 * is taken and written (K186). A page the write-back of the file's last
 * mapping could not write is written by roottask's mapped-file cleaner once
 * the server takes writes again, and dropped after a bounded number of tries
 * when it never does (mm_fd_write_retry).
 */

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <spawn.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/dispatch.h>
#include <sys/iomsg.h>
#include <sys/ioserv.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include "test.h"

#define MF_PAGE 4096
#define MF_MOUNT "/k86-msync"
#define MF_FILE MF_MOUNT "/file"
#define MF_CTL "/rtmux-msync-fail"
#define MF_WAIT_MS 20000
#define MF_HOLD_MS 5000 /* the most a held write waits to be let go */
#define MF_PAGES 2      /* the file holds at most this many pages */

/* The cleaner's tries at the pages a last mapping left (MM_FD_WRITE_TRIES in
 * roottask), and the most they take, a second or two apart, until the object
 * goes.
 */
#define MF_TRIES 3
#define MF_FREE_MS 15000

enum { MF_WRITE_OK, MF_WRITE_EIO, MF_WRITE_SHORT };

struct mf_ctl {
    atomic_int ready;
    atomic_int mode;     /* how the next write ends */
    atomic_int calls;    /* writes the server received */
    atomic_int stored;   /* writes it stored whole */
    atomic_int first;    /* first byte of the last write it stored */
    atomic_int last;     /* last byte of that write */
    atomic_int len;      /* its length */
    atomic_int size;     /* the file's size, or 0 for one page */
    atomic_int end;      /* the furthest byte a stored write reached, plus 1 */
    atomic_int hold;     /* the next write, its bytes read, waits for 0 */
    atomic_int held;     /* a write is waiting for that */
    atomic_int mapocbs;  /* bindings roottask's mmaps made, not yet closed */
    atomic_int ino;      /* stat's inode, or 0 for 9 */
    atomic_int sync_err; /* the errno a flush answers, or 0 */
    atomic_int syncs;    /* flushes the server received */
};

/* One zeroed page, shared by name with the server. */
static struct mf_ctl *mf_ctl_map(int create)
{
    _Static_assert(sizeof(struct mf_ctl) <= MF_PAGE, "the control block is one page");
    return test_shm_page(MF_CTL, create);
}

/* The server. */

static struct mf_ctl *mf_server_ctl;
static unsigned char mf_file[MF_PAGES * MF_PAGE]; /* starts as all 'A' */

/* The size the server gives the file. */
static size_t mf_size(void)
{
    int size = atomic_load(&mf_server_ctl->size);

    return size > 0 && (size_t) size <= sizeof mf_file ? (size_t) size : MF_PAGE;
}

/* Give a connection its own ocb, which close_ocb frees: one holding 1 is that
 * of a connection roottask maps the file through.
 */
static int mf_bind(ioserv_context_t *ctp, int mapping)
{
    int *ocb = calloc(1, sizeof(int));

    if (!ocb)
        return ENOMEM;
    *ocb = mapping;
    if (ioserv_open_bind(ctp, ocb, NULL) == -1) {
        int err = errno;

        free(ocb);
        return err;
    }
    return EOK;
}

static int mf_open(ioserv_context_t *ctp, io_open_t *msg, void *handle, void *extra)
{
    (void) msg;
    (void) handle;
    (void) extra;
    return mf_bind(ctp, 0);
}

static int mf_close_ocb(ioserv_context_t *ctp, void *reserved, void *ocb)
{
    (void) ctp;
    (void) reserved;
    if (*(int *) ocb)
        atomic_fetch_sub(&mf_server_ctl->mapocbs, 1);
    free(ocb);
    return EOK;
}

static int mf_stat(ioserv_context_t *ctp, io_stat_t *msg, void *ocb)
{
    int ino = atomic_load(&mf_server_ctl->ino);

    (void) ocb;
    memset(&msg->o, 0, sizeof msg->o);
    msg->o.st_ino = ino ? (ino_t) ino : 9;
    msg->o.st_dev = 0x4b87;
    msg->o.st_mode = S_IFREG | 0644;
    msg->o.st_nlink = 1;
    msg->o.st_size = (off_t) mf_size();
    return IOSERV_PTR(ctp, &msg->o, sizeof msg->o);
}

static int mf_read(ioserv_context_t *ctp, io_read_t *msg, void *ocb)
{
    uint64_t pos = 0;
    size_t n = msg->i.nbytes;
    size_t size = mf_size();

    (void) ocb;
    if ((msg->i.xtype & _IO_XTYPE_MASK) == _IO_XTYPE_OFFSET)
        pos = (uint64_t) ((struct _xtype_offset *) (&msg->i + 1))->offset;
    else if ((msg->i.xtype & _IO_XTYPE_MASK) != _IO_XTYPE_NONE)
        return ENOSYS;
    if (pos >= size)
        n = 0;
    else if (n > size - pos)
        n = (size_t) (size - pos);
    SETIOV(ctp->iov, mf_file + (n ? pos : 0), n);
    _IO_SET_READ_NBYTES(ctp, n);
    return IOSERV_NPARTS(1);
}

/* Every mapping gets a connection of its own, which roottask reads and writes
 * the file through until it drops the mapping's object.
 */
static int mf_mmap(ioserv_context_t *ctp, io_mmap_t *msg, void *ocb)
{
    int err = mf_bind(ctp, 1);

    (void) ocb;
    if (err != EOK)
        return err;
    atomic_fetch_add(&mf_server_ctl->mapocbs, 1);
    memset(&msg->o, 0, sizeof msg->o);
    msg->o.coid = ctp->info.coid;
    return IOSERV_PTR(ctp, &msg->o, sizeof msg->o);
}

/* A write at the offset it names. A held one waits once its bytes are read, so
 * that they are what the page held when roottask sent them.
 */
static int mf_write(ioserv_context_t *ctp, io_write_t *msg, void *ocb)
{
    static unsigned char data[MF_PAGE];
    size_t skip = sizeof msg->i;
    size_t n = msg->i.nbytes < 0 ? 0 : (size_t) msg->i.nbytes;
    uint64_t pos = 0;
    int mode = atomic_load(&mf_server_ctl->mode);

    (void) ocb;
    switch (msg->i.xtype & _IO_XTYPE_MASK) {
    case _IO_XTYPE_NONE:
        break;
    case _IO_XTYPE_OFFSET:
        pos = (uint64_t) ((struct _xtype_offset *) (&msg->i + 1))->offset;
        skip += sizeof(struct _xtype_offset);
        break;
    default:
        return ENOSYS;
    }
    atomic_fetch_add(&mf_server_ctl->calls, 1);
    if (mode == MF_WRITE_EIO)
        return EIO;
    if (n > sizeof data || n == 0 || pos > sizeof mf_file - n)
        return EINVAL;
    if (ioserv_msgread(ctp, data, (int) n, (int) skip) != (int) n)
        return EIO;
    if (mode == MF_WRITE_SHORT) {
        _IO_SET_WRITE_NBYTES(ctp, n / 2);
        return EOK;
    }
    if (atomic_load(&mf_server_ctl->hold)) {
        atomic_store(&mf_server_ctl->held, 1);
        for (int ms = 0; atomic_load(&mf_server_ctl->hold) && ms < MF_HOLD_MS; ++ms)
            sleep_ms(1);
        atomic_store(&mf_server_ctl->hold, 0);
    }
    memcpy(mf_file + pos, data, n);
    if ((int) (pos + n) > atomic_load(&mf_server_ctl->end))
        atomic_store(&mf_server_ctl->end, (int) (pos + n));
    atomic_store(&mf_server_ctl->first, data[0]);
    atomic_store(&mf_server_ctl->last, data[n - 1]);
    atomic_store(&mf_server_ctl->len, (int) n);
    atomic_fetch_add(&mf_server_ctl->stored, 1);
    _IO_SET_WRITE_NBYTES(ctp, n);
    return EOK;
}

static int mf_flush(ioserv_context_t *ctp, io_sync_t *msg, void *ocb)
{
    (void) ctp;
    (void) msg;
    (void) ocb;
    atomic_fetch_add(&mf_server_ctl->syncs, 1);
    return atomic_load(&mf_server_ctl->sync_err);
}

static const ioserv_connect_ops_t mf_connect_ops = {
    .nfuncs = IOSERV_CONNECT_NFUNCS,
    .open = mf_open,
};

static const ioserv_ops_t mf_io_ops = {
    .nfuncs = IOSERV_IO_NFUNCS,
    .close_ocb = mf_close_ocb,
    .stat = mf_stat,
    .read = mf_read,
    .write = mf_write,
    .sync = mf_flush,
    .mmap = mf_mmap,
};

static int mf_store_child(void);

int msync_fail_child(const char *what)
{
    dispatch_t *dpp;
    dispatch_context_t *ctp;

    if (!strcmp(what, "store"))
        return mf_store_child();
    if (strcmp(what, "server"))
        return 40;
    dpp = dispatch_create();
    if (!(mf_server_ctl = mf_ctl_map(0)) || !dpp)
        return 30;
    memset(mf_file, 'A', sizeof mf_file);
    if (ioserv_attach(dpp, NULL, MF_MOUNT, _FTYPE_ANY, IOSERV_FLAG_DIR,
                      &mf_connect_ops, &mf_io_ops, NULL) == -1)
        return 31;
    atomic_store(&mf_server_ctl->ready, 1);
    ctp = dispatch_context_alloc(dpp);
    while (ctp && (ctp = dispatch_block(ctp)))
        (void) dispatch_handler(ctp);
    return 32;
}

static pid_t mf_spawn(const char *what)
{
    char *argv[] = {"syscall_testing", "--msync-fail-child", (char *) what, NULL};
    pid_t pid;

    return posix_spawn(&pid, "/bin/syscall_testing", NULL, NULL, argv, environ) == 0
               ? pid
               : -1;
}

/* Run msync over the page, with the server's next writes ending as mode says. */
static int mf_sync(struct mf_ctl *ctl, void *page, int mode)
{
    atomic_store(&ctl->mode, mode);
    errno = 0;
    return msync(page, MF_PAGE, MS_ASYNC);
}

/* Each scenario maps afresh, so its pages start clean. */
static volatile unsigned char *mf_map_len(int fd, size_t len)
{
    return mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
}

static volatile unsigned char *mf_map(int fd)
{
    return mf_map_len(fd, MF_PAGE);
}

/* Whether the file's len bytes from off all read as c, from its server. */
static bool mf_file_is(int fd, size_t off, size_t len, int c)
{
    unsigned char got[MF_PAGE];

    if (len > sizeof got || pread(fd, got, len, (off_t) off) != (ssize_t) len)
        return false;
    for (size_t i = 0; i < len; ++i) {
        if (got[i] != (unsigned char) c)
            return false;
    }
    return true;
}

/* --msync-fail-child store: map the file, store, msync(MS_ASYNC), store again,
 * also after an msync whose write failed, and check that the msync after each
 * second store gives the server its byte. A store that faults ends this
 * process with the signal, which the parent reports.
 */
static int mf_store_child(void)
{
    struct mf_ctl *ctl = mf_ctl_map(0);
    volatile unsigned char *p;
    int fd, stored;

    if (!ctl || (fd = open(MF_FILE, O_RDWR)) == -1 || (p = mf_map(fd)) == MAP_FAILED)
        return 50;
    p[0] = 'a';
    if (mf_sync(ctl, (void *) p, MF_WRITE_OK) != 0)
        return 51;
    p[0] = 'b'; /* the store K186 saw fault */
    stored = atomic_load(&ctl->stored);
    if (mf_sync(ctl, (void *) p, MF_WRITE_OK) != 0 ||
        atomic_load(&ctl->stored) != stored + 1 || atomic_load(&ctl->first) != 'b')
        return 52;
    p[0] = 'c';
    if (mf_sync(ctl, (void *) p, MF_WRITE_EIO) != -1 || errno != EIO)
        return 53;
    p[0] = 'd'; /* and after an msync that failed */
    stored = atomic_load(&ctl->stored);
    if (mf_sync(ctl, (void *) p, MF_WRITE_OK) != 0 ||
        atomic_load(&ctl->stored) != stored + 1 || atomic_load(&ctl->first) != 'd' ||
        p[0] != 'd')
        return 54;
    (void) munmap((void *) p, MF_PAGE);
    (void) close(fd);
    return 0;
}

/* A file truncated under a dirty mapping of two pages: msync succeeds and
 * writes what is below the new end, in one write, and nothing past it.
 */
static void mf_truncated(struct mf_ctl *ctl, int fd)
{
    const char *name = "msync of a truncated file writes only below its end";
    volatile unsigned char *p;
    int rc, err, calls, stored;
    char why[128];

    atomic_store(&ctl->size, MF_PAGES * MF_PAGE);
    if ((p = mf_map_len(fd, MF_PAGES * MF_PAGE)) == MAP_FAILED) {
        test_fail(name, "mapping failed");
        atomic_store(&ctl->size, 0);
        return;
    }
    memset((void *) p, 'T', MF_PAGES * MF_PAGE);
    atomic_store(&ctl->size, 100);
    atomic_store(&ctl->end, 0);
    calls = atomic_load(&ctl->calls);
    stored = atomic_load(&ctl->stored);
    errno = 0;
    rc = msync((void *) p, MF_PAGES * MF_PAGE, MS_ASYNC);
    err = errno;
    snprintf(why, sizeof why, "msync %d errno %d, %d writes, %d stored, to %d", rc, err,
             atomic_load(&ctl->calls) - calls, atomic_load(&ctl->stored) - stored,
             atomic_load(&ctl->end));
    check(rc == 0 && atomic_load(&ctl->calls) == calls + 1 &&
              atomic_load(&ctl->stored) == stored + 1 && atomic_load(&ctl->end) == 100 &&
              mf_file_is(fd, 0, 100, 'T'),
          name, why);
    (void) munmap((void *) p, MF_PAGES * MF_PAGE);
    atomic_store(&ctl->size, 0);
}

struct mf_storer {
    struct mf_ctl *ctl;
    volatile unsigned char *p;
    bool stored; /* while the write was held */
};

/* Store to the page once the server holds its write, then let the write go. */
static void *mf_store_held(void *arg)
{
    struct mf_storer *s = arg;

    if (test_wait_flag(&s->ctl->held, 1, MF_HOLD_MS)) {
        s->p[0] = '2';
        s->p[MF_PAGE - 1] = '3';
        s->stored = true;
    }
    atomic_store(&s->ctl->hold, 0);
    return NULL;
}

/* A store to a page while its write-back is in flight: the write has the bytes
 * the page held before it, the page keeps the store, and the next msync writes
 * it.
 */
static void mf_held_write(struct mf_ctl *ctl, int fd)
{
    const char *name = "msync writes a store made while its page's write was held";
    struct mf_storer s = {.ctl = ctl};
    pthread_t t;
    int rc, rc2 = -2, stored, first;
    bool started;
    char why[160];

    if ((s.p = mf_map(fd)) == MAP_FAILED) {
        test_fail(name, "mapping failed");
        return;
    }
    s.p[0] = '1';
    s.p[MF_PAGE - 1] = '1';
    atomic_store(&ctl->held, 0);
    atomic_store(&ctl->hold, 1);
    stored = atomic_load(&ctl->stored);
    started = pthread_create(&t, NULL, mf_store_held, &s) == 0;
    if (!started)
        atomic_store(&ctl->hold, 0);
    rc = mf_sync(ctl, (void *) s.p, MF_WRITE_OK);
    if (started)
        (void) pthread_join(t, NULL);
    first = atomic_load(&ctl->first);
    if (rc == 0 && s.stored && atomic_load(&ctl->stored) == stored + 1 && first == '1')
        rc2 = mf_sync(ctl, (void *) s.p, MF_WRITE_OK);
    snprintf(why, sizeof why,
             "msync %d, stored while held %d, held write's first byte %c, next msync %d, "
             "%d stored, last write %c..%c, page %c",
             rc, s.stored, first, rc2, atomic_load(&ctl->stored) - stored,
             atomic_load(&ctl->first), atomic_load(&ctl->last), s.p[0]);
    check(rc2 == 0 && atomic_load(&ctl->stored) == stored + 2 &&
              atomic_load(&ctl->first) == '2' && atomic_load(&ctl->last) == '3' &&
              s.p[0] == '2' && mf_file_is(fd, 0, 1, '2'),
          name, why);
    atomic_store(&ctl->hold, 0);
    (void) munmap((void *) s.p, MF_PAGE);
}

/* A flush that fails fails msync(MS_SYNC) after the page was written; the page
 * is not written again, and the next msync's flush succeeds.
 */
static void mf_failed_flush(struct mf_ctl *ctl, int fd)
{
    const char *name = "msync reports a failed flush after writing the page";
    volatile unsigned char *p;
    int rc, err, rc2, stored, syncs;
    char why[128];

    if ((p = mf_map(fd)) == MAP_FAILED) {
        test_fail(name, "mapping failed");
        return;
    }
    p[0] = 'S';
    atomic_store(&ctl->mode, MF_WRITE_OK);
    atomic_store(&ctl->sync_err, EIO);
    stored = atomic_load(&ctl->stored);
    syncs = atomic_load(&ctl->syncs);
    errno = 0;
    rc = msync((void *) p, MF_PAGE, MS_SYNC);
    err = errno;
    atomic_store(&ctl->sync_err, 0);
    rc2 = msync((void *) p, MF_PAGE, MS_SYNC);
    snprintf(why, sizeof why, "msync %d errno %d, then %d; %d stored, %d flushes", rc, err,
             rc2, atomic_load(&ctl->stored) - stored, atomic_load(&ctl->syncs) - syncs);
    check(rc == -1 && err == EIO && rc2 == 0 && atomic_load(&ctl->stored) == stored + 1 &&
              atomic_load(&ctl->first) == 'S' && atomic_load(&ctl->syncs) == syncs + 2,
          name, why);
    (void) munmap((void *) p, MF_PAGE);
}

/* Wait, for ms milliseconds at most, until *count is at most want. */
static bool mf_wait_down(atomic_int *count, int want, int ms)
{
    for (int i = 0; atomic_load(count) > want && i < ms; ++i)
        sleep_ms(1);
    return atomic_load(count) <= want;
}

/* The bytes a scenario stores in a page: none of them 'A', the file's own. */
static void mf_pattern(unsigned char *buf, size_t len, int seed)
{
    for (size_t i = 0; i < len; ++i)
        buf[i] = (unsigned char) ('a' + (int) ((i * 7 + (size_t) seed) % 26));
}

/* Whether the file's first len bytes are want's, read from its server. */
static bool mf_file_has(int fd, const unsigned char *want, size_t len)
{
    unsigned char got[MF_PAGE];

    return len <= sizeof got && pread(fd, got, len, 0) == (ssize_t) len &&
           !memcmp(got, want, len);
}

/* The last mapping of the file goes while its server fails the write: munmap
 * succeeds and the server has stored nothing. Once the server takes writes
 * again, the cleaner's next try writes the page byte for byte and the object
 * goes, its connection closed. Without closed, the first try fails too, and
 * the fd stays open; with it, the fd was closed before the munmap, so nothing
 * refers to the file when the write-back fails.
 */
static void mf_last_mapping(struct mf_ctl *ctl, int *fdp, bool closed)
{
    const char *name = closed
                           ? "a closed file's unwritten page is written once its server recovers"
                           : "a last mapping's unwritten page is written once its server recovers";
    unsigned char want[MF_PAGE];
    volatile unsigned char *p;
    int rc, calls, stored;
    bool ok;
    char why[128] = "earlier objects were kept, or the mapping failed";

    mf_pattern(want, sizeof want, closed ? 3 : 1);
    if (!mf_wait_down(&ctl->mapocbs, 0, MF_FREE_MS) || (p = mf_map(*fdp)) == MAP_FAILED) {
        test_fail(name, why);
        return;
    }
    memcpy((void *) p, want, sizeof want);
    if (closed) {
        (void) close(*fdp);
        *fdp = -1;
    }
    atomic_store(&ctl->mode, MF_WRITE_EIO);
    calls = atomic_load(&ctl->calls);
    stored = atomic_load(&ctl->stored);
    rc = munmap((void *) p, MF_PAGE);
    ok = rc == 0 && atomic_load(&ctl->calls) > calls && atomic_load(&ctl->stored) == stored;
    snprintf(why, sizeof why, "munmap %d, %d writes, %d stored", rc,
             atomic_load(&ctl->calls) - calls, atomic_load(&ctl->stored) - stored);
    if (ok && !closed) {
        calls = atomic_load(&ctl->calls);
        ok = test_wait_flag(&ctl->calls, calls + 1, MF_FREE_MS);
        if (!ok)
            snprintf(why, sizeof why, "no write-back was tried after the munmap");
    }
    atomic_store(&ctl->mode, MF_WRITE_OK);
    if (ok && !(ok = test_wait_flag(&ctl->stored, stored + 1, MF_FREE_MS)))
        snprintf(why, sizeof why, "the page was not written once the server recovered");
    if (ok && !(ok = mf_wait_down(&ctl->mapocbs, 0, MF_FREE_MS)))
        snprintf(why, sizeof why, "the written object was kept");
    if (ok && *fdp == -1)
        *fdp = open(MF_FILE, O_RDWR);
    if (ok && !(ok = *fdp != -1 && mf_file_has(*fdp, want, sizeof want)))
        snprintf(why, sizeof why, "the file's bytes are not the page's");
    check(ok, name, why);
}

/* A server that never takes the write of a last mapping: the cleaner tries
 * MF_TRIES times more, then drops the page, logs its loss and frees the
 * object, and no write comes after.
 */
static void mf_never_written(struct mf_ctl *ctl, int fd)
{
    const char *name = "an unwritten page its server never takes goes after 3 tries";
    struct timespec now = {0};
    volatile unsigned char *p;
    int rc, ino, calls, stored, tried = -1;
    char want[80], why[128] = "earlier objects were kept, or the mapping failed";
    char *log;
    bool ok, logged;

    (void) clock_gettime(CLOCK_MONOTONIC, &now);
    ino = 0x10000 + (int) (now.tv_nsec & 0xffffff); /* the log keeps earlier runs */
    atomic_store(&ctl->ino, ino);
    snprintf(want, sizeof want, "unwritten page(s) of dev 0x4b87 ino %d from offset 0 ", ino);
    if (!mf_wait_down(&ctl->mapocbs, 0, MF_FREE_MS) || (p = mf_map(fd)) == MAP_FAILED) {
        test_fail(name, why);
        atomic_store(&ctl->ino, 0);
        return;
    }
    p[0] = 'P';
    atomic_store(&ctl->mode, MF_WRITE_EIO);
    calls = atomic_load(&ctl->calls);
    stored = atomic_load(&ctl->stored);
    rc = munmap((void *) p, MF_PAGE);
    ok = rc == 0 && mf_wait_down(&ctl->mapocbs, 0, MF_FREE_MS);
    if (ok) {
        tried = atomic_load(&ctl->calls) - calls;
        sleep_ms(2500); /* longer than a try's wait */
    }
    log = eh_read_log();
    logged = log && strstr(log, want);
    free(log);
    snprintf(why, sizeof why, "munmap %d, %d writes until the object went, %d after, logged %d",
             rc, tried, atomic_load(&ctl->calls) - calls - tried, logged);
    check(ok && tried == 1 + MF_TRIES && atomic_load(&ctl->calls) - calls == tried &&
              atomic_load(&ctl->stored) == stored && logged,
          name, why);
    atomic_store(&ctl->mode, MF_WRITE_OK);
    atomic_store(&ctl->ino, 0);
}

void test_msync_failed_write(void)
{
    struct mf_ctl *ctl;
    volatile unsigned char *p = MAP_FAILED;
    pid_t server = -1;
    int fd = -1, stored, calls, err;

    ctl = mf_ctl_map(1);
    if (!ctl) {
        test_fail("msync failed write fixture", "shared control allocation failed");
        return;
    }
    server = mf_spawn("server");
    if (server == -1 || !test_wait_flag(&ctl->ready, 1, MF_WAIT_MS) ||
        (fd = open(MF_FILE, O_RDWR)) == -1 || (p = mf_map(fd)) == MAP_FAILED) {
        test_fail("msync failed write fixture", "server, file or mapping failed");
        goto out;
    }

    /* The server fails the write: the page is still modified afterward. A
     * program does not write the page again before its next msync, which keeps
     * this test to what write-back alone does.
     */
    p[0] = 'X';
    p[MF_PAGE - 1] = 'Y';
    calls = atomic_load(&ctl->calls);
    err = mf_sync(ctl, (void *) p, MF_WRITE_EIO) == -1 ? errno : 0;
    check(err == EIO && atomic_load(&ctl->calls) > calls && atomic_load(&ctl->stored) == 0,
          "msync reports a failed write-back and stores nothing", "errno or server state");
    stored = atomic_load(&ctl->stored);
    check(mf_sync(ctl, (void *) p, MF_WRITE_OK) == 0 &&
              atomic_load(&ctl->stored) == stored + 1 && atomic_load(&ctl->first) == 'X' &&
              atomic_load(&ctl->last) == 'Y' && atomic_load(&ctl->len) == MF_PAGE,
          "msync stores a page whose earlier write-back failed", "stored bytes differ");
    (void) munmap((void *) p, MF_PAGE);
    p = MAP_FAILED;

    /* A short write is an error and leaves the page modified. */
    if ((p = mf_map(fd)) == MAP_FAILED) {
        test_fail("msync failed write fixture", "second mapping failed");
        goto out;
    }
    p[0] = 'Z';
    p[MF_PAGE - 1] = 'W';
    err = mf_sync(ctl, (void *) p, MF_WRITE_SHORT) == -1 ? errno : 0;
    check(err == ENOSPC && atomic_load(&ctl->first) == 'X',
          "msync reports a short write-back", "errno or server state");
    stored = atomic_load(&ctl->stored);
    check(mf_sync(ctl, (void *) p, MF_WRITE_OK) == 0 &&
              atomic_load(&ctl->stored) == stored + 1 && atomic_load(&ctl->first) == 'Z' &&
              atomic_load(&ctl->last) == 'W',
          "msync stores a page whose short write-back was retried", "stored bytes differ");
    (void) munmap((void *) p, MF_PAGE);
    p = MAP_FAILED;

    mf_truncated(ctl, fd);
    mf_held_write(ctl, fd);
    mf_failed_flush(ctl, fd);
    mf_last_mapping(ctl, &fd, false);
    if (fd != -1)
        mf_last_mapping(ctl, &fd, true);
    if (fd != -1)
        mf_never_written(ctl, fd);

out:
    atomic_store(&ctl->mode, MF_WRITE_OK);
    if (p != MAP_FAILED)
        (void) munmap((void *) p, MF_PAGE);
    if (fd != -1)
        (void) close(fd);
    if (server != -1) {
        (void) kill(server, SIGKILL);
        (void) test_waitpid(server, NULL);
    }
    (void) munmap(ctl, MF_PAGE);
    (void) shm_unlink(MF_CTL);
}

/* K186: a store to a MAP_SHARED page of a served file after msync(MS_ASYNC),
 * and after an msync whose write failed, is taken and written by the next
 * msync. No file system in the tree serves a writable shared mapping (romfs and
 * the initramfs are read-only, and lkl-fsd answers no _IO_MMAP), so the file is
 * this test's server's. The stores run in a child, so that a fault is reported.
 */
void test_msync_store_after_async(void)
{
    const char *name = "a store after msync(MS_ASYNC) of a served file is taken";
    struct mf_ctl *ctl = mf_ctl_map(1);
    pid_t server = -1, child = -1;
    int status = 0;
    char why[96] = "server or child failed to start";

    if (!ctl) {
        test_fail(name, "shared control allocation failed");
        return;
    }
    server = mf_spawn("server");
    if (server != -1 && test_wait_flag(&ctl->ready, 1, MF_WAIT_MS))
        child = mf_spawn("store");
    if (child != -1) {
        if (!test_waitpid_ms(child, &status, MF_WAIT_MS)) {
            (void) test_kill_reap_ms(child, &status, MF_WAIT_MS);
            snprintf(why, sizeof why, "the child did not end");
            status = -1;
        } else if (WIFSIGNALED(status)) {
            snprintf(why, sizeof why, "a store ended the child with signal %d",
                     WTERMSIG(status));
        } else {
            snprintf(why, sizeof why, "the child exited %d", WEXITSTATUS(status));
        }
    }
    check(child != -1 && status != -1 && WIFEXITED(status) && WEXITSTATUS(status) == 0, name,
          why);
    if (server != -1) {
        (void) kill(server, SIGKILL);
        (void) test_waitpid(server, NULL);
    }
    (void) munmap(ctl, MF_PAGE);
    (void) shm_unlink(MF_CTL);
}
