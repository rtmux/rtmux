/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <core/globals.h>
#include "reply-client.h"
#include "request-current.h"
#include <unistd.h>
#include <user-slice.h>

#define SIP_ROTL(x, b) (((x) << (b)) | ((x) >> (64 - (b))))
#define SIP_ROUND(v0, v1, v2, v3) \
    do {                          \
        v0 += v1;                 \
        v1 = SIP_ROTL(v1, 13);    \
        v1 ^= v0;                 \
        v0 = SIP_ROTL(v0, 32);    \
        v2 += v3;                 \
        v3 = SIP_ROTL(v3, 16);    \
        v3 ^= v2;                 \
        v0 += v3;                 \
        v3 = SIP_ROTL(v3, 21);    \
        v3 ^= v0;                 \
        v2 += v1;                 \
        v1 = SIP_ROTL(v1, 17);    \
        v1 ^= v2;                 \
        v2 = SIP_ROTL(v2, 32);    \
    } while (0)

/* SipHash-2-4 over p[0..n) under the 128-bit key (k0, k1). */
static uint64_t siphash24(const unsigned char *p,
                          size_t n,
                          uint64_t k0,
                          uint64_t k1)
{
    uint64_t v0 = 0x736f6d6570736575ULL ^ k0;
    uint64_t v1 = 0x646f72616e646f6dULL ^ k1;
    uint64_t v2 = 0x6c7967656e657261ULL ^ k0;
    uint64_t v3 = 0x7465646279746573ULL ^ k1;
    uint64_t b = (uint64_t) n << 56;
    size_t i;

    for (; n >= 8; n -= 8, p += 8) {
        uint64_t m = 0;

        for (i = 0; i < 8; i++)
            m |= (uint64_t) p[i] << (8 * i);
        v3 ^= m;
        SIP_ROUND(v0, v1, v2, v3);
        SIP_ROUND(v0, v1, v2, v3);
        v0 ^= m;
    }
    for (i = 0; i < n; i++)
        b |= (uint64_t) p[i] << (8 * i);
    v3 ^= b;
    SIP_ROUND(v0, v1, v2, v3);
    SIP_ROUND(v0, v1, v2, v3);
    v0 ^= b;
    v2 ^= 0xff;
    SIP_ROUND(v0, v1, v2, v3);
    SIP_ROUND(v0, v1, v2, v3);
    SIP_ROUND(v0, v1, v2, v3);
    SIP_ROUND(v0, v1, v2, v3);
    return v0 ^ v1 ^ v2 ^ v3;
}

/* Boot-wide key halves for keydata tags and the entropy pool the per-thread
 * secrets are drawn from. The kernel has no hardware RNG, so the pool is fed
 * from timing and address jitter on every draw and ratcheted through SipHash;
 * see docs/capability-abi.md for what that does and does not give. Updates are
 * lock-free: a lost race only costs a little pool state, and the per-call
 * sample (cycle counter, time base, cpu, caller) keeps concurrent draws apart.
 */
static uint64_t keydata_pool[2] = {0x9e3779b97f4a7c15ULL,
                                   0xbf58476d1ce4e5b9ULL};
static uint64_t keydata_ctr;

/* Draw a fresh 64-bit value for a per-thread secret, salted by the caller. */
uint64_t keydata_draw(uintptr_t salt)
{
    unsigned char smp[40];
    uint64_t s0 = __atomic_load_n(&keydata_pool[0], __ATOMIC_RELAXED);
    uint64_t s1 = __atomic_load_n(&keydata_pool[1], __ATOMIC_RELAXED);
    uint64_t v[5], out;
    unsigned i, j;

    v[0] = clock_cycles();
    v[1] = cpu_clock_ticks();
    v[2] = (uint64_t) qtimeptr->nsec;
    v[3] = (uint64_t) salt ^ ((uint64_t) get_cpunum() << 56);
    v[4] = __atomic_add_fetch(&keydata_ctr, 1, __ATOMIC_RELAXED);
    for (i = 0; i < 5; i++)
        for (j = 0; j < 8; j++)
            smp[i * 8 + j] = (unsigned char) (v[i] >> (8 * j));
    out = siphash24(smp, sizeof smp, s0, s1);
    smp[0] ^= 0x5a;
    __atomic_store_n(&keydata_pool[0], siphash24(smp, sizeof smp, s1, s0),
                     __ATOMIC_RELAXED);
    __atomic_store_n(&keydata_pool[1], out ^ s0, __ATOMIC_RELAXED);
    return out;
}

/* Mix the current cycle count into the pool; called on every keydata kcall so
 * unprivileged callers' timing also stirs it.
 */
void keydata_stir(void)
{
    __atomic_fetch_xor(&keydata_pool[0], clock_cycles() * 0x9e3779b97f4a7c15ULL,
                       __ATOMIC_RELAXED);
}

/* The 32-bit wire key (never 0) of a kernel copy of a message under secret. */
uint32_t rdecl keygen(const unsigned char *buf, size_t n, uint64_t secret)
{
    uint32_t k = (uint32_t) siphash24(buf, n, secret, 0x726d75782d6b6579ULL);

    return k ? k : 1;
}


/* Fill *rep for a message thp sent on cop; tid -1 means thp->tid. */
void rdecl get_rcvinfo(thread_t *thp,
                       int tid,
                       connect_t *cop,
                       struct _msg_info *rep)
{
    get_rcvinfo_for(get_active_thread(get_cpunum()), thp, tid, cop, rep);
}

/* get_rcvinfo for receiver rcv: a match on a third hart fills the info of a
 * receiver that is not the thread running it.
 */
void rdecl get_rcvinfo_for(const thread_t *rcv,
                           thread_t *thp,
                           int tid,
                           connect_t *cop,
                           struct _msg_info *rep)
{
    process_t *prp;

#ifndef NDEBUG
    if (!thp)
        crash();
#endif

