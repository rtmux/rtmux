/*
 * POSIX message queues, backed by a shared-memory object.
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * A queue is a single shm object holding a header (its mq_attr plus a
 * process-shared mutex and two condition variables) followed by a fixed ring of
 * message slots. This reuses existing IPC — shm objects and the kernel's
 * physical-address-keyed process-shared sync objects — rather than a dedicated
 * server, per the §12 "use existing IPC where smaller" guidance. mqd_t is the
 * shm object's descriptor.
 *
 * The queue name lives in its own namespace: an mq name "/x" maps to the shm
 * object "/mq.x", so it does not collide with a plain shm_open("/x"). The
 * creator sizes and initializes the object, then publishes a ready magic with a
 * release store; a concurrent opener waits (acquire) for that magic before
 * using the object, closing the create-vs-open race.
 *
 * A queue's O_NONBLOCK flag and access mode belong to the open descriptor, not
 * the shared object (POSIX): two processes can open the same queue read-only
 * and write-only. A process-private descriptor table records each mqd_t's open
 * flags so mq_send/mq_receive can reject the wrong access mode (EBADF) and
 * consult the per-descriptor O_NONBLOCK.
 *
 * Blocking (plain mq_send/mq_receive, or the timed variants without O_NONBLOCK)
 * sleeps on a condition variable: a sender on a full queue waits on not_full
 * and a receiver on an empty one on not_empty, each rechecking after it wakes,
 * until there is room or a message, or the absolute CLOCK_REALTIME deadline
 * passes (ETIMEDOUT); an untimed call blocks indefinitely. A send signals
 * not_empty and a receive not_full, when someone waits there. The wait is a
 * cancellation point; a cancelled waiter passes on any signal it took, unlocks
 * the queue and drops its mapping on the way out.
 *
 * Limitations remain and are accepted here: the shared mutex is not robust — a
 * process killed while holding it wedges the queue; a robust one would need the
 * ring recovered after EOWNERDEAD — and, being process-shared, it has no
 * priority inheritance. A process killed after a signal woke one of its waiters
 * but before that waiter retook the lock loses that wakeup: another waiter on
 * the same side sleeps on until the next send or receive signals again. And
 * because the operations take that lock (and the descriptor-table mutex), they
 * are not async-signal-safe despite POSIX listing mq_send/mq_receive as such: a
 * handler that interrupts a queue operation on its own thread fails with
 * EDEADLK rather than touch the ring unlocked.
 */

#include <mqueue.h>

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <sched.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "cancel-hold.h"

#define MQ_DEFAULT_MAXMSG 10
#define MQ_DEFAULT_MSGSIZE 8192
#define MQ_MAXMSG_LIMIT 1024
#define MQ_MSGSIZE_LIMIT (1024 * 1024)
#define MQ_MAGIC                                                  \
    0x716d7552u /* set last once the queue is usable; bumped with \
                 * the layout, so an older queue is never trusted */
#define MQ_READY_SPINS 100000
/* priorities are 0 .. MQ_PRIO_MAX-1; MQ_PRIO_MAX comes from <limits.h> */
#define MQ_DESC_MAX 64 /* open mq descriptors tracked per process */

/* One message slot: a small header immediately followed by mq_msgsize bytes. */
struct mq_slot {
    long mq_prio;
    unsigned long mq_seq; /* insertion order, for FIFO within equal priority */
    size_t mq_len;
    int mq_used;
};

struct mq_shm {
    _Atomic unsigned
        magic; /* MQ_MAGIC once initialized; first for early read */
    struct mq_attr attr;
    pthread_mutex_t lock;     /* process-shared: guards attr, seq and slots */
    pthread_cond_t not_full;  /* a sender waits here on a full queue */
    pthread_cond_t not_empty; /* a receiver waits here on an empty queue */
    unsigned wait_full;       /* senders waiting on not_full */
    unsigned wait_empty;      /* receivers waiting on not_empty */
    unsigned long seq_next;   /* next mq_send sequence number */
    /* `attr.mq_maxmsg` slots follow, each sizeof(struct mq_slot)+mq_msgsize. */
};

