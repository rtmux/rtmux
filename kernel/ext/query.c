/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <core/globals.h>
#include "ext-pid.h"
#include <private/root-proc-info.h>
#include <private/kstats.h>
#include <rt-heap.h>
#include <private/priv-calls.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include "mm-xboundary.h"
#include "as.h"
#include <load-stats.h>
#include <string.h>
#include <private/priv-args.h>

extern int cpu_pte_manipulate(struct mm_pte_manipulate *data);

#define MAX_RESTARTS 10

/* Run nano_query for a query_object call. A process_t from a process vector
 * query is counted in "querying" so process_destroy_call won't free it while a
 * reader inspects it (a destroy already past that check does not look again);
 * process_rcu spans nano_query and that write so obj stays live across the
 * mutation. A buffer too small for an interrupt snapshot fails with ERANGE.
 */
void kext_query_object(void *data)
{
    struct kcall_args_query_object *kap = data;
    thread_t *act = get_active_thread(get_cpunum());
    void *obj;
    int err = EOK;

    if (++kap->restarts > MAX_RESTARTS) {
        /* Force-completion fallback slot for a query restarted too often. */
    }
    rcu_read_lock(&process_rcu);
    obj = nano_query(kap->type, kap->index1, kap->subtype, kap->index2,
                     (unsigned *) kap->next, kap->objbuf, kap->objsize, &err);
    if (obj && (kap->type == _QUERY_PROCESS) &&
        (kap->subtype == _QUERY_PROCESS_VECTOR)) {
        process_t *prp = obj;

        (void) __atomic_fetch_add(&prp->querying, 1, __ATOMIC_RELAXED);
    }
    rcu_read_unlock(&process_rcu);

    if (err != EOK) {
        kcall_err(act, err);
        return;
    }
    SETKSTATUS(act, obj);
}

/* End one query kext_query_object counted in process_t.querying; data is the
 * pid.
 */
void kext_query_object_done(void *data)
{
    pid_t pid = (pid_t) (uintptr_t) data;
    process_t *prp = lookup_pid_rcu(pid);

    if (prp)
        (void) __atomic_fetch_sub(&prp->querying, 1, __ATOMIC_RELEASE);
    rcu_read_unlock(&process_rcu); /* no KSTATUS: the caller is void */
}

/* The threads of prp that have left the vector and are still being reaped:
 * while there are any, its last-thread notification is not yet due. Read under
 * the lock a thread leaves the vector under, once none is left there.
 */
static __attribute__((noinline, cold)) uint32_t threads_in_reap(process_t *prp)
{
    uint32_t n;

    kspinlock_lock(&prp->vec_slock);
    n = prp->reap_inflight;
    kspinlock_unlock(&prp->vec_slock);
    return n;
}

/* Snapshot the kernel-half process_t fields into roottask's buffer (layout in
 * private/root-proc-info.h). The read is lockless except for the rlimit arrays,
 * so a field the target mutates concurrently may be torn; every field is
 * advisory data the reader never dereferences, so torn means stale, never
 * unsafe.
 */
void kext_proc_query(void *data)
{
    struct kcall_args_proc_query *kap = data;
    thread_t *act = get_active_thread(get_cpunum());
    process_t *prp = lookup_pid_rcu(kap->pid);
    root_proc_info_t *out = kap->info;
    uint32_t threads;

    if (!prp || !out) {
        rcu_read_unlock(&process_rcu);
        kap->ret = ESRCH;
        SETKSTATUS(act, ESRCH);
        return;
    }

    memset(out, 0, sizeof(*out));
    out->pid = prp->pid;
    {
        /* Parent before flags, as the reparent publishes them in the other
         * order: a new parent is never seen with the ZOMBIE it cleared.
         */
        process_t *parent = __atomic_load_n(&prp->parent, __ATOMIC_ACQUIRE);

        out->parent_pid = parent ? parent->pid : 0;
    }
    out->flags = __atomic_load_n(&prp->flags, __ATOMIC_RELAXED);
    out->num_active_threads = prp->num_active_threads;
    threads = prp->threads.nentries - prp->threads.nfree;
    if (threads == 0)
        threads = threads_in_reap(prp);
    out->num_total_threads = threads;
    out->terming_priority = prp->terming_priority;
    out->process_priority = prp->process_priority;
    out->may_set_priv_priority = (prp->priv_caps & RTMUX_PRIV_CAP_SCHED) != 0;
    out->may_map_phys_ram = (prp->priv_caps & RTMUX_PRIV_CAP_PA) != 0;
#ifdef CONFIG_INSTRUMENTATION
    if (prp->priv_caps & RTMUX_PRIV_CAP_TRACE)
        trace_ring_span(&out->trace_ring_start, &out->trace_ring_end);
#endif
    out->base_addr = prp->base_addr;
    out->boundary_addr = prp->boundary_addr;
    out->max_cpu_time = prp->max_cpu_time;
    out->running_time = prp->running_time;
    out->system_time = process_system_time(prp, out->running_time);
    out->kids_running_time = prp->kids_running_time;
    out->kids_system_time = prp->kids_system_time;
    out->has_memory = !!prp->memory;
    out->sys_chp = prp->sys_chp;
    out->lcp = prp->lcp;
    out->ocb_list = prp->ocb_list;
    out->siginfo = prp->fault_siginfo;
    /* kext_proc_set_rlimit rewrites a soft/hard pair under vec_slock, so copy
     * under it too; stage on the stack so no user-buffer store is made with the
     * spinlock held.
     */
    {
        /* The hard limits follow the soft ones on both sides: one copy each. */
        unsigned long limits[2 * RLIM_NLIMITS];

        _Static_assert(
            offsetof(process_t, rlimit_vals_hard) ==
                    offsetof(process_t, rlimit_vals_soft) + sizeof limits / 2 &&
                offsetof(root_proc_info_t, rlimit_vals_hard) ==
                    offsetof(root_proc_info_t, rlimit_vals_soft) +
                        sizeof limits / 2,
            "the hard limits do not follow the soft ones");
        kspinlock_lock(&prp->vec_slock);
        memcpy(limits, (char *) prp + offsetof(process_t, rlimit_vals_soft),
               sizeof limits);
        kspinlock_unlock(&prp->vec_slock);
        memcpy((char *) out + offsetof(root_proc_info_t, rlimit_vals_soft),
               limits, sizeof limits);
    }

    if (prp->cred) {
        out->cred = prp->cred->info;
    }

    kap->ret = EOK;
    rcu_read_unlock(&process_rcu);
    SETKSTATUS(act, EOK);
}

