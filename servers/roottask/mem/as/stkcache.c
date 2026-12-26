/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "as.h"
#include "root-process.h"
#include <pthread.h>

/* Per-process cache of default-size thread stacks.
 *
 * A thread whose stack roottask mapped gives it back through proc_stack when it
 * exits, and the next create asks for another. Mapping and unmapping 129 pages
 * is over 99% of a thread's create+join, so a stack that is handed back stays
 * mapped (put) and the next request for a stack of the same shape takes it
 * (take) instead of mapping a new one.
 *
 * Rules the callers keep:
 *
 * - Everything here runs under the process's address-space write lock, which
 *    is what serializes proc_stack requests of one process; no other lock is
 *    taken but the pool mutex (a leaf), and the other processes' address-space
 *    locks the reclaim tries without waiting; none of it runs with interrupts
 *    off. The records are a small pool found by pid, dropped with the process's
 *    address space.
 * - An entry is a stack whose thread has finished with it: put runs for a
 *    thread parked in STATE_STACK, which runs no user code. An entry leaves the
 *    cache before any thread is told of it, so no entry is a live thread's.
 * - Only a stack of DEF_VIRTUAL_THREAD_STACKSIZE bytes plus a guard of at most
 *    a page is kept, and the guard is part of the mapping, never unmapped
 *    while cached, so a reused stack has the guard it was made with. The shape
 *    is read back from the address-space map on both put and take, and put
 *    marks the stack's map entries (EXTRA_FLAG_STACK_KEPT), so a range the
 *    process unmapped or remapped meanwhile, even to the same shape, is
 *    dropped, not handed out.
 * - A reused stack is not zeroed. The process that held it is the one that
 *    gets it back, so no data crosses a process boundary, and POSIX does not
 *    ask for a zero stack. A new stack is zero as the allocator makes it; a
 *    reused one holds the frames of the thread before.
 * - At most ROOT_STACK_CACHE_MAX stacks are kept. A mapping refused by
 *    RLIMIT_AS or RLIMIT_DATA first gives the process's cached stacks back
 *    (as_mmap), and an exec or exit forgets the record with the address space
 *    (as_mdestroy_pid).
 * - A mapping or a shared-memory growth that finds no memory gives back the
 *    stacks every process keeps, and tries once more (as_stack_cache_reclaim).
 *    Another process's stacks are unmapped under its address-space write lock,
 *    taken only if it is free: the caller holds a lock of its own, and waiting
 *    for a second could deadlock against a request that holds the other's and
 *    waits for the caller's (exec takes two).
 */

/* What stack_probe does with EXTRA_FLAG_STACK_KEPT, the mark of a kept stack's
 * map entries. Only the entries made for the stack carry it: a mapping made
 * over the range since, MAP_FIXED of the same shape included, has entries of
 * its own without it, so a record never names a mapping the process made.
 */
enum stack_op {
    STACK_KEEP, /* mark the entries of a stack being kept */
    STACK_TAKE, /* require the mark, and clear it for the new thread */
    STACK_DROP  /* require the mark, for an unmap */
};

/* Whether [base, base + size) is still the stack mapping made for a thread: one
 * run of mapped, writable anonymous MAP_STACK entries, led by the guard entry
 * (flags exactly MAP_STACK, no backing) when there is one, marked as op asks.
 * *guardp gets the guard's size, 0 for none.
 */
