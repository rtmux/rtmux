/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * SMP bring-up, called by roottask late in message_start() to start the other
 * harts and enable cross-CPU dispatch.
 */

#include <core/globals.h>
extern long cpu_start_hart(unsigned cpu, uintptr_t start);

extern unsigned hart_ids[];

/* Wait for each secondary hart to join (tuning): microseconds under QEMU and on
 * the FU740, so one absent after half a second is treated as dead.
 */
#define SMP_START_WAIT_MS 500

/* Built whatever CONFIG_PROCESSORS_MAX is: cpu_start_others() calls
 * smp_inject(). Boot options reach the bring-up failure paths: hart-start-fail
 * fails the last CPU's SBI start, hart-start-late starts it after its wait
 * expired (so it parks), ap-crash-early crashes a CPU before it joins.
 */
#ifdef CONFIG_DEBUG_INJECT
static bool smp_cmdline_has(const char *opt)
{
    extern char boot_command_line_orig[];
    const char *p = boot_command_line_orig;
    size_t n = strlen(opt);

    while (*p) {
        while (*p == ' ')
            p++;
        if (!strncmp(p, opt, n) && (p[n] == ' ' || p[n] == '\0'))
            return true;
        while (*p && *p != ' ')
            p++;
    }
    return false;
}

static bool smp_inject_at(unsigned cpu, unsigned target, const char *opt)
{
    return cpu == target && smp_cmdline_has(opt);
}

/* True if opt is set and cpu is the last CPU, the one injected faults hit. */
bool smp_inject(unsigned cpu, const char *opt)
{
    return smp_inject_at(cpu, num_processors - 1, opt);
}

/* CPUs 3 and 4 enter crash handling after committing to join and before
 * publishing pc_alive. CPU 2 has accepted PARKIT and the last hart is absent.
 * Both crashers must know the other's join has committed before either takes
 * the first rendezvous snapshot.
 */
void smp_inject_ap_crash(unsigned cpu)
{
    if ((cpu != 3 && cpu != 4) || num_processors != 6 ||
        !smp_cmdline_has("rtmux.inject=ap-crash-early"))
        return;
    unsigned peer = 7 - cpu;
    uint64_t start = cpu_clock_ticks();
    uint64_t ticks = qtimeptr->cycles_per_sec / 1000 * SMP_START_WAIT_MS;
    while (
        !cpu_online(1) ||
        cpu_in_mask(__atomic_load_n(&legal_cpu_bitmask, __ATOMIC_ACQUIRE), 2) ||
        __atomic_load_n(&smp_slot[peer], __ATOMIC_ACQUIRE) != SMP_SLOT_JOINED) {
        if (cpu_clock_ticks() - start >= ticks)
            crash(
                "early crash fixture missing online cpu 1, parked cpu 2 or "
                "committed peer");
        MEM_BARRIER_RW();
    }
    crash("injected crash on cpu %u before online", cpu);
}
#endif

#if CONFIG_PROCESSORS_MAX > 1
void cpu_tlb_flush_poll(void); /* arch/riscv/cpu-pte.c */

/* One spin of a bring-up wait. The waits keep interrupts off for up to half a
 * second for each absent hart, and the harts already started may shoot down
 * meanwhile (roottask maps memory while this runs), so answer their requests
 * here rather than hold the shooter for the whole wait.
 */
static void smp_wait_spin(void)
{
    cpu_tlb_flush_poll();
    MEM_BARRIER_RW();
}

/* Wait until cpu joins, at most ticks from its start request; true if it did.
 * On expiry abandon its slot, OPEN or ARRIVED; a hart that loses that race
 * parks.
 */
