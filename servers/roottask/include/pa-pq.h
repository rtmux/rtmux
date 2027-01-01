/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * pa_quantum field accessors for U-mode roottask.
 *
 * struct pa_quantum lives in the kernel heap (PTE_U=0); direct field deref from
 * U-mode faults. These inline wrappers route through a single PRIV kernel
 * extension (__KSYS_PRIV_PA_PQ_OP) that does the actual read or write on the
 * kernel side.
 *
 * Use these in place of "pq->flags", "pq->blk", "pq->run", etc.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef _ROOTTASK_PA_PQ_H
#define _ROOTTASK_PA_PQ_H

#include <stdbool.h>
#include <string.h>
#include <sys/types.h>
#include <private/priv-calls.h>
#include <private/pa-pq-op.h>

extern long syscall_priv(int slot, void *data);

/* Internal — issues the kernel extension, returns kap->result. */
static inline uintptr_t _pa_pq_op(struct pa_quantum *pq,
                                  unsigned op,
                                  uintptr_t set,
                                  uintptr_t clr)
{
    struct kcall_args_pa_pq_op kap;
    kap.pq = pq;
    kap.op = op;
    kap.set = set;
    kap.clr = clr;
    kap.result = 0;
    (void) syscall_priv(__KSYS_PRIV_PA_PQ_OP, &kap);
    return kap.result;
}

/* field-by-field accessors (replace direct pq->X derefs) */

/* pq->flags read */
static inline unsigned pa_pq_flags(struct pa_quantum *pq)
{
    return (unsigned) _pa_pq_op(pq, PA_PQ_GET_FLAGS, 0, 0);
}

/* pq->flags read-modify-write: returns OLD value; new = (old & ~clr) | set. Use
 * clr=0 for pure OR ("|="), use set=0 for pure clear ("&= ~clr").
 */
static inline unsigned pa_pq_modify_flags(struct pa_quantum *pq,
                                          unsigned set,
                                          unsigned clr)
{
    return (unsigned) _pa_pq_op(pq, PA_PQ_MODIFY_FLAGS, set, clr);
}

/* Convenience: bitwise OR (was "pq->flags |= bits"). */
static inline void pa_pq_or_flags(struct pa_quantum *pq, unsigned bits)
{
    (void) pa_pq_modify_flags(pq, bits, 0);
}

/* Convenience: bitwise AND-NOT (was "pq->flags &= ~bits"). */
static inline void pa_pq_and_not_flags(struct pa_quantum *pq, unsigned bits)
{
    (void) pa_pq_modify_flags(pq, 0, bits);
}

/* pq->blk read */
static inline int pa_pq_blk(struct pa_quantum *pq)
{
    return (int) _pa_pq_op(pq, PA_PQ_GET_BLK, 0, 0);
}

/* pq->run read (sign-preserving) */
static inline int pa_pq_run(struct pa_quantum *pq)
{
    return (int) (intptr_t) _pa_pq_op(pq, PA_PQ_GET_RUN, 0, 0);
}

/* pq->run write */
static inline void pa_pq_set_run(struct pa_quantum *pq, int run)
{
    (void) _pa_pq_op(pq, PA_PQ_SET_RUN, (uintptr_t) (intptr_t) run, 0);
}

/* pq->u.inuse.qpos read */
static inline unsigned pa_pq_inuse_qpos(struct pa_quantum *pq)
{
    return (unsigned) _pa_pq_op(pq, PA_PQ_GET_INUSE_QPOS, 0, 0);
}

/* pq->u.inuse.qpos write */
static inline void pa_pq_set_inuse_qpos(struct pa_quantum *pq, unsigned qpos)
{
    (void) _pa_pq_op(pq, PA_PQ_SET_INUSE_QPOS, (uintptr_t) qpos, 0);
}

/* pq->u.inuse.next read */
static inline struct pa_quantum *pa_pq_inuse_next(struct pa_quantum *pq)
{
    return (struct pa_quantum *) _pa_pq_op(pq, PA_PQ_GET_INUSE_NEXT, 0, 0);
}

/* pq->u.inuse.next write */
static inline void pa_pq_set_inuse_next(struct pa_quantum *pq,
                                        struct pa_quantum *next)
{
    (void) _pa_pq_op(pq, PA_PQ_SET_INUSE_NEXT, (uintptr_t) next, 0);
}