/* Make the header's mutex and condition variables process-shared, so every
 * process mapping the object meets on them.
 *
 * Returns 0 or an errno.
 */
static int mq_sync_init(struct mq_shm *hdr)
{
    pthread_mutexattr_t ma;
    pthread_condattr_t ca;
    int rc;

    if ((rc = pthread_mutexattr_init(&ma)) != 0)
        return rc;
    rc = pthread_mutexattr_setpshared(&ma, PTHREAD_PROCESS_SHARED);
    if (rc == 0)
        rc = pthread_mutex_init(&hdr->lock, &ma);
    (void) pthread_mutexattr_destroy(&ma);
    if (rc != 0)
        return rc;
    if ((rc = pthread_condattr_init(&ca)) != 0)
        return rc;
    rc = pthread_condattr_setpshared(&ca, PTHREAD_PROCESS_SHARED);
    if (rc == 0)
        rc = pthread_cond_init(&hdr->not_full, &ca);
    if (rc == 0)
        rc = pthread_cond_init(&hdr->not_empty, &ca);
    (void) pthread_condattr_destroy(&ca);
    return rc;
}

/* Round up to 8-byte alignment so each slot (and the trailing data) stays
 * naturally aligned.
 */
static size_t mq_align(size_t n)
{
    return (n + 7u) & ~(size_t) 7u;
}

static size_t mq_slot_stride(long msgsize)
{
    return mq_align(sizeof(struct mq_slot) + (size_t) msgsize);
}

static size_t mq_object_size(long maxmsg, long msgsize)
{
    return mq_align(sizeof(struct mq_shm)) +
           (size_t) maxmsg * mq_slot_stride(msgsize);
}

/* Process-private descriptor table: an mqd_t is a plain read-write shm fd, so
 * the open flags (access mode + O_NONBLOCK) live here, not in the shared
 * object, and so does the queue's mapping, made once at open. Each operation
 * holds a use of the entry for as long as it touches the mapping, so a close
 * from another thread (a receive blocked meanwhile among them) leaves it mapped
 * until the last use ends. Guarded by a mutex.
 */
static struct mq_desc {
    int fd; /* -1 once closed, or when the slot is free */
    int flags;
    struct mq_shm *hdr; /* NULL when the slot is free */
    size_t size;
    unsigned uses;

    /* The queue's shape as checked against the mapping at open. The shared
     * header's copy is the peers' to write, so the slot walk and the size
     * bounds use these and stay inside the mapping whatever a peer stores.
     */
    long maxmsg, msgsize;
} mq_descs[MQ_DESC_MAX];
static pthread_mutex_t mq_desc_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_once_t mq_desc_once = PTHREAD_ONCE_INIT;

/* fd 0 is a valid descriptor, so an all-zero table would alias it; mark every
 * slot free (-1) once before first use.
 */
static void mq_desc_setup(void)
{
    for (int i = 0; i < MQ_DESC_MAX; i++)
        mq_descs[i].fd = -1;
}

/* Record m (the mapping and shape from mq_map or mq_init) for fd. */
static int mq_desc_add(int fd, int flags, const struct mq_desc *m)
{
    int rc = -1;

    pthread_once(&mq_desc_once, mq_desc_setup);
    pthread_mutex_lock(&mq_desc_lock);
    for (int i = 0; i < MQ_DESC_MAX; i++) {
        if (!mq_descs[i].hdr) {
            mq_descs[i] = *m;
            mq_descs[i].fd = fd;
            mq_descs[i].flags = flags;
            mq_descs[i].uses = 0;
            rc = 0;
            break;
        }
    }
    pthread_mutex_unlock(&mq_desc_lock);
    if (rc == -1)
        errno = EMFILE;
    return rc;
}

