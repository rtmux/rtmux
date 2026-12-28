/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RTMUX_AARCH64_GICV2_H
#define RTMUX_AARCH64_GICV2_H

#include <aarch64-board.h>
#include <paging.h>

/* QEMU virt, GICv2 distributor and banked CPU interface. */
#define GICD(reg) \
    (*(volatile uint32_t *) (KERNEL_VIRT_BASE + ARM64_GIC + (reg)))
#define GICC(reg) \
    (*(volatile uint32_t *) (KERNEL_VIRT_BASE + ARM64_GIC + 0x10000 + (reg)))
#define GICD_CTLR 0x000
#define GICD_TYPER 0x004
#define GICD_ISENABLER 0x100
#define GICD_ICENABLER 0x180
#define GICD_ITARGETSR 0x800
#define GICD_SGIR 0xf00
#define GICC_CTLR 0x00
#define GICC_PMR 0x04
#define GICC_IAR 0x0c
#define GICC_EOIR 0x10
#define GIC_IPI 1
#define GIC_SPI_BASE 32
#define GIC_SPURIOUS 1020

static inline void gic_init_cpu(void)
{
    GICD(GICD_ISENABLER) = (1U << ARM64_TIMER_IRQ) | (1U << GIC_IPI);
    GICC(GICC_PMR) = 0xff;
    GICC(GICC_CTLR) = 1;
    __asm__ volatile("dsb sy; isb" ::: "memory");
}

static inline unsigned gic_init(void)
{
    unsigned count = ((GICD(GICD_TYPER) & 31) + 1) * 32;
    if (count > GIC_SPURIOUS)
        count = GIC_SPURIOUS;
    GICD(GICD_CTLR) = 0;
    /* Keep shared interrupts on the same CPU as their ISTs. */
    for (unsigned id = GIC_SPI_BASE; id < count; id += 4)
        GICD(GICD_ITARGETSR + id) = 0x01010101;
    GICD(GICD_CTLR) = 1;
    __asm__ volatile("dsb sy" ::: "memory");
    return count - GIC_SPI_BASE;
}

static inline void gic_enable(unsigned irq, int enable)
{
    unsigned reg = enable ? GICD_ISENABLER : GICD_ICENABLER;
    unsigned id = GIC_SPI_BASE + irq;
    GICD(reg + (id / 32) * 4) = 1U << (id % 32);
    __asm__ volatile("dsb sy" ::: "memory");
}
#endif
