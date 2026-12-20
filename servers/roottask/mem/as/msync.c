/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <stdatomic.h>
#include <stdio.h>
#include <sys/procmsg.h>
#include <sys/stat.h>
#include <time.h>
#include "as.h"
#include "mm-internal.h"
#include "pa-pq.h"
#include "process.h"
#include "root-mutex.h"
#include "root-process.h"

struct sync_data {
    off64_t off;
    path_object_t *obp;
    struct mm_map *mm; /* the mapping written back, or NULL for none */
    pid_t caller;      /* of msync(): its exit stops the write-back; else 0 */
    int error;         /* the first page's that did not reach the file */
    bool lagging;      /* the size is not the file's: stores past it are kept */
    uint64_t end_ns;   /* the call's waits end by this time (mm_sync), or 0 */
    bool bounded;      /* a write begun is given up at end_ns too */
    bool timed_out;    /* a write was not begun, or given up, at end_ns */
};

/* The pages and bytes of the object one window of dirty bits stands for. */
#define SYNC_WINDOW_PAGES PTE_DIRTY_PAGES
#define SYNC_WINDOW_BYTES ((off64_t) SYNC_WINDOW_PAGES * QUANTUM_SIZE)

/* The largest size a file is taken to have, wherever one is taken from the
 * file's server. The margin keeps the sums of offsets and window steps that
 * follow a size far from the end of off64_t.
 */
#define MM_FILE_SIZE_MAX (INT64_MAX - ((off64_t) 1 << 40))

static bool size_ok(off64_t size)
{
    return size >= 0 && size <= MM_FILE_SIZE_MAX;
}

/* The object offset one past the last byte mm maps; false if it does not fit.
 */
static bool map_end(const struct mm_map *mm, off64_t *end)
{
    return mm->offset >= 0 && mm->end - mm->start < (uintptr_t) INT64_MAX &&
           !__builtin_add_overflow(mm->offset,
                                   (off64_t) (mm->end - mm->start) + 1, end);
}

#ifdef CONFIG_DEBUG_INJECT
/* The failure (PGRP_MSYNC_FAIL_*) the next write-back takes (every one of them
 * for PGRP_MSYNC_FAIL_COLLECT_ALL and _LOST), or 0, and the one the last
 * write-back that took an arm took (_PROC_JOBCTL_DEBUG, PGRP_DEBUG_MSYNC_FAIL).
 */
static _Atomic int msync_fail_armed;
static _Atomic int msync_fail_taken;

int mm_sync_fail_arm(int stage)
{
    if (stage < -PGRP_MSYNC_FAIL_COLLECT_LOST ||
        stage > PGRP_MSYNC_FAIL_COLLECT_LOST)
        return EINVAL;
    if (stage < 0)
        return atomic_load(&msync_fail_taken) == -stage ? EOK : EBUSY;
    atomic_store(&msync_fail_taken, 0);
    atomic_store(&msync_fail_armed, stage);
    return EOK;
}

static bool msync_fails(int stage)
{
    int armed = atomic_load(&msync_fail_armed);

    /* Every collection fails until disarmed, and with _LOST so does the look
     * that the last unmap takes.
     */
    if ((stage == PGRP_MSYNC_FAIL_COLLECT &&
         (armed == PGRP_MSYNC_FAIL_COLLECT_ALL ||
          armed == PGRP_MSYNC_FAIL_COLLECT_LOST)) ||
        (stage == PGRP_MSYNC_FAIL_COLLECT_LOST && armed == stage)) {
        atomic_store(&msync_fail_taken, armed);
        return true;
    }
    if (stage == PGRP_MSYNC_FAIL_COLLECT_LOST)
        return false;
    armed = stage;
    if (!atomic_compare_exchange_strong(&msync_fail_armed, &armed, 0))
        return false;
    atomic_store(&msync_fail_taken, stage);
    return true;
}
#else
#define msync_fails(stage) false
#endif


/* Whether a store can have been made through mm: it is tracked, and was or is
 * writable. A mapping of a file opened read-only is never writable (but for the
 * loader's, which may have been), and its entries never have their dirty bit
 * set: the exit of every process unmaps its program's text and libraries, and
 * none of that needs a collection.
 */
static bool can_store(const struct mm_map *mm)
{
    return mm_flags_tracked(mm->mmap_flags) &&
           (!(mm->extra_flags & EXTRA_FLAG_RDONLY) ||
            (mm->extra_flags & EXTRA_FLAG_LOADER) ||
            (mm->mmap_flags & PROT_WRITE));
}

/* The object offsets mm maps within [lo, hi): false if none. Offsets are page
 * aligned and hi is exclusive.
 */
static bool overlap(const struct mm_map *mm,
                    off64_t lo,
                    off64_t hi,
                    off64_t *from,
                    off64_t *to)
{
    off64_t mlo = mm->offset;
    off64_t mhi;

    if (!map_end(mm, &mhi))
        mhi = INT64_MAX;
    *from = max(lo, mlo);
    *to = min(hi, mhi);
    return *from < *to;
}


/* The low n bits, n at most 64. */
static uint64_t pages_mask(size_t n)
{
    return n >= 64 ? ~(uint64_t) 0 : ((uint64_t) 1 << n) - 1;
}


/* What a collection does to the entries it reads. */
enum collect_mode {
    COLLECT_CLEAN,   /* clear the dirty bits, leave the mappings */
    COLLECT_PEEK,    /* only look: leave the dirty bits and flush nothing */
    COLLECT_HARVEST, /* remove the entries that can have stores */
    COLLECT_UNMAP,   /* remove every entry of the range */
    /* the same, ahead of an unmap that cannot be put off: what cannot be taken
     * is looked up, and nothing is left unknown
     */
    COLLECT_UNMAP_LAST,
};

/* One window of the stores to collect, or of the mappings to unmap and the
 * stores they had: bit n is the page at object offset base + n pages.
 */
struct window {
    struct mm_map *only; /* the one mapping to take, or NULL for all */
    off64_t base;
    off64_t end;
    uint64_t bits;
    enum collect_mode mode;
    int error; /* the first call that failed */
};

/* The dirty bits of [va, e) of mm, which an unmap that cannot be put off is
 * about to take with it. Write access goes first, so that no store comes after
 * the look (a change of protection needs no table). With no look to be had the
 * bits are lost for good, and every page counts as stored.
 */
static uint64_t last_look(struct mm_object_ref * or,
                          const struct mm_map *mm,
                          uintptr_t va,
                          uintptr_t e)
{
    unsigned deferred;
    uint64_t got = 0;

    (void) pte_prot(&deferred, or->adp, va, e - 1,
                    mm->mmap_flags & ~(unsigned) PROT_WRITE, or->obp);
    if (msync_fails(PGRP_MSYNC_FAIL_COLLECT_LOST) ||
        pte_peek(or->adp, va, e - 1, &got) != EOK)
        return pages_mask((e - va) / PGSIZE);
    return got;
}


/* memref_walk callback: clear the dirty bits of the window's pages in mm, or
 * unmap them, and take what the bits were.
 */
static int window_mapping(struct mm_object_ref * or, struct mm_map *mm, void *d)
{
    struct window *w = d;
    off64_t from, to;
    uintptr_t va, vend;

    if (w->only && mm != w->only)
        return EOK;
    if (!overlap(mm, w->base, w->end, &from, &to))
        return EOK;
    va = mm->start + (uintptr_t) (from - mm->offset);
    vend = mm->start + (uintptr_t) (to - mm->offset);
    if (!can_store(mm)) {
        if (w->mode >= COLLECT_UNMAP) {
            int r = pte_unmap(or->adp, va, vend - 1, or->obp);

            if (r != EOK && w->error == EOK)
                w->error = r;
        }
        return EOK;
    }
    while (va < vend) {
        uintptr_t e = (va | (PTE_CHUNK - 1)) + 1;
        uint64_t got = 0;
        int r;

        if (e > vend || e < va)
            e = vend;
        r = msync_fails(PGRP_MSYNC_FAIL_COLLECT) ? ENOMEM
            : w->mode == COLLECT_PEEK ? pte_peek(or->adp, va, e - 1, &got)
            : w->mode == COLLECT_CLEAN
                ? pte_clean(or->adp, va, e - 1, &got)
                : pte_unmap_harvest(or->adp, va, e - 1, &got);

        /* A harvest has taken its entries whether or not it says it is done:
         * what it found belongs to the pages either way. Entries one left in
         * place keep their bits for a later step, and are not counted here.
         */
        if (r != EOK && w->mode == COLLECT_UNMAP_LAST)
            got |= last_look(or, mm, va, e);
        if (r == EOK || w->mode >= COLLECT_HARVEST) {
            off64_t o = mm->offset + (off64_t) (va - mm->start);

            w->bits |= got << ((o - w->base) / QUANTUM_SIZE);
        }
        if (r != EOK && w->error == EOK)
            w->error = r;
        va = e;
    }
    return EOK;
}


/* Look at the dirty bits of the pages from object offset base, at most a window
 * of them, in every mapping: w->bits has those stored to, and w->error the
 * first look that failed.
 */
