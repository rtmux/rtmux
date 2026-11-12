/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/* sticky_reload: a mapping of a sticky file survives the file's reload.
 *
 * Roottask keeps the memory object of a mapped file whose mode has S_ISVTX
 * (a sticky file), and when a later mmap finds the file's mtime changed it
 * reloads the content for everyone sharing it: it reads the file again into
 * the object's pages, in place, so that a process that loads from its mapping
 * all the while reads the old bytes or the new ones and never faults.
 *
 * No file system in the test image has sticky files with a changing mtime, so
 * a child serves one (--sticky-server): every read returns the current
 * version byte, and stat reports the current mtime. A holder child maps the
 * file and reads version 'A'; the parent bumps the version to 'B' and the
 * mtime and maps the file itself (the reload), then does so many times more,
 * while the holder loads from its page through the mapping it already had. The
 * holder must not fault, and must see 'B' in the end.
 * Last, the file loses S_ISVTX and is mapped once more, so roottask does not
 * keep the object (and its connection to the dead server) for the sticky
 * timeout after the test, where the leak gauges would count it.
 */

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <generated/autoconf.h>
#include <pthread.h>
#include <sched.h>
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
#include <sys/mount.h>
#include <sys/procmsg.h>
#include <sys/rtmux-core.h>
#include <sys/stat.h>
#include <sys/syspage.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "test.h"
#include "../../servers/roottask/include/fdmem-index.h"
#include "../../servers/roottask/include/fdmem-key.h"
#include "../../servers/roottask/include/vector-limit.h"

#define SR_PAGE 4096
#define SR_MOUNT "/k86-sticky"
#define SR_FILE SR_MOUNT "/file"
#define SR_COLD_MOUNT "/k86-cold"
#define SR_COLD_FILE SR_COLD_MOUNT "/file"
#define SR_CTL "/rtmux-sticky-reload"
#define SR_RELOADS 40 /* even: the last content is 'B' */
#define SR_WAIT_MS 20000

/* Shared between the parent, the server and the holder. */
struct sr_ctl {
    atomic_int ready;  /* the server is attached */
    atomic_int cold_ready;
    atomic_int held;   /* holder: 1 mapped and read, 2 read again */
    atomic_int go;     /* parent: the reload is done */
    atomic_int mtime;  /* what stat reports */
    atomic_int version; /* the byte every read returns */
    atomic_int seen;   /* what the holder read the second time */
    atomic_int plain;  /* stat reports the file without S_ISVTX */
    atomic_int size;   /* range server: the file size, when not 0 */
    atomic_int fresh;  /* each roottask mmap gets a mapping (an object) of its own */
    atomic_int statfail; /* the errno stat fails with, or 0 */
    atomic_int stat_pass; /* stats still answered before it does */
    atomic_int dir;    /* stat reports a directory */
    atomic_int ino;    /* stat reports this inode, when not 0 */
    atomic_int identity_dev; /* mmap identity device override, when not 0 */
    atomic_int mapocbs; /* bindings roottask's mmaps made, not yet closed */
    atomic_int cold_mapocbs;
    atomic_int ident_mode; /* 1: honor, 2: ignore, 3: ignore without identity */
    atomic_int mmap_calls;
    atomic_int ident_calls;
    atomic_int foreign; /* server: answer _IO_MMAP with this connection id, when not 0 */
    atomic_int cold_version; /* the cold server's byte, when not 0 */
    atomic_int stored; /* range server: reads return what was written */
    atomic_int writes; /* range server: writes taken */
    atomic_int write_end; /* range server: the furthest byte written, plus 1 */
    atomic_int claim;  /* range server: bytes a write claims beyond its own */
    atomic_int read_short; /* of what a read claims, the bytes not given */
    atomic_int short_from; /* the offset such reads start at, or above */
    atomic_int read_fail;  /* offset from which a read fails, or 0 */
    atomic_int read_hold;  /* offset from which a read waits for 0, or 0 */
    atomic_int read_held;  /* a read is waiting for that */
    atomic_int read_fault; /* bytes a read gives before unmapped memory, or 0 */
    atomic_int bad_entry; /* range server: reads answer through vector */
    iov_t vector[2];      /* that vector, which the reply itself overwrites */
    atomic_int huge;  /* stat reports a size of INT64_MAX (1) or -1 (2), or 0 */
    atomic_int pages; /* stat reports a size of this many pages when not 0 */
    atomic_int stats; /* stats taken */
    atomic_int reads; /* reads asked for */
    atomic_int stat_hold; /* ms the next stat waits for 0, its answer taken */
    atomic_int stat_skip; /* stats answered at once before that one */
    atomic_int stat_held; /* a stat is waiting for that */
    atomic_int trickle_ms; /* a read gives one byte, this late, when not 0 */
    atomic_int trickle_from; /* the offset such reads start at, or above */
    atomic_int write_maps; /* a write maps and unmaps memory of its own */
    atomic_int pace_ms; /* a read gives 1 KiB at most, so late for each */
    atomic_int read_claim; /* bytes a read claims beyond those it gives */
    atomic_int write_hold; /* ms the next write waits for 0, once taken */
    atomic_int write_held; /* a write is waiting for that */
    atomic_int sync_hold;  /* ms the next sync waits for 0 */
    atomic_int sync_held;  /* a sync is waiting for that */
};

static struct sr_ctl *sr_map_ctl(int create)
{
    int fd = shm_open(SR_CTL, O_RDWR | (create ? O_CREAT : 0), 0600);
    flock_t space;
    void *p;

