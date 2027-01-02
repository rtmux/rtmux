/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * cpiofs - read-only I/O service for the CPIO ramdisk.
 *
 * Mounts the in-memory CPIO archive (loaded by the kernel from the "ramdisk"
 * asinfo entry) at /. Files are read directly from the archive data in physical
 * memory, without copying. Opening a file needs search permission on every
 * directory down to it, and read permission when the open asks to read.
 *
 * A symbolic link in the archive is not followed here: a lookup that reaches
 * one gets a link reply, and the client looks the rewritten path up again from
 * the namespace root, so chains, targets outside the archive and the loop limit
 * are the client's. Only readlink and lstat of a final link are served here.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <align.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h> /* PATH_MAX */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <dirent.h>
#include <pthread.h>
#include <sys/cpio.h>
#include <sys/stat.h>
#include <sys/iomsg.h>
#include <sys/mount.h>
#include <sys/syspage.h>
#include <sys/mman.h> /* mmap, MAP_PHYS|MAP_SHARED, NOFD */
#include <devctl/common.h>
#include "cpio-index.h"
#include "externs.h"
#include "root-mutex.h"
#include "pinode.h"
#include "path.h"
#include <ioserv-reply.h>

/* CPIO archive location (filled in by cpiofs_init) */
static const uint8_t *cpio_base;
static size_t cpio_size;
static struct cpio_index cpiofs_index; /* its names, for lookups */
static dev_t cpiofs_devno;

/* Device number of the read-only boot cpio, resolved from stat.st_rdev on any
 * file this service serves. The loader uses it to bind a bootstrap capability
 * grant to the boot image specifically, not to any read-only filesystem. Zero
 * until cpiofs_start registers the device.
 */
dev_t cpiofs_boot_devno(void)
{
    return cpiofs_devno;
}

/* Expose the in-memory boot cpio so roottask-internal code can read a boot file
 * directly (no IPC), e.g. the generated boot-manifest.hashes.
 *
 * Returns 0 and sets base and size once cpiofs_init has mapped the archive, -1
 * before that.
 */
int cpiofs_cpio_image(const uint8_t **base, size_t *size)
{
    if (!cpio_base || cpio_size == 0)
        return -1;
    *base = cpio_base;
    *size = cpio_size;
    return 0;
}

/* per-open state The buffer below holds a path, bound by the system's PATH_MAX
 * rather than a magic literal. POSIX guarantees at least 256; our libc defines
 * PATH_MAX = 1024 (include/limits.h).
 */
#define CPIOFS_PREFIX_MAX PATH_MAX

struct cpiofs_ocb {
    const uint8_t *data; /* pointer into CPIO archive */
    uint32_t size;       /* file size */
    uint32_t mode;       /* file mode */
    uint32_t uid;        /* file owner */
    uint32_t gid;        /* file group */
    bool readable;       /* the open asked to read, and was checked for it */
    pthread_mutex_t pos_lock; /* held from reading pos to storing it */
    off_t pos;                /* current read position */
    /* A directory read's cursor, under pos_lock: the entries of the directory
     * before archive offset dir_off number dir_idx.
     */
    off_t dir_idx;
    size_t dir_off;
    char *prefix; /* directory path for readdir, NULL otherwise */
    int prefix_len;
    bool mapping; /* bound to a VM mapping connection, not a client open */
};

/* One OCB per open file or mapping, taken from the roottask heap as demand
 * requires: every resident dynamic executable keeps a mapping OCB for its libc,
 * so the fixed pool of 128 that stood here capped the resident process count
 * (K26). CPIOFS_MAX_OCBS keeps a runaway client from filling the fixed heap
 * arena; reaching it, or the heap running out, is logged (the first failure and
 * each doubling).
 */
#define CPIOFS_MAX_OCBS 2048

static unsigned ocb_live;
static unsigned ocb_mappings; /* of ocb_live, the ones behind VM mappings */
static unsigned ocb_made; /* of ocb_live, the ones allocated, not reserved */
static unsigned ocb_peak; /* the most ocb_made has been since boot */
static unsigned ocb_failures;

/* OCB use for /sys/kstats; read without a lock, so a moment old. */
void cpiofs_ocb_stats(unsigned *live, unsigned *mappings, unsigned *peak)
{
    *live = __atomic_load_n(&ocb_live, __ATOMIC_RELAXED);
    *mappings = __atomic_load_n(&ocb_mappings, __ATOMIC_RELAXED);
    *peak = __atomic_load_n(&ocb_peak, __ATOMIC_RELAXED);
}