void kext_proc_cap_stats(void *data)
{
    struct kcall_args_proc_cap_stats *kap = data;
    thread_t *act = get_active_thread(get_cpunum());
    process_t *prp = lookup_pid_rcu(kap->pid);

    if (!prp || !kap->stats) {
        rcu_read_unlock(&process_rcu);
        kap->ret = ESRCH;
        SETKSTATUS(act, ESRCH);
        return;
    }

    kap->ret = rtmux_cap_stats(&prp->endpoint_caps, kap->stats);
    rcu_read_unlock(&process_rcu);
    SETKSTATUS(act, kap->ret);
}

/* Copy one record per object pool to roottask, read under soul_slock so each
 * record is consistent. *count_out is always set; ERANGE (and no copy) if the
 * buffer is too small.
 */
void kext_soul_stats(void *data)
{
    extern _Atomic uint64_t stimer_intr_count[]; /* kernel/time/clock-core.c */
    static soul_t *const pools[KSTAT_SOUL_COUNT] = {
#define KSTAT_SOUL_PTR(name, var) [KSTAT_SOUL_##name] = &var,
        KSTAT_SOUL_LIST(KSTAT_SOUL_PTR)
#undef KSTAT_SOUL_PTR
    };
    struct kcall_args_soul_stats *kap = data;
    thread_t *act = get_active_thread(get_cpunum());
    struct kstat_soul_rec recs[KSTAT_SOUL_COUNT];
    unsigned long iflags;
    int ret = EOK;

    /* Threads reachable from a live process's thread vector, so a leak test can
     * tell souls no process holds from dispatch-pool growth. Each vector is
     * read under its vec_slock (held by vector_add/vector_rem) and the
     * RCU-sched section keeps every process_t alive. The sum is not atomic with
     * the pool counts, so a concurrent create or reap shows as a +-1.
     */
    kap->live_threads = 0;
    kap->live_timeouts = 0;
    rcu_sched_read_lock();
    for (unsigned id = 0; id < process_vector.nentries; id++) {
        process_t *prp;

        if (!(prp = vector_lookup(&process_vector, id)))
            continue;
        kspinlock_lock(&prp->vec_slock);
        kap->live_threads +=
            (unsigned) (prp->threads.nentries - prp->threads.nfree);

        /* Per-thread timeout timers, the bounded part of soul.timer.used. */
        for (unsigned t = 0; t < prp->threads.nentries; t++) {
            thread_t *thp = vector_lookup2(&prp->threads, t);

            if (thp && __atomic_load_n(&thp->timeout, __ATOMIC_RELAXED))
                kap->live_timeouts++;
        }
        kspinlock_unlock(&prp->vec_slock);
    }
    rcu_read_unlock(&process_rcu);

    if (!kap->out || !kap->count_out) {
        ret = EFAULT;
    } else {
        unsigned count = KSTAT_SOUL_COUNT;

        if (xfer_memcpy(kap->count_out, &count, sizeof count) != 0) {
            ret = EFAULT;
        } else if (kap->n < KSTAT_SOUL_COUNT) {
            ret = ERANGE;
        } else {
            iflags = kspinlock_lock_irqsave(&soul_slock);
            for (unsigned i = 0; i < KSTAT_SOUL_COUNT; i++) {
                recs[i].kind = KSTAT_REC_SOUL;
                recs[i].id = i;
                recs[i].total = pools[i]->total;
                recs[i].used = pools[i]->used;
                recs[i].reserved = pools[i]->reserved;
                recs[i].highwater = pools[i]->highwater;
            }
            kspinlock_unlock_irqrestore(&soul_slock, iflags);
            if (xfer_memcpy(kap->out, recs, sizeof recs) != 0)
                ret = EFAULT;
        }
    }

    /* Per-hart STIMER counts: each hart bumps only its own slot, so relaxed
     * loads suffice; monotonic, not a cross-hart snapshot.
     */
    kap->timer_count = num_processors;
    kap->prio_reply_overflow =
        atomic_load_explicit(&prio_reply_depth_overflow, memory_order_relaxed);
    kap->prio_reply_depth = CONFIG_PRIO_REPLY_DEPTH;
    kap->chan_gate_overflows =
        __atomic_load_n(&channel_gate_overflows, __ATOMIC_RELAXED);

    /* The realtime subset before the total it is part of, with acquire against
     * rt_heap_note's release: every request counted in the subset read here is
     * then in the total too, so rt_allocs never exceeds allocs.
     */
#ifdef CONFIG_RT_HEAP_PROFILE
    kap->heap.rt_allocs =
        atomic_load_explicit(&kheap_rt_allocs, memory_order_acquire);
#endif
    kap->heap.allocs =
        atomic_load_explicit(&kheap_postboot_allocs, memory_order_relaxed);
    kap->heap.used_bytes =
        atomic_load_explicit(&kheap_used_bytes, memory_order_relaxed);
#ifdef CONFIG_RT_HEAP_PROFILE
    kap->heap.rt_profile = 1;
    rt_heap_report();
#else
    kap->heap.rt_allocs = 0;
    kap->heap.rt_profile = 0;
#endif
    mm_load_stats(&kap->tlb);
    timer_expiry_stats(&kap->expiry);
    if (ret == EOK && kap->timer_intr && kap->timer_n) {
        uint64_t intr[CONFIG_PROCESSORS_MAX];
        unsigned n =
            num_processors < kap->timer_n ? num_processors : kap->timer_n;

        for (unsigned i = 0; i < n; i++)
            intr[i] = atomic_load_explicit(&stimer_intr_count[i],
                                           memory_order_relaxed);
        if (xfer_memcpy(kap->timer_intr, intr, n * sizeof intr[0]) != 0)
            ret = EFAULT;
    }
    kap->ret = ret;
    SETKSTATUS(act, ret);
}