    /* thp->process == cop->process if we used remote_ipc_send() */
    if ((cop->flags & COF_NETCON) && TYPE_MASK(thp->type) == TYPE_VTHREAD) {
        inject_remote_reach(REMOTE_VTHREAD_INFO);
        rep->srcnd = thp->un.remote.srcnd;
        rep->nd = cop->un.remote.nd;
        rep->pid = cop->un.remote.pid;
        if ((rep->flags = (cop->un.remote.flags & RTMUX_MI_ENDIAN_BIG))) {
            rep->flags |= RTMUX_MI_ENDIAN_DIFF;
        }
    } else {
        /* A local thread forwarding on a network connection is in the server's
         * process and on this node (the union holds the remote view). Otherwise
         * the client's process is read once: its last drop clears it at any
         * moment, even under a sender with no reference of its own.
         */
        bool netcon = (cop->flags & COF_NETCON) != 0;
        process_t *client =
            netcon ? NULL : __atomic_load_n(&cop->process, __ATOMIC_ACQUIRE);

        rep->srcnd = netcon ? RTMUX_LOCAL_NODE : cop->un.lcl.nd;
        rep->nd = RTMUX_LOCAL_NODE;
        rep->pid = client ? client->pid : thp->process->pid;
        rep->flags = 0;
    }
    {
        /* Read once: a channel destroy clears the field at any moment. */
        channel_t *chp = __atomic_load_n(&cop->channel, __ATOMIC_ACQUIRE);

        rep->chid = chp ? chp->chid : -1;
    }
    rep->scoid = cop->scoid | RTMUX_SIDE_CHANNEL;
    rep->msglen = thp->args.ms.msglen;
    rep->srcmsglen = (thp->flags & RTMUX_FLG_THR_BUFF_MSG)
                         ? thp->args.ms.msglen
                         : thp->args.ms.srcmsglen;
    rep->dstmsglen = thp->args.ms.dstmsglen;
    rep->coid = (int32_t) thp->args.ms.coid;
    if (rtmux_cap_get_or_alloc_context(&thp->process->endpoint_caps, cop,
                                       (uint64_t) thp->args.ms.coid,
                                       cop->rights, &rep->endpoint_cap) != EOK)
        rep->endpoint_cap = 0;
    rep->endpoint_rights = cop->rights;
    rep->priority = thp->priority;
    if (tid == -1) {
        tid = (int) thp->tid;
    }
    rep->tid = tid + 1;

    if (thp->flags & RTMUX_FLG_THR_UNBLOCK_REQ) {
        rep->flags |= RTMUX_MI_UNBLOCK_REQ;
    }

    /* Tell the network manager when the process credentials have changed. */
    if (TYPE_MASK(thp->type) == TYPE_THREAD) {
        prp = thp->process;

        channel_t *rchp = __atomic_load_n(&remote_ipc.chp, __ATOMIC_ACQUIRE);

        /* Read once (a destroy clears it), and take the manager's process from
         * the channel, not the separately stored remote_ipc.prp.
         */
        if (rcv && rchp && rcv->process == rchp->process &&
            rep->chid == rchp->chid && (cop->flags & COF_NETCON) == 0) {
            if (cop->flags & COF_VCONNECT) {
                cop = cop->un.lcl.cop;
            }
            if (prp->seq != cop->un.lcl.seq) {
                cop->un.lcl.seq = prp->seq;
                rep->flags |= RTMUX_MI_NET_CRED_DIRTY;
            }

            /* The thread's msg_key_data secret must not reach even the net
             * manager; the remote key travels via vtp->keydata instead.
             */
            rep->msglen = 0;
        }
    }
}



/* Steps one viov_to_piov call may take once it has produced a part (one per
 * leaf translation and per iov entry read): the non-preemptible span bound in
 * docs/assumptions.md.
 */
#define VIOV_STEP_MAX 128

/* Once a part exists, stop after VIOV_STEP_MAX steps or on NEED_PREEMPT. The
 * step that makes the first part is free, so every call past the offset makes
 * progress.
 */
static inline int viov_stop(thread_t *act, int nparts, unsigned *steps)
{
    return nparts && (++*steps > VIOV_STEP_MAX || NEED_PREEMPT(act));
}

/* Each entry the offset skips costs a step. NEED_PREEMPT is not consulted: with
 * no part to return, only the cursor carries the progress.
 */
static inline int viov_skip_stop(unsigned *steps)
{
    return ++*steps > VIOV_STEP_MAX;
}

/* Read the user cursor; it must name a position the walk could have stopped at,
 * or is rejected (not clamped). NULL means the start. 0, -EFAULT or -EINVAL.
 */
static int viov_cursor_load(thread_t *act,
                            const struct _iov_cursor *curp,
                            int vparts,
                            size_t voffset,
                            int *entry,
                            size_t *start)
{
    struct _iov_cursor c;

    *entry = 0;
    *start = 0;
    if (!curp)
        return 0;
    if (user_slice_get(act, &c, curp, sizeof(c)))
        return -EFAULT;
    if (c.spare || c.entry > (unsigned) vparts || c.start > voffset ||
        (!c.entry && c.start))
        return -EINVAL;
    *entry = (int) c.entry;
    *start = (size_t) c.start;
    return 0;
}

/* Store the cursor (entry holds the next unread byte, start bytes precede it);
 * nonzero on a fault.
 */
static int viov_cursor_store(thread_t *act,
                             struct _iov_cursor *curp,
                             int entry,
                             size_t start)
{
    struct _iov_cursor c = {.start = start, .entry = (uint32_t) entry};

    return curp && user_slice_put(act, curp, &c, sizeof(c));
}

static inline int piov_store(const struct user_slice *out,
                             int i,
                             const iov_t *part)
{
    return xfer_memcpy((iov_t *) out->base + i, part, sizeof(*part));
}