static void ocb_fail_note(const char *what)
{
    unsigned n = __atomic_add_fetch(&ocb_failures, 1, __ATOMIC_RELAXED);

    /* Split mappings from client opens, and give the mapped-file zombie count
     * and the cleaner's state, so the log says what holds the OCBs and, if it
     * is zombies, why the cleaner did not free them.
     */
    if ((n & (n - 1)) == 0) {
        char cleaner[160];

        vm_fd_describe(cleaner, sizeof cleaner);
        root_warn(
            "cpiofs: %s (%u OCBs live, %u for mappings, %u mapped-file "
            "zombies, failure %u)\n",
            what, __atomic_load_n(&ocb_live, __ATOMIC_RELAXED),
            __atomic_load_n(&ocb_mappings, __ATOMIC_RELAXED),
            vm_fd_zombie_count(), n);
        root_warn("cpiofs: mapped-file cleaner: %s\n", cleaner);
    }
}

static struct cpiofs_ocb *ocb_alloc(void)
{
    struct cpiofs_ocb *ocb;
    unsigned live = __atomic_add_fetch(&ocb_live, 1, __ATOMIC_RELAXED);
    unsigned made;
    unsigned peak;

    if (live > CPIOFS_MAX_OCBS) {
        __atomic_sub_fetch(&ocb_live, 1, __ATOMIC_RELAXED);
        ocb_fail_note("OCB limit reached");
        return NULL;
    }
    ocb = calloc(1, sizeof(*ocb));
    if (!ocb) {
        __atomic_sub_fetch(&ocb_live, 1, __ATOMIC_RELAXED);
        ocb_fail_note("roottask heap exhausted allocating an OCB");
        return NULL;
    }
    if (root_mutex_init_pi_r(&ocb->pos_lock) != EOK) {
        free(ocb);
        __atomic_sub_fetch(&ocb_live, 1, __ATOMIC_RELAXED);
        ocb_fail_note("no offset lock for an OCB");
        return NULL;
    }

    /* The peak counts OCBs that exist, not reservations a failed calloc would
     * give back.
     */
    made = __atomic_add_fetch(&ocb_made, 1, __ATOMIC_RELAXED);
    peak = __atomic_load_n(&ocb_peak, __ATOMIC_RELAXED);
    while (made > peak &&
           !__atomic_compare_exchange_n(&ocb_peak, &peak, made, true,
                                        __ATOMIC_RELAXED, __ATOMIC_RELAXED))
        ;
    return ocb;
}

static void ocb_free(struct cpiofs_ocb *ocb)
{
    if (ocb->mapping)
        __atomic_sub_fetch(&ocb_mappings, 1, __ATOMIC_RELAXED);
    (void) pthread_mutex_destroy(&ocb->pos_lock);
    free(ocb->prefix);
    free(ocb);
    __atomic_sub_fetch(&ocb_made, 1, __ATOMIC_RELAXED);
    __atomic_sub_fetch(&ocb_live, 1, __ATOMIC_RELAXED);
}

static int cpiofs_check_perm(ioserv_context_t *ctp,
                             const cpio_file_info_t *info,
                             unsigned want,
                             unsigned ioflag)
{
    if (ioflag & O_REALIDS)
        want |= IOSERV_PERM_REALIDS;
    return ioserv_check_perm(ctp, info->mode, (uid_t) info->uid,
                             (gid_t) info->gid, want);
}

/* Where the walk of a path's directories stopped. */
struct cpiofs_walk {
    int stop;              /* EOK, or ENOENT or ENOTDIR for the prefix at end */
    const char *tail;      /* after a link prefix, the rest; NULL for none */
    cpio_file_info_t link; /* that link, when tail is set */
};

/* Check search permission on each directory of the prefix of path, from the
 * top. The walk stops at a component that is missing or not a directory, and
 * says which in walk->stop, for the lookup of the whole path to report. A
 * symbolic link among them stops it too, with its entry and the rest of the
 * path after it in walk. The root is always searchable.
 */
static int cpiofs_search(ioserv_context_t *ctp,
                         const char *path,
                         unsigned ioflag,
                         struct cpiofs_walk *walk)
{
    char prefix[CPIOFS_PREFIX_MAX];
    cpio_file_info_t info;

    walk->stop = EOK;
    walk->tail = NULL;
    for (const char *s = strchr(path, '/'); s; s = strchr(s + 1, '/')) {
        size_t plen = (size_t) (s - path);
        int err;

        if (plen + 1 > sizeof(prefix))
            return ENAMETOOLONG;
        memcpy(prefix, path, plen);
        prefix[plen] = '\0';
        if (!cpio_index_find(&cpiofs_index, prefix, &info)) {
            walk->stop = ENOENT;
            break;
        }
        if (S_ISLNK(info.mode)) {
            walk->tail = s + 1;
            walk->link = info;
            break;
        }
        if (!S_ISDIR(info.mode)) {
            walk->stop = ENOTDIR;
            break;
        }
        if ((err = cpiofs_check_perm(ctp, &info, S_IXOTH, ioflag)))
            return err;
    }
    return EOK;
}

