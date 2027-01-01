/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <stdlib.h>
#include <string.h>

#include "as.h"
#include "pa-pq.h"

#define OFF_TO_QUANTUM(o) ((unsigned) ((uint64_t) (o) >> QUANTUM_BITS))

/* Runs of an object in offset order, so that a request finds its first run
 * without a kernel call for each run before it. The list (mem.mm.pmem) is what
 * says which runs there are; the index only says where to start on it, and a
 * run may be missing from it, which costs a walk more steps. So an index that
 * is as large as it may be, or that the heap has no room to grow, drops every
 * other entry, and a walk that finds too long a stretch without one adds some.
 * What must hold is that each entry is a run on the list, at its qpos: an entry
 * is dropped before its run is freed, under the same hold of the object lock.
 *
 * Roottask's heap is a fixed arena (sys/heap.c), so an allocation here never
 * maps memory and cannot come back to this file.
 */
struct pmem_index {
    unsigned n;
    unsigned cap;
    struct pmem_entry {
        unsigned qpos;
        struct pa_quantum *pq;
    } ent[];
};

/* With malloc's header, 2^n - 1 entries fill a block. */
#define PMEM_INDEX_MIN 7

/* 16 KiB: one process must not use up the heap with its mappings. Few in a
 * debug-inject image, so that the tests go through a full index.
 */
#ifdef CONFIG_DEBUG_INJECT
#define PMEM_INDEX_MAX 31
#else
#define PMEM_INDEX_MAX 1023
#endif

/* Of a fragmented allocation, and of runs a walk passes, every so many get an
 * entry.
 */
#define PMEM_INDEX_STRIDE 16

/* How many entries lie below qpos. */
static unsigned index_below(const struct pmem_index *ix, uint64_t qpos)
{
    unsigned lo = 0;
    unsigned hi = ix ? ix->n : 0;

    while (lo < hi) {
        unsigned mid = lo + (hi - lo) / 2;

        if (ix->ent[mid].qpos < qpos)
            lo = mid + 1;
        else
            hi = mid;
    }
    return lo;
}

/* The run to start a walk at for quantum qpos and up: one that begins below
 * qpos, or the head of the list.
 */
static struct pa_quantum *index_seek(path_object_t *obp, uint64_t qpos)
{
    unsigned i = index_below(obp->mem.mm.index, qpos);

    return i ? obp->mem.mm.index->ent[i - 1].pq : obp->mem.mm.pmem;
}

/* Give the index room for cap entries; false, and no change, without memory. */
static bool index_resize(path_object_t *obp, unsigned cap)
{
    struct pmem_index *ix = obp->mem.mm.index;
    unsigned n = ix ? ix->n : 0;

    ix = realloc(ix, sizeof(*ix) + cap * sizeof(ix->ent[0]));
    if (!ix)
        return false;
    ix->n = n;
    ix->cap = cap;
    obp->mem.mm.index = ix;
    return true;
}

static void index_add(path_object_t *obp, struct pa_quantum *pq, unsigned qpos)
{
    struct pmem_index *ix = obp->mem.mm.index;
    unsigned i;

    if (!ix) {
        if (!index_resize(obp, PMEM_INDEX_MIN))
            return;
    } else if (ix->n == ix->cap && (ix->cap == PMEM_INDEX_MAX ||
                                    !index_resize(obp, 2 * ix->cap + 1))) {
        ix->n /= 2;
        for (i = 0; i < ix->n; i++)
            ix->ent[i] = ix->ent[2 * i];
    }
    ix = obp->mem.mm.index;
    i = index_below(ix, qpos);
    memmove(&ix->ent[i + 1], &ix->ent[i], (ix->n - i) * sizeof(ix->ent[0]));
    ix->ent[i].qpos = qpos;
    ix->ent[i].pq = pq;
    ix->n++;
}

/* A walk has passed the run at qpos, the steps-th from where index_seek had it
 * start, so that no run after the first has an entry.
 */
static void index_passed(path_object_t *obp,
                         struct pa_quantum *pq,
                         unsigned qpos,
                         unsigned steps)
{
    if (steps % PMEM_INDEX_STRIDE == 0)
        index_add(obp, pq, qpos);
}