/* Convert a virtual iov (past voffset; negative vparts is one flat buffer) of
 * prp into at most pparts coalesced physical parts at piop. viop and piop are
 * user memory of act, checked once and then touched only by fault-recovering
 * copies. The walk can stop early (viov_stop), so the parts may cover only a
 * prefix; the caller continues at voffset plus the bytes they cover. A cursor
 * (curp, updated on any result but -EFAULT) lets a continuation resume its
 * skip, so the skips of a whole message add up to one pass over its entries.
 *
 * Returns the part count (0 only when nothing remains past voffset), -EINTR if
 * the skip spent its budget before a part (call again), -E2BIG for that with no
 * cursor, -EINVAL for a bad cursor, or -EFAULT.
 */
int viov_to_piov(thread_t *act,
                 process_t *prp,
                 iov_t *piop,
                 int pparts,
                 const iov_t *viop,
                 int vparts,
                 size_t voffset,
                 struct _iov_cursor *curp)
{
    const pid_t pid = prp ? prp->pid : 0;
    const size_t pgsz = vm_ops->pagesize;
    const iov_t *ents = NULL;
    struct user_slice in, out;
    iov_t part, cur;
    int nparts = 0, i, ret;
    size_t estart = 0;
    unsigned steps = 0;

    if (user_slice_init(act, piop, (size_t) pparts * sizeof(*piop),
                        (size_t) pparts * sizeof(*piop), USER_SLICE_WR, &out))
        return -EFAULT;
    if (vparts < 0) {
        /* A flat buffer is its own single entry; nothing to read. */
        SETIOV(&part, viop, PARTS_TO_LEN(vparts));
        vparts = 1;
    } else if (user_slice_init(act, viop, (size_t) vparts * sizeof(*viop),
                               (size_t) vparts * sizeof(*viop), USER_SLICE_RD,
                               &in)) {
        return -EFAULT;
    } else {
        ents = (const iov_t *) in.base;
    }

    if ((ret = viov_cursor_load(act, curp, vparts, voffset, &i, &estart)))
        return ret;
    voffset -= estart;

    for (; i < vparts; i++) {
        uintptr_t vaddr;
        size_t vlen, n;

        if (viov_stop(act, nparts, &steps))
            goto done;
        if (ents && xfer_memcpy(&part, &ents[i], sizeof(part)))
            return -EFAULT;

        /* Only a walk with no part yet is skipping; after the first part a
         * zero-length entry is just a step viov_stop charged.
         */
        if (voffset >= GETIOVLEN(&part)) {
            if (!nparts && viov_skip_stop(&steps)) {
                ret = curp ? -EINTR : -E2BIG;
                if (viov_cursor_store(act, curp, i, estart))
                    return -EFAULT;
                return ret;
            }
            voffset -= GETIOVLEN(&part);
            estart += GETIOVLEN(&part);
            continue;
        }

        /* The client can rewrite its iov after the send checked it: recheck it
         * lies in the client's user range.
         */
        if (prp &&
            user_slice_check((uintptr_t) GETIOVBASE(&part), GETIOVLEN(&part),
                             SIZE_MAX, prp->boundary_addr))
            return -EFAULT;
        vaddr = (uintptr_t) GETIOVBASE(&part) + voffset;
        vlen = GETIOVLEN(&part) - voffset;
        voffset = 0;

        for (; vlen; vlen -= n, vaddr += n) {
            paddr_t paddr;
            size_t leaf;

            if (viov_stop(act, nparts, &steps))
                goto done;

            /* Bound the step by the leaf that maps vaddr, so a chunk never runs
             * into the physically next frame. Unmapped: to the page boundary.
             */
            if (vm_ops->vaddrinfo(pid, prp, vaddr, &paddr, &leaf, VI_NORMAL) ==
                PROT_NONE) {
                paddr = ~(paddr_t) 0;
                leaf = pgsz - (vaddr & (pgsz - 1));
            }
            n = min(vlen, leaf);

            /* An unmapped part (base ~0) never extends: base + len wraps to a
             * small value that a real frame could match.
             */
            if (nparts &&
                (paddr_t) (uintptr_t) GETIOVBASE(&cur) != ~(paddr_t) 0 &&
                paddr ==
                    (paddr_t) (uintptr_t) GETIOVBASE(&cur) + GETIOVLEN(&cur)) {
                SETIOV(&cur, GETIOVBASE(&cur), GETIOVLEN(&cur) + n);
                continue;
            }

            /* Emit cur; the last part there is room for ends the walk. */
            if (nparts && piov_store(&out, nparts - 1, &cur))
                return -EFAULT;
            SETIOV(&cur, (uintptr_t) paddr, n);
            if (++nparts == pparts)
                goto done;
        }
        estart += GETIOVLEN(&part);
    }

done:
    if (nparts && piov_store(&out, nparts - 1, &cur))
        return -EFAULT;
    if (viov_cursor_store(act, curp, i, estart))
        return -EFAULT;
    return nparts;
}


static pril_t *send_loan_entry(pril_t *p)
{
    if (TYPE_MASK(p->type) == TYPE_THREAD || TYPE_MASK(p->type) == TYPE_VTHREAD)
        return &((thread_t *) p)->send_loan;
    return &((notification_t *) p)->send_loan;
}

void rdecl channel_send_add_locked(channel_t *chp, void *entry)
{
    pril_t *p = entry;

    pril_add(&chp->send_queue, p);
    if (channel_tracks_loans(chp)) {
        pril_t *loan = send_loan_entry(p);
        unsigned notify = TYPE_MASK(p->type) == TYPE_THREAD
                              ? msg_client_notify_prio(entry)
                              : 0;

        loan->priority = notify ? (uint8_t) notify : p->priority;
        loan->type = notify ? TYPE_FORWARDED_LOAN
                            : TYPE_SEND_LOAN | (p->type & TYPE_FLAG_FIRST);
        pril_add(notify ? &chp->forwarded_loans : &chp->ordinary_loans, loan);
    }
}

void rdecl channel_send_rem_locked(channel_t *chp, void *entry)
{
    if (channel_tracks_loans(chp)) {
        pril_t *loan = send_loan_entry(entry);

        pril_rem(TYPE_MASK(loan->type) == TYPE_FORWARDED_LOAN
                     ? &chp->forwarded_loans
                     : &chp->ordinary_loans,
                 loan);
        loan->type = 0;
    }
    pril_rem(&chp->send_queue, entry);
}