void kext_proc_endpoint_cap(void *data)
{
    struct kcall_args_proc_endpoint_cap *kap = data;
    thread_t *act = get_active_thread(get_cpunum());
    process_t *prp = lookup_pid_rcu(kap->pid);
    vector_t *vec;
    connect_t *cop;
    uint32_t coid;
    int status = EOK;

    if (!prp) {
        rcu_read_unlock(&process_rcu);
        kap->ret = ESRCH;
        SETKSTATUS(act, ESRCH);
        return;
    }

    vec = (kap->coid & RTMUX_SIDE_CHANNEL) ? &prp->chancons : &prp->fdcons;
    coid = kap->coid & ~RTMUX_SIDE_CHANNEL;
    rcu_read_lock(&connobj_rcu);
    kspinlock_lock(&prp->vec_slock);
    cop = vector_lookup(vec, coid);
    if (!cop || cop->type != TYPE_CONNECTION) {
        status = EBADF;
        goto out_unlock;
    }
    if (rtmux_cap_get_or_alloc_context(&prp->endpoint_caps, cop,
                                       (uint64_t) kap->coid, cop->rights,
                                       &kap->cap) != EOK) {
        status = ENOSPC;
        goto out_unlock;
    }
    if (cop->cap == 0)
        cop->cap = kap->cap;
    kap->rights = cop->rights;
out_unlock:
    kspinlock_unlock(&prp->vec_slock);
    rcu_read_unlock(&connobj_rcu);
    rcu_read_unlock(&process_rcu);
    kap->ret = status;
    SETKSTATUS(act, status);
}

/* Mint a process capability over the target pid into the caller's
 * endpoint_caps.
 *
 * RTMUX_PRIV_CAP_PROCESS is held only by the fully-trusted process managers,
 * which already have ambient authority over every pid. Before that cap is ever
 * delegated to a less-trusted server, this mint must be restricted to the
 * caller's subtree.
 *
 * Teardown revokes every cap naming a dying process before its soul is freed,
 * so the stored pointer never resolves to a recycled soul; the pid context is a
 * defense-in-depth staleness tag. Object-wide revoke does not wait for pins, so
 * a resolver via rtmux_cap_lookup_pin_typed must process_pin the result before
 * dropping the cap pin.
 */
void kext_proc_cap_mint(void *data)
{
    struct kcall_args_proc_cap_mint *kap = data;
    thread_t *act = get_active_thread(get_cpunum());
    process_t *prp = lookup_pid_rcu(kap->pid);
    rtmux_cap_t cap = 0;
    int status;

    kap->cap = 0;

    if (!prp) {
        rcu_read_unlock(&process_rcu);
        kap->ret = ESRCH;
        SETKSTATUS(act, ESRCH);
        return;
    }
    if (kap->rights == 0 || (kap->rights & ~RTMUX_CAP_PROCESS_ALL) != 0) {
        rcu_read_unlock(&process_rcu);
        kap->ret = EINVAL;
        SETKSTATUS(act, EINVAL);
        return;
    }

    status = rtmux_cap_alloc_typed(&act->process->endpoint_caps, prp,
                                   (uint64_t) kap->pid, kap->rights,
                                   RTMUX_CAP_TYPE_PROCESS, &cap);
    rcu_read_unlock(&process_rcu);
    if (status != EOK) {
        kap->ret = ENOSPC;
        SETKSTATUS(act, ENOSPC);
        return;
    }
    kap->cap = cap;
    kap->ret = EOK;
    SETKSTATUS(act, EOK);
}

