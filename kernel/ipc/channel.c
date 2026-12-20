/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <core/globals.h>
#include <user-slice.h>

static bool service_registering; /* protected by vthread_slock */

/* channel_create kcall: chid in KSTATUS. */
int kdecl ksys_channel_create(thread_t *act,
                              struct kcall_args_channel_create *kap)
{
    process_t *prp;
    channel_t *chp;
    int chid;
    soul_t *souls;
    vector_t *chvec;
    kspinlock_t *chvec_lock;
    int want_death_chp;
    rtmux_cap_t gate_cap = 0;
    struct sigevent event;
    struct _cred_info cred;
    struct user_slice cap_slice;

    /* Reject unknown bits before allocation and the later uint16_t cast. */
    if (kap->flags & ~RTMUX_FLG_CHF_ALL)
        return EINVAL;

    /* chvec_lock guards the publication and the death_chp write; chp->lock is
     * initialized before publish and held for the post-publish field writes.
     */
    prp = act->process;
    want_death_chp = (kap->flags & (RTMUX_FLG_CHF_THREAD_DEATH |
                                    RTMUX_FLG_CHF_COID_DISCONNECT)) != 0;

    /* Unlocked early-out only; re-checked under vec_slock below. */
    if (want_death_chp && prp->death_chp) {
        return EBUSY;
    }

    /* Invariant: required_cap lives only on a global_channel_t. */
    if ((kap->flags & RTMUX_FLG_CHF_CAP_GATED) &&
        !(kap->flags & RTMUX_FLG_CHF_GLOBAL)) {
        return EINVAL;
    }

    if (kap->flags & RTMUX_FLG_CHF_GLOBAL) {
        prp = NULL;
        souls = &global_channel_souls;
        chvec = &global_channel_vector;

        /* Copy in now, with nothing held: the range check keeps a supervisor
         * address from being disclosed through the channel object, and a user
         * read under the spinlocks below could fault S-mode with no handler.
         */
        if (kap->event) {
            if (user_slice_get(act, &event, kap->event, sizeof(event)))
                return EFAULT;
        }
        if (kap->cred) {
            if (user_slice_get(act, &cred, kap->cred, sizeof(cred)))
                return EFAULT;
        }
        if (kap->flags & RTMUX_FLG_CHF_CAP_GATED) {
            if (!kap->cap_out)
                return EINVAL;

            /* Validate before allocating: an EFAULT after publish would leak
             * the channel and the cap, so a loop could drain both pools.
             */
            if (user_slice_init(act, kap->cap_out, sizeof(*kap->cap_out),
                                sizeof(*kap->cap_out), USER_SLICE_WR,
                                &cap_slice))
                return EFAULT;
        }
    } else {
        souls = &channel_souls;
        chvec = &prp->chancons;
    }

    /* Both candidates are LOCK_CLASS_PROCVEC; only one is held here. A full
     * chvec is grown with the lock dropped and the add retried.
     */
    chvec_lock = prp ? &prp->vec_slock : &global_channel_slock;

    /* Before the lock: a growing pool calls the heap allocator, which must not
     * run with interrupts off. Kept across a grow's retry.
     */
    if (!(chp = object_alloc(prp, souls))) {
        /* Another create may hold the death channel's soul. */
        return want_death_chp && prp &&
                       __atomic_load_n(&prp->death_chp, __ATOMIC_ACQUIRE)
                   ? EBUSY
                   : EAGAIN;
    }
retry_add:
    kspinlock_lock(chvec_lock);

    /* Authoritative death_chp check: closes the TOCTOU with the early-out. */
    if (want_death_chp && prp && prp->death_chp) {
        kspinlock_unlock(chvec_lock);
        object_free(prp, souls, chp);
        return EBUSY;
    }

    /* Initialized before vector_add publishes chp (see objects.h). */
    kspinlock_init(&chp->lock, LOCK_CLASS_CHANNEL, "channel_t.lock");

    chp->type = TYPE_CHANNEL;
    chp->process = prp;
    chp->destroyer = NULL;
    chp->vthread_retries = 0;
    chp->bulk_destroy = false;
    chp->flags = (uint16_t) kap->flags;
    chp->destroying = false;
    chp->match_pins = 0;