/* End a virtual thread's send on cop: unqueue and stop it. A reply, an error, a
 * channel destroy and force_ready() can race from other harts, so the send is
 * checked and taken in one hold of the channel lock. queued also ends a send
 * not yet received. EOK; ESRCH when it is no longer waiting on cop; EAGAIN
 * while another path holds MSG_DELIVERY or WAIT_PENDING (one kernel entry at
 * most).
 */
static int remote_ipc_end(connect_t *cop, thread_t *thp, bool queued)
{
    channel_t *chp = __atomic_load_n(&cop->channel, __ATOMIC_ACQUIRE);

    if (!chp) {
        /* No queue and no lock left: taking blocked_on decides. */
        void *expected = cop;

        if (!__atomic_compare_exchange_n(&thp->blocked_on, &expected, NULL,
                                         false, __ATOMIC_ACQ_REL,
                                         __ATOMIC_ACQUIRE))
            return ESRCH;
    } else {
        kspinlock_lock(&chp->lock);
        if (thp->blocked_on != cop || (thp->state != STATE_REPLY &&
                                       !(queued && thp->state == STATE_SEND))) {
            kspinlock_unlock(&chp->lock);
            return ESRCH;
        }
        if (thp->internal_flags &
            (RTMUX_ITF_MSG_DELIVERY | RTMUX_ITF_WAIT_PENDING)) {
            kspinlock_unlock(&chp->lock);
            return EAGAIN;
        }
        inject_remote_reach(REMOTE_SEND_UNQUEUE);
        if (thp->state == STATE_SEND)
            channel_send_rem_locked(chp, thp);
        else
            LINKPRIL_REM(thp);
        thp->blocked_on = NULL;
    }
    IPC_BLK(thp);
    if (thp->args.ms.server != 0) {
        thp->args.ms.server->client = 0;
        thp->args.ms.server = 0;
    }
    thp->state = STATE_STOPPED;
    if (chp)
        kspinlock_unlock(&chp->lock);
    snap_time(&thp->timestamp_last_block, 0);
    _TRACE_TH_EMIT_STATE(thp, STOPPED);
    return EOK;
}

/* Forward the active thread's message operation on vthread thp to the remote
 * IPC service and reply-block it there; the service does the transfer. With no
 * service, a channel destroy repairs the vthread.
 *
 * Returns cop for __KSYS_MSG_CURRENT, otherwise NULL (errno set on failure).
 */
