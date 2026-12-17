/**
 * \file mmu.c
 *
 * Boot Sv39 page tables: an identity map (so the PA code survives the satp
 * write) plus the high-VA kernel map.
 *
 *         SPDX-License-Identifier: BSD-2-Clause
 */

#include <stdbool.h>
#include <startup.h>
#include <startup-api.h>
#include <paging.h>
#include <cpu-inline.h>
#include <heap-page.h>

paddr_t page_directory;
uint64_t boot_satp_val;

#define MEGAPAGE_SIZE (2UL * 1024UL * 1024UL)
#define GIGAPAGE_SIZE (1UL << PXSHIFT(2))
#define ALIGN_UP_2M(x) (((x) + MEGAPAGE_SIZE - 1) & ~(MEGAPAGE_SIZE - 1))
#define ALIGN_UP_4K(x) (((x) + 0xFFFUL) & ~0xFFFUL)

/* One root page table per CPU, recorded in the syspage. */
static void riscv_init_pgdir(void)
{
    unsigned num = lsp.syspage.p->num_cpu;
    set_syspage_section(&lsp.cpu.pgdir, sizeof(paddr_t) * num);

    unsigned pd_size = __PAGESIZE;
    page_directory = calloc_ram(pd_size * num, __PAGESIZE);

    for (unsigned i = 0; i < num; i++) {
        lsp.cpu.pgdir.p[i] = page_directory + i * __PAGESIZE;
    }
}

static uint64_t map_flags_to_pte(unsigned flags)
{
    uint64_t pte_flags = PTE_V | PTE_ATTR_MEM;

    if (flags == RISCV_MAP_SYSPAGE) {
        pte_flags |= PTE_R | PTE_W | PTE_A | PTE_D | PTE_G;
    } else if (flags == RISCV_MAP_SYSPAGE_RO) {
        pte_flags |= PTE_R | PTE_U | PTE_A;
    } else if (flags == RISCV_MAP_USER_RX) {
        /* kcall trampoline */
        pte_flags |= PTE_R | PTE_X | PTE_U | PTE_A;
    } else {
        pte_flags |= PTE_R | PTE_W | PTE_X | PTE_A | PTE_D | PTE_G;

        if (flags & RISCV_MAP_NOEXEC)
            pte_flags &= ~PTE_X;
        if (flags & RISCV_MAP_DEVICE)
            pte_flags = (pte_flags & ~(PTE_X | PTE_ATTR_MEM)) | PTE_ATTR_IO;
        /* RISCV_MAP_USER is for narrow regions only. The kernel heap is
         * never PTE_U=1: the kernel L2 is shared by every pgdir, so it would
         * expose every kernel object to every U-mode process.
         */
        if (flags & RISCV_MAP_USER)
            pte_flags |= PTE_U;
    }

    return pte_flags;
}

static inline int pte_is_leaf(pte_t entry)
{
    return (entry & (PTE_R | PTE_W | PTE_X)) != 0;
}

/* Replace the superpage leaf at level with table new_pt holding 512 leaves of
 * the next size down that reproduce its mapping.
 */
static void split_leaf(pte_t *table,
                       unsigned idx,
                       pte_t entry,
                       int level,
                       paddr_t new_pt)
{
    paddr_t base_pa = PTE2PA(entry);
    uint64_t step = 1UL << PXSHIFT(level - 1);
    /* Every bit but the PPN carries over. */
    uint64_t flags = entry & ~(PTE_PPN_MASK << 10);
    pte_t *lower = MAKE_1TO1_PTR(new_pt);

    for (unsigned i = 0; i < 512; i++) {
        lower[i] = PA2PTE(base_pa + i * step) | flags;
    }

    table[idx] = PA2PTE(new_pt) | PTE_V;

    sfence_vma();
}

/* Install a 4 KiB leaf at L0, or a 2 MiB one at L1 if megapage, creating or
 * splitting tables on the way.
 */
