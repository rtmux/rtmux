/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * Realtime heap profile (CONFIG_RT_HEAP_PROFILE): charge each kernel heap
 * allocation made after boot to the path that asked for it, and count the ones
 * on a realtime path. See kernel/include/rt-heap.h and docs/kstats.md.
 */

#include <core/globals.h>
#include <rt-heap.h>

_Atomic uint64_t kheap_rt_allocs;

/* The first violations, kept for rt_heap_report. A slot is claimed by the count
 * it was given (kheap_rt_allocs before the add), so writers never share one;
 * state moves EMPTY -> READY (release, after the fields) -> SHOWN.
 */
#define RT_HEAP_RECS 8

enum { RT_REC_EMPTY, RT_REC_READY, RT_REC_SHOWN };

static struct rt_heap_rec {
    const void *site;
    size_t size;
    int call;
    unsigned cpu;
    uint8_t ctx;
    _Atomic uint8_t state;
} rt_heap_recs[RT_HEAP_RECS];

/* The realtime class of a kernel call number or in-kernel phase (pc_syscall).
 * Object creation and teardown calls (channels, connections, threads, timers,
 * interrupt attach), the sync calls and the privileged roottask calls are not
 * realtime paths here; docs/kstats.md says why.
 */
static uint8_t rt_heap_call_ctx(int call)
{
    switch (call) {
    case IN_KCALL_PHASE_FAULT:
    case __KSYS_INTERRUPT_WAIT:
    case __KSYS_INTERRUPT_MASK:
    case __KSYS_INTERRUPT_UNMASK:
        return RT_HEAP_CTX_TRAP;
    case IN_KCALL_PHASE_DISPATCH:
    case __KSYS_SCHED_GET:
    case __KSYS_SCHED_SET:
    case __KSYS_SCHED_YIELD:
    case __KSYS_SCHED_INFO:
        return RT_HEAP_CTX_SCHED;
    case IN_KCALL_PHASE_TIMER:
    case __KSYS_CLOCK_TIME:
    case __KSYS_CLOCK_PERIOD:
    case __KSYS_CLOCK_ID:
    case __KSYS_TIMER_SETTIME:
    case __KSYS_TIMER_INFO:
    case __KSYS_TIMER_TIMEOUT:
        return RT_HEAP_CTX_TIMER;
    default:
        if (ksys_call_is_msg(call))
            return RT_HEAP_CTX_IPC;
        return RT_HEAP_CTX_NONE;
    }
}

void rt_heap_note(size_t size, const void *site)
{
    unsigned cpu = get_cpunum();
    uint8_t ctx = pcpu_array[cpu].pc_heap_ctx;
    int call = __atomic_load_n(&pcpu_array[cpu].pc_syscall, __ATOMIC_RELAXED);
    uint64_t n;

    /* A mark wins: a trap handler's own, or an allowed exception's, which is
     * not counted. Otherwise a kernel call or in-kernel phase in progress on
     * this hart names the path. Outside both (a kernel thread, or the idle
     * loop) the allocation is not on a realtime path.
     */
    if (ctx == RT_HEAP_CTX_EXEMPT)
        return;
    if (ctx == RT_HEAP_CTX_NONE) {
        if (__atomic_load_n(&in_kcall[cpu], __ATOMIC_RELAXED) == 0)
            return;
        ctx = rt_heap_call_ctx(call);
        if (ctx == RT_HEAP_CTX_NONE)
            return;
    }

    /* Release: heap_note counted this request in kheap_postboot_allocs first,
     * so a reader that sees this add also sees that one (kext_soul_stats).
     */
    n = atomic_fetch_add_explicit(&kheap_rt_allocs, 1, memory_order_release);
    if (n < RT_HEAP_RECS) {
        struct rt_heap_rec *r = &rt_heap_recs[n];

        r->site = site;
        r->size = size;
        r->call = call;
        r->cpu = cpu;
        r->ctx = ctx;
        atomic_store_explicit(&r->state, RT_REC_READY, memory_order_release);
    }
}

void rt_heap_report(void)
{
    static const char *const names[] = {
        [RT_HEAP_CTX_NONE] = "none",   [RT_HEAP_CTX_TRAP] = "trap",
        [RT_HEAP_CTX_IPC] = "ipc",     [RT_HEAP_CTX_SCHED] = "sched",
        [RT_HEAP_CTX_TIMER] = "timer",
    };

    for (unsigned i = 0; i < RT_HEAP_RECS; i++) {
        struct rt_heap_rec *r = &rt_heap_recs[i];
        uint8_t ready = RT_REC_READY;

        if (!atomic_compare_exchange_strong_explicit(
                &r->state, &ready, RT_REC_SHOWN, memory_order_acquire,
                memory_order_relaxed))
            continue;
        kprintf(
            "rt-heap: realtime-path allocation %u: ctx=%s call=%d cpu=%u "
            "size=%lu site=%lx\n",
            i + 1, r->ctx < NUM_ELTS(names) ? names[r->ctx] : "?", r->call,
            r->cpu, (unsigned long) r->size, (unsigned long) r->site);
    }
}
