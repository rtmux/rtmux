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
    unsigned thread;
    unsigned msg;
    unsigned sys;
    unsigned channel;
    unsigned connect;
    unsigned interrupt;
    unsigned sync;
    unsigned sched;
    unsigned time;
    unsigned idle;
    unsigned dispatch;
    unsigned timer;
    unsigned fault;
    unsigned priv;
    unsigned heartbeat;
    unsigned priv_system;
    unsigned priv_vm;
    unsigned priv_ipc;
    unsigned priv_process;
    unsigned priv_thread;
    unsigned priv_pa;
    unsigned priv_pa_alloc;
    unsigned priv_pa_free;
    unsigned priv_pa_zero;
    unsigned priv_pa_info;
    unsigned priv_pa_xlat;
    unsigned priv_pa_pq;
    unsigned unstamped;
    unsigned other;
};

#define RCU_EPOCH_INIT ((rcu_epoch_t) 0u)
#define RCU_EPOCH_INCR 2u
#define RCU_EPOCH_GEQ(a, b) ((rcu_epoch_delta_t) ((a) - (b)) >= 0)

#define RCU_INITIALIZER(nm) {.name = (nm)}

/* A record of memory to reclaim once an RCU-sched grace period has passed,
 * embedded in (or next to) that memory: rcu_sched_defer queues it, and a
 * subsequent grace period calls its free after the wait, with no kspinlock
 * held.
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

/* Open an RCU-sched read section on a path that runs outside a kernel call,
 * with in_kcall possibly 0 (the interrupt dispatch, the idle orphan scan),
 * which rcu_sched_synchronize would otherwise take for a quiescent hart. The
 * count is raised before the full fence, so a synchronize that has not seen it
 * cannot have freed anything the section is about to read. Owner hart only; an
 * interrupt nested between the load and the store restores what it found. Needs
 * struct pcpu (core/globals.h includes this header after it).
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
