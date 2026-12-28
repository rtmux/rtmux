/*
 * lkl-fsd - gated LKL filesystem personality prototype.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

struct lklfs_ocb;
#define IOSERV_OCB_T struct lklfs_ocb
#define IOSERV_HANDLE_T void

#include <align.h>
#include <devctl/common.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <stddef.h>
#include <stdint.h>
#include <stdalign.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/iomsg.h>
#include <sys/mount.h>
#include <sys/ioserv.h>
#include <sys/rtmux-core.h>
#include <sys/stat.h>
#include <unistd.h>

#include <lkl.h>
#include <lkl_host.h>
#include <lkl/linux/fcntl.h>
#include <lkl/linux/mount.h>
#include <lkl/linux/stat.h>

#include <sys/pool-canary.h>

#include "domain.h"
#include "pathbuild.h"
#include "server.h"
#include <ioserv-reply.h>

#define LKLFS_MAX_OCB 64
#define LKLFS_DIRENT_BUFSZ 4096

static const char *const exports[] = {
    [0] = "/ctl",
    [1] = "/stats",
    [2] = "/mounts",
    [3] = "/fs/root",
};

enum lklfs_ocb_kind {
    LKLFS_OCB_LKL,
    LKLFS_OCB_TEXT,
};

enum lklfs_text_kind {
    LKLFS_TEXT_CTL,
    LKLFS_TEXT_STATS,
    LKLFS_TEXT_MOUNTS,
};

struct lklfs_text_export {
    enum lklfs_text_kind kind;
};

struct lklfs_ocb {
    POOL_CANARY_HEAD
    enum lklfs_ocb_kind kind;
    int fd;
    int is_dir;
    off_t pos;
    unsigned ioflag;
    int lkl_append; /* the LKL descriptor carries O_APPEND (chattr +a) */
    struct lkl_stat st;
    char text[1024];
    size_t text_len;
    char path[PATH_MAX + 1];

    /* getdents64 records are cast to struct lkl_linux_dirent64 (8-byte d_ino);
     * keep the buffer 8-aligned so RISC-V never takes a misaligned-load trap.
     */
    alignas(8) char dirbuf[LKLFS_DIRENT_BUFSZ];
    size_t dirbuf_pos;
    size_t dirbuf_len;
    int inuse;
    POOL_CANARY_TAIL
};

static dev_t lklfs_devno;
static char lklfs_mount[64];
static char lklfs_root[64] = "/fs/root";
static char lklfs_source[64];
static struct lklfs_ocb lklfs_ocbs[LKLFS_MAX_OCB];
static const struct lklfs_text_export lklfs_ctl_export = {
    .kind = LKLFS_TEXT_CTL,
};
static const struct lklfs_text_export lklfs_stats_export = {
    .kind = LKLFS_TEXT_STATS,
};
static const struct lklfs_text_export lklfs_mounts_export = {
    .kind = LKLFS_TEXT_MOUNTS,
};

static int lklfs_rw = 1;

/* A read or write larger than one receive buffer moves between the client and
 * LKL through this, a piece at a time. Only the request holding the admission
 * lock uses it.
 */
#define LKLFS_XFER_CHUNK 65536
static char lklfs_xfer[LKLFS_XFER_CHUNK];
static int crash_on_open; /* test hook: fault on opening a "crashme" path */
/* --defer-writeback: leave writing the disk to those who sync, as far as the
 * LKL kernel's timers go: no periodic write-back of dirty pages, a journal
 * commit timer of an hour, and no background initialization of inode tables.
 * Short memory or journal space still writes.
 */
static int defer_writeback;

static int start_lkl(void)
{
    return rtmux_lkl_start_kernel(
        "lkl-fsd", "Linux VFS/ext4 stack",
        defer_writeback ? RTMUX_LKL_FSD_DEFER_CMDLINE : RTMUX_LKL_FSD_CMDLINE);
}

/* The two dispatch workers take and give slots before the admission lock, so
 * the scan for a free slot and the reset of a freed one are serialized here.
 */
static pthread_mutex_t lklfs_ocb_lock = PTHREAD_MUTEX_INITIALIZER;

static struct lklfs_ocb *ocb_alloc(void)
{
    struct lklfs_ocb *found = NULL;

    pthread_mutex_lock(&lklfs_ocb_lock);
    for (int i = 0; i < LKLFS_MAX_OCB; i++) {
        if (!lklfs_ocbs[i].inuse) {
            pool_canary_check(&lklfs_ocbs[i], "lklfs_ocb", i);
            memset(&lklfs_ocbs[i], 0, sizeof(lklfs_ocbs[i]));
            lklfs_ocbs[i].kind = LKLFS_OCB_LKL;
            lklfs_ocbs[i].fd = -1;
            lklfs_ocbs[i].inuse = 1;
            pool_canary_arm(&lklfs_ocbs[i]);
            found = &lklfs_ocbs[i];
            break;
        }
    }
    pthread_mutex_unlock(&lklfs_ocb_lock);
    return found;
}

static void ocb_free(struct lklfs_ocb *ocb)
{
    pool_canary_check(ocb, "lklfs_ocb", (int) (ocb - lklfs_ocbs));
    if (ocb->fd >= 0)
        lkl_sys_close((unsigned int) ocb->fd);
    pthread_mutex_lock(&lklfs_ocb_lock);
    memset(ocb, 0, sizeof(*ocb));
    pool_canary_arm(ocb);
    pthread_mutex_unlock(&lklfs_ocb_lock);
}

#ifdef CONFIG_SERVER_POOL_CANARY

/* Test-only pool user: plant a one-byte overflow past a live object and prove
 * the redzone catches it. Two adjacent slots are armed, then object a is
 * overrun by one byte, which lands in object b's head canary; the verify then
 * aborts with b's pool name and slot index. Reached only via the
 * --canary-selftest argument in a CONFIG_SERVER_POOL_CANARY build.
 */
static void canary_selftest(void)
{
    struct lklfs_ocb *a = ocb_alloc();
    struct lklfs_ocb *b = ocb_alloc();

    if (!a || !b || b != a + 1) {
        fprintf(stderr, "lkl-fsd: canary selftest: setup failed\n");
        abort();
    }

    /* Write one byte at the a/b boundary, which is object b's first byte and
     * exactly where a one-byte overflow of object a lands. Index through the
     * pool array base so the access stays in bounds and well defined.
     */
    volatile unsigned char *pool = (volatile unsigned char *) lklfs_ocbs;
    pool[(size_t) (b - lklfs_ocbs) * sizeof(*b)] = 0x41;
    pool_canary_check(b, "lklfs_ocb", (int) (b - lklfs_ocbs));
    fprintf(stderr, "lkl-fsd: canary selftest: overflow not caught\n");
    abort();
}
#endif

/* No open waits. It runs under the admission lock, which an open of a FIFO that
 * waited for the other end would keep for good, as would a read of it.
 */
static int lkl_open_flags(unsigned ioflag)
{
    int flags;

    if ((ioflag & _IO_FLAG_WR) != 0 && (ioflag & _IO_FLAG_RD) != 0)
        flags = LKL_O_RDWR;
    else if ((ioflag & _IO_FLAG_WR) != 0)
        flags = LKL_O_WRONLY;
    else
        flags = LKL_O_RDONLY;
    if ((ioflag & O_CREAT) != 0)
        flags |= LKL_O_CREAT;
    if ((ioflag & O_EXCL) != 0)
        flags |= LKL_O_EXCL;
    if ((ioflag & O_TRUNC) != 0)
        flags |= LKL_O_TRUNC;

    /* No LKL_O_APPEND: Linux would append even a pwrite at an explicit offset,
     * and F_SETFL could not turn it off. lklfs_append_pos applies O_APPEND from
     * ocb->ioflag instead. No LKL_O_SYNC or LKL_O_DSYNC either: F_SETFL here
     * sets and clears them, which Linux ignores on an open descriptor, so
     * lklfs_write_flags asks each write to sync from ocb->ioflag.
     */
    return flags | LKL_O_NONBLOCK;
}

/* Overflow-safe base+off; rejects the add instead of invoking signed UB. */
static int seek_add(off_t base, off_t off, off_t *out)
{
    if (off > 0 && base > INT64_MAX - off)
        return -1;
    if (off < 0 && base < INT64_MIN - off)
        return -1;
    *out = base + off;
    return 0;
}

