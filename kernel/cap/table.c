/*
 * RTMux capability handle table.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <stdbool.h>
#include <stdatomic.h>
#include <string.h>
#include <cap-table.h>

#if defined(KERNEL_INTERNAL) && defined(CONFIG_DEBUG_INJECT)
#include <log.h>
#define CAP_CHECK(cond)   \
    do {                  \
        if (!(cond))      \
            crash(#cond); \
    } while (0)
#elif defined(CAP_TABLE_HOST_TEST)
#include <assert.h>
#define CAP_CHECK(cond) assert(cond)
#endif

/*@ assigns \nothing; */
static inline void cap_cpu_relax(void)
{
    atomic_signal_fence(memory_order_acq_rel);
}

/* "make verify" discharges the contracts below against this file, so they
 * describe the shipping body rather than a copy of it.
 *
 * The marker line below is what the gate reads to decide what to prove here. It
 * names functions rather than the file because a contract creates proof
 * obligations at every call site: the public rtmux_cap_* wrappers do not carry
 * contracts yet, so their calls into cap_lock and cap_lookup_pin_typed cannot
 * be discharged. Give a wrapper the same table/slots preconditions and it can
 * join the list. framac-verify:
 * cap_cpu_relax,cap_lock,cap_unlock,cap_last_denied,cap_lookup_pin_typed,rtmux_cap_slot,rtmux_cap_generation,rtmux_cap_lookup_pin,rtmux_cap_lookup_pin_context,rtmux_cap_lookup_pin_typed
 * framac-scan: kernel/cap/table.c kernel/include/cap-table.h framac-min-goals:
 * 139
 */
/*@ requires \valid(lock);
    assigns lock->next;
    ensures lock->next == (unsigned int)(\old(lock->next) + 1);
 */
static void cap_lock(rtmux_cap_lock_t *lock)
{
    unsigned ticket =
        atomic_fetch_add_explicit(&lock->next, 1u, memory_order_relaxed);
    /*@ loop assigns \nothing; */
    while (atomic_load_explicit(&lock->owner, memory_order_acquire) != ticket)
        cap_cpu_relax();
}

/*@ requires \valid(lock);
    assigns lock->owner;
    ensures lock->owner == (unsigned int)(\old(lock->owner) + 1);
 */
static void cap_unlock(rtmux_cap_lock_t *lock)
{
    unsigned owner = atomic_load_explicit(&lock->owner, memory_order_relaxed);
    atomic_store_explicit(&lock->owner, owner + 1u, memory_order_release);
}

/* The object each sweeper is revoking, NULL when it has no walk under way. */
static _Atomic(const void *) cap_swept[RTMUX_CAP_SWEEPERS];
#ifdef KERNEL_INTERNAL
_Static_assert(sizeof cap_swept / sizeof cap_swept[0] == CONFIG_PROCESSORS_MAX,
               "a sweeper slot for each hart");
#endif

static bool cap_object_swept(const void *object)
{
    unsigned i;

    for (i = 0; i < RTMUX_CAP_SWEEPERS; i++) {
        if (atomic_load_explicit(&cap_swept[i], memory_order_relaxed) == object)
            return true;
    }
    return false;
}

/* A transfer reads cap_swept under both of its table locks. It sees the walk if
 * the walk has already been through its destination table, whose lock orders
 * the two; a destination the walk comes to later is revoked with the copy in
 * it. A destination the walk never visits was published after the walk passed
 * its place, which the fence below orders before that publication.
 */
int rtmux_cap_sweep_begin(unsigned sweeper, const void *object)
{
    const void *idle = NULL;

    if (sweeper >= RTMUX_CAP_SWEEPERS || !object)
        return EINVAL;
    if (!atomic_compare_exchange_strong_explicit(&cap_swept[sweeper], &idle,
                                                 object, memory_order_relaxed,
                                                 memory_order_relaxed))
        return EBUSY;
    atomic_thread_fence(memory_order_seq_cst);
    return EOK;
}

void rtmux_cap_sweep_end(unsigned sweeper)
{
    if (sweeper < RTMUX_CAP_SWEEPERS)
        atomic_store_explicit(&cap_swept[sweeper], NULL, memory_order_release);
}

static void cap_lock_pair(rtmux_cap_table_t *a, rtmux_cap_table_t *b)
{
    if (a == b) {
        cap_lock(&a->lock);
    } else if ((uintptr_t) a < (uintptr_t) b) {
        cap_lock(&a->lock);
        cap_lock(&b->lock);
    } else {
        cap_lock(&b->lock);
        cap_lock(&a->lock);
    }
}