    if (kap->flags & RTMUX_FLG_CHF_GLOBAL) {
        if (chp->reply_queue)
            crash();
        ((global_channel_t *) chp)->creator = act->process->pid;
    }

    if (kap->flags & RTMUX_FLG_CHF_NET_MSG) {
        /* IPC-namespace authority; a loading child holds every cap transiently,
         * so exclude that window.
         */
        if ((act->process->flags & RTMUX_FLG_PROC_LOADING) ||
            !(act->process->priv_caps & RTMUX_PRIV_CAP_IPC)) {
            kspinlock_unlock(chvec_lock);
            object_free(prp, souls, chp);
            return EPERM;
        }
        kspinlock_lock(&vthread_slock);
        if (service_registering || remote_ipc.prp || remote_ipc.chp) {
            kspinlock_unlock(&vthread_slock);
            kspinlock_unlock(chvec_lock);
            object_free(prp, souls, chp);
            return EAGAIN;
        }
    }
    chid = vector_add(chvec, chp, 1);
    if (chid == -1) {
        if (kap->flags & RTMUX_FLG_CHF_NET_MSG)
            kspinlock_unlock(&vthread_slock);
        kspinlock_unlock(chvec_lock);
        if (vector_grow(chvec, 1, chvec_lock) == 0)
            goto retry_add;
        object_free(prp, souls, chp);
        return EAGAIN;
    }

    /* Reserve the identity while channel initialization can still fail. */
    if (kap->flags & RTMUX_FLG_CHF_NET_MSG) {
        service_registering = true;
        kspinlock_unlock(&vthread_slock);
    }

    /* chp is published: serialize post-publish writes against observers. */
    kspinlock_lock(&chp->lock);

    if (kap->flags &
        (RTMUX_FLG_CHF_THREAD_DEATH | RTMUX_FLG_CHF_COID_DISCONNECT)) {
        if (prp) { /* not global channel */
            prp->death_chp = chp;
        }
    }

    if (kap->flags & RTMUX_FLG_CHF_GLOBAL) {
        global_channel_t *global_channel = (global_channel_t *) chp;

        /* Public by default; the gated branch overwrites this. */
        global_channel->required_cap = 0;
        if (kap->flags & RTMUX_FLG_CHF_CAP_GATED) {
            /* Mint while chid is still the raw vector index so the unwind is
             * clean. The creator delegates it by IPC cap transfer; connect
             * admits only holders of a live cap over the channel.
             */
            if (rtmux_cap_alloc_context(
                    &act->process->endpoint_caps, chp,
                    RTMUX_CAP_CONTEXT_CHANNEL_GATE | (unsigned) chid,
                    RTMUX_CAP_ENDPOINT_SEND,
                    &global_channel->required_cap) != EOK) {
                kspinlock_unlock(&chp->lock);
                vector_rem(chvec, (unsigned) chid);
                if (kap->flags & RTMUX_FLG_CHF_NET_MSG) {
                    kspinlock_lock(&vthread_slock);
                    service_registering = false;
                    kspinlock_unlock(&vthread_slock);
                }
                kspinlock_unlock(chvec_lock);
                object_free(prp, souls, chp);
                return EAGAIN;
            }
            gate_cap = global_channel->required_cap;
            global_channel_gate_open(global_channel, act->process);
        }

        SET_GLOBAL_CHAN(chid);
        global_channel->event.sigev_notify = SIGEV_NONE;
        global_channel->max_num_buffer = kap->maxbuf;
        global_channel->buffer_size = kap->bufsize;
        if (kap->event)
            global_channel->event = event;
        if (kap->cred) {
            global_channel->cred = cred;
        }
    }

    chp->chid = chid;

    kspinlock_unlock(&chp->lock);

    if (kap->flags & RTMUX_FLG_CHF_NET_MSG) {
        kspinlock_lock(&vthread_slock);
        remote_ipc.prp = prp;
        remote_ipc.chp = chp;
        if (!++remote_ipc.gen)
            remote_ipc.gen = 1;
        service_registering = false;
        kspinlock_unlock(&vthread_slock);
    }
    kspinlock_unlock(chvec_lock);

