/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <core/globals.h>
#include <cpu-inline.h> /* r_satp() — diagnostic */


/* Start the kernel threads and hand off to roottask.
 *
 * Normalizes per-CPU clock-cycle offsets, starts the clock, transiently binds
 * to ROOTTASK_PID so the I/O service framework accepts _IO_MMAP messages from
 * roottask, then launches roottask. Runs as the boot CPU's idle thread; if
 * ksys_start_roottask returns, control falls through to the WFI loop in idle().
 * Parameters:
 *   dummy : unused
 * Return value: always NULL.
 */
static void *start_kernel_threads(void *dummy)
{
#if CONFIG_PROCESSORS_MAX > 1
    int i;
    uint64_t min_cycle = ULLONG_MAX;

    {
        for (i = 0; i < num_processors; i++) {
            unsigned h = (unsigned) i;
            if (pcpu_array[h].pc_clockcycles_offset < min_cycle)
                min_cycle = pcpu_array[h].pc_clockcycles_offset;
        }
        for (i = 0; i < num_processors; i++) {
            pcpu_array[i].pc_clockcycles_offset -= min_cycle;
        }
    }
#endif
    clock_start(RTMUX_TICKSIZE_DEFAULT);

    /* Bind to ROOTTASK_PID so the I/O service framework recognizes _IO_MMAP
     * messages from roottask (pid 1). Then unbind.
     *
     * process_bind itself lives in roottask, not in the kernel. From kernel
     * context we hit the body directly: it's a kernel-internal function
     * reachable via the slot-2 dispatch table, but here we're already inside
     * the kernel, so call straight through.
     */
    {
        extern void kext_process_bind(void *data);
        pid_t pid = ROOTTASK_PID;
        kext_process_bind(&pid);
        pid = 0;
        kext_process_bind(&pid);
    }

    ksys_start_roottask();

    /* In the real system, start_kernel_threads runs in its own thread and
     * destroys itself here. In our single-thread bring-up, we must NOT destroy
     * the only thread. If ksys_start_roottask returns (e.g. roottask_main's
     * message_start failed), fall through to the WFI loop in idle().
     */
    return NULL;
}

/* kernel_thread_exit_fallback — default __exitfunc for threads whose TLS was
 * not set up with a user-space exit hook (typically __my_thread_exit from
 * libc).
 *
 * Idle threads are the canonical case: objects.c creates them with a zeroed
 * TLS, never calls pthread_create on their behalf, and consequently __exitfunc
 * stays NULL. Any child thread that later inherits __exitfunc from valid_thp
 * (see thread_specret in lifecycle.c) would inherit NULL too, and when such a
 * child's top-level entry function returns it dereferences ra=0, causing a
 * silent pc=0 fetch fault.
 *
 * Pointing the idle thread's __exitfunc at this routine turns that silent crash
 * into a diagnostic one: any thread reaching this path is a bug (entry function
 * shouldn't return without going through __my_thread_exit), so we log who got
 * here and halt.
 */
void __attribute__((noreturn)) kernel_thread_exit_fallback(void *arg)
{
    unsigned cpu = get_cpunum();
    thread_t *act = get_active_thread(cpu);

    kprintf(
        "FATAL: thread exited without __exitfunc set "
        "(arg=%p cpu=%u tid=%d pid=%d)\n",
        arg, cpu, act ? (int) act->tid : -1,
        (act && act->process) ? (int) act->process->pid : -1);
    crash();

    /* crash_halt is not annotated noreturn; loop forever to satisfy the
     * compiler's noreturn analysis.
     */
    for (;;)
        __asm__ volatile("wfi" ::: "memory");
}

struct idle_stack {
    uint64_t stack[(IDLE_STACK_NBYTES + sizeof(struct _thread_local_storage)) /
                   sizeof(uint64_t)];
};

/* idle_unlink_ready — unlink one READY thread from its dispatch queue, clearing
 * the priority bit when the level empties. Caller holds the dpp lock.
 *
 * Returns 1 if the thread was unlinked, 0 if it was no longer at the expected
 * queue position (lost a race) or is still current on another hart.
 */
