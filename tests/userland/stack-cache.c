/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * The per-process cache of default thread stacks (servers/roottask/mem/as/
 * stkcache.c). A thread that exits hands its default stack back to roottask,
 * which keeps up to two mapped for the process's next thread.
 *
 * The cache is read from the outside through the address-space map: every
 * thread stack carries one guard entry, so the guards beyond those a fresh
 * process has are the stacks mapped for live threads plus the cached ones. A
 * child process runs the cases so that it starts with an empty cache, and the
 * parent checks that the stacks a child leaves cached are freed with it, and
 * that a mapping which finds no memory takes back the stacks another process
 * keeps.
 */

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <spawn.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <devctl.h>
#include <sys/mman.h>
#include <sys/procfs.h>
#include <sys/resource.h>
#include <sys/rtmux-core.h>
#include <sys/storage.h>
#include <sys/wait.h>

#include "test.h"

/* ROOT_STACK_CACHE_MAX in servers/roottask/include/root-process.h */
#define SC_MAX 2
#define SC_BURST (SC_MAX + 3)
#define SC_MAPS 512
#define SC_MARK 0x5ca1ab1e5ca1ab1eULL
/* DEF_VIRTUAL_THREAD_STACKSIZE, the default stack the cache keeps */
#define SC_STACK (512 * 1024)

enum {
    SC_NO_MAPS = 10,
    SC_REUSE,
    SC_GUARD,
    SC_LIVE,
    SC_BOUND,
    SC_DRAIN,
    SC_STRESS,
    SC_PURGE,
    SC_LIMIT,
    SC_THREAD,
    SC_REMAP,
};

static procfs_mapinfo sc_maps[SC_MAPS];

/* The number of guard entries (MAP_STACK, no access) in the address space, and
 * its size in bytes through *total, or -1.
 */
static int sc_guards(uint64_t *total)
{
    char path[32];
    int fd, rc, n = 0, guards = 0;
    uint64_t sum = 0;

    (void) snprintf(path, sizeof path, "/proc/%d", (int) getpid());
    fd = open(path, O_RDONLY);
    if (fd < 0)
        return -1;
    rc = devctl(fd, DEVCTL_PROC_MAPINFO, sc_maps, sizeof sc_maps, &n);
    (void) close(fd);
    if (rc != EOK || n <= 0)
        return -1;
    if (n > SC_MAPS)
        n = SC_MAPS;
    for (int i = 0; i < n; i++) {
        sum += sc_maps[i].size;
        if ((sc_maps[i].flags & MAP_STACK) &&
            !(sc_maps[i].flags & (PROT_READ | PROT_WRITE | PROT_EXEC)))
            guards++;
    }
    if (total)
        *total = sum;
    return guards;
}

static atomic_int sc_release;
static atomic_int sc_started;
static atomic_int sc_bad;
static uintptr_t sc_base[SC_BURST * 2];

/* The page below the stack is the guard: no page maps it. */
static int sc_guard_refused(uintptr_t base)
{
    off_t pa = 0;
    size_t run;

    errno = 0;
    return mem_offset((void *) (base - __PAGESIZE), NOFD, __PAGESIZE, &pa,
                      &run) == -1 &&
           errno == EACCES;
}

static void *sc_hold(void *arg)
{
    uintptr_t base = (uintptr_t) __tls()->__stackaddr;

    sc_base[(intptr_t) arg] = base;
    if (!sc_guard_refused(base))
        atomic_store(&sc_bad, 1);
    atomic_fetch_add(&sc_started, 1);
    while (!atomic_load(&sc_release))
        sleep_ms(1);
    return NULL;
}

static void *sc_note(void *arg)
{
    *(uintptr_t *) arg = (uintptr_t) __tls()->__stackaddr;
    return NULL;
}

/* Start n threads that hold their stacks until released, and wait for them. */
static int sc_start_held(pthread_t *t, int n, int first)
{
    atomic_store(&sc_release, 0);
    atomic_store(&sc_started, 0);
    for (int i = 0; i < n; i++) {
        if (pthread_create(&t[i], NULL, sc_hold, (void *) (intptr_t) (first + i)))
            return -1;
    }
    for (int i = 0; i < 20000 && atomic_load(&sc_started) < n; i++)
        sleep_ms(1);
    return atomic_load(&sc_started) == n ? 0 : -1;
}

static int sc_release_all(pthread_t *t, int n)
{
    atomic_store(&sc_release, 1);
    for (int i = 0; i < n; i++) {
        if (pthread_join(t[i], NULL))
            return -1;
    }
    return 0;
}

/* Stress: live stacks of concurrent create and join are never shared. */
#define SC_STRESS_THREADS 4
#define SC_STRESS_LAPS 60
#define SC_LIVE_MAX 64
static pthread_mutex_t sc_live_mux = PTHREAD_MUTEX_INITIALIZER;
static uintptr_t sc_live[SC_LIVE_MAX];

static void sc_live_set(uintptr_t base, int on)
{
    pthread_mutex_lock(&sc_live_mux);
    for (int i = 0; i < SC_LIVE_MAX; i++) {
        if (on && sc_live[i] == base)
            atomic_store(&sc_bad, 1); /* two live threads, one stack */
    }
    for (int i = 0; i < SC_LIVE_MAX; i++) {
        if (on && !sc_live[i]) {
            sc_live[i] = base;
            break;
        }
        if (!on && sc_live[i] == base) {
            sc_live[i] = 0;
            break;
        }
    }
    pthread_mutex_unlock(&sc_live_mux);
}

