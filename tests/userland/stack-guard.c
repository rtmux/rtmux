/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * stack-guard.c — stack-overflow children for the fault-recovery gate.
 *
 * Each child finds the guard region below the stack it runs on (the main
 * thread's, or a worker's created with the default attributes), proves the
 * guard is not mapped, prints it, and then recurses until it overflows. The
 * parent requires SIGSEGV; scripts/qemu-regress.sh requires the kernel's fault
 * report to name an address inside the printed guard, so the overflow is a
 * clean fault on the guard and not a write into the mapping below it.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <devctl.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <sys/mman.h>
#include <sys/procfs.h>
#include <sys/rtmux-core.h>

#include "test.h"

/* Exit codes for a child that could not reach the overflow. */
enum {
    GUARD_NO_MAPS = 60,   /* DEVCTL_PROC_MAPINFO failed */
    GUARD_NO_STACK = 61,  /* no mapping holds the stack pointer */
    GUARD_NOT_FOUND = 62, /* the stack has no guard below it */
    GUARD_MAPPED = 63,    /* the guard translates to a physical page */
    GUARD_THREAD = 64,    /* the worker could not be created */
    GUARD_RETURNED = 65,  /* the recursion ended without a fault */
    GUARD_ALIAS = 66,     /* a non-canonical alias of a stack page translates */
    GUARD_JOIN = 67,      /* a join of a worker failed */
};

#define GUARD_MAX_MAPS 256

static procfs_mapinfo guard_maps[GUARD_MAX_MAPS];

/* Never reached: it only gives the recursion an exit the compiler can see. */
static volatile unsigned overflow_limit = ~0U;
static volatile uintptr_t overflow_sink;

static int is_guard(const procfs_mapinfo *m)
{
    return (m->flags & MAP_STACK) &&
           !(m->flags & (PROT_READ | PROT_WRITE | PROT_EXEC));
}

/* Find the guard below the stack that holds sp: walk down through the stack's
 * own entries (a lazily populated stack reports more than one) to the first
 * entry without access rights. 0, or a GUARD_* code.
 */
static int stack_guard_find(uintptr_t sp, uintptr_t *lo, uintptr_t *hi)
{
    char path[32];
    int fd, rc, n = 0, cur = -1;

    (void) snprintf(path, sizeof path, "/proc/%d", (int) getpid());
    fd = open(path, O_RDONLY);
    if (fd < 0)
        return GUARD_NO_MAPS;
    rc = devctl(fd, DEVCTL_PROC_MAPINFO, guard_maps, sizeof guard_maps, &n);
    (void) close(fd);
    if (rc != EOK || n <= 0)
        return GUARD_NO_MAPS;
    if (n > GUARD_MAX_MAPS)
        n = GUARD_MAX_MAPS;

    for (int i = 0; i < n; i++) {
        if (sp >= guard_maps[i].vaddr && sp - guard_maps[i].vaddr < guard_maps[i].size)
            cur = i;
    }
    if (cur < 0 || !(guard_maps[cur].flags & MAP_STACK))
        return GUARD_NO_STACK;

    for (;;) {
        int below = -1;

        for (int i = 0; i < n; i++) {
            if (guard_maps[i].vaddr + guard_maps[i].size == guard_maps[cur].vaddr)
                below = i;
        }
        /* An empty entry would be its own neighbour: stop rather than loop. */
        if (below < 0 || guard_maps[below].size == 0 || !(guard_maps[below].flags & MAP_STACK))
            return GUARD_NOT_FOUND;
        if (is_guard(&guard_maps[below])) {
            *lo = (uintptr_t) guard_maps[below].vaddr;
            *hi = (uintptr_t) (guard_maps[below].vaddr + guard_maps[below].size);
            return 0;
        }
        cur = below;
    }
}

/* The bytes of the calling thread's stack mapping, above its guard, or 0. */
size_t stack_mapped_size(void)
{
    uintptr_t lo, hi, end;
    int more = 1;

    if (stack_guard_find((uintptr_t) __builtin_frame_address(0), &lo, &hi) != 0)
        return 0;
    for (end = hi; more;) {
        more = 0;
        for (int i = 0; i < GUARD_MAX_MAPS && guard_maps[i].size != 0; i++) {
            if (guard_maps[i].vaddr == end && (guard_maps[i].flags & MAP_STACK)) {
                end += (uintptr_t) guard_maps[i].size;
                more = 1;
            }
        }
    }
    return end - hi;
}