static void map_page(paddr_t root,
                     uintptr_t va,
                     paddr_t pa,
                     uint64_t pte_flags,
                     int megapage)
{
    pte_t *pgtable = MAKE_1TO1_PTR(root);

    int stop_level = megapage ? 1 : 0;

    for (int level = 2; level > stop_level; level--) {
        unsigned idx = PX(level, va);
        pte_t entry = pgtable[idx];

        if (entry & PTE_V) {
            if (pte_is_leaf(entry)) {
                /* Descending would read a leaf's PPN as a table: split. */
                split_leaf(pgtable, idx, entry, level,
                           calloc_ram(__PAGESIZE, __PAGESIZE));
                entry = pgtable[idx];
            }
            pgtable = MAKE_1TO1_PTR(PTE2PA(entry));
        } else {
            paddr_t new_pt = calloc_ram(__PAGESIZE, __PAGESIZE);
            pgtable[idx] = PA2PTE(new_pt) | PTE_V;
            pgtable = MAKE_1TO1_PTR(new_pt);
        }
    }

    unsigned idx = PX(stop_level, va);
    pgtable[idx] = PA2PTE(pa) | pte_flags;
}

/* Bytes left after advancing to next. Uses the distance, not end addresses,
 * so a range ending at the top of the address space cannot wrap to VA 0.
 */
static inline size_t range_step(uintptr_t va, uintptr_t next, size_t len)
{
    size_t step = (size_t) (next - va); /* modular: correct across the top */

    return step < len ? len - step : 0;
}

/* Drop page-aligned [va, va + len) from the boot table, MMU off. A superpage
 * only partly covered is split first, so the rest stays mapped.
 */
static void unmap_range(uintptr_t va, size_t len)
{
    while (len) {
        pte_t *l2 = MAKE_1TO1_PTR(page_directory);
        pte_t entry = l2[PX(2, va)];
        pte_t *l1;
        uintptr_t next;
        unsigned idx;

        if (!(entry & PTE_V)) {
            next = (va | (GIGAPAGE_SIZE - 1)) + 1;
            len = range_step(va, next, len);
            va = next;
            continue;
        }
        if (pte_is_leaf(entry)) {
            if ((va & (GIGAPAGE_SIZE - 1)) == 0 && len >= GIGAPAGE_SIZE) {
                l2[PX(2, va)] = 0;
                len -= GIGAPAGE_SIZE;
                va += GIGAPAGE_SIZE;
                continue;
            }
            split_leaf(l2, PX(2, va), entry, 2,
                       calloc_ram(__PAGESIZE, __PAGESIZE));
            entry = l2[PX(2, va)];
        }
        l1 = MAKE_1TO1_PTR(PTE2PA(entry));
        idx = PX(1, va);
        entry = l1[idx];
        if (!(entry & PTE_V)) {
            next = (va | (MEGAPAGE_SIZE - 1)) + 1;
            len = range_step(va, next, len);
            va = next;
            continue;
        }
        if (pte_is_leaf(entry)) {
            if ((va & (MEGAPAGE_SIZE - 1)) == 0 && len >= MEGAPAGE_SIZE) {
                l1[idx] = 0;
                len -= MEGAPAGE_SIZE;
                va += MEGAPAGE_SIZE;
                continue;
            }
            split_leaf(l1, idx, entry, 1, calloc_ram(__PAGESIZE, __PAGESIZE));
            entry = l1[idx];
        }
        ((pte_t *) MAKE_1TO1_PTR(PTE2PA(entry)))[PX(0, va)] = 0;
        len = range_step(va, va + PGSIZE, len);
        va += PGSIZE;
    }
}

/* True if any page of [va, va + len) is mapped in the boot table. */
static bool range_mapped(uintptr_t va, size_t len)
{
    while (len) {
        pte_t *pt = MAKE_1TO1_PTR(page_directory);
        uintptr_t next = va + PGSIZE;

        for (int level = 2; level >= 0; level--) {
            pte_t entry = pt[PX(level, va)];

            if (!(entry & PTE_V)) {
                next = (va | ((1UL << PXSHIFT(level)) - 1)) + 1;
                break;
            }
            if (pte_is_leaf(entry))
                return true;
            pt = MAKE_1TO1_PTR(PTE2PA(entry));
        }
        len = range_step(va, next, len);
        va = next;
    }
    return false;
}

/* A no-map range over memory the boot needs is a fatal firmware bug. */
static void crash_if_overlap(paddr_t start,
                             paddr_t end,
                             paddr_t lo,
                             paddr_t hi,
                             const char *what)
{
    if (start < hi && end > lo)
        crash("fdt: no-map range %lx..%lx overlaps %s\n",
              (unsigned long) start, (unsigned long) end, what);
}

