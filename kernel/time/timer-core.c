/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <core/globals.h>
#include <lock.h>
#include <private/kstats.h>
#include <stdatomic.h>

#include "tod-deadline.h"

/* Interlocking: timer_expiry() and kernel calls serialize on one lock,
 * timer_wheel_slock, which owns the whole wheel (mon_timers/tod_timers slot
 * lists, num_active counts, the queue chain, queue_dead). Every mutator and
 * reader takes it. It is IRQ-disabling, so the same-hart clock IRQ cannot fire
 * while a mutator holds it.
 *
 * The lock is NOT recursive. sigevent delivery must NEVER happen while it is
 * held: sigevent_deliver_inline -> sigevent_exe -> ready -> timeout_stop ->
 * timer_deactivate would retake it on the same hart and self-deadlock. So the
 * delivery sites (timer_expiry, timer_activate firing a past-deadline timer) do
 * the wheel work under the lock, release it, and only then deliver.
 */

enum fire_source {
    FS_INTR,
    FS_ACTIVATE,
};

#define TQ_FLAG_TOD 0x0001
#define TQ_FLAG_OLD 0x0002

struct timer_queue {
    struct timer_queue *next;
    unsigned downshift;
    unsigned mask;
    unsigned num_active;
    unsigned flags;
    unsigned fire_idx;
    unsigned last_tick_idx;
    uint64_t last_tick; /* absolute tick (time >> downshift) of the last walk */
    struct timer_link slot[1]; /* variable sized */
};

/* Set by timer_expiry when retired queues (queue_dead) need freeing; read by
 * kernel_exit and cpu_idle, cleared by timer_pending(). Freeing must happen
 * outside the trap/expiry context (it frees memory and takes the wheel lock
 * unnested), hence the deferral.
 */
volatile uint8_t timer_ops_delayed;

/* CAS claim so at most one hart runs timer_pending() at a time; without it
 * every idle hart races into the dead-queue sweep on the wheel lock. Whichever
 * hart wins drains (no boot-CPU assumption); work arriving mid-drain sets
 * timer_ops_delayed again for the next pass.
 */
atomic_int timer_drain_busy;

/* See the interlocking note at the top of this file. */
static kspinlock_t timer_wheel_slock;

/* Set by timer_expiry() when it hit the per-interrupt fire cap with timers
 * still due. arch_timer_program_next() (boot CPU only, like the producer) then
 * shortens the next interrupt to TIMER_BACKLOG_DELTA_NS, so a burst drains over
 * several short bounded ISRs. The delta is well above the ~1-cycle livelock
 * window, so a kernel call in flight still advances.
 */
volatile uint8_t timer_backlog;

static struct timer_queue *queue_head;
static struct timer_queue *queue_dead;
static struct timer_queue *mon_timers; /* Ptr to active timers (relative). */
static struct timer_queue *tod_timers; /* Ptr to active timers (absolute). */
static _Atomic uint64_t cached_next_deadline = ~(uint64_t) 0;

/* We can get away with only downshifting the low order 32 bits of the 64-bit
 * nanosecond value because the downshift and mask bits will never select
 * anything in the upper 32 bits.
 */
#define GET_QUEUE_IDX(q, t) (((((uint32_t) (t)) >> (q)->downshift)) & (q)->mask)

#define ADD_IN_NEW_QUEUE(head, old, new) \
    do {                                 \
        (new)->flags = (old)->flags;     \
        (new)->next = (old)->next;       \
        (old)->next = (new);             \
        MEM_BARRIER_WR();                \
        *(head) = (new);                 \
        (old)->flags |= TQ_FLAG_OLD;     \
    } while (0)

/* Consistency check that the forward and backward links are sane */
#define CHECK_LINKAGES(tip)                           \
    CRASHCHECK((tip)->link.prev->link.next != (tip)); \
    CRASHCHECK((tip)->link.next->link.prev != (tip));

/* A timer's deadline in the monotonic timebase of the hardware rearm path:
 * TOD-based timers store an absolute TOD deadline, so subtract the TOD
 * adjustment.
 */
static uint64_t timer_deadline_mono(const ktimer_t *tip)
{
    uint64_t deadline = tip->itime.nsec;

    if (tip->flags & RTMUX_TI_TOD_BASED)
        deadline = tod_deadline_mono(deadline, qtimeptr->nsec_tod_adjust);
    return deadline;
}

/* How far behind a late interval timer may fall and still fire every missed
 * period: at most TIMER_CATCHUP_NS late and TIMER_CATCHUP_FIRES periods. The
 * count matters on its own: a 10 us tick would otherwise allow a hundred
 * thousand back-to-back fires within the lateness bound.
 */
#define TIMER_CATCHUP_NS 1000000000ULL
#define TIMER_CATCHUP_FIRES 1000ULL

/* Add n skipped periods to tip->overruns, saturating. Atomic, because
 * ksys_timer_info reads and resets the count without the wheel lock and adds
 * back a reset it could not deliver. One fetch-add, no retry loop, so
 * timer_rearm never spins under the wheel lock. A wrapping add pins the count
 * at its maximum with one compare-exchange against the wrapped value, so a
 * reset that claimed the count in between is not overwritten.
 */
void rdecl timer_add_overruns(ktimer_t *tip, uint64_t n)
{
    uint64_t old = __atomic_fetch_add(&tip->overruns, n, __ATOMIC_RELAXED);
    uint64_t wrapped = old + n;

    if (old > UINT64_MAX - n)
        (void) __atomic_compare_exchange_n(&tip->overruns, &wrapped, UINT64_MAX,
                                           false, __ATOMIC_RELAXED,
                                           __ATOMIC_RELAXED);
}

/* The wheel's current time in tip's timebase: what timer_expiry compares the
 * deadline against (qtp->nsec, plus the TOD adjustment for TOD-based timers).
 */
static uint64_t timer_wheel_now(const ktimer_t *tip)
{
    uint64_t now = qtimeptr->nsec;

    if (tip->flags & RTMUX_TI_TOD_BASED)
        now += qtimeptr->nsec_tod_adjust;
    return now;
}

/* An earlier deadline was published. The boot CPU owns the hardware timer;
 * another CPU kicks it so it reprograms instead of sleeping until its stale
 * deadline. Under a dispatch lock (an unready's timeout_start) the boot hart
 * makes no SBI call: it IPIs itself, which goes out after the unlock.
 */