/* Send the client back to resolve path again through the link entry link, which
 * path names up to tail, the part after the link, or NULL when the link is the
 * final component. The reply is built in linkp, over the header of the connect
 * whose path it sends, with the connect's eflag; the target is sent from the
 * archive, which stays mapped. An empty target names nothing.
 */
static int cpiofs_reply_link(ioserv_context_t *ctp,
                             unsigned eflag,
                             struct _io_connect_link_reply *linkp,
                             const cpio_file_info_t *link,
                             const char *path,
                             const char *tail)
{
    if (link->filesize == 0)
        return ENOENT;
    if (link->filesize > PATH_MAX)
        return ENAMETOOLONG;
    return reply_symlink_text(ctp, eflag, linkp, (const char *) link->data,
                              link->filesize, path,
                              tail ? tail : path + strlen(path));
}

/* Connect function: open */
static int cpiofs_open(ioserv_context_t *ctp,
                       io_open_t *msg,
                       void *extra,
                       void *reserved)
{
    /* Search and lookup see the same name: a raw connect may start with any mix
     * of "/" and "./".
     */
    const char *path = cpio_normalize_name(msg->connect.path);

    root_trace("cpiofs_open: path='%s' scoid=0x%x pid=%d coid=%d\n", path,
               ctp->info.scoid, ctp->info.pid, ctp->info.coid);
    cpio_file_info_t info;

    /* Root directory open ("/rd/" itself) */
    if (path[0] == '\0') {
        /* The root exists, so O_CREAT|O_EXCL is EEXIST. */
        if ((msg->connect.ioflag & (O_CREAT | O_EXCL)) == (O_CREAT | O_EXCL))
            return EEXIST;

        /* Any write intent (write mode or O_TRUNC) on the root directory is
         * EISDIR -- it has no writable form.
         */
        if (msg->connect.ioflag & (_IO_FLAG_WR | O_TRUNC))
            return EISDIR;
        struct cpiofs_ocb *ocb = ocb_alloc();
        if (!ocb)
            return ENOMEM;
        ocb->data = NULL;
        ocb->size = 0;
        ocb->mode = S_IFDIR | 0555;
        ocb->readable = msg->connect.ioflag & _IO_FLAG_RD;
        ocb->pos = 0;
        if (ioserv_open_bind(ctp, ocb, 0) == -1) {
            ocb_free(ocb);
            return errno;
        }
        return EOK;
    }

    struct cpiofs_walk walk;
    int err = cpiofs_search(ctp, path, msg->connect.ioflag, &walk);

    if (err)
        return err;
    if (walk.tail)
        return cpiofs_reply_link(ctp, msg->connect.eflag, &msg->link_reply,
                                 &walk.link, path, walk.tail);

    if (!cpio_index_find(&cpiofs_index, path, &info)) {
        /* On this read-only filesystem O_CREAT of a not-found leaf is EROFS
         * once its path prefix resolves, but path-resolution errors take
         * precedence: a missing prefix component is ENOENT and a non-directory
         * one ENOTDIR before EROFS.
         */
        if (msg->connect.ioflag & O_CREAT)
            return walk.stop != EOK ? walk.stop : EROFS;
        return ENOENT;
    }

    if (S_ISLNK(info.mode)) {
        /* The name exists, whatever the link leads to. */
        if ((msg->connect.ioflag & (O_CREAT | O_EXCL)) == (O_CREAT | O_EXCL))
            return EEXIST;

        /* lstat asks for the link itself, unless a trailing slash asks for what
         * it leads to. Every other lookup follows it.
         */
        if (!S_ISLNK(msg->connect.mode) ||
            (msg->connect.eflag & _IO_CONNECT_EFLAG_DIR))
            return cpiofs_reply_link(ctp, msg->connect.eflag, &msg->link_reply,
                                     &info, path, NULL);
        if (msg->connect.ioflag & (_IO_FLAG_WR | O_TRUNC))
            return EROFS;

        struct cpiofs_ocb *ocb = ocb_alloc();
        if (!ocb)
            return ENOMEM;

        /* Only stat is asked of it: an open of the link reads nothing. */
        ocb->data = info.data;
        ocb->size = info.filesize;
        ocb->mode = S_IFLNK | 0777;
        ocb->uid = info.uid;
        ocb->gid = info.gid;
        if (ioserv_open_bind(ctp, ocb, 0) == -1) {
            ocb_free(ocb);
            return errno;
        }
        return EOK;
    }

    /* Only allow opening regular files and directories */
    if (!S_ISREG(info.mode) && !S_ISDIR(info.mode))
        return ENOSYS;

    /* A trailing slash (EFLAG_DIR, set by the resolver) requires the path to
     * name a directory, so a regular file with a trailing slash is ENOTDIR --
     * checked before the write-intent errno since it is a resolution error.
     */
    if ((msg->connect.eflag & _IO_CONNECT_EFLAG_DIR) && !S_ISDIR(info.mode))
        return ENOTDIR;

    /* O_CREAT|O_EXCL on an existing path is EEXIST regardless of the read-only
     * medium (the file already exists, so no create is attempted).
     */
    if ((msg->connect.ioflag & (O_CREAT | O_EXCL)) == (O_CREAT | O_EXCL))
        return EEXIST;

    /* cpiofs is a read-only filesystem, so any write intent -- a write access
     * mode or O_TRUNC -- fails at open time rather than deferring to a later
     * write. A directory takes the more specific EISDIR; a regular file is
     * EROFS.
     */
    if (msg->connect.ioflag & (_IO_FLAG_WR | O_TRUNC))
        return S_ISDIR(info.mode) ? EISDIR : EROFS;

    /* A final "." is a lookup in the directory it names. */
    if ((msg->connect.eflag & _IO_CONNECT_EFLAG_DOT) && S_ISDIR(info.mode) &&
        (err = cpiofs_check_perm(ctp, &info, S_IXOTH, msg->connect.ioflag)))
        return err;
    if ((msg->connect.ioflag & _IO_FLAG_RD) &&
        (err = cpiofs_check_perm(ctp, &info, S_IROTH, msg->connect.ioflag)))
        return err;

    struct cpiofs_ocb *ocb = ocb_alloc();
    if (!ocb)
        return ENOMEM;

    ocb->data = info.data;
    ocb->size = info.filesize;
    ocb->mode = info.mode;
    ocb->uid = info.uid;
    ocb->gid = info.gid;
    ocb->readable = msg->connect.ioflag & _IO_FLAG_RD;
    ocb->pos = 0;

    /* Store the directory prefix so readdir can filter correctly */
    if (S_ISDIR(info.mode)) {
        size_t plen = strlen(path);
        /* Refuse rather than truncate: a partial path is wrong. */
        if (plen + 1 > CPIOFS_PREFIX_MAX) {
            ocb_free(ocb);
            return ENAMETOOLONG;
        }
        ocb->prefix = strdup(path);
        if (!ocb->prefix) {
            ocb_fail_note("roottask heap exhausted copying a directory path");
            ocb_free(ocb);
            return ENOMEM;
        }
        ocb->prefix_len = (int) plen;
    }

    if (ioserv_open_bind(ctp, ocb, 0) == -1) {
        ocb_free(ocb);
        return errno;
    }
    return EOK;
}