static void cap_unlock_pair(rtmux_cap_table_t *a, rtmux_cap_table_t *b)
{
    if (a == b) {
        cap_unlock(&a->lock);
    } else if ((uintptr_t) a < (uintptr_t) b) {
        cap_unlock(&b->lock);
        cap_unlock(&a->lock);
    } else {
        cap_unlock(&a->lock);
        cap_unlock(&b->lock);
    }
}

/*@ requires \valid(table);
    assigns table->last_denied;
 */
static void cap_last_denied(rtmux_cap_table_t *table, int error)
{
    table->last_denied = error;
}

/* Still bound to its object: LIVE, or REVOKING until the final unpin. */
static inline bool cap_slot_active(const rtmux_cap_slot_t *slot)
{
    return slot->state == RTMUX_CAP_LIVE || slot->state == RTMUX_CAP_REVOKING;
}

/* The generation stands, so old handles go stale, never alias a new cap. */
static inline void cap_slot_kill(rtmux_cap_slot_t *slot)
{
    slot->object = NULL;
    slot->context = 0;
    slot->rights = 0;
    slot->state = RTMUX_CAP_DEAD;
}

/* First reusable slot at or after "from", or 0 (reserved) if none. The one
 * place alloc and delegate retire saturated slots.
 */
static uint32_t cap_slot_take(rtmux_cap_table_t *table, uint32_t from)
{
    uint32_t i;

    for (i = from; i < table->nslots; i++) {
        rtmux_cap_slot_t *slot = &table->slots[i];

        if (slot->retired ||
            (slot->state != RTMUX_CAP_FREE && slot->state != RTMUX_CAP_DEAD))
            continue;

        /* Saturated: can never mint a fresh handle */
        if (slot->generation == RTMUX_CAP_GEN_MAX) {
            slot->retired = true;
            continue;
        }
        return i;
    }
    return 0;
}

/* Transfer reservation must be side-effect free until the whole batch fits. */
static uint32_t cap_slot_find(rtmux_cap_table_t *table, uint32_t from)
{
    uint32_t i;

    for (i = from; i < table->nslots; i++) {
        rtmux_cap_slot_t *slot = &table->slots[i];

        if (!slot->retired &&
            (slot->state == RTMUX_CAP_FREE || slot->state == RTMUX_CAP_DEAD) &&
            slot->generation != RTMUX_CAP_GEN_MAX)
            return i;
    }
    return 0;
}

/* The only way a slot goes live, so the one place that raises scan_end. The
 * generation bump cannot wrap to the reserved 0: saturated slots are never
 * taken.
 */
static rtmux_cap_t cap_slot_fill(rtmux_cap_table_t *table,
                                 uint32_t index,
                                 uint64_t group,
                                 void *object,
                                 uint64_t context,
                                 uint32_t rights,
                                 uint8_t obj_type)
{
    rtmux_cap_slot_t *slot = &table->slots[index];

    if (index >= table->scan_end)
        table->scan_end = index + 1;
    slot->generation++;
    slot->group = group;
    slot->object = object;
    slot->context = context;
    slot->rights = rights;
    slot->obj_type = obj_type;
    slot->pin_count = 0;
    slot->state = RTMUX_CAP_LIVE;
    return rtmux_cap_make(slot->generation, index);
}

int rtmux_cap_table_init(rtmux_cap_table_t *table,
                         rtmux_cap_slot_t *slots,
                         size_t nslots)
{
    if (!table || nslots > UINT32_MAX)
        return EINVAL;
    table->slots = slots;
    table->nslots = (uint32_t) nslots;
    table->next_group = 0;
    table->group_wrapped = false;
    atomic_init(&table->lock.next, 0);
    atomic_init(&table->lock.owner, 0);
    table->alloc_count = 0;
    table->delegate_count = 0;
    table->transfer_count = 0;
    table->revoke_count = 0;
    table->revoke_stale_count = 0;
    table->lookup_denied_count = 0;
    table->last_denied = 0;
    table->scan_end = 0;
    if (slots)
        memset(slots, 0, table->nslots * sizeof slots[0]);
    return EOK;
}

/* Where a scan for bound slots stops; the table lock is held. Each slot from
 * there on is as rtmux_cap_table_init() left it. A bound one would outlive its
 * revocation, so the host tests and fault-injection kernels check for it on
 * every scan.
 */
