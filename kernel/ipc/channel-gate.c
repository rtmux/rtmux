/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * The holder record of a capability-gated global channel.
 *
 * A gated channel's caps live in the endpoint tables of every process granted
 * connect authority (the creator plus every delegated client). Caps match on
 * the object pointer, so a stale cap over the freed channel could authorize a
 * connect to whatever object later reuses the soul; destroy must revoke every
 * copy before the soul is recycled. The record names the tables to revoke in,
 * so destroy does not walk every process (docs/rt-budgets.md "Teardown span
 * against the process table").
 *
 * Built into the kernel and, with CHANNEL_GATE_HOST_TEST, into the host test
 * tests/host/test-channel-gate.c, which supplies the kernel interfaces used
 * here.
 */

#ifndef CHANNEL_GATE_HOST_TEST
#include <core/globals.h>
#endif

/* The chid field of a gating cap's context must hold every
 * global_channel_vector index, or a transfer would find the wrong slot.
 */
_Static_assert(VECTOR_MAX <= RTMUX_CAP_CONTEXT_CHANNEL_GATE_CHID,
               "gating-cap context too narrow for a global chid");

/* Records that overflowed: their channel's destroy walks every process table.
 * Monotonic, /sys/kstats channel.gate_overflows.
 */
uint64_t channel_gate_overflows;

/* Record pid as a holder of gcp's gating cap. Caller holds channel_gate_slock.
 * A full record first drops the pids of processes that have exited; one still
 * full of live holders sets gate_overflow, after which nothing is recorded and
 * destroy revokes in every table. The overflow is never cleared, even if
 * holders exit later: once set, a holder may have gone unrecorded, so the
 * record no longer names every table. The pid lookups are lock-free RCU reads,
 * at most GLOBAL_CHANNEL_GATE_HOLDERS of them, and only when the record is
 * full.
 */
static void gate_holder_add_locked(global_channel_t *gcp, pid_t pid)
{
    unsigned i, n = gcp->gate_nholders;

    if (gcp->gate_overflow)
        return;
    for (i = 0; i < n; i++) {
        if (gcp->gate_holders[i] == pid)
            return;
    }
    if (n == GLOBAL_CHANNEL_GATE_HOLDERS) {
        unsigned live = 0;

        for (i = 0; i < n; i++) {
            bool alive = lookup_pid_rcu(gcp->gate_holders[i]) != NULL;

            rcu_read_unlock(&process_rcu);
            if (alive)
                gcp->gate_holders[live++] = gcp->gate_holders[i];
        }
        n = live;
        if (n == GLOBAL_CHANNEL_GATE_HOLDERS) {
            gcp->gate_overflow = true;
            __atomic_fetch_add(&channel_gate_overflows, 1, __ATOMIC_RELAXED);
            return;
        }
    }
    gcp->gate_holders[n] = pid;
    gcp->gate_nholders = (uint8_t) (n + 1);
}

/* Open a gated global channel's holder record at create, with its creator as
 * the first holder. Runs before the gating cap reaches the creator, so no
 * transfer of it can precede this.
 */
void global_channel_gate_open(global_channel_t *gcp, process_t *creator)
{
    kspinlock_lock(&channel_gate_slock);
    gcp->gate_nholders = 0;
    gcp->gate_overflow = false;
    gate_holder_add_locked(gcp, creator->pid);
    gcp->gate_open = true;
    kspinlock_unlock(&channel_gate_slock);
}

/* A cap transfer just installed a cap over object, with context, in prp's
 * table, and the context is a gating cap's (rtmux_cap_context_is_channel_gate):
 * record prp as a holder of its channel. The context names the channel's
 * global_channel_vector slot, and the object is only dereferenced once that
 * slot is seen holding it. The lookup takes global_channel_slock because a
 * vector_add that grows the vector frees the old array at once
 * (kernel/object/vector.c), so no lookup of global_channel_vector is lock-free;
 * the lock is held for that one load. When the channel is gone from the vector,
 * or its destroy has already taken the holder snapshot, revoke the new copy
 * here instead: either way no live cap outlives the channel. The transfer still
 * succeeds and the receiver gets a dead handle, as if the destroy had run just
 * after the delivery. Called from the transferring kernel call before it
 * returns, so the destroy's RCU drain keeps the channel soul from being freed
 * and reused until this has run.
 */
void global_channel_gate_transferred(process_t *prp,
                                     const void *object,
                                     uint64_t context)
{
    global_channel_t *gcp;
    unsigned chid = (unsigned) (context & RTMUX_CAP_CONTEXT_CHANNEL_GATE_CHID);

    kspinlock_lock(&global_channel_slock);
    gcp = vector_lookup(&global_channel_vector, chid);
    kspinlock_unlock(&global_channel_slock);
    if ((const void *) gcp == object) {
        kspinlock_lock(&channel_gate_slock);
        if (gcp->gate_open) {
            gate_holder_add_locked(gcp, prp->pid);
            kspinlock_unlock(&channel_gate_slock);
            return;
        }
        kspinlock_unlock(&channel_gate_slock);
    }
    (void) rtmux_cap_revoke_object_context(&prp->endpoint_caps, object,
                                           context);
}

/* Revoke the gating caps of a global channel about to be freed, in the tables
 * of the recorded holders: clearing gate_open under channel_gate_slock closes
 * the record, and a transfer that lands after that revokes its own copy
 * (global_channel_gate_transferred). Only an overflowed record walks every
 * process. Traversal: process_rcu read side, cap_lock is a leaf taken per
 * process, so no lock-rank concern. No-op for public or non-global channels.
 */
void global_channel_revoke_gates(channel_t *chp)
{
    global_channel_t *gcp = (global_channel_t *) chp;
    pid_t holders[GLOBAL_CHANNEL_GATE_HOLDERS];
    unsigned i, n;
    bool overflow;
    uint64_t t0;

    if (!(chp->flags & RTMUX_FLG_CHF_GLOBAL) || gcp->required_cap == 0)
        return;

    t0 = teardown_span_begin();
    kspinlock_lock(&channel_gate_slock);
    gcp->gate_open = false;
    n = gcp->gate_nholders;
    overflow = gcp->gate_overflow;
    for (i = 0; i < n; i++)
        holders[i] = gcp->gate_holders[i];
    kspinlock_unlock(&channel_gate_slock);

    if (overflow) {
        rcu_read_lock(&process_rcu);
        for (i = 1; i < process_vector.nentries; ++i) {
            process_t *prp = vector_lookup(&process_vector, i);
            if (prp)
                (void) rtmux_cap_revoke_object(&prp->endpoint_caps, chp);
        }
        rcu_read_unlock(&process_rcu);
    } else {
        for (i = 0; i < n; i++) {
            process_t *prp = lookup_pid_rcu(holders[i]);

            if (prp)
                (void) rtmux_cap_revoke_object(&prp->endpoint_caps, chp);
            rcu_read_unlock(&process_rcu);
        }
    }
    teardown_span_end(_TEARDOWN_SPAN_GATE_REVOKE, t0);
}
