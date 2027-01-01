/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <unistd.h>
#include <core/globals.h>
#include "reply-client.h"
#include "request-current.h"

_Static_assert(offsetof(kcall_args_t, msg_replyv.flags) ==
                       MSG_REPLYV_FLAGS_ARG * sizeof(uint64_t) &&
                   offsetof(kcall_args_t, msg_error.flags) ==
                       MSG_ERROR_FLAGS_ARG * sizeof(uint64_t),
               "msg_reply_own reads the flags at these saved arguments");
#include <user-slice.h>


static int msg_current_take(thread_t *act, struct kcall_args_msg_current *kap);

/* msg_current: make act the server of the reply-blocked client kap->rcvid and
 * inherit its priority unless the channel is fixed-priority. EOK or ESRCH;
 * either way the prior client's loan has ended.
 */
int kdecl ksys_msg_current(thread_t *act, struct kcall_args_msg_current *kap)
{
    bool ended;
    int r;

    /* End the prior client's loan whatever this call then does: a failed call
     * must not leave act at the priority of a client it no longer serves.
     */
    ended = thread_disown_client(act);
    if (ended)
        CRITICAL_CLEAR(act);

    r = kap->rcvid == 0 ? EOK : msg_current_take(act, kap);

    /* With no new loan (none, or an error), apply the end. That can switch act
     * out, and the trap path writes a returned status only while act still
     * runs, so publish the status first.
     */
    if (ended && (kap->rcvid == 0 || r != EOK)) {
        if (r != ENOERROR) {
            if (r == EOK)
                SETKSTATUS(act, EOK);
            else
                kcall_err(act, r);
            r = ENOERROR;
        }
        thread_prio_update(act);
    }
    return r;
}

/* thp is reply-blocked with its receive complete, specialret() included. */
static bool msg_current_ready(const thread_t *thp)
{
    return (thp->state == STATE_REPLY || thp->state == STATE_NET_REPLY) &&
           !(thp->internal_flags & RTMUX_ITF_SPECRET_PENDING);
}

/* Returns EOK, ESRCH, or ENOERROR when lookup_rcvid already set the error. */
static int msg_current_take(thread_t *act, struct kcall_args_msg_current *kap)
{
    connect_t *cop;
    channel_t *chp;
    thread_t *thp;
    int do_pi = 0;
    kdispatch_t *new_dpp = NULL;
    unsigned notify_prio = 0;

    cop = lookup_rcvid((kcall_args_t *) (void *) kap, kap->rcvid, &thp);
    if (!cop)
        return ENOERROR;

    if (!msg_current_ready(thp) || !(cop = reply_client_connection(thp, cop)))
        return ESRCH;

    /* Lock the final cop (after the VCONNECT swap) and recheck: a concurrent
     * reply, error or force_ready may have moved thp out of STATE_REPLY. A
     * channel destroy clears cop->channel under neither lock; the rcvid
     * lookup's RCU-sched section keeps a channel read here allocated.
     */
    kspinlock_lock(&cop->lock);
    if (!msg_current_ready(thp) || thp->blocked_on != cop ||
        !(chp = __atomic_load_n(&cop->channel, __ATOMIC_ACQUIRE))) {
        kspinlock_unlock(&cop->lock);
        return ESRCH;
    }

    rcu_read_lock(&tthread_rcu);
    thread_t *previous =
        __atomic_load_n(&thp->args.ms.server, __ATOMIC_ACQUIRE);
    bool settle_previous =
        previous && previous != act && thread_client_departed(previous, thp);

    thp->args.ms.server = act;
    act->client = thp;

    msg_request_received(act, thp, cop);

    /* Snapshot the PI inputs under cop->lock; the lend below takes sched_slock,
     * and SCHED < CONNECT forbids holding cop->lock then.
     */
    if ((chp->flags & RTMUX_FLG_CHF_FIXED_PRIORITY) == 0) {
        do_pi = 1;
        new_dpp = thp->dpp;
        notify_prio = msg_client_notify_prio(thp);
    }

    kspinlock_unlock(&cop->lock);

    if (settle_previous)
        thread_prio_defer_settle(previous);
    rcu_read_unlock(&tthread_rcu);

    /* The loan update can displace act before the dispatcher writes status. */
    SETKSTATUS(act, EOK);
    if (do_pi) {
        /* thp's priority is read after publication (reply_client_priority). */
        CRITICAL_INHERIT(act, thp);
        reply_client_priority(act, thp, notify_prio, new_dpp);
    } else {
        /* Drop an earlier client's loan, or a REPLY propagation would relend
         * it.
         */
        reply_client_priority(act, NULL, 0, NULL);
    }

    return EOK;
}