/* A rename first asks whether the old name is here, then to rename it, which
 * the read-only filesystem refuses.
 */
static int cpiofs_rename(ioserv_context_t *ctp,
                         io_rename_t *msg,
                         void *handle,
                         const char *old)
{
    const char *path = cpio_normalize_name(msg->connect.path);
    struct cpiofs_walk walk;
    cpio_file_info_t info;
    int err;

    (void) handle;
    if (old)
        return EROFS;
    if (path[0] == '\0')
        return EOK; /* the root, which the caller refuses as a mount point */
    if ((err = cpiofs_search(ctp, path, msg->connect.ioflag, &walk)))
        return err;
    if (walk.tail)
        return cpiofs_reply_link(ctp, msg->connect.eflag, &msg->link_reply,
                                 &walk.link, path, walk.tail);
    if (!cpio_index_find(&cpiofs_index, path, &info))
        return ENOENT;
    if ((msg->connect.eflag & _IO_CONNECT_EFLAG_DIR) && !S_ISDIR(info.mode))
        return ENOTDIR;
    return EOK;
}

/* readlink gives a final link's target, exactly the bytes the archive holds. A
 * link before the final component, or a trailing slash, which asks for what the
 * link leads to, sends the client to look the path up again.
 */
static int cpiofs_readlink(ioserv_context_t *ctp,
                           io_readlink_t *msg,
                           void *handle,
                           void *reserved)
{
    const char *path = cpio_normalize_name(msg->connect.path);
    struct cpiofs_walk walk;
    cpio_file_info_t info;
    int err;

    (void) handle;
    (void) reserved;
    if (path[0] == '\0')
        return EINVAL; /* the root directory */
    if ((err = cpiofs_search(ctp, path, msg->connect.ioflag, &walk)))
        return err;
    if (walk.tail)
        return cpiofs_reply_link(ctp, msg->connect.eflag, &msg->link_reply,
                                 &walk.link, path, walk.tail);
    if (!cpio_index_find(&cpiofs_index, path, &info))
        return walk.stop != EOK ? walk.stop : ENOENT;
    if (!S_ISLNK(info.mode)) {
        if ((msg->connect.eflag & _IO_CONNECT_EFLAG_DIR) && !S_ISDIR(info.mode))
            return ENOTDIR;
        return EINVAL;
    }
    if (msg->connect.eflag & _IO_CONNECT_EFLAG_DIR)
        return cpiofs_reply_link(ctp, msg->connect.eflag, &msg->link_reply,
                                 &info, path, NULL);
    return reply_symlink_text(ctp, 0, &msg->link_reply,
                              (const char *) info.data, info.filesize, NULL,
                              NULL);
}