/* The open entry of fd, or NULL. A free or closed slot holds -1, which no
 * descriptor matches. Lock held.
 */
static struct mq_desc *mq_desc_find(int fd)
{
    if (fd < 0)
        return NULL;
    for (int i = 0; i < MQ_DESC_MAX; i++)
        if (mq_descs[i].fd == fd)
            return &mq_descs[i];
    return NULL;
}

/* Close a descriptor's slot, unmapping it unless an operation still uses it
 * (the last use unmaps it then); returns 1 if it was one of ours, else 0.
 */
static int mq_desc_del(int fd)
{
    struct mq_desc *d;
    struct mq_shm *hdr = NULL;
    size_t size = 0;

    pthread_once(&mq_desc_once, mq_desc_setup);
    pthread_mutex_lock(&mq_desc_lock);
    if ((d = mq_desc_find(fd))) {
        d->fd = -1;
        if (!d->uses) {
            hdr = d->hdr;
            size = d->size;
            d->hdr = NULL;
        }
    }
    pthread_mutex_unlock(&mq_desc_lock);
    if (hdr)
        (void) munmap(hdr, size);
    return d != NULL;
}

/* Take a use of an open descriptor: its entry, with *flags its flags now, or
 * NULL (EBADF) if it is not one of ours. mq_desc_put ends the use.
 */
static struct mq_desc *mq_desc_get(int fd, int *flags)
{
    struct mq_desc *d;

    pthread_once(&mq_desc_once, mq_desc_setup);
    pthread_mutex_lock(&mq_desc_lock);
    if ((d = mq_desc_find(fd))) {
        d->uses++;
        *flags = d->flags;
    }
    pthread_mutex_unlock(&mq_desc_lock);
    if (!d)
        errno = EBADF;
    return d;
}

/* End a use, unmapping a descriptor closed meanwhile once it was the last. */
static void mq_desc_put(struct mq_desc *d)
{
    struct mq_shm *hdr = NULL;
    size_t size = 0;
    int saved_errno = errno; /* the operation's error must survive */

    pthread_mutex_lock(&mq_desc_lock);
    if (!--d->uses && d->fd < 0) {
        hdr = d->hdr;
        size = d->size;
        d->hdr = NULL;
    }
    pthread_mutex_unlock(&mq_desc_lock);
    if (hdr)
        (void) munmap(hdr, size);
    errno = saved_errno;
}

/* Replace a used descriptor's O_NONBLOCK bit, returning the flags it had. */
static int mq_desc_setblock(struct mq_desc *d, int nonblock)
{
    int old;

    pthread_mutex_lock(&mq_desc_lock);
    old = d->flags;
    d->flags = (old & ~O_NONBLOCK) | (nonblock ? O_NONBLOCK : 0);
    pthread_mutex_unlock(&mq_desc_lock);
    return old;
}

/* A message-queue name must be "/" followed by up to NAME_MAX non-slash
 * characters (POSIX).
 */
static int mq_name_ok(const char *name)
{
    if (!name || name[0] != '/')
        return 0;
    if (name[1] == '\0' || strchr(name + 1, '/'))
        return 0;
    return strlen(name + 1) <= NAME_MAX;
}

/* Map an mq name to its private shm object name, "/mq.<name>". */
static int mq_shm_name(const char *name, char *buf, size_t buflen)
{
    int n = snprintf(buf, buflen, "/mq.%s", name + 1);
    if (n < 0 || (size_t) n >= buflen) {
        errno = ENAMETOOLONG;
        return -1;
    }
    return 0;
}

/* Sizes, maps and initializes a freshly-created queue object, filling m's
 * mapping and shape, or fails -1 with errno set. MQ_MAGIC is left unpublished:
 * the caller publishes it once nothing else can fail, so an opener never
 * observes a half-built queue, nor one its creator is about to unlink.
 */