/* Report whether any thread is blocked in msg_receive on channel (pid, chid);
 * ESRCH if there is no such channel.
 */
void kext_channel_has_receivers(void *data)
{
    struct kcall_args_chan_has_recv *kap = data;
    thread_t *act = get_active_thread(get_cpunum());
    process_t *prp = lookup_pid_rcu(kap->pid);
    channel_t *chp;
    int has_receivers;

    if (!prp) {
        rcu_read_unlock(&process_rcu);
        kap->ret = ESRCH;
        SETKSTATUS(act, ESRCH);
        return;
    }
    rcu_read_lock(&connobj_rcu);
    kspinlock_lock(&prp->vec_slock);
    chp = vector_lookup(&prp->chancons, (unsigned) kap->chid);
    if (!chp || chp->type != TYPE_CHANNEL) {
        kspinlock_unlock(&prp->vec_slock);
        rcu_read_unlock(&connobj_rcu);
        rcu_read_unlock(&process_rcu);
        kap->ret = ESRCH;
        SETKSTATUS(act, ESRCH);
        return;
    }
    has_receivers = chp->receive_queue ? 1 : 0;
    kspinlock_unlock(&prp->vec_slock);
    rcu_read_unlock(&connobj_rcu);
    rcu_read_unlock(&process_rcu);
    if (kap->out)
        *kap->out = has_receivers;
    kap->ret = EOK;
    SETKSTATUS(act, EOK);
}

/* Record channel chid as the process's system notification channel, where the
 * kernel delivers process-control notifications. Registering the same channel
 * again changes nothing (libc does so to take its kept signals); another is
 * refused (EBUSY) while one is registered, so the kept-signal notice
 * (kext_signal_deliver) is only ever on the one channel, and goes with its
 * detach or destroy.
 */
void kext_proc_register_syschan(void *data)
{
    struct kcall_args_proc_register_syschan *kap = data;
    thread_t *act = get_active_thread(get_cpunum());
    process_t *prp;
    channel_t *chp;

    if (!(prp = kext_lookup_pid(act, kap->pid)))
        return;
    rcu_read_lock(&connobj_rcu);
    kspinlock_lock(&prp->vec_slock);
    chp = vector_lookup2(&prp->chancons, (unsigned) kap->chid);
    if (!chp || chp->type != TYPE_CHANNEL) {
        kspinlock_unlock(&prp->vec_slock);
        rcu_read_unlock(&connobj_rcu);
        rcu_read_unlock(&process_rcu);
        kcall_err(act, EBADF);
        return;
    }
    if (prp->sys_chp && prp->sys_chp != chp) {
        kspinlock_unlock(&prp->vec_slock);
        rcu_read_unlock(&connobj_rcu);
        rcu_read_unlock(&process_rcu);
        kcall_err(act, EBUSY);
        return;
    }
    prp->sys_chp = chp;
    kspinlock_unlock(&prp->vec_slock);
    rcu_read_unlock(&connobj_rcu);
    rcu_read_unlock(&process_rcu);
    SETKSTATUS(act, EOK);
}

/* Take a process's system channel out of use and hand back the signals nobody
 * received from it: on exec, a signal queued for the old image belongs to the
 * new one. With sys_chp cleared, later deliveries get ENXIO and roottask keeps
 * the signal. The channel is left for the caller to destroy. One instance per
 * signal survives, with the sender of the last one queued. A kept-signal notice
 * is freed with them: roottask moves what it kept to the new image itself.
 */
void kext_proc_syschan_detach(void *data)
{
    struct kcall_args_proc_syschan_detach *kap = data;
    thread_t *act = get_active_thread(get_cpunum());
    notification_t *pup, *next;
    process_t *prp;
    channel_t *chp;

    kap->sender = 0;
    kap->sigs = 0;
    if (!(prp = kext_lookup_pid(act, kap->pid)))
        return;
    rcu_read_lock(&connobj_rcu);
    kspinlock_lock(&prp->vec_slock);
    chp = prp->sys_chp;
    prp->sys_chp = NULL;
    kspinlock_unlock(&prp->vec_slock);
    if (chp) {
        kspinlock_lock(&chp->lock);
        for (pup = pril_first(&chp->send_queue); pup; pup = next) {
            uint32_t signo;

            next = pril_next(pup);
            if (TYPE_MASK(pup->type) != TYPE_NOTIFICATION ||
                pup->code != _NOTIFICATION_CODE_SIGNAL)
                continue;
            signo = (uint32_t) pup->value;
            if (signo >= 1 && signo < 64) {
                kap->sigs |= 1ULL << signo;
                kap->sender = (pid_t) ((uint64_t) pup->value >> 32);
            }
            notification_free(chp, pup);
        }
        kspinlock_unlock(&chp->lock);
    }
    rcu_read_unlock(&connobj_rcu);
    rcu_read_unlock(&process_rcu);
    SETKSTATUS(act, EOK);
}