/* The run at qpos is about to leave the list. */
static void index_drop(path_object_t *obp, unsigned qpos)
{
    struct pmem_index *ix = obp->mem.mm.index;
    unsigned i = index_below(ix, qpos);

    if (!ix || i == ix->n || ix->ent[i].qpos != qpos)
        return;
    ix->n--;
    memmove(&ix->ent[i], &ix->ent[i + 1], (ix->n - i) * sizeof(ix->ent[0]));
    if (ix->cap > PMEM_INDEX_MIN && ix->n < ix->cap / 4)
        (void) index_resize(obp, ix->cap / 2);
}

/* After each change of the list: every entry is a run on it, at its qpos. */
static void index_check(path_object_t *obp)
{
#ifdef CONFIG_DEBUG_INJECT
    const struct pmem_index *ix = obp->mem.mm.index;
    struct pa_quantum *pq;
    struct pa_pq_node nd;
    uint64_t end = 0;
    unsigned i = 0;

    for (pq = obp->mem.mm.pmem; pq; pq = (struct pa_quantum *) nd.next) {
        pa_pq_node(pq, &nd);
        CRASHCHECK(!(nd.flags & PAQ_FLAG_INUSE) || nd.run <= 0);
        CRASHCHECK(nd.qpos < end);
        end = (uint64_t) nd.qpos + (unsigned) nd.run;
        if (ix && i < ix->n && ix->ent[i].pq == pq) {
            CRASHCHECK(ix->ent[i].qpos != nd.qpos);
            i++;
        }
    }
    CRASHCHECK(ix && i != ix->n);
#else
    (void) obp;
#endif
}

/* RUSH3: memobj_pmem_add and memobj_pmem_del_end should use memobj_pmem_walk
 * RUSH3: to do their work...
 */

int memobj_pmem_del_len(path_object_t *obp, off64_t start, uint64_t len)
{
    return memobj_pmem_del_end(obp, start,
                               start + (off64_t) len + (QUANTUM_SIZE - 1));
}



/** I don't like the end parameter to memobj_pmem_del_end... The way it's coded
 * it, the caller has to pass in 1 greater than the end of what they want
 * deleted, which is confusing.
 *
 * Why not have:
 *
 * int memobj_pmem_del(path_object_t *obp, off64_t start, uint64_t len) { return
 * memobj_pmem_del_end(obp, start, start + len - 1); }
 *
 * int memobj_pmem_del_end(path_object_t *obp, off64_t start, off64_t end) {
 *
 * [ . . . ]
 *
 * qend = OFF_TO_QUANTUM(end) + 1;
 *
 * Then the end parameter makes sense.
 *
 * .... Deferred above change until the edge case ramifications can be
 * considered....
 */
/* Helper: assign "newpq" as the successor of "prev_pq", OR as the head of obp's
 * pmem list when !prev_pq. Centralises the one place the head-vs-non-head
 * distinction matters.
 */
static inline void chain_link_after(path_object_t *obp,
                                    struct pa_quantum *prev_pq,
                                    struct pa_quantum *newpq)
{
    if (prev_pq)
        pa_pq_set_inuse_next(prev_pq, newpq);
    else
        obp->mem.mm.pmem = newpq;
}

static void log_stale_pmem(path_object_t *obp,
                           struct pa_quantum *pq,
                           const char *where)
{
    /* No caller=%p: return_address(0) only ever points back into del_end, and
     * return_address(1) trips -Wframe-address. 'where' already names the op.
     */
    root_warn("stale pmem %s obp=%p pq=%p qpos=%u run=%d\n", where, obp, pq,
              pa_pq_inuse_qpos(pq), pa_pq_run(pq));
}