/* Check the caller's own iov against the process boundary. It runs ahead of
 * lookup_rcvid() so a restart has nothing to undo and every later path, the
 * remote one included, sees an in-range vector no longer than XFER_IOV_LIMIT.
 * Returns 0, EFAULT, or XFER_CALL_RESTART.
 */
static int msg_iov_check(thread_t *act, const iov_t *iov, int parts)
{
    if (parts < 0) {
        uintptr_t base = (uintptr_t) iov, last;

        last = base + PARTS_TO_LEN(parts) - 1;
        if (base > last ||
            !WITHIN_BOUNDARY(base, last, act->process->boundary_addr))
            return EFAULT;
        return 0;
    }
    return xfer_iov_sum(act, iov, parts, XFER_SCAN_ARRAY, NULL);
}

/* End a msg_readv or msg_writev copy: give up the claimed client, then report
 * len or EFAULT. Out of step, the restarted call claims the client again.
 */
static int msg_xfer_done(thread_t *act,
                         channel_t *chp,
                         thread_t *thp,
                         int xferstat,
                         unsigned len)
{
    msg_claim_release(chp, thp);
    if (xferstat == XFER_RESTART)
        return XFER_CALL_RESTART;
    if (xferstat)
        kcall_err(act, EFAULT);
    else
        SETKSTATUS(act, len);
    return ENOERROR;
}

/* msg_readv: copy from the reply-blocked client kap->rcvid, claimed with
 * MSG_DELIVERY so a concurrent reply or error cannot overwrite the source.
 */
static int msg_readv_body(thread_t *act, struct kcall_args_msg_readv *kap)
{
    connect_t *cop;
    thread_t *thp;
    int xferstat, status;
    unsigned slen;
    channel_t *chp;

    status = msg_iov_check(act, kap->rmsg, kap->rparts);
    if (status)
        return status;

    cop = lookup_rcvid((kcall_args_t *) (void *) kap, kap->rcvid, &thp);
    if (!cop)
        return ENOERROR;

    act->args.ms.rmsg = kap->rmsg;
    act->args.ms.rparts = kap->rparts;

    /* A claim another path holds is waited out by restarting the call. */
    status = reply_client_claim(act, &cop, thp, &chp);
    if (status)
        return status == EAGAIN ? XFER_CALL_RESTART : status;

    inject_claim_held();

    /* thp is claimed: the copy runs without the channel lock. */

    if (thp->flags & RTMUX_FLG_THR_BUFF_MSG) {
        unsigned dlen;

        slen = thp->args.msbuff.msglen;
        if (kap->offset < slen && act->args.ms.rparts > 1) {
            /* Walk a many-entry destination a step at a time; the cursor holds
             * the entry reached and bytes placed for this client, vector and
             * offset.
             */
            unsigned idx = 0;
            size_t copied = 0;

            slen -= kap->offset;
            if (act->xcur.armed && act->xcur.sthp == thp &&
                act->xcur.rmsg == act->args.ms.rmsg &&
                act->xcur.rparts == (int32_t) act->args.ms.rparts &&
                act->xcur.soff0 == kap->offset && act->xcur.msglen == slen) {
                idx = act->xcur.didx;
                copied = act->xcur.soff;
            }
            xferstat = xfer_cpy_diov_step(
                act, act->args.ms.rmsg, act->args.ms.rparts,
                thp->args.msbuff.buff + kap->offset, slen, &idx, &copied);
            if (xferstat == XFER_YIELD) {
                act->xcur.armed = true;
                act->xcur.sthp = thp;
                act->xcur.rmsg = act->args.ms.rmsg;
                act->xcur.rparts = (int32_t) act->args.ms.rparts;
                act->xcur.soff0 = kap->offset;
                act->xcur.msglen = (uint32_t) slen;
                act->xcur.didx = idx;
                act->xcur.soff = copied;
                KCALL_RESTART(act);
                xferstat = XFER_RESTART;
            } else {
                act->xcur.armed = false;
                slen = (unsigned) copied;
            }
        } else if (kap->offset < slen) {
            slen -= kap->offset;
            xferstat = xfer_cpy_diov(act, act->args.ms.rmsg,
                                     thp->args.msbuff.buff + kap->offset,
                                     act->args.ms.rparts, slen);
            dlen = (unsigned) xferlen_upto(act, act->args.ms.rmsg,
                                           act->args.ms.rparts, slen);
            if (dlen < slen)
                slen = dlen;
        } else {
            xferstat = 0;
            slen = 0;
        }
    } else {
#if CONFIG_PROCESSORS_MAX > 1 && defined(CONFIG_SMP_MSGOPT)

        /* Per-act in-flight markers, written only by act's hart. */
        *(volatile void **) &(act->blocked_on) = thp;
        ITF_SET(act, RTMUX_ITF_MSG_DELIVERY);
#endif
        xferstat = xfermsg_bounded(act, thp, 0, kap->offset);
        slen = thp->args.ms.msglen;
#if CONFIG_PROCESSORS_MAX > 1 && defined(CONFIG_SMP_MSGOPT)
        ITF_CLR(act, RTMUX_ITF_MSG_DELIVERY);
        act->blocked_on = 0;
        IPC_BLK(act);
#endif
    }

    return msg_xfer_done(act, chp, thp, xferstat, slen);
}



