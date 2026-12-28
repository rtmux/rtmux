/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/* calls.c — RISC-V kernel-side bits of the kcall ABI: ksys_dbgprint and the
 * in-kernel syscall_priv shortcut.
 */

#define _RTMUX_NO_SYSCALL_PROTOS
#include <core/globals.h>
#include <page-refresh.h> /* cpu_tlb_flush_poll */
#include "sbi.h"
#ifdef CONFIG_DEBUG_INJECT
#include <private/inject.h> /* inject_dbgprint_polled */
#endif

/* __KSYS_DBGPRINT: print a user buffer to the console. SBI DBCN cannot
 * translate a user VA, so the bytes stream through a kernel buffer in chunks,
 * each copied fault-guarded (a bad pointer stops the write). Kernel code uses
 * kprintf instead. Any process can ask, for any length, and the call runs with
 * interrupts off, so it answers TLB shootdowns between chunks: another hart's
 * waits on it for one chunk's write at most, not the whole buffer.
 */
int kdecl ksys_dbgprint(thread_t *act, struct kcall_args_dbgprint *kap)
{
    const char *str = kap->str;
    size_t len = kap->len;
    char buf[256];

    (void) act;

    if (!str || len == 0)
        return 0;

    /* The xfer guard recovers only user faults, so a kernel VA would disclose
     * memory or panic. boundary_addr is not enough (roottask's admits kernel
     * VAs): KERNEL_VIRT_BASE is the split for every process.
     */
    uintptr_t last = (uintptr_t) str + len - 1;
    if (last < (uintptr_t) str || last >= KERNEL_VIRT_BASE)
        return 0;

    while (len > 0) {
        size_t chunk = min_size(len, sizeof(buf));

        if (xfer_memcpy(buf, str, chunk) != 0)
            break;
        sbi_dbcn_write(buf, chunk);
#ifdef CONFIG_DEBUG_INJECT
        unsigned done = inject_tlb_done_now();
#endif
        cpu_tlb_flush_poll();
#ifdef CONFIG_DEBUG_INJECT
        inject_dbgprint_polled(done);
#endif
        str += chunk;
        len -= chunk;
    }
    return 0;
}

/* Bumped by roottask's heartbeat thread (__KSYS_PRIV_HEARTBEAT): while it
 * advances the scheduler still dispatches roottask threads. The timer-driven
 * stall detector dumps state when it goes stale.
 */
volatile unsigned heartbeat_seq;

void kext_heartbeat(void *arg)
{
    (void) arg;
    heartbeat_seq++;
}

/* The slot-2 privileged kcall for kernel callers, without the ECALL round
 * trip. Returns the handler's SETKSTATUS, -ENOSYS for a bad id, or -EPERM.
 */
long syscall_priv(int id, void *arg)
{
    thread_t *act;
    long ret;
    unsigned cpu;
    bool nested;
    int outer;

    cpu = get_cpunum();

    /* in_kcall nests. A nested call hands the outer call's phase back on
     * return, so the outer call's next steps are still attributed to it.
     */
    nested = __atomic_load_n(&in_kcall[cpu], __ATOMIC_RELAXED) != 0;
    outer = __atomic_load_n(&pcpu_array[cpu].pc_syscall, __ATOMIC_RELAXED);
    in_kcall_inc();
    in_kcall_phase(priv_call_phase((unsigned) id));

    act = get_active_thread_chk(cpu);
    if (!act || !act->process)
        crash_halt("bad actives[] in syscall_priv");

    SETREGSTATUS(&act->reg, 0);
    ret = priv_dispatch(act->process, (unsigned) id, arg);
    if (ret != EOK) {
        ret = -ret;
        goto out;
    }

    ret = (long) REGSTATUS(&act->reg);

out:
    if (nested)
        in_kcall_phase(outer);
    in_kcall_dec();
    return ret;
}
