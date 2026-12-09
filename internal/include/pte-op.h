/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RTMUX_PTE_OP_H
#define RTMUX_PTE_OP_H

/* The pages one call of PTE_OP_CLEAN, PEEK or a tracked UNMAP covers at most:
 * the width of the dirty map it answers with.
 */
#define PTE_DIRTY_PAGES 64

enum pte_op {
    PTE_OP_MAP = 0x0001,
    PTE_OP_PROT = 0x0002,
    PTE_OP_UNMAP = 0x0004,
    PTE_OP_PREALLOC = 0x0008,
    PTE_OP_BAD = 0x0010,
    /* Split each level-one past-end mark the range covers in part into a
     * table of marks, and change nothing else: what an UNMAP of the range
     * would allocate, taken before it so that it cannot fail half way.
     */
    PTE_OP_SPLITMARK = 0x0020,
    /* Collect the stores to a tracked shared file mapping (PTE_SW_TRK): clear
     * PTE_D of each leaf the range covers and report the pages that had it set
     * in the call's dirty map, at most 64 pages. The harts' translations are
     * flushed before the call returns, so a store after it faults again.
     */
    PTE_OP_CLEAN = 0x0040,
    /* The same range and map as PTE_OP_CLEAN, but PTE_D stays as it is and
     * nothing is flushed: whether any page has been stored to, for a caller
     * that only needs to know.
     */
    PTE_OP_PEEK = 0x1000,
    PTE_OP_PREEMPT = 0x0080,
    PTE_OP_TEMP = 0x0200,
    PTE_OP_FORCEMERGE = 0x0400,
    /* With MAP or PROT: the pages belong to a shared file mapping whose stores
     * are tracked; a writable one is mapped with PTE_D clear (PTE_SW_TRK).
     * With UNMAP: remove the tracked entries first, each in one step with the
     * read of its dirty bit, and report the pages that had it set in the
     * call's dirty map, over a range as PTE_OP_CLEAN takes.
     */
    PTE_OP_TRACK = 0x0800,
};

#endif