/* msg_writev: copy into the reply buffer of the claimed client kap->rcvid. */
static int msg_writev_body(thread_t *act, struct kcall_args_msg_writev *kap)
{
    connect_t *cop;
    thread_t *thp;
    int xferstat, status;
    channel_t *chp;

    status = msg_iov_check(act, kap->smsg, kap->sparts);
    if (status)
        return status;

    cop = lookup_rcvid((kcall_args_t *) (void *) kap, kap->rcvid, &thp);
    if (!cop)
        return ENOERROR;

    /* The claim keeps a reply from overwriting thp->args.ri.{rmsg,rparts}. */
    status = reply_client_claim(act, &cop, thp, &chp);
    if (status)
        return status == EAGAIN ? XFER_CALL_RESTART : status;

#if CONFIG_PROCESSORS_MAX > 1 && defined(CONFIG_SMP_MSGOPT)
    /* Per-act in-flight markers (single-writer-by-CPU). */
    *(volatile void **) &(act->blocked_on) = thp;
    ITF_SET(act, RTMUX_ITF_MSG_DELIVERY);
#endif
    act->args.ms.smsg = kap->smsg;
    act->args.ms.sparts = kap->sparts;
    xferstat = xfermsg_bounded(thp, act, kap->offset, 0);
#if CONFIG_PROCESSORS_MAX > 1 && defined(CONFIG_SMP_MSGOPT)
    ITF_CLR(act, RTMUX_ITF_MSG_DELIVERY);
    act->blocked_on = 0;
    IPC_BLK(act);
#endif

    return msg_xfer_done(act, chp, thp, xferstat, act->args.ms.msglen);
}



/* A call that returns anything but XFER_CALL_RESTART is over and drops its
 * copy's restart link (ENOERROR is a finished call with its status stored); the
 * checked vector and cursor die at the next non-restart entry
 * (xfer_begin_call).
 */
static int msg_xfer_call_end(thread_t *act, int rc)
{
    if (rc == XFER_CALL_RESTART)
        return ENOERROR;
    act->restart = NULL;
    return rc;
}

int kdecl ksys_msg_readv(thread_t *act, struct kcall_args_msg_readv *kap)
{
    return msg_xfer_call_end(act, msg_readv_body(act, kap));
}

int kdecl ksys_msg_writev(thread_t *act, struct kcall_args_msg_writev *kap)
{
    return msg_xfer_call_end(act, msg_writev_body(act, kap));
}