/* Fill out_pids with parent_pid's children. A pid carries its generation, so a
 * stale one fails the caller's next per-child lookup.
 */
void kext_proc_list_children(void *data)
{
    struct kcall_args_proc_list_children *kap = data;
    thread_t *act = get_active_thread(get_cpunum());
    process_t *parent = kext_lookup_pid(act, kap->parent_pid);
    process_t *child;
    size_t count = 0;

    if (!parent)
        return;
    kspinlock_lock(&parent->vec_slock);
    for (child = parent->child; child && count < kap->max_pids;
         child = child->sibling) {
        kap->out_pids[count++] = child->pid;
    }
    kspinlock_unlock(&parent->vec_slock);
    rcu_read_unlock(&process_rcu);
    *kap->out_count = count;
    SETKSTATUS(act, EOK);
}

/* Apply proc_wait_check's side effects: update prp->flags, add the child's cpu
 * times to the parent, and say whether to send PROC_CODE_TERM.
 */
void kext_proc_wait_finalize(void *data)
{
    struct kcall_args_proc_wait_finalize *kap = data;
    thread_t *act = get_active_thread(get_cpunum());
    process_t *prp = lookup_pid_rcu(kap->child_pid);
    process_t *parent = lookup_pid_rcu(kap->parent_pid);
    int match = kap->match;

    kap->ret_match = match;
    kap->send_term_notification = 0;
    kap->terming_priority = 0;

    if (!prp || !parent) {
        rcu_read_unlock(&process_rcu);
        rcu_read_unlock(&process_rcu);
        kcall_err(act, ESRCH);
        return;
    }

    if ((uintptr_t) prp < (uintptr_t) parent) {
        kspinlock_lock(&prp->vec_slock);
        kspinlock_lock(&parent->vec_slock);
    } else if (prp != parent) {
        kspinlock_lock(&parent->vec_slock);
        kspinlock_lock(&prp->vec_slock);
    } else {
        kspinlock_lock(&prp->vec_slock);
    }

    switch (match) {
    case WEXITED:
        /* The exit is taken once: by the wait that moves it from WAITINFO to
         * WAITDONE here. Another that read the same status before that gets 0
         * and must not report it. A zombie taken is reaped (PROC_CODE_TERM);
         * one taken before it is a zombie is reaped by its own exit, which
         * finds WAITDONE.
         */
        if (!(prp->flags & RTMUX_FLG_PROC_WAITINFO)) {
            kap->ret_match = 0;
            break;
        }
        parent->kids_running_time += prp->running_time + prp->kids_running_time;
        parent->kids_system_time +=
            process_system_time(prp, prp->running_time) + prp->kids_system_time;
        PROC_FLG_CLR(prp, RTMUX_FLG_PROC_WAITINFO);
        PROC_FLG_SET(prp, RTMUX_FLG_PROC_WAITDONE);
        if (prp->flags & RTMUX_FLG_PROC_ZOMBIE) {
            kap->send_term_notification = 1;
            kap->terming_priority = prp->terming_priority;
        }
        break;
    default: /* a stop or continue: its record is what a wait takes (roottask)
              */
        break;
    }
    if (prp != parent)
        kspinlock_unlock(&parent->vec_slock);
    kspinlock_unlock(&prp->vec_slock);
    rcu_read_unlock(&process_rcu);
    rcu_read_unlock(&process_rcu);
    SETKSTATUS(act, EOK);
}

/* Set NOZOMBIE on a detaching process (roottask's proc_nozombie). */
void kext_proc_nozombie_mark(void *data)
{
    struct kcall_args_proc_nozombie_mark *kap = data;
    thread_t *act = get_active_thread(get_cpunum());
    process_t *prp = kext_lookup_pid(act, kap->pid);

    if (!prp)
        return;

    /* No WAITINFO: the process lives on, and a wait must not read it as one
     * with an exit to take (roottask answers the waits for its detach status
     * itself). One whose exit began reports that exit instead (EBUSY).
     */
    kspinlock_lock(&prp->vec_slock);
    if (prp->flags & RTMUX_FLG_PROC_TERMING) {
        kspinlock_unlock(&prp->vec_slock);
        rcu_read_unlock(&process_rcu);
        kcall_err(act, EBUSY);
        return;
    }
    PROC_FLG_SET(prp, RTMUX_FLG_PROC_NOZOMBIE);
    kspinlock_unlock(&prp->vec_slock);
    rcu_read_unlock(&process_rcu);
    SETKSTATUS(act, EOK);
}

/* Stamp prp at the start of process exit: TERMING | DESTROYALL, WAITINFO unless
 * a wait took the exit already, boundary_addr clamped to
 * VM_KERN_SPACE_BOUNDARY.
 */
