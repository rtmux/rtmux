/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <devctl/common.h>
#include <stdatomic.h>
#include <fcntl.h>
#include <stdio.h>
#include <sys/elf.h>
#include <sys/mount.h>
#include "externs.h"
#include <sys/ioserv.h>
#include <time.h>
#include "as.h"
#include "mm-internal.h"
#include "vm-fd-cleaner.h"
#include "vm-fd-hold.h"
#include "process.h"
#include "root-process.h"


/* Functions to handle mmap'ing of generic files. */

static vector_t vm_fd_vector;
static struct fdmem_index_node *fdmem_server_index;
static unsigned fdmem_server_nodes;
static int vm_fd_code;
static int timerid = -1;

/* We want to use !obp->hdr.next as an indicator that we're not on the zombie
 * list.
 */
#define ZOMBIE_END ((path_object_t *) 1)

/* the mutex is used to protect condvar, fd_vector and fdmem_holds */
static pthread_mutex_t fdmem_mutex = PTHREAD_MUTEX_INITIALIZER;
#ifdef CONFIG_DEBUG_INJECT
/* One observed setname at a time. Contending calls simply skip observation. */
static int fdmem_debug_setname_tid;
static path_object_t *fdmem_debug_setname_object;
static unsigned fdmem_debug_setname_done;

unsigned vm_fd_debug_setname_done(void)
{
    return __atomic_load_n(&fdmem_debug_setname_done, __ATOMIC_RELAXED);
}
#endif

static pthread_cond_t fdmem_condvar = PTHREAD_COND_INITIALIZER;
static struct vm_fd_holds fdmem_holds;
static path_object_t *fdmem_zombies = ZOMBIE_END;
static unsigned fdmem_zombie_gen;

/* Entries on the list, changed under fdmem_mutex; the updates are atomic too
 * because vm_fd_zombie_count() reads it without the lock.
 */
static unsigned fdmem_zombie_count;

/* Live fd-backed objects, each holding one connection to the server behind its
 * file; changed atomically, read without the lock by vm_fd_object_count().
 */
static unsigned fdmem_object_count;

/* Private file mappings resolved or refused (vm_open_fd), and the messages they
 * sent to the file's server to do it (_IO_MMAP; fstat and the mount-flags
 * devctl when the reply did not identify the file; the close of the server's
 * new connection when another object already holds the file): the
 * mmapfd.private_* keys of /sys/kstats. Read without a lock.
 */
static unsigned long fdmem_private_maps;
static unsigned long fdmem_private_map_msgs;
/* Stats of mapped files asked for so far (fdmem.stat_seq). */
static uint64_t fdmem_stat_seq;
#if defined(CONFIG_INSTRUMENTATION) && \
    (defined(__riscv) || defined(__aarch64__))
/* Writers hold fdmem_mutex. Readers attempt a bounded coherent snapshot; maxima
 * need not describe the same scan. Ticks are elapsed counter ticks, including
 * preemption, not CPU time or a hardware worst-case bound.
 */
static struct vm_fd_precheck_stats fdmem_precheck_stats;
static unsigned fdmem_precheck_seq;
static unsigned fdmem_hold_seq;
/* Monotone peaks updated at occupancy changes under fdmem_mutex. */
static unsigned fdmem_object_peak;
static unsigned fdmem_zombie_peak;

static void fdmem_record_peak(unsigned *peak, unsigned count)
{
    if (count > __atomic_load_n(peak, __ATOMIC_RELAXED))
        __atomic_store_n(peak, count, __ATOMIC_RELAXED);
}

/* Only touched while owning fdmem_mutex. A condvar wait closes one segment
 * before releasing the mutex and opens another after reacquiring it.
 */
static uint64_t fdmem_hold_start;
static int fdmem_hold_active;

static inline uint64_t fdmem_time_ticks(void)
{
    uint64_t ticks;

#if defined(__aarch64__)
    __asm__ volatile("mrs %0, cntvct_el0" : "=r"(ticks)::"memory");
#else
    __asm__ volatile("rdtime %0" : "=r"(ticks)::"memory");
#endif
    return ticks;
}

static void fdmem_precheck_record(unsigned steps,
                                  unsigned vector,
                                  unsigned nodes,
                                  uint64_t ticks)
{
    struct vm_fd_precheck_stats *s = &fdmem_precheck_stats;

    (void) __atomic_add_fetch(&fdmem_precheck_seq, 1, __ATOMIC_SEQ_CST);
    __atomic_thread_fence(__ATOMIC_RELEASE);
    __atomic_store_n(&s->steps, s->steps + steps, __ATOMIC_RELAXED);
    __atomic_store_n(&s->ticks, s->ticks + ticks, __ATOMIC_RELAXED);
    if (steps > s->max_steps)
        __atomic_store_n(&s->max_steps, steps, __ATOMIC_RELAXED);
    if (vector > s->max_vector)
        __atomic_store_n(&s->max_vector, vector, __ATOMIC_RELAXED);
    if (nodes > s->max_nodes)
        __atomic_store_n(&s->max_nodes, nodes, __ATOMIC_RELAXED);
    if (ticks > s->max_ticks)
        __atomic_store_n(&s->max_ticks, ticks, __ATOMIC_RELAXED);
    __atomic_store_n(&s->samples, s->samples + 1, __ATOMIC_RELEASE);
    (void) __atomic_add_fetch(&fdmem_precheck_seq, 1, __ATOMIC_SEQ_CST);
}

static void fdmem_hold_begin(void)
{
    CRASHCHECK(fdmem_hold_active);
    fdmem_hold_active = 1;
    fdmem_hold_start = fdmem_time_ticks();
}

static void fdmem_hold_end(void)
{
    struct vm_fd_precheck_stats *s = &fdmem_precheck_stats;
    uint64_t end = fdmem_time_ticks();
    uint64_t elapsed;

    CRASHCHECK(!fdmem_hold_active);
    elapsed = end >= fdmem_hold_start ? end - fdmem_hold_start : 0;
    (void) __atomic_add_fetch(&fdmem_hold_seq, 1, __ATOMIC_SEQ_CST);
    __atomic_thread_fence(__ATOMIC_RELEASE);
    __atomic_store_n(&s->hold_segments, s->hold_segments + 1, __ATOMIC_RELAXED);
    __atomic_store_n(&s->hold_ticks, s->hold_ticks + elapsed, __ATOMIC_RELAXED);
    if (elapsed > s->hold_max_ticks)
        __atomic_store_n(&s->hold_max_ticks, elapsed, __ATOMIC_RELAXED);
    if (end < fdmem_hold_start)
        __atomic_store_n(&s->hold_clock_backwards, s->hold_clock_backwards + 1,
                         __ATOMIC_RELAXED);
    (void) __atomic_add_fetch(&fdmem_hold_seq, 1, __ATOMIC_SEQ_CST);
    fdmem_hold_active = 0;
}
#else
#define fdmem_record_peak(peak, count) ((void) (count))
static inline void fdmem_hold_begin(void) {}
static inline void fdmem_hold_end(void) {}
#endif

/* The underlying pthread results were already ignored at these call sites. A
 * segment excludes acquisition, the wait itself, the statistics stores and the
 * final unlock; it includes any preemption while the mutex is held.
 */
static inline void fdmem_lock(void)
{
#ifdef CONFIG_DEBUG_INJECT
    if (pthread_mutex_lock(&fdmem_mutex) != EOK)
        crash();
#else
    pthread_mutex_lock(&fdmem_mutex);
#endif
    fdmem_hold_begin();
}