void timer_kick_boot_clock(void)
{
    if (get_cpunum() == boot_cpunum &&
        (num_processors <= 1 || !get_pcpu()->pc_sched_depth))
        (void) arch_timer_reload(qtimeptr);
    else
        SENDIPI(boot_cpunum, IPI_CLOCK_LOAD);
}

static void timer_note_deadline(ktimer_t *tip)
{
    uint64_t deadline, cur;

    if (tip->clockid == CLOCK_SOFTTIME)
        return;
    deadline = timer_deadline_mono(tip);

    /* Atomic min: a plain load/compare/store would let two CPUs arming earlier
     * timers lose the true minimum and arm the boot CPU late.
     */
    cur = atomic_load_explicit(&cached_next_deadline, memory_order_relaxed);
    do {
        if (deadline >= cur)
            return; /* not the new earliest, nothing to reprogram */
    } while (!atomic_compare_exchange_weak_explicit(
        &cached_next_deadline, &cur, deadline, memory_order_relaxed,
        memory_order_relaxed));

    timer_kick_boot_clock();
}

/* The earliest hardware deadline of all armed timers. A queue holds one clock
 * base, each slot is sorted by itime.nsec, and timer_deadline_mono preserves
 * that order, so a slot's first entry that is not CLOCK_SOFTTIME is its
 * earliest: the walk stops there instead of visiting every armed timer.
 */
static void timer_recompute_deadline(void)
{
    struct timer_queue *queue;
    unsigned i;
    uint64_t next = ~(uint64_t) 0;

    for (queue = queue_head; queue; queue = queue->next) {
        if (queue->num_active == 0)
            continue;
        for (i = 0; i <= queue->mask; i++) {
            ktimer_t *first = (ktimer_t *) &queue->slot[i];

            for (ktimer_t *tip = first->link.next; tip != first;
                 tip = tip->link.next) {
                if (tip->clockid != CLOCK_SOFTTIME) {
                    uint64_t deadline = timer_deadline_mono(tip);

                    if (deadline < next)
                        next = deadline;
                    break;
                }
            }
        }
    }
    atomic_store_explicit(&cached_next_deadline, next, memory_order_relaxed);
}

void rdecl timer_next_deadline(uint64_t *nexttime)
{
    *nexttime =
        atomic_load_explicit(&cached_next_deadline, memory_order_relaxed);
}

/* Per-CPU fired-but-undelivered buffer: timer_fire records fires here and
 * timer_expiry delivers them after releasing the wheel lock (see the
 * interlocking note at the top). Bounded by the 50-fire cap per timer_expiry;
 * 64 is the rounded-up max.
 */
#define TIMER_FIRE_DEFER_MAX 64
struct timer_fire_defer {
    struct sigevent event;
    thread_t *thp;
    uint32_t wait_seq; /* tip->wait_seq, when wait_bound */
    uint8_t
        reserved; /* tip->nresv snapshot: allocation-free reserve delivery */
    uint8_t wait_bound;
};

/* Snapshot tip's fire, by value, under the wheel lock. */
static void timer_fire_record(struct timer_fire_defer *f, const ktimer_t *tip)
{
    f->event = tip->event;
    f->thp = tip->thread;
    f->wait_seq = tip->wait_seq;
    f->reserved = tip->nresv;
    f->wait_bound = tip->wait_bound;
}

/* Deliver a recorded fire, with the wheel lock released. A timeout's wait may
 * have ended since the fire was recorded, and the thread be in its next wait:
 * the fire names the wait it was armed for, so it cannot end that one.
 */
static void timer_fire_deliver(const struct timer_fire_defer *f)
{
    sigevent_deliver_wait(&f->event, f->thp, f->reserved,
                          f->wait_bound ? &f->wait_seq : NULL);
}
static struct timer_fire_defer timer_fire_deferred[CONFIG_PROCESSORS_MAX]
                                                  [TIMER_FIRE_DEFER_MAX];
static unsigned timer_fire_deferred_n[CONFIG_PROCESSORS_MAX];

/* Reservations of destroyed timers owed back once the boot hart's pending batch
 * has been delivered. Wheel lock.
 *
 * A reserved fire of a destroyed timer can still sit in the batch after
 * timer_free's wheel-lock barrier: the walk records fires under the lock and
 * delivers them after it. Giving the reservation back before that delivery
 * would let non-RT allocation and the pending reserved pop together starve a
 * live source's reserved delivery (the timer analog of intrevent_flush). Every
 * batch is the boot hart's: timer_expiry runs only there (the tick checks the
 * hart, and kernel_exit calls clock_catch_up only where clock_catch_up_due
 * names the boot hart), with interrupts off and not nested, so one pending
 * batch at most. timer_free reads its count under the wheel lock: 0 means no
 * fire of the timer is recorded or undelivered, so the reservation goes back at
 * once; otherwise the reservation is added here, and the end of the batch
 * (timer_batch_done) clears the count and takes what is owed in one critical
 * section, and gives it back after the unlock. A batch begun later holds no
 * fire of the destroyed timer, which is off the wheel, and its count cannot be
 * read before its walk ends, since the walk holds the lock.
 */
static unsigned timer_unreserve_owed;

/* The end of the batch on the boot hart, cpu, its fires delivered: clear the
 * count and give back what timer_free left owed. Out of line, so the expiry
 * carries only the call.
 */
static __attribute__((noinline)) void timer_batch_done(unsigned cpu)
{
    unsigned long sie = kspinlock_lock_irqsave(&timer_wheel_slock);
    unsigned owed = timer_unreserve_owed;

    timer_fire_deferred_n[cpu] = 0;
    timer_unreserve_owed = 0;
    kspinlock_unlock_irqrestore(&timer_wheel_slock, sie);
    if (owed != 0)
        object_unreserve_n(&notification_souls, owed);
}

/* Per-CPU deferred timeout fire. timer_activate(..., defer=1) captures a
 * past-deadline timeout here instead of delivering it inline, because
 * block_release() arms the timeout still holding the turnstile/sync-chain lock
 * that force_ready would retake on the same hart. block_release() drains it via
 * timeout_deferred_fire() after the unlock. At most one is pending per CPU:
 * timeout_start arms once per kernel call (RTMUX_FLG_TIMEOUT_ACTIVE) and the
 * same call drains it before any switch. The IPC send/reply/receive and join
 * paths also defer (WAIT_PENDING set: force_ready would spin on the thread's
 * own bit) and drain right after clearing it.
 */