static void peek_window(path_object_t *obp,
                        struct window *w,
                        off64_t base,
                        size_t pages)
{
    *w = (struct window) {
        .base = base,
        .end = base + (off64_t) pages * QUANTUM_SIZE,
        .mode = COLLECT_PEEK,
    };
    (void) memref_walk(obp, window_mapping, w);
}


/* Take the stores to the page at object offset off, which is pq, out of every
 * mapping's entry: one that had any counts as modified. An entry whose bit
 * could not be cleared keeps it, and is an error.
 */
static int take_stores(path_object_t *obp, off64_t off, struct pa_quantum *pq)
{
    struct window w = {
        .base = off,
        .end = off + (off64_t) QUANTUM_SIZE,
        .mode = COLLECT_CLEAN,
    };

    (void) memref_walk(obp, window_mapping, &w);
    if (w.bits)
        pa_pq_or_flags(pq, PAQ_FLAG_MODIFIED);
    return w.error;
}


/* memobj_pmem_walk callback: the pages whose bit is set were stored to. */
static int mark_stored(path_object_t *obp,
                       off64_t off,
                       struct pa_quantum *pq,
                       size_t num,
                       void *d)
{
    const struct window *w = d;

    (void) obp;
    for (size_t i = 0; i < num; ++i, ++pq, off += QUANTUM_SIZE) {
        off64_t n = (off - w->base) / QUANTUM_SIZE;

        /* A page nothing has filled has no store, whatever a failed collection
         * counted: writing it would put its leftovers into the file.
         */
        if (n >= 0 && n < SYNC_WINDOW_PAGES && (w->bits >> n & 1) &&
            (pa_pq_flags(pq) & PAQ_FLAG_INITIALIZED))
            pa_pq_or_flags(pq, PAQ_FLAG_MODIFIED);
    }
    return EOK;
}


/* Collect the stores made to the pages of [lo, hi) through every tracked
 * mapping of obp, or through the mapping only if not NULL, since they were last
 * collected, into the pages' modified flag. Unmapping the entries as well
 * (COLLECT_HARVEST, COLLECT_UNMAP) is the same step that reads each entry's
 * dirty bit, so that no store is lost between the two. Called with obp locked.
 *
 * Returns the first error of a call that could not take its mapping's: those
 * pages may hold a store that is not marked.
 */
static int collect(path_object_t *obp,
                   struct mm_map *only,
                   off64_t lo,
                   off64_t hi,
                   enum collect_mode mode)
{
    struct window w;
    int error = EOK;

    w.only = only;
    for (w.base = lo; w.base < hi; w.base = w.end) {
        w.end =
            hi - w.base > SYNC_WINDOW_BYTES ? w.base + SYNC_WINDOW_BYTES : hi;
        w.bits = 0;
        w.mode = mode;
        w.error = EOK;
        if (only) /* the one mapping: no walk of every reference of the object
                   */
            (void) window_mapping(only->obj_ref, only, &w);
        else
            (void) memref_walk(obp, window_mapping, &w);
        if (w.error != EOK && error == EOK)
            error = w.error;
        if (w.bits) {
            atomic_store_explicit(&obp->mem.mm.needssync, true,
                                  memory_order_relaxed);
            (void) memobj_pmem_walk(MPW_SYSRAM, obp, w.base, w.end - 1,
                                    mark_stored, &w);
        }
    }
    return error;
}

static int find_modified(path_object_t *obp,
                         off64_t off,
                         struct pa_quantum *pq,
                         size_t num,
                         void *d)
{
    (void) obp;
    (void) off;
    (void) d;
    for (size_t i = 0; i < num; ++i, ++pq) {
        if (pa_pq_flags(pq) & PAQ_FLAG_MODIFIED)
            return EBUSY;
    }
    return EOK;
}


/* How many cached pages a growth of a file reads the new bytes into. */
#define MM_GROWN_PAGES 16

/* The most one such read waits for its server, for each MM_READ_PIECE bytes it
 * asks for.
 */
#define MM_GROWN_READ_WAIT_NS (1000ULL * 1000 * 1000)
#define MM_READ_PIECE 256

/* The most one step of taking a size waits for the file's server, with the
 * object locked: a stat that asks for the size, or all the reads of one cached
 * page of the growth it calls for. Each step has this long, whoever called, so
 * a server that stops answering, or gives a page byte by byte, ends the call,
 * and one that goes on giving pages is waited for to the end of the growth. The
 * refresh an mmap() of a changed file makes (refresh) gives each read and stat
 * this long too: a call that fails starts again from the first page, and a
 * limit for all of them would have a large file never read again. An
 * msync(MS_INVALIDATE) has this long in all, from its start, for every object
 * lock, the sizes it asks for, the reads of every mapping of its range and the
 * MS_SYNC flush, all made with the caller's address space locked. A page write
 * is not begun past that time, but one begun is waited for (write_page).
 */
#define MM_SIZE_WAIT_MAX_NS (5ULL * 1000 * 1000 * 1000)

/* The tries a refresh gives a page the file has shrunk into, each with the size
 * the last stat gave, before the call fails with EIO.
 */
#define MM_REFRESH_TRIES 3

/* Ask the file's server for its stat: EOK, ETIMEDOUT if it does not answer by
 * deadline, or the server's error.
 */
static int stat_file_by(const path_object_t *obp,
                        struct stat *sbuf,
                        uint64_t deadline)
{
    uint64_t now = root_now_ns();

    if (now >= deadline) /* a wait of 0 would have no limit */
        return ETIMEDOUT;
    if (proc_fstat_wait(obp->fdmem.fd, sbuf, deadline - now) != 0)
        return errno;
    return EOK;
}

/* Ask the file's server to write the file's data through (fdatasync): EOK,
 * ETIMEDOUT if it does not answer by deadline, if not 0, or the server's error.
 */
static int fdatasync_by(const path_object_t *obp, uint64_t deadline)
{
    uint64_t now;

    if (!deadline)
        return fdatasync(obp->fdmem.fd) != 0 ? errno : EOK;
    now = root_now_ns();
    if (now >= deadline)
        return ETIMEDOUT;
    if (proc_fdatasync_wait(obp->fdmem.fd, deadline - now) != 0)
        return errno;
    return EOK;
}

/* The end of a step that has MM_SIZE_WAIT_MAX_NS, or less if end_ns, the end of
 * the whole call (0 if it has none), comes first.
 */
static uint64_t step_end(uint64_t end_ns)
{
    uint64_t step = root_now_ns() + MM_SIZE_WAIT_MAX_NS;

    return end_ns && end_ns < step ? end_ns : step;
}

/* stat_file_by, with MM_SIZE_WAIT_MAX_NS from now. */
static int stat_file(const path_object_t *obp, struct stat *sbuf)
{
    return stat_file_by(obp, sbuf, step_end(0));
}

struct size_change {
    off64_t lo; /* the bytes [lo, hi) of the object */
    off64_t hi;
    pid_t caller;
    off64_t lost;    /* the file had the bytes below this, and lost them */
    off64_t limit;   /* a step of a growth reads no page from here on */
    off64_t reached; /* a growth read the pages below this, and no more */
    bool skipped;    /* a refresh left a page with a store as it is */
    bool touched;    /* a refresh may have changed a page's bytes */
    int look_err;    /* the first look of a refresh that failed, or EAGAIN */
    uint64_t end_ns; /* the reads and stats end by this time, or 0 */
    char *buf;       /* a page's worth of the file's bytes */
    char *snap;      /* a page's worth of what a cached page holds; a zeroing
                      * does without it, as NULL, in smaller pieces
                      */
};

/* Read the len bytes of a cached page at paddr into snap, ahead of a look at
 * the page's dirty bits and the merge against what was read (refresh_merge).
 * Mappings may store to the page all the while: a store that snap has shows in
 * the looks, as its dirty bit is set before it is made, and so does a later
 * one, which the kernel looks for with the write access taken.
 */
static int snapshot_page(paddr_t paddr, char *snap, size_t len)
{
    int r = as_memcpy(ROOTTASK_PID, snap, (char *) PA_TO_VA(paddr), len,
                      AS_MEMCPY_TO_TARGET);

    /* The look reads the entries after the bytes. */
    atomic_thread_fence(memory_order_seq_cst);
    return r;
}

/* Whether the len bytes at p are all zero. */
static bool all_zero(const char *p, size_t len)
{
    return len == 0 || (p[0] == 0 && memcmp(p, p + 1, len - 1) == 0);
}

/* The tracked mappings of one page that can store to it, for the kernel to take
 * write access from (kernel_page_refresh), each once; crowded past
 * PAGE_REFRESH_ALIAS_MAX. A mapping of a file opened for writing counts without
 * PROT_WRITE as well: an mprotect() may have given it the access and taken it
 * back since the page was last collected (can_store).
 */
struct refresh_aliases {
    off64_t off;
    unsigned n;
    bool crowded;
    struct kpage_refresh_alias alias[PAGE_REFRESH_ALIAS_MAX];
};

