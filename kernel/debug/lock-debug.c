/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * Lock-rank checker (CONFIG_LOCK_DEBUG). A per-CPU held stack records each
 * (class, instance) held. On acquire:
 *   - lower class than one held: rank inversion (reject);
 *   - same class, same instance: recursive acquire, deadlocks the AMOSWAP
 *     primitive (reject);
 *   - same class, other instance: legal for per-object locks, except TURNSTILE
 *     pairs, which must be authorized by sync_lock_two().
 * Release needs a matching entry; out-of-LIFO release is allowed. Violations
 * crash. If nesting ever exceeds LOCK_HELD_MAX, raise it rather than spill.
 */

#include <core/globals.h>

#ifdef CONFIG_LOCK_DEBUG

#define LOCK_HELD_MAX 8

struct lock_held_entry {
    void *inst; /* lock pointer — distinguishes per-object instances */
    uint8_t class_id;
};

struct lock_held {
    struct lock_held_entry slots[LOCK_HELD_MAX];
    uint8_t depth;
};

DEFINE_PER_CPU(struct lock_held, lock_held);
DEFINE_PER_CPU(uint8_t, lock_turnstile_pair_ok);

static const char *class_name(uint8_t class_id)
{
#define C(n) [LOCK_CLASS_##n] = #n
    static const char *const names[LOCK_CLASS_NR] = {
        C(UNCLASSIFIED), C(STOP),       C(TURNSTILE), C(TURNSTILE_OWNER),
        C(SCHED),        C(TIMER),      C(INTREVENT), C(PROCVEC),
        C(CHANNEL),      C(CONNECT),    C(SYNC),      C(PROCESS),
        C(THREAD),       C(SOUL),       C(MEMPART),   C(PA),
        C(CHAN_GATE),    C(PRIO_DEFER), C(MSG_COPY),  C(SS_REPL),
        C(DEBUG),
    };
#undef C

    return class_id < LOCK_CLASS_NR && names[class_id] ? names[class_id] : "?";
}

void lock_debug_record_acquire(uint8_t class_id, void *inst)
{
    struct lock_held *h = this_cpu_ptr(lock_held);
    uint8_t *turnstile_pair_ok = this_cpu_ptr(lock_turnstile_pair_ok);
    uint8_t i;

    if (h->depth >= LOCK_HELD_MAX) {
        kprintf(
            "lock_debug: per-CPU held-stack overflow on cpu %u "
            "(>%d locks held); raise LOCK_HELD_MAX\n",
            get_cpunum(), LOCK_HELD_MAX);
        crash();
    }

    for (i = 0; i < h->depth; i++) {
        if (class_id < h->slots[i].class_id) {
            kprintf(
                "lock_debug: rank inversion on cpu %u: "
                "trying to acquire %s/%p (rank %u) while holding %s/%p (rank "
                "%u)\n",
                get_cpunum(), class_name(class_id), inst, (unsigned) class_id,
                class_name(h->slots[i].class_id), h->slots[i].inst,
                (unsigned) h->slots[i].class_id);
            crash();
        }

        if (class_id == h->slots[i].class_id && h->slots[i].inst == inst) {
            kprintf(
                "lock_debug: recursive acquire on cpu %u: "
                "%s/%p already held\n",
                get_cpunum(), class_name(class_id), inst);
            crash();
        }

        /* Two sync-chain locks must go through sync_lock_two() so the
         * address-order rule is centralized.
         */
        if (class_id == LOCK_CLASS_TURNSTILE &&
            class_id == h->slots[i].class_id && h->slots[i].inst != inst) {
            if (*turnstile_pair_ok == 0) {
                kprintf(
                    "lock_debug: ad hoc TURNSTILE pair on cpu %u: "
                    "trying to acquire %s/%p while holding %s/%p; "
                    "use sync_lock_two()\n",
                    get_cpunum(), class_name(class_id), inst,
                    class_name(h->slots[i].class_id), h->slots[i].inst);
                crash();
            }
            (*turnstile_pair_ok)--;
        }
    }

    h->slots[h->depth].class_id = class_id;
    h->slots[h->depth].inst = inst;
    h->depth++;
}

/* Authorize the next distinct-instance TURNSTILE nesting on this CPU. */
void lock_debug_allow_turnstile_pair(void)
{
    uint8_t *turnstile_pair_ok = this_cpu_ptr(lock_turnstile_pair_ok);

    (*turnstile_pair_ok)++;
}

uint8_t lock_debug_held_depth(void)
{
    return this_cpu_ptr(lock_held)->depth;
}

void lock_debug_record_release(uint8_t class_id, void *inst)
{
    struct lock_held *h = this_cpu_ptr(lock_held);
    uint8_t i, j;
    unsigned long ra = (unsigned long) __builtin_return_address(0);

    if (h->depth == 0) {
        kprintf(
            "lock_debug: release of %s/%p with empty held-stack on cpu %u "
            "(caller ra=%lx)\n",
            class_name(class_id), inst, get_cpunum(), ra);
        crash();
    }

    for (i = h->depth; i > 0; i--) {
        if (h->slots[i - 1].class_id == class_id &&
            h->slots[i - 1].inst == inst) {
            for (j = i - 1; j < h->depth - 1; j++)
                h->slots[j] = h->slots[j + 1];
            h->depth--;
            return;
        }
    }

    kprintf("lock_debug: release of %s/%p with no matching acquire on cpu %u\n",
            class_name(class_id), inst, get_cpunum());
    crash();
}

#endif /* CONFIG_LOCK_DEBUG */
