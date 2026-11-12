/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef _RISCV_PAGING_H
#define _RISCV_PAGING_H

/* Kernel direct-map base; _RAW has no suffix, for assembly. */
#define KERNEL_VIRT_BASE_RAW 0xFFFFFFC000000000
#define KERNEL_VIRT_BASE ((unsigned long) KERNEL_VIRT_BASE_RAW)

#define PGSIZE 4096UL /* bytes per page */
#define PGSHIFT 12    /* bits of offset within a page */

#define PGROUNDDOWN(a) (((a)) & ~(PGSIZE - 1))

#define PTE_V (1UL << 0) /* valid */
#define PTE_R (1UL << 1)
#define PTE_W (1UL << 2)
#define PTE_X (1UL << 3)
#define PTE_U (1UL << 4) /* 1 -> user can access */
#define PTE_G (1UL << 5) /* global */
#define PTE_A (1UL << 6) /* accessed */
#define PTE_D (1UL << 7) /* dirty */

/* RSW on a non-leaf PTE: the table came from pa_alloc, not the kernel heap. */
#define PTE_SW_PA (1UL << 8)

/* RSW on an invalid PTE (level zero, or level one for a whole 2 MiB): mapped
 * but past the end of its object, so a user fault on it is SIGBUS.
 */
#define PTE_SW_BUS (1UL << 9)

/* RSW on a valid leaf of a tracked shared file mapping: mapped with PTE_D
 * clear, the first store faults and user_fault_stale sets PTE_D, the record
 * of a store since the last PTE_OP_CLEAN. PROT and a re-MAP keep it.
 */
#define PTE_SW_TRK (1UL << 8)

/* RSW on a valid tracked leaf: a page refresh (KPAGE_REFRESH) took PTE_W away
 * for as long as its call runs, and gives it back. A writer about to store
 * through it breaks it, with no wait (page_refresh_break from user_fault_stale,
 * a transfer's copy (xferiov_walk) and mm_range_stored): the entry takes PTE_W
 * back, and PTE_D with the store, keeps the mark, and the refresh merges
 * nothing. A transfer only notes a marked page it translates (mm_map_xfer), so
 * one it does not reach is not broken. Every PTE op writes bits 0..9 afresh, so
 * an entry changed meanwhile loses it, which the refresh sees.
 */
#define PTE_SW_WP (1UL << 9)
#define PTE_TRACK_WRITE PTE_W

/* PPN is bits 10..53; 54..63 are attributes (Svpbmt, Svnapot). */
#define PTE_PPN_MASK ((1UL << 44) - 1)

/* A physical address past the 56 bits Sv39 encodes loses its high bits rather
 * than setting attribute bits.
 */
#define PA2PTE(pa) (((((uint64_t) (pa)) >> 12) & PTE_PPN_MASK) << 10)

#define PTE2PA(pte) (((((uint64_t) (pte)) >> 10) & PTE_PPN_MASK) << 12)

/* One past the highest physical address a PTE encodes (2^56). */
#define PTE_PA_LIMIT ((PTE_PPN_MASK + 1) << PGSHIFT)

/* V..D and the two RSW bits; a protection change keeps the rest. */
#define PTE_FLAG_BITS 0x3FFUL

/* T-Head C9xx memory attributes, in PTE bits 59..63 while the M-mode bit
 * MXSTATUS.MAEE is set. An all-zero field then means non-cacheable, and an
 * atomic on such a page faults. Values follow Linux _PAGE_PMA_THEAD and
 * _PAGE_IO_THEAD; bit 60 (SH) is not in the openc906 user manual (5.2), Linux
 * sets it anyway.
 */
#define PTE_THEAD_SO (1UL << 63) /* strong order (device) */
#define PTE_THEAD_C (1UL << 62)  /* cacheable */
#define PTE_THEAD_B (1UL << 61)  /* bufferable */
#define PTE_THEAD_SH (1UL << 60) /* shareable */

/* Memory type of a leaf PTE mapping RAM, and of any other leaf. */
#ifdef CONFIG_THEAD_MAE
#define PTE_ATTR_MEM (PTE_THEAD_C | PTE_THEAD_B | PTE_THEAD_SH)
#define PTE_ATTR_IO (PTE_THEAD_SO | PTE_THEAD_SH)
#else
#define PTE_ATTR_MEM 0UL
#define PTE_ATTR_IO 0UL
#endif

/* The kernel's direct map; a host test defines PA_TO_VA itself first. */
#ifndef PA_TO_VA
#define PA_TO_VA(pa) ((void *) ((uintptr_t) (pa) + KERNEL_VIRT_BASE))
#define VA_TO_PA(va) ((uint64_t) ((uintptr_t) (va) - KERNEL_VIRT_BASE))
#endif

#define PXMASK 0x1FF
#define PXSHIFT(level) (PGSHIFT + (9 * (level)))
#define PX(level, va) ((((uint64_t) (va)) >> PXSHIFT(level)) & PXMASK)

/* One past the highest user VA: a bit short of Sv39, so no sign extension. */
#define MAXVA (1L << (9 + 9 + 9 + 12 - 1))

#define TRAMPOLINE (MAXVA - PGSIZE)
#define TRAPFRAME (TRAMPOLINE - PGSIZE) /* supervisor-only */

/* Fixed read-only user VAs in VPN[2]=1, which cpu_vmm_mcreate() copies from
 * the boot page table into every process.
 */
#define RTMUX_SYSPAGE_UADDR 0x40001000UL
#define RTMUX_CPUPAGE_UADDR 0x40002000UL
#define RTMUX_KCALL_UADDR                          \
    0x40003000UL /* ecall trampoline (R+X, one page) \
                  */

/* The U-mode roottask image, in L2[3]. A child borrows that entry during
 * loader setup, so the ELF loader refuses PT_LOAD segments here, which would
 * rewrite roottask's own L0 PTEs.
 */
#define RTMUX_ROOTTASK_UADDR_BASE 0xC0000000UL
#define RTMUX_ROOTTASK_UADDR_END 0x100000000UL /* exclusive */

#ifndef __ASSEMBLY__
typedef uint64_t pde_t;
typedef uint64_t pte_t;
typedef uint64_t *pagetable_t; /* 512 PTEs */

/* Whether e is a valid user leaf of a tracked mapping with the mark of a page
 * refresh (PTE_SW_WP), whether a writer has broken it or not (PTE_W).
 */
static inline int pte_refresh_marked(pte_t e)
{
    const pte_t want = PTE_V | PTE_U | PTE_SW_TRK | PTE_SW_WP;

    return (e & want) == want;
}

/* Whether the len bytes at pa lie below PTE_PA_LIMIT: past it PA2PTE would
 * alias a low page. len 0 (a size that wrapped when rounded) fails.
 */
static inline int pte_pa_range_ok(uint64_t pa, uint64_t len)
{
    return len != 0 && len <= PTE_PA_LIMIT && pa <= PTE_PA_LIMIT - len;
}

static inline int cpu_pte_leaf(pte_t p, int level)
{
    (void) level;
    return (p & (PTE_R | PTE_W | PTE_X)) != 0;
}

static inline unsigned cpu_pte_prot(pte_t p)
{
    return (unsigned) (p & (PTE_R | PTE_W | PTE_X | PTE_U));
}

static inline pte_t cpu_pte_test_block(void)
{
    return PA2PTE(0) | PTE_V | PTE_R | PTE_U | PTE_A;
}

#endif /* !__ASSEMBLY__ */

#endif
