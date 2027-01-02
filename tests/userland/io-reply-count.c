/*
 * I/O reply count bounds: a service that answers a read or write with a count
 * above the request. The kernel clamps a read's count only when the reply is
 * sent with parts, and never a write's, so this service answers with a status
 * alone (msg_reply with no data) and the count reaches libc as sent.
 * read, write, pread, pwrite and readdir (through _readx) must fail EIO on it,
 * and stdio, which keeps the count as the bytes in its buffer or the bytes
 * written, must see that failure; an honest count passes through unchanged.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <devctl/common.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <sys/dispatch.h>
#include <sys/iomsg.h>
#include <sys/ioserv-devctl.h>
#include <sys/ioserv.h>
#include <sys/stat.h>

#include "test.h"

#define IOC_PATH "/io-reply-count"
#define IOC_NODE IOC_PATH "/node"
#define IOC_NAME "I/O reply count bounds"
#define IOC_BYTES 16

/* How the service answers the next read or write. */
enum ioc_mode {
    IOC_EXACT, /* the count asked, with the data of a read */
    IOC_SHORT, /* half of it */
    IOC_ZERO,  /* none */
    IOC_ERROR, /* IOC_ERRNO */
    IOC_OVER,  /* one byte more than asked, and no data */
    IOC_HUGE,  /* INT32_MAX, and no data */
};
#define IOC_ERRNO ENOSPC

static const char *const ioc_mode_name[] = {
    [IOC_EXACT] = "exact", [IOC_SHORT] = "short", [IOC_ZERO] = "zero",
    [IOC_ERROR] = "error", [IOC_OVER] = "nbytes+1", [IOC_HUGE] = "INT32_MAX",
};

static atomic_int ioc_mode;
static atomic_int ioc_writes; /* write requests the service received */
static atomic_int ioc_sent;   /* bytes they carried after the _io_write */
static atomic_int ioc_first;  /* the first of those bytes in the last one */
static atomic_int ioc_asked;  /* the byte count the last read request asked */
static unsigned char ioc_data[IOC_BYTES];
static int ioc_dir_ocb, ioc_file_ocb;

/* The count mode answers a request of nbytes with. */
static size_t ioc_count(int mode, size_t nbytes)
{
    switch (mode) {
    case IOC_EXACT:
        return nbytes;
    case IOC_SHORT:
        return nbytes / 2;
    case IOC_OVER:
        return nbytes < INT32_MAX ? nbytes + 1 : INT32_MAX;
    case IOC_HUGE:
        return INT32_MAX;
    default:
        return 0;
    }
}

static int ioc_open(ioserv_context_t *ctp,
                    io_open_t *msg,
                    void *handle,
                    void *extra)
{
    void *ocb = msg->connect.path[0] ? &ioc_file_ocb : &ioc_dir_ocb;

    (void) handle;
    (void) extra;
    return ioserv_open_bind(ctp, ocb, NULL) == -1 ? errno : EOK;
}

static int ioc_stat(ioserv_context_t *ctp, io_stat_t *msg, void *ocb)
{
    memset(&msg->o, 0, sizeof msg->o);
    msg->o.st_ino = ocb == &ioc_dir_ocb ? 1 : 2;
    msg->o.st_mode = ocb == &ioc_dir_ocb ? S_IFDIR | 0755 : S_IFREG | 0644;
    msg->o.st_nlink = 1;
    return IOSERV_PTR(ctp, &msg->o, sizeof msg->o);
}

/* opendir sets the flags, fdopen reads them. */
static int ioc_devctl(ioserv_context_t *ctp, io_devctl_t *msg, void *ocb)
{
    int oflag = O_RDWR;

    (void) ocb;
    switch (msg->i.devctl_cmd) {
    case DEVCTL_SET_FLAGS:
        return EOK;
    case DEVCTL_GET_FLAGS:
        return ioserv_devctl_reply(ctp, msg, &oflag, sizeof oflag);
    default:
        return ENOSYS;
    }
}

/* An honest count comes with its data; an oversized one is a status alone,
 * which the kernel passes on as it is.
 */
static int ioc_read(ioserv_context_t *ctp, io_read_t *msg, void *ocb)
{
    int mode = atomic_load(&ioc_mode);
    size_t n = ioc_count(mode, msg->i.nbytes);

    (void) ocb;
    atomic_store(&ioc_asked, msg->i.nbytes > INT32_MAX ? -1 : (int) msg->i.nbytes);
    if (mode == IOC_ERROR)
        return IOC_ERRNO;
    if (mode == IOC_OVER || mode == IOC_HUGE) {
        (void) msg_reply(ctp->rcvid, (int) n, NULL, 0);
        return IOSERV_NOREPLY;
    }
    if (n > sizeof ioc_data)
        n = sizeof ioc_data;
    (void) msg_reply(ctp->rcvid, (int) n, ioc_data, (int) n);
    return IOSERV_NOREPLY;
}