static int mq_init(int fd, const struct mq_attr *attr, struct mq_desc *m)
{
    struct mq_shm *hdr;

    /* The defaults stand in only for a NULL attr: a supplied field that is not
     * positive fails EINVAL, as POSIX has it.
     */
    long maxmsg = attr ? attr->mq_maxmsg : MQ_DEFAULT_MAXMSG;
    long msgsize = attr ? attr->mq_msgsize : MQ_DEFAULT_MSGSIZE;
    size_t size;
    int rc;

    if (maxmsg <= 0 || maxmsg > MQ_MAXMSG_LIMIT || msgsize <= 0 ||
        msgsize > MQ_MSGSIZE_LIMIT) {
        errno = EINVAL;
        return -1;
    }
    size = mq_object_size(maxmsg, msgsize);

    flock_t space = {.l_whence = SEEK_SET, .l_len = (off_t) size};
    if (fcntl(fd, F_ALLOCSP, &space) == -1)
        return -1;

    /* Only the header is touched here; the ring stays demand-zeroed. */
    hdr = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (hdr == MAP_FAILED)
        return -1;

    /* magic, which a concurrent opener polls, is left to the release store. */
    memset(&hdr->attr, 0,
           mq_align(sizeof(struct mq_shm)) - offsetof(struct mq_shm, attr));
    hdr->attr.mq_maxmsg = maxmsg;
    hdr->attr.mq_msgsize = msgsize;
    hdr->attr.mq_curmsgs = 0;
    if ((rc = mq_sync_init(hdr)) != 0) {
        (void) munmap(hdr, size);
        errno = rc;
        return -1;
    }
    *m = (struct mq_desc) {
        .hdr = hdr, .size = size, .maxmsg = maxmsg, .msgsize = msgsize};
    return 0;
}

/* Wait for a concurrently-created queue to become usable: the object must be at
 * least header-sized and its magic published.
 */
static int mq_wait_ready(int fd)
{
    size_t hdrmap = mq_align(sizeof(struct mq_shm));

    for (int i = 0; i < MQ_READY_SPINS; i++) {
        struct stat st;

        if (fstat(fd, &st) == 0 &&
            (size_t) st.st_size >= sizeof(struct mq_shm)) {
            struct mq_shm *hdr =
                mmap(NULL, hdrmap, PROT_READ, MAP_SHARED, fd, 0);
            if (hdr != MAP_FAILED) {
                unsigned m =
                    atomic_load_explicit(&hdr->magic, memory_order_acquire);
                (void) munmap(hdr, hdrmap);
                if (m == MQ_MAGIC)
                    return 0;
            }
        }
        sched_yield();
    }
    errno = EAGAIN;
    return -1;
}

static int mq_map(int fd, struct mq_desc *m);

/* close(fd) as no cancellation point: mq_close is not one, and a cleanup must
 * not stop halfway. A deferred cancel that comes meanwhile stays pending for
 * the caller's next cancellation point.
 */
static int mq_close_fd(int fd)
{
    unsigned held = __cancel_hold();
    int rc = close(fd);

    __cancel_restore(held);
    return rc;
}

/* Map the queue and record it with the descriptor's flags, closing the fd if
 * either fails.
 */
static mqd_t mq_finish(int fd, int oflag)
{
    struct mq_desc m = {0};

    if (mq_map(fd, &m) == -1 || mq_desc_add(fd, oflag, &m) == -1) {
        int e = errno;

        if (m.hdr)
            (void) munmap(m.hdr, m.size);
        (void) mq_close_fd(fd);
        errno = e;
        return (mqd_t) -1;
    }
    return (mqd_t) fd;
}