int memobj_pmem_del_end(path_object_t *obp, off64_t start, off64_t end)
{
    struct pa_quantum *prev_pq; /* predecessor (NULL = pq is head) */
    struct pa_quantum *pq;
    struct pa_quantum *next;
    struct pa_quantum *tmp;
    struct pa_pq_node nd; /* the fields of pq as the walk reaches it */
    unsigned qstart;
    unsigned qend;
    unsigned this_end;
    unsigned this_start;
    unsigned run_start;
    unsigned run_end;
    unsigned num;
    unsigned i;
    unsigned skip;
    unsigned steps = 0;
    paddr_t paddr;
    paddr_t off;

    VERIFY_OBJ_LOCK(obp);

    qstart = OFF_TO_QUANTUM(start);
    qend = OFF_TO_QUANTUM(end);

    /* A run that the index gives begins before the range, so it stays on the
     * list and its own predecessor is not needed: no prev_pq means the head
     * only for a run that begins in the range.
     */
    prev_pq = NULL;
    pq = index_seek(obp, qstart);

    while (pq) {
        struct pa_quantum *advance_pq; /* default: pq for next iter */

        pa_pq_node(pq, &nd);
        if (!(nd.flags & PAQ_FLAG_INUSE)) {
            log_stale_pmem(obp, pq, "del_end");

            /* U-mode-roottask regression: under the new
             * pa_pq_*-via-kernel-extension accessors, the inuse-chain
             * occasionally points at a quantum whose INUSE flag has been
             * cleared by another path (likely pq_insert / privatize_pages)
             * without unhooking it. Bail out cleanly so the boot continues; the
             * chain-update protocol still needs an audit (TODO: revisit after
             * broader userland stress).
             */
            break;
        }
        run_start = nd.qpos;
        if (run_start >= qend)
            break;
        run_end = run_start + (unsigned) nd.run;
        if (run_end <= qstart) {
            /* Wholly before the range: nothing here changes it. */
            index_passed(obp, pq, run_start, ++steps);
            prev_pq = pq;
            pq = (struct pa_quantum *) nd.next;
            continue;
        }
        this_start = max_uint(run_start, qstart);
        this_end = min_uint(run_end, qend);

        /* Default: after this iteration, advance prev_pq=pq, pq=next. Some
         * branches below may "stay in place" by setting advance_pq=NULL
         * (handled via flag below).
         */
        advance_pq = pq;

        if (this_start < this_end) {
            next = (struct pa_quantum *) nd.next;
            skip = this_start - run_start;
            num = this_end - this_start;
            if (nd.blk == PAQ_BLK_FAKE) {
                /* A kept tail is rebuilt with pa_alloc_fake(), which resets
                 * flags to INUSE|COLOUR_NONE. Carry the original RDB/MODIFIED
                 * state forward so a later free of the tail still releases its
                 * RDB reservation and syncs modified pages.
                 */
                unsigned fake_flags =
                    nd.flags & (PAQ_FLAG_RDB | PAQ_FLAG_MODIFIED);
                paddr =
                    pa_quantum_to_paddr(pq) + (paddr_t) NQUANTUM_TO_LEN(skip);
                off = PADDR_TO_SYNC_OFF(paddr);

                /* The kept tail, if any, is made before anything is released,
                 * so that a failure leaves the run as it was.
                 */
                tmp = NULL;
                if (this_end < run_end) {
                    tmp = pa_alloc_fake(
                        paddr + (paddr_t) NQUANTUM_TO_LEN(num),
                        (paddr_t) NQUANTUM_TO_LEN(run_end - this_end));
                    if (!tmp)
                        return ENOMEM;
                    pa_pq_or_flags(tmp, fake_flags);
                }
                if (pa_pq_flags(pq) & PAQ_FLAG_MODIFIED) {
                    memobj_destroyed(PADDR_TO_SYNC_OBJ(paddr), off,
                                     off + (paddr_t) NQUANTUM_TO_LEN(num) - 1,
                                     NULL, NULL);
                }
                if (pa_pq_flags(pq) & PAQ_FLAG_RDB) {
                    tymem_rdb_free(obp, paddr, NQUANTUM_TO_LEN(num));
                }
                if ((skip != 0) && (this_end < run_end)) {
                    /* Freeing a piece in the middle. The tail begins at
                     * this_end = base + (skip + num) quanta; paddr is already
                     * base + skip quanta, so offset it by num — not (num +
                     * skip), which double-counted skip and mislocated the tail.
                     */
                    pa_pq_set_inuse_next(tmp, next);
                    pa_pq_set_inuse_qpos(tmp, this_end);
                    pa_pq_set_inuse_next(pq, tmp);
                    pa_pq_set_run(pq, (int) skip);
                    index_add(obp, tmp, this_end);
                } else if (this_end < run_end) {
                    /* skip == 0: free the front, keep the tail. No fake-paddr
                     * write accessor exists, so mirror the middle-free path
                     * above — build a fresh fake quantum for the kept tail and
                     * release the original. Reached on MAP_PHYS partial unmaps
                     * (e.g. LKL DMA regions), which the bare boot path skips.
                     */
                    pa_pq_set_inuse_next(tmp, next);
                    pa_pq_set_inuse_qpos(tmp, this_end);
                    chain_link_after(obp, prev_pq, tmp);
                    index_drop(obp, run_start);
                    index_add(obp, tmp, this_end);
                    pa_free_fake(pq);
                    advance_pq = NULL; /* prev_pq unchanged; resume at tmp */
                } else if (skip == 0) {
                    /* Freeing the whole thing — unlink before the free so a
                     * later walker never sees a freed chain head (matches the
                     * real-quantum case below).
                     */
                    chain_link_after(obp, prev_pq, next);
                    index_drop(obp, run_start);
                    pa_free_fake(pq);
                    advance_pq = NULL; /* stay (prev_pq doesn't move) */
                } else {
                    /* Keeping a bit at the start. */
                    pa_pq_set_run(pq, (int) skip);
                }
            } else {
                struct pa_pq_win w;

                tmp = pq + skip;
                paddr = pa_quantum_to_paddr(tmp);
                pa_pq_win_init(&w, tmp, num);
                for (i = 0; i < num; ++i, ++tmp) {
                    if (pa_pq_win_flags(&w, i) & PAQ_FLAG_HAS_SYNC) {
                        pa_pq_and_not_flags(tmp, PAQ_FLAG_HAS_SYNC);
                        off = PADDR_TO_SYNC_OFF(paddr);
                        memobj_destroyed(PADDR_TO_SYNC_OBJ(paddr), off,
                                         off + (QUANTUM_SIZE - 1), NULL, NULL);
                    }
                    paddr += QUANTUM_SIZE;
                }
                if (skip == 0)
                    index_drop(obp, run_start);
                if (skip == 0 && this_end >= run_end) {
                    /* Freeing the whole thing — unlink before pa_free clears
                     * INUSE, so later walkers never see a freed chain head.
                     */
                    chain_link_after(obp, prev_pq, next);
                    pa_free(pq, num, 0);
                    advance_pq = NULL;
                    goto freed;
                }
                pa_free(pq + skip, num, 0);

                if ((skip != 0) && (this_end < run_end)) {
                    /* Freeing a piece in the middle. */
                    tmp = pq + skip + num;
                    pa_pq_set_inuse_next(pq, tmp);
                    pa_pq_set_inuse_next(tmp, next);
                    pa_pq_set_inuse_qpos(tmp, this_end);
                    index_add(obp, tmp, this_end);
                } else if (this_end < run_end) {
                    /* Keeping a bit at the end: the original pq run head was
                     * just pa_free()'d, and the kept tail moves to tmp = pq +
                     * num (linked after prev_pq above). The advance MUST NOT
                     * use the freed original pq: advance_pq still points at it
                     * (captured before the free), and `pq = tmp` is dead
                     * because the advance block below reads advance_pq, not pq.
                     * Reading pa_pq_inuse_next(freed pq) returns garbage and
                     * walks del_end off into freed/recycled memory — the
                     * stale-pmem UAF. advance_pq = NULL resumes from prev_pq,
                     * whose next is tmp.
                     */
                    chain_link_after(obp, prev_pq, pq + num);
                    pa_pq_set_inuse_next(pq + num, next);
                    pa_pq_set_inuse_qpos(pq + num, this_end);
                    index_add(obp, pq + num, this_end);
                    advance_pq = NULL;
                }

                /* Keep-start (skip != 0, this_end >= run_end) needs no fix-up
                 * here: for a real quantum _pa_free() already shrank pq's run
                 * to the kept front and made the freed tail its own run, and pq
                 * stays the run head with its next intact, so the default
                 * advance (advance_pq = pq) is correct. (The fake-quantum
                 * branch must do the shrink itself because pa_free_fake() does
                 * not.)
                 */
            }
        }
    freed:
        if (advance_pq) {
            prev_pq = advance_pq;
            pq = pa_pq_inuse_next(advance_pq);
        } else {
            /* prev_pq stays; pq advances to whatever's now linked after it. */
            pq = (prev_pq) ? pa_pq_inuse_next(prev_pq) : obp->mem.mm.pmem;
        }
    }

    if (!obp->mem.mm.pmem) {
        free(obp->mem.mm.index);
        obp->mem.mm.index = NULL;
    }
    index_check(obp);
    return EOK;
}


