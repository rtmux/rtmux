/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * init-intrinfo.c — Populate the syspage intrinfo section.
 *
 * Two interrupt controllers: [0] Timer — S-mode timer interrupt (scause
 * cause=5), 1 vector [1] PLIC — external device interrupts (scause cause=9),
 * 128 vectors PLIC IRQ N maps to interrupt level (32 + N). Without a PLIC in
 * the device tree only [0] is registered.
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

/* Timer mask/unmask */

/* Mask the S-mode timer interrupt.
 *
 * Parameters:
 *   sp     : syspage entry (unused)
 *   vector : interrupt vector (unused)
 * Return value: 0
 */
static int riscv_timer_mask(struct syspage_entry *sp, int vector)
{
    (void) sp;
    (void) vector;
    w_sie(r_sie() & ~SIE_STIE);
    return 0;
}

/* Unmask the S-mode timer interrupt (unless disabled via kopt).
 *
 * Parameters:
 *   sp     : syspage entry (unused)
 *   vector : interrupt vector (unused)
 * Return value: 0
 */
static int riscv_timer_unmask(struct syspage_entry *sp, int vector)
{
    (void) sp;
    (void) vector;
    if (!kopt.disable_timer)
        w_sie(r_sie() | SIE_STIE);
    return 0;
}

/* PLIC mask/unmask */

/* PLIC mask/unmask callbacks.
 *
 * The 'vector' parameter from the kernel is a 0-based offset within this
 * intrinfo entry (i.e., the PLIC IRQ number directly). The kernel computes it
 * as: level - level_base.
 */

/* PLIC mask/unmask strategy — priority-based, matching FreeBSD's
 * sys/riscv/riscv/plic.c (plic_disable_intr / plic_enable_intr).
 *
 * Masking by toggling the per-hart S-enable bit fails on real SiFive FU740
 * silicon: when senable is cleared across the claim→complete window, the
 * gateway can end up stuck in a state where subsequent level assertions of the
 * source are not re-delivered to the previously-enabled harts. QEMU's PLIC
 * model forgives this; FU740 does not.
 *
 * The priority-based scheme leaves the per-hart enable bits alone in mask and
 * uses the PLIC source-priority register (0 = blocked, 1 = allow) as the mask
 * gate. Only unmask rewrites the enable bits, routing the source to its owner
 * hart(s) after any deferred complete has gone out (riscv_plic_unmask).
 */
static int riscv_plic_mask(struct syspage_entry *sp, int irq)
{
    (void) sp;
    *PLIC_REG(PLIC_OFF_PRIORITY + (unsigned) irq * 4) = 0;
    return 0;
}

/* Unmask a PLIC source: acknowledge any deferred completion, enable it on the
 * owner hart(s), then raise its priority above the threshold so the IRQ can
 * fire.
 *
 * Parameters:
 *   sp  : syspage entry (unused)
 *   irq : PLIC IRQ number
 * Return value: 0
 */
