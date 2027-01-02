/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <core/globals.h>
#include "ext-pid.h"
#include <sys/procmsg.h>
#include <private/priv-args.h>

/* Load accounting of a process's address space (kernel/ext/manipulate.c). */
void mm_load_begin(process_t *prp);
void mm_load_settle(process_t *prp);

int rdecl process_pin(process_t *prp)
{
    unsigned count;

    if (!prp || prp->pid == 0)
        return ESRCH;

    count = __atomic_load_n(&prp->pin_count, __ATOMIC_RELAXED);
    for (;;) {
        if (count >= PROCESS_PIN_LIMIT)
            return EAGAIN;
        if (__atomic_compare_exchange_n(&prp->pin_count, &count, count + 1, 0,
                                        __ATOMIC_ACQUIRE, __ATOMIC_RELAXED))
            return EOK;
    }
}

/* Pin, for a debug detach, a process the caller found under process_rcu. A
 * detach has a debugger's stop to resolve and may not give up, so the limit
 * process_pin() keeps does not apply.
 */
void rdecl process_pin_reserved(process_t *prp)
{
    (void) __atomic_fetch_add(&prp->pin_count, 1, __ATOMIC_ACQUIRE);
}

void rdecl process_unpin(process_t *prp)
{
    unsigned old;

    old = __atomic_fetch_sub(&prp->pin_count, 1, __ATOMIC_RELEASE);
    if (old == 0)
        crash();
}

static void process_wait_unpinned(process_t *prp, unsigned held)
{
    while (__atomic_load_n(&prp->pin_count, __ATOMIC_ACQUIRE) != held)
        __asm__ __volatile__("" ::: "memory");
}

static void process_child_locks_lock(process_t *a, process_t *b)
{
    if (a == b) {
        kspinlock_lock(&a->vec_slock);
    } else if ((uintptr_t) a < (uintptr_t) b) {
        kspinlock_lock(&a->vec_slock);
        kspinlock_lock(&b->vec_slock);
    } else {
        kspinlock_lock(&b->vec_slock);
        kspinlock_lock(&a->vec_slock);
    }
}

static void process_child_locks_unlock(process_t *a, process_t *b)
{
    if (a == b) {
        kspinlock_unlock(&a->vec_slock);
    } else if ((uintptr_t) a < (uintptr_t) b) {
        kspinlock_unlock(&b->vec_slock);
        kspinlock_unlock(&a->vec_slock);
    } else {
        kspinlock_unlock(&a->vec_slock);
        kspinlock_unlock(&b->vec_slock);
    }
}

/* Detach every thread from target's address space before it is destroyed: the
 * threads of other processes that borrow it, from target's own borrower list,
 * then target's own threads. Neither step looks at any other process, so the
 * cost does not grow with the number of processes in the system.
 * Returns how many threads it visited.
 */
static unsigned process_clear_as_bindings(process_t *target)
{
    thread_t *thp;
    int tid;
    unsigned visited = thread_as_release_borrowers(target);

    kspinlock_lock(&target->vec_slock);
    for (tid = 0; tid < target->threads.nentries; ++tid) {
        if (VECP(thp, &target->threads, tid)) {
            thread_clear_as_prp_if(thp, target);
            visited++;
        }
    }
    kspinlock_unlock(&target->vec_slock);
    return visited;
}

/* Every process holds PROC_NOTICE_RESERVES notification_souls reservations, for
 * two notices that may not be lost for want of a soul. One is its termination
 * notice (PROC_CODE_TERM), which drives roottask's cleanup. Each sender of it
 * goes through sigevent_notification_roottask_reserved, which coalesces to one
 * queued entry per pid. The other is the kept-signal notice on its system
 * channel (kext_signal_deliver), of which there is at most one queued too. The
 * reservations go with the soul.
 */
#define PROC_NOTICE_RESERVES 2

static void process_soul_free(process_t *prp)
{
    cred_drop(prp, &prp->cred); /* a create that fails after taking it */
    object_free(NULL, &process_souls, prp);
    object_unreserve_n(&notification_souls, PROC_NOTICE_RESERVES);
}

/* Take the PROC_NOTICE_RESERVES reservations a new process holds: all of them,
 * or none.
 */
static bool process_notice_reserve(void)
{
    for (unsigned i = 0; i < PROC_NOTICE_RESERVES; i++) {
        if (!object_reserve(&notification_souls)) {
            object_unreserve_n(&notification_souls, i);
            return false;
        }
    }
    return true;
}

/* Allocate a process, create its address space, inherit the parent's
 * credential, rlimits and dispatch queue, and link it under the parent.
 *
 * Locking: process_vector_slock for vector_add/_rem, parent->vec_slock for the
 * child chain, cred_slock around cred_set, limits_slock around lookup_limits
 * and the links bump; prp's field init before vector_add is private.
 */