struct timeout_fire_defer {
    struct timer_fire_defer fire;
    uint8_t valid;
};
static struct timeout_fire_defer timeout_fire_pending[CONFIG_PROCESSORS_MAX];

#define WHEEL_LOCK() kspinlock_lock(&timer_wheel_slock)
#define WHEEL_UNLOCK() kspinlock_unlock(&timer_wheel_slock)

/* entries must be a power of two; downshift indexes the slots by nsec. */
static struct timer_queue *new_queue(unsigned entries, unsigned downshift)
{
    struct timer_queue *new;
    struct timer_link *link;

    new = _scalloc(sizeof(*new) + (entries - 1) * sizeof(new->slot[0]));
    if (new) {
        new->mask = entries - 1;
        new->downshift = downshift;
        do {
            link = &new->slot[--entries];
            link->prev = link->next = (ktimer_t *) link;
        } while (entries != 0);
    }
    return new;
}

/* queue must not be the live mon/tod head. */
static void kill_queue(struct timer_queue *queue)
{
    CRASHCHECK(queue == mon_timers || queue == tod_timers);
    _sfree(queue, sizeof(*queue) + (queue->mask) * sizeof(queue->slot[0]));
}

/* Insert tip, in fire-time order, into its (monotonic or TOD) queue. */
static void timer_insert(ktimer_t *tip)
{
    ktimer_t *fore;
    ktimer_t *back;
    ktimer_t *prev;
    struct timer_queue **head;
    struct timer_queue *queue;
    unsigned idx;

    if (tip->flags & RTMUX_TI_TOD_BASED) {
        head = &tod_timers;
    } else {
        head = &mon_timers;
    }
    queue = *head;

    tip->queue = queue;

    /* No insert-time growth. Dropping the wheel lock here would need ktimer
     * lifetime refs; keep correctness and accept longer slot walks.
     */
    idx = GET_QUEUE_IDX(queue, tip->itime.nsec);

    /* A deadline at or before the wheel's current time hashes to a slot the
     * expiry walk may already have passed, and would wait a full turn while an
     * idle hart re-arms every TIMER_BACKLOG_DELTA_NS for it. Put it in the slot
     * the next walk starts from; the slot is sorted, so it fires first.
     */
    if (tip->itime.nsec <= timer_wheel_now(tip))
        idx = queue->fire_idx;

    /* Find the timer tip goes after: search backwards and forwards. */
    prev = (ktimer_t *) &queue->slot[idx];
    if (prev->link.next != prev) {
        back = fore = prev;
        for (;;) {
            CHECK_LINKAGES(fore);
            CHECK_LINKAGES(back);
            fore = fore->link.next;
            back = back->link.prev;
            if (tip->itime.nsec >= back->itime.nsec) {
                prev = back;
                break;
            }
            if (tip->itime.nsec < fore->itime.nsec) {
                prev = fore->link.prev;
                break;
            }
        }
    }

    tip->link.next = prev->link.next;
    tip->link.prev = prev;
    prev->link.next->link.prev = tip;
    prev->link.next = tip;
    CHECK_LINKAGES(tip);
    CHECK_LINKAGES(prev);
    queue->num_active += 1;
    timer_note_deadline(tip);
}

/* Private wait timeouts keep their thread across arms. Process timers hold a
 * counted delivery target only while active. The wheel lock owns both fields.
 */
static void timer_drop_target(ktimer_t *tip)
{
    if (tip->flags & RTMUX_TI_TARGET_PROCESS) {
        CRASHCHECK(!tip->thread || !tip->thread->timer_target_count);
        --tip->thread->timer_target_count;
        tip->thread = NULL;
    }
}

/* After a fire: unlink (unless FS_ACTIVATE, where tip is not linked), then
 * retire a one-shot or re-insert an interval timer at its next fire time.
 */
static void timer_rearm(ktimer_t *tip, enum fire_source src)
{
    uint64_t interval;
    systime_t *qtp;

    /* Another CPU's timer_deactivate may already have retired it. */
    if (!(tip->flags & RTMUX_TI_ACTIVE))
        return;
    if (src != FS_ACTIVATE) {
        struct timer_queue *q = tip->queue;
        if (!q)
            return;
        tip->link.next->link.prev = tip->link.prev;
        tip->link.prev->link.next = tip->link.next;
        CHECK_LINKAGES(tip->link.prev);
        CHECK_LINKAGES(tip->link.next);
        q->num_active -= 1;
    }

    if (tip->itime.interval_nsec == 0) {
        timer_drop_target(tip);
        tip->flags =
            (uint8_t) ((tip->flags & ~RTMUX_TI_ACTIVE) | RTMUX_TI_EXPIRED);
        tip->queue = NULL;
        return;
    }

    qtp = qtimeptr;
    /* A period below one tick would refire forever. */
    interval = tip->itime.interval_nsec;
    if (interval < qtp->nsec_inc) {
        interval = qtp->nsec_inc;
    }
    tip->itime.nsec = timer_rel_deadline(tip->itime.nsec, interval);

    /* Still behind after one interval. CLOCK_SOFTTIME resyncs to now. Every
     * other clock keeps its missed periods, fired back to back from the current
     * slot: tick-counting callers (the LKL measurement timers) stall if any are
     * skipped. Only a timer more than TIMER_CATCHUP_NS or TIMER_CATCHUP_FIRES
     * periods behind skips to the present, counting the skipped periods in
     * overruns, so it cannot keep the boot hart firing it for seconds.
     */
    if (tip->clockid == CLOCK_SOFTTIME) {
        uint64_t tod;

        snap_time(&tod, tip->flags & RTMUX_TI_TOD_BASED);
        if (tip->itime.nsec < tod) {
            tip->itime.nsec = timer_rel_deadline(tod, interval);
        }
    } else {
        uint64_t now = timer_wheel_now(tip);

        uint64_t lag = tip->itime.nsec <= now ? now - tip->itime.nsec : 0;

        /* Test the fire bound without a divide. */
        if (lag > TIMER_CATCHUP_NS ||
            (interval < TIMER_CATCHUP_NS / TIMER_CATCHUP_FIRES &&
             lag >= interval * TIMER_CATCHUP_FIRES)) {
            uint64_t missed = lag / interval + 1;

            tip->itime.nsec += missed * interval;
            timer_add_overruns(tip, missed);
        }
    }
    timer_insert(tip);
}