/* memref_walk callback: take mm into the aliases of the page if it maps it, and
 * end the walk at the first one past PAGE_REFRESH_ALIAS_MAX. A walk that starts
 * a process's mappings over (memref_walk) meets some of them twice.
 */
static int refresh_alias(struct mm_object_ref * or, struct mm_map *mm, void *d)
{
    struct refresh_aliases *ra = d;
    struct kpage_refresh_alias a;
    off64_t from, to;

    if (!can_store(mm) ||
        !overlap(mm, ra->off, ra->off + (off64_t) QUANTUM_SIZE, &from, &to))
        return EOK;
    a = (struct kpage_refresh_alias) {
        .pid = or->pid,
        .va = mm->start + (uintptr_t) (from - mm->offset),
    };
    for (unsigned i = 0; i < ra->n; ++i) {
        if (ra->alias[i].pid == a.pid && ra->alias[i].va == a.va)
            return EOK;
    }
    if (ra->n == PAGE_REFRESH_ALIAS_MAX) {
        ra->crowded = true;
        return -1; /* ends the walk, which reads as EOK */
    }
    ra->alias[ra->n++] = a;
    return EOK;
}

/* Take into ra the aliases of the page at object offset off: false if it has
 * more than PAGE_REFRESH_ALIAS_MAX. The object is locked, so no mapping of the
 * page is made until the caller is done with them.
 */
static bool page_aliases(path_object_t *obp,
                         off64_t off,
                         struct refresh_aliases *ra)
{
    *ra = (struct refresh_aliases) {.off = off};
    (void) memref_walk(obp, refresh_alias, ra);
    return !ra->crowded;
}

/* Give the len bytes at paddr of the cached page at object offset off the
 * values new has (NULL for zeros) where they still hold what base has, with the
 * write access of the page's tracked mappings taken by the kernel meanwhile
 * (kernel_page_refresh). *merged, if not NULL, is set to how many of the first
 * bytes have the new values, and *called, if not NULL, set once the kernel is
 * asked. The object is locked, so no mapping of the page is made meanwhile.
 *
 * Returns EOK; EBUSY if a mapping stored to the page since it was last
 * collected, the page left as it was; E2BIG, the page left as it was and the
 * kernel not asked, for more such mappings than PAGE_REFRESH_ALIAS_MAX; EAGAIN
 * if it was left as it was for any other reason (a refresh that could not take
 * the access), or only its first *merged bytes changed (a store through an
 * untracked mapping); else an errno, the page left as it was.
 */
static int refresh_cached(path_object_t *obp,
                          off64_t off,
                          paddr_t paddr,
                          const char *base,
                          const char *new,
                          size_t len,
                          size_t *merged,
                          bool *called)
{
    struct refresh_aliases ra;
    int r;

    if (merged)
        *merged = 0;
    if (!page_aliases(obp, off, &ra))
        return E2BIG;
    if (called)
        *called = true;
    r = kernel_page_refresh(paddr, base, new, len, ra.alias, ra.n, merged);
    return r == EINPROGRESS ? EAGAIN : r;
}

/* Zero the len bytes at paddr of the cached page at object offset off, for
 * zero_lost: *kept is set if a store keeps some of them. With no memory for a
 * page's snapshot (c->snap is NULL) it takes the page in pieces that fit the
 * stack, each with a look of its own: a shrink must not fail for want of heap,
 * as an unmap that follows would write up to the old size and grow the file
 * again. The zeroing is made with the write access of the page's tracked
 * mappings taken (kernel_page_refresh), so that a store through one since the
 * look, even of the byte the page held, keeps the bytes. Nothing but a store
 * puts a byte other than zero here, so a page whose zeroing cannot be made
 * (more mappings than a refresh takes, a hart that does not answer, no memory
 * for the call) keeps what it holds as well.
 */
static int zero_bytes(path_object_t *obp,
                      const struct size_change *c,
                      off64_t off,
                      paddr_t paddr,
                      size_t len,
                      bool *kept)
{
    char few[MM_READ_PIECE];
    char *snap = c->snap ? c->snap : few;
    size_t room = c->snap ? QUANTUM_SIZE : sizeof few;

    *kept = false;
    for (size_t n; len; paddr += n, len -= n) {
        struct window w;
        int r;

        n = min(len, room);
        r = snapshot_page(paddr, snap, n);
        if (r != EOK)
            return r;
        if (all_zero(snap, n))
            continue;
        peek_window(obp, &w, off, 1);
        if (w.bits || w.error != EOK) {
            *kept = true;
            return EOK;
        }
        proc_pgrp_window(PGRP_WINDOW_MSYNC_MERGE);
        r = refresh_cached(obp, off, paddr, snap, NULL, n, NULL, NULL);
        if (r == EBUSY || r == EAGAIN || r == E2BIG || r == ENOMEM) {
            *kept = true; /* stored to since the look, or left as it is */
            return EOK;
        }
        if (r != EOK)
            return r;
    }
    return EOK;
}


/* memobj_pmem_walk callback: zero what the cached pages hold of [lo, hi), which
 * the file does not have: the part it lost, or what lies past its end in the
 * last page, where a store is not part of the file.
 *
 * What lies below lost was in the file and is not any more: it goes, whoever
 * stored it and whenever, as the truncation would have taken it from a page the
 * file's server had itself. The dirty bits of a page wholly lost go first: left
 * set, they would have the page written over the file once it has grown again.
 * Elsewhere the object had no bytes of the file, and a page with a store not
 * collected yet (a dirty bit, or a look that failed) keeps what it holds: the
 * file may have grown over it since, and the write-back that collects it and
 * then asks for the size decides. A store made there while this looks and
 * zeroes stays too, with its dirty bit (snapshot_page), and so does the rest of
 * a page whose stores do not let the zeroing finish (EAGAIN).
 */
static int zero_lost(path_object_t *obp,
                     off64_t off,
                     struct pa_quantum *pq,
                     size_t num,
                     void *d)
{
    const struct size_change *c = d;

    for (size_t i = 0; i < num; ++i, ++pq, off += QUANTUM_SIZE) {
        off64_t s = max(off, c->lo);
        off64_t e = min(off + (off64_t) QUANTUM_SIZE, c->hi);
        bool kept = false;
        paddr_t paddr;
        size_t len;
        int r;

        if (s >= e || !(pa_pq_flags(pq) & PAQ_FLAG_INITIALIZED))
            continue;
        paddr = pa_quantum_to_paddr(pq) + (paddr_t) (s - off);
        len = (size_t) (e - s);
        r = off >= c->lo && off < c->lost ? take_stores(obp, off, pq) : EOK;
        if (r == EOK)
            r = off < c->lost ? kernel_page_zero(paddr, len)
                              : zero_bytes(obp, c, off, paddr, len, &kept);
        if (r != EOK)
            return r; /* the page keeps what it holds, and its flag */
        if (kept)
            continue;

        /* A page wholly past the new size has nothing left to write: what it
         * held was zeroed with it, and the file has no bytes for it.
         */
        if (off >= c->lo)
            pa_pq_and_not_flags(pq, PAQ_FLAG_MODIFIED);
    }
    return EOK;
}


/* Zero what the cached pages hold past size, which the object takes, to the end
 * of the last page of the larger of size and other, the size it had or was
 * going to take. A size below the one it has is a truncation (zero_lost).
 */
static int zero_past(path_object_t *obp, off64_t size, off64_t other)
{
    off64_t hi = (off64_t) ROUNDUP((uint64_t) max(size, other), QUANTUM_SIZE);
    struct size_change c = {.lo = size, .hi = hi};
    int r;

    if (size < obp->mem.mm.size)
        c.lost = (off64_t) ROUNDUP((uint64_t) obp->mem.mm.size, QUANTUM_SIZE);
    if (size >= hi)
        return EOK;
    c.snap = _smalloc(QUANTUM_SIZE); /* or NULL (zero_bytes) */
    r = memobj_pmem_walk(MPW_SYSRAM, obp, c.lo, c.hi - 1, zero_lost, &c);
    _sfree(c.snap, QUANTUM_SIZE);
    return r;
}


/* read_file's answer for a file that ends before the bytes asked for: an end of
 * file the server reports, not one of its errors.
 */
enum { FILE_ENDS = -2 };

/* Read the file's bytes [off, end), at most a page of them, into buf, piece of
 * them in a message: ETIMEDOUT if they are not all here by deadline, FILE_ENDS
 * if the file ends first, EIO for a reply longer than asked.
 */
static int read_file(int fd,
                     char *buf,
                     off64_t off,
                     off64_t end,
                     size_t piece,
                     uint64_t deadline)
{
    while (off < end) {
        size_t want = (size_t) min(end - off, (off64_t) piece);
        uint64_t now;
        ssize_t got;
        int err;

        if (proc_thread_pool_reserve() != 0)
            return EAGAIN;
        now = root_now_ns();
        if (now >= deadline) { /* a wait of 0 would have no limit */
            proc_thread_pool_reserve_done();
            return ETIMEDOUT;
        }
        /* What a server claims and does not give reads as zeros. */
        memset(buf, 0, want);
        got = proc_read_wait(
            fd, buf, want, off,
            min(deadline - now,
                MM_GROWN_READ_WAIT_NS *
                    ((want + MM_READ_PIECE - 1) / MM_READ_PIECE)));
        err = errno;
        proc_thread_pool_reserve_done();
        if (got < 0)
            return err;
        if (got == 0)
            return FILE_ENDS;
        off += got;
        buf += got;
    }
    return EOK;
}