mqd_t mq_open(const char *name, int oflag, ...)
{
    char shm[NAME_MAX + 8];
    int fd;

    if (!mq_name_ok(name)) {
        errno = EINVAL;
        return (mqd_t) -1;
    }
    if (mq_shm_name(name, shm, sizeof shm) == -1)
        return (mqd_t) -1;

    if (oflag & O_CREAT) {
        va_list ap;
        mode_t mode;
        const struct mq_attr *attr;

        va_start(ap, oflag);
        mode = (mode_t) va_arg(ap, unsigned);
        attr = va_arg(ap, const struct mq_attr *);
        va_end(ap);

        /* Create exclusively first so exactly one opener initializes it. The
         * queue is close-on-exec, as shm_open opens it so. Cancellation is held
         * from the create to the publish: a cancel acted on between them would
         * leave the name linked to a queue no opener can use.
         */
        unsigned held = __cancel_hold();

        fd = shm_open(shm, O_RDWR | O_CREAT | O_EXCL, mode);
        if (fd != -1) {
            struct mq_desc m = {0};

            /* Mapped and recorded before the magic is published, so a failure
             * unlinks a queue no other opener can have taken yet.
             */
            if (mq_init(fd, attr, &m) == -1 ||
                mq_desc_add(fd, oflag, &m) == -1) {
                int e = errno;

                if (m.hdr)
                    (void) munmap(m.hdr, m.size);
                (void) close(fd);
                (void) shm_unlink(shm); /* not left behind half made */
                __cancel_restore(held);
                errno = e;
                return (mqd_t) -1;
            }
            atomic_store_explicit(&m.hdr->magic, MQ_MAGIC,
                                  memory_order_release);
            __cancel_restore(held);
            return (mqd_t) fd;
        }
        __cancel_restore(held);
        if (errno != EEXIST || (oflag & O_EXCL))
            return (mqd_t) -1; /* real error, or O_EXCL and it exists */
        /* Already exists and O_EXCL not set: fall through to a plain open. */
    }

    fd = shm_open(shm, O_RDWR, 0);
    if (fd == -1)
        return (mqd_t) -1;
    if (mq_wait_ready(fd) == -1) {
        int e = errno;
        (void) mq_close_fd(fd);
        errno = e;
        return (mqd_t) -1;
    }
    return mq_finish(fd, oflag);
}

int mq_close(mqd_t mqdes)
{
    /* Only close descriptors we handed out; a stray fd must not take an
     * unrelated file down with it. Once the entry is gone, the fd must be
     * closed: a cancellation in close would leave it open with no entry to
     * close it by.
     */
    if (!mq_desc_del((int) mqdes)) {
        errno = EBADF;
        return -1;
    }
    return mq_close_fd((int) mqdes);
}

int mq_unlink(const char *name)
{
    char shm[NAME_MAX + 8];

    if (!mq_name_ok(name)) {
        errno = EINVAL;
        return -1;
    }
    if (mq_shm_name(name, shm, sizeof shm) == -1)
        return -1;
    return shm_unlink(shm);
}

/* Map a queue from its descriptor, once at open. The shared mutex and condition
 * variables live in the underlying physical memory, which the kernel keys them
 * by, so they work across each opener's separate mapping of the object.
 */
static int mq_map(int fd, struct mq_desc *m)
{
    struct stat st;
    struct mq_shm *hdr;
    long maxmsg, msgsize;

    if (fstat(fd, &st) == -1)
        return -1;
    if ((size_t) st.st_size < sizeof(struct mq_shm)) {
        errno = EBADF;
        return -1;
    }
    hdr = mmap(NULL, (size_t) st.st_size, PROT_READ | PROT_WRITE, MAP_SHARED,
               fd, 0);
    if (hdr == MAP_FAILED)
        return -1;

    /* Trust the mapping only if it is a fully-initialized queue whose ring
     * actually fits — a stray or corrupt fd must not let the slot math walk off
     * the mapping or wait on a garbage lock. The shape is read once, and the
     * values checked are the values kept.
     */
    if (atomic_load_explicit(&hdr->magic, memory_order_acquire) != MQ_MAGIC)
        goto bad;
    maxmsg = *(volatile long *) &hdr->attr.mq_maxmsg;
    msgsize = *(volatile long *) &hdr->attr.mq_msgsize;
    if (maxmsg <= 0 || maxmsg > MQ_MAXMSG_LIMIT || msgsize <= 0 ||
        msgsize > MQ_MSGSIZE_LIMIT ||
        mq_object_size(maxmsg, msgsize) > (size_t) st.st_size)
        goto bad;
    *m = (struct mq_desc) {.hdr = hdr,
                           .size = (size_t) st.st_size,
                           .maxmsg = maxmsg,
                           .msgsize = msgsize};
    return 0;
bad:
    (void) munmap(hdr, (size_t) st.st_size);
    errno = EBADF;
    return -1;
}

