/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef _KERNEL_LOCK_H
#define _KERNEL_LOCK_H

#include <inttypes.h>
#include <stddef.h>
#include <sys/spinlock.h>
#include <cpu-inline.h> /* interrupt_lock / interrupt_unlock */
#include "percpu.h"

/* Kernel spinlocks. kspinlock_t wraps intrspin_t (acquire disables interrupts)
 * with a LOCK_CLASS_* rank so the lock-rank checker can detect invalid nesting.
 */

#ifndef __ASSEMBLY__

typedef struct kspinlock {
    struct intrspin spin;
    uint8_t class_id;

    /* Owner hart, 0xFF = unheld: set after acquire, cleared before release
     * (KERNEL_INTERNAL builds). Read by gdb, and by the store fault that breaks
     * a page refresh's mark (user_fault_stale), which takes as_slock only if
     * this hart does not hold it: a hart reads its own number here only while
     * it holds the lock.
     */
    uint8_t owner_hart;
} kspinlock_t;

enum lock_class {
    LOCK_CLASS_UNCLASSIFIED = 0, /* placeholder for un-annotated locks */

    /* Numerically lower = acquired first in any nesting; declarations here
     * freeze the rank order so new locks can't silently invert it.
     */
    LOCK_CLASS_STOP,            /* thread_stop_slock: held across the stopping
                                 * thread's switch away and around a continue's
                                 * ready(), so below every lock ready() takes
                                 */
    LOCK_CLASS_TURNSTILE,       /* sync_t chain locks; held across the dispatch
                                 * swap, so below SCHED
                                 */
    LOCK_CLASS_TURNSTILE_OWNER, /* owner-held PI turnstile lists */
    LOCK_CLASS_SCHED,           /* per-CPU ready queues */
    LOCK_CLASS_TIMER,           /* timer wheels */
    LOCK_CLASS_INTREVENT,       /* interrupt event queues */
    /* PROCVEC ranks below CHANNEL/CONNECT so a lookup under prp->vec_slock can
     * then take the found object's lock.
     */
    LOCK_CLASS_PROCVEC,   /* per-process fdcons/chancons vector ops */
    LOCK_CLASS_CHANNEL,   /* per-channel state */
    LOCK_CLASS_CONNECT,   /* per-connection state */
    LOCK_CLASS_SYNC,      /* sync_t hash + ksync_t */
    LOCK_CLASS_PROCESS,   /* per-process struct (non-vec scalar fields) */
    LOCK_CLASS_THREAD,    /* per-thread struct */
    LOCK_CLASS_SOUL,      /* soul_slock: after the object locks held around
                           * object_alloc/free; only a free to the heap nests
                           * SOUL -> MEMPART (a grow drops it first)
                           */
    LOCK_CLASS_MEMPART,   /* memory partition / heap */
    LOCK_CLASS_PA,        /* pa_slock: leaf, after MEMPART so the heap may
                           * call pa_alloc
                           */
    LOCK_CLASS_CHAN_GATE, /* channel_gate_slock: leaf */
    /* The leaves below hold nothing else, bar the kernel/debug/inject.c debug
     * lock under CONFIG_DEBUG_INJECT.
     */
    LOCK_CLASS_PRIO_DEFER, /* per-hart priority-settle lists; force_ready
                            * takes it under any caller lock
                            */
    LOCK_CLASS_MSG_COPY,   /* msg_copy_slock (fastmsg.c): taken bare, under a
                            * channel lock or under a sync chain lock
                            */
    LOCK_CLASS_SS_REPL,    /* ss_repl_slock (dispatch.c): taken bare or under
                            * the hart's dispatch lock and a sync chain lock;
                            * walks are bounded by the sporadic thread count
                            */
    LOCK_CLASS_DEBUG,      /* debugger interlock */

    LOCK_CLASS_NR /* must stay last */
};


#ifdef CONFIG_LOCK_DEBUG

/* inst tells same-class instances apart: distinct instances of one class may
 * nest, the same instance may not.
 */
void lock_debug_record_acquire(uint8_t class_id, void *inst);
void lock_debug_record_release(uint8_t class_id, void *inst);
void lock_debug_allow_turnstile_pair(void);
uint8_t lock_debug_held_depth(void);
#else
#define lock_debug_allow_turnstile_pair() ((void) 0)
#endif