/* memobj_pmem_walk callback: bring into each cached page what the file now has
 * in [lo, hi), which it has grown over, and take the size as far. A page takes
 * the file's bytes only once all of them are here, so that a read that fails
 * does not fill it. Its stores are looked for after the reads, which may have
 * waited long. A page with none seen takes the bytes with the write access of
 * its tracked mappings taken (kernel_page_refresh), so that a store through one
 * since the look, whatever it puts there, is not lost: the kernel then leaves
 * the page as it is, and the growth stops before it with EAGAIN, the page now
 * one that holds a store, for the next growth to take. A page that holds one is
 * taken whole by one rule: it takes the file's bytes only where it holds zeros.
 * A byte of it that is not zero is not the file's, as the page was zero there
 * when the file had no such byte, so the store stays and the write-back puts
 * the page over the file's new bytes. A store of a zero, over a byte the file
 * has since been given, is lost to that rule, on a page that holds a store
 * only, whenever it was made. A store made between the look and the merge of
 * such a page stays as well (snapshot_page). Only a look: the size was asked
 * for before such a store, which may lie past it in a file that has grown
 * again, so its dirty bit stays for the next write-back to collect, whatever
 * this one cleans. A page whose refresh cannot take the access ends the growth
 * there with EAGAIN; one with more mappings than a refresh takes is merged
 * where it still holds what the snapshot has, as a page with a store is. A
 * merge that stops inside the page takes the size as far as it got: past the
 * size, a byte of the file would later pass for a store, or stay when the file
 * loses it.
 */
static int read_grown(path_object_t *obp,
                      off64_t off,
                      struct pa_quantum *pq,
                      size_t num,
                      void *d)
{
    struct size_change *c = d;

    for (size_t i = 0; i < num; ++i, ++pq, off += QUANTUM_SIZE) {
        off64_t s = max(off, c->lo);
        off64_t e = min(off + (off64_t) QUANTUM_SIZE, c->hi);
        paddr_t paddr = pa_quantum_to_paddr(pq) + (paddr_t) (s - off);
        struct window w;
        size_t merged;
        bool stored;
        int r;

        if (s >= e || !(pa_pq_flags(pq) & PAQ_FLAG_INITIALIZED))
            continue;
        if (off >= c->limit) {
            /* A negative value stops the walk and reads as success: another run
             * of pages would set reached again, past pages never read.
             */
            c->reached = off;
            return -1;
        }
        if (c->caller && root_proc_exit_begun(c->caller))
            return ESRCH;
        r = read_file(obp->fdmem.fd, c->buf, s, e, MM_READ_PIECE,
                      step_end(c->end_ns));
        if (r == FILE_ENDS)
            r = EIO; /* take_size asks for the size again */
        if (r != EOK)
            return r;
        r = snapshot_page(paddr, c->snap, (size_t) (e - s));
        if (r != EOK)
            return r;
        peek_window(obp, &w, off, 1);
        if (w.bits)
            pa_pq_or_flags(pq, PAQ_FLAG_MODIFIED);
        if (w.error != EOK)
            return w.error;
        stored = pa_pq_flags(pq) & PAQ_FLAG_MODIFIED;
        proc_pgrp_window(PGRP_WINDOW_MSYNC_MERGE);
        if (stored) {
            for (size_t k = 0; k < (size_t) (e - s); ++k) {
                if (c->snap[k])
                    c->buf[k] = c->snap[k]; /* stays, as does a later store */
            }
        } else {
            r = refresh_cached(obp, off, paddr, c->snap, c->buf,
                               (size_t) (e - s), &merged, NULL);
            if (r == EBUSY) {
                /* Stored to since the look, maybe the byte the snapshot has,
                 * which a merge from it would take for no store: no merge. A
                 * store breaks the access with the dirty bit set, or is
                 * collected when its mapping goes; with neither, an entry only
                 * changed. The growth stops before the page with EAGAIN, and
                 * the next one takes it as a page with a store if it has one.
                 */
                peek_window(obp, &w, off, 1);
                if (w.error != EOK)
                    return w.error;
                if (w.bits)
                    pa_pq_or_flags(pq, PAQ_FLAG_MODIFIED);
                return EAGAIN;
            }
        }

        /* A page with a store, or with more mappings than a refresh takes, is
         * merged where it still holds what the snapshot has.
         */
        if (stored || r == E2BIG)
            r = kernel_page_merge(paddr, c->snap, c->buf, (size_t) (e - s),
                                  &merged);
        if (merged)
            obp->mem.mm.size = s + (off64_t) merged;
        if (r != EOK)
            return r;
    }
    return EOK;
}


/* Take size, the file's, as the size of its object obp, below which its cached
 * pages hold the file's bytes. But for the object's first size, it was asked
 * for with obp locked, as it still is, so no size is older than the one the
 * object has. A shrink zeros what the file lost, stores included, so that no
 * later write-back returns it, and a page wholly past the new size no longer
 * holds a store (zero_lost). A growth reads the file's new bytes into the
 * cached pages, in steps of MM_GROWN_PAGES pages that go on until the size is
 * reached (read_grown). A page that holds a store takes the file's bytes only
 * where it holds zeros, so what was stored stays. On an error the size is the
 * end of the last page read, or lies inside a page whose merge stopped there,
 * and no byte past it has been taken from the file. What the last page holds
 * past the size is zeroed (zero_lost) by every call that takes one, before any
 * read waits, so also when a growth then fails short of that page: a store
 * there is not part of the file and is not carried into a later growth. Called
 * with obp locked, which it holds throughout: a growth reads each cached page
 * of the new part in pieces of MM_READ_PIECE bytes, each waiting at most
 * MM_GROWN_READ_WAIT_NS for its server and ending the call at the first that
 * fails. A short answer is asked again for the rest. A page whose bytes take
 * longer than MM_SIZE_WAIT_MAX_NS, or a stat after a failed read that does,
 * ends the call with ETIMEDOUT, and so does end_ns, if not 0, for the whole
 * call. caller is the process whose request this is, if its exit may stop the
 * work, else 0. When the file's size is not known (that second stat gives none)
 * or cannot be applied (a shrink whose zeroing fails), the size the object
 * keeps may be above the file's, and unsized gets the error. Mappings marked
 * past the old end are mapped over what the object grew once the caller has
 * dropped its locks and drains (vm_grow_drain), also after a growth that failed
 * partway.
 */
static int take_size(path_object_t *obp,
                     off64_t size,
                     pid_t caller,
                     uint64_t end_ns,
                     int *unsized)
{
    off64_t old = obp->mem.mm.size;
    uint64_t mapped = ROUNDUP((uint64_t) max(old, 0), QUANTUM_SIZE);
    struct size_change c = {.caller = caller, .end_ns = end_ns};
    bool refetched = false;
    int r;

    /* A server's answer: the sums of what follows must not wrap. */
    if (!size_ok(size)) {
        *unsized = EOVERFLOW;
        return EOVERFLOW;
    }
    if (old < 0) { /* the object's first size */
        obp->mem.mm.size = size;
        return EOK;
    }
    r = zero_past(obp, size, old);
    if (r != EOK) {
        /* A shrink that cannot be applied leaves a size above the file's. */
        if (size < old)
            *unsized = r;
        return r;
    }
    if (size <= old) {
        obp->mem.mm.size = size;
        return EOK;
    }

    /* A growth goes on in steps of at most MM_GROWN_PAGES pages. The size
     * follows the pages read, so that no page a store lies in is left past it
     * when the call returns without an error.
     */
    c.buf = _smalloc(2 * QUANTUM_SIZE);
    if (!c.buf)
        return ENOMEM;
    c.snap = c.buf + QUANTUM_SIZE;
    while (old < size) {
        off64_t first = old & ~(off64_t) (QUANTUM_SIZE - 1);
        struct stat sbuf;

        c.lo = old;
        c.hi = size;
        c.reached = size;
        c.limit = min(first + (off64_t) MM_GROWN_PAGES * QUANTUM_SIZE,
                      (off64_t) ROUNDUP((uint64_t) size, QUANTUM_SIZE));
        r = memobj_pmem_walk(MPW_SYSRAM, obp, c.lo, c.hi - 1, read_grown, &c);
        if (r == EOK && c.reached <= old)
            r = EIO; /* no progress */
        if (r == EOK) {
            old = c.reached;
            obp->mem.mm.size = old;
            continue;
        }
        old = obp->mem.mm.size; /* the pages read before the failure */
        if (r != EIO || refetched)
            break;

        *unsized = stat_file_by(obp, &sbuf, step_end(end_ns));
        if (*unsized != EOK) {
            r = *unsized;
            break;
        }
        if (sbuf.st_size != size) {
            /* The file shrank while the steps ran: take the size it has now,
             * once, and do not report the short read of what it lost.
             */
            refetched = true;
            if (!size_ok(sbuf.st_size)) {
                *unsized = r = EOVERFLOW;
                break;
            }
            r = zero_past(obp, sbuf.st_size, size);
            size = sbuf.st_size;
            if (r != EOK) {
                if (size < old)
                    *unsized = r;
                break;
            }
            if (size <= old) {
                obp->mem.mm.size = size;
                break;
            }
            continue;
        }
        break;
    }
    _sfree(c.buf, 2 * QUANTUM_SIZE);
    if ((uint64_t) obp->mem.mm.size > mapped)
        grow_pending(obp, mapped);
    return r;
}