static void *sc_leaf(void *arg)
{
    uintptr_t base = (uintptr_t) __tls()->__stackaddr;

    (void) arg;
    sc_live_set(base, 1);
    /* Touch the stack's first and last pages, as a real frame would. */
    ((volatile char *) base)[0] = 1;
    sched_yield();
    sc_live_set(base, 0);
    return NULL;
}

static void *sc_stress(void *arg)
{
    for (int i = 0; i < SC_STRESS_LAPS; i++) {
        pthread_t t;

        if (pthread_create(&t, NULL, sc_leaf, NULL) || pthread_join(t, NULL)) {
            *(int *) arg = 1;
            break;
        }
    }
    return NULL;
}

static atomic_int sc_detached_done;

static void *sc_detached(void *arg)
{
    (void) arg;
    atomic_fetch_add(&sc_detached_done, 1);
    return NULL;
}

int stack_cache_child(void)
{
    pthread_t t[SC_BURST];
    uintptr_t seq[20], round1[SC_BURST];
    int g0, g, same = 1;
    uint64_t total;

    g0 = sc_guards(NULL);
    if (g0 < 0)
        return SC_NO_MAPS;

    /* Reuse: a create+join loop runs every thread on one stack. */
    for (int i = 0; i < 20; i++) {
        if (pthread_create(&t[0], NULL, sc_note, &seq[i]) ||
            pthread_join(t[0], NULL))
            return SC_THREAD;
        if (seq[i] != seq[0])
            same = 0;
    }
    if (!same || sc_guards(NULL) != g0 + 1) {
        printf("stack-cache: sequential threads used %d stacks\n",
               sc_guards(NULL) - g0);
        return SC_REUSE;
    }

    /* Live threads each have a stack of their own, with a guard below it,
     * also the first, which came from the cache.
     */
    if (sc_start_held(t, SC_BURST, 0))
        return SC_THREAD;
    for (int i = 0; i < SC_BURST; i++) {
        for (int j = i + 1; j < SC_BURST; j++) {
            if (sc_base[i] == sc_base[j])
                return SC_LIVE;
        }
        round1[i] = sc_base[i];
    }
    g = sc_guards(NULL);
    if (atomic_load(&sc_bad) || g != g0 + SC_BURST) {
        printf("stack-cache: %d live stacks, guard refused %d\n", g - g0,
               !atomic_load(&sc_bad));
        return SC_GUARD;
    }
    if (sc_release_all(t, SC_BURST))
        return SC_THREAD;

    /* The bound: five exits keep two stacks and unmap the rest. */
    g = sc_guards(NULL);
    if (g != g0 + SC_MAX) {
        printf("stack-cache: %d stacks kept, want %d\n", g - g0, SC_MAX);
        return SC_BOUND;
    }

    /* The next burst takes the two kept stacks first, and maps the rest. */
    if (sc_start_held(t, SC_BURST, SC_BURST))
        return SC_THREAD;
    int reused = 0;

    for (int i = 0; i < SC_BURST; i++) {
        for (int j = 0; j < SC_BURST; j++) {
            if (sc_base[SC_BURST + i] == round1[j])
                reused++;
        }
        for (int j = i + 1; j < SC_BURST; j++) {
            if (sc_base[SC_BURST + i] == sc_base[SC_BURST + j])
                return SC_LIVE;
        }
    }
    g = sc_guards(NULL);
    if (atomic_load(&sc_bad) || reused < SC_MAX || g != g0 + SC_BURST) {
        printf("stack-cache: second burst reused %d, %d live stacks\n", reused,
               g - g0);
        return SC_DRAIN;
    }
    if (sc_release_all(t, SC_BURST))
        return SC_THREAD;

    /* Detached threads free their stacks the same way. */
    for (int i = 0; i < 30; i++) {
        pthread_attr_t a;

        pthread_attr_init(&a);
        pthread_attr_setdetachstate(&a, PTHREAD_CREATE_DETACHED);
        if (pthread_create(&t[0], &a, sc_detached, NULL))
            return SC_THREAD;
        pthread_attr_destroy(&a);
    }
    for (int i = 0; i < 20000 && atomic_load(&sc_detached_done) < 30; i++)
        sleep_ms(1);
    sleep_ms(20);

    /* Concurrent creates and joins in one process. */
    {
        pthread_t s[SC_STRESS_THREADS];
        int failed[SC_STRESS_THREADS] = {0};

        for (int i = 0; i < SC_STRESS_THREADS; i++) {
            if (pthread_create(&s[i], NULL, sc_stress, &failed[i]))
                return SC_THREAD;
        }
        for (int i = 0; i < SC_STRESS_THREADS; i++) {
            pthread_join(s[i], NULL);
            if (failed[i])
                return SC_STRESS;
        }
    }
    g = sc_guards(&total);
    if (atomic_load(&sc_bad) || g < g0 || g > g0 + SC_MAX) {
        printf("stack-cache: after the stress %d stacks kept, bad=%d\n", g - g0,
               atomic_load(&sc_bad));
        return SC_STRESS;
    }

    /* A mapping that fails for want of address space gives the kept stacks
     * back and succeeds; the limit is shown to hold by a mapping that fails.
     */
    if (g > g0) {
        struct rlimit old, lim;
        void *p, *q;

        if (getrlimit(RLIMIT_AS, &old))
            return SC_LIMIT;
        lim = old;
        lim.rlim_cur = total + 65536;
        if (setrlimit(RLIMIT_AS, &lim))
            return SC_LIMIT;
        p = mmap(NULL, 700 * 1024, PROT_READ | PROT_WRITE,
                 MAP_PRIVATE | MAP_ANON, -1, 0);
        int after = sc_guards(NULL);

        q = mmap(NULL, 4 << 20, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON,
                 -1, 0);
        (void) setrlimit(RLIMIT_AS, &old);
        if (p != MAP_FAILED)
            (void) munmap(p, 700 * 1024);
        if (q != MAP_FAILED)
            (void) munmap(q, 4 << 20);
        if (p == MAP_FAILED || after != g0 || q != MAP_FAILED) {
            printf("stack-cache: limit map %s, %d stacks kept after, "
                   "oversize map %s\n",
                   p == MAP_FAILED ? "failed" : "ok", after - g0,
                   q == MAP_FAILED ? "failed" : "ok");
            return SC_PURGE;
        }
    }

    /* A mapping the process makes over a kept stack, of the very shape the
     * stack had, is the process's and never a thread's.
     */
    {
        uintptr_t first = 0, next = 0;
        volatile uint64_t *mine;

        if (pthread_create(&t[0], NULL, sc_note, &first) ||
            pthread_join(t[0], NULL))
            return SC_THREAD;
        mine = mmap((void *) first, SC_STACK,
                    PROT_READ | PROT_WRITE,
                    MAP_FIXED | MAP_PRIVATE | MAP_ANON | MAP_STACK, -1, 0);
        if (mine == MAP_FAILED)
            return SC_REMAP;
        *mine = SC_MARK;
        if (pthread_create(&t[0], NULL, sc_note, &next) ||
            pthread_join(t[0], NULL))
            return SC_THREAD;
        int kept = *mine == SC_MARK;

        (void) munmap((void *) (first - __PAGESIZE),
                      __PAGESIZE + SC_STACK);
        if (next == first || !kept) {
            printf("stack-cache: a thread ran on the process's own mapping\n");
            return SC_REMAP;
        }
    }

    /* Leave the cache full, as a process that exits with stacks kept. */
    if (sc_start_held(t, SC_MAX, 0) || sc_release_all(t, SC_MAX))
        return SC_THREAD;
    return sc_guards(NULL) == g0 + SC_MAX ? 0 : SC_BOUND;
}