static int riscv_plic_unmask(struct syspage_entry *sp, int irq)
{
    extern void plic_complete_deferred(int irq);
    extern uint8_t plic_owner_hart[]; /* PLIC_NUM_SOURCES entries */
    unsigned ncpu = sp->num_cpu;

    /* If the trap handler deferred completion for this source (IST model),
     * acknowledge it now, while priority is still 0. Once the IST has drained
     * the device the gateway moves InService->Idle, and priority=1 below
     * reopens delivery with no spurious IRQ; a source still asserted is
     * forwarded again and delivered then. No-op when nothing is outstanding
     * (e.g. first unmask at attach time).
     *
     * The complete must precede the routing loop below: a PLIC ignores a
     * completion for a source not enabled on the claiming context, which the
     * loop may be about to clear (plic_complete_deferred, irq-contract.md).
     */
    plic_complete_deferred(irq);

    /* Per-hart pinning: if a kcall_exit recorded an owner via
     * plic_set_owner_hart(), SENABLE only that hart and clear the bit on every
     * other hart (to drop any stale broadcast SENABLE a previous attach may
     * have left behind). Otherwise, fall back to the broadcast model for
     * kernel-handler levels and sources that haven't been pinned yet.
     */
    uint8_t owner = (irq > 0 && irq < 128) ? plic_owner_hart[irq] : 0xff;
    if (owner != 0xff) {
        for (unsigned i = 0; i < ncpu; i++) {
            unsigned hart = i;
            volatile uint32_t *en =
                PLIC_REG(PLIC_OFF_SENABLE(hart) + ((unsigned) irq / 32) * 4);
            if (hart == owner)
                *en |= 1U << ((unsigned) irq % 32);
            else
                *en &= ~(1U << ((unsigned) irq % 32));
        }
    } else {
        /* Broadcast: kernel-handler sources, or attach paths that ran before
         * pinning was recorded.
         */
        for (unsigned i = 0; i < ncpu; i++) {
            unsigned hart = i;
            volatile uint32_t *en =
                PLIC_REG(PLIC_OFF_SENABLE(hart) + ((unsigned) irq / 32) * 4);
            *en |= 1U << ((unsigned) irq % 32);
        }
    }

    /* Raise priority above the per-hart threshold (0) so the IRQ can fire, only
     * once the enable bits above have landed: a hart whose bit this call
     * cleared must not see the source deliverable.
     */
    __asm__ volatile("fence o, o" ::: "memory");
    *PLIC_REG(PLIC_OFF_PRIORITY + (unsigned) irq * 4) = 1;
    return 0;
}

/* Init */

/* KVA() — force a kernel-half VA for a function pointer, regardless of whether
 * init_intrinfo runs pre- or post-MMU-switch.
 *
 * "init_intrinfo" is called from hardware_init() which executes BEFORE
 * switch_to_high_va() in entry.c (line 157 vs 176). At that point the MMU is in
 * physical-addressing mode and PC is the kernel's load PA (~0x80200000+). GCC
 * under -mcmodel=medany emits PC-relative "auipc + addi" for symbol addresses,
 * so &riscv_plic_unmask resolves to the PA at runtime — e.g. 0x0000000080207b88
 * instead of the linked VA 0xFFFFFFC080207B88. The 8-byte sd writes that
 * truncated value into iip[*].mask / .unmask, and every subsequent
 * ilp->info->unmask() jumps to a low-half VA that isn't mapped in any process
 * pgdir, with scause=12 instruction-page-fault as the user-visible symptom.
 *
 * Fix: OR the PC-relative-derived address with KERNEL_VIRT_BASE. The upper bits
 * of KERNEL_VIRT_BASE (0xFFFFFFC000000000) and the kernel's load-PA range
 * (0x80000000+) do not overlap, so OR == ADD here, and the result is the linked
 * kernel VA in either MMU mode (idempotent if the symbol address already has
 * the upper bits set).
 */
#define KVA(fn) ((typeof(fn) *) ((uintptr_t) (fn) | KERNEL_VIRT_BASE))

/* Populate the syspage intrinfo section with the timer and, when the device
 * tree has one, the PLIC interrupt-controller entries and their mask/unmask
 * callbacks.
 */
void init_intrinfo()
{
    /* Two entries, timer + PLIC, or only the timer when the device tree has no
     * PLIC: its vectors then do not exist, and interrupt_attach_thread() on one
     * fails with EINVAL instead of waiting for an interrupt that never comes.
     */
    unsigned n = plic_base ? 2 : 1;
    set_syspage_section(&lsp.intrinfo, n * sizeof(struct intrinfo_entry));
    struct intrinfo_entry *iip = lsp.intrinfo.p;
    memset(iip, 0, n * sizeof(*iip));

    /* [0] Timer interrupt */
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

    /* [1] PLIC — external device interrupts */
    iip[1].vector_base = PLIC_VECTOR_BASE;
    iip[1].num_vectors = 128;
    iip[1].cascade_vector = ~0U;
    iip[1].mask = KVA(riscv_plic_mask);
    iip[1].unmask = KVA(riscv_plic_unmask);

    LOGF_I("%s: timer(base=%u,n=%u) plic(base=%u,n=%u)\n", __func__,
           iip[0].vector_base, iip[0].num_vectors, iip[1].vector_base,
           iip[1].num_vectors);
}