    if (fd == -1)
        return NULL;
    memset(&space, 0, sizeof space);
    space.l_whence = SEEK_SET;
    space.l_len = SR_PAGE;
    if (create && fcntl(fd, F_ALLOCSP, &space) == -1) {
        (void) close(fd);
        return NULL;
    }
    p = mmap(NULL, SR_PAGE, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    (void) close(fd);
    return p == MAP_FAILED ? NULL : p;
}

/* The server. */

static struct sr_ctl *sr_server_ctl;
static int sr_mapping_coid = -1;
static unsigned char sr_buf[48 * SR_PAGE];
static int sr_range_mode;
static int sr_cold_mode;

/* The size the server gives the file: size when set, none when negative. */
static size_t sr_size(void)
{
    int size = atomic_load(&sr_server_ctl->size);

    if (!sr_range_mode)
        return SR_PAGE;
    if (size < 0)
        return 0;
    return size > 0 && (size_t) size <= sizeof sr_buf ? (size_t) size
                                                      : 4 * SR_PAGE;
}

static int sr_open(ioserv_context_t *ctp, io_open_t *msg, void *handle, void *extra)
{
    int *ocb = calloc(2, sizeof(int));

    (void) handle;
    (void) extra;
    if (!ocb)
        return ENOMEM;
    ocb[1] = (msg->connect.ioflag & _IO_FLAG_WR) != 0; /* opened for writing */
    if (ioserv_open_bind(ctp, ocb, NULL) == -1) {
        int err = errno;

        free(ocb);
        return err;
    }
    return EOK;
}

static int sr_close_ocb(ioserv_context_t *ctp, void *reserved, void *ocb)
{
    (void) ctp;
    (void) reserved;
    if (*(int *) ocb)
        atomic_fetch_sub(sr_cold_mode ? &sr_server_ctl->cold_mapocbs :
                         &sr_server_ctl->mapocbs, 1);
    free(ocb);
    return EOK;
}

/* Be late with an answer by ms milliseconds, or until the test clears on. By
 * the clock: short sleeps that each take longer would add up.
 */
static void sr_late(atomic_int *on, int ms)
{
    uint64_t until = test_mono_ns() + (uint64_t) ms * 1000000;

    while (atomic_load(on) && test_mono_ns() < until)
        sleep_ms(10);
}

static int sr_stat(ioserv_context_t *ctp, io_stat_t *msg, void *ocb)
{
    int ino = atomic_load(&sr_server_ctl->ino);
    int fail = atomic_load(&sr_server_ctl->statfail);

    (void) ocb;
    if (fail && atomic_fetch_sub(&sr_server_ctl->stat_pass, 1) <= 0)
        return fail;
    memset(&msg->o, 0, sizeof msg->o);
    msg->o.st_ino = ino ? (ino_t) ino : 7;
    msg->o.st_dev = 0x4b86;
    msg->o.st_mode = (atomic_load(&sr_server_ctl->dir) ? S_IFDIR : S_IFREG) |
                     (atomic_load(&sr_server_ctl->plain) ? 0 : S_ISVTX) | 0644;
    msg->o.st_nlink = 1;
    msg->o.st_size = (off_t) sr_size();
    if (atomic_load(&sr_server_ctl->huge) == 1)
        msg->o.st_size = INT64_MAX;
    else if (atomic_load(&sr_server_ctl->huge) == 2)
        msg->o.st_size = -1;
    else if (atomic_load(&sr_server_ctl->pages))
        msg->o.st_size = atomic_load(&sr_server_ctl->pages) * (off_t) SR_PAGE;
    atomic_fetch_add(&sr_server_ctl->stats, 1);
    msg->o.st_mtime = atomic_load(&sr_server_ctl->mtime);
    /* The answer above is what the file was; it arrives when let go. */
    if (atomic_load(&sr_server_ctl->stat_hold) &&
        atomic_fetch_sub(&sr_server_ctl->stat_skip, 1) <= 0 &&
        !atomic_exchange(&sr_server_ctl->stat_held, 1)) {
        sr_late(&sr_server_ctl->stat_hold,
                atomic_load(&sr_server_ctl->stat_hold));
    }
    return IOSERV_PTR(ctp, &msg->o, sizeof msg->o);
}

/* Of the n bytes at pos, those before the offset in from. */
static size_t sr_until(atomic_int *from, uint64_t pos, size_t n)
{
    uint64_t at = (uint64_t) atomic_load(from);

    return pos < at && n > at - pos ? (size_t) (at - pos) : n;
}

static int sr_read(ioserv_context_t *ctp, io_read_t *msg, void *ocb)
{
    uint64_t pos = 0;
    size_t n = msg->i.nbytes;
    size_t size = sr_size();

    (void) ocb;
    if ((msg->i.xtype & _IO_XTYPE_MASK) == _IO_XTYPE_OFFSET)
        pos = (uint64_t) ((struct _xtype_offset *) (&msg->i + 1))->offset;
    else if ((msg->i.xtype & _IO_XTYPE_MASK) != _IO_XTYPE_NONE)
        return ENOSYS;
    atomic_fetch_add(&sr_server_ctl->reads, 1);
    /* Not for as long as the reader waits for its answer (a second). */
    if (atomic_load(&sr_server_ctl->read_hold) &&
        pos >= (uint64_t) atomic_load(&sr_server_ctl->read_hold)) {
        atomic_store(&sr_server_ctl->read_held, 1);
        for (int i = 0; i < 80 && atomic_load(&sr_server_ctl->read_hold); ++i)
            (void) nanosleep(&(struct timespec) {.tv_nsec = 10000000}, NULL);
    }
    if (atomic_load(&sr_server_ctl->read_fail) &&
        pos >= (uint64_t) atomic_load(&sr_server_ctl->read_fail))
        return EIO;
    if (pos >= size)
        n = 0;
    else if (n > size - pos)
        n = (size_t) (size - pos);
    /* A read that reaches where reads fail or fall short stops there, so that
     * the next one is the first to.
     */
    n = sr_until(&sr_server_ctl->read_fail, pos, n);
    n = sr_until(&sr_server_ctl->short_from, pos, n);
    n = sr_until(&sr_server_ctl->trickle_from, pos, n);
    if (n > sizeof sr_buf)
        n = sizeof sr_buf;
    if (atomic_load(&sr_server_ctl->trickle_ms) && n && pos >= (uint64_t) atomic_load(&sr_server_ctl->trickle_from)) {
        n = 1;
        sr_late(&sr_server_ctl->trickle_ms,
                atomic_load(&sr_server_ctl->trickle_ms));
    }
    int pace = atomic_load(&sr_server_ctl->pace_ms);

    if (pace && n) {
        n = n < 1024 ? n : 1024;
        sr_late(&sr_server_ctl->pace_ms, (int) (n * (size_t) pace / 1024));
    }
    if (atomic_load(&sr_server_ctl->stored)) {
        /* The buffer is the file: what was read last or written since. */
        SETIOV(ctp->iov, sr_buf + (pos < sizeof sr_buf ? pos : 0), n);
    } else {
        int byte = sr_cold_mode ? atomic_load(&sr_server_ctl->cold_version) : 0;

        memset(sr_buf, byte ? byte : atomic_load(&sr_server_ctl->version), n);
        SETIOV(ctp->iov, sr_buf, n);
    }
    _IO_SET_READ_NBYTES(ctp, n);

    /* A read that claims more than it was asked for: the bytes go first, then
     * a reply of the count alone. A count with data in its reply is cut by the
     * kernel to what the reader made room for, so only this way does a reader
     * see the claim.
     */
    int claim = atomic_load(&sr_server_ctl->read_claim);

    if (claim > 0) {
        if (msg_write(ctp->rcvid, GETIOVBASE(ctp->iov), (int) n, 0) == -1)
            return errno;
        (void) msg_reply(ctp->rcvid, (int) n + claim, NULL, 0);
        return IOSERV_NOREPLY;
    }

    /* A reply whose source stops being mapped part way: the kernel moves the
     * bytes before it and fails the reply, and the client's read with it.
     */
    int give = atomic_load(&sr_server_ctl->read_fault);

    if (atomic_load(&sr_server_ctl->bad_entry)) {
        /* The first entry holds what the client is to receive over the vector
         * itself, which its reply buffer begins with: by the time the kernel
         * reads the second entry, that one is outside this process.
         */
        static iov_t bad[2];
        iov_t *v = sr_server_ctl->vector;

        SETIOV(&bad[1], (void *) -(uintptr_t) SR_PAGE, sizeof(iov_t));
        SETIOV(&v[0], bad, sizeof bad);
        SETIOV(&v[1], sr_buf, SR_PAGE);
        (void) msg_replyv(ctp->rcvid, (int) (sizeof bad + SR_PAGE), v, 2);
        return IOSERV_NOREPLY;
    }
    if (give > 0 && n > (size_t) give) {
        /* One entry that ends in unmapped memory after give bytes: the copy
         * stops inside a chunk, with bytes written that its count has not
         * taken in.
         */
        char *edge = mmap(NULL, 2 * SR_PAGE, PROT_READ | PROT_WRITE,
                          MAP_PRIVATE | MAP_ANON, -1, 0);
        iov_t v;
        int rc;

        if (edge == MAP_FAILED)
            return EIO;
        (void) munmap(edge + SR_PAGE, SR_PAGE);
        memcpy(edge + SR_PAGE - give, GETIOVBASE(ctp->iov), (size_t) give);
        SETIOV(&v, edge + SR_PAGE - give, n);
        rc = msg_replyv(ctp->rcvid, (int) n, &v, 1);
        (void) rc;
        (void) munmap(edge, SR_PAGE);
        return IOSERV_NOREPLY;
    }
    size_t lacking = pos >= (uint64_t) atomic_load(&sr_server_ctl->short_from)
                         ? (size_t) atomic_load(&sr_server_ctl->read_short)
                         : 0;

    if (lacking && n > lacking)
        SETIOV(ctp->iov, GETIOVBASE(ctp->iov), n - lacking);
    return IOSERV_NPARTS(1);
}

/* A write at an offset, which is how roottask writes a mapped page back; only
 * a stored file takes one. It does not change the size the server reports.
 */
static int sr_write(ioserv_context_t *ctp, io_write_t *msg, void *ocb)
{
    const struct _xtype_offset *xoff = (const void *) (&msg->i + 1);
    size_t n = (size_t) msg->i.nbytes;
    uint64_t pos;

    (void) ocb;
    if (!atomic_load(&sr_server_ctl->stored))
        return EROFS;
    if ((msg->i.xtype & _IO_XTYPE_MASK) != _IO_XTYPE_OFFSET)
        return ENOSYS;
    if (ctp->info.msglen < sizeof msg->i + sizeof *xoff)
        return EINVAL;
    pos = (uint64_t) xoff->offset;
    if (pos > sizeof sr_buf || n > sizeof sr_buf - pos)
        return EFBIG;
    if (atomic_load(&sr_server_ctl->write_maps)) {
        void *own = mmap(NULL, SR_PAGE, PROT_READ | PROT_WRITE,
                         MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);

        if (own == MAP_FAILED)
            return EIO;
        (void) munmap(own, SR_PAGE);
    }
    if (ioserv_msgread(ctp, sr_buf + pos, (int) n,
                       sizeof msg->i + sizeof *xoff) != (int) n)
        return EIO;
    atomic_fetch_add(&sr_server_ctl->writes, 1);
    if ((int) (pos + n) > atomic_load(&sr_server_ctl->write_end))
        atomic_store(&sr_server_ctl->write_end, (int) (pos + n));
    _IO_SET_WRITE_NBYTES(ctp, n + (size_t) atomic_load(&sr_server_ctl->claim));
    /* Taken, and answered when let go. */
    if (atomic_load(&sr_server_ctl->write_hold) &&
        !atomic_exchange(&sr_server_ctl->write_held, 1))
        sr_late(&sr_server_ctl->write_hold,
                atomic_load(&sr_server_ctl->write_hold));
    return EOK;
}

static int sr_sync(ioserv_context_t *ctp, io_sync_t *msg, void *ocb)
{
    (void) ctp;
    (void) msg;
    (void) ocb;
    if (atomic_load(&sr_server_ctl->sync_hold) &&
        !atomic_exchange(&sr_server_ctl->sync_held, 1))
        sr_late(&sr_server_ctl->sync_hold,
                atomic_load(&sr_server_ctl->sync_hold));
    return EOK;
}

/* Roottask's mmap of the file: the first one binds the connection roottask
 * reads the file through; later ones name that same connection, which is how
 * roottask finds the object it already has.
 */
static int sr_mmap(ioserv_context_t *ctp, io_mmap_t *msg, void *ocb)
{
    int fresh = atomic_load(&sr_server_ctl->fresh);
    int ident_mode = atomic_load(&sr_server_ctl->ident_mode);
    int ident_request = !!(msg->i.flags & _IO_MMAP_IDENT_ONLY);
    struct stat st = {0};

    if (ident_mode) {
        atomic_fetch_add(&sr_server_ctl->mmap_calls, 1);
        if (ident_request)
            atomic_fetch_add(&sr_server_ctl->ident_calls, 1);
        st.st_ino = (ino_t) atomic_load(&sr_server_ctl->ino);
        st.st_dev = atomic_load(&sr_server_ctl->identity_dev) ?
            (dev_t) atomic_load(&sr_server_ctl->identity_dev) : 0x4b86;
        st.st_mode = S_IFREG | 0644;
        st.st_size = atomic_load(&sr_server_ctl->size) ?
            (off_t) atomic_load(&sr_server_ctl->size) : (off_t) sr_size();
        st.st_mtime = atomic_load(&sr_server_ctl->mtime);
        if (ident_mode == 1 && ident_request) {
            _io_mmap_reply_ident_only(&msg->o, &st, _MOUNT_READONLY);
            return IOSERV_PTR(ctp, &msg->o, sizeof msg->o);
        }
    }

    if (!sr_cold_mode && atomic_load(&sr_server_ctl->foreign) > 0) {
        /* Name a connection this server never made, as a hostile server would. */
        memset(&msg->o, 0, sizeof msg->o);
        msg->o.coid = atomic_load(&sr_server_ctl->foreign);
        return IOSERV_PTR(ctp, &msg->o, sizeof msg->o);
    }
    /* A file opened read-only is not given write permission, as a file server
     * refuses it. The identity tests count the requests roottask makes, among
     * them the retry that this refusal brings, and run on a read-only file.
     */
    if (!ident_mode && (msg->i.prot & PROT_WRITE) && !((int *) ocb)[1])
        return EACCES;
    if (fresh || sr_mapping_coid == -1) {
        int *map_ocb = calloc(2, sizeof(int));

        if (!map_ocb)
            return ENOMEM;
        map_ocb[1] = 1;
        if (ioserv_open_bind(ctp, map_ocb, NULL) == -1) {
            int err = errno;

            free(map_ocb);
            return err;
        }
        *(int *) map_ocb = 1;
        atomic_fetch_add(sr_cold_mode ? &sr_server_ctl->cold_mapocbs :
                         &sr_server_ctl->mapocbs, 1);
        if (!fresh)
            sr_mapping_coid = ctp->info.coid;
    }
    memset(&msg->o, 0, sizeof msg->o);
    msg->o.coid = fresh ? ctp->info.coid : sr_mapping_coid;
    if (ident_mode && ident_mode != 3)
        _io_mmap_reply_ident(&msg->o, &st, _MOUNT_READONLY);
    return IOSERV_PTR(ctp, &msg->o, sizeof msg->o);
}

static const ioserv_connect_ops_t sr_connect_ops = {
    .nfuncs = IOSERV_CONNECT_NFUNCS,
    .open = sr_open,
};

static const ioserv_ops_t sr_io_ops = {
    .nfuncs = IOSERV_IO_NFUNCS,
    .close_ocb = sr_close_ocb,
    .stat = sr_stat,
    .read = sr_read,
    .write = sr_write,
    .sync = sr_sync,
    .mmap = sr_mmap,
};

static int sr_server(void)
{
    dispatch_t *dpp = dispatch_create();
    dispatch_context_t *ctp;

    if (!(sr_server_ctl = sr_map_ctl(0)) || !dpp)
        return 30;
    memset(sr_buf, 'A', sizeof sr_buf); /* a stored file starts as all 'A' */
    if (ioserv_attach(dpp, NULL, sr_cold_mode ? SR_COLD_MOUNT : SR_MOUNT,
                      _FTYPE_ANY, IOSERV_FLAG_DIR, &sr_connect_ops,
                      &sr_io_ops, NULL) == -1)
        return 31;
    if (sr_cold_mode)
        atomic_store(&sr_server_ctl->cold_ready, 1);
    else
        atomic_store(&sr_server_ctl->ready, 1);
    ctp = dispatch_context_alloc(dpp);
    while (ctp && (ctp = dispatch_block(ctp)))
        (void) dispatch_handler(ctp);
    return 32;
}

/* The holder. */

static int sr_hold(void)
{
    struct sr_ctl *ctl = sr_map_ctl(0);
    volatile unsigned char *p;
    int fd;

    if (!ctl)
        return 20;
    fd = open(SR_FILE, O_RDONLY);
    if (fd == -1)
        return 21;
    p = mmap(NULL, SR_PAGE, PROT_READ, MAP_SHARED, fd, 0);
    (void) close(fd);
    if (p == MAP_FAILED)
        return 22;
    if (p[0] != 'A' || p[SR_PAGE - 1] != 'A')
        return 23;
    atomic_store(&ctl->held, 1);
    /* Load all the while: no reload takes the page away. Yield after each
     * load: at the parent's priority on one hart, a holder that spins starves
     * the reloads it waits for.
     */
    for (uint64_t start = test_mono_ns(); !atomic_load(&ctl->go);) {
        unsigned char c = p[0];

        if (c < 'A' || c > 'B')
            return 25;
        if (test_mono_ns() - start >= (uint64_t) SR_WAIT_MS * 1000000)
            return 24;
        (void) sched_yield();
    }
    atomic_store(&ctl->seen, p[SR_PAGE - 1]); /* a fault here is the failure */
    atomic_store(&ctl->held, 2);
    return 0;
}

/* A process of its own that maps the range server's file, for pte-partial: it
 * says ctl->held once ready.
 */
#define SR_CHILD_PAGES 4

static struct sr_ctl *sr_child_ctl;
static volatile unsigned char *sr_child_map;
static int sr_child_fd;

static int sr_child_start(int prot)
{
    int fd;
    void *p;

    sr_child_ctl = sr_map_ctl(0);
    fd = open(SR_FILE, (prot & PROT_WRITE) ? O_RDWR : O_RDONLY);
    if (!sr_child_ctl || fd == -1)
        return 50;
    p = mmap(NULL, SR_CHILD_PAGES * SR_PAGE, prot, MAP_SHARED, fd, 0);
    if (p == MAP_FAILED)
        return 51;
    sr_child_fd = fd;
    sr_child_map = p;
    return 0;
}

/* msync through a read-only mapping once the parent says go: 0 if it succeeds.
 */
static int sr_child_msync_ro(void)
{
    int rc = sr_child_start(PROT_READ);

    if (rc)
        return rc;
    atomic_store(&sr_child_ctl->held, 1);
    if (!test_wait_flag(&sr_child_ctl->go, 1, SR_WAIT_MS))
        return 52;
    return msync((void *) sr_child_map, SR_PAGE, MS_SYNC) == 0 ? 0 : 53;
}

/* Dirty every page and msync them, held after the first: the parent kills it. */
static int sr_child_msync_killed(void)
{
    int rc = sr_child_start(PROT_READ | PROT_WRITE);

    if (rc)
        return rc;
    for (unsigned i = 0; i < SR_CHILD_PAGES; ++i)
        sr_child_map[i * SR_PAGE] = 'q';
    if (!test_window_arm(PGRP_WINDOW_MSYNC_PAGE, 2000))
        return 54;
    atomic_store(&sr_child_ctl->held, 1);
    (void) msync((void *) sr_child_map, SR_CHILD_PAGES * SR_PAGE, MS_SYNC);
    return 55;
}

static void *sr_child_invalidate(void *arg)
{
    int *rc = arg;

    *rc = msync((void *) sr_child_map, SR_PAGE, MS_SYNC | MS_INVALIDATE);
    return NULL;
}

/* Whether the child's file starts with c. */
static bool sr_child_file_starts(int c)
{
    unsigned char got = 0;

    return pread(sr_child_fd, &got, 1, 0) == 1 && got == c;
}

/* Store while msync(MS_INVALIDATE) has written the page and not yet read it
 * again: 0 if the store stays, for the next msync to take it to the file.
 */
static int sr_child_invalidate_store(void)
{
    pthread_t t;
    int synced = -1;
    bool stored = false;
    int rc = sr_child_start(PROT_READ | PROT_WRITE);

    if (rc)
        return rc;
    sr_child_map[0] = 'i';
    if (!test_window_arm(PGRP_WINDOW_MSYNC_PAGE, 2000) ||
        pthread_create(&t, NULL, sr_child_invalidate, &synced) != 0)
        return 56;
    for (int i = 0; !stored && i < SR_WAIT_MS / 10; ++i) {
        if (test_window_arm(PGRP_WINDOW_ACTIVE, PGRP_WINDOW_MSYNC_PAGE)) {
            sr_child_map[0] = 'z';
            stored = true;
        } else {
            (void) nanosleep(&(struct timespec) {.tv_nsec = 10000000}, NULL);
        }
    }
    (void) pthread_join(t, NULL);
    if (!stored || synced != 0 ||
        msync((void *) sr_child_map, SR_PAGE, MS_SYNC) != 0)
        return 57;
    return sr_child_file_starts('z') ? 0 : 58;
}

/* msync(MS_SYNC | MS_INVALIDATE) whose write fails leaves the mapping usable. */
static int sr_child_invalidate_fails(void)
{
    int rc = sr_child_start(PROT_READ | PROT_WRITE);

    if (rc)
        return rc;
    sr_child_map[0] = 'f';
    if (inject_run("fail-msync", "write", NULL) != 0)
        return 59;
    if (msync((void *) sr_child_map, SR_PAGE, MS_SYNC | MS_INVALIDATE) != -1 ||
        errno != EIO)
        return 60;
    if (sr_child_map[0] != 'f' ||
        msync((void *) sr_child_map, SR_PAGE, MS_SYNC) != 0)
        return 61;
    return sr_child_file_starts('f') ? 0 : 62;
}

/* Store, and end without a msync or munmap: the exit takes the stores to the
 * file.
 */
static int sr_child_exit_store(void)
{
    int rc = sr_child_start(PROT_READ | PROT_WRITE);

    if (rc)
        return rc;
    sr_child_map[0] = 'x';
    sr_child_map[SR_PAGE + 5] = 'y';
    return 0;
}

/* The same with the file's server failing every stat from here on, so that the
 * exit's write-back has no size.
 */
/* Store to the third page and exit, at the parent's word: the file has grown
 * over that page again since the mapping was made.
 */
static int sr_child_exit_late(void)
{
    int rc = sr_child_start(PROT_READ | PROT_WRITE);

    if (rc)
        return rc;
    atomic_store(&sr_child_ctl->held, 1);
    if (!test_wait_flag(&sr_child_ctl->go, 1, SR_WAIT_MS))
        return 52;
    sr_child_map[2 * SR_PAGE + 9] = 's';
    return 0;
}

/* Store and exit, at the parent's word, after the file has grown: the exit's
 * write-back is what notices that.
 */
static int sr_child_exit_grown(void)
{
    int rc = sr_child_start(PROT_READ | PROT_WRITE);

    if (rc)
        return rc;
    sr_child_map[0] = 'x'; /* the one page the file has */
    atomic_store(&sr_child_ctl->held, 1);
    return test_wait_flag(&sr_child_ctl->go, 1, SR_WAIT_MS) ? 0 : 52;
}

/* The same with an exec in place of the exit: the old image's unmap is what
 * notices the growth, and the new image stays until the parent has looked.
 */
static int sr_child_exec_grown(void)
{
    char *argv[] = {"syscall_testing", "--sticky-reload-child", "exec-done",
                    NULL};
    int rc = sr_child_exit_grown();

    if (rc)
        return rc;
    atomic_store(&sr_child_ctl->go, 0);
    (void) execv("/bin/syscall_testing", argv);
    return 53;
}

static int sr_child_exec_done(void)
{
    sr_child_ctl = sr_map_ctl(0);
    if (!sr_child_ctl)
        return 54;
    atomic_store(&sr_child_ctl->held, 2);
    return test_wait_flag(&sr_child_ctl->go, 1, SR_WAIT_MS) ? 0 : 55;
}

static int sr_child_exit_nostat(void)
{
    int rc = sr_child_exit_store();

    if (rc == 0)
        atomic_store(&sr_child_ctl->statfail, EIO);
    return rc;
}

/* munmap whose collection fails for good (every collection does, until
 * disarmed): the entries still go, so that the pages are not reachable, and
 * the stores still reach the file by a later write-back through another
 * mapping, which the parent makes. A read of the range that finds it gone ends
 * the child with SIGSEGV, which is what the parent wants to see; one that
 * reads returns 65.
 */
static int sr_child_munmap_persist(const char *how)
{
    int rc = sr_child_start(PROT_READ | PROT_WRITE);

    if (rc)
        return rc;
    sr_child_map[0] = 'x';
    sr_child_map[SR_PAGE + 5] = 'y';
    if (inject_run("fail-msync", how, NULL) != 0)
        return 63;
    rc = munmap((void *) sr_child_map, SR_CHILD_PAGES * SR_PAGE);
    (void) inject_run("fail-msync", "off", NULL);
    if (rc != 0)
        return 64;
    return sr_child_map[0] ? 65 : 66; /* an entry of the range is still live */
}

static atomic_int sr_robust_state; /* 1: the thread holds the mutex; 2: let go */

static void *sr_robust_thread(void *arg)
{
    pthread_mutex_t *m = arg;

    if (pthread_mutex_lock(m) != 0)
        return NULL;
    atomic_store(&sr_robust_state, 1);
    for (int i = 0; i < SR_WAIT_MS / 10 && atomic_load(&sr_robust_state) != 2;
         ++i)
        (void) nanosleep(&(struct timespec) {.tv_nsec = 10000000}, NULL);
    return NULL; /* the thread ends holding the mutex */
}

/* A robust mutex in the mapped file whose holder, a thread, ends: the kernel
 * marks the lock word dead through the direct map. The page was written to the
 * file and is clean, so the word reaches the file only if the kernel's store is
 * taken for a store. 0 if it does.
 */
static int sr_child_robust_word(void)
{
    pthread_mutexattr_t attr;
    pthread_mutex_t *m;
    pthread_t t;
    unsigned char before[sizeof *m], file[sizeof *m];
    int writes0, rc = sr_child_start(PROT_READ | PROT_WRITE);

    if (rc)
        return rc;
    m = (pthread_mutex_t *) (void *) (sr_child_map + 64);
    if (pthread_mutexattr_init(&attr) != 0 ||
        pthread_mutexattr_setpshared(&attr, PTHREAD_PROCESS_SHARED) != 0 ||
        pthread_mutexattr_setrobust(&attr, PTHREAD_MUTEX_ROBUST) != 0 ||
        pthread_mutex_init(m, &attr) != 0)
        return 63;
    if (pthread_create(&t, NULL, sr_robust_thread, m) != 0)
        return 64;
    for (int i = 0; i < SR_WAIT_MS / 10 && atomic_load(&sr_robust_state) != 1;
         ++i)
        (void) nanosleep(&(struct timespec) {.tv_nsec = 10000000}, NULL);
    if (atomic_load(&sr_robust_state) != 1 ||
        msync((void *) sr_child_map, SR_PAGE, MS_SYNC) != 0)
        return 65;
    memcpy(before, (const void *) m, sizeof before);
    writes0 = atomic_load(&sr_child_ctl->writes);
    atomic_store(&sr_robust_state, 2);
    (void) pthread_join(t, NULL);

    /* The kernel's store is made when the thread is cleaned up. */
    for (int i = 0; i < 100; ++i) {
        if (msync((void *) sr_child_map, SR_PAGE, MS_SYNC) != 0)
            return 66;
        if (atomic_load(&sr_child_ctl->writes) > writes0)
            break;
        (void) nanosleep(&(struct timespec) {.tv_nsec = 10000000}, NULL);
    }
    if (atomic_load(&sr_child_ctl->writes) <= writes0)
        return 67;
    if (!memcmp(before, (const void *) m, sizeof before))
        return 68; /* the word did not change: nothing was tested */
    if (pread(sr_child_fd, file, sizeof file, 64) != (ssize_t) sizeof file ||
        memcmp(file, (const void *) m, sizeof file))
        return 69;
    return 0;
}

int sticky_reload_child(const char *what)
{
    if (!strcmp(what, "server"))
        return sr_server();
    if (!strcmp(what, "cold-server")) {
        sr_cold_mode = 1;
        return sr_server();
    }
    if (!strcmp(what, "range-server")) {
        sr_range_mode = 1;
        return sr_server();
    }
    if (!strcmp(what, "hold"))
        return sr_hold();
    if (!strcmp(what, "msync-ro"))
        return sr_child_msync_ro();
    if (!strcmp(what, "msync-killed"))
        return sr_child_msync_killed();
    if (!strcmp(what, "invalidate-store"))
        return sr_child_invalidate_store();
    if (!strcmp(what, "invalidate-fails"))
        return sr_child_invalidate_fails();
    if (!strcmp(what, "exit-store"))
        return sr_child_exit_store();
    if (!strcmp(what, "exit-late"))
        return sr_child_exit_late();
    if (!strcmp(what, "exit-grown"))
        return sr_child_exit_grown();
    if (!strcmp(what, "exec-grown"))
        return sr_child_exec_grown();
    if (!strcmp(what, "exec-done"))
        return sr_child_exec_done();
    if (!strcmp(what, "exit-nostat"))
        return sr_child_exit_nostat();
    if (!strcmp(what, "munmap-persist"))
        return sr_child_munmap_persist("collect-all");
    if (!strcmp(what, "munmap-lost"))
        return sr_child_munmap_persist("collect-lost");
    if (!strcmp(what, "robust-word"))
        return sr_child_robust_word();
    return 40;
}

static bool sr_wait_count_for(atomic_int *count, int expected, int timeout_ms)
{
    for (int i = 0; i < timeout_ms / 20; i++) {
        if (atomic_load(count) == expected)
            return true;
        sleep_ms(20);
    }
    return atomic_load(count) == expected;
}

static bool sr_wait_mapocbs_for(struct sr_ctl *ctl, int expected, int timeout_ms)
{
    return sr_wait_count_for(&ctl->mapocbs, expected, timeout_ms);
}

static pid_t sr_spawn(const char *what)
{
    char *argv[] = {"syscall_testing", "--sticky-reload-child", (char *) what, NULL};
    pid_t pid;

    return posix_spawn(&pid, "/bin/syscall_testing", NULL, NULL, argv, NULL) == 0 ? pid : -1;
}

#if defined(CONFIG_INSTRUMENTATION) && (defined(__riscv) || defined(__aarch64__))
/* A maximum-size synthetic tree exercises the actual AVL primitive without
 * exhausting roottask's fixed heap. Its 248-byte stride approximates today's
 * fd-backed object; this fixture cannot assert the target-private object size.
 * These entries and mutex belong to this process, so timing is not production
 * mutex WCET. */
struct scan_max_entry {
    struct fdmem_index_node node;
    struct fdmem_key key;
    int32_t fd;
    unsigned char pad[180];
};

_Static_assert(sizeof(struct scan_max_entry) == 248, "synthetic entry stride");

static const struct scan_max_entry *scan_max_owner(const struct fdmem_index_node *node)
{
    return __containerof(node, struct scan_max_entry, node);
}

static int scan_max_prefix(const void *key, const struct fdmem_index_node *node)
{
    const struct scan_max_entry *a = key, *b = scan_max_owner(node);

    return fdmem_key_server_cmp(&a->key, &b->key);
}

static int scan_max_identity(const void *key, const struct fdmem_index_node *node)
{
    const struct scan_max_entry *a = key, *b = scan_max_owner(node);

    return fdmem_key_identity_cmp(&a->key, &b->key);
}

static int scan_max_compare(const struct fdmem_index_node *a, const struct fdmem_index_node *b)
{
    const struct scan_max_entry *left = scan_max_owner(a), *right = scan_max_owner(b);

    return fdmem_key_node_cmp(&left->key, left->fd, &right->key, right->fd);
}

static uint64_t scan_max_ticks(void)
{
    uint64_t ticks;

#ifdef __aarch64__
    __asm__ volatile("mrs %0, cntvct_el0" : "=r"(ticks) :: "memory");
#else
    __asm__ volatile("rdtime %0" : "=r"(ticks) :: "memory");
#endif
    return ticks;
}

static void test_fdmem_scan_synthetic_max(void)
{
    enum { MAX_NODES = ROOTTASK_VECTOR_MAX, REPEATS = 512, STEP_LIMIT = 32 };
    struct scan_max_entry *entries = calloc(MAX_NODES, sizeof *entries);
    struct fdmem_index_node *root = NULL;
    struct scan_max_entry cold = {.key = {.nd = 1}};
    struct scan_max_entry missing = {0};
    pthread_mutex_t mutex = PTHREAD_MUTEX_INITIALIZER;
    uint64_t max_cold = 0, max_identity = 0, min_empty = UINT64_MAX, max_empty = 0;
    uint64_t first_cold = 0, first_identity = 0, backwards = 0;
    unsigned cold_steps = 0, identity_steps = 0;
    volatile unsigned sink = 0;
    const struct fdmem_index_node *deepest;
    uint64_t frequency = SYSPAGE_ENTRY(qtime)->cycles_per_sec;
    int ok = 1;
    int mutex_rc = 0;
    const char *mutex_call = NULL;
    struct fdmem_key low = {.pid = INT32_MIN, .chid = INT32_MIN,
                            .mtime = INT64_MIN, .size = INT64_MIN};
    struct fdmem_key high = {.pid = INT32_MAX, .chid = INT32_MAX,
                             .mtime = INT64_MAX, .size = INT64_MAX};

    ok = fdmem_key_server_cmp(&low, &high) < 0 &&
         fdmem_key_server_cmp(&high, &low) > 0;
    low.pid = high.pid = 0;
    ok &= fdmem_key_server_cmp(&low, &high) < 0 &&
          fdmem_key_server_cmp(&high, &low) > 0;
    low.chid = high.chid = 0;
    ok &= fdmem_key_identity_cmp(&low, &high) < 0 &&
          fdmem_key_identity_cmp(&high, &low) > 0;
    low.mtime = high.mtime = 0;
    ok &= fdmem_key_identity_cmp(&low, &high) < 0 &&
          fdmem_key_identity_cmp(&high, &low) > 0 &&
          fdmem_key_node_cmp(&low, INT32_MIN, &low, INT32_MAX) < 0 &&
          fdmem_key_node_cmp(&low, INT32_MAX, &low, INT32_MIN) > 0;
    check(ok,
          "fdmem target comparator preserves signed order",
          "signed target key comparison failed");
    low = (struct fdmem_key) {0};
    high = (struct fdmem_key) {.nd = UINT32_MAX};
    ok = fdmem_key_server_cmp(&low, &high) < 0 &&
         fdmem_key_server_cmp(&high, &low) > 0;
    high.nd = 0;
    high.dev = UINT32_MAX;
    ok &= fdmem_key_identity_cmp(&low, &high) < 0 &&
          fdmem_key_identity_cmp(&high, &low) > 0;
    high.dev = 0;
    high.ino = UINT64_MAX;
    ok &= fdmem_key_identity_cmp(&low, &high) < 0 &&
          fdmem_key_identity_cmp(&high, &low) > 0;
    high.ino = 1ULL << 40;
    ok &= fdmem_key_identity_cmp(&low, &high) < 0 &&
          fdmem_key_identity_cmp(&high, &low) > 0;
    check(ok, "fdmem target comparator preserves unsigned order",
          "unsigned target key comparison failed");
    ok = 1;

    if (!entries) {
        test_fail("fdmem synthetic maximum fixture", "allocation failed");
        return;
    }
    for (unsigned i = 0; i < MAX_NODES; i++) {
        int inserted = 0;

        entries[i].key.nd = 2 * i;
        entries[i].key.ino = (uint64_t) i + 1;
        entries[i].fd = (int32_t) i;
        root = fdmem_index_insert(root, &entries[i].node, scan_max_compare, &inserted);
        if (!inserted) {
            ok = 0;
            break;
        }
    }
    if (!ok || !root || root->height > 22 || !frequency) {
        test_fail("fdmem synthetic maximum fixture", "insert or AVL height failed");
        goto max_out;
    }
    deepest = root;
    while (deepest->left || deepest->right) {
        if (fdmem_index_height(deepest->left) >= fdmem_index_height(deepest->right))
            deepest = deepest->left;
        else
            deepest = deepest->right;
    }
    missing = *scan_max_owner(deepest);
    cold.key.nd = missing.key.nd + 1; /* Distinct server immediately after this leaf. */
    missing.key.size = 1; /* Same server/dev/ino/mtime; a near miss at the deepest leaf. */
    {
        unsigned steps;

        if (fdmem_index_first(root, &entries[0], scan_max_identity, &steps) != &entries[0].node ||
            fdmem_index_first(root, &entries[MAX_NODES - 1], scan_max_identity, &steps) !=
                &entries[MAX_NODES - 1].node) {
            test_fail("fdmem synthetic maximum fixture", "identity hit failed");
            goto max_out;
        }
    }
    for (unsigned i = 0; i < REPEATS; i++) {
        uint64_t start, end, delta;

        /* Baseline two reads and a volatile sink operation with the mutex held.
         * Preemption can affect either maximum, so do not subtract maxima. */
        if ((mutex_rc = pthread_mutex_lock(&mutex)) != 0) {
            mutex_call = "lock";
            break;
        }
        start = scan_max_ticks();
        sink += 0;
        end = scan_max_ticks();
        if ((mutex_rc = pthread_mutex_unlock(&mutex)) != 0) {
            mutex_call = "unlock";
            break;
        }
        if (end < start)
            backwards++;
        delta = end >= start ? end - start : 0;
        if (delta < min_empty)
            min_empty = delta;
        if (delta > max_empty)
            max_empty = delta;
        if ((mutex_rc = pthread_mutex_lock(&mutex)) != 0) {
            mutex_call = "lock";
            break;
        }
        start = scan_max_ticks();
        if (fdmem_index_has_key(root, &cold, scan_max_prefix, &cold_steps))
            ok = 0;
        sink += cold_steps;
        end = scan_max_ticks();
        if ((mutex_rc = pthread_mutex_unlock(&mutex)) != 0) {
            mutex_call = "unlock";
            break;
        }
        if (end < start)
            backwards++;
        delta = end >= start ? end - start : 0;
        if (!i)
            first_cold = delta;
        if (delta > max_cold)
            max_cold = delta;
        if ((mutex_rc = pthread_mutex_lock(&mutex)) != 0) {
            mutex_call = "lock";
            break;
        }
        start = scan_max_ticks();
        if (fdmem_index_first(root, &missing, scan_max_identity, &identity_steps))
            ok = 0;
        sink += identity_steps;
        end = scan_max_ticks();
        if ((mutex_rc = pthread_mutex_unlock(&mutex)) != 0) {
            mutex_call = "unlock";
            break;
        }
        if (end < start)
            backwards++;
        delta = end >= start ? end - start : 0;
        if (!i)
            first_identity = delta;
        if (delta > max_identity)
            max_identity = delta;
    }
    if (mutex_call) {
        char detail[96];

        snprintf(detail, sizeof detail, "pthread_mutex_%s returned %d", mutex_call, mutex_rc);
        test_fail("fdmem synthetic maximum fixture", detail);
        goto max_out;
    }
    check(ok && !backwards && cold_steps == root->height && identity_steps == root->height &&
          cold_steps <= STEP_LIMIT && identity_steps <= STEP_LIMIT,
          "fdmem synthetic maximum lookup work is bounded", "lookup or step bound failed");
    printf("fdmem_scan_max: synthetic_nodes=%u node_bytes=%zu cold_steps=%u "
           "cold_first_ticks=%llu cold_max_ticks=%llu identity_steps=%u "
           "identity_first_ticks=%llu identity_max_ticks=%llu "
           "empty_min_ticks=%llu empty_max_ticks=%llu backwards=%llu "
           "ticks_per_sec=%llu repeats=%u\n",
           (unsigned) MAX_NODES, sizeof *entries, cold_steps,
           (unsigned long long) first_cold, (unsigned long long) max_cold, identity_steps,
           (unsigned long long) first_identity, (unsigned long long) max_identity,
           (unsigned long long) min_empty, (unsigned long long) max_empty,
           (unsigned long long) backwards, (unsigned long long) frequency, (unsigned) REPEATS);
max_out:
    (void) pthread_mutex_destroy(&mutex);
    free(entries);
}

enum {
    SCAN_SAMPLES, SCAN_STEPS, SCAN_MAX_VECTOR, SCAN_MAX_TICKS, SCAN_FREQUENCY,
    SCAN_MAPS, SCAN_MESSAGES, SCAN_MAX_NODES, SCAN_HEAP_USED, SCAN_HEAP_LARGEST,
    SCAN_TICKS, SCAN_VALID, SCAN_HEAP_SIZE, SCAN_HOLD_SEGMENTS, SCAN_HOLD_TICKS,
    SCAN_HOLD_MAX_TICKS, SCAN_HOLD_BACKWARDS, SCAN_HOLD_VALID, SCAN_OBJECT_PEAK,
    SCAN_ZOMBIE_PEAK, SCAN_KEY_COUNT
};

static int fdmem_scan_sample(int fd, const char *const *keys, long *out)
{
    return kstats_sample_valid(fd, keys, out, SCAN_KEY_COUNT, SCAN_VALID,
                               SCAN_HOLD_VALID);
}
#endif

/* A separate boot keeps the permanent vector high-water mark out of the suite
 * and soak. The second server has no mapping object when each probe starts. */
static void fdmem_scan_occupancy(unsigned target, bool saturation)
{
#if defined(CONFIG_INSTRUMENTATION) && (defined(__riscv) || defined(__aarch64__))
    const int drain_ms = saturation ? 30000 : 5000;
    /* The vector can grow by a large allocation between samples; keep a
     * margin above the hard stop for that cliff and the next few maps. */
    enum { SAMPLE_INTERVAL = 8, HEAP_RESERVE = 1024 * 1024,
           HEAP_HARD_RESERVE = 512 * 1024, FILL_TIMEOUT_S = 120 };
    static const char *const keys[] = {"mmapfd.precheck_samples", "mmapfd.precheck_steps",
        "mmapfd.precheck_max_vector", "mmapfd.precheck_max_ticks",
        "mmapfd.precheck_ticks_per_sec", "mmapfd.private_maps", "mmapfd.private_map_msgs",
        "mmapfd.precheck_max_nodes", "roottask.heap_used", "roottask.heap_largest",
        "mmapfd.precheck_ticks", "mmapfd.precheck_snapshot_valid", "roottask.heap_size",
        "mmapfd.hold_segments", "mmapfd.hold_ticks", "mmapfd.hold_max_ticks",
        "mmapfd.hold_clock_backwards", "mmapfd.hold_snapshot_valid",
        "mmapfd.object_peak", "mmapfd.zombie_peak"};
    _Static_assert(sizeof keys / sizeof keys[0] == SCAN_KEY_COUNT, "scan key count");
    struct sr_ctl *ctl;
    void **maps = calloc(target, sizeof *maps);
    long before[SCAN_KEY_COUNT], after[SCAN_KEY_COUNT];
    long heap_start = -1, heap_largest = -1, previous_largest = -1;
    long crossing_largest = -1;
    long max_drop = 0;
    pid_t server = -1, cold = -1;
    int fd = -1, cold_fd = -1, statsfd = -1;
    unsigned held = 0, filled = 0;
    void *probe = MAP_FAILED;
    char detail[160];
    const char *stop_reason = "cap";
    uint64_t deadline = 0;
    atomic_int wait_probe = ATOMIC_VAR_INIT(1);
    bool nonzero_rejected = !sr_wait_count_for(&wait_probe, 0, 20);

    atomic_store(&wait_probe, 0);
    check(nonzero_rejected && sr_wait_count_for(&wait_probe, 0, 20),
          "fdmem binding drain wait requires equality",
          "the drain wait accepted a live binding or refused zero");

    if (!maps) {
        test_fail("fdmem scan occupancy fixture", "mapping table allocation failed");
        return;
    }

    (void) shm_unlink(SR_CTL);
    ctl = sr_map_ctl(1);
    if (!ctl) {
        test_fail("fdmem scan occupancy fixture", "control allocation failed");
        (void) shm_unlink(SR_CTL);
        free(maps);
        return;
    }
    atomic_store(&ctl->plain, 1);
    atomic_store(&ctl->fresh, 1);
    atomic_store(&ctl->ident_mode, 1);
    server = sr_spawn("server");
    cold = sr_spawn("cold-server");
    if (server == -1 || cold == -1 || !test_wait_flag(&ctl->ready, 1, SR_WAIT_MS) ||
        !test_wait_flag(&ctl->cold_ready, 1, SR_WAIT_MS) ||
        (fd = open(SR_FILE, O_RDONLY)) < 0 ||
        (cold_fd = open(SR_COLD_FILE, O_RDONLY)) < 0 ||
        (statsfd = open("/sys/kstats", O_RDONLY | O_CLOEXEC)) < 0) {
        test_fail("fdmem scan occupancy fixture", "server or open failed");
        goto scan_out;
    }
    if (fdmem_scan_sample(statsfd, keys, before) != 0) {
        test_fail("fdmem scan occupancy fixture", "initial heap sample failed");
        goto scan_out;
    }
    heap_start = before[SCAN_HEAP_USED];
    if (saturation && before[SCAN_HEAP_SIZE] != 2097152) {
        test_fail("fdmem scan occupancy fixture", "capacity probe requires a 2 MiB roottask heap");
        goto scan_out;
    }
    if (saturation)
        deadline = test_mono_ns() + (uint64_t) FILL_TIMEOUT_S * 1000000000ULL;
    for (; held < target; held++) {
        if (saturation && held % SAMPLE_INTERVAL == 0) {
            if (fdmem_scan_sample(statsfd, keys, after) != 0) {
                test_fail("fdmem scan occupancy fixture", "heap sample failed");
                goto scan_out;
            }
            heap_largest = after[SCAN_HEAP_LARGEST];
            if (previous_largest >= 0 && previous_largest > heap_largest &&
                previous_largest - heap_largest > max_drop)
                max_drop = previous_largest - heap_largest;
            if (heap_largest < HEAP_RESERVE) {
                stop_reason = "reserve";
                crossing_largest = heap_largest;
                break;
            }
            previous_largest = heap_largest;
            if (test_mono_ns() >= deadline) {
                test_fail("fdmem scan occupancy fixture", "fill deadline expired");
                goto scan_out;
            }
        }
        atomic_store(&ctl->ino, (int) held + 1000);
        maps[held] = mmap(NULL, SR_PAGE, PROT_READ, MAP_PRIVATE, fd, 0);
        if (maps[held] == MAP_FAILED) {
            snprintf(detail, sizeof detail, "held=%u of %u errno=%d", held, target, errno);
            test_fail("fdmem scan occupancy fixture", detail);
            goto scan_out;
        }
    }
    if ((!saturation && held != target) || (saturation && held < 256)) {
        snprintf(detail, sizeof detail, "held=%u target=%u stop=%s", held, target, stop_reason);
        test_fail("fdmem scan occupancy fixture", detail);
        goto scan_out;
    }
    filled = held;
    if (saturation) {
        if (fdmem_scan_sample(statsfd, keys, after) != 0) {
            test_fail("fdmem scan occupancy fixture", "final heap sample failed");
            goto scan_out;
        }
        heap_largest = after[SCAN_HEAP_LARGEST];
        printf("fdmem_scan_fill: held=%u stop=%s heap_gauge_start=%ld heap_gauge_end=%ld "
               "heap_largest=%ld crossing_largest=%ld previous_largest=%ld "
               "max_drop_per_interval=%ld soft_reserve=%u "
               "hard_reserve=%u sample_interval=%u\n", held, stop_reason, heap_start,
               after[SCAN_HEAP_USED], heap_largest, crossing_largest, previous_largest, max_drop,
               (unsigned) HEAP_RESERVE,
               (unsigned) HEAP_HARD_RESERVE, (unsigned) SAMPLE_INTERVAL);
        if (strcmp(stop_reason, "reserve")) {
            test_fail("fdmem scan occupancy fixture", "map cap reached before reserve");
            goto scan_out;
        }
        if (heap_largest < HEAP_HARD_RESERVE) {
            test_fail("fdmem scan occupancy fixture", "hard reserve crossed");
            goto scan_out;
        }
    }
    check(atomic_load(&ctl->mapocbs) == (int) held,
          "fdmem dense fixture holds distinct mapping objects",
          "mapping binding count differs from held maps");
    if (fdmem_scan_sample(statsfd, keys, before) != 0 ||
        (probe = mmap(NULL, SR_PAGE, PROT_READ, MAP_PRIVATE, fd, 0)) == MAP_FAILED ||
        fdmem_scan_sample(statsfd, keys, after) != 0) {
        test_fail("fdmem indexed duplicate fixture", "mmap or counters failed");
        goto scan_out;
    }
    if (saturation && after[SCAN_HEAP_LARGEST] < HEAP_HARD_RESERVE) {
        test_fail("fdmem indexed duplicate fixture", "hard reserve crossed");
        goto scan_out;
    }
    snprintf(detail, sizeof detail, "maps=%ld msgs=%ld", after[SCAN_MAPS] - before[SCAN_MAPS],
             after[SCAN_MESSAGES] - before[SCAN_MESSAGES]);
    check(after[SCAN_MAPS] - before[SCAN_MAPS] == 1 && after[SCAN_MESSAGES] - before[SCAN_MESSAGES] == 1,
          "fdmem indexed duplicate costs one message", detail);
    (void) munmap(probe, SR_PAGE);
    probe = MAP_FAILED;
    /* Same inode and server with a changed identity component is distinct. */
    for (int component = 0; component < 3; component++) {
        static const char *const names[] = {
            "fdmem indexed changed mtime creates a separate object",
            "fdmem indexed changed device creates a separate object",
            "fdmem indexed changed size creates a separate object"};

        if (component == 0)
            atomic_store(&ctl->mtime, 1);
        else if (component == 1)
            atomic_store(&ctl->identity_dev, 0x4b87);
        else
            atomic_store(&ctl->size, 2 * SR_PAGE);
        if (saturation && (fdmem_scan_sample(statsfd, keys, after) != 0 ||
                           after[SCAN_HEAP_LARGEST] < HEAP_HARD_RESERVE)) {
            test_fail("fdmem indexed changed identity fixture", "heap reserve lost");
            goto scan_out;
        }
        if (fdmem_scan_sample(statsfd, keys, before) != 0 ||
            (probe = mmap(NULL, SR_PAGE, PROT_READ, MAP_PRIVATE, fd, 0)) == MAP_FAILED ||
            fdmem_scan_sample(statsfd, keys, after) != 0) {
            test_fail("fdmem indexed changed identity fixture", "mmap or counters failed");
            goto scan_out;
        }
        if (saturation && after[SCAN_HEAP_LARGEST] < HEAP_HARD_RESERVE) {
            test_fail("fdmem indexed changed identity fixture", "hard reserve crossed");
            goto scan_out;
        }
        snprintf(detail, sizeof detail, "maps=%ld msgs=%ld bindings=%d",
                 after[SCAN_MAPS] - before[SCAN_MAPS],
                 after[SCAN_MESSAGES] - before[SCAN_MESSAGES], atomic_load(&ctl->mapocbs));
        check(after[SCAN_MAPS] - before[SCAN_MAPS] == 1 &&
              after[SCAN_MESSAGES] - before[SCAN_MESSAGES] == 2 &&
              atomic_load(&ctl->mapocbs) == (int) held + 1, names[component], detail);
        (void) munmap(probe, SR_PAGE);
        probe = MAP_FAILED;
        atomic_store(&ctl->mtime, 0);
        atomic_store(&ctl->identity_dev, 0);
        atomic_store(&ctl->size, 0);
        if (!sr_wait_mapocbs_for(ctl, (int) held, drain_ms)) {
            test_fail("fdmem indexed changed identity cleanup", "mapping object did not drain");
            goto scan_out;
        }
    }
    for (int phase = 0; phase < 2; phase++) {
        int ident_before = atomic_load(&ctl->ident_calls);
        int calls_before = atomic_load(&ctl->mmap_calls);

        if (saturation && (fdmem_scan_sample(statsfd, keys, after) != 0 ||
                           after[SCAN_HEAP_LARGEST] < HEAP_HARD_RESERVE)) {
            test_fail("fdmem cold-server precheck", "heap reserve lost");
            goto scan_out;
        }
        if (fdmem_scan_sample(statsfd, keys, before) != 0 ||
            (probe = mmap(NULL, SR_PAGE, PROT_READ, MAP_PRIVATE, cold_fd, 0)) == MAP_FAILED ||
            fdmem_scan_sample(statsfd, keys, after) != 0) {
            test_fail("fdmem cold-server precheck", "mmap or counters failed");
            goto scan_out;
        }
        if (saturation && after[SCAN_HEAP_LARGEST] < HEAP_HARD_RESERVE) {
            test_fail("fdmem cold-server precheck", "hard reserve crossed");
            goto scan_out;
        }
        snprintf(detail, sizeof detail, "samples=%ld steps=%ld vector=%ld",
                 after[SCAN_SAMPLES] - before[SCAN_SAMPLES],
                 after[SCAN_STEPS] - before[SCAN_STEPS], after[SCAN_MAX_VECTOR]);
        check(atomic_load(&ctl->ident_calls) == ident_before &&
              atomic_load(&ctl->mmap_calls) == calls_before + 1 &&
              after[SCAN_SAMPLES] - before[SCAN_SAMPLES] == 1 &&
              after[SCAN_STEPS] - before[SCAN_STEPS] <= 32 &&
              after[SCAN_TICKS] >= before[SCAN_TICKS] &&
              after[SCAN_TICKS] - before[SCAN_TICKS] <= after[SCAN_MAX_TICKS] &&
              after[SCAN_HOLD_SEGMENTS] > before[SCAN_HOLD_SEGMENTS] &&
              after[SCAN_HOLD_TICKS] >= before[SCAN_HOLD_TICKS] &&
              after[SCAN_HOLD_MAX_TICKS] > 0 &&
              after[SCAN_HOLD_TICKS] >= after[SCAN_HOLD_MAX_TICKS] &&
              after[SCAN_HOLD_BACKWARDS] >= before[SCAN_HOLD_BACKWARDS] &&
              after[SCAN_OBJECT_PEAK] >= (long) filled &&
              after[SCAN_OBJECT_PEAK] >= before[SCAN_OBJECT_PEAK] &&
              after[SCAN_ZOMBIE_PEAK] >= before[SCAN_ZOMBIE_PEAK] &&
              (phase == 0 || after[SCAN_ZOMBIE_PEAK] > 0) &&
              after[SCAN_MAX_VECTOR] >= (long) filled &&
              after[SCAN_MAX_NODES] >= (long) filled && after[SCAN_FREQUENCY] > 0,
              phase ? "fdmem sparse cold-server precheck"
                    : "fdmem dense cold-server precheck", detail);
        printf("fdmem_scan: phase=%s held=%u steps=%ld vector_highwater=%ld "
               "node_highwater=%ld sample_ticks=%ld boot_max_ticks=%ld ticks_per_sec=%ld "
               "hold_segments=%ld hold_max_ticks=%ld hold_clock_backwards=%ld "
               "object_peak=%ld zombie_peak=%ld\n",
               phase ? "sparse" : "dense", held, after[SCAN_STEPS] - before[SCAN_STEPS],
               after[SCAN_MAX_VECTOR], after[SCAN_MAX_NODES],
               after[SCAN_TICKS] - before[SCAN_TICKS], after[SCAN_MAX_TICKS],
               after[SCAN_FREQUENCY],
               after[SCAN_HOLD_SEGMENTS], after[SCAN_HOLD_MAX_TICKS], after[SCAN_HOLD_BACKWARDS],
               after[SCAN_OBJECT_PEAK], after[SCAN_ZOMBIE_PEAK]);
        (void) munmap(probe, SR_PAGE);
        probe = MAP_FAILED;
        if (!sr_wait_count_for(&ctl->cold_mapocbs, 0, drain_ms)) {
            test_fail("fdmem cold-server cleanup", "mapping object did not drain");
            goto scan_out;
        }
        if (phase == 0) {
            for (unsigned i = 0; i + 1 < held; i++)
                (void) munmap(maps[i], SR_PAGE);
            maps[0] = maps[held - 1];
            held = 1;
            if (!sr_wait_mapocbs_for(ctl, 1, drain_ms)) {
                test_fail("fdmem sparse fixture", "mapping objects did not drain");
                goto scan_out;
            }
        }
    }
scan_out:
    if (probe != MAP_FAILED)
        (void) munmap(probe, SR_PAGE);
    while (held)
        (void) munmap(maps[--held], SR_PAGE);
    if (server != -1 && !sr_wait_mapocbs_for(ctl, 0, drain_ms))
        test_fail("fdmem scan cleanup", "mapping bindings did not drain");
    if (cold != -1 && !sr_wait_count_for(&ctl->cold_mapocbs, 0, drain_ms))
        test_fail("fdmem scan cleanup", "cold mapping bindings did not drain");
    if (fd >= 0)
        (void) close(fd);
    if (cold_fd >= 0)
        (void) close(cold_fd);
    if (statsfd >= 0)
        (void) close(statsfd);
    if (server != -1) {
        (void) kill(server, SIGKILL);
        (void) waitpid(server, NULL, 0);
    }
    if (cold != -1) {
        (void) kill(cold, SIGKILL);
        (void) waitpid(cold, NULL, 0);
    }
    (void) munmap(ctl, SR_PAGE);
    (void) shm_unlink(SR_CTL);
    free(maps);
    if (!saturation)
        test_fdmem_scan_synthetic_max();
#else
    (void) target;
    (void) saturation;
    test_skip("fdmem scan occupancy", "instrumentation disabled");
#endif
}

void test_fdmem_scan_occupancy(void)
{
    fdmem_scan_occupancy(256, false);
}

void test_fdmem_scan_saturation(void)
{
    fdmem_scan_occupancy(6000, true);
}

/* Exercise both a probe miss and a server which ignores the request flag.
 * Distinct synthetic inode values make the miss independent of cleaner timing.
 */
void test_mmap_ident_fallback(void)
{
    struct sr_ctl *ctl;
    pid_t server = -1;
    int fd = -1, calls, probes;
    void *first = MAP_FAILED, *second = MAP_FAILED, *third = MAP_FAILED;
    void *hit = MAP_FAILED, *legacy = MAP_FAILED;
    char detail[120];

    (void) shm_unlink(SR_CTL);
    ctl = sr_map_ctl(1);
    if (!ctl) {
        test_fail("mmap identity fallback fixture", "shared control allocation failed");
        return;
    }
    atomic_store(&ctl->plain, 1);
    atomic_store(&ctl->fresh, 1);
    atomic_store(&ctl->ident_mode, 1);
    atomic_store(&ctl->ino, 101);
    server = sr_spawn("server");
    if (server == -1 || !test_wait_flag(&ctl->ready, 1, SR_WAIT_MS) ||
        (fd = open(SR_FILE, O_RDONLY)) == -1 ||
        (first = mmap(NULL, SR_PAGE, PROT_READ, MAP_PRIVATE, fd, 0)) == MAP_FAILED) {
        test_fail("mmap identity fallback fixture", "server or initial map failed");
        goto out_ident;
    }
    atomic_store(&ctl->ino, 102);
    calls = atomic_load(&ctl->mmap_calls);
    probes = atomic_load(&ctl->ident_calls);
    second = mmap(NULL, SR_PAGE, PROT_READ, MAP_PRIVATE, fd, 0);
    snprintf(detail, sizeof detail, "calls=%d probes=%d mapocbs=%d",
             atomic_load(&ctl->mmap_calls) - calls, atomic_load(&ctl->ident_calls) - probes,
             atomic_load(&ctl->mapocbs));
    check(second != MAP_FAILED && atomic_load(&ctl->mmap_calls) - calls == 2 &&
          atomic_load(&ctl->ident_calls) - probes == 1 && atomic_load(&ctl->mapocbs) == 2,
          "mmap identity probe miss binds the new file", detail);
    if (second == MAP_FAILED)
        goto out_ident;
    calls = atomic_load(&ctl->mmap_calls);
    probes = atomic_load(&ctl->ident_calls);
    hit = mmap(NULL, SR_PAGE, PROT_READ, MAP_PRIVATE, fd, 0);
    snprintf(detail, sizeof detail, "calls=%d probes=%d mapocbs=%d",
             atomic_load(&ctl->mmap_calls) - calls, atomic_load(&ctl->ident_calls) - probes,
             atomic_load(&ctl->mapocbs));
    check(hit != MAP_FAILED && atomic_load(&ctl->mmap_calls) - calls == 1 &&
          atomic_load(&ctl->ident_calls) - probes == 1 && atomic_load(&ctl->mapocbs) == 2,
          "mmap identity probe reuses an existing object", detail);
    atomic_store(&ctl->ident_mode, 2);
    calls = atomic_load(&ctl->mmap_calls);
    probes = atomic_load(&ctl->ident_calls);
    third = mmap(NULL, SR_PAGE, PROT_READ, MAP_PRIVATE, fd, 0);
    if (third != MAP_FAILED)
        (void) sr_wait_mapocbs_for(ctl, 2, 5000);
    snprintf(detail, sizeof detail, "calls=%d probes=%d mapocbs=%d",
             atomic_load(&ctl->mmap_calls) - calls, atomic_load(&ctl->ident_calls) - probes,
             atomic_load(&ctl->mapocbs));
    check(third != MAP_FAILED && atomic_load(&ctl->mmap_calls) - calls == 1 &&
          atomic_load(&ctl->ident_calls) - probes == 1 &&
          atomic_load(&ctl->mapocbs) == 2,
          "mmap identity request tolerates an ignoring server",
          detail);
    /* This legacy server has no mount-flags devctl, so fstat alone cannot
     * establish that its mapping is shareable. */
    atomic_store(&ctl->ident_mode, 3);
    calls = atomic_load(&ctl->mmap_calls);
    probes = atomic_load(&ctl->ident_calls);
    legacy = mmap(NULL, SR_PAGE, PROT_READ, MAP_PRIVATE, fd, 0);
    snprintf(detail, sizeof detail, "calls=%d probes=%d mapocbs=%d",
             atomic_load(&ctl->mmap_calls) - calls, atomic_load(&ctl->ident_calls) - probes,
             atomic_load(&ctl->mapocbs));
    check(legacy != MAP_FAILED && atomic_load(&ctl->mmap_calls) - calls == 1 &&
          atomic_load(&ctl->ident_calls) - probes == 1 && atomic_load(&ctl->mapocbs) == 3,
          "mmap identity request tolerates a legacy server",
          detail);
out_ident:
    if (legacy != MAP_FAILED)
        (void) munmap(legacy, SR_PAGE);
    if (hit != MAP_FAILED)
        (void) munmap(hit, SR_PAGE);
    if (third != MAP_FAILED)
        (void) munmap(third, SR_PAGE);
    if (second != MAP_FAILED)
        (void) munmap(second, SR_PAGE);
    if (first != MAP_FAILED)
        (void) munmap(first, SR_PAGE);
    if (fd != -1)
        (void) close(fd);
    if (server != -1) {
        if (first != MAP_FAILED)
            check(sr_wait_mapocbs_for(ctl, 0, 5000),
                  "mmap identity fallback releases mapping bindings",
                  "mapping OCBs did not drain while the server was alive");
        (void) kill(server, SIGKILL);
        (void) waitpid(server, NULL, 0);
    }
    (void) munmap(ctl, SR_PAGE);
    (void) shm_unlink(SR_CTL);
}

/* A server's _IO_MMAP reply names a connection of roottask's. Roottask must take
 * a name other than the request's own only when an object already holds it and
 * it leads to that server's channel. Another server holds a file here; the first
 * server, which has bound nothing, answers with each connection id in turn. A
 * map that reads the other server's byte got that file through the first
 * server's name for it. The name that is the request's own connection is the
 * server's ordinary reply and fails differently here, which the detail records.
 */
void test_mmap_reply_foreign_coid(void)
{
    enum { COID_MAX = 512 };
    struct sr_ctl *ctl;
    pid_t server = -1, cold = -1;
    void *held = MAP_FAILED;
    int fd = -1, cold_fd = -1, foreign = 0, refused = 0, mapped = 0;
    int odd_coid = 0, odd_errno = 0;
    char detail[96];

    (void) shm_unlink(SR_CTL);
    ctl = sr_map_ctl(1);
    if (!ctl) {
        test_fail("mmap reply foreign id fixture", "shared control allocation failed");
        return;
    }
    atomic_store(&ctl->plain, 1);
    atomic_store(&ctl->version, 'A');
    atomic_store(&ctl->cold_version, 'B');
    server = sr_spawn("server");
    cold = sr_spawn("cold-server");
    if (server == -1 || cold == -1 || !test_wait_flag(&ctl->ready, 1, SR_WAIT_MS) ||
        !test_wait_flag(&ctl->cold_ready, 1, SR_WAIT_MS) ||
        (fd = open(SR_FILE, O_RDONLY)) == -1 ||
        (cold_fd = open(SR_COLD_FILE, O_RDONLY)) == -1 ||
        (held = mmap(NULL, SR_PAGE, PROT_READ, MAP_SHARED, cold_fd, 0)) == MAP_FAILED) {
        test_fail("mmap reply foreign id fixture", "servers or the held map failed");
        goto out_foreign;
    }
    for (int coid = 1; coid <= COID_MAX && !foreign; coid++) {
        volatile unsigned char *p;

        atomic_store(&ctl->foreign, coid);
        errno = 0;
        p = mmap(NULL, SR_PAGE, PROT_READ, MAP_SHARED, fd, 0);
        if (p == MAP_FAILED) {
            if (errno == EBADF)
                refused++;
            else if (!odd_errno) {
                odd_coid = coid;
                odd_errno = errno;
            }
            continue;
        }
        mapped++;
        foreign = p[0] == 'B';
        (void) munmap((void *) p, SR_PAGE);
    }
    snprintf(detail, sizeof detail, "foreign=%d refused=%d (coid %d errno %d) mapped=%d",
             foreign, refused, odd_coid, odd_errno, mapped);
    /* Nearly every id is nobody's: those must fail with EBADF. A few ids belong
     * to roottask's own objects and fail with another errno.
     */
    check(!foreign && refused >= COID_MAX - 8,
          "mmap refuses a reply naming another server's connection", detail);
out_foreign:
    atomic_store(&ctl->foreign, 0);
    if (held != MAP_FAILED)
        (void) munmap(held, SR_PAGE);
    if (cold_fd != -1)
        (void) close(cold_fd);
    if (fd != -1)
        (void) close(fd);
    if (cold != -1) {
        (void) kill(cold, SIGKILL);
        (void) test_waitpid(cold, NULL);
    }
    if (server != -1) {
        (void) kill(server, SIGKILL);
        (void) test_waitpid(server, NULL);
    }
    (void) munmap(ctl, SR_PAGE);
    (void) shm_unlink(SR_CTL);
}

/* The range test keeps at least one map alive until stop, so the server's
 * cached mapping connection remains valid for every _IO_MMAP in that test. */
static struct sr_ctl *sr_range_ctl;
static pid_t sr_range_pid = -1;

int sticky_range_start(void)
{
    (void) shm_unlink(SR_CTL);
    sr_range_ctl = sr_map_ctl(1);
    if (!sr_range_ctl)
        return -1;
    atomic_store(&sr_range_ctl->plain, 1);
    atomic_store(&sr_range_ctl->mtime, 1000);
    atomic_store(&sr_range_ctl->version, 'A');
    sr_range_pid = sr_spawn("range-server");
    if (sr_range_pid == -1 ||
        !test_wait_flag(&sr_range_ctl->ready, 1, SR_WAIT_MS))
        return -1;
    return open(SR_FILE, O_RDONLY);
}

/* Run one of the range file's children above. */
pid_t sticky_range_child(const char *what)
{
    return sr_spawn(what);
}

/* Whether the child has said it is ready; and tell it to go on. */
bool sticky_range_child_ready(void)
{
    return sr_range_ctl &&
           test_wait_flag(&sr_range_ctl->held, 1, SR_WAIT_MS) != 0;
}

void sticky_range_child_go(void)
{
    if (sr_range_ctl)
        atomic_store(&sr_range_ctl->go, 1);
}

/* Have the server report a size of INT64_MAX (1) or -1 (2); 0 for its own. */
void sticky_range_huge(int mode)
{
    if (sr_range_ctl)
        atomic_store(&sr_range_ctl->huge, mode);
}

/* Have the server report a size of this many pages, more than it has bytes for;
 * 0 for its own.
 */
void sticky_range_pages(int pages)
{
    if (sr_range_ctl)
        atomic_store(&sr_range_ctl->pages, pages);
}

/* The reads the server was asked for. */
int sticky_range_reads(void)
{
    return sr_range_ctl ? atomic_load(&sr_range_ctl->reads) : -1;
}

/* The stats the server has answered. */
int sticky_range_stats(void)
{
    return sr_range_ctl ? atomic_load(&sr_range_ctl->stats) : -1;
}

/* Answer after more stats and fail the ones from then on with err; 0 for none
 * to fail.
 */
void sticky_range_stat_fail(int err, int after)
{
    if (!sr_range_ctl)
        return;
    atomic_store(&sr_range_ctl->statfail, 0);
    atomic_store(&sr_range_ctl->stat_pass, after);
    atomic_store(&sr_range_ctl->statfail, err);
}

/* Change the inode the range server's file reports; call it before an mmap. */
void sticky_range_ino(int ino)
{
    if (sr_range_ctl)
        atomic_store(&sr_range_ctl->ino, ino);
}

/* Hold one stat, the next after skip others, once its answer is taken, for at
 * most ms (0 lets it go), and whether one is held.
 */
void sticky_range_stat_hold(int ms, int skip)
{
    if (!sr_range_ctl)
        return;
    if (ms) {
        atomic_store(&sr_range_ctl->stat_skip, skip);
        atomic_store(&sr_range_ctl->stat_held, 0);
    }
    atomic_store(&sr_range_ctl->stat_hold, ms);
}

int sticky_range_stat_held(void)
{
    return sr_range_ctl ? atomic_load(&sr_range_ctl->stat_held) : 0;
}

/* Truncate the range server's file to nothing. */
void sticky_range_empty(void)
{
    if (sr_range_ctl)
        atomic_store(&sr_range_ctl->size, -1);
}

/* Have reads from an offset on fail; 0 for none. */
/* Hold a read from offset from (0 lets it go), and whether one is held. */
void sticky_range_read_hold(int from)
{
    if (!sr_range_ctl)
        return;
    if (from)
        atomic_store(&sr_range_ctl->read_held, 0);
    atomic_store(&sr_range_ctl->read_hold, from);
}

int sticky_range_read_held(void)
{
    return sr_range_ctl ? atomic_load(&sr_range_ctl->read_held) : 0;
}

/* Have each read from an offset on give one byte, ms late; 0 for none. */
void sticky_range_read_trickle(int ms, int from)
{
    if (!sr_range_ctl)
        return;
    atomic_store(&sr_range_ctl->trickle_from, from);
    atomic_store(&sr_range_ctl->trickle_ms, ms);
}

/* Have each read give 1 KiB at most, ms late for a whole one: slow, and steady
 * whatever the size of the reads. 0 ends it.
 */
void sticky_range_read_pace(int ms)
{
    if (sr_range_ctl)
        atomic_store(&sr_range_ctl->pace_ms, ms);
}

/* Have the server map and unmap memory of its own for each write it serves. */
void sticky_range_write_maps(bool on)
{
    if (sr_range_ctl)
        atomic_store(&sr_range_ctl->write_maps, on);
}

/* Whether the child runs the image it has put in its place. */
bool sticky_range_child_execed(void)
{
    return sr_range_ctl &&
           test_wait_flag(&sr_range_ctl->held, 2, SR_WAIT_MS) != 0;
}

void sticky_range_read_fail(int from)
{
    if (sr_range_ctl)
        atomic_store(&sr_range_ctl->read_fail, from);
}

/* Have each read give this many bytes and then name memory that is not there;
 * 0 for none.
 */
void sticky_range_read_fault(int bytes)
{
    if (sr_range_ctl)
        atomic_store(&sr_range_ctl->read_fault, bytes);
}

/* Have each read's reply fail on its second entry, which the first entry's
 * bytes spoil when the reply buffer begins with the vector returned here,
 * *size bytes of memory the server shares; NULL turns it off.
 */
void *sticky_range_read_bad_entry(size_t *size)
{
    if (!sr_range_ctl)
        return NULL;
    atomic_store(&sr_range_ctl->bad_entry, size != NULL);
    if (!size)
        return NULL;
    *size = sizeof sr_range_ctl->vector;
    return sr_range_ctl->vector;
}

/* Have each read from an offset on give this many bytes fewer than it claims.
 */
void sticky_range_read_short(int bytes, int from)
{
    if (sr_range_ctl) {
        atomic_store(&sr_range_ctl->short_from, from);
        atomic_store(&sr_range_ctl->read_short, bytes);
    }
}

/* Change the size the range server reports and reads to, from 4 pages. */
void sticky_range_size(size_t bytes)
{
    if (sr_range_ctl)
        atomic_store(&sr_range_ctl->size, (int) bytes);
}

/* Change the byte the range server's reads return. */
void sticky_range_version(int version)
{
    if (sr_range_ctl)
        atomic_store(&sr_range_ctl->version, version);
}

/* Make the file keep what is written to it, starting from all 'A', and count
 * the writes from here on. Call it before the file is first read.
 */
void sticky_range_store(void)
{
    if (!sr_range_ctl)
        return;
    atomic_store(&sr_range_ctl->writes, 0);
    atomic_store(&sr_range_ctl->write_end, 0);
    atomic_store(&sr_range_ctl->stored, 1);
}

/* Have the file refuse every write from here on (EROFS), as one not stored. */
void sticky_range_refuse_writes(void)
{
    if (sr_range_ctl)
        atomic_store(&sr_range_ctl->stored, 0);
}

/* The writes the file has taken, and the byte past the furthest one. */
void sticky_range_written(int *writes, int *end)
{
    *writes = sr_range_ctl ? atomic_load(&sr_range_ctl->writes) : -1;
    *end = sr_range_ctl ? atomic_load(&sr_range_ctl->write_end) : -1;
}

/* Have each read claim extra bytes beyond those it was asked for. */
void sticky_range_read_claim(int extra)
{
    if (sr_range_ctl)
        atomic_store(&sr_range_ctl->read_claim, extra);
}

/* Hold the next write, once taken, or the next sync, for at most ms (0 lets it
 * go), and whether one is held.
 */
void sticky_range_write_hold(int ms)
{
    if (!sr_range_ctl)
        return;
    if (ms)
        atomic_store(&sr_range_ctl->write_held, 0);
    atomic_store(&sr_range_ctl->write_hold, ms);
}

int sticky_range_write_held(void)
{
    return sr_range_ctl ? atomic_load(&sr_range_ctl->write_held) : 0;
}

void sticky_range_sync_hold(int ms)
{
    if (!sr_range_ctl)
        return;
    if (ms)
        atomic_store(&sr_range_ctl->sync_held, 0);
    atomic_store(&sr_range_ctl->sync_hold, ms);
}

int sticky_range_sync_held(void)
{
    return sr_range_ctl ? atomic_load(&sr_range_ctl->sync_held) : 0;
}

/* Have each write claim extra bytes beyond those it took. */
void sticky_range_claim(int extra)
{
    if (sr_range_ctl)
        atomic_store(&sr_range_ctl->claim, extra);
}

/* Change the mtime the range server's file reports. */
void sticky_range_mtime(int mtime)
{
    if (sr_range_ctl)
        atomic_store(&sr_range_ctl->mtime, mtime);
}

void sticky_range_stop(void)
{
    if (sr_range_pid != -1) {
        (void) kill(sr_range_pid, SIGKILL);
        (void) waitpid(sr_range_pid, NULL, 0);
        sr_range_pid = -1;
    }
    if (sr_range_ctl) {
        (void) munmap(sr_range_ctl, SR_PAGE);
        sr_range_ctl = NULL;
    }
    (void) shm_unlink(SR_CTL);
}

/* Where the connections that soul.connect.used counts are, as far as this
 * process can tell: its own, roottask's (one per mapped-file object among
 * them), and those of every other process.
 */
struct sr_conns {
    long used;     /* soul.connect.used */
    long own;      /* connections of this process */
    long root;     /* roottask.connections */
    long objects;  /* mmapfd.objects */
    long zombies;  /* mmapfd.zombies */
    long stale;    /* roottask.connections_stale */
};

static long sr_own_connections(void)
{
    long n = 0;
    int coid = 0;

    /* connect_server_info finds the next connection at or after coid, the fd
     * ones first and then the side channels; without an info buffer it skips
     * a connection whose channel is gone.
     */
    for (int r; (r = connect_server_info(0, (uint64_t) coid, NULL)) != -1; coid = r + 1)
        n++;
    return n;
}

static void sr_sample(struct sr_conns *c)
{
    static const char *const keys[] = {
        "soul.connect.used", "roottask.connections", "mmapfd.objects",
        "mmapfd.zombies", "roottask.connections_stale"};
    long v[5] = {-1, -1, -1, -1, -1};

    c->own = sr_own_connections();
    /* One snapshot outside a soak census, which holds connections while it
     * runs; -1 throughout when it cannot be taken.
     */
    if (kstats_quiet(-1, keys, v, 5) != 0)
        v[0] = v[1] = v[2] = v[3] = v[4] = -1;
    c->used = v[0];
    c->root = v[1];
    c->objects = v[2];
    c->zombies = v[3];
    c->stale = v[4];
}

/* The fd connections of every process /proc lists, for naming who holds a
 * connection the gauges cannot attribute. Side channels do not show in
 * /proc/<pid>/fd, so a holder that gained only one of those is named only if
 * it is a process the baseline did not list.
 */
#define SR_PROCS 64

struct sr_census {
    int n;        /* processes listed, at most SR_PROCS */
    int complete; /* /proc was read, listed at most SR_PROCS, no soak census */
    struct {
        pid_t pid;
        int fds; /* -2 when the walk of /proc/<pid>/fd failed */
    } p[SR_PROCS];
};

static void sr_census(struct sr_census *c)
{
    /* A soak census holds connections while it runs, as sr_sample allows. */
    const _Atomic uint64_t *seq = soak_census_seq();
    uint64_t s0 = seq ? atomic_load(seq) : 0;
    DIR *d = opendir("/proc");
    struct dirent *de;

    c->n = 0;
    c->complete = d != NULL;
    if (!d)
        return;
    for (errno = 0; (de = readdir(d)); errno = 0) {
        char path[48];
        struct dirent *fde;
        DIR *fdd;
        int fds = 0;

        if (de->d_name[0] < '0' || de->d_name[0] > '9')
            continue;
        if (c->n == SR_PROCS) {
            c->complete = 0;
            break;
        }
        snprintf(path, sizeof path, "/proc/%s/fd", de->d_name);
        if (!(fdd = opendir(path))) {
            /* Gone if it exited during the walk; any other error loses it. */
            if (errno != ENOENT && errno != ESRCH)
                c->complete = 0;
            continue;
        }
        for (errno = 0; (fde = readdir(fdd)); errno = 0)
            fds += fde->d_name[0] != '.';
        if (errno) {
            fds = -2;
            c->complete = 0;
        }
        (void) closedir(fdd);
        c->p[c->n].pid = (pid_t) atoi(de->d_name);
        c->p[c->n++].fds = fds;
    }
    if (errno)
        c->complete = 0;
    (void) closedir(d);
    /* One that overlapped the walk may have shown its fds as gained. */
    if (seq && ((s0 & 1) || atomic_load(seq) != s0))
        c->complete = 0;
}

/* Append to buf each process of b that holds more fds than in a, or that a did
 * not list, as " pid:name +n" (" new" for the latter), and say so when either
 * walk was incomplete: a process may then be missed, or called new wrongly.
 */
static void sr_census_diff(char *buf, size_t len, const struct sr_census *a,
                           const struct sr_census *b)
{
    size_t at = strlen(buf);
    int named = 0, n;

    /* The caveat first, so a list cut short by len cannot drop it. */
    if ((!a->complete || !b->complete) && at < len) {
        n = snprintf(buf + at, len - at, "; census incomplete");
        at += n > 0 ? (size_t) n : 0;
    }
    for (int i = 0; i < b->n && at < len; i++) {
        int was = -1, fd;
        char path[48], name[32] = "?";
        ssize_t got;

        for (int j = 0; j < a->n; j++)
            if (a->p[j].pid == b->p[i].pid) {
                was = a->p[j].fds;
                break;
            }
        /* -2: a count the walk could not finish, so nothing to compare. */
        if (was == -2 || b->p[i].fds == -2 || was >= b->p[i].fds)
            continue;
        snprintf(path, sizeof path, "/proc/%d/name", (int) b->p[i].pid);
        if ((fd = open(path, O_RDONLY)) >= 0) {
            if ((got = read(fd, name, sizeof name - 1)) > 0)
                name[got - (name[got - 1] == '\n')] = '\0';
            (void) close(fd);
        }
        n = snprintf(buf + at, len - at, "%s %d:%s +%d%s", named ? "," : "; fds gained:",
                     (int) b->p[i].pid, name, b->p[i].fds - (was < 0 ? 0 : was),
                     was < 0 ? " new" : "");
        at += n > 0 ? (size_t) n : 0;
        named = 1;
    }
    if (!named && at < len)
        snprintf(buf + at, len - at, "; no process gained an fd");
}

/* Whether b holds more than a anywhere, or a gauge could not be read. */
static int sr_kept(const struct sr_conns *a, const struct sr_conns *b)
{
    return b->used < 0 || b->root < 0 || b->objects < 0 || b->used > a->used ||
           b->own > a->own || b->root > a->root || b->objects > a->objects;
}

/* Name the owners of a difference in soul.connect.used between two samples.
 * The per-owner counts are connection ids and soul.connect.used counts
 * connection objects, which two ids can share, and the samples are not taken at
 * one instant, so the remainder names no owner: it is what the own and roottask
 * ids do not account for, most often another process, not certainly.
 */
static void sr_attribute(char *buf, size_t len, const struct sr_conns *a, const struct sr_conns *b)
{
    long used = b->used - a->used, own = b->own - a->own, root = b->root - a->root;

    snprintf(buf, len,
             "soul.connect.used %ld -> %ld; own %+ld, roottask %+ld (mmapfd.objects %+ld, "
             "zombies %ld -> %ld), roottask to a dead server %+ld, not in own or roottask ids %+ld",
             a->used, b->used, own, root, b->objects - a->objects, a->zombies, b->zombies,
             b->stale - a->stale, used - own - root - (b->stale - a->stale));
}

void test_sticky_reload(void)
{
    struct sr_ctl *ctl;
    pid_t server = -1, holder = -1;
    char detail[640];
    struct sr_conns conn0, conn1;
    struct sr_census census0, census1;
    int status = 0;
    int fd;
    int clear_complete = 0;

    (void) shm_unlink(SR_CTL);
    if (!(ctl = sr_map_ctl(1))) {
        snprintf(detail, sizeof detail, "control errno %d", errno);
        test_fail("sticky reload fixture", detail);
        return;
    }
    atomic_store(&ctl->mtime, 1000);
    atomic_store(&ctl->version, 'A');
    /* Zombies earlier tests left are freed within a few seconds; let them
     * go first, so the baseline does not fall under the test.
     */
    for (int i = 0; i < 250 && kstats_value("mmapfd.zombies") > 0; i++)
        sleep_ms(20);
    /* Before the gauges: the walk's own connections are closed by then. */
    sr_census(&census0);
    sr_sample(&conn0);

    server = sr_spawn("server");
    if (server == -1 || !test_wait_flag(&ctl->ready, 1, SR_WAIT_MS)) {
        test_fail("sticky reload fixture", "the file server did not start");
        goto out;
    }
    holder = sr_spawn("hold");
    if (holder == -1 || !test_wait_flag(&ctl->held, 1, SR_WAIT_MS)) {
        test_fail("sticky reload fixture", "the holder did not map the file");
        goto out;
    }

    /* The file changes; the next mmap of it reloads the shared object. */
    atomic_store(&ctl->version, 'B');
    atomic_store(&ctl->mtime, 1001);
    fd = open(SR_FILE, O_RDONLY);
    if (fd == -1) {
        snprintf(detail, sizeof detail, "open errno %d", errno);
        test_fail("sticky reload remap", detail);
        goto out;
    }
    {
        void *p = mmap(NULL, SR_PAGE, PROT_READ, MAP_SHARED, fd, 0);
        int map_errno = errno;

        (void) close(fd);
        if (p == MAP_FAILED) {
            snprintf(detail, sizeof detail, "mmap errno %d", map_errno);
            test_fail("sticky reload remap", detail);
            goto out;
        }
        check(((volatile unsigned char *) p)[0] == 'B', "sticky reload new mapping sees the reload",
              "a mapping made after the file changed must read the new content");
        (void) munmap(p, SR_PAGE);
    }

    /* And again, many times, under the holder's loads. */
    for (int i = 0; i < SR_RELOADS; ++i) {
        void *p = MAP_FAILED;

        atomic_store(&ctl->version, i & 1 ? 'B' : 'A');
        atomic_store(&ctl->mtime, 1002 + i);
        fd = open(SR_FILE, O_RDONLY);
        if (fd != -1) {
            p = mmap(NULL, SR_PAGE, PROT_READ, MAP_SHARED, fd, 0);
            (void) close(fd);
        }
        if (p == MAP_FAILED) {
            snprintf(detail, sizeof detail, "reload %d: errno %d", i, errno);
            test_fail("sticky reload remap", detail);
            goto out;
        }
        (void) munmap(p, SR_PAGE);
    }

    atomic_store(&ctl->go, 1);
    (void) waitpid(holder, &status, 0);
    holder = -1;
    snprintf(detail, sizeof detail, "holder status %#x, read %#x", status,
             (unsigned) atomic_load(&ctl->seen));
    check(WIFEXITED(status) && WEXITSTATUS(status) == 0 && atomic_load(&ctl->seen) == 'B',
          "sticky reload existing mapping reads the reloaded page", detail);

    /* No longer sticky: the last unmap lets the object go at once. */
    atomic_store(&ctl->plain, 1);
    fd = open(SR_FILE, O_RDONLY);
    if (fd == -1) {
        snprintf(detail, sizeof detail, "open errno %d", errno);
        test_fail("sticky reload clear sticky fixture", detail);
    } else {
        void *p = mmap(NULL, SR_PAGE, PROT_READ, MAP_SHARED, fd, 0);
        int map_errno = errno;

        (void) close(fd);
        if (p == MAP_FAILED) {
            snprintf(detail, sizeof detail, "mmap errno %d", map_errno);
            test_fail("sticky reload clear sticky fixture", detail);
        } else if (munmap(p, SR_PAGE) == -1) {
            snprintf(detail, sizeof detail, "munmap errno %d", errno);
            test_fail("sticky reload clear sticky fixture", detail);
        } else {
            clear_complete = 1;
        }
    }

out:
    if (holder != -1) {
        (void) kill(holder, SIGKILL);
        (void) waitpid(holder, NULL, 0);
    }
    if (server != -1) {
        (void) kill(server, SIGKILL);
        (void) waitpid(server, NULL, 0);
    }
    (void) munmap(ctl, SR_PAGE);
    (void) shm_unlink(SR_CTL);

    if (!clear_complete)
        return;

    /* Nothing of the test outlives it: roottask's object, and its connection
     * to the server, go with the last mapping once the file is not sticky.
     */
    /* Every count back at its baseline or below: a zombie left before the
     * baseline that the cleaner frees meanwhile lowers them. A difference is
     * named by owner; roottask.connections leaves out connections whose
     * channel is gone, so a roottask connection to the dead server shows
     * only in soul.connect.used and under other processes.
     */
    for (int i = 0; i < 250; i++) {
        sr_sample(&conn1);
        if (!sr_kept(&conn0, &conn1))
            break;
        sleep_ms(20);
    }
    sr_attribute(detail, sizeof detail, &conn0, &conn1);
    if (sr_kept(&conn0, &conn1)) {
        sr_census(&census1);
        sr_census_diff(detail, sizeof detail, &census0, &census1);
    }
    check(conn0.used >= 0 && conn0.root >= 0 && conn0.objects >= 0 && !sr_kept(&conn0, &conn1),
          "sticky reload leaves no connection behind", detail);
}

/* Map one page of the file and unmap it again: the last unmap makes roottask's
 * object a zombie and requests a cleaner pass. 0 on success.
 */
static int sr_map_unmap(void)
{
    int fd = open(SR_FILE, O_RDONLY);
    void *p;

    if (fd == -1)
        return -1;
    p = mmap(NULL, SR_PAGE, PROT_READ, MAP_SHARED, fd, 0);
    int map_errno = errno;

    (void) close(fd);
    if (p == MAP_FAILED) {
        errno = map_errno;
        return -1;
    }
    return munmap(p, SR_PAGE);
}

/* Wait, for ms milliseconds at most, until the kstats gauge key is want. */
static int sr_wait_kstat(const char *key, long want, int ms)
{
    for (int i = 0; i < ms / 10; i++) {
        if (kstats_value(key) == want)
            return 1;
        sleep_ms(10);
    }
    return kstats_value(key) == want;
}

#define sr_wait_objects(want, ms) sr_wait_kstat("mmapfd.objects", (want), (ms))

#define SR_WINDOW_MS 1500

/* sticky_cleaner_window: a request that reaches the mapped-file cleaner after
 * its pass has walked the list, and before the pass lets the cleaner go, is
 * sent on to a pass of its own.
 *
 * The pass then running takes no second call, so the request is that pass's
 * to serve. Leaving it to the stale timer is not enough: the timer is armed
 * for the earliest zombie the walk left, here a sticky one minutes away. A
 * CONFIG_DEBUG_INJECT roottask holds a pass in that window
 * (PGRP_WINDOW_FDMEM_RELEASE); the test makes a zombie inside it and needs it
 * gone within a few seconds, with the cleaner counting one handoff and no
 * request left without a call.
 * Return value: TC_EXIT_SKIP when roottask has no such window, else 0.
 */
int test_sticky_cleaner_window(void)
{
    struct sr_ctl *ctl;
    pid_t server = -1;
    char detail[160];
    long objects0 = -1, handoffs0, stranded0, handoffs, stranded;
    int held = 0, inside = 0, freed = 0, ret = 0;

    (void) shm_unlink(SR_CTL);
    if (!(ctl = sr_map_ctl(1))) {
        test_fail("sticky cleaner window fixture", "no control page");
        return 0;
    }
    atomic_store(&ctl->mtime, 1000);
    atomic_store(&ctl->version, 'A');
    server = sr_spawn("server");
    if (server == -1 || !test_wait_flag(&ctl->ready, 1, SR_WAIT_MS)) {
        test_fail("sticky cleaner window fixture", "the file server did not start");
        goto out;
    }
    /* Zombies earlier tests left would be freed under the counts below, and
     * the sticky zombie's would then read as missing.
     */
    if (!sr_wait_kstat("mmapfd.zombies", 0, 5000)) {
        snprintf(detail, sizeof detail, "mmapfd.zombies %ld left by earlier tests",
                 kstats_value("mmapfd.zombies"));
        test_fail("sticky cleaner window fixture", detail);
        goto out;
    }
    /* The cleaner counts a zombie off before it frees the object: wait until
     * the object count has held still for a while, so the baseline does not
     * still include one being freed.
     */
    int same = 0;

    objects0 = kstats_value("mmapfd.objects");
    for (int i = 0; i < 250 && same < 5; i++) {
        long now;

        sleep_ms(20);
        now = kstats_value("mmapfd.objects");
        same = now >= 0 && now == objects0 ? same + 1 : 0;
        objects0 = now;
    }
    if (same < 5) {
        snprintf(detail, sizeof detail, "mmapfd.objects never held still (last %ld)",
                 objects0);
        objects0 = -1; /* no baseline: the cleanup below leaves it */
        test_fail("sticky cleaner window fixture", detail);
        goto out;
    }
    handoffs0 = kstats_value("mmapfd.handoffs");
    stranded0 = kstats_value("mmapfd.stranded");

    /* A sticky zombie: the deadline every later pass arms the timer for. */
    int map_rc = sr_map_unmap(), map_errno = map_rc ? errno : 0;

    if (map_rc != 0 || !sr_wait_objects(objects0 + 1, 2000)) {
        snprintf(detail, sizeof detail,
                 "the sticky mapping failed: map rc %d errno %d, mmapfd.objects %ld "
                 "(want %ld), zombies %ld",
                 map_rc, map_errno, kstats_value("mmapfd.objects"),
                 objects0 + 1, kstats_value("mmapfd.zombies"));
        test_fail("sticky cleaner window fixture", detail);
        goto out;
    }
    atomic_store(&ctl->plain, 1);
    atomic_store(&ctl->fresh, 1);

    if (!test_window_arm(PGRP_WINDOW_FDMEM_RELEASE, SR_WINDOW_MS)) {
        ret = TC_EXIT_SKIP;
        goto out;
    }
    /* A plain zombie, so that a pass runs and stops in the window. */
    if (sr_map_unmap() != 0) {
        test_fail("sticky cleaner window fixture", "the first plain mapping failed");
        goto out;
    }
    for (int i = 0; i < 300 && !held; i++) {
        held = test_window_arm(PGRP_WINDOW_ACTIVE, PGRP_WINDOW_FDMEM_RELEASE);
        if (!held)
            sleep_ms(10);
    }
    check(held, "sticky cleaner window a pass was held", "the window never opened");
    if (!held)
        goto out;

    /* Inside the window: this zombie's request meets the held pass. */
    if (sr_map_unmap() != 0) {
        test_fail("sticky cleaner window fixture", "the second plain mapping failed");
        goto out;
    }
    inside = test_window_arm(PGRP_WINDOW_ACTIVE, PGRP_WINDOW_FDMEM_RELEASE);
    check(inside, "sticky cleaner window the request came inside the window",
          "the window closed before the second unmap was done");

    freed = sr_wait_objects(objects0 + 1, SR_WINDOW_MS + 5000);
    handoffs = kstats_value("mmapfd.handoffs") - handoffs0;
    stranded = kstats_value("mmapfd.stranded") - stranded0;
    snprintf(detail, sizeof detail, "mmapfd.objects %ld (want %ld), handoffs %+ld, stranded %+ld",
             kstats_value("mmapfd.objects"), objects0 + 1, handoffs, stranded);
    check(freed, "sticky cleaner window frees a zombie made inside the window", detail);
    check(handoffs > 0, "sticky cleaner window sends the request on", detail);
    check(stranded == 0, "sticky cleaner window leaves no request without a call", detail);

out:
    /* Not sticky now: one more mapping of the first object lets it go. */
    atomic_store(&ctl->fresh, 0);
    atomic_store(&ctl->plain, 1);
    if (objects0 >= 0 && (sr_map_unmap() != 0 || !sr_wait_objects(objects0, 5000)))
        test_fail("sticky cleaner window cleanup", "the sticky object stayed");
    if (server != -1) {
        (void) kill(server, SIGKILL);
        (void) waitpid(server, NULL, 0);
    }
    (void) munmap(ctl, SR_PAGE);
    (void) shm_unlink(SR_CTL);
    return ret;
}

/* Map one page of the file and unmap it at once. Returns the errno of a failed
 * open or mmap, or 0 when the mapping was made.
 */
static int sr_map_errno(void)
{
    int fd = open(SR_FILE, O_RDONLY), err;
    void *p;

    if (fd == -1)
        return errno;
    p = mmap(NULL, SR_PAGE, PROT_READ, MAP_SHARED, fd, 0);
    err = p == MAP_FAILED ? errno : 0;
    (void) close(fd);
    if (p != MAP_FAILED)
        (void) munmap(p, SR_PAGE);
    return err;
}

/* Check that roottask refuses an mmap of the file with ENOTSUP. */
static void sr_check_refused(const char *what)
{
    int err = sr_map_errno();
    char detail[32];

    snprintf(detail, sizeof detail, "mmap errno %d", err);
    check(err == ENOTSUP, what, detail);
}

/* sticky_open_errors: an mmap that roottask refuses after it found or made the
 * file's object (the file's stat fails, the file is a directory, or its inode
 * changed) leaves the object to the cleaner: vm_open_fd's unlock drops the last
 * reference, which puts the object on the zombie list.
 *
 * The object holds roottask's connection to the file server. A stat failure or
 * a directory refuses a new object, which must be freed with its connection; an
 * inode change refuses a sticky zombie the mmap took off the zombie list, which
 * must go back there.
 */
void test_sticky_open_errors(void)
{
    struct sr_ctl *ctl;
    pid_t server = -1;
    char detail[192];
    long objects0 = -1, root0 = -1, zombies1 = -1, zombies, objects = -1, root = -1;
    int sticky = 0;

    (void) shm_unlink(SR_CTL);
    if (!(ctl = sr_map_ctl(1))) {
        test_fail("sticky open errors fixture", "no control page");
        return;
    }
    atomic_store(&ctl->mtime, 1000);
    atomic_store(&ctl->version, 'A');
    atomic_store(&ctl->plain, 1);
    atomic_store(&ctl->fresh, 1);
    /* Zombies earlier tests left would be freed under the exact counts below. */
    if (!sr_wait_kstat("mmapfd.zombies", 0, 5000)) {
        test_fail("sticky open errors fixture", "earlier zombies were not freed");
        goto out;
    }
    server = sr_spawn("server");
    if (server == -1 || !test_wait_flag(&ctl->ready, 1, SR_WAIT_MS)) {
        test_fail("sticky open errors fixture", "the file server did not start");
        goto out;
    }
    objects0 = kstats_value("mmapfd.objects");
    root0 = kstats_value("roottask.connections");

    /* A new object for each mmap, refused before anything maps it. */
    atomic_store(&ctl->statfail, EIO);
    sr_check_refused("sticky open errors refuses a file whose stat fails");
    atomic_store(&ctl->statfail, 0);
    atomic_store(&ctl->dir, 1);
    sr_check_refused("sticky open errors refuses a directory");
    atomic_store(&ctl->dir, 0);

    for (int i = 0; i < 250; i++) {
        objects = kstats_value("mmapfd.objects");
        root = kstats_value("roottask.connections");
        if (objects >= 0 && objects <= objects0 && root >= 0 && root <= root0)
            break;
        sleep_ms(20);
    }
    /* At or below the baseline: an unrelated object freed meanwhile lowers it. */
    snprintf(detail, sizeof detail, "mmapfd.objects %ld -> %ld, roottask.connections %ld -> %ld",
             objects0, objects, root0, root);
    check(objects0 >= 0 && root0 >= 0 && objects >= 0 && objects <= objects0 && root >= 0 &&
              root <= root0,
          "sticky open errors frees the refused objects and their connections", detail);

    /* A sticky zombie, found again by an mmap that sees another inode. */
    atomic_store(&ctl->fresh, 0);
    atomic_store(&ctl->plain, 0);
    if (sr_map_unmap() != 0) {
        test_fail("sticky open errors fixture", "the sticky mapping failed");
        goto out;
    }
    sticky = 1;
    zombies1 = kstats_value("mmapfd.zombies");
    atomic_store(&ctl->ino, 8);
    sr_check_refused("sticky open errors refuses a changed inode");
    zombies = kstats_value("mmapfd.zombies");
    snprintf(detail, sizeof detail, "mmapfd.zombies %ld -> %ld", zombies1, zombies);
    check(zombies1 > 0 && zombies == zombies1,
          "sticky open errors puts the refused zombie back on the list", detail);

out:
    /* Not sticky now: one more mapping of the object lets it go. */
    atomic_store(&ctl->statfail, 0);
    atomic_store(&ctl->dir, 0);
    atomic_store(&ctl->ino, 0);
    atomic_store(&ctl->plain, 1);
    atomic_store(&ctl->fresh, 0);
    if (sticky) {
        if (sr_map_unmap() != 0 || !sr_wait_kstat("mmapfd.zombies", 0, 5000))
            test_fail("sticky open errors cleanup", "the sticky object stayed");
    }
    /* The cleaner closes an object's connection after it counts the object
     * freed: wait for both while the server, and so the channel, is alive.
     */
    for (int i = 0; objects0 >= 0 && i < 250; i++) {
        root = kstats_value("roottask.connections");
        if (atomic_load(&ctl->mapocbs) == 0 && root >= 0 && root <= root0)
            break;
        sleep_ms(20);
    }
    if (objects0 >= 0) {
        /* The server's own count is exact; the gauge can drop for others. */
        snprintf(detail, sizeof detail,
                 "server mapping bindings %d, roottask.connections %ld -> %ld",
                 atomic_load(&ctl->mapocbs), root0, root);
        check(atomic_load(&ctl->mapocbs) == 0 && root0 >= 0 && root >= 0 && root <= root0,
              "sticky open errors leaves no roottask connection behind", detail);
    }
    if (server != -1) {
        (void) kill(server, SIGKILL);
        (void) waitpid(server, NULL, 0);
    }
    (void) munmap(ctl, SR_PAGE);
    (void) shm_unlink(SR_CTL);
}
