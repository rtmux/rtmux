/*
 * RTMux capability handle table.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef _RTMUX_CAP_TABLE_H
#define _RTMUX_CAP_TABLE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdatomic.h>

/* The host tools and roottask also build the table, without the kernel
 * configuration.
 */
#ifdef KERNEL_INTERNAL
#include <generated/autoconf.h>
#endif

#ifndef EOK
#define EOK 0
#endif

#define RTMUX_CAP_GEN_SHIFT 32
#define RTMUX_CAP_SLOT_MASK 0xffffffffULL
#define RTMUX_CAP_GEN_MAX UINT32_MAX
#define RTMUX_CAP_TRANSFER_MAX 4U

/* Concurrent revocation sweeps, one per hart (rtmux_cap_sweep_begin). */
#ifdef KERNEL_INTERNAL
#define RTMUX_CAP_SWEEPERS CONFIG_PROCESSORS_MAX
#else
#define RTMUX_CAP_SWEEPERS 8
#endif

typedef uint64_t rtmux_cap_t;

enum rtmux_cap_state {
    RTMUX_CAP_FREE = 0,
    RTMUX_CAP_LIVE,
    RTMUX_CAP_REVOKING,
    RTMUX_CAP_DEAD,
};

/* Object class a capability names. ENDPOINT is 0, so a zeroed slot is an
 * endpoint; typed lookups keep a cap of one class from resolving as another
 * that names the same pointer.
 */
enum rtmux_cap_obj_type {
    RTMUX_CAP_TYPE_ENDPOINT = 0,
    RTMUX_CAP_TYPE_PROCESS,
    RTMUX_CAP_TYPE_THREAD,
};

typedef struct rtmux_cap_slot {
    uint64_t group; /* revocation group: all slots sharing it die together */
    uint32_t generation;
    uint32_t pin_count;
    uint32_t rights;
    uint8_t state;
    bool retired;
    uint8_t obj_type; /* enum rtmux_cap_obj_type */
    uint8_t pad[1];
    void *object;
    uint64_t context;
} rtmux_cap_slot_t;

/* The type tag reuses padding: the slot must not grow (LP64). */
_Static_assert(sizeof(rtmux_cap_slot_t) == 40, "cap slot must not grow");

typedef struct {
    atomic_uint next;
    atomic_uint owner;
} rtmux_cap_lock_t;

typedef struct rtmux_cap_table {
    rtmux_cap_slot_t *slots;
    uint32_t nslots;
    bool group_wrapped; /* next_group has wrapped: ids may alias a live group */
    uint64_t next_group; /* monotonic group-id source; 0 means unassigned */
    /* FIFO ticket lock outside the kspinlock_t framework (not seen by
     * CONFIG_LOCK_DEBUG). Always a LEAF: callers take any kspinlock_t first,
     * and the only nesting is cap_lock_pair's two locks in pointer order.
     * Thread context only, interrupts left enabled.
     */
    rtmux_cap_lock_t lock;
    uint64_t alloc_count;
    uint64_t delegate_count;
    uint64_t transfer_count;
    uint64_t revoke_count;
    uint64_t revoke_stale_count;
    uint64_t lookup_denied_count;
    int last_denied;
    uint32_t scan_end; /* one past the highest slot ever filled; only rises */
} rtmux_cap_table_t;

typedef struct rtmux_cap_transfer {
    rtmux_cap_t cap;
    uint32_t rights;
    uint32_t flags;
} rtmux_cap_transfer_t;

typedef struct rtmux_cap_stats {
    uint64_t alloc_count;
    uint64_t delegate_count;
    uint64_t transfer_count;
    uint64_t revoke_count;
    uint64_t revoke_stale_count;
    uint64_t lookup_denied_count;
    uint64_t retired_slots;
    int last_denied;
} rtmux_cap_stats_t;

/* Deliberately uncontracted: an unproved ACSL contract is an axiom. Contract
 * and prove it together when a proof needs it.
 */
static inline rtmux_cap_t rtmux_cap_make(uint32_t generation, uint32_t slot)
{
    return ((uint64_t) generation << RTMUX_CAP_GEN_SHIFT) | slot;
}

/* ACSL contracts for Frama-C/WP, needed by kernel/cap/table.c's proofs. */
/*@ assigns \nothing;
    ensures \result == (uint32_t) (cap & RTMUX_CAP_SLOT_MASK);
 */
static inline uint32_t rtmux_cap_slot(rtmux_cap_t cap)
{
    return (uint32_t) (cap & RTMUX_CAP_SLOT_MASK);
}

/*@ assigns \nothing;
    ensures \result == (uint32_t) (cap >> RTMUX_CAP_GEN_SHIFT);
 */
static inline uint32_t rtmux_cap_generation(rtmux_cap_t cap)
{
    return (uint32_t) (cap >> RTMUX_CAP_GEN_SHIFT);
}

int rtmux_cap_table_init(rtmux_cap_table_t *table,
                         rtmux_cap_slot_t *slots,
                         size_t nslots);
int rtmux_cap_alloc(rtmux_cap_table_t *table,
                    void *object,
                    uint32_t rights,
                    rtmux_cap_t *out);