static inline uint32_t cap_scan_end(const rtmux_cap_table_t *table)
{
#ifdef CAP_CHECK
    for (uint32_t i = table->scan_end; i < table->nslots; i++)
        CAP_CHECK(!cap_slot_active(&table->slots[i]));
#endif
    return table->scan_end;
}

/* The group, not the object, is the revocation domain: two allocs of one object
 * get distinct groups, and delegation copies the root's. Bounded scan; at most
 * nslots-1 groups are live.
 */
static bool cap_group_live(rtmux_cap_table_t *table, uint64_t group)
{
    const uint32_t end = cap_scan_end(table);
    uint32_t i;

    for (i = 1; i < end; i++) {
        rtmux_cap_slot_t *slot = &table->slots[i];

        if (slot->group == group && cap_slot_active(slot))
            return true;
    }
    return false;
}

/* Monotonic ids cannot alias a live group until the 64-bit counter wraps; only
 * then is the rescan needed.
 */
static int cap_next_group(rtmux_cap_table_t *table, uint64_t *group)
{
    uint32_t i;

    for (i = 0; i < table->nslots; i++) {
        if (++table->next_group == 0) {
            table->next_group++;
            table->group_wrapped = true;
        }
        if (!table->group_wrapped ||
            !cap_group_live(table, table->next_group)) {
            *group = table->next_group;
            return EOK;
        }
    }
    return ENOSPC;
}

/* Unpinned slots die now; pinned ones go REVOKING (no new lookups, holders keep
 * a valid object) until the final rtmux_cap_unpin(). True when nothing was
 * pinned: the caller now owns the object and must destroy it.
 */
static bool cap_group_retire(rtmux_cap_table_t *table, uint64_t group)
{
    const uint32_t end = cap_scan_end(table);
    uint32_t i;
    bool unpinned = true;

    for (i = 1; i < end; i++) {
        rtmux_cap_slot_t *slot = &table->slots[i];

        if (slot->group != group || !cap_slot_active(slot))
            continue;
        if (slot->pin_count != 0) {
            slot->state = RTMUX_CAP_REVOKING;
            unpinned = false;
        } else {
            cap_slot_kill(slot);
        }
    }
    return unpinned;
}

/* One bit per enum rtmux_cap_obj_type, set by the first alloc attempt for a cap
 * of the type, before the slot is filled and even if the alloc then fails, and
 * never cleared (rtmux_cap_type_minted), so a set bit may name no cap. The
 * release does not order the slot fill after the mark; a reader that must see
 * the mark relies on the minter's hold on the object (an RCU read section or a
 * pin), which the reader waits out before its acquire load.
 */
static _Atomic unsigned cap_types_minted;

bool rtmux_cap_type_minted(uint8_t obj_type)
{
    return obj_type <= RTMUX_CAP_TYPE_THREAD &&
           (atomic_load_explicit(&cap_types_minted, memory_order_acquire) &
            (1u << obj_type)) != 0;
}

static int cap_alloc_new_locked(rtmux_cap_table_t *table,
                                void *object,
                                uint64_t context,
                                uint32_t rights,
                                uint8_t obj_type,
                                rtmux_cap_t *out)
{
    uint32_t i = cap_slot_take(table, 1);
    uint64_t group;
    unsigned bit = 1u << obj_type;

    /* Marked even when the alloc then fails: a stray mark only costs walks. */
    if (!(atomic_load_explicit(&cap_types_minted, memory_order_relaxed) & bit))
        atomic_fetch_or_explicit(&cap_types_minted, bit, memory_order_release);

    if (!i || cap_next_group(table, &group) != EOK) {
        cap_last_denied(table, ENOSPC);
        return ENOSPC;
    }

    *out = cap_slot_fill(table, i, group, object, context, rights, obj_type);
    table->alloc_count++;
    return EOK;
}

int rtmux_cap_alloc(rtmux_cap_table_t *table,
                    void *object,
                    uint32_t rights,
                    rtmux_cap_t *out)
{
    return rtmux_cap_alloc_context(table, object, 0, rights, out);
}

int rtmux_cap_alloc_context(rtmux_cap_table_t *table,
                            void *object,
                            uint64_t context,
                            uint32_t rights,
                            rtmux_cap_t *out)
{
    return rtmux_cap_alloc_typed(table, object, context, rights,
                                 RTMUX_CAP_TYPE_ENDPOINT, out);
}