/* IO functions: read, stat, lseek, close_ocb, readdir */
static int cpiofs_readdir(ioserv_context_t *ctp, io_read_t *msg, void *handle);

static int cpiofs_read(ioserv_context_t *ctp, io_read_t *msg, void *handle)
{
    struct cpiofs_ocb *ocb = handle;

    if (!ocb) {
        root_log("cpiofs: NULL OCB in %s (pid=%d tid=%d)\n", __func__,
                 ctp->info.pid, ctp->info.tid);
        return EBADF;
    }

    /* Only an open that asked to read was checked for it. */
    if (!ocb->readable)
        return EBADF;

    /* A directory has only its cursor: a pread fails, and neither reads from
     * the cursor nor moves it.
     */
    if (S_ISDIR(ocb->mode))
        return (msg->i.xtype & _IO_XTYPE_MASK) == _IO_XTYPE_NONE
                   ? cpiofs_readdir(ctp, msg, handle)
                   : EISDIR;

    if (!ocb->data)
        return EBADF;

    off_t readpos = 0;
    bool at_offset = false; /* reads and moves the offset of ocb */
    int status = ioserv_read_at(ctp, msg, &at_offset, &readpos);

    if (status != EOK)
        return status;

    /* The archive does not change, so the reply can go after the unlock: the
     * lock makes reading the offset and storing the new one a single step for
     * the threads that share this open file description.
     */
    if (at_offset) {
        root_mutex_lock(&ocb->pos_lock);
        readpos = ocb->pos;
    }

    size_t nbytes = 0;
    if (readpos < (off_t) ocb->size)
        nbytes = min((size_t) msg->i.nbytes, ocb->size - (size_t) readpos);
    if (at_offset) {
        proc_pgrp_loader_window(PGRP_WINDOW_FILE_POS, ctp->info.pid);
        ocb->pos = readpos + (off_t) nbytes;
        pthread_mutex_unlock(&ocb->pos_lock);
    }

    _IO_SET_READ_NBYTES(ctp, nbytes);
    if (nbytes == 0)
        return EOK;

    /* Reply directly from the in-memory CPIO data */
    SETIOV(ctp->iov, (void *) (ocb->data + readpos), nbytes);
    return IOSERV_NPARTS(1);
}

/* The offset of the payload identifies its entry for the archive lifetime. Even
 * an empty entry has its own header before the next payload.
 */
static ino_t cpiofs_inode(const uint8_t *data)
{
    return data ? (ino_t) (data - cpio_base) : 1;
}

/* The stat of ocb's file, as cpiofs_stat replies it and cpiofs_mmap identifies
 * it.
 */
static void cpiofs_fill_stat(const ioserv_context_t *ctp,
                             const struct cpiofs_ocb *ocb,
                             struct stat *st)
{
    memset(st, 0, sizeof *st);
    st->st_mode = ocb->mode;
    st->st_uid = (uid_t) ocb->uid;
    st->st_gid = (gid_t) ocb->gid;
    st->st_size = (off_t) ocb->size;
    st->st_nlink = 1;
    st->st_dev = (ctp->info.srcnd << RTMUX_NODE_BITS) | cpiofs_devno;
    st->st_ino = cpiofs_inode(ocb->data);
    st->st_rdev = st->st_dev;
}