static bool stack_probe(root_process_t *tmp,
                        uintptr_t base,
                        size_t size,
                        enum stack_op op,
                        size_t *guardp)
{
    struct map_set ms;
    struct mm_map *mm;
    size_t guard = 0;
    uintptr_t end = base + size - 1;
    bool ok = false, mark;

    if (size == 0 || end < base)
        return false;
    if (map_isolate(&ms, &tmp->map, base, size, MI_NONE) != EOK)
        return false;

    mm = ms.first;
    if (!mm || mm->start != base || ms.last->end != end)
        goto out;
    for (;; mm = mm->next) {
        if (mm->extra_flags & EXTRA_FLAG_SPECIAL)
            goto out;
        if (op != STACK_KEEP && !(mm->extra_flags & EXTRA_FLAG_STACK_KEPT))
            goto out;
        if (mm == ms.first && mm->mmap_flags == MAP_STACK && !mm->obj_ref) {
            guard = (size_t) (mm->end - mm->start) + 1;
        } else if ((mm->mmap_flags & (MAP_STACK | MAP_ANON)) !=
                       (MAP_STACK | MAP_ANON) ||
                   (mm->mmap_flags & (PROT_READ | PROT_WRITE)) !=
                       (PROT_READ | PROT_WRITE)) {
            goto out;
        }
        if (mm == ms.last)
            break;
        if (mm->end + 1 != mm->next->start)
            goto out;
    }
    *guardp = guard;
    ok = true;
out:
    /* A kept stack gets the mark and a taken one loses it. A record that fails
     * the probe is dropped by the caller, so its entries lose it too.
     */
    mark = ok && op == STACK_KEEP;
    if (mark || op == STACK_TAKE || (!ok && op == STACK_DROP)) {
        for (mm = ms.first; mm; mm = mm->next) {
            if (mark)
                mm->extra_flags |= EXTRA_FLAG_STACK_KEPT;
            else
                mm->extra_flags &= ~(unsigned) EXTRA_FLAG_STACK_KEPT;
            if (mm == ms.last)
                break;
        }
    }
    map_coalese(&ms);
    return ok;
}

struct stack_rec {
    pid_t pid; /* 0 = free */
    unsigned count;
    struct {
        uintptr_t base;
        size_t size;
        size_t guard;
    } ent[ROOT_STACK_CACHE_MAX];
};

static struct stack_rec stack_pool[ROOT_STACK_CACHE_PROCS];
static pthread_mutex_t stack_pool_mux = PTHREAD_MUTEX_INITIALIZER;

/* The record of pid, or with make a free one claimed for it, or NULL. Called
 * with stack_pool_mux held.
 */
static struct stack_rec *stack_rec_find(pid_t pid, bool make)
{
    struct stack_rec *spare = NULL;

    for (unsigned i = 0; i < ROOT_STACK_CACHE_PROCS; i++) {
        struct stack_rec *r = &stack_pool[i];

        if (r->pid == pid)
            return r;
        if (!spare && make && r->pid == 0)
            spare = r;
    }
    if (spare) {
        spare->pid = pid;
        spare->count = 0;
    }
    return spare;
}

/* Keep a thread's stack, mapped over [base, base + size), for the next thread.
 * Returns true if it is kept; false leaves it to the caller to unmap.
 */
bool as_stack_cache_put(pid_t pid, uintptr_t base, size_t size)
{
    root_process_t *tmp = (pid != 0) ? root_proc(pid) : NULL;
    struct stack_rec *r;
    size_t guard;
    bool kept = false;

    if (!tmp || !stack_probe(tmp, base, size, STACK_KEEP, &guard) ||
        guard > __PAGESIZE || size - guard != DEF_VIRTUAL_THREAD_STACKSIZE)
        return false;

    pthread_mutex_lock(&stack_pool_mux);
    r = stack_rec_find(pid, true);
    for (unsigned i = 0; r && i < r->count; i++) {
        if (r->ent[i].base == base)
            r = NULL; /* a stale record of a range since remapped */
    }
    if (r && r->count < ROOT_STACK_CACHE_MAX) {
        r->ent[r->count].base = base;
        r->ent[r->count].size = size;
        r->ent[r->count].guard = guard;
        r->count++;
        kept = true;
    }
    pthread_mutex_unlock(&stack_pool_mux);
    return kept;
}

/* Take a cached stack of size bytes (guard included) with a guard of guard
 * bytes, most recently kept first.
 *
 * Returns true and sets *basep, or false if none fits and the caller maps one.
 */
