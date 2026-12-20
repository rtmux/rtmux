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

enum pa_pq_op_code {
    PA_PQ_GET_FLAGS,    /* result = pq->flags */
    PA_PQ_MODIFY_FLAGS, /* result = old flags; pq->flags = (old & ~clr) | set */
    PA_PQ_GET_BLK,      /* result = pq->blk */
    PA_PQ_GET_RUN,      /* result = (int32_t) pq->run  (sign-extended) */
    PA_PQ_SET_RUN,      /* pq->run = (int32_t) set */
    PA_PQ_GET_INUSE_QPOS, /* result = pq->u.inuse.qpos */
    PA_PQ_SET_INUSE_QPOS, /* pq->u.inuse.qpos = (uint32_t) set */
    PA_PQ_GET_INUSE_NEXT, /* result = (uintptr_t) pq->u.inuse.next */
    PA_PQ_SET_INUSE_NEXT, /* pq->u.inuse.next = (struct pa_quantum *) set */
    PA_PQ_GET_FAKE_PADDR, /* result = ((pa_quantum_fake *) pq)->paddr (only when
                             blk == PAQ_BLK_FAKE)
                             */
};

struct kcall_args_pa_pq_op {
    struct pa_quantum *pq;
    unsigned op;      /* enum pa_pq_op_code */
    uintptr_t set;    /* in: bits to set / value to write */
    uintptr_t clr;    /* in: bits to clear (MODIFY ops only) */
    uintptr_t result; /* out */
};

#endif /* _SYS_PA_PQ_OP_H */