static mode_t lkl_mode_to_posix(unsigned int mode)
{
    mode_t out = (mode_t) (mode & 07777U);

    switch (mode & LKL_S_IFMT) {
    case LKL_S_IFREG:
        out |= S_IFREG;
        break;
    case LKL_S_IFDIR:
        out |= S_IFDIR;
        break;
    case LKL_S_IFLNK:
        out |= S_IFLNK;
        break;
    case LKL_S_IFCHR:
        out |= S_IFCHR;
        break;
    case LKL_S_IFBLK:
        out |= S_IFBLK;
        break;
    case LKL_S_IFIFO:
        out |= S_IFIFO;
        break;
    default:
        break;
    }
    return out;
}

static void lkl_stat_to_posix(const struct lkl_stat *lst, struct stat *st)
{
    memset(st, 0, sizeof(*st));
    st->st_dev = lklfs_devno;
    st->st_ino = (ino_t) lst->st_ino;
    st->st_mode = lkl_mode_to_posix(lst->st_mode);
    st->st_nlink = (nlink_t) lst->st_nlink;
    st->st_uid = (uid_t) lst->st_uid;
    st->st_gid = (gid_t) lst->st_gid;
    st->st_rdev = (dev_t) lst->st_rdev;
    st->st_size = (off_t) lst->st_size;
    st->st_blksize = (blksize_t) lst->st_blksize;
    st->st_blocks = (blkcnt_t) lst->st_blocks;
    st->st_atime = (time_t) lst->lkl_st_atime;
    st->st_mtime = (time_t) lst->lkl_st_mtime;
    st->st_ctime = (time_t) lst->lkl_st_ctime;
}

static void lkl_statfs_to_statvfs(const struct lkl_statfs *lsfs,
                                  struct statvfs *stv)
{
    memset(stv, 0, sizeof(*stv));
    stv->f_bsize = (unsigned long) lsfs->f_bsize;
    stv->f_frsize =
        (unsigned long) (lsfs->f_frsize != 0 ? lsfs->f_frsize : lsfs->f_bsize);
    stv->f_blocks = (fsblkcnt_t) lsfs->f_blocks;
    stv->f_bfree = (fsblkcnt_t) lsfs->f_bfree;
    stv->f_bavail = (fsblkcnt_t) lsfs->f_bavail;
    stv->f_files = (fsfilcnt_t) lsfs->f_files;
    stv->f_ffree = (fsfilcnt_t) lsfs->f_ffree;
    stv->f_favail = (fsfilcnt_t) lsfs->f_ffree;
    stv->f_flag = lklfs_rw ? 0 : ST_RDONLY;
    stv->f_namemax = (unsigned long) lsfs->f_namelen;
    snprintf(stv->f_basetype, sizeof(stv->f_basetype), "ext4");
}

/* Write requests served and the LKL calls they made, for /stats. */
static _Atomic unsigned long long lklfs_writes, lklfs_write_lkl_calls;

static void fill_text_export(struct lklfs_ocb *ocb,
                             const struct lklfs_text_export *exp,
                             unsigned msg_max_size)
{
    switch (exp->kind) {
    case LKLFS_TEXT_CTL:
        ocb->text_len = rtmux_lkl_text_format(
            ocb->text, sizeof(ocb->text), "mode %s\nroot %s\n",
            lklfs_rw ? "readwrite" : "readonly", lklfs_root);
        break;
    case LKLFS_TEXT_STATS: {
        struct rtmux_lkl_host_stats stats;
        char ioserv_stats[IOSERV_REPLY_COUNTERS_MAX + 1];

        rtmux_lkl_host_stats(&stats);
        (void) ioserv_reply_counters_format(ioserv_stats, sizeof(ioserv_stats));
        ocb->text_len = rtmux_lkl_text_format(
            ocb->text, sizeof(ocb->text),
            "server lkl-fsd\nfilesystem ext4\nreadonly %d\n"
            "lkl_mem %s\npage_current %llu\npage_high "
            "%llu\npage_total %llu\n"
            "dma_current %llu\ndma_high %llu\ndma_total %llu\n"
            "lkl_block_read_bytes %llu\nlkl_block_write_bytes %llu\n%s"
            "lkl_threads %llu\nlkl_thread_stack_bytes %llu\n"
            "msg_max_size %u\nwrites %llu\nwrite_lkl_calls %llu\n",
            lklfs_rw ? 0 : 1, RTMUX_LKL_FSD_CMDLINE, stats.page_current,
            stats.page_high, stats.page_total, stats.dma_current,
            stats.dma_high, stats.dma_total, stats.lkl_block_read_bytes,
            stats.lkl_block_write_bytes, ioserv_stats, stats.thread_count,
            stats.thread_stack_bytes, msg_max_size,
            (unsigned long long) lklfs_writes,
            (unsigned long long) lklfs_write_lkl_calls);
        break;
    }
    case LKLFS_TEXT_MOUNTS:
        ocb->text_len = rtmux_lkl_text_format(
            ocb->text, sizeof(ocb->text), "%s %s ext4 %s\n", lklfs_root,
            lklfs_mount, lklfs_rw ? "rw" : "ro,noload");
        break;
    }
}

/* LKL creates files as root. Give one this server just made to the client, so
 * that it records who made it. This is not access control: the server checks no
 * permissions on any request.
 */
static int give_to_client(ioserv_context_t *ctp, int fd)
{
    struct _client_info info;
    int err = ioserv_client_info(ctp, &info, 0);

    if (err != EOK)
        return err;
    return lkl_errno(lkl_sys_fchownat(fd, "", (lkl_uid_t) info.cred.euid,
                                      (lkl_gid_t) info.cred.egid,
                                      LKL_AT_EMPTY_PATH));
}

/* Open the file a connect names, as it asked, into *out, and set *lkl_append
 * when the LKL descriptor had to carry O_APPEND. A file the open has to create
 * becomes the client's.
 */
static int open_for_client(ioserv_context_t *ctp,
                           const char *path,
                           const struct _io_connect *connect,
                           int *out,
                           int *lkl_append)
{
    int flags = lkl_open_flags(connect->ioflag);
    long fd = -LKL_ENOENT;
    int created = 0;

    /* Under the admission lock nothing else creates the name in between. */
    if (!(flags & LKL_O_CREAT))
        fd = lkl_sys_open(path, flags, 0);
    else if (!(flags & LKL_O_EXCL))
        fd = lkl_sys_open(path, flags & ~LKL_O_CREAT, 0);

    /* An append-only inode (chattr +a) refuses a writable open without
     * O_APPEND. Asked for O_APPEND, open it with LKL's append, which that inode
     * enforces anyway; any other file appends in lklfs_append_pos.
     */
    if (fd == -LKL_EPERM && (connect->ioflag & O_APPEND) != 0) {
        fd = lkl_sys_open(path, (flags & ~LKL_O_CREAT) | LKL_O_APPEND, 0);
        *lkl_append = fd >= 0;
    }
    if (fd == -LKL_ENOENT && (flags & LKL_O_CREAT)) {
        fd = lkl_sys_open(path, flags, (int) (connect->mode & 0777U));
        created = fd >= 0;
    }
    if (fd < 0)
        return lkl_errno(fd);

    /* The look for an existing file asks without O_CREAT, which would take a
     * directory.
     */
    if (!created && (flags & LKL_O_CREAT)) {
        struct lkl_stat st;
        long ret = lkl_sys_fstat((unsigned int) fd, &st);

        if (ret < 0 || LKL_S_ISDIR(st.st_mode)) {
            (void) lkl_sys_close((unsigned int) fd);
            return ret < 0 ? lkl_errno(ret) : EISDIR;
        }
    }
    if (created) {
        int err = give_to_client(ctp, (int) fd);

        if (err != EOK) {
            (void) lkl_sys_unlink(path);
            (void) lkl_sys_close((unsigned int) fd);
            return err;
        }
    }
    *out = (int) fd;
    return EOK;
}

/* Whether a connect only asks about a name without following a final link, as
 * lstat() does.
 */
static int asks_name(const struct _io_connect *connect)
{
    return S_ISLNK(connect->mode) &&
           !(connect->ioflag & (_IO_FLAG_RD | _IO_FLAG_WR | O_CREAT));
}

/* Whether that is about a final symbolic link itself; a trailing slash asks for
 * what it leads to.
 */
static int wants_link(const struct _io_connect *connect)
{
    return asks_name(connect) && !(connect->eflag & _IO_CONNECT_EFLAG_DIR);
}

/* A descriptor for the symbolic link at path, or -1 when it is none. */
static int open_link(const char *path)
{
    struct lkl_stat st;
    int fd = (int) lkl_sys_open(path, LKL_O_PATH | LKL_O_NOFOLLOW, 0);

    if (fd < 0)
        return -1;
    if (lkl_sys_fstat((unsigned int) fd, &st) < 0 || !LKL_S_ISLNK(st.st_mode)) {
        (void) lkl_sys_close((unsigned int) fd);
        return -1;
    }
    return fd;
}