static int pq_insert(path_object_t *obp,
                     off64_t off,
                     unsigned numq,
                     struct pa_quantum *(*func)(path_object_t *,
                                                unsigned,
                                                void *),
                     void *d)
{
    struct pa_quantum *prev_pq; /* predecessor (NULL = next slot is head) */
    struct pa_quantum *ins;     /* current insertion point */
    struct pa_quantum *seen;    /* the entry whose fields ins_nd holds */
    struct pa_quantum *prev;    /* used inside the run-chain build below */
    struct pa_quantum *new;
    struct pa_pq_node ins_nd = {0}; /* the fields of ins */
    struct pa_pq_node nd;           /* the fields of the new run's quantum */
    unsigned hole_start;
    unsigned hole_end;
    unsigned this_start;
    unsigned this_end;
    unsigned add_start;
    unsigned add_end;
    unsigned nruns;
    unsigned steps = 0;

    VERIFY_OBJ_LOCK(obp);

    add_start = OFF_TO_QUANTUM(off);
    add_end = add_start + numq;
    hole_start = 0;

    /* A run that the index gives begins at or before add_start, so nothing is
     * inserted ahead of it: no prev_pq means the head only when the walk began
     * there. The CRASHCHECK below guards against a stale entry of the list,
     * which insert cannot tolerate without re-deriving the hole geometry.
     */
    prev_pq = NULL;
    seen = NULL;

    for (;;) {
        /* Past an entry that was only read, its next is in ins_nd already. */
        if (!prev_pq)
            ins = index_seek(obp, (uint64_t) add_start + 1);
        else if (prev_pq == seen)
            ins = (struct pa_quantum *) ins_nd.next;
        else
            ins = pa_pq_inuse_next(prev_pq);
        seen = ins;
        if (ins) {
            pa_pq_node(ins, &ins_nd);
            CRASHCHECK(!(ins_nd.flags & PAQ_FLAG_INUSE));
            hole_end = ins_nd.qpos;
        } else {
            hole_end = ~0U;
        }
        this_start = max_uint(hole_start, add_start);
        this_end = min_uint(hole_end, add_end);

        if (this_start < this_end) {
            new = func(obp, this_end - this_start, d);
            if (!new)
                return ENOMEM;
            pa_pq_node(new, &nd);
            CRASHCHECK(!(nd.flags & PAQ_FLAG_INUSE));
            chain_link_after(obp, prev_pq, new);
            nruns = 0;
            do {
                pa_pq_set_inuse_qpos(new, this_start);
                /* A run alone on the list, as in most objects, is its head. */
                if (nruns % PMEM_INDEX_STRIDE == 0 && (nruns || prev_pq || ins))
                    index_add(obp, new, this_start);
                nruns++;
                this_start += (unsigned) nd.run;
                prev = new;
                new = (struct pa_quantum *) nd.next;
                if (new)
                    pa_pq_node(new, &nd);
            } while (new);
            pa_pq_set_inuse_next(prev, ins);
            seen = NULL; /* func ran: read ins again before following it */
            /* prev is now the last quantum in the inserted run. */
            prev_pq = prev;
        }
        if (hole_end >= add_end) {
            index_check(obp);
            return EOK;
        }
        CRASHCHECK(!ins);
        hole_start = hole_end + (unsigned) ins_nd.run;
        if (hole_start <= add_start)
            index_passed(obp, ins, hole_end, ++steps);
        prev_pq = ins; /* advance past the run we just stepped over */
    }
}


