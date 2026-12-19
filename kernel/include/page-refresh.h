/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef _PAGE_REFRESH_H
#define _PAGE_REFRESH_H

/* The refresh of a cached file page in place (KPAGE_REFRESH, kernel/mm/
 * page-refresh.c) takes write access from every tracked entry of the page for
 * the length of one call: each gets PTE_SW_WP in place of PTE_W. No writer
 * waits for the call. One that is about to store through a marked entry breaks
 * the mark under as_slock (page_refresh_break): the entry takes PTE_W back, and
 * PTE_D for a store made at once, keeps the mark, and the store goes on. The
 * call checks the marks under as_slock and merges and gives the access back
 * under the same hold, so a break comes either before the check, which then
 * sees PTE_W and merges nothing (EBUSY), or after the access is back and the
 * page has its new bytes. A store to the page through a tracked mapping is so
 * either seen by the call or before it, or made after the page has its new
 * bytes.
 *
 * A transfer that writes another address space translates its user addresses
 * first and copies through the direct map after (mm_map_xfer). The step that
 * does both is marked on its hart (pc_xfer_step odd) from before the first
 * tracked entry is read, so that a refresh that took the access after that read
 * waits for the step, whose mark (mm_xfer_stored) it then sees. A part it
 * translates through a marked entry is noted, not broken: the copy breaks the
 * mark (PTE_W only) just before its first byte there (xferiov_walk), and the
 * record of the bytes copied gives PTE_D (mm_xfer_stored), so a page the
 * transfer translates but does not reach, as with a short reply, keeps the mark
 * and takes the refresh.
 */

#include <stdbool.h>
#include <stdint.h>

/* PAGE_REFRESH_ALIAS_MAX and the call's arguments (struct
 * kcall_args_kpage_refresh) are in priv.h.
 */

/* Break the mark of a tracked level-0 entry at pte, if it has it: give it
 * PTE_W, and PTE_D if bits has it, keeping PTE_SW_WP, and count it in
 * tlb.refresh_breaks. The entry as left. This hart holds as_slock.
 */
uint64_t page_refresh_break(uint64_t *pte, uint64_t bits);

/* The kstats of page refreshes (kernel/mm/page-refresh.c): marks a writer broke
 * (tlb.refresh_breaks), parts a transfer noted as marked
 * (tlb.refresh_xfer_marked), and refreshes that gave the access back unmerged
 * as a hart had not answered their TLB shootdown, or had not ended a transfer
 * step, in time (tlb.refresh_flush_timeouts, tlb.refresh_drain_timeouts).
 */
extern _Atomic uint64_t page_refresh_breaks;
extern _Atomic uint64_t page_refresh_xfer_marked;
extern _Atomic uint64_t page_refresh_flush_timeouts;
extern _Atomic uint64_t page_refresh_drain_timeouts;

/* Whether a page refresh holds the write access of prp's tracked entry for va,
 * which a store the caller makes through the direct map and records under the
 * same hold (mm_range_stored) breaks. Caller holds as_slock.
 */
struct process_entry;
bool mm_refresh_holds(struct process_entry *prp, uintptr_t va);

/* Take as_slock and break the mark of prp's entry for va with bits, if it has
 * it (page_refresh_break).
 */
void mm_refresh_break(struct process_entry *prp, uintptr_t va, uint64_t bits);

/* Answer this hart's pending TLB flush requests now (arch/riscv/cpu-pte.c). */
void cpu_tlb_flush_poll(void);

/* The current hart's transfer step is about to read a tracked entry it may
 * write through; the matching end is xfer_write_step_end.
 */
void xfer_write_step_begin(void);
void xfer_write_step_end(void);

#endif /* _PAGE_REFRESH_H */
