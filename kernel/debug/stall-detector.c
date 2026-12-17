/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * Scheduler-progress watchdog (CONFIG_STALL_DETECTOR). Roottask's heartbeat
 * thread bumps heartbeat_seq, which it can do only if it is dispatched; this
 * runs from every hart's timer IRQ, before the in_kernel_context() bailout, and
 * dumps every thread's state once if the counter stays still for
 * HEARTBEAT_STALL_NSEC after the first beat. Detection keys on the counter,
 * never on console output. The polling path is lock-free; one CPU wins the
 * "fired" CAS and runs stall_dump().
 *
 * A roottask thread waiting on a wedged server does not stop the heartbeat, so
 * the boot hart also scans pid 1's threads each STALL_SCAN_NSEC and prints a
 * "liveness:" line for each blocked on another party too long.
 */

#include <core/globals.h>
#include <stdatomic.h>

#ifdef CONFIG_STALL_DETECTOR

/* About three missed 5 s beats. Measured in wall-clock time (qtimeptr->nsec,
 * advanced by the boot CPU alone), not ticks: every hart ticks, so a tick count
 * would fire N times early. If the boot CPU wedges, nsec freezes and this goes
 * blind; hartwatch covers that case.
 */
#define HEARTBEAT_STALL_NSEC (15ULL * 1000000000ULL)

/* A roottask thread blocked on another party this long is named. */
#define STALL_WAIT_TIMEOUT_NSEC (5ULL * 1000000000ULL)

/* Period of the roottask wait scan. */
#define STALL_SCAN_NSEC (1ULL * 1000000000ULL)

/* Records per scan (on the trap stack); the rest are named by the next scan. */
#define STALL_WAIT_MAX 8U

/* Console-lock attempts before a "liveness:" line is parked. */
#define STALL_WAIT_LOCK_RETRIES 20000U

/* Bumped by kext_heartbeat from roottask's heartbeat thread. */
extern volatile unsigned heartbeat_seq;

static unsigned prev_hb_seq;  /* last heartbeat_seq we observed       */
static int hb_seen;           /* set once the heartbeat first beats   */
static uint64_t last_hb_nsec; /* qtimeptr->nsec when it last advanced */
static atomic_int fired;      /* dump claimed (one CPU wins)        */

static const char *state_name(unsigned s)
{
    static const char *const names[STATE_MAX] = {
        [STATE_DEAD] = "DEAD",          [STATE_RUNNING] = "RUN",
        [STATE_READY] = "RDY",          [STATE_STOPPED] = "STOP",
        [STATE_SEND] = "SEND",          [STATE_RECEIVE] = "RECV",
        [STATE_REPLY] = "REPLY",        [STATE_STACK] = "STACK",
        [STATE_WAITTHREAD] = "WAITTHR", [STATE_WAITPAGE] = "WAITPG",
        [STATE_SIGSUSPEND] = "SIGSUSP", [STATE_SIGWAITINFO] = "SIGWAIT",
        [STATE_NANOSLEEP] = "NSLEEP",   [STATE_MUTEX] = "MUTEX",
        [STATE_CONDVAR] = "CONDVAR",    [STATE_JOIN] = "JOIN",
        [STATE_INTR] = "INTR",          [STATE_SEM] = "SEM",
        [STATE_WAITCTX] = "WAITCTX",
    };

    return s < STATE_MAX && names[s] ? names[s] : "???";
}

/* One waiter copied out of the thread under the RCU read sections. */
struct stall_wait {
    int pid;
    int tid;
    unsigned state;
    uint64_t dur_ns;
    int chid;  /* SEND/REPLY: channel being waited on, else -1 */
    void *obj; /* other states: the wait object, for the log only */
};

static uint64_t next_scan_nsec; /* boot hart only */

/* States in which a thread waits on another party. RECEIVE (a server waiting
 * for work) and the sleeps are idle by design and never reported.
 */
static int waits_on_party(unsigned s)
{
    return s == STATE_SEND || s == STATE_REPLY || s == STATE_MUTEX ||
           s == STATE_CONDVAR || s == STATE_SEM || s == STATE_JOIN;
}

