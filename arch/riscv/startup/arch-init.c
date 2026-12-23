/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <startup.h>
#include <startup-api.h>
#include <core/timebase.h>

int cpu_handle_common_option(int opt)
{
    (void) opt;
    return 0;
}

void *startup_memory_map(unsigned size, paddr_t phys, unsigned prot_flags)
{
    (void) size;
    (void) prot_flags;
    return (void *) ((uintptr_t) phys);
}

void startup_memory_unmap(void *p)
{
    (void) p;
}

void init_clocks(void)
{
    kprintf("%s\n", __func__);
}

void init_cpuinfo(void)
{
    unsigned ncpu = lsp.syspage.p->num_cpu;
    extern unsigned hart_ids[];
    extern char cpu_isa_string[];
    extern char cpu_compatible[];

    set_syspage_section(&lsp.cpuinfo, sizeof(struct cpuinfo_entry) * ncpu);

    const char *name = cpu_isa_string[0]   ? cpu_isa_string
                       : cpu_compatible[0] ? cpu_compatible
                                           : "rv64g";
    unsigned name_off = add_string(name);

    struct cpuinfo_entry *cpu = lsp.cpuinfo.p;
    for (unsigned i = 0; i < ncpu; i++) {
        /* Entry i is logical CPU i; .cpu is its architectural hart ID. */
        cpu[i].cpu = hart_ids[i];
        /* The timebase in MHz: there is no CPU clock-rate source, so do
         * not derive a cycle rate from it.
         */
        cpu[i].speed = (uint32_t) (kopt.timebase_freq / 1000000);
        cpu[i].flags = CPU_FLAG_MMU | CPU_FLAG_FPU;
        cpu[i].name = (uint16_t) name_off;
        cpu[i].data_cache = CACHE_LIST_END;
        cpu[i].ins_cache = CACHE_LIST_END;
    }

    kprintf("%s: %u CPUs, %s, %lu MHz timebase\n", __func__, ncpu, name,
            kopt.timebase_freq / 1000000);
}

/* init_hwinfo: a second FDT pass publishing devices in hwinfo. */

#define FDT_IRQ_MAX 8U
#define MAX_FDT_DEVICES 16

/* The node being parsed (hwi_ctx) and the nodes with both "compatible" and
 * "reg", registered after the parse.
 */
static struct fdt_dev {
    paddr_t base;
    paddr_t size;
    uint32_t irq[FDT_IRQ_MAX];
    unsigned irq_count;
    uint32_t phandle;
    bool has_phandle;
    uint32_t iommu_phandle;
    uint32_t iommu_stream;
    bool has_iommu_stream;
    char compatible[48];
} hwi_ctx, fdt_devices[MAX_FDT_DEVICES];
static unsigned num_fdt_devices;

static void hwinfo_handle_property(const char *prop,
                                   void *data,
                                   const unsigned datalen)
{
    uint32_t *cells = data;

    if (!strcmp(prop, "compatible") && datalen > 0) {
        unsigned n = datalen < sizeof(hwi_ctx.compatible)
                         ? datalen
                         : sizeof(hwi_ctx.compatible) - 1;
        memcpy(hwi_ctx.compatible, data, n);
        hwi_ctx.compatible[n] = '\0';
    }

    /* Assumes #address-cells=2, #size-cells=2 (QEMU virt). */
    if (!strcmp(prop, "reg") && datalen >= 16) {
        hwi_ctx.base =
            ((uint64_t) ENDIAN_RET32(cells[0]) << 32) | ENDIAN_RET32(cells[1]);
        hwi_ctx.size =
            ((uint64_t) ENDIAN_RET32(cells[2]) << 32) | ENDIAN_RET32(cells[3]);
    }

    /* The system IOMMU publishes several IRQs: keep a bounded list. */
    if (!strcmp(prop, "interrupts") && datalen >= 4) {
        unsigned n = datalen / sizeof(uint32_t);

        if (n > FDT_IRQ_MAX)
            n = FDT_IRQ_MAX;
        hwi_ctx.irq_count = n;
        for (unsigned i = 0; i < n; i++)
            hwi_ctx.irq[i] = ENDIAN_RET32(cells[i]);
    }

    if ((!strcmp(prop, "phandle") || !strcmp(prop, "linux,phandle")) &&
        datalen >= 4) {
        hwi_ctx.phandle = ENDIAN_RET32(cells[0]);
        hwi_ctx.has_phandle = true;
    }

    if (!strcmp(prop, "iommus") && datalen >= 8) {
        hwi_ctx.iommu_phandle = ENDIAN_RET32(cells[0]);
        hwi_ctx.iommu_stream = ENDIAN_RET32(cells[1]);
        hwi_ctx.has_iommu_stream = true;
    }
}

/* Keep the node just parsed if it has "compatible" and "reg", and start the
 * next one empty.
 */
static void hwinfo_commit_node(void)
{
    if (hwi_ctx.compatible[0] && hwi_ctx.base &&
        num_fdt_devices < MAX_FDT_DEVICES)
        fdt_devices[num_fdt_devices++] = hwi_ctx;
    memset(&hwi_ctx, 0, sizeof(hwi_ctx));
}