    /* Still fault-safe: a sibling may unmap cap_out mid-call. That orphans the
     * chid, but is self-inflicted and not loopable (the entry check stops it).
     */
    if (kap->flags & RTMUX_FLG_CHF_CAP_GATED) {
        if (user_slice_copyout(&cap_slice, &gate_cap) != 0)
            return EFAULT;
    }

    SETKSTATUS(act, chid);
    return ENOERROR;
}

/* The destroy drains must NOT abort a transfer another hart claimed with
 * RTMUX_ITF_MSG_DELIVERY: force_ready() returns 0, records the abort in
 * RTMUX_ITF_MSG_FORCE_RDY, and the claimer unlinks the thread itself. The
 * drains re-read the queue head until it has.
 */


/* Bounded wait with plain loads, so a retry neither re-locks the channel (the
 * claimer needs it for its tail) nor re-IPIs the claimer. thp is protected by
 * the caller's tthread_rcu section.
 */
static void drain_wait_claim(thread_t *thp)
{
    for (unsigned spin = 0;
         spin < 4096 && (thp->internal_flags & RTMUX_ITF_MSG_DELIVERY); spin++)
        __asm__ volatile("" ::: "memory");
}

/* The wait of thp at a queue head, read under chp->lock. A vthread has none. */
static uint32_t drain_seq(const thread_t *thp)
{
    return thp && TYPE_MASK(thp->type) == TYPE_THREAD ? thread_wake_seq(thp)
                                                      : 0;
}

/* End the wait of thp the caller saw at a queue head (force_ready_wait on seq
 * leaves alone a thread that has moved on to another wait), then wait for a
 * deferring claimer. A claim held by a queued msg-copier job has no kcall to
 * drop it, so msg_copy_cancel_claimed gives the job up; ->destroying is stored
 * before the drains, so a later job gives itself up. Caller holds tthread_rcu.
 */
static void drain_force(thread_t *thp,
                        channel_t *chp,
                        unsigned err,
                        uint32_t seq)
{
    int done = TYPE_MASK(thp->type) == TYPE_THREAD
                   ? force_ready_wait(thp, err, seq)
                   : force_ready(thp, err);

    if (!done && !msg_copy_cancel_claimed(thp, chp))
        drain_wait_claim(thp);
}

/* Wait out matches pinned before ->destroying was set; each stops on its next
 * pass. One may itself await a grace period, so wait by synchronizing (this
 * hart counts as quiescent) rather than spinning.
 */
static void channel_wait_matches(channel_t *chp)
{
    while (__atomic_load_n(&chp->match_pins, __ATOMIC_ACQUIRE))
        rcu_sched_synchronize();
}

/* Unpublish chancons slot i if it is chp's; free it, or clear the channel of
 * its whole chain and leave it to the client's last drop. A drop racing the
 * links test is caught by the fence and re-read, and connect_reap_claim picks
 * the freer (docs/smp-contract.md, "Who frees a server connection"). No
 * checkpoint lies between the slot read and the last access to cop.
 */
static void chancon_release(process_t *prp,
                            channel_t *chp,
                            unsigned i,
                            unsigned prio)
{
    connect_t *cop, *master;
    process_t *client;
    channel_t *death;

    kspinlock_lock(&prp->vec_slock);
    cop = VECP2(cop, &prp->chancons, i);
    if (cop && cop->type == TYPE_CONNECTION && cop->channel == chp &&
        cop->scoid == i) {
        vector_rem(&prp->chancons, i);
    } else {
        cop = NULL;
    }
    kspinlock_unlock(&prp->vec_slock);
    if (!cop)
        return;

    if (__atomic_load_n(&cop->links, __ATOMIC_RELAXED) == 0) {
        connect_soul_free(prp, cop);
        return;
    }
    master = cop;
    inject_chan_destroy_window(prp);
    do {
        /* A concurrent client drop clears cop->process: read it once. */
        client = __atomic_load_n(&cop->process, __ATOMIC_RELAXED);
        death = client ? __atomic_load_n(&client->death_chp, __ATOMIC_RELAXED)
                       : NULL;
        if (death)
            connect_coid_disconnect(cop, death, prio);
        __atomic_store_n(&cop->channel, NULL, __ATOMIC_RELEASE);
    } while ((cop = __atomic_load_n(&cop->next, __ATOMIC_ACQUIRE)));

    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    if (__atomic_load_n(&master->links, __ATOMIC_RELAXED) == 0 &&
        connect_reap_claim(master))
        connect_soul_free(prp, master);
}