static inline void fdmem_unlock(void)
{
    fdmem_hold_end();
    pthread_mutex_unlock(&fdmem_mutex);
}

static inline void fdmem_wait(void)
{
    fdmem_hold_end();
    pthread_cond_wait(&fdmem_condvar, &fdmem_mutex);
    fdmem_hold_begin();
}
static struct vm_fd_cleaner fdmem_cleaner;
static path_object_t *fdmem_cleaner_object;

/* Indexed keys stay immutable until removal by the cleaner. All accesses to the
 * index are protected by fdmem_mutex, including zombie objects.
 */
static path_object_t *fdmem_index_object(const struct fdmem_index_node *node)
{
    return __containerof(node, path_object_t, fdmem.server_index);
}

/* The shared host/target comparator uses fixed-width fields. Refuse a build if
 * an ABI type changes signedness or width rather than silently changing the
 * previous comparison semantics.
 */
_Static_assert(__builtin_types_compatible_p(pid_t, int32_t), "pid_t ordering");
_Static_assert(__builtin_types_compatible_p(dev_t, uint32_t), "dev_t ordering");
_Static_assert(__builtin_types_compatible_p(ino_t, uint64_t), "ino_t ordering");
_Static_assert(__builtin_types_compatible_p(time_t, int64_t),
               "time_t ordering");
_Static_assert(__builtin_types_compatible_p(off_t, int64_t), "off_t ordering");
_Static_assert(__builtin_types_compatible_p(int, int32_t), "fd ordering");
_Static_assert(
    __builtin_types_compatible_p(__typeof__(((struct mm_object_fd *) 0)->fd),
                                 int32_t),
    "object fd ordering");
_Static_assert(
    __builtin_types_compatible_p(__typeof__(((struct stat *) 0)->st_dev),
                                 uint32_t),
    "stat device ordering");
_Static_assert(
    __builtin_types_compatible_p(__typeof__(((struct stat *) 0)->st_ino),
                                 uint64_t),
    "stat inode ordering");
_Static_assert(
    __builtin_types_compatible_p(__typeof__(((struct stat *) 0)->st_mtime),
                                 int64_t),
    "stat mtime ordering");
_Static_assert(
    __builtin_types_compatible_p(__typeof__(((struct stat *) 0)->st_size),
                                 int64_t),
    "stat size ordering");
_Static_assert(
    __builtin_types_compatible_p(__typeof__(((struct _msg_info *) 0)->nd),
                                 uint32_t),
    "message node ordering");
_Static_assert(
    __builtin_types_compatible_p(__typeof__(((struct _msg_info *) 0)->pid),
                                 int32_t),
    "message pid ordering");
_Static_assert(
    __builtin_types_compatible_p(__typeof__(((struct _msg_info *) 0)->chid),
                                 int32_t),
    "message channel ordering");

static struct fdmem_key fdmem_key_from_stat(const struct _msg_info *info,
                                            const struct stat *stat)
{
    return (struct fdmem_key) {.nd = info->nd,
                               .pid = info->pid,
                               .chid = info->chid,
                               .dev = stat->st_dev,
                               .ino = stat->st_ino,
                               .mtime = stat->st_mtime,
                               .size = stat->st_size};
}

static int fdmem_node_compare(const struct fdmem_index_node *a,
                              const struct fdmem_index_node *b)
{
    const path_object_t *left = fdmem_index_object(a);
    const path_object_t *right = fdmem_index_object(b);
    return fdmem_key_node_cmp(&left->fdmem.share, left->fdmem.fd,
                              &right->fdmem.share, right->fdmem.fd);
}

static int fdmem_server_key_compare(const void *key,
                                    const struct fdmem_index_node *node)
{
    const path_object_t *obp = fdmem_index_object(node);

    return fdmem_key_server_cmp(key, &obp->fdmem.share);
}

static int fdmem_identity_key_compare(const void *key,
                                      const struct fdmem_index_node *node)
{
    const path_object_t *obp = fdmem_index_object(node);

    return fdmem_key_identity_cmp(key, &obp->fdmem.share);
}


/* The place of a file's stat among all of them, taken as it is asked for. */
uint64_t vm_fd_stat_ticket(void)
{
    return __atomic_add_fetch(&fdmem_stat_seq, 1, __ATOMIC_RELAXED);
}

#define MMAPFD_CLOSE_WAIT 0x80000000

#define MMAPFD_STALES_HIGHWATER 50

#define MMAPFD_WAKEUP_OPENER                    \
    if (fdmem_holds.close == 0) {               \
        pthread_cond_broadcast(&fdmem_condvar); \
    }

static void fdmem_hold_lock(void)
{
    fdmem_lock();
}

static void fdmem_hold_unlock(void)
{
    fdmem_unlock();
}

static void fdmem_hold_wait(void)
{
    fdmem_wait();
}

static void fdmem_hold_wake(void)
{
    pthread_cond_broadcast(&fdmem_condvar);
}

static void *fdmem_hold_lookup(int fd)
{
    return vector_lookup(&vm_fd_vector, (unsigned) fd);
}

static void fdmem_hold_close(int fd)
{
    (void) close(fd);
}

static const struct vm_fd_hold_ops fdmem_hold_ops = {
    .lock = fdmem_hold_lock,
    .unlock = fdmem_hold_unlock,
    .wait = fdmem_hold_wait,
    .wake = fdmem_hold_wake,
    .lookup = fdmem_hold_lookup,
    .close = fdmem_hold_close,
};

/* Drop an opener's hold. The cleaner tests the count and waits under
 * fdmem_mutex, so the count drops and the waiters are woken under it too: a
 * wakeup between its test and its wait would be lost, and with the cleaner
 * forced, every new open would wait behind it.
 */
static void fdmem_open_release(void)
{
    vm_fd_hold_release(&fdmem_holds, &fdmem_hold_ops);
}

/* Timeout in seconds after which mappings get dumped */
#define STICKY_TIMEOUT 300

/* Minimum free mem below which stale mappings always get dumped */
#define MIN_MEM_FREE_SIZE 65536


/* Initialize a file-descriptor-backed memory object.
 *
 * Records the mmap fd, seeds the default restriction list, and inserts the
 * object into the fd vector keyed by the mmap fd. Parameters:
 *   obp   : object to initialize
 *   extra : the mmap fd, passed as a uintptr_t
 * Return value: EOK on success, ENOMEM on vector-add failure.
 */
int fdmem_create(path_object_t *obp, void *extra)
{
    int mmap_fd = (int) (uintptr_t) extra;
    int fd;
    unsigned fd_idx;

    obp->fdmem.fd = mmap_fd;
    /* RUSH2: Need a way to inherit/modify the restrict list. */
    obp->mem.mm.restriction = restrict_user;
    obp->mem.mm.size = -1;
    fd_idx = (unsigned) mmap_fd;
    fd = vector_add(&vm_fd_vector, obp, fd_idx);
    if (fd != mmap_fd) {
        if (fd != -1)
            crash();
        return ENOMEM;
    }
    /* OBJECT_MEM_FD is created under fdmem_mutex by mem_map_fd. */
    unsigned count =
        __atomic_add_fetch(&fdmem_object_count, 1, __ATOMIC_RELAXED);
    fdmem_record_peak(&fdmem_object_peak, count);
    return EOK;
}


