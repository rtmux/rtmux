/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <core/globals.h>
#include <sys/procmsg.h>

/* Roottask pool-thread stack free list, linked through the first word of each
 * cached stack page. Filled by __KSYS_PRIV_REGISTER_POOL_STACK, drained by
 * roottask_stack_alloc.
 */
void **roottask_stack_cache;
size_t roottask_stack_size;
#define NO_PURGER (~(size_t) 0)

static kspinlock_t thread_as_slock;
static int roottask_stack_purge(size_t amount);
extern void proc_threads_destroyed(process_t *prp, struct sigevent *evp);

static void thread_recycle_reset(thread_t *thp)
{
    memset(thp, 0, __builtin_offsetof(thread_t, real_priority));
    thp->state = STATE_DEAD;

    /* wake_seq survives recycling; no lockless wait is open until the new
     * thread opens its first (thread_wake_open), so a late waker of the old one
     * claims nothing.
     */
    __atomic_store_n(&thp->wake_token, 0, __ATOMIC_RELAXED);
    thp->reserved_word = 0;
    thp->runcpu = 0;
    thp->internal_flags = 0;
    thp->copy_job.state = 0; /* in no copier job (fastmsg.c) */
    thp->timestamp_last_block = 0;
    thp->as_prp = NULL;
    thp->as_borrow_next = NULL;
    thp->as_borrow_pprev = NULL;
    atomic_store_explicit(&thp->async_flags, 0, memory_order_relaxed);
    thp->dpp = NULL;
    thp->timeout_flags = 0;
    thp->flags = 0;
    thp->sched_flags = 0;
    thp->syscall = -1;
    thp->process = NULL;
    thp->tid = 0;
    thp->orig_dpp = NULL;
    thp->schedinfo.rr_ticks = 0;
    thp->un.lcl.tls = NULL;
    thp->un.lcl.stackaddr = NULL;
    thp->un.lcl.stacksize = 0;
    thp->client = NULL;

    /* Past real_priority, which the memset misses, and souls are not cleared on
     * free: a stale link would misqueue a later departure or cancel.
     */
    thp->prio_defer_next = NULL;
    thp->prio_defer_pprev = NULL;
    thp->prio_defer_owed = 0;
    thp->blocked_on = NULL;
    atomic_store_explicit(&thp->sync_owner_flags, 0, memory_order_relaxed);
    atomic_store_explicit(&thp->sync_wait_key, 0, memory_order_relaxed);
    thp->blocked_on_turnstile = NULL;
    thp->ts_bound_next = NULL;
    thp->owned_turnstiles.data = NULL;
    thp->robust_held = NULL;
    thp->robust_spare = NULL;
    thp->ts_spare = NULL;
    thp->robust_nheld = 0;
    thp->restart = NULL;
    thp->scan[0].vector = thp->scan[1].vector = NULL;
    thp->xfer_resume = 0;
    thp->detach_cop = NULL;
    thp->xfer_deadline = 0;
    thp->xcur.armed = false;
    memset(&thp->args.wa, 0, sizeof(thp->args.wa));
    thp->runmask = 0;
    thp->default_runmask = 0;
    thp->name = NULL;
    thp->key = 0;
    memset(&thp->debug_connect, 0, sizeof thp->debug_connect);
    thp->debug_join_tid = 0;
    thp->debug_sync_mutex = 0;
    thp->status = NULL;
    thp->req_gen = 0;
    thp->rcv_key = 0;
    thp->timeout = NULL;
    thp->timer_target_count = 0;
    thp->join = NULL;
    thp->start_time = 0;
    thp->fpudata = NULL;
    thp->ticker_using = 0;
    thp->running_time = 0;
    thp->link3_link.next = NULL;
    thp->link3_link.prev = NULL;
    memset(&thp->cpu, 0, sizeof(thp->cpu));
    memset(&thp->reg, 0, sizeof(thp->reg));
    thp->trap_aux.kernel_sp = 0;
    thp->trap_aux.kernel_tp = 0;
    memset(thp->kcall_c_args, 0, sizeof(thp->kcall_c_args));
    thp->destroy_claim = 0;
    thp->sched_setting = 0;
    thp->pin_count = 0;
    memset(thp->held_ceilings, 0, sizeof(thp->held_ceilings));
    thp->held_ceiling_n = 0;
    thp->held_ceiling_floor = 0;
    thp->held_ceiling_saturated = false;
    thread_init_prio(thp, 0);
    thp->stall_reported_ts = 0;
}

static volatile unsigned long thread_destroy_calls;
static volatile unsigned long thread_destroy_rcu_wait_ns;
static volatile unsigned long thread_destroy_rcu_enroll_ns;
static volatile unsigned long thread_destroy_rcu_scan_ns;
static volatile unsigned long thread_destroy_rcu_post_scan_ns;
static volatile unsigned long thread_destroy_pin_wait_ns;
static volatile unsigned long thread_destroy_active_scan_ns;
static volatile unsigned long thread_destroy_object_free_ns;
static volatile unsigned long thread_destroy_object_free_heap;
static volatile unsigned long thread_destroy_object_free_cache;
static volatile unsigned long thread_destroy_object_free_heap_ns;
static volatile unsigned long thread_destroy_object_free_cache_ns;
static volatile unsigned long thread_destroy_object_free_cache_clear_ns;
static volatile unsigned long thread_destroy_object_free_cache_link_ns;
static volatile unsigned long thread_destroy_pin_waited;
static volatile unsigned long thread_destroy_pin_skipped;
static volatile unsigned long thread_destroy_rcu_waited;
static volatile unsigned long thread_destroy_rcu_skipped;
static volatile unsigned long thread_destroy_rcu_waited_ns;
static volatile unsigned long thread_destroy_rcu_skipped_ns;
static volatile unsigned long thread_destroy_rcu_busy_peer_sum;
static volatile unsigned long thread_destroy_rcu_busy_peer_max;
static volatile unsigned long thread_destroy_rcu_busy_thread;
static volatile unsigned long thread_destroy_rcu_busy_msg;
static volatile unsigned long thread_destroy_rcu_busy_sys;
static volatile unsigned long thread_destroy_rcu_busy_channel;
static volatile unsigned long thread_destroy_rcu_busy_connect;
static volatile unsigned long thread_destroy_rcu_busy_interrupt;
static volatile unsigned long thread_destroy_rcu_busy_sync;
static volatile unsigned long thread_destroy_rcu_busy_sched;
static volatile unsigned long thread_destroy_rcu_busy_time;
static volatile unsigned long thread_destroy_rcu_busy_idle;
static volatile unsigned long thread_destroy_rcu_busy_dispatch;
static volatile unsigned long thread_destroy_rcu_busy_timer;
static volatile unsigned long thread_destroy_rcu_busy_fault;
static volatile unsigned long thread_destroy_rcu_busy_priv;
static volatile unsigned long thread_destroy_rcu_busy_heartbeat;
static volatile unsigned long thread_destroy_rcu_busy_priv_system;
static volatile unsigned long thread_destroy_rcu_busy_priv_vm;
static volatile unsigned long thread_destroy_rcu_busy_priv_ipc;
static volatile unsigned long thread_destroy_rcu_busy_priv_process;
static volatile unsigned long thread_destroy_rcu_busy_priv_thread;
static volatile unsigned long thread_destroy_rcu_busy_priv_pa;
static volatile unsigned long thread_destroy_rcu_busy_priv_pa_alloc;
static volatile unsigned long thread_destroy_rcu_busy_priv_pa_free;
static volatile unsigned long thread_destroy_rcu_busy_priv_pa_zero;
static volatile unsigned long thread_destroy_rcu_busy_priv_pa_info;
static volatile unsigned long thread_destroy_rcu_busy_priv_pa_xlat;
static volatile unsigned long thread_destroy_rcu_busy_priv_pa_pq;
static volatile unsigned long thread_destroy_rcu_busy_unstamped;
static volatile unsigned long thread_destroy_rcu_busy_other;
static volatile unsigned long thread_destroy_claim_active;
static volatile unsigned long thread_destroy_claim_reserved;
static volatile unsigned long thread_destroy_join_wake;
static volatile unsigned long thread_destroy_join_wake_ns;
static volatile unsigned long thread_destroy_join_post_ready;
static volatile unsigned long thread_destroy_join_post_ready_ns;
static volatile unsigned long thread_destroy_post_vector_ns;
static volatile unsigned long thread_destroy_post_cpu_ns;
static volatile unsigned long thread_destroy_post_name_ns;
static volatile unsigned long thread_destroy_post_notify_ns;
/* The RCU, pin, scan and free totals again, over joiner-woken destroys only. */
static volatile unsigned long thread_destroy_join_rcu_wait_ns;
static volatile unsigned long thread_destroy_join_pin_wait_ns;
static volatile unsigned long thread_destroy_join_active_scan_ns;
static volatile unsigned long thread_destroy_join_object_free_ns;
static volatile unsigned thread_destroy_stats_enabled;

static uint64_t thread_destroy_cycles_to_ns(uint64_t cycles_delta);