/* A write's count is a bare status, as every write's is. */
static int ioc_write(ioserv_context_t *ctp, io_write_t *msg, void *ocb)
{
    int mode = atomic_load(&ioc_mode);
    size_t n = msg->i.nbytes < 0 ? 0 : (size_t) msg->i.nbytes;
    unsigned char first;

    (void) ocb;
    atomic_fetch_add(&ioc_writes, 1);
    atomic_fetch_add(&ioc_sent, (int) (ctp->info.srcmsglen - sizeof msg->i));
    if (ioserv_msgread(ctp, &first, 1, (int) sizeof msg->i) == 1)
        atomic_store(&ioc_first, first);
    if (mode == IOC_ERROR)
        return IOC_ERRNO;
    (void) msg_reply(ctp->rcvid, (int) ioc_count(mode, n), NULL, 0);
    return IOSERV_NOREPLY;
}

static const ioserv_connect_ops_t ioc_connect_ops = {
    .nfuncs = IOSERV_CONNECT_NFUNCS,
    .open = ioc_open,
};

static const ioserv_ops_t ioc_io_ops = {
    .nfuncs = IOSERV_IO_NFUNCS,
    .stat = ioc_stat,
    .devctl = ioc_devctl,
    .read = ioc_read,
    .write = ioc_write,
};

static void ioc_context_free(void *raw)
{
    dispatch_context_free(raw);
}

/* Serves with the context it is given, which it frees when cancelled. */
static void *ioc_server(void *raw)
{
    dispatch_context_t *ctp = raw;

    pthread_cleanup_push(ioc_context_free, ctp);
    while (dispatch_block(ctp))
        (void) dispatch_handler(ctp);
    pthread_cleanup_pop(1);
    return NULL;
}

enum { IOC_READ, IOC_WRITE, IOC_PREAD, IOC_PWRITE };
static const char *const ioc_call_name[] = {"read", "write", "pread",
                                            "pwrite"};

/* The call on fd of IOC_BYTES, answered as mode says, returns what an honest
 * count says and fails EIO on an oversized one.
 */
static void ioc_call(int fd, int call, int mode)
{
    unsigned char buf[IOC_BYTES + 1];
    int want_errno = mode == IOC_ERROR                      ? IOC_ERRNO
                     : mode == IOC_OVER || mode == IOC_HUGE ? EIO
                                                            : 0;
    ssize_t want = want_errno ? -1 : (ssize_t) ioc_count(mode, IOC_BYTES), got;
    int data_ok = 1;
    char name[96];

    memset(buf, 0xa5, sizeof buf);
    atomic_store(&ioc_mode, mode);
    errno = 0;
    switch (call) {
    case IOC_READ:
        got = read(fd, buf, IOC_BYTES);
        break;
    case IOC_WRITE:
        got = write(fd, ioc_data, IOC_BYTES);
        break;
    case IOC_PREAD:
        got = pread(fd, buf, IOC_BYTES, 3);
        break;
    default:
        got = pwrite(fd, ioc_data, IOC_BYTES, 3);
        break;
    }
    if ((call == IOC_READ || call == IOC_PREAD) && got == want && got > 0)
        data_ok = memcmp(buf, ioc_data, (size_t) want) == 0;
    /* Nothing lands past the request, whatever the count. */
    data_ok = data_ok && buf[IOC_BYTES] == 0xa5;
    snprintf(name, sizeof name, IOC_NAME ": %s answered %s",
             ioc_call_name[call], ioc_mode_name[mode]);
    check(got == want && (got != -1 || errno == want_errno) && data_ok, name,
          "an honest count passes through; one above the request fails EIO");
}

/* readdir reads through _readx, whose count is bounded by its request. */
static void ioc_readdir(int mode)
{
    struct dirent *d;
    DIR *dir;
    int err;
    char name[96];

    snprintf(name, sizeof name, IOC_NAME ": readdir answered %s",
             ioc_mode_name[mode]);
    if (!(dir = opendir(IOC_PATH))) {
        test_fail(name, strerror(errno));
        return;
    }
    atomic_store(&ioc_mode, mode);
    errno = 0;
    d = readdir(dir);
    err = errno;
    (void) closedir(dir);
    check(!d && err == (mode == IOC_ZERO ? 0 : EIO), name,
          mode == IOC_ZERO ? "an empty reply ends the directory"
                           : "a count above the buffer fails EIO");
}

/* A stream on the service's file, opened with fmode and buffered as setvbuf's
 * buf, type and size say; NULL once the failure is reported under name.
 */