/* Finalize a file-descriptor-backed memory object.
 *
 * When called from the cleaner for the object currently being reaped, resizes
 * it to zero, removes it from the fd vector, and closes the fd. Otherwise, if
 * the object has no remaining references, stamps its stale time and places it
 * on the zombie list for later cleanup. Parameters:
 *   obp : object to finalize
 * Return value: 1 if the object was fully torn down, 0 if it was
 *               deferred to the zombie list or still in use.
 */
int fdmem_done(path_object_t *obp)
{
    if (obp == fdmem_cleaner_object) {
        mm_fd_log_discard(obp);
        if (root_vm_ops.resize(obp, 0) != EOK)
            crash();
        if (obp->fdmem.share.ino) {
            int removed = 0;

            fdmem_server_index =
                fdmem_index_remove(fdmem_server_index, &obp->fdmem.server_index,
                                   fdmem_node_compare, &removed);
            if (!removed || !fdmem_server_nodes)
                crash();
            fdmem_server_nodes--;
        }
        vector_rem(&vm_fd_vector, (unsigned) obp->fdmem.fd);
        free(obp->fdmem.name);
        __atomic_sub_fetch(&fdmem_object_count, 1, __ATOMIC_RELAXED);
        return 1;
    }

    fdmem_lock();
#ifdef CONFIG_DEBUG_INJECT
    /* Only the slot owner can match its tid and read its own object. */
    if (__atomic_load_n(&fdmem_debug_setname_tid, __ATOMIC_ACQUIRE) ==
            (int) pthread_self() &&
        fdmem_debug_setname_object == obp)
        __atomic_add_fetch(&fdmem_debug_setname_done, 1, __ATOMIC_RELAXED);
#endif

    /* RUSH3: Should we crash if obp is ever a zombie in this function, RUSH3:
     * rather just if refs is?
     */

    /* We have to check for hdr.refs != 0 as well since object_done() could have
     * checked for hdr.refs == 0 after mem_map_fd() has incremented it but
     * before it did the memobj_lock().
     */

    if ((!obp->mem.mm.refs) && ((obp->hdr.refs & ~0x80000000) == 0)) {
        obp->mem.pm.mtime = time(0);
        if (mm_fd_write_due(obp)) {
            /* Pages its write-back left: the cleaner tries again then, at least
             * MM_FD_RETRY_S on, as time() counts whole seconds.
             */
            obp->mem.pm.mtime += MM_FD_RETRY_S + 1;
        } else if (obp->mem.mm.flags & MM_FDMEM_STICKY) {
            obp->mem.pm.mtime += STICKY_TIMEOUT;
        }
        if (!obp->hdr.next) {
            /* Put it on the zombie list */
            obp->hdr.next = fdmem_zombies;
            fdmem_zombies = obp;
            ++fdmem_zombie_gen;
            unsigned count =
                __atomic_add_fetch(&fdmem_zombie_count, 1, __ATOMIC_RELAXED);
            fdmem_record_peak(&fdmem_zombie_peak, count);
            /* Wake a cleaner waiting on opens once, as it turns forced. */
            if (fdmem_zombie_count == MMAPFD_STALES_HIGHWATER + 1)
                pthread_cond_broadcast(&fdmem_condvar);
            (void) vm_fd_compact();
        }
    } else if (obp->hdr.next) {
        /* Somebody was using an object on the zombie list. Not good. */
        crash();
    }

    fdmem_unlock();

    return 0;
}


/* Copy a file-descriptor-backed object's name into a caller buffer.
 *
 * Parameters:
 *   obp  : object whose name to retrieve
 *   max  : size of the destination buffer
 *   dest : destination buffer
 * Return value: length of the copied name, or 0 if the object is unnamed.
 */
size_t fdmem_name(path_object_t *obp, size_t max, char *dest)
{
    char *name;

    name = obp->fdmem.name;
    /* RUSH1: query the name from the file system? */
    if (!name)
        return 0;

    STRLCPY(dest, name, max);
    return strlen(dest);
}

/* This sets the name of the fdmem object. Called from as_debuginfo. We need to
 * do this here and properly protect access to the name field.
 */
int vm_fd_setname(path_object_t *obp, char *name)
{
    /* Copy first: a failed copy keeps the old name instead of clearing it. */
    char *copy = strdup(name);
    char *old;

    if (!copy)
        return ENOMEM;

    fdmem_lock();
    memobj_lock(obp);

    old = obp->fdmem.name;
    obp->fdmem.name = copy;
    free(old);

#ifdef CONFIG_DEBUG_INJECT
    int expected = 0;
    int tracked = __atomic_compare_exchange_n(
        &fdmem_debug_setname_tid, &expected, (int) pthread_self(), 0,
        __ATOMIC_ACQ_REL, __ATOMIC_RELAXED);
    if (tracked)
        fdmem_debug_setname_object = obp;
#endif

    /* Dropping the object reference can call fdmem_done(), which takes
     * fdmem_mutex. Release it first to avoid an unsuccessful recursive lock
     * followed by an unlock of this outer acquisition.
     */
    fdmem_unlock();
    memobj_unlock(obp);
#ifdef CONFIG_DEBUG_INJECT
    if (tracked) {
        fdmem_debug_setname_object = NULL;
        __atomic_store_n(&fdmem_debug_setname_tid, 0, __ATOMIC_RELEASE);
    }
#endif

    return 0;
}

/* Send an _IO_MMAP message to the I/O service backing an fd.
 *
 * Builds the _IO_MMAP request from the caller's mmap parameters and sends it
 * over <fd>, returning the server-side coid the I/O service assigns to the
 * mapping. Parameters:
 *   info  : connection info for the original client fd
 *   fd    : connection to the backing I/O service
 *   ctp   : I/O service context of the requesting client
 *   mmapp : the client's mmap request
 *   prot  : protection bits to request
 *   reply : OUT — the server's reply; zeroed first, so a server that replies
 *           with only the original fields leaves the identity unset
 * Return value: the mapping coid, or -1 on error (errno set).
 */
static int io_mmap(struct _msg_info *info,
                   int fd,
                   ioserv_context_t *ctp,
                   mem_map_t *mmapp,
                   unsigned prot,
                   unsigned flags,
                   struct _io_mmap_reply *reply)
{
    io_mmap_t msg;

    memset(&msg, 0, sizeof msg);
    msg.i.type = _IO_MMAP;
    msg.i.combine_len = sizeof msg.i;
    msg.i.offset = (uint64_t) mmapp->i.offset;
    msg.i.prot = prot;
    msg.i.flags = flags;
    msg.i.info = *info;
    msg.i.info.nd = ctp->info.nd;
    msg.i.info.pid = ctp->info.pid;
    msg.i.info.coid = mmapp->i.fd;

    root_trace(
        "io_mmap: sending _IO_MMAP fd=%d info.pid=%d info.coid=%d "
        "info.scoid=%d info.chid=%d\n",
        fd, msg.i.info.pid, msg.i.info.coid, msg.i.info.scoid, msg.i.info.chid);

    memset(reply, 0, sizeof *reply);
    /* ipc-send: roottask-fsio -> romfs,lkl-fsd,dev-nvme,pipe */
    int ret = msg_sendnc(fd, &msg.i, sizeof msg.i, reply, sizeof *reply);
    root_trace("io_mmap: msg_sendnc returned %d, errno=%d, reply coid=%d\n",
               ret, errno, reply->coid);
    if (ret != EOK) {
        if (ret > 0)
            errno = ret;
        return -1;
    }
    return reply->coid;
}