/* Unmap every FDT no-map range (rounded outward to pages, clipped to the
 * high-VA window) from both maps and verify it. Runs after every other boot
 * mapping, so an overlapping device or FDT map is caught, not restored.
 */
static void unmap_fdt_nomap(void)
{
    const paddr_t pa_limit = (paddr_t) 0 - (paddr_t) KERNEL_VIRT_BASE;

    for (unsigned i = 0; i < fdt_nomap_count; i++) {
        paddr_t start = TRUNCPG(fdt_nomap[i].start);
        paddr_t end = fdt_nomap[i].end;

        if (start >= pa_limit)
            continue; /* beyond anything the boot tables can map */
        if (end > pa_limit)
            end = pa_limit;
        end = ROUNDPG(end); /* pa_limit is page-aligned, so this cannot wrap */

        /* board.c already refused one over the kernel image and workspace. */
        crash_if_overlap(start, end, (paddr_t) fdt_addr,
                         (paddr_t) fdt_addr + fdt_size, "the FDT");
        crash_if_overlap(start, end, initramfs_phys_start, initramfs_phys_end,
                         "the initramfs");
        if (uart_base)
            crash_if_overlap(start, end, uart_base, uart_base + PGSIZE,
                             "the UART");
        if (clint_base)
            crash_if_overlap(start, end, clint_base, clint_base + 0x10000,
                             "the CLINT");
        if (plic_base)
            crash_if_overlap(start, end, plic_base, plic_base + plic_size,
                             "the PLIC");
#ifdef CONFIG_MONITORING_KTHREAD
        if (pci_fdt.ecam_size)
            crash_if_overlap(start, end, pci_fdt.ecam_base,
                             pci_fdt.ecam_base + pci_fdt.ecam_size,
                             "the PCI ECAM");
        for (unsigned w = 0; w < pci_fdt.num_windows; w++) {
            if (pci_fdt.windows[w].size)
                crash_if_overlap(
                    start, end, pci_fdt.windows[w].cpu_addr,
                    pci_fdt.windows[w].cpu_addr + pci_fdt.windows[w].size,
                    "a PCI window");
        }
#endif
        for (unsigned v = 0; v < 2; v++) {
            uintptr_t off = v ? KERNEL_VIRT_BASE : 0;

            unmap_range((uintptr_t) start + off, (size_t) (end - start));
            if (range_mapped((uintptr_t) start + off, (size_t) (end - start)))
                crash("fdt: no-map range %lx..%lx still mapped\n",
                      (unsigned long) start, (unsigned long) end);
        }
        kprintf("  unmapped no-map [%lx..%lx)\n", (unsigned long) start,
                (unsigned long) end);
    }
}

/* Make the 4 KiB page at va a guard page, splitting a superpage first. */
void kernel_guard_page(uintptr_t va)
{
    paddr_t root = (r_satp() & 0xFFFFFFFFFFF) << PGSHIFT;
    pte_t *pgtable = MAKE_1TO1_PTR(root);

    for (int level = 2; level > 0; level--) {
        unsigned idx = PX(level, va);
        pte_t entry = pgtable[idx];

        if (!(entry & PTE_V))
            return; /* not mapped at all — already a guard */

        if (pte_is_leaf(entry)) {
            /* kernel_init calls this after write_syspage_memory(), where
             * calloc_ram crashes: a page from it would stay in the published
             * sysram and be handed out again. Take it from the kernel heap.
             */
            void *table = _scalloc_page();

            if (!table)
                crash("kernel_guard_page: no page to split %lx\n",
                      (unsigned long) va);
            split_leaf(pgtable, idx, entry, level, (paddr_t) VA_TO_PA(table));
            entry = pgtable[idx];
            /* boot-guard-split requires this line: without a split the mode
             * proves nothing.
             */
            kprintf("kernel_guard_page: split a level-%d leaf at %lx\n", level,
                    (unsigned long) va);
        }
        pgtable = MAKE_1TO1_PTR(PTE2PA(entry));
    }

    unsigned idx = PX(0, va);
    pgtable[idx] = 0;
    sfence_vma();
}

/* Map [paddr, paddr+size) in the boot CPU's table at vaddr, or identity if
 * vaddr is ~0. Returns the virtual address.
 */