static struct mq_slot *mq_slot_at(const struct mq_desc *d, long i)
{
    char *base = (char *) d->hdr + mq_align(sizeof(struct mq_shm));
    return (struct mq_slot *) (base + (size_t) i * mq_slot_stride(d->msgsize));
}

/* True once the absolute CLOCK_REALTIME deadline has passed. A NULL abstime
 * means "block indefinitely", which never times out.
 */
static int mq_timedout(const struct timespec *abstime)
{
    struct timespec now;

    if (!abstime)
        return 0;
    if (clock_gettime(CLOCK_REALTIME, &now) == -1)
        return 0;
    if (now.tv_sec != abstime->tv_sec)
        return now.tv_sec > abstime->tv_sec;
    return now.tv_nsec >= abstime->tv_nsec;
}

/* POSIX only requires the deadline to be validated when the call would block.
 */
static int mq_abstime_bad(const struct timespec *abstime)
{
    return abstime && (abstime->tv_nsec < 0 || abstime->tv_nsec >= 1000000000L);
}

/* Lock the queue. A lock that fails, such as an error-checking EDEADLK from a
 * signal handler that interrupted this thread inside a queue operation, must
 * not go on to touch the ring unlocked and then release the interrupted
 * caller's hold.
 *
 * Returns 0, or -1 with errno set.
 */
static int mq_lock(struct mq_shm *hdr)
{
    int rc = pthread_mutex_lock(&hdr->lock);

    if (rc != 0) {
        errno = rc;
        return -1;
    }
    return 0;
}

/* A cancelled wait leaves with the queue locked: drop the waiter count, pass on
 * a signal it may have taken to its own side, unlock the queue and end the
 * descriptor's use.
 */
struct mq_held {
    struct mq_desc *d;
    pthread_cond_t *cond;
    unsigned *waiters;
};

static void mq_cancel_cleanup(void *arg)
{
    struct mq_held *h = arg;

    (*h->waiters)--;
    (void) pthread_cond_signal(h->cond);
    (void) pthread_mutex_unlock(&h->d->hdr->lock);
    mq_desc_put(h->d);
}

/* Wait, with the queue locked, for a full (send) or empty (receive) queue to
 * change: on cond, counted in *waiters, which the other side signals.
 *
 * Returns 0 once woken, so the caller rechecks; returns -1 with errno set when
 * it should give up: EAGAIN for O_NONBLOCK, EINVAL for a malformed deadline,
 * ETIMEDOUT once the deadline has passed. The lock is held again either way.
 */
static int mq_block_wait(struct mq_desc *d,
                         pthread_cond_t *cond,
                         unsigned *waiters,
                         int flags,
                         const struct timespec *abstime)
{
    struct mq_shm *hdr = d->hdr;
    struct mq_held held = {d, cond, waiters};
    int rc;

    if (flags & O_NONBLOCK) {
        errno = EAGAIN;
        return -1;
    }
    if (mq_abstime_bad(abstime)) {
        errno = EINVAL;
        return -1;
    }
    if (mq_timedout(abstime)) {
        errno = ETIMEDOUT;
        return -1;
    }
    (*waiters)++;
    pthread_cleanup_push(mq_cancel_cleanup, &held);
    rc = abstime ? pthread_cond_timedwait(cond, &hdr->lock, abstime)
                 : pthread_cond_wait(cond, &hdr->lock);
    pthread_cleanup_pop(0);
    (*waiters)--;

    /* A timeout rechecks the queue first: a signal that raced it was meant for
     * this waiter, so it takes the room or message rather than strand it.
     */
    if (rc == 0 || rc == ETIMEDOUT)
        return 0;
    errno = rc;
    return -1;
}