void kext_proc_exit_mark(void *data)
{
    struct kcall_args_proc_exit_mark *kap = data;
    thread_t *act = get_active_thread(get_cpunum());
    process_t *prp = kext_lookup_pid(act, kap->pid);

    if (!prp)
        return;
    kspinlock_lock(&prp->vec_slock);
    PROC_FLG_SET(prp, RTMUX_FLG_PROC_TERMING | RTMUX_FLG_PROC_DESTROYALL);
    prp->boundary_addr = VM_KERN_SPACE_BOUNDARY;
    (void) kap->exit_status;

    /* An exit marked a second time (proc_terminate after _exit) may have been
     * taken in between: it is not offered again.
     */
    if (!(prp->flags & RTMUX_FLG_PROC_WAITDONE))
        PROC_FLG_SET(prp, RTMUX_FLG_PROC_WAITINFO);
    kspinlock_unlock(&prp->vec_slock);
    rcu_read_unlock(&process_rcu);
    SETKSTATUS(act, EOK);
}

/* Called from loader_exit when a spawn dies during loading. */
void kext_proc_clear_lcp(void *data)
{
    pid_t pid = (pid_t) (uintptr_t) data;
    thread_t *act = get_active_thread(get_cpunum());
    process_t *prp = kext_lookup_pid(act, pid);

    if (!prp)
        return;
    prp->lcp = NULL;
    rcu_read_unlock(&process_rcu);
    SETKSTATUS(act, EOK);
}

/* Return the full pid (with generation) of the first process at or after index,
 * and its index; ESRCH past the last. The pid is 0 for a process still being
 * created. Read in one call, so that both are of the same process, and not
 * counted in "querying": a walk has no pid to end its query by until it is
 * done.
 */
void kext_proc_index_to_pid(void *data)
{
    struct kcall_args_proc_index_to_pid *kap = data;
    thread_t *act = get_active_thread(get_cpunum());
    process_t *prp;

    rcu_read_lock(&process_rcu);
    prp = vector_search(&process_vector, kap->index, &kap->index);
    kap->pid_out = prp ? prp->pid : 0;
    rcu_read_unlock(&process_rcu);
    if (!prp) {
        kcall_err(act, ESRCH);
        return;
    }
    SETKSTATUS(act, EOK);
}

void kext_proc_set_ocb_list(void *data)
{
    struct kcall_args_proc_set_ocb_list *kap = data;
    thread_t *act = get_active_thread(get_cpunum());
    process_t *prp = kext_lookup_pid(act, kap->pid);

    if (!prp)
        return;
    kspinlock_lock(&prp->vec_slock);
    prp->ocb_list = kap->head;
    kspinlock_unlock(&prp->vec_slock);
    rcu_read_unlock(&process_rcu);
    SETKSTATUS(act, EOK);
}

void kext_proc_clear_pls(void *data)
{
    pid_t pid = (pid_t) (uintptr_t) data;
    thread_t *act = get_active_thread(get_cpunum());
    process_t *prp = kext_lookup_pid(act, pid);

    if (!prp)
        return;
    prp->pls = NULL;
    rcu_read_unlock(&process_rcu);
    SETKSTATUS(act, EOK);
}

void kext_proc_exit_finalize(void *data)
{
    struct kcall_args_proc_exit_finalize *kap = data;
    thread_t *act = get_active_thread(get_cpunum());
    process_t *prp = kext_lookup_pid(act, kap->pid);

    if (!prp)
        return;
    kspinlock_lock(&prp->vec_slock);
    PROC_FLG_CLR(prp, RTMUX_FLG_PROC_TERMING);
    prp->priv_caps = 0;
    kspinlock_unlock(&prp->vec_slock);
    rcu_read_unlock(&process_rcu);
    SETKSTATUS(act, EOK);
}

/* Update prp->flags, clear mask first. A bit outside the PRIV set/clear masks
 * fails with EINVAL before the pid is looked up.
 */
void kext_proc_flags_op(void *data)
{
    struct kcall_args_proc_flags_op *kap = data;
    thread_t *act = get_active_thread(get_cpunum());

    /* Read once: kap is the caller's memory, so the masks applied must be the
     * ones checked.
     */
    uint32_t set = __atomic_load_n(&kap->flags_set, __ATOMIC_RELAXED);
    uint32_t clear = __atomic_load_n(&kap->flags_clear, __ATOMIC_RELAXED);
    process_t *prp;

    if ((set & ~RTMUX_PRIV_PROC_FLAGS_SET) ||
        (clear & ~RTMUX_PRIV_PROC_FLAGS_CLEAR)) {
        kcall_err(act, EINVAL);
        return;
    }
    prp = kext_lookup_pid(act, kap->pid);
    if (!prp)
        return;
    kspinlock_lock(&prp->vec_slock);
    PROC_FLG_CLR(prp, clear);
    PROC_FLG_SET(prp, set);
    kap->flags_after = __atomic_load_n(&prp->flags, __ATOMIC_RELAXED);
    kspinlock_unlock(&prp->vec_slock);
    rcu_read_unlock(&process_rcu);
    SETKSTATUS(act, EOK);
}

/* prp's system time, given its running_time as run. Only the kernel's work for
 * an RLIMIT_CPU kill is system time: once the limit has fired, the user time
 * recorded then is final and anything billed after is the kill
 * (docs/rt-budgets.md, "RLIMIT_CPU stop").
 */
