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
 * parent checks that the stacks a child leaves cached are freed with it.
 */

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <spawn.h>
#include <stdatomic.h>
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
}