/* Record tip's fire for delivery after the unlock and re-arm it.
 *
 * Returns the next timer to examine in the slot list.
 */
static ktimer_t *timer_fire(ktimer_t *tip)
{
    ktimer_t *next;
    ktimer_t *prev;

    next = tip->link.next;
    CRASHCHECK(!next);
    if (!tip->queue) {
        /* Already fired or being deleted */
        return next;
    }
    CRASHCHECK(!(tip->flags & RTMUX_TI_ACTIVE));
    CRASHCHECK(!tip->link.prev);
    CHECK_LINKAGES(tip);

    if (tip->thread) {
        /* The buffer cannot overflow: timer_expiry stops the walk at the
         * 50-fire cap, so at most 51 fires are recorded, under
         * TIMER_FIRE_DEFER_MAX. The guard is a backstop only (a dropped
         * one-shot fire would be lost: timer_rearm takes it off the wheel
         * regardless).
         *
         * The sigevent is copied BY VALUE: another hart's timer_destroy can
         * free tip between the unlock that ends the walk and the drain, so the
         * drain must never dereference tip.
         */
        unsigned cpu = get_cpunum();
        unsigned slot = timer_fire_deferred_n[cpu];
        if (slot < TIMER_FIRE_DEFER_MAX) {
            timer_fire_record(&timer_fire_deferred[cpu][slot], tip);
            timer_fire_deferred_n[cpu] = slot + 1;
        }
    } else {
        /* Thread is gone: retire the timer. */
        tip->itime.interval_nsec = 0;
    }

    /* Still queued: nothing above changed either. */
    prev = tip->link.prev;
    timer_rearm(tip, FS_INTR);
    if (prev->link.next == tip) {
        /* Re-armed in front of next: examine it again. */
        next = tip;
    }
    return next;
}

/* The last timer_expiry that fired a timer, for /sys/kstats and the icount
 * gate's expiry rows: what its walk visited and the instructions each of its
 * three interrupts-off segments took. Written by the boot hart alone (the only
 * caller of timer_expiry) as a sequence count around the fields, so a reader
 * can tell a record it read while it changed. The instruction counts are read
 * only on an instruction-count boot, the one where they are exact.
 */
static struct {
    uint64_t seq; /* odd while the fields are written */
    uint32_t slots, timers, fires, capped, others;
    uint32_t rb_slots, rb_entries, rb_lowers;
    uint64_t walk, recompute, drain;
} expiry_rec;

/* What the rebuild (timer_recompute_deadline) just read, as the same walk
 * counts it: the occupied slots of the queues with timers, the timers examined
 * (a slot's leading CLOCK_SOFTTIME ones and the first other), and how often the
 * running minimum fell. Each moves the rebuild's count, and each depends on
 * where the system's own timers fall, so a gate row can tell a rebuild of
 * another shape from a costlier one. Read again after the rebuild's segment,
 * with the wheel lock still held, on an instruction-count boot alone, into
 * expiry_shape (kept out of timer_expiry's frame, so the segments around it
 * compile as before). Boot hart only.
 */
static struct {
    uint32_t slots, entries, lowers;
} expiry_shape;

static __noinline void expiry_rebuild_shape(void)
{
    struct timer_queue *queue;
    uint64_t next = ~(uint64_t) 0;
    uint32_t s = 0, e = 0, l = 0;

    for (queue = queue_head; queue; queue = queue->next) {
        if (queue->num_active == 0)
            continue;
        for (unsigned i = 0; i <= queue->mask; i++) {
            ktimer_t *first = (ktimer_t *) &queue->slot[i];

            if (first->link.next != first)
                s++;
            for (ktimer_t *tip = first->link.next; tip != first;
                 tip = tip->link.next) {
                e++;
                if (tip->clockid != CLOCK_SOFTTIME) {
                    uint64_t deadline = timer_deadline_mono(tip);

                    if (deadline < next) {
                        next = deadline;
                        l++;
                    }
                    break;
                }
            }
        }
    }
    expiry_shape.slots = s;
    expiry_shape.entries = e;
    expiry_shape.lowers = l;
}

/* Timers armed, as an expiry began, on the queues other than the current
 * monotonic one (mon_timers): the time-of-day queue and any queue a
 * clock-period change left chained. Counted before the walk's segment starts. A
 * walk that began with none visited slots of mon_timers alone. Boot hart only.
 */
static uint32_t expiry_others;

static inline void expiry_count_others(void)
{
    struct timer_queue *queue;
    uint32_t n = 0;

    for (queue = queue_head; queue; queue = queue->next)
        if (queue != mon_timers)
            n += queue->num_active;
    expiry_others = n;
}

static inline uint64_t expiry_instret(void)
{
    return cpu_icount_boot ? r_instret() : 0;
}

#define EXPIRY_REC_STORE(field, v) \
    __atomic_store_n(&expiry_rec.field, (v), __ATOMIC_RELAXED)
#define EXPIRY_REC_LOAD(field) \
    __atomic_load_n(&expiry_rec.field, __ATOMIC_RELAXED)

/* Copy the record out. One attempt: a record that changed while it was copied
 * is reported torn instead of read again, so the reader never waits on the
 * clock interrupt.
 */
void rdecl timer_expiry_stats(struct kstat_timer_expiry *out)
{
    uint64_t seq = __atomic_load_n(&expiry_rec.seq, __ATOMIC_ACQUIRE);

    out->slots = EXPIRY_REC_LOAD(slots);
    out->timers = EXPIRY_REC_LOAD(timers);
    out->fires = EXPIRY_REC_LOAD(fires);
    out->capped = EXPIRY_REC_LOAD(capped);
    out->others = EXPIRY_REC_LOAD(others);
    out->rebuild_slots = EXPIRY_REC_LOAD(rb_slots);
    out->rebuild_entries = EXPIRY_REC_LOAD(rb_entries);
    out->rebuild_lowers = EXPIRY_REC_LOAD(rb_lowers);
    out->walk_instret = EXPIRY_REC_LOAD(walk);
    out->recompute_instret = EXPIRY_REC_LOAD(recompute);
    out->drain_instret = EXPIRY_REC_LOAD(drain);
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
    out->torn =
        (seq & 1) || seq != __atomic_load_n(&expiry_rec.seq, __ATOMIC_RELAXED);
    out->seq = seq / 2;
}

