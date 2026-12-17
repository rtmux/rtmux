/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * Define various SMP specific macros that are shared between the kernel and
 * proc
 */

/* PROCESSORS_MAX is always CONFIG_PROCESSORS_MAX (from Kconfig). */
#define PROCESSORS_MAX CONFIG_PROCESSORS_MAX

extern unsigned num_processors;

#if CONFIG_PROCESSORS_MAX > 1
#define WANT_SMP_MACROS
#endif

#define SPINLOCK(spin) intrspin_acquire(spin)
#define SPINUNLOCK(spin) intrspin_release(spin)

#if defined(WANT_SMP_MACROS)

#define SENDIPI(cpu, cmd) send_ipi(cpu, cmd)
#define SMP_SPINVAR(class, var) class intrspin_t var
#define INTR_LOCK(s) interrupt_lock(s)
#define INTR_UNLOCK(s) interrupt_unlock(s)
#define MEM_BARRIER_WR() __cpu_membarrier()
#define MEM_BARRIER_RW() __cpu_membarrier()

#else /* Single-CPU */
#define SENDIPI(cpu, cmd)
#define SMP_SPINVAR(class, var)
#define INTR_LOCK(s) interrupt_disable()
#define INTR_UNLOCK(s) interrupt_enable()
#define MEM_BARRIER_WR()
#define MEM_BARRIER_RW()
#endif

/* LEGAL_CPU_BITMASK — bitmask of the logical CPUs that were not dropped: set to
 * 0..num_processors-1 at boot; kext_smp_bringup() clears the bit of a CPU whose
 * hart does not start. 64 bits wide, so PROCESSORS_MAX may not exceed 64 (the
 * runmask ABI caps it at 32 today, see kernel/sched/thread.c).
 */
extern uint64_t legal_cpu_bitmask;
_Static_assert(CONFIG_PROCESSORS_MAX <= 64,
               "LEGAL_CPU_BITMASK holds at most 64 logical CPUs");
#define LEGAL_CPU_BITMASK legal_cpu_bitmask

/* online_cpu_mask — CPUs that joined and run; an AP's bit is set just before it
 * publishes pc_alive. Loops that signal or wait for CPUs test cpu_online();
 * scheduler queue scans visit every CPU so threads queued on an absent AP are
 * still taken. send_ipi() refuses a CPU outside LEGAL_CPU_BITMASK.
 */
extern uint64_t online_cpu_mask;

#ifndef CPU_ONLINE_DEFINED /* this header has no include guard */
#define CPU_ONLINE_DEFINED

/* One acquire load for a loop over CPUs (test with cpu_in_mask()) */
static inline uint64_t cpu_online_snapshot(void)
{
    return __atomic_load_n(&online_cpu_mask, __ATOMIC_ACQUIRE);
}

static inline int cpu_in_mask(uint64_t mask, unsigned cpu)
{
    return cpu < 64 && (mask >> cpu) & 1;
}

static inline int cpu_online(unsigned cpu)
{
    return cpu_in_mask(cpu_online_snapshot(), cpu);
}
#endif

/* IPI commands for the SMP kernel. */
#define IPI_RESCHED 0x00000001
#define IPI_TIMESLICE 0x00000002
#define IPI_TLB_FLUSH 0x00000004
#define IPI_TLB_SAFE 0x00000008
#define IPI_CONTEXT_SAVE 0x00000010
#define IPI_CHECK_INTR 0x00000020
#define IPI_PARKIT 0x00000040
#define IPI_INTR_UNMASK 0x00000080
#define IPI_INTR_MASK 0x00000100
#define IPI_CLOCK_LOAD 0x00000200
#define IPI_DEBUG_SPIN 0x00000800 /* CONFIG_DEBUG_INJECT: busy-wait irq-off */
#define IPI_CRASH 0x00000400 /* sibling crash — quiesce + join rendezvous */