void kext_process_create(void *data)
{
    struct kcall_args_process_create *kap = data;
    pid_t pid;
    process_t *prp, *parent;
    thread_t *act = get_active_thread(get_cpunum());
    int status, i, gen;
    struct _cred_info info;

    if (!(parent = kext_pin_pid(act, kap->parent_pid)))
        return;

    /* The child of an exec is no new process for the caller, which gets the
     * image and keeps its pid: it must not count against RLIMIT_NPROC.
     */
    status = EAGAIN;
    if (!kap->exec &&
        parent->num_processes >= parent->rlimit_vals_soft[RLIMIT_NPROC])
        goto fail_parent;

    kspinlock_lock(&process_vector_slock);
    if ((process_vector.nentries - process_vector.nfree) >= PID_MASK - 1) {
        kspinlock_unlock(&process_vector_slock);
        goto fail_parent;
    }
    kspinlock_unlock(&process_vector_slock);

    status = ENOMEM;
    if (!process_notice_reserve())
        goto fail_parent;
    if (!(prp = object_alloc(NULL, &process_souls))) {
        object_unreserve_n(&notification_souls, PROC_NOTICE_RESERVES);
        goto fail_parent;
    }

    /* vec_slock is set up before any vector_add on prp's vectors. */
    kspinlock_init(&prp->vec_slock, LOCK_CLASS_PROCVEC, "process_t.vec_slock");
    vector_set_lock(&prp->threads, &prp->vec_slock);
    vector_set_lock(&prp->chancons, &prp->vec_slock);
    vector_set_lock(&prp->fdcons, &prp->vec_slock);
    vector_set_lock(&prp->timers, &prp->vec_slock);
    prp->pin_count = 0;
    prp->exec_thp = NULL;
    prp->exec_shell = -1;
    prp->thread_exitfunc = NULL;
    prp->as_borrowers = NULL;
    prp->as_borrow_closed = false;
    if (rtmux_cap_table_init(&prp->endpoint_caps, prp->endpoint_cap_slots,
                             RTMUX_PROCESS_ENDPOINT_CAP_SLOTS) != EOK)
        goto fail_soul;

    /* Inherit the parent's credential before prp can be looked up. */
    struct cred_spare spare = cred_spare_alloc();

    kspinlock_lock(&cred_slock);
    info = parent->cred->info;
    info.sgid = parent->cred->info.egid;
    info.suid = 0; /* the loader sets it to euid */
    status = cred_set(parent, &prp->cred, &info, &spare);
    kspinlock_unlock(&cred_slock);
    cred_spare_free(&spare);
    if (status != EOK)
        goto fail_soul;

    if (kap->parent_pid) {
        prp->flags = RTMUX_FLG_PROC_LOADING | RTMUX_FLG_PROC_NOZOMBIE;
        prp->priv_caps = RTMUX_PRIV_CAP_ALL;
        prp->lcp = kap->lcp;
    }
    snap_time(&prp->start_time, 1);

    /* Room for one thread; switched under vec_slock like every mutation, though
     * no other hart can reach prp yet.
     */
    status = ENOMEM;
    if (vector_grow(&prp->threads, 1, &prp->vec_slock) == -1)
        goto fail_soul;

    /* Grow process_vector outside the lock while it is full. */
retry_pid:
    kspinlock_lock(&process_vector_slock);
    if ((pid = vector_add(&process_vector, prp, 0)) == -1) {
        kspinlock_unlock(&process_vector_slock);
        if (vector_grow(&process_vector, 0, &process_vector_slock) == 0)
            goto retry_pid;
        goto fail_threads;
    }
    gen = pid_unique; /* advanced under this lock before an index is freed */
    kspinlock_unlock(&process_vector_slock);

    prp->boundary_addr = VM_KERN_SPACE_BOUNDARY;
    prp->pid = pid | gen;
    if ((status = vm_ops->mcreate(prp)) != EOK) {
        kspinlock_lock(&process_vector_slock);

        /* As in kext_process_destroy: never reuse this pid. */
        pid_unique = (pid_unique + (PID_MASK + 1)) & INT_MAX;
        vector_rem(&process_vector, PINDEX(pid));
        kspinlock_unlock(&process_vector_slock);

        /* The parent's pin goes first: a teardown of the parent spins for it
         * inside its kernel call, which the grace period below would wait for.
         */
        process_unpin(parent);

        /* A pid lookup may have found it (and minted a cap over it): wait the
         * readers out and revoke, as kext_process_destroy does.
         */
        rcu_sched_synchronize();
        process_wait_unpinned(prp, 0);
        cap_revoke_object_all_tables(prp);
        vector_free(&prp->threads);
        process_soul_free(prp);
        kcall_err(act, status);
        return;
    }
    mm_load_begin(prp);

    prp->seq = 1;

    /* Copy the rlimits under the parent's vec_slock, as kext_proc_set_rlimit
     * writes them. max_cpu_time is derived, not copied: a parent whose limit
     * fired has it disarmed (0), and the child inherits the limit, not that.
     */
    kspinlock_lock(&parent->vec_slock);
    for (i = 0; i < RLIM_NLIMITS; i++) {
        prp->rlimit_vals_soft[i] = parent->rlimit_vals_soft[i];
        prp->rlimit_vals_hard[i] = parent->rlimit_vals_hard[i];
    }
    kspinlock_unlock(&parent->vec_slock);
    prp->max_cpu_time = rlimit_cpu_to_ns(prp->rlimit_vals_soft[RLIMIT_CPU]);

    if (prp->rlimit_vals_soft[RLIMIT_CORE] == 0) {
        PROC_FLG_SET(prp, RTMUX_FLG_PROC_NOCOREDUMP);
    }

    prp->default_dpp = act->dpp;

    /* Use the euid snapshotted under cred_slock: a concurrent cred_set can free
     * parent->cred by now.
     */
    kspinlock_lock(&limits_slock);
    if ((prp->limits = lookup_limits(info.euid)) ||
        (prp->limits = parent->limits)) {
        prp->limits->links++;
    }
    kspinlock_unlock(&limits_slock);

    prp->child = NULL;
    __atomic_store_n(&prp->parent, parent, __ATOMIC_RELEASE);
    kspinlock_lock(&parent->vec_slock);
    prp->sibling = parent->child;
    parent->child = prp;
    ++parent->num_processes;
    kspinlock_unlock(&parent->vec_slock);
    _TRACE_PR_EMIT_CREATE(prp);

    kap->adp_out = prp->memory;
    kap->pid_out = prp->pid;

    process_unpin(parent);
    SETKSTATUS(act, prp);
    return;

fail_threads:
    vector_free(&prp->threads);
fail_soul:
    process_soul_free(prp);
fail_parent:
    process_unpin(parent);
    kcall_err(act, status);
}

/* Destroy every thread of process data (a pid), and ready every stopped one so
 * it runs its KILLSELF and self-reaps.
 */
void kext_process_destroyall(void *data)
{
    pid_t pid = (pid_t) (uintptr_t) data;
    thread_t *act = get_active_thread(get_cpunum());
    thread_t *thp;
    process_t *prp;
    int status;
    int unparked = 0;

    if (!(prp = kext_pin_pid(act, pid)))
        return;

    /* vec_slock guards valid_thp and thread_destroyall's walk; it is dropped
     * around ready(), which takes sched_slock.
     */
    kspinlock_lock(&prp->vec_slock);
    if ((thp = prp->valid_thp)) {
        status = tthread_pin(thp);
        if (status != EOK) {
            kspinlock_unlock(&prp->vec_slock);
            process_unpin(prp);
            kcall_err(act, status);
            return;
        }
        thread_destroyall(thp);
        if (thp->state == STATE_STOPPED) {
            kspinlock_unlock(&prp->vec_slock);
            unparked |= exit_ready_stopped(thp);
            kspinlock_lock(&prp->vec_slock);
        }
        tthread_unpin(thp);
    }

    /* The other stopped threads too, also on a retry that finds valid_thp gone.
     * One not parked yet fails the call with EAGAIN: the coredump path has no
     * exit pass to retry it, so process_destroy_all calls again.
     */
    for (unsigned tid = 0; tid < prp->threads.nentries; ++tid) {
        thread_t *t = vector_lookup2(&prp->threads, tid);

        if (!t || t == thp || t->state != STATE_STOPPED ||
            tthread_pin(t) != EOK)
            continue;
        kspinlock_unlock(&prp->vec_slock);
        unparked |= exit_ready_stopped(t);
        kspinlock_lock(&prp->vec_slock);
        tthread_unpin(t);
    }
    kspinlock_unlock(&prp->vec_slock);

    process_unpin(prp);
    if (unparked) {
        kcall_err(act, EAGAIN);
        return;
    }
    SETKSTATUS(act, 0);
}

/* Free dead process data (a pid): reparent its children to the kernel process,
 * drop its process_vector slot, drain RCU readers and pins, then free what it
 * holds. After rcu_sched_synchronize prp is private to this CPU.
 */