uint64_t process_system_time(const process_t *prp, uint64_t run)
{
    uint64_t utime = __atomic_load_n(&prp->cpu_limit_utime, __ATOMIC_RELAXED);

    if (utime-- != 0 && run > utime)
        return run - utime;
    return 0;
}

/* RLIMIT_CPU seconds to the max_cpu_time nanoseconds the tick enforces.
 * RLIM_INFINITY (or an overflowing value) stays infinite; 0 becomes 1 ns, since
 * max_cpu_time == 0 means no limit.
 */
uint64_t rlimit_cpu_to_ns(uint64_t secs)
{
    if (secs == RLIM_INFINITY || secs > RLIM_INFINITY / 1000000000ULL)
        return RLIM_INFINITY;
    return secs ? secs * 1000000000ULL : 1;
}

/* Record a settable rlimit. max_cpu_time is read locklessly by every hart's
 * tick, so it is stored atomically; the soft/hard arrays are under vec_slock.
 */
void kext_proc_set_rlimit(void *data)
{
    struct kcall_args_proc_set_rlimit *kap = data;
    thread_t *act = get_active_thread(get_cpunum());
    int res = kap->resource;
    process_t *prp;

    /* Every process has a thread, so a thread limit of zero is below its usage
     * (EINVAL); it would also leave a child spawned under it with no loader
     * thread and no way to be reaped.
     */
    if (!rlimit_settable(res) || (res == RLIMIT_NTHR && kap->cur == 0)) {
        kcall_err(act, EINVAL);
        return;
    }
    prp = kext_lookup_pid(act, kap->pid);
    if (!prp)
        return;
    kspinlock_lock(&prp->vec_slock);

    /* Validate against the stored hard limit under the lock that guards it: a
     * check against a separately read snapshot would let two threads of one
     * process interleave a lower and a raise and end with the hard limit
     * raised. There is no privilege override, so raising is EPERM.
     */
    if (kap->cur > kap->max || kap->max > prp->rlimit_vals_hard[res]) {
        int err = kap->cur > kap->max ? EINVAL : EPERM;

        kspinlock_unlock(&prp->vec_slock);
        rcu_read_unlock(&process_rcu);
        kcall_err(act, err);
        return;
    }
    __atomic_store_n(&prp->rlimit_vals_soft[res], kap->cur, __ATOMIC_RELAXED);
    prp->rlimit_vals_hard[res] = kap->max;
    if (res == RLIMIT_CPU)
        __atomic_store_n(&prp->max_cpu_time, rlimit_cpu_to_ns(kap->cur),
                         __ATOMIC_RELAXED);
    kspinlock_unlock(&prp->vec_slock);
    rcu_read_unlock(&process_rcu);
    SETKSTATUS(act, EOK);
}

/* High-water mark for the bootstrap mmap helpers, above roottask's text, data
 * and heap (all below 0xc100_0000). Bootstrap mappings live forever, so a bump
 * allocator suffices.
 */
static uintptr_t root_phys_map_va = 0xc1000000UL;

extern struct pa_quantum *pa_alloc(paddr_t size,
                                   paddr_t align,
                                   unsigned color,
                                   unsigned flags,
                                   unsigned *status_p,
                                   struct pa_restrict *restriction,
                                   paddr_t resv_size);
extern void pa_free(struct pa_quantum *paq, size_t num, paddr_t resv_size);
extern paddr_t pa_quantum_to_paddr(struct pa_quantum *pq);
extern struct pa_restrict *restrict_user;

/* Map [va_lo, va_hi] of adp to paddr, all or nothing: a partial MAP is unmapped
 * again (the UNMAP walks only tables the MAP used and allocates none). Called
 * with as_slock held; the caller completes the TLB flush after dropping it when
 * *flushp is set.
 */
static int root_map_all(address_t *adp,
                        uintptr_t va_lo,
                        uintptr_t va_hi,
                        paddr_t paddr,
                        int prot,
                        unsigned *flushp)
{
    struct mm_pte_manipulate manip;
    int r;

    manip.adp = adp;
    manip.start = va_lo;
    manip.end = va_hi + 1; /* cpu_pte_manipulate uses [start, end) */
    manip.split_end = 0;
    manip.first = 0;
    manip.paddr = paddr;
    manip.prot = (unsigned) prot;
    manip.op = PTE_OP_MAP;
    manip.special = 0;
    manip.shmem_flags = 0;
    manip.tlb_flush_pending = 0;
    r = cpu_pte_manipulate(&manip);
    if (r != EOK && manip.start > va_lo) {
        struct mm_pte_manipulate undo = manip;

        undo.end = undo.start;
        undo.start = va_lo;
        undo.op = PTE_OP_UNMAP;
        undo.tlb_flush_pending = 0;
        if (cpu_pte_manipulate(&undo) != EOK)
            crash("cannot unmap a failed roottask map");
        manip.tlb_flush_pending |= undo.tlb_flush_pending;
    }
    *flushp = manip.tlb_flush_pending;
    return r;
}

/* Map paddr into roottask's address space directly, bypassing the libc mmap
 * round trip that self-deadlocks on roottask bootstrap paths.
 */