static int mq_send_core(mqd_t mqdes,
                        const char *msg_ptr,
                        size_t msg_len,
                        unsigned msg_prio,
                        const struct timespec *abstime)
{
    struct mq_desc *d;
    struct mq_shm *hdr;
    int flags, ret = -1;

    pthread_testcancel(); /* a cancellation point even when it need not wait */
    if (msg_prio >= MQ_PRIO_MAX) {
        errno = EINVAL;
        return -1;
    }
    if (msg_len != 0 && !msg_ptr) {
        errno = EFAULT;
        return -1;
    }
    if (!(d = mq_desc_get((int) mqdes, &flags)))
        return -1;
    hdr = d->hdr;
    if ((flags & O_ACCMODE) == O_RDONLY) {
        errno = EBADF; /* queue was opened read-only */
        goto out;
    }
    if (msg_len > (size_t) d->msgsize) {
        errno = EMSGSIZE;
        goto out;
    }

    if (mq_lock(hdr) == -1)
        goto out;
    for (;;) {
        if (hdr->attr.mq_curmsgs < d->maxmsg) {
            for (long i = 0; i < d->maxmsg; i++) {
                struct mq_slot *slot = mq_slot_at(d, i);

                if (!slot->mq_used) {
                    slot->mq_prio = (long) msg_prio;
                    slot->mq_seq = hdr->seq_next++;
                    slot->mq_len = msg_len;
                    slot->mq_used = 1;
                    if (msg_len) /* a zero-length send has no (maybe NULL) body
                                  */
                        memcpy((char *) slot + sizeof(struct mq_slot), msg_ptr,
                               msg_len);
                    hdr->attr.mq_curmsgs++;
                    break;
                }
            }
            if (hdr->wait_empty)
                (void) pthread_cond_signal(&hdr->not_empty);
            ret = 0;
            break;
        }

        /* Queue full: O_NONBLOCK fails fast, a timed call honors its deadline,
         * an untimed call blocks (abstime NULL never times out).
         */
        if (mq_block_wait(d, &hdr->not_full, &hdr->wait_full, flags, abstime) ==
            -1)
            break;
    }
    pthread_mutex_unlock(&hdr->lock);
out:
    mq_desc_put(d);
    return ret;
}

static ssize_t mq_receive_core(mqd_t mqdes,
                               char *msg_ptr,
                               size_t msg_len,
                               unsigned *msg_prio,
                               const struct timespec *abstime)
{
    struct mq_desc *d;
    struct mq_shm *hdr;
    int flags;
    ssize_t ret = -1;

    pthread_testcancel(); /* a cancellation point even when it need not wait */
    if (msg_len != 0 && !msg_ptr) {
        errno = EFAULT;
        return -1;
    }
    if (!(d = mq_desc_get((int) mqdes, &flags)))
        return -1;
    hdr = d->hdr;
    if ((flags & O_ACCMODE) == O_WRONLY) {
        errno = EBADF; /* queue was opened write-only */
        goto out;
    }
    if (msg_len < (size_t) d->msgsize) {
        errno = EMSGSIZE;
        goto out;
    }

    if (mq_lock(hdr) == -1)
        goto out;
    for (;;) {
        if (hdr->attr.mq_curmsgs != 0) {
            struct mq_slot *best = NULL;

            for (long i = 0; i < d->maxmsg; i++) {
                struct mq_slot *slot = mq_slot_at(d, i);

                if (!slot->mq_used)
                    continue;
                /* Highest priority wins; oldest sequence breaks ties (FIFO). */
                if (!best || slot->mq_prio > best->mq_prio ||
                    (slot->mq_prio == best->mq_prio &&
                     slot->mq_seq < best->mq_seq))
                    best = slot;
            }
            memcpy(msg_ptr, (char *) best + sizeof(struct mq_slot),
                   best->mq_len);
            if (msg_prio)
                *msg_prio = (unsigned) best->mq_prio;
            ret = (ssize_t) best->mq_len;
            best->mq_used = 0;
            hdr->attr.mq_curmsgs--;
            if (hdr->wait_full)
                (void) pthread_cond_signal(&hdr->not_full);
            break;
        }

        /* Queue empty: O_NONBLOCK fails fast, a timed call honors its deadline,
         * an untimed call blocks (abstime NULL never times out).
         */
        if (mq_block_wait(d, &hdr->not_empty, &hdr->wait_empty, flags,
                          abstime) == -1)
            break;
    }
    pthread_mutex_unlock(&hdr->lock);
out:
    mq_desc_put(d);
    return ret;
}