void kext_process_destroy(void *data)
{
    process_t *prp, *parent, *child;
    pid_t pid = (pid_t) (uintptr_t) data;
    thread_t *act = get_active_thread(get_cpunum());

    /* Match the whole pid and claim the teardown in one lock window: roottask
     * can send a second destroy for a pid, which must neither hit a new process
     * at a reused index nor free this one twice. A process being queried or
     * reparented answers EAGAIN, and the caller retries.
     */
    {
        int err = 0;

        kspinlock_lock(&process_vector_slock);

        /* Open-coded: the RCU-sched gate allows no plain pid-lookup helper
         * call, and this lookup holds process_vector_slock instead.
         */
        if (!(prp = vector_lookup(&process_vector, PINDEX(pid))) ||
            prp->pid != pid || prp->destroying)
            err = ESRCH;
        else if (__atomic_load_n(&prp->querying, __ATOMIC_ACQUIRE) ||
                 prp->reparenting)
            err = EAGAIN;
        else
            prp->destroying = true;
        kspinlock_unlock(&process_vector_slock);
        if (err) {
            kcall_err(act, err);
            return;
        }
    }

    _TRACE_PR_EMIT_DESTROY(prp, pid);

    for (;;) {
        process_t *proc = kernel_threads_prp;
        struct sigevent ev;
        int send_event = 0;

        process_child_locks_lock(prp, proc);
        if (!(child = prp->child)) {
            process_child_locks_unlock(prp, proc);
            break;
        }
        prp->child = child->sibling;
        if (proc_hooks->proc_threads_destroyed &&
            (((child->flags & (RTMUX_FLG_PROC_LOADING | RTMUX_FLG_PROC_TERMING |
                               RTMUX_FLG_PROC_ZOMBIE)) ==
              RTMUX_FLG_PROC_ZOMBIE) ||
             (child->flags & RTMUX_FLG_PROC_NOZOMBIE))) {
            __atomic_fetch_and(
                &child->flags,
                ~(unsigned) (RTMUX_FLG_PROC_ZOMBIE | RTMUX_FLG_PROC_WAITINFO),
                __ATOMIC_RELAXED);
            send_event = 1;
        }

        /* Flags before the new parent is published: a lockless reader that sees
         * the new parent must not still see the ZOMBIE reaped below.
         */
        __atomic_store_n(&child->parent, proc, __ATOMIC_RELEASE);
        child->sibling = proc->child;
        proc->child = child;
        --prp->num_processes;
        ++proc->num_processes;
        process_child_locks_unlock(prp, proc);

        /* The reap goes straight to roottask (sigevent_proc cannot resolve
         * ROOTTASK_COID through kernel_threads_prp), on the child's reserved
         * soul, so it cannot fail for want of one; with ZOMBIE cleared nothing
         * else would reap the child.
         */
        if (send_event) {
            int nrc;

            (*proc_hooks->proc_threads_destroyed)(child, &ev);
            nrc = sigevent_notification_roottask_reserved(
                ev.sigev_code, (unsigned) ev.sigev_priority,
                (uintptr_t) ev.sigev_value.sival_int);
            if (nrc != EOK)
                kprintf(
                    "process_destroy: pid %d: reap notification for child %d "
                    "failed (%d)\n",
                    (int) pid, (int) ev.sigev_value.sival_int, nrc);
        }

        /* The call runs again from its start: give the claim back, or it would
         * find the process taken and answer ESRCH, and nobody would finish the
         * teardown. The children moved so far stay moved.
         */
        if (NEED_PREEMPT(act)) {
            kspinlock_lock(&process_vector_slock);
            prp->destroying = false;
            kspinlock_unlock(&process_vector_slock);
            KCALL_RESTART(act);
            return;
        }
    }

    kspinlock_lock(&process_vector_slock);

    /* Advance the generation before the index is freed, under the lock
     * kext_process_create reads it under, so no later process carries the old
     * pid. The mask keeps pids positive.
     */
    pid_unique = (pid_unique + (PID_MASK + 1)) & INT_MAX;
    vector_rem(&process_vector, PINDEX(pid));
    kspinlock_unlock(&process_vector_slock);

    /* No new reader can find prp; wait out those that found it before. */
    rcu_sched_synchronize();
    process_wait_unpinned(prp, 0);

    prp->pid = 0;

    if (prp->threads.nentries && prp->threads.nentries == prp->threads.nfree)
        vector_free(&prp->threads);
    if (prp->timers.nentries && prp->timers.nentries == prp->timers.nfree)
        vector_free(&prp->timers);
    if (prp->fdcons.nentries && prp->fdcons.nentries == prp->fdcons.nfree)
        vector_free(&prp->fdcons);
    if (prp->chancons.nentries && prp->chancons.nentries == prp->chancons.nfree)
        vector_free(&prp->chancons);

    /* A debugger still attached goes with its target, its last holder: no
     * thread is left to fault into it and the pins drained above were the only
     * way a debug call could hold it. The owner's later detach finds no
     * process.
     */
    {
        debug_t *dep =
            __atomic_exchange_n(&prp->debugger, NULL, __ATOMIC_ACQ_REL);

        if (dep)
            debug_free(dep);
    }

    cred_drop(prp, &prp->cred);

    /* links and limits_list are under limits_slock, as at attach. Test the
     * captured post-decrement value, and free after the unlock: once unlinked,
     * no lookup_limits can find it.
     */
    if (prp->limits) {
        unsigned after;

        kspinlock_lock(&limits_slock);
        after = --prp->limits->links;
        if (after == 0)
            LINK1_REM(limits_list, prp->limits, limits_t);
        kspinlock_unlock(&limits_slock);
        if (after == ~0U)
            crash();
        if (after == 0)
            object_free(NULL, &limits_souls, prp->limits);
    }
    if (prp->pid)
        crash();
    if (prp->cred)
        crash();
    if (prp->alarm)
        crash();
    if (prp->nfds) {
        kprintf(
            "process destroy: pid %d nfds %u fd slots %u channel/connection "
            "slots %u\n",
            pid, (unsigned) prp->nfds,
            (unsigned) (prp->fdcons.nentries - prp->fdcons.nfree),
            (unsigned) (prp->chancons.nentries - prp->chancons.nfree));
        crash();
    }
    if (prp->chancons.vector) {
        vector_free(&prp->chancons);
    }
    if (prp->fdcons.vector) {
        vector_free(&prp->fdcons);
    }
    if (prp->threads.vector) {
        vector_free(&prp->threads);
    }
    if (prp->timers.vector) {
        vector_free(&prp->timers);
    }
    if (prp->memory) {
        kprintf(
            "process destroy: pid %d flags %#x still has an address space\n",
            pid, (unsigned) prp->flags);
        crash();
    }
    if (prp->join_queue)
        crash();
    if (prp->num_active_threads)
        crash();

    for (;;) {
        parent = __atomic_load_n(&prp->parent, __ATOMIC_ACQUIRE);
        kspinlock_lock(&parent->vec_slock);

        /* The parent's teardown moves its children under the old parent's lock,
         * so a parent still named once the lock is held stays the parent. That
         * happens at most once, so this retries at most once; the destroying
         * claim keeps kext_reparent out.
         */
        if (__atomic_load_n(&prp->parent, __ATOMIC_ACQUIRE) == parent)
            break;
        kspinlock_unlock(&parent->vec_slock);
    }
    --parent->num_processes;
    if (prp == parent->child) {
        parent->child = prp->sibling;
    } else {
        process_t *sib;

        for (sib = parent->child; sib; sib = sib->sibling) {
            if (sib->sibling == prp) {
                sib->sibling = prp->sibling;
                break;
            }
        }
    }
    /* The lock taken above, not a fresh read of prp->parent. */
    kspinlock_unlock(&parent->vec_slock);

    /* Revoke every process cap naming prp before its soul is recycled, or a cap
     * passed to another process would resolve to a reused process_t.
     */
    cap_revoke_object_all_tables(prp);
    if (!inject_process_soul_hold(prp, pid))
        object_free(NULL, &process_souls, prp);
    /* See process_soul_free. */
    object_unreserve_n(&notification_souls, PROC_NOTICE_RESERVES);
    SETKSTATUS(act, 1);
}

