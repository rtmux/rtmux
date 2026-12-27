/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * Debug-only userspace lock-rank (lockdep-style) checker.
 *
 * Each thread keeps a stack of the mutexes it currently holds (in a per-process
 * table indexed by tid, malloc'd lazily). On every acquire we record a directed
 * "held-before" edge between LOCK ADDRESSES in a global graph: for each
 * already-held lock A, edge A -> new-lock. If the reverse edge (new-lock -> A)
 * is already present, some thread once took them in the opposite order (a
 * classic AB/BA deadlock cycle), so we report and abort.
 *
 * The lock address is the class key; a static server mutex is one stable
 * instance, so this never false-positives, it only under-classes distinct heap
 * per-object locks (acceptable MVP tradeoff). The acquire-site PC is carried
 * only as diagnostic data, printed alongside the addresses so addr2line can
 * resolve each acquire to a file:line.
 *
 * The whole translation unit is compiled away when CONFIG_ULOCK_DEBUG is unset,
 * so the Makefile can list it unconditionally.
 */

#ifdef CONFIG_ULOCK_DEBUG

#include <stdlib.h>
#include <unistd.h>
#include <pthread.h>
#include <stddef.h>
#include <stdint.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <string.h>
#include "cpucfg.h"
#include <sys/untracked-lock.h>
#include "pi-lock.h"

/* malloc and the checker's own lock use __libc_untracked_lock
 * (sys/untracked-lock.h), which does not come back into this hook, so the
 * checker may allocate under its lock. stdio and pthread_setspecific are
 * off-limits (they take tracked mutexes).
 */

#define ULOCK_HELD_MAX 16
#define ULOCK_EDGE_SLOTS 4096
#define ULOCK_THREAD_SLOTS 4096

/* Per-thread held-lock stack, keyed by LIBC_TLS()->__pid and __tid.
 *
 * The held stack is NOT kept in the TCB: __reserved2[0] is the kernel's cpupage
 * pointer, and the one spare slot __reserved2[1] is unusable here because a new
 * thread's TCB is byte-copied from its parent (kernel/ext/process.c): a child
 * would inherit and then corrupt the parent's stack pointer, and a fresh
 * process's slot is not zero-initialized. Instead an open-addressed table holds
 * one lazily-malloc'd stack per thread.
 *
 * The key is the pid as well as the tid: roottask runs each spawn's loader as
 * thread 1 of the new process, on roottask's own memory, so threads of several
 * processes share these tables. An entry is free again once its thread holds
 * nothing (its last release) or exits (pthread_exit or _exit, which a thread
 * can reach holding locks that no one holds after it), and the next thread
 * hashed there reuses it and its stack; a thread that ends otherwise holding
 * locks keeps its entry. So the table holds the threads holding locks, and the
 * stacks allocated stay bounded by how many do at once. A thread that finds the
 * table full is left untracked with a one-shot diagnostic. Every table and
 * stack access happens under ulock_lock.
 */
struct ulock_held {
    int pid, tid; /* pid ULOCK_FREE: an exited thread's, for reuse */
    unsigned depth;
    struct {
        const void *lock;
        const void *pc;
    } slots[ULOCK_HELD_MAX];
};

#define ULOCK_FREE (-1)

static struct ulock_held *ulock_threads[ULOCK_THREAD_SLOTS];
static int ulock_table_overflow; /* one-shot "thread untracked" guard */
static int ulock_depth_overflow; /* one-shot "held stack full" guard */

/* Set once a cycle is reported: abort() takes locks itself (the signal state),
 * which must not reach the checker again.
 */
static _Atomic int ulock_off;

/* Global directed edge set: open-addressed hash of (from_lock, to_lock) address
 * pairs, guarded by ulock_lock below.
 */
struct ulock_edge {
    const void *from;
    const void *to;
};

static struct ulock_edge ulock_edges[ULOCK_EDGE_SLOTS];
static int ulock_edges_full;    /* set once the edge table overflows */
static int ulock_edges_diagged; /* one-shot edge-table-full diagnostic guard */

/* A priority-inheritance mutex, not a spinlock: its holder can block (in
 * malloc) or be preempted, and spinners on every hart would never let it run.
 * Statically initialized, so taking it needs no pthread_once, which would come
 * back through pthread_mutex_lock into this hook.
 */
static pthread_mutex_t ulock_lock = LIBC_PI_MUTEX_INITIALIZER;

/* Take ulock_lock to run a hook: false (nothing taken) when the checker is off,
 * or the calling thread holds it already: a signal that lands inside the
 * checker runs on the same thread, and its handler (or the default action's
 * exit, which takes the signal state's mutex) comes back into a hook. That
 * nested call does nothing, losing at most one edge or one held-stack update;
 * the lock is not recursive. The owner word reads as the caller's only while
 * the caller holds it. The off flag is read again under the lock: a hook that
 * waited for it while a cycle was being reported must not run.
 */
static bool ulock_enter(void)
{
    if (atomic_load_explicit(&ulock_off, memory_order_relaxed) ||
        (__atomic_load_n(&ulock_lock.owner, __ATOMIC_RELAXED) &
         ~RTMUX_SYNC_WAITING) == LIBC_TLS()->__owner)
        return false;
    __libc_untracked_lock(&ulock_lock);
    if (atomic_load_explicit(&ulock_off, memory_order_relaxed)) {
        __libc_untracked_unlock(&ulock_lock);
        return false;
    }
    return true;
}

/* hand-rolled, lock-free formatting (stdio takes locks) */

static size_t ulock_puts(char *buf, size_t pos, const char *s)
{
    while (*s)
        buf[pos++] = *s++;
    return pos;
}

static size_t ulock_puthex(char *buf, size_t pos, uintptr_t val)
{
    static const char hex[] = "0123456789abcdef";
    char tmp[2 * sizeof(uintptr_t)];
    unsigned n = 0;

    buf[pos++] = '0';
    buf[pos++] = 'x';
    do {
        tmp[n++] = hex[val & 0xf];
        val >>= 4;
    } while (val != 0);
    while (n != 0)
        buf[pos++] = tmp[--n];
    return pos;
}

static size_t ulock_putint(char *buf, size_t pos, int val)
{
    char tmp[3 * sizeof(int)];
    unsigned n = 0;
    unsigned u;

    if (val < 0) {
        buf[pos++] = '-';
        u = (unsigned) -(val + 1) + 1u;
    } else {
        u = (unsigned) val;
    }
    do {
        tmp[n++] = (char) ('0' + (u % 10u));
        u /= 10u;
    } while (u != 0);
    while (n != 0)
        buf[pos++] = tmp[--n];
    return pos;
}

/* Where the checker's lines go: stderr. A server that serves its own stderr
 * (roottask) overrides it, since the reporting thread may hold the locks the
 * write's handler needs.
 */
__attribute__((weak)) void __ulock_debug_write(const char *buf, size_t len)
{
    (void) write(2, buf, len);
}

/* One write call; buffer is comfortably larger than the worst-case line. */
static void ulock_report_cycle(const void *lock_a,
                               const void *pc_a,
                               const void *lock_b,
                               const void *pc_b)
{
    char buf[256];
    size_t pos = 0;

    pos = ulock_puts(buf, pos, "ulock-rank: cycle pid=");
    pos = ulock_putint(buf, pos, LIBC_TLS()->__pid);
    pos = ulock_puts(buf, pos, " tid=");
    pos = ulock_putint(buf, pos, LIBC_TLS()->__tid);
    pos = ulock_puts(buf, pos, " lockA=");
    pos = ulock_puthex(buf, pos, (uintptr_t) lock_a);
    pos = ulock_puts(buf, pos, " pcA=");
    pos = ulock_puthex(buf, pos, (uintptr_t) pc_a);
    pos = ulock_puts(buf, pos, " lockB=");
    pos = ulock_puthex(buf, pos, (uintptr_t) lock_b);
    pos = ulock_puts(buf, pos, " pcB=");
    pos = ulock_puthex(buf, pos, (uintptr_t) pc_b);
    pos = ulock_puts(buf, pos, " (addr2line -e <server> the pcs)\n");
    __ulock_debug_write(buf, pos);
}

/* The thread's held locks, oldest first, one line each: which acquire left a
 * lock on the stack is what a cycle or a full stack needs explained.
 */
static void ulock_report_held(const struct ulock_held *h)
{
    for (unsigned i = 0; i < h->depth; i++) {
        char buf[96];
        size_t pos = ulock_puts(buf, 0, "ulock-rank:   held ");

        pos = ulock_puthex(buf, pos, (uintptr_t) h->slots[i].lock);
        pos = ulock_puts(buf, pos, " pc=");
        pos = ulock_puthex(buf, pos, (uintptr_t) h->slots[i].pc);
        buf[pos++] = '\n';
        __ulock_debug_write(buf, pos);
    }
}

static void ulock_diag(const char *s)
{
    __ulock_debug_write(s, strlen(s));
}

/* edge graph */

/* Mix the two pointers into a slot index; addresses are pointer-aligned, so
 * shift off the dead low bits before mixing.
 */
static size_t ulock_edge_slot(const void *from, const void *to)
{
    uintptr_t h = ((uintptr_t) from >> 3) * 0x9e3779b1u;
    h ^= ((uintptr_t) to >> 3) * 0x85ebca77u;
    return (size_t) (h & (ULOCK_EDGE_SLOTS - 1));
}

static int ulock_edge_present(const void *from, const void *to)
{
    size_t i = ulock_edge_slot(from, to);
    size_t probe;

    for (probe = 0; probe < ULOCK_EDGE_SLOTS; probe++) {
        struct ulock_edge *e = &ulock_edges[i];
        if (e->from == NULL)
            return 0; /* empty slot: not inserted (linear probe stops here) */
        if (e->from == from && e->to == to)
            return 1;
        i = (i + 1) & (ULOCK_EDGE_SLOTS - 1);
    }
    return 0;
}

/* Insert edge from -> to if absent. Caller holds ulock_lock. On overflow set
 * the one-shot full flag but do NOT emit the diagnostic here: the write can
 * take a tracked lock, whose hook would take ulock_lock again. The caller emits
 * it after unlocking.
 */
static void ulock_edge_insert(const void *from, const void *to)
{
    size_t i = ulock_edge_slot(from, to);
    size_t probe;

    for (probe = 0; probe < ULOCK_EDGE_SLOTS; probe++) {
        struct ulock_edge *e = &ulock_edges[i];
        if (e->from == NULL) {
            e->from = from;
            e->to = to;
            return;
        }
        if (e->from == from && e->to == to)
            return; /* already present */
        i = (i + 1) & (ULOCK_EDGE_SLOTS - 1);
    }
    ulock_edges_full = 1;
}

static int ulock_edge_touches(const struct ulock_edge *e, const void *lock)
{
    return e->from == lock || e->to == lock;
}

/* Drop every edge naming lock. Deleting from a linear-probe table empties a
 * slot inside a cluster, which would end a later lookup early, so the rest of
 * the cluster is placed again; an edge naming lock is dropped there instead, so
 * none is ever moved behind the scan. Caller holds ulock_lock.
 */
static void ulock_edges_drop(const void *lock)
{
    for (size_t i = 0; i < ULOCK_EDGE_SLOTS; i++) {
        if (ulock_edges[i].from == NULL ||
            !ulock_edge_touches(&ulock_edges[i], lock))
            continue;
        ulock_edges[i].from = NULL;
        for (size_t j = (i + 1) & (ULOCK_EDGE_SLOTS - 1);
             ulock_edges[j].from != NULL;
             j = (j + 1) & (ULOCK_EDGE_SLOTS - 1)) {
            struct ulock_edge e = ulock_edges[j];

            ulock_edges[j].from = NULL;
            if (!ulock_edge_touches(&e, lock))
                ulock_edge_insert(e.from, e.to);
        }
    }
}

/* lock was destroyed or initialized again: whatever is created at its address
 * next is another lock, which inherits none of its order. Without this, a mutex
 * freed and its memory reused, or a pooled lock handed to another owner, joins
 * the edges of two unrelated locks into a cycle.
 */
void __ulock_debug_forget(const void *lock)
{
    if (!ulock_enter())
        return;
    ulock_edges_drop(lock);
    __libc_untracked_unlock(&ulock_lock);
}

/* per-thread held stack */

/* Return the calling thread's held stack, or NULL if it has none. With create,
 * give it one, reusing an exited thread's entry on its probe path or else
 * allocating; NULL then means the table is full or the debug aid is out of
 * memory, and the caller skips tracking. Entries are never removed, so a probe
 * ends at the first empty slot. Caller holds ulock_lock.
 */
static struct ulock_held *ulock_held_find(bool create)
{
    int pid = LIBC_TLS()->__pid, tid = LIBC_TLS()->__tid;
    size_t i = ((unsigned) pid * 0x9e3779b1u ^ (unsigned) tid * 0x85ebca77u) &
               (ULOCK_THREAD_SLOTS - 1);
    struct ulock_held *reuse = NULL, *h;

    for (size_t probe = 0; probe < ULOCK_THREAD_SLOTS; probe++) {
        h = ulock_threads[i];
        if (h == NULL)
            break;
        if (h->pid == pid && h->tid == tid)
            return h;
        if (h->pid == ULOCK_FREE && reuse == NULL)
            reuse = h;
        i = (i + 1) & (ULOCK_THREAD_SLOTS - 1);
    }
    if (!create)
        return NULL;
    h = reuse;
    if (h == NULL) {
        if (ulock_threads[i] != NULL)
            return NULL; /* full */
        h = malloc(sizeof(*h));
        if (h == NULL)
            return NULL;
        ulock_threads[i] = h;
    }
    h->pid = pid;
    h->tid = tid;
    h->depth = 0;
    return h;
}

/* Record lock as taken by the calling thread. A lock taken by a trylock (try)
 * waited for nothing, so it orders nothing against the locks already held and
 * cannot close a cycle: it is only pushed, for the locks taken after it.
 */
static void ulock_acquire(const void *lock, const void *pc, bool try)
{
    struct ulock_held *h;
    unsigned i;
    int diag_table, diag_edges, diag_depth = 0;
    struct ulock_held snap; /* the stack, reported after the unlock */

    if (!ulock_enter())
        return;
    h = ulock_held_find(true);
    if (h == NULL) {
        diag_table = !ulock_table_overflow;
        ulock_table_overflow = 1;
        __libc_untracked_unlock(&ulock_lock);
        if (diag_table)
            ulock_diag(
                "ulock-rank: no thread entry (table full or out of "
                "memory), thread untracked\n");
        return;
    }

    /* Recursive re-lock of an already-held lock: no push, no edge. */
    for (i = 0; i < h->depth; i++) {
        if (h->slots[i].lock == lock) {
            __libc_untracked_unlock(&ulock_lock);
            return;
        }
    }

    for (i = 0; i < h->depth && !try; i++) {
        const void *held = h->slots[i].lock;
        /* Reverse edge already recorded means an AB/BA cycle. */
        if (ulock_edge_present(lock, held)) {
            const void *held_pc = h->slots[i].pc;

            snap = *h;
            atomic_store(&ulock_off, 1);
            __libc_untracked_unlock(&ulock_lock);
            ulock_report_cycle(held, held_pc, lock, pc);
            ulock_report_held(&snap);
            abort();
        }
        ulock_edge_insert(held, lock);
    }

    /* A thread holding more locks than the stack covers is not a bug: the locks
     * past it go untracked (their release finds nothing to pop), with one
     * diagnostic.
     */
    if (h->depth == ULOCK_HELD_MAX) {
        diag_depth = !ulock_depth_overflow;
        ulock_depth_overflow = 1;
        if (diag_depth)
            snap = *h;
    } else {
        h->slots[h->depth].lock = lock;
        h->slots[h->depth].pc = pc;
        h->depth++;
    }
    diag_edges = ulock_edges_full && !ulock_edges_diagged;
    if (diag_edges)
        ulock_edges_diagged = 1;
    __libc_untracked_unlock(&ulock_lock);

    /* Diagnostics go out after the unlock (see ulock_edge_insert). */
    if (diag_edges)
        ulock_diag("ulock-rank: edge table full, coverage truncated\n");
    if (diag_depth) {
        ulock_diag("ulock-rank: held stack full, deeper locks untracked\n");
        ulock_report_held(&snap);
    }
}

void __ulock_debug_acquire(const void *lock, const void *pc)
{
    ulock_acquire(lock, pc, false);
}

void __ulock_debug_acquire_try(const void *lock, const void *pc)
{
    ulock_acquire(lock, pc, true);
}

/* The calling thread is exiting: its entry is free for another thread, and
 * whatever it still holds is no longer held by anyone the checker tracks.
 */
void __ulock_debug_thread_exit(void)
{
    struct ulock_held *h;

    if (!ulock_enter())
        return;
    h = ulock_held_find(false);
    if (h != NULL)
        h->pid = ULOCK_FREE;
    __libc_untracked_unlock(&ulock_lock);
}

void __ulock_debug_release(const void *lock)
{
    struct ulock_held *h;
    unsigned i;

    if (!ulock_enter())
        return;
    h = ulock_held_find(false);
    if (h != NULL) {
        /* Search from the top, shift the rest down (LIFO-tolerant). A lock not
         * found was acquired before the stack existed, ignore it.
         */
        for (i = h->depth; i > 0; i--) {
            if (h->slots[i - 1].lock == lock) {
                unsigned j;
                for (j = i - 1; j + 1 < h->depth; j++)
                    h->slots[j] = h->slots[j + 1];
                h->depth--;
                if (h->depth == 0)
                    h->pid = ULOCK_FREE;
                break;
            }
        }
    }
    __libc_untracked_unlock(&ulock_lock);
}

#endif /* CONFIG_ULOCK_DEBUG */