static const char *hwinfo_prev_node;

static void hwinfo_prop_cb(const char *node,
                           const char *prop,
                           void *data,
                           const unsigned datalen)
{
    /* A changed node name commits the previous node. */
    if (node != hwinfo_prev_node && hwinfo_prev_node)
        hwinfo_commit_node();
    hwinfo_prev_node = node;
    hwinfo_handle_property(prop, data, datalen);
}

static void hwinfo_node_cb(const char *name)
{
    (void) name;
    if (hwinfo_prev_node)
        hwinfo_commit_node();
    else
        memset(&hwi_ctx, 0, sizeof(hwi_ctx));
    hwinfo_prev_node = NULL;
}

/* Publish d as device name with its MMIO window. */
static unsigned hwinfo_add_mmio(const char *name,
                                const struct fdt_dev *d,
                                unsigned bus_off)
{
    unsigned dev_off = hwidev_add(name, 0, bus_off);

    hwitag_add_location(dev_off, d->base, d->size, 0, HWI_ADDRSPACE_MEMORY);
    return dev_off;
}

/* Devices published with their MMIO window and first IRQ, by compatible prefix.
 * The sifive UART is not 8250-compatible: a distinct name for
 * dev-serial-sifive. The goldfish RTC alarm is a self-triggerable real IRQ for
 * the section 15 unified-wait fixture (the kernel reads the RTC only at boot);
 * the sifive GPIO is for the gpio-latency fixture (absent on QEMU virt).
 */
static const struct {
    const char *prefix;
    const char *name;
    const char *kind;
} hwinfo_simple[] = {
    {"ns16550", "ns16550", "serial"},
    {"sifive,fu540-c000-uart", "sifive-uart", "serial"},
    {"sifive,fu740-c000-uart", "sifive-uart", "serial"},
    {"sifive,uart0", "sifive-uart", "serial"},
    {"google,goldfish-rtc", "goldfish-rtc", "rtc"},
    {"sifive,gpio0", "sifive-gpio", "gpio"},
    {"sifive,fu540-c000-gpio", "sifive-gpio", "gpio"},
    {"sifive,fu740-c000-gpio", "sifive-gpio", "gpio"},
};

