/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef _KERNEL_RCU_H
#define _KERNEL_RCU_H

#include <stdint.h>
#include <stdbool.h>
#include <cpu-inline.h>
#include <sys/rtmux-core.h> /* RTMUX_RCU_BUSY_LIST */

#ifndef __ASSEMBLY__

typedef struct rcu {
    const char *name;
} rcu_t;
typedef uint32_t rcu_epoch_t;
typedef int32_t rcu_epoch_delta_t;

struct rcu_sched_busy {
    uint64_t enroll_cycles;
    uint64_t scan_cycles;
    uint64_t post_scan_cycles;
    unsigned peers;
#define RCU_BUSY_FIELD(n) unsigned n;
    RTMUX_RCU_BUSY_LIST(RCU_BUSY_FIELD)
#undef RCU_BUSY_FIELD
};

#define RCU_EPOCH_INIT ((rcu_epoch_t) 0u)
#define RCU_EPOCH_INCR 2u
#define RCU_EPOCH_GEQ(a, b) ((rcu_epoch_delta_t) ((a) - (b)) >= 0)

#define RCU_INITIALIZER(nm) {.name = (nm)}

/* Memory to reclaim after a grace period (rcu_sched_defer); its free runs with
 * no kspinlock held.
 */
struct rcu_head {
    struct rcu_head *next;
    void (*free)(struct rcu_head *head);
};

void rcu_sched_defer(struct rcu_head *head, void (*fn)(struct rcu_head *));
void rcu_sched_quiescent(void);
rcu_epoch_t rcu_sched_advance(void);
void rcu_sched_wait(rcu_epoch_t goal);

/* A grace period started by rcu_sched_try_synchronize and not yet seen to end:
 * its goal, and the harts still to pass a quiescent state.
 */
struct rcu_sched_grace {
    rcu_epoch_t goal;
    uint64_t pending;
    struct rcu_head *deferred;
};

/* Start a grace period and wait up to budget_ns for it: true once it has
 * passed. Otherwise gp records it, for rcu_sched_poll to finish. Deferred
 * callbacks taken before the grace period run once it completes.
 */
bool rcu_sched_try_synchronize(uint64_t budget_ns, struct rcu_sched_grace *gp);

/* Without waiting: true once the grace period gp records has passed. */
bool rcu_sched_poll(struct rcu_sched_grace *gp);

/* Stop waiting for gp: the deferred callbacks it took go back to wait for a
 * later grace period, which any grace-period wait on any hart then runs. Safe
 * as the later one also begins after the records were unpublished.
 */
void rcu_sched_abandon(struct rcu_sched_grace *gp);

/* Run at most max of the deferred callbacks on *list, whose grace period has
 * passed, and leave the rest there; returns how many ran.
 */
unsigned rcu_sched_run(struct rcu_head **list, unsigned max);

/* Wait for the grace period gp records to end, as rcu_sched_synchronize waits
 * for its own, then run the deferred callbacks it took.
 */
void rcu_sched_finish(struct rcu_sched_grace *gp);
int rcu_sched_synchronize_detail(struct rcu_sched_busy *busy);
int rcu_sched_synchronize(void);

static inline void rcu_sched_read_lock(void)
{
    __asm__ volatile("" ::: "memory");
}

static inline void rcu_sched_read_unlock(void)
{
    __asm__ volatile("" ::: "memory");
}

/* Open an RCU-sched read section outside a kernel call (in_kcall may be 0, so
 * the hart would otherwise look quiescent). The count rises before the full
 * fence, so a synchronize that missed it freed nothing the section reads. Owner
 * hart only; a nested interrupt restores what it found. Needs struct pcpu.
 */
static inline void rcu_sched_reader_enter(void)
{
    unsigned *cnt = &pcpu_array[get_cpunum()].pc_rcu_reader;

    __atomic_store_n(cnt, __atomic_load_n(cnt, __ATOMIC_RELAXED) + 1,
                     __ATOMIC_RELAXED);
    cpu_smp_mb();
}

/* Close a section rcu_sched_reader_enter opened: the release orders every read
 * in it before a synchronize can see the count drop.
 */
static inline void rcu_sched_reader_exit(void)
{
    unsigned *cnt = &pcpu_array[get_cpunum()].pc_rcu_reader;

    __atomic_store_n(cnt, __atomic_load_n(cnt, __ATOMIC_RELAXED) - 1,
                     __ATOMIC_RELEASE);
}

static inline void rcu_read_lock(rcu_t *rcu)
{
    (void) rcu;
    rcu_sched_read_lock();
}

static inline void rcu_read_unlock(rcu_t *rcu)
{
    (void) rcu;
    rcu_sched_read_unlock();
}

#define rcu_dereference(ptr)               \
    ({                                     \
        __typeof__(ptr) _rcu_ptr = (ptr);  \
        __asm__ volatile("" ::: "memory"); \
        _rcu_ptr;                          \
    })

#define rcu_assign_pointer(ptr, val)                  \
    do {                                              \
        __asm__ volatile("fence rw, w" ::: "memory"); \
        (ptr) = (val);                                \
    } while (0)

#endif /* !__ASSEMBLY__ */
#endif /* _KERNEL_RCU_H */
