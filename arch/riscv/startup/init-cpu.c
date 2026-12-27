/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <startup.h>
#include <cpu-inline.h>
#include <sbi.h>

extern void __strap_entry(void);
extern char boot_command_line_orig[];

uint8_t cpu_icount_boot;

/* The rtmux.icount= token (scripts/emu.sh instruction-count clock). */
static bool cmdline_has_icount(void)
{
    static const char key[] = "rtmux.icount=";
    const char *p = boot_command_line_orig;

    while (*p) {
        while (*p == ' ')
            p++;
        if (!strncmp(p, key, sizeof key - 1))
            return true;
        while (*p && *p != ' ')
            p++;
    }
    return false;
}

void init_traps(void)
{
    w_stvec((uint64_t) __strap_entry);
}

/* From kernel_init(), on the boot CPU, after all other init. */
void init_cpu(void)
{
    w_sie(r_sie() | SIE_SSIE);

    /* The S-mode process loader touches PTE_U pages. */
    w_sstatus(r_sstatus() | SSTATUS_SUM);

    /* U-mode may read rdtime (TM) so a probe can time sub-tick operations: a
     * deliberate, documented side channel (docs/rt-budgets.md), kept to TM
     * alone; CY stays trapped. The instruction-count boot also exposes
     * instret (IR), on the boot hart only, so that mode is one-hart. Needs
     * mcounteren delegation, which OpenSBI does.
     */
    cpu_icount_boot = cmdline_has_icount();
    w_scounteren(cpu_icount_boot ? 0x6 : 0x2);
}

/* One trap vector with cause-based dispatch: no interrupt code to generate. */
void cpu_interrupt_init(unsigned num_levels)
{
    (void) num_levels;
}