/* The stat an _IO_MMAP reply's identity stands for (_IO_MMAP_REPLY_IDENT): the
 * fields vm_fd_find and vm_open_fd read.
 */
static void reply_to_stat(const struct _io_mmap_reply *reply, struct stat *sbuf)
{
    memset(sbuf, 0, sizeof *sbuf);
    sbuf->st_mode = (mode_t) reply->mode;
    sbuf->st_dev = (dev_t) reply->dev;
    sbuf->st_ino = (ino_t) reply->ino;
    sbuf->st_size = (off_t) reply->size;
    sbuf->st_mtime = (time_t) reply->mtime;
}


/* Find the object that holds a file already, for a private mapping of it.
 *
 * Matches an object made for a private mapping of the same file on a read-only
 * file system: the same server channel, device and inode, and, should the file
 * have changed after all, the same size and modification time. Called with
 * fdmem_mutex held. Parameters:
 *   info : the server behind the new mapping's connection
 *   sbuf : the file's status, from that connection
 * Return value: the object, or NULL if none holds the file.
 */
static path_object_t *vm_fd_find(const struct _msg_info *info,
                                 const struct stat *sbuf)
{
    const struct fdmem_key key = fdmem_key_from_stat(info, sbuf);
    const struct fdmem_index_node *node;
    unsigned steps;

    node = fdmem_index_first(fdmem_server_index, &key,
                             fdmem_identity_key_compare, &steps);
    return node ? fdmem_index_object(node) : NULL;
}


/* Resolve (or create) the fd-backed memory object for an mmap request.
 *
 * Looks up the backing I/O service via connect_server_info, opens a connection,
 * and sends the _IO_MMAP request. On first access for a given mapping fd it
 * creates the OBJECT_MEM_FD object; subsequent accesses reuse the existing one,
 * removing it from the zombie list if present.
 *
 * Called with no address-space lock held.
 *
 * Returns with a clone of the object on success, for vm_fd_adopt. Parameters:
 *   ctp     : I/O service context of the requesting client
 *   mmapp   : the client's mmap request
 *   object  : OUT — receives the cloned memory object on success
 *   sbuf    : OUT — the file's stat, when *statted says it was taken
 *   statted : OUT — 1 if sbuf holds the stat of the object's file, 0 if its
 *             server failed it
 *   seq     : OUT — the ticket of the request that gave sbuf
 *   msgs    : IN/OUT — raised by each message sent to the file's server
 * Return value: 0 on success, or an errno on failure.
 */