/* A child that exits holding the cache full. */
int stack_cache_exit_child(void)
{
    pthread_t t[SC_MAX + 1];

    if (sc_start_held(t, SC_MAX + 1, 0) || sc_release_all(t, SC_MAX + 1))
        return SC_THREAD;
    return 0;
}

/* Mark the lowest word of the stack, which no frame reaches, then hold it. */
static void *sc_hold_marked(void *arg)
{
    *(volatile uint64_t *) __tls()->__stackaddr = SC_MARK;
    return sc_hold(arg);
}

/* Whether the thread's stack bears the mark of one an earlier thread held. */
static void *sc_marked(void *arg)
{
    *(int *) arg = *(volatile uint64_t *) __tls()->__stackaddr == SC_MARK;
    return NULL;
}

/* The size each reclaim case asks for: less than the SC_MAX stacks a holder
 * keeps, more than the memory left once the fill has run.
 */
#define SC_WANT (768 * 1024)
/* Past the 16 TiB a shared-memory object can index (memobj_offset_check). */
#define SC_HUGE ((size_t) 1 << 45)

/* A child that keeps a full cache while memory runs out (sc_reclaim). Fd 3
 * carries the parent's steps, fd 4 the child's answers: R when SC_MAX threads
 * hold fresh stacks; K once they are joined and their stacks kept; for an S
 * (or an X), whether a shared anonymous mapping of SC_WANT (SC_HUGE) bytes the
 * child makes itself succeeds (1) or not (0), and the number of stacks it
 * keeps after; and for the last step, the number still kept and how a thread
 * made then fares: 1 on a new stack, 2 on one an earlier thread marked, 0 not
 * run.
 */