static int lklfs_open(ioserv_context_t *ctp,
                      io_open_t *msg,
                      void *handle,
                      void *extra)
{
    struct lklfs_ocb *ocb;
    char path[256];
    int ret;

    (void) extra;

    if (!lklfs_rw && (msg->connect.ioflag & _IO_FLAG_WR) != 0)
        return EROFS;

    ocb = ocb_alloc();
    if (!ocb)
        return ENOMEM;

    if (handle) {
        ocb->kind = LKLFS_OCB_TEXT;
        ocb->ioflag = msg->connect.ioflag;
        fill_text_export(ocb, handle, ctp->msg_max_size);
        if (ioserv_open_bind(ctp, ocb, NULL) == -1) {
            int saved = errno;
            ocb_free(ocb);
            return saved;
        }
        return EOK;
    }

    if (!rtmux_lkl_connect_path_ok((size_t) ctp->size, &msg->connect)) {
        ocb_free(ocb);
        return EINVAL;
    }

    /* Test hook (--serve-ext4-crash-on-open): fault after the next block
     * backend copy while opening "crashme", so the restart harness exercises a
     * serving lkl-fsd with an LKL block request in flight.
     */
    if (crash_on_open && strstr(msg->connect.path, "crashme") != NULL)
        rtmux_lkl_block_crash_after_request(true);
    ret = asks_name(&msg->connect) ? rtmux_lkl_admission_wait(ctp, msg, NULL)
                                   : rtmux_lkl_admission_lock(ctp, msg, NULL);
    if (ret != EOK) {
        ocb_free(ocb);
        return ret;
    }
    if (build_lkl_path(path, sizeof(path), lklfs_mount, msg->connect.path) <
        0) {
        rtmux_lkl_admission_unlock(ctp, msg, NULL);
        ocb_free(ocb);
        return ENAMETOOLONG;
    }

    ocb->fd = wants_link(&msg->connect) ? open_link(path) : -1;
    if (ocb->fd < 0)
        ret = open_for_client(ctp, path, &msg->connect, &ocb->fd,
                              &ocb->lkl_append);

    /* Linux answers ENXIO for a FIFO nobody reads, or a device nothing drives.
     * libc takes that for a name to look for on what the mount covers, so
     * answer as for any file whose data does not go through here.
     */
    if (ret == ENXIO)
        ret = (msg->connect.eflag & _IO_CONNECT_EFLAG_DIR) ? ENOTDIR : ENOTSUP;
    if (ret != EOK) {
        rtmux_lkl_admission_unlock(ctp, msg, NULL);
        ocb_free(ocb);
        return ret;
    }
    long fstat_ret = lkl_sys_fstat((unsigned int) ocb->fd, &ocb->st);
    if (fstat_ret < 0) {
        ret = lkl_errno(fstat_ret);
        goto refuse;
    }
    /* No data goes through a FIFO here: reads and writes are by position. */
    if (LKL_S_ISFIFO(ocb->st.st_mode) &&
        (msg->connect.ioflag & (_IO_FLAG_RD | _IO_FLAG_WR))) {
        ret = (msg->connect.eflag & _IO_CONNECT_EFLAG_DIR) ? ENOTDIR : ENOTSUP;
        goto refuse;
    }
    ocb->is_dir = LKL_S_ISDIR(ocb->st.st_mode) != 0;
    ocb->ioflag = msg->connect.ioflag;
    if ((msg->connect.eflag & _IO_CONNECT_EFLAG_DIR) && !ocb->is_dir) {
        ret = ENOTDIR;
        goto refuse;
    }
    if (ocb->is_dir) {
        const char *rel = msg->connect.path;
        int n;

        if (rel[0] == '/')
            rel++;
        if (rel[0] == '\0' || !strcmp(lklfs_root, "/"))
            n = snprintf(ocb->path, sizeof ocb->path, "%s%s", lklfs_root, rel);
        else
            n = snprintf(ocb->path, sizeof ocb->path, "%s/%s", lklfs_root, rel);
        if (n < 0 || n >= (int) sizeof ocb->path) {
            ret = ENAMETOOLONG;
            goto refuse;
        }
    }
    if (ioserv_open_bind(ctp, ocb, NULL) == -1) {
        ret = errno;
        goto refuse;
    }
    rtmux_lkl_admission_unlock(ctp, msg, NULL);
    return EOK;

refuse:
    /* ocb_free closes the file, which only the admission lock allows. */
    ocb_free(ocb);
    rtmux_lkl_admission_unlock(ctp, msg, NULL);
    return ret;
}

static int lklfs_unlink(ioserv_context_t *ctp,
                        io_unlink_t *msg,
                        void *handle,
                        void *reserved)
{
    char path[256];
    long ret;
    int err;

    (void) reserved;
    if (handle)
        return EROFS;
    if (!rtmux_lkl_connect_path_ok((size_t) ctp->size, &msg->connect))
        return EINVAL;
    if (msg->connect.path[0] == '\0')
        return EISDIR;
    if (!lklfs_rw)
        return EROFS;
    err = rtmux_lkl_admission_wait(ctp, msg, NULL);
    if (err != EOK)
        return err;
    if (build_lkl_path(path, sizeof(path), lklfs_mount, msg->connect.path) <
        0) {
        rtmux_lkl_admission_unlock(ctp, msg, NULL);
        return ENAMETOOLONG;
    }
    ret = lkl_sys_unlink(path);
    rtmux_lkl_admission_unlock(ctp, msg, NULL);
    return lkl_errno(ret);
}

/* The reply is a link reply followed by the target, with path_len the length of
 * the target.
 */
static int lklfs_readlink(ioserv_context_t *ctp,
                          io_readlink_t *msg,
                          void *handle,
                          void *reserved)
{
    char path[256];
    char *target = (char *) (&msg->link_reply + 1);
    size_t room;
    long len;
    int err;

    (void) reserved;
    if (handle)
        return EINVAL;
    if (!rtmux_lkl_connect_path_ok((size_t) ctp->size, &msg->connect))
        return EINVAL;
    room = ioserv_msg_room(ctp) - sizeof msg->link_reply;
    /* A client takes no longer target than PATH_MAX; ext4 stores longer. */
    if (room > PATH_MAX + 1)
        room = PATH_MAX + 1;
    err = rtmux_lkl_admission_wait(ctp, msg, NULL);
    if (err != EOK)
        return err;

    /* A trailing slash, which arrives as a flag, asks for what the link leads
     * to, which is no link.
     */
    if (build_lkl_path(path, sizeof(path) - 1, lklfs_mount, msg->connect.path) <
        0) {
        rtmux_lkl_admission_unlock(ctp, msg, NULL);
        return ENAMETOOLONG;
    }
    if (msg->connect.eflag & _IO_CONNECT_EFLAG_DIR)
        strcat(path, "/");
    /* The path is copied out: the reply may overwrite the message. */
    len = lkl_sys_readlink(path, target, room);
    rtmux_lkl_admission_unlock(ctp, msg, NULL);
    if (len < 0)
        return lkl_errno(len);
    if ((size_t) len >= room)
        return ENAMETOOLONG;
    target[len] = '\0';
    memset(&msg->link_reply, 0, sizeof msg->link_reply);
    msg->link_reply.path_len = (uint16_t) len;
    return IOSERV_PTR(ctp, &msg->link_reply,
                      sizeof msg->link_reply + (size_t) len + 1);
}

/* See ioserv_connect_ops_t. With a trailing slash on the name in the connect
 * path, what is renamed must be a directory.
 */
static int lklfs_rename(ioserv_context_t *ctp,
                        io_rename_t *msg,
                        void *handle,
                        const char *old)
{
    char from[256], to[256];
    struct lkl_stat st;
    long ret;
    int err;

    if (handle)
        return EROFS;
    if (!rtmux_lkl_connect_path_ok((size_t) ctp->size, &msg->connect))
        return EINVAL;
    if (old && !lklfs_rw)
        return EROFS;
    if (old && (old[0] == '\0' || msg->connect.path[0] == '\0'))
        return EBUSY; /* the mount point */
    err = rtmux_lkl_admission_wait(ctp, msg, NULL);
    if (err != EOK)
        return err;
    if (build_lkl_path(to, sizeof(to), lklfs_mount, msg->connect.path) < 0 ||
        (old && build_lkl_path(from, sizeof(from), lklfs_mount, old) < 0)) {
        rtmux_lkl_admission_unlock(ctp, msg, NULL);
        return ENAMETOOLONG;
    }
    ret = lkl_sys_lstat(old ? from : to, &st);
    if (ret >= 0 && (msg->connect.eflag & _IO_CONNECT_EFLAG_DIR) &&
        !LKL_S_ISDIR(st.st_mode))
        ret = -LKL_ENOTDIR;
    if (ret >= 0 && old)
        ret = lkl_sys_rename(from, to);
    rtmux_lkl_admission_unlock(ctp, msg, NULL);
    return lkl_errno(ret);
}