/* One connection per hold of chp->lock, which connect_global_drop also takes;
 * it may free cop as soon as it reads the channel cleared.
 */
static void global_chancons_release(global_channel_t *gchp)
{
    connect_t *cop;

    do {
        kspinlock_lock(&gchp->ch.lock);
        if ((cop = gchp->cons)) {
            LINK2_REM(cop);
            cop->next = NULL;
            __atomic_store_n(&cop->channel, NULL, __ATOMIC_RELEASE);
        }
        kspinlock_unlock(&gchp->ch.lock);
    } while (cop);
}

/* A global channel has no owning process (chp->process is NULL): its creator
 * may destroy it, and so may an IPC administrator. A loading child holds every
 * cap transiently, so that window is excluded as for RTMUX_FLG_CHF_NET_MSG.
 */
static inline __attribute__((always_inline)) bool global_channel_may_destroy(
    const process_t *prp,
    const channel_t *chp)
{
    if (((const global_channel_t *) chp)->creator == prp->pid)
        return true;
    return !(prp->flags & RTMUX_FLG_PROC_LOADING) &&
           (prp->priv_caps & RTMUX_PRIV_CAP_IPC);
}

/* Whether the exit of prp may destroy the global channel in slot i, under
 * global_channel_slock: prp created it, and no destroy kcall has claimed it, or
 * the claim is this thread's (a restarted sweep) or prp's own. prp's exit runs
 * once it has no threads left, so a destroy prp began cannot be resumed by its
 * caller; one another process began is left to that destroyer.
 */
static inline bool global_channel_reapable(const process_t *prp,
                                           const channel_t *chp,
                                           vector_t *vec,
                                           unsigned i,
                                           const thread_t *act)
{
    const global_channel_t *gcp = (const global_channel_t *) chp;

    return gcp->creator == prp->pid &&
           (((uintptr_t) VEC(vec, i) & 2) == 0 || chp->destroyer == act ||
            gcp->destroyer_pid == prp->pid);
}

/* Free a global channel's spare buffer and the messages queued on its
 * reply_queue. Shared by both destroy paths.
 */
static inline __attribute__((always_inline)) void global_channel_free_msgs(
    channel_t *chp)
{
    struct global_msg_entry *global_msg;
    global_channel_t *global_channel = (global_channel_t *) chp;

    if (global_channel->free) {
        _sfree(global_channel->free,
               global_channel->buffer_size + sizeof(*global_msg));
    }

    kspinlock_lock(&chp->lock);
    while ((global_msg = (struct global_msg_entry *) chp->reply_queue)) {
        chp->reply_queue = (void *) global_msg->next;
        kspinlock_unlock(&chp->lock);
        _sfree(global_msg, global_channel->buffer_size + sizeof(*global_msg));
        kspinlock_lock(&chp->lock);
    }
    kspinlock_unlock(&chp->lock);
}

/* Shared by both destroy paths. The kcall destroyer resumes by thread identity;
 * bulk teardown (after exec or exit) resumes abandoned slots.
 */