/* Flags, blk, run, qpos and next of pq in one call, for a walk of the chain
 * that would read three or more of them. The values are as of one moment. Only
 * the fields a quantum in use holds are meaningful (qpos and next).
 */
static inline void pa_pq_node(struct pa_quantum *pq, struct pa_pq_node *out)
{
    struct kcall_args_pa_pq_op kap;

    /* A refused call leaves *out zero: not in use, so a stale entry. */
    memset(&kap, 0, sizeof kap);
    kap.pq = pq;
    kap.op = PA_PQ_GET_NODE;
    (void) syscall_priv(__KSYS_PRIV_PA_PQ_OP, &kap);
    *out = kap.node;
}

/* Place pq, a run that joins an object's list, at qpos, and give its fields as
 * they were before, all in one call. The last run of a chain (next is NULL)
 * gets next as its successor; an earlier one keeps its own.
 */
static inline void pa_pq_place(struct pa_quantum *pq,
                               unsigned qpos,
                               struct pa_quantum *next,
                               struct pa_pq_node *was)
{
    struct kcall_args_pa_pq_op kap;

    /* A refused call leaves *was zero, as pa_pq_node does. */
    memset(&kap, 0, sizeof kap);
    kap.pq = pq;
    kap.op = PA_PQ_SET_INUSE_QPOS;
    kap.set = qpos;
    kap.clr = (uintptr_t) next;
    (void) syscall_priv(__KSYS_PRIV_PA_PQ_OP, &kap);
    *was = kap.node;
}

/* Range accessors: one privileged call for a run of up to PA_PQ_RANGE_MAX
 * quanta where the single-quantum accessors above take one call for each. They
 * cover only quanta of the kernel's array; a fake quantum, or a run that leaves
 * the array, is refused (EINVAL), and the callers below then go a quantum at a
 * time as before.
 */

/* Read the flags of n quanta from pq into out, and then, with a set that is not
 * 0, set those bits on each quantum that has every bit of need (n at most
 * PA_PQ_RANGE_BOTH_MAX). 0, or an errno, and then nothing is changed.
 */
static inline int pa_pq_flags_range(struct pa_quantum *pq,
                                    unsigned n,
                                    uint16_t *out,
                                    unsigned set,
                                    unsigned need)
{
    struct kcall_args_pa_pq_op kap;

    memset(&kap, 0, sizeof kap);
    kap.pq = pq;
    kap.op = set ? PA_PQ_MODIFY_FLAGS_RANGE : PA_PQ_GET_FLAGS_RANGE;
    kap.set = set;
    kap.n = n;
    kap.buf = out;
    kap.tmask = need;
    kap.tval = need;
    return (int) syscall_priv(__KSYS_PRIV_PA_PQ_OP, &kap);
}

/* On each of the n quanta from pq whose flags have (flags & tmask) == tval, set
 * flags = (flags & ~clr) | set.
 *
 * Returns how many matched the test and were written. A tmask of 0 and tval of
 * 0 changes every one. n is at most PA_PQ_RANGE_MAX.
 */
static inline unsigned pa_pq_modify_flags_range(struct pa_quantum *pq,
                                                unsigned n,
                                                unsigned set,
                                                unsigned clr,
                                                unsigned tmask,
                                                unsigned tval)
{
    struct kcall_args_pa_pq_op kap;
    unsigned i, changed;

    memset(&kap, 0, sizeof kap);
    kap.pq = pq;
    kap.op = PA_PQ_MODIFY_FLAGS_RANGE;
    kap.set = set;
    kap.clr = clr;
    kap.n = n;
    kap.tmask = tmask;
    kap.tval = tval;
    if (syscall_priv(__KSYS_PRIV_PA_PQ_OP, &kap) == 0)
        return (unsigned) kap.result;

    /* Not a run of the array: a quantum at a time. A fake quantum is one record
     * for its whole run, so it is the one to change.
     */
    if (pa_pq_blk(pq) == PAQ_BLK_FAKE)
        n = 1;
    for (changed = 0, i = 0; i < n; i++) {
        if ((pa_pq_flags(pq + i) & tmask) == tval) {
            (void) pa_pq_modify_flags(pq + i, set, clr);
            changed++;
        }
    }
    return changed;
}

