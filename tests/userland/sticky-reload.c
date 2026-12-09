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
 * reloads the content for everyone sharing it: vm_open_fd resizes the object
 * to 0 and back. It does so holding the mapping process's address-space lock
 * and the object lock, so the growth cannot map the pages of the other
 * mappings there; vm_grow_drain does it once the locks are dropped. Before
 * that, the shrink left every page of an existing mapping marked past the end,
 * and its next access was SIGBUS.
 *
 * No file system in the test image has sticky files with a changing mtime, so
 * a child serves one (--sticky-server): every read returns the current
 * version byte, and stat reports the current mtime. A holder child maps the
 * file and reads version 'A'; the parent bumps the version to 'B' and the
 * mtime, maps the file itself (the reload), and the holder reads its page
 * again through the mapping it already had. It must see 'B' and not fault.
 * Last, the file loses S_ISVTX and is mapped once more, so roottask does not
 * keep the object (and its connection to the dead server) for the sticky
 * timeout after the test, where the leak gauges would count it.
 */

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <generated/autoconf.h>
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
    atomic_int statfail; /* stat fails with EIO */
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
static unsigned char sr_buf[4 * SR_PAGE];
static int sr_range_mode;
static int sr_cold_mode;

/* The size the server gives the file. */
static size_t sr_size(void)
{
    int size = atomic_load(&sr_server_ctl->size);

    if (!sr_range_mode)
        return SR_PAGE;
    return size > 0 && (size_t) size <= sizeof sr_buf ? (size_t) size
                                                      : 4 * SR_PAGE;
}

static int sr_open(ioserv_context_t *ctp, io_open_t *msg, void *handle, void *extra)
{
    void *ocb = calloc(1, sizeof(int));

    (void) msg;
    (void) handle;
    (void) extra;
    if (!ocb)
        return ENOMEM;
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

static int sr_stat(ioserv_context_t *ctp, io_stat_t *msg, void *ocb)
{
    int ino = atomic_load(&sr_server_ctl->ino);

    (void) ocb;
    if (atomic_load(&sr_server_ctl->statfail))
        return EIO;
    memset(&msg->o, 0, sizeof msg->o);
    msg->o.st_ino = ino ? (ino_t) ino : 7;
    msg->o.st_dev = 0x4b86;
    msg->o.st_mode = (atomic_load(&sr_server_ctl->dir) ? S_IFDIR : S_IFREG) |
                     (atomic_load(&sr_server_ctl->plain) ? 0 : S_ISVTX) | 0644;
    msg->o.st_nlink = 1;
    msg->o.st_size = (off_t) sr_size();
    msg->o.st_mtime = atomic_load(&sr_server_ctl->mtime);
    return IOSERV_PTR(ctp, &msg->o, sizeof msg->o);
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
    if (pos >= size)
        n = 0;
    else if (n > size - pos)
        n = (size_t) (size - pos);
    if (n > sizeof sr_buf)
        n = sizeof sr_buf;
    int byte = sr_cold_mode ? atomic_load(&sr_server_ctl->cold_version) : 0;

    memset(sr_buf, byte ? byte : atomic_load(&sr_server_ctl->version), n);
    SETIOV(ctp->iov, sr_buf, n);
    _IO_SET_READ_NBYTES(ctp, n);
    return IOSERV_NPARTS(1);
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

    (void) ocb;
    if (!sr_cold_mode && atomic_load(&sr_server_ctl->foreign) > 0) {
        /* Name a connection this server never made, as a hostile server would. */
        memset(&msg->o, 0, sizeof msg->o);
        msg->o.coid = atomic_load(&sr_server_ctl->foreign);
        return IOSERV_PTR(ctp, &msg->o, sizeof msg->o);
    }
    if (fresh || sr_mapping_coid == -1) {
        void *map_ocb = calloc(1, sizeof(int));

        if (!map_ocb)
            return ENOMEM;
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
    .mmap = sr_mmap,
};

static int sr_server(void)
{
    dispatch_t *dpp = dispatch_create();
    dispatch_context_t *ctp;

    if (!(sr_server_ctl = sr_map_ctl(0)) || !dpp)
        return 30;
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
    if (!test_wait_flag(&ctl->go, 1, SR_WAIT_MS))
        return 24;
    atomic_store(&ctl->seen, p[SR_PAGE - 1]); /* a fault here is the failure */
    atomic_store(&ctl->held, 2);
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

#if defined(CONFIG_INSTRUMENTATION) && defined(__riscv)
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

    __asm__ volatile("rdtime %0" : "=r"(ticks) :: "memory");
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
#if defined(CONFIG_INSTRUMENTATION) && defined(__riscv)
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
    atomic_store(&ctl->statfail, 1);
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