static int drain_service_vthreads(channel_t *chp, thread_t *act)
{
    kspinlock_lock(&vthread_slock);
    if (chp != remote_ipc.chp) {
        kspinlock_unlock(&vthread_slock);
        return EOK;
    }
    unsigned limit = vthread_vector.nentries;
    kspinlock_unlock(&vthread_slock);

    for (unsigned i = 0; i < limit; ++i) {
        vthread_t *vthp;

        /* Flagging hides the sender from detach and IPC, keeping its slot. */
        kspinlock_lock(&vthread_slock);
        vthp = vector_lookup2(&vthread_vector, i);
        if (vthp)
            vector_flag(&vthread_vector, i, 1);
        kspinlock_unlock(&vthread_slock);
        if (vthp) {
            atomic_clr(&vthp->flags, RTMUX_FLG_THR_KILLSELF);
            if (!force_ready(vthp, EINTR | _FORCE_SET_ERROR)) {
                if (++chp->vthread_retries == 1000000)
                    crash();
                return EAGAIN;
            }
            kspinlock_lock(&vthread_slock);
            vthp = vector_rem(&vthread_vector, i);
            ++service_retire_pins;
            kspinlock_unlock(&vthread_slock);
            vthread_retire(vthp);
        }
        if (NEED_PREEMPT(act))
            return EAGAIN;
    }
    kspinlock_lock(&vthread_slock);
    if (service_retire_pins) {
        kspinlock_unlock(&vthread_slock);
        return EAGAIN;
    }
    kspinlock_unlock(&vthread_slock);
    return EOK;
}

/* NETCON reply waiters resolve their queue through the service identity, so
 * both destroy paths drain them first.
 */
static void deregister_service(channel_t *chp)
{
    kspinlock_lock(&vthread_slock);
    if (chp == remote_ipc.chp) {
        CRASHCHECK(service_retire_pins);
        remote_ipc.prp = NULL;
        remote_ipc.chp = NULL;
    }
    kspinlock_unlock(&vthread_slock);
}

/* The tail of both destroy paths, once the queues are drained: unpublish chid,
 * then revoke gating caps and drain connobj_rcu readers before the soul is
 * reused.
 */
static inline __attribute__((always_inline)) int channel_retire(
    process_t *prp,
    channel_t *chp,
    vector_t *chvec,
    kspinlock_t *chvec_lock,
    unsigned chid)
{
    soul_t *souls;

    kspinlock_lock(chvec_lock);
    deregister_service(chp);
    chp = vector_rem(chvec, chid);
    kspinlock_unlock(chvec_lock);
    if (!chp)
        return EINVAL;

    /* A global channel was allocated uncharged (object_alloc(NULL, ...)), so it
     * is freed uncharged: charging it to the destroyer drifted its limit.
     */
    if (chp->flags & RTMUX_FLG_CHF_GLOBAL) {
        souls = &global_channel_souls;
        prp = NULL;
    } else {
        souls = &channel_souls;
    }

    global_channel_revoke_gates(chp);
    rcu_sched_synchronize();
    channel_wait_matches(chp);
    object_free(prp, souls, chp);
    return EOK;
}

