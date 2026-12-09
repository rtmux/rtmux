/* SPDX-License-Identifier: Apache-2.0 */
/*
 * The gated global channel holder record (kernel/ipc/channel-gate.c) over
 * stubbed kernel interfaces: a fake process table answers the pid lookups, a
 * fake global_channel_vector the transfer's slot lookup, and the cap revokes
 * are recorded instead of performed.
 */
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/types.h>

#include <channel-gate.h>

#define CHANNEL_GATE_HOST_TEST
#define VECTOR_MAX (0xffff - 1) /* kernel/include/core/macros.h */
#define RTMUX_FLG_CHF_GLOBAL 0x1U
#define _TEARDOWN_SPAN_GATE_REVOKE 0 /* internal/include/sys/rtmux-core.h */
#define NPROC 32

typedef uint64_t rtmux_cap_t;
typedef int kspinlock_t;
typedef int rcu_t;
typedef struct {
    int id;
} rtmux_cap_table_t;

typedef struct process {
    pid_t pid;
    rtmux_cap_table_t endpoint_caps;
} process_t;

typedef struct channel {
    unsigned flags;
} channel_t;

typedef struct global_channel {
    channel_t ch;
    rtmux_cap_t required_cap;
    pid_t gate_holders[GLOBAL_CHANNEL_GATE_HOLDERS];
    uint8_t gate_nholders;
    bool gate_overflow;
    bool gate_open;
} global_channel_t;

typedef struct {
    unsigned nentries;
    void *slot[NPROC];
} vector_t;

static kspinlock_t channel_gate_slock, global_channel_slock;
static rcu_t process_rcu;
static int rcu_depth;
static vector_t process_vector = {.nentries = NPROC};
static vector_t global_channel_vector = {.nentries = NPROC};
static process_t procs[NPROC];

/* Every revoke, by table and object; a context revoke also by context. */
static struct {
    int table;
    const void *object;
    uint64_t context;
    bool by_context;
} revokes[2 * NPROC];
static unsigned nrevokes;

static void kspinlock_lock(kspinlock_t *l)
{
    assert(!*l);
    *l = 1;
}

static void kspinlock_unlock(kspinlock_t *l)
{
    assert(*l);
    *l = 0;
}

static void rcu_read_lock(rcu_t *r)
{
    (void) r;
    rcu_depth++;
}

static void rcu_read_unlock(rcu_t *r)
{
    (void) r;
    assert(rcu_depth > 0);
    rcu_depth--;
}

static void *vector_lookup(vector_t *v, unsigned id)
{
    if (v == &global_channel_vector)
        assert(global_channel_slock);
    return id < v->nentries ? v->slot[id] : NULL;
}

/* Opens a read section either way; the caller closes it. */
static process_t *lookup_pid_rcu(pid_t pid)
{
    rcu_depth++;
    for (unsigned i = 1; i < NPROC; i++) {
        if (process_vector.slot[i] && procs[i].pid == pid)
            return &procs[i];
    }
    return NULL;
}

static int rtmux_cap_revoke_object(rtmux_cap_table_t *t, const void *object)
{
    assert(!channel_gate_slock && nrevokes < 2 * NPROC);
    revokes[nrevokes].table = t->id;
    revokes[nrevokes].object = object;
    revokes[nrevokes].by_context = false;
    nrevokes++;
    return 0;
}

static int rtmux_cap_revoke_object_context(rtmux_cap_table_t *t,
                                           const void *object,
                                           uint64_t context)
{
    assert(!channel_gate_slock && nrevokes < 2 * NPROC);
    revokes[nrevokes].table = t->id;
    revokes[nrevokes].object = object;
    revokes[nrevokes].context = context;
    revokes[nrevokes].by_context = true;
    nrevokes++;
    return 0;
}

static uint64_t teardown_span_begin(void)
{
    return 0;
}

static void teardown_span_end(unsigned phase, uint64_t t0)
{
    (void) phase;
    (void) t0;
}