void kext_root_mmap_phys_user(void *data)
{
    struct kcall_args_root_mmap_phys_user *kap = data;
    thread_t *act = get_active_thread(get_cpunum());
    process_t *prp = roottask_prp;
    address_t *adp;
    uintptr_t va_lo, va_hi;
    int r;

    if (!prp || !(adp = prp->memory)) {
        kap->ret = ESRCH;
        SETKSTATUS(act, ESRCH);
        return;
    }

    if (kap->paddr == 0 || kap->size == 0) {
        kap->ret = EINVAL;
        SETKSTATUS(act, EINVAL);
        return;
    }

    size_t size_rounded = ROUNDUP(kap->size, __PAGESIZE);
    if (size_rounded < kap->size) { /* ROUNDUP wrapped */
        kap->ret = EINVAL;
        SETKSTATUS(act, EINVAL);
        return;
    }

    /* as_slock serializes the high-water bump and the PTE walk on roottask's
     * as, as ksys_manipulate does; these helpers bypass it, so take it here.
     */
    kspinlock_lock(&as_slock);

    va_lo = (kap->vaddr != 0) ? kap->vaddr : root_phys_map_va;

    if (va_lo + size_rounded < va_lo ||
        va_lo + size_rounded > RTMUX_ROOTTASK_UADDR_END) {
        kspinlock_unlock(&as_slock);
        kap->ret = EINVAL;
        SETKSTATUS(act, EINVAL);
        return;
    }
    va_hi = va_lo + size_rounded - 1;

    /* cpu_pte_manipulate directly: pte_map is roottask text, which S-mode
     * cannot fetch (SUM relaxes only loads and stores).
     */
    {
        unsigned flush_pending;

        r = root_map_all(adp, va_lo, va_hi, kap->paddr, kap->prot,
                         &flush_pending);
        if (r == EOK && kap->vaddr == 0)
            root_phys_map_va = va_hi + 1;
        kspinlock_unlock(&as_slock);
        if (flush_pending)
            cpu_tlb_flush_complete();
    }
    if (r != EOK) {
        kap->ret = r;
        SETKSTATUS(act, r);
        return;
    }
    if (kap->vaddr == 0)
        kap->vaddr = va_lo;
    kap->ret = EOK;
    SETKSTATUS(act, EOK);
}

/* Allocate fresh memory and map it at roottask's next high-water slot. Used
 * before roottask has receivers, when libc mmap(MAP_ANON) would message
 * roottask itself and deadlock.
 */
void kext_root_mmap_anon_user(void *data)
{
    struct kcall_args_root_mmap_anon_user *kap = data;
    thread_t *act = get_active_thread(get_cpunum());
    process_t *prp = roottask_prp;
    address_t *adp;
    struct pa_quantum *pq;
    paddr_t paddr;
    size_t size_aligned;
    uintptr_t va_lo, va_hi;
    unsigned flush_pending;
    int r;

    if (!prp || !(adp = prp->memory)) {
        kap->ret = ESRCH;
        SETKSTATUS(act, ESRCH);
        return;
    }
    if (kap->size == 0) {
        kap->ret = EINVAL;
        SETKSTATUS(act, EINVAL);
        return;
    }

    size_aligned = ROUNDUP(kap->size, QUANTUM_SIZE);
    if (size_aligned < kap->size) { /* ROUNDUP wrapped */
        kap->ret = EINVAL;
        SETKSTATUS(act, EINVAL);
        return;
    }

    /* pa_alloc takes pa_slock; call it before as_slock so they never nest. */
    pq = pa_alloc((paddr_t) size_aligned, 0, PAQ_COLOUR_NONE, PAA_FLAG_CONTIG,
                  NULL, restrict_user, 0);
    if (!pq) {
        kap->ret = ENOMEM;
        SETKSTATUS(act, ENOMEM);
        return;
    }
    paddr = pa_quantum_to_paddr(pq);

    kspinlock_lock(&as_slock);

    va_lo = root_phys_map_va;
    if (va_lo + size_aligned < va_lo ||
        va_lo + size_aligned > RTMUX_ROOTTASK_UADDR_END) {
        kspinlock_unlock(&as_slock);
        pa_free(pq, LEN_TO_NQUANTUM(size_aligned), 0);
        kap->ret = EINVAL;
        SETKSTATUS(act, EINVAL);
        return;
    }
    va_hi = va_lo + size_aligned - 1;

    /* All or nothing: roottask retries at the same address, so a run kept after
     * a partial MAP would leak each time.
     */
    r = root_map_all(adp, va_lo, va_hi, paddr, kap->prot, &flush_pending);
    if (r == EOK)
        root_phys_map_va = va_hi + 1;
    kspinlock_unlock(&as_slock);
    if (flush_pending)
        cpu_tlb_flush_complete();
    if (r != EOK) {
        pa_free(pq, LEN_TO_NQUANTUM(size_aligned), 0);
        kap->ret = r;
        SETKSTATUS(act, r);
        return;
    }
    kap->vaddr = va_lo;
    kap->ret = EOK;
    SETKSTATUS(act, EOK);
}