/* The quanta of the next call over n left: at most PA_PQ_RANGE_MAX. */
static inline unsigned pa_pq_chunk(size_t n)
{
    return n < PA_PQ_RANGE_MAX ? (unsigned) n : PA_PQ_RANGE_MAX;
}

/* Modify the flags of any number of quanta, PA_PQ_RANGE_MAX to a call. */
static inline void pa_pq_modify_flags_all(struct pa_quantum *pq,
                                          size_t n,
                                          unsigned set,
                                          unsigned clr,
                                          unsigned tmask,
                                          unsigned tval)
{
    while (n) {
        unsigned c = pa_pq_chunk(n);

        (void) pa_pq_modify_flags_range(pq, c, set, clr, tmask, tval);
        pq += c;
        n -= c;
    }
}

/* A window onto the flags of the quanta from one start, read PA_PQ_RANGE_MAX at
 * a time as the walk moves along. The values are a snapshot: another thread's
 * change to a quantum after its window was read is not seen, as one a moment
 * after a single read was not. A window may also set flags on the quanta as it
 * reads them (pa_pq_win_init_set); the values are those from before.
 */
struct pa_pq_win {
    struct pa_quantum *base; /* quantum 0 of the window's walk */
    size_t count;            /* quanta in the walk */
    size_t first;            /* index of f[0] */
    unsigned have;           /* valid entries in f */
    unsigned set;            /* flags each read sets ... */
    unsigned need;           /* ... on the quanta that have all of these */
    bool single;             /* the range call was refused: one at a time */
    bool fake;               /* ... and base is a fake run: one record */
    uint16_t f[PA_PQ_RANGE_MAX];
};

static inline void pa_pq_win_init(struct pa_pq_win *w,
                                  struct pa_quantum *base,
                                  size_t count)
{
    w->base = base;
    w->count = count;
    w->first = 0;
    w->have = 0;
    w->set = 0;
    w->need = 0;
    w->single = false;
    w->fake = false;
}

/* As pa_pq_win_init, for a walk that will set flags set on every quantum that
 * has all of need: reading a window does it, in the same call. Quanta past i
 * are then set before pa_pq_win_flags is asked for them. A fake run is left as
 * it is.
 */
static inline void pa_pq_win_init_set(struct pa_pq_win *w,
                                      struct pa_quantum *base,
                                      size_t count,
                                      unsigned set,
                                      unsigned need)
{
    pa_pq_win_init(w, base, count);
    w->set = set;
    w->need = need;
}

/* Read the window that starts at quantum i. Not inline, so that the look at a
 * held window, one for each page of a walk, stays a compare and a load.
 */
static __attribute__((noinline, unused)) void pa_pq_win_fill(
    struct pa_pq_win *w,
    size_t i)
{
    unsigned n = pa_pq_chunk(w->count - i);

    if (w->set && n > PA_PQ_RANGE_BOTH_MAX)
        n = PA_PQ_RANGE_BOTH_MAX;
    w->first = i;
    if (w->single ||
        pa_pq_flags_range(w->base + i, n, w->f, w->set, w->need) != 0) {
        struct pa_pq_node nd;

        if (!w->single) {
            w->single = true;
            pa_pq_node(w->base, &nd);
            w->fake = nd.blk == PAQ_BLK_FAKE;
            if (!w->fake && i)
                pa_pq_node(w->base + i, &nd);
        } else {
            pa_pq_node(w->fake ? w->base : w->base + i, &nd);
        }
        if (!w->fake && w->set && (nd.flags & w->need) == w->need)
            pa_pq_or_flags(w->base + i, w->set);
        w->f[0] = nd.flags;
        n = 1;
    }
    w->have = n;
}

/* Flags of quantum i of the walk, i < count; a window is read when i is not in
 * the one held. i may move in either direction.
 */
static inline unsigned pa_pq_win_flags(struct pa_pq_win *w, size_t i)
{
    if (i < w->first || i - w->first >= w->have)
        pa_pq_win_fill(w, i);
    return w->f[i - w->first];
}

/* Whether the walk is over a fake run. The answer comes with the first window,
 * so a walk that reads the flags anyway makes no call for it.
 */
static inline bool pa_pq_win_fake(struct pa_pq_win *w)
{
    (void) pa_pq_win_flags(w, 0);
    return w->fake;
}

#endif /* _ROOTTASK_PA_PQ_H */