/* Whether a seek of a directory is a rewind, the one that moves it. */
static bool dir_rewind(const io_lseek_t *msg)
{
    return msg->i.whence == SEEK_SET && msg->i.offset == 0;
}

/* Unlink, rename, readlink, lstat and the stat of an open file wait for the
 * request in flight, as a close does, instead of failing with EAGAIN: a caller
 * does not expect that of them, and could be left with half of a replacement.
 * So does the rewind of a directory: rewinddir returns nothing, so a refused
 * one would leave the stream where it was without a word.
 */
static int lklfs_admission_lock(ioserv_context_t *ctp,
                                void *msg,
                                struct lklfs_ocb *ocb)
{
    /* The library passes no message here: the one being dispatched, perhaps a
     * part of a combined one, is in the context.
     */
    const void *part = (const char *) ctp->msg + ctp->offset;

    uint16_t type = *(const uint16_t *) part;

    if (type == _IO_STAT || (type == _IO_LSEEK && ocb && ocb->is_dir &&
                             dir_rewind((const io_lseek_t *) part)))
        return rtmux_lkl_admission_wait(ctp, msg, ocb);
    return rtmux_lkl_admission_lock(ctp, msg, ocb);
}

static int lklfs_admission_unlock(ioserv_context_t *ctp,
                                  void *msg,
                                  struct lklfs_ocb *ocb)
{
    return rtmux_lkl_admission_unlock(ctp, msg, ocb);
}

/* The bytes of payload past skip bytes of header that arrived in the receive
 * buffer for this part of the message.
 */
static size_t lklfs_payload_here(const ioserv_context_t *ctp, size_t skip)
{
    return (size_t) ctp->size > skip ? (size_t) ctp->size - skip : 0;
}

/* The bytes of payload the client sent past skip bytes of header: all of its
 * message for a request of its own, which may run past the receive buffer, or
 * only those received for a part of a combined message, which has no rcvid to
 * read the rest with.
 */
static size_t lklfs_payload_sent(const ioserv_context_t *ctp, size_t skip)
{
    size_t here = lklfs_payload_here(ctp, skip);
    size_t whole = (size_t) ctp->offset + skip;

    if (ctp->rcvid > 0 && ctp->info.srcmsglen > whole &&
        ctp->info.srcmsglen - whole > here)
        return ctp->info.srcmsglen - whole;
    return here;
}

/* Whether the client of a transfer in pieces asked to be unblocked, by a signal
 * or a timeout, since it was received, or is gone: the transfer then ends with
 * the bytes moved so far instead of keeping the client blocked to its last
 * piece.
 */
static bool lklfs_unblock_asked(const ioserv_context_t *ctp)
{
    struct _msg_info info;

    return msg_info(ctp->rcvid, &info) == -1 ||
           (info.flags & RTMUX_MI_UNBLOCK_REQ) != 0;
}

/* Refresh ocb->st from the file, so a size another descriptor changed shows.
 * Returns EOK or an errno.
 */
static int lklfs_refresh_stat(struct lklfs_ocb *ocb)
{
    long ret = lkl_sys_fstat((unsigned int) ocb->fd, &ocb->st);

    return ret < 0 ? lkl_errno(ret) : EOK;
}

/* The live stat of an LKL open, into *st. Returns EOK or an errno. */
static int lklfs_live_stat(struct lklfs_ocb *ocb, struct stat *st)
{
    int err = lklfs_refresh_stat(ocb);

    if (err == EOK)
        lkl_stat_to_posix(&ocb->st, st);
    return err;
}

/* Count one LKL call a write made, for /stats; any order is fine. */
static void lklfs_count_write_call(void)
{
    atomic_fetch_add_explicit(&lklfs_write_lkl_calls, 1, memory_order_relaxed);
}

/* Where a write lands: the end of file on an O_APPEND open, unless the write is
 * positioned (pwrite: POSIX writes it at its offset even under O_APPEND); else
 * *pos, unchanged.
 */
static int lklfs_append_pos(struct lklfs_ocb *ocb, bool positioned, off_t *pos)
{
    int err;

    if (positioned || (ocb->ioflag & O_APPEND) == 0)
        return EOK;
    lklfs_count_write_call();
    if ((err = lklfs_refresh_stat(ocb)) != EOK)
        return err;
    *pos = (off_t) ocb->st.st_size;
    return EOK;
}

/* The pwritev2 flags that sync what a write on this open wrote before it
 * returns, as Linux does for an O_SYNC or O_DSYNC open (generic_write_sync):
 * RWF_SYNC (data and metadata) for O_SYNC, RWF_DSYNC for O_DSYNC alone. LKL
 * then syncs only the range that call wrote, not the dirty pages other writes
 * left in the file, so the admission lock is not held for those.
 */
static lkl_rwf_t lklfs_write_flags(const struct lklfs_ocb *ocb)
{
    if ((ocb->ioflag & O_SYNC) != 0)
        return LKL_RWF_SYNC;
    if ((ocb->ioflag & O_DSYNC) != 0)
        return LKL_RWF_DSYNC;
    return 0;
}

/* Write nbytes of payload, at skip in the client's message, to the file at pos:
 * straight from the receive buffer when it all arrived there, else read from
 * the client a chunk at a time. Sets *done to the bytes written, short only at
 * the error returned (EINTR when the client asked to be unblocked between
 * chunks), or EOK.
 *
 * On an O_SYNC or O_DSYNC open each LKL write syncs its own range, so a chunk
 * counts in *done only once it is durable, and a transfer cut short anywhere
 * reports only synced bytes. That costs a sync per chunk of a payload larger
 * than the receive buffer, instead of one over the whole payload at its end,
 * which would need a whole-file sync (the hold this avoids) after a transfer
 * that stopped early. Each sync is bounded by its chunk, and the block backend
 * already sends a FLUSH per write request.
 *
 * As on Linux, bytes whose sync failed stay in the file but not in *done. The
 * caller zeroes *done. A zero-byte payload makes no LKL write on either route
 * (an O_APPEND open still reads the size first, as before).
 */
static int lklfs_write_payload(ioserv_context_t *ctp,
                               struct lklfs_ocb *ocb,
                               size_t skip,
                               size_t nbytes,
                               off_t pos,
                               size_t *done)
{
    lkl_rwf_t flags = lklfs_write_flags(ocb);

    if (nbytes > (size_t) (INT64_MAX - pos)) /* every pos + done fits */
        nbytes = (size_t) (INT64_MAX - pos);
    while (*done < nbytes) {
        struct lkl_iovec iov;
        size_t n = nbytes - *done;
        long ret;

        if (nbytes <= lklfs_payload_here(ctp, skip)) {
            iov.iov_base = (char *) ctp->msg + ctp->offset + skip + *done;
        } else {
            int got;

            if (lklfs_unblock_asked(ctp))
                return EINTR;
            if (n > sizeof(lklfs_xfer))
                n = sizeof(lklfs_xfer);
            got =
                ioserv_msgread(ctp, lklfs_xfer, (int) n, (int) (skip + *done));
            if (got <= 0)
                return got < 0 ? errno : EFAULT;
            n = (size_t) got;
            iov.iov_base = lklfs_xfer;
        }
        iov.iov_len = n;
        lklfs_count_write_call();

        /* A 64-bit LKL takes the whole offset in pos_l. It is not -1, which
         * would write at the file position.
         */
        ret = lkl_sys_pwritev2((unsigned int) ocb->fd, &iov, 1,
                               (lkl_ulong_t) (pos + (off_t) *done), 0, flags);
        if (ret < 0)
            return lkl_errno(ret);
        *done += (size_t) ret;
        if ((size_t) ret < n)
            break;
    }
    return EOK;
}

/* Count a write request, find where it lands (lklfs_append_pos, *pos updated)
 * and write its payload there (lklfs_write_payload); the one route of both
 * write requests.
 */
static int lklfs_write_at(ioserv_context_t *ctp,
                          struct lklfs_ocb *ocb,
                          size_t skip,
                          size_t nbytes,
                          bool positioned,
                          off_t *pos,
                          size_t *done)
{
    int err;

    *done = 0;
    atomic_fetch_add_explicit(&lklfs_writes, 1, memory_order_relaxed);
    if ((err = lklfs_append_pos(ocb, positioned, pos)) != EOK)
        return err;
    return lklfs_write_payload(ctp, ocb, skip, nbytes, *pos, done);
}