/* Name roottask threads blocked on another party too long. Boot hart's timer
 * tick only, lock-free.
 *
 * Concurrency rule. tthread_rcu, process_rcu and connobj_rcu read sections keep
 * pid 1, its threads and the connect_t/channel_t behind blocked_on alive. No
 * lock is taken (the interrupted code may hold vec_slock): the vector is read
 * in vector_add()'s publish order, nentries before the array pointer. A growing
 * vector frees its old array at once, so a straddling scan may read the freed
 * copy; the heap stays mapped and holds the same pointers. state and
 * timestamp_last_block are re-read before blocked_on is typed and after the
 * copy; a thread that moved on is skipped. stall_reported_ts is written only
 * here. The period uses arch_timer_now_ns(), the clock stall_next_deadline()
 * hands the idle timer.
 */
static void stall_scan_roottask_waiters(void)
{
    struct stall_wait rec[STALL_WAIT_MAX];
    unsigned nrec = 0;
    unsigned nthreads;
    unsigned i;
    uint64_t now;
    process_t *prp;
    void **tvec;

    now = arch_timer_now_ns(qtimeptr);
    if (now == (uint64_t) -1 || now < next_scan_nsec)
        return;
    next_scan_nsec = now + STALL_SCAN_NSEC;

    rcu_read_lock(&tthread_rcu);
    rcu_read_lock(&connobj_rcu);
    prp = lookup_pid_rcu(1); /* opens the process_rcu read section */
    if (prp) {
        nthreads = __atomic_load_n(&prp->threads.nentries, __ATOMIC_ACQUIRE);
        tvec = rcu_dereference(prp->threads.vector);
        for (i = 0; tvec && i < nthreads && nrec < STALL_WAIT_MAX; i++) {
            thread_t *thp = tvec[i];
            unsigned state;
            uint64_t ts;
            struct stall_wait *w = &rec[nrec];

            if (!thp || ((uintptr_t) thp & 3))
                continue; /* free slot, or destroyed and not yet joined */
            state = thp->state;
            ts = thp->timestamp_last_block;
            if (!waits_on_party(state) || !ts || now <= ts ||
                now - ts <= STALL_WAIT_TIMEOUT_NSEC ||
                ts == thp->stall_reported_ts)
                continue;

            /* Still its hart's current thread: the stamp is the previous
             * block's until the switch (sched_account_switch) restamps it.
             */
            {
                unsigned cpu = __atomic_load_n(&thp->runcpu, __ATOMIC_RELAXED);

                if (cpu < CONFIG_PROCESSORS_MAX &&
                    __atomic_load_n(&pcpu_array[cpu].pc_curthread,
                                    __ATOMIC_ACQUIRE) == thp)
                    continue;
            }
            w->pid = prp->pid;
            w->tid = (int) thp->tid;
            w->state = state;
            w->dur_ns = now - ts;
            w->chid = -1;
            w->obj = thp->blocked_on;

            /* blocked_on is a connect_t only in SEND/REPLY, and both change
             * without a lock: confirm the wait before typing it and after.
             */
            __atomic_thread_fence(__ATOMIC_ACQUIRE);
            if (thp->state != state || thp->timestamp_last_block != ts)
                continue;
            if ((state == STATE_SEND || state == STATE_REPLY) && w->obj) {
                channel_t *chp = ((connect_t *) w->obj)->channel;

                if (chp)
                    w->chid = (int) chp->chid;
                __atomic_thread_fence(__ATOMIC_ACQUIRE);
                if (thp->state != state || thp->timestamp_last_block != ts)
                    continue;
            }
            thp->stall_reported_ts = ts;
            nrec++;
        }
    }
    rcu_read_unlock(&process_rcu);
    rcu_read_unlock(&connobj_rcu);
    rcu_read_unlock(&tthread_rcu);

    for (i = 0; i < nrec; i++) {
        unsigned long ms = (unsigned long) (rec[i].dur_ns / 1000000ULL);

        if (rec[i].chid >= 0)
            kprintf_bounded(STALL_WAIT_LOCK_RETRIES,
                            "liveness: pid %d tid %d %s %lums chid=%d\n",
                            rec[i].pid, rec[i].tid, state_name(rec[i].state),
                            ms, rec[i].chid);
        else
            kprintf_bounded(STALL_WAIT_LOCK_RETRIES,
                            "liveness: pid %d tid %d %s %lums obj=%p\n",
                            rec[i].pid, rec[i].tid, state_name(rec[i].state),
                            ms, rec[i].obj);
    }
}

