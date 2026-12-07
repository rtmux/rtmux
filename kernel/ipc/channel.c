/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <core/globals.h>
#include <user-slice.h>

static bool service_registering; /* protected by vthread_slock */

/* Create a channel (channel_create kcall).
 *
 * Allocates a channel_t (regular, async, or global), publishes it into the
 * owning process's channel vector (or the global directory), and records it as
 * the process's death channel when requested. Parameters:
 *   act : the calling (active) thread
 *   kap : kcall args (flags, async maxbuf/bufsize, optional event/cred)
 * Return value: ENOERROR on success (chid in KSTATUS); an errno on failure.
 */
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

    /* Per-process vec_slock guards the chvec publication and the death_chp
     * write; per-channel chp->lock initialized before publish, then held for
     * the post-publish field writes that other CPUs can see via vector_lookup.
     * alloc_slock self-acquired by object_alloc.
     */

    prp = act->process;
    want_death_chp = (kap->flags & (RTMUX_FLG_CHF_THREAD_DEATH |
                                    RTMUX_FLG_CHF_COID_DISCONNECT)) != 0;

    /* Pre-flight unlocked check on death_chp — purely an early-out to avoid the
     * alloc. The authoritative re-check happens under prp->vec_slock below.
     * Without that re-check, two concurrent channel-create calls could both
     * pass here and race the death_chp write.
     */
    if (want_death_chp && prp->death_chp) {
        return EBUSY;
    }

    /* A capability gate only applies to a global channel: the gate protects
     * connect-by-chid, which is the global path. Reject the flag elsewhere so
     * the invariant "required_cap lives on a global_channel_t" always holds.
     */
    if ((kap->flags & RTMUX_FLG_CHF_CAP_GATED) &&
        !(kap->flags & RTMUX_FLG_CHF_GLOBAL)) {
        return EINVAL;
    }

    if (kap->flags & RTMUX_FLG_CHF_GLOBAL) {
        prp = NULL;
        souls = &global_channel_souls;
        chvec = &global_channel_vector;

        /* Range-check as well as probe, then take a kernel copy here rather
         * than reading the caller's memory again further down. The probe alone
         * only asks "is this accessible", which a mapped supervisor address
         * answers yes to, and both structures end up inside the channel object
         * the creator can read back: that made a kernel address an unbounded
         * disclosure rather than merely an unchecked read.
         *
         * The copy is not redundant with the probe. The publish path below
         * allocates a soul, takes the chvec lock, publishes through vector_add,
         * takes chp->lock and may mint a capability, all before it needs these
         * bytes; reading user memory at that point meant a sibling thread could
         * unmap the page and fault S-mode with two spinlocks held and no
         * handler armed, wedging every hart waiting on them. Copying while
         * nothing is held also closes the check-to-use window, so the bytes
         * stored are the bytes validated.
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

            /* Range-check AND probe here, before anything is allocated. The
             * probe used to live next to the writeback at the end of the
             * function; once it could return EFAULT rather than fault, failing
             * there meant the channel was already published in
             * global_channel_vector and the gating cap already minted, with
             * neither id ever reported to the caller. A loop of
             * channel_create(GLOBAL|CAP_GATED) with an unmapped cap_out would
             * then drain the channel souls and the endpoint cap table. Nothing
             * is held or allocated at this point, so an EFAULT here is free.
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

    /* Take the appropriate vector lock for the chvec mutations below:
     * prp->vec_slock for the per-process case, global_channel_slock for the
     * global path. Both are LOCK_CLASS_PROCVEC, distinct instances; only one is
     * ever held in this kcall. A full chvec is grown with the lock dropped
     * (vector_grow) and everything below made again.
     */
    chvec_lock = prp ? &prp->vec_slock : &global_channel_slock;

    /* Allocate a channel entry before the lock: a pool that has to grow goes to
     * the heap allocator, which must not run in the lock's interrupts-off
     * window. Kept across a grow's retry; every failure frees it into the pool
     * it came from.
     */
    if (!(chp = object_alloc(prp, souls))) {
        /* Another create may hold the soul for the death channel this one asks
         * for: report that, as the check under the lock would.
         */
        return want_death_chp && prp &&
                       __atomic_load_n(&prp->death_chp, __ATOMIC_ACQUIRE)
                   ? EBUSY
                   : EAGAIN;
    }
retry_add:
    kspinlock_lock(chvec_lock);

    /* Re-check death_chp under vec_slock (per-process case only — death_chp is
     * per-process state) — closes the TOCTOU between the pre-flight unlocked
     * check above and the write at the bottom. Without this, two concurrent
     * THREAD_DEATH channel creates on the same prp would both pass the
     * pre-flight, both alloc, both write death_chp, silently dropping the
     * loser's chp.
     */
    if (want_death_chp && prp && prp->death_chp) {
        kspinlock_unlock(chvec_lock);
        object_free(prp, souls, chp);
        return EBUSY;
    }

    /* Per-channel lock — initialized before any field write so that a
     * concurrent observer that obtains chp via vector_add (below) sees a usable
     * lock. See struct comment in objects.h for ordering rules.
     */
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
    }

    /* Check if this is the remote IPC service message channel. Don't do this
     * until we know the channel's fully created, so we (mostly) don't have to
     * worry about remote_ipc.* fields not getting cleared on an error.
     */
    if (kap->flags & RTMUX_FLG_CHF_NET_MSG) {
        /* Registering the remote-IPC service channel is an IPC-namespace
         * authority, gated by RTMUX_PRIV_CAP_IPC rather than the root
         * credential; a loading child holds every cap transiently, so exclude
         * that window.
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
    /* Add the channel to the channels vector. */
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

    /* vector_add has now published "chp" — other CPUs can find it via
     * vector_lookup. Subsequent writes to per-channel state must be serialized
     * against any concurrent observer, so take chp->lock for the post-publish
     * mutations.
     */
    kspinlock_lock(&chp->lock);

    if (kap->flags &
        (RTMUX_FLG_CHF_THREAD_DEATH | RTMUX_FLG_CHF_COID_DISCONNECT)) {
        if (prp) { /* not global channel */
            prp->death_chp = chp;
        }
    }

    if (kap->flags & RTMUX_FLG_CHF_GLOBAL) {
        global_channel_t *global_channel = (global_channel_t *) chp;

        /* Public by default; the gated branch overwrites this. object_free
         * already zeroes recycled souls, but stating it keeps the public
         * invariant local.
         */
        global_channel->required_cap = 0;
        if (kap->flags & RTMUX_FLG_CHF_CAP_GATED) {
            /* Mint the gating cap over this channel in the creator's endpoint
             * table before publishing the global chid. The creator delegates it
             * to authorized clients via IPC cap transfer; connect admits a
             * client only if it holds a live cap over the channel object. Mint
             * while chid is still the raw vector index so unwind is clean.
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
        if (kap->event) {
            global_channel->event = event;
            global_channel->ev_prp = act->process;
        }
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
        service_registering = false;
        kspinlock_unlock(&vthread_slock);
    }
    kspinlock_unlock(chvec_lock);

    /* Hand the minted gating cap id back to the creator outside the locks.
     *
     * Two checks, not one, because they defend different things. The entry
     * probe rejects a bad cap_out before anything is allocated, so the
     * deliberate attack -- create in a loop with an unmapped cap_out -- cannot
     * drain the channel souls or the cap table. This write is still fault-safe
     * because the entry probe is far away now: a sibling thread can unmap the
     * page during channel creation, and a raw store would take an unrecoverable
     * S-mode fault with no handler armed.
     *
     * Residual on that race: the channel is published and the caller sees
     * EFAULT, so the chid is orphaned. That needs the caller to unmap its own
     * output pointer mid-call, which is self-inflicted and not loopable, since
     * the deliberate case never gets this far.
     */
    if (kap->flags & RTMUX_FLG_CHF_CAP_GATED) {
        if (user_slice_copyout(&cap_slice, &gate_cap) != 0)
            return EFAULT;
    }

    SETKSTATUS(act, chid);
    return ENOERROR;
}

/* The destroy drains below must NOT abort a transfer that another hart has
 * claimed with RTMUX_ITF_MSG_DELIVERY. force_ready() returns 0 for such a
 * thread and records the abort in RTMUX_ITF_MSG_FORCE_RDY; the claimer (the
 * replier, sender or receiver holding the claim) then unlinks the thread and
 * completes or readies it itself. The drains re-read the queue head and retry
 * until the claimer has taken the thread off the queue.
 */


/* force_ready() returned 0: another hart holds a MSG_DELIVERY claim on thp and
 * will take it off the queue itself. Wait for the claim to drop with plain
 * loads, so the retry does not re-lock the channel (a test-and-set lock the
 * claimer needs for its tail) or re-IPI the claimer on every pass. The wait is
 * bounded; the caller re-reads the queue head either way. thp is protected by
 * the caller's tthread_rcu section.
 */
static void drain_wait_claim(thread_t *thp)
{
    for (unsigned spin = 0;
         spin < 4096 && (thp->internal_flags & RTMUX_ITF_MSG_DELIVERY); spin++)
        __asm__ volatile("" ::: "memory");
}

/* One drain step: end the wait of thp that the caller saw at a queue head
 * (force_ready_wait on the count it read there: a thread that has left that
 * wait since, and maybe begun another on another channel, is left alone) and,
 * if the abort was deferred to a claimer, wait (bounded) for the claim to drop.
 * A claim held by a queued job of the msg copier has no kernel call running to
 * drop it: that job is given up here instead (msg_copy_cancel_claimed), which
 * ends thp's wait with the deferred status. ->destroying is stored before the
 * drains, so a job published or requeued after this gives itself up. The caller
 * must keep thp valid with a tthread_rcu section and re-reads the queue head
 * afterwards. The wait of thp, read under chp->lock with thp at a queue head:
 * the wait a drain step ends. A vthread soul has no wake count (0, unused).
 */
static uint32_t drain_seq(const thread_t *thp)
{
    return thp && TYPE_MASK(thp->type) == TYPE_THREAD ? thread_wake_seq(thp)
                                                      : 0;
}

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

/* Let the matches at work on chp finish before it is freed (match_pins). Each
 * pinned it under the lock before ->destroying was set, and each finds that
 * flag on its next pass and stops. One may itself be waiting for a grace
 * period, for which this hart has to pass a quiescent state: a synchronize
 * waits with the hart counted as quiescent, so the wait is made of those.
 */
static void channel_wait_matches(channel_t *chp)
{
    while (__atomic_load_n(&chp->match_pins, __ATOMIC_ACQUIRE))
        rcu_sched_synchronize();
}

/* Unpublish the server connection in chancons slot i if it belongs to chp, and
 * free it or leave it to its client.
 *
 * With no client reference left it is freed here. Otherwise every connection of
 * its chain loses its channel, and the client's last drop frees it once it
 * reads that. The drop may instead have come between the links test and the
 * stores, have read the channel still set and left the free to the server: the
 * fence and re-read catch that, and connect_reap_claim settles which of the two
 * frees (docs/smp-contract.md, "Who frees a server connection"). No checkpoint
 * lies between the slot read and the last access to cop, so a free by the
 * client waits for this hart before the memory is reused.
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

/* Take every connection off a global channel being destroyed and clear its
 * channel, one under each hold of the channel's lock: a client's last drop
 * (connect_global_drop) takes the same lock, and may free the connection as
 * soon as it reads the channel cleared.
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

/* Both channel teardown interfaces use the same drain. The normal destroyer
 * resumes by thread identity. Bulk teardown runs after exec has removed the
 * siblings or exit has reaped the last thread, and resumes abandoned slots.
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

        /* The channel drain owns each flagged slot. Flagging hides the sender
         * from detach and IPC while reserving its exact slot.
         */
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

/* Real NETCON reply waiters resolve their queue through the service identity.
 * Both destroy paths drain them before releasing that identity.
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

/* _channel_destroy — internal variant with explicit process pointer. Used by
 * process teardown to destroy channels belonging to a dying process. 'act' is
 * still needed for KSYS_PREEMPT.
 */
int _channel_destroy(process_t *prp, int chid_arg)
{
    channel_t *chp;
    uint32_t seq;
    thread_t *thp;
    unsigned i;
    unsigned chid = (unsigned) chid_arg;
    soul_t *souls;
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

    if (chp->flags & RTMUX_FLG_CHF_NET_MSG) {
        thread_t *act = get_active_thread(get_cpunum());
        if (chp->destroyer && chp->destroyer != act) {
            /* A dying service may have left a flagged channel between kcall
             * attempts. Its threads are protected by prp->vec_slock. Exec keeps
             * only the caller blocked on the exec request.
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

    /* Drain the three channel queues under chp->lock. Lock-rank SCHED <
     * CHANNEL: drop chp->lock around force_ready (which self-locks on
     * chp->lock).
     *
     * Lifetime: each queued thp pointer is read here and then used after
     * chp->lock is dropped (for force_ready). A concurrent thread_destroy on
     * another hart may LINKPRIL_REM the same thp and object_free it in that
     * window. thread_destroy already rcu_sched_synchronize() before
     * object_free; each iteration therefore opens its own tthread_rcu read
     * section around the head read and the force_ready, so thp stays valid
     * while it is used and a retry loop never holds up a grace period.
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

    /* Read the queue head under chp->lock to serialize against a concurrent
     * ksys_msg_receivev's LINKPRIL_BEG on chp->receive_queue. Drop the lock
     * around force_ready (sched_slock < CHANNEL rank).
     */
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

        /* Defensive guard: a freed (0x6d-poisoned) thread can be left dangling
         * on receive_queue by a missing unlink-before-free; force_ready'ing it
         * would crash with "force_ready BAD TYPE". Mirror the reply_queue drain
         * below, which breaks on a non-thread head.
         */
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
        global_chancons_release((global_channel_t *) chp);
    }

    kspinlock_lock(chvec_lock);
    deregister_service(chp);
    chp = vector_rem(chvec, chid);
    kspinlock_unlock(chvec_lock);
    if (!chp)
        return EINVAL;

    if (chp->flags & RTMUX_FLG_CHF_GLOBAL)
        souls = &global_channel_souls;
    else
        souls = &channel_souls;

    /* Revoke the gating caps before the soul can be reused (chp is already
     * unpublished, so no new connect can find it).
     */
    global_channel_revoke_gates(chp);

    /* RCU drain. chp is now invisible to new lookups (vector_rem
     * + earlier vector_flag); wait for any in-flight connobj_rcu reader holding
     * a stale chp pointer to exit before recycling.
     */
    rcu_sched_synchronize();
    channel_wait_matches(chp);
    object_free(prp, souls, chp);

    return EOK;
}

/* Destroy a channel and unblock everything queued on it (channel_destroy
 * kcall).
 *
 * Marks the channel unavailable in its directory, drains the send / receive /
 * reply queues (waking blocked threads with ESRCH), NULLs out server
 * connections' channel pointers, and frees the channel. Parameters:
 *   act : the calling (active) thread
 *   kap : kcall args; kap->chid is the channel to destroy
 * Return value: EOK on success; EINVAL if the chid is not a live channel.
 */
int kdecl ksys_channel_destroy(thread_t *act,
                               struct kcall_args_channel_destroy *kap)
{
    process_t *prp;
    uint32_t seq;
    channel_t *chp;
    thread_t *thp;
    unsigned i;
    unsigned chid;
    soul_t *souls;
    vector_t *chvec;
    kspinlock_t *chvec_lock;

    /* Vector exclusion goes through prp->vec_slock (per-process chancons) or
     * global_channel_slock (global global_channel_vector); same
     * LOCK_CLASS_PROCVEC, distinct instances. Channel-queue mutations under
     * chp->lock.
     */

    prp = act->process;

    chid = (unsigned) kap->chid;
    chvec = &prp->chancons;
    chvec_lock = &prp->vec_slock;
    if (IS_GLOBAL_CHAN_SET(chid)) {
        CLEAR_GLOBAL_CHAN(chid);
        chvec = &global_channel_vector;
        chvec_lock = &global_channel_slock;
    }

    /* vector_lookup2 + vector_flag(chvec, chid, 1) must be atomic w.r.t. a
     * concurrent connect_attach searching for chp via chvec — if attach finds
     * chp before our flag mark and we then destroy chp under it, attach would
     * crash on a freed channel. Both paths now covered by chvec_lock.
     */
    kspinlock_lock(chvec_lock);

    /* Make sure the channel is valid. Allow lookup of already-flagged channel
     * on restarted system calls.
     */
    chp = vector_lookup2(chvec, chid);
    if (!chp || chp->type != TYPE_CHANNEL) {
        kspinlock_unlock(chvec_lock);
        return EINVAL;
    }

    /* vector_lookup2 returns the channel whether or not it is already flagged
     * for destruction: the destroy flag is bit 1 (vector_flag sets bit value
     * 2), while lookup2 only suppresses freed bit-0 slots. Read the raw slot to
     * distinguish a fresh destroy from one already in progress — only the
     * thread that began it, now re-running via KCALL_RESTART, may resume; a
     * concurrent ChannelDestroy on the same chid must not also enter teardown
     * and drain the shared queues underneath it.
     */
    if (((uintptr_t) VEC(chvec, chid) & 2) != 0) {
        if (chp->destroyer != act) {
            kspinlock_unlock(chvec_lock);
            return EINVAL;
        }
    } else {
        chp->destroyer = act; /* claim on the first, unflagged pass */
    }

    /* Mark channel as unavailable. */
    vector_flag(chvec, chid, 1);
    kspinlock_unlock(chvec_lock);
    kspinlock_lock(&chp->lock);
    __atomic_store_n(&chp->destroying, true, __ATOMIC_RELEASE);
    kspinlock_unlock(&chp->lock);
    if (drain_service_vthreads(chp, act) == EAGAIN) {
        KCALL_RESTART(act);
        return ENOERROR;
    }
    /* Check for destruction of the death channel. */
    if (chp == prp->death_chp) {
        prp->death_chp = NULL;
    }
    if (chp == prp->sys_chp) {
        prp->sys_chp = NULL;
    }

    /* Drain the three channel queues under chp->lock. Lock dropped around
     * force_ready / remote_ipc_send (both self-lock chp->lock). Unblock all
     * threads send blocked on the channel We have to do this before we NULL the
     * cop->channel pointers below so that force_ready can find the appropriate
     * PRIL_HEAD structure.
     */
    kspinlock_lock(&chp->lock);
    while ((thp = pril_first(&chp->send_queue))) {
        switch (TYPE_MASK(thp->type)) {
        case TYPE_NOTIFICATION:
        case TYPE_VNOTIFICATION:
            notification_free(chp, (notification_t *) thp);
            break;
        case TYPE_VTHREAD: {
            /* Named under the lock: once it is dropped, another path can end
             * the send and clear blocked_on.
             */
            connect_t *qcop = thp->blocked_on;

            kspinlock_unlock(&chp->lock);

            (void) remote_ipc_send((kcall_args_t *) (void *) kap,
                                   thp->un.remote.vtid, qcop, thp);
            return ENOERROR;
        }
        case TYPE_THREAD:
            /* thp is still queued under chp->lock, so it is valid; open the RCU
             * section before dropping the lock (see _channel_destroy).
             */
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

    /* Unblock all threads receive blocked on the channel receive_queue head
     * read under chp->lock to serialize against a concurrent
     * ksys_msg_receivev's LINKPRIL_BEG.
     */
    for (;;) {
        /* Per-iteration tthread_rcu section so a concurrent thread_destroy
         * can't object_free this thp between our head-read and force_ready (see
         * _channel_destroy). Exit BEFORE KSYS_PREEMPT (which may return), so
         * the section never leaks.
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
        /* Unblock all threads reply blocked on the channel reply_queue head
         * read under chp->lock.
         */
        for (;;) {
            connect_t *vcop = NULL;

            /* Per-iteration tthread_rcu section (see the receive loop above).
             * Exit before every return / KSYS_PREEMPT.
             */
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
                /* Disable unblock notification since we don't want to add more
                 * stuff to this channel that we're in the process of
                 * destroying...
                 */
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
        /* release all packages/send requests */
        if (chp->flags & RTMUX_FLG_CHF_GLOBAL) {
            struct global_msg_entry *global_msg;
            global_channel_t *global_channel = (global_channel_t *) chp;

            if (global_channel->free) {
                _sfree(global_channel->free,
                       global_channel->buffer_size + sizeof(*global_msg));
            }

            /* global_msg list is the chp->reply_queue field cast to a different
             * type; same head pointer. Wrap the head-pop in chp->lock for
             * consistency with the regular reply_queue case above.
             */
            kspinlock_lock(&chp->lock);
            while (
                (global_msg = (struct global_msg_entry *) chp->reply_queue)) {
                chp->reply_queue = (void *) global_msg->next;
                kspinlock_unlock(&chp->lock);
                _sfree(global_msg,
                       global_channel->buffer_size + sizeof(*global_msg));
                kspinlock_lock(&chp->lock);
            }
            kspinlock_unlock(&chp->lock);
        }
    }

    /* Find all server connections and mark their channels as NULL. */
    if (!(chp->flags & RTMUX_FLG_CHF_GLOBAL)) {
        for (i = 0; i < prp->chancons.nentries; ++i) {
            chancon_release(prp, chp, i, act->priority);
            KSYS_PREEMPT(act, ENOERROR);
        }
    } else {
        global_chancons_release((global_channel_t *) chp);
    }

    /* Final removal of chp from the directory. Re-take chvec_lock for the
     * vector_rem; since we already vector_flag'd at the top, this is the second
     * half of the publish/unpublish atomic pair.
     */
    kspinlock_lock(chvec_lock);
    deregister_service(chp);
    chp = vector_rem(chvec, chid);
    kspinlock_unlock(chvec_lock);
    if (!chp) {
        return EINVAL;
    }

    if (chp->flags & RTMUX_FLG_CHF_GLOBAL)
        souls = &global_channel_souls;
    else
        souls = &channel_souls;

    /* Revoke the gating caps before the soul can be reused (chp is already
     * unpublished, so no new connect can find it).
     */
    global_channel_revoke_gates(chp);

    /* RCU drain — chp is now invisible (vector_rem + earlier vector_flag). Wait
     * for any in-flight connobj_rcu reader still holding chp before recycling
     * its memory.
     */
    rcu_sched_synchronize();
    channel_wait_matches(chp);
    /* Release the channel entry. */
    object_free(prp, souls, chp);

    return EOK;
}