static int cpiofs_stat(ioserv_context_t *ctp, io_stat_t *msg, void *handle)
{
    struct cpiofs_ocb *ocb = handle;

    if (!ocb) {
        root_log("cpiofs: NULL OCB in %s (pid=%d tid=%d)\n", __func__,
                 ctp->info.pid, ctp->info.tid);
        return EBADF;
    }

    cpiofs_fill_stat(ctp, ocb, &msg->o);
    return IOSERV_PTR(ctp, &msg->o, sizeof(msg->o));
}

static int cpiofs_fdinfo(ioserv_context_t *ctp, io_fdinfo_t *msg, void *handle)
{
    struct cpiofs_ocb *ocb = handle;
    char path[CPIOFS_PREFIX_MAX + 1];
    off_t pos;

    if (!ocb) {
        root_log("cpiofs: NULL OCB in %s (pid=%d tid=%d)\n", __func__,
                 ctp->info.pid, ctp->info.tid);
        return EBADF;
    }
    if (!S_ISDIR(ocb->mode))
        return ENOSYS;

    if (snprintf(path, sizeof path, "/%s", ocb->prefix_len ? ocb->prefix : "") <
        0)
        return EINVAL;
    root_mutex_lock(&ocb->pos_lock); /* a directory read may be moving it */
    pos = ocb->pos;
    pthread_mutex_unlock(&ocb->pos_lock);
    return ioserv_fdinfo_reply(ctp, msg, ocb->mode, (uint64_t) pos,
                               (uint64_t) ocb->size, path);
}

static int cpiofs_lseek(ioserv_context_t *ctp, io_lseek_t *msg, void *handle)
{
    struct cpiofs_ocb *ocb = handle;
    off_t newpos = 0;
    int err;

    if (!ocb) {
        root_log("cpiofs: NULL OCB in %s (pid=%d tid=%d)\n", __func__,
                 ctp->info.pid, ctp->info.tid);
        return EBADF;
    }

    root_mutex_lock(&ocb->pos_lock);
    err = ioserv_seek_pos(msg, ocb->pos, (off_t) ocb->size, &newpos);
    if (err == EOK)
        ocb->pos = newpos;
    pthread_mutex_unlock(&ocb->pos_lock);

    if (err != EOK)
        return err;
    return ioserv_seek_reply(ctp, msg, newpos);
}

static int cpiofs_close_ocb(ioserv_context_t *ctp, void *reserved, void *handle)
{
    if (!handle) {
        root_log("cpiofs: NULL OCB in %s (pid=%d tid=%d)\n", __func__,
                 ctp->info.pid, ctp->info.tid);
        return EOK;
    }
    ocb_free(handle);
    return EOK;
}

/* Readdir context for the CPIO iteration callback How many archive entries a
 * directory read looks at with the offset lock held: one that has given no
 * entry by then lets the lock go and goes on.
 */
#define CPIOFS_DIR_SCAN 64

/* One hold of the offset lock of a directory read: take the entries from the
 * cursor on, skipping to pos (a seek moves pos alone), into dp, until it is
 * full, the archive ends, or CPIOFS_DIR_SCAN entries have been looked at. True
 * once the read is done: an entry given, the end, or the first entry too large.
 */
static bool readdir_step(struct cpiofs_ocb *ocb,
                         struct dirent *dp,
                         size_t max_bytes,
                         size_t *used,
                         bool *full)
{
    const char *prefix = ocb->prefix_len > 0 ? ocb->prefix : NULL;
    cpio_file_info_t info;

    if (ocb->pos < ocb->dir_idx) {
        ocb->dir_idx = 0;
        ocb->dir_off = 0;
    }
    for (unsigned n = 0; n < CPIOFS_DIR_SCAN; ++n) {
        size_t next = ocb->dir_off;
        const char *name;

        if (!cpio_next(cpio_base, cpio_size, &next, &info))
            return true; /* the end */
        name = cpio_child_name(info.filename, prefix, (size_t) ocb->prefix_len);
        if (name && ocb->dir_idx >= ocb->pos) {
            if (ioserv_dirent_add(dp, max_bytes, used, cpiofs_inode(info.data),
                                  0, name, strlen(name)) < 0) {
                *full = true;
                return true; /* it and the rest go in the next read */
            }
            ocb->pos = ocb->dir_idx + 1;
        }
        if (name)
            ocb->dir_idx++;
        ocb->dir_off = next;
    }
    return *used != 0;
}

/* A read of a directory gives the entries from the offset on, one index per
 * entry. A cursor in the archive makes each read go on from where the last one
 * stopped; one after a seek back starts from the beginning. The offset lock is
 * held for CPIOFS_DIR_SCAN entries at most at a time, and the entries of one
 * read are taken in one hold, so each goes to one reader.
 */
