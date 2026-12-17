/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * Populate the syspage intrinfo section: [0] the S-mode timer (1 vector) and,
 * when the device tree has one, [1] the PLIC (128 vectors, IRQ N at level
 * PLIC_VECTOR_BASE + N).
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <startup.h>
#include <startup-api.h>
#include <cpu-inline.h>
#include <runtime.h>
#include <plic-regs.h>
#include <plic-vector.h>
#include <paging.h>

#define PLIC_REG(off)                                                         \
    ((volatile uint32_t *) ((uintptr_t) (plic_base + (unsigned long) (off)) + \
                            KERNEL_VIRT_BASE))

static int riscv_timer_mask(struct syspage_entry *sp, int vector)
{
    (void) sp;
    (void) vector;
    w_sie(r_sie() & ~SIE_STIE);
    return 0;
}

static int riscv_timer_unmask(struct syspage_entry *sp, int vector)
{
    (void) sp;
    (void) vector;
    if (!kopt.disable_timer)
        w_sie(r_sie() | SIE_STIE);
    return 0;
}

/* PLIC callbacks get the IRQ number (level - vector_base). Masking uses the
 * source priority (0 = blocked), as FreeBSD's plic.c does: clearing the
 * per-hart enable bit across claim->complete can wedge the FU740 gateway so
 * later assertions are never re-delivered. Only unmask rewrites enable bits.
 */
static int riscv_plic_mask(struct syspage_entry *sp, int irq)
{
    (void) sp;
    *PLIC_REG(PLIC_OFF_PRIORITY + (unsigned) irq * 4) = 0;
    return 0;
}

/* Complete any deferred claim, route to the owner hart(s), then priority 1. */
static int riscv_plic_unmask(struct syspage_entry *sp, int irq)
{
    extern void plic_complete_deferred(int irq);
    extern uint8_t plic_owner_hart[]; /* PLIC_NUM_SOURCES entries */
    unsigned ncpu = sp->num_cpu;

    /* Complete a deferred claim while priority is still 0, so reopening below
     * raises no spurious IRQ. It must precede the routing loop: a PLIC ignores
     * a completion for a source not enabled on the claiming context, which the
     * loop may clear (irq-contract.md).
     */
    plic_complete_deferred(irq);

    /* A pinned source (plic_set_owner_hart) is enabled on its owner only,
     * clearing stale broadcast bits; otherwise broadcast.
     */
    uint8_t owner = (irq > 0 && irq < 128) ? plic_owner_hart[irq] : 0xff;
    for (unsigned hart = 0; hart < ncpu; hart++) {
        volatile uint32_t *en =
            PLIC_REG(PLIC_OFF_SENABLE(hart) + ((unsigned) irq / 32) * 4);
        if (owner == 0xff || hart == owner)
            *en |= 1U << ((unsigned) irq % 32);
        else
            *en &= ~(1U << ((unsigned) irq % 32));
    }

    /* Raise priority only once the enable bits have landed: a hart whose bit
     * was just cleared must not see the source deliverable.
     */
    __asm__ volatile("fence o, o" ::: "memory");
    *PLIC_REG(PLIC_OFF_PRIORITY + (unsigned) irq * 4) = 1;
    return 0;
}

/* Linked kernel VA of fn. This runs before switch_to_high_va(), where medany's
 * PC-relative addressing yields the load PA, which is unmapped in process
 * pgdirs. KERNEL_VIRT_BASE's bits do not overlap the load PA, so OR is
 * idempotent.
 */
#define KVA(fn) ((typeof(fn) *) ((uintptr_t) (fn) | KERNEL_VIRT_BASE))

void init_intrinfo()
{
    /* Without a PLIC its vectors do not exist, so attaching one is EINVAL
     * rather than a wait for an interrupt that never comes.
     */
    unsigned n = plic_base ? 2 : 1;
    set_syspage_section(&lsp.intrinfo, n * sizeof(struct intrinfo_entry));
    struct intrinfo_entry *iip = lsp.intrinfo.p;
    memset(iip, 0, n * sizeof(*iip));

    iip[0].vector_base = 5;
    iip[0].num_vectors = 1;
    iip[0].cascade_vector = ~0U;
    iip[0].mask = KVA(riscv_timer_mask);
    iip[0].unmask = KVA(riscv_timer_unmask);

    if (!plic_base) {
        LOGF_I("%s: timer(base=%u,n=%u), no PLIC\n", __func__,
               iip[0].vector_base, iip[0].num_vectors);
        return;
    }

    iip[1].vector_base = PLIC_VECTOR_BASE;
    iip[1].num_vectors = 128;
    iip[1].cascade_vector = ~0U;
    iip[1].mask = KVA(riscv_plic_mask);
    iip[1].unmask = KVA(riscv_plic_unmask);

    LOGF_I("%s: timer(base=%u,n=%u) plic(base=%u,n=%u)\n", __func__,
           iip[0].vector_base, iip[0].num_vectors, iip[1].vector_base,
           iip[1].num_vectors);
}