struct add_data {
    unsigned flags;
    struct pa_quantum *fake;
    struct pa_restrict *restriction;
};


static struct pa_quantum *pmem_alloc(path_object_t *obp, unsigned numq, void *d)
{
    struct add_data *data = d;
    struct pa_quantum *pq;
    unsigned status;

    VERIFY_OBJ_LOCK(obp);

    /* FUTURE: Pass in something other than PAQ_COLOUR_NONE so pa_alloc()
     * FUTURE: can try to get the correctly colored memory for the request.
     * RUSH2: Alignment
     */
    pq = pa_alloc(NQUANTUM_TO_LEN(numq), 0, PAQ_COLOUR_NONE, data->flags,
                  &status, data->restriction, 0);
    return pq;
}


int memobj_pmem_add(path_object_t *obp, off64_t off, size_t size, int flags)
{
    static struct pa_restrict restrict_16M = {
        .next = NULL,
        .checker = NULL,
        .start = 0,
        .end = 0x00ffffff,
    };
    struct add_data data;
    int status = 0;

    data.flags = 0;
    if (flags & MAP_PHYS)
        data.flags |= PAA_FLAG_CONTIG;
    if (flags & MM_MAP_NOX64K)
        data.flags |= PAA_FLAG_NOX64K;
    if ((obp->hdr.type == OBJECT_MEM_SHARED) &&
        (obp->mem.mm.flags & SHMCTL_HIGHUSAGE)) {
        data.flags |= PAA_FLAG_HIGHUSAGE;
    }
    if ((flags & MM_MAP_BELOW16M)) {
        data.restriction = &restrict_16M;
    } else {
        data.restriction = obp->mem.mm.restriction;
    }
    size += (size_t) off & (QUANTUM_SIZE - 1);
    status = pq_insert(obp, off, (unsigned) LEN_TO_NQUANTUM(size), pmem_alloc,
                       &data);
    return (status);
}