/* Internal variant for process teardown: no act, no KSYS_PREEMPT. */
int _channel_destroy(process_t *prp, int chid_arg)
{
    channel_t *chp;
    uint32_t seq;
    thread_t *thp;
    unsigned i;
    unsigned chid = (unsigned) chid_arg;
    vector_t *chvec;
    kspinlock_t *chvec_lock = &prp->vec_slock;

    chvec = &prp->chancons;
    if (IS_GLOBAL_CHAN_SET(chid)) {
        CLEAR_GLOBAL_CHAN(chid);
        chvec = &global_channel_vector;
        chvec_lock = &global_channel_slock;
    }
    kspinlock_lock(chvec_lock);
    chp = vector_lookup2(chvec, chid);
    if (!chp || chp->type != TYPE_CHANNEL) {
        kspinlock_unlock(chvec_lock);
        return EINVAL;
    }

    /* Teardown destroys only the global channels prp created. Checked under
     * chvec_lock, since global_channels_reap's scan has dropped it; a claim
     * taken over becomes this thread's, so a restart resumes it.
     */
    if (chvec == &global_channel_vector) {
        thread_t *act = get_active_thread(get_cpunum());

        if (!global_channel_reapable(prp, chp, chvec, chid, act)) {
            kspinlock_unlock(chvec_lock);
            return EINVAL;
        }
        chp->destroyer = act;
    }

    if (chp->flags & RTMUX_FLG_CHF_NET_MSG) {
        thread_t *act = get_active_thread(get_cpunum());
        if (chp->destroyer && chp->destroyer != act) {
            /* A dying service may have left a flagged channel between kcall
             * attempts. Exec keeps only the caller blocked on the exec request.
             */
            if (chvec != &prp->chancons || chp->bulk_destroy ||
                (prp->threads.nentries != prp->threads.nfree &&
                 !(prp->threads.nentries - prp->threads.nfree == 1 &&
                   prp->exec_thp))) {
                kspinlock_unlock(chvec_lock);
                return EBUSY;
            }
        }
        chp->destroyer = act;
        chp->bulk_destroy = true;
    }


    vector_flag(chvec, chid, 1);
    kspinlock_unlock(chvec_lock);
    kspinlock_lock(&chp->lock);
    __atomic_store_n(&chp->destroying, true, __ATOMIC_RELEASE);
    kspinlock_unlock(&chp->lock);
    if (drain_service_vthreads(chp, get_active_thread(get_cpunum())) == EAGAIN)
        return EAGAIN;
    if (chp == prp->death_chp)
        prp->death_chp = NULL;
    if (chp == prp->sys_chp)
        prp->sys_chp = NULL;

    /* Drain the queues, dropping chp->lock around force_ready (it self-locks
     * chp->lock). A concurrent thread_destroy may free thp once the lock is
     * dropped, after a grace period: each iteration's own tthread_rcu section
     * keeps thp valid and never holds a grace period across retries.
     */
    for (;;) {
        rcu_read_lock(&tthread_rcu);
        kspinlock_lock(&chp->lock);
        thp = pril_first(&chp->send_queue);
        if (!thp) {
            kspinlock_unlock(&chp->lock);
            rcu_read_unlock(&tthread_rcu);
            break;
        }
        switch (TYPE_MASK(thp->type)) {
        case TYPE_NOTIFICATION:
        case TYPE_VNOTIFICATION:
            notification_free(chp, (notification_t *) thp);
            kspinlock_unlock(&chp->lock);
            break;
        case TYPE_THREAD:
            seq = drain_seq(thp);
            kspinlock_unlock(&chp->lock);
            drain_force(thp, chp, ESRCH, seq);
            break;
        default:
            kspinlock_unlock(&chp->lock);
            rcu_read_unlock(&tthread_rcu);
            goto send_done;
        }
        rcu_read_unlock(&tthread_rcu);
    }
send_done:

    /* Head read under chp->lock, against ksys_msg_receivev's LINKPRIL_BEG. */
    for (;;) {
        rcu_read_lock(&tthread_rcu);
        kspinlock_lock(&chp->lock);
        thp = chp->receive_queue;
        seq = drain_seq(thp);
        kspinlock_unlock(&chp->lock);
        if (!thp) {
            rcu_read_unlock(&tthread_rcu);
            break;
        }

        /* Defensive: a dangling poisoned thread would crash force_ready. */
        if (TYPE_MASK(thp->type) != TYPE_THREAD) {
            rcu_read_unlock(&tthread_rcu);
            break;
        }
        drain_force(thp, chp, ESRCH, seq);
        rcu_read_unlock(&tthread_rcu);
    }

    if (!(chp->flags & RTMUX_FLG_CHF_GLOBAL)) {
        for (;;) {
            rcu_read_lock(&tthread_rcu);
            kspinlock_lock(&chp->lock);
            thp = chp->reply_queue;
            seq = drain_seq(thp);
            kspinlock_unlock(&chp->lock);
            if (!thp || TYPE_MASK(thp->type) != TYPE_THREAD) {
                rcu_read_unlock(&tthread_rcu);
                break;
            }
            drain_force(thp, chp, ESRCH | _FORCE_SET_ERROR | _FORCE_NO_UNBLOCK,
                        seq);
            rcu_read_unlock(&tthread_rcu);
        }
    }

    if (!(chp->flags & RTMUX_FLG_CHF_GLOBAL)) {
        for (i = 0; i < prp->chancons.nentries; ++i)
            chancon_release(prp, chp, i, prp->terming_priority);
    } else {
        global_channel_free_msgs(chp);
        global_chancons_release((global_channel_t *) chp);
    }

    return channel_retire(prp, chp, chvec, chvec_lock, chid);
}

/* Process exit: destroy the global channels prp created. The scan drops
 * global_channel_slock before each destroy, and _channel_destroy re-checks the
 * creator under it. EAGAIN or EBUSY from a destroy is returned so the caller
 * restarts the sweep.
 */