/* memobj_pmem_walk callback: drop the pages that are not modified. */
static int drop_clean(path_object_t *obp,
                      off64_t off,
                      struct pa_quantum *pq,
                      size_t num,
                      void *d)
{
    (void) obp;
    (void) off;
    (void) d;
    for (size_t i = 0; i < num; ++i, ++pq) {
        if (!(pa_pq_flags(pq) & PAQ_FLAG_MODIFIED))
            pa_pq_and_not_flags(pq, PAQ_FLAG_INITIALIZED);
    }
    return EOK;
}


/* Note a page of a refresh left as it is, the call to fail with err once the
 * other pages are done: the first error, but ENOMEM over EAGAIN, so that an
 * mmap(), which reads EAGAIN as one to try again later, still sees it.
 */
static void refresh_left(struct size_change *c, int err)
{
    c->skipped = true;
    if (c->look_err == EOK || (err == ENOMEM && c->look_err == EAGAIN))
        c->look_err = err;
}

/* A refresh's look at the dirty bits of a page failed with err: the page is
 * left as it is, and the call fails with that error once the other pages are
 * done. It is the look's own when msync() may return it (ENOMEM, as when a
 * write-back's collection fails, EBUSY or EINVAL), else EIO.
 */
static void refresh_look_failed(struct size_change *c, int err)
{
    refresh_left(c, err == ENOMEM || err == EBUSY || err == EINVAL ? err : EIO);
}

/* Merge the file's bytes, c->buf, into the first len bytes of the page at
 * object offset off, where they still hold what c->snap has, with the write
 * access of every tracked mapping of it taken by the kernel meanwhile: a store
 * through one, made at any time since the page was last collected, leaves the
 * page as it is, as one seen in a look does. A page left as it is for any other
 * reason (more such mappings than PAGE_REFRESH_ALIAS_MAX, or a refresh that
 * cannot take the access), or of which only a part has the new bytes (a store
 * through an untracked mapping), has the call fail with EAGAIN once the other
 * pages are done. The object is locked, so no mapping of the page is made
 * meanwhile.
 */
static int refresh_merge(path_object_t *obp,
                         struct size_change *c,
                         off64_t off,
                         paddr_t paddr,
                         size_t len)
{
    int r = refresh_cached(obp, off, paddr, c->snap, c->buf, len, NULL,
                           &c->touched);

    if (r == EBUSY) { /* stored to */
        c->skipped = true;
        return EOK;
    }
    if (r == EAGAIN || r == E2BIG || r == ENOMEM) {
        /* Left as it is, as is a page the kernel had no memory to stage: the
         * other pages are still read again, and the call fails after them.
         */
        refresh_left(c, r == ENOMEM ? ENOMEM : EAGAIN);
        return EOK;
    }
    return r;
}

/* Give the cached page pq at object offset off the file's bytes again, for
 * refresh_pages: EOK, -1 to end the walk (the file ends before or inside the
 * page), or an error.
 */
static int refresh_page(path_object_t *obp,
                        struct size_change *c,
                        off64_t off,
                        struct pa_quantum *pq)
{
    off64_t e = min(off + (off64_t) QUANTUM_SIZE, c->hi);
    paddr_t paddr = pa_quantum_to_paddr(pq);
    bool last = false; /* the file now ends at e */
    struct window w;
    int r;

    /* A page with a store stays as it is, so its bytes are not asked for, and a
     * server that cannot give them does not fail the call. Looked at again
     * after the read, for a store made meanwhile.
     */
    peek_window(obp, &w, off, 1);
    if (w.error != EOK) {
        refresh_look_failed(c, w.error);
        return EOK;
    }
    if (w.bits) {
        c->skipped = true;
        return EOK;
    }

    /* A read the file ends before asks for the size: one that ends before the
     * page ends the walk; one that ends inside it has the part that is left
     * read again, at most MM_REFRESH_TRIES times, and what lies past that is
     * the size path's. A server's error fails the call.
     */
    for (int tries = 0;; ++tries) {
        struct stat sbuf;

        r = read_file(obp->fdmem.fd, c->buf, off, e, QUANTUM_SIZE,
                      step_end(c->end_ns));
        if (r != FILE_ENDS)
            break;
        r = stat_file_by(obp, &sbuf, step_end(c->end_ns));
        if (r != EOK)
            return r; /* as take_size reports it */
        if (!size_ok(sbuf.st_size))
            return EOVERFLOW; /* as take_size refuses it */
        if (sbuf.st_size >= e) {
            r = EIO; /* the server ended a file it says it has */
            break;
        }
        c->skipped = true;
        if (sbuf.st_size <= off)
            return -1;
        if (tries + 1 >= MM_REFRESH_TRIES) {
            r = EIO;
            break;
        }
        e = sbuf.st_size;
        last = true;
    }
    if (r == EOK)
        r = snapshot_page(paddr, c->snap, (size_t) (e - off));
    if (r != EOK)
        return r;
    peek_window(obp, &w, off, 1);
    if (w.error != EOK) {
        refresh_look_failed(c, w.error);
    } else if (w.bits) {
        c->skipped = true;
    } else {
        proc_pgrp_window(PGRP_WINDOW_MSYNC_MERGE);
        r = refresh_merge(obp, c, off, paddr, (size_t) (e - off));
        if (r != EOK)
            return r;
    }
    return last ? -1 : EOK;
}

/* memobj_pmem_walk callback: give the cached pages the file's bytes again, in
 * place, with the mappings there and others loading from them: no entry is
 * taken and no page freed (refresh_page). A page that holds a store, or may (a
 * look that failed, which the call reports), is left as it is, which counts in
 * skipped, and so is one stored to through a tracked mapping at any time before
 * the merge (refresh_merge), whatever the store puts there, and the rest of a
 * page whose untracked stores do not let the merge finish, which the call
 * reports (EAGAIN). A file that has become shorter than the read asks for ends
 * the walk the same way, after the part of a page it still has is read: the
 * next call that asks for its size takes that. The reads and stats end by
 * c->end_ns, with ETIMEDOUT, or with 0 each has MM_SIZE_WAIT_MAX_NS.
 */
static int refresh_pages(path_object_t *obp,
                         off64_t off,
                         struct pa_quantum *pq,
                         size_t num,
                         void *d)
{
    struct size_change *c = d;

    for (size_t i = 0; i < num; ++i, ++pq, off += QUANTUM_SIZE) {
        int r;

        if (off >= c->hi || !(pa_pq_flags(pq) & PAQ_FLAG_INITIALIZED))
            continue;
        if (pa_pq_flags(pq) & PAQ_FLAG_MODIFIED) {
            c->skipped = true;
            continue;
        }
        if (c->caller && root_proc_exit_begun(c->caller))
            return ESRCH;
        r = refresh_page(obp, c, off, pq);
        if (r != EOK)
            return r;
    }
    return EOK;
}


/* memref_walk callback: EBUSY if the mapping can be executed. */
static int find_exec(struct mm_object_ref * or, struct mm_map *mm, void *d)
{
    (void) or ;
    (void) d;
    return (mm->mmap_flags & PROT_EXEC) ? EBUSY : EOK;
}


/* Read the cached pages of [lo, hi) of obp again from the file, in place
 * (refresh_pages), for process caller; skipped tells whether a page was left as
 * it was (a store, a look that failed, or a file shorter than hi), and look_err
 * gets the error of the first look that failed, EAGAIN for a page a merge left
 * as it was or merged in part for any reason but a store (refresh_merge), or
 * EOK. The reads, and a stat after one that fails, end by end_ns, then
 * ETIMEDOUT ends the call; with 0 each has MM_SIZE_WAIT_MAX_NS.
 */
static int refresh_range(path_object_t *obp,
                         off64_t lo,
                         off64_t hi,
                         pid_t caller,
                         uint64_t end_ns,
                         bool *skipped,
                         int *look_err)
{
    struct size_change c = {.hi = hi, .caller = caller, .end_ns = end_ns};
    int r;

    *skipped = false;
    *look_err = EOK;
    if (lo >= hi)
        return EOK;
    c.buf = _smalloc(2 * QUANTUM_SIZE);
    if (!c.buf)
        return ENOMEM;
    c.snap = c.buf + QUANTUM_SIZE;
    r = memobj_pmem_walk(MPW_SYSRAM, obp, lo, hi - 1, refresh_pages, &c);
    _sfree(c.buf, 2 * QUANTUM_SIZE);

    /* Code is fetched again only from the bytes a merge may have changed. */
    if (c.touched && memref_walk(obp, find_exec, NULL) != EOK) {
        int sync = kernel_icache_sync_all(NULL);

        if (r == EOK)
            r = sync;
    }
    *skipped = c.skipped;
    *look_err = c.look_err;
    return r;
}