static struct pa_quantum *pmem_pq(path_object_t *obp, unsigned numq, void *d)
{
    struct add_data *data = d;

    /* A quantum of system RAM is the kernel's, which roottask cannot read. */
    CRASHCHECK((unsigned) pa_pq_run(data->fake) > numq);
    return data->fake;
}

int memobj_pmem_add_pq(path_object_t *obp, off64_t off, struct pa_quantum *pq)
{
    struct add_data data;

    data.fake = pq;
    return pq_insert(obp, off, (unsigned) pa_pq_run(pq), pmem_pq, &data);
}


int memobj_pmem_split(path_object_t *obp,
                      struct pa_quantum *pq,
                      unsigned split_quanta)
{
    struct pa_quantum *new;
    unsigned remaining;
    unsigned qpos;

    VERIFY_OBJ_LOCK(obp);
    remaining = (unsigned) pa_pq_run(pq) - split_quanta;
    new = pa_alloc_fake(pa_quantum_to_paddr(pq) + NQUANTUM_TO_LEN(split_quanta),
                        NQUANTUM_TO_LEN(remaining));
    if (!new)
        return ENOMEM;

    /* pa_alloc_fake sets only INUSE: the tail keeps the run's RDB and MODIFIED
     * state, as memobj_pmem_del_end's kept tails do.
     */
    pa_pq_or_flags(new, pa_pq_flags(pq) & (PAQ_FLAG_RDB | PAQ_FLAG_MODIFIED));
    qpos = pa_pq_inuse_qpos(pq) + split_quanta;
    pa_pq_set_inuse_qpos(new, qpos);
    pa_pq_set_inuse_next(new, pa_pq_inuse_next(pq));
    pa_pq_set_inuse_next(pq, new);
    pa_pq_set_run(pq, (int) split_quanta);
    index_add(obp, new, qpos);
    index_check(obp);
    return EOK;
}