static int mem_map_fd(ioserv_context_t *ctp,
                      mem_map_t *mmapp,
                      path_object_t **object,
                      struct stat *sbuf,
                      int *statted,
                      uint64_t *seq,
                      unsigned *msgs)
{
    int fd, error;
    int mmap_fd;
    path_object_t *obp;
    unsigned prot;
    unsigned orig_prot;
    struct _msg_info info;
    int mount_flags = 0;
    int identified;
    int duplicate = 0;
    int detach_only = 0;
    unsigned request_flags = 0;
    int private = (mmapp->i.flags & MAP_TYPE) == MAP_PRIVATE;
    struct _io_mmap_reply reply;

    /* Get information on passed fd */
    if (connect_server_info(ctp->info.pid, (uint64_t) mmapp->i.fd, &info) !=
        mmapp->i.fd) {
        root_trace("mem_map_fd: connect_server_info failed pid=%d fd=%d\n",
                   ctp->info.pid, mmapp->i.fd);
        return EBADF;
    }
    root_trace(
        "mem_map_fd: connect_server_info pid=%d fd=%d -> nd=%d pid=%d chid=%d "
        "scoid=%d coid=%d\n",
        ctp->info.pid, mmapp->i.fd, info.nd, info.pid, info.chid, info.scoid,
        info.coid);

    fdmem_lock();
    while (fdmem_holds.close) {
        fdmem_wait();
    }

    atomic_add(&fdmem_holds.open, 1);

    /* Only the server is known before the request. A different, uncached file
     * on that server pays for the probe and then the binding request.
     */
    if (private) {
#if defined(CONFIG_INSTRUMENTATION) && \
    (defined(__riscv) || defined(__aarch64__))
        uint64_t start = fdmem_time_ticks();
        unsigned vector = vm_fd_vector.nentries;
#endif
        unsigned steps = 0;
        const struct fdmem_key server_key = {
            .nd = info.nd, .pid = info.pid, .chid = info.chid};

        if (fdmem_index_has_key(fdmem_server_index, &server_key,
                                fdmem_server_key_compare, &steps))
            request_flags = _IO_MMAP_IDENT_ONLY;
#if defined(CONFIG_INSTRUMENTATION) && \
    (defined(__riscv) || defined(__aarch64__))
        uint64_t end = fdmem_time_ticks();

        fdmem_precheck_record(steps, vector, fdmem_server_nodes,
                              end >= start ? end - start : 0);
#endif
    }
    fdmem_unlock();

    /* make a connection to the channel */
    fd = connect_attach(info.nd, info.pid, info.chid, 0, 0);
    root_trace("mem_map_fd: connect_attach(%d,%d,%d) = %d\n", info.nd, info.pid,
               info.chid, fd);
    if (fd == -1) {
        error = errno;
        fdmem_open_release();
        return error;
    }

    /* @@@ what we need is a lock per scoid to serialize lookups and closes send
     * the mmap message
     */

    /* RUSH3: This needs to be reworked - the _IO_MMAP message should return
     * RUSH3: whether the client's fd has write perms.
     */

    orig_prot = mmapp->i.prot;
    prot = orig_prot | PROT_WRITE;
    if (private) {
        orig_prot &= ~(unsigned) PROT_WRITE;
    }
retry_mmap:
    mount_flags = 0;
    ++*msgs;
    *seq = vm_fd_stat_ticket(); /* for a reply that identifies the file */
    mmap_fd = io_mmap(&info, fd, ctp, mmapp, prot, request_flags, &reply);
    if (mmap_fd == -1) {
        switch (errno) {
        case EACCES:
        case EROFS:
            prot = orig_prot;
            if (!(prot & PROT_WRITE)) {
                /* try again without forcing PROT_WRITE */
                ++*msgs;
                *seq = vm_fd_stat_ticket();
                mmap_fd =
                    io_mmap(&info, fd, ctp, mmapp, prot, request_flags, &reply);
            }
            break;
        default:
            break;
        }
    }
    if (!(prot & PROT_WRITE) && ((mmapp->i.flags & MAP_TYPE) == MAP_SHARED)) {
        mmapp->i.flags |= IMAP_OCB_RDONLY;
    }

    if (mmap_fd == -1) {
        if (request_flags) {
            request_flags = 0;
            prot = orig_prot | PROT_WRITE;
            goto retry_mmap;
        }
        error = errno;
        __connect_detach((uint64_t) fd);
        fdmem_open_release();
        return error;
    }

    if (_io_mmap_is_ident_only(request_flags, &reply)) {
        *statted = 1;
        reply_to_stat(&reply, sbuf);
        mount_flags = (int) reply.mount_flags;
        identified = S_ISREG(sbuf->st_mode) && sbuf->st_ino != 0 &&
                     ((unsigned) mount_flags & _MOUNT_READONLY);
        fdmem_lock();
        obp = identified ? vm_fd_find(&info, sbuf) : NULL;
        if (obp) {
            detach_only = 1;
            goto object_found;
        }
        fdmem_unlock();
        request_flags = 0;
        goto retry_mmap;
    }

    if (fd != mmap_fd) {
        struct _server_info held;
        int ok;

        /* already accessing this file, use the first fd */
        __connect_detach((uint64_t) fd);

        /* The id is only the server's word for it. Take it only when an object
         * already holds that connection and it leads to this same channel: any
         * other would hand the caller another server's file. The open hold
         * keeps the object until this map is done. The kernel call stays out of
         * the fdmem lock. A server can still name another file of its own,
         * which is its own contract to keep.
         */
        ok = mmap_fd >= 0 &&
             connect_server_info(0, (uint64_t) mmap_fd, &held) == mmap_fd &&
             held.nd == info.nd && held.pid == info.pid &&
             held.chid == info.chid;
        if (ok) {
            fdmem_lock();
            ok = vector_lookup(&vm_fd_vector, (unsigned) mmap_fd) != NULL;
            fdmem_unlock();
        }
        if (!ok) {
            fdmem_open_release();
            return EBADF;
        }
    }

    /* A server that gave this mapping a connection of its own (the boot cpio
     * and romfs do, for every mapping) leaves it to us to tell that the file is
     * one an object already holds. Identify the file for a private mapping,
     * which never writes back through the connection, of a file on a read-only
     * file system, whose content cannot change under the object, so that every
     * process mapping an image shares the object's pages (vm_fd_find). The stat
     * taken here is the object's file either way (mmap_fd's, or the same file's
     * for a duplicate): vm_open_fd uses it rather than ask again. A server that
     * identified the file in its _IO_MMAP reply (the boot cpio and romfs) saves
     * the fstat and the devctl (the fstat for a shared mapping too).
     */
    *statted = 0;
    if (fd == mmap_fd && (reply.flags & _IO_MMAP_REPLY_IDENT)) {
        reply_to_stat(&reply, sbuf);
        mount_flags = (int) reply.mount_flags;
        *statted = 1;
    } else if (fd == mmap_fd && private) {
        ++*msgs;
        *seq = vm_fd_stat_ticket();
        *statted = fstat(mmap_fd, sbuf) == 0;
        if (*statted && S_ISREG(sbuf->st_mode) && sbuf->st_ino != 0) {
            ++*msgs;
            if (_devctl(mmap_fd, DEVCTL_GET_MOUNT_FLAGS, &mount_flags,
                        sizeof mount_flags, 0) != EOK)
                mount_flags = 0;
        }
    }
    identified = private && *statted && S_ISREG(sbuf->st_mode) &&
                 sbuf->st_ino != 0 &&
                 ((unsigned) mount_flags & _MOUNT_READONLY);

    fdmem_lock();
    obp = vector_lookup(&vm_fd_vector, (unsigned) mmap_fd);
    if (!obp && identified && (obp = vm_fd_find(&info, sbuf)) != NULL) {
        duplicate = 1;
    } else if (!obp) {
        /* first time accessing this file. Creator pays cost of creation */
        obp = object_create(OBJECT_MEM_FD, (void *) (uintptr_t) mmap_fd,
                            ctp->info.pid);
        if (obp && identified) {
            int inserted = 0;

            obp->fdmem.share = fdmem_key_from_stat(&info, sbuf);
            fdmem_server_index =
                fdmem_index_insert(fdmem_server_index, &obp->fdmem.server_index,
                                   fdmem_node_compare, &inserted);
            if (!inserted)
                crash();
            fdmem_server_nodes++;
        }
        if (!obp) {
            /* not enough memory */
            if (fd != mmap_fd) {
                fdmem_unlock();
                fdmem_open_release();
                return ENOMEM;
            }

            /* Close the connection once no other opener can be using it, unless
             * one made an object of it meanwhile.
             */
            obp = vm_fd_hold_fail(&fdmem_holds, &fdmem_hold_ops, mmap_fd);
            if (!obp)
                return ENOMEM;
        }
    }

object_found:
    if (obp->hdr.next) {
        path_object_t **owner;
        path_object_t *chk;

        CRASHCHECK(obp->mem.mm.refs);

        /* It's been scheduled for removal, so we need to take it off the zombie
         * list since we're using it again
         */
        owner = &fdmem_zombies;
        for (;;) {
            chk = *owner;
            CRASHCHECK(!chk);
            if (chk == ZOMBIE_END)
                crash();
            if (chk == obp)
                break;
            owner = &chk->hdr.next;
        }
        *owner = chk->hdr.next;
        ++fdmem_zombie_gen;
        __atomic_sub_fetch(&fdmem_zombie_count, 1, __ATOMIC_RELAXED);
        obp->hdr.next = NULL;
    }

    /* We have to first unlock the fdmem mutex to avoid deadlocks. The
     * object_done path locks "adp" then "fdmem", so we must take them in the
     * same order here: drop fdmem, and let the caller re-acquire the as write
     * lock before it locks the object.
     */
    path_object_clone(obp);
    fdmem_unlock();

    if (detach_only)
        __connect_detach((uint64_t) fd);

    /* The connection the server bound for this mapping is not needed: close it
     * (the open lock we hold keeps the cleaner off the object meanwhile).
     */
    if (duplicate) {
        ++*msgs;
        (void) close(mmap_fd);
    }

    /* The clone keeps the object, and so its fd, from here on. Let go of the
     * open hold before anything else can wait: the cleaner waits for it, and
     * once forced keeps every new open back meanwhile.
     */
    fdmem_open_release();

    /* A stat the exchange did not give is asked for here, while the caller
     * still holds no lock.
     */
    if (!*statted) {
        ++*msgs;
        *seq = vm_fd_stat_ticket();
        *statted = fstat(obp->fdmem.fd, sbuf) == 0;
    }

    *object = obp;
    return (0);
}

/* Lock the object mem_map_fd resolved, after the address-space lock to avoid
 * deadlocks, in place of its clone.
 */
static void vm_fd_adopt(path_object_t *obp)
{
    memobj_lock(obp);
    path_object_unclone(obp);
}


#ifdef CONFIG_DEBUG_INJECT
/* The process whose file MAP a test watches for as it takes its lock again, in
 * the low half, and the status that got in the high half: EBUSY until then.
 */
static _Atomic uint64_t vm_fd_watch;
#define VM_FD_WATCH(pid, result) ((uint64_t) (result) << 32 | (uint32_t) (pid))

int vm_fd_relocked_query(int arg)
{
    uint64_t watch;

    if (arg < 0) {
        atomic_store(&vm_fd_watch, VM_FD_WATCH(0U - (unsigned) arg, EBUSY));
        return EOK;
    }
    watch = atomic_load(&vm_fd_watch);
    return (uint32_t) watch == (uint32_t) arg ? (int) (watch >> 32) : EINVAL;
}

static void vm_fd_relock_seen(pid_t pid, int status)
{
    uint64_t unseen = VM_FD_WATCH(pid, EBUSY);

    (void) atomic_compare_exchange_strong(&vm_fd_watch, &unseen,
                                          VM_FD_WATCH(pid, status));
}
#else
#define vm_fd_relock_seen(pid, status) ((void) 0)
#endif

/* Take the target's address-space write lock again after talking to a file's
 * server. The request holds nothing that keeps the target meanwhile: it may
 * have been killed and reaped, and its slot given to a new process, whose lock
 * is not this request's to take. A peer's MAP (peer) also checks that the
 * requester may still change the target, and binds its address space again.
 *
 * Return value: EOK with the lock held, or without it, target->prp NULL: ESRCH
 * when the image of exec generation gen is gone, and for a peer's MAP EPERM
 * when the requester may no longer change it.
 */