/* Finish loading a process; with kap->start, elect the lead thread, apply the
 * loaded credential and entry point, drop roottask's view of the address space,
 * and enter U-mode.
 *
 * Returns the loader context pointer.
 */
void kext_process_startup(void *data)
{
    struct kcall_args_process_startup *kap = data;
    thread_t *act = get_active_thread(get_cpunum());
    process_t *prp;
    struct _cred_info info;
    void *lcp;
    int status;

    if (!(prp = kext_pin_pid(act, kap->pid)))
        return;

    if ((prp->flags & RTMUX_FLG_PROC_LOADING) == 0) {
        process_unpin(prp);
        kcall_err(act, ESRCH);
        return;
    }

    lcp = prp->lcp;

    if (kap->start) {
        uintptr_t start_ip;
        thread_t *thp;

        /* Published by the loader before SPAWN_DONE. */
        start_ip = prp->initial_ip;
        if (start_ip == 0) {
            process_unpin(prp);
            kcall_err(act, ENOEXEC);
            return;
        }

        /* The grant must be a subset of the starter's own authority; checked
         * before any side effect so a refusal leaves the child untouched.
         */
        if (kap->priv_caps & ~act->process->priv_caps) {
            process_unpin(prp);
            kcall_err(act, EPERM);
            return;
        }

        /* A credential that cannot be allocated fails the start: the child must
         * not run with the saved ids it was created with.
         */
        struct cred_spare spare = cred_spare_alloc();

        kspinlock_lock(&cred_slock);
        info = prp->cred->info;
        info.suid = info.euid;
        info.sgid = info.egid;
        status = cred_set(prp, &prp->cred, &info, &spare);
        kspinlock_unlock(&cred_slock);
        cred_spare_free(&spare);
        if (status != EOK) {
            process_unpin(prp);
            kcall_err(act, status);
            return;
        }
        kspinlock_lock(&prp->vec_slock);
        thp = prp->valid_thp;

        /* valid_thp may already be cleared on the spawn-done path though the
         * one live loader thread remains: pick the first non-dead thread.
         */
        if (!thp) {
            for (unsigned i = 0; i < prp->threads.nentries; i++) {
                thread_t *t = vector_lookup(&prp->threads, i);
                if (t && t->state != STATE_DEAD) {
                    thp = t;
                    prp->valid_thp = t;
                    break;
                }
            }
        }
        if (!thp) {
            kspinlock_unlock(&prp->vec_slock);
            process_unpin(prp);
            kcall_err(act, ESRCH);
            return;
        }
        status = tthread_pin(thp);
        if (status != EOK) {
            kspinlock_unlock(&prp->vec_slock);
            process_unpin(prp);
            kcall_err(act, status);
            return;
        }
        kspinlock_unlock(&prp->vec_slock);
        /* Don't allow anything to change the IP after this point. */
        atomic_or(&thp->flags, RTMUX_FLG_THR_KCALL_ERR_SET);
        if (!(prp->flags & RTMUX_FLG_PROC_FORKED)) {
            SETKIP_FUNC(thp, start_ip);
            SETKSP(thp, prp->initial_sp);
        }

        /* The loader ran in the child's pgdir with roottask's image mapped in;
         * drop that view so the child enters U-mode isolated from roottask.
         */
        mm_roottask_view_remove(prp);
        mm_load_settle(prp);
        if (thread_set_as_prp(thp, prp) != EOK)
            crash();
        cpu_thread_enter_umode(thp);
        _TRACE_NOARGS(thp);

        prp->boundary_addr = WITHIN_BOUNDARY(prp->initial_sp, prp->initial_sp,
                                             user_boundary_addr)
                                 ? user_boundary_addr
                                 : VM_KERN_SPACE_BOUNDARY;
        PROC_FLG_CLR(prp, RTMUX_FLG_PROC_LOADING);
        prp->priv_caps = kap->priv_caps;
        prp->lcp = 0;
        _TRACE_PR_EMIT_CREATE_NAME(prp);
        tthread_unpin(thp);
    }

    process_unpin(prp);
    SETKSTATUS(act, lcp);
}

/* Publish a loading child's entry point and apply the NOZOMBIE rule of its
 * spawn flags, which come back in spawn_flags_out.
 */
void kext_proc_set_spawn(void *data)
{
    struct kcall_args_proc_set_spawn *kap = data;
    thread_t *act = get_active_thread(get_cpunum());
    process_t *prp;
    unsigned flags;

    if (!(prp = kext_lookup_pid(act, kap->pid)))
        return;

    kspinlock_lock(&prp->vec_slock);
    flags = kap->spawn_flags_in;

    /* kext_process_create leaves NOZOMBIE set; a normal spawn clears it so
     * waitpid() works. An exec's shell keeps it: nothing waits for it.
     */
    if (!(flags & (SPAWN_NOZOMBIE | SPAWN_EXEC)))
        PROC_FLG_CLR(prp, RTMUX_FLG_PROC_NOZOMBIE);

    prp->initial_ip = kap->initial_ip;
    prp->initial_sp = kap->initial_sp;

    kap->spawn_flags_out = flags;
    kspinlock_unlock(&prp->vec_slock);
    rcu_read_unlock(&process_rcu);
    SETKSTATUS(act, EOK);
}

static void process_as_release_harts(process_t *prp);
static unsigned process_clear_as_bindings(process_t *target);

/* exec() keeps the process (pid, descriptors, parent, children) and replaces
 * its image. Roottask loads the new image into a loader shell child and holds
 * both the shell's loader thread and the exec caller in replies; the swap then
 * goes in three steps, with roottask's bookkeeping between:
 *
 *   BEGIN    kill every thread of the caller's process but the caller (then
 *            roottask shuts the old address space down via process_shutdown);
 *   QUIESCE  take the shell's address space off every hart;
 *   COMMIT   give it and its entry point to the caller, which starts there
 *            when roottask replies.
 *
 * Keeping the caller through the swap means the thread vector never empties, so
 * the process is never reported as having lost its last thread. Roottask then
 * retires the shell as a process that died while loading.
 */

/* Resolve the four parties of an exec from the two rcvids roottask holds.
 * Leaves the rcvid RCU sections open (closed by lookup_rcvid_release() before a
 * wait) and pins nothing.
 *
 * Returns 0, ENOERROR when lookup_rcvid already set the error, or an errno.
 */
static int exec_parties(thread_t *act,
                        const struct kcall_args_process_exec *kap,
                        thread_t **loaderp,
                        thread_t **callerp,
                        process_t **shellp,
                        process_t **prpp)
{
    thread_t *lthp, *cthp;
    connect_t *cop, *ccop;
    process_t *shell, *prp;

    if (!(cop = lookup_rcvid(NULL, kap->lrcvid, &lthp)))
        return ENOERROR;
    if (lthp->state != STATE_REPLY || lthp->blocked_on != cop)
        return ESRCH;

    shell = lthp->process;
    prp = shell->parent;
    if (!prp || prp == shell || prp->pid != kap->ppid ||
        !(shell->flags & RTMUX_FLG_PROC_LOADING))
        return ESRCH;

    ccop = vector_lookup(&act->process->chancons, MCINDEX(kap->crcvid));
    if (!ccop || ccop->type != TYPE_CONNECTION || ccop->process != prp)
        return ESRCH;
    cthp = vector_lookup(&prp->threads, MTINDEX(kap->crcvid));
    if (!cthp || cthp->process != prp || cthp->state != STATE_REPLY ||
        cthp->blocked_on != ccop ||
        (cthp->internal_flags & RTMUX_ITF_SPECRET_PENDING))
        return ESRCH;

    *loaderp = lthp;
    *callerp = cthp;
    *shellp = shell;
    *prpp = prp;
    return EOK;
}