static int lklfs_write(ioserv_context_t *ctp,
                       io_write_t *msg,
                       struct lklfs_ocb *ocb)
{
    size_t nbytes;
    unsigned xtype = msg->i.xtype;
    size_t skip = sizeof(msg->i), sent, done;
    off_t writepos = ocb->pos, endpos = 0;
    bool positioned;
    int err;

    if (!lklfs_rw)
        return EROFS;
    if (!ocb || ocb->kind != LKLFS_OCB_LKL || ocb->fd < 0)
        return EINVAL;
    if ((ocb->ioflag & _IO_FLAG_WR) == 0)
        return EBADF;
    if (ocb->is_dir)
        return EISDIR;
    if (msg->i.nbytes < 0)
        return EINVAL;
    nbytes = (size_t) msg->i.nbytes;

    switch (xtype & _IO_XTYPE_MASK) {
    case _IO_XTYPE_NONE:
        break;
    case _IO_XTYPE_OFFSET: {
        struct _xtype_offset *xoff = (void *) (&msg->i + 1);

        skip += sizeof(*xoff);
        if ((size_t) ctp->size < skip)
            return EINVAL;
        writepos = (off_t) xoff->offset;
        break;
    }
    default:
        return ENOSYS;
    }
    if (writepos < 0)
        return EINVAL;
    sent = lklfs_payload_sent(ctp, skip);
    if (nbytes > sent)
        nbytes = sent;
    /* Message offsets are ints, counted from the start of the whole message. */
    if (nbytes > (size_t) INT_MAX - (size_t) ctp->offset - skip)
        nbytes = (size_t) INT_MAX - (size_t) ctp->offset - skip;
    positioned = (xtype & _IO_XTYPE_MASK) != _IO_XTYPE_NONE;

    /* As on Linux, bytes whose sync failed stay in the file but are not in
     * done: a write that synced nothing fails and leaves the offset where it
     * was, and one whose later chunk failed moves it by the synced chunks.
     */
    err = lklfs_write_at(ctp, ocb, skip, nbytes, positioned, &writepos, &done);
    if (err != EOK && done == 0)
        return err;
    if (!positioned && seek_add(writepos, (off_t) done, &endpos) < 0)
        return EOVERFLOW;
    if (!positioned)
        ocb->pos = endpos;
    _IO_SET_WRITE_NBYTES(ctp, done);
    return EOK;
}

static int lklfs_readdir(ioserv_context_t *ctp,
                         io_read_t *msg,
                         struct lklfs_ocb *ocb)
{
    size_t max_bytes;
    struct dirent *dp = (struct dirent *) (void *) msg;
    size_t used = 0;

    max_bytes = msg->i.nbytes;

    /* Client controls nbytes; the reply is built into the shared receive
     * buffer, so cap it to the buffer capacity to avoid an overrun.
     */
    if (max_bytes > ioserv_msg_room(ctp))
        max_bytes = ioserv_msg_room(ctp);

    while (used < max_bytes) {
        if (ocb->dirbuf_pos >= ocb->dirbuf_len) {
            long nread;

            nread = lkl_sys_getdents64(
                (unsigned int) ocb->fd,
                (struct lkl_linux_dirent64 *) (void *) ocb->dirbuf,
                sizeof(ocb->dirbuf));
            if (nread < 0)
                return lkl_errno(nread);
            if (nread == 0)
                break;
            ocb->dirbuf_pos = 0;
            ocb->dirbuf_len = (size_t) nread;
        }
        struct lkl_linux_dirent64 *ld =
            (struct lkl_linux_dirent64 *) (void *) (ocb->dirbuf +
                                                    ocb->dirbuf_pos);
        size_t avail = ocb->dirbuf_len - ocb->dirbuf_pos;
        size_t hdr = offsetof(struct lkl_linux_dirent64, d_name);

        /* Don't trust d_reclen from the LKL fs: a zero/short/oversized record
         * would otherwise loop forever or read past dirbuf. d_reclen must also
         * be 8-byte aligned: dirbuf is alignas(8) and pos advances by d_reclen,
         * so an unaligned record would land the next record's 64-bit fields
         * off-alignment and trap on RISC-V.
         */
        if (avail < hdr || ld->d_reclen < hdr + 1 || ld->d_reclen > avail ||
            (ld->d_reclen & 7U) != 0)
            return EIO;
        size_t namemax = (size_t) ld->d_reclen - hdr;
        char *nul = memchr(ld->d_name, '\0', namemax);

        if (!nul) /* name not NUL-terminated within record */
            return EIO;
        if (ioserv_dirent_add(dp, max_bytes, &used, (ino_t) ld->d_ino,
                              (off_t) ld->d_off, ld->d_name,
                              (size_t) (nul - ld->d_name)) < 0) {
            if (used == 0)
                return EINVAL;
            break;
        }
        ocb->dirbuf_pos += ld->d_reclen;
    }

    _IO_SET_READ_NBYTES(ctp, used);
    if (used > 0)
        return IOSERV_PTR(ctp, dp, used);
    return EOK;
}

/* Whether a read of nbytes is written to the client's reply buffer in pieces
 * rather than replied from the receive buffer: only one too large for that
 * buffer, in a request of its own (a part of a combined message has no rcvid to
 * write with). Reply offsets are ints, so at most INT_MAX moves. Bound a read
 * of *nbytes at pos by the file's live size, when it would otherwise be written
 * in pieces: a large buffer on a small file, or at end of file, then replies
 * from the receive buffer or with nothing, for one fstat.
 * Returns EOK or an errno.
 */
static int lklfs_read_bound(const ioserv_context_t *ctp,
                            struct lklfs_ocb *ocb,
                            off_t pos,
                            size_t *nbytes)
{
    int err;

    if (*nbytes <= ioserv_msg_room(ctp))
        return EOK; /* one pread, which stops at the end of file anyway */
    if ((err = lklfs_refresh_stat(ocb)) != EOK)
        return err;
    if (pos >= (off_t) ocb->st.st_size)
        *nbytes = 0;
    else if (*nbytes > (size_t) (ocb->st.st_size - pos))
        *nbytes = (size_t) (ocb->st.st_size - pos);
    return EOK;
}

static bool lklfs_read_streams(const ioserv_context_t *ctp, size_t *nbytes)
{
    if (*nbytes <= ioserv_msg_room(ctp))
        return false;
    if (ctp->rcvid <= 0) {
        *nbytes = ioserv_msg_room(ctp);
        return false;
    }
    if (*nbytes > INT_MAX)
        *nbytes = INT_MAX;
    return true;
}

/* Read nbytes of the file at pos into the client's reply buffer a chunk at a
 * time, for a read lklfs_read_streams chose; the caller keeps pos + nbytes in
 * range, and the end of file ends it early. Sets *done to the bytes read, short
 * only at end of file or the error returned (EINTR when the client asked to be
 * unblocked between chunks), or EOK.
 */
static int lklfs_read_reply(ioserv_context_t *ctp,
                            struct lklfs_ocb *ocb,
                            size_t nbytes,
                            off_t pos,
                            size_t *done)
{
    *done = 0;
    while (*done < nbytes) {
        size_t n = nbytes - *done;
        long ret;
        int put;

        if (lklfs_unblock_asked(ctp))
            return EINTR;
        if (n > sizeof(lklfs_xfer))
            n = sizeof(lklfs_xfer);
        ret = lkl_sys_pread64((unsigned int) ocb->fd, lklfs_xfer, n,
                              pos + (off_t) *done);
        if (ret < 0)
            return lkl_errno(ret);
        if (ret == 0)
            break;
        put = ioserv_msgwrite(ctp, lklfs_xfer, (int) ret, (int) *done);
        if (put == -1)
            return errno;
        *done += (size_t) put;
        if ((size_t) put < n) /* end of file, or of the client's buffer */
            break;
    }
    return EOK;
}

static int lklfs_read(ioserv_context_t *ctp,
                      io_read_t *msg,
                      struct lklfs_ocb *ocb)
{
    char *buf = (char *) (void *) msg;
    size_t nbytes;
    unsigned xtype = msg->i.xtype;

    /* Every read reply carries pooled data (text[], dirbuf via readdir, or file
     * bytes), so verify the OCB canaries before servicing it.
     */
    pool_canary_check(ocb, "lklfs_ocb", (int) (ocb - lklfs_ocbs));

