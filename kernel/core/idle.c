/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <core/globals.h>
#include <cpu-inline.h> /* r_satp() — diagnostic */

/* Normalize per-CPU cycle offsets, start the clock and launch roottask. Runs on
 * the boot CPU's idle thread, which must not destroy itself afterwards.
 */
static void *start_kernel_threads(void *dummy)
{
#if CONFIG_PROCESSORS_MAX > 1
    uint64_t min_cycle = ULLONG_MAX;

    for (unsigned i = 0; i < num_processors; i++)
        if (pcpu_array[i].pc_clockcycles_offset < min_cycle)
            min_cycle = pcpu_array[i].pc_clockcycles_offset;
    for (unsigned i = 0; i < num_processors; i++)
        pcpu_array[i].pc_clockcycles_offset -= min_cycle;
#endif
    clock_start(RTMUX_TICKSIZE_DEFAULT);

    /* Bind to ROOTTASK_PID and back so the I/O service framework recognizes
     * _IO_MMAP messages from roottask.
     */
    {
        pid_t pid = ROOTTASK_PID;
        kext_process_bind(&pid);
        pid = 0;
        kext_process_bind(&pid);
    }

    ksys_start_roottask();
    return NULL;
}

/* Default __exitfunc for threads with no user exit hook (idle threads have a
 * zeroed TLS): a return from the entry function is a bug, so report it rather
 * than fetch from pc=0.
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

    /* crash() is not noreturn. */
    for (;;)
        __asm__ volatile("wfi" ::: "memory");
}

/* Unlink a READY thread from its dispatch queue; caller holds the dpp lock.
 * Returns 0 if it lost a race for its queue position or is still current on
 * another hart (which has not switched away from it yet).
 */
static int idle_unlink_ready(kdispatch_t *dpp, thread_t *thp, unsigned cpu)
{
    LINK3_HDR *queue = &DISPATCH_LST(dpp, thp->qprio);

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

/* The priority a walk of dpp starts at, or -1 when it is empty, for which
 * DISPATCH_HIGHEST_PRI() has no answer. Caller holds the dpp lock.
 */
static inline int idle_walk_start(const kdispatch_t *dpp)
{
    return DISPATCH_ANY(dpp) ? (int) DISPATCH_HIGHEST_PRI(dpp) : -1;
}

/* Find a READY thread for cpu, or NULL; called from cpu_idle().
 *
 * Each dpp lock guards its bitmap/lists and thp->state. The picked thread is
 * marked RUNNING on cpu under the lock so no other hart can re-enqueue or
 * migrate it.
 *
 * cpu_idle keeps SIE off outside its wfi window, so use the irqsave pair: a
 * plain unlock would turn SIE on, and an IPI_RESCHED for a thread readied here
 * after the local scan would be taken and lost, leaving cpu_idle in wfi until
 * the IDLE_MAX_SLEEP_NS backstop. With SIE off the IPI stays pending.
 *
 * The leaf dispatch lock never straddles the switch; cpu_idle() does the
 * single-writer per-CPU bookkeeping after this returns.
 */
thread_t *idle_pick_thread(unsigned cpu)
{
    kdispatch_t *dpp;
    thread_t *thp;
    unsigned long sie;

    /* Boot-once gates, never cleared. */
    if (!smp_dispatch_enabled || !kernel_threads_prp)
        return NULL;

    /* Phase 1: scan the local queue. Phase 2: steal from each remote dpp in
     * turn. At most one dpp lock is held at a time, which rules out ABBA across
     * harts (same-class locks have no enforced order). A READY thread is always
     * on the queue its dpp names, so the two phases see every thread this hart
     * may take.
     */
    sie = kspinlock_lock_irqsave(&LOCAL_DPP->lock);
    dpp = pcpu_array[cpu].pc_dispatch;
    for (int pri = idle_walk_start(dpp); pri >= 0; pri--) {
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

    for (int outer = 0; outer < (int) num_processors; outer++) {
        unsigned src_cpu = (unsigned) outer;

        /* Not cpu_online(): a dropped CPU's queue is drained from here. */
        if (src_cpu == cpu)
            continue;
        dpp = pcpu_array[src_cpu].pc_dispatch;
        if (!dpp || !DISPATCH_ANY(dpp))
            continue; /* empty: not worth its lock */
        if (!DISPATCH_HINT_MAY_STEAL(dpp, src_cpu, cpu, -1))
            continue; /* no queued thread may run here */
        sie = kspinlock_lock_irqsave(&dpp->lock);
        inject_note_empty_steal_lock(dpp);

        /* Recheck under the lock; a walk that takes nothing has seen every
         * queued thread, so it leaves exact hints behind.
         */
        uint32_t harts = 0;
        bool settled = true;
        for (int pri = idle_walk_start(dpp); pri >= 0; pri--) {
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
                    thp->runcpu = cpu;
                    thread_publish_stolen(thp, pcpu_array[cpu].pc_dispatch);
                    kspinlock_unlock_irqrestore(&dpp->lock, sie);
                    return thp;
                }
            }
        }
        DISPATCH_HINT_FUTILE(dpp, src_cpu, cpu, -1, true, harts, settled);
        kspinlock_unlock_irqrestore(&dpp->lock, sie);
        inject_note_futile_steal_lock(INJECT_STEAL_IDLE, src_cpu);
    }

    return NULL;
}

/* Boot CPU idle-thread entry point. */
void idle(void)
{
    unsigned cpu;

    cpu = get_cpunum();
    __atomic_or_fetch(&online_cpu_mask, 1ULL << cpu, __ATOMIC_RELEASE);
    __atomic_store_n(&pcpu_array[cpu].pc_alive, true, __ATOMIC_RELEASE);

    start_kernel_threads(NULL);

    /* in_kcall is 0 here (kernel_exit balanced setup.c's bump), the same
     * starting point as APs entering cpu_idle directly.
     */
    cpu_idle(cpu);
}