/* A failed begin ends the exec: clear the exec_thp mark an earlier call may
 * have set, or thread_create and every other exec stay refused. The mark is
 * this exec's if it names the caller's slot and this exec's shell, which holds
 * even with the shell gone; another exec's mark is left alone.
 */
static void exec_begin_fail(thread_t *act,
                            const struct kcall_args_process_exec *kap,
                            int rc)
{
    process_t *prp = lookup_pid_rcu(kap->ppid);

    if (prp) {
        kspinlock_lock(&prp->vec_slock);
        if (prp->exec_thp && prp->exec_shell == kap->shell_pid &&
            prp->exec_thp == vector_lookup(&prp->threads, MTINDEX(kap->crcvid)))
            prp->exec_thp = NULL;
        kspinlock_unlock(&prp->vec_slock);
    }
    rcu_read_unlock(&process_rcu);
    if (rc != ENOERROR)
        kcall_err(act, rc);
}

/* EXEC_BEGIN: take every thread of the process but the caller down. EAGAIN
 * while one is still on its way out, so roottask calls again and a thread held
 * by a delivery claim or a stack release gets to run. Any other answer ends the
 * exec.
 */
static void exec_begin(thread_t *act, const struct kcall_args_process_exec *kap)
{
    thread_t *lthp, *cthp;
    process_t *shell, *prp;
    unsigned nthreads;
    pid_t shell_pid;
    int rc;

    rc = exec_parties(act, kap, &lthp, &cthp, &shell, &prp);
    if (rc == EOK && inject_exec_begin_gone(prp, shell->pid))
        rc = ESRCH;
    if (rc != EOK) {
        exec_begin_fail(act, kap, rc);
        return;
    }

    /* Pin both, then let go of the rcvid sections: killing a thread waits for
     * every RCU reader, this call's own among them.
     */
    if ((rc = process_pin(prp)) != EOK) {
        exec_begin_fail(act, kap, rc);
        return;
    }
    if ((rc = tthread_pin(cthp)) != EOK) {
        process_unpin(prp);
        exec_begin_fail(act, kap, rc);
        return;
    }
    kspinlock_lock(&prp->vec_slock);
    if (prp->flags & (RTMUX_FLG_PROC_TERMING | RTMUX_FLG_PROC_DESTROYALL |
                      RTMUX_FLG_PROC_LOADING | RTMUX_FLG_PROC_ZOMBIE)) {
        rc = ESRCH;
    } else if (prp->exec_thp && prp->exec_thp != cthp) {
        rc = EBUSY;
    } else {
        prp->exec_thp = cthp;
        prp->exec_shell = shell->pid;
    }
    kspinlock_unlock(&prp->vec_slock);
    if (rc != EOK) {
        tthread_unpin(cthp);
        process_unpin(prp);
        exec_begin_fail(act, kap, rc);
        return;
    }

    /* Read before the release: the shell is not pinned. */
    shell_pid = shell->pid;
    lookup_rcvid_release();

    exit_destroy_threads(prp, cthp);
    if ((int) KSTATUS(act) == EOK) {
        kspinlock_lock(&prp->vec_slock);
        nthreads = prp->threads.nentries - prp->threads.nfree;
        kspinlock_unlock(&prp->vec_slock);
        if (nthreads != 1)
            kcall_err(act, EAGAIN);
    }
    if (inject_exec_begin_again(prp, shell_pid))
        kcall_err(act, EAGAIN);
    tthread_unpin(cthp);
    process_unpin(prp);
}

/* EXEC_QUIESCE: detach the shell's address space from every thread and hart, so
 * the commit can hand it over.
 */
static void exec_quiesce(thread_t *act,
                         const struct kcall_args_process_exec *kap)
{
    process_t *shell;

    if (!(shell = kext_pin_pid(act, kap->shell_pid)))
        return;

    if (!shell->memory || !(shell->flags & RTMUX_FLG_PROC_LOADING)) {
        process_unpin(shell);
        kcall_err(act, ESRCH);
        return;
    }
    (void) process_clear_as_bindings(shell);
    process_wait_unpinned(shell, 1);
    process_as_release_harts(shell);
    process_unpin(shell);
    SETKSTATUS(act, EOK);
}

/* EXEC_COMMIT: the caller takes over the shell's address space and entry point.
 * Everything is checked, and the pointer moved, in one critical section under
 * both vec_slocks, so no reader sees the address space in both processes or
 * neither. Roottask's reply then runs the caller at the entry point.
 */