/* The file has changed (its time is mtime now, not fdmem.ftime): have the
 * cached pages below size hi give its bytes. With no mapping left nobody looks
 * at them, and they are dropped, for the next mmap() to read; else they are
 * read again in place (refresh_pages). The object takes the time once every
 * page has the new bytes. Until then, as a page was passed over or a read
 * failed, it keeps the old one, so that the next mmap() comes here again.
 */
static int refresh(path_object_t *obp, off64_t hi, time_t mtime, pid_t caller)
{
    bool skipped;

    /* A page left stays, and the next mmap() tries again; with no memory for
     * it, this one fails (refresh_left).
     */
    int look_err;
    int r;

    if (!obp->mem.mm.refs) {
        if (memobj_pmem_walk(MPW_SYSRAM, obp, 0, INT64_MAX, find_modified,
                             NULL) == EOK)
            obp->fdmem.ftime = mtime;
        return memobj_pmem_walk(MPW_SYSRAM, obp, 0, INT64_MAX, drop_clean,
                                NULL);
    }
    r = refresh_range(obp, 0, hi, caller, 0, &skipped, &look_err);
    if (r == EOK && !skipped)
        obp->fdmem.ftime = mtime;
    return r == EOK && look_err == ENOMEM ? ENOMEM : r;
}


/* Take what sbuf, the answer to a stat, says of the file into its object obp,
 * for an mmap() of process caller: its identity the first time, its size and,
 * if the file has changed since its pages were read, its bytes. Called with obp
 * locked, which it was not when the stat was asked. So a size that is not the
 * object's own is asked again here, into sbuf, and that answer is taken: the
 * first may be older than what another call has taken since. seq is the ticket
 * of the stat in sbuf, and becomes that of the second. The bytes the file grew
 * by are read with the size; the others come after it, so that none is asked
 * for that the file no longer has.
 */
int mm_fd_take_stat(path_object_t *obp,
                    struct stat *sbuf,
                    uint64_t *seq,
                    pid_t caller)
{
    off64_t old = obp->mem.mm.size;
    bool changed;
    int unsized = EOK;
    int r = EOK;

    if (old >= 0 && sbuf->st_size != old) {
        *seq = vm_fd_stat_ticket();
        r = stat_file(obp, sbuf);
        if (r != EOK)
            return r;
    }
    changed = obp->fdmem.ino && obp->fdmem.ftime &&
              obp->fdmem.ftime != sbuf->st_mtime;
    if (!changed) {
        obp->fdmem.ino = sbuf->st_ino;
        obp->fdmem.dev = sbuf->st_dev;
        obp->fdmem.ftime = sbuf->st_mtime;
    }
    if (old < 0 || sbuf->st_size != old)
        r = take_size(obp, sbuf->st_size, caller, 0, &unsized);
    if (r == EOK && changed)
        r = refresh(obp, min(old, obp->mem.mm.size), sbuf->st_mtime, caller);
    return r;
}


/* The file's size now, which bounds the write-back: a file truncated under a
 * dirty mapping is not grown again. A truncation that lands between this and a
 * write is not seen. Asked after the stores to be written are collected, so
 * that the size is not older than any of them. The object takes the size. When
 * the file's server gave no size that can be taken (a failed or timed out stat,
 * or a size take_size refuses), here or in the growth, unsized gets that error,
 * which is also what is returned. end_ns, if not 0, ends the stat and the
 * growth (take_size).
 */
static int writeback_size(path_object_t *obp,
                          pid_t caller,
                          uint64_t end_ns,
                          int *unsized)
{
    struct stat sbuf;
    int r;

    *unsized = stat_file_by(obp, &sbuf, step_end(end_ns));
    if (*unsized != EOK)
        return *unsized;
    r = take_size(obp, sbuf.st_size, caller, end_ns, unsized);
    return *unsized != EOK ? *unsized : r;
}


/* write_page's answer for a page that lies wholly past the size: nothing was
 * written.
 */
enum { PAST_SIZE = -1 };

/* Write the page at data->off back to the file: EOK once all of it that lies
 * below the file's size is written, PAST_SIZE if none does, else an errno;
 * ENOSPC for a short write. A write to the file from elsewhere since the size
 * was taken is overwritten, as any write() under a resident page is.
 */
static int write_page(const struct sync_data *data, const void *buff)
{
    path_object_t *obp = data->obp;
    off64_t len = obp->mem.mm.size - data->off;
    uint64_t now;
    size_t ask;
    ssize_t got;

    if (len <= 0)
        return PAST_SIZE;
    if (len > QUANTUM_SIZE)
        len = QUANTUM_SIZE;

    if (msync_fails(PGRP_MSYNC_FAIL_WRITE))
        return EIO;
    ask = (size_t) len;
    if (msync_fails(PGRP_MSYNC_FAIL_SHORT))
        ask /= 2;

    /* Past the limit no write is begun, but one begun is waited for: given up,
     * its server could still take it after a later write of the page, whose
     * bytes it would then put back. Only the cleaner's tries give one up
     * (mm_fd_write_retry), and make no other write of the object after it.
     */
    now = data->end_ns ? root_now_ns() : 0;
    if (data->end_ns && now >= data->end_ns)
        return ETIMEDOUT;
    got = data->bounded ? proc_pwrite_wait(obp->fdmem.fd, buff, ask, data->off,
                                           data->end_ns - now)
                        : pwrite(obp->fdmem.fd, buff, ask, data->off);
    if (got < 0)
        return errno;
    if (got > (ssize_t) ask)
        return EIO;
    return got == (ssize_t) len ? EOK : ENOSPC;
}


static int do_write(void *dst, size_t len, void *d)
{
#ifndef NDEBUG

    /* Things need to get more sophisticated if we write out more than a page at
     * a time
     */
    if (len != QUANTUM_SIZE)
        crash();
#endif

    return write_page(d, dst);
}


/* memobj_pmem_walk callback: write back the modified pages, and count those
 * that reached the file as unmodified. A page that did not reach the file stays
 * modified, and the walk goes on, with its error in data->error.
 */
static int pmem_off(path_object_t *obp,
                    off64_t off,
                    struct pa_quantum *pq,
                    size_t num,
                    void *d)
{
    struct sync_data *data = d;
    struct mm_map *mm = data->mm;
    uintptr_t vaddr;
    int r;
    unsigned i;

    for (i = 0; i < num; ++i, ++pq, off += QUANTUM_SIZE) {
        /* FUTURE: Gather up contiguous runs of PAQ_FLAG_MODIFIED FUTURE: and
         * write them out in one go.
         */
        if (!(pa_pq_flags(pq) & PAQ_FLAG_MODIFIED))
            continue;
        if (data->caller && root_proc_exit_begun(data->caller))
            return ESRCH; /* the exit's unmap writes the rest */
        vaddr = mm ? mm->start + (uintptr_t) (off - mm->offset) : 0;
        data->off = off;

        /* We can't use 'vaddr' directly to write out the page because we can't
         * guarantee that the page table is properly set up (consider a second
         * process does a msync() for the object followed by a third touching
         * the memory). With no mapping (mm_fd_write_retry) there is none to
         * name: RISC-V's pte_temp_map uses the kernel's direct map of the page,
         * and reads neither.
         */
        r = msync_fails(PGRP_MSYNC_FAIL_MAP)
                ? ENOMEM
                : pte_temp_map(mm ? mm->obj_ref->adp : NULL, vaddr, pq, mm,
                               QUANTUM_SIZE, do_write, data);
        if (r == PAST_SIZE) {
            /* The file has no bytes there: a store past its end is dropped,
             * with whatever else the page holds, unless the size is behind and
             * the next call has it, or the page has a later store (zero_lost).
             */
            if (!data->lagging) {
                struct size_change c = {.lo = off,
                                        .hi = off + QUANTUM_SIZE,
                                        .snap = _smalloc(QUANTUM_SIZE)};

                r = zero_lost(obp, off, pq, 1, &c);
                _sfree(c.snap, QUANTUM_SIZE);
                if (r != EOK && data->error == EOK)
                    data->error = r; /* the page stays modified */
            }
            continue;
        }
        if (r != EOK) {
            if (data->error == EOK)
                data->error = r;
            if (r == ETIMEDOUT)
                data->timed_out = true;
            continue;
        }

        /* A size that lags may have cut this write short, and what the page
         * holds past it may be a store the file has bytes for: the growth that
         * reads them in keeps it only in a modified page (read_grown).
         */
        if (!data->lagging || off + QUANTUM_SIZE <= obp->mem.mm.size)
            pa_pq_and_not_flags(pq, PAQ_FLAG_MODIFIED);
        proc_pgrp_window(PGRP_WINDOW_MSYNC_PAGE);
    }
    return EOK;
}