/* Fire all due timers (at most 51 per call), unchain idle retired queues, then
 * deliver the recorded fires with the wheel lock released.
 */
void rdecl timer_expiry(systime_t *qtp)
{
    uint64_t tod = qtp->nsec;
    struct timer_queue *queue;
    struct timer_queue **owner;

    ktimer_t *tip;
    ktimer_t *first;
    unsigned nfires;
    unsigned curr_tick_idx;
    uint64_t now_tick;
    unsigned count;
    unsigned slots = 0, timers = 0;
    uint64_t i_walk, i_recompute, i_unlocked, i_drain = 0;
    int adjusted = 0;
    int capped = 0;

    nfires = 0;

    /* timer_expiry runs in the clock trap with SIE off. The irqsave pair keeps
     * it off across the unlock: a nested clock IRQ re-entering timer_expiry
     * would record a batch on top of this frame's before the drain. The batch
     * count is 0 here: the previous expiry's timer_batch_done cleared it.
     */
    unsigned long sie = kspinlock_lock_irqsave(&timer_wheel_slock);
    expiry_count_others();
    i_walk = expiry_instret();
    owner = &queue_head;
    for (;;) {
        queue = *owner;
        if (!queue)
            break;
        if (!adjusted && (queue->flags & TQ_FLAG_TOD)) {
            adjusted = 1;
            tod += qtp->nsec_tod_adjust;
        }
        curr_tick_idx = GET_QUEUE_IDX(queue, tod);
        now_tick = tod >> queue->downshift;
        if (queue->num_active != 0) {
            owner = &queue->next;

            /* Slots to visit: those a capped walk left behind plus the ticks
             * since the last walk. Count elapsed ticks from absolute tick
             * numbers, not slot indices: a tickless hart can sleep whole turns
             * of the wheel, which the index difference reads as no time.
             */
            count = (queue->last_tick_idx - queue->fire_idx) & queue->mask;
            if (now_tick - queue->last_tick > queue->mask)
                count = queue->mask + 1;
            else
                count += (unsigned) (now_tick - queue->last_tick);
            if (count > queue->mask) {
                /* Wrapped: examine every slot. */
                queue->fire_idx = (curr_tick_idx + 1) & queue->mask;
            }
            for (;;) {
                first = (ktimer_t *) &queue->slot[queue->fire_idx];
                tip = first->link.next;
                slots++;
                for (;;) {
                    if (tip == first)
                        break;
                    timers++;
                    CRASHCHECK((tip->queue != queue) && (tip->queue));
                    if (tip->itime.nsec > tod)
                        break;

                    tip = timer_fire(tip);

                    /* Cap at 50 fires per interrupt, and stop early once a
                     * top-priority wakeup is pending so dispatch runs.
                     */
                    if ((++nfires > 50) ||
                        (pcpu_array[get_cpunum()].pc_pending_preempt_prio >=
                         NUM_PRI - 1)) {
                        /* Stop the WHOLE walk, leaving fire_idx at this slot
                         * for the next expiry. Breaking only the inner loop
                         * would fire one more timer per remaining slot, past
                         * the deferred buffer, whose dropped fires are lost.
                         */
                        capped = 1;
                        goto capped_out;
                    }
                }
                if (queue->fire_idx == curr_tick_idx)
                    break;
                queue->fire_idx = (queue->fire_idx + 1) & queue->mask;
            }
        } else if (queue->flags & TQ_FLAG_OLD) {
            /* Idle retired queue: unchain now, timer_pending() frees it. */
            *owner = queue->next;
            queue->next = queue_dead;
            queue_dead = queue;
        } else {
            owner = &queue->next;
            queue->fire_idx = curr_tick_idx;
        }
        queue->last_tick_idx = curr_tick_idx;
        queue->last_tick = now_tick;
    }
capped_out:
    i_recompute = expiry_instret();
    /* Recompute under the wheel lock; must precede the unlock. */
    if (nfires != 0)
        timer_recompute_deadline();

    timer_backlog = (uint8_t) capped;
    i_unlocked = expiry_instret();
    if (nfires != 0 && cpu_icount_boot)
        expiry_rebuild_shape();
    kspinlock_unlock_irqrestore(&timer_wheel_slock, sie);

    {
        unsigned cpu = get_cpunum();
        unsigned n = timer_fire_deferred_n[cpu];
        unsigned i;

        if (n != 0)
            i_drain = expiry_instret();
        for (i = 0; i < n; i++) {
            const struct timer_fire_defer *f = &timer_fire_deferred[cpu][i];

            inject_timer_fire_stall(f->thp,
                                    f->wait_bound ? &f->wait_seq : NULL);
            timer_fire_deliver(f);
        }
        if (n != 0)
            timer_batch_done(cpu);
    }

    /* The three segments: the walk, from the lock to the recompute; the
     * recompute and the backlog flag; the delivery, from its first fire through
     * timer_batch_done, which clears the count under the wheel lock and gives
     * back the reservations owed, all with interrupts still off. The walk's own
     * lock entry and exit are in none of them.
     */
    if (nfires != 0) {
        uint64_t end = expiry_instret();
        uint64_t seq = __atomic_load_n(&expiry_rec.seq, __ATOMIC_RELAXED);

        __atomic_store_n(&expiry_rec.seq, seq + 1, __ATOMIC_RELAXED);
        __atomic_thread_fence(__ATOMIC_RELEASE);
        EXPIRY_REC_STORE(slots, slots);
        EXPIRY_REC_STORE(timers, timers);
        EXPIRY_REC_STORE(fires, nfires);
        EXPIRY_REC_STORE(capped, (uint32_t) capped);
        EXPIRY_REC_STORE(others, expiry_others);
        EXPIRY_REC_STORE(rb_slots, expiry_shape.slots);
        EXPIRY_REC_STORE(rb_entries, expiry_shape.entries);
        EXPIRY_REC_STORE(rb_lowers, expiry_shape.lowers);
        EXPIRY_REC_STORE(walk, i_recompute - i_walk);
        EXPIRY_REC_STORE(recompute, i_unlocked - i_recompute);
        EXPIRY_REC_STORE(drain, i_drain ? end - i_drain : 0);
        __atomic_store_n(&expiry_rec.seq, seq + 2, __ATOMIC_RELEASE);
    }

    if (!timer_ops_delayed && (queue_dead)) {
        /* timer_pending() must not run from this trap context. */
        timer_ops_delayed = 1;
    }
}

