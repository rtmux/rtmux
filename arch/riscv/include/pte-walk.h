/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RTMUX_RISCV_PTE_WALK_H
#define RTMUX_RISCV_PTE_WALK_H
#include "sv39-lookup.h"
#define pte_walk_alloc_fn sv39_alloc_fn
#define pte_walk_clean_pages sv39_clean_pages
#define pte_walk_harvest_pages sv39_harvest_pages
#define pte_walk_is_mark sv39_is_mark
#define pte_walk_leaf_ok sv39_leaf_ok
#define pte_walk_leaf_paddr sv39_leaf_paddr
#define pte_walk_leaf_size sv39_leaf_size
#define pte_walk_lookup_leaf sv39_lookup_leaf
#define pte_walk_manip_pages sv39_manip_pages
#define pte_walk_past_end sv39_past_end
#define pte_walk_peek_pages sv39_peek_pages
#define pte_walk_tables_needed sv39_tables_needed
#define pte_walk_track_slot sv39_track_slot
#define pte_walk_walk_slot sv39_walk_slot
#define pte_walk_walk_to sv39_walk_to
#define pte_walk_is_leaf(e, level) cpu_pte_leaf(e, level)
#define PTE_WALK_POISON_CHECK SV39_POISON_CHECK
#define PTE_CHANGED_VALID SV39_CHANGED_VALID
#define PTE_CHANGED_FILLED SV39_CHANGED_FILLED

static inline int pte_walk_is_user_page(pte_t e)
{
    return (e & (PTE_V | PTE_U)) == (PTE_V | PTE_U);
}
#endif