int rtmux_cap_alloc_typed(rtmux_cap_table_t *table,
                          void *object,
                          uint64_t context,
                          uint32_t rights,
                          uint8_t obj_type,
                          rtmux_cap_t *out)
{
    int ret;

    if (!table || !table->slots || !out || !object || rights == 0)
        return EINVAL;
    if (obj_type > RTMUX_CAP_TYPE_THREAD)
        return EINVAL;

    cap_lock(&table->lock);
    ret = cap_alloc_new_locked(table, object, context, rights, obj_type, out);
    cap_unlock(&table->lock);
    return ret;
}

int rtmux_cap_get_or_alloc_context(rtmux_cap_table_t *table,
                                   void *object,
                                   uint64_t context,
                                   uint32_t rights,
                                   rtmux_cap_t *out)
{
    uint32_t i, end;
    int ret;

    if (!table || !table->slots || !out || !object || rights == 0)
        return EINVAL;

    cap_lock(&table->lock);
    end = cap_scan_end(table);
    for (i = 1; i < end; i++) {
        rtmux_cap_slot_t *slot = &table->slots[i];

        if (slot->state == RTMUX_CAP_LIVE && slot->object == object &&
            slot->context == context && slot->rights == rights &&
            slot->obj_type == RTMUX_CAP_TYPE_ENDPOINT) {
            *out = rtmux_cap_make(slot->generation, i);
            cap_unlock(&table->lock);
            return EOK;
        }
    }
    ret = cap_alloc_new_locked(table, object, context, rights,
                               RTMUX_CAP_TYPE_ENDPOINT, out);
    cap_unlock(&table->lock);
    return ret;
}

/* \separated lets WP carry the pre-state slot facts across cap_lock's write;
 * process_entry holds table and slots as disjoint sibling members.
 */
/*@ requires table == \null || \valid(table);
    requires table == \null || table->slots == \null ||
             \valid(table->slots + (0 .. table->nslots - 1));
    requires table == \null || table->slots == \null ||
             \separated(table, table->slots + (0 .. table->nslots - 1));
    requires object == \null || \valid(object);
    requires context == \null || \valid(context);

    ensures \result == EOK ==> (cap & RTMUX_CAP_SLOT_MASK) != 0;
    ensures \result == EOK ==>
            (cap & RTMUX_CAP_SLOT_MASK) < \at(table->nslots, Pre);
    ensures \result == EOK ==>
            \at(table->slots[cap & RTMUX_CAP_SLOT_MASK].generation, Pre) ==
            (uint32_t) (cap >> RTMUX_CAP_GEN_SHIFT);
    ensures \result == EOK ==>
            \at(table->slots[cap & RTMUX_CAP_SLOT_MASK].state, Pre) ==
            RTMUX_CAP_LIVE;
    ensures \result == EOK ==>
            \at(table->slots[cap & RTMUX_CAP_SLOT_MASK].obj_type, Pre) ==
            obj_type;
    ensures \result == EOK ==>
            (rights &
             (uint32_t) ~\at(table->slots[cap & RTMUX_CAP_SLOT_MASK].rights,
                             Pre)) == 0;
    ensures \result == EOK ==>
            *object == \at(table->slots[cap & RTMUX_CAP_SLOT_MASK].object, Pre);
    ensures \result != EOK && object != \null ==> *object == \old(*object);

    assigns *object \from table->slots[cap & RTMUX_CAP_SLOT_MASK].object;
    assigns *context \from table->slots[cap & RTMUX_CAP_SLOT_MASK].context;
    assigns table->lock, table->last_denied, table->lookup_denied_count,
            table->slots[cap & RTMUX_CAP_SLOT_MASK].pin_count;
 */
static int cap_lookup_pin_typed(rtmux_cap_table_t *table,
                                rtmux_cap_t cap,
                                uint32_t rights,
                                uint8_t obj_type,
                                void **object,
                                uint64_t *context)
{
    uint32_t index = rtmux_cap_slot(cap);
    rtmux_cap_slot_t *slot;
    int error;

    if (!table || !table->slots || !object)
        return ESTALE;
    if (index == 0 || index >= table->nslots || rtmux_cap_generation(cap) == 0)
        return ESTALE;

    slot = &table->slots[index];
    cap_lock(&table->lock);

    /* rights 0 would pass the mask trivially. A cap of another class over the
     * same pointer is not this object.
     */
    if (rights == 0) {
        error = EINVAL;
    } else if (slot->state != RTMUX_CAP_LIVE ||
               slot->generation != rtmux_cap_generation(cap) ||
               slot->obj_type != obj_type || (rights & ~slot->rights) != 0) {
        error = ESTALE;
    } else if (slot->pin_count == UINT32_MAX) {
        /* valid handle, saturated pin count */
        error = EOVERFLOW;
    } else {
        slot->pin_count++;
        *object = slot->object;
        if (context)
            *context = slot->context;
        cap_unlock(&table->lock);
        return EOK;
    }
    table->lookup_denied_count++;
    cap_last_denied(table, error);
    cap_unlock(&table->lock);
    return error;
}