static connect_t *remote_ipc_send_on(channel_t *service,
                                     kcall_args_t *kap,
                                     unsigned vtid,
                                     connect_t *cop,
                                     thread_t *thp)
{
    thread_t *act = get_active_thread(get_cpunum());
    int type = (int) KTYPE(act);
    int status;
    unsigned prio;

    if (!service) {
        if (type == __KSYS_CHANNEL_DESTROY) {
            /* Ended here or elsewhere, the drain reads the queue again. */
            (void) remote_ipc_end(cop, thp, true);
            KCALL_RESTART(act);
        } else {
            kcall_err(act, EREMOTE);
        }
        return NULL;
    }

    switch (type) {
    case __KSYS_MSG_VERIFY_EVENT:
        /* @@@ Not supported yet */
        kcall_err(act, EREMOTE);
        return NULL;

    case __KSYS_MSG_DELIVER_EVENT:
    case __KSYS_CHANNEL_DESTROY:
        /* The only two that need no reply-blocked connection. */
        break;

    default:
        /* A receiver can answer before the send names its connection: wait for
         * the send to be whole, as a local reply does.
         */
        if (thp->internal_flags & RTMUX_ITF_WAIT_PENDING) {
            inject_remote_reach(REMOTE_REPLY_AWAIT);
            while (thp->internal_flags & RTMUX_ITF_WAIT_PENDING)
                __asm__ volatile("" ::: "memory");
        }
        cpu_smp_mb();
        if (thp->state != STATE_REPLY || thp->blocked_on != cop) {
            kcall_err(act, ESRCH);
            return NULL;
        }
    }

    act->args.ms.rparts = 0;
    act->args.ms.dstmsglen = 0;

    switch (type) {
    case __KSYS_MSG_READV:
        act->args.ms.srcmsglen =
            (uint32_t) xferlen(act, kap->msg_readv.rmsg, kap->msg_readv.rparts);
        act->args.ms.dstmsglen = act->args.ms.srcmsglen;
        act->args.ms.rmsg = kap->msg_readv.rmsg;
        act->args.ms.rparts = kap->msg_readv.rparts;
        act->args.ms.sparts = 0;
        act->args.ms.msglen = kap->msg_readv.offset;
        break;

    case __KSYS_MSG_READWRITEV:
    case __KSYS_MSG_READIOV: /* no local pages to name for a remote client */
        kcall_err(act, EREMOTE);
        return NULL;

    case __KSYS_MSG_WRITEV:
        act->args.ms.srcmsglen = (uint32_t) xferlen(act, kap->msg_writev.smsg,
                                                    kap->msg_writev.sparts);
        act->args.ms.smsg = kap->msg_writev.smsg;
        act->args.ms.sparts = kap->msg_writev.sparts;
        act->args.ms.msglen = kap->msg_writev.offset;
        break;

    case __KSYS_MSG_REPLYV:
        act->args.ms.srcmsglen = (uint32_t) xferlen(act, kap->msg_replyv.smsg,
                                                    kap->msg_replyv.sparts);
        act->args.ms.smsg = kap->msg_replyv.smsg;
        act->args.ms.sparts = kap->msg_replyv.sparts;
        act->args.ms.msglen = (uint32_t) kap->msg_replyv.status;
        break;

    case __KSYS_MSG_DELIVER_EVENT:
        act->args.msbuff.msglen = sizeof *kap->msg_deliver_event.event;
        memcpy(act->args.msbuff.buff, kap->msg_deliver_event.event,
               sizeof *kap->msg_deliver_event.event);
        atomic_or((volatile unsigned *) &act->flags, RTMUX_FLG_THR_BUFF_MSG);
        break;

    case __KSYS_CHANNEL_DESTROY:
        act->args.msbuff.msglen = sizeof(int);
        *(int *) act->args.msbuff.buff = ESRCH;
        atomic_or((volatile unsigned *) &act->flags, RTMUX_FLG_THR_BUFF_MSG);
        type = __KSYS_MSG_ERROR;
        break;

    case __KSYS_MSG_ERROR:
        act->args.msbuff.msglen = sizeof kap->msg_error.err;
        memcpy(act->args.msbuff.buff, &kap->msg_error.err,
               sizeof kap->msg_error.err);
        atomic_or((volatile unsigned *) &act->flags, RTMUX_FLG_THR_BUFF_MSG);
        break;

    case __KSYS_MSG_CURRENT:
        return cop;

    default:
        crash();
    }

    if (type == __KSYS_MSG_REPLYV || type == __KSYS_MSG_ERROR) {
        bool destroy = (int) KTYPE(act) == __KSYS_CHANNEL_DESTROY;

        inject_remote_reach(REMOTE_SEND_ENDS);
        inject_remote_end_window(act->process);
        status = remote_ipc_end(cop, thp, destroy);
        if (status != EOK) {
            /* A reply that lost the send fails; a claim or a destroy retries.
             */
            atomic_clr((volatile unsigned *) &act->flags,
                       RTMUX_FLG_THR_BUFF_MSG);
            if (destroy || status == EAGAIN) {
                KCALL_RESTART(act);
            } else {
                kcall_err(act, status);
            }
            return NULL;
        }
    } else if (!connect_link_get(cop)) {
        /* The service's reply drops this link. None can be added after the
         * client's last drop: it may free cop as soon as this hart blocks.
         */
        atomic_clr((volatile unsigned *) &act->flags, RTMUX_FLG_THR_BUFF_MSG);
        kcall_err(act, ESRCH);
        return NULL;
    }

    act->args.ms.server = 0;
    act->args.ms.coid = vtid;

    /* A NETCON never takes part in the credential-sequence update. */
    struct _msg_info origin = {0};
    get_rcvinfo_for(NULL, act, -1, cop, &origin);
    uintptr_t value = (act->tid << 16) | (cop->un.remote.coid & 0xffff);
    debug_set_blocked_connect(act, cop,
                              __atomic_load_n(&cop->channel, __ATOMIC_ACQUIRE));
    inject_remote_forward_window(act->process);

    /* STATE_REPLY and blocked_on are published before act is on the queue: a
     * wake that reads them (a detach's drain) waits out WAIT_PENDING, as for a
     * local send, and does not unlink a thread that is not linked yet.
     */
    ITF_SET(act, RTMUX_ITF_WAIT_PENDING);
    cpu_smp_mb(); /* the flag (a relaxed amoor) before the state */
    act->state = STATE_REPLY;
    act->restart = 0;
    inject_remote_reach(REMOTE_SEND_BLOCK);

    _TRACE_TH_EMIT_STATE(act, REPLY);
    block();
    act->blocked_on = cop;
    IPC_BLK(act);

    /* Released before notification_deliver / force_ready (both take SCHED). A
     * detach of cop closes forwarding under this lock before it drains the
     * reply waits (detach_run): queued before, act is in its walk; after, act
     * ends its own wait, and the service is not told.
     */
    kspinlock_lock(&service->lock);
    LINKPRIL_BEG(service->reply_queue, act, thread_t);
    bool closed = __atomic_load_n(&cop->net_detached, __ATOMIC_RELAXED);
    kspinlock_unlock(&service->lock);
    cpu_smp_mb();
    ITF_CLR(act, RTMUX_ITF_WAIT_PENDING);
    timeout_deferred_fire(); /* a reply timeout deferred meanwhile */
    if (closed) {
        force_ready(act, ESRCH | _FORCE_SET_ERROR | _FORCE_NO_UNBLOCK);
        return NULL;
    }

    prio = (unsigned) origin.priority;
    if (prio > NUM_PRI - 1)
        prio = NUM_PRI - 1;
#ifdef CONFIG_DEBUG_INJECT
    /* The service must not hear of a send its sender has not finished. */
    if (thp->internal_flags & RTMUX_ITF_WAIT_PENDING)
        inject_remote_reach(REMOTE_FORWARD_UNWHOLE);
#endif
    status = notification_deliver(service, prio | _NOTIFICATION_PRIO_VTID, type,
                                  value, (int32_t) (intptr_t) act, 0, &origin);
    if (status != EOK) {
        force_ready(act, (unsigned) status | _FORCE_SET_ERROR);
    }

    return NULL;
}


connect_t *rdecl remote_ipc_send(kcall_args_t *kap,
                                 unsigned vtid,
                                 connect_t *cop,
                                 thread_t *thp)
{
    /* The pin keeps the service's retire drain waiting for this send's queue
     * and notification work. A connection of an earlier registration has no
     * service: its detach tells the one there is nothing.
     */
    kspinlock_lock(&vthread_slock);
    channel_t *service = remote_ipc.chp;
    if (service && !__atomic_load_n(&service->destroying, __ATOMIC_ACQUIRE) &&
        remote_ipc_current(cop))
        ++service_retire_pins;
    else
        service = NULL;
    kspinlock_unlock(&vthread_slock);

    connect_t *result = remote_ipc_send_on(service, kap, vtid, cop, thp);
    if (service) {
        kspinlock_lock(&vthread_slock);
        --service_retire_pins;
        kspinlock_unlock(&vthread_slock);
    }
    return result;
}