void init_hwinfo(void)
{
    unsigned root_off, bus_off, dev_off;

    num_fdt_devices = 0;
    hwinfo_prev_node = NULL;
    memset(&hwi_ctx, 0, sizeof(hwi_ctx));

    fdt_handle_node_cb = hwinfo_node_cb;
    fdt_handle_property_cb = hwinfo_prop_cb;
    parse_fdt(NULL);
    hwinfo_commit_node();
    fdt_handle_node_cb = NULL;
    fdt_handle_property_cb = NULL;

    root_off = 0; /* root "hw" is always at offset 0 */

    bus_off = hwibus_add(HWI_ITEM_BUS_INTERNAL, root_off);

    unsigned num_virtio = 0;
    for (unsigned i = 0; i < num_fdt_devices; i++) {
        struct fdt_dev *d = &fdt_devices[i];
        unsigned irq0 = d->irq_count ? d->irq[0] : HWI_ILLEGAL_VECTOR;
        unsigned k;

        for (k = 0; k < NUM_ELTS(hwinfo_simple); k++)
            if (!strncmp(d->compatible, hwinfo_simple[k].prefix,
                         strlen(hwinfo_simple[k].prefix)))
                break;
        if (k < NUM_ELTS(hwinfo_simple)) {
            dev_off = hwinfo_add_mmio(hwinfo_simple[k].name, d, bus_off);
            if (d->irq_count)
                hwitag_add_irq(dev_off, irq0);
            kprintf("hwinfo: %s %s @ %#lx irq %u\n", hwinfo_simple[k].kind,
                    d->compatible, (unsigned long) d->base, irq0);
        } else if (!strncmp(d->compatible, "virtio,mmio", 11)) {
            dev_off = hwinfo_add_mmio("virtio", d, bus_off);
            if (d->irq_count)
                hwitag_add_irq(dev_off, irq0);
            if (d->has_iommu_stream) {
                char opt[32];

                ksnprintf(opt, sizeof(opt), "iommu-phandle=%u",
                          d->iommu_phandle);
                hwitag_add_optstr(dev_off, opt);
                ksnprintf(opt, sizeof(opt), "iommu-stream=%u",
                          d->iommu_stream);
                hwitag_add_optstr(dev_off, opt);
            }
            num_virtio++;
            LOGF_T("hwinfo: virtio @ %#lx irq %u\n", (unsigned long) d->base,
                   irq0);
        } else if (!strncmp(d->compatible, "riscv,iommu", 11)) {
            unsigned irq_cells;
            bool two_cell_irqs;

            dev_off = hwinfo_add_mmio("riscv-iommu", d, bus_off);
            two_cell_irqs = d->irq_count > 1 && (d->irq_count % 2) == 0 &&
                            d->irq[1] <= 4;
            irq_cells = two_cell_irqs ? 2 : 1;
            for (unsigned irq = 0; irq < d->irq_count; irq += irq_cells)
                hwitag_add_irq(dev_off, d->irq[irq]);
            if (d->has_phandle) {
                char opt[32];

                ksnprintf(opt, sizeof(opt), "fdt-phandle=%u", d->phandle);
                hwitag_add_optstr(dev_off, opt);
            }
            kprintf("hwinfo: iommu %s @ %#lx irqs %u\n", d->compatible,
                    (unsigned long) d->base,
                    (d->irq_count + irq_cells - 1) / irq_cells);
        }
    }
    if (num_virtio)
        kprintf("hwinfo: %u virtio-mmio slot%s\n", num_virtio,
                num_virtio > 1 ? "s" : "");

    /* The PCIe host bridge (board.c pci_fdt), on its own "pci" bus. */
    if (pci_fdt.ecam_size) {
        unsigned pci_bus_off;

        pci_bus_off = hwibus_add(HWI_ITEM_BUS_PCI, root_off);
        /* ECAM as MMIO so hwi_find_as() resolves it. */
        hwitag_add_location(pci_bus_off, pci_fdt.ecam_base, pci_fdt.ecam_size,
                            0, HWI_ADDRSPACE_MEMORY);
        /* INTA; INTB..INTD follow, the driver applies the swizzle. */
        if (pci_fdt.irq_base)
            hwitag_add_irq(pci_bus_off, pci_fdt.irq_base);
        for (unsigned i = 0; i < pci_fdt.num_windows; i++) {
            hwitag_add_pci_window(pci_bus_off, pci_fdt.windows[i].pci_addr,
                                  pci_fdt.windows[i].cpu_addr,
                                  pci_fdt.windows[i].size,
                                  pci_fdt.windows[i].flags);
        }
        if (pci_fdt.compatible[0])
            hwitag_add_optstr(pci_bus_off, pci_fdt.compatible);

        kprintf("hwinfo: pci %s ecam %#lx/%#lx irq %u windows %u\n",
                pci_fdt.compatible, (unsigned long) pci_fdt.ecam_base,
                (unsigned long) pci_fdt.ecam_size, pci_fdt.irq_base,
                pci_fdt.num_windows);

        /* DesignWare MSI controller (FU740): DBI window as "location", the
         * aggregate MSI IRQ as "irq", for the pci-server. Absent on QEMU virt.
         */
        if (pci_fdt.dbi_size && pci_fdt.msi_irq) {
            unsigned msi_off = hwidev_add("dw_pcie_msi", 0, pci_bus_off);
            hwitag_add_location(msi_off, pci_fdt.dbi_base, pci_fdt.dbi_size, 0,
                                HWI_ADDRSPACE_MEMORY);
            hwitag_add_irq(msi_off, pci_fdt.msi_irq);
            kprintf("hwinfo: pci dw_pcie_msi dbi %#lx/%#lx irq %u\n",
                    (unsigned long) pci_fdt.dbi_base,
                    (unsigned long) pci_fdt.dbi_size, pci_fdt.msi_irq);
        }
    }
}

/* Boot time was read by read_rtc_boot_time() before the MMU was on. */
void init_qtime(void)
{
    extern unsigned fdt_cpu_nodes, fdt_cpu_sstc;
    extern bool timer_use_sstc;

    set_syspage_section(&lsp.qtime, sizeof(struct qtime_entry));
    systime_t *qtp = lsp.qtime.p;
    struct timebase tb;
    memset(qtp, 0, sizeof(*qtp));

    qtp->cycles_per_sec = kopt.timebase_freq;
    /* Conversions use the multiplier and shift pair; timer_rate is only the
     * rounded one-tick resolution (ns) that clock_getres reports.
     */
    timebase_init(&tb, kopt.timebase_freq);
    qtp->ns_mult = tb.ns_mult;
    qtp->ns_pre = tb.ns_pre;
    qtp->cyc_mult = tb.cyc_mult;
    qtp->cyc_pre = tb.cyc_pre;
    qtp->timer_rate = tb.res_ns;
    qtp->timer_scale = -9;
    qtp->intr = 5; /* S-mode timer interrupt vector */
    qtp->epoch = 1970;
    qtp->flags = 0;

    /* Sstc listed on every cpu node: the timer deadline is a CSR write, not
     * an SBI call. The firmware owns the contract: it must list sstc only for
     * a hart whose menvcfg.STCE it set, and drop it otherwise. The kernel
     * does not probe, since an illegal instruction need not reach S-mode.
     */
    timer_use_sstc = fdt_cpu_nodes && fdt_cpu_sstc == fdt_cpu_nodes;
    kprintf("%s: timer=%s timebase=%lu\n", __func__,
            timer_use_sstc ? "sstc" : "sbi", (unsigned long) kopt.timebase_freq);

    if (rtc_boot_time) {
        qtp->boot_time = rtc_boot_time;
        kprintf("%s: boot_time=%lu (Unix epoch)\n", __func__, qtp->boot_time);
    }

    LOGF_I("%s: cycles_per_sec=%lu timer_rate=%lu intr=%ld\n", __func__,
           qtp->cycles_per_sec, qtp->timer_rate, qtp->intr);
}