    /* A write-only OCB must not read (file or dir); mirrors lklfs_write's WR
     * gate. This covers readdir too, which lklfs_read dispatches into below.
     */
    if ((ocb->ioflag & _IO_FLAG_RD) == 0)
        return EBADF;
    nbytes = msg->i.nbytes;
    off_t readpos = ocb->pos;
    long ret;

    switch (xtype & _IO_XTYPE_MASK) {
    case _IO_XTYPE_NONE:
        break;
    case _IO_XTYPE_OFFSET: {
        struct _xtype_offset *xoff = (void *) (&msg->i + 1);

        /* The offset rides in appended payload; a truncated message would let
         * us read stale receive-buffer bytes as the file position.
         */
        if ((size_t) ctp->size < sizeof(msg->i) + sizeof(*xoff))
            return EINVAL;
        readpos = (off_t) xoff->offset;
        break;
    }
    default:
        return ENOSYS;
    }

    /* A text export and a directory reply from the receive buffer: cap the
     * client-controlled size to its capacity before any copy.
     */
    if ((ocb->kind == LKLFS_OCB_TEXT || ocb->is_dir) &&
        nbytes > ioserv_msg_room(ctp))
        nbytes = ioserv_msg_room(ctp);
    if (ocb->kind == LKLFS_OCB_TEXT) {
        if (readpos < 0)
            return EINVAL;
        if (readpos >= (off_t) ocb->text_len) {
            _IO_SET_READ_NBYTES(ctp, 0);
            return EOK;
        }
        if (nbytes > ocb->text_len - (size_t) readpos)
            nbytes = ocb->text_len - (size_t) readpos;
        memcpy(buf, ocb->text + readpos, nbytes);
        if ((xtype & _IO_XTYPE_MASK) == _IO_XTYPE_NONE)
            ocb->pos = readpos + (off_t) nbytes;
        _IO_SET_READ_NBYTES(ctp, nbytes);
        return nbytes > 0 ? IOSERV_PTR(ctp, buf, nbytes) : EOK;
    }

    if (ocb->is_dir) {
        if ((xtype & _IO_XTYPE_MASK) != _IO_XTYPE_NONE)
            return ENOSYS;
        return lklfs_readdir(ctp, msg, ocb);
    }

    if (readpos < 0)
        return EINVAL;

    /* The file's live size bounds the read: pread64 stops at its end, even if
     * another descriptor grew it after this one opened.
     */
    if (nbytes > (size_t) (INT64_MAX - readpos))
        nbytes = (size_t) (INT64_MAX - readpos);
    {
        int err = lklfs_read_bound(ctp, ocb, readpos, &nbytes);

        if (err != EOK)
            return err;
    }
    if (nbytes == 0) {
        _IO_SET_READ_NBYTES(ctp, 0);
        return EOK;
    }

    /* pread64 keeps the read atomic with respect to the file offset: a shared
     * OCB or a future multi-threaded dispatch must not interleave seek+read. A
     * read that fits the receive buffer is the reply; a larger one is written
     * to the client's buffer in pieces, and the reply carries only the count.
     */
    if (lklfs_read_streams(ctp, &nbytes)) {
        size_t done;
        int err = lklfs_read_reply(ctp, ocb, nbytes, readpos, &done);

        if (err != EOK && done == 0)
            return err;
        if ((xtype & _IO_XTYPE_MASK) == _IO_XTYPE_NONE)
            ocb->pos = readpos + (off_t) done;
        _IO_SET_READ_NBYTES(ctp, done);
        return EOK;
    }
    ret = lkl_sys_pread64((unsigned int) ocb->fd, buf, nbytes, readpos);
    if (ret < 0)
        return lkl_errno(ret);
    if ((xtype & _IO_XTYPE_MASK) == _IO_XTYPE_NONE)
        ocb->pos = readpos + (off_t) ret;

    _IO_SET_READ_NBYTES(ctp, (size_t) ret);
    if (ret > 0)
        return IOSERV_PTR(ctp, buf, (size_t) ret);
    return EOK;
}

static int lklfs_stat(ioserv_context_t *ctp,
                      io_stat_t *msg,
                      struct lklfs_ocb *ocb)
{
    int err;

    if (ocb->kind == LKLFS_OCB_TEXT) {
        memset(&msg->o, 0, sizeof(msg->o));
        msg->o.st_mode = S_IFREG | 0444;
        msg->o.st_nlink = 1;
        msg->o.st_size = (off_t) ocb->text_len;
        msg->o.st_blksize = 512;
        msg->o.st_blocks = 1;
        return IOSERV_PTR(ctp, &msg->o, sizeof(msg->o));
    }
    if ((err = lklfs_live_stat(ocb, &msg->o)) != EOK)
        return err;
    return IOSERV_PTR(ctp, &msg->o, sizeof(msg->o));
}

static int lklfs_lseek(ioserv_context_t *ctp,
                       io_lseek_t *msg,
                       struct lklfs_ocb *ocb)
{
    off_t newpos;

    if (ocb->kind == LKLFS_OCB_TEXT) {
        switch (msg->i.whence) {
        case SEEK_SET:
            newpos = (off_t) msg->i.offset;
            break;
        case SEEK_CUR:
            if (seek_add(ocb->pos, (off_t) msg->i.offset, &newpos) < 0)
                return EOVERFLOW;
            break;
        case SEEK_END:
            if (seek_add((off_t) ocb->text_len, (off_t) msg->i.offset,
                         &newpos) < 0)
                return EOVERFLOW;
            break;
        default:
            return EINVAL;
        }
        if (newpos < 0)
            return EINVAL;
        ocb->pos = newpos;
        if (msg->i.combine_len & _IO_COMBINE_FLAG)
            return EOK;
        msg->o = (uint64_t) ocb->pos;
        return IOSERV_PTR(ctp, &msg->o, sizeof(msg->o));
    }

    /* A directory is read through getdents64 at the LKL descriptor's own
     * offset, a piece at a time into dirbuf, so ocb->pos means nothing for it.
     * A rewind (rewinddir) sends the descriptor back to the first entry and
     * drops the buffered piece; a query (SEEK_CUR by 0, as ftell makes) moves
     * nothing. Both answer 0, as readdir keeps no byte position. Any other seek
     * is EINVAL until seekdir has offsets to seek to.
     */
    if (ocb->is_dir) {
        if (msg->i.offset != 0 ||
            (msg->i.whence != SEEK_SET && msg->i.whence != SEEK_CUR))
            return EINVAL;
        if (msg->i.whence == SEEK_SET) {
            long long ret = lkl_sys_lseek((unsigned int) ocb->fd, 0, SEEK_SET);

            if (ret < 0)
                return lkl_errno((long) ret);
            ocb->dirbuf_pos = 0;
            ocb->dirbuf_len = 0;
        }
        if (msg->i.combine_len & _IO_COMBINE_FLAG)
            return EOK;
        msg->o = 0;
        return IOSERV_PTR(ctp, &msg->o, sizeof(msg->o));
    }

    /* ocb->pos is the single source of truth: every read re-seeks the LKL fd to
     * it, so resolve whence here instead of trusting the fd's implicit offset
     * (which an intervening pread would have moved).
     */
    switch (msg->i.whence) {
    case SEEK_SET:
        newpos = (off_t) msg->i.offset;
        break;
    case SEEK_CUR:
        if (seek_add(ocb->pos, (off_t) msg->i.offset, &newpos) < 0)
            return EOVERFLOW;
        break;
    case SEEK_END: {
        int err = lklfs_refresh_stat(ocb); /* another descriptor may grow it */

        if (err != EOK)
            return err;
        if (seek_add((off_t) ocb->st.st_size, (off_t) msg->i.offset, &newpos) <
            0)
            return EOVERFLOW;
        break;
    }
    default:
        return EINVAL;
    }
    if (newpos < 0)
        return EINVAL;
    ocb->pos = newpos;
    if (msg->i.combine_len & _IO_COMBINE_FLAG)
        return EOK;

    msg->o = (uint64_t) ocb->pos;
    return IOSERV_PTR(ctp, &msg->o, sizeof(msg->o));
}

static int lklfs_close_ocb(ioserv_context_t *ctp,
                           void *reserved,
                           struct lklfs_ocb *ocb)
{
    (void) ctp;
    (void) reserved;
    rtmux_lkl_admission_wait(ctp, NULL, ocb);
    ocb_free(ocb);
    rtmux_lkl_admission_unlock(ctp, NULL, ocb);
    return EOK;
}

static int lklfs_devctl(ioserv_context_t *ctp,
                        io_devctl_t *msg,
                        struct lklfs_ocb *ocb)
{
    int oflag, err;