/* Public wrappers repeat the callee's preconditions (a contract binds every
 * call site) with weaker postconditions: success means a live, in-range slot of
 * the requested class.
 */
/*@ requires table == \null || \valid(table);
    requires table == \null || table->slots == \null ||
             \valid(table->slots + (0 .. table->nslots - 1));
    requires table == \null || table->slots == \null ||
             \separated(table, table->slots + (0 .. table->nslots - 1));
    requires object == \null || \valid(object);

    ensures \result == EOK ==>
            (cap & RTMUX_CAP_SLOT_MASK) != 0 &&
            (cap & RTMUX_CAP_SLOT_MASK) < \at(table->nslots, Pre);
    ensures \result == EOK ==>
            \at(table->slots[cap & RTMUX_CAP_SLOT_MASK].state, Pre) ==
            RTMUX_CAP_LIVE;
    ensures \result == EOK ==>
            \at(table->slots[cap & RTMUX_CAP_SLOT_MASK].obj_type, Pre) ==
            RTMUX_CAP_TYPE_ENDPOINT;
    ensures \result != EOK && object != \null ==> *object == \old(*object);

    assigns *object \from table->slots[cap & RTMUX_CAP_SLOT_MASK].object;
    assigns table->lock, table->last_denied, table->lookup_denied_count,
            table->slots[cap & RTMUX_CAP_SLOT_MASK].pin_count;
 */
int rtmux_cap_lookup_pin(rtmux_cap_table_t *table,
                         rtmux_cap_t cap,
                         uint32_t rights,
                         void **object)
{
    return cap_lookup_pin_typed(table, cap, rights, RTMUX_CAP_TYPE_ENDPOINT,
                                object, NULL);
}

/* As for rtmux_cap_lookup_pin. */
/*@ requires table == \null || \valid(table);
    requires table == \null || table->slots == \null ||
             \valid(table->slots + (0 .. table->nslots - 1));
    requires table == \null || table->slots == \null ||
             \separated(table, table->slots + (0 .. table->nslots - 1));
    requires object == \null || \valid(object);
    requires context == \null || \valid(context);
    ensures \result == EOK ==>
            (cap & RTMUX_CAP_SLOT_MASK) != 0 &&
            (cap & RTMUX_CAP_SLOT_MASK) < \at(table->nslots, Pre);
    ensures \result == EOK ==>
            \at(table->slots[cap & RTMUX_CAP_SLOT_MASK].state, Pre) ==
            RTMUX_CAP_LIVE;
    ensures \result == EOK ==>
            \at(table->slots[cap & RTMUX_CAP_SLOT_MASK].obj_type, Pre) ==
            RTMUX_CAP_TYPE_ENDPOINT;
    ensures \result != EOK && object != \null ==> *object == \old(*object);

    assigns *object \from table->slots[cap & RTMUX_CAP_SLOT_MASK].object;
    assigns *context \from table->slots[cap & RTMUX_CAP_SLOT_MASK].context;
    assigns table->lock, table->last_denied, table->lookup_denied_count,
            table->slots[cap & RTMUX_CAP_SLOT_MASK].pin_count;
 */
int rtmux_cap_lookup_pin_context(rtmux_cap_table_t *table,
                                 rtmux_cap_t cap,
                                 uint32_t rights,
                                 void **object,
                                 uint64_t *context)
{
    return cap_lookup_pin_typed(table, cap, rights, RTMUX_CAP_TYPE_ENDPOINT,
                                object, context);
}