static int vm_fd_relock(ioserv_context_t *ctp,
                        struct vm_map_target *target,
                        uint32_t gen,
                        bool peer)
{
    pid_t pid = target->pid;
    int status;

    if (peer) {
        status = vm_peer_map_relock(ctp->info.pid, pid, &target->prp);
        if (status == EOK && process_bind(pid) != pid) {
            proc_unlock_adp(pid);
            status = ESRCH;
        }

        /* After an exec the image asked for is gone, whatever the exchange
         * answered and whether or not the requester may change the new one.
         */
        if (status != ESRCH && !proc_slot_image_same(pid, gen)) {
            if (status == EOK)
                proc_unlock_adp(pid);
            status = ESRCH;
        }
    } else
        status = proc_wlock_adp_of(pid, gen);
    vm_fd_relock_seen(pid, status);
    if (status != EOK) {
        target->prp = NULL;
        return status;
    }

    /* A test can hold the request here, with the lock it has just taken. */
    proc_pgrp_window(PGRP_WINDOW_FDMEM_RELOCK);
    return EOK;
}

/* Take the file's size, identity, content and sticky mode from sbuf, a stat of
 * it with ticket seq, which this may renew (mm_fd_take_stat), into obp, which
 * the caller holds locked, for a MAP of process pid. Only a stat taken whole
 * makes the older ones stale: after one that failed, a MAP that asked before it
 * still has to bring the object to the size its process saw.
 *
 * Return value: EOK, or the errno that kept the object from its new size or
 * content.
 */
static int vm_fd_apply_stat(path_object_t *obp,
                            struct stat *sbuf,
                            uint64_t seq,
                            pid_t pid)
{
    int r = mm_fd_take_stat(obp, sbuf, &seq, pid);

    if (r == EOK)
        obp->fdmem.stat_seq = seq;

    /* Sticky while the file's mode says so: a file that has lost S_ISVTX is no
     * longer kept past its last mapping.
     */
    if (sbuf->st_mode & S_ISVTX)
        obp->mem.mm.flags |= MM_FDMEM_STICKY;
    else
        obp->mem.mm.flags &= ~(unsigned) MM_FDMEM_STICKY;
    return r;
}


/* Open the fd-backed memory object for a (non-anonymous) mmap request.
 *
 * Releases the as lock, and a peer MAP's process lock, resolves the object via
 * mem_map_fd, then validates the underlying file (stat, directory check,
 * inode/dev match) and refreshes its size and stale flags. Sticky files whose
 * mtime changed are reloaded. Parameters:
 *   ctp     : I/O service context of the requesting client
 *   target  : the process the MAP is made in
 *   mmapp   : the client's mmap request
 *   obpp    : OUT — receives the locked memory object on success
 *   msgs    : IN/OUT — raised by each message sent to the file's server
 * Return value: 0 on success, or an errno on failure.
 */
static int vm_open_fd_counted(ioserv_context_t *ctp,
                              struct vm_map_target *target,
                              mem_map_t *mmapp,
                              path_object_t **obpp,
                              unsigned *msgs)
{
    struct stat sbuf;
    int statted = 0;
    int again = 1;
    int ret;
    path_object_t *obp;
    int status;
    pid_t pid = target->pid;
    uint32_t gen = root_proc(pid)->exec_gen;
    bool peer = target->peer_locked;
    uint64_t seq;

    if (mmapp->i.flags & MAP_ANON) {
        return EINVAL;
    }

again:
    /* The server may take as long as it likes: hold nothing the target's exit
     * needs. A peer's MAP also holds its process lock, which a kill takes.
     */
    if (peer)
        (void) process_bind(0);
    proc_unlock_adp(pid);
    vm_map_peer_unlock(target);
    ret = mem_map_fd(ctp, mmapp, obpp, &sbuf, &statted, &seq, msgs);

    status = vm_fd_relock(ctp, target, gen, peer);
    if (ret != EOK)
        return status != EOK ? status : ret;

    obp = *obpp;
    vm_fd_adopt(obp);
    if (status != EOK) {
        memobj_unlock(obp);
        return status;
    }

    /* While the lock was dropped an exit may have unmapped the address space
     * and freed the process, or an exec replaced the image: a mapping made now
     * would outlive the exit's unmap, or land in an image that never asked.
     */
    if (!proc_slot_image_same(pid, gen)) {
        memobj_unlock(obp);
        return ESRCH;
    }

    if (!statted || S_ISDIR(sbuf.st_mode)) {
        memobj_unlock(obp);
        return ENOTSUP;
    }

    if ((obp->fdmem.ino && obp->fdmem.ino != sbuf.st_ino) ||
        (obp->fdmem.dev && obp->fdmem.dev != sbuf.st_dev)) {
        /* This code might not be needed. I leave it here in case. */
        memobj_unlock(obp);
        if (again) {
            again = 0;
            goto again;
        }
        return ENOTSUP;
    }

    /* The stat was taken holding no lock, so a MAP of the same object may have
     * applied one asked for later already, which this older answer must not
     * undo.
     */
    if (seq > obp->fdmem.stat_seq) {
        ret = vm_fd_apply_stat(obp, &sbuf, seq, pid);
        if (ret != EOK) {
            memobj_unlock(obp);
            return ret;
        }
    }

    return 0;
}

/* vm_open_fd_counted, adding a private mapping and the messages it took to the
 * mmapfd.private_* counters once it is resolved or refused.
 */
int vm_open_fd(ioserv_context_t *ctp,
               struct vm_map_target *target,
               mem_map_t *mmapp,
               path_object_t **obpp)
{
    unsigned msgs = 0;
    int ret = vm_open_fd_counted(ctp, target, mmapp, obpp, &msgs);

    if ((mmapp->i.flags & MAP_TYPE) == MAP_PRIVATE &&
        !(mmapp->i.flags & MAP_ANON)) {
        __atomic_add_fetch(&fdmem_private_maps, 1, __ATOMIC_RELAXED);
        __atomic_add_fetch(&fdmem_private_map_msgs, msgs, __ATOMIC_RELAXED);
    }
    return ret;
}

/* Objects the cleaner has freed, for the diagnostics below. */
static unsigned vm_fd_freed;

/* Where the running cleanup call is, so a call that never returns shows which
 * step it is stuck in.
 */
enum {
    VM_FD_IDLE,
    VM_FD_RESERVING, /* in proc_thread_pool_reserve() */
    VM_FD_LOCKING,   /* waiting for fdmem_mutex */
    VM_FD_WALKING,   /* walking the zombie list under fdmem_mutex */
    VM_FD_WAITING,   /* waiting for opens in flight to finish */
    VM_FD_FREEING,   /* in object_done() for one zombie */
    VM_FD_FINISHING, /* unlocking the list and releasing the worker */
};
static unsigned vm_fd_stage;

#define VM_FD_STAGE(s) __atomic_store_n(&vm_fd_stage, (s), __ATOMIC_RELAXED)


/* Restarts of one walk from the head of the list, after the list changed under
 * it, before the walk stops and leaves the rest to another pass.
 */
#define VM_FD_SCAN_RESTARTS 16

/* Mapped-file objects waiting on the zombie list, for diagnostics; read without
 * the lock, so the value may be a moment old.
 */