int stack_cache_hold_child(void)
{
    pthread_t t[SC_MAX];
    unsigned char out[2];
    char step;
    int marked = 1;
    int g0 = sc_guards(NULL), g;

    if (g0 < 0)
        return SC_NO_MAPS;
    atomic_store(&sc_release, 0);
    atomic_store(&sc_started, 0);
    for (int i = 0; i < SC_MAX; i++) {
        if (pthread_create(&t[i], NULL, sc_hold_marked, (void *) (intptr_t) i))
            return SC_THREAD;
    }
    for (int i = 0; i < 20000 && atomic_load(&sc_started) < SC_MAX; i++)
        sleep_ms(1);
    if (atomic_load(&sc_started) != SC_MAX || write(4, "R", 1) != 1)
        return SC_THREAD;
    if (read(3, &step, 1) != 1 || sc_release_all(t, SC_MAX) ||
        write(4, "K", 1) != 1)
        return SC_THREAD;
    if (read(3, &step, 1) != 1)
        return SC_THREAD;
    if (step == 'S' || step == 'X') {
        size_t len = step == 'S' ? SC_WANT : SC_HUGE;
        void *p = mmap(NULL, len, PROT_READ | PROT_WRITE,
                       MAP_SHARED | MAP_ANON, -1, 0);

        out[0] = p != MAP_FAILED;
        if (p != MAP_FAILED) {
            ((volatile char *) p)[0] = 1;
            (void) munmap(p, len);
        }
        g = sc_guards(NULL);
        out[1] = (unsigned char) (g < g0 ? 0xff : g - g0);
        if (write(4, out, 2) != 2 || read(3, &step, 1) != 1)
            return SC_THREAD;
    }
    g = sc_guards(NULL);
    out[0] = (unsigned char) (g < g0 ? 0xff : g - g0);
    out[1] = 0;
    if (pthread_create(&t[0], NULL, sc_marked, &marked) == 0 &&
        pthread_join(t[0], NULL) == 0)
        out[1] = marked ? 2 : 1;
    return write(4, out, 2) == 2 ? 0 : SC_THREAD;
}

/* A child that creates and joins threads from SC_STRESS_THREADS threads for
 * SC_CHURN_LAPS laps each while the parent keeps the memory nearly full
 * (sc_reclaim_churn), so that the reclaim runs between its stacks being kept
 * and taken. The workers are made first, and R on fd 4 says so; G on fd 3
 * starts them. A create refused for want of memory is tried again for the same
 * lap, so that every lap makes a thread; a worker refused for SC_CHURN_WAIT_MS
 * in all, longer than the parent keeps the memory full, fails the child, and so
 * does a stack handed to two live threads, or unmapped under one.
 */
#define SC_CHURN_LAPS 150
#define SC_CHURN_WAIT_MS 90000
#define SC_CHURN_ROOM (2U << 20)
static atomic_int sc_churn_made;

static atomic_int sc_churn_go;

static void *sc_churn(void *arg)
{
    int waited = 0;

    (void) arg;
    while (!atomic_load(&sc_churn_go))
        sleep_ms(1);
    for (int lap = 0; lap < SC_CHURN_LAPS;) {
        pthread_t t;
        int rc = pthread_create(&t, NULL, sc_leaf, NULL);

        if (rc == EAGAIN && waited < SC_CHURN_WAIT_MS) {
            sleep_ms(1);
            waited++;
            continue;
        }
        if (rc || pthread_join(t, NULL)) {
            atomic_store(&sc_bad, 1);
            break;
        }
        atomic_fetch_add(&sc_churn_made, 1);
        lap++;
    }
    return NULL;
}

int stack_cache_churn_child(void)
{
    pthread_t s[SC_STRESS_THREADS];
    char step;

    for (int i = 0; i < SC_STRESS_THREADS; i++) {
        if (pthread_create(&s[i], NULL, sc_churn, NULL))
            return SC_THREAD;
    }
    if (write(4, "R", 1) != 1 || read(3, &step, 1) != 1)
        return SC_THREAD;
    atomic_store(&sc_churn_go, 1);
    for (int i = 0; i < SC_STRESS_THREADS; i++) {
        if (pthread_join(s[i], NULL))
            atomic_store(&sc_bad, 1);
    }
    printf("stack-cache: churn child made %d threads\n",
           atomic_load(&sc_churn_made));
    if (atomic_load(&sc_bad) ||
        atomic_load(&sc_churn_made) != SC_STRESS_THREADS * SC_CHURN_LAPS)
        return SC_STRESS;
    return 0;
}

/* Whether this process may map without a limit, so that a fill ends where the
 * system's memory does: a limit's refusal gives back only the process's own
 * kept stacks.
 */
static bool sc_unlimited(void)
{
    struct rlimit as, data;

    return getrlimit(RLIMIT_AS, &as) == 0 && getrlimit(RLIMIT_DATA, &data) == 0 &&
           as.rlim_cur == RLIM_INFINITY && data.rlim_cur == RLIM_INFINITY;
}

/* Map anonymous chunks of size bytes until a mapping fails, into fill from *n.
 * Returns the errno of the mapping that failed. A process has 1 GiB of user
 * address space (CPU_USER_VADDR_END), so on a machine with more free memory
 * than that the fill ends with ENOMEM for want of addresses while memory is
 * left over, and nothing then needs another process's kept stacks:
 * sc_fill_probe() tells such a fill from one that ran out of memory.
 */
#define SC_FILL_MAX 8192
static void *sc_fill[SC_FILL_MAX];
static size_t sc_fill_size[SC_FILL_MAX];

static int sc_fill_up(size_t size, unsigned *n)
{
    while (*n < SC_FILL_MAX) {
        void *p = mmap(NULL, size, PROT_READ | PROT_WRITE,
                       MAP_PRIVATE | MAP_ANON, -1, 0);

        if (p == MAP_FAILED)
            return errno;
        sc_fill[*n] = p;
        sc_fill_size[(*n)++] = size;
    }
    return 0;
}

