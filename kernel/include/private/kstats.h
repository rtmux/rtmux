/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * /sys/kstats gauges (docs/kstats.md). SOUL_STATS (RTMUX_PRIV_CAP_SYSTEM)
 * copies one aggregate record per pool, no ids or pointers. Pools are named by
 * this list, not soul_t.type (types are shared); append only.
 */
#ifndef _PRIVATE_KSTATS_H
#define _PRIVATE_KSTATS_H

#include <stdint.h>

/* X(name, kernel soul_t variable) */
#define KSTAT_SOUL_LIST(X)                  \
    X(notification, notification_souls)     \
    X(sync, sync_souls)                     \
    X(timer, timer_souls)                   \
    X(thread, thread_souls)                 \
    X(connect, connect_souls)               \
    X(channel, channel_souls)               \
    X(process, process_souls)               \
    X(global_channel, global_channel_souls) \
    X(interrupt, interrupt_souls)           \
    X(syncevent, syncevent_souls)           \
    X(fpu, fpu_souls)                       \
    X(credential, credential_souls)         \
    X(limits, limits_souls)                 \
    X(vthread, vthread_souls)               \
    X(debug, debug_souls)                   \
    X(breakpt, breakpt_souls)               \
    X(ssinfo, ssinfo_souls)                 \
    X(threadname, threadname_souls)

enum kstat_soul_id {
#define KSTAT_SOUL_IDENT(name, var) KSTAT_SOUL_##name,
    KSTAT_SOUL_LIST(KSTAT_SOUL_IDENT)
#undef KSTAT_SOUL_IDENT
        KSTAT_SOUL_COUNT
};

/* Record kind tag, so other record kinds can be added later. */
#define KSTAT_REC_SOUL 1

struct kstat_soul_rec {
    uint32_t kind;      /* KSTAT_REC_SOUL */
    uint32_t id;        /* enum kstat_soul_id */
    uint32_t total;     /* allocated, free or in use */
    uint32_t used;      /* in use */
    uint32_t reserved;  /* free souls held back for realtime delivery */
    uint32_t highwater; /* peak in use */
};

/* Kernel heap allocation counts (kernel/include/rt-heap.h). */
struct kstat_heap {
    uint64_t allocs;    /* allocation requests since boot */
    uint64_t rt_allocs; /* those made on a realtime path */
    unsigned
        rt_profile; /* 1 if rt_allocs is counted (CONFIG_RT_HEAP_PROFILE) */
    uint64_t used_bytes; /* bytes held in heap blocks now */
};

/* TLB shootdown counters, all monotonic since boot (kernel/ext/manipulate.c).
 */
struct kstat_tlb {
    uint64_t remote_shootdowns;   /* flushes sent to at least one other hart */
    uint64_t load_starts;         /* loaded processes that started */
    uint64_t load_windows;        /* their PTE changes that needed a flush */
    uint64_t load_shootdowns;     /* their remote shootdowns */
    uint64_t load_over_half;      /* loads with shootdowns > windows / 2 */
    uint64_t icache_remote_syncs; /* fence.i broadcasts to other harts */
    uint64_t load_icache;         /* those sent for loads, start included */
    uint32_t load_full_flushes_max; /* most flushes of every hart by a load */
    uint32_t load_icache_max; /* the most fence.i broadcasts one load took */
    uint64_t remote_extra_targets;   /* harts past the first of each of them */
    uint64_t refresh_breaks;         /* page refresh marks writers broke */
    uint64_t refresh_xfer_marked;    /* marked parts transfers translated */
    uint64_t refresh_flush_timeouts; /* refreshes whose shootdown ran late */
    uint64_t refresh_drain_timeouts; /* those whose transfer drain ran late */
};

/* The last timer_expiry that fired a timer (kernel/time/timer-core.c). The
 * instruction counts are read only on an instruction-count boot and are 0
 * otherwise.
 */
struct kstat_timer_expiry {
    uint64_t seq;             /* expiries that fired a timer */
    uint32_t torn;            /* 1 if the record changed while it was read */
    uint32_t slots;           /* wheel slots its walk visited */
    uint32_t timers;          /* timers its walk examined */
    uint32_t fires;           /* timers it fired */
    uint32_t capped;          /* 1 if it stopped at the per-interrupt cap */
    uint32_t others;          /* timers on other queues as it began */
    uint32_t rebuild_slots;   /* occupied slots its rebuild read */
    uint32_t rebuild_entries; /* timers its rebuild examined */
    uint32_t rebuild_lowers;  /* times the rebuild's minimum fell */
    uint32_t pad;
    uint64_t walk_instret;      /* the walk, wheel lock held */
    uint64_t recompute_instret; /* the earliest-deadline rebuild, lock held */
    uint64_t drain_instret;     /* delivery, lock released, interrupts off */
};

struct kcall_args_soul_stats {
    struct kstat_soul_rec *out; /* caller buffer */
    unsigned n;                 /* capacity in records */
    unsigned *count_out;        /* records that exist (set even on ERANGE) */
    unsigned live_threads;  /* out: threads in some process's thread vector */
    unsigned live_timeouts; /* out: those threads that own a timeout timer */
    uint64_t *timer_intr; /* caller buffer: STIMER interrupts taken, per hart */
    unsigned timer_n;     /* capacity of timer_intr in entries */
    unsigned timer_count; /* out: online harts (set even if timer_n is short) */
    uint64_t prio_reply_overflow; /* out: walks cut at the depth below */
    unsigned prio_reply_depth;    /* out: CONFIG_PRIO_REPLY_DEPTH */
    struct kstat_heap heap;       /* out: kernel heap allocation counts */
    struct kstat_tlb tlb;         /* out: TLB shootdown counters */
    uint64_t chan_gate_overflows; /* out: channel_gate_overflows */
    /* out: the last timer expiry that fired a timer */
    struct kstat_timer_expiry expiry;
    int ret;
};

#endif