bool as_stack_cache_take(pid_t pid, size_t size, size_t guard, uintptr_t *basep)
{
    root_process_t *tmp = (pid != 0) ? root_proc(pid) : NULL;

    if (!tmp)
        return false;
    for (;;) {
        struct stack_rec *r;
        uintptr_t base = 0;
        size_t g;
        bool found = false;

        /* Out of the cache first, whether or not it is still a stack. */
        pthread_mutex_lock(&stack_pool_mux);
        r = stack_rec_find(pid, false);
        for (unsigned i = r ? r->count : 0; i-- > 0;) {
            if (r->ent[i].size != size || r->ent[i].guard != guard)
                continue;
            base = r->ent[i].base;
            r->count--;
            r->ent[i] = r->ent[r->count];
            found = true;
            if (r->count == 0)
                r->pid = 0; /* free the record for another process */
            break;
        }
        pthread_mutex_unlock(&stack_pool_mux);
        if (!found)
            return false;
        if (stack_probe(tmp, base, size, STACK_TAKE, &g) && g == guard) {
            *basep = base;
            return true;
        }
    }
}

/* Forget the process's stacks: its address space was replaced. */
void as_stack_cache_forget(pid_t pid)
{
    struct stack_rec *r;

    pthread_mutex_lock(&stack_pool_mux);
    r = stack_rec_find(pid, false);
    if (r) {
        r->count = 0;
        r->pid = 0;
    }
    pthread_mutex_unlock(&stack_pool_mux);
}

/* Unmap every stack the process keeps; the caller holds its address-space write
 * lock.
 *
 * Returns the number unmapped.
 */
unsigned as_stack_cache_purge(pid_t pid)
{
    struct stack_rec *r;
    struct stack_rec mine;
    unsigned freed = 0;

    pthread_mutex_lock(&stack_pool_mux);
    r = stack_rec_find(pid, false);
    if (r) {
        mine = *r;
        r->count = 0;
        r->pid = 0;
    } else {
        mine.count = 0;
    }
    pthread_mutex_unlock(&stack_pool_mux);
    while (mine.count > 0) {
        unsigned n = --mine.count;
        size_t guard;

        /* Not a range the process has since remapped for something else. The
         * unmap of a process's own range does not read its process_t.
         */
        if (stack_probe(root_proc(pid), mine.ent[n].base, mine.ent[n].size,
                        STACK_DROP, &guard) &&
            as_munmap(pid, NULL, mine.ent[n].base, mine.ent[n].size, 0) == EOK)
            freed++;
    }
    return freed;
}

/* Give back the stacks every process keeps, for an allocation that found no
 * memory: those of self, whose address-space write lock the caller holds (0 for
 * none), and those of each other process whose lock is free. The caller may
 * hold self's lock and object locks, none of which unmapping a kept stack
 * takes: the stack is the process's own anonymous memory.
 *
 * A process found busy keeps its stacks: its lock is held by a request that may
 * wait for one the caller holds. The record is read again under the lock, and
 * the slot must still be the pid's, so a stale entry never names a range of the
 * process the slot went to.
 *
 * Returns whether any stack was unmapped, so whether a retry can do better.
 */
bool as_stack_cache_reclaim(pid_t self)
{
    pid_t pids[ROOT_STACK_CACHE_PROCS];
    unsigned n = 0, freed = 0;

    if (self != 0)
        freed += as_stack_cache_purge(self);

    pthread_mutex_lock(&stack_pool_mux);
    for (unsigned i = 0; i < ROOT_STACK_CACHE_PROCS; i++) {
        if (stack_pool[i].pid != 0 && stack_pool[i].pid != self)
            pids[n++] = stack_pool[i].pid;
    }
    pthread_mutex_unlock(&stack_pool_mux);

    for (unsigned i = 0; i < n; i++) {
        pid_t pid = pids[i];

        if (proc_trywlock_adp(pid) != 0)
            continue;
        if (__atomic_load_n(&root_proc(pid)->pid, __ATOMIC_RELAXED) == pid)
            freed += as_stack_cache_purge(pid);
        proc_unlock_adp(pid);
    }
    return freed != 0;
}