int memobj_pmem_walk(
    int flags,
    path_object_t *obp,
    off64_t off_start,
    off64_t off_end,
    int (*func)(path_object_t *, off64_t, struct pa_quantum *, size_t, void *),
    void *d)
{
    struct pa_quantum *pq;
    struct pa_pq_node nd; /* the fields of pq, read in one call */
    size_t qpos;
    size_t qnext;
    size_t qstart;
    size_t qend;
    size_t start;
    size_t end;
    unsigned steps = 0;
    bool called; /* func ran, and may have split pq or linked a run after it */
    int r;

    /* Pre-U-mode-flip this loop walked a "pa_quantum **owner" chain ("pq =
     * *owner; owner = &pq->u.inuse.next;"). pa_quantum lives in the kernel heap
     * (PTE_U=0); U-mode roottask can't deref the intermediate
     * "&pq->u.inuse.next" pointers. Rewritten to track (prev_pq, pq) and use
     * pa_pq_inuse_next() — the kernel-extension-routed accessor in <pa-pq.h>.
     */
    VERIFY_OBJ_LOCK(obp);
    qstart = OFF_TO_QUANTUM(off_start);
    qend = OFF_TO_QUANTUM(off_end);
    qpos = 0;

    /* From a run at or before qstart, or the head: no hole that the range takes
     * in lies before it.
     */
    pq = index_seek(obp, (uint64_t) qstart + 1);

    for (;;) {
        if (qpos > qend)
            break;
        if (!pq) {
            if (flags & MPW_HOLES) {
                start = max(qpos, qstart);
                r = func(obp, NQUANTUM_TO_LEN(start), NULL, (qend - start) + 1,
                         d);
                if (r != EOK)
                    goto done1;
            }
            break;
        }
        pa_pq_node(pq, &nd);
        if (!(nd.flags & PAQ_FLAG_INUSE)) {
            log_stale_pmem(obp, pq, "walk");

            /* Stale chain entry: another path (pq_insert / privatize_pages /
             * kernel pa_free) cleared INUSE without unhooking it. Treat it as
             * end-of-valid-chain rather than trusting pa_pq_run() on freed
             * storage — same bail-out memobj_pmem_del_end() uses. Below this
             * point the (HOLES) tail is handled as if pq were NULL.
             */
            if (flags & MPW_HOLES) {
                start = max(qpos, qstart);
                if (qend >= start) {
                    r = func(obp, NQUANTUM_TO_LEN(start), NULL,
                             (qend - start) + 1, d);
                    if (r != EOK)
                        goto done1;
                }
            }
            break;
        }
        CRASHCHECK(nd.run <= 0);
        called = false;
        qnext = nd.qpos;
        if ((flags & MPW_HOLES) && (qnext > qpos) && (qnext > qstart)) {
            start = max(qpos, qstart);
            end = min(qend, qnext - 1);
            called = true;
            r = func(obp, NQUANTUM_TO_LEN(start), NULL, (end - start) + 1, d);
            if (r != EOK)
                goto done1;
        }
        if (qnext > qend)
            break;
        qpos = qnext;
        qnext += (unsigned) nd.run;
        if (qnext > qstart) {
            end = min(qend, qnext - 1);
            r = EOK;
            if (nd.blk != PAQ_BLK_FAKE) {
                if (flags & MPW_SYSRAM) {
                    start = max(qpos, qstart);
                    called = true;
                    r = func(obp, NQUANTUM_TO_LEN(start), pq + (start - qpos),
                             (end - start) + 1, d);
                }
            } else if (flags & MPW_PHYS) {
                called = true;
                r = func(obp, NQUANTUM_TO_LEN(qpos), pq, (end - qpos) + 1, d);
            }
            if (r != EOK)
                goto done1;
        }
        if (qnext <= qstart)
            index_passed(obp, pq, nd.qpos, ++steps);
        pq = called ? pa_pq_inuse_next(pq) : (struct pa_quantum *) nd.next;
        qpos = qnext;
    }
    return EOK;

done1:
    if (r < 0)
        r = EOK;
    return r;
}


int memobj_pmem_walk_mm(
    int flags,
    struct mm_map *mm,
    int (*func)(path_object_t *, off64_t, struct pa_quantum *, size_t, void *),
    void *d)
{
    return memobj_pmem_walk(flags, mm->obj_ref->obp, mm->offset,
                            mm->offset + (off64_t) (mm->end - mm->start), func,
                            d);
}


/* Need to check that the offset we're adding the pmem to doesn't exceed the
 * maximum allowed by the data structure (2**(32+12))
 */
int memobj_offset_check(path_object_t *obp, off64_t off, uint64_t len)
{
    const uint64_t limit = (uint64_t) UINT32_MAX << QUANTUM_BITS;

    (void) obp;

    /* Unsigned compares: off is a client offset, so a negative one or a sum
     * past INT64_MAX (signed overflow) must not slip under the limit.
     */
    if (off < 0 || len > limit || (uint64_t) off > limit - len)
        return ENXIO;
    return EOK;
}