#include "../../kernel/ipc/channel-gate.c"

/* Process slot i lives with pid 100 + i, or exits. */
static void proc_live(unsigned i)
{
    procs[i].pid = (pid_t) (100 + i);
    procs[i].endpoint_caps.id = (int) i;
    process_vector.slot[i] = &procs[i];
}

static void proc_exit(unsigned i)
{
    process_vector.slot[i] = NULL;
}

static global_channel_t chan;

/* A gated global channel at global_channel_vector slot chid, created by the
 * process in slot creator.
 */
static uint64_t gate_create(unsigned chid, unsigned creator)
{
    memset(&chan, 0, sizeof chan);
    chan.ch.flags = RTMUX_FLG_CHF_GLOBAL;
    chan.required_cap = 1;
    global_channel_vector.slot[chid] = &chan;
    global_channel_gate_open(&chan, &procs[creator]);
    return RTMUX_CAP_CONTEXT_CHANNEL_GATE | chid;
}

static void transfer(unsigned to, uint64_t ctx)
{
    assert(rtmux_cap_context_is_channel_gate(ctx));
    global_channel_gate_transferred(&procs[to], &chan, ctx);
}

static bool revoked_in(int table)
{
    for (unsigned i = 0; i < nrevokes; i++) {
        if (revokes[i].table == table && revokes[i].object == &chan)
            return true;
    }
    return false;
}

static void reset(void)
{
    memset(revokes, 0, sizeof revokes);
    nrevokes = 0;
    memset(process_vector.slot, 0, sizeof process_vector.slot);
    memset(global_channel_vector.slot, 0, sizeof global_channel_vector.slot);
    for (unsigned i = 1; i < NPROC; i++)
        proc_live(i);
}

static void destroy(unsigned chid)
{
    global_channel_vector.slot[chid] = NULL;
    global_channel_revoke_gates(&chan.ch);
    assert(!channel_gate_slock && !global_channel_slock && rcu_depth == 0);
}

/* Holders are recorded once each, and destroy revokes only in them. */
static void test_add_and_dedup(void)
{
    uint64_t ctx;

    reset();
    ctx = gate_create(3, 1);
    assert(chan.gate_open && chan.gate_nholders == 1);
    transfer(2, ctx);
    transfer(2, ctx);
    transfer(1, ctx);
    transfer(5, ctx);
    assert(chan.gate_nholders == 3 && !chan.gate_overflow);
    assert(chan.gate_holders[0] == 101 && chan.gate_holders[1] == 102 &&
           chan.gate_holders[2] == 105);
    assert(nrevokes == 0);
    destroy(3);
    assert(!chan.gate_open);
    assert(nrevokes == 3 && revoked_in(1) && revoked_in(2) && revoked_in(5));
    assert(!revoked_in(4));
}

/* A full record drops exited holders before it records another, so holders that
 * came and went do not overflow it, and an exited holder is not revoked.
 */
static void test_compaction(void)
{
    uint64_t ctx, before = channel_gate_overflows;

    reset();
    ctx = gate_create(4, 1);
    for (unsigned i = 2; i <= GLOBAL_CHANNEL_GATE_HOLDERS; i++)
        transfer(i, ctx);
    assert(chan.gate_nholders == GLOBAL_CHANNEL_GATE_HOLDERS);
    for (unsigned i = 2; i <= 7; i++)
        proc_exit(i);
    transfer(20, ctx);
    transfer(21, ctx);
    assert(!chan.gate_overflow && channel_gate_overflows == before);
    assert(chan.gate_nholders == 4);
    assert(chan.gate_holders[0] == 101 && chan.gate_holders[1] == 108 &&
           chan.gate_holders[2] == 120 && chan.gate_holders[3] == 121);
    destroy(4);
    assert(nrevokes == 4 && revoked_in(1) && revoked_in(8) && revoked_in(20) &&
           revoked_in(21));
}