/* The fill of the first n chunks, in bytes. */
static size_t sc_filled(unsigned n)
{
    size_t bytes = 0;

    for (unsigned i = 0; i < n; i++)
        bytes += sc_fill_size[i];
    return bytes;
}

#define SC_SHM_NAME "/stack-cache-reclaim"

/* A new, empty shared-memory object, or -1. Its name is unlinked at once: only
 * the descriptor is used after, and an unlinked object stays usable while it is
 * open, so no cleanup has to unlink it while the fill holds the memory.
 */
static int sc_shm_new(void)
{
    int fd;

    (void) shm_unlink(SC_SHM_NAME);
    fd = shm_open(SC_SHM_NAME, O_RDWR | O_CREAT | O_EXCL, 0600);
    if (fd >= 0)
        (void) shm_unlink(SC_SHM_NAME);
    return fd;
}

/* Grow (F_ALLOCSP) or shrink (F_FREESP) the object fd to len bytes. */
static int sc_shm_size(int fd, int cmd, off_t len)
{
    flock_t space;

    memset(&space, 0, sizeof space);
    space.l_whence = SEEK_SET;
    space.l_start = cmd == F_FREESP ? len : 0;
    space.l_len = cmd == F_FREESP ? 0 : len;
    return fcntl(fd, cmd, &space);
}

/* How a fill of *n chunks that ended with ENOMEM ran out: of addresses
 * (SC_FILL_VA), of memory (SC_FILL_MEM), or not known (SC_FILL_UNKNOWN).
 * Growing the empty object fd by SC_WANT needs memory but no address in this
 * process, so it fails with ENOMEM once memory has run out, unless a reclaim
 * finds SC_WANT in kept stacks or memory was freed after the fill, such as by a
 * child that roottask unmaps late. So when the growth succeeds, fd is emptied
 * again and the fill goes on: a new chunk means memory was freed, and the probe
 * runs again, up to SC_PROBE_TRIES times; no new chunk, with a second growth of
 * SC_WANT still succeeding, means the fill is out of addresses, and a second
 * growth that fails with ENOMEM means the memory was taken again. It is unknown
 * when the tries run out, when a growth or the fill fails with another error,
 * which says nothing of memory, or when a shrink fails, since the object would
 * keep its backing and a growth within its size allocates nothing. Call it
 * before the child is told to keep its stacks, so that the reclaim cannot take
 * them. A fill whose addresses and memory run out within SC_WANT of each other
 * is not told apart: its case may run and fail, or skip.
 */
enum sc_fill_end { SC_FILL_MEM, SC_FILL_VA, SC_FILL_UNKNOWN };
#define SC_PROBE_TRIES 4
static enum sc_fill_end sc_fill_probe(int fd, unsigned *n)
{
    for (int i = 0; i < SC_PROBE_TRIES; i++) {
        unsigned before = *n;
        int err = sc_shm_size(fd, F_ALLOCSP, SC_WANT) == 0 ? 0 : errno;

        if (sc_shm_size(fd, F_FREESP, 0) != 0 || (err && err != ENOMEM))
            return SC_FILL_UNKNOWN;
        if (err)
            return SC_FILL_MEM;
        /* 0 is SC_FILL_MAX reached, which the caller takes as memory left. */
        err = sc_fill_up(64 * 1024, n);
        if (err != ENOMEM)
            return err ? SC_FILL_UNKNOWN : SC_FILL_MEM;
        if (*n == before) {
            err = sc_shm_size(fd, F_ALLOCSP, SC_WANT) == 0 ? 0 : errno;
            if (sc_shm_size(fd, F_FREESP, 0) != 0 || (err && err != ENOMEM))
                return SC_FILL_UNKNOWN;
            return err ? SC_FILL_MEM : SC_FILL_VA;
        }
    }
    return SC_FILL_UNKNOWN;
}

/* How long a child has for each answer: one that hangs fails its case instead
 * of holding up the suite.
 */
#define SC_ANSWER_MS 30000

/* A child run with steps on fd 3 (go) and answers on fd 4 (back), through
 * sc_child_start and sc_child_end.
 */
struct sc_child {
    int go;     /* write end of the steps */
    int back;   /* read end of the answers */
    pid_t pid;  /* -1 when not running */
    bool hung;  /* an answer did not come in time */
};

/* Read an answer of n bytes, noting a child that gave none in time. */
static bool sc_answer(struct sc_child *c, void *buf, size_t n)
{
    if (test_read_full(c->back, buf, n, SC_ANSWER_MS))
        return true;
    c->hung = true;
    return false;
}

/* Spawn syscall_testing flag and wait for its R. Returns whether it came. */
static bool sc_child_start(struct sc_child *c, const char *flag)
{
    char *argv[] = {"syscall_testing", (char *) flag, NULL};
    posix_spawn_file_actions_t fa;
    int go[2], back[2];
    char r = 0;

    c->go = c->back = -1;
    c->pid = -1;
    c->hung = false;
    if (pipe(go) != 0)
        return false;
    if (pipe(back) != 0) {
        (void) close(go[0]);
        (void) close(go[1]);
        return false;
    }
    /* The child must not hold this side's ends: with go[1] open in it, closing
     * c->go would not end a child waiting for its next step.
     */
    if (posix_spawn_file_actions_init(&fa) == 0) {
        if (posix_spawn_file_actions_addclose(&fa, go[1]) != 0 ||
            posix_spawn_file_actions_addclose(&fa, back[0]) != 0 ||
            posix_spawn_file_actions_adddup2(&fa, go[0], 3) != 0 ||
            posix_spawn_file_actions_adddup2(&fa, back[1], 4) != 0 ||
            posix_spawn(&c->pid, "/bin/syscall_testing", &fa, NULL, argv,
                        NULL))
            c->pid = -1;
        (void) posix_spawn_file_actions_destroy(&fa);
    }
    (void) close(go[0]);
    (void) close(back[1]);
    c->go = go[1];
    c->back = back[0];
    if (c->pid == -1)
        return false;
    return sc_answer(c, &r, 1) && r == 'R';
}