static int cpiofs_readdir(ioserv_context_t *ctp, io_read_t *msg, void *handle)
{
    struct cpiofs_ocb *ocb = handle;

    if (!S_ISDIR(ocb->mode))
        return ENOTDIR;

    /* Use the message buffer area for directory entries */
    struct dirent *dp = (struct dirent *) (void *) msg;
    size_t max_bytes = min((size_t) msg->i.nbytes, ioserv_msg_room(ctp));
    size_t used = 0;
    bool full = false;
    bool done;

    /* The entries go out in this worker's own message buffer, so the lock ends
     * with each step.
     */
    do {
        root_mutex_lock(&ocb->pos_lock);
        done = readdir_step(ocb, dp, max_bytes, &used, &full);
        proc_pgrp_loader_window(PGRP_WINDOW_FILE_POS, ctp->info.pid);
        pthread_mutex_unlock(&ocb->pos_lock);
    } while (!done);
    if (full && used == 0)
        return EINVAL;

    _IO_SET_READ_NBYTES(ctp, used);
    if (used > 0) {
        SETIOV(ctp->iov, dp, used);
        return IOSERV_NPARTS(1);
    }
    return EOK;
}

static int cpiofs_devctl(ioserv_context_t *ctp, io_devctl_t *msg, void *handle)
{
    (void) handle;
    root_trace("cpiofs_devctl: devctl_cmd=0x%x pid=%d\n", msg->i.devctl_cmd,
               ctp->info.pid);

    if (msg->i.devctl_cmd == DEVCTL_SET_FLAGS)
        return EOK;

    if (msg->i.devctl_cmd == DEVCTL_GET_MOUNT_FLAGS) {
        /* Report as read-only but NOT noexec — executables are allowed */
        int flags = _MOUNT_READONLY;
        return ioserv_devctl_reply(ctp, msg, &flags, sizeof flags);
    }

    if (msg->i.devctl_cmd == DEVCTL_STATVFS) {
        struct statvfs *stv = (struct statvfs *) (void *) (msg + 1);

        memset(stv, 0, sizeof(*stv));
        stv->f_bsize = 512;
        stv->f_frsize = 512;
        stv->f_blocks = (fsblkcnt_t) ((cpio_size + 511U) / 512U);
        stv->f_bfree = 0;
        stv->f_bavail = 0;
        stv->f_flag = ST_RDONLY;
        stv->f_namemax = NAME_MAX;
        memcpy(stv->f_basetype, "cpiofs", sizeof("cpiofs"));
        return ioserv_devctl_reply(ctp, msg, stv, sizeof *stv);
    }

    return ENOSYS;
}

static int cpiofs_mmap(ioserv_context_t *ctp, io_mmap_t *msg, void *handle)
{
    struct cpiofs_ocb *oldocb = handle;
    struct cpiofs_ocb *ocb;
    struct stat st;

    if (!oldocb) {
        root_log("cpiofs: NULL OCB in %s (pid=%d tid=%d)\n", __func__,
                 ctp->info.pid, ctp->info.tid);
        return EBADF;
    }

    root_trace("cpiofs_mmap: coid=%d pid=%d prot=%x offset=%lx\n",
               msg->i.info.coid, msg->i.info.pid, msg->i.prot,
               (unsigned long) msg->i.offset);

    if (!oldocb->readable)
        return EACCES;
    if (msg->i.flags & _IO_MMAP_IDENT_ONLY) {
        cpiofs_fill_stat(ctp, oldocb, &st);
        _io_mmap_reply_ident_only(&msg->o, &st, _MOUNT_READONLY);
        return IOSERV_PTR(ctp, &msg->o, sizeof msg->o);
    }

    /* Create a new OCB for the VM mapping connection. The VM path sends
     * _IO_MMAP on a fresh connect_attach, so bind an OCB to that connection
     * before subsequent proc_read calls look up the file data.
     */
    if (!(ocb = ocb_alloc()))
        return ENOMEM;

    ocb->data = oldocb->data;
    ocb->size = oldocb->size;
    ocb->mode = oldocb->mode;
    ocb->uid = oldocb->uid;
    ocb->gid = oldocb->gid;
    ocb->readable = true;
    ocb->pos = 0;
    ocb->mapping = true;
    __atomic_add_fetch(&ocb_mappings, 1, __ATOMIC_RELAXED);

    if (ioserv_open_bind(ctp, ocb, 0) == -1) {
        ocb_free(ocb);
        return errno;
    }

    /* Say which file this is, as cpiofs_stat would, and that the file system is
     * read-only, so the mapper can share the mapping without an fstat and a
     * devctl.
     */
    cpiofs_fill_stat(ctp, ocb, &st);
    memset(&msg->o, 0, sizeof(msg->o));
    msg->o.coid = ctp->info.coid;
    _io_mmap_reply_ident(&msg->o, &st, _MOUNT_READONLY);

    return IOSERV_PTR(ctp, &msg->o, sizeof(msg->o));
}

