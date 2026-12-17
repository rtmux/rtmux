/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <core/globals.h>
#include <cpu-inline.h>
#include <plic-regs.h>
#include <paging.h>

#define PLIC_NUM_SOURCES 128

/* startup/mmu.c maps the PLIC at VA = PA + KERNEL_VIRT_BASE. */
#define PLIC_REG(off)                                                         \
    ((volatile uint32_t *) ((uintptr_t) (plic_base + (unsigned long) (off)) + \
                            KERNEL_VIRT_BASE))

/* For IST-dispatched sources the complete is deferred to __interrupt_unmask,
 * once the IST drained the device: the source has de-asserted, so the gateway
 * goes InService -> Idle, not -> Pending (one spurious IRQ per real one).
 * SCLAIM is addressed by context, so any hart can complete; only the claiming
 * hart is recorded.
 */
#define PLIC_NO_CLAIM 0xff
static uint8_t plic_claim_hart[PLIC_NUM_SOURCES];

/* Owning hart per source, set before the attach's unmask; riscv_plic_unmask
 * (init-intrinfo.c) SENABLEs only that hart. PLIC_NO_OWNER broadcasts.
 */
#define PLIC_NO_OWNER 0xff

uint8_t plic_owner_hart[PLIC_NUM_SOURCES];

/* Boot CPU only. Mask/unmask toggle source priority between 0 (never
 * deliver) and 1 (init-intrinfo.c).
 */
void plic_init(void)
{
    for (int i = 0; i < PLIC_NUM_SOURCES; i++) {
        plic_claim_hart[i] = PLIC_NO_CLAIM;
        plic_owner_hart[i] = PLIC_NO_OWNER;
    }

    /* No PLIC (none in the device tree, or CONFIG_RISCV_PLIC off): external
     * interrupts stay off. plic_inithart() clears SIE.SEIE, plic_claim()
     * crashes if one is taken anyway, and init_intrinfo() registers no PLIC
     * vectors, so an attach, mask or unmask fails with EINVAL.
     */
    if (!plic_base) {
#ifdef CONFIG_RISCV_PLIC
        kprintf("plic_init: no PLIC in the device tree, external interrupts "
                "disabled\n");
#else
        kprintf("plic_init: the configured machine has no PLIC, external "
                "interrupts disabled\n");
#endif
        return;
    }

    for (int i = 1; i < PLIC_NUM_SOURCES; i++)
        *PLIC_REG(PLIC_OFF_PRIORITY + i * 4) = 1;

    kprintf("plic_init: %d sources configured\n", PLIC_NUM_SOURCES - 1);
}

/* The one place that decides SIE.SEIE; cpu_idle() carries it through. */
void plic_inithart(void)
{
    if (!plic_base) {
        w_sie(r_sie() & ~SIE_SEIE); /* no PLIC: keep SIE.SEIE clear */
        return;
    }

    unsigned hart = get_cpunum();

    *PLIC_REG(PLIC_OFF_SPRIORITY(hart)) = 0;
    w_sie(r_sie() | SIE_SEIE);
}

/* Returns the IRQ (1-127), or 0 if none is pending. Without a PLIC SEIP stays
 * set, so returning 0 would retake the trap forever: crash instead.
 */
int plic_claim(void)
{
    unsigned hart = get_cpunum();

    if (!plic_base)
        crash("plic_claim: external interrupt on cpu %u with no PLIC", hart);
    return (int) *PLIC_REG(PLIC_OFF_SCLAIM(hart));
}

/* For kernel-handler and spurious claims; IST sources use the deferred pair. */
void plic_complete(int irq)
{
    unsigned hart = get_cpunum();
    *PLIC_REG(PLIC_OFF_SCLAIM(hart)) = (uint32_t) irq;
}

/* Via interrupt_mask_claim(), under the intr_slock section that masks the
 * level.
 */
void plic_record_claim(int irq)
{
    if (irq > 0 && irq < PLIC_NUM_SOURCES)
        plic_claim_hart[irq] = (uint8_t) get_cpunum();
}

/* From riscv_plic_unmask, under intr_slock, before it rewrites the enable
 * bits; a no-op with no claim outstanding. A claim is recorded only with a
 * mask, so the source priority is still 0 here.
 *
 * A PLIC ignores a completion for a source not enabled on the target context,
 * so the claiming hart's enable bit is set first: an unmask after a detach and
 * re-attach pinned elsewhere can clear it in the gap between reading SCLAIM
 * and recording the claim. At priority 0 the bit delivers nothing.
 */
void plic_complete_deferred(int irq)
{
    if (irq <= 0 || irq >= PLIC_NUM_SOURCES)
        return;
    uint8_t hart = plic_claim_hart[irq];
    if (hart == PLIC_NO_CLAIM)
        return;
    plic_claim_hart[irq] = PLIC_NO_CLAIM;
    *PLIC_REG(PLIC_OFF_SENABLE(hart) + ((unsigned) irq / 32) * 4) |=
        1U << ((unsigned) irq % 32);
    /* Order the device writes even on a relaxed I/O region: the enable lands
     * before the complete, and the complete before the caller's enable update.
     */
    __asm__ volatile("fence o, o" ::: "memory");
    *PLIC_REG(PLIC_OFF_SCLAIM(hart)) = (uint32_t) irq;
    __asm__ volatile("fence o, o" ::: "memory");
}

/* Out-of-range irq is ignored: callers pass arbitrary vector numbers. */
void plic_set_owner_hart(int irq, unsigned hart)
{
    if (irq <= 0 || irq >= PLIC_NUM_SOURCES)
        return;
    plic_owner_hart[irq] = (uint8_t) hart;
}

void plic_clear_owner_hart(int irq)
{
    if (irq <= 0 || irq >= PLIC_NUM_SOURCES)
        return;
    plic_owner_hart[irq] = PLIC_NO_OWNER;
}
