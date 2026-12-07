/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef _RISCV_PAGING_H
#define _RISCV_PAGING_H

/* Start of Sv39 upper canonical half — kernel direct-map base. The _RAW form has
 * no integer suffix so kern-va-range.h can use it from assembly too; C code
 * uses KERNEL_VIRT_BASE.
 */
#define KERNEL_VIRT_BASE_RAW 0xFFFFFFC000000000
#define KERNEL_VIRT_BASE ((unsigned long) KERNEL_VIRT_BASE_RAW)

#define PGSIZE 4096UL /* bytes per page */
#define PGSHIFT 12    /* bits of offset within a page */

#define PGROUNDUP(sz) (((sz) + PGSIZE - 1) & ~(PGSIZE - 1))
#define PGROUNDDOWN(a) (((a)) & ~(PGSIZE - 1))

#define PTE_V (1UL << 0) /* valid */
#define PTE_R (1UL << 1)
#define PTE_W (1UL << 2)
#define PTE_X (1UL << 3)
#define PTE_U (1UL << 4) /* 1 -> user can access */
#define PTE_G (1UL << 5) /* global */
#define PTE_A (1UL << 6) /* accessed */
#define PTE_D (1UL << 7) /* dirty */

/* Software bit (RSW, ignored by hardware) on a non-leaf PTE: the table it
 * points to came from pa_alloc (sv39_new_table), not the kernel heap, so
 * cpu_pgdir_free returns it with pa_free_paddr.
 */
#define PTE_SW_PA (1UL << 8)

/* Software bit (RSW) on an invalid PTE, one with PTE_V clear, which the
 * hardware ignores: the page belongs to a mapping but lies past the end of the
 * object it maps. It sits on a level-zero entry, or on a level-one entry for a
 * whole 2 MiB region (sv39_manip_pages). PTE_OP_BAD writes it, PTE_OP_UNMAP
 * clears it, and a user page fault on it is SIGBUS, which POSIX mmap specifies
 * for such a page.
 */
#define PTE_SW_BUS (1UL << 9)

/* Software bit (RSW) on a valid leaf PTE: the page is one of a shared file
 * mapping whose stores are tracked. Its PTE_D is the record of a store since
 * the last PTE_OP_CLEAN: a writable page of such a mapping is mapped with PTE_D
 * clear, the first store takes a store page fault, and the trap handler sets
 * PTE_D (user_fault_stale). A hart that updates PTE_D itself changes nothing
 * here. PTE_OP_PROT and a MAP over the same frame keep the PTE_D they find.
 */
#define PTE_SW_TRK (1UL << 8)

/* shift a physical address to the right place for a PTE. */
#define PA2PTE(pa) ((((uint64_t) pa) >> 12) << 10)

/* The PPN field is bits 10..53. Bits 54..63 hold attributes (Svpbmt PBMT,
 * Svnapot N), so they must not reach the address.
 */
#define PTE_PPN_MASK ((1UL << 44) - 1)

#define PTE2PA(pte) (((((uint64_t) (pte)) >> 10) & PTE_PPN_MASK) << 12)

/* Bits 0..9: V, R, W, X, U, G, A, D and the two RSW bits. Everything above is
 * the PPN and the attribute bits, which a change of protection keeps.
 */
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

/* Memory type of every leaf PTE that maps RAM, and of one that maps anything
 * else. Non-leaf PTEs carry neither.
 */
#ifdef CONFIG_THEAD_MAE
#define PTE_ATTR_MEM (PTE_THEAD_C | PTE_THEAD_B | PTE_THEAD_SH)
#define PTE_ATTR_IO (PTE_THEAD_SO | PTE_THEAD_SH)
#else
#define PTE_ATTR_MEM 0UL
#define PTE_ATTR_IO 0UL
#endif

/* The kernel's direct map of physical memory: a table's or a page's physical
 * address as a pointer. The one definition for the kernel, roottask and the
 * walkers in sv39-lookup.h; a host test that has no direct map defines
 * PA_TO_VA itself first.
 */
#ifndef PA_TO_VA
#define PA_TO_VA(pa) ((void *) ((uintptr_t) (pa) + KERNEL_VIRT_BASE))
#define VA_TO_PA(va) ((uint64_t) ((uintptr_t) (va) - KERNEL_VIRT_BASE))
#endif

/* extract the three 9-bit page table indices from a virtual address. */
#define PXMASK 0x1FF /* 9 bits */
#define PXSHIFT(level) (PGSHIFT + (9 * (level)))
#define PX(level, va) ((((uint64_t) (va)) >> PXSHIFT(level)) & PXMASK)

/* one beyond the highest possible virtual address. MAXVA is actually one bit
 * less than the max allowed by Sv39, to avoid having to sign-extend virtual
 * addresses that have the high bit set.
 */
#define MAXVA (1L << (9 + 9 + 9 + 12 - 1))

/* Trampoline page: mapped at the highest user VA in both kernel and user
 * address spaces. Contains the SATP-switching trap entry/exit code.
 */
#define TRAMPOLINE (MAXVA - PGSIZE)

/* Per-process trapframe: one page below the trampoline. Mapped in user page
 * table but NOT accessible from U-mode (no PTE_U flag). The trampoline code
 * reads/writes it via the sscratch CSR.
 */
#define TRAPFRAME (TRAMPOLINE - PGSIZE)

/* Fixed user-space VAs for syspage and boot CPU cpupage. These live in VPN[2]=1
 * (0x40000000–0x7FFFFFFF), which is copied from the boot page table into every
 * new process page table by cpu_vmm_mcreate().
 * Mapped read-only (PTE_V|PTE_R|PTE_U) during startup.
 */
#define RTMUX_SYSPAGE_UADDR 0x40001000UL
#define RTMUX_CPUPAGE_UADDR 0x40002000UL
#define RTMUX_KCALL_UADDR                          \
    0x40003000UL /* ecall trampoline (R+X, one page) \
                  */

/* Reserved VA range for the U-mode roottask image (text/rodata + data/bss).
 * Lives in L2[3] = 0xC0000000-0xFFFFFFFF (1 GiB slot, Sv39 user half).
 *
 * Two kernel-internal callers use these:
 *   - kernel/initramfs-elf.c (B1 loader) uses BASE as roottask's load
 *     address when constructing pid 1's pgdir at boot.
 *   - kernel/mm/<helper> copies roottask's L2[3] entry into a child
 *     pgdir during loader-thread setup, and clears it back out before
 *     the child enters U-mode.
 *
 * Roottask's own loader (servers/roottask/sys/loader-elf.c) refuses to map
 * PT_LOAD segments that fall in this range — a malformed user ELF specifying
 * p_vaddr in here would otherwise rewrite L0 PTEs in the shared L1 page and
 * corrupt roottask itself.
 */
#define RTMUX_ROOTTASK_UADDR_BASE 0xC0000000UL
#define RTMUX_ROOTTASK_UADDR_END 0x100000000UL /* exclusive */

#ifndef __ASSEMBLY__
typedef uint64_t pde_t;
typedef uint64_t pte_t;
typedef uint64_t *pagetable_t; /* 512 PTEs */
#endif

#endif