/* Print inkernel, each CPU's active thread, and every thread's state. */
static void stall_dump(void)
{
    unsigned cpu;
    unsigned pidx;
    extern volatile unsigned inkernel;
    extern atomic_uint kprintf_slock;
    unsigned ik = inkernel;

    /* Force-release the kprintf lock: a CPU wedged mid-print would otherwise
     * hang the dump itself.
     */
    atomic_store_explicit(&kprintf_slock, 0, memory_order_release);

    kprintf("\n!!! STALL DETECTED: roottask heartbeat silent for ~%u s !!!\n",
            (unsigned) (HEARTBEAT_STALL_NSEC / 1000000000ULL));
    kprintf("-- inkernel=%x (now=%u, lock=%u, owner_cpu=%u, intrmask=%u) --\n",
            ik, !!(ik & INKERNEL_NOW),
            !!(ik & (INKERNEL_NOW >> 1)), /* INKERNEL_LOCK adjacent bit */
            (ik >> 24) & 0xff, ik & 0xff);

    uint64_t online = cpu_online_snapshot();
    kprintf("-- Per-CPU active thread --\n");
    for (cpu = 0; cpu < num_processors; cpu++) {
        thread_t *thp;

        if (!cpu_in_mask(online, cpu))
            continue;
        thp = get_active_thread(cpu);
        if (!thp) {
            kprintf("  cpu%u: <none>\n", cpu);
            continue;
        }
        kprintf(
            "  cpu%u: pid=%d tid=%d state=%s(%d) pri=%d runcpu=%u "
            "flags=%x syscall=%d pc=%lx ra=%lx sp=%lx "
            "blocked_on=%p proc=%s\n",
            cpu, thp->process ? thp->process->pid : -1, thp->tid,
            state_name(thp->state), thp->state, thp->priority, thp->runcpu,
            thp->flags, thp->syscall, (unsigned long) thp->reg.pc,
            (unsigned long) thp->reg.gpr[1], /* x1 = ra */
            (unsigned long) thp->reg.gpr[2], /* x2 = sp */
            thp->blocked_on, "?");
    }

    kprintf("-- All processes & threads --\n");
    for (pidx = 1; pidx < process_vector.nentries; pidx++) {
        process_t *prp;
        unsigned tid;

        if (!VECP(prp, &process_vector, pidx))
            continue;

        kprintf(" pid=%d name=%s flags=%x nthreads=%u\n", prp->pid, "?",
                prp->flags, prp->threads.nentries);

        for (tid = 0; tid < prp->threads.nentries; tid++) {
            thread_t *thp;
            if (!VECP(thp, &prp->threads, tid))
                continue;
            kprintf(
                "   tid=%u state=%s(%d) pri=%d runcpu=%u "
                "flags=%x syscall=%d blocked_on=%p\n",
                thp->tid, state_name(thp->state), thp->state, thp->priority,
                thp->runcpu, thp->flags, thp->syscall, thp->blocked_on);
        }
    }
    kprintf("!!! END STALL DUMP !!!\n");
}

/* Deadline the boot hart's idle timer must not sleep past: the next wait scan.
 * Every wake also runs the heartbeat check.
 */
uint64_t stall_next_deadline(void)
{
    return next_scan_nsec;
}

/* From any CPU's clock_handler, before the in_kernel_context() bailout. */
void stall_detector_tick(void)
{
    unsigned hb;
    uint64_t now;

    now = qtimeptr->nsec; /* monotonic since-boot ns (boot CPU)  */
    if (get_cpunum() == boot_cpunum)
        stall_scan_roottask_waiters();

    if (fired)
        return;

    hb = heartbeat_seq;
    if (hb != prev_hb_seq) {
        prev_hb_seq = hb;
        hb_seen = 1;
        last_hb_nsec = now;
        return;
    }

    if (!hb_seen)
        return; /* roottask not beating yet (early boot) */

    if (now - last_hb_nsec < HEARTBEAT_STALL_NSEC)
        return;

    int expected = 0;
    if (atomic_compare_exchange_strong_explicit(
            &fired, &expected, 1, memory_order_acq_rel, memory_order_acquire))
        stall_dump();
}

#endif /* CONFIG_STALL_DETECTOR */