/* Write the modified pages of the range of data->mm to the file, once the
 * stores to them are collected (collect), and have the file keep them with
 * MS_SYNC in flags. A growth of the file that cannot be read in does not stop
 * the pages below the size the object has: it comes after their errors.
 *
 * Return value: EOK, or the first error.
 */
static int write_pages(path_object_t *obp,
                       struct sync_data *data,
                       off64_t end,
                       int flags)
{
    int r = memobj_pmem_walk(MPW_SYSRAM, obp, data->mm->offset, end - 1,
                             pmem_off, data);

    if (r == EOK)
        r = data->error;
    if (r == EOK && (flags & MS_SYNC))
        r = fdatasync_by(obp, data->end_ns);
    return r;
}


/* Collect the stores of the range, as mode says, then ask for the file's size,
 * then write: no store this call collects is newer than the size that decides
 * how much of its page is written and whether the page stays modified. With no
 * size from the file's server, msync() writes nothing, so that it does not grow
 * a file that may have been truncated: the pages stay modified. munmap() and
 * exit write up to the size the object has, as there may be no later chance.
 */
static int write_back(path_object_t *obp,
                      struct sync_data *data,
                      off64_t end,
                      int flags,
                      enum collect_mode mode)
{
    int collect_err = collect(obp, NULL, data->mm->offset, end, mode);
    int unsized = EOK;
    int size_err = writeback_size(obp, data->caller, data->end_ns, &unsized);
    int r;

    if (unsized != EOK && data->caller)
        return collect_err != EOK ? collect_err : size_err;
    data->error = EOK;
    data->lagging = size_err != EOK;
    r = write_pages(obp, data, end, flags);

    /* A failed collection comes first, as it came first. A growth that could
     * not be read in comes last: the pages below the size the object has are
     * written all the same, and their errors are the ones the call is about.
     */
    if (collect_err != EOK)
        return collect_err;
    return r != EOK ? r : size_err;
}


/* Write back mm as flags ask, for process caller, and with MS_INVALIDATE read
 * its range again in place, unless discard (the debug arm below). end_ns, which
 * an invalidating msync() sets before it takes the first object lock (mm_sync),
 * ends the waits of the call: the write-back (the size it asks for, the start
 * of each write and the sync), and the size the invalidation asks for and its
 * reads. A call that does not invalidate has 0, and its write-backs keep the
 * limits they have without one.
 */
static int sync_mapping(path_object_t *obp,
                        struct mm_map *mm,
                        int flags,
                        pid_t caller,
                        bool discard,
                        uint64_t end_ns)
{
    struct sync_data data = {.obp = obp};
    bool writes = flags & (MS_SYNC | MS_ASYNC);
    off64_t end;
    int r;

    data.mm = mm;
    data.caller = caller;
    data.end_ns = end_ns;
    if (!map_end(mm, &end))
        return EOVERFLOW;

    if (writes) {
        r = write_back(obp, &data, end, flags, COLLECT_CLEAN);
        if (r != EOK)
            return r; /* the mappings stay as they are */
    }
    if (!(flags & MS_INVALIDATE))
        return EOK;
    if (!discard) {
        bool skipped;
        int look_err, unsized;

        /* Read again in place, below the file's size (asked for here when no
         * write-back has, so that a shrink or a growth is taken first): every
         * mapping keeps its entries, and an access after the call reads the
         * file's bytes. A page with a store that is not written (none was asked
         * for, or a write failed, or it was made meanwhile) is left as it is,
         * with the store. Stores through a MAP_NOSYNCFILE mapping are not seen,
         * and the file's bytes go over them. The object's file time stays: it
         * says when every page was read, which a range does not. A page whose
         * look failed, or with more mappings than a merge takes (EAGAIN), is
         * left too, and the call fails with that error after the rest, also
         * when a later read fails.
         */
        if (!writes) {
            r = writeback_size(obp, caller, end_ns, &unsized);
            if (r != EOK)
                return r;
        }
        r = refresh_range(obp, mm->offset, min(end, obp->mem.mm.size), caller,
                          end_ns, &skipped, &look_err);
        return look_err != EOK ? look_err : r;
    }

    /* A debug arm (PGRP_DEBUG_MSYNC_DISCARD): unmapped, and the stores they had
     * taken in the same step: none is lost, and none comes after. What that
     * found is written with a size asked for after it.
     */
    r = writes ? write_back(obp, &data, end, flags, COLLECT_UNMAP)
               : collect(obp, NULL, mm->offset, end, COLLECT_UNMAP);
    if (r != EOK)
        return r;
    /* A page with a store is kept: it is not the cache that is asked to go. */
    return memobj_pmem_walk(MPW_SYSRAM, obp, mm->offset, end - 1, drop_clean,
                            NULL);
}


/* The write-back for munmap of mm, a shared mapping of a file. Its entries go
 * in the step that takes their stores, before the write-back, which may wait on
 * the file's server for long: a store of another thread of the process after
 * that faults, and no store sets a bit that the unmap that follows would
 * discard.
 *
 * When that step fails, the entries it did not reach stay, with their bits: the
 * write-back that follows (sync_mapping) collects them without removing them
 * and writes the pages at once. The call then returns the error, and its caller
 * takes what is left with mm_unmap_stored, which keeps the stores of the time
 * since in the pages' modified flag, for a later write-back while the object
 * lives: a later mapping's, or the cleaner's once no mapping is left
 * (mm_fd_write_retry).
 */
int mm_sync_unmapping(path_object_t *obp, struct mm_map *mm)
{
    off64_t end;
    int collect_err, r;

    if (!map_end(mm, &end))
        return EOVERFLOW;

    /* Most mappings that go (a program's text, at every exit) stored nothing:
     * take this mapping's own stores, which is a call per window of 64 pages,
     * and go no further, no stat and no walk of the other mappings, when no
     * page of its range holds one.
     */
    if (!can_store(mm) ||
        !atomic_load_explicit(&obp->mem.mm.needssync, memory_order_relaxed))
        return EOK;
    collect_err = collect(obp, mm, mm->offset, end, COLLECT_HARVEST);
    if (collect_err == EOK &&
        memobj_pmem_walk(MPW_SYSRAM, obp, mm->offset, end - 1, find_modified,
                         NULL) != EBUSY)
        return EOK;
    r = sync_mapping(obp, mm, MS_ASYNC, 0, false, 0);
    if (collect_err != EOK)
        r = collect_err;
    if (r != EOK) {
        /* A failure of its own: the cleaner's tries count from none again. */
        obp->mem.mm.flags =
            (obp->mem.mm.flags & ~MM_FDMEM_TRIES_MASK) | MM_FDMEM_WRITE_FAILED;
    }
    return r;
}


struct unwritten {
    size_t pages;
    off64_t first;
};

static int count_modified(path_object_t *obp,
                          off64_t off,
                          struct pa_quantum *pq,
                          size_t num,
                          void *d)
{
    struct unwritten *u = d;

    (void) obp;
    for (size_t i = 0; i < num; ++i, ++pq, off += QUANTUM_SIZE) {
        if ((pa_pq_flags(pq) & PAQ_FLAG_MODIFIED) && u->pages++ == 0)
            u->first = off;
    }
    return EOK;
}


/* The most such lines in one period. */
#define DISCARD_LOGS 8
#define DISCARD_LOG_PERIOD_S 10

/* Say that stores are being lost: the object of a file, one of whose mappings
 * went with a failed write-back, is about to free pages that are still
 * modified. Only the cleaner calls this, one object at a time. An object no
 * write-back failed for costs one test, so a modified page of a MAP_NOSYNCFILE
 * mapping, which is never to be written, is not reported by itself.
 */
void mm_fd_log_discard(path_object_t *obp)
{
    static time_t since;
    static unsigned logged, dropped;
    struct unwritten u = {0};
    struct timespec now = {0};
    char more[48] = "";
    int has_lock;

    if (!(obp->mem.mm.flags & MM_FDMEM_WRITE_FAILED))
        return;
    has_lock = memobj_cond_lock(obp);
    (void) memobj_pmem_walk(MPW_SYSRAM, obp, 0, INT64_MAX, count_modified, &u);
    if (!has_lock)
        memobj_unlock(obp);
    if (!u.pages)
        return;
    (void) clock_gettime(CLOCK_MONOTONIC, &now);
    if (now.tv_sec - since >= DISCARD_LOG_PERIOD_S) {
        since = now.tv_sec;
        logged = 0;
    }
    if (logged >= DISCARD_LOGS) {
        ++dropped;
        return;
    }
    ++logged;
    if (dropped)
        snprintf(more, sizeof more, "; %u earlier report(s) not logged",
                 dropped);
    dropped = 0;
    /* The name last: a long one may be cut by the log line's size. */
    root_log(
        "mmap: discarding %zu unwritten page(s) of dev %#llx ino %llu from "
        "offset %#llx%s (%s)\n",
        u.pages, (unsigned long long) obp->fdmem.dev,
        (unsigned long long) obp->fdmem.ino, (unsigned long long) u.first, more,
        obp->fdmem.name ? obp->fdmem.name : "no name");
}