/* An out-of-range class is rejected before any table access. */
/*@ requires table == \null || \valid(table);
    requires table == \null || table->slots == \null ||
             \valid(table->slots + (0 .. table->nslots - 1));
    requires table == \null || table->slots == \null ||
             \separated(table, table->slots + (0 .. table->nslots - 1));
    requires object == \null || \valid(object);
    requires context == \null || \valid(context);

    ensures \old(obj_type) > RTMUX_CAP_TYPE_THREAD ==> \result == EINVAL;
    ensures \result == EOK ==>
            (cap & RTMUX_CAP_SLOT_MASK) != 0 &&
            (cap & RTMUX_CAP_SLOT_MASK) < \at(table->nslots, Pre);
    ensures \result == EOK ==>
            \at(table->slots[cap & RTMUX_CAP_SLOT_MASK].state, Pre) ==
            RTMUX_CAP_LIVE;
    ensures \result == EOK ==>
            \at(table->slots[cap & RTMUX_CAP_SLOT_MASK].obj_type, Pre) ==
            \old(obj_type);
    ensures \result != EOK && object != \null ==> *object == \old(*object);

    assigns *object \from table->slots[cap & RTMUX_CAP_SLOT_MASK].object;
    assigns *context \from table->slots[cap & RTMUX_CAP_SLOT_MASK].context;
    assigns table->lock, table->last_denied, table->lookup_denied_count,
            table->slots[cap & RTMUX_CAP_SLOT_MASK].pin_count;
 */
int rtmux_cap_lookup_pin_typed(rtmux_cap_table_t *table,
                               rtmux_cap_t cap,
                               uint32_t rights,
                               uint8_t obj_type,
                               void **object,
                               uint64_t *context)
{
    if (obj_type > RTMUX_CAP_TYPE_THREAD)
        return EINVAL;
    return cap_lookup_pin_typed(table, cap, rights, obj_type, object, context);
}

void *rtmux_cap_unpin(rtmux_cap_table_t *table, rtmux_cap_t cap)
{
    uint32_t index = rtmux_cap_slot(cap);
    rtmux_cap_slot_t *slot;
    void *dead = NULL;

    if (!table || !table->slots || index == 0 || index >= table->nslots)
        return NULL;

    slot = &table->slots[index];
    cap_lock(&table->lock);
    if (slot->generation == rtmux_cap_generation(cap) && slot->pin_count > 0) {
        void *object = slot->object;
        uint64_t group = slot->group;

        /* Only the last pin finishes a revocation; before it the rest of the
         * group is already DEAD or REVOKING.
         */
        if (--slot->pin_count == 0 && object &&
            slot->state == RTMUX_CAP_REVOKING && cap_group_retire(table, group))
            dead = object;
    }
    cap_unlock(&table->lock);
    return dead;
}

/* Lock table and return the live slot cap names, or NULL for a stale cap
 * (counted, with the table unlocked again).
 */
static rtmux_cap_slot_t *cap_revoke_lock(rtmux_cap_table_t *table,
                                         rtmux_cap_t cap)
{
    uint32_t index = rtmux_cap_slot(cap);
    rtmux_cap_slot_t *slot;

    if (!table || !table->slots || index == 0 || index >= table->nslots ||
        rtmux_cap_generation(cap) == 0)
        return NULL;

    slot = &table->slots[index];
    cap_lock(&table->lock);
    if (slot->state == RTMUX_CAP_LIVE &&
        slot->generation == rtmux_cap_generation(cap))
        return slot;
    table->revoke_stale_count++;
    cap_last_denied(table, ESTALE);
    cap_unlock(&table->lock);
    return NULL;
}

int rtmux_cap_revoke(rtmux_cap_table_t *table, rtmux_cap_t cap, void **dead)
{
    rtmux_cap_slot_t *slot;
    void *object;

    /* The object is handed back for destruction exactly once: here if unpinned,
     * else from the final rtmux_cap_unpin().
     */
    if (dead)
        *dead = NULL;
    slot = cap_revoke_lock(table, cap);
    if (!slot)
        return ESTALE;

    object = slot->object;
    if (cap_group_retire(table, slot->group) && dead)
        *dead = object;
    table->revoke_count++;
    cap_unlock(&table->lock);
    return EOK;
}

int rtmux_cap_abort(rtmux_cap_table_t *table, rtmux_cap_t cap)
{
    rtmux_cap_slot_t *slot = cap_revoke_lock(table, cap);

    if (!slot)
        return ESTALE;

    if (slot->pin_count != 0) {
        cap_last_denied(table, EBUSY);
        cap_unlock(&table->lock);
        return EBUSY;
    }
    cap_slot_kill(slot);
    table->revoke_count++;
    cap_unlock(&table->lock);
    return EOK;
}