/* out->o from thread_destroy_v: exchanged with zero on a reset, else read. */
#define TD_TAKE(o, v, mo)                                               \
    (out->o = reset ? __atomic_exchange_n(&thread_destroy_##v, 0, (mo)) \
                    : __atomic_load_n(&thread_destroy_##v, (mo)))
#define TD_SNAP(f) TD_TAKE(f, f, __ATOMIC_RELAXED)

void rdecl thread_destroy_stats_snapshot(struct _thread_destroy_stats *out,
                                         int reset)
{
    /* Take the joiner-woken shares before their totals, with acquire against
     * thread_destroy_stats_add's release, so no snapshot shows a share larger
     * than its total.
     */
    if (reset)
        __atomic_store_n(&thread_destroy_stats_enabled, 0, __ATOMIC_RELEASE);
    TD_TAKE(join_rcu_wait_ns, join_rcu_wait_ns, __ATOMIC_ACQUIRE);
    TD_TAKE(join_pin_wait_ns, join_pin_wait_ns, __ATOMIC_ACQUIRE);
    TD_TAKE(join_active_scan_ns, join_active_scan_ns, __ATOMIC_ACQUIRE);
    TD_TAKE(join_object_free_ns, join_object_free_ns, __ATOMIC_ACQUIRE);
    if (!reset)
        out->calls = __atomic_load_n(&thread_destroy_calls, __ATOMIC_ACQUIRE);
    TD_SNAP(rcu_wait_ns);
    TD_SNAP(rcu_enroll_ns);
    TD_SNAP(rcu_scan_ns);
    TD_SNAP(rcu_post_scan_ns);
    TD_SNAP(pin_wait_ns);
    TD_SNAP(active_scan_ns);
    TD_SNAP(object_free_ns);
    TD_SNAP(object_free_heap);
    TD_SNAP(object_free_cache);
    TD_SNAP(object_free_heap_ns);
    TD_SNAP(object_free_cache_ns);
    TD_SNAP(object_free_cache_clear_ns);
    TD_SNAP(object_free_cache_link_ns);
    TD_SNAP(pin_waited);
    TD_SNAP(pin_skipped);
    TD_SNAP(rcu_waited);
    TD_SNAP(rcu_skipped);
    TD_SNAP(rcu_waited_ns);
    TD_SNAP(rcu_skipped_ns);
    TD_SNAP(rcu_busy_peer_sum);
    TD_SNAP(rcu_busy_peer_max);
    TD_SNAP(rcu_busy_thread);
    TD_SNAP(rcu_busy_msg);
    TD_SNAP(rcu_busy_sys);
    TD_SNAP(rcu_busy_channel);
    TD_SNAP(rcu_busy_connect);
    TD_SNAP(rcu_busy_interrupt);
    TD_SNAP(rcu_busy_sync);
    TD_SNAP(rcu_busy_sched);
    TD_SNAP(rcu_busy_time);
    TD_SNAP(rcu_busy_idle);
    TD_SNAP(rcu_busy_dispatch);
    TD_SNAP(rcu_busy_timer);
    TD_SNAP(rcu_busy_fault);
    TD_SNAP(rcu_busy_priv);
    TD_SNAP(rcu_busy_heartbeat);
    TD_SNAP(rcu_busy_priv_system);
    TD_SNAP(rcu_busy_priv_vm);
    TD_SNAP(rcu_busy_priv_ipc);
    TD_SNAP(rcu_busy_priv_process);
    TD_SNAP(rcu_busy_priv_thread);
    TD_SNAP(rcu_busy_priv_pa);
    TD_SNAP(rcu_busy_priv_pa_alloc);
    TD_SNAP(rcu_busy_priv_pa_free);
    TD_SNAP(rcu_busy_priv_pa_zero);
    TD_SNAP(rcu_busy_priv_pa_info);
    TD_SNAP(rcu_busy_priv_pa_xlat);
    TD_SNAP(rcu_busy_priv_pa_pq);
    TD_SNAP(rcu_busy_unstamped);
    TD_SNAP(rcu_busy_other);
    TD_TAKE(destroy_claim_active, claim_active, __ATOMIC_RELAXED);
    TD_TAKE(destroy_claim_reserved, claim_reserved, __ATOMIC_RELAXED);
    TD_TAKE(destroy_join_wake, join_wake, __ATOMIC_RELAXED);
    TD_TAKE(destroy_join_wake_ns, join_wake_ns, __ATOMIC_RELAXED);
    TD_TAKE(destroy_join_post_ready, join_post_ready, __ATOMIC_RELAXED);
    TD_TAKE(destroy_join_post_ready_ns, join_post_ready_ns, __ATOMIC_RELAXED);
    TD_TAKE(destroy_post_vector_ns, post_vector_ns, __ATOMIC_RELAXED);
    TD_TAKE(destroy_post_cpu_ns, post_cpu_ns, __ATOMIC_RELAXED);
    TD_TAKE(destroy_post_name_ns, post_name_ns, __ATOMIC_RELAXED);
    TD_TAKE(destroy_post_notify_ns, post_notify_ns, __ATOMIC_RELAXED);
    if (reset) {
        out->calls =
            __atomic_exchange_n(&thread_destroy_calls, 0, __ATOMIC_ACQUIRE);
        if (reset == 1)
            __atomic_store_n(&thread_destroy_stats_enabled, 1,
                             __ATOMIC_RELEASE);
    }
    out->reset = 0;
    out->reserved = 0;
}
#undef TD_SNAP
#undef TD_TAKE

#define TD_ADD(v, n)                                             \
    __atomic_fetch_add(&thread_destroy_##v, (unsigned long) (n), \
                       __ATOMIC_RELAXED)

static void thread_destroy_stats_add(uint64_t rcu_wait_ns,
                                     uint64_t pin_wait_ns,
                                     uint64_t active_scan_ns,
                                     uint64_t object_free_ns,
                                     uint64_t object_free_cache_clear_ns,
                                     uint64_t object_free_cache_link_ns,
                                     bool pin_waited,
                                     bool object_free_heap,
                                     bool destroy_claim_reserved,
                                     bool join_woke,
                                     uint64_t join_wake_ns,
                                     uint64_t join_post_ready_ns,
                                     uint64_t post_vector_ns,
                                     uint64_t post_cpu_ns,
                                     uint64_t post_name_ns,
                                     uint64_t post_notify_ns,
                                     const struct rcu_sched_busy *busy)
{
    unsigned rcu_busy_peers = busy->peers;
    bool rcu_waited = rcu_busy_peers != 0;
    unsigned long old_max;

    if (!__atomic_load_n(&thread_destroy_stats_enabled, __ATOMIC_ACQUIRE))
        return;
    TD_ADD(rcu_wait_ns, rcu_wait_ns);
    TD_ADD(rcu_enroll_ns, thread_destroy_cycles_to_ns(busy->enroll_cycles));
    TD_ADD(rcu_scan_ns, thread_destroy_cycles_to_ns(busy->scan_cycles));
    TD_ADD(rcu_post_scan_ns,
           thread_destroy_cycles_to_ns(busy->post_scan_cycles));
    TD_ADD(pin_wait_ns, pin_wait_ns);
    TD_ADD(active_scan_ns, active_scan_ns);
    TD_ADD(object_free_ns, object_free_ns);
    __atomic_fetch_add(object_free_heap ? &thread_destroy_object_free_heap_ns
                                        : &thread_destroy_object_free_cache_ns,
                       (unsigned long) object_free_ns, __ATOMIC_RELAXED);
    TD_ADD(object_free_cache_clear_ns, object_free_cache_clear_ns);
    TD_ADD(object_free_cache_link_ns, object_free_cache_link_ns);
    __atomic_fetch_add(object_free_heap ? &thread_destroy_object_free_heap
                                        : &thread_destroy_object_free_cache,
                       1, __ATOMIC_RELAXED);
    __atomic_fetch_add(
        pin_waited ? &thread_destroy_pin_waited : &thread_destroy_pin_skipped,
        1, __ATOMIC_RELAXED);
    __atomic_fetch_add(
        rcu_waited ? &thread_destroy_rcu_waited : &thread_destroy_rcu_skipped,
        1, __ATOMIC_RELAXED);
    __atomic_fetch_add(rcu_waited ? &thread_destroy_rcu_waited_ns
                                  : &thread_destroy_rcu_skipped_ns,
                       (unsigned long) rcu_wait_ns, __ATOMIC_RELAXED);
    TD_ADD(rcu_busy_peer_sum, rcu_busy_peers);
    TD_ADD(rcu_busy_thread, busy->thread);
    TD_ADD(rcu_busy_msg, busy->msg);
    TD_ADD(rcu_busy_sys, busy->sys);
    TD_ADD(rcu_busy_channel, busy->channel);
    TD_ADD(rcu_busy_connect, busy->connect);
    TD_ADD(rcu_busy_interrupt, busy->interrupt);
    TD_ADD(rcu_busy_sync, busy->sync);
    TD_ADD(rcu_busy_sched, busy->sched);
    TD_ADD(rcu_busy_time, busy->time);
    TD_ADD(rcu_busy_idle, busy->idle);
    TD_ADD(rcu_busy_dispatch, busy->dispatch);
    TD_ADD(rcu_busy_timer, busy->timer);
    TD_ADD(rcu_busy_fault, busy->fault);
    TD_ADD(rcu_busy_priv, busy->priv);
    TD_ADD(rcu_busy_heartbeat, busy->heartbeat);
    TD_ADD(rcu_busy_priv_system, busy->priv_system);
    TD_ADD(rcu_busy_priv_vm, busy->priv_vm);
    TD_ADD(rcu_busy_priv_ipc, busy->priv_ipc);
    TD_ADD(rcu_busy_priv_process, busy->priv_process);
    TD_ADD(rcu_busy_priv_thread, busy->priv_thread);
    TD_ADD(rcu_busy_priv_pa, busy->priv_pa);
    TD_ADD(rcu_busy_priv_pa_alloc, busy->priv_pa_alloc);
    TD_ADD(rcu_busy_priv_pa_free, busy->priv_pa_free);
    TD_ADD(rcu_busy_priv_pa_zero, busy->priv_pa_zero);
    TD_ADD(rcu_busy_priv_pa_info, busy->priv_pa_info);
    TD_ADD(rcu_busy_priv_pa_xlat, busy->priv_pa_xlat);
    TD_ADD(rcu_busy_priv_pa_pq, busy->priv_pa_pq);
    TD_ADD(rcu_busy_unstamped, busy->unstamped);
    TD_ADD(rcu_busy_other, busy->other);
    __atomic_fetch_add(destroy_claim_reserved ? &thread_destroy_claim_reserved
                                              : &thread_destroy_claim_active,
                       1, __ATOMIC_RELAXED);
    if (join_woke) {
        TD_ADD(join_wake, 1);
        TD_ADD(join_wake_ns, join_wake_ns);
        TD_ADD(join_post_ready, 1);
        TD_ADD(join_post_ready_ns, join_post_ready_ns);
        TD_ADD(post_vector_ns, post_vector_ns);
        TD_ADD(post_cpu_ns, post_cpu_ns);
        TD_ADD(post_name_ns, post_name_ns);
        TD_ADD(post_notify_ns, post_notify_ns);
        /* Release: the totals above are added before a share is seen. */
        __atomic_fetch_add(&thread_destroy_join_rcu_wait_ns,
                           (unsigned long) rcu_wait_ns, __ATOMIC_RELEASE);
        __atomic_fetch_add(&thread_destroy_join_pin_wait_ns,
                           (unsigned long) pin_wait_ns, __ATOMIC_RELEASE);
        __atomic_fetch_add(&thread_destroy_join_active_scan_ns,
                           (unsigned long) active_scan_ns, __ATOMIC_RELEASE);
        __atomic_fetch_add(&thread_destroy_join_object_free_ns,
                           (unsigned long) object_free_ns, __ATOMIC_RELEASE);
    }
    old_max =
        __atomic_load_n(&thread_destroy_rcu_busy_peer_max, __ATOMIC_RELAXED);
    while (old_max < rcu_busy_peers &&
           !__atomic_compare_exchange_n(&thread_destroy_rcu_busy_peer_max,
                                        &old_max, rcu_busy_peers, 0,
                                        __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
    }
    __atomic_fetch_add(&thread_destroy_calls, 1, __ATOMIC_RELEASE);
}
#undef TD_ADD

static uint64_t thread_destroy_cycles_to_ns(uint64_t cycles_delta)
{
    uint64_t freq = qtimeptr->cycles_per_sec;

    if (!freq)
        return 0;
    return cycles_to_ns(cycles_delta, freq);
}

static void thread_destroy_wait_inactive(thread_t *thp, process_t *prp)
{
    unsigned self = get_cpunum();
    unsigned spins = 0;

    for (;;) {
        unsigned hi;
        uint64_t online = cpu_online_snapshot();
        int active_hart = -1;
        unsigned depth = 0;

        for (hi = 0; hi < num_processors; hi++) {
            unsigned cpu = hi;
            thread_t *cur;

            if (cpu == self || !cpu_in_mask(online, cpu))
                continue;
            cur = __atomic_load_n(&pcpu_array[cpu].pc_curthread,
                                  __ATOMIC_ACQUIRE);
            if (cur == thp) {
                active_hart = (int) cpu;
                depth = __atomic_load_n(&in_kcall[cpu], __ATOMIC_ACQUIRE);
                break;
            }
        }
        if (active_hart < 0)
            return;
        if (++spins > 1000000) {
            kprintf(
                "FATAL: thread_destroy thp=%p tid=%d pid=%d state=%d "
                "runcpu=%u stuck active on hart %d (in_kcall=%u, %s)\n",
                (void *) thp, thp->tid, prp ? prp->pid : -1, thp->state,
                thp->runcpu, active_hart, depth,
                depth ? "in-kernel" : "U-mode");
            crash();
        }
        SENDIPI((unsigned) active_hart, IPI_RESCHED);
        cpu_relax();
    }
}

/* Revoke every capability naming the dying thread before its soul recycles, as
 * the process and connection soul-free paths do. The caller holds no spinlock;
 * the scan takes process_vector_slock and each cap-table lock and does not
 * dereference thp. Nothing matches until a THREAD cap is minted.
 *
 * Revoke leaves a pinned slot's object live until its last unpin, so a future
 * THREAD-cap lookup must promote the thread_t to a tthread_pin before dropping
 * its cap pin, or a concurrent reap here can recycle it under the consumer.
 */
static void thread_soul_free(process_t *prp, thread_t *thp)
{
    THR_EV(thp);
    sync_chains_assert_not_queued(thp, "freed");
    cap_revoke_object_all_tables(thp);
    object_free(prp, &thread_souls, thp);
}

/* The hart that has thp as its current thread, or -1. The exit paths use it to
 * tell a parked stopped thread from one still running toward block().
 */
int thread_active_hart(thread_t *thp)
{
    uint64_t online = cpu_online_snapshot();
    for (unsigned cpu = 0; cpu < num_processors; cpu++) {
        thread_t *cur;

        if (!cpu_in_mask(online, cpu))
            continue;
        cur = __atomic_load_n(&pcpu_array[cpu].pc_curthread, __ATOMIC_ACQUIRE);
        if (cur == thp)
            return (int) cpu;
    }
    return -1;
}

static uint8_t thread_state_load_acquire(thread_t *thp)
{
    return __atomic_load_n(&thp->state, __ATOMIC_ACQUIRE);
}

/* Pop a pre-cached user-VA stack for a new roottask pool thread (WAAA path of
 * pid 1 only; other processes ask roottask's proc_stack handler). An empty
 * cache or a size mismatch fails with EAGAIN: the kernel heap is PTE_U=0 and
 * cannot back a U-mode stack.
 */
static int roottask_stack_alloc(thread_t *thp)
{
    /* Under the lock, or two harts can pop the same head. */
    kspinlock_lock(&roottask_stack_slock);
    if (roottask_stack_cache && thp->un.lcl.stacksize == roottask_stack_size) {
        thp->un.lcl.stackaddr = roottask_stack_cache;
        roottask_stack_cache = *roottask_stack_cache;
        kspinlock_unlock(&roottask_stack_slock);
        return EOK;
    }
    const size_t requested = thp->un.lcl.stacksize;
    const size_t configured = roottask_stack_size;
    const unsigned empty = roottask_stack_cache == NULL;
    kspinlock_unlock(&roottask_stack_slock);

    /* The caller turns this into EAGAIN for whatever needed the thread: say so,
     * or a spawn or mmap fails far from its cause.
     */
    KPRINTF_RATELIMITED(
        "roottask: no pool stack for a new thread (%u active threads) "
        "requested=%lu configured=%lu empty=%u size_mismatch=%u\n",
        (unsigned) thp->process->num_active_threads, (unsigned long) requested,
        (unsigned long) configured, empty,
        (unsigned) (configured && requested != configured));
    return EAGAIN;
}

/* Return a roottask pool thread's stack to the cache. */
static void roottask_stack_free(thread_t *thp)
{
    void **stk;

    if (!thp->process || thp->process->pid != ROOTTASK_PID)
        return;

    stk = thp->un.lcl.stackaddr;

    /* un.lcl.stackaddr shares a union with IPC-receive state, so a pool thread
     * destroyed mid-receive can read NULL here; nothing to cache then.
     */
    if (!stk)
        return;

    /* A roottask thread can set any stackaddr (pthread_attr_setstack): an
     * unaligned one would trap on the *stk store below, in S-mode.
     */
    if (((uintptr_t) stk & (sizeof(*stk) - 1)) != 0)
        return;
    if (!WR_PROBE_PTR(thp, stk, sizeof(*stk)))
        return;

    /* Cache, never munmap: a self-destroying thread is still running on this
     * stack, and freeing it would poison its live frames. The cost is bounded
     * by max_threads * stack_size. thread_create allocates through _scalloc, so
     * roottask_stack_size is learned here on the first free.
     */
    kspinlock_lock(&roottask_stack_slock);
    if (roottask_stack_size == 0)
        roottask_stack_size = thp->un.lcl.stacksize;

    *stk = roottask_stack_cache;
    roottask_stack_cache = stk;
    kspinlock_unlock(&roottask_stack_slock);
}

/* Kext entry that purges the cached roottask stacks. */
void kext_stack_purge(void *p)
{
    int r;

    CRASHCHECK(in_interrupt());
    r = roottask_stack_purge((size_t) p);
    SETKSTATUS(get_active_thread(get_cpunum()), r);
}

/* Reclaim the cached roottask stacks; from user context, forward to roottask
 * via __KSYS_PRIV_STACK_PURGE.
 *
 * Returns non-zero if anything was reclaimed.
 */
static int roottask_stack_purge(size_t amount)
{
    void **stk;

    if (!in_kernel_context())
        return (int) syscall_priv(__KSYS_PRIV_STACK_PURGE, (void *) amount);

    if (!roottask_stack_cache)
        return 0;

    /* Detach the list under the slock, then munmap unlocked: munmap takes other
     * heap locks that must not nest under roottask_stack_slock.
     */
    kspinlock_lock(&roottask_stack_slock);
    stk = roottask_stack_cache;
    roottask_stack_cache = NULL;
    kspinlock_unlock(&roottask_stack_slock);

    while (stk) {
        void **next = *stk;
        (void) vm_ops->munmap(0, NULL, (uintptr_t) stk, roottask_stack_size, 0);
        stk = next;
    }
    return 1;
}

/* Promote a thp already protected by tthread_rcu (or a stronger lock) to a
 * lifetime pin. The pin does not find objects itself.
 */
int rdecl tthread_pin(thread_t *thp)
{
    unsigned count;

    if (!thp || TYPE_MASK(thp->type) != TYPE_THREAD)
        return ESRCH;

    count = __atomic_load_n(&thp->pin_count, __ATOMIC_RELAXED);
    for (;;) {
        if (count == UINT_MAX)
            return EAGAIN;
        if (__atomic_compare_exchange_n(&thp->pin_count, &count, count + 1, 0,
                                        __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) {
            return EOK;
        }
    }
}

void rdecl tthread_unpin(thread_t *thp)
{
    unsigned old;

    old = __atomic_fetch_sub(&thp->pin_count, 1, __ATOMIC_RELEASE);
    if (old == 0) {
        crash();
    }
}

/* Wait until no pin of thp is left. One of them may be a scheduling change that
 * a destroy handed its sporadic cleanup (sched_set_handed): its release waits a
 * grace period, which needs this hart too, so that wait takes interrupts and
 * reports a quiescent state each pass, as sched_set_final does. Only a reap
 * that waits in place gets here with that pin still held: thread_reap_poll,
 * which runs masked, takes thp only once its pins are gone.
 */
static bool tthread_wait_unpinned(thread_t *thp)
{
    bool waited = false;
    bool handed = false;

    while (__atomic_load_n(&thp->pin_count, __ATOMIC_ACQUIRE) != 0) {
        if (!waited && sched_set_handed(thp)) {
            handed = true;
            inject_note_handed_pin_wait();
            interrupt_enable_unnested();
        }
        waited = true;
        if (handed)
            rcu_sched_quiescent();
        __asm__ __volatile__("" ::: "memory");
    }
    return waited;
}

/* Whether thp running in prp's address space borrows it. A thread's own process
 * needs neither a pin nor a list entry; any other address space gets both.
 */
static inline bool thread_as_is_borrow(const thread_t *thp,
                                       const process_t *prp)
{
    return prp && prp != thp->process;
}

/* Link thp on prp->as_borrowers. Caller holds thread_as_slock and the pin that
 * the link owns.
 */
static void thread_as_link(thread_t *thp, process_t *prp)
{
    if (thp->as_borrow_pprev)
        crash();
    thp->as_borrow_next = prp->as_borrowers;
    if (prp->as_borrowers)
        prp->as_borrowers->as_borrow_pprev = &thp->as_borrow_next;
    thp->as_borrow_pprev = &prp->as_borrowers;
    prp->as_borrowers = thp;
}

/* Detach thp from its address space: if it borrows one, unlink it and drop the
 * pin the link owned; either way clear as_prp. Caller holds thread_as_slock.
 */
static void thread_as_unbind(thread_t *thp)
{
    process_t *prp = thp->as_prp;

    if (thread_as_is_borrow(thp, prp)) {
        if (!thp->as_borrow_pprev)
            crash();
        *thp->as_borrow_pprev = thp->as_borrow_next;
        if (thp->as_borrow_next)
            thp->as_borrow_next->as_borrow_pprev = thp->as_borrow_pprev;
        thp->as_borrow_next = NULL;
        thp->as_borrow_pprev = NULL;
        process_unpin(prp);
    }
    /* thread_set_as_prp reads it without the lock. */
    __atomic_store_n(&thp->as_prp, NULL, __ATOMIC_RELEASE);
}

/* Set the address space thp runs in. Borrowing another process's address space
 * pins that process and links thp on its as_borrowers list, so teardown finds
 * every borrower without a system scan.
 *
 * Returns ESRCH once prp's teardown has released its borrowers (mdestroy is
 * next).
 *
 * Re-setting thp's own process needs no lock (every roottask return to user
 * mode makes this call): only thp itself (or thread_create, before thp runs)
 * makes as_prp a borrow, and the other writers only clear it, for a borrow of
 * another process or for thp's own process's teardown, which may as well come
 * just after this call as just before it.
 */
int rdecl thread_set_as_prp(thread_t *thp, process_t *prp)
{
    bool borrow;
    int status = EOK;

    if (!thp)
        return ESRCH;
    if (!thread_as_is_borrow(thp, prp) &&
        __atomic_load_n(&thp->as_prp, __ATOMIC_ACQUIRE) == prp)
        return EOK;
    inject_note_as_slock();
    kspinlock_lock(&thread_as_slock);
    if (thp->as_prp == prp)
        goto out;
    borrow = thread_as_is_borrow(thp, prp);
    if (borrow)
        status = prp->as_borrow_closed ? ESRCH : process_pin(prp);
    if (status != EOK)
        goto out;
    thread_as_unbind(thp);
    if (borrow)
        thread_as_link(thp, prp);
    __atomic_store_n(&thp->as_prp, prp, __ATOMIC_RELEASE);
out:
    kspinlock_unlock(&thread_as_slock);
    return status;
}

void rdecl thread_clear_as_prp_if(thread_t *thp, process_t *prp)
{
    if (!thp)
        return;

    kspinlock_lock(&thread_as_slock);
    if (thp->as_prp == prp)
        thread_as_unbind(thp);
    kspinlock_unlock(&thread_as_slock);
}

/* Refuse new borrows of prp's address space and release every current borrower,
 * for kext_process_shutdown before mdestroy. O(borrowers of prp):
 * thread_as_slock is dropped between borrowers, as the list only shrinks once
 * as_borrow_closed is set, and a borrower that switches away or exits meanwhile
 * unlinks itself under the same lock.
 *
 * Returns how many it released.
 */
unsigned rdecl thread_as_release_borrowers(process_t *prp)
{
    thread_t *thp;
    unsigned released = 0;

    kspinlock_lock(&thread_as_slock);
    prp->as_borrow_closed = true;
    while ((thp = prp->as_borrowers)) {
        thread_as_unbind(thp);
        released++;
        kspinlock_unlock(&thread_as_slock);
        kspinlock_lock(&thread_as_slock);
    }
    kspinlock_unlock(&thread_as_slock);
    return released;
}

/* Accept borrows again after an exec gave prp a new address space. The list has
 * stayed empty since kext_process_shutdown closed it.
 */
void rdecl thread_as_reopen_borrowers(process_t *prp)
{
    kspinlock_lock(&thread_as_slock);
    if (prp->as_borrowers)
        crash();
    prp->as_borrow_closed = false;
    kspinlock_unlock(&thread_as_slock);
}

void rdecl thread_init(void)
{
    kspinlock_init(&thread_as_slock, LOCK_CLASS_THREAD, "thread_as_slock");

    /* roottask_stack_purge is not a global memory-pressure purger: a purger can
     * run under another process's address space, and walking the free list
     * through roottask user VA would fault in S-mode.
     */
}

static void thread_wait_state_free(thread_t *thp);

/* Injected allocation failure, keyed on prp since the souls have no owner. */
static bool thread_wait_state_fail(process_t *prp, soul_t *soulp)
{
#ifdef CONFIG_DEBUG_INJECT
    return inject_should_fail_alloc(prp, soulp);
#else
    (void) prp;
    (void) soulp;
    return false;
#endif
}

/* Allocate a thread's timeout timer and FP save area at creation, so neither
 * its first timed wait nor its first FP use grows a pool on a realtime path;
 * only threads made at boot allocate them lazily. Both live until teardown and
 * are not charged to the process (NULL owner throughout).
 *
 * Returns ENOERROR, or EAGAIN with nothing held.
 */
static int thread_wait_state_alloc(process_t *prp, thread_t *thp)
{
    if (thread_wait_state_fail(prp, &timer_souls) ||
        !(thp->timeout = timer_alloc(NULL)))
        return EAGAIN;

    /* A zeroed soul reads as zeros before the first FP write; no hart owns the
     * registers until first use sets pc_active_fpu.
     */
    if (thread_wait_state_fail(prp, &fpu_souls) ||
        !(thp->fpudata = object_alloc(NULL, &fpu_souls))) {
        thread_wait_state_free(thp);
        return EAGAIN;
    }
    return ENOERROR;
}

/* Undo thread_wait_state_alloc for a thread that never ran. */
static void thread_wait_state_free(thread_t *thp)
{
    if (thp->timeout) {
        timer_free(NULL, thp->timeout);
        thp->timeout = NULL;
    }
    if (thp->fpudata) {
        object_free(NULL, &fpu_souls, FPUDATA_PTR(thp->fpudata));
        thp->fpudata = NULL;
    }
}

/* Release the admission slot on every failure before the thread is counted. */
static int thread_create_failed(process_t *prp, int error)
{
    kspinlock_lock(&prp->vec_slock);
    prp->pending_thread_creates--;
    kspinlock_unlock(&prp->vec_slock);
    return error;
}

/* Create a thread: set up a thread_t, add it to the process thread vector, and
 * arm the WAAA special return so thread_specret validates the attributes where
 * it can fault. kattr is the kernel copy of the caller's attributes, or NULL.
 * With THREAD_CREATE_BLOCK_FLAG the creator blocks until the thread first runs.
 */
int rdecl thread_create(thread_t *act,
                        process_t *prp,
                        const struct sigevent *evp,
                        unsigned thread_create_flags,
                        const struct _thread_attr *kattr)
{
    thread_t *thp;
    int tid;
    int align;
    unsigned inherit, start;

    /* Reserve an RLIMIT_NTHR slot until rollback or the count below. */
    kspinlock_lock(&prp->vec_slock);
    if ((ulong_t) prp->num_active_threads + prp->pending_thread_creates >=
        prp->rlimit_vals_soft[RLIMIT_NTHR]) {
        kspinlock_unlock(&prp->vec_slock);
        return EAGAIN;
    }
    prp->pending_thread_creates++;
    kspinlock_unlock(&prp->vec_slock);

    if (!(thp = object_alloc(prp, &thread_souls)))
        return thread_create_failed(prp, EAGAIN);
    thread_recycle_reset(thp);
    thp->process = prp;
    thp->type = TYPE_THREAD;
    thp->syscall = -1;
    thp->client = 0;
    thp->blocked_on_turnstile = NULL;
    thp->ts_bound_next = NULL;
    thp->owned_turnstiles.data = NULL;
    thp->robust_held = NULL;
    thp->robust_spare = NULL;
    thp->ts_spare = NULL;
    thp->robust_nheld = 0;
    thp->held_ceiling_n = 0;
    thp->held_ceiling_floor = 0;
    thp->held_ceiling_saturated = false;
    thp->stall_reported_ts = 0;
    thp->destroy_claim = 0; /* see banner in objects.h */
    thp->pin_count = 0;
    snap_time(&thp->start_time, 1);

    if (thread_wait_state_alloc(prp, thp) != ENOERROR) {
        object_free(prp, &thread_souls, thp);
        return thread_create_failed(prp, EAGAIN);
    }

    /* Address space: a sibling inherits the creator's; a cross-process create
     * runs in the target's, except into a PROC_LOADING target (the roottask
     * spawn loader), whose loader runs roottask text until kext_process_startup
     * promotes it to the child's first user thread.
     */
    int loader_path = (prp != act->process) &&
                      (prp->flags & RTMUX_FLG_PROC_LOADING) && (act->as_prp);
    if (loader_path) {
        /* The loader runs in the child's pgdir with a view of roottask's image
         * at L2[3], so it can run roottask text and touch the child's PT_LOAD
         * buffers in one pgdir. kext_process_startup removes the view before
         * the child's first U-mode thread runs.
         */
        extern int mm_roottask_view_install(process_t *);
        int rc = mm_roottask_view_install(prp);
        if (rc != EOK) {
            thread_wait_state_free(thp);
            object_free(prp, &thread_souls, thp);
            return thread_create_failed(prp, rc);
        }
        thp->as_prp = prp;
    } else {
        process_t *as_prp = (act->process == prp) ? act->as_prp : prp;

        if (!as_prp)
            as_prp = prp;
        int status = thread_set_as_prp(thp, as_prp);
        if (status != EOK) {
            thread_wait_state_free(thp);
            object_free(prp, &thread_souls, thp);
            return thread_create_failed(prp, status);
        }
    }

    /* Inherit the creator's base, or the client's priority when it serves a
     * request. A creator that blocks until the thread first runs lends it its
     * running priority until then: a creator running on a loan would otherwise
     * wait on a thread at the base, which a hart busy at the creator's priority
     * does not run. It is a loan, so the base stays the inherited one for
     * SchedSet or a sporadic drop; thread_specret ends it once it has woken the
     * creator.
     */
    inherit = thread_inherit_prio(act);
    start = inherit;
    if ((thread_create_flags & THREAD_CREATE_BLOCK_FLAG) &&
        act->priority > start)
        start = act->priority;
    thread_init_prio(thp, inherit);
    if (start != inherit) {
        thread_lend_msg(thp, start, false);
        thp->priority = (uint8_t) start; /* on no queue yet */
    }
    thp->policy = act->policy;

    /* Scheduler partition: a sibling inherits the creator's dynamic and home
     * partitions; a thread roottask makes for another process gets that
     * process's default partition for both.
     */
    if (prp == act->process) {
        thp->dpp = act->dpp;
        thp->orig_dpp = act->orig_dpp;
    } else {
        thp->dpp = prp->default_dpp;
        thp->orig_dpp = prp->default_dpp;
    }

    thp->sched_flags = 0;

    thp->runmask = thp->default_runmask = act->default_runmask;

    if (IS_SCHED_SS(thp)) {
        if (!(thp->schedinfo.ss_info = object_alloc(prp, &ssinfo_souls))) {
            (void) thread_set_as_prp(thp, NULL);
            thread_wait_state_free(thp);
            object_free(prp, &thread_souls, thp);
            return thread_create_failed(prp, EAGAIN);
        }
        memset(thp->schedinfo.ss_info, 0, sizeof(*thp->schedinfo.ss_info));
        /* Transfer the inherited attributes across, may be reset later */
        thp->schedinfo.ss_info->init_budget =
            act->schedinfo.ss_info->init_budget;
        thp->schedinfo.ss_info->repl_period =
            act->schedinfo.ss_info->repl_period;
        thp->schedinfo.ss_info->max_repl = act->schedinfo.ss_info->max_repl;
        thp->schedinfo.ss_info->low_priority =
            act->schedinfo.ss_info->low_priority;
        thp->schedinfo.ss_info->replenishment.thp = thp;

        /* A valid sporadic configuration needs a non-zero budget and a snapped
         * activation time; repl_count and consumed may stay 0.
         */
        snap_time(&thp->schedinfo.ss_info->activation_time, 0);
        thp->schedinfo.ss_info->curr_budget =
            thp->schedinfo.ss_info->init_budget;
    } else {
        RR_RESET_TICK(thp);
    }

    /* vec_slock serializes every vector_add/vector_rem on prp->threads (the
     * vector_rem in thread_destroy, the walks in kext_process_shutdown and
     * *_destroyall). A full vector is grown with the lock dropped and the add
     * retried.
     */
retry_add:
    kspinlock_lock(&prp->vec_slock);

    /* No new thread once exit has begun: the exit's destroy pass may already
     * have walked the vector, and a later thread would run in an address space
     * the exit frees. The exit marks the process under this lock.
     *
     * An exec under way refuses too: EXEC_BEGIN sets exec_thp under this lock
     * and destroys every other thread, and the commit needs the caller alone.
     * The mark is cleared under this lock at commit, on a begin-step failure,
     * or when the caller dies; the caller creates nothing meanwhile.
     *
     * An added thread stays CREATING until readied below: thread_destroy only
     * flags it to kill itself once it runs, and an exit's destroy pass leaves
     * it and asks to be made again.
     */
    if ((prp->flags & (RTMUX_FLG_PROC_TERMING | RTMUX_FLG_PROC_DESTROYALL)) ||
        prp->exec_thp) {
        tid = -2;
    } else {
        ITF_SET(thp, RTMUX_ITF_CREATING);

        /* Publish with lookups already invalid, so a lockless vector_lookup
         * never resolves the thread before it is readied. Under vec_slock: a
         * mark set outside it can be lost to a grow that copies the slot array.
         */
        tid = vector_add(&prp->threads, VECOR(thp, 2), 0);
    }
    if (tid >= 0 && !prp->valid_thp) {
        __atomic_store_n(&prp->valid_thp, thp, __ATOMIC_RELEASE);
    }
    kspinlock_unlock(&prp->vec_slock);
    if (tid == -1 && vector_grow(&prp->threads, 0, &prp->vec_slock) == 0)
        goto retry_add;
    if (tid < 0) {
        /* Never published, so free the sporadic state here or it leaks. */
        if (IS_SCHED_SS(thp) && thp->schedinfo.ss_info) {
            object_free(prp, &ssinfo_souls, thp->schedinfo.ss_info);
            thp->schedinfo.ss_info = NULL;
        }
        (void) thread_set_as_prp(thp, NULL);
        thread_wait_state_free(thp);
        object_free(prp, &thread_souls, thp);

        /* EAGAIN as POSIX gives pthread_create in an exiting process; a creator
         * in another process (roottask) is told the target is gone.
         */
        return thread_create_failed(
            prp, (tid == -2 && act->process != prp) ? ESRCH : EAGAIN);
    }
    thp->tid = (uint32_t) tid; /* always >= 0 after vector_add succeeds */

    /* Published, not yet run: STALL_THREAD_CREATE can hold this window. */
    inject_thread_create_published(prp);

    if (kcall_op_thread_create_hook) {
        int r = kcall_op_thread_create_hook(act, prp, evp, thread_create_flags,
                                            thp);
        if (r != EOK) {
            /* thp is already published, so unlike the rollbacks above remove
             * its slot under vec_slock, then drain readers that looked it up
             * and wait out pins before thread_soul_free. It never ran, so no
             * active-hart wait is needed.
             */
            kspinlock_lock(&prp->vec_slock);
            (void) vector_rem(&prp->threads, (unsigned) tid);
            if (prp->valid_thp == thp)
                __atomic_store_n(&prp->valid_thp, NULL, __ATOMIC_RELEASE);
            kspinlock_unlock(&prp->vec_slock);
            (void) thread_set_as_prp(thp, NULL);
            rcu_sched_synchronize();
            (void) tthread_wait_unpinned(thp);
            if (IS_SCHED_SS(thp) && thp->schedinfo.ss_info) {
                object_free(prp, &ssinfo_souls, thp->schedinfo.ss_info);
                thp->schedinfo.ss_info = NULL;
            }
            thread_wait_state_free(thp);
            thread_soul_free(prp, thp);
            return thread_create_failed(prp, r);
        }
    }
    if (prp != act->process) {
        align = kopt.align_fault;
    } else if (act->flags & RTMUX_FLG_THR_ALIGN_FAULT) {
        align = +1;
    } else {
        align = -1;
    }
    cpu_thread_init(act, thp, align);

    /* cpu_thread_init defaults to S-mode; clear SPP for U-mode entry. The gate
     * is PROC_LOADING, not PROC_RING0: roottask threads run in U-mode too. A
     * loading process's threads stay S-mode except the loader, which runs
     * roottask's PTE_U=1 text and so must be U-mode (an S-mode fetch from a
     * PTE_U page is illegal regardless of SUM). kext_process_startup re-applies
     * cpu_thread_enter_umode with the child's entry point.
     */
    if (!(prp->flags & RTMUX_FLG_PROC_LOADING) || loader_path) {
        cpu_thread_enter_umode(thp);
    }

    atomic_or(&thp->flags, (act->flags & RTMUX_FLG_THR_IOPRIV));

    /* Stash some stuff for use in the WAAA special return code */
    thp->args.wa.creation_loan = start != inherit;
    thp->args.wa.sched_pending = false;
    thp->args.wa.attr = NULL;
    if (kattr) {
        thp->args.wa.kattr = *kattr;
        thp->args.wa.attr = &thp->args.wa.kattr;
    }
    thp->args.wa.real_attr = thp->args.wa.attr;
    SETKIP_FUNC(thp, evp->sigev_notify_function);
    thp->args.wa.arg = evp->sigev_value.sival_ptr;

    /* Thread-private data may not be addressable yet: WAAA sets it up when the
     * thread first runs.
     */
    atomic_or(&thp->flags, RTMUX_FLG_THR_WAAA | RTMUX_FLG_THR_DETACHED);

    if (prp->num_active_threads == 0) {
        /* Default termination priority: the inherited one (the spawner's), not
         * act->priority, which includes any loan the creator holds.
         */
        prp->terming_priority = (uint8_t) inherit;
        prp->process_priority = 0; /* Set later on in the specret */
    }

    /* No rollback from here on. Counted and marked in one vec_slock section: an
     * exit electing an heir under that lock sees both or neither.
     */
    kspinlock_lock(&prp->vec_slock);

    /* The image's default exit function, set past the last rollback and only by
     * a thread of the process (another creator names its own image).
     */
    if (kattr && kattr->exitfunc && act->process == prp &&
        !prp->thread_exitfunc)
        __atomic_store_n(&prp->thread_exitfunc, kattr->exitfunc,
                         __ATOMIC_RELEASE);
    prp->pending_thread_creates--;
    ITF_SET(thp, RTMUX_ITF_COUNTED);
    __atomic_add_fetch(&prp->num_active_threads, 1, __ATOMIC_ACQ_REL);
    kspinlock_unlock(&prp->vec_slock);
    inject_thread_create_counted(prp);

    _TRACE_TH_EMIT_CREATE(thp);

    /* Pinned until CREATING is off: once readied the thread may be reaped on
     * another hart after this hart has reported the quiescent state that reap
     * waits for (block_and_ready can switch); the reap waits for the pin too.
     */
    if (tthread_pin(thp) != EOK)
        crash();
    if (thread_create_flags & THREAD_CREATE_BLOCK_FLAG) {
        /* Set join and blocked_on before block_and_ready, which may switch to
         * thp at once; its WAAA reads thp->join to wake the creator.
         */
        act->blocked_on = thp;
        SETKSTATUS(act, tid + 1);
        thp->join = act;
        act->debug_join_tid = (pthread_t) (thp->tid + 1);

        /* Released: a kill's force_ready reads blocked_on after the wait,
         * behind a fence, and must find this thread there, or the creator is
         * readied by both it and the new thread: queued twice.
         */
        __atomic_store_n(&act->state, STATE_WAITTHREAD, __ATOMIC_RELEASE);
        _TRACE_TH_EMIT_STATE(act, WAITTHREAD);
        block_and_ready(thp);
    } else {
        ready(thp);
    }

    /* An exit that found no heir before this thread was counted cleared
     * valid_thp: elect this one. An exiting thread is STATE_DEAD before it
     * takes vec_slock, so one seen live here hands valid_thp on when it exits.
     */
    kspinlock_lock(&prp->vec_slock);
    if (!prp->valid_thp && thread_state_load_acquire(thp) != STATE_DEAD)
        __atomic_store_n(&prp->valid_thp, thp, __ATOMIC_RELEASE);
    kspinlock_unlock(&prp->vec_slock);

    /* Readied: a destroy pass may take the thread from here. */
    cpu_smp_mb();
    ITF_CLR(thp, RTMUX_ITF_CREATING);
    tthread_unpin(thp);
    return ENOERROR;
}

/* Drop every hart's claim on thp's live FP registers (only the recorded owner
 * resumes with FP on), by compare-exchange so a hart that has since loaded
 * another thread's registers is never clobbered.
 */
void fpu_drop_claims(thread_t *thp)
{
    uint64_t online = cpu_online_snapshot();
    for (unsigned c = 0; c < num_processors; c++) {
        struct thread_entry *me = thp;

        if (!cpu_in_mask(online, c))
            continue;

        __atomic_compare_exchange_n(&pcpu_array[c].pc_active_fpu, &me, NULL, 0,
                                    __ATOMIC_ACQ_REL, __ATOMIC_RELAXED);
    }
}

/* Whether thp may take over what the exiting thread dying held for the process:
 * valid_thp, a process timer or a process-wide interrupt attachment. thp is a
 * published thread other than dying that is either not STATE_DEAD (readied) or
 * COUNTED and not yet readied, past the create's last rollback; neither can
 * fail to be made. A thread that runs or exits loses COUNTED under vec_slock,
 * and an exiting thread is STATE_DEAD before it takes that lock for its own
 * hand-overs, so an heir seen here passes on what it takes. An interrupt
 * reaching a counted thread before it first waits stays pending. Caller holds
 * vec_slock.
 */
bool rdecl thread_heir_ok(const thread_t *thp, const thread_t *dying)
{
    return thp != dying &&
           (__atomic_load_n(&thp->state, __ATOMIC_ACQUIRE) != STATE_DEAD ||
            (__atomic_load_n(&thp->internal_flags, __ATOMIC_ACQUIRE) &
             RTMUX_ITF_COUNTED));
}

/* Take an exiting (STATE_DEAD) thread out of lookups and its process's active
 * count, and hand on valid_thp and its timers. thread_destroy runs it for a
 * thread it tears down, and an exit's second pass for each thread it stamps.
 *
 * The slot mark and the valid_thp election are made under vec_slock: a vector
 * grow copies the slot array under it, so a flag set outside can be lost. Two
 * threads exiting at once each hand valid_thp on here; each is STATE_DEAD and
 * loses COUNTED under the lock first, so an heir picked here hands it on again
 * when it exits. The wheel lock then orders the target-count check against a
 * sibling passing a timer to the heir. The final exit scans even for timers a
 * sibling holds.
 *
 * The decrement is atomic as two threads of prp can exit on different harts. It
 * is not the last-thread-out signal; see thread_destroy's vector_rem.
 */
void rdecl thread_exit_handover(process_t *prp, thread_t *thp)
{
    unsigned i;

    inject_exit_flag_window(prp);
    kspinlock_lock(&prp->vec_slock);
    vector_flag(&prp->threads, thp->tid, 1);

    /* A thread killed before its first run still carries COUNTED: drop it here,
     * under the lock the heir picks read it in and before this thread's own
     * hand-overs, so no sibling hands it anything after them.
     */
    ITF_CLR(thp, RTMUX_ITF_COUNTED);
    unsigned remaining = (unsigned) __atomic_sub_fetch(&prp->num_active_threads,
                                                       1, __ATOMIC_ACQ_REL);

    /* Elect also when valid_thp is NULL: an earlier exit that found only dying
     * threads and one not yet counted left it so, and a thread counted since
     * would otherwise miss this thread's timers.
     */
    if (remaining && (prp->valid_thp == thp || !prp->valid_thp)) {
        thread_t *thp2, *thp3 = NULL;

        for (i = 0; i < prp->threads.nentries; i++) {
            /* VECP() will not match our thread. */
            if (VECP(thp2, &prp->threads, i) &&
                thread_state_load_acquire(thp2) != STATE_DEAD) {
                inject_exit_heir_window(prp);
                __atomic_store_n(&prp->valid_thp, thp2, __ATOMIC_RELEASE);
                break;
            } else if ((thp2 = VECP2(thp2, &prp->threads, i)) &&
                       thread_heir_ok(thp2, thp)) {
                thp3 = thp2;
            }
        }

        /* Only threads starting up are left: one readied that has not run yet,
         * or one thread_create has counted and not yet readied.
         */
        if (prp->valid_thp == thp || !prp->valid_thp) {
            __atomic_store_n(&prp->valid_thp, thp3, __ATOMIC_RELEASE);
        }
    } else if (!remaining) {
        __atomic_store_n(&prp->valid_thp, NULL, __ATOMIC_RELEASE);
    }
    kspinlock_unlock(&prp->vec_slock);

    /* Stop the timers targeting this thread, or pass a process timer to
     * valid_thp (timer_exit_handover). Each is held while it is looked at, as
     * another thread may destroy it meanwhile; the last put frees it here then.
     * The timer's own lock is not taken: this can run on a trap's return path.
     */
    if (!remaining || timer_thread_has_targets(thp)) {
        for (i = 0; i < prp->timers.nentries; ++i) {
            ktimer_t *tip = timer_hold(prp, i);

            if (!tip)
                continue;
            timer_exit_handover(tip, prp, thp);
            timer_put(prp, tip);
        }
    }
    inject_exit_handed_over(prp, thp);
}

/* Tell roottask that prp has no thread left, so proc_terminate frees the
 * process and answers its parent's wait. This is the only trigger for that
 * cleanup, for exit and abnormal death alike (proc_exit only marks TERMING).
 *
 * Sent straight to roottask's process channel: sigevent_proc resolves
 * ROOTTASK_COID through kernel_threads_prp->chancons[0] and fails. It uses the
 * soul reserved at kext_process_create, so it cannot fail for want of one.
 */
static void thread_notify_last_out(process_t *prp)
{
    struct sigevent ev;
    pid_t pid = prp->pid; /* prp may be freed once roottask is readied */
    int nrc;

    proc_threads_destroyed(prp, &ev);
    nrc = sigevent_notification_roottask_reserved(
        ev.sigev_code, (unsigned) ev.sigev_priority,
        (uintptr_t) ev.sigev_value.sival_int);

    /* Say so: nobody frees the process now, and its parent waits for ever. */
    if (nrc != EOK)
        kprintf(
            "thread_destroy: pid %d: last-thread notification failed (%d)\n",
            (int) pid, nrc);
}

/* A reap of prp's has freed its thread. The one that leaves no reap under way
 * after the last thread out sends the last-thread notification.
 */
static void thread_reap_done(process_t *prp)
{
    bool notify = false;

    /* Under vec_slock, or a new last reap can set reap_last_out between this
     * reap's decrement to zero and its read of the flag: an early notice.
     */
    kspinlock_lock(&prp->vec_slock);
    if (--prp->reap_inflight == 0 && prp->reap_last_out) {
        prp->reap_last_out = false;
        notify = true;
    }
    kspinlock_unlock(&prp->vec_slock);
    if (notify)
        thread_notify_last_out(prp);
}

/* The rest of a reap once its grace period has passed, so no kernel reader that
 * found thp in the thread vector is left. Wait out its pins and any hart that
 * still names it current (a self-reaping hart until kernel_exit), then free.
 */
static void thread_reap_finish(process_t *prp, thread_t *thp)
{
    thread_prio_defer_cancel(thp);
    (void) tthread_wait_unpinned(thp);
    thread_destroy_wait_inactive(thp, prp);
    thread_soul_free(prp, thp);
    thread_reap_done(prp);
}

/* Reaps whose grace period outlasted thread_destroy's wait, newest first.
 * Lock-free: a push races only another push or the poll's whole-list take.
 */
thread_t *thread_reap_list;

static void thread_reap_push(thread_t *first, thread_t *last)
{
    thread_t *head = __atomic_load_n(&thread_reap_list, __ATOMIC_RELAXED);

    do {
        last->reap_next = head;
    } while (!__atomic_compare_exchange_n(&thread_reap_list, &head, first, 1,
                                          __ATOMIC_RELEASE, __ATOMIC_RELAXED));
}

/* Queue the rest of thp's reap. Its grace period also waits for this hart,
 * which the wait left out: a self-reap reads thp on its way out of the kernel
 * after thread_destroy returns, and the poll may run on another hart.
 */
static void thread_reap_queue(thread_t *thp, const struct rcu_sched_grace *gp)
{
    thp->reap_goal = gp->goal;
    thp->reap_deferred = gp->deferred;
    thp->reap_harts = gp->pending | (1ULL << get_cpunum());
    thread_reap_push(thp, thp);
}

/* Never spin in an idle poll with interrupts masked: past the grace period no
 * new lookup can pin thp, so a pin or active hart is checked again next poll. A
 * queued priority settle is withdrawn first, as one run later could pin thp
 * after this check and thread_reap_finish would wait for that pin.
 */
static bool thread_reap_ready(thread_t *thp)
{
    thread_prio_defer_cancel(thp);
    uint64_t online = cpu_online_snapshot();
    bool active = false;

    if (__atomic_load_n(&thp->pin_count, __ATOMIC_ACQUIRE) != 0)
        return false;
    for (unsigned cpu = 0; cpu < num_processors; cpu++) {
        if (!cpu_in_mask(online, cpu) ||
            __atomic_load_n(&pcpu_array[cpu].pc_curthread, __ATOMIC_ACQUIRE) !=
                thp)
            continue;
        active = true;
        if (cpu != get_cpunum())
            SENDIPI(cpu, IPI_RESCHED);
    }
    return !active;
}

/* Reaps one poll finishes at most, as the idle loop polls with interrupts
 * masked; the rest wait for the next poll, here or at a hart's kernel_exit.
 */
#define THREAD_REAP_BATCH 8

void thread_reap_poll(void)
{
    thread_t *thp, *next, *keep = NULL, *keep_last = NULL;
    unsigned finished = 0;

    if (!__atomic_load_n(&thread_reap_list, __ATOMIC_RELAXED))
        return;
    thp = __atomic_exchange_n(&thread_reap_list, NULL, __ATOMIC_ACQUIRE);
    for (; thp; thp = next) {
        struct rcu_sched_grace gp = {.goal = thp->reap_goal,
                                     .pending = thp->reap_harts,
                                     .deferred = thp->reap_deferred};

        next = thp->reap_next;
        if (finished < THREAD_REAP_BATCH && rcu_sched_poll(&gp) &&
            thread_reap_ready(thp)) {
            thread_reap_finish(thp->process, thp);
            finished++;
            continue;
        }
        thp->reap_harts = gp.pending;
        thp->reap_deferred = gp.deferred;
        thp->reap_next = keep;
        if (!keep)
            keep_last = thp;
        keep = thp;
    }
    if (keep)
        thread_reap_push(keep, keep_last);
}

/* Drop every hart's claim on thp's FP area and free it. */
static void thread_fpu_free(thread_t *thp)
{
    FPU_REGISTERS *fpudata = FPUDATA_PTR(thp->fpudata);

    fpu_drop_claims(thp);
    atomic_order(thp->fpudata = NULL);
    object_free(NULL, &fpu_souls, fpudata);
}

/* Destroy a thread. Called by a thread of the same process, possibly thp
 * itself. A thread that cannot be freed on this hart is steered to self-reap.
 */
void rdecl thread_destroy(thread_t *thp)
{
    process_t *prp = thp->process;
    thread_t *jthp = NULL;
    int join_owned = 0;
    int last_active = 0; /* set iff this reap emptied prp->threads */
    unsigned stats_enabled;
    int join_woke = 0;
    uint64_t destroy_entry_cycles = 0;
    uint64_t join_wake_cycles = 0;
    uint64_t post_vec_end_cycles = 0;
    uint64_t post_vec_cycles = 0;
    uint64_t post_cpu_cycles = 0;
    uint64_t post_name_cycles = 0;
    uint64_t post_notify_cycles = 0;
    uint64_t stats_destroy_t0 = 0;
    uint64_t stats_destroy_t1 = 0;
    uint64_t stats_destroy_t2 = 0;
    uint64_t stats_destroy_t3 = 0;
    uint64_t stats_destroy_t4 = 0;
    uint64_t stats_clear_cycles = 0;
    uint64_t stats_link_cycles = 0;
    bool stats_object_free_heap = false;
    bool stats_pin_waited = false;
    bool stats_destroy_claim_reserved = false;
    bool stats_have = false;
    struct rcu_sched_busy stats_busy;

    /* A self-reap (thp is this hart's active thread, via its KILLSELF specret)
     * is thp's only freer and is running now, so it must not bail back to
     * U-mode: the thread would resume at its old pc (0 for a main thread not
     * yet started). Known before the claim, so a self-reap waits for it.
     */
    int self_reap = (thp == get_active_thread(get_cpunum()));

    /* A ConnectDetach thp began and will not be back for: its KILLSELF special
     * return finishes it first, and comes back here.
     */
    if (self_reap && thp->detach_cop) {
        atomic_or(&thp->flags, (RTMUX_FLG_THR_KILLSELF | RTMUX_FLG_THR_ONLYME));
        return;
    }

    THR_EV(thp);

    /* Destroy claim (see thread_t::destroy_claim in objects.h). A request
     * caller that loses the CAS bails: the holder is already steering thp to
     * its self-reap. A self-reap waits instead: the holder is a remote destroy
     * setting KILLSELF and kicking thp, which releases shortly and never frees
     * a thread active on another hart.
     */
    {
        unsigned reserved = THREAD_DESTROY_CLAIM_RESERVED_BASE + get_cpunum();
        unsigned expected = 0;
        unsigned claim_spins = 0;
        if (__atomic_load_n(&thp->destroy_claim, __ATOMIC_ACQUIRE) !=
            reserved) {
            while (!__atomic_compare_exchange_n(
                &thp->destroy_claim, &expected, THREAD_DESTROY_CLAIM_ACTIVE, 0,
                __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
                if (!self_reap) {
                    return;
                }
                if (++claim_spins > 1000000) {
                    kprintf(
                        "FATAL: thread_destroy claim stuck thp=%p pid=%d "
                        "tid=%d state=%d flags=%x\n",
                        (void *) thp, prp ? prp->pid : -1, thp->tid, thp->state,
                        thp->flags);
                    crash();
                }
                expected = 0;
                cpu_relax();
            }
        }
    }
    stats_enabled =
        __atomic_load_n(&thread_destroy_stats_enabled, __ATOMIC_ACQUIRE);
    if (stats_enabled)
        destroy_entry_cycles = cpu_clock_ticks();

    /* Quiescence gate. The teardown, and the object_free at its end, may run
     * only when thp is quiescable on this hart:
     *
     *   - it is this hart's active thread (a self-reap): unready->block moves
     *     pc_curthread off it before the free, and one LINK3_REM under one
     *     dpp->lock removes any runqueue entry; or
     *   - it is a STATE_DEAD zombie, already off every queue and named by no
     *     hart's pc_curthread.
     *
     * Any other thp (running remotely, ready or blocked) must not be freed
     * here: a remote select_thread could make it pc_curthread before the free.
     * Flag KILLSELF, steer it to be dispatched, release the claim and return;
     * it self-destructs on its own hart.
     */
    {
        unsigned self = get_cpunum();

        /* A CREATING thread is STATE_DEAD but no zombie, and its creator is
         * still setting it up: leave it to kill itself once it runs. Read
         * before the state: the creator readies it before clearing the mark.
         */
        bool creating = !self_reap && (__atomic_load_n(&thp->internal_flags,
                                                       __ATOMIC_ACQUIRE) &
                                       RTMUX_ITF_CREATING);
        int active_hart = thread_active_hart(thp);
        int active_remote = active_hart >= 0 && active_hart != (int) self;
        unsigned dead_active_spins = 0;
        uint8_t state = thread_state_load_acquire(thp);

        while (state == STATE_DEAD && active_remote) {
            if (++dead_active_spins > 1000000) {
                kprintf(
                    "FATAL: thread_destroy dead thp=%p pid=%d tid=%d "
                    "stuck active on hart %d\n",
                    (void *) thp, prp ? prp->pid : -1, thp->tid, active_hart);
                crash();
            }
            SENDIPI((unsigned) active_hart, IPI_RESCHED);
            cpu_relax();
            active_hart = thread_active_hart(thp);
            active_remote = active_hart >= 0 && active_hart != (int) self;
            state = thread_state_load_acquire(thp);
        }

        if ((thp != get_active_thread(self) && state != STATE_DEAD) ||
            active_remote || creating) {
            atomic_or(&thp->flags,
                      (RTMUX_FLG_THR_KILLSELF | RTMUX_FLG_THR_ONLYME));

            /* Look again now KILLSELF is published: a thread seen running may
             * have blocked since, and an IPI does not wake it. One still
             * running finds the flag itself (user return or block recheck).
             */
            cpu_smp_mb();
            active_hart = thread_active_hart(thp);
            state = thread_state_load_acquire(thp);
            if (active_hart >= 0) {
                SENDIPI((unsigned) active_hart, IPI_RESCHED);
            } else if (state == STATE_RUNNING) {
                SENDIPI(thp->runcpu, IPI_RESCHED);
            } else if (state != STATE_DEAD) {
                /* Blocked or ready: queue it so it runs and self-reaps. A 0
                 * from force_ready (WAITPAGE/STACK, REPLY/SEND mid-xfer) is
                 * fine: whatever readies it later finds KILLSELF.
                 */
                force_ready(thp, _FORCE_KILL_SELF);
            }
            __atomic_store_n(&thp->destroy_claim, 0, __ATOMIC_RELEASE);
            return;
        }
    }

    _TRACE_TH_EMIT_DESTROY(thp);
    if (thread_state_load_acquire(thp) != STATE_DEAD) {
        /* Remove thread from any queues. */
        if (!force_ready(thp, _FORCE_KILL_SELF)) {
            /* Retry later. A self-reap came from its KILLSELF specret, which
             * cleared the flag: set it again, or the thread returns to user
             * mode alive in a process whose address space may be gone.
             */
            if (self_reap)
                atomic_or(&thp->flags,
                          (RTMUX_FLG_THR_KILLSELF | RTMUX_FLG_THR_ONLYME));
            __atomic_store_n(&thp->destroy_claim, 0, __ATOMIC_RELEASE);
            return;
        }

        /* Remove any fpu buffer before the thread becomes dead */
        if (thp->fpudata) {
            if (FPUDATA_INUSE(thp->fpudata)) {
                if (FPUDATA_CPU(thp->fpudata) != get_cpunum()) {
                    /* Live on another CPU: flush it out first. */
                    atomic_or(&thp->flags,
                              (RTMUX_FLG_THR_KILLSELF | RTMUX_FLG_THR_ONLYME));
                    SENDIPI(FPUDATA_CPU(thp->fpudata), IPI_CONTEXT_SAVE);
                    __atomic_store_n(&thp->destroy_claim, 0, __ATOMIC_RELEASE);
                    return;
                }
            }

            thread_fpu_free(thp);
        }

        if (thp->flags & RTMUX_FLG_THR_RCVINFO) {
            thp->args.ri.thp->restart = 0;
        }
        if (thp->flags & RTMUX_FLG_THR_SHORT_MSG) {
            thp->short_msg_source->restart = 0;
        }

        thp->timeout_flags = 0;
        if (thp->timeout) {
            timer_free(NULL, thp->timeout);
            thp->timeout = NULL;
        }

        /* unready, not block: thp may not be active. */
        unready(thp, STATE_DEAD);

        if (kcall_op_thread_destroy_hook) {
            kcall_op_thread_destroy_hook(thp);
        }

        sync_thread_cleanup(thp);

        /* Clear the client's link back to this server. */
        if (thp->client != 0) {
            thp->client->args.ms.server = 0;
            thp->client = 0;
        }

        /* Release the stack if it was dynamically allocated */
        if (thp->flags & RTMUX_FLG_THR_ALLOCED_STACK) {
            if (prp->flags &
                (RTMUX_FLG_PROC_TERMING | RTMUX_FLG_PROC_DESTROYALL)) {
                /* Teardown unmaps the whole address space; parking in
                 * STATE_STACK for a per-thread munmap can lose the last-thread
                 * notification and leave the parent's waitpid blocked.
                 */
                atomic_clr(&thp->flags, RTMUX_FLG_THR_ALLOCED_STACK);
            } else if (prp->pid != ROOTTASK_PID &&
                       proc_hooks->proc_stack_code) {
                if (thp->state != STATE_STACK) {
                    /* User address spaces are changed at process time. */
                    thp->state = STATE_STACK;

                    _TRACE_TH_EMIT_STATE(thp, STACK);
                    atomic_or(&thp->flags,
                              (RTMUX_FLG_THR_KILLSELF | RTMUX_FLG_THR_ONLYME));
                    atomic_clr(&thp->flags, (RTMUX_FLG_THR_TO_BE_STOPPED |
                                             RTMUX_FLG_THR_WAAA));

                    /* See sigevent_notification_roottask() (ipc/event.c). */
                    if (sigevent_notification_roottask(
                            proc_hooks->proc_stack_code, thp->priority,
                            (uintptr_t) SYNC_OWNER(thp))) {
                        /* Out of notifications: no memory left at all. */
                        CRASHCHECK(1);
                    }
                }
                __atomic_store_n(&thp->destroy_claim, 0, __ATOMIC_RELEASE);
                return;
            }
            roottask_stack_free(thp);
            atomic_clr(&thp->flags, RTMUX_FLG_THR_ALLOCED_STACK);
        }

        thread_exit_handover(prp, thp);

        /* Release attached interrupts (the process's own list). With the timers
         * handed over, a detach that released or moved an entry has drained
         * handlers on every hart; otherwise flush to wait out a timer or
         * interrupt handler still pointing at this thread.
         */
        bool drained = false;

        if (prp->flags & RTMUX_FLG_PROC_CHECK_INTR) {
            uint64_t t0 = teardown_span_begin();

            drained = interrupt_detach_owned(prp, thp);
            teardown_span_end(_TEARDOWN_SPAN_INTR_RELEASE, t0);
        }
        if (!drained)
            intrevent_flush();

        /* If requested send a death notification to a channel. */
        if (prp->death_chp &&
            (prp->death_chp->flags & RTMUX_FLG_CHF_THREAD_DEATH)) {
            notification_deliver(prp->death_chp, thp->real_priority,
                                 _NOTIFICATION_CODE_THREADDEATH, thp->tid + 1,
                                 -1, 0, NULL);
        }
    }

    /* Clean up after a SPORADIC thread, not while a scheduling change on
     * another hart (a SchedSet that pinned thp) is at it, and refuse any that
     * comes after. Here, not in the teardown above, which a thread process exit
     * stamped dead skips: every thread passes before its schedinfo is cleared,
     * and the first pass, which closes the claim, is the one that cleans up (a
     * zombie's reap comes back here). A change that outlasts the close's wait
     * is handed the cleanup instead (sched_set_handed): the schedinfo is then
     * its own until it drops its pin, and the reap below leaves the free to
     * thread_reap_poll, which waits for that.
     */
    if (sched_set_final(thp) && thp->policy == SCHED_SPORADIC)
        sched_ss_cleanup(thp);

    (void) thread_set_as_prp(thp, NULL);

    kspinlock_lock(&prp->vec_slock);
    jthp = thp->join;
    if (jthp && tthread_pin(jthp) != EOK)
        crash();
    if (!jthp && (thp->flags & RTMUX_FLG_THR_DETACHED) == 0 &&
        (prp->threads.nentries - 1 != prp->threads.nfree)) {
        kspinlock_unlock(&prp->vec_slock);

        /* Now a zombie: release the claim so the pthread_join (or process exit)
         * that re-enters thread_destroy can take it.
         */
        __atomic_store_n(&thp->destroy_claim, 0, __ATOMIC_RELEASE);
        return;
    }
    kspinlock_unlock(&prp->vec_slock);

    /* Wakeup any thread waiting to join on me. */
    if (jthp) {
        thread_join_wait_ready(jthp);
        kspinlock_lock(&prp->vec_slock);
        if (thp->join == jthp) {
            thp->join = NULL;
            join_owned = 1;
        }
        if (!join_owned && (thp->flags & RTMUX_FLG_THR_DETACHED) == 0 &&
            (prp->threads.nentries - 1 != prp->threads.nfree)) {
            kspinlock_unlock(&prp->vec_slock);
            __atomic_store_n(&thp->destroy_claim, 0, __ATOMIC_RELEASE);
            tthread_unpin(jthp);
            return;
        }
        kspinlock_unlock(&prp->vec_slock);

        if (join_owned) {
            if (jthp->state == STATE_WAITTHREAD) {
                /* This thread was being created.... */
                kcall_err(jthp, (int) (intptr_t) thp->status);
            } else {
                /* This is a normal thread death... */
                jthp->args.jo.status = thp->status;
                atomic_or(&jthp->flags, RTMUX_FLG_THR_JOIN);
                SETKSTATUS(jthp, EOK);
            }
            ready(jthp);
            if (stats_enabled) {
                join_woke = 1;
                join_wake_cycles = cpu_clock_ticks();
            }
        }
        tthread_unpin(jthp);
    }

    /* A thread that exited on its own skipped the cleanup above (already
     * STATE_DEAD), so its FP area may remain: drop the claims and free it.
     */
    if (thp->fpudata)
        thread_fpu_free(thp);

    /* Likewise the timeout timer: process exit stamps REPLY/SEND-blocked
     * threads dead without force_ready, and the reply timeout may still be
     * armed. timer_free needs an idle timer, so timeout_stop first.
     */
    if (thp->timeout) {
        timeout_stop(thp);
        timer_free(NULL, thp->timeout);
        thp->timeout = NULL;
    }

    /* A later thread may reuse this address. */
    kspinlock_lock(&thread_stop_slock);
    if (prp->hold_owner == thp)
        prp->hold_owner = NULL;
    kspinlock_unlock(&thread_stop_slock);

    /* Remove from the thread vector under vec_slock (see thread_create). */
    {
        unsigned __tid = thp->tid;
        uint64_t t0 = stats_enabled && join_woke ? cpu_clock_ticks() : 0;
        uint64_t t1;
        kspinlock_lock(&prp->vec_slock);

        /* Drop this thread's exec mark, or no thread of prp is made again. */
        if (prp->exec_thp == thp)
            prp->exec_thp = NULL;
        thp = vector_rem(&prp->threads, __tid);

        /* Last thread out: the vector is now empty. Every reap reaches this
         * vector_rem exactly once (the body reap and the pass-2 STATE_DEAD reap
         * in kext_exit_destroy_threads), whereas num_active_threads drops in
         * thread_exit_handover, which pass 2 runs early, so it cannot name the
         * last reaper. Read under vec_slock, so exactly one reaper sees it.
         */
        last_active = (prp->threads.nentries == prp->threads.nfree);

        /* Counted before the lock drops, so the emptying reap finds every
         * earlier one still freeing; it sets its mark while counted, so no reap
         * sees the count reach 0 before the mark is there.
         */
        prp->reap_inflight++;
        if (last_active)
            prp->reap_last_out = true;
        kspinlock_unlock(&prp->vec_slock);
        if (stats_enabled && join_woke) {
            t1 = cpu_clock_ticks();
            post_vec_cycles = t1 - t0;
            post_vec_end_cycles = t1;
        }
    }
    if (!thp) {
        crash();
    }

    /* Remove any CPU-specific save buffers */
    if (stats_enabled && join_woke)
        post_vec_end_cycles = cpu_clock_ticks();
    cpu_thread_destroy(thp);
    if (stats_enabled && join_woke) {
        uint64_t t1 = cpu_clock_ticks();
        post_cpu_cycles = t1 - post_vec_end_cycles;
    }

    /* sanity check before we return it to the pool */
    if (!sched_set_handed(thp))
        thp->schedinfo.rr_ticks = 0;

    /* Free the name if it was allocated */
    if (thp->name) {
        uint64_t t0 = stats_enabled && join_woke ? cpu_clock_ticks() : 0;
        size_t name_len = strlen(thp->name) + 1;
        if (name_len >= THREAD_NAME_FIXED_SIZE) {
            _sfree(thp->name, name_len);
        } else {
            object_free(thp->process, &threadname_souls, thp->name);
        }
        thp->name = NULL;
        if (stats_enabled && join_woke)
            post_name_cycles = cpu_clock_ticks() - t0;
    }

    /* RCU drain. At this point thp has been removed from prp->threads
     * (vector_rem above), so no new reader can find it, but a kcall on another
     * hart may still hold thp from an earlier lookup. Wait out every in-flight
     * tthread_rcu read section before recycling the memory.
     */
    if (stats_enabled) {
        stats_destroy_t0 = cpu_clock_ticks();
        (void) rcu_sched_synchronize_detail(&stats_busy);
        stats_destroy_t1 = cpu_clock_ticks();
        thread_prio_defer_cancel(thp);
        stats_pin_waited = tthread_wait_unpinned(thp);

        /* Freed-active gate. A hart running thp in U-mode as its pc_curthread
         * is not an RCU reader, so the drain misses it; freeing while another
         * hart names thp active lets its next trap dispatch a kcall on a
         * recycled act. This hart is fine: a KILLSELF self-destruct stays its
         * pc_curthread until kernel_exit picks the next thread.
         */
        stats_destroy_t2 = cpu_clock_ticks();
        thread_destroy_wait_inactive(thp, prp);
        stats_destroy_t3 = cpu_clock_ticks();
        stats_destroy_claim_reserved =
            __atomic_load_n(&thp->destroy_claim, __ATOMIC_RELAXED) >=
            THREAD_DESTROY_CLAIM_RESERVED_BASE;

        /* Revoke before free as in thread_soul_free, which this path cannot
         * share as it frees through object_free_track_heap_detail.
         */
        THR_EV(thp);
        sync_chains_assert_not_queued(thp, "freed");
        cap_revoke_object_all_tables(thp);
        object_free_track_heap_detail(prp, &thread_souls, thp,
                                      &stats_object_free_heap,
                                      &stats_clear_cycles, &stats_link_cycles);
        stats_destroy_t4 = cpu_clock_ticks();
        stats_have = true;
    } else {
        struct rcu_sched_grace gp;

        /* A grace period outlasting the wait (a hart in a long kernel call)
         * finishes in thread_reap_poll rather than hold this hart, and on the
         * boot hart every timer. Idle harts poll on their bounded idle timer.
         * With timers disabled no later poll may come, so wait here. So does
         * one whose scheduling change still holds the claim: the free waits for
         * its pin, which it drops once it has cleaned up.
         */
        if (kopt.disable_timer) {
            rcu_sched_synchronize();
        } else if (!rcu_sched_try_synchronize(THREAD_REAP_WAIT_NS, &gp) ||
                   (sched_set_handed(thp) &&
                    __atomic_load_n(&thp->pin_count, __ATOMIC_ACQUIRE))) {
            thread_reap_queue(thp, &gp);
            return;
        }
        thread_reap_finish(prp, thp);
        return;
    }

    /* The instrumented reap waits out its whole grace period for the stats. */
    {
        uint64_t t0 = stats_enabled && join_woke ? cpu_clock_ticks() : 0;

        thread_reap_done(prp);
        if (stats_enabled && join_woke)
            post_notify_cycles = cpu_clock_ticks() - t0;
    }
    if (stats_have)
        thread_destroy_stats_add(
            thread_destroy_cycles_to_ns(stats_destroy_t1 - stats_destroy_t0),
            thread_destroy_cycles_to_ns(stats_destroy_t2 - stats_destroy_t1),
            thread_destroy_cycles_to_ns(stats_destroy_t3 - stats_destroy_t2),
            thread_destroy_cycles_to_ns(stats_destroy_t4 - stats_destroy_t3),
            thread_destroy_cycles_to_ns(stats_clear_cycles),
            thread_destroy_cycles_to_ns(stats_link_cycles), stats_pin_waited,
            stats_object_free_heap, stats_destroy_claim_reserved, join_woke,
            join_woke ? thread_destroy_cycles_to_ns(join_wake_cycles -
                                                    destroy_entry_cycles)
                      : 0,
            join_woke ? thread_destroy_cycles_to_ns(stats_destroy_t4 -
                                                    join_wake_cycles)
                      : 0,
            join_woke ? thread_destroy_cycles_to_ns(post_vec_cycles) : 0,
            join_woke ? thread_destroy_cycles_to_ns(post_cpu_cycles) : 0,
            join_woke ? thread_destroy_cycles_to_ns(post_name_cycles) : 0,
            join_woke ? thread_destroy_cycles_to_ns(post_notify_cycles) : 0,
            &stats_busy);
}

/* Fail a thread's creation with err, which its creator's __thread_create
 * returns, and have the thread kill itself.
 */
static void thread_create_abort(thread_t *thp, int err)
{
    thp->status = (void *) (uintptr_t) err;
    atomic_or(&thp->flags, RTMUX_FLG_THR_KILLSELF | RTMUX_FLG_THR_ONLYME);
}

/* A fault touching a new thread's stack: fail the create, kill the thread. */
static void threadstack_fault(thread_t *thp, CPU_REGISTERS *reg, unsigned flags)
{
    thread_create_abort(
        thp, (thp->flags & RTMUX_FLG_THR_ALLOCED_STACK) ? ENOMEM : EINVAL);

    /* Leave the special-return context, as xfer_preempt does: with the per-CPU
     * flag still set, the specialret that reaps this KILLSELF would hit its
     * re-entry crash().
     */
    SET_XFER_HANDLER(NULL);
    unspecret_kernel();
    kernel_exit();
}

static const struct fault_handlers threadstack_fault_handlers = {
    threadstack_fault, 0};

/* Finish creating a thread where user memory is accessible and faults are
 * recoverable: validate the attributes, set up the stack (through roottask's
 * proc_stack notification outside roottask) and TLS, apply the policy, and
 * release the creator. A bad user pointer faults into threadstack_fault.
 */
void rdecl thread_specret(thread_t *thp)
{
    struct _thread_local_storage *tsp;
    const struct _thread_attr *attr;
    void *init_cc;
    uintptr_t stack_top;
    uintptr_t new_sp;
    int verify;

    /* A pass that gave its hart up before the explicit policy goes on there:
     * everything before it is done, the creator woken included.
     */
    if (thp->args.wa.sched_pending) {
        attr = thp->args.wa.real_attr;
        goto explicit_sched;
    }

    thp->status = (void *) (uintptr_t) EFAULT;
    if ((attr = thp->args.wa.attr)) {
        /* Reject unsupported attributes: a stack address or size needs a size
         * of at least PTHREAD_STACK_MIN, and an explicit policy must be valid.
         * Sporadic server attributes are not validated yet.
         */
        if (attr->flags & PTHREAD_SCOPE_PROCESS) {
            verify = ENOTSUP;
        } else if ((attr->stackaddr || attr->stacksize) &&
                   attr->stacksize < PTHREAD_STACK_MIN) {
            verify = EINVAL;
        } else if (attr->flags & PTHREAD_EXPLICIT_SCHED) {
            verify = ksched_ok(thp, attr->policy,
                               (struct sched_param *) &attr->sched_param);
        } else {
            verify = EOK;
        }

        if (verify != EOK) {
            thread_create_abort(thp, verify);
            return;
        }
    }

    /* Check if we need to allocate a stack */
    if (!(thp->flags & RTMUX_FLG_THR_ALLOCED_STACK)) {
        uintptr_t guardsize = 0;
        unsigned prealloc = 0;

        if (attr) {
            thp->un.lcl.stackaddr = attr->stackaddr;
            thp->un.lcl.stacksize = attr->stacksize;
            if (attr->stackaddr && !WR_PROBE_PTR(thp, thp->un.lcl.stackaddr,
                                                 thp->un.lcl.stacksize)) {
                thread_create_abort(thp, EINVAL);
                return;
            }
            guardsize = attr->guardsize;
            prealloc = attr->prealloc;
        }
        if (thp->un.lcl.stacksize == 0)
            thp->un.lcl.stacksize = (__cpu_flags & CPU_FLAG_MMU)
                                        ? DEF_VIRTUAL_THREAD_STACKSIZE
                                        : DEF_PHYSICAL_THREAD_STACKSIZE;
        if (!thp->un.lcl.stackaddr) {
            if (thp->process->pid != ROOTTASK_PID &&
                proc_hooks->proc_stack_code) {
                unspecret_kernel();

                if (thp->state != STATE_STACK) {
                    /* User address spaces are changed at process time. */
                    CRASHCHECK(thp != get_active_thread(get_cpunum()));

                    /* Park thp and stash the parameters before the notice:
                     * roottask's kext_stack_wait_info finds the waiter only in
                     * STATE_STACK and reads guardsize/flags/prealloc from
                     * thp->prev.thread, thp->next.thread and thp->status. A
                     * pool thread it wakes can get there first, and a miss
                     * leaves thp running on a garbage SP.
                     */
                    unready(thp, STATE_STACK);
                    thp->prev.thread = (void *) guardsize;
                    thp->next.thread = NULL;
                    thp->status = (void *) (uintptr_t) prealloc;

                    /* See sigevent_notification_roottask() (ipc/event.c). */
                    if (sigevent_notification_roottask(
                            proc_hooks->proc_stack_code, thp->priority,
                            (uintptr_t) SYNC_OWNER(thp))) {
                        /* Notification pool exhausted: undo, and kill self. */
                        thp->state = STATE_RUNNING;
                        thread_create_abort(thp, EAGAIN);
                        return;
                    }
                }
                return;
            }

            /* guardsize: roottask maps its pool stacks with a guard page. */
            if (roottask_stack_alloc(thp) != EOK) {
                thread_create_abort(thp, EAGAIN);
                return;
            }
            atomic_or(&thp->flags, RTMUX_FLG_THR_ALLOCED_STACK);
            SPECRET_PREEMPT(thp);
        }
    }

    if (attr) {
        thp->args.wa.exitfunc = attr->exitfunc;
    }

    /* Get the *real* attribute structure pointer - we may have NULL'd out
     * thp->args.wa.attr and then been preempted
     */
    attr = thp->args.wa.real_attr;
    if (thp->join && (!attr || !(attr->flags & PTHREAD_CREATE_DETACHED))) {
        atomic_clr(&thp->flags, RTMUX_FLG_THR_DETACHED);
    }

    /* Make lookups valid and end the COUNTED window in one vec_slock section,
     * which the interrupt heir pick reads it under: a thread that has run can
     * exit and must not look counted. The lock also keeps a vector_add grow
     * from losing the clear in a stale copy of the slot array.
     */
    kspinlock_lock(&thp->process->vec_slock);
    (void) vector_flag(&thp->process->threads, thp->tid, 0);
    ITF_CLR(thp, RTMUX_ITF_COUNTED);
    kspinlock_unlock(&thp->process->vec_slock);
    thp->args.wa.attr = 0;

    if (get_active_thread(get_cpunum()) != thp)
        return;

    /* Load the necessary registers for the thread to start execution. */
    stack_top =
        STACK_INIT((uintptr_t) thp->un.lcl.stackaddr, thp->un.lcl.stacksize);
    STACK_ALLOC(thp->un.lcl.tls, new_sp, stack_top, sizeof *thp->un.lcl.tls);
    STACK_ALLOC(init_cc, new_sp, new_sp, STACK_INITIAL_CALL_CONVENTION_USAGE);
    SETKSP(thp, new_sp);

    /* Could fault again while setting tls in stack... */
    SPECRET_PREEMPT(thp);

    SET_XFER_HANDLER(&threadstack_fault_handlers);

    tsp = thp->un.lcl.tls;
    {
        /* Keep __reserved2[0], the cpupage pointer get_cpunum() reads; for the
         * idle thread tsp is the live kernel TLS.
         */
        void *saved_cpupage = tsp->__reserved2[0];
        memset(tsp, 0, sizeof(*tsp));
        tsp->__reserved2[0] = saved_cpupage;
    }

    /* A zeroed call-convention area marks the stack top for tracebacks. */
    memset(init_cc, 0, STACK_INITIAL_CALL_CONVENTION_USAGE);

    if (attr) {
        tsp->__flags = attr->flags & (PTHREAD_CSTATE_MASK | PTHREAD_CTYPE_MASK);
    }
    tsp->__arg = thp->args.wa.arg;

    /* With no exit function, return to the image's default (thread_exitfunc),
     * not a sibling's, whose TLS may be unset or being unmapped.
     */
    tsp->__exitfunc = thp->args.wa.exitfunc;
    if (!tsp->__exitfunc)
        tsp->__exitfunc =
            __atomic_load_n(&thp->process->thread_exitfunc, __ATOMIC_ACQUIRE);

    tsp->__errptr = &tsp->__errval;
    if (thp->process->pid == ROOTTASK_PID) {
        tsp->__stackaddr = (uint8_t *) thp->un.lcl.stackaddr;
    } else {
        tsp->__stackaddr =
            (uint8_t *) thp->un.lcl.stackaddr + ((!attr) ? 0 : attr->guardsize);
    }
    tsp->__pid = thp->process->pid;
    tsp->__tid = (int) (thp->tid + 1); /* 1-based POSIX tid */
    tsp->__owner = SYNC_OWNER(thp);

    /* TODO: touch additional stack pages if attr->guaranteedstacksize is set */

    SET_XFER_HANDLER(NULL);

    cpu_thread_waaa(thp);

    /* Let the creator continue. Clear thp->join before the ready, or a
     * pthread_join it makes at once on another hart fails with EBUSY. Take the
     * link under vec_slock, as a kill's force_ready of the waiting creator
     * does, so exactly one of them readies it (twice would queue it twice).
     */
    {
        process_t *prp = thp->process;
        thread_t *parent = NULL;

        kspinlock_lock(&prp->vec_slock);
        if (thp->join && thp->join->state == STATE_WAITTHREAD) {
            parent = thp->join;
            thp->join = NULL;
        }
        kspinlock_unlock(&prp->vec_slock);
        if (parent)
            ready(parent);
    }

    /* Change priority only once the creator runs, to avoid an inversion. A
     * SchedSet of thp on another hart may hold the claim through a grace
     * period: rather than wait it out with a thread to switch to, give the hart
     * up and come back here (sched_pending), the special return still pending;
     * kernel_exit takes the reschedule first (RTMUX_ITF_SPECRET_YIELD).
     */
explicit_sched:
    if (attr && (attr->flags & PTHREAD_EXPLICIT_SCHED)) {
        int status = sched_set_claim(thp, thp);

        if (status == EAGAIN) {
            thp->args.wa.sched_pending = true;
            ITF_SET(thp, RTMUX_ITF_SPECRET_YIELD);
            unspecret_kernel();
            return;
        }
        thp->args.wa.sched_pending = false;
        if (status == EOK) {
            (void) sched_thread(thp, attr->policy,
                                (struct sched_param *) &attr->sched_param);
            sched_set_release(thp);
        }
    }

    /* The creator runs again: end its creation loan, after any explicit policy
     * has set the new base. A SchedSet since the create has already ended it.
     */
    if (thp->args.wa.creation_loan) {
        thp->args.wa.creation_loan = 0;
        thread_end_notification_loan(thp);

        /* Lower it and let kernel exit reschedule; never switch away here. */
        thread_prio_update(thp);
    }

    /* Only done once for the first thread running */
    if (thp->process->process_priority == 0) {
        thp->process->process_priority = thp->priority;
    }

    /* A thread born into a stopped process stops too. thread_stop_request
     * rechecks the flag under thread_stop_slock, since a continue clears it
     * before taking pending stops off each thread under that lock; a stop
     * requested after that pass would never be taken off.
     */
    if (thp->process->flags &
        (RTMUX_FLG_PROC_DEBUG_STOPPED | RTMUX_FLG_PROC_STOPPED))
        thread_stop_request(
            thp, 0, 0, RTMUX_FLG_PROC_DEBUG_STOPPED | RTMUX_FLG_PROC_STOPPED);
    atomic_clr(&thp->flags, RTMUX_FLG_THR_WAAA);
}

/* Mark every thread of thp's process DETACHED | KILLSELF and set
 * RTMUX_FLG_PROC_DESTROYALL. The caller holds prp->vec_slock: vector_add can
 * swap the slot buffer under an unlocked walk, and a joiner tests DETACHED and
 * reserves a zombie under the same lock, so one after this walk is refused.
 */
void rdecl thread_destroyall(thread_t *thp)
{
    process_t *prp = thp->process;
    thread_t *thp2;
    int tid;

    /* VECP2, not VECP: an unjoined zombie's slot is flagged invalid for
     * lookups, and it must still be detached or the process never empties.
     */
    for (tid = 0; tid < prp->threads.nentries; ++tid) {
        if ((thp2 = VECP2(thp2, &prp->threads, tid))) {
            atomic_or(&thp2->flags,
                      RTMUX_FLG_THR_DETACHED | RTMUX_FLG_THR_KILLSELF);
            /* Knock down the stack flag, faster to do it when we unmap all */
            atomic_clr(&thp2->flags, (RTMUX_FLG_THR_TO_BE_STOPPED |
                                      RTMUX_FLG_THR_ALLOCED_STACK));
        }
    }

    PROC_FLG_SET(prp, RTMUX_FLG_PROC_DESTROYALL);
}

/* Cancel a thread: one running on another CPU is flagged CANCELSELF and kicked;
 * otherwise it is sent to the process cancellation stub, or deferred via
 * CANCELSELF while mid message delivery.
 */
void rdecl thread_cancel(thread_t *thp)
{
    if (thp->state == STATE_RUNNING && thp != get_active_thread(get_cpunum())) {
        /* The thread is running on another processor in an SMP system. */
        atomic_or(&thp->flags, RTMUX_FLG_THR_CANCELSELF);
        SENDIPI(thp->runcpu, IPI_RESCHED);
        return;
    }

    /* Preempted in a ConnectDetach, which the cancel must let finish. */
    if (thp->detach_cop) {
        atomic_or(&thp->flags, RTMUX_FLG_THR_CANCELSELF);
        return;
    }

#if CONFIG_PROCESSORS_MAX > 1 && defined(CONFIG_SMP_MSGOPT)
    if (thp->internal_flags & RTMUX_ITF_MSG_DELIVERY) {
        atomic_or(&thp->flags, RTMUX_FLG_THR_CANCELSELF);
        return;
    }
#endif
    atomic_or(&thp->flags, RTMUX_FLG_THR_KCALL_ERR_SET);
    SETKIP_FUNC(thp, thp->process->canstub);
}