static int idle_unlink_ready(kdispatch_t *dpp, thread_t *thp, unsigned cpu)
{
    LINK3_HDR *queue = &DISPATCH_LST(dpp, thp->qprio);

    /* Leave a thread another hart still has current (thread_current_elsewhere):
     * that hart has not switched away from it yet.
     */
    if (thread_current_elsewhere(thp, cpu))
        return 0;
    dispatch_owner_pick(thp, __builtin_return_address(0));

    if (!thp->link3_link.prev) {
        if (queue->head != &thp->link3_link)
            return 0;
        thp->link3_link.prev = &queue->head;
    }

    DISPATCH_UNLINK(dpp, thp);
    return 1;
}

/* idle_pick_thread — find a READY thread on the dispatch queue for the given
 * CPU. Called from cpu_idle() in the full-scheduler path.
 * Returns NULL if nothing available.
 *
 * Locking: each per-CPU dispatch instance carries its own kspinlock, which
 * guards the kdispatch_t bitmap/lists and the thp->state field, matching
 * ready_default / block / unready / block_and_ready_default in dispatch.c. The
 * picked thread is marked STATE_RUNNING and runcpu=cpu under the lock so that
 * concurrent ready_default/resched_default on other CPUs cannot re-enqueue or
 * migrate it after we've pulled it from the queue.
 *
 * cpu_idle keeps SIE off outside its wfi window, so the locks are taken with
 * the irqsave pair. A plain outermost unlock would turn SIE back on: an
 * IPI_RESCHED for a thread readied onto this hart after the local scan was then
 * taken and cleared here, the remote scans found nothing, and cpu_idle slept in
 * wfi on the queued thread until the IDLE_MAX_SLEEP_NS backstop
 * (nanosleep_1ns_storm lost about one wakeup in 30 that way). With SIE left off
 * the IPI stays pending and wakes the wfi.
 *
 * The lock window ends inside this function — the dispatch lock is a leaf
 * spinlock and cannot straddle a context switch. The per-CPU bookkeeping
 * (set_active_thread, actives_prp) stays in cpu_idle() after this returns;
 * those slots are single-writer (this CPU only) and need no lock.
 */
