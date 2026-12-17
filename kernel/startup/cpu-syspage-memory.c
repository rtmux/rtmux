/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/* Architecture-specific parts of the syspage. */

#include <startup.h>
#include <startup-api.h>
#include <paging.h>

void cpu_init_syspage_memory()
{
    set_syspage_section(&lsp.cpu.riscv_cpu, sizeof(*lsp.cpu.riscv_cpu.p));
}

/* Allocate and map the syspage, cpupages and kcall trampoline. */
struct syspage_entry *cpu_alloc_syspage_memory(paddr_t *cpupagep,
                                               paddr_t *syspagep,
                                               unsigned spsize)
{
    struct syspage_entry *sp = lsp.syspage.p;
    struct system_private_entry *private;
    unsigned size;
    unsigned cpsize;
    unsigned spacing;

#define SP_OFFSET(field) PTR_DIFF(lsp.cpu.field.p, sp)
#define INIT_ENTRY(_cpu, _field)                                          \
    sp->_cpu._field.entry_size = (uint16_t) lsp.cpu._cpu##_##_field.size; \
    sp->_cpu._field.entry_off = (uint16_t) SP_OFFSET(_cpu##_##_field)

    /* Cpupages are contiguous after the syspage, one page apart. */
    spacing = __PAGESIZE;
    spsize = ROUND(spsize, __PAGESIZE);
    cpsize = sp->num_cpu * spacing;

    size = spsize + cpsize;

    /* A syspage larger than its U-mode window would be clobbered by the user
     * cpupage/kcall mappings.
     */
    LOGF_D(
        "syspage: size=%u bytes (%u pages), cpupage=%u, total=%u; "
        "U-mode syspage window=%#lx bytes\n",
        spsize, spsize / __PAGESIZE, cpsize, size,
        (unsigned long) (RTMUX_CPUPAGE_UADDR - RTMUX_SYSPAGE_UADDR));

    paddr_t sp_phys =
        alloc_ram(NULL_PADDR, size, lsp.system_private.p->pagesize);
    if (sp_phys == NULL_PADDR) {
        crash("could not allocate %#x bytes for syspage/cpupage\n", size);
    }

    private = lsp.system_private.p;

    private->kern_syspageptr =
        TOPTR(riscv_map(~(uintptr_t) 0, sp_phys, size, RISCV_MAP_SYSPAGE));
    private->kern_cpupageptr =
        TOPTR((char *) private->kern_syspageptr + spsize);

    /* User RO at a fixed VA; cpu_vmm_mcreate() copies this L2 slot into every
     * process page table.
     */
    riscv_map(RTMUX_SYSPAGE_UADDR, sp_phys, spsize, RISCV_MAP_SYSPAGE_RO);
    private->user_syspageptr = TOPTR(RTMUX_SYSPAGE_UADDR);

    /* Only CPU 0's cpupage is mapped for user mode. */
    riscv_map(RTMUX_CPUPAGE_UADDR, sp_phys + spsize, spacing,
              RISCV_MAP_SYSPAGE_RO);
    private->user_cpupageptr = TOPTR(RTMUX_CPUPAGE_UADDR);

    /* kcall trampoline (ecall; ebreak), R+X, used to force a thread back into
     * the kernel (cpu_force_thread_destroyall).
     */
    paddr_t tramp_pa = calloc_ram(__PAGESIZE, __PAGESIZE);
    if (tramp_pa == NULL_PADDR)
        crash("failed to allocate kcall trampoline page\n");
    uint32_t *tramp = MAKE_1TO1_PTR(tramp_pa);
    tramp[0] = 0x00000073; /* ecall */
    tramp[1] = 0x00100073; /* ebreak */
    riscv_map(RTMUX_KCALL_UADDR, tramp_pa, __PAGESIZE, RISCV_MAP_USER_RX);

    LOGF_D(
        "syspage: kern_syspage=%p kern_cpupage=%p user_syspage=%p "
        "user_cpupage=%p\n",
        private->kern_syspageptr, private->kern_cpupageptr,
        private->user_syspageptr, private->user_cpupageptr);

    private->cpupage_spacing = spacing;

    *syspagep = sp_phys;
    *cpupagep = sp_phys + spsize;

    INIT_ENTRY(riscv, cpu);

    return (void *) sp_phys;
}