static void exec_commit(thread_t *act,
                        const struct kcall_args_process_exec *kap)
{
    thread_t *lthp, *cthp;
    process_t *shell, *prp;
    struct _cred_info info;
    uintptr_t start_ip, start_sp;
    int rc;

    if ((rc = exec_parties(act, kap, &lthp, &cthp, &shell, &prp)) != EOK) {
        if (rc != ENOERROR)
            kcall_err(act, rc);
        return;
    }
    if (kap->priv_caps & ~act->process->priv_caps) {
        kcall_err(act, EPERM);
        return;
    }
    if (cthp->internal_flags & RTMUX_ITF_MSG_DELIVERY) {
        kcall_err(act, EAGAIN);
        return;
    }

    /* The loader's TLS holds the loader's identity (pid, tid, mutex owner);
     * rewrite it as the caller's, in the shell's address space, before anything
     * changes.
     */
    {
        unsigned cpu = get_cpunum();
        process_t *saved_as_prp = pcpu_array[cpu].pc_as_prp;
        struct _thread_local_storage *tls = lthp->un.lcl.tls;
        int ids[3] = {
            (int) prp->pid,
            (int) (cthp->tid + 1),
            (int) SYNC_OWNER_BITS(prp->pid, cthp->tid),
        };

        _Static_assert(
            offsetof(struct _thread_local_storage, __tid) ==
                    offsetof(struct _thread_local_storage, __pid) +
                        sizeof(int) &&
                offsetof(struct _thread_local_storage, __owner) ==
                    offsetof(struct _thread_local_storage, __tid) + sizeof(int),
            "TLS identity fields are not contiguous");
        vm_ops->as(shell, &pcpu_array[cpu].pc_as_prp);
        rc = xfer_memcpy(&tls->__pid, ids, sizeof ids);
        vm_ops->as(saved_as_prp, &pcpu_array[cpu].pc_as_prp);
        if (rc != 0) {
            kcall_err(act, EFAULT);
            return;
        }
    }

    /* Take the final credential first; failure leaves both untouched. */
    credential_t *new_cred = NULL;
    struct cred_spare spare = cred_spare_alloc();

    kspinlock_lock(&cred_slock);
    info = shell->cred->info;
    info.suid = info.euid;
    info.sgid = info.egid;
    rc = cred_set(prp, &new_cred, &info, &spare);
    kspinlock_unlock(&cred_slock);
    cred_spare_free(&spare);
    if (rc != EOK) {
        kcall_err(act, ENOMEM);
        return;
    }

    process_child_locks_lock(prp, shell);
    if (prp->exec_thp != cthp || prp->memory || !shell->memory ||
        prp->num_active_threads != 1 ||
        prp->threads.nentries - prp->threads.nfree != 1 ||
        (prp->flags & (RTMUX_FLG_PROC_TERMING | RTMUX_FLG_PROC_DESTROYALL)) ||
        !shell->initial_ip || !shell->as_borrow_closed) {
        process_child_locks_unlock(prp, shell);
        cred_drop(prp, &new_cred);
        kcall_err(act, ESRCH);
        return;
    }

    start_ip = shell->initial_ip;
    start_sp = shell->initial_sp;
    prp->memory = shell->memory;
    shell->memory = NULL;
    prp->boundary_addr = WITHIN_BOUNDARY(start_sp, start_sp, user_boundary_addr)
                             ? user_boundary_addr
                             : VM_KERN_SPACE_BOUNDARY;
    prp->initial_ip = start_ip;
    prp->initial_sp = start_sp;
    prp->base_addr = shell->base_addr;
    prp->pls = NULL;
    prp->canstub = NULL;
    prp->thread_exitfunc = NULL;
    prp->priv_caps = kap->priv_caps;
    prp->valid_thp = cthp;
    process_child_locks_unlock(prp, shell);

    /* The old image's interrupt attachments go with it. */
    if (prp->flags & RTMUX_FLG_PROC_CHECK_INTR)
        (void) interrupt_detach_owned(prp, NULL);

    /* Drop an interrupt an old attachment left pending on the caller. */
    (void) intr_take_pending(cthp);

    /* Only now may a thread be created here: one created during the sweep could
     * have lost a new interrupt attachment to it.
     */
    kspinlock_lock(&prp->vec_slock);
    prp->exec_thp = NULL;
    kspinlock_unlock(&prp->vec_slock);

    kspinlock_lock(&cred_slock);
    cred_dirty(prp);
    credential_t *old_cred = prp->cred;
    prp->cred = new_cred;
    kspinlock_unlock(&cred_slock);
    cred_drop(prp, &old_cred);

    thread_as_reopen_borrowers(prp);
    if (thread_set_as_prp(cthp, prp) != EOK)
        crash();

    /* The loader's TLS; an old kernel-allocated stack went with the old as. */
    cthp->un.lcl.tls = lthp->un.lcl.tls;
    cthp->un.lcl.stackaddr = lthp->un.lcl.stackaddr;
    cthp->un.lcl.stacksize = lthp->un.lcl.stacksize;
    atomic_clr(&cthp->flags, RTMUX_FLG_THR_ALLOCED_STACK);

    atomic_or(&cthp->flags, RTMUX_FLG_THR_KCALL_ERR_SET);
    SETKIP_FUNC(cthp, start_ip);
    SETKSP(cthp, start_sp);
    mm_roottask_view_remove(prp);
    mm_load_settle(prp);
    cpu_thread_enter_umode(cthp);
    SETKSTATUS(act, EOK);
}

void kext_process_exec(void *data)
{
    const struct kcall_args_process_exec *kap = data;
    thread_t *act = get_active_thread(get_cpunum());

    switch (kap->op) {
    case EXEC_BEGIN:
        exec_begin(act, kap);
        break;
    case EXEC_QUIESCE:
        exec_quiesce(act, kap);
        break;
    case EXEC_COMMIT:
        exec_commit(act, kap);
        break;
    default:
        kcall_err(act, EINVAL);
        break;
    }
}

void rdecl set_safe_as(unsigned cpu)
{
    /* pc_as_prp's address space is going away: switch this hart to roottask's.
     * A user thread's next kernel_exit switches anyway, so only a thread with
     * no as (idle) needs it. Not kernel_threads_prp: its memory is NULL, and a
     * switch to it is a no-op that would spin the IPI_TLB_SAFE wait forever.
     */
    thread_t *act = get_active_thread(cpu);
    if (act && act->as_prp) {
        return;
    }

    if (!roottask_prp || !roottask_prp->memory) {
        return; /* unreachable after boot; nothing safer to switch to */
    }
    vm_ops->as(roottask_prp, &pcpu_array[cpu].pc_as_prp);
}

#if defined(CONFIG_INSTRUMENTATION)
/* Address-space teardown cost: "unbind" spans process_clear_as_bindings to
 * process_wait_unpinned, "visited" counts the threads it looked at, "total"
 * runs through mdestroy. Updated lock-free, read racily by the report.
 */
static uint64_t pshut_count, pshut_unbind_sum, pshut_unbind_max;
static uint64_t pshut_visit_sum, pshut_visit_max;
static uint64_t pshut_total_sum, pshut_total_max;

static void pshut_max(uint64_t *slot, uint64_t cyc)
{
    uint64_t cur = __atomic_load_n(slot, __ATOMIC_RELAXED);

    while (cyc > cur &&
           !__atomic_compare_exchange_n(slot, &cur, cyc, 0, __ATOMIC_RELAXED,
                                        __ATOMIC_RELAXED))
        ;
}

static void pshut_record(uint64_t t0,
                         uint64_t t1,
                         uint64_t t2,
                         unsigned visited)
{
    __atomic_fetch_add(&pshut_count, 1, __ATOMIC_RELAXED);
    __atomic_fetch_add(&pshut_visit_sum, visited, __ATOMIC_RELAXED);
    pshut_max(&pshut_visit_max, visited);
    __atomic_fetch_add(&pshut_unbind_sum, t1 - t0, __ATOMIC_RELAXED);
    __atomic_fetch_add(&pshut_total_sum, t2 - t0, __ATOMIC_RELAXED);
    pshut_max(&pshut_unbind_max, t1 - t0);
    pshut_max(&pshut_total_max, t2 - t0);
}

static inline uint64_t pshut_ticks(void)
{
    return cpu_clock_ticks();
}

/* Print the teardown cost in ns. Called throttled from clock_handler next to
 * nonpreempt_report(), outside any lock.
 */
void process_shutdown_report(void)
{
    uint64_t cps = qtimeptr->cycles_per_sec ? qtimeptr->cycles_per_sec : 1;
    uint64_t n = __atomic_load_n(&pshut_count, __ATOMIC_RELAXED);
    uint64_t visit_sum = __atomic_load_n(&pshut_visit_sum, __ATOMIC_RELAXED);
    uint64_t visit_max = __atomic_load_n(&pshut_visit_max, __ATOMIC_RELAXED);
    uint64_t unbind_sum = __atomic_load_n(&pshut_unbind_sum, __ATOMIC_RELAXED);
    uint64_t unbind_max = __atomic_load_n(&pshut_unbind_max, __ATOMIC_RELAXED);
    uint64_t total_sum = __atomic_load_n(&pshut_total_sum, __ATOMIC_RELAXED);
    uint64_t total_max = __atomic_load_n(&pshut_total_max, __ATOMIC_RELAXED);

    static uint64_t last_n;

    if (__atomic_exchange_n(&last_n, n, __ATOMIC_RELAXED) == n)
        return;
    kprintf(
        "pshut: count=%llu visited_avg=%llu visited_max=%llu "
        "unbind_avg_ns=%llu unbind_max_ns=%llu "
        "total_avg_ns=%llu total_max_ns=%llu\n",
        (unsigned long long) n, (unsigned long long) (visit_sum / n),
        (unsigned long long) visit_max,
        (unsigned long long) cycles_to_ns(unbind_sum / n, cps),
        (unsigned long long) cycles_to_ns(unbind_max, cps),
        (unsigned long long) cycles_to_ns(total_sum / n, cps),
        (unsigned long long) cycles_to_ns(total_max, cps));
}
#else
static inline uint64_t pshut_ticks(void)
{
    return 0;
}