/* Function tables and initialization */

static const ioserv_ops_t cpiofs_io_funcs = {
    .nfuncs = IOSERV_IO_NFUNCS,
    .read = cpiofs_read,
    .close_ocb = cpiofs_close_ocb,
    .stat = cpiofs_stat,
    .devctl = cpiofs_devctl,
    .fdinfo = cpiofs_fdinfo,
    .lseek = cpiofs_lseek,
    .mmap = cpiofs_mmap,
    .sync = ioserv_sync_nothing,
};

static const ioserv_connect_ops_t cpiofs_connect_funcs = {
    .nfuncs = IOSERV_CONNECT_NFUNCS,
    .open = cpiofs_open,
    .readlink = cpiofs_readlink,
    .rename = cpiofs_rename,
};

/* Walk asinfo callback to find the ramdisk's physical range. */
static paddr_t cpio_phys_start;
static paddr_t cpio_phys_end;

static int find_ramdisk(struct asinfo_entry *as, char *name, void *data)
{
    (void) name;
    (void) data;
    cpio_phys_start = as->start;
    cpio_phys_end = as->end;
    return 0; /* stop after first match */
}

int cpiofs_init(void)
{
    ioserv_attr_t rattr;

    /* Locate the CPIO archive in physical memory */
    walk_asinfo("ramdisk", find_ramdisk, NULL);
    if (cpio_phys_start == 0 || cpio_phys_end == 0) {
        root_log("cpiofs: ramdisk not found in asinfo\n");
        return -1;
    }

    /* Map the CPIO archive into roottask's user VA.
     *
     * cpiofs_init runs during boot, BEFORE message_start kicks off the pool
     * dispatch threads. The libc mmap() wrapper does msg_sendnc(VM_COID, ...) —
     * i.e., roottask sends a sync message to itself. With no receiver yet, that
     * self-deadlocks (STATE_SEND forever). as_mmap() bypasses the message hop
     * but still derefs prp->memory and adp->{rlimit,…} which faults from U-mode
     * (kernel heap is PTE_U=0).
     *
     * The bootstrap helper roottask_mmap_phys_user does the work entirely
     * kernel-side: looks up roottask's adp, picks a fixed-VA slot above
     * 0xc1000000, and installs PTEs via cpu_pte_manipulate. See
     * internal/include/sys/calls.h for the full rationale.
     */
    cpio_size = (size_t) (cpio_phys_end - cpio_phys_start + 1);
    {
        uintptr_t va;
        int r = roottask_mmap_phys_user((paddr_t) cpio_phys_start, cpio_size,
                                        PROT_READ, 0, &va);
        if (r != EOK) {
            root_log(
                "cpiofs: roottask_mmap_phys_user(MAP_PHYS) of [%lx..%lx] "
                "failed: %d\n",
                (unsigned long) cpio_phys_start, (unsigned long) cpio_phys_end,
                r);
            return -1;
        }
        cpio_base = (const uint8_t *) va;
    }

    if (!cpio_check_valid(cpio_base, cpio_size)) {
        root_log("cpiofs: invalid CPIO archive at %p\n", cpio_base);
        return -1;
    }
    if (!cpio_index_init(&cpiofs_index, cpio_base, cpio_size))
        root_warn("cpiofs: no memory to index the archive; lookups scan it\n");

    root_dbg("cpiofs: CPIO archive at %p (PA %lx), %lu bytes\n", cpio_base,
             (unsigned long) cpio_phys_start, (unsigned long) cpio_size);

    memset(&rattr, 0, sizeof(rattr));

    /* Mount the CPIO image at the namespace root. Other I/O services (procfs at
     * /proc, sysfs at /sys, devnull at /dev/null, …) are mounted on
     * more-specific paths and win the longest-prefix match. romfs mounted at
     * /usr by init takes everything under /usr away from cpio.
     */
    if (ioserv_attach(dpp, &rattr, "/", 0, IOSERV_FLAG_DIR,
                      &cpiofs_connect_funcs, &cpiofs_io_funcs, 0) == -1) {
        root_log("cpiofs: ioserv_attach failed\n");
        return -1;
    }

    hwres_proc_devno("rd", &cpiofs_devno, -1, 0);

    return 0;
}