uintptr_t riscv_map(uintptr_t vaddr, paddr_t paddr, size_t size, unsigned flags)
{
    uint64_t pte_flags = map_flags_to_pte(flags);
    paddr_t root = page_directory; /* boot CPU page table */

    if (vaddr == ~(uintptr_t) 0) {
        vaddr = (uintptr_t) paddr;
    }

    uintptr_t va = vaddr;
    paddr_t pa = paddr;
    size_t remaining = size;

    LOGF_T("riscv_map: va=%lx pa=%lx size=%lx flags=%x\n", (unsigned long) va,
           (unsigned long) pa, (unsigned long) size, flags);

    while (remaining > 0) {
        size_t megapage_size = 1UL << PXSHIFT(1); /* 2MB */

        if (remaining >= megapage_size && (va & (megapage_size - 1)) == 0 &&
            (pa & (megapage_size - 1)) == 0) {
            map_page(root, va, pa, pte_flags, 1);
            va += megapage_size;
            pa += megapage_size;
            remaining -= megapage_size;
        } else {
            map_page(root, va, pa, pte_flags, 0);
            va += PGSIZE;
            pa += PGSIZE;
            remaining -= (remaining >= PGSIZE) ? PGSIZE : remaining;
        }
    }

    return vaddr;
}

static void identity_map(paddr_t start, paddr_t end, unsigned flags)
{
    size_t size = (size_t) (end - start);
    if (size == 0)
        return;

    LOGF_D("  identity_map: %lx-%lx (%lu KB) flags=%x\n", (unsigned long) start,
           (unsigned long) end, (unsigned long) (size / 1024), flags);

    riscv_map((uintptr_t) start, start, size, flags);
}

static void high_va_map(paddr_t start, paddr_t end, unsigned flags)
{
    size_t size = (size_t) (end - start);
    if (size == 0)
        return;

    LOGF_D("  high_va_map: %lx-%lx -> VA %lx (%lu KB) flags=%x\n",
           (unsigned long) start, (unsigned long) end,
           (unsigned long) (start + KERNEL_VIRT_BASE),
           (unsigned long) (size / 1024), flags);

    riscv_map((uintptr_t) start + KERNEL_VIRT_BASE, start, size, flags);
}

static void enable_mmu(void)
{
    uint64_t satp_val = MAKE_SATP(page_directory);
    LOGF_D("enable_mmu: satp=%lx\n", (unsigned long) satp_val);

    sfence_vma();
    w_satp(satp_val);
    sfence_vma();

    /* _smpstart loads it. */
    boot_satp_val = satp_val;

    kprintf("enable_mmu: Sv39 paging active\n");
}