/* Send step s and read its answer of n bytes. */
static bool sc_ask(struct sc_child *c, char s, void *buf, size_t n)
{
    return write(c->go, &s, 1) == 1 && sc_answer(c, buf, n);
}

/* Close the pipes and reap the child: at once with SIGKILL if it hung, else
 * after up to a minute. Returns its wait status, -1 if it was never run.
 */
static int sc_child_end(struct sc_child *c)
{
    int status = -1;

    if (c->go >= 0)
        (void) close(c->go);
    if (c->pid != -1) {
        if (c->hung || !test_waitpid_ms(c->pid, &status, 60000))
            (void) test_kill_reap_ms(c->pid, &status, 5000);
    }
    if (c->back >= 0)
        (void) close(c->back);
    return status;
}

/* How sc_reclaim asks for the memory only the holder's kept stacks can give. */
enum sc_need {
    SC_NEED_MAP,    /* this process maps it */
    SC_NEED_SHM,    /* this process grows a shared-memory object by it */
    SC_NEED_OWN,    /* the holder makes a shared anonymous mapping of it */
};

/* Process A keeps SC_MAX stacks; then, with all the memory there is mapped by
 * this process, B, something asks for more than anything but A's stacks can
 * give: a mapping or the growth of a shared-memory object by B, or a shared
 * anonymous mapping by A itself, whose backing is made under A's own
 * address-space lock. It must take A's stacks back and succeed, and A must
 * find none kept after, and make a thread on a new stack.
 *
 * The fill runs while A's threads still hold their stacks, so it cannot take
 * them; they are kept only once the system has no memory left.
 */
static void sc_reclaim(enum sc_need need)
{
    static const char *const names[] = {
        [SC_NEED_MAP] = "stack cache of another process taken back on ENOMEM",
        [SC_NEED_SHM] = "stack cache of another process taken back for shm",
        [SC_NEED_OWN] = "stack cache of the mapper taken back for its shared map",
    };
    const char *name = names[need];
    struct sc_child a;
    int status, err1 = 0, err2 = 0, err = 0, fd = -1;
    size_t filled = 0;
    long left = -1;
    enum sc_fill_end fill = SC_FILL_MEM;
    unsigned n = 0;
    unsigned char got[2] = {0xfe, 0}, own[2] = {0, 0};
    char c = 0;
    void *p = MAP_FAILED;
    bool ok = false;

    if (!sc_unlimited()) {
        test_skip(name, "RLIMIT_AS or RLIMIT_DATA is set");
        return;
    }
    /* Every case probes with the object. Without it the shm case cannot run,
     * and the others could not tell a fill out of addresses from one out of
     * memory: on a large machine they would fail, or the churn case pass,
     * without any reclaim.
     */
    fd = sc_shm_new();
    if (fd < 0) {
        if (need == SC_NEED_SHM)
            test_fail(name, "shm_open failed");
        else
            test_skip(name, "no shared-memory object to probe the fill with");
        return;
    }
    if (!sc_child_start(&a, "--stack-cache-hold-child")) {
        test_fail(name, "holder child did not start its threads");
        goto out;
    }

    err1 = sc_fill_up(1 << 20, &n);
    err2 = sc_fill_up(64 * 1024, &n);
    if (err2 == ENOMEM)
        fill = sc_fill_probe(fd, &n);
    /* The probe's refill can reach SC_FILL_MAX: memory never ran out. */
    if (n == SC_FILL_MAX)
        err2 = 0;
    filled = sc_filled(n);
    left = kstats_value("pa.free_bytes");
    if (!sc_ask(&a, 'J', &c, 1) || c != 'K') {
        test_fail(name, "holder child did not keep its stacks");
        goto out;
    }
    errno = 0;
    if (need == SC_NEED_OWN) {
        ok = sc_ask(&a, 'S', own, 2) && own[0] == 1;
    } else if (need == SC_NEED_SHM) {
        ok = sc_shm_size(fd, F_ALLOCSP, SC_WANT) == 0;
    } else {
        p = mmap(NULL, SC_WANT, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON,
                 -1, 0);
        ok = p != MAP_FAILED;
    }
    err = need == SC_NEED_OWN ? 0 : errno;
    if (p != MAP_FAILED)
        (void) munmap(p, SC_WANT);
    if (fd >= 0)
        (void) sc_shm_size(fd, F_FREESP, 0);
    for (unsigned i = 0; i < n; i++)
        (void) munmap(sc_fill[i], sc_fill_size[i]);
    printf("stack-cache: filled %u chunks, %zu MiB (%d, %d), %ld bytes "
           "free; %u KiB %s %s (%d)\n",
           n, filled >> 20, err1, err2, left, SC_WANT / 1024,
           need == SC_NEED_OWN ? "holder's shared map"
                               : need == SC_NEED_SHM ? "shm growth" : "map",
           ok ? "ok" : "failed", err);
    n = 0;
    if (a.hung || !sc_ask(&a, 'C', got, 2)) {
        test_fail(name, "holder child gave no answer");
        goto out;
    }
    printf("stack-cache: holder keeps %d stacks after, new thread %d\n",
           got[0], got[1]);
    /* Holds with or without a reclaim, so it runs before the skips. */
    check(got[1] == 1 || (got[0] > 0 && got[1] == 2),
          "stack cache holder runs threads after the reclaim",
          got[1] == 2 ? "it ran on a kept stack" : "thread failed");
    if (err2 != ENOMEM) {
        /* More memory than SC_FILL_MAX chunks. */
        test_skip(name, "the fill did not run out of memory");
        goto out;
    }
    if (fill == SC_FILL_VA) {
        test_skip(name, "the fill reached the end of the address space");
        goto out;
    }
    if (fill == SC_FILL_UNKNOWN) {
        test_skip(name, "the probe could not tell how the fill ended");
        goto out;
    }
    check(ok, name, "the allocation failed while A kept its stacks");
    check(got[0] == 0, "stack cache of the holder emptied by the reclaim",
          "the holder still keeps stacks");
out:
    for (unsigned i = 0; i < n; i++)
        (void) munmap(sc_fill[i], sc_fill_size[i]);
    status = sc_child_end(&a);
    if (a.pid != -1)
        check(WIFEXITED(status) && WEXITSTATUS(status) == 0,
              "stack cache holder child exits cleanly", "holder child failed");
    if (fd >= 0)
        (void) close(fd);
}