    if (msg->i.devctl_cmd == DEVCTL_GET_FLAGS) {
        if (!ocb)
            return EINVAL;
        oflag = io_oflag(ocb->ioflag, ~0u);
        return ioserv_devctl_reply(ctp, msg, &oflag, sizeof oflag);
    }
    if (msg->i.devctl_cmd == DEVCTL_SET_FLAGS) {
        if (!ocb)
            return EINVAL;
        if ((err = ioserv_devctl_int(ctp, msg, &oflag)) != EOK)
            return err;

        /* LKL appends every write to an append-only inode; as on Linux, its
         * open keeps O_APPEND.
         */
        if (ocb->lkl_append && (oflag & O_APPEND) == 0)
            return EPERM;
        ocb->ioflag = io_setflag(ocb->ioflag, oflag);
        return EOK;
    }
    if (msg->i.devctl_cmd == DEVCTL_GET_MOUNT_FLAGS) {
        int flags = lklfs_rw ? 0 : (int) _MOUNT_READONLY;

        return ioserv_devctl_reply(ctp, msg, &flags, sizeof flags);
    }
    if (msg->i.devctl_cmd == DEVCTL_STATVFS) {
        struct lkl_statfs sfs;
        struct statvfs stv;
        long ret;

        if (!ocb || ocb->kind != LKLFS_OCB_LKL || ocb->fd < 0)
            return EINVAL;
        ret = lkl_sys_fstatfs((unsigned int) ocb->fd, &sfs);
        if (ret < 0)
            return lkl_errno(ret);
        lkl_statfs_to_statvfs(&sfs, &stv);
        return ioserv_devctl_reply(ctp, msg, &stv, sizeof stv);
    }
    if (msg->i.devctl_cmd == DEVCTL_FS_SYNC) {
        /* sync(2) has no failure code; this commits every LKL mount. */
        (void) lkl_sys_sync();
        return EOK;
    }
    return ENOSYS;
}

static int lklfs_msg(ioserv_context_t *ctp,
                     io_msg_t *msg,
                     struct lklfs_ocb *ocb)
{
    struct _io_native_hdr *hdr = (struct _io_native_hdr *) (void *) msg;

    if (!ocb)
        return EBADF;
    if (msg->i.protocol != _IOMSG_RTMUX_NATIVE)
        return ENOSYS;
    if (ctp->size < (int) sizeof(*hdr) || hdr->version != _IO_NATIVE_VERSION ||
        hdr->nxfers > _IO_NATIVE_CAP_TRANSFER_MAX)
        return EINVAL;

    switch (msg->i.subtype) {
    case _IO_NATIVE_STAT: {
        struct stat *st = (struct stat *) (void *) msg;

        if (ctp->size < (int) sizeof(struct _io_native_stat))
            return EINVAL;
        if (ocb->kind == LKLFS_OCB_TEXT) {
            memset(st, 0, sizeof(*st));
            st->st_mode = S_IFREG | 0444;
            st->st_nlink = 1;
            st->st_size = (off_t) ocb->text_len;
            st->st_blksize = 512;
            st->st_blocks = 1;
            return IOSERV_PTR(ctp, st, sizeof(*st));
        }
        {
            int err = lklfs_live_stat(ocb, st);

            if (err != EOK)
                return err;
        }
        return IOSERV_PTR(ctp, st, sizeof(*st));
    }
    case _IO_NATIVE_READ: {
        struct _io_native_read *rd = (struct _io_native_read *) (void *) msg;
        size_t nbytes;
        long ret;

        if (ctp->size < (int) sizeof(*rd))
            return EINVAL;
        if ((ocb->ioflag & _IO_FLAG_RD) == 0)
            return EBADF;
        if (ocb->kind == LKLFS_OCB_TEXT) {
            if (rd->offset >= (uint64_t) ocb->text_len) {
                SETIOV(ctp->iov, NULL, 0);
                return IOSERV_NPARTS(1);
            }
            nbytes = ocb->text_len - (size_t) rd->offset;
            if (nbytes > rd->nbytes)
                nbytes = rd->nbytes;
            SETIOV(ctp->iov, ocb->text + rd->offset, nbytes);
            return IOSERV_NPARTS(1);
        }
        if (ocb->is_dir)
            return EISDIR;
        if (rd->offset > (uint64_t) INT64_MAX) { /* past any file */
            SETIOV(ctp->iov, NULL, 0);
            return IOSERV_NPARTS(1);
        }
        /* pread64 stops at the live end of file (see lklfs_read). */
        nbytes = rd->nbytes;
        if (nbytes > (size_t) (INT64_MAX - (off_t) rd->offset))
            nbytes = (size_t) (INT64_MAX - (off_t) rd->offset);
        {
            int err = lklfs_read_bound(ctp, ocb, (off_t) rd->offset, &nbytes);

            if (err != EOK)
                return err;
        }
        if (nbytes == 0) {
            SETIOV(ctp->iov, NULL, 0);
            return IOSERV_NPARTS(1);
        }
        if (lklfs_read_streams(ctp, &nbytes)) { /* written in pieces */
            size_t done;
            int err; /* the reply has no count: any error is the error */

            err = lklfs_read_reply(ctp, ocb, nbytes, (off_t) rd->offset, &done);
            if (err != EOK)
                return err;
            SETIOV(ctp->iov, NULL, 0);
            return IOSERV_NPARTS(1);
        }

        char *buf = (char *) (void *) msg;
        ret = lkl_sys_pread64((unsigned int) ocb->fd, buf, nbytes,
                              (off_t) rd->offset);
        if (ret < 0)
            return lkl_errno(ret);
        SETIOV(ctp->iov, buf, (size_t) ret);
        return IOSERV_NPARTS(1);
    }
    case _IO_NATIVE_WRITE: {
        struct _io_native_write *wr = (struct _io_native_write *) (void *) msg;

        if (!lklfs_rw)
            return EROFS;
        if (ctp->size < (int) sizeof(*wr))
            return EINVAL;
        if (ocb->kind == LKLFS_OCB_TEXT)
            return EROFS;
        if ((ocb->ioflag & _IO_FLAG_WR) == 0)
            return EBADF;
        if (ocb->is_dir)
            return EISDIR;
        if (wr->nbytes > (size_t) ctp->size - sizeof(*wr))
            return EINVAL;
        if (wr->offset > (uint64_t) INT64_MAX - wr->nbytes)
            return EINVAL;

        /* The native write is positioned, but on an O_APPEND open it appends,
         * as it did when the LKL descriptor carried O_APPEND; F_SETFL now turns
         * that off.
         */
        off_t pos = (off_t) wr->offset;
        size_t done;
        int err;

        /* The payload all arrived in the receive buffer (checked above). */
        err = lklfs_write_at(ctp, ocb, offsetof(struct _io_native_write, data),
                             wr->nbytes, false, &pos, &done);
        if (err != EOK && done == 0)
            return err;
        _IO_SET_WRITE_NBYTES(ctp, done);
        return EOK;
    }
    case _IO_NATIVE_CTL_WRITE:
        return EROFS;
    default:
        return ENOSYS;
    }
}

static int lklfs_sync(ioserv_context_t *ctp,
                      io_sync_t *msg,
                      struct lklfs_ocb *ocb)
{
    (void) ctp;
    (void) msg;
    if (!ocb)
        return EINVAL;
    if (ocb->kind == LKLFS_OCB_LKL && ocb->fd >= 0) {
        long ret = lkl_sys_fsync((unsigned int) ocb->fd);

        if (ret < 0)
            return lkl_errno(ret);
    }
    return EOK;
}

static int lklfs_fdinfo(ioserv_context_t *ctp,
                        io_fdinfo_t *msg,
                        struct lklfs_ocb *ocb)
{
    if (!ocb)
        return EINVAL;
    if (ocb->kind != LKLFS_OCB_LKL || !ocb->is_dir)
        return ENOSYS;
    return ioserv_fdinfo_reply(ctp, msg, (uint32_t) ocb->st.st_mode,
                               (uint64_t) ocb->pos, (uint64_t) ocb->st.st_size,
                               ocb->path);
}

static const ioserv_ops_t lklfs_io_funcs = {
    .nfuncs = IOSERV_IO_NFUNCS,
    .read = lklfs_read,
    .write = lklfs_write,
    .close_ocb = lklfs_close_ocb,
    .stat = lklfs_stat,
    .devctl = lklfs_devctl,
    .fdinfo = lklfs_fdinfo,
    .lseek = lklfs_lseek,
    .msg = lklfs_msg,
    .lock_ocb = lklfs_admission_lock,
    .unlock_ocb = lklfs_admission_unlock,
    .sync = lklfs_sync,
};