unsigned vm_fd_zombie_count(void)
{
    return __atomic_load_n(&fdmem_zombie_count, __ATOMIC_RELAXED);
}

/* Private file mappings resolved or refused (mmapfd.private_maps), and the
 * messages they sent their servers to resolve them (mmapfd.private_map_msgs).
 */
unsigned long vm_fd_private_map_count(void)
{
    return __atomic_load_n(&fdmem_private_maps, __ATOMIC_RELAXED);
}

unsigned long vm_fd_private_map_msg_count(void)
{
    return __atomic_load_n(&fdmem_private_map_msgs, __ATOMIC_RELAXED);
}

void vm_fd_precheck_stats(struct vm_fd_precheck_stats *out)
{
    memset(out, 0, sizeof *out);
#if defined(CONFIG_INSTRUMENTATION) && \
    (defined(__riscv) || defined(__aarch64__))
    for (unsigned attempt = 0; attempt < 4; attempt++) {
        unsigned seq = __atomic_load_n(&fdmem_precheck_seq, __ATOMIC_SEQ_CST);

        if (seq & 1U)
            continue;
        out->samples =
            __atomic_load_n(&fdmem_precheck_stats.samples, __ATOMIC_RELAXED);
        out->steps =
            __atomic_load_n(&fdmem_precheck_stats.steps, __ATOMIC_RELAXED);
        out->ticks =
            __atomic_load_n(&fdmem_precheck_stats.ticks, __ATOMIC_RELAXED);
        out->max_ticks =
            __atomic_load_n(&fdmem_precheck_stats.max_ticks, __ATOMIC_RELAXED);
        out->max_steps =
            __atomic_load_n(&fdmem_precheck_stats.max_steps, __ATOMIC_RELAXED);
        out->max_vector =
            __atomic_load_n(&fdmem_precheck_stats.max_vector, __ATOMIC_RELAXED);
        out->max_nodes =
            __atomic_load_n(&fdmem_precheck_stats.max_nodes, __ATOMIC_RELAXED);
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        if (__atomic_load_n(&fdmem_precheck_seq, __ATOMIC_SEQ_CST) == seq) {
            out->valid = 1;
            break;
        }
    }
    if (!out->valid)
        memset(out, 0, sizeof *out);
    for (unsigned attempt = 0; attempt < 4; attempt++) {
        unsigned seq = __atomic_load_n(&fdmem_hold_seq, __ATOMIC_SEQ_CST);

        if (seq & 1U)
            continue;
        out->hold_segments = __atomic_load_n(
            &fdmem_precheck_stats.hold_segments, __ATOMIC_RELAXED);
        out->hold_ticks =
            __atomic_load_n(&fdmem_precheck_stats.hold_ticks, __ATOMIC_RELAXED);
        out->hold_max_ticks = __atomic_load_n(
            &fdmem_precheck_stats.hold_max_ticks, __ATOMIC_RELAXED);
        out->hold_clock_backwards = __atomic_load_n(
            &fdmem_precheck_stats.hold_clock_backwards, __ATOMIC_RELAXED);
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        if (__atomic_load_n(&fdmem_hold_seq, __ATOMIC_SEQ_CST) == seq) {
            out->hold_valid = 1;
            break;
        }
    }
    out->object_peak = __atomic_load_n(&fdmem_object_peak, __ATOMIC_RELAXED);
    out->zombie_peak = __atomic_load_n(&fdmem_zombie_peak, __ATOMIC_RELAXED);
    if (!out->hold_valid) {
        out->hold_segments = 0;
        out->hold_ticks = 0;
        out->hold_max_ticks = 0;
        out->hold_clock_backwards = 0;
    }
#endif
}

/* Live mapped-file objects, zombies included, for diagnostics; read without the
 * lock, so the value may be a moment old.
 */
unsigned vm_fd_object_count(void)
{
    return __atomic_load_n(&fdmem_object_count, __ATOMIC_RELAXED);
}

/* Passes that sent a request on, and requests left with no call owed. */
unsigned vm_fd_handoff_count(void)
{
    return VM_FD_READ(fdmem_cleaner.handoffs);
}

unsigned vm_fd_stranded_count(void)
{
    return VM_FD_READ(fdmem_cleaner.stranded);
}

/* Describe the cleaner's state in buf, for a log line that has to say why
 * zombies were not freed. Read without the lock, so the values may be a moment
 * old.
 */
void vm_fd_describe(char *buf, size_t len)
{
    const struct vm_fd_cleaner *c = &fdmem_cleaner;

    snprintf(buf, len,
             "state %#x stage %u open %u close %#x sent %u resent %u folded %u "
             "calls %u busy %u passes %u handoffs %u retries %u stranded %u "
             "freed %u",
             VM_FD_READ(c->state), VM_FD_READ(vm_fd_stage),
             VM_FD_READ(fdmem_holds.open), VM_FD_READ(fdmem_holds.close),
             VM_FD_READ(c->sent), VM_FD_READ(c->resent), VM_FD_READ(c->folded),
             VM_FD_READ(c->calls), VM_FD_READ(c->busy), VM_FD_READ(c->passes),
             VM_FD_READ(c->handoffs), VM_FD_READ(c->retries),
             VM_FD_READ(c->stranded), VM_FD_READ(vm_fd_freed));
}

static int vm_fd_send(void)
{
    return msg_send_notification(ROOTTASK_COID, -1, vm_fd_code, 0) == 0 ? 0
                                                                        : -1;
}

/* A request's fallback arms the timer without the cleaner held, so it can meet
 * a pass's arm, and ksys_timer_settime does not yet take the timer's own lock
 * around its field updates: keep the two settimes apart here.
 */
static pthread_mutex_t vm_fd_timer_mutex = PTHREAD_MUTEX_INITIALIZER;

static int vm_fd_arm(time_t when)
{
    struct _itimer value;
    int rc;

    if (timerid == -1)
        return -1;
    value.nsec = (uint64_t) when * 1000000000ULL;
    value.interval_nsec = 0;
    pthread_mutex_lock(&vm_fd_timer_mutex);
    rc = __timer_settime((timer_t) timerid, TIMER_ABSTIME, &value, NULL);
    pthread_mutex_unlock(&vm_fd_timer_mutex);
    if (rc != 0) {
        root_log(
            "\nCannot arm timer (%d). Memory mapped file timed stale "
            "cleaning may not work.",
            errno);
        return -1;
    }
    return 0;
}

static int vm_fd_reserve(void)
{
    VM_FD_STAGE(VM_FD_RESERVING);
    if (proc_thread_pool_reserve() == 0)
        return 0;
    VM_FD_STAGE(VM_FD_IDLE);
    return -1;
}

static time_t vm_fd_now(void)
{
    return time(0);
}

#ifdef CONFIG_DEBUG_INJECT
/* The window a test arms between the last walk and the release. */
static void vm_fd_window(void)
{
    proc_pgrp_window(PGRP_WINDOW_FDMEM_RELEASE);
}
#define VM_FD_WINDOW vm_fd_window
#else
#define VM_FD_WINDOW NULL
#endif

/* Walk the zombie list once and free what is due, or all of it when the list is
 * past its highwater mark or memory is low, serializing against concurrent
 * opens. Sets *due to the earliest time a zombie left falls due.
 * Return value: VM_FD_SCAN_* flags.
 */
