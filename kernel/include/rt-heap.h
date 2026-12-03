/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * Kernel heap accounting after boot, and the realtime heap profile.
 *
 * Every kernel heap allocation made once the boot hart has entered its idle
 * loop is counted in kheap_postboot_allocs (/sys/kstats kheap.allocs). With
 * CONFIG_RT_HEAP_PROFILE the allocator also asks which path wanted the memory
 * (rt_heap_note, kernel/object/rt-heap.c): a trap or interrupt handler, a
 * message-passing call, a scheduler call or the dispatch on the way out of the
 * kernel, or a clock or timer call. Such an allocation is a realtime-path
 * violation, counted in kheap_rt_allocs (kheap.rt_allocs) and logged with its
 * call site the next time /sys/kstats is read. docs/kstats.md lists the
 * classification and the calls deliberately left out of it.
 */
#ifndef _KERNEL_RT_HEAP_H
#define _KERNEL_RT_HEAP_H

#include <stddef.h>
#include <stdint.h>

/* The realtime path classes, in pcpu.pc_heap_ctx and the violation log. */
enum rt_heap_ctx {
    RT_HEAP_CTX_NONE,   /* not a realtime path */
    RT_HEAP_CTX_TRAP,   /* interrupt, IPI or exception handler */
    RT_HEAP_CTX_IPC,    /* message-passing call */
    RT_HEAP_CTX_SCHED,  /* scheduler call or dispatch on kernel exit */
    RT_HEAP_CTX_TIMER,  /* clock interrupt, clock or timer call, expiry */
    RT_HEAP_CTX_EXEMPT, /* on such a path, but an allowed exception */
};

extern _Atomic uint64_t kheap_postboot_allocs;
extern _Atomic uint64_t kheap_used_bytes; /* /sys/kstats kheap.used_bytes */

#ifdef CONFIG_RT_HEAP_PROFILE
extern _Atomic uint64_t kheap_rt_allocs;

/* Classify one allocation of size bytes asked for at site (the caller of the
 * allocator entry point); count and record it when it is on a realtime path.
 * Takes no lock and does not allocate.
 */
void rt_heap_note(size_t size, const void *site);

/* Log, once each, the violations recorded since the last call. Runs from the
 * /sys/kstats read (kext_soul_stats), with no lock held.
 */
void rt_heap_report(void);

/* Mark the calling hart as running a trap handler of class ctx, or an allowed
 * exception (RT_HEAP_CTX_EXEMPT), and return the previous mark, which the
 * caller hands back to rt_heap_ctx_leave when it is done. Marks nest: an
 * interrupt taken in a kernel call restores the call's.
 */
#define rt_heap_ctx_enter(cpu, ctx)                     \
    ({                                                  \
        uint8_t _rt_prev = pcpu_array[cpu].pc_heap_ctx; \
        pcpu_array[cpu].pc_heap_ctx = (uint8_t) (ctx);  \
        _rt_prev;                                       \
    })
#define rt_heap_ctx_leave(cpu, prev) (pcpu_array[cpu].pc_heap_ctx = (prev))
#else
#define rt_heap_ctx_enter(cpu, ctx) ((void) (cpu), (void) (ctx), (uint8_t) 0)
#define rt_heap_ctx_leave(cpu, prev) ((void) (cpu), (void) (prev))
#endif

#endif /* _KERNEL_RT_HEAP_H */
