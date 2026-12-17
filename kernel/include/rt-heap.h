/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * Post-boot kernel heap accounting (kheap_postboot_allocs). With
 * CONFIG_RT_HEAP_PROFILE, an allocation on a realtime path is counted in
 * kheap_rt_allocs and logged at the next /sys/kstats read; see docs/kstats.md.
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

/* Count and record an allocation on a realtime path; lock- and alloc-free. */
void rt_heap_note(size_t size, const void *site);

/* Log the violations since the last call; no lock held. */
void rt_heap_report(void);

/* Mark the hart as in class ctx; returns the previous mark for
 * rt_heap_ctx_leave (marks nest).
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