/* Free the timer queues retired by timer_expiry().
 *
 * With the wheel owned by a single lock, timers are always re-armed inline
 * during expiry, so there is no longer a pending re-arm list to process. The
 * only deferred work left is freeing the queue structs that timer_expiry
 * unchained into queue_dead — that _sfree must happen outside trap/expiry
 * context (it may free memory). Must NOT be called with timer_wheel_slock held.
 */
void rdecl timer_pending(void)
{
    struct timer_queue *queue;
    struct timer_queue *next;

    /* Claim before detaching, so a queue retired mid-sweep re-flags us. */
    timer_ops_delayed = 0;

    WHEEL_LOCK();
    queue = queue_dead;
    queue_dead = NULL;
    WHEEL_UNLOCK();

    while (queue) {
        next = queue->next;
        kill_queue(queue);
        queue = next;
    }
}

void rdecl timer_init(void)
{
    kspinlock_init(&timer_wheel_slock, LOCK_CLASS_TIMER, "timer_wheel_slock");
    tod_timers = new_queue(4, 0);
    tod_timers->flags = TQ_FLAG_TOD;
    mon_timers = new_queue(4, 0);
    mon_timers->next = tod_timers;
    queue_head = mon_timers;
}

/* Adopt a new slot resolution: in place when idle, else chain in a new queue.
 */
static void new_period(struct timer_queue **head, unsigned downshift)
{
    struct timer_queue *new;
    struct timer_queue *old;

    old = *head;
    if (old->downshift == downshift)
        return;
    if (old->num_active == 0)
        old->downshift = downshift;
    else if ((new = new_queue(old->mask + 1, downshift)) != NULL)
        ADD_IN_NEW_QUEUE(head, old, new);
}

/* After a clock-resolution change, pick a downshift so each slot spans about
 * one tick, so timer_expiry() usually examines only 1 or 2 slots. The icount
 * gate's timer rows (wheel_init in tests/userland/rt-latency/icount-gate.c)
 * repeat this rule and the four slots to place their deadlines; change them
 * together.
 */
void rdecl timer_period(void)
{
    unsigned long incr;
    unsigned downshift;

    downshift = 0;
    incr = SYSPAGE_ENTRY(qtime)->nsec_inc;
    do {
        ++downshift;
        incr >>= 1;
    } while (incr != 0);

    WHEEL_LOCK();
    new_period(&mon_timers, downshift);
    new_period(&tod_timers, downshift);
    WHEEL_UNLOCK();
}

/* The time left of a timer whose flags and itime the caller has read, so the
 * clock read can run outside the lock that guarded those reads.
 */
static void timer_left(unsigned flags,
                       const struct _itimer *itime,
                       struct _itimer *left)
{
    uint64_t curtime;

    if (!(flags & RTMUX_TI_ACTIVE)) {
        left->nsec = left->interval_nsec = 0;
        return;
    }

    left->interval_nsec = itime->interval_nsec;

    /* Compare, not a signed difference: a deadline over 2^63 ns ahead (a huge
     * relative time saturates at UINT64_MAX) is not past.
     */
    snap_time(&curtime, flags & RTMUX_TI_TOD_BASED);
    left->nsec = itime->nsec > curtime ? itime->nsec - curtime : 0;
}

/* 1 if firetime has passed; a relative wait of 0 counts as past. */
int rdecl timer_past(int clockid, int flags, uint64_t *firetime)
{
    uint64_t curtime;

    if (!(flags & TIMER_ABSTIME))
        return *firetime == 0;
    snap_time(&curtime, clockid != CLOCK_MONOTONIC);
    return *firetime < curtime;
}

/* Activate a timer. A past-deadline absolute timer fires at once (after the
 * unlocks) and is re-armed. defer captures that fire on this CPU instead of
 * delivering it; held, if set, is the caller's lock to release right after the
 * wheel lock, before delivery.
 *
 * Returns false when the timer was destroyed (timer_retire) and left off the
 * wheel.
 */
static bool timer_activate_impl(ktimer_t *tip,
                                thread_t *target,
                                int defer,
                                kspinlock_t *held)
{
    uint64_t tod;
    struct timer_fire_defer fire;
    bool fired = false;

    WHEEL_LOCK();

    /* A user timer destroyed since its settime looked at it stays off the
     * wheel: timer_retire set the mark under this lock, so either it sees the
     * timer queued here and takes it off, or this sees the mark.
     */
    if (__atomic_load_n(&tip->destroyed, __ATOMIC_RELAXED)) {
        WHEEL_UNLOCK();
        if (held)
            kspinlock_unlock(held);
        return false;
    }

#ifndef NDEBUG
    /* CRASHCHECK(tip->queue), naming the timer. crash_halt writes to the crash
     * buffer, so it never waits on the console lock with the wheel held.
     */
    if (tip->queue)
        crash_halt(
            "timer: activating %p, already queued on %p (flags 0x%x, "
            "itime %llu)",
            (void *) tip, (void *) tip->queue, (unsigned) tip->flags,
            (unsigned long long) tip->itime.nsec);
#endif
    if (tip->flags & RTMUX_TI_TARGET_PROCESS) {
        tip->thread = target;
        ++target->timer_target_count;
    }
    tip->flags |= RTMUX_TI_ACTIVE;

    if (tip->flags & RTMUX_TI_ABSOLUTE) {
        SNAP_TIME_INLINE(tod, tip->flags & RTMUX_TI_TOD_BASED);
        if (tip->itime.nsec <= tod) {
            /* Re-arm under the lock, deliver after it (see top of file). */
            timer_fire_record(&fire, tip);
            fired = true;
            timer_rearm(tip, FS_ACTIVATE);
        } else {
            timer_insert(tip);
        }
    } else {
        timer_insert(tip);
    }

    WHEEL_UNLOCK();
    if (held)
        kspinlock_unlock(held);

    if (fired) {
        if (defer) {
            /* See timeout_fire_pending. */
            unsigned cpu = get_cpunum();
            CRASHCHECK(timeout_fire_pending[cpu].valid);
            timeout_fire_pending[cpu].fire = fire;
            timeout_fire_pending[cpu].valid = 1;
        } else {
            timer_fire_deliver(&fire);
        }
    }
    return true;
}