static inline void pshut_record(uint64_t t0,
                                uint64_t t1,
                                uint64_t t2,
                                unsigned visited)
{
    (void) t0;
    (void) t1;
    (void) t2;
    (void) visited;
}
#endif

/* Move every hart off prp's address space, before it is freed or handed to
 * another process by exec. Every thread is already unbound from it, so no hart
 * takes it up again.
 */
static void process_as_release_harts(process_t *prp)
{
    /* A hart left with a stale SATP would walk the freed pgdir, rewritten by
     * its next owner, as PTEs. Loop until no hart matches: per remote, send
     * IPI_TLB_SAFE (its handler runs set_safe_as), wait for the ack, then wait
     * out any message delivery using the as.
     */
#if CONFIG_PROCESSORS_MAX > 1
    {
        for (;;) {
            bool matched = false;
            uint64_t online = cpu_online_snapshot();
            for (int _hi = 0; _hi < num_processors; ++_hi) {
                unsigned i = (unsigned) _hi;
                process_t *prp0;

                if (!cpu_in_mask(online, i))
                    continue;

                /* On RISC-V 64-bit, pointer loads are atomic. */
                prp0 = *((process_t *volatile *) &pcpu_array[i].pc_as_prp);
                if (prp != prp0)
                    continue;
                matched = true;

                if (i == get_cpunum()) {
                    set_safe_as(i);
                    continue;
                }

                SENDIPI(i, IPI_TLB_SAFE);
                /* Open interrupts each spin so a sibling's IPI_CRASH can land.
                 * Re-send every 1024 spins: one IPI can be lost to a
                 * sip.SSIP/sie.SSIE race on the remote hart, and the extras are
                 * harmless.
                 */
                {
                    unsigned spins = 0;
                    while (atomic_load_explicit(&pcpu_array[i].pc_ipicmds,
                                                memory_order_acquire) &
                           IPI_TLB_SAFE) {
                        MEM_BARRIER_RW();
                        interrupt_enable();
                        interrupt_disable();
                        if ((++spins & 0x3ff) == 0) {
                            /* no new command bits, but a fresh sip.SSIP */
                            SENDIPI(i, 0);
                        }
                    }
                }

                /* Wait out a delivery in flight. RTMUX_ITF_MSG_DELIVERY is an
                 * internal_flags bit; the same bit in flags is KILLSELF, on
                 * which this would spin forever.
                 */
                for (;;) {
                    thread_t *thp;
                    MEM_BARRIER_RW();
                    thp = get_active_thread(i);
                    if (!thp || !(thp->internal_flags & RTMUX_ITF_MSG_DELIVERY))
                        break;
                    interrupt_enable();
                    interrupt_disable();
                }
            }
            if (!matched)
                break;
        }
    }
#else
    if (prp == pcpu_array[get_cpunum()].pc_as_prp)
        set_safe_as(get_cpunum());
#endif
}

/* Tear down prp's address space (NULL prp: the caller's own): unbind every
 * thread, move every hart off it, then mdestroy. The IPI round trip runs
 * without a slock. With no address space left, notify the parent and destroy
 * the calling thread instead.
 */
void kext_process_shutdown(void *data)
{
    struct kcall_args_process_shutdown *args = data;
    process_t *prp = args->prp;
    thread_t *act = get_active_thread(get_cpunum());

    if (!prp) {
        prp = act->process;
    }

    if (prp->memory) {
        uint64_t pshut_t0 = pshut_ticks();

        unsigned pshut_visited = process_clear_as_bindings(prp);

        /* Borrowers are closed and drained; only transient pins remain. */
        if (prp->as_borrowers || !prp->as_borrow_closed)
            crash();
        process_wait_unpinned(prp, 0);
        uint64_t pshut_t1 = pshut_ticks();

        process_as_release_harts(prp);
        vm_ops->mdestroy(prp);
        pshut_record(pshut_t0, pshut_t1, pshut_ticks(), pshut_visited);

        if (prp->memory || pcpu_array[get_cpunum()].pc_as_prp == prp) {
            crash();
        }
        SETKSTATUS(act, 0);
        return;
    }

    if (prp == act->process) {
        if (!args->exec) {
            if (!(prp->flags & RTMUX_FLG_PROC_NOZOMBIE)) {
                notification_notify_proc_terminated(prp->parent, prp);
            }
        }
        pcpu_array[get_cpunum()].pc_active_prp = kernel_threads_prp;
        kspinlock_lock(&prp->vec_slock);
        thread_destroyall(act);
        kspinlock_unlock(&prp->vec_slock);
    } else {
        SETKSTATUS(act, 0);
    }
}

/* Set up the active thread's TLS: with esp, copy the current TLS block to the
 * top of that stack; then record the stack on the thread.
 */
void kext_thread_tls(void *data)
{
    struct kcall_args_thread_tls *kap = data;
    thread_t *act = get_active_thread(get_cpunum());

    if (kap->esp) {
        struct _thread_local_storage *tsp;
        uintptr_t aligned_esp = kap->esp & ~(STACK_ALIGNMENT - 1);
        size_t tls_sz = sizeof *act->un.lcl.tls;
        void *olderr;

        /* esp is an unchecked pthread_create() argument: refuse one the
         * subtraction below would wrap, or one in the kernel half.
         */
        if (aligned_esp < tls_sz ||
            aligned_esp >= (uintptr_t) 0xffffffc000000000UL) {
            kcall_err(act, EFAULT);
            return;
        }

        tsp = (struct _thread_local_storage *) (aligned_esp - tls_sz);

        /* The caller's stack may be unmapped: copy fault-safely. */
        if (xfer_memcpy(tsp, act->un.lcl.tls, tls_sz) != 0) {
            kcall_err(act, EFAULT);
            return;
        }
        if (xfer_memcpy(&olderr, &act->un.lcl.tls->__errptr, sizeof olderr) !=
            0) {
            kcall_err(act, EFAULT);
            return;
        }
        if (olderr == &act->un.lcl.tls->__errval) {
            void *errptr = &tsp->__errval;

            if (xfer_memcpy(&tsp->__errptr, &errptr, sizeof errptr) != 0) {
                kcall_err(act, EFAULT);
                return;
            }
        }
        kap->tls = tsp;
    }

    {
        struct _thread_local_storage *newtls =
            kap->tls ? kap->tls : act->un.lcl.tls;
        uint8_t *stackbase = (uint8_t *) kap->stackaddr + kap->guardsize;

        /* Publish the new TLS pointer only once the last write to it worked. */
        if (xfer_memcpy(&newtls->__stackaddr, &stackbase, sizeof stackbase) !=
            0) {
            kcall_err(act, EFAULT);
            return;
        }
        act->un.lcl.tls = newtls;
    }
    act->un.lcl.stackaddr = (void *) kap->stackaddr;
    act->un.lcl.stacksize = kap->stacksize;

    SETKSTATUS(act, kap->tls);
}