static inline void kspinlock_init(kspinlock_t *l,
                                  enum lock_class class_id,
                                  char *name)
{
    l->spin.value = 0;
    l->spin.name = name;
    l->class_id = (uint8_t) class_id;
    l->owner_hart = 0xFF;
}

#if defined(CONFIG_INSTRUMENTATION) && defined(KERNEL_INTERNAL)

/* Interrupts-off window instrumentation, outermost acquire to release. */
void irqoff_open(int class);
void irqoff_close(void);
int irqoff_suspend(void);
#endif

static inline void kspinlock_lock(kspinlock_t *l)
{
    /* The nesting depth tells the unlock whether it is outermost (restore SIE)
     * or inner (leave SIE off).
     */
    interrupt_lock(&l->spin);
#ifdef KERNEL_INTERNAL
    pcpu_array[get_cpunum()].pc_kspin_depth++;
    l->owner_hart = (uint8_t) get_cpunum();
#if defined(CONFIG_INSTRUMENTATION)
    if (pcpu_array[get_cpunum()].pc_kspin_depth == 1)
        irqoff_open(l->class_id);
#endif
#endif
#ifdef CONFIG_LOCK_DEBUG
    lock_debug_record_acquire(l->class_id, &l->spin);
#endif
}

static inline void kspinlock_unlock(kspinlock_t *l)
{
#ifdef CONFIG_LOCK_DEBUG
    lock_debug_record_release(l->class_id, &l->spin);
#endif
#ifdef KERNEL_INTERNAL
    l->owner_hart = 0xFF;

    /* An inner unlock keeps SIE off: an interrupt taken while the outer lock is
     * held could reach ready() and self-deadlock on it.
     */
    if (--pcpu_array[get_cpunum()].pc_kspin_depth > 0) {
        intrspin_release(&l->spin);
        return;
    }
#if defined(CONFIG_INSTRUMENTATION)
    irqoff_close();
#endif
#endif
    interrupt_unlock(&l->spin);
}

/* As kspinlock_lock/unlock, but the outermost unlock restores the caller's SIE
 * state instead of enabling it: for callers that may run with interrupts off,
 * such as a trap handler, where a nested clock IRQ would corrupt per-CPU state.
 */
static inline unsigned long kspinlock_lock_irqsave(kspinlock_t *l)
{
    unsigned long sie = (unsigned long) intr_get();
    kspinlock_lock(l);
    return sie;
}

static inline void kspinlock_unlock_irqrestore(kspinlock_t *l,
                                               unsigned long sie)
{
#ifdef CONFIG_LOCK_DEBUG
    lock_debug_record_release(l->class_id, &l->spin);
#endif
#ifdef KERNEL_INTERNAL
    l->owner_hart = 0xFF;

    /* Inner unlock: keep SIE off, as in kspinlock_unlock. */
    if (--pcpu_array[get_cpunum()].pc_kspin_depth > 0) {
        intrspin_release(&l->spin);
        return;
    }
#if defined(CONFIG_INSTRUMENTATION)
    /* Close the window kspinlock_lock opened, or it leaks into the next. */
    irqoff_close();
#endif
    interrupt_unlock_restore(&l->spin, sie);
#else
    (void) l;
    (void) sie;
#endif
}


/* Re-enable interrupts unless this hart holds a kspinlock. The trap dispatch
 * holds the nesting depth too, so this never enables mid-handler, where a
 * nested timer interrupt would overflow the deferred-fire buffer. For code that
 * ends a short interrupts-off section and must stay usable from both contexts.
 */
static inline void interrupt_enable_unnested(void)
{
#ifdef KERNEL_INTERNAL
    if (pcpu_array[get_cpunum()].pc_kspin_depth != 0)
        return;
#endif
    interrupt_enable();
}

/* pcpu_array[hart].pc_soul_alloc_override: overrides a soul's SOUL_CRITICAL bit
 * for one object_alloc; per-CPU because a shared toggle would race across
 * harts. NONE uses the soul's own flags.
 */
#define SOUL_OVERRIDE_NONE 0
#define SOUL_OVERRIDE_NONCRITICAL 1
#define SOUL_OVERRIDE_CRITICAL 2

#endif /* __ASSEMBLY__ */

#endif /* _KERNEL_LOCK_H */