/* A shared anonymous mapping no object can back fails for its size alone, and
 * must leave the mapper's kept stacks where they are.
 */
static void sc_oversized(void)
{
    const char *name = "stack cache kept past an oversized shared map";
    struct sc_child a;
    unsigned char got[2] = {1, 0xfe}, end[2];
    int status;
    char c = 0;

    if (!sc_child_start(&a, "--stack-cache-hold-child") ||
        !sc_ask(&a, 'J', &c, 1) || c != 'K' || !sc_ask(&a, 'X', got, 2) ||
        !sc_ask(&a, 'C', end, 2)) {
        test_fail(name, "holder child gave no answer");
    } else {
        printf("stack-cache: %zu GiB shared map %s; holder keeps %d\n",
               SC_HUGE >> 30, got[0] ? "made" : "refused", got[1]);
        check(got[0] == 0 && got[1] == SC_MAX, name,
              got[0] ? "the mapping was made" : "the refusal took its stacks");
    }
    status = sc_child_end(&a);
    if (a.pid != -1)
        check(WIFEXITED(status) && WEXITSTATUS(status) == 0,
              "stack cache holder child exits cleanly", "holder child failed");
}

/* A child whose steps are closed before it is sent one must see the end and
 * exit at once, with SC_THREAD from its first read, not wait for sc_child_end
 * to kill it. The extra fd moves the pipes up, as an open shm fd does in
 * sc_reclaim, so that no dup2 of the spawn lands on this side's ends by chance.
 */
static void sc_child_eof(void)
{
    const char *name = "stack cache child ends when its steps close";
    struct sc_child a;
    int status = -1, extra = dup(0);
    bool ended = false;

    if (sc_child_start(&a, "--stack-cache-hold-child")) {
        (void) close(a.go);
        a.go = -1;
        ended = test_waitpid_ms(a.pid, &status, 10000);
        if (ended)
            a.pid = -1;
    }
    (void) sc_child_end(&a);
    if (extra >= 0)
        (void) close(extra);
    check(ended && WIFEXITED(status) && WEXITSTATUS(status) == SC_THREAD, name,
          ended ? "the child did not end at its first read"
                : "the child still waited for a step");
}

/* The reclaim against a process that keeps and takes stacks meanwhile: with
 * the memory full, map and unmap a region again and again, each map taking
 * back whatever the child has just kept, until the child is done.
 */