/* Activate a timer whose own lock (tip->lock) the caller holds, and release
 * that lock. A past-deadline fire is delivered only after the release: the
 * delivery readies a thread under scheduler locks, which rank below
 * LOCK_CLASS_TIMER, so it must not run with a timer lock held.
 * Return value: false when the timer was destroyed and so not activated.
 */
bool rdecl timer_activate_unlock(ktimer_t *tip, thread_t *target)
{
    return timer_activate_impl(tip, target, 0, &tip->lock);
}

/* Deliver this CPU's deferred timeout fire, if any (see timeout_fire_pending).
 */
void rdecl timeout_deferred_fire(void)
{
    unsigned cpu = get_cpunum();

    if (timeout_fire_pending[cpu].valid) {
        struct timer_fire_defer fire = timeout_fire_pending[cpu].fire;

        timeout_fire_pending[cpu].valid = 0;

        /* The thread's wait may have been completed by another CPU between the
         * WAIT_PENDING clear and this drain (a real wake runs timeout_stop,
         * which clears TIMEOUT_ACTIVE): drop the fire at once. A later wait
         * that armed its timeout again is left alone by the wait the fire names
         * (timer_fire_deliver).
         */
        if (!(fire.thp->timeout_flags & RTMUX_FLG_TIMEOUT_ACTIVE))
            return;
        bool held = inject_deferred_fire_stall(fire.thp, fire.wait_seq);

        timer_fire_deliver(&fire);
        if (held)
            inject_deferred_fire_done();
    }
}

/* Take tip off the wheel; the caller holds timer_wheel_slock.
 *
 * Returns non-zero if the timer was active.
 */
static int timer_deactivate_locked(ktimer_t *tip)
{
    unsigned flags;
    struct timer_queue *queue;

    flags = tip->flags;
    /* Zero interval keeps timer_rearm() from re-inserting it. */
    tip->itime.interval_nsec = 0;
    queue = tip->queue;
    tip->queue = NULL;

    if (flags & RTMUX_TI_ACTIVE) {
        int was_next =
            timer_deadline_mono(tip) ==
            atomic_load_explicit(&cached_next_deadline, memory_order_relaxed);
        timer_drop_target(tip);
        tip->flags &= (uint8_t) ~RTMUX_TI_ACTIVE;
        CHECK_LINKAGES(tip);
        tip->link.next->link.prev = tip->link.prev;
        tip->link.prev->link.next = tip->link.next;
        CRASHCHECK(!queue);
        --queue->num_active;
        if (was_next)
            timer_recompute_deadline();
    }

    return flags & RTMUX_TI_ACTIVE;
}

int rdecl timer_deactivate(ktimer_t *tip)
{
    return timer_deactivate_remaining(tip, NULL);
}

/* Serialize the post-election check with every hand-over. A sibling that
 * already chose thp has credited it before unlocking. A later sibling reads
 * valid_thp after this lock release and sees the new election.
 */
bool rdecl timer_thread_has_targets(const thread_t *thp)
{
    WHEEL_LOCK();
    bool has_targets = thp->timer_target_count != 0;
    WHEEL_UNLOCK();
    return has_targets;
}

/* Pass on or stop a timer of prp whose thread thp is exiting.
 *
 * An active timer that targets thp, or any active one once prp has no active
 * thread left, goes to prp->valid_thp when it is a process timer and there is
 * one, and is deactivated otherwise. The wheel lock owns an armed timer's
 * flags, itime and target: the expiry reads them under it, and a settime takes
 * the timer off the wheel under it before it writes them, so the look and the
 * change here are one step against both, and a timer a settime is rearming is
 * not active and is left to that settime.
 *
 * valid_thp is stored under vec_slock and read here under the wheel lock. A
 * thread read as heir walks the timers itself after it hands valid_thp on, and
 * that walk takes the wheel lock for this timer after this one drops it, so it
 * finds the timer passed to it. One whose hand-over came before this read has
 * stored its heir by then (its walk took this lock since), so the read sees
 * that heir instead. The caller holds tip (timer_hold).
 */
void rdecl timer_exit_handover(ktimer_t *tip,
                               process_t *prp,
                               const thread_t *thp)
{
    WHEEL_LOCK();
    if (tip->queue &&
        (tip->thread == thp ||
         __atomic_load_n(&prp->num_active_threads, __ATOMIC_ACQUIRE) == 0)) {
        thread_t *heir = __atomic_load_n(&prp->valid_thp, __ATOMIC_ACQUIRE);

        if ((tip->flags & RTMUX_TI_TARGET_PROCESS) && heir) {
            timer_drop_target(tip);
            tip->thread = heir;
            ++heir->timer_target_count;
        } else {
            (void) timer_deactivate_locked(tip);
        }
    }
    WHEEL_UNLOCK();
}

/* Read a user timer's time left and take it off the wheel, in one hold of the
 * wheel lock. The expiry (timer_rearm) and timer_retire write the fields the
 * time left is read from under that lock alone, so a caller holding only
 * tip->lock must not read them outside it. Only those fields are copied under
 * the lock; the clock read and the arithmetic run after it. left may be NULL.
 * Returns non-zero if the timer was active.
 */
int rdecl timer_deactivate_remaining(ktimer_t *tip, struct _itimer *left)
{
    struct _itimer itime;
    unsigned flags;
    int was_active;

    WHEEL_LOCK();
    flags = tip->flags;
    itime = tip->itime;
    was_active = timer_deactivate_locked(tip);
    WHEEL_UNLOCK();
    if (left)
        timer_left(flags, &itime, left);
    return was_active;
}

/* Snapshot a user timer's flags, times and time left in one hold of the wheel
 * lock, for the same reason as timer_deactivate_remaining.
 */
void rdecl timer_snapshot(ktimer_t *tip,
                          uint32_t *flags,
                          struct _itimer *itime,
                          struct _itimer *left)
{
    WHEEL_LOCK();
    *flags = tip->flags;
    *itime = tip->itime;
    WHEEL_UNLOCK();
    timer_left(*flags, itime, left);
}

/* Mark a user timer destroyed and take it off the wheel for good, in one hold
 * of the wheel lock: an activation that has not yet run (a settime holding the
 * timer) leaves it off, and an expiry that runs after a lookup saw the mark
 * finds it gone, so it is not fired again. A fire an expiry or activation
 * recorded before the retirement is held by value and may still be delivered
 * after it.
 */