thread_t *idle_pick_thread(unsigned cpu)
{
    kdispatch_t *dpp;
    thread_t *thp;
    unsigned long sie;

    /* Boot-once gates — set before APs come up, never cleared. */
    if (!smp_dispatch_enabled || !kernel_threads_prp)
        return NULL;

    /* Each per-CPU dispatch has its own kspinlock. Phase 1: lock LOCAL_DPP,
     * scan this CPU's queue. Phase 2: drop LOCAL_DPP, then for each remote hart
     * lock that
     *          hart's dpp, scan/steal, unlock.  Holding only one
     *          dpp lock at a time avoids ABBA across harts (lock
     *          allows multiple same-class locks but does not enforce
     *          order — so we don't risk overlap by construction).
     * Phase 3: orphan-scan fallback under LOCAL_DPP.
     */
    sie = kspinlock_lock_irqsave(&LOCAL_DPP->lock);
    dpp = pcpu_array[cpu].pc_dispatch;
    for (int pri = NUM_PRI - 1; pri >= 0; pri--) {
        if (!DISPATCH_ISSET(dpp, pri))
            continue;
        for (thp = DISPATCH_THP(dpp, pri); thp;
             thp = link3_to_thread(thp->link3_link.next)) {
            if (thp->state == STATE_READY &&
                (thp->runmask & (1u << cpu)) == 0) {
                if (!idle_unlink_ready(dpp, thp, cpu))
                    continue;
                thp->state = STATE_RUNNING;
                thp->runcpu = cpu;
                kspinlock_unlock_irqrestore(&LOCAL_DPP->lock, sie);
                return thp;
            }
        }
    }
    kspinlock_unlock_irqrestore(&LOCAL_DPP->lock, sie);

    /* Phase 2: try to steal from remote harts (each lock taken independently,
     * no nested holds).
     */
    for (int outer = 0; outer < (int) num_processors; outer++) {
        unsigned src_cpu = (unsigned) outer;

        /* Not cpu_online(): see the balance loop in kernel/sched/dispatch.c, a
         * dropped CPU's queue is drained from here.
         */
        if (src_cpu == cpu)
            continue;
        dpp = pcpu_array[src_cpu].pc_dispatch;
        if (!dpp || !DISPATCH_ANY(dpp))
            continue; /* empty: not worth its lock (DISPATCH_ANY) */
        if (!DISPATCH_HINT_MAY_STEAL(dpp, src_cpu, cpu, -1))
            continue; /* no queued thread may run here (steal hints) */
        sie = kspinlock_lock_irqsave(&dpp->lock);
        inject_note_empty_steal_lock(dpp);

        /* Recheck under the lock; a walk that takes nothing has seen every
         * queued thread, so it leaves exact hints behind.
         */
        uint32_t harts = 0;
        bool settled = true;
        for (int pri = NUM_PRI - 1; pri >= 0; pri--) {
            if (!DISPATCH_ISSET(dpp, pri))
                continue;
            for (thp = DISPATCH_THP(dpp, pri); thp;
                 thp = link3_to_thread(thp->link3_link.next)) {
                harts |= ~thp->runmask;
                if ((thp->runmask & (1u << cpu)) == 0) {
                    if (thp->state != STATE_READY ||
                        !idle_unlink_ready(dpp, thp, cpu)) {
                        settled = false;
                        continue;
                    }
                    /* Migrate ownership to this CPU's instance. */
                    thp->dpp = pcpu_array[cpu].pc_dispatch;
                    thp->state = STATE_RUNNING;
                    thp->runcpu = cpu;
                    kspinlock_unlock_irqrestore(&dpp->lock, sie);
                    return thp;
                }
            }
        }
        DISPATCH_HINT_FUTILE(dpp, src_cpu, cpu, -1, true, harts, settled);
        kspinlock_unlock_irqrestore(&dpp->lock, sie);
        inject_note_futile_steal_lock(INJECT_STEAL_IDLE, src_cpu);
    }

    /* Phase 3: orphan-scan fallback. The scan reads the thread vector without
     * its lock, as an RCU-sched reader: a grow replaces the slot array and
     * frees the old one after a grace period (vector_retire). The idle loop
     * runs with in_kcall at 0, which rcu_sched_synchronize takes for a
     * quiescent hart, so open a read section for the scan; the dispatch lock
     * held here does not hold the array.
     */
    sie = kspinlock_lock_irqsave(&LOCAL_DPP->lock);
    rcu_sched_reader_enter();
    thp = NULL;

    /* One size and one array for the whole walk, read as vector_lookup reads
     * them; a slot with a flag bit (free, or a thread being destroyed) is
     * skipped as a lookup would miss it.
     */
    unsigned nslots = __atomic_load_n(&kernel_threads_prp->threads.nentries,
                                      __ATOMIC_ACQUIRE);
    void **slots = rcu_dereference(kernel_threads_prp->threads.vector);

    for (unsigned t = 0; t < nslots; t++) {
        thread_t *cand = __atomic_load_n(&slots[t], __ATOMIC_RELAXED);

        if ((uintptr_t) cand & 3)
            continue;
        if (cand && cand->state == STATE_READY &&
            (cand->runmask & (1u << cpu)) == 0 &&
            !thread_current_elsewhere(cand, cpu)) {
            cand->dpp = pcpu_array[cpu].pc_dispatch;
            cand->state = STATE_RUNNING;
            cand->runcpu = cpu;
            thp = cand;
            break;
        }
    }
    rcu_sched_reader_exit();
    kspinlock_unlock_irqrestore(&LOCAL_DPP->lock, sie);
    return thp;
}

/* Boot CPU idle-thread entry point.
 *
 * Marks this CPU alive, starts the kernel threads (and roottask), then enters
 * cpu_idle() to dispatch ready threads / WFI when idle.
 */
void idle(void)
{
    unsigned cpu;

    cpu = get_cpunum();
    __atomic_or_fetch(&online_cpu_mask, 1ULL << cpu, __ATOMIC_RELEASE);
    __atomic_store_n(&pcpu_array[cpu].pc_alive, true, __ATOMIC_RELEASE);

    start_kernel_threads(NULL);

    /* idle() runs as the boot CPU's idle-thread entry function in S-mode. We're
     * already past the boot stamp/balance dance: setup.c bumped in_kcall,
     * ksys_start() tail-called kernel_exit() which decremented it to 0 before
     * __kernel_restore dispatched us. By the time idle()'s body runs, in_kcall
     * == 0 — same starting point as APs entering cpu_idle directly.
     *
     * message_start uses POOL_FLAG_RESERVE and returns; the boot thread enters
     * cpu_idle to dispatch pool threads.
     */
    cpu_idle(cpu);
}