static bool smp_wait_join(unsigned cpu, uint64_t ticks)
{
    for (;;) {
        uint32_t state = __atomic_load_n(&smp_slot[cpu], __ATOMIC_ACQUIRE);

        if (state == SMP_SLOT_JOINED)
            return true;
        if (state == SMP_SLOT_ABANDONED)
            return false; /* its SBI start failed */
        if (cpu_clock_ticks() - smp_start_tick[cpu] >= ticks &&
            __atomic_compare_exchange_n(&smp_slot[cpu], &state,
                                        SMP_SLOT_ABANDONED, false,
                                        __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
            return false;
        smp_wait_spin();
    }
}

#ifdef CONFIG_DEBUG_INJECT
/* Start a CPU already given up on; report whether it arrived and parked. */
static void smp_inject_late_restart(unsigned cpu, uint64_t ticks)
{
    uintptr_t start = (uintptr_t) _smpstart;
    uint64_t t0;
    bool arrived;

    if (CPU_VADDR_IN_RANGE(start))
        start = CPU_V2P(start);
    (void) cpu_start_hart(cpu, start);
    t0 = cpu_clock_ticks();
    while (!(arrived = __atomic_load_n(&smp_slot[cpu], __ATOMIC_ACQUIRE) ==
                       SMP_SLOT_ARRIVED) &&
           cpu_clock_ticks() - t0 < ticks)
        smp_wait_spin(); /* _smpstart swaps ARRIVED in, then parks */
    kprintf("smp: hart %u (cpu %u) %s\n", hart_ids[cpu], cpu,
            arrived ? "arrived late, parked" : "still absent");
}
#endif

/* Drop a CPU that did not start from the legal mask. Its pc_alive stays false,
 * which every cross-CPU wait (RCU, TLB shootdown, hartwatch) skips.
 */
static void smp_drop_cpu(unsigned cpu)
{
    kprintf("smp: hart %u (cpu %u) did not start, dropped\n", hart_ids[cpu],
            cpu);
    __atomic_and_fetch(&legal_cpu_bitmask, ~(1ULL << cpu), __ATOMIC_RELEASE);
    __atomic_and_fetch(&online_cpu_mask, ~(1ULL << cpu), __ATOMIC_RELEASE);
}
#endif

/* Start the secondary harts and open the SMP dispatch gate. */
void kext_smp_bringup(void *unused)
{
    (void) unused;

#if CONFIG_PROCESSORS_MAX > 1
    uint64_t ticks = qtimeptr->cycles_per_sec / 1000 * SMP_START_WAIT_MS;
    unsigned me = get_cpunum();
    unsigned online = 1; /* this hart */

    /* Pool threads were readied before the harts booted, so their IPIs were
     * lost: IPI_RESCHED is sent again below once each AP is alive.
     */
    online += cpu_start_others((uintptr_t) _smpstart);

    /* Boot-time busy-wait; each deadline runs from its own start request. */
    for (unsigned cpu = 0; cpu < num_processors; cpu++) {
        uint64_t t0;

        if (cpu == me)
            continue;
        if (!smp_wait_join(cpu, ticks)) {
            smp_drop_cpu(cpu);
#ifdef CONFIG_DEBUG_INJECT
            if (smp_inject(cpu, "rtmux.inject=hart-start-late"))
                smp_inject_late_restart(cpu, ticks);
#endif
            continue;
        }

        /* pc_alive follows a join within a few instructions. */
        t0 = cpu_clock_ticks();
        while (!__atomic_load_n(&pcpu_array[cpu].pc_alive, __ATOMIC_ACQUIRE)) {
            if (cpu_clock_ticks() - t0 >= ticks)
                crash("smp: hart %u (cpu %u) arrived but never came alive",
                      hart_ids[cpu], cpu);
            smp_wait_spin();
        }
#ifdef CONFIG_DEBUG_INJECT
        if (cpu == 2 && num_processors == 6 &&
            smp_cmdline_has("rtmux.inject=ap-crash-early")) {
            SENDIPI(cpu, IPI_PARKIT);
            continue;
        }
#endif
        SENDIPI(cpu, IPI_RESCHED);
        online++;
    }
    kprintf("smp: %u harts online\n", online);
#endif

    /* Until now idle.c and dispatch.c kept secondary harts off the ready queue
     * while roottask wired up its pool.
     */
    smp_dispatch_enabled = 1;
}
