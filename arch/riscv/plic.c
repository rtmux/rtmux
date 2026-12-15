/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * plic.c — RISC-V Platform-Level Interrupt Controller (PLIC)
 *
 * Provides init, per-hart setup, claim, and complete operations for the PLIC on
 * QEMU virt and platforms with the same PLIC layout.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <core/globals.h>
#include <cpu-inline.h>
#include <plic-regs.h>
#include <paging.h>

/* Number of PLIC interrupt sources to configure */
#define PLIC_NUM_SOURCES 128

/* All PLIC registers are accessed via the high-VA identity mapping.
 * startup/mmu.c maps the PLIC PA region at VA = PA + KERNEL_VIRT_BASE.
 */
#define PLIC_REG(off)                                                         \
    ((volatile uint32_t *) ((uintptr_t) (plic_base + (unsigned long) (off)) + \
                            KERNEL_VIRT_BASE))

/* Deferred-complete bookkeeping for IST-dispatched interrupt sources.
 *
 * For IST-dispatched sources the trap handler records which hart claimed the
 * interrupt but does NOT write the complete. The complete is deferred until the
 * IST has drained the device and called __interrupt_unmask — at which point the
 * source has de-asserted, so the PLIC gateway transitions InService→Idle rather
 * than InService→Pending, eliminating the one-spurious-per-real-IRQ we
 * otherwise saw.
 *
 * SCLAIM is addressed by context (per-hart), not by the writing hart, so the
 * IST can safely complete from whichever hart it happens to run on — we just
 * need to know which hart originally claimed.
 */
#define PLIC_NO_CLAIM 0xff
static uint8_t plic_claim_hart[PLIC_NUM_SOURCES];

/* Per-source pinning — recorded by ksys_interrupt_attach_{thread,event} via
 * plic_set_owner_hart() AFTER interrupt_attach returns but BEFORE the explicit
 * __interrupt_unmask the kcall_exit performs. Used by riscv_plic_unmask in
 * init-intrinfo.c to SENABLE only the owning hart (clearing the bit on every
 * other hart). 0xFF = no owner = broadcast delivery for kernel-handler levels
 * and pre-pinning fallback.
 */
#define PLIC_NO_OWNER 0xff

/* Non-static: read by riscv_plic_unmask in init-intrinfo.c. */
uint8_t plic_owner_hart[PLIC_NUM_SOURCES];

/* plic_init — global PLIC initialization (called once on boot CPU).
 *
 * Sets priority > 0 for all interrupt sources so they can be claimed once a
 * handler is attached (priority 0 = "never deliver"). Runtime mask/unmask is
 * then expressed by toggling priority between 0 and 1 — see init-intrinfo.c.
 */
void plic_init(void)
{
    for (int i = 0; i < PLIC_NUM_SOURCES; i++) {
        plic_claim_hart[i] = PLIC_NO_CLAIM;
        plic_owner_hart[i] = PLIC_NO_OWNER;
    }

    /* No PLIC in the device tree (e.g. SpacemiT K3, which has APLIC + IMSIC),
     * or CONFIG_RISCV_PLIC off: leave external interrupts off. plic_inithart()
     * then clears SIE.SEIE on every hart, so no external interrupt is taken; if
     * one is (SEIE set by mistake), plic_claim() crashes before it touches a
     * PLIC register, and plic_complete() is not reached. init_intrinfo()
     * registers no PLIC vectors, so an interrupt attach, mask or unmask fails
     * with EINVAL and the mask/unmask callbacks are never called.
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

/* plic_inithart — per-hart PLIC initialization.
 *
 * Sets the S-mode priority threshold to 0 (accept all priorities >= 1) and
 * enables the SIE_SEIE bit so external interrupts are delivered. Without a PLIC
 * (see plic_init) it clears SIE_SEIE instead, so this is the one place that
 * decides SEIE; cpu_idle() carries the bit through.
 *
 * Note: individual interrupt sources are enabled/disabled by the intrinfo
 * mask/unmask callbacks, not here.
 */
void plic_inithart(void)
{
    if (!plic_base) {
        w_sie(r_sie() & ~SIE_SEIE); /* no PLIC: keep SIE.SEIE clear */
        return;
    }

    unsigned hart = get_cpunum();

    /* Accept all interrupt priorities */
    *PLIC_REG(PLIC_OFF_SPRIORITY(hart)) = 0;

    /* Enable supervisor external interrupts */
    w_sie(r_sie() | SIE_SEIE);
}

/* plic_claim — claim the highest-priority pending interrupt.
 *
 * Returns the IRQ number (1-127), or 0 if no interrupt is pending.
 *
 * Without a PLIC there is nothing to claim, and SEIP stays set until whatever
 * raised it is cleared, so returning 0 would take the same trap again for ever:
 * crash instead. plic_complete() is only called with a claimed irq, so it needs
 * no check of its own.
 */
int plic_claim(void)
{
    unsigned hart = get_cpunum();

    if (!plic_base)
        crash("plic_claim: external interrupt on cpu %u with no PLIC", hart);
    return (int) *PLIC_REG(PLIC_OFF_SCLAIM(hart));
}

/* plic_complete — signal completion of an interrupt on the current hart.
 *
 * Still used by the trap handler for the "no IST" cases: kernel-handler
 * dispatch (where the handler ran synchronously in trap context) and
 * spurious/unhandled claims. For the IST case, use the record/deferred pair
 * below.
 */
void plic_complete(int irq)
{
    unsigned hart = get_cpunum();
    *PLIC_REG(PLIC_OFF_SCLAIM(hart)) = (uint32_t) irq;
}

/* plic_record_claim — note which hart took this claim, for the deferred
 * complete to target later.
 *
 * Called through interrupt_mask_claim() from the SEXT trap handler after
 * plic_claim(), in place of plic_complete() for IST-dispatched sources, under
 * the intr_slock section that masks the level.
 */
void plic_record_claim(int irq)
{
    if (irq > 0 && irq < PLIC_NUM_SOURCES)
        plic_claim_hart[irq] = (uint8_t) get_cpunum();
}

/* plic_complete_deferred — complete a previously recorded claim.
 *
 * Called from riscv_plic_unmask (the unmask callback invoked when the IST
 * raises the level back out of masked state), under intr_slock once the kernel
 * is up and before that callback rewrites the enable bits. A claim is recorded
 * only together with a mask, so whenever one is outstanding here the source
 * priority is still 0. The hart that originally claimed is identified via
 * plic_claim_hart[]; its SCLAIM register is addressed by context, so any hart
 * can perform the write.
 *
 * A PLIC ignores a completion for a source not enabled on the target context,
 * so the claiming hart's enable bit is set first. An earlier unmask can have
 * cleared it: a hart that read SCLAIM records the claim only once it holds
 * intr_slock, and a detach and re-attach pinned elsewhere can unmask in that
 * gap and find no claim to complete. With priority 0 the bit cannot deliver
 * anything; the caller's enable update then sets the bits it wants.
 *
 * Idempotent when no claim is outstanding (e.g. the unmask path run at attach
 * time before the first interrupt has ever fired).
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

/* plic_set_owner_hart / plic_clear_owner_hart — pin/unpin which hart handles a
 * given PLIC source. Called by ksys_interrupt_attach_{thread, event} (set) and
 * interrupt_unlink_locked (clear, via the weak hook below for
 * arch-independence), which both a detach and a thread teardown reach. Read by
 * riscv_plic_unmask.
 *
 * Out-of-range irq values are silently ignored — callers may compute irq from
 * arbitrary kernel vector numbers.
 */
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
