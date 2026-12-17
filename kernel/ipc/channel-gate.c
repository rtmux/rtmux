/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * The holder record of a capability-gated global channel.
 *
 * Caps match on the object pointer, so destroy must revoke every copy of a
 * gating cap before the soul is recycled. The record names the holders' tables
 * so destroy need not walk every process (docs/rt-budgets.md "Teardown span
 * against the process table"). Also built by tests/host/test-channel-gate.c
 * (CHANNEL_GATE_HOST_TEST).
 */

#ifndef CHANNEL_GATE_HOST_TEST
#include <core/globals.h>
#endif

/* The chid field of a gating cap's context must hold every
 * global_channel_vector index, or a transfer would find the wrong slot.
 */
_Static_assert(VECTOR_MAX <= RTMUX_CAP_CONTEXT_CHANNEL_GATE_CHID,
               "gating-cap context too narrow for a global chid");

/* Overflowed records (/sys/kstats channel.gate_overflows). */
uint64_t channel_gate_overflows;

/* Caller holds channel_gate_slock. A full record first drops exited pids; one
 * still full sets gate_overflow, and destroy then revokes in every table. The
 * overflow is never cleared: once set, a holder may have gone unrecorded.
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

/* Runs before the gating cap reaches the creator: no transfer precedes it. */
void global_channel_gate_open(global_channel_t *gcp, process_t *creator)
{
    kspinlock_lock(&channel_gate_slock);
    gcp->gate_nholders = 0;
    gcp->gate_overflow = false;
    gate_holder_add_locked(gcp, creator->pid);
    gcp->gate_open = true;
    kspinlock_unlock(&channel_gate_slock);
}

/* A transfer installed a gating cap in prp's table: record prp as a holder. The
 * object is dereferenced only once its context's global_channel_vector slot is
 * seen holding it. The load takes global_channel_slock because a growing
 * vector_add frees the old array at once. If the channel is gone or its destroy
 * already took the snapshot, revoke the new copy instead (the receiver gets a
 * dead handle). Runs before the transferring kcall returns, so destroy's RCU
 * drain keeps the soul from reuse until then.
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

/* Clearing gate_open closes the record; a later transfer revokes its own copy.
 * cap_lock is a leaf taken per process under process_rcu, so no rank concern.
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