/* msg_readiov: describe the claimed client's send (or reply) iov as physical
 * parts (viov_to_piov). The walk is capped per call (VIOV_STEP_MAX), offset
 * skips included, so the parts may cover only a prefix; the caller continues at
 * the offset they reach. Part count via KSTATUS; EINVAL for bad flags, a
 * nonpositive count or a buffered short send; ENOTSUP for an iov array in
 * another process; EINTR/E2BIG when the skip spent its budget before a part
 * (with/without cursor); EFAULT.
 */
int kdecl ksys_msg_readiov(thread_t *act, struct kcall_args_msg_readiov *kap)
{
    connect_t *cop;
    thread_t *thp;
    int n = 0;
    channel_t *chp;
    iov_t *src_msg = NULL;
    int src_parts = 0;

    if ((kap->flags & ~(uint32_t) RTMUX_READIOV_FLAGS_ALL) || kap->parts <= 0)
        return EINVAL;

    cop = lookup_rcvid((kcall_args_t *) (void *) kap, kap->rcvid, &thp);
    if (!cop)
        return ENOERROR;

    /* Claim first: a reply holding the claim rewrites thp->flags and
     * thp->args.ms.* outside the lock, so they are read only once it is ours.
     */
    cop = reply_client_lock(cop, thp, &chp);
    if (!cop)
        return ESRCH;
    if (!reply_client_claim_locked(thp)) {
        kspinlock_unlock(&chp->lock);
        KCALL_RESTART(act); /* held for one kernel entry of its owner */
        return ENOERROR;
    }

    if (kap->flags & RTMUX_READIOV_REPLY) {
        src_msg = thp->args.ms.rmsg;
        src_parts = thp->args.ms.rparts;
    } else if (thp->flags & RTMUX_FLG_THR_BUFF_MSG) {
        /* A buffered short send left smsg/sparts stale: no iov to describe. */
        n = -EINVAL;
    } else {
        src_msg = thp->args.ms.smsg;
        src_parts = thp->args.ms.sparts;
    }

    /* viov_to_piov reads an iov array through the caller's address space; a
     * flat buffer is translated in the client's page table from any process.
     */
    if (src_parts > 0 && thp->process != act->process)
        n = -ENOTSUP;
    kspinlock_unlock(&chp->lock);

    if (n == 0)
        n = viov_to_piov(
            act, thp->process, kap->iov, kap->parts, src_msg, src_parts,
            kap->offset,
            (kap->flags & RTMUX_READIOV_CURSOR) ? kap->cursor : NULL);
    msg_claim_release(chp, thp);
    if (n < 0)
        return -n;

    SETKSTATUS(act, n);
    return ENOERROR;
}



/* msg_info: snapshot the receive info of the client kap->rcvid. */
int kdecl ksys_msg_info(thread_t *act, struct kcall_args_msg_info *kap)
{
    thread_t *thp;
    connect_t *cop;
    channel_t *chp;
    struct _msg_info info;
    struct user_slice info_slice;

    if (user_slice_init(act, kap->info, sizeof(*kap->info), sizeof(*kap->info),
                        USER_SLICE_WR, &info_slice))
        return EFAULT;

    if (!(cop = lookup_rcvid(NULL, kap->rcvid, &thp))) {
        return ENOERROR;
    }

    /* The snapshot is short and taken under the channel lock, so it needs no
     * claim of its own; a path that already claimed thp is changing its fields
     * outside the lock: wait it out.
     */
    cop = reply_client_lock(cop, thp, &chp);
    if (!cop)
        return ESRCH;
    if (thp->internal_flags & RTMUX_ITF_MSG_DELIVERY) {
        kspinlock_unlock(&chp->lock);
        KCALL_RESTART(act);
        return ENOERROR;
    }

    /* The copy-out moves the whole struct, padding included. */
    memset(&info, 0, sizeof info);
    get_rcvinfo(thp, -1, cop, &info);
    if (msg_request_stale(act, thp, cop))
        info.flags |= RTMUX_MI_STALE;
    kspinlock_unlock(&chp->lock);

    /* Copy out after the unlock, fault-safe: a sibling can unmap the page after
     * the entry probe, and a fault under the channel lock would never release
     * it.
     */
    if (user_slice_copyout(&info_slice, &info) != 0)
        return EFAULT;

    return EOK;
}