int rtmux_cap_delegate(rtmux_cap_table_t *table,
                       rtmux_cap_t cap,
                       uint32_t rights,
                       rtmux_cap_t *out)
{
    uint32_t index = rtmux_cap_slot(cap);
    rtmux_cap_slot_t *slot;
    uint32_t i;

    if (!table || !table->slots || !out || rights == 0)
        return EINVAL;
    if (index == 0 || index >= table->nslots || rtmux_cap_generation(cap) == 0)
        return ESTALE;

    cap_lock(&table->lock);
    slot = &table->slots[index];
    if (slot->state != RTMUX_CAP_LIVE ||
        slot->generation != rtmux_cap_generation(cap) ||
        (rights & ~slot->rights) != 0) {
        cap_last_denied(table, ESTALE);
        cap_unlock(&table->lock);
        return ESTALE;
    }

    i = cap_slot_take(table, 1);
    if (!i) {
        cap_last_denied(table, ENOSPC);
        cap_unlock(&table->lock);
        return ENOSPC;
    }

    /* joins the root's revocation group */
    *out = cap_slot_fill(table, i, slot->group, slot->object, slot->context,
                         rights, slot->obj_type);
    table->delegate_count++;
    cap_unlock(&table->lock);
    return EOK;
}

int rtmux_cap_transfer(rtmux_cap_table_t *table,
                       const rtmux_cap_transfer_t *xfers,
                       rtmux_cap_t *out,
                       size_t nxfers)
{
    return rtmux_cap_transfer_to(table, table, xfers, out, nxfers);
}

int rtmux_cap_transfer_to(rtmux_cap_table_t *src_table,
                          rtmux_cap_table_t *dst_table,
                          const rtmux_cap_transfer_t *xfers,
                          rtmux_cap_t *out,
                          size_t nxfers)
{
    return rtmux_cap_transfer_to_ctx(src_table, dst_table, xfers, out, nxfers,
                                     NULL, NULL);
}

int rtmux_cap_transfer_to_ctx(rtmux_cap_table_t *src_table,
                              rtmux_cap_table_t *dst_table,
                              const rtmux_cap_transfer_t *xfers,
                              rtmux_cap_t *out,
                              size_t nxfers,
                              const void **objects,
                              uint64_t *contexts)
{
    uint64_t groups[RTMUX_CAP_TRANSFER_MAX];
    uint32_t dst_index[RTMUX_CAP_TRANSFER_MAX];
    size_t i;
    uint32_t j;
    uint32_t next_free;
    uint64_t saved_next_group;
    bool saved_group_wrapped;

    if (nxfers == 0)
        return EOK;
    if (!src_table || !src_table->slots || !dst_table || !dst_table->slots ||
        !xfers || !out)
        return EINVAL;
    if (nxfers > RTMUX_CAP_TRANSFER_MAX)
        return E2BIG;

    cap_lock_pair(src_table, dst_table);
    saved_next_group = dst_table->next_group;
    saved_group_wrapped = dst_table->group_wrapped;
    for (i = 0; i < nxfers; i++) {
        uint32_t index = rtmux_cap_slot(xfers[i].cap);
        rtmux_cap_slot_t *slot;

        if (xfers[i].flags != 0 || xfers[i].rights == 0) {
            cap_last_denied(src_table, EINVAL);
            cap_unlock_pair(src_table, dst_table);
            return EINVAL;
        }
        if (index == 0 || index >= src_table->nslots ||
            rtmux_cap_generation(xfers[i].cap) == 0) {
            cap_last_denied(src_table, ESTALE);
            cap_unlock_pair(src_table, dst_table);
            return ESTALE;
        }
        slot = &src_table->slots[index];
        if (slot->state != RTMUX_CAP_LIVE ||
            slot->generation != rtmux_cap_generation(xfers[i].cap) ||
            (xfers[i].rights & ~slot->rights) != 0 ||
            cap_object_swept(slot->object)) {
            cap_last_denied(src_table, ESTALE);
            cap_unlock_pair(src_table, dst_table);
            return ESTALE;
        }
    }

    /* Reserve every slot and group before mutating anything, so the commit loop
     * cannot fail and a rejection leaves dst and out[] untouched. One forward
     * walk serves all transfers: nothing frees slots under both locks.
     * Same-table transfer shares the root's group; cross-table must mint one,
     * since group ids are per-table and a copied id would alias a dst group.
     */
    next_free = 1;
    for (i = 0; i < nxfers; i++) {
        dst_index[i] = cap_slot_find(dst_table, next_free);
        if (!dst_index[i])
            goto nospc;
        next_free = dst_index[i] + 1;

        if (dst_table == src_table)
            groups[i] = src_table->slots[rtmux_cap_slot(xfers[i].cap)].group;
        else if (cap_next_group(dst_table, &groups[i]) != EOK)
            goto nospc;
    }

    /* Now retire the saturated slots the read-only scan passed */
    for (j = 1; j < next_free; j++) {
        rtmux_cap_slot_t *slot = &dst_table->slots[j];

        if (!slot->retired &&
            (slot->state == RTMUX_CAP_FREE || slot->state == RTMUX_CAP_DEAD) &&
            slot->generation == RTMUX_CAP_GEN_MAX)
            slot->retired = true;
    }
    for (i = 0; i < nxfers; i++) {
        rtmux_cap_slot_t *src = &src_table->slots[rtmux_cap_slot(xfers[i].cap)];

        out[i] = cap_slot_fill(dst_table, dst_index[i], groups[i], src->object,
                               src->context, xfers[i].rights, src->obj_type);
        if (objects)
            objects[i] = src->object;
        if (contexts)
            contexts[i] = src->context;
    }
    src_table->transfer_count += nxfers;
    if (dst_table != src_table)
        dst_table->transfer_count += nxfers;
    cap_unlock_pair(src_table, dst_table);
    return EOK;

nospc:
    cap_last_denied(dst_table, ENOSPC);
    dst_table->next_group = saved_next_group;
    dst_table->group_wrapped = saved_group_wrapped;
    cap_unlock_pair(src_table, dst_table);
    return ENOSPC;
}