/* Stamp vthread vtid with the remote send parameters; NULL if there is none. */
vthread_t *rdecl remote_ipc_vthread(unsigned vtid, struct _vtid_info *vtp)
{
    vthread_t *thp;
    unsigned prio;

    thp = vector_lookup(&vthread_vector, vtid);

    if (!thp || thp->un.remote.vtid != vtid)
        return NULL;

    thp->args.ms.coid = vtp->coid;
    prio = vtp->priority;
    if (prio > NUM_PRI - 1)
        prio = NUM_PRI - 1;
    thp->priority = (uint8_t) prio;
    thp->key = (uint32_t) vtp->keydata;
    thp->un.remote.srcnd = vtp->srcnd;

    return thp;
}


/* Free the queued unblock notifications for rcvid on cop's channel and clear
 * thp's UNBLOCK_QUEUED. No SCHED primitive runs in the walk. Callers MUST NOT
 * hold chp->lock on entry.
 */
void rdecl remove_unblock(thread_t *thp, connect_t *cop, int rcvid)
{
    notification_t *pup, *pup2;

    /* Read once (a destroy clears it); the caller's lookup_rcvid read section
     * keeps chp alive.
     */
    channel_t *chp = __atomic_load_n(&cop->channel, __ATOMIC_ACQUIRE);

    if (!chp) {
        return;
    }

    kspinlock_lock(&chp->lock);
    for (pup = pril_first(&chp->send_queue); pup; pup = pup2) {
        pup2 = pril_next(pup);
        if ((TYPE_MASK(pup->type) == TYPE_NOTIFICATION) &&
            (pup->code == _NOTIFICATION_CODE_UNBLOCK) &&
            (pup->value == rcvid)) {
            notification_free(chp, pup);
        }
    }
    kspinlock_unlock(&chp->lock);

    atomic_clr((volatile unsigned *) &thp->internal_flags,
               RTMUX_ITF_UNBLOCK_QUEUED);
}

/* thp's request on cop ended without its unblock: free a notice still queued
 * for it, or the server, receiving it later, acts on the request a thread that
 * reuses the number has blocked under the same rcvid, and the thread's next
 * unblock takes a second soul from its create's reserve. A channel being
 * destroyed frees its queue itself: its drain, which ends every reply wait so,
 * skips the walk, which would make the drain quadratic in its clients. Not
 * under chp->lock.
 */
void rdecl msg_request_drop_unblock(thread_t *thp, connect_t *cop)
{
    channel_t *chp;

    if (!(thp->internal_flags & RTMUX_ITF_UNBLOCK_QUEUED) ||
        TYPE_MASK(thp->type) == TYPE_VTHREAD || (cop->flags & COF_NETCON))
        return;
    chp = __atomic_load_n(&cop->channel, __ATOMIC_ACQUIRE);
    if (chp && !__atomic_load_n(&chp->destroying, __ATOMIC_RELAXED))
        remove_unblock(thp, cop, msg_request_rcvid(thp, cop));
    else
        ITF_CLR(thp, RTMUX_ITF_UNBLOCK_QUEUED);
}

/* Request identity (summary in reply-client.h).
 *
 * - every send takes a new identity (req_gen);
 * - a server thread's receive records the rcvid it returned with the identity
 *   of the request behind it (rcv_key); an unblock notification records the
 *   request it was made for, any other notification clears the record, and
 *   MsgCurrent records the request it adopts;
 * - a reply, error, read, write or info call on the held rcvid for another
 *   request is refused while another thread serves that request
 *   (reply_client_lock).
 *
 * Only a thread's own last receive is checked. Servers that park a request and
 * answer it from any thread must keep working, so a thread whose request
 * another thread answered is released (its record keeps the rcvid with identity
 * 0), and a stale holder is refused only while the present request has a server
 * of its own (the client's server link, cleared by that server's next receive).
 * A reply or error that asks for its own request only (RTMUX_REPLY_OWN, the
 * dispatchers') is refused by any stale record, a released one included.
 *
 * The record is one word (rcvid low, 32 bits of identity high) so each update
 * is one atomic store or exchange; a holder across 2^31 sends (identities step
 * by 2) could alias and not be refused. 0 is no rcvid: a connection slot is
 * never 0.
 */
/* Odd from 1 on, stepping by 2: an identity's 32 bits are never 0, which is a
 * released record's (msg_request_answered).
 */
static uint64_t msg_request_seq = 1;

/* One counter for all harts, so an identity differs from every one a server can
 * still hold.
 *
 * The last request's unblock state is cleared too: a request that ended other
 * than by reply or error leaves its mark set, which would make force_ready send
 * no notification for the next one. A force_ready still at work on the last
 * request checks the identity under the channel lock before it marks, so the
 * new identity is published first.
 */
void msg_request_begin(thread_t *sender)
{
    __atomic_store_n(&sender->req_gen,
                     __atomic_add_fetch(&msg_request_seq, 2, __ATOMIC_RELAXED),
                     __ATOMIC_RELEASE);
    ITF_CLR(sender, RTMUX_ITF_UNBLOCK_QUEUED);
    atomic_clr(&sender->flags, RTMUX_FLG_THR_UNBLOCK_REQ);
}

void msg_request_received(thread_t *server,
                          const thread_t *client,
                          const connect_t *cop)
{
    if (TYPE_MASK(client->type) == TYPE_VTHREAD || (cop->flags & COF_NETCON))
        return; /* numbered otherwise, and not checked */
    __atomic_store_n(&server->rcv_key,
                     msg_key(msg_request_rcvid(client, cop), client->req_gen),
                     __ATOMIC_RELEASE);
}

void msg_notification_received(thread_t *server,
                               int code,
                               int rcvid,
                               uint64_t gen)
{
    __atomic_store_n(
        &server->rcv_key,
        code == _NOTIFICATION_CODE_UNBLOCK && gen ? msg_key(rcvid, gen) : 0,
        __ATOMIC_RELEASE);
}

/* replier answered client's request (client claimed): release replier's record
 * of it, and that of another thread down as its server, which handed it on, to
 * the rcvid with identity 0, which no request has (msg_request_seq is odd).
 */