/* Reparent a process onto kernel_threads_prp. It is named by full pid, since a
 * pointer roottask looked up earlier may be freed by now. The reparenting mark
 * makes kext_process_destroy answer EAGAIN until the move is done; ESRCH for a
 * stale pid or a teardown already claimed.
 */
void kext_reparent(void *data)
{
    struct reparent_args *args = data;
    pid_t pid = args->pid;
    thread_t *act = get_active_thread(get_cpunum());
    process_t *prp;
    process_t *old_parent;
    process_t *new_parent = kernel_threads_prp;
    process_t **pp;

    kspinlock_lock(&process_vector_slock);
    prp = vector_lookup(&process_vector, PINDEX(pid));
    if (!prp || prp->pid != pid || prp->destroying || prp->reparenting) {
        kspinlock_unlock(&process_vector_slock);
        kcall_err(act, ESRCH);
        return;
    }
    prp->reparenting = true;
    kspinlock_unlock(&process_vector_slock);

    /* The mark keeps this process's destroy out, but not its parent's, which
     * moves it under the old parent's lock. So a parent still named once the
     * lock is held stays the parent, and as the kernel process is never torn
     * down, this retries at most once.
     */
    for (;;) {
        old_parent = __atomic_load_n(&prp->parent, __ATOMIC_ACQUIRE);
        process_child_locks_lock(old_parent, new_parent);
        if (__atomic_load_n(&prp->parent, __ATOMIC_ACQUIRE) == old_parent)
            break;
        process_child_locks_unlock(old_parent, new_parent);
    }

    for (pp = &old_parent->child; *pp; pp = &(*pp)->sibling) {
        if (*pp == prp) {
            *pp = prp->sibling;
            break;
        }
    }
    --old_parent->num_processes;

    __atomic_store_n(&prp->parent, new_parent, __ATOMIC_RELEASE);
    prp->sibling = new_parent->child;
    new_parent->child = prp;
    ++new_parent->num_processes;

    process_child_locks_unlock(old_parent, new_parent);

    kspinlock_lock(&process_vector_slock);
    prp->reparenting = false;
    kspinlock_unlock(&process_vector_slock);
    SETKSTATUS(act, EOK);
}

/* Deliver a signal notification on the process's system channel. The channel is
 * found from the pid in one connobj_rcu section with the delivery: a process
 * may destroy its system channel at any moment. Status: EOK delivered or
 * queued, ESRCH no process or a channel being destroyed, ENXIO no system
 * channel, EAGAIN not queued for want of a soul; the caller keeps the signal.
 *
 * A signal that cannot be queued is replaced by the process's kept-signal
 * notice, a signal notification for signal 0 drawn from the reservation the
 * process holds for it (process_notice_reserve) and folded into one entry while
 * it waits. Its libc asks roottask for the kept signals when the notice comes
 * (_PROC_SYSCHAN again). The one reservation covers it because the notice is
 * only ever queued on the registered system channel, which cannot be replaced
 * while registered (kext_proc_register_syschan): detaching the channel frees it
 * with the queued signals, and destroying the channel drains it; roottask makes
 * the delivery and the detach under one lock, the process's. A notice that
 * cannot be queued either, which the reservation rules out, gives ENOMEM, and
 * the signal is not kept: kept with no notice, it would hold every later signal
 * back until an exec.
 */
void kext_signal_deliver(void *arg)
{
    struct kext_signal_args *kap = arg;
    thread_t *act = get_active_thread(get_cpunum());
    /* signo in the low 32 bits, sender pid in the high 32 (0 if none). */
    uint32_t spid = kap->sender_pid > 0 ? (uint32_t) kap->sender_pid : 0;
    uint64_t value = ((uint64_t) spid << 32) | (uint32_t) kap->signo;
    process_t *prp;
    channel_t *chp;
    int status;

    /* A terminal-generated signal (no sender, SIGINT, SIGQUIT or SIGTSTP) is
     * delivered at the interrupt thread's priority, capped below the privileged
     * band. The tty driver's request may arrive at any priority, a client's it
     * was serving when the character was drained among them, and a signal at
     * the foreground job's priority never preempts a job that spins at it.
     * Ordinary signals leave the receiver at base.
     */
    unsigned prio = RTMUX_PRIO_SERVER;
    if (!spid && (kap->signo == SIGINT || kap->signo == SIGQUIT ||
                  kap->signo == SIGTSTP)) {
        unsigned limit = min(kopt.priv_prio - 1U, RTMUX_PRIO_DEVICE_IST);
        if (limit)
            prio = limit | _NOTIFICATION_PRIO_SIGNAL;
    }

    if (!(prp = kext_pin_pid(act, kap->pid)))
        return;

    rcu_read_lock(&connobj_rcu);
    chp = __atomic_load_n(&prp->sys_chp, __ATOMIC_ACQUIRE);
    status = chp ? notification_deliver(chp, prio, _NOTIFICATION_CODE_SIGNAL,
                                        (uintptr_t) value, 0, 0, NULL)
                 : ENXIO;
    if (status == EAGAIN) {
        /* At the ordinary signals' priority, whatever signo's: the notice
         * stands for every signal kept from here on, and at a terminal signal's
         * priority it would be taken ahead of ordinary signals queued before it
         * (a SIGCONT kept behind it ahead of a queued SIGSTOP). A terminal
         * signal kept this way so loses its raised priority.
         */
        status = notification_deliver(chp, RTMUX_PRIO_SERVER,
                                      _NOTIFICATION_CODE_SIGNAL,
                                      _NOTIFICATION_SIGNAL_KEPT, 0,
                                      NOTIFICATION_DELIVER_RESERVED_FLAG, NULL);

        /* A channel whose destroy began since the first try (ESRCH) leaves the
         * process with none, so the signal is kept as one sent a moment later
         * would be (ENXIO), for the next channel registered.
         */
        if (status == EOK || status == ESRCH)
            status = EAGAIN;
        else if (status == EAGAIN)
            status = ENOMEM;
    }
    rcu_read_unlock(&connobj_rcu);
    process_unpin(prp);
    if (status == EOK)
        SETKSTATUS(act, EOK);
    else
        kcall_err(act, status);
}

/* Compose the sigevent telling roottask a process has no threads left; the
 * caller sends it with sigevent_notification_roottask_reserved. Matches
 * PROC_CODE_TERM in servers/roottask/proc/private.h.
 */
#ifndef PROC_CODE_TERM_KERN
#define PROC_CODE_TERM_KERN (SI_MINAVAIL + 1)
#endif

void proc_threads_destroyed(process_t *prp, struct sigevent *evp)
{
    evp->sigev_notify = SIGEV_NOTIFICATION;
    evp->sigev_coid = ROOTTASK_COID;
    evp->sigev_value.sival_int = prp->pid;
    evp->sigev_priority = prp->terming_priority ? prp->terming_priority : 10;
    evp->sigev_code = PROC_CODE_TERM_KERN;
}