/* Each frame stores at both ends of a buffer smaller than a page, so the
 * descent touches every page and the first store past the stack lands in the
 * guard.
 */
static __attribute__((noinline)) unsigned overflow_recurse(unsigned depth)
{
    volatile unsigned char frame[512];

    frame[0] = (unsigned char) depth;
    frame[sizeof frame - 1] = (unsigned char) depth;
    overflow_sink = (uintptr_t) frame;
    if (depth == overflow_limit)
        return 0;
    return overflow_recurse(depth + 1) + frame[0];
}

/* The translation of the page at va is refused with EACCES: no page maps it
 * (any other error means no translation was attempted).
 */
static int refused(uintptr_t va, const char *kind, const char *what)
{
    off_t pa = 0;
    size_t run;

    errno = 0;
    if (mem_offset((void *) va, NOFD, __PAGESIZE, &pa, &run) == -1 && errno == EACCES)
        return 1;
    printf("stack-guard kind=%s %s %016lx not refused: errno=%d pa=%016lx\n", kind, what,
           (unsigned long) va, errno, (unsigned long) pa);
    return 0;
}

/* Find, check and print the guard, then overflow. Returns only on failure. */
static int stack_guard_overflow(const char *kind, int quiet)
{
    uintptr_t lo = 0, hi = 0;
    uintptr_t sp = (uintptr_t) __builtin_frame_address(0);
    int rc = stack_guard_find(sp, &lo, &hi);

    if (rc != 0)
        return rc;
    for (uintptr_t page = lo; page < hi; page += __PAGESIZE) {
        if (!refused(page, kind, "guard page"))
            return GUARD_MAPPED;
    }
    /* A non-canonical alias (bit 39 set) of the page this frame is on must not
     * translate to that page.
     */
    if (!refused((sp & ~(uintptr_t) (__PAGESIZE - 1)) | (uintptr_t) 1 << 39, kind, "alias"))
        return GUARD_ALIAS;
    if (!quiet) {
        printf("stack-guard kind=%s pid=%d lo=%016lx hi=%016lx\n", kind, (int) getpid(),
               (unsigned long) lo, (unsigned long) hi);
        (void) fflush(stdout);
    }
    (void) overflow_recurse(0);
    return GUARD_RETURNED;
}

/* A worker that overflows its stack; arg non-NULL leaves out the guard line. */
void *stack_guard_worker(void *arg)
{
    return (void *) (intptr_t) stack_guard_overflow("worker", arg != NULL);
}

static void *worker_prime(void *arg)
{
    return arg;
}

/* Join worker tid and return what it returned, or GUARD_JOIN, saying why. A
 * worker that overflows never returns: its fault ends the process, this thread
 * with it.
 */
static int stack_guard_join(pthread_t tid, const char *what)
{
    void *ret = NULL;
    int rc = pthread_join(tid, &ret);

    if (rc != EOK) {
        printf("stack-guard kind=worker pid=%d join of the %s worker failed: %s\n",
               (int) getpid(), what, strerror(rc));
        return GUARD_JOIN;
    }
    if (ret != NULL)
        printf("stack-guard kind=worker pid=%d the %s worker returned %d\n", (int) getpid(),
               what, (int) (intptr_t) ret);
    return (int) (intptr_t) ret;
}

/* quiet: leave out the guard line, for a storm that runs the child many times. */
int stack_guard_child(int worker, int quiet)
{
    pthread_t tid;
    int rc;

    if (!worker)
        return stack_guard_overflow("main", quiet);
    /* A worker that exits first leaves its default stack to be reused (see
     * stack-cache.c): the overflowing worker runs on that kept stack, whose
     * guard must fault as a fresh stack's does.
     */
    if (pthread_create(&tid, NULL, worker_prime, NULL) != EOK)
        return GUARD_THREAD;
    rc = stack_guard_join(tid, "priming");
    if (rc != 0)
        return rc;

    /* Default attributes: the guard is the one pthread_attr_init sets. */
    if (pthread_create(&tid, NULL, stack_guard_worker, quiet ? &tid : NULL) != EOK)
        return GUARD_THREAD;
    return stack_guard_join(tid, "overflowing");
}