/* msg_deliver_event: execute a copy of the caller's sigevent against the client
 * kap->rcvid.
 */
int kdecl ksys_msg_deliver_event(thread_t *act,
                                 struct kcall_args_msg_deliver_event *kap)
{
    thread_t *thp;
    int status;
    unsigned cpu;
    struct sigevent event;

    if (user_slice_get(act, &event, kap->event, sizeof(event)))
        return EFAULT;
    inject_event_copied_window(act->process);

    /* The lookup (and a remote forward) reads the event: give it the copy, for
     * the caller's own can change or go meanwhile.
     */
    kap->event = &event;
    if (!lookup_rcvid((kcall_args_t *) (void *) kap, kap->rcvid, &thp))
        return ENOERROR;

    /* Held to the caller's priority, and without RTMUX_PRIV_CAP_SCHED to the
     * client's set priority too, or a server would lend what the client could
     * not.
     */
    sigevent_prio_clamp(act, &event);
    if (!(thp->process->priv_caps & RTMUX_PRIV_CAP_SCHED))
        sigevent_prio_limit(&event, thp->real_priority);

    /* A user-requested notification must not tap the critical reserve (it is
     * for hwintrs and fault delivery).
     */
    cpu = get_cpunum();
    pcpu_array[cpu].pc_soul_alloc_override = SOUL_OVERRIDE_NONCRITICAL;

    /* A -1 is held to the server's once it resolves. */
    status = sigevent_exe_limit(&event, thp, 1, 0,
                                notify_prio_clamp(act, NUM_PRI - 1));
    pcpu_array[cpu].pc_soul_alloc_override = SOUL_OVERRIDE_NONE;

    return status;
}


/* msg_verify_event: validate a sigevent against act or the client kap->rcvid.
 */
int kdecl ksys_msg_verify_event(thread_t *act,
                                struct kcall_args_msg_verify_event *kap)
{
    thread_t *thp;
    struct sigevent event;

    if (user_slice_get(act, &event, kap->event, sizeof(event)))
        return EFAULT;
    inject_event_copied_window(act->process);

    /* The lookup reads the copied event, as in ksys_msg_deliver_event. */
    kap->event = &event;
    thp = act;
    if (kap->rcvid &&
        !lookup_rcvid((kcall_args_t *) (void *) kap, kap->rcvid, &thp)) {
        return ENOERROR;
    }

    return sigevent_exe(&event, thp, 0, 0);
}


/* Bounds on the message a key covers: the _IO_DUP/_IO_OPENFD headers are far
 * smaller; the cap keeps the unprivileged VERIFY path's hash work and user
 * reads small and fixed.
 */
#define KEYDATA_MAX_PARTS 4
#define KEYDATA_MAX_BYTES 256

/* KEYDATA_MAX_FAILS (<sys/rtmux-core.h>, docs/assumptions.md) bounds online
 * guessing of the 32-bit wire key by the uncapped VERIFY.
 *
 * Invariant: a secret and the failures counted against it are one 64-bit word,
 * the secret in the high bits and the count in the low KEYDATA_FAIL_BITS, read
 * and changed only whole. A failure is charged only while the word still holds
 * the secret the VERIFY compared against, so neither a re-mint nor a VERIFY of
 * an earlier secret can spend or reset a later one's budget.
 */
#define KEYDATA_FAIL_BITS 4
#define KEYDATA_FAIL_MASK (((uint64_t) 1 << KEYDATA_FAIL_BITS) - 1)
_Static_assert(KEYDATA_MAX_FAILS <= KEYDATA_FAIL_MASK + 1,
               "the failure count does not fit beside the secret");

/* Count one wrong key against the secret in word, which a VERIFY read from
 * *keyp; the last one the budget allows retires it. Nothing is counted once
 * *keyp holds another secret or none.
 */
static void keydata_charge(uint64_t *keyp, uint64_t word)
{
    uint64_t secret = word & ~KEYDATA_FAIL_MASK;

    do {
        uint64_t next =
            (word & KEYDATA_FAIL_MASK) + 1 >= KEYDATA_MAX_FAILS ? 0 : word + 1;

        if (__atomic_compare_exchange_n(keyp, &word, next, false,
                                        __ATOMIC_RELAXED, __ATOMIC_RELAXED))
            return;
    } while ((word & ~KEYDATA_FAIL_MASK) == secret);
}

