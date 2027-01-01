/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Per-load TLB and fence.i accounting (kernel/ext/load-stats.c): the tlb.load_*
 * keys of /sys/kstats.
 */

#ifndef _KERNEL_LOAD_STATS_H
#define _KERNEL_LOAD_STATS_H

#include <stdbool.h>

struct mm_as;
struct kstat_tlb;

/* Join the load in progress in adp, if any, before sending a broadcast for it.
 * Caller holds as_slock. True if joined; the caller then calls load_leave.
 */
bool load_join_locked(struct mm_as *adp);

/* load_join_locked, taking as_slock. */
bool load_join(struct mm_as *adp);

/* Leave a load joined with load_join or load_settle_begin, adding the remote
 * shootdowns sent while joined, of the harts in adp (targeted) or of every hart
 * (full), and the fence.i broadcasts. The last to leave a settling load folds
 * its counts into the totals and maxima.
 */
void load_leave(struct mm_as *adp,
                unsigned targeted,
                unsigned full,
                unsigned icache);

/* Start settling the load in adp: end it, so that no later broadcast joins, and
 * join it for the owed flush (*owed) and fence.i (*icache_owed) the caller
 * sends next. False if no load is in progress (nothing joined).
 */
bool load_settle_begin(struct mm_as *adp, bool *owed, bool *icache_owed);

/* Fill the TLB counters of /sys/kstats (kext_soul_stats). */
void mm_load_stats(struct kstat_tlb *out);

#endif