/* Remove the entries of mm that are left, after mm_sync_unmapping failed to
 * take them, and take their stores into the pages' modified flag, so that none
 * is lost to the unmap; entries that cannot be removed here have their bits
 * looked up (last_look), as the caller removes them whatever this returns.
 * Called with obp locked.
 */
int mm_unmap_stored(path_object_t *obp, struct mm_map *mm)
{
    off64_t end;

    if (!map_end(mm, &end))
        return EOVERFLOW;
    return collect(obp, mm, mm->offset, end, COLLECT_UNMAP_LAST);
}


_Static_assert(MM_FD_WRITE_TRIES <=
                   (MM_FDMEM_TRIES_MASK >> MM_FDMEM_TRIES_SHIFT),
               "the cleaner's tries fit their field of the flags");

/* The cleaner's tries at the pages since MM_FDMEM_WRITE_FAILED was set. */
static unsigned write_tries(const path_object_t *obp)
{
    return (obp->mem.mm.flags & MM_FDMEM_TRIES_MASK) >> MM_FDMEM_TRIES_SHIFT;
}

/* Whether the mapped-file cleaner is to try the write-back of obp, which no
 * mapping has, again before it frees it (mm_fd_write_retry). Read by the
 * cleaner and by fdmem_done with no reference to obp left.
 */
bool mm_fd_write_due(const path_object_t *obp)
{
    return (obp->mem.mm.flags & MM_FDMEM_WRITE_FAILED) &&
           write_tries(obp) < MM_FD_WRITE_TRIES;
}

/* The policy for the pages a write-back could not write when their file's last
 * mapping went (mm_sync_unmapping, at munmap or exit): the object, with no
 * mapping left, keeps them modified for MM_FD_WRITE_TRIES more write-backs,
 * which the mapped-file cleaner makes MM_FD_RETRY_S to MM_FD_RETRY_S + 1
 * seconds apart, and this is one of them. A try writes every modified page of
 * the object below the size it asks the file's server for, as munmap's
 * write-back does; once none is left the object goes as any other. A try that
 * cannot ask the size writes nothing. Its stat and growth, and the start of
 * each write, have MM_SIZE_WAIT_MAX_NS in all, and a write is given up at that
 * time too: the cleaner serves every file, and a server must not hold it. As a
 * write given up may still land, a try that times out is the last. After the
 * last failed try, or at once when the cleaner is forced (memory is low, or
 * more unmapped files wait than MMAPFD_STALES_HIGHWATER), the pages are
 * discarded, and the loss is logged (mm_fd_log_discard). A mapping of the file
 * made meanwhile takes the object back with its pages, and its own write-backs
 * write them; no try is made while it lasts. Called with obp unlocked and
 * referenced.
 */
void mm_fd_write_retry(path_object_t *obp)
{
    struct sync_data data = {
        .obp = obp,
        .end_ns = root_now_ns() + MM_SIZE_WAIT_MAX_NS,
        .bounded = true,
    };
    int unsized = EOK;
    int r = EOK;
    bool timed_out = false;
    unsigned tries;

    memobj_lock(obp);
    if (!mm_fd_write_due(obp) || obp->mem.mm.refs) {
        memobj_unlock(obp);
        return;
    }
    if (memobj_pmem_walk(MPW_SYSRAM, obp, 0, INT64_MAX, find_modified, NULL) ==
        EBUSY) {
        int size_err = writeback_size(obp, 0, data.end_ns, &unsized);

        r = unsized;
        timed_out = unsized == ETIMEDOUT || size_err == ETIMEDOUT;
        if (r == EOK) {
            data.lagging = size_err != EOK;
            r = memobj_pmem_walk(MPW_SYSRAM, obp, 0, INT64_MAX, pmem_off,
                                 &data);
            if (r == EOK)
                r = data.error;
            if (r == EOK)
                r = size_err;
            timed_out = timed_out || data.timed_out || r == ETIMEDOUT;
        }
        if (r == EOK && memobj_pmem_walk(MPW_SYSRAM, obp, 0, INT64_MAX,
                                         find_modified, NULL) == EBUSY)
            r = EAGAIN; /* a size that lags kept a page modified */
    }
    /* A timeout anywhere in the try, whatever error came first, ends them. */
    tries = r == EOK ? 0 : timed_out ? MM_FD_WRITE_TRIES : write_tries(obp) + 1;
    obp->mem.mm.flags &= ~MM_FDMEM_TRIES_MASK;
    obp->mem.mm.flags |= tries << MM_FDMEM_TRIES_SHIFT;
    if (r == EOK)
        obp->mem.mm.flags &= ~(unsigned) MM_FDMEM_WRITE_FAILED;
    memobj_unlock(obp);
}


int as_msync(pid_t pid, process_t *prp, uintptr_t vaddr, size_t len, int flags)
{
    int r;
    struct map_set ms;
    struct mm_map *mm;
    struct mm_object_ref * or ;
    path_object_t *obp;
    root_process_t *tmp = (pid != 0) ? root_proc(pid) : NULL;
    int first_err = EOK;

    /* MS_SYNC and MS_ASYNC are mutually exclusive */
    if ((flags & (MS_SYNC | MS_ASYNC)) == (MS_SYNC | MS_ASYNC))
        return EINVAL;

    if (!tmp)
        return EINVAL;
    r = map_isolate(&ms, &tmp->map, vaddr, len, MI_SPLIT);
    if (r != EOK)
        goto fail1;

    /* We have to make sure there are extra threads available when we go to
     * write a page out.
     */
    if (proc_thread_pool_reserve() != 0) {
        r = EAGAIN;
        goto fail2;
    }
    proc_lock_owner_mark(pid);

    if (flags & MS_INVALIDATE_ICACHE) {
        /* RISC-V needs an explicit fence.i on every hart after loader writes.
         * Skip the broadcast if no isolated mapping is executable — POSIX
         * scopes MS_INVALIDATE_ICACHE to PROT_EXEC regions, and a fence.i IPI
         * to every hart is not free.
         */
        for (mm = ms.first; mm != ms.last->next; mm = mm->next) {
            if (mm->mmap_flags & PROT_EXEC)
                break;
        }
        if (mm != ms.last->next) {
            r = kernel_icache_sync_all(tmp->adp);
            if (r != EOK)
                goto fail3;
        }
    }

    if (!(flags & MS_CACHE_ONLY)) {
        /* One limit for an invalidation's waits, as all of them are made with
         * the address space locked: for every object lock, size, read, flush
         * and the start of each write, from here. A call that does not
         * invalidate has none.
         */
        uint64_t end_ns =
            (flags & MS_INVALIDATE) ? root_now_ns() + MM_SIZE_WAIT_MAX_NS : 0;
        bool discard = false;

#ifdef CONFIG_DEBUG_INJECT
        discard = (flags & MS_INVALIDATE) &&
                  __atomic_load_n(&tmp->msync_discard, __ATOMIC_RELAXED);
#endif

        /* Past the limit, the mappings left get no I/O either, and the call
         * fails with ETIMEDOUT unless an earlier error came first.
         */
        for (mm = ms.first; mm != ms.last->next; mm = mm->next) {
            if (end_ns && root_now_ns() >= end_ns) {
                if (first_err == EOK)
                    first_err = ETIMEDOUT;
                break;
            }
            or = mm->obj_ref;
            if (or) {
                obp = or->obp;

                if ((flags & MS_INVALIDATE) ||
                    ((flags & (MS_SYNC | MS_ASYNC)) &&
                     !(mm->mmap_flags & MAP_NOSYNCFILE))) {
                    int has_lock;

                    /* The lock is waited for until the limit at most. */
                    if (memobj_cond_lock_until(obp, end_ns, &has_lock) != EOK) {
                        if (first_err == EOK)
                            first_err = ETIMEDOUT;
                        break;
                    }
                    if (obp->hdr.type == OBJECT_MEM_FD &&
                        (atomic_load_explicit(&obp->mem.mm.needssync,
                                              memory_order_relaxed) ||
                         (flags & MS_INVALIDATE))) {
                        /* if the caller specified MS_INVALIDATE on a NOSYNCFILE
                         * mapping, skip the MS_SYNC/MS_ASYNC processing
                         */
                        int sync_flags = (mm->mmap_flags & MAP_NOSYNCFILE)
                                             ? flags & ~(MS_SYNC | MS_ASYNC)
                                             : flags;
                        int sr = sync_mapping(obp, mm, sync_flags, pid, discard,
                                              end_ns);

                        if (sr != EOK && first_err == EOK)
                            first_err = sr;
                    }
                    if (!has_lock)
                        memobj_unlock(obp);
                }
            }
        }
    }

fail3:
    proc_thread_pool_reserve_done();
    if (r == EOK)
        r = first_err;

fail2:
    map_coalese(&ms);

fail1:
    return r;
}