int global_channels_reap(process_t *prp)
{
    thread_t *act = get_active_thread(get_cpunum());

    for (unsigned i = 0;; ++i) {
        channel_t *chp;
        bool mine;
        int rc;

        kspinlock_lock(&global_channel_slock);
        if (i >= global_channel_vector.nentries) {
            kspinlock_unlock(&global_channel_slock);
            return EOK;
        }
        chp = vector_lookup2(&global_channel_vector, i);
        mine =
            chp && chp->type == TYPE_CHANNEL &&
            global_channel_reapable(prp, chp, &global_channel_vector, i, act);
        kspinlock_unlock(&global_channel_slock);
        if (!mine)
            continue;
        rc = _channel_destroy(prp, (int) (i | RTMUX_GLOBAL_CHANNEL));
        if (rc == EAGAIN || rc == EBUSY)
            return rc;
    }
}

/* channel_destroy kcall: wakes every queued thread with ESRCH. Restartable. */
int kdecl ksys_channel_destroy(thread_t *act,
                               struct kcall_args_channel_destroy *kap)
{
    process_t *prp;
    uint32_t seq;
    channel_t *chp;
    thread_t *thp;
    unsigned i;
    unsigned chid;
    vector_t *chvec;
    kspinlock_t *chvec_lock;

    prp = act->process;

    chid = (unsigned) kap->chid;
    chvec = &prp->chancons;
    chvec_lock = &prp->vec_slock;
    if (IS_GLOBAL_CHAN_SET(chid)) {
        CLEAR_GLOBAL_CHAN(chid);
        chvec = &global_channel_vector;
        chvec_lock = &global_channel_slock;
    }

    /* Lookup and flag are atomic under chvec_lock against connect_attach. */
    kspinlock_lock(chvec_lock);
    chp = vector_lookup2(chvec, chid);
    if (!chp || chp->type != TYPE_CHANNEL) {
        kspinlock_unlock(chvec_lock);
        return EINVAL;
    }

    /* vector_lookup2 also returns flagged (bit 1) slots. Only the destroyer
     * that set the flag may resume via KCALL_RESTART; a concurrent destroy of
     * the same chid must not drain the queues underneath it.
     */
    if (__builtin_expect(((uintptr_t) VEC(chvec, chid) & 2) != 0, 0)) {
        if (chp->destroyer != act) {
            kspinlock_unlock(chvec_lock);
            return EINVAL;
        }
    } else {
        /* A local channel is always prp's own; a global one has no process and
         * is the caller's only if it created it.
         */
        if (__builtin_expect(chp->process != prp, 0)) {
            if (!global_channel_may_destroy(prp, chp)) {
                kspinlock_unlock(chvec_lock);
                return EPERM;
            }
            ((global_channel_t *) chp)->destroyer_pid = prp->pid;
        }
        chp->destroyer = act; /* claim on the first, unflagged pass */
    }

    vector_flag(chvec, chid, 1);
    kspinlock_unlock(chvec_lock);
    kspinlock_lock(&chp->lock);
    __atomic_store_n(&chp->destroying, true, __ATOMIC_RELEASE);
    kspinlock_unlock(&chp->lock);
    if (drain_service_vthreads(chp, act) == EAGAIN) {
        KCALL_RESTART(act);
        return ENOERROR;
    }
    if (chp == prp->death_chp) {
        prp->death_chp = NULL;
    }
    if (chp == prp->sys_chp) {
        prp->sys_chp = NULL;
    }