/* msg_key_data: CALCULATE (needs RTMUX_PRIV_CAP_IPC) draws a fresh random
 * 60-bit secret for the client (the seed argument is ignored) and returns a
 * SipHash tag of the message under it. VERIFY needs no cap: it compares against
 * the secret of a client on one of the caller's connections. A thread with no
 * secret (0) never verifies; why the failure budget is per thread, not per
 * verifier, is in docs/assumptions.md (KEYDATA_MAX_FAILS). Only a fault-safe
 * kernel copy of the message is hashed.
 */
int kdecl ksys_msg_keydata(thread_t *act, struct kcall_args_msg_keydata *kap)
{
    connect_t *cop;
    thread_t *thp;
    uint64_t *keyp;
    iov_t parts[KEYDATA_MAX_PARTS];
    unsigned char buf[KEYDATA_MAX_BYTES];
    size_t total = 0;
    int32_t i;
    uint32_t newkey;
    struct user_slice key_slice;

    /* Ahead of the cap test, user accesses and any change to the secret. */
    if (kap->op != RTMUX_KEYDATA_VERIFY && kap->op != RTMUX_KEYDATA_CALCULATE)
        return EINVAL;

    /* A loading child holds every cap transiently, so exclude that window. */
    if (kap->op != RTMUX_KEYDATA_VERIFY &&
        ((act->process->flags & RTMUX_FLG_PROC_LOADING) ||
         !(act->process->priv_caps & RTMUX_PRIV_CAP_IPC)))
        return EPERM;

    keydata_stir();

    if (user_slice_init(act, kap->newkey, sizeof(*kap->newkey),
                        sizeof(*kap->newkey), USER_SLICE_WR, &key_slice))
        return EFAULT;

    if (kap->parts < 0 || kap->parts > KEYDATA_MAX_PARTS)
        return EINVAL;
    if (kap->parts > 0 && user_slice_get(act, parts, kap->msg,
                                         sizeof(iov_t) * (size_t) kap->parts))
        return EFAULT;
    for (i = 0; i < kap->parts; i++) {
        size_t len = GETIOVLEN(&parts[i]);

        if (len > KEYDATA_MAX_BYTES - total)
            return EMSGSIZE;
        if (len == 0)
            continue;
        if (user_slice_get(act, buf + total, GETIOVBASE(&parts[i]), len))
            return EFAULT;
        total += len;
    }

    /* lookup_rcvid's read section keeps cop and a local thread until the
     * release below. A network connection's virtual thread is freed without
     * waiting for readers, so its secret lives on the connection instead (one
     * per connection) and nothing is forwarded to the remote IPC service.
     */
    if (!(cop = lookup_rcvid(NULL, kap->rcvid, &thp)))
        return ENOERROR; /* lookup_rcvid set the error */
    keyp = (cop->flags & COF_NETCON) ? &cop->un.remote.key : &thp->key;

    if (kap->op == RTMUX_KEYDATA_CALCULATE) {
        uint64_t secret = keydata_draw((uintptr_t) act ^ (uintptr_t) keyp) &
                          ~KEYDATA_FAIL_MASK;

        if (!secret) /* 0 means unset */
            secret = KEYDATA_FAIL_MASK + 1;

        /* One store: the fresh secret starts with no failure counted. */
        __atomic_store_n(keyp, secret, __ATOMIC_RELAXED);
        newkey = keygen(buf, total, secret);
    } else {
        uint64_t word = __atomic_load_n(keyp, __ATOMIC_RELAXED);

        newkey = ~0u;
        if (word != 0) {
            if (keygen(buf, total, word & ~KEYDATA_FAIL_MASK) == kap->key) {
                newkey = 0;
            } else {
                inject_keydata_window(act->process);
                keydata_charge(keyp, word);
            }
        }
    }
    lookup_rcvid_release();

    return user_slice_copyout(&key_slice, &newkey) ? EFAULT : EOK;
}