int rtmux_cap_alloc_context(rtmux_cap_table_t *table,
                            void *object,
                            uint64_t context,
                            uint32_t rights,
                            rtmux_cap_t *out);

/* Allocate a cap of obj_type (the plain allocs make ENDPOINT); resolve it with
 * rtmux_cap_lookup_pin_typed.
 */
int rtmux_cap_alloc_typed(rtmux_cap_table_t *table,
                          void *object,
                          uint64_t context,
                          uint32_t rights,
                          uint8_t obj_type,
                          rtmux_cap_t *out);

/* Whether an alloc of a cap of obj_type has ever been made, in any table (one
 * that then failed for want of a slot counts too). Delegation and transfer copy
 * a cap's type, so while this is false no cap of the type exists anywhere: an
 * object only such caps could name, read once no alloc can be making one over
 * it, needs no revoke walk.
 */
bool rtmux_cap_type_minted(uint8_t obj_type);

int rtmux_cap_get_or_alloc_context(rtmux_cap_table_t *table,
                                   void *object,
                                   uint64_t context,
                                   uint32_t rights,
                                   rtmux_cap_t *out);
int rtmux_cap_lookup_pin(rtmux_cap_table_t *table,
                         rtmux_cap_t cap,
                         uint32_t rights,
                         void **object);
int rtmux_cap_lookup_pin_context(rtmux_cap_table_t *table,
                                 rtmux_cap_t cap,
                                 uint32_t rights,
                                 void **object,
                                 uint64_t *context);

/* Pin a cap only of obj_type (the plain lookups demand ENDPOINT); a mismatch is
 * ESTALE, checked before the rights.
 */
int rtmux_cap_lookup_pin_typed(rtmux_cap_table_t *table,
                               rtmux_cap_t cap,
                               uint32_t rights,
                               uint8_t obj_type,
                               void **object,
                               uint64_t *context);

/* Drop one pin.
 *
 * Returns the object iff this was the last pin on a revoked slot (the caller
 * then destroys it), else NULL.
 */
void *rtmux_cap_unpin(rtmux_cap_table_t *table, rtmux_cap_t cap);

/* Revoke the cap, blocking new lookups. The object comes back for destruction
 * exactly once: via *dead (may be NULL) if unpinned, else from the last unpin.
 */
int rtmux_cap_revoke(rtmux_cap_table_t *table, rtmux_cap_t cap, void **dead);
int rtmux_cap_abort(rtmux_cap_table_t *table, rtmux_cap_t cap);
int rtmux_cap_delegate(rtmux_cap_table_t *table,
                       rtmux_cap_t cap,
                       uint32_t rights,
                       rtmux_cap_t *out);
int rtmux_cap_transfer(rtmux_cap_table_t *table,
                       const rtmux_cap_transfer_t *xfers,
                       rtmux_cap_t *out,
                       size_t nxfers);
int rtmux_cap_transfer_to(rtmux_cap_table_t *src_table,
                          rtmux_cap_table_t *dst_table,
                          const rtmux_cap_transfer_t *xfers,
                          rtmux_cap_t *out,
                          size_t nxfers);

/* rtmux_cap_transfer_to that also reports each moved cap's object and context
 * (either array may be NULL), read under the transfer's table locks.
 */
int rtmux_cap_transfer_to_ctx(rtmux_cap_table_t *src_table,
                              rtmux_cap_table_t *dst_table,
                              const rtmux_cap_transfer_t *xfers,
                              rtmux_cap_t *out,
                              size_t nxfers,
                              const void **objects,
                              uint64_t *contexts);

/* Bounded scan for a live cap naming object with at least rights; matches the
 * object, not the table-local id, so it works across tables. Does not pin.
 * Connect-time check only, off the message hot path.
 */
bool rtmux_cap_has_object(rtmux_cap_table_t *table,
                          const void *object,
                          uint32_t rights);

/* The same, also requiring obj_type, for gates where the pointer alone is not a
 * safe discriminator.
 */
bool rtmux_cap_has_object_typed(rtmux_cap_table_t *table,
                                const void *object,
                                uint32_t rights,
                                uint8_t obj_type);
int rtmux_cap_revoke_object(rtmux_cap_table_t *table, const void *object);

/* A revocation of every cap naming object, in table after table, is atomic per
 * table only: a transfer could copy a cap from a table not yet visited into one
 * already done. From rtmux_cap_sweep_begin() to rtmux_cap_sweep_end() every
 * transfer of a cap naming object fails with ESTALE, as if the walk had reached
 * its source first. Each sweeper runs one walk at a time: EBUSY if one is under
 * way, EINVAL for a bad sweeper or no object.
 */
int rtmux_cap_sweep_begin(unsigned sweeper, const void *object);
void rtmux_cap_sweep_end(unsigned sweeper);
int rtmux_cap_revoke_object_context(rtmux_cap_table_t *table,
                                    const void *object,
                                    uint64_t context);

int rtmux_cap_stats(rtmux_cap_table_t *table, rtmux_cap_stats_t *out);

#endif