/* Syspage and cpupage mappings come later, from cpu_alloc_syspage_memory(). */
void init_mmu(void)
{
    const struct {
        const char *name;
        paddr_t base;
        size_t size;
    } dev[] = {
        {"UART", uart_base, PGSIZE},
        {"CLINT", clint_base, 0x10000},
        {"PLIC", plic_base, plic_size},
    };
    const unsigned dev_flags = RISCV_MAP_DEVICE | RISCV_MAP_NOEXEC;

    kprintf("init_mmu\n");
    LOGF_D("  building Sv39 page tables\n");

    riscv_init_pgdir();

    paddr_t top = ram_top();
    kprintf("  ram_top = %lx\n", (unsigned long) top);

    if (!ram_phys_start)
        crash("ram_phys_start not set — FDT memory@ node missing?\n");

    /* The PC is still a PA when satp is written. */
    kprintf("  identity_map RAM %lx..%lx\n", (unsigned long) ram_phys_start,
            (unsigned long) top);
    identity_map(ram_phys_start, top, 0);

    for (unsigned i = 0; i < NUM_ELTS(dev); i++) {
        if (dev[i].base) {
            kprintf("  identity_map %s %lx\n", dev[i].name,
                    (unsigned long) dev[i].base);
            identity_map(dev[i].base, dev[i].base + dev[i].size, dev_flags);
        }
    }

    /* U-Boot may put the FDT outside RAM; init_hwinfo parses it with the MMU
     * on.
     */
    paddr_t fdt_pa = TRUNC((paddr_t) fdt_addr, __PAGESIZE);
    paddr_t fdt_end = ROUNDPG((paddr_t) fdt_addr + fdt_size);
    if (fdt_pa < ram_phys_start || fdt_end > top) {
        kprintf("  identity_map FDT %lx..%lx\n", (unsigned long) fdt_pa,
                (unsigned long) fdt_end);
        identity_map(fdt_pa, fdt_end, RISCV_MAP_NOEXEC);
    }

    /* High-VA RAM map, all PTE_U=0, in three ranges: the kernel image, the
     * rest of its megapage (4 KiB pages), then megapages to the top. With the
     * MMU off, medany's PC-relative "_end" is already a PA.
     */
    paddr_t kimg_end_pa = (paddr_t) (uintptr_t) _end;
    paddr_t kimg_end_4k = ALIGN_UP_4K(kimg_end_pa);
    paddr_t kimg_end_2m = ALIGN_UP_2M(kimg_end_pa);

    kprintf("  high_va_map kernel image [%lx..%lx)\n",
            (unsigned long) ram_phys_start, (unsigned long) kimg_end_4k);
    high_va_map(ram_phys_start, kimg_end_4k, 0);

    if (kimg_end_4k < kimg_end_2m) {
        kprintf("  high_va_map heap-tail [%lx..%lx) PTE_U=0 (4K)\n",
                (unsigned long) kimg_end_4k, (unsigned long) kimg_end_2m);
        high_va_map(kimg_end_4k, kimg_end_2m, 0);
    }

    kprintf("  high_va_map heap [%lx..%lx) PTE_U=0\n",
            (unsigned long) kimg_end_2m, (unsigned long) top);
    high_va_map(kimg_end_2m, top, 0);

    for (unsigned i = 0; i < NUM_ELTS(dev); i++) {
        if (dev[i].base) {
            kprintf("  high_va_map %s\n", dev[i].name);
            high_va_map(dev[i].base, dev[i].base + dev[i].size, dev_flags);
        }
    }

#ifdef CONFIG_MONITORING_KTHREAD
    /* The monitor kthread reaches PCI (ECAM and windows) directly. */
    if (pci_fdt.ecam_size) {
        kprintf("  monitor: map PCI ECAM %lx (%lx bytes)\n",
                (unsigned long) pci_fdt.ecam_base,
                (unsigned long) pci_fdt.ecam_size);
        identity_map(pci_fdt.ecam_base, pci_fdt.ecam_base + pci_fdt.ecam_size,
                     dev_flags);
        high_va_map(pci_fdt.ecam_base, pci_fdt.ecam_base + pci_fdt.ecam_size,
                    dev_flags);
    }
    for (unsigned i = 0; i < pci_fdt.num_windows; i++) {
        paddr_t base = pci_fdt.windows[i].cpu_addr;
        paddr_t size = pci_fdt.windows[i].size;
        if (size == 0)
            continue;
        kprintf("  monitor: map PCI window[%u] %lx (%lx bytes)\n", i,
                (unsigned long) base, (unsigned long) size);
        identity_map(base, base + size, dev_flags);
        high_va_map(base, base + size, dev_flags);
    }
#endif

    /* Last, so no boot mapping above can put a no-map page back. */
    unmap_fdt_nomap();

    /* prealloc_kernel_l2: give every empty kernel L2 slot (256..511) an L1
     * page before any user pgdir copies them (cpu_pgdir_create). A slot filled
     * later would be missing from older user pgdirs, and a trap save there
     * would store-page-fault (the "romfs hang"). At most 1 MiB.
     */
    {
        pte_t *l2 = MAKE_1TO1_PTR(page_directory);
        unsigned filled = 0;
        for (int i = 256; i < 512; i++) {
            if (l2[i] & PTE_V)
                continue;
            paddr_t l1_pa = calloc_ram(__PAGESIZE, __PAGESIZE);
            l2[i] = PA2PTE(l1_pa) | PTE_V;
            filled++;
        }
        kprintf("  prealloc_kernel_l2: filled %u empty kernel L2 slots\n",
                filled);
    }

    kprintf("  page tables ready, root at %lx\n",
            (unsigned long) page_directory);

    kprintf("  enable_mmu...\n");
    enable_mmu();
    kprintf("  MMU enabled\n");
}

/* Return to the caller at high VA (sp and ra moved by va_offset). */
__attribute__((naked)) void switch_to_high_va(uintptr_t va_offset)
{
    __asm__ volatile(
        "add sp, sp, a0\n" /* stack pointer -> high VA */
        "add ra, ra, a0\n" /* return address -> high VA */
        "ret\n"            /* return to caller at high VA */
    );
}