void msg_request_answered(thread_t *replier,
                          const thread_t *client,
                          const connect_t *cop)
{
    uint64_t key, expect, released;
    thread_t *server;

    if (TYPE_MASK(client->type) == TYPE_VTHREAD || (cop->flags & COF_NETCON))
        return;
    released = msg_key(msg_request_rcvid(client, cop), 0);
    key = released | client->req_gen << 32;
    expect = key;
    (void) __atomic_compare_exchange_n(&replier->rcv_key, &expect, released,
                                       false, __ATOMIC_ACQ_REL,
                                       __ATOMIC_RELAXED);

    /* The link is cleared by the server's teardown; the guard keeps a thread
     * read from it allocated, as in thread_disown_client().
     */
    rcu_read_lock(&tthread_rcu);
    server = __atomic_load_n(&client->args.ms.server, __ATOMIC_ACQUIRE);
    if (server && server != replier) {
        expect = key;
        (void) __atomic_compare_exchange_n(&server->rcv_key, &expect, released,
                                           false, __ATOMIC_ACQ_REL,
                                           __ATOMIC_RELAXED);
    }
    rcu_read_unlock(&tthread_rcu);
}

static uint64_t reply_stale_gen_refusals;

void kext_reply_stale_gen_refusals(void *data)
{
    thread_t *act = get_active_thread(get_cpunum());
    uint64_t count =
        __atomic_load_n(&reply_stale_gen_refusals, __ATOMIC_RELAXED);
    int err = user_slice_put(act, data, &count, sizeof count);

    if (err)
        kcall_err(act, err);
    else
        SETKSTATUS(act, EOK);
}

/* Lock the channel serving the reply-blocked client an rcvid named.
 *
 * Returns the connection the client is blocked on with *chpp locked, or NULL
 * with nothing locked (ESRCH).
 *
 * The rcvid lookup's RCU-sched section keeps a channel read from
 * received->channel allocated (ksys_channel_destroy clears the field before its
 * rcu_sched_synchronize()), but not attached, so the field is read once and a
 * NULL fails. A client found in STATE_REPLY blocked on the connection (or on a
 * virtual connection of it) is on chp's reply queue: the sender links itself
 * and the destroy drain unlinks it under chp->lock.
 *
 * A sender stores STATE_REPLY, its queue link and blocked_on in separate steps
 * bracketed by WAIT_PENDING, and its receiver can use the rcvid before the last
 * one, so wait the bracket out first.
 */
connect_t *reply_client_lock(connect_t *received,
                             thread_t *client,
                             channel_t **chpp)
{
    channel_t *chp;
    connect_t *bound;

    while (client->internal_flags & RTMUX_ITF_WAIT_PENDING)
        __asm__ volatile("" ::: "memory");
    cpu_smp_mb();
    inject_reply_claim_stall(received);
    chp = __atomic_load_n(&received->channel, __ATOMIC_ACQUIRE);
    if (!chp)
        return NULL;
    kspinlock_lock(&chp->lock);
    if ((client->state == STATE_REPLY || client->state == STATE_NET_REPLY) &&
        !(client->internal_flags & RTMUX_ITF_SPECRET_PENDING) &&
        (bound = reply_client_connection(client, received)) != NULL &&
        msg_request_current(get_active_thread(get_cpunum()), client, bound,
                            &reply_stale_gen_refusals)) {
        *chpp = chp;
        return bound;
    }
    kspinlock_unlock(&chp->lock);
    return NULL;
}

/* Take MSG_DELIVERY on a client from reply_client_lock(), lock held. The bit
 * has one owner: setting it twice lets the first release expose the second
 * owner's copy. It is set in every configuration, even where force_ready does
 * not read it (no CONFIG_SMP_MSGOPT), to exclude the claimers from each other.
 */
bool reply_client_claim_locked(thread_t *client)
{
    if (client->internal_flags & RTMUX_ITF_MSG_DELIVERY)
        return false;
    ITF_SET(client, RTMUX_ITF_MSG_DELIVERY);
    return true;
}

/* reply_client_lock(), the claim, and the unlock. While the claim is held
 * force_ready defers to the claimer and the channel cannot finish its destroy
 * drain, so *chpp and *copp stay usable until msg_claim_release() or the
 * caller's unlink. EOK; ESRCH; or EAGAIN when another path holds the claim (for
 * at most one kernel entry): act's call is then already restarted, since
 * failing it would lose a deliverable reply.
 */
int reply_client_claim(thread_t *act,
                       connect_t **copp,
                       thread_t *client,
                       channel_t **chpp)
{
    connect_t *bound = reply_client_lock(*copp, client, chpp);
    bool taken;

    if (!bound)
        return ESRCH;
    taken = reply_client_claim_locked(client);
    kspinlock_unlock(&(*chpp)->lock);
    if (!taken) {
        KCALL_RESTART(act);
        return EAGAIN;
    }
    *copp = bound;
    return EOK;
}

/* Give up a MSG_DELIVERY claim without completing the exchange, and deliver a
 * wake force_ready deferred to the claimer, after the unlock (SCHED < CHANNEL).
 */
void msg_claim_release(channel_t *chp, thread_t *peer)
{
    unsigned status = 0;
    uint32_t seq = 0;
    bool wake = false;
    bool thread = TYPE_MASK(peer->type) == TYPE_THREAD;

    kspinlock_lock(&chp->lock);
    ITF_CLR(peer, RTMUX_ITF_MSG_DELIVERY);
    if (peer->internal_flags & RTMUX_ITF_MSG_FORCE_RDY) {
        ITF_CLR(peer, RTMUX_ITF_MSG_FORCE_RDY);
        status = msg_deferred_status(peer);
        if (thread)
            seq = thread_wake_seq(peer);
        wake = true;
    }
    kspinlock_unlock(&chp->lock);

    /* The peer can be answered and enter another wait before the wake below:
     * name the wait it was deferred from (a vthread has no wake count).
     */
    if (wake && thread)
        (void) force_ready_wait(peer, status, seq);
    else if (wake)
        force_ready(peer, status);
}

/* The client can time out or be taken over meanwhile: read the link inside the
 * lifetime guard and clear only a reverse link that still names srv.
 */