int mq_send(mqd_t mqdes, const char *msg_ptr, size_t msg_len, unsigned msg_prio)
{
    return mq_send_core(mqdes, msg_ptr, msg_len, msg_prio, NULL);
}

int mq_timedsend(mqd_t mqdes,
                 const char *msg_ptr,
                 size_t msg_len,
                 unsigned msg_prio,
                 const struct timespec *abstime)
{
    return mq_send_core(mqdes, msg_ptr, msg_len, msg_prio, abstime);
}

ssize_t mq_receive(mqd_t mqdes,
                   char *msg_ptr,
                   size_t msg_len,
                   unsigned *msg_prio)
{
    return mq_receive_core(mqdes, msg_ptr, msg_len, msg_prio, NULL);
}

ssize_t mq_timedreceive(mqd_t mqdes,
                        char *msg_ptr,
                        size_t msg_len,
                        unsigned *msg_prio,
                        const struct timespec *abstime)
{
    return mq_receive_core(mqdes, msg_ptr, msg_len, msg_prio, abstime);
}

/* Copy a used descriptor's attributes, with its own O_NONBLOCK, into *attr.
 * Returns 0, or -1 with errno set.
 */
static int mq_attr_read(struct mq_desc *d, int flags, struct mq_attr *attr)
{
    if (mq_lock(d->hdr) == -1)
        return -1;
    *attr = d->hdr->attr;
    pthread_mutex_unlock(&d->hdr->lock);
    attr->mq_flags = flags & O_NONBLOCK; /* per-descriptor, not shared */
    return 0;
}

int mq_getattr(mqd_t mqdes, struct mq_attr *attr)
{
    struct mq_desc *d;
    int flags, rc;

    if (!attr) {
        errno = EINVAL;
        return -1;
    }
    if (!(d = mq_desc_get((int) mqdes, &flags)))
        return -1;
    rc = mq_attr_read(d, flags, attr);
    mq_desc_put(d);
    return rc;
}

int mq_setattr(mqd_t mqdes, const struct mq_attr *attr, struct mq_attr *oattr)
{
    struct mq_desc *d;
    int flags;

    if (!attr) {
        errno = EINVAL;
        return -1;
    }
    if (!(d = mq_desc_get((int) mqdes, &flags)))
        return -1;

    /* POSIX: only mq_flags (O_NONBLOCK) is settable, and it belongs to the
     * descriptor. Set last, on the same entry, so a failed read of the old
     * attributes leaves it untouched; the old flags reported are those the
     * update replaced, so two concurrent calls report one after the other.
     */
    if (oattr && mq_attr_read(d, flags, oattr) == -1) {
        mq_desc_put(d);
        return -1;
    }
    flags = mq_desc_setblock(d, (int) (attr->mq_flags & O_NONBLOCK));
    if (oattr)
        oattr->mq_flags = flags & O_NONBLOCK;
    mq_desc_put(d);
    return 0;
}