static unsigned vm_fd_scan(time_t *due)
{
    path_object_t **owner;
    path_object_t *obp;
    int force;
    int have_due = 0;
    unsigned restarts = 0;
    unsigned ret = 0;
    time_t currtime;
    time_t mtime;
    unsigned gen;

    VM_FD_STAGE(VM_FD_LOCKING);
    fdmem_lock();
    VM_FD_STAGE(VM_FD_WALKING);

    /* Past MMAPFD_STALES_HIGHWATER entries the pass is forced, which makes new
     * opens wait for it. Without that it waits for a moment with no open in
     * flight, and a team of threads that spawn without a pause never leaves
     * one: every exited process then kept its mapping connections, and the file
     * system serving them ran out of open handles.
     */
    force = fdmem_zombie_count > MMAPFD_STALES_HIGHWATER;

    currtime = time(0);
    gen = fdmem_zombie_gen;
    owner = &fdmem_zombies;
    for (;;) {
        if (gen != fdmem_zombie_gen) {
            /* The list changed while the lock was dropped, so owner may no
             * longer be on it: restart from the beginning, a bounded number of
             * times; past that another pass does the rest.
             */
            if (++restarts > VM_FD_SCAN_RESTARTS) {
                ret |= VM_FD_SCAN_AGAIN;
                break;
            }
            gen = fdmem_zombie_gen;
            owner = &fdmem_zombies;
            have_due = 0;
        }
        obp = *owner;
        CRASHCHECK(!obp);
        if (obp == ZOMBIE_END)
            break;
        if (pa_free_size() < MIN_MEM_FREE_SIZE)
            force = 1;
        for (;;) {
            /* Checked before every wait, so fdmem_done only has to wake us when
             * the count crosses the mark while we sleep.
             */
            force |= fdmem_zombie_count > MMAPFD_STALES_HIGHWATER;
            if (force)
                atomic_or(&fdmem_holds.close, MMAPFD_CLOSE_WAIT);
            if (!fdmem_holds.open)
                break;

            /* opening operation is still on, need to wait; fdmem_done wakes us
             * when the list passes the highwater mark.
             */
            VM_FD_STAGE(VM_FD_WAITING);
            fdmem_wait();
            VM_FD_STAGE(VM_FD_WALKING);
        }
        atomic_clr(&fdmem_holds.close, MMAPFD_CLOSE_WAIT);
        if (gen != fdmem_zombie_gen)
            continue; /* changed during the wait */
        mtime = obp->mem.pm.mtime;
        if (!force && currtime >= mtime && mm_fd_write_due(obp)) {
            /* Pages the write-back of its last mapping left: try again
             * (mm_fd_write_retry), off the list and with fdmem_mutex let go, as
             * an open that takes the object back would hold it. Letting it go
             * brings it back to the list (fdmem_done), due again at its next
             * try, or at once when none is left to make.
             */
            *owner = obp->hdr.next;
            obp->hdr.next = NULL;
            ++fdmem_zombie_gen;
            __atomic_sub_fetch(&fdmem_zombie_count, 1, __ATOMIC_RELAXED);
            path_object_clone(obp);
            fdmem_unlock();
            mm_fd_write_retry(obp);
            path_object_done(obp);
            fdmem_lock();
            continue;
        }
        if (force || (currtime >= mtime)) {
            int r;
            int fd = obp->fdmem.fd;

            *owner = obp->hdr.next;
            __atomic_sub_fetch(&fdmem_zombie_count, 1, __ATOMIC_RELAXED);
            fdmem_cleaner_object = obp;
            VM_FD_STAGE(VM_FD_FREEING);
            r = object_done(obp);
            VM_FD_STAGE(VM_FD_WALKING);
            fdmem_cleaner_object = NULL;
            if (r) {
                VM_FD_TALLY(vm_fd_freed);

                /* close may send _IO_CLOSE to this same worker pool. Let exit
                 * handlers enqueue their objects and get back to receive. Keep
                 * opens out until the old fd is gone.
                 */
                atomic_add(&fdmem_holds.close, 1);
                fdmem_unlock();
                close(fd);
                fdmem_lock();
                atomic_sub(&fdmem_holds.close, 1);
                pthread_cond_broadcast(&fdmem_condvar);
                continue;
            }

            /* Free failed for some reason, put things back and try again a
             * moment later.
             */
            *owner = obp;
            unsigned count =
                __atomic_add_fetch(&fdmem_zombie_count, 1, __ATOMIC_RELAXED);
            fdmem_record_peak(&fdmem_zombie_peak, count);
            mtime = currtime;
        }
        if (!have_due || mtime < *due) {
            *due = mtime;
            have_due = 1;
        }
        owner = &(*owner)->hdr.next;
    }
    VM_FD_STAGE(VM_FD_FINISHING);
    fdmem_unlock();

    /* wake up opener if any */
    MMAPFD_WAKEUP_OPENER

    return ret | (have_due ? VM_FD_SCAN_DUE : 0);
}

static void vm_fd_reserve_done(void)
{
    proc_thread_pool_reserve_done();
    /* Before the release, so it cannot overwrite the next call's stage. */
    VM_FD_STAGE(VM_FD_IDLE);
}

static const struct vm_fd_cleaner_ops vm_fd_ops = {
    .send = vm_fd_send,
    .arm = vm_fd_arm,
    .reserve = vm_fd_reserve,
    .reserve_done = vm_fd_reserve_done,
    .scan = vm_fd_scan,
    .now = vm_fd_now,
    .window = VM_FD_WINDOW,
};

/* Schedule a pass to clean up stale mapped-file entries: called from Proc or
 * the termer with a zombie on the list, or when a mapping ran out of memory.
 * See vm-fd-cleaner.c for who then owes the cleaner its call; past the
 * highwater mark the request does not wait for an owed call that may be slow.
 * Return value: EOK.
 */
int vm_fd_compact(void)
{
    vm_fd_cleaner_request(&fdmem_cleaner, &vm_fd_ops,
                          vm_fd_zombie_count() > MMAPFD_STALES_HIGHWATER);
    return EOK;
}


/* Notification handler that reaps stale mapped-file objects: the stale timer, a
 * request, or a pass that sent one on. Runs one pass of vm_fd_scan, or leaves
 * the work to the pass already running. Parameters:
 *   ctp   : message context (unused)
 *   code  : notification code (unused)
 *   flags : dispatch flags (unused)
 *   handle: dispatch handle (unused)
 * Return value: EOK.
 */
static int vm_fd_cleanup(message_context_t *ctp,
                         int code,
                         unsigned flags,
                         void *handle)
{
    (void) ctp;
    (void) code;
    (void) flags;
    (void) handle;
    vm_fd_cleaner_run(&fdmem_cleaner, &vm_fd_ops);
    return EOK;
}


/* Initialize the mapped-file subsystem.
 *
 * Attaches the cleanup notification handler and creates the stale-cleanup
 * timer.
 */
void vm_fd_init(void)
{
    struct sigevent event;

    vm_fd_code = notification_attach(dpp, MSG_FLAG_ALLOC_NOTIFICATION, 0,
                                     vm_fd_cleanup, NULL);
    /* Use sender priority inheritance for stale-cleanup notifications. */
    SIGEV_NOTIFICATION_INIT(&event, ROOTTASK_COID, -1, vm_fd_code, 0);
    /* RUSH3: Use CLOCK_MONOTONIC? */
    if ((timerid = __timer_create(CLOCK_REALTIME, &event)) == -1) {
        root_log(
            "\nCannot create timer (%d). Memory mapped file timed stale "
            "cleaning may not work.",
            errno);
    }
}