static bool cap_has_object_scan(rtmux_cap_table_t *table,
                                const void *object,
                                uint32_t rights,
                                bool typed,
                                uint8_t obj_type)
{
    uint32_t i, end;
    bool found = false;

    if (!table || !table->slots || !object || rights == 0)
        return false;

    cap_lock(&table->lock);
    end = cap_scan_end(table);
    for (i = 1; i < end; i++) {
        rtmux_cap_slot_t *slot = &table->slots[i];

        if (slot->state == RTMUX_CAP_LIVE && slot->object == object &&
            (!typed || slot->obj_type == obj_type) &&
            (rights & ~slot->rights) == 0) {
            found = true;
            break;
        }
    }
    cap_unlock(&table->lock);
    return found;
}

bool rtmux_cap_has_object(rtmux_cap_table_t *table,
                          const void *object,
                          uint32_t rights)
{
    return cap_has_object_scan(table, object, rights, false, 0);
}

bool rtmux_cap_has_object_typed(rtmux_cap_table_t *table,
                                const void *object,
                                uint32_t rights,
                                uint8_t obj_type)
{
    return cap_has_object_scan(table, object, rights, true, obj_type);
}

int rtmux_cap_revoke_object(rtmux_cap_table_t *table, const void *object)
{
    return rtmux_cap_revoke_object_context(table, object, UINT64_MAX);
}

int rtmux_cap_revoke_object_context(rtmux_cap_table_t *table,
                                    const void *object,
                                    uint64_t context)
{
    uint32_t i, end;
    uint32_t revoked = 0;

    if (!table || !table->slots || !object)
        return EINVAL;

    cap_lock(&table->lock);
    end = cap_scan_end(table);
    for (i = 1; i < end; i++) {
        rtmux_cap_slot_t *slot = &table->slots[i];

        if (slot->object == object && slot->state == RTMUX_CAP_LIVE &&
            (context == UINT64_MAX || slot->context == context)) {
            /* no handback: the caller named, so owns, the object */
            (void) cap_group_retire(table, slot->group);
            revoked++;
        }
    }
    table->revoke_count += revoked;
    cap_unlock(&table->lock);
    return EOK;
}

int rtmux_cap_stats(rtmux_cap_table_t *table, rtmux_cap_stats_t *out)
{
    uint32_t i;

    if (!table || !table->slots || !out)
        return EINVAL;

    cap_lock(&table->lock);
    out->alloc_count = table->alloc_count;
    out->delegate_count = table->delegate_count;
    out->transfer_count = table->transfer_count;
    out->revoke_count = table->revoke_count;
    out->revoke_stale_count = table->revoke_stale_count;
    out->lookup_denied_count = table->lookup_denied_count;
    out->last_denied = table->last_denied;
    out->retired_slots = 0;
    for (i = 1; i < table->nslots; i++) {
        if (table->slots[i].retired)
            out->retired_slots++;
    }
    cap_unlock(&table->lock);
    return EOK;
}
