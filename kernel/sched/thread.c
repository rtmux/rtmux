/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <core/globals.h>
#include <user-slice.h>

static inline unsigned thread_destroy_reserve_token(void)
{
    return THREAD_DESTROY_CLAIM_RESERVED_BASE + get_cpunum();
}

static int thread_reserve_destroy(thread_t *thp)
{
    unsigned expected = 0;

    return __atomic_compare_exchange_n(&thp->destroy_claim, &expected,
                                       thread_destroy_reserve_token(), 0,
                                       __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
}

/* A pass of a join or a detach of a dead thread whose destroy claim another
 * holds: the thread's own exit, not yet done with it. That exit can wait a
 * grace period with the claim held (a sporadic thread's sched_ss_cleanup), and
 * the grace period for this hart, so report a quiescent state: the caller holds
 * no lock and looks the thread up again. There is no cap, as the grace period
 * also waits for harts in other kernel calls. True if the hart has a thread to
 * switch to: the call is set to run again, and has changed nothing yet.
 */
static bool thread_claim_wait(thread_t *act)
{
    interrupt_enable_unnested();
    rcu_sched_quiescent();
    if (GIVE_WAY_DUE(act)) {
        KCALL_RESTART(act);
        return true;
    }
    cpu_relax();
    return false;
}

/* __thread_create kcall: a thread in the caller's or (with authority) another
 * process.
 */
int kdecl ksys_thread_create(thread_t *act,
                             struct kcall_args_thread_create *kap)
{
    process_t *prp;
    struct sigevent event;
    struct _thread_attr attr_copy;
    int ret;
    bool prp_pinned;

    /* Attributes are copied in before a target is pinned; a foreign pid is
     * looked up under RCU only long enough to pin it.
     */
    if (kap->attr) {
        /* Copy in the caller's address space; the new thread may run in a
         * different one, so thread_specret reads this copy, never the pointer.
         */
        if (user_slice_get(act, &attr_copy, kap->attr, sizeof attr_copy))
            return EFAULT;
        if ((uint32_t) attr_copy.flags & ~(uint32_t) PTHREAD_ATTR_FLAGS_ALL)
            return EINVAL;
    }

    prp_pinned = false;
    if (kap->pid == act->process->pid) {
        prp = act->process;
    } else if (kap->pid) {
        prp = lookup_pid_rcu(kap->pid);
        if (prp && process_pin(prp) == EOK)
            prp_pinned = true;
        else
            prp = NULL;
        rcu_sched_read_unlock();
        if (!prp)
            return ESRCH;
    } else {
        prp = act->process;
    }

    /* A thread in another process needs RTMUX_PRIV_CAP_PROCESS or a PROCESS cap
     * naming prp with RTMUX_CAP_PROCESS_MAKE_THREAD (from rtmux_spawn_cap). The
     * type check is part of the security gate: a cap of another class naming
     * the same address must not pass. A loading child holds every cap
     * transiently, so RTMUX_FLG_PROC_LOADING is refused.
     */
    if (prp != act->process &&
        ((act->process->flags & RTMUX_FLG_PROC_LOADING) ||
         (!(act->process->priv_caps & RTMUX_PRIV_CAP_PROCESS) &&
          !rtmux_cap_has_object_typed(&act->process->endpoint_caps, prp,
                                      RTMUX_CAP_PROCESS_MAKE_THREAD,
                                      RTMUX_CAP_TYPE_PROCESS)))) {
        ret = EPERM;
        goto out;
    }

    /* thread_create reads only the entry and its argument; the rest is zero. */
    event = (struct sigevent) {
        .sigev_notify_function = kap->func,
        .sigev_value.sival_ptr = kap->arg,
    };

    ret = thread_create(act, prp, &event, THREAD_CREATE_BLOCK_FLAG,
                        kap->attr ? &attr_copy : NULL);
out:
    if (prp_pinned)
        process_unpin(prp);
    return ret;
}

/* __thread_destroy kcall. The last thread with zombies left falls through to
 * the destroy-all path; process exit is the _PROC_EXIT message, so tid -1 is
 * refused.
 */
int kdecl ksys_thread_destroy(thread_t *act,
                              struct kcall_args_thread_destroy *kap)
{
    thread_t *thp;
    process_t *prp = act->process;

    /* vec_slock is held from the lookup until thread_destroy is reached, so a
     * concurrent destroyer cannot vector_rem thp in between.
     */
    if (kap->tid == -1)
        return EINVAL;

    inject_exit_begin(prp);
    kspinlock_lock(&prp->vec_slock);
    thp = kap->tid ? vector_lookup(&prp->threads, (unsigned) (kap->tid - 1))
                   : act;
    if (!thp) {
        kspinlock_unlock(&prp->vec_slock);
        return ESRCH;
    }

    /* An explicit termination priority is held to SchedSet's privilege rule, as
     * teardown notices lend it to their receivers; one that is refused counts
     * as none, so the exit itself never fails. The default is what the thread
     * would pass to a thread it created: its client's priority while it serves
     * a request, else its base. Not act->priority: a notification or PI loan
     * the thread holds would outlive it here, on every notice the process's
     * teardown sends.
     */
    if (kap->priority > 0 && kap->priority < NUM_PRI &&
        ((prp->priv_caps & RTMUX_PRIV_CAP_SCHED) ||
         (unsigned) kap->priority < kopt.priv_prio)) {
        prp->terming_priority = (uint8_t) kap->priority;
    } else {
        prp->terming_priority = (uint8_t) thread_inherit_prio(act);
    }

    if (prp->num_active_threads > 1 ||
        (prp->threads.nentries - 1 == prp->threads.nfree)) {
        thp->status = kap->status;
        SETKSTATUS(act, EOK);
        kspinlock_unlock(&prp->vec_slock);
        thread_destroy(thp);
        /* The caller may have destroyed itself or been displaced. */
        return ENOERROR;
    }

    /* The last thread, with zombies to purge: take out all threads. The lock is
     * still held, as thread_destroyall requires.
     */
    thread_destroyall(act);
    kspinlock_unlock(&prp->vec_slock);
    return ENOERROR;
}

/* thread_destroy_all kcall: every sibling but roottask's idle threads, then the
 * caller.
 */
int kdecl ksys_thread_destroyall(thread_t *act, struct kcall_args_null *kap)
{
    int tid;
    int nentries;
    thread_t *thp;
    process_t *prp = act->process;

    /* vec_slock covers each slot lookup and the DETACHED | KILLSELF and status
     * writes, and is dropped before thread_destroy, which takes it itself.
     * nentries is snapshotted, so a thread created meanwhile is left to the
     * process-exit pass. thp is unprotected across thread_destroy.
     *
     * With ONLYME set, only a last thread runs the walk, to purge zombies.
     */
    if ((act->flags & RTMUX_FLG_THR_ONLYME) == 0 ||
        prp->num_active_threads == 1) {
        kspinlock_lock(&prp->vec_slock);
        nentries = prp->threads.nentries;
        kspinlock_unlock(&prp->vec_slock);

        for (tid = 0; tid < nentries; ++tid) {
            int kill;

            /* Detach under vec_slock: a joiner tests DETACHED and reserves a
             * zombie under the same lock, so it cannot slip in between.
             */
            kspinlock_lock(&prp->vec_slock);
            thp = VECP2(thp, &prp->threads, tid);
            kill = thp && thp != act &&
                   !(prp->pid == ROOTTASK_PID && thp->tid < num_processors);
            if (kill) {
                atomic_or(&thp->flags,
                          (RTMUX_FLG_THR_DETACHED | RTMUX_FLG_THR_KILLSELF));
                thp->status = 0;
            }
            kspinlock_unlock(&prp->vec_slock);

            if (kill) {
                thread_destroy(thp);
                atomic_clr(&act->flags, RTMUX_FLG_THR_ONLYME);
                KSYS_PREEMPT(act, ENOERROR);
            }
        }
        atomic_or(&act->flags, RTMUX_FLG_THR_DETACHED);
        act->status = 0;
    }

    thread_destroy(act);
    return ENOERROR;
}

/* thread_detach kcall: a pending joiner gets EINVAL, a dead target is reaped.
 */
int kdecl ksys_thread_detach(thread_t *act,
                             struct kcall_args_thread_detach *kap)
{
    thread_t *thp;
    thread_t *joiner = NULL;
    int wake_joiner = 0;
    process_t *prp = act->process;
    int target_dead;

    /* vec_slock covers the lookup, DETACHED and the joiner handoff; the wakeup
     * and reap take their own locks after it is dropped.
     */
retry:
    kspinlock_lock(&prp->vec_slock);
    thp = kap->tid ? vector_lookup2(&prp->threads, (unsigned) (kap->tid - 1))
                   : act;
    if (!thp || (kap->tid && thp->tid != (uint32_t) (kap->tid - 1))) {
        kspinlock_unlock(&prp->vec_slock);
        return ESRCH;
    }
    if (thp->flags & RTMUX_FLG_THR_DETACHED) {
        kspinlock_unlock(&prp->vec_slock);
        return EINVAL;
    }
    target_dead = thp->state == STATE_DEAD;
    if (target_dead && !thread_reserve_destroy(thp)) {
        kspinlock_unlock(&prp->vec_slock);
        if (thread_claim_wait(act))
            return ENOERROR;
        goto retry;
    }
    joiner = thp->join;
    if (joiner && tthread_pin(joiner) != EOK)
        crash();
    atomic_or(&thp->flags, RTMUX_FLG_THR_DETACHED);
    if (target_dead)
        thp->status = 0;
    kspinlock_unlock(&prp->vec_slock);

    if (joiner) {
        thread_join_wait_ready(joiner);
        kspinlock_lock(&prp->vec_slock);
        if (thp->join == joiner) {
            thp->join = NULL;
            wake_joiner = 1;
        }
        kspinlock_unlock(&prp->vec_slock);

        /* The link is this call's: ready the joiner itself, as an exit does
         * (thread_destroy). A force_ready finds the link gone and leaves the
         * wake to whoever took it.
         */
        if (wake_joiner) {
            kcall_err(joiner, EINVAL);
            ready(joiner);
        }
        tthread_unpin(joiner);
    }

    if (target_dead)
        thread_destroy(thp);

    return EOK;
}

/* thread_join kcall: block in STATE_JOIN, or reap a dead target. */
int kdecl ksys_thread_join(thread_t *act, struct kcall_args_thread_join *kap)
{
    thread_t *thp;
    process_t *prp = act->process;
    void *status = NULL;
    int target_dead, r = 0;
    struct user_slice status_slice;

    /* vec_slock covers the lookup, the checks and publishing the joiner.
     * WAIT_PENDING bridges the block after the unlock: detach and destroy
     * wakers spin until blocked_on is set.
     */
    inject_join_kill_window(act);
retry:
    kspinlock_lock(&prp->vec_slock);
    thp = vector_lookup2(&prp->threads, (unsigned) (kap->tid - 1));
    if (!thp || thp->tid != (uint32_t) (kap->tid - 1))
        r = ESRCH;
    else if (thp->flags & RTMUX_FLG_THR_DETACHED)
        r = EINVAL;
    else if (thp->join)
        r = EBUSY;
    else if (thp == act)
        r = EDEADLK;
    if (r) {
        kspinlock_unlock(&prp->vec_slock);
        return r;
    }
    target_dead = thp->state == STATE_DEAD;

    /* The status pointer is checked here, after every check that can refuse the
     * join and before any state is published. Later, an EFAULT would leave the
     * target's join pointing at a caller that never blocks. Earlier, a refused
     * join would touch the caller's buffer: the write check rewrites the first
     * and last byte, racing other writers.
     */
    if (user_slice_init(act, kap->status, kap->status ? sizeof status : 0,
                        sizeof status, USER_SLICE_WR, &status_slice)) {
        kspinlock_unlock(&prp->vec_slock);
        return EFAULT;
    }
    if (target_dead && !thread_reserve_destroy(thp)) {
        kspinlock_unlock(&prp->vec_slock);
        if (thread_claim_wait(act))
            return ENOERROR;
        goto retry;
    }
    if (target_dead) {
        status = thp->status;
        atomic_or(&thp->flags, RTMUX_FLG_THR_DETACHED);
        thp->status = 0;
    } else {
        if (IMTO(act, STATE_JOIN)) {
            kspinlock_unlock(&prp->vec_slock);
            return ETIMEDOUT;
        }

        if (PENDCAN(tls_flags_load(act))) {
            kspinlock_unlock(&prp->vec_slock);
            SETKIP_FUNC(act, act->process->canstub);
            return ENOERROR;
        }

        ITF_SET(act, RTMUX_ITF_WAIT_PENDING);
        cpu_smp_mb();
        thp->join = act;
    }
    kspinlock_unlock(&prp->vec_slock);

    if (!target_dead) {
        act->debug_join_tid = (pthread_t) (thp->tid + 1);
        unready(act, STATE_JOIN);
        act->blocked_on = thp;
        act->args.jo.statusptr = kap->status;
        cpu_smp_mb();
        ITF_CLR(act, RTMUX_ITF_WAIT_PENDING);
        cpu_smp_mb();
        timeout_deferred_fire(); /* join timeout that expired while arming */
        return ENOERROR;
    }

    /* Fault-safe: the page may have been unmapped since the check. The target
     * is reaped either way; its status is already consumed and it is reserved
     * for destroy.
     */
    r = user_slice_copyout(&status_slice, &status) ? EFAULT : EOK;
    act->timeout_flags = 0;
    thread_destroy(thp);
    return r;
}

/* Look up thread tid (1-based) of prp and pin it, or NULL. The thread RCU
 * section is dropped before the return: force_ready takes sched_slock, which
 * must not nest under it.
 */
static thread_t *thread_pin_tid(process_t *prp, int tid)
{
    thread_t *thp;

    rcu_read_lock(&tthread_rcu);
    thp = vector_lookup(&prp->threads, (unsigned) (tid - 1));
    if (thp && (thp->tid != (uint32_t) (tid - 1) || tthread_pin(thp) != EOK))
        thp = NULL;
    rcu_read_unlock(&tthread_rcu);
    return thp;
}

/* __thread_cancel kcall; tid 0 only records the cancel stub. */
int kdecl ksys_thread_cancel(thread_t *act,
                             struct kcall_args_thread_cancel *kap)
{
    thread_t *thp;
    process_t *prp = act->process;
    unsigned tlsflags = 0;

    /* The canstub store is last-writer-wins, as fits a process-wide setting. */
    if (kap->tid == 0) {
        act->process->canstub = kap->canstub;
        return EOK;
    }

    /* A target may be running on another hart, so its registers are never
     * written here; RTMUX_ATF_CANCEL is posted and its own hart redirects it.
     */
    if (kap->tid == (int32_t) (act->tid + 1))
        thp = act;
    else if (!(thp = thread_pin_tid(prp, kap->tid)))
        return ESRCH;

    /* Check for WAAA as stack (where tls is usually located) may not have a
     * stack yet. Read once: a birth that ends between two reads would take
     * neither the birth cancel nor the TLS's pending bit.
     */
    bool unborn = (thp->flags & RTMUX_FLG_THR_WAAA) != 0;

    if (!unborn) {
        /* The target's TLS is user memory it can unmap under us: publish
         * PENDING and read the old flags in one fault-safe atomic access (so
         * the cancel decision cannot see flags older than the publish), and
         * refuse the cancel before anything else is published if the page is
         * gone.
         */
        if (xfer_fetch_or_user((volatile unsigned *) &thp->un.lcl.tls->__flags,
                               PTHREAD_CANCEL_PENDING, &tlsflags) != 0) {
            if (thp != act)
                tthread_unpin(thp);
            return EFAULT;
        }
    }

    thp->process->canstub = kap->canstub;

    /* A target that is about to block has passed its own pending check and
     * reads as running below. If it can act on the cancel, leave word for the
     * hart that blocks it, and order both publishes before the state read
     * (thread_block_recheck).
     *
     * The target may have disabled cancellation and entered a kernel call
     * between the TLS read above and the bit, too early to refresh the bit
     * itself. Read its TLS once more behind the fence (same process, so the
     * same address space): either it saw the bit at its kernel entry, or its
     * disable is visible here and the bit comes off again.
     */
    if (thp != act) {
        if (!(tlsflags & PTHREAD_CANCEL_DISABLE))
            ITF_SET(thp, RTMUX_ITF_CANCEL_POSTED);
        cpu_smp_mb();
        if (!(tlsflags & PTHREAD_CANCEL_DISABLE) && !unborn &&
            (tls_flags_load(thp) & PTHREAD_CANCEL_DISABLE))
            ITF_CLR(thp, RTMUX_ITF_CANCEL_POSTED);
    }

    /* The wait read as cancelable below; force_ready_wait ends that one only,
     * not a later wait the target is in by the time this hart gets there.
     */
    uint32_t wake_seq = thread_wake_seq(thp);

    /* If cancelation is enabled and we are blocked, force thread ready at
     * address of cancelation handler. We also make thread birth a cancellation
     * point.
     */
    if (unborn ||
        ((tlsflags & PTHREAD_CANCEL_DISABLE) == 0 &&
         (STATE_CANCELABLE(thp) || (tlsflags & PTHREAD_CANCEL_ASYNCHRONOUS)))) {
        if (thp == act) {
            force_ready(thp, EINTR);
            thread_cancel(thp);
        } else {
            inject_cancel_stall(thp);

            /* An unborn thread or an asynchronous cancel acts wherever the
             * thread is, so its word goes up now. A deferred cancel acts only
             * in the wait read above: the wake that ends it posts the word
             * before the thread can run, and none is posted if another wake
             * ended it first.
             */
            bool direct = unborn || (tlsflags & PTHREAD_CANCEL_ASYNCHRONOUS);

            if (direct)
                atomic_fetch_or_explicit(&thp->async_flags, RTMUX_ATF_CANCEL,
                                         memory_order_release);
            force_ready_wait(thp, EINTR | (direct ? 0 : _FORCE_CANCEL),
                             wake_seq);

            /* Only a word posted here can be waiting for the running thread: a
             * deferred cancel's word goes up before the readied thread leaves
             * its kernel call, and none goes up for a wait it lost.
             */
            if (direct && thp->state == STATE_RUNNING)
                SENDIPI(thp->runcpu, IPI_RESCHED);
        }
    }

    if (thp != act)
        tthread_unpin(thp);
    return EOK;
}

/* Bring CANCEL_POSTED up to date at the start of a kernel call of act.
 *
 * The bit tells the hart that blocks act that a cancel act can act on is
 * pending: that hart cannot read act's TLS (it holds the dispatch lock, and an
 * IPC send may have switched address spaces). act may have acted on it or
 * disabled cancellation since, so the TLS is read again here. Clear, then read:
 * a canceller publishes PENDING before the bit, so a post the clear wiped is
 * seen by the read. Only called while the bit is set.
 */
void rdecl thread_cancel_posted_refresh(thread_t *act)
{
    ITF_CLR(act, RTMUX_ITF_CANCEL_POSTED);
    cpu_smp_mb();
    if (PENDCAN(tls_flags_load(act)))
        ITF_SET(act, RTMUX_ITF_CANCEL_POSTED);
}

/* Deliver a kill or a cancel that was posted while thp was on its way to block.
 *
 * A requester publishes the request (KILLSELF; CANCEL_PENDING and
 * CANCEL_POSTED), then looks at the thread; one that finds it running leaves
 * delivery to the thread, which checks before it blocks. A request published
 * between that check and the blocked state would be lost, so the blocking hart
 * looks once more after displacing thp (block_recheck_arm) and kernel_exit
 * calls this. Each side fences between its store and its load, so one sees the
 * other; force_ready claims the wait under its own lock, so both acting is
 * harmless and only the one that ends it posts the cancel word (_FORCE_CANCEL).
 *
 * CANCEL_POSTED held at the start of or during the kernel call that blocked
 * thp, and a thread cannot change its cancel state inside a kernel call, so the
 * cancel is pending and enabled. wake_seq, taken when thp was displaced, keeps
 * a late recheck from ending a later wait. thp is pinned by block_recheck_arm
 * and unpinned here.
 */
void rdecl thread_block_recheck(thread_t *thp, uint32_t wake_seq)
{
    bool held = inject_block_recheck_stall(thp);

    if (__atomic_load_n(&thp->flags, __ATOMIC_ACQUIRE) &
        RTMUX_FLG_THR_KILLSELF) {
        /* A thread that is no longer waiting is left alone by force_ready. */
        force_ready(thp, _FORCE_KILL_SELF);
    } else if ((thp->internal_flags & RTMUX_ITF_CANCEL_POSTED) &&
               STATE_CANCELABLE(thp) && thread_wake_seq(thp) == wake_seq) {
        force_ready_wait(thp, EINTR | _FORCE_CANCEL, wake_seq);
    }
    if (held)
        inject_block_recheck_done();
    tthread_unpin(thp);
}

int kdecl ksys_thread_ctl(thread_t *act, struct kcall_args_thread_ctl *kap)
{
    return kcall_op_thread_ctl(act, act, kap);
}

/* RTMUX_TCTL_INTERRUPT: break an interruptible wait of thread tid of prp with
 * EINTR. ThreadCtl passes the caller's own process, so no authority is
 * conferred; roottask names another process through kext_thread_ctl (to
 * interrupt a loader). Lookup and pin follow thread_cancel. The state test is
 * lock-free: a wait that ended in between is a no-op in force_ready. The wake
 * is the ordinary one, so a target on another hart needs no register rewrite.
 * EAGAIN when the target is not in an interruptible wait.
 */
static int thread_interrupt(thread_t *act, process_t *prp, int tid)
{
    thread_t *thp;
    int r = EAGAIN;

    if (tid <= 0)
        return EINVAL;
    if (prp == act->process && tid == (int) (act->tid + 1))
        return EAGAIN; /* the caller is running, not blocked */

    thp = thread_pin_tid(prp, tid);
    if (!thp)
        return ESRCH;

    uint32_t wake_seq = thread_wake_seq(thp);

    if (STATE_INTERRUPTIBLE(thp)) {
        force_ready_wait(thp, EINTR, wake_seq); /* only the wait seen here */
        r = EOK;
    }
    tthread_unpin(thp);
    return r;
}

/* Assumption class: architectural, tied to the RTMUX_TCTL_RUNMASK_* ABI. A
 * runmask is one 32-bit word, so at most 32 harts. Revisit trigger: a target
 * with more than 32 harts; LEGAL_CPU_BITMASK is 32 bits wide, and the assertion
 * turns a wider CONFIG_PROCESSORS_MAX into a build failure.
 */
_Static_assert(CONFIG_PROCESSORS_MAX <= 32,
               "CONFIG_PROCESSORS_MAX > 32 needs a multi-word runmask: "
               "LEGAL_CPU_BITMASK and RTMUX_TCTL_RUNMASK_* are 32 bits wide");

/* Validate len bytes at data for writing and copy them in; *s is left for the
 * reply. Non-zero on a refused or faulting buffer.
 */
static int slice_copyin_rw(thread_t *act,
                           const void *data,
                           void *buf,
                           size_t len,
                           struct user_slice *s)
{
    return user_slice_init(act, data, len, len, USER_SLICE_WR, s) ||
           user_slice_copyin(buf, s);
}

/* Check a root-only statistics request and copy its len bytes at data in; *s is
 * left for the reply.
 */
static int stats_copyin(thread_t *act,
                        const void *data,
                        void *buf,
                        size_t len,
                        struct user_slice *s)
{
    if (act->process->cred->info.euid != 0)
        return EPERM;
    return slice_copyin_rw(act, data, buf, len, s) ? EFAULT : EOK;
}

/* The RTMUX_TCTL_* commands, applied to op (which may be act). The user buffers
 * are reached only through user_slice copies.
 */
int kcall_op_thread_ctl(thread_t *act,
                        thread_t *op,
                        struct kcall_args_thread_ctl *kap)
{
    int prev;
    unsigned newmask, inherit;
    int r;
    unsigned num;
    size_t rm_len;

    struct _thread_name tn_copy, *tn = &tn_copy;
    struct {
        struct _thread_runmask hdr;
        unsigned words[2];
    } rm_copy;
    char name_in[RTMUX_FLG_THREAD_NAME_MAX];
    char name_out[RTMUX_FLG_THREAD_NAME_MAX + 1];
    size_t name_out_len;
    struct user_slice in_slice, out_slice;
    char *prev_name;
    size_t prev_name_len;
    struct _thread_destroy_stats tds;

    switch (kap->cmd) {
    case RTMUX_TCTL_IO:
        if (act != op)
            return ENOTSUP;

        /* Granted by RTMUX_PRIV_CAP_IRQ, not the root credential; a loading
         * child holds every cap transiently, so that window is excluded.
         */
        if ((act->process->flags & RTMUX_FLG_PROC_LOADING) ||
            !(act->process->priv_caps & RTMUX_PRIV_CAP_IRQ)) {
            return EPERM;
        }
        /* RTMux has no demand paging, all memory is already locked. */
        cpu_thread_priv(act);
        atomic_or(&act->flags, RTMUX_FLG_THR_IOPRIV);
        break;

    case RTMUX_TCTL_NATIVE_REPLY:
        if (act != op)
            return ENOTSUP;
        if (kap->data)
            ITF_SET(act, RTMUX_ITF_NATIVE_REPLY);
        else
            ITF_CLR(act, RTMUX_ITF_NATIVE_REPLY);
        break;

    case RTMUX_TCTL_INTERRUPT:
        return thread_interrupt(act, op->process, (int) (intptr_t) kap->data);

    case RTMUX_TCTL_ONE_THREAD_HOLD:
        if (!stop_one_thread(op->process, (int) (intptr_t) kap->data - 1,
                             RTMUX_FLG_THR_THREADS_HOLD, 0)) {
            return ESRCH;
        }
        atomic_clr(&op->flags,
                   (RTMUX_FLG_THR_TO_BE_STOPPED | RTMUX_FLG_THR_THREADS_HOLD));
        break;

    case RTMUX_TCTL_THREADS_HOLD:
        stop_threads(op->process, RTMUX_FLG_THR_THREADS_HOLD, 0);
        kspinlock_lock(&thread_stop_slock);
        if (act == op)
            op->process->hold_owner = op;
        atomic_clr(&op->flags, RTMUX_FLG_THR_THREADS_HOLD);
        if (!(op->process->flags &
              (RTMUX_FLG_PROC_DEBUG_STOPPED | RTMUX_FLG_PROC_COREDUMP)))
            atomic_clr(&op->flags, RTMUX_FLG_THR_TO_BE_STOPPED);
        kspinlock_unlock(&thread_stop_slock);
        break;

    case RTMUX_TCTL_ONE_THREAD_CONT:
        if (!cont_one_thread(op->process, (int) (intptr_t) kap->data - 1,
                             RTMUX_FLG_THR_THREADS_HOLD, false)) {
            return ESRCH;
        }
        break;

    case RTMUX_TCTL_THREADS_CONT:
        cont_threads(op->process, RTMUX_FLG_THR_THREADS_HOLD);
        break;

    case RTMUX_TCTL_RUNMASK:
        if (set_runmask(op, (unsigned) (uintptr_t) kap->data) != 0)
            return ENOERROR;
        break;
    case RTMUX_TCTL_RUNMASK_GET_AND_SET_INHERIT:
        num = RMSK_SIZE(num_processors);
#ifndef NDEBUG
        if (num > 1)
            crash();
#endif

        /* Copied in whole before any member is read; this kcall arms no fault
         * handler of its own. hdr.size must be RMSK_SIZE(), so where the second
         * array starts is unambiguous.
         */
        rm_len = sizeof(struct _thread_runmask) + 2 * num * sizeof(unsigned);
        if (user_slice_init(act, kap->data, rm_len, sizeof rm_copy,
                            USER_SLICE_RD, &in_slice) ||
            user_slice_copyin(&rm_copy, &in_slice))
            return EFAULT;
        if (rm_copy.hdr.size != num)
            return EINVAL;

        /* set_runmask() checks the run mask itself. */
        newmask = rm_copy.words[0];
        inherit = rm_copy.words[1];
        if (inherit != 0 && (inherit & LEGAL_CPU_BITMASK) == 0)
            return EINVAL;

        /* Copied out before set_runmask(), so a refused buffer leaves the masks
         * untouched.
         */
        if (user_slice_init(act, kap->data, rm_len, sizeof rm_copy,
                            USER_SLICE_WR, &out_slice))
            return EFAULT;
        rm_copy.words[0] = (unsigned) (~op->runmask & LEGAL_CPU_BITMASK);
        rm_copy.words[1] =
            (unsigned) (~op->default_runmask & LEGAL_CPU_BITMASK);
        if (user_slice_copyout(&out_slice, &rm_copy))
            return EFAULT;

        /* The inherit mask goes first: set_runmask() may move the caller to
         * another hart, where it runs on while this call returns here. A run
         * mask that set_runmask() will refuse changes neither mask.
         */
        if (inherit != 0 &&
            (newmask == 0 || (newmask & LEGAL_CPU_BITMASK) != 0))
            op->default_runmask = ~inherit;
        if (newmask != 0 && set_runmask(op, newmask) != 0)
            return ENOERROR;
        break;

    case RTMUX_TCTL_RUNMASK_GET_AND_SET:
        if (slice_copyin_rw(act, kap->data, &newmask, sizeof newmask,
                            &in_slice))
            return EFAULT;
        {
            unsigned old = (unsigned) (~op->runmask & LEGAL_CPU_BITMASK);

            if (user_slice_copyout(&in_slice, &old))
                return EFAULT;
        }
        if (newmask != 0 && set_runmask(op, newmask) != 0)
            return ENOERROR;
        break;
    case RTMUX_TCTL_ALIGN_FAULT:
        if (slice_copyin_rw(act, kap->data, &r, sizeof r, &in_slice))
            return EFAULT;
        prev = (op->flags & RTMUX_FLG_THR_ALIGN_FAULT) ? 1 : -1;
        if (r > 0) {
            atomic_or(&op->flags, RTMUX_FLG_THR_ALIGN_FAULT);
        } else if (r < 0) {
            atomic_clr(&op->flags, RTMUX_FLG_THR_ALIGN_FAULT);
        }
        cpu_thread_align_fault(op);

        /* A late EFAULT leaves the new setting in effect. */
        if (user_slice_copyout(&in_slice, &prev))
            return EFAULT;
        break;

    case RTMUX_TCTL_NAME:

        if (user_slice_get(act, tn, kap->data, sizeof *tn))
            return EFAULT;
        if (tn->new_name_len > RTMUX_FLG_THREAD_NAME_MAX)
            return E2BIG;

        if (tn->name_buf_len < 0 || tn->new_name_len > tn->name_buf_len)
            return EINVAL;

        /* name_buf is the inline tail of the user structure; the output extent
         * is the caller's own length.
         */
        {
            const char *nb = (const char *) kap->data +
                             offsetof(struct _thread_name, name_buf);

            if (user_slice_init(
                    act, nb,
                    tn->new_name_len > 0 ? (size_t) tn->new_name_len : 0,
                    sizeof name_in, USER_SLICE_RD, &in_slice) ||
                user_slice_copyin(name_in, &in_slice))
                return EFAULT;
            if (user_slice_init(
                    act, nb,
                    tn->name_buf_len > 0 ? (size_t) tn->name_buf_len : 0,
                    (size_t) INT_MAX, USER_SLICE_WR, &out_slice))
                return EFAULT;
        }

        prev_name = op->name;
        prev_name_len = (op->name) ? strlen(op->name) + 1 : 0;

        /* The previous name goes out first, so a refused buffer leaves the name
         * unchanged.
         */
        name_out_len = 0;
        if (tn->name_buf_len > 0) {
            size_t avail = (size_t) tn->name_buf_len;

            if (avail > sizeof name_out)
                avail = sizeof name_out;
            if (prev_name_len > avail) {
                memcpy(name_out, prev_name, avail - 1);
                name_out[avail - 1] = '\0';
                name_out_len = avail;
            } else if (prev_name_len) {
                memcpy(name_out, prev_name, prev_name_len);
                name_out_len = prev_name_len;
            } else {
                name_out[0] = '\0'; /* No name, return null string */
                name_out_len = 1;
            }
            /* A prefix of the validated extent is itself validated. */
            out_slice.len = name_out_len;
            if (user_slice_copyout(&out_slice, name_out))
                return EFAULT;
        }

        if (tn->new_name_len >= 0) {
            if (tn->new_name_len >= THREAD_NAME_FIXED_SIZE) {
                op->name = _smalloc((unsigned) tn->new_name_len + 1);
            } else if (tn->new_name_len > 0) {
                op->name = object_alloc(op->process, &threadname_souls);
            } else {
                op->name = NULL;
            }

            if (op->name) {
                memcpy(op->name, name_in, (unsigned) tn->new_name_len);
                op->name[tn->new_name_len] = '\0'; /* Force a null */
            }

            _TRACE_TH_EMIT_NAME(op);
        }
        if (prev_name_len && prev_name != op->name) {
            if (prev_name_len >= THREAD_NAME_FIXED_SIZE) {
                _sfree(prev_name, prev_name_len);
            } else {
                object_free(op->process, &threadname_souls, prev_name);
            }
        }
        break;

    case RTMUX_TCTL_THREAD_DESTROY_STATS:
        if ((r = stats_copyin(act, kap->data, &tds, sizeof tds, &in_slice)))
            return r;
        thread_destroy_stats_snapshot(&tds, (int) tds.reset);
        return user_slice_copyout(&in_slice, &tds) ? EFAULT : EOK;

    case RTMUX_TCTL_TEARDOWN_SPAN: {
        struct _teardown_span_stats tss;

        if ((r = stats_copyin(act, kap->data, &tss, sizeof tss, &in_slice)) ||
            (r = teardown_span_snapshot(&tss, tss.reset != 0)))
            return r;
        return user_slice_copyout(&in_slice, &tss) ? EFAULT : EOK;
    }

    case RTMUX_TCTL_PTE_SPAN: {
        struct _pte_span_stats pss;

        if ((r = stats_copyin(act, kap->data, &pss, sizeof pss, &in_slice)) ||
            (r = pte_span_snapshot(&pss, pss.reset != 0)))
            return r;
        return user_slice_copyout(&in_slice, &pss) ? EFAULT : EOK;
    }

    case RTMUX_TCTL_SHOOTDOWN_SPAN: {
        struct _shootdown_span_stats sss;

        if ((r = stats_copyin(act, kap->data, &sss, sizeof sss, &in_slice)) ||
            (r = shootdown_span_snapshot(&sss, sss.reset != 0)))
            return r;
        return user_slice_copyout(&in_slice, &sss) ? EFAULT : EOK;
    }

    case RTMUX_TCTL_PTE_RANGE: {
        struct _pte_range_stats prs;

        if ((r = stats_copyin(act, kap->data, &prs, sizeof prs, &in_slice)) ||
            (r = pte_range_snapshot(act->process, &prs)))
            return r;
        return user_slice_copyout(&in_slice, &prs) ? EFAULT : EOK;
    }

    case RTMUX_TCTL_PERFCOUNT:
    default:
        return EINVAL;
    }

    return EOK;
}