bool rdecl thread_disown_client(thread_t *srv)
{
    bool ended = false;
    if (!__atomic_load_n(&srv->client, __ATOMIC_ACQUIRE))
        return false;
    rcu_read_lock(&tthread_rcu);
    thread_t *client = __atomic_load_n(&srv->client, __ATOMIC_ACQUIRE);
    if (client) {
        thread_t *expect = srv;
        (void) __atomic_compare_exchange_n(&client->args.ms.server, &expect,
                                           NULL, false, __ATOMIC_ACQ_REL,
                                           __ATOMIC_RELAXED);
        ended = thread_client_departed(srv, client);
    }
    rcu_read_unlock(&tthread_rcu);
    return ended;
}

/* Send the remote IPC thread's buffered message to a local channel: always
 * queued, then matched with a parked receiver (msg_channel_match), so no copy
 * that a wake of act could not stop runs from act's buffer. ENOERROR, or
 * EBADF/EINVAL/ENXIO/ESRCH.
 */
int rdecl remote_ipc_msg(thread_t *act, connect_t *cop, unsigned prio)
{
    channel_t *chp;

    if (!(chp = cop->channel)) {
        return EBADF;
    }

    /* Its reply wait would be on the service's own reply queue, which the match
     * does not arrange (match_sender_kind_locked).
     */
    if (cop->flags & COF_NETCON)
        return EINVAL;

    act->args.msbuff.rmsg = (void *) -1;
    act->args.msbuff.rparts = 0;

    if (chp->process->flags & (RTMUX_FLG_PROC_TERMING | RTMUX_FLG_PROC_ZOMBIE |
                               RTMUX_FLG_PROC_COREDUMP)) {
        return ENXIO;
    }

    /* block() reports a quiescent state, ending the read section that keeps chp
     * and cop allocated: pin the channel (a destroy waits for pins) and take
     * the send's link on cop, which the queue holds and the reply drops.
     */
    if (!connect_link_get(cop))
        return EBADF;
    kspinlock_lock(&chp->lock);
    if (cop->channel != chp || !channel_match_pin_locked(chp)) {
        kspinlock_unlock(&chp->lock);
        if (connect_client_drop(cop, prio))
            connect_soul_free(cop->process, cop);
        return ESRCH;
    }
    kspinlock_unlock(&chp->lock);
    atomic_or((volatile unsigned *) &act->flags, RTMUX_FLG_THR_BUFF_MSG);

    /* WAIT_PENDING covers the step from the send state to the queue for a
     * forced wake that sees STATE_NET_SEND.
     */
    ITF_SET(act, RTMUX_ITF_WAIT_PENDING);
    cpu_smp_mb(); /* the flag (a relaxed amoor) before the state */
    bool tracked = channel_tracks_loans(chp);
    if (tracked)
        thread_send_publish(act, chp);
    act->state = STATE_NET_SEND; /* Must be set before calling block() */
    _TRACE_TH_EMIT_STATE(act, NET_SEND);
    block();

    /* Recheck ->destroying under chp->lock, as ksys_msg_sendv does: a destroy
     * sets it under this lock before it drains send_queue, so a clear flag
     * means the drain will see our entry, and a set one that queueing would
     * strand the sender forever. act is off the run queue but not queued:
     * re-ready it.
     */
    kspinlock_lock(&chp->lock);
    if (chp->destroying || cop->channel != chp) {
        kspinlock_unlock(&chp->lock);

        /* After block() the trap return skips writing act's status, so store
         * the ESRCH explicitly, as force_ready does for a drained sender.
         */
        atomic_clr((volatile unsigned *) &act->flags, RTMUX_FLG_THR_BUFF_MSG);
        SETKSTATUS(act, -ESRCH);
        if (tracked)
            thread_send_publish(act, NULL);
        cpu_smp_mb();
        ITF_CLR(act, RTMUX_ITF_WAIT_PENDING);
        ready(act);
        channel_match_unpin(chp);

        /* The link was never handed to the queue. */
        if (connect_client_drop(cop, prio))
            connect_soul_free(cop->process, cop);
        return ESRCH;
    }

    /* blocked_on and the queue entry are published in one locked step: a path
     * that unlinks a sender it finds blocked on cop under this lock (a priority
     * change) must not find it before it is queued.
     */
    act->blocked_on = cop;
    IPC_BLK(act);
    channel_send_add_locked(chp, act);
    kspinlock_unlock(&chp->lock);
    if (tracked)
        thread_send_publish(act, NULL);
    inject_remote_reach(REMOTE_MSG_QUEUED);
    cpu_smp_mb();
    ITF_CLR(act, RTMUX_ITF_WAIT_PENDING);

    /* Lend the pending send to the serving threads until they next receive or
     * reply.
     */
    if ((chp->flags & RTMUX_FLG_CHF_FIXED_PRIORITY) == 0)
        channel_lend_pending(chp, prio, true);

    msg_channel_match(chp);
    channel_match_unpin(chp);

    return ENOERROR;
}

/* Build a notification in act's message buffer and send it via remote_ipc_msg.
 */
int rdecl remote_ipc_notify(thread_t *act,
                            connect_t *cop,
                            unsigned coid,
                            unsigned prio,
                            int code,
                            int value)
{
    struct _notification *p;

    prio = 0xff & prio;
    if (prio == 0 || prio > NUM_PRI - 1) {
        return EINVAL;
    }
    act->args.msbuff.coid = coid;
    act->args.msbuff.msglen = sizeof(int) + sizeof(struct _notification);
    act->args.msbuff.dstmsglen = __KSYS_MSG_SEND_NOTIFICATION;
    *(unsigned *) (&act->args.msbuff.buff[0]) = prio;
    p = (struct _notification *) &act->args.msbuff.buff[sizeof(int)];
    p->type = _NOTIFICATION_TYPE;
    p->subtype = _NOTIFICATION_SUBTYPE;
    p->code = (int8_t) code;
    p->value.sival_int = value;
    p->scoid = cop->scoid;

    return remote_ipc_msg(act, cop, prio);
}