static const ioserv_connect_ops_t lklfs_connect_funcs = {
    .nfuncs = IOSERV_CONNECT_NFUNCS,
    .open = lklfs_open,
    .unlink = lklfs_unlink,
    .rename = lklfs_rename,
    .readlink = lklfs_readlink,
};

static int serve_ext4(const char *path, const char *root, int readonly)
{
    struct lkl_disk disk;
    alignas(8) char dirbuf[LKLFS_DIRENT_BUFSZ];
    dispatch_t *dpp;
    long ret;
    long rootfd;
    int fd;
    int disk_id;

    lklfs_rw = readonly ? 0 : 1;
    if (snprintf(lklfs_source, sizeof(lklfs_source), "%s", path) >=
        (int) sizeof(lklfs_source)) {
        fprintf(stderr, "lkl-fsd: source path too long %s\n", path);
        return -1;
    }
    if (!root || root[0] != '/' ||
        snprintf(lklfs_root, sizeof(lklfs_root), "%s", root) >=
            (int) sizeof(lklfs_root)) {
        fprintf(stderr, "lkl-fsd: invalid mountpoint %s\n",
                root ? root : "(null)");
        return -1;
    }
    /* ipc-send: lkl-fsd -> dev-nvme */
    fd = open(path, readonly ? O_RDONLY : O_RDWR);
    if (fd < 0) {
        fprintf(stderr, "lkl-fsd: open %s: %s\n", path, strerror(errno));
        return -1;
    }
    memset(&disk, 0, sizeof(disk));
    disk.fd = fd;
    disk.ops = &lkl_dev_blk_ops;
    disk_id = lkl_disk_add(&disk);
    if (disk_id < 0) {
        fprintf(stderr, "lkl-fsd: lkl_disk_add: %s\n", lkl_strerror(disk_id));
        close(fd);
        return -1;
    }
    ret = lkl_mount_dev((unsigned int) disk_id, 0, "ext4",
                        readonly ? LKL_MS_RDONLY : 0,
                        readonly          ? "noload"
                        : defer_writeback ? "commit=3600,noinit_itable"
                                          : "",
                        lklfs_mount, sizeof(lklfs_mount));
    if (ret < 0) {
        fprintf(stderr, "lkl-fsd: lkl_mount_dev ext4: %s\n",
                lkl_strerror((int) ret));
        lkl_disk_remove(disk);
        close(fd);
        return -1;
    }
    rootfd = lkl_sys_open(lklfs_mount, LKL_O_RDONLY | LKL_O_DIRECTORY, 0);
    if (rootfd < 0) {
        fprintf(stderr, "lkl-fsd: open mounted root: %s\n",
                lkl_strerror((int) rootfd));
        goto fail_mounted;
    }
    ret = lkl_sys_getdents64((unsigned int) rootfd,
                             (struct lkl_linux_dirent64 *) (void *) dirbuf,
                             sizeof(dirbuf));
    lkl_sys_close((unsigned int) rootfd);
    if (ret < 0) {
        fprintf(stderr, "lkl-fsd: read mounted root: %s\n",
                lkl_strerror((int) ret));
        goto fail_mounted;
    }

    /* The client has applied its umask to the mode it creates with. */
    (void) lkl_sys_umask(0);

    dpp = rtmux_lkl_dispatch_begin("lkl-fsd");
    if (!dpp)
        goto fail_mounted;
    ino_t root_ino;
    int id = ioserv_attach(dpp, NULL, lklfs_root, _FTYPE_ANY, IOSERV_FLAG_DIR,
                           &lklfs_connect_funcs, &lklfs_io_funcs, NULL);
    if (id == -1 || ioserv_devino(id, &lklfs_devno, &root_ino) == -1) {
        fprintf(stderr, "lkl-fsd: attach %s: %s\n", lklfs_root,
                strerror(errno));
        goto fail_mounted;
    }
    if (ioserv_attach(dpp, NULL, "/ctl", _FTYPE_ANY, 0, &lklfs_connect_funcs,
                      &lklfs_io_funcs, (void *) &lklfs_ctl_export) == -1 ||
        ioserv_attach(dpp, NULL, "/stats", _FTYPE_ANY, 0, &lklfs_connect_funcs,
                      &lklfs_io_funcs, (void *) &lklfs_stats_export) == -1 ||
        ioserv_attach(dpp, NULL, "/mounts", _FTYPE_ANY, 0, &lklfs_connect_funcs,
                      &lklfs_io_funcs, (void *) &lklfs_mounts_export) == -1) {
        fprintf(stderr, "lkl-fsd: attach control files: %s\n", strerror(errno));
        goto fail_mounted;
    }
    fprintf(stderr, "lkl-fsd: serving %s at %s\n", path, lklfs_root);
    return rtmux_lkl_dispatch_serve(dpp, "lkl-fsd");

    /* Nothing was served yet: unmount, so a writable image is left clean. */
fail_mounted:
    (void) lkl_umount_dev((unsigned int) disk_id, 0, 0, 1000);
    lkl_disk_remove(disk);
    close(fd);
    return -1;
}

int main(int argc, char **argv)
{
    int ret;

    /* Poison every OCB slot before the first alloc so the alloc-time check has
     * a known-good baseline (no-op in a non-canary build).
     */
    pool_canary_init(lklfs_ocbs, LKLFS_MAX_OCB);

    if (argc == 2 && !strcmp(argv[1], "--host-selftest"))
        return rtmux_lkl_host_selftest() == 0 ? EXIT_SUCCESS : EXIT_FAILURE;

#ifdef CONFIG_SERVER_POOL_CANARY
    if (argc == 2 && !strcmp(argv[1], "--canary-selftest"))
        canary_selftest();
#endif

    /* Comes last, and is taken off before the other arguments are read. */
    if (argc > 3 && !strcmp(argv[argc - 1], "--defer-writeback")) {
        defer_writeback = 1;
        --argc;
    }

    if (argc != 1 && !(argc == 2 && !strcmp(argv[1], "--boot-only")) &&
        !(argc == 2 && !strcmp(argv[1], "--crash-after-start")) &&
        !(argc >= 3 && argc <= 5 &&
          (!strcmp(argv[1], "--serve-ext4") ||
           !strcmp(argv[1], "--serve-ext4-crash-on-open")))) {
        fprintf(
            stderr,
            "usage: lkl-fsd [--host-selftest|--boot-only|--crash-after-start|"
            "--serve-ext4[-crash-on-open] image [mountpoint] [-r] "
            "[--defer-writeback]]\n");
        return EXIT_FAILURE;
    }

    rtmux_lkl_status("lkl-fsd: init\n");
    ret = lkl_init(&lkl_host_ops);
    if (ret < 0) {
        fprintf(stderr, "lkl-fsd: lkl_init: %s\n", lkl_strerror(ret));
        return EXIT_FAILURE;
    }
    if (start_lkl() < 0) {
        lkl_cleanup();
        return EXIT_FAILURE;
    }

    /* lkl-fsd has no delegated MMIO window; once the LKL stack is up, no later
     * request path should acquire new specific-address physical mappings.
     */
    if (rtmux_phys_contain() != EOK) {
        fprintf(stderr, "lkl-fsd: rtmux_phys_contain: %s\n", strerror(errno));
        lkl_cleanup();
        return EXIT_FAILURE;
    }
    if (argc == 2 && !strcmp(argv[1], "--crash-after-start")) {
        volatile int *crash = (volatile int *) 0;

        *crash = 1;
    }
    if (argc == 2) {
        lkl_cleanup();
        return EXIT_SUCCESS;
    }
    if (argc >= 3 && (!strcmp(argv[1], "--serve-ext4") ||
                      !strcmp(argv[1], "--serve-ext4-crash-on-open"))) {
        const char *root = "/fs/root";
        int readonly = 0;

        crash_on_open = !strcmp(argv[1], "--serve-ext4-crash-on-open");

        /* Trailing args after the image are an optional mountpoint and/or the
         * "-r" readonly token, in either order.
         */
        for (int i = 3; i < argc; i++) {
            if (!strcmp(argv[i], "-r"))
                readonly = 1;
            else
                root = argv[i];
        }
        return serve_ext4(argv[2], root, readonly) < 0 ? EXIT_FAILURE
                                                       : EXIT_SUCCESS;
    }
    rtmux_lkl_status(
        "lkl-fsd: bring-up smoke OK (ext4 image backend; no I/O service loop "
        "yet)\n");
    rtmux_lkl_status("lkl-fsd: planned export surface:\n");
    for (size_t i = 0; i < sizeof(exports) / sizeof(exports[0]); i++)
        puts(exports[i]);
    lkl_cleanup();
    return EXIT_SUCCESS;
}