/* More distinct live holders than fit overflow the record, count it once, and
 * destroy then revokes in every table, the unrecorded holders included. The
 * overflow stays set after holders exit: an unrecorded one may still be live.
 */
static void test_overflow(void)
{
    uint64_t ctx, before = channel_gate_overflows;

    reset();
    ctx = gate_create(5, 1);
    for (unsigned i = 2; i <= GLOBAL_CHANNEL_GATE_HOLDERS + 2; i++)
        transfer(i, ctx);
    assert(chan.gate_overflow && channel_gate_overflows == before + 1);
    transfer(25, ctx);
    for (unsigned i = 2; i <= 7; i++)
        proc_exit(i);
    transfer(26, ctx);
    assert(chan.gate_overflow && channel_gate_overflows == before + 1);
    destroy(5);
    assert(nrevokes == NPROC - 1 - 6);
    assert(revoked_in(1) && revoked_in(9) && revoked_in(10) && revoked_in(25) &&
           revoked_in(26));
}

/* A transfer that lands after destroy's snapshot, or once the slot is empty or
 * holds another channel, revokes its own copy by object and context.
 */
static void test_transfer_after_destroy(void)
{
    static global_channel_t other;
    uint64_t ctx;

    reset();
    ctx = gate_create(6, 1);
    transfer(2, ctx);

    /* Snapshot taken, slot still published (destroy unpublishes first in the
     * kernel; this is the closed record alone).
     */
    global_channel_revoke_gates(&chan.ch);
    assert(nrevokes == 2);
    transfer(3, ctx);
    assert(nrevokes == 3 && revokes[2].by_context && revokes[2].table == 3 &&
           revokes[2].object == &chan && revokes[2].context == ctx);
    assert(chan.gate_nholders == 2);

    /* Slot empty. */
    global_channel_vector.slot[6] = NULL;
    transfer(4, ctx);
    assert(nrevokes == 4 && revokes[3].by_context && revokes[3].table == 4);

    /* Slot reused by another channel: the stale cap's object does not match. */
    global_channel_vector.slot[6] = &other;
    other.gate_open = true;
    transfer(5, ctx);
    assert(nrevokes == 5 && revokes[4].by_context && revokes[4].table == 5);
    assert(other.gate_nholders == 0);
    assert(!channel_gate_slock && !global_channel_slock && rcu_depth == 0);
}

/* Only a gating cap's context has the gate shape; a coid context, even one
 * sign-extended from a negative 32-bit value, never does.
 */
static void test_context_shape(void)
{
    assert(rtmux_cap_context_is_channel_gate(RTMUX_CAP_CONTEXT_CHANNEL_GATE));
    assert(rtmux_cap_context_is_channel_gate(RTMUX_CAP_CONTEXT_CHANNEL_GATE |
                                             VECTOR_MAX));
    assert(!rtmux_cap_context_is_channel_gate(0));
    assert(!rtmux_cap_context_is_channel_gate(0x7fffffffULL));
    assert(!rtmux_cap_context_is_channel_gate((uint64_t) (int64_t) -1));
    assert(!rtmux_cap_context_is_channel_gate(
        (uint64_t) (int64_t) (int32_t) 0x80000000U));
    assert(!rtmux_cap_context_is_channel_gate(RTMUX_CAP_CONTEXT_CHANNEL_GATE |
                                              0x10000ULL));
}

/* Public and non-global channels have no record to revoke from. */
static void test_public_noop(void)
{
    reset();
    memset(&chan, 0, sizeof chan);
    chan.ch.flags = RTMUX_FLG_CHF_GLOBAL;
    global_channel_revoke_gates(&chan.ch);
    chan.ch.flags = 0;
    chan.required_cap = 1;
    global_channel_revoke_gates(&chan.ch);
    assert(nrevokes == 0);
}

int main(void)
{
    test_add_and_dedup();
    test_compaction();
    test_overflow();
    test_transfer_after_destroy();
    test_context_shape();
    test_public_noop();
    puts("channel-gate: PASS");
    return 0;
}