static FILE *ioc_stream(const char *fmode,
                        char *buf,
                        int type,
                        size_t size,
                        const char *name)
{
    FILE *fp;
    int fd;

    if ((fd = open(IOC_NODE, O_RDWR)) == -1 || !(fp = fdopen(fd, fmode))) {
        test_fail(name, strerror(errno));
        if (fd != -1)
            (void) close(fd);
        return NULL;
    }
    if (setvbuf(fp, buf, type, size) != 0) {
        test_fail(name, "setvbuf failed");
        (void) fclose(fp);
        return NULL;
    }
    return fp;
}

/* The first refill of a stream whose buffer the count overruns fails. */
static void ioc_fgetc(int mode)
{
    char sbuf[IOC_BYTES];
    FILE *fp;
    int c, err, bad, asked;
    char name[96];

    snprintf(name, sizeof name, IOC_NAME ": fgetc answered %s",
             ioc_mode_name[mode]);
    if (!(fp = ioc_stream("r", sbuf, _IOFBF, sizeof sbuf, name)))
        return;
    atomic_store(&ioc_mode, mode);
    atomic_store(&ioc_asked, -1);
    errno = 0;
    c = fgetc(fp);
    err = errno;
    bad = ferror(fp);
    asked = atomic_load(&ioc_asked);
    (void) fclose(fp);
    /* The refill asked for the whole buffer, so the count overran it. */
    check(c == EOF && bad && err == EIO && asked == (int) sizeof sbuf, name,
          "a refill counted past the stream buffer fails EIO");
}

/* An unbuffered one-byte fwrite sends that byte once and fails. */
static void ioc_fwrite(int mode)
{
    const unsigned char byte = 'x';
    FILE *fp;
    size_t n;
    int err, bad, writes, sent, first;
    char name[96];

    snprintf(name, sizeof name, IOC_NAME ": unbuffered fwrite answered %s",
             ioc_mode_name[mode]);
    if (!(fp = ioc_stream("w", NULL, _IONBF, 0, name)))
        return;
    atomic_store(&ioc_mode, mode);
    atomic_store(&ioc_writes, 0);
    atomic_store(&ioc_sent, 0);
    atomic_store(&ioc_first, -1);
    errno = 0;
    n = fwrite(&byte, 1, 1, fp);
    err = errno;
    bad = ferror(fp);
    writes = atomic_load(&ioc_writes);
    sent = atomic_load(&ioc_sent);
    first = atomic_load(&ioc_first);
    (void) fclose(fp);
    check(n == 0 && bad && err == EIO && writes == 1 && sent == 1 &&
              first == byte,
          name,
          "one write request, then EIO: nothing past the caller's byte is sent");
}

void test_io_reply_count(void)
{
    dispatch_t *dpp;
    dispatch_context_t *ctp;
    pthread_t server;
    int id, fd;

    for (size_t i = 0; i < sizeof ioc_data; i++)
        ioc_data[i] = (unsigned char) (i * 29U + 7U);
    if (!(dpp = dispatch_create())) {
        test_fail(IOC_NAME ": dispatch", strerror(errno));
        return;
    }
    /* SELF: the client is the process that serves the path. */
    id = ioserv_attach(dpp, NULL, IOC_PATH, _FTYPE_ANY,
                       IOSERV_FLAG_DIR | IOSERV_FLAG_SELF, &ioc_connect_ops,
                       &ioc_io_ops, NULL);
    if (id == -1) {
        test_fail(IOC_NAME ": attach", strerror(errno));
        (void) dispatch_destroy(dpp);
        return;
    }
    /* Allocated here, so a failure is reported rather than left to hang the
     * first open on a service nobody serves.
     */
    if (!(ctp = dispatch_context_alloc(dpp))) {
        test_fail(IOC_NAME ": server context", strerror(errno));
        (void) ioserv_detach(dpp, id, 0);
        (void) dispatch_destroy(dpp);
        return;
    }
    if (pthread_create(&server, NULL, ioc_server, ctp) != 0) {
        test_fail(IOC_NAME ": server thread", "pthread_create failed");
        dispatch_context_free(ctp);
        (void) ioserv_detach(dpp, id, 0);
        (void) dispatch_destroy(dpp);
        return;
    }
    if ((fd = open(IOC_NODE, O_RDWR)) == -1) {
        test_fail(IOC_NAME ": open", strerror(errno));
    } else {
        for (int call = IOC_READ; call <= IOC_PWRITE; call++)
            for (int mode = IOC_EXACT; mode <= IOC_HUGE; mode++)
                ioc_call(fd, call, mode);
        (void) close(fd);
    }
    ioc_readdir(IOC_ZERO);
    ioc_readdir(IOC_OVER);
    ioc_readdir(IOC_HUGE);
    ioc_fgetc(IOC_OVER);
    ioc_fgetc(IOC_HUGE);
    ioc_fwrite(IOC_OVER);
    ioc_fwrite(IOC_HUGE);
    (void) ioserv_detach(dpp, id, 0);
    (void) pthread_cancel(server);
    (void) pthread_join(server, NULL);
    (void) dispatch_destroy(dpp);
}