void rdecl timer_retire(ktimer_t *tip)
{
    WHEEL_LOCK();

    /* Off the wheel, a settime holding the timer may be writing its fields;
     * leave them alone (its activation sees the mark).
     */
    if (tip->queue)
        (void) timer_deactivate_locked(tip);
    __atomic_store_n(&tip->destroyed, 1, __ATOMIC_RELEASE);
    WHEEL_UNLOCK();
}

ktimer_t *rdecl timer_alloc(process_t *prp)
{
    ktimer_t *tip = object_alloc(prp, &timer_souls);
    if (tip) {
        /* Recycled storage: the previous owner's lock state is meaningless. */
        kspinlock_init(&tip->lock, LOCK_CLASS_TIMER, "ktimer_t.lock");

        /* Set explicitly rather than relying on allocator clearing: nresv gates
         * an object_unreserve on every destroy/create-failure path, so a stale
         * bit from a recycled soul would double-release a reservation.
         */
        tip->nresv = 0;
        tip->wait_bound = 0;
        tip->destroyed = 0;
        tip->refs = 1;
    }
    return tip;
}

/* Free a deactivated timer object. */
void rdecl timer_free(process_t *prp, ktimer_t *tip)
{
    /* Barrier: a timer_expiry mid-walk on another hart has finished (it holds
     * the lock across the walk), and a new one cannot see this deactivated
     * timer. Its post-unlock drain holds fires by value, never tip.
     */
    bool owed = false;

    WHEEL_LOCK();
    if (tip->nresv && timer_fire_deferred_n[boot_cpunum] != 0) {
        timer_unreserve_owed++; /* the batch's end gives it back */
        owed = true;
    }
    WHEEL_UNLOCK();

    CRASHCHECK(tip->queue);
#ifndef NDEBUG
    /* A settime of this timer is still inside its own lock: it would write the
     * freed timer and put it on the wheel.
     */
    if (tip->lock.owner_hart != 0xFF)
        crash_halt("timer: freeing %p while hart %u holds its lock",
                   (void *) tip, (unsigned) tip->lock.owner_hart);
#endif

    /* The create-time reservation goes back now, unless a batch was pending
     * (timer_unreserve_owed).
     */
    if (tip->nresv && !owed)
        object_unreserve(&notification_souls);
    object_free(prp, &timer_souls, tip);
}

/* Rebuild the cached earliest deadline after a TOD step, which moves every TOD
 * timer's monotonic deadline, and have the boot CPU reprogram for it. Only a
 * fire or the earliest timer's removal rebuilds it otherwise, and an idle boot
 * CPU sleeps to it (up to the idle cap), so a stale value delays every timer.
 */
void rdecl timer_deadline_refresh(void)
{
    WHEEL_LOCK();
    timer_recompute_deadline();
    WHEEL_UNLOCK();
    timer_kick_boot_clock();
}

/* Arm thp's timeout timer for its current blocking state. */
static void timeout_start_impl(thread_t *thp, int defer)
{
    /* A notification forwarded over the remote IPC service waits for the
     * service's answer in STATE_NET_REPLY, which no timeout bit names: the
     * caller's REPLY timeout bounds it, as it bounds any other send's reply.
     */
    unsigned state =
        thp->state == STATE_NET_REPLY ? STATE_REPLY : (unsigned) thp->state;

    if (thp->timeout && (thp->timeout_flags & (1U << state))) {
        switch (thp->state) {
        case STATE_WAITPAGE:
        case STATE_STACK:
        case STATE_WAITCTX:
            /* Not kernel-call states: no timeout. */
            break;
        default:
            /* May be called twice for one wait (block_and_ready, then block).
             */
            inject_timeout_start_stall(thp);
            if (!(thp->timeout_flags & RTMUX_FLG_TIMEOUT_ACTIVE)) {
                thp->timeout_flags |= RTMUX_FLG_TIMEOUT_ACTIVE;

                /* The timer is for the wait thp is in now: every wake that ends
                 * it counts wake_seq and stops the timer (ready,
                 * block_and_ready), and a wait it spans unwoken (SEND into
                 * REPLY) keeps the count. Bind the fire to it.
                 */
                thp->timeout->wait_seq = thread_wake_seq(thp);
                thp->timeout->wait_bound = 1;

                /* Mid-transition into an IPC/join wait (WAIT_PENDING): an
                 * inline fire would have force_ready spin on the thread's own
                 * bit forever. Defer it (see timeout_fire_pending).
                 */
                if (thp->internal_flags & RTMUX_ITF_WAIT_PENDING)
                    defer = 1;
                (void) timer_activate_impl(thp->timeout, thp, defer, NULL);
            }
            break;
        }
    }
}

void rdecl timeout_start(thread_t *thp)
{
    timeout_start_impl(thp, 0);
}

/* Like timeout_start(), but defers a past-deadline fire: the caller must call
 * timeout_deferred_fire() after dropping its lock (see timeout_fire_pending).
 */
void rdecl timeout_start_deferred(thread_t *thp)
{
    timeout_start_impl(thp, 1);
}

/* Cancel thp's timeout; a nanosleep records the time left. */
void rdecl timeout_stop(thread_t *thp)
{
    ktimer_t *tip;

    switch (thp->state) {
    case STATE_WAITPAGE:
    case STATE_STACK:
    case STATE_WAITCTX:
        /* Not kernel-call states: no timeout. */
        break;
    default:
        if (thp->timeout_flags & RTMUX_FLG_TIMEOUT_ACTIVE) {
            tip = thp->timeout;
            if (!tip)
                crash();

            struct _itimer *left = NULL;

            if (thp->state == STATE_NANOSLEEP) {
                atomic_or(&thp->flags, RTMUX_FLG_THR_NANOSLEEP);
                /* Interrupted: save the time unslept. */
                if (KSTATUS(thp) != 0) {
                    left = &thp->args.to.left;
                } else {
                    thp->args.to.left.nsec = 0;
                }
            }

            /* The expiry writes flags and itime under the wheel lock alone, so
             * the time left is read in the deactivation's hold of it.
             */
            (void) timer_deactivate_remaining(tip, left);
        }
        thp->timeout_flags = 0;
        break;
    }
}
