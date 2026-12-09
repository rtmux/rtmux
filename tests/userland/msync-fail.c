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
 * can fail (EIO) or cut short (half a page). While a write fails, msync reports
 * the error and the server has stored nothing; once the server recovers, the
 * next msync stores the unchanged page.
 */

#include <errno.h>
#include <fcntl.h>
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

enum { MF_WRITE_OK, MF_WRITE_EIO, MF_WRITE_SHORT };

struct mf_ctl {
    atomic_int ready;
    atomic_int mode;   /* how the next write ends */
    atomic_int calls;  /* writes the server received */
    atomic_int stored; /* writes it stored whole */
    atomic_int first;  /* first byte of the last write it stored */
    atomic_int last;   /* last byte of that write */
    atomic_int len;    /* its length */
};

/* One zeroed page, shared by name with the server. */
static struct mf_ctl *mf_ctl_map(int create)
{
    _Static_assert(sizeof(struct mf_ctl) <= MF_PAGE, "the control block is one page");
    return test_shm_page(MF_CTL, create);
}

/* The server. */

static struct mf_ctl *mf_server_ctl;
static unsigned char mf_buf[MF_PAGE];

/* Give a connection its own ocb, which close_ocb frees. */
static int mf_bind(ioserv_context_t *ctp)
{
    void *ocb = calloc(1, sizeof(int));

    if (!ocb)
        return ENOMEM;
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
    return mf_bind(ctp);
}

static int mf_close_ocb(ioserv_context_t *ctp, void *reserved, void *ocb)
{
    (void) ctp;
    (void) reserved;
    free(ocb);
    return EOK;
}

static int mf_stat(ioserv_context_t *ctp, io_stat_t *msg, void *ocb)
{
    (void) ocb;
    memset(&msg->o, 0, sizeof msg->o);
    msg->o.st_ino = 9;
    msg->o.st_dev = 0x4b87;
    msg->o.st_mode = S_IFREG | 0644;
    msg->o.st_nlink = 1;
    msg->o.st_size = MF_PAGE;
    return IOSERV_PTR(ctp, &msg->o, sizeof msg->o);
}

static int mf_read(ioserv_context_t *ctp, io_read_t *msg, void *ocb)
{
    uint64_t pos = 0;
    size_t n = msg->i.nbytes;

    (void) ocb;
    if ((msg->i.xtype & _IO_XTYPE_MASK) == _IO_XTYPE_OFFSET)
        pos = (uint64_t) ((struct _xtype_offset *) (&msg->i + 1))->offset;
    else if ((msg->i.xtype & _IO_XTYPE_MASK) != _IO_XTYPE_NONE)
        return ENOSYS;
    if (pos >= MF_PAGE)
        n = 0;
    else if (n > MF_PAGE - pos)
        n = (size_t) (MF_PAGE - pos);
    memset(mf_buf, 'A', n);
    SETIOV(ctp->iov, mf_buf, n);
    _IO_SET_READ_NBYTES(ctp, n);
    return IOSERV_NPARTS(1);
}

/* Every mapping gets a connection of its own, which roottask reads and writes
 * the file through until it drops the mapping.
 */
static int mf_mmap(ioserv_context_t *ctp, io_mmap_t *msg, void *ocb)
{
    int err = mf_bind(ctp);

    (void) ocb;
    if (err != EOK)
        return err;
    memset(&msg->o, 0, sizeof msg->o);
    msg->o.coid = ctp->info.coid;
    return IOSERV_PTR(ctp, &msg->o, sizeof msg->o);
}

static int mf_write(ioserv_context_t *ctp, io_write_t *msg, void *ocb)
{
    static unsigned char data[MF_PAGE];
    size_t skip = sizeof msg->i;
    size_t n = msg->i.nbytes < 0 ? 0 : (size_t) msg->i.nbytes;
    int mode = atomic_load(&mf_server_ctl->mode);

    (void) ocb;
    switch (msg->i.xtype & _IO_XTYPE_MASK) {
    case _IO_XTYPE_NONE:
        break;
    case _IO_XTYPE_OFFSET:
        skip += sizeof(struct _xtype_offset);
        break;
    default:
        return ENOSYS;
    }
    atomic_fetch_add(&mf_server_ctl->calls, 1);
    if (mode == MF_WRITE_EIO)
        return EIO;
    if (n > sizeof data || n == 0)
        return EINVAL;
    if (ioserv_msgread(ctp, data, (int) n, (int) skip) != (int) n)
        return EIO;
    if (mode == MF_WRITE_SHORT) {
        _IO_SET_WRITE_NBYTES(ctp, n / 2);
        return EOK;
    }
    atomic_store(&mf_server_ctl->first, data[0]);
    atomic_store(&mf_server_ctl->last, data[n - 1]);
    atomic_store(&mf_server_ctl->len, (int) n);
    atomic_fetch_add(&mf_server_ctl->stored, 1);
    _IO_SET_WRITE_NBYTES(ctp, n);
    return EOK;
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
    .mmap = mf_mmap,
};

int msync_fail_child(const char *what)
{
    dispatch_t *dpp;
    dispatch_context_t *ctp;

    if (strcmp(what, "server"))
        return 40;
    dpp = dispatch_create();
    if (!(mf_server_ctl = mf_ctl_map(0)) || !dpp)
        return 30;
    if (ioserv_attach(dpp, NULL, MF_MOUNT, _FTYPE_ANY, IOSERV_FLAG_DIR,
                      &mf_connect_ops, &mf_io_ops, NULL) == -1)
        return 31;
    atomic_store(&mf_server_ctl->ready, 1);
    ctp = dispatch_context_alloc(dpp);
    while (ctp && (ctp = dispatch_block(ctp)))
        (void) dispatch_handler(ctp);
    return 32;
}

static pid_t mf_spawn(void)
{
    char *argv[] = {"syscall_testing", "--msync-fail-child", "server", NULL};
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

/* Each scenario maps afresh, so its page starts clean. */
static volatile unsigned char *mf_map(int fd)
{
    return mmap(NULL, MF_PAGE, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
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
    server = mf_spawn();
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