    /* Lock dropped around force_ready / remote_ipc_send (both self-lock it).
     * Before clearing cop->channel, which force_ready needs to find the queue.
     */
    kspinlock_lock(&chp->lock);
    while ((thp = pril_first(&chp->send_queue))) {
        switch (TYPE_MASK(thp->type)) {
        case TYPE_NOTIFICATION:
        case TYPE_VNOTIFICATION:
            notification_free(chp, (notification_t *) thp);
            break;
        case TYPE_VTHREAD: {
            /* Read under the lock: another path may clear blocked_on after. */
            connect_t *qcop = thp->blocked_on;

            kspinlock_unlock(&chp->lock);

            (void) remote_ipc_send((kcall_args_t *) (void *) kap,
                                   thp->un.remote.vtid, qcop, thp);
            return ENOERROR;
        }
        case TYPE_THREAD:
            /* Open the RCU section before dropping the lock. */
            rcu_read_lock(&tthread_rcu);
            seq = drain_seq(thp);
            kspinlock_unlock(&chp->lock);
            drain_force(thp, chp, ESRCH, seq);
            rcu_read_unlock(&tthread_rcu);
            kspinlock_lock(&chp->lock);
            break;
        default:
            kspinlock_unlock(&chp->lock);
            crash();
            return EINVAL; /* NOTREACHED */
        }
        KSYS_PREEMPT(act, ENOERROR);
    }
    kspinlock_unlock(&chp->lock);

    for (;;) {
        /* As in _channel_destroy; leave the section before KSYS_PREEMPT, which
         * may return.
         */
        rcu_read_lock(&tthread_rcu);
        kspinlock_lock(&chp->lock);
        thp = chp->receive_queue;
        seq = drain_seq(thp);
        kspinlock_unlock(&chp->lock);
        if (!thp) {
            rcu_read_unlock(&tthread_rcu);
            break;
        }
        CRASHCHECK((TYPE_MASK(thp->type) != TYPE_THREAD) &&
                   (TYPE_MASK(thp->type) != TYPE_VTHREAD));
        drain_force(thp, chp, ESRCH, seq);
        rcu_read_unlock(&tthread_rcu);
        KSYS_PREEMPT(act, ENOERROR);
    }

    if (!(chp->flags & RTMUX_FLG_CHF_GLOBAL)) {
        for (;;) {
            connect_t *vcop = NULL;

            /* As above: leave the section before any return / KSYS_PREEMPT. */
            rcu_read_lock(&tthread_rcu);
            kspinlock_lock(&chp->lock);
            thp = chp->reply_queue;
            seq = drain_seq(thp);

            /* A virtual thread's send handed straight to a waiting receiver is
             * on this queue before its blocked_on is published, with
             * RTMUX_ITF_WAIT_PENDING over the step (sendv_body). Take the
             * connection here, once the flag is clear: whoever ends the send
             * clears blocked_on under chp->lock as it unlinks the thread.
             */
            if (thp && TYPE_MASK(thp->type) == TYPE_VTHREAD &&
                !(thp->internal_flags & RTMUX_ITF_WAIT_PENDING)) {
                cpu_smp_mb();
                vcop = (connect_t *) thp->blocked_on;
            }
            kspinlock_unlock(&chp->lock);
            if (!thp) {
                rcu_read_unlock(&tthread_rcu);
                break;
            }
            switch (TYPE_MASK(thp->type)) {
            case TYPE_VTHREAD:
                if (!vcop) {
                    inject_remote_reach(REMOTE_DESTROY_AWAIT);
                    break; /* mid-publication: read the head again */
                }
                (void) remote_ipc_send((kcall_args_t *) (void *) kap,
                                       thp->un.remote.vtid, vcop, thp);
                rcu_read_unlock(&tthread_rcu);
                return ENOERROR;
            case TYPE_THREAD:
                /* No unblock pulse onto a channel being destroyed. */
                drain_force(thp, chp,
                            ESRCH | _FORCE_SET_ERROR | _FORCE_NO_UNBLOCK, seq);
                break;
            default:
                crash();
            }
            rcu_read_unlock(&tthread_rcu);
            KSYS_PREEMPT(act, ENOERROR);
        }
    } else {
        /* Global messages are queued on reply_queue. */
        global_channel_free_msgs(chp);
    }

    if (!(chp->flags & RTMUX_FLG_CHF_GLOBAL)) {
        for (i = 0; i < prp->chancons.nentries; ++i) {
            chancon_release(prp, chp, i, act->priority);
            KSYS_PREEMPT(act, ENOERROR);
        }
    } else {
        global_chancons_release((global_channel_t *) chp);
    }

    return channel_retire(prp, chp, chvec, chvec_lock, chid);
}
