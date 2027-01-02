/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * pa_quantum accessor operations (kernel <-> roottask shared header).
 *
 * Roottask reaches struct pa_quantum fields (kernel heap, PTE_U=0) only through
 * __KSYS_PRIV_PA_PQ_OP; wrappers in servers/roottask/include/pa-pq.h.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef _SYS_PA_PQ_OP_H
#define _SYS_PA_PQ_OP_H

#include <stddef.h>
#include <stdint.h>

struct pa_quantum; /* opaque on the roottask side */

/* sizeof(struct pa_quantum), for a caller that steps through the array without
 * the type (kernel/ext/pa.c checks it).
 */
#define PA_PQ_SIZE 24u

/* Whether p is one of the n elements of size sz that start at base: inside the
 * array and on an element boundary. The kernel takes a quantum pointer from
 * roottask only when this holds for its quanta array.
 */
static inline int pa_pq_in_array(uintptr_t base,
                                 size_t n,
                                 size_t sz,
                                 uintptr_t p)
{
    uintptr_t off = p - base;

    return off < n * sz && off % sz == 0;
}

/* Whether the n elements of size sz from p lie inside the array of count
 * elements at base: p is on an element boundary inside it and n fits in what is
 * left after p. No sum is formed, so a huge n or p cannot wrap.
 */
static inline int pa_pq_range_in_array(uintptr_t base,
                                       size_t count,
                                       size_t sz,
                                       uintptr_t p,
                                       size_t n)
{
    size_t idx;

    if (!pa_pq_in_array(base, count, sz, p))
        return 0;
    idx = (p - base) / sz;
    return n <= count - idx;
}

/* The most quanta one range call covers. The kernel works a quantum at a time
 * with interrupts off, so the cap bounds that span; a caller with more asks
 * again for the rest.
 */
#define PA_PQ_RANGE_MAX 256u

/* ... and of one that both gives the flags and changes them, which does twice
 * the work for each.
 */
#define PA_PQ_RANGE_BOTH_MAX (PA_PQ_RANGE_MAX / 2)

/* One quantum's fields a chain walk reads, in one call (PA_PQ_GET_NODE). */
struct pa_pq_node {
    uintptr_t next; /* u.inuse.next */
    uint32_t qpos;  /* u.inuse.qpos */
    int32_t run;
    uint16_t flags;
    uint16_t blk;
};

enum pa_pq_op_code {
    PA_PQ_GET_FLAGS,    /* result = pq->flags */
    PA_PQ_MODIFY_FLAGS, /* result = old flags; pq->flags = (old & ~clr) | set */
    PA_PQ_GET_BLK,      /* result = pq->blk */
    PA_PQ_GET_RUN,      /* result = (int32_t) pq->run  (sign-extended) */
    PA_PQ_SET_RUN,      /* pq->run = (int32_t) set */
    PA_PQ_GET_INUSE_QPOS, /* result = pq->u.inuse.qpos */
    PA_PQ_SET_INUSE_QPOS, /* node = the fields before the write, as GET_NODE;
                             pq->u.inuse.qpos = (uint32_t) set; when clr is not
                             0 and u.inuse.next is NULL, u.inuse.next = clr
                             */
    PA_PQ_GET_INUSE_NEXT, /* result = (uintptr_t) pq->u.inuse.next */
    PA_PQ_SET_INUSE_NEXT, /* pq->u.inuse.next = (struct pa_quantum *) set */
    PA_PQ_GET_FAKE_PADDR, /* result = ((pa_quantum_fake *) pq)->paddr (only when
                             blk == PAQ_BLK_FAKE)
                             */

    PA_PQ_GET_NODE, /* node = flags, blk, run, qpos and next of pq, as the
                       single-field ops give them; works on a fake quantum
                       too
                       */

    /* Range ops: pq and the n - 1 quanta after it (1 <= n <= PA_PQ_RANGE_MAX)
     * must all be in the kernel's quanta array, else EINVAL and nothing is read
     * or written. A fake quantum is not in the array: use the ops above.
     */
    PA_PQ_GET_FLAGS_RANGE,    /* buf[i] = flags of pq[i], buf a user array of n
                                 uint16_t; EFAULT if it is not all writable
                                 */
    PA_PQ_MODIFY_FLAGS_RANGE, /* for each pq[i] whose flags have (flags & tmask)
                                 == tval: flags = (flags & ~clr) | set;
                                 result = how many matched the test and
                                 were written. With a buf (and n at most
                                 PA_PQ_RANGE_BOTH_MAX), buf[i] = flags of
                                 pq[i] before the change; EFAULT, and nothing
                                 changed, if it is not all writable
                                 */
};

struct kcall_args_pa_pq_op {
    struct pa_quantum *pq;
    unsigned op;      /* enum pa_pq_op_code */
    uintptr_t set;    /* in: bits to set / value to write */
    uintptr_t clr;    /* in: bits to clear (MODIFY), next (SET_INUSE_QPOS) */
    uintptr_t result; /* out */

    struct pa_pq_node node; /* out: GET_NODE and SET_INUSE_QPOS */

    /* Range ops only; the ops above neither read nor write them. */
    size_t n;        /* in: quanta from pq */
    uint16_t *buf;   /* in: where flags go, or NULL (MODIFY_FLAGS_RANGE) */
    uintptr_t tmask; /* in: MODIFY_FLAGS_RANGE: flag bits that are tested */
    uintptr_t tval;  /* in: ... and the value they must have */
};

#endif /* _SYS_PA_PQ_OP_H */