static void sc_reclaim_churn(void)
{
    const char *name = "stack cache reclaim beside creates and joins";
    struct sc_child a;
    int status = -1, maps = 0, tries = 0, fd;
    size_t filled;
    long left;
    unsigned n = 0;
    bool reaped = false, full;
    enum sc_fill_end fill = SC_FILL_MEM;

    if (!sc_unlimited()) {
        test_skip(name, "RLIMIT_AS or RLIMIT_DATA is set");
        return;
    }
    /* As in sc_reclaim, the fill cannot be told apart without the object. */
    fd = sc_shm_new();
    if (fd < 0) {
        test_skip(name, "no shared-memory object to probe the fill with");
        return;
    }
    if (!sc_child_start(&a, "--stack-cache-churn-child")) {
        (void) sc_child_end(&a);
        (void) close(fd);
        test_fail(name, "churn child did not start its workers");
        return;
    }
    (void) sc_fill_up(1 << 20, &n);
    full = sc_fill_up(64 * 1024, &n) == ENOMEM;
    /* Before G, while the child's workers still hold their stacks. */
    if (full)
        fill = sc_fill_probe(fd, &n);
    full = full && n < SC_FILL_MAX;
    (void) close(fd);
    filled = sc_filled(n);
    left = kstats_value("pa.free_bytes");
    /* Room for a few stacks, so that the child's creates and these maps
     * contend for it and the maps find the child's kept stacks to take.
     */
    for (unsigned freed = 0; n > 0 && freed < SC_CHURN_ROOM;) {
        freed += (unsigned) sc_fill_size[--n];
        (void) munmap(sc_fill[n], sc_fill_size[n]);
    }
    if (write(a.go, "G", 1) == 1) {
        uint64_t end = test_mono_ns() + 60ULL * 1000000000ULL;

        while (!reaped && test_mono_ns() < end) {
            void *p = mmap(NULL, SC_WANT, PROT_READ | PROT_WRITE,
                           MAP_PRIVATE | MAP_ANON, -1, 0);

            tries++;
            if (p != MAP_FAILED) {
                maps++;
                ((volatile char *) p)[0] = 1;
                (void) munmap(p, SC_WANT);
            }
            sleep_ms(2);
            reaped = waitpid(a.pid, &status, WNOHANG) == a.pid;
        }
    }
    for (unsigned i = 0; i < n; i++)
        (void) munmap(sc_fill[i], sc_fill_size[i]);
    if (reaped) {
        a.pid = -1;
        (void) sc_child_end(&a);
    } else {
        status = sc_child_end(&a);
    }
    printf("stack-cache: churn after a fill of %zu MiB, %ld bytes free, %u "
           "chunks held: %d of %d maps ok\n",
           filled >> 20, left, n, maps, tries);
    if ((!full || fill != SC_FILL_MEM) && WIFEXITED(status) &&
        WEXITSTATUS(status) == 0) {
        /* Memory never ran out, the fill ran out of addresses instead, or the
         * probe could not tell, so no map may have needed the child's stacks.
         */
        if (!full)
            test_skip(name, "the fill did not run out of memory");
        else if (fill == SC_FILL_VA)
            test_skip(name, "the fill reached the end of the address space");
        else
            test_skip(name, "the probe could not tell how the fill ended");
        return;
    }
    check(WIFEXITED(status) && WEXITSTATUS(status) == 0, name,
          "the churn child failed or crashed");
}

/* pa.free_bytes once it is back within bound of base, or as it is at the end of
 * ms. waitpid reaps a child once its exit status is published, which is before
 * roottask has unmapped its address space, so the last child's memory may still
 * be held when the wait returns.
 */
static long sc_free_settled(long base, long bound, unsigned ms)
{
    uint64_t end = test_mono_ns() + (uint64_t) ms * 1000000ULL;
    long now = kstats_value("pa.free_bytes");

    while (now > 0 && base - now >= bound && test_mono_ns() < end) {
        sleep_ms(20);
        now = kstats_value("pa.free_bytes");
    }
    return now;
}

static int sc_run(const char *flag)
{
    char *argv[] = {"syscall_testing", (char *) flag, NULL};
    int status = -1;
    pid_t pid;

    if (posix_spawn(&pid, "/bin/syscall_testing", NULL, NULL, argv, NULL))
        return -1;
    if (!test_waitpid_ms(pid, &status, 60000)) {
        (void) test_kill_reap_ms(pid, &status, 5000);
        return -1;
    }
    return WIFEXITED(status) ? WEXITSTATUS(status) : -2;
}

void test_stack_cache(void)
{
    enum { CHILDREN = 8 };
    long free0, free1;
    int rc, bad = 0;

    rc = sc_run("--stack-cache-child");
    {
        char detail[48];

        snprintf(detail, sizeof detail, "child status %d (see sc codes)", rc);
        check(rc == 0, "stack cache reuse, bound, guard, stress and limit",
              detail);
    }

    /* The two stacks a child leaves kept go with its address space: eight
     * children would hold eight megabytes if they did not. A child is reaped
     * before roottask has unmapped it, so the check gives the last ones up to
     * five seconds to give their memory back; other servers take memory
     * meanwhile, so the bound is half that.
     */
    (void) sc_run("--stack-cache-exit-child");
    (void) sc_run("--stack-cache-exit-child");
    free0 = kstats_value("pa.free_bytes");
    for (int i = 0; i < CHILDREN; i++)
        bad += sc_run("--stack-cache-exit-child") != 0;
    free1 = sc_free_settled(free0, 4 * 1024 * 1024, 5000);
    printf("stack-cache: pa.free_bytes %ld -> %ld over %d children\n", free0,
           free1, CHILDREN);
    check(bad == 0, "stack cache exit children run", "a child failed");
    check(free0 > 0 && free1 > 0 && free0 - free1 < 4 * 1024 * 1024,
          "stack cache freed with its process",
          "memory kept by exited processes");

    /* Each takes all the memory there is, which a soak's census would report
     * as lost.
     */
    for (enum sc_need need = SC_NEED_MAP; need <= SC_NEED_OWN; need++) {
        soak_census_hold();
        sc_reclaim(need);
        soak_census_release();
    }
    sc_oversized();
    sc_child_eof();
    soak_census_hold();
    sc_reclaim_churn();
    soak_census_release();
}
