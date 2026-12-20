/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <unistd.h>
#include <sys/iomsg.h>
#include <core/globals.h>
#include "reply-client.h"

/* Message passing, tuned for the common I/O service case: process to process,
 * short (up to _SHORT_MSG_LEN, possibly multi-iov) messages buffered through
 * the thread, rarely send-blocked. Long messages copy the sender's iovs before
 * blocking and map-and-copy in one pass.
 */


#ifndef NO_INLINE_BLOCKANDREADY
#if CONFIG_PROCESSORS_MAX <= 1
#define INLINE_BLOCKANDREADY
#endif
#endif

#define RCVINFO_ENDIAN_FLAG (0)

static void fastmsg_fill_rcvinfo(const thread_t *rcv,
                                 thread_t *thp,
                                 connect_t *cop,
                                 struct _msg_info *rep)
{
    /* A channel destroy on another hart clears cop->channel as soon as the
     * sender has left its queues, which can be before the receiver that took
     * the message has filled this in: read the field once. The rcvid lookup
     * window (open in every caller) keeps a channel that was read allocated.
     */
    channel_t *chp = __atomic_load_n(&cop->channel, __ATOMIC_ACQUIRE);
    channel_t *rchp = __atomic_load_n(&remote_ipc.chp, __ATOMIC_ACQUIRE);

    /* A virtual thread's info, and any info the remote IPC service receives on
     * its own channel (get_rcvinfo_for gives the service what it gives it), by
     * the receiver: a local client of the service is in another process.
     */
    if ((cop->flags & COF_NETCON && TYPE_MASK(thp->type) == TYPE_VTHREAD) ||
        (chp && chp == rchp && rcv->process == rchp->process &&
         (cop->flags & COF_NETCON) == 0)) {
        get_rcvinfo_for(rcv, thp, -1, cop, rep);
    } else {
        /* Read once: a client's last drop clears it at any moment. */
        process_t *client = __atomic_load_n(&cop->process, __ATOMIC_ACQUIRE);

        rep->nd = RTMUX_LOCAL_NODE;
        rep->srcnd = cop->un.lcl.nd;
        rep->pid = client ? client->pid : thp->process->pid;
        rep->tid = (int32_t) (thp->tid + 1);
        rep->chid = chp ? chp->chid : -1;
        rep->scoid = cop->scoid | RTMUX_SIDE_CHANNEL;
        rep->coid = (int32_t) thp->args.ms.coid;
        rep->msglen = thp->args.ms.msglen;
        rep->srcmsglen = (thp->flags & RTMUX_FLG_THR_BUFF_MSG)
                             ? thp->args.ms.msglen
                             : thp->args.ms.srcmsglen;
        rep->dstmsglen = thp->args.ms.dstmsglen;
        if (rtmux_cap_get_or_alloc_context(
                &thp->process->endpoint_caps, cop, (uint64_t) thp->args.ms.coid,
                cop->rights, &rep->endpoint_cap) != EOK)
            rep->endpoint_cap = 0;
        rep->endpoint_rights = cop->rights;
        rep->priority = thp->priority;
        rep->flags = RCVINFO_ENDIAN_FLAG;
    }
}

static int fastmsg_copy_rcvinfo(thread_t *dst_thp,
                                struct _msg_info *dst,
                                const struct _msg_info *src)
{
    return xfer_cpy_diov(dst_thp, (iov_t *) (void *) dst,
                         (uint8_t *) (void *) src, -(int) sizeof(*src),
                         sizeof(*src));
}

typedef struct fastmsg_native_cap_tx {
    struct _io_native_hdr *hdr;
    rtmux_cap_t original[RTMUX_CAP_TRANSFER_MAX];
    rtmux_cap_t installed[RTMUX_CAP_TRANSFER_MAX];
    uint16_t nxfers;
} fastmsg_native_cap_tx_t;

/* A reply is raw payload unless the client opted in (RTMUX_ITF_NATIVE_REPLY,
 * checked by ksys_msg_replyv) and its server built a native header: a read
 * reply is file data, and any 8 bytes of data can spell type == _IO_MSG and
 * protocol == _IOMSG_RTMUX_NATIVE (two RISC-V instruction words do). A request
 * always opens with an I/O header, so a native request with a wrong version is
 * a protocol error (EINVAL); the same bytes at the head of an opted-in reply
 * are data and pass through unparsed.
 */
static bool fastmsg_native_hdr_is_data(const struct _io_native_hdr *hdr,
                                       bool reply)
{
    return reply && hdr->version != _IO_NATIVE_VERSION;
}

static int fastmsg_native_cap_install_buffer(thread_t *sender,
                                             thread_t *receiver,
                                             uint8_t *msg,
                                             size_t msglen,
                                             bool reply,
                                             fastmsg_native_cap_tx_t *tx)
{
    struct _io_native_hdr *hdr;
    rtmux_cap_transfer_t xfers[RTMUX_CAP_TRANSFER_MAX];
    rtmux_cap_t out[RTMUX_CAP_TRANSFER_MAX];
    const void *objects[RTMUX_CAP_TRANSFER_MAX];
    uint64_t contexts[RTMUX_CAP_TRANSFER_MAX];
    bool cross = receiver->process != sender->process;
    bool all_optional = true;
    uint16_t i;
    int ret;

    tx->hdr = NULL;
    tx->nxfers = 0;
    if (msglen < sizeof(*hdr))
        return EOK;

    hdr = (struct _io_native_hdr *) (void *) msg;
    if (hdr->msg.type != _IO_MSG || hdr->msg.protocol != _IOMSG_RTMUX_NATIVE)
        return EOK;
    if (fastmsg_native_hdr_is_data(hdr, reply))
        return EOK;
    if (hdr->version != _IO_NATIVE_VERSION)
        return EINVAL;
    if (hdr->nxfers == 0)
        return EOK;
    if (hdr->nxfers > _IO_NATIVE_CAP_TRANSFER_MAX ||
        hdr->nxfers > RTMUX_CAP_TRANSFER_MAX)
        return E2BIG;

    for (i = 0; i < hdr->nxfers; i++) {
        tx->original[i] = hdr->xfers[i].id;
        xfers[i].cap = tx->original[i];
        xfers[i].rights = hdr->xfers[i].rights;

        /* rtmux_cap_transfer_to requires zero flags: strip OPTIONAL. */
        xfers[i].flags =
            hdr->xfers[i].flags & ~(uint32_t) _IO_NATIVE_CAP_XFER_OPTIONAL;
        if ((hdr->xfers[i].flags & _IO_NATIVE_CAP_XFER_OPTIONAL) == 0)
            all_optional = false;
    }
    ret = rtmux_cap_transfer_to_ctx(&sender->process->endpoint_caps,
                                    &receiver->process->endpoint_caps, xfers,
                                    out, hdr->nxfers, objects, contexts);
    if (ret != EOK) {
        /* An all-optional transfer that does not fit is dropped (nxfers
         * cleared) instead of failing the message.
         */
        if (ret == ENOSPC && all_optional) {
            hdr->nxfers = 0;
            return EOK;
        }
        return ret;
    }

    /* A gating cap that reached another process makes it a holder of the
     * channel, so the channel's destroy revokes it there.
     */
    if (cross) {
        for (i = 0; i < hdr->nxfers; i++) {
            if (rtmux_cap_context_is_channel_gate(contexts[i]))
                global_channel_gate_transferred(receiver->process, objects[i],
                                                contexts[i]);
        }
    }
    for (i = 0; i < hdr->nxfers; i++)
        hdr->xfers[i].id = out[i];
    tx->hdr = hdr;
    tx->nxfers = hdr->nxfers;
    for (i = 0; i < tx->nxfers; i++)
        tx->installed[i] = out[i];
    return EOK;
}

static void fastmsg_native_cap_rollback(thread_t *receiver,
                                        fastmsg_native_cap_tx_t *tx)
{
    uint16_t i;

    if (tx->nxfers == 0)
        return;

    for (i = 0; i < tx->nxfers; i++) {
        if (tx->hdr)
            tx->hdr->xfers[i].id = tx->original[i];
        (void) rtmux_cap_abort(&receiver->process->endpoint_caps,
                               tx->installed[i]);
    }
    tx->hdr = NULL;
    tx->nxfers = 0;
}

/* How many entries of a vector the header peek, and the write of the header
 * back, may step over. A message whose first sizeof(struct _io_native_hdr)
 * bytes are spread wider than this, or lie behind that many empty entries, is
 * refused: the walk is made in one kernel entry, with the peer claimed.
 */
#define NATIVE_HDR_ENTRIES_MAX 64

/* fastmsg_write_own_head() leaves the count to xfer_cpy_diov_step(). */
_Static_assert(XFER_STEP_ENTRIES == NATIVE_HDR_ENTRIES_MAX,
               "one step of a vector is the header's entry bound");

/* Read up to want bytes from the head of the active sender's own message. E2BIG
 * when they are not within the first NATIVE_HDR_ENTRIES_MAX entries.
 */
static int fastmsg_copy_source_prefix(thread_t *sender,
                                      void *dst,
                                      size_t want,
                                      uint32_t *copied)
{
    uintptr_t bound = sender->process->boundary_addr;
    const iov_t *iov;
    char *out = dst;
    int parts = sender->args.ms.sparts;

    *copied = 0;
    if (parts == 0 || want == 0)
        return EOK;
    if (parts < 0) {
        size_t n = min_size(want, PARTS_TO_LEN(parts));

        if (xfer_memcpy(out, sender->args.ms.smsg, n))
            return XFER_SRC_FAULT;
        *copied = (uint32_t) n;
        return EOK;
    }

    iov = sender->args.ms.smsg;
    for (int i = 0; i < parts && *copied < want; i++) {
        iov_t v;
        uintptr_t base, last;
        size_t n;

        if (i == NATIVE_HDR_ENTRIES_MAX)
            return E2BIG;
        if (xfer_memcpy(&v, iov + i, sizeof(v)))
            return XFER_SRC_FAULT;
        n = min_size(want - *copied, GETIOVLEN(&v));
        if (!n)
            continue;
        base = (uintptr_t) GETIOVBASE(&v);
        last = base + n - 1;
        if (last < base || !WITHIN_BOUNDARY(base, last, bound) ||
            xfer_memcpy(out + *copied, (void *) base, n))
            return XFER_SRC_FAULT;
        *copied += (uint32_t) n;
    }
    return EOK;
}

/* Move a few bytes between the head of a message and buf through xfermsg_peek,
 * with one side's vector swapped for buf (the receiver's to read, the sender's
 * to write). The restart links and byte count are the finished copy's result,
 * so they are saved around the borrowed transfer. XFER_YIELD when the user
 * vector is too sparse (NATIVE_HDR_ENTRIES_MAX).
 */
static int fastmsg_head_xfer(thread_t *sender,
                             thread_t *receiver,
                             void *buf,
                             size_t len,
                             bool to_receiver,
                             uint32_t *moved)
{
    thread_t *rrestart = receiver->restart, *srestart = sender->restart;
    thread_t *sdthp = sender->args.ms.dthp;
    uint32_t msglen = sender->args.ms.msglen;
    iov_t *smsg = sender->args.ms.smsg, *rmsg = receiver->args.ms.rmsg;
    int32_t sparts = sender->args.ms.sparts, rparts = receiver->args.ms.rparts;
    int ret;

    inject_xfer_peek(get_active_thread(get_cpunum()));
    receiver->restart = sender->restart = NULL;
    sender->args.ms.dthp = NULL;
    sender->args.ms.msglen = 0;
    if (to_receiver) {
        sender->args.ms.smsg = buf;
        sender->args.ms.sparts = -(int32_t) len;
    } else {
        receiver->args.ms.rmsg = buf;
        receiver->args.ms.rparts = -(int32_t) len;
    }
    ret = xfermsg_peek(receiver, sender, NATIVE_HDR_ENTRIES_MAX);
    *moved = sender->args.ms.msglen;
    sender->args.ms.smsg = smsg;
    sender->args.ms.sparts = sparts;
    receiver->args.ms.rmsg = rmsg;
    receiver->args.ms.rparts = rparts;
    receiver->restart = rrestart;
    sender->restart = srestart;
    sender->args.ms.dthp = sdthp;
    sender->args.ms.msglen = msglen;
    return ret;
}

/* Make the active thread's own address space the current one. A transfer may
 * leave another one current, and the active thread's memory is read and written
 * directly after it.
 */
static void fastmsg_own_as(thread_t *active)
{
    process_t *own = active->as_prp ? active->as_prp : active->process;
    unsigned cpu = get_cpunum();

    if (pcpu_array[cpu].pc_as_prp != own)
        vm_ops->as(own, &pcpu_array[cpu].pc_as_prp);
}

/* Write len bytes over the head of the active receiver's own buffers (its
 * address space current). XFER_YIELD past NATIVE_HDR_ENTRIES_MAX entries.
 */
static int fastmsg_write_own_head(thread_t *receiver,
                                  const void *buf,
                                  size_t len)
{
    iov_t *rmsg = receiver->args.ms.rmsg;
    int parts = receiver->args.ms.rparts;
    unsigned idx = 0;
    size_t placed = 0;
    int ret;

    if (parts <= 0) /* one buffer, or none: nothing to walk */
        return xfer_cpy_diov(receiver, rmsg, (uint8_t *) (uintptr_t) buf, parts,
                             len);
    ret = xfer_cpy_diov_step(receiver, rmsg, parts, buf, len, &idx, &placed);
    if (!ret && placed != len)
        ret = XFER_DST_FAULT; /* its vector changed under the copy */
    return ret;
}

/* What fastmsg_native_cap_finish_long() found wrong: a side's fault, or err for
 * a message refused with nothing at fault. With XFER_DST_FAULT, rcv_err is the
 * receiver's errno: EFAULT for unwritable memory, EINVAL for a head behind too
 * many entries (no bad address, so the same error a sender gets).
 */
struct native_cap_status {
    int fault;
    int err;
    int rcv_err;
};

/* The last step of a long message's delivery, once its bytes are in the
 * receiver's buffers and nothing can restart the call: install the capabilities
 * a native header at its head names.
 *
 * The head is re-read from the sender into a kernel snapshot, which is parsed,
 * gets the installed ids, and is written over the receiver's head: the receiver
 * sees the header the kernel examined, whatever a sibling of the sender rewrote
 * meanwhile. It runs after the copy so the copy can restart freely, and after
 * the last abandon point so nothing is installed for an undelivered message. tx
 * records the install for fastmsg_native_cap_rollback().
 *
 * rcv_local: the active thread is the msg copier, with the receiver's address
 * space current; the head is written there directly, since a write-back through
 * the transfer machinery would map the snapshot as the sender's source, which
 * the sender's boundary refuses.
 */
static bool fastmsg_native_cap_finish_long(thread_t *sender,
                                           thread_t *receiver,
                                           bool reply,
                                           fastmsg_native_cap_tx_t *tx,
                                           struct native_cap_status *st,
                                           bool rcv_local)
{
    struct _io_native_hdr hdr;
    thread_t *active = get_active_thread(get_cpunum());
    uint32_t copied = 0, written;
    bool native;
    int ret;

    uint32_t delivered = sender->args.ms.msglen;

    tx->hdr = NULL;
    tx->nxfers = 0;
    st->fault = st->err = 0;
    st->rcv_err = EFAULT;

    /* Read the first bytes, then the whole header only for a native message. */
    inject_cap_peek_window(active);
    for (size_t want = sizeof(hdr.msg);; want = sizeof(hdr)) {
        if (active == sender) {
            fastmsg_own_as(active);
            ret = fastmsg_copy_source_prefix(sender, &hdr, want, &copied);
        } else {
            if (rcv_local)
                fastmsg_own_as(receiver);
            ret =
                fastmsg_head_xfer(sender, receiver, &hdr, want, false, &copied);
        }
        if (ret == E2BIG || ret == XFER_YIELD) {
            st->err = EINVAL; /* the head is spread too wide to look at */
            return false;
        }
        if (ret) {
            st->fault =
                (ret & XFER_DST_FAULT) ? XFER_DST_FAULT : XFER_SRC_FAULT;
            return false;
        }

        /* A head shorter now than what was delivered cannot be vouched for: the
         * sender's vector was cut since, and the rest never looked at.
         */
        if (copied < min_size(delivered, want)) {
            st->err = EINVAL;
            return false;
        }
        native = copied >= sizeof(hdr.msg) && hdr.msg.type == _IO_MSG &&
                 hdr.msg.protocol == _IOMSG_RTMUX_NATIVE;
        if (!native || want == sizeof(hdr))
            break;
    }
    if (copied == 0)
        return true;

    if (native) {
        if (copied < sizeof(hdr)) {
            /* A short reply is data, as in the buffer path. */
            if (!reply) {
                st->err = EINVAL;
                return false;
            }
        } else if (delivered < sizeof(hdr)) {
            /* Given less than the header: install nothing, name no ids. */
            hdr.nxfers = 0;
        } else {
            ret = fastmsg_native_cap_install_buffer(
                sender, receiver, (uint8_t *) &hdr, sizeof(hdr), reply, tx);
            if (ret != EOK) {
                st->err = ret;
                return false;
            }
            tx->hdr = NULL; /* the snapshot is not rolled back, the table is */
        }
    }

    if (copied > delivered)
        copied = delivered;
    if (active == receiver || rcv_local) {
        fastmsg_own_as(receiver);
        ret = fastmsg_write_own_head(receiver, &hdr, copied);
    } else {
        ret = fastmsg_head_xfer(sender, receiver, &hdr, copied, true, &written);
        if (!ret && written != copied)
            ret = XFER_DST_FAULT; /* its vector changed under the copy */
    }
    if (ret) {
        fastmsg_native_cap_rollback(receiver, tx);
        st->fault = XFER_DST_FAULT;
        if (ret == XFER_YIELD)
            st->rcv_err = EINVAL; /* the head is too far into its vector */
        return false;
    }
    return true;
}

/* send_queue mixes threads with queued notifications, which overlay
 * internal_flags with their payload: only a thread entry can be claimed.
 */
static inline int send_entry_claimed(const thread_t *thp)
{
    unsigned t = TYPE_MASK(thp->type);

    return t != TYPE_NOTIFICATION && t != TYPE_VNOTIFICATION &&
           (thp->internal_flags & RTMUX_ITF_MSG_DELIVERY);
}

/* Under chp->lock. A notification-only receiver skips ordinary messages. */
static thread_t *receive_candidate(channel_t *chp, int notification_only)
{
    thread_t *thp = pril_first(&chp->send_queue);

    while (thp) {
        unsigned type = TYPE_MASK(thp->type);
        if (!send_entry_claimed(thp) &&
            (!notification_only || type == TYPE_NOTIFICATION ||
             type == TYPE_VNOTIFICATION))
            return thp;
        thp = thp->next.thread;
    }
    return NULL;
}


#if CONFIG_PROCESSORS_MAX > 1 && defined(CONFIG_SMP_MSGOPT)
/* internal_flags takes concurrent WAIT_PENDING / MSG_FORCE_RDY updates from
 * other harts, so every update is an atomic RMW (ITF_SET, macros.h): a lost
 * MSG_FORCE_RDY leaves the aborted thread waiting forever.
 */
#define START_SMP_XFER(thp1, thp2)                          \
    {                                                       \
        *(volatile void **) &((thp1)->blocked_on) = (thp2); \
        ITF_SET((thp1), RTMUX_ITF_MSG_DELIVERY);            \
        ITF_SET((thp2), RTMUX_ITF_MSG_DELIVERY);            \
    }

#define END_SMP_XFER(thp1, thp2)                         \
    {                                                    \
        ITF_CLR((thp2), RTMUX_ITF_MSG_DELIVERY);         \
        ITF_CLR((thp1), RTMUX_ITF_MSG_DELIVERY);         \
        *(volatile void **) &((thp1)->blocked_on) = (0); \
    }

/* Drop only the active thread's side of the transfer. The peer keeps its
 * MSG_DELIVERY claim until the caller's final unlink, so a concurrent channel
 * destroy cannot unlink and ready the peer while the caller's tail still runs.
 */
#define END_SMP_XFER_SELF(thp1)                          \
    {                                                    \
        ITF_CLR((thp1), RTMUX_ITF_MSG_DELIVERY);         \
        *(volatile void **) &((thp1)->blocked_on) = (0); \
    }

#else
#define START_SMP_XFER(act, thp)
#define END_SMP_XFER(act, thp)
#define END_SMP_XFER_SELF(act)
#endif

/* One bounded copy step per kernel entry (XFER_RESTART when it is over). The
 * native cap header is handled afterwards, so the copy can always restart.
 */
static inline int fastmsg_xfer(thread_t *dthp, thread_t *sthp)
{
    return xfermsg_bounded(dthp, sthp, 0, 0);
}

/* End the wait of thp, claimed by the caller, with err; the caller holds no
 * other claim.
 *
 * The wake may drop a send's last connection link, whose detach waits a grace
 * period in place with this hart quiescent: the read section keeping the
 * caller's channel allocated does not hold across this call, so the caller has
 * the channel pinned (channel_match_pin_locked) or does not use it after.
 * Holding no other claim avoids a cycle with a destroy drain waiting on it.
 */
static void fastmsg_end_claimed(thread_t *thp, unsigned err)
{
    (void) force_ready_claimed(thp, err);
}

/* A receive that ended its claimed sender's wait looks again by restarting: the
 * wake may have waited out the grace period keeping chp allocated.
 */
static int fastmsg_receive_again(thread_t *act)
{
    KCALL_RESTART(act);
    act->restart = NULL;
    return ENOERROR;
}

/* Matching a queued send with a parked receiver, without either of them.
 *
 * A send that finds every receiver claimed queues, and a receive that finds
 * every send claimed parks; that is right only while the claim stepped around
 * goes on to a delivery. A claim can end without one (timeout, signal, refused
 * cap transfer, fault, yield), leaving an eligible pair blocked for good, and
 * restarting either one's kernel call from another thread cannot be made right.
 *
 * So whichever thread ended the claim or published an endpoint completes the
 * pair while both stay blocked: under chp->lock both are claimed (MSG_DELIVERY)
 * without changing blocked_on, so a timeout, signal or teardown defers to this
 * thread (MSG_FORCE_RDY) and the destroy drain waits for the claims. The
 * receiver is readied only with a final result.
 *
 * On a one-hart kernel (remote_ipc_msg relies on the matcher) force_ready does
 * not defer to claims, and the copy relies on the kernel call not being
 * preempted. A buffered send is copied here; a long one needs a stepped copy
 * that outlasts this entry and is handed as a job to the msg copier (msg_copy_*
 * below). Long sends are matched only where claims hold across kernel entries.
 */
#if CONFIG_PROCESSORS_MAX > 1 && defined(CONFIG_SMP_MSGOPT)
#define MSG_COPY_JOBS
#endif

/* Each receiver class accepts everything a more selective class does. */
enum match_receiver_class { MATCH_NONE, MATCH_NOTES, MATCH_SENDS, MATCH_LONGS };
#ifdef MSG_COPY_JOBS
#define MATCH_WIDEST_CLASS MATCH_LONGS
#else
#define MATCH_WIDEST_CLASS MATCH_SENDS
#endif

/* What an entry of the send queue is to the matcher. */
enum match_kind {
    MATCH_STOP,   /* nothing it can complete now */
    MATCH_BOUNCE, /* an immediate reply timeout: end the send with ETIMEDOUT */
    MATCH_BUFFERED, /* a buffered local send: copy it to the receiver */
    MATCH_LONG,     /* a local send left in its sender: a copier job */
    MATCH_NOTIFY    /* a queued notification: hand it to the receiver */
};

static bool msg_copy_takes_send_locked(const thread_t *snd);
static bool msg_copy_takes_receiver_locked(const thread_t *rcv);
static void msg_copy_prepare_locked(channel_t *chp,
                                    thread_t *rcv,
                                    thread_t *snd,
                                    connect_t *cop);
static void msg_copy_publish(thread_t *rcv);

/* Under chp->lock: what can be done with snd, a thread entry of the send queue.
 */
static enum match_kind match_sender_kind_locked(const thread_t *snd)
{
    /* The acquire orders the reads of the sender's state, blocked_on and saved
     * arguments after its WAIT_PENDING clear, which follows their stores.
     */
    if (__atomic_load_n(&snd->internal_flags, __ATOMIC_ACQUIRE) &
        (RTMUX_ITF_MSG_DELIVERY | RTMUX_ITF_WAIT_PENDING))
        return MATCH_STOP;

    /* A local send, or remote_ipc_msg's buffered STATE_NET_SEND. Virtual
     * threads are skipped: the deferred wake needs a real thread's saved status
     * and reply-wait sequence.
     */
    if (TYPE_MASK(snd->type) != TYPE_THREAD ||
        (snd->state != STATE_SEND && snd->state != STATE_NET_SEND) ||
        !snd->blocked_on)
        return MATCH_STOP;

    /* A network send replies through the remote IPC channel's queue. */
    if (((const connect_t *) snd->blocked_on)->flags & COF_NETCON)
        return MATCH_STOP;
    if (IMTO(snd, STATE_REPLY))
        return MATCH_BOUNCE;
    if (!(snd->flags & RTMUX_FLG_THR_BUFF_MSG))
        return msg_copy_takes_send_locked(snd) ? MATCH_LONG : MATCH_STOP;
    return MATCH_BUFFERED;
}

/* Under chp->lock: choose the pair to complete, if any: for each parked, free
 * receiver in order, the first send entry it accepts that can be completed now.
 * An entry that cannot is passed over, not allowed to hide deliverable ones
 * behind it.
 */
static enum match_kind match_pick_locked(channel_t *chp,
                                         thread_t **rcvp,
                                         thread_t **sndp)
{
    enum match_receiver_class tried = MATCH_NONE;
    thread_t *rcv, *snd;

    if (chp->destroying || !chp->receive_queue || !pril_first(&chp->send_queue))
        return MATCH_STOP;
    for (rcv = chp->receive_queue; rcv; rcv = rcv->next.thread) {
        /* Acquire, as for the sender: a receiver seen with WAIT_PENDING clear
         * is seen with the state, blocked_on and args.ri it stored before.
         */
        unsigned f = __atomic_load_n(&rcv->internal_flags, __ATOMIC_ACQUIRE);
        bool sends, longs;
        enum match_receiver_class cls;

        if (f & (RTMUX_ITF_MSG_DELIVERY | RTMUX_ITF_WAIT_PENDING))
            continue;
        if (rcv->state != STATE_RECEIVE || rcv->blocked_on != chp)
            continue;
        sends = !(f & RTMUX_ITF_RCVNOTIFICATION);
        longs = sends && msg_copy_takes_receiver_locked(rcv);
        cls = longs ? MATCH_LONGS : sends ? MATCH_SENDS : MATCH_NOTES;
        if (cls <= tried)
            continue;

        tried = cls;
        for (snd = pril_first(&chp->send_queue); snd; snd = snd->next.thread) {
            unsigned type = TYPE_MASK(snd->type);
            enum match_kind kind;

            /* Type first: see send_entry_claimed. */
            if (type == TYPE_NOTIFICATION || type == TYPE_VNOTIFICATION) {
                kind = MATCH_NOTIFY;
            } else if (!sends) {
                continue;
            } else {
                kind = match_sender_kind_locked(snd);
            }

            if (kind == MATCH_LONG && !longs)
                continue;
            if (kind != MATCH_STOP) {
                *rcvp = rcv;
                *sndp = snd;
                return kind;
            }
        }
        if (tried == MATCH_WIDEST_CLASS)
            break;
    }
    return MATCH_STOP;
}

/* Hand the queued notification pup to rcv, picked with it in the caller's
 * chp->lock window, and ready rcv. rcv copies the bytes itself at its special
 * return (RTMUX_FLG_THR_NOTIFICATION); a fault there is the receive's EFAULT.
 * No claim is needed: rcv leaves the queue (RECEIVER_TAKEN) in the window that
 * chose it, so a force_ready either took it before or leaves it to us. Entered
 * with chp->lock held, which it drops.
 */
static void notification_lend(thread_t *thp, channel_t *chp, unsigned prio);

static void match_deliver_notification_locked(channel_t *chp,
                                              thread_t *rcv,
                                              notification_t *pup)
{
    unsigned prio = pup->priority;
    int code = pup->code;
    uintptr_t value = pup->value;
    intptr_t id = (intptr_t) pup->id;
    uint64_t gen = pup->gen;

    if (pup->terminal_signal)
        prio |= _NOTIFICATION_PRIO_SIGNAL;
    notification_stage(
        rcv, code, value, id,
        TYPE_MASK(pup->type) == TYPE_VNOTIFICATION ? &pup->origin : NULL);
    notification_remove(chp, pup); /* may free pup */
    thread_set_pend_loan(rcv, channel_pending_loan_locked(chp));

    LINKPRIL_REM(rcv);
    RECEIVER_TAKEN(rcv);
    ITF_CLR(rcv, RTMUX_ITF_RCVNOTIFICATION);
    rcv->restart = NULL;
    SETKSTATUS(rcv, 0);
    msg_notification_received(rcv, code, (int) value, gen);
    kspinlock_unlock(&chp->lock);

    notification_lend(rcv, chp, prio);
    thread_prio_settle(rcv);
    ready(rcv);
}

/* Give up the claim on thp, which stays queued. A wake deferred to the claim
 * ends its wait instead, in the window that unlinks it, so no rematch serves it
 * first. chp->lock held on entry and exit; chp pinned; no other claim held.
 */
static void match_release_locked(channel_t *chp, thread_t *thp)
{
    if (thp->internal_flags & RTMUX_ITF_MSG_FORCE_RDY) {
        kspinlock_unlock(&chp->lock);
        fastmsg_end_claimed(thp, 0);
        kspinlock_lock(&chp->lock);
        return;
    }
    ITF_CLR(thp, RTMUX_ITF_MSG_DELIVERY);
}

/* Complete the exchange of claimed snd (on cop) and rcv, once the message and
 * its caps are delivered: rcv readied with the rcvid, snd to the reply queue.
 * Cannot fail; the delivery supersedes a wake deferred to rcv's claim. Entered
 * with chp->lock held, which it drops; chp pinned, no other claim held.
 */
static void match_commit_locked(channel_t *chp,
                                thread_t *rcv,
                                thread_t *snd,
                                connect_t *cop)
{
    bool deferred;
    unsigned deferred_status = 0;
    uint32_t deferred_seq = 0;

    /* match_sender_kind_locked admits only real threads. */
    CRASHCHECK(TYPE_MASK(snd->type) != TYPE_THREAD);

    /* The exchange in one window, as the receive path makes it. */
    channel_send_rem_locked(chp, snd);
    if (snd->state == STATE_SEND) {
        snd->state = STATE_REPLY;
        snap_time(&snd->timestamp_last_block, 0);
        _TRACE_TH_EMIT_STATE(snd, REPLY);
        SETKSTATUS(rcv, (snd->tid << 16) | cop->scoid);
        msg_request_received(rcv, snd, cop);
    } else {
        /* remote_ipc's send: a NET_REPLY client and a negative rcvid. */
        snd->state = STATE_NET_REPLY;
        _TRACE_TH_EMIT_STATE(snd, NET_REPLY);
        SETKSTATUS(rcv, -((snd->tid << 16) | cop->scoid));
    }
    LINKPRIL_BEG(chp->reply_queue, snd, thread_t);
    LINKPRIL_REM(rcv);
    RECEIVER_TAKEN(rcv);
    thread_set_pend_loan(rcv, channel_pending_loan_locked(chp));
    rcv->restart = NULL;
    snd->restart = NULL;
    snd->args.ms.server = rcv;
    rcv->client = snd;

    /* Lend while the sender is still claimed, so a wake ending its reply wait
     * (and the loan, thread_client_departed) comes after it.
     */
    if ((chp->flags & RTMUX_FLG_CHF_FIXED_PRIORITY) == 0) {
        unsigned notify_prio = msg_client_notify_prio(snd);

        thread_lend_msg(rcv, notify_prio ? notify_prio : snd->priority, true);
        rcv->dpp = snd->dpp;
        CRITICAL_INHERIT(rcv, snd);
    } else {
        thread_lend_msg(rcv, 0, false);
    }

    ITF_CLR(rcv, RTMUX_ITF_MSG_DELIVERY | RTMUX_ITF_MSG_FORCE_RDY);

    /* Arm the reply timeout while still claimed, as the receive path does; a
     * wake deferred meanwhile now ends the reply wait.
     */
    if (!(snd->internal_flags & RTMUX_ITF_MSG_FORCE_RDY) &&
        (snd->timeout_flags & RTMUX_TIMEOUT_REPLY)) {
        kspinlock_unlock(&chp->lock);
        timeout_start(snd);
        kspinlock_lock(&chp->lock);
    }
    deferred = (snd->internal_flags & RTMUX_ITF_MSG_FORCE_RDY) != 0;
    if (deferred) {
        ITF_CLR(snd, RTMUX_ITF_MSG_FORCE_RDY);
        deferred_status = (unsigned) KSTATUS(snd);
        deferred_seq = thread_wake_seq(snd);
    }
    ITF_CLR(snd, RTMUX_ITF_MSG_DELIVERY);
    kspinlock_unlock(&chp->lock);
    thread_prio_settle(rcv); /* rcv is on no queue yet */
    ready(rcv);

    /* Last, as it can drop the sender's connection link (see
     * fastmsg_end_claimed): its reply wait ends with the wake.
     */
    if (deferred)
        (void) force_ready_wait(snd, deferred_status, deferred_seq);
}

/* Copy the buffered send of claimed snd to claimed rcv and commit. A refused
 * cap transfer ends the send, a receiver fault ends the receive with EFAULT, a
 * wake deferred to either claim before the copy ends that wait; the other side
 * stays queued for the caller's next pass.
 */
static void match_deliver_buffered(channel_t *chp,
                                   thread_t *rcv,
                                   thread_t *snd,
                                   connect_t *cop)
{
    fastmsg_native_cap_tx_t captx;
    uint8_t msg[sizeof(snd->args.msbuff.buff)];
    uint32_t msglen = snd->args.msbuff.msglen;
    struct pcpu *pc = &pcpu_array[get_cpunum()];
    process_t *saved_as = pc->pc_as_prp;
    process_t *rcv_as = rcv->as_prp ? rcv->as_prp : rcv->process;
    bool abort_rcv, abort_snd;
    struct _msg_info rep;
    bool measured = false;
    int st = 0;

    /* Parse and install into a copy, so a match given up leaves the sender's
     * buffer as sent (an all-optional misfit clears nxfers in place, which no
     * rollback undoes).
     */
    if (msglen > sizeof(msg))
        msglen = sizeof(msg);
    memcpy(msg, snd->args.msbuff.buff, msglen);

    /* Cut a restart link left by a long send that yielded part way into this
     * receiver: its cursor would resume past bytes about to be overwritten.
     */
    rcv->restart = NULL;

    st =
        fastmsg_native_cap_install_buffer(snd, rcv, msg, msglen, false, &captx);
    if (st != EOK) {
        kspinlock_lock(&chp->lock);
        match_release_locked(chp, rcv);
        kspinlock_unlock(&chp->lock);
        fastmsg_end_claimed(snd, (unsigned) st);
        return;
    }

    /* The last point to give up without a trace: a deferred wake wins, and a
     * destroy gets both endpoints back for its drain. Once the receiver's
     * memory holds the message its siblings can pin the installed ids, so no
     * rollback is possible and the exchange commits.
     */
    kspinlock_lock(&chp->lock);
    abort_rcv = (rcv->internal_flags & RTMUX_ITF_MSG_FORCE_RDY) != 0;
    abort_snd = (snd->internal_flags & RTMUX_ITF_MSG_FORCE_RDY) != 0;
    if (abort_rcv || abort_snd || chp->destroying) {
        kspinlock_unlock(&chp->lock);
        fastmsg_native_cap_rollback(rcv, &captx);
        kspinlock_lock(&chp->lock);
        match_release_locked(chp, rcv);
        match_release_locked(chp, snd);
        kspinlock_unlock(&chp->lock);
        return;
    }
    kspinlock_unlock(&chp->lock);

    /* Copy in the receiver's address space; restore the caller's after. */
    if (pc->pc_as_prp != rcv_as)
        vm_ops->as(rcv_as, &pc->pc_as_prp);

    /* Info first: it names no cap, so a fault on it leaves nothing visible. The
     * receive saved its room in args.ms.srcmsglen before parking.
     */
    if (rcv->args.ri.info) {
        fastmsg_fill_rcvinfo(rcv, snd, cop, &rep);
        if (rep.msglen > rcv->args.ms.srcmsglen)
            rep.msglen = rcv->args.ms.srcmsglen;

        /* Any other rep.msglen was set on purpose (get_rcvinfo_for) and is not
         * corrected below.
         */
        measured = rep.msglen == min_size(msglen, rcv->args.ms.srcmsglen);
        st = fastmsg_copy_rcvinfo(rcv, rcv->args.ri.info, &rep);
    }
    if (!st && rcv->args.ri.rparts <= 0) {
        st = xfer_cpy_diov(rcv, rcv->args.ri.rmsg, msg, rcv->args.ri.rparts,
                           msglen);
    } else if (!st) {
        unsigned idx = 0;
        size_t placed = 0;

        /* Stepped, to learn how many bytes the vector took; it was checked when
         * the receive parked (at most XFER_IOV_LIMIT entries).
         */
        do {
            st = xfer_cpy_diov_step(rcv, rcv->args.ri.rmsg, rcv->args.ri.rparts,
                                    msg, msglen, &idx, &placed);
        } while (st == XFER_YIELD);

        /* A sibling may have changed the vector since: correct the info. A
         * fault on this second write is the receiver's own and undoes nothing.
         */
        if (!st && rcv->args.ri.info && measured && rep.msglen != placed) {
            rep.msglen = (uint32_t) placed;
            (void) fastmsg_copy_rcvinfo(rcv, rcv->args.ri.info, &rep);
        }
    }
    if (saved_as && pc->pc_as_prp != saved_as)
        vm_ops->as(saved_as, &pc->pc_as_prp);
    if (st) {
        fastmsg_native_cap_rollback(rcv, &captx);
        (void) force_ready_claimed(rcv, EFAULT);
        kspinlock_lock(&chp->lock);
        match_release_locked(chp, snd);
        kspinlock_unlock(&chp->lock);
        return;
    }

    /* The translated ids, for the server's later reads of the buffer. */
    kspinlock_lock(&chp->lock);
    memcpy(snd->args.msbuff.buff, msg, msglen);
    match_commit_locked(chp, rcv, snd, cop);
}

/* Match queued sends with parked receivers on chp until no pair is left that
 * can be completed now. Each pass either delivers a send, which takes a
 * receiver off its queue, or ends one of the two waits, so the loop ends; it
 * goes on past a refused or bounced send so that one cannot strand a
 * deliverable send queued behind it. Entered with chp->lock held, which it
 * drops. Claimed threads are kept allocated by a tthread_rcu section.
 */
static void msg_channel_match_locked(channel_t *chp)
{
    /* A pass can wait out a grace period (fastmsg_end_claimed), ending the
     * caller's read-section protection of chp: pin it, unless destroying.
     */
    if (!channel_match_pin_locked(chp)) {
        kspinlock_unlock(&chp->lock);
        return;
    }
    rcu_read_lock(&tthread_rcu);
    for (;;) {
        thread_t *rcv = NULL, *snd = NULL;
        enum match_kind kind = MATCH_STOP;
        connect_t *cop = NULL;

        kind = match_pick_locked(chp, &rcv, &snd);
        if (kind == MATCH_STOP)
            break;
        if (kind == MATCH_NOTIFY) {
            match_deliver_notification_locked(chp, rcv,
                                              (notification_t *) (void *) snd);
            kspinlock_lock(&chp->lock);
            continue;
        }
        cop = snd->blocked_on;
        ITF_SET(snd, RTMUX_ITF_MSG_DELIVERY);
        if (kind != MATCH_BOUNCE)
            ITF_SET(rcv, RTMUX_ITF_MSG_DELIVERY);
        if (kind == MATCH_LONG) {
            /* Both claimed, for as long as the job lives: hand it over. */
            msg_copy_prepare_locked(chp, rcv, snd, cop);
            kspinlock_unlock(&chp->lock);
            msg_copy_publish(rcv);
            kspinlock_lock(&chp->lock);
            continue;
        }
        kspinlock_unlock(&chp->lock);
        if (kind == MATCH_BOUNCE)
            fastmsg_end_claimed(snd, ETIMEDOUT | _FORCE_LOCAL_TIMEOUT);
        else
            match_deliver_buffered(chp, rcv, snd, cop);
        kspinlock_lock(&chp->lock);
    }
    kspinlock_unlock(&chp->lock);
    rcu_read_unlock(&tthread_rcu);
    channel_match_unpin(chp);
}

/* Match on chp after an endpoint was published on one of its queues. */
void msg_channel_match(channel_t *chp)
{
    kspinlock_lock(&chp->lock);
    msg_channel_match_locked(chp);
}

/* Give up a claim on peer, still queued on chp, and match what that left
 * eligible. The caller holds no other claim and does not use chp afterwards.
 */
void msg_claim_abandon(channel_t *chp, thread_t *peer)
{
    kspinlock_lock(&chp->lock);
    if (channel_match_pin_locked(chp)) {
        match_release_locked(chp, peer);
        msg_channel_match_locked(chp);
        channel_match_unpin(chp);
        return;
    }

    /* Destroying: its drain takes peer. A deferred wake is still owed. */
    if (peer->internal_flags & RTMUX_ITF_MSG_FORCE_RDY) {
        kspinlock_unlock(&chp->lock);
        fastmsg_end_claimed(peer, 0);
        return;
    }
    ITF_CLR(peer, RTMUX_ITF_MSG_DELIVERY);
    kspinlock_unlock(&chp->lock);
}

/* The msg copier: long sends matched with parked receivers.
 *
 * A long send needs a stepped copy, which keeps its cursor in the active thread
 * and resumes by restarting that thread's kernel call, so it cannot run in the
 * matching thread's call. The pair is claimed (MSG_DELIVERY on both, blocked_on
 * unchanged, both still queued) and handed to the msg copier, a roottask thread
 * that calls kext_msg_copy in a loop (servers/roottask/sys/ main.c). Each call
 * is one step of the most urgent job with the copier active (its KCALL_RESTART
 * is its own preemption point), or the end of a job, completed as the matcher
 * completes a buffered send. A job's cursor lives in the job between steps, so
 * a more urgent job can be taken at any boundary. A job is RUNNING only inside
 * a copier call; between calls it is QUEUED, where a destroy can take it.
 *
 * Why this thread: the parked receiver running the copy would end its wait
 * before a result exists; the thread that ended the claim may be unrelated and
 * low priority; a kernel-process thread cannot make a kernel call and would run
 * on its own stack, which another hart could resume. A roottask thread enters
 * and leaves through thp->reg on the per-CPU stack and blocks, restarts and
 * migrates like any user thread.
 *
 * Lifetime. A claimed thread cannot leave its wait (force_ready defers with
 * MSG_FORCE_RDY, process exit retries, channel drains wait for claims), so the
 * two claims are the job's references and its record lives in the receiver
 * (thread_t.copy_job). The record is taken off every list under msg_copy_slock
 * before either claim is given up, and the receiver is always given up first:
 * its wake never waits for a grace period, the sender's can
 * (fastmsg_end_claimed), and by then the copier holds no claim a destroy's
 * drain could spin on. The channel is pinned once per job (match_pins), the
 * sender's connection held by its send link until the commit, and both address
 * spaces are each endpoint's own (as_prp == process).
 *
 * Wakes. A wake deferred to either claim wins up to the commit: the job is
 * given up and that wait ends with the deferred status. The deferral moves the
 * job ahead of its bucket's payload work (msg_copy_wake_deferred), so a wake
 * never waits for a copy no more urgent than its own. A destroy stores
 * ->destroying, then gives up a queued job as its drain meets the job's claim
 * (msg_copy_cancel_claimed); a running one gives itself up at the end of its
 * step, and one published after the store gives itself up at once.
 *
 * Priority. A job runs at max(receiver, sender), followed through
 * msg_copy_prio_changed, and the copier (priority 1) is lent the most urgent of
 * its jobs (pend_loan).
 *
 * A one-hart build cannot strand a send this way (no claim outlives its kernel
 * entry), so there the copier is never registered and long sends are passed
 * over.
 */

/* thread_t.copy_job.state */
enum {
    MSG_COPY_QUEUED = 1, /* a receiver whose job waits for the copier */
    MSG_COPY_RUNNING,    /* a receiver whose job a copier call is stepping */
    MSG_COPY_SENDER      /* a job's sender; peer is its receiver */
};

/* The copier's own priority: the lowest above idle. Its jobs lend it theirs. */
#define MSG_COPIER_PRIO 1

/* msg_copy_slock guards the lists below, a published job's state, links and
 * priority, the sender marks, the copier's pend_loan word and its parking. A
 * job record is written by the matcher before publishing (under the channel
 * lock), and its cursor only by the copier call holding it running. A leaf
 * (LOCK_CLASS_MSG_COPY): nothing is taken under it but, with
 * CONFIG_DEBUG_INJECT, the copier hold fixture's debug lock. It is taken with
 * no lock held, under a channel lock (msg_copy_wake_deferred), and possibly
 * under a sync chain lock from prio_apply (msg_copy_prio_changed); a destroy
 * flag read under it needs an acquire load.
 */
static kspinlock_t msg_copy_slock;
#ifdef MSG_COPY_JOBS
static thread_t *msg_copier; /* set once, by its first call */
#endif
static thread_t *msg_copy_head[NUM_PRI];   /* buckets of receivers */
static thread_t **msg_copy_tail[NUM_PRI];  /* the link after the last job */
static thread_t **msg_copy_utail[NUM_PRI]; /* the link after the last urgent */
#ifdef MSG_COPY_JOBS
static uint64_t msg_copy_map[NUM_PRI / 64]; /* the nonempty buckets */
static thread_t *msg_copy_running;          /* the job in a step, if any */
static bool msg_copier_parked;              /* it waits for a job */
static uint32_t msg_copier_park_seq;        /* the wait it parked in */
#endif

_Static_assert(NUM_PRI % 64 == 0, "the bucket map is whole words");

void msg_copy_init(void)
{
    kspinlock_init(&msg_copy_slock, LOCK_CLASS_MSG_COPY, "msg_copy_slock");
    for (unsigned p = 0; p < NUM_PRI; p++)
        msg_copy_tail[p] = msg_copy_utail[p] = &msg_copy_head[p];
}

/* Whether thp runs in its own process's address space, the only one the copier
 * uses. A borrow cannot begin on a blocked thread, but its end clears as_prp,
 * so a job checks again at every step.
 */
#ifdef MSG_COPY_JOBS
static bool msg_copy_own_space(const thread_t *thp)
{
    return __atomic_load_n(&thp->as_prp, __ATOMIC_ACQUIRE) == thp->process;
}
#endif

static bool msg_copy_takes_send_locked(const thread_t *snd)
{
#ifdef MSG_COPY_JOBS
    return snd->state == STATE_SEND &&
           __atomic_load_n(&msg_copier, __ATOMIC_ACQUIRE) &&
           msg_copy_own_space(snd);
#else
    (void) snd;
    return false;
#endif
}

static bool msg_copy_takes_receiver_locked(const thread_t *rcv)
{
#ifdef MSG_COPY_JOBS
    return __atomic_load_n(&msg_copier, __ATOMIC_ACQUIRE) &&
           msg_copy_own_space(rcv);
#else
    (void) rcv;
    return false;
#endif
}

/* Under chp->lock, with rcv and snd just claimed: fill in the job, which pins
 * chp. Cut a restart link a yielded long send left in rcv (see
 * match_deliver_buffered).
 */
static void msg_copy_prepare_locked(channel_t *chp,
                                    thread_t *rcv,
                                    thread_t *snd,
                                    connect_t *cop)
{
    struct msg_copy_job *job = &rcv->copy_job;

    if (!channel_match_pin_locked(chp))
        crash(); /* the pick saw !destroying under this lock */
    rcv->restart = NULL;
    job->peer = snd;
    job->cop = cop;
    job->chp = chp;
    job->cur.armed = false;
    job->urgent = false;
}

#ifdef MSG_COPY_JOBS
/* max(receiver, sender). Each is stored before prio_apply reports a change, so
 * a reader under msg_copy_slock that misses one is followed by its report.
 */
static unsigned msg_copy_job_prio(const thread_t *rcv, const thread_t *snd)
{
    unsigned r = __atomic_load_n(&rcv->priority, __ATOMIC_ACQUIRE);
    unsigned s = __atomic_load_n(&snd->priority, __ATOMIC_ACQUIRE);

    return r > s ? r : s;
}

/* The highest set bit of v, nonzero (the kernel links no libgcc clz). */
static unsigned msg_copy_msb(uint64_t v)
{
    unsigned n = 0;

    for (unsigned shift = 32; shift; shift >>= 1) {
        if (v >> shift) {
            v >>= shift;
            n += shift;
        }
    }
    return n;
}

/* The most urgent nonempty bucket, or -1. */
static int msg_copy_top_locked(void)
{
    for (int w = NUM_PRI / 64 - 1; w >= 0; w--)
        if (msg_copy_map[w])
            return w * 64 + (int) msg_copy_msb(msg_copy_map[w]);
    return -1;
}

/* Queue rcv's job in its bucket, FIFO, an urgent job (one a wake waits on)
 * after the urgent ones and ahead of the rest.
 */
static void msg_copy_queue_locked(thread_t *rcv)
{
    struct msg_copy_job *job = &rcv->copy_job;
    unsigned p = job->prio;
    thread_t **at = job->urgent ? msg_copy_utail[p] : msg_copy_tail[p];

    job->next = *at;
    job->pprev = at;
    if (*at)
        (*at)->copy_job.pprev = &job->next;
    else
        msg_copy_tail[p] = &job->next;
    *at = rcv;
    if (job->urgent)
        msg_copy_utail[p] = &job->next;
    msg_copy_map[p / 64] |= 1ULL << (p % 64);
    job->state = MSG_COPY_QUEUED;
}

static void msg_copy_dequeue_locked(thread_t *rcv)
{
    struct msg_copy_job *job = &rcv->copy_job;
    unsigned p = job->prio;

    if (msg_copy_utail[p] == &job->next)
        msg_copy_utail[p] = job->pprev;
    *job->pprev = job->next;
    if (job->next)
        job->next->copy_job.pprev = job->pprev;
    else
        msg_copy_tail[p] = job->pprev;
    if (!msg_copy_head[p])
        msg_copy_map[p / 64] &= ~(1ULL << (p % 64));
    job->next = NULL;
    job->pprev = NULL;
}

/* A queued job a wake waits on: moved ahead of its bucket's payload work. */
static void msg_copy_urgent_locked(thread_t *rcv)
{
    struct msg_copy_job *job = &rcv->copy_job;

    if (job->urgent)
        return;
    msg_copy_dequeue_locked(rcv);
    job->urgent = true;
    msg_copy_queue_locked(rcv);
}

/* Lend the copier the most urgent of its jobs. Compared with the loan word
 * itself, so a loan another path reset is put back.
 *
 * Returns whether the word changed, for the caller to settle after dropping the
 * lock.
 */
static bool msg_copy_loan_locked(void)
{
    thread_t *copier = __atomic_load_n(&msg_copier, __ATOMIC_ACQUIRE);
    int top = msg_copy_top_locked();
    unsigned loan = top < 0 ? 0 : (unsigned) top;

    if (msg_copy_running && msg_copy_running->copy_job.prio > loan)
        loan = msg_copy_running->copy_job.prio;
    if (!copier || loan == thread_pend_prio(copier))
        return false;
    thread_set_pend_loan(copier, loan);
    return true;
}

/* Take rcv's job off every list and end both endpoints' records. */
static void msg_copy_detach_locked(thread_t *rcv)
{
    struct msg_copy_job *job = &rcv->copy_job;

    if (job->state == MSG_COPY_QUEUED)
        msg_copy_dequeue_locked(rcv);
    if (msg_copy_running == rcv)
        msg_copy_running = NULL;
    job->peer->copy_job.state = 0;
    job->state = 0;
}

/* End the record of rcv's job, which the copier holds in a step. */
static void msg_copy_detach(thread_t *rcv)
{
    bool settle;

    kspinlock_lock(&msg_copy_slock);
    msg_copy_detach_locked(rcv);
    settle = msg_copy_loan_locked();
    kspinlock_unlock(&msg_copy_slock);
    if (settle)
        thread_prio_settle(msg_copier);
}

/* Give up a detached job: both endpoints stay queued (match_release_locked),
 * receiver first; then rematch and drop the job's pin.
 */
static void msg_copy_give_up(thread_t *rcv, thread_t *snd, channel_t *chp)
{
    rcv->restart = NULL;
    snd->restart = NULL;
    kspinlock_lock(&chp->lock);
    match_release_locked(chp, rcv);
    match_release_locked(chp, snd);
    msg_channel_match_locked(chp);
    channel_match_unpin(chp);
}

/* Detached job: the receive fails with err, the send stays queued. */
static void msg_copy_fail_receiver(thread_t *rcv,
                                   thread_t *snd,
                                   channel_t *chp,
                                   unsigned err)
{
    rcv->restart = NULL;
    snd->restart = NULL;
    (void) force_ready_claimed(rcv, err);
    kspinlock_lock(&chp->lock);
    match_release_locked(chp, snd);
    msg_channel_match_locked(chp);
    channel_match_unpin(chp);
}

/* Detached job: the send fails with err, the receiver stays parked. */
static void msg_copy_fail_sender(thread_t *rcv,
                                 thread_t *snd,
                                 channel_t *chp,
                                 unsigned err)
{
    rcv->restart = NULL;
    snd->restart = NULL;
    kspinlock_lock(&chp->lock);
    match_release_locked(chp, rcv);
    kspinlock_unlock(&chp->lock);
    fastmsg_end_claimed(snd, err);
    msg_channel_match(chp);
    channel_match_unpin(chp);
}

/* Whether rcv's job may go on: no destroy, no deferred wake, both threads still
 * in their own address spaces.
 */
static bool msg_copy_may_go(thread_t *rcv, thread_t *snd, channel_t *chp)
{
    bool go;

    kspinlock_lock(&chp->lock);
    go = !chp->destroying &&
         !((rcv->internal_flags | snd->internal_flags) &
           RTMUX_ITF_MSG_FORCE_RDY) &&
         msg_copy_own_space(rcv) && msg_copy_own_space(snd);
    kspinlock_unlock(&chp->lock);
    return go;
}
#endif /* MSG_COPY_JOBS */

/* Hand rcv's prepared job to the copier, waking it if parked. A destroy stores
 * ->destroying before taking msg_copy_slock, so the job is either found by it
 * or sees the flag here and is given up. The priority is read under
 * msg_copy_slock after the sender is marked: a change reported later finds the
 * job (msg_copy_prio_changed).
 */
static void msg_copy_publish(thread_t *rcv)
{
#ifdef MSG_COPY_JOBS
    struct msg_copy_job *job = &rcv->copy_job;
    thread_t *copier = __atomic_load_n(&msg_copier, __ATOMIC_ACQUIRE);
    thread_t *snd = job->peer;
    channel_t *chp = job->chp;
    uint32_t seq;
    bool settle, wake;

    kspinlock_lock(&msg_copy_slock);
    if (__atomic_load_n(&chp->destroying, __ATOMIC_ACQUIRE)) {
        kspinlock_unlock(&msg_copy_slock);
        msg_copy_give_up(rcv, snd, chp);
        return;
    }
    snd->copy_job.peer = rcv;
    snd->copy_job.state = MSG_COPY_SENDER;
    job->prio = (uint8_t) msg_copy_job_prio(rcv, snd);
    msg_copy_queue_locked(rcv);

    /* A wake deferred since the matcher's claim found no job to hurry. */
    if ((__atomic_load_n(&rcv->internal_flags, __ATOMIC_ACQUIRE) |
         __atomic_load_n(&snd->internal_flags, __ATOMIC_ACQUIRE)) &
        RTMUX_ITF_MSG_FORCE_RDY)
        msg_copy_urgent_locked(rcv);
    settle = msg_copy_loan_locked();
    wake = msg_copier_parked;
    seq = msg_copier_park_seq;
    msg_copier_parked = false;
    kspinlock_unlock(&msg_copy_slock);
    if (settle)
        thread_prio_settle(copier);

    /* Wait for the copier to finish parking, then end that wait. Only the
     * thread that took the flag tries; a wake from elsewhere that ended it
     * first wins the claim, and the copier finds the job by itself.
     */
    if (wake) {
        while (__atomic_load_n(&copier->internal_flags, __ATOMIC_ACQUIRE) &
               RTMUX_ITF_WAIT_PENDING)
            __asm__ volatile("" ::: "memory");
        cpu_smp_mb();
        if (thread_wake_claim(copier, seq, THREAD_WAIT_COPIER))
            ready(copier);
    }
#else
    (void) rcv;
    crash(); /* MATCH_LONG is never chosen without a copier */
#endif
}

/* Under msg_copy_slock: the receiver of the job thp is an endpoint of, or NULL.
 */
#ifdef MSG_COPY_JOBS
static thread_t *msg_copy_job_of_locked(thread_t *thp)
{
    thread_t *rcv;

    /* A vthread soul ends before copy_job, and is in no job. */
    if (TYPE_MASK(thp->type) != TYPE_THREAD)
        return NULL;
    rcv = thp->copy_job.state == MSG_COPY_SENDER ? thp->copy_job.peer : thp;

    if (rcv->copy_job.state != MSG_COPY_QUEUED &&
        rcv->copy_job.state != MSG_COPY_RUNNING)
        return NULL;
    return rcv;
}
#endif

/* A destroy of chp (->destroying stored) found thp claimed: if the claim is a
 * queued job's on chp, give the job up now so the drain need not wait for the
 * copier. A running job gives itself up when its step ends (msg_copy_requeue).
 * Returns whether it gave a job up.
 */
bool msg_copy_cancel_claimed(thread_t *thp, channel_t *chp)
{
#ifdef MSG_COPY_JOBS
    thread_t *rcv, *snd = NULL;
    bool settle = false;

    if (!__atomic_load_n(&msg_copier, __ATOMIC_ACQUIRE))
        return false;
    kspinlock_lock(&msg_copy_slock);

    /* thp may have gone on to a job on another channel since. */
    rcv = msg_copy_job_of_locked(thp);
    if (rcv &&
        (rcv->copy_job.state != MSG_COPY_QUEUED || rcv->copy_job.chp != chp))
        rcv = NULL;
    if (rcv) {
        snd = rcv->copy_job.peer;
        msg_copy_detach_locked(rcv);
        inject_copier_cancelled(rcv);
        settle = msg_copy_loan_locked();
    }
    kspinlock_unlock(&msg_copy_slock);
    if (!rcv)
        return false;
    if (settle)
        thread_prio_settle(msg_copier);
    msg_copy_give_up(rcv, snd, chp);
    return true;
#else
    (void) thp;
    (void) chp;
    return false;
#endif
}

/* thp's effective priority changed (prio_apply): a job of it follows, and the
 * copier's loan. The caller may hold a sync chain lock, so the copier is
 * settled later (thread_prio_defer_settle).
 */
void msg_copy_prio_changed(thread_t *thp)
{
#ifdef MSG_COPY_JOBS
    thread_t *copier = __atomic_load_n(&msg_copier, __ATOMIC_ACQUIRE);
    thread_t *rcv;
    bool settle = false;

    if (!copier)
        return;
    kspinlock_lock(&msg_copy_slock);
    rcv = msg_copy_job_of_locked(thp);
    if (rcv) {
        struct msg_copy_job *job = &rcv->copy_job;
        unsigned prio = msg_copy_job_prio(rcv, job->peer);

        if (prio != job->prio && job->state == MSG_COPY_QUEUED) {
            /* It stays urgent, if it was, in its new bucket. */
            msg_copy_dequeue_locked(rcv);
            job->prio = (uint8_t) prio;
            msg_copy_queue_locked(rcv);
        } else {
            job->prio = (uint8_t) prio;
        }
        settle = msg_copy_loan_locked();
    }
    kspinlock_unlock(&msg_copy_slock);
    if (settle)
        thread_prio_defer_settle(copier);
#else
    (void) thp;
#endif
}

/* A wake was deferred to thp's claim (force_ready_msgxfer, under the channel
 * lock): hurry a queued job of it; a running one sees it at msg_copy_requeue.
 * Returns whether thp is in a job (then no claimer is to be kicked).
 */
bool msg_copy_wake_deferred(thread_t *thp)
{
#ifdef MSG_COPY_JOBS
    thread_t *rcv;

    if (!__atomic_load_n(&msg_copier, __ATOMIC_ACQUIRE))
        return false;
    kspinlock_lock(&msg_copy_slock);
    rcv = msg_copy_job_of_locked(thp);
    if (rcv && rcv->copy_job.state == MSG_COPY_QUEUED)
        msg_copy_urgent_locked(rcv);
    kspinlock_unlock(&msg_copy_slock);
    return rcv != NULL;
#else
    (void) thp;
    return false;
#endif
}

/* A SchedSet's resettle: if thp is the copier, recompute its loan from its jobs
 * (it serves no channel).
 *
 * Returns whether it was the copier.
 */
bool msg_copy_resettle_copier(thread_t *thp)
{
#ifdef MSG_COPY_JOBS
    if (thp != __atomic_load_n(&msg_copier, __ATOMIC_ACQUIRE))
        return false;
    kspinlock_lock(&msg_copy_slock);
    (void) msg_copy_loan_locked();
    kspinlock_unlock(&msg_copy_slock);
    return true;
#else
    (void) thp;
    return false;
#endif
}

#ifdef MSG_COPY_JOBS
/* Take the head of the most urgent bucket as the running job, or park act in
 * the same lock window: as a receive parks, act stays WAIT_PENDING until it is
 * blocked, and the publisher that takes the flag waits for that and then ends
 * this wait (thread_wake_claim on the sequence read here).
 */
static thread_t *msg_copy_take(thread_t *act)
{
    thread_t *rcv = NULL;
    bool settle = false;
    int top;

    kspinlock_lock(&msg_copy_slock);
    top = msg_copy_top_locked();
    if (top >= 0)
        rcv = msg_copy_head[top];
    if (rcv) {
        /* The loan stays: the most urgent job moves from queued to running. */
        msg_copy_dequeue_locked(rcv);
        rcv->copy_job.state = MSG_COPY_RUNNING;
        msg_copy_running = rcv;
    } else {
        ITF_SET(act, RTMUX_ITF_WAIT_PENDING);
        msg_copier_parked = true;
        msg_copier_park_seq = thread_wake_seq(act);
        settle = msg_copy_loan_locked();
    }
    kspinlock_unlock(&msg_copy_slock);
    if (settle)
        thread_prio_settle(act);
    if (rcv)
        return rcv;
    SETKSTATUS(act, EOK);
    thread_wake_open(act, THREAD_WAIT_COPIER); /* one waker may now end it */
    unready(act, STATE_INTR);
    cpu_smp_mb();
    ITF_CLR(act, RTMUX_ITF_WAIT_PENDING);
    return NULL;
}

/* A step ended with its cursor saved: requeue at the end of its bucket (urgent
 * if a wake was deferred), or give the job up if a destroy began, since the
 * destroy's cancel may have passed it while running.
 */
static void msg_copy_requeue(thread_t *rcv)
{
    struct msg_copy_job *job = &rcv->copy_job;
    thread_t *snd = job->peer;
    channel_t *chp = job->chp;
    bool drop, settle;

    kspinlock_lock(&msg_copy_slock);
    msg_copy_running = NULL;
    drop = __atomic_load_n(&chp->destroying, __ATOMIC_ACQUIRE);
    if (drop) {
        msg_copy_detach_locked(rcv);
    } else {
        job->prio = (uint8_t) msg_copy_job_prio(rcv, snd);
        msg_copy_queue_locked(rcv);
        inject_copier_hold_begin(snd->process->pid, rcv);
        if ((__atomic_load_n(&rcv->internal_flags, __ATOMIC_ACQUIRE) |
             __atomic_load_n(&snd->internal_flags, __ATOMIC_ACQUIRE)) &
            RTMUX_ITF_MSG_FORCE_RDY)
            msg_copy_urgent_locked(rcv);
    }
    settle = msg_copy_loan_locked();
    kspinlock_unlock(&msg_copy_slock);
    if (settle)
        thread_prio_settle(msg_copier);
    if (drop)
        msg_copy_give_up(rcv, snd, chp);
}

/* The copy of rcv's job is done: write its info, decide, install what the
 * message names, and commit; or end whichever side failed.
 */
static void msg_copy_finish(thread_t *rcv)
{
    struct msg_copy_job *job = &rcv->copy_job;
    thread_t *snd = job->peer;
    channel_t *chp = job->chp;
    connect_t *cop = job->cop;
    fastmsg_native_cap_tx_t captx;
    struct native_cap_status capst;
    struct _msg_info rep;

    /* Info first, as in match_deliver_buffered. */
    fastmsg_own_as(rcv);
    if (rcv->args.ri.info) {
        fastmsg_fill_rcvinfo(rcv, snd, cop, &rep);
        if (fastmsg_copy_rcvinfo(rcv, rcv->args.ri.info, &rep)) {
            msg_copy_detach(rcv);
            msg_copy_fail_receiver(rcv, snd, chp, EFAULT);
            return;
        }
    }

    /* The last point to give up without a trace (see match_deliver_buffered):
     * from here installed ids can become visible, so the exchange commits
     * unless the install itself fails.
     */
    if (!msg_copy_may_go(rcv, snd, chp)) {
        msg_copy_detach(rcv);
        msg_copy_give_up(rcv, snd, chp);
        return;
    }
    if (!fastmsg_native_cap_finish_long(snd, rcv, false, &captx, &capst,
                                        true)) {
        msg_copy_detach(rcv);
        if (capst.fault & XFER_SRC_FAULT)
            msg_copy_fail_sender(rcv, snd, chp, EFAULT);
        else if (capst.fault)
            msg_copy_fail_receiver(rcv, snd, chp, (unsigned) capst.rcv_err);
        else
            msg_copy_fail_sender(rcv, snd, chp, (unsigned) capst.err);
        return;
    }
    msg_copy_detach(rcv);
    kspinlock_lock(&chp->lock);
    match_commit_locked(chp, rcv, snd, cop);
    channel_match_unpin(chp);
}

/* One step of rcv's job, with act, the copier, as the active thread. */
static void msg_copy_step(thread_t *act, thread_t *rcv)
{
    struct msg_copy_job *job = &rcv->copy_job;
    thread_t *snd = job->peer;
    channel_t *chp = job->chp;
    int st;

    inject_copier_step(snd->process->pid);
    if (!msg_copy_may_go(rcv, snd, chp)) {
        msg_copy_detach(rcv);
        msg_copy_give_up(rcv, snd, chp);
        return;
    }

    /* The receiver's space current, as on the receive path. xfermsg_run resumes
     * the job's cursor only for the same threads, vectors, offsets and count,
     * and starts over otherwise.
     */
    fastmsg_own_as(rcv);
    act->xcur = job->cur; /* args.ri and args.ms share rmsg and rparts */
    if (inject_copier_yield(snd->process->pid))
        act->xfer_deadline = 1; /* spent: the first clock read ends the step */
    st = fastmsg_xfer(rcv, snd);
    if (st == XFER_RESTART) {
        job->cur = act->xcur;
        act->xcur.armed = false;
        msg_copy_requeue(rcv);
        return;
    }
    if (st) {
        msg_copy_detach(rcv);
        if (st & XFER_SRC_FAULT)
            msg_copy_fail_sender(rcv, snd, chp, EFAULT);
        else
            msg_copy_fail_receiver(rcv, snd, chp, EFAULT);
        return;
    }
    msg_copy_finish(rcv);
}
#endif /* MSG_COPY_JOBS */

/* __KSYS_PRIV_MSG_COPY. Non-NULL data registers the caller as the copier (once,
 * by roottask). NULL is one step of the most urgent job, or a park, and leaves
 * the status alone: a yielded step has restarted the call.
 */
void kext_msg_copy(void *data)
{
    thread_t *act = get_active_thread(get_cpunum());
#ifdef MSG_COPY_JOBS
    thread_t *expect = NULL, *rcv;

    if (data) {
        if (!__atomic_compare_exchange_n(&msg_copier, &expect, act, false,
                                         __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            kcall_err(act, EBUSY);
            return;
        }

        /* The pin keeps the pointer good for lockless readers. The priority
         * drop applies at kernel exit, so it is not displaced inside this call.
         */
        if (tthread_pin(act) != EOK)
            crash(); /* a fresh roottask thread holds no pins */
        thread_set_base_prio(act, MSG_COPIER_PRIO);
        thread_prio_settle(act);
        SETKSTATUS(act, EOK);
        return;
    }
    if (__atomic_load_n(&msg_copier, __ATOMIC_ACQUIRE) != act) {
        kcall_err(act, EPERM);
        return;
    }

    /* The copier hold fixture keeps the job queued; give the hart away. */
    if (inject_copier_held()) {
        yield();
        return;
    }
    rcv = msg_copy_take(act);
    if (rcv)
        msg_copy_step(act, rcv);
#else
    (void) data;
    kcall_err(act, ENOSYS);
#endif
}

/* A stepped send or receive copy yielded (xfer_yield restarted the call): drop
 * our side and the claim on the queued peer, honoring a deferred wake. The
 * cursor and restart links stay for the restarted call. (A reply's yield uses
 * msg_claim_release.)
 */
static void fastmsg_step_yield(channel_t *chp, thread_t *act, thread_t *thp)
{
    END_SMP_XFER_SELF(act);
    msg_claim_abandon(chp, thp);
}

/* Whether an iov array the kernel reads itself lies inside the boundary and is
 * at most XFER_IOV_LIMIT entries.
 */
static bool fastmsg_iov_array_ok(const iov_t *iov,
                                 int parts,
                                 const process_t *prp)
{
    uintptr_t base = (uintptr_t) iov, last;

    if (parts <= 0)
        return true;
    if (parts > XFER_IOV_LIMIT)
        return false;
    last = base + (size_t) parts * sizeof(iov_t) - 1;
    return base <= last && WITHIN_BOUNDARY(base, last, prp->boundary_addr);
}

/* Most iov entries a message may have to be buffered as a short one. */
#define SHORT_IOV_MAX 16

/* Copy the bytes of an iov array xfer_iov_sum() totalled into a buffer of
 * exactly that size. Each entry is snapshotted and checked against the boundary
 * and the room left, since a sibling may rewrite the array after the total.
 * EFAULT if the array no longer adds up.
 */
static int short_iov_copy(uint8_t *dst,
                          size_t bytes,
                          const iov_t *iov,
                          int parts,
                          uintptr_t bound)
{
    for (int i = 0; i < parts; i++) {
        iov_t v;
        uintptr_t base, last;
        size_t len;

        if (xfer_memcpy(&v, iov + i, sizeof(v)))
            return EFAULT;
        len = GETIOVLEN(&v);
        if (!len)
            continue;
        base = (uintptr_t) GETIOVBASE(&v);
        last = base + len - 1;
        if (len > bytes || last < base || !WITHIN_BOUNDARY(base, last, bound) ||
            xfer_memcpy(dst, (void *) base, len))
            return EFAULT;
        dst += len;
        bytes -= len;
    }
    return bytes ? EFAULT : EOK;
}

#define SWITCH_AS(as_prp, asp, act) vm_ops->as(as_prp, asp)

/* A send a ConnectDetach of its coid may have passed over before it was
 * published. Its lookup leaves SEND_COID_LOOKED in act->send_coid under
 * vec_slock, where the detach hides the slot, so the detach's wakes find the
 * mark, add SEND_COID_DETACHED, and also look for the sender blocked.
 *
 * send_detach_seen takes the mark back after the fence that follows the
 * publication, before WAIT_PENDING is cleared: 0 if no detach marked it, else a
 * name for the wait just published, so an ended wait or a later one is left
 * alone. For the calling thread that is SEND_DETACH_SEEN with its wake count; a
 * virtual thread has none, so its send's identity (un.remote.send_gen, never
 * 0), checked by detach_vthread_end. Either the detach's exchange on the mark
 * comes first and the send ends itself, or the send's does and the wakes find
 * it published. A coid attached again since (to the same connection, say) is
 * not this send's: it ends all the same.
 */
#define SEND_DETACH_SEEN ((uint64_t) 1 << 32)

static inline uint64_t send_detach_seen(const thread_t *sender, thread_t *act)
{
    if (__builtin_expect(
            !(__atomic_exchange_n(&act->send_coid, 0, __ATOMIC_SEQ_CST) &
              SEND_COID_DETACHED),
            1))
        return 0;
    return sender == act ? SEND_DETACH_SEEN | thread_wake_seq(sender)
                         : sender->un.remote.send_gen;
}

/* End the send with EBADF, as the detach's wakes would have: a reply wait on a
 * channel that asks for unblock pulses is left to the server, which is told.
 * cop is only compared; it may be gone. Called last on the send's path: the
 * wake can drop the last link, and that free no longer waits for chp's grace
 * period.
 */
static void __attribute__((noinline, cold)) send_detach_recheck(
    thread_t *sender,
    const thread_t *act,
    process_t *prp,
    const connect_t *cop,
    const struct kcall_args_msg_sendv *kap,
    uint64_t seen)
{
    if (sender == act)
        (void) force_ready_wait(sender, EBADF, (uint32_t) seen);
    else
        (void) detach_vthread_end(prp, cop, kap->coid, (unsigned) kap->rparts,
                                  seen);
}

/* msg_sendv: hand the message to a waiting receiver and reply-block, or
 * send-block on the channel's queue. Runs inside ksys_msg_sendv's lookup
 * window.
 */
static int sendv_body(thread_t *act,
                      struct kcall_args_msg_sendv *kap,
                      connect_t **heldp)
{
    connect_t *cop;
    channel_t *chp;
    int type = (int) KTYPE(act);
    thread_t *thp;
    thread_t *sender;
    process_t *actprp = act->process;
    unsigned th_flags = 0;
    uint32_t remote_srcmsglen = -1U;
    fastmsg_native_cap_tx_t captx;
    int rcv_errno = EFAULT; /* what a receiver failed at rcv_fault is told */
    uint64_t detached;      /* send_detach_seen's answer */

    captx.hdr = NULL;
    captx.nxfers = 0;

    {
        uint64_t cap_context = kap->coid;

        if (!(cop = connect_lookup_in(actprp, kap->coid, &cap_context,
                                      &act->send_coid)) ||
            cop->type != TYPE_CONNECTION) {
            return EBADF;
        }
        kap->coid = cap_context;
    }
    if ((__atomic_load_n(&cop->rights, __ATOMIC_RELAXED) &
         RTMUX_CAP_ENDPOINT_SEND) == 0)
        return EBADF;
    if (!(chp = cop->channel)) {
        return EBADF;
    }

    _TRACE_COMM_EMIT_SMSG(act, cop, (act->tid << 16) | cop->scoid);

    if ((type != __KSYS_MSG_SENDVNC) && PENDCAN(tls_flags_load(act))) {
        SETKIP_FUNC(act, act->process->canstub);
        return ENOERROR;
    }

    if (chp->flags & RTMUX_FLG_CHF_GLOBAL) {
        /* Global channels not supported in RTMux */
        return ENOSYS;
    }

    /* Take the sender's reference before it is published on any queue (which
     * hands it over by clearing *heldp; the wrapper drops it otherwise). A
     * sibling's detach of the last fd either sees it or ran first, and links ==
     * 0 fails the send.
     */
    if (!connect_link_get(cop))
        return EBADF;
    *heldp = cop;

    sender = act;
    msg_request_begin(sender);

    if (cop->flags & COF_NETCON) {
        /* Only the fault-injection net-vthread op creates a virtual thread, so
         * without it this fails with EINVAL; the remote IPC tests exercise the
         * sender != act paths below through it.
         */
        RD_PROBE_INT(act, kap->rmsg, sizeof(struct _vtid_info) / sizeof(int));
        sender = (thread_t *) (void *) remote_ipc_vthread(
            (unsigned) kap->rparts, (struct _vtid_info *) (void *) kap->rmsg);
        if (!sender) {
            return EINVAL;
        }

        /* A connection of an earlier registration carries nothing for the
         * virtual threads of this one (remote_ipc_current).
         */
        kspinlock_lock(&vthread_slock);
        bool current = remote_ipc_current(cop);
        kspinlock_unlock(&vthread_slock);
        if (!current)
            return EREMOTE;
        if (sender->state != STATE_STOPPED)
            crash();
        sender->args.ms.rmsg = kap->rmsg;
        sender->args.ms.rparts = kap->rparts;
        sender->un.remote.coid = (uint32_t) kap->coid;
        sender->un.remote.send_gen = act->req_gen;
        act->args.ms.smsg = kap->smsg;
        act->args.ms.sparts = kap->sparts;
        remote_srcmsglen =
            (uint32_t) ((struct _vtid_info *) (void *) kap->rmsg)->srcmsglen;
    } else {
        sender->args.ms.coid = (uint32_t) kap->coid;
        sender->args.ms.rmsg = kap->rmsg;
        sender->args.ms.rparts = kap->rparts;
    }

    debug_set_blocked_connect(sender, cop, chp);
    atomic_clr(&sender->flags, RTMUX_FLG_THR_BUFF_MSG);
    ITF_CLR(sender, RTMUX_ITF_SPECRET_PENDING);

    /* The loops below read both arrays (for remote IPC rmsg is not one). */
    if (!fastmsg_iov_array_ok(kap->smsg, kap->sparts, act->process) ||
        (!(cop->flags & COF_NETCON) &&
         !fastmsg_iov_array_ok(kap->rmsg, kap->rparts, act->process)))
        return EFAULT;

    if (cop->flags & COF_NETCON) {
        sender->args.ms.dstmsglen =
            (uint32_t) ((struct _vtid_info *) (void *) kap->rmsg)->dstmsglen;
    } else if (kap->rparts >= 0) {
        size_t len = 0;

        int rc =
            xfer_iov_sum(act, kap->rmsg, kap->rparts, XFER_SCAN_ARRAY, &len);

        if (rc)
            return rc == XFER_CALL_RESTART ? ENOERROR : rc;
        sender->args.ms.dstmsglen = (uint32_t) len;
    } else {
        uintptr_t base, last;
        base = (uintptr_t) kap->rmsg;
        last = base + (unsigned) PARTS_TO_LEN(kap->rparts) - 1;
        if ((base > last) ||
            !WITHIN_BOUNDARY(base, last, sender->process->boundary_addr)) {
            return EFAULT;
        }
        sender->args.ms.dstmsglen = (uint32_t) PARTS_TO_LEN(kap->rparts);
    }


    if (kap->sparts < 0) {
        uintptr_t base, last;
        int len;

        base = (uintptr_t) kap->smsg;
        len = (int) PARTS_TO_LEN(kap->sparts);
        last = base + (unsigned) len - 1;
        if ((base > last) ||
            !WITHIN_BOUNDARY(base, last, sender->process->boundary_addr)) {
            return EFAULT;
        }
        sender->args.ms.srcmsglen = (uint32_t) len;

        /* The boundary check does not say the bytes are mapped: copy through
         * xfer, which turns a fault into EFAULT instead of a kernel fault.
         */
        if (len <= sizeof(sender->args.msbuff.buff)) {
            if (xfer_memcpy(sender->args.msbuff.buff, (char *) base,
                            sender->args.msbuff.msglen = (uint32_t) len))
                return EFAULT;
            th_flags = RTMUX_FLG_THR_BUFF_MSG;
        }
    } else if (kap->sparts == 1) {
        uintptr_t base, last, len;
        iov_t v;

        /* The iov entry is user memory too: snapshot it through xfer. */
        if (xfer_memcpy(&v, kap->smsg, sizeof(v)))
            return EFAULT;
        base = (uintptr_t) GETIOVBASE(&v);
        len = GETIOVLEN(&v);
        last = base + len - 1;
        if (((base > last) ||
             !WITHIN_BOUNDARY(base, last, sender->process->boundary_addr)) &&
            (len != 0)) {
            return EFAULT;
        }
        sender->args.ms.srcmsglen = (uint32_t) len;
        if (len <= sizeof(sender->args.msbuff.buff)) {
            if (xfer_memcpy(sender->args.msbuff.buff, (char *) base,
                            sender->args.ms.msglen = (uint32_t) len))
                return EFAULT;
            th_flags = RTMUX_FLG_THR_BUFF_MSG;
        }
    } else {
        size_t len = 0;
        int rc =
            xfer_iov_sum(act, kap->smsg, kap->sparts, XFER_SCAN_SEND, &len);

        if (rc)
            return rc == XFER_CALL_RESTART ? ENOERROR : rc;
        sender->args.ms.srcmsglen = (uint32_t) len;
        if (kap->sparts <= SHORT_IOV_MAX &&
            len <= sizeof(sender->args.msbuff.buff)) {
            if (short_iov_copy(sender->args.msbuff.buff, len, kap->smsg,
                               kap->sparts, act->process->boundary_addr))
                return EFAULT;
            sender->args.ms.msglen = (uint32_t) len;
            th_flags = RTMUX_FLG_THR_BUFF_MSG;
        }
    }

    /* Claim a waiting receiver (MSG_DELIVERY) under chp->lock: other senders
     * skip it, and force_ready defers (force_ready_msgxfer) instead of
     * unlinking it under us. The claim is cleared only after our final
     * LINKPRIL_REM.
     */
    kspinlock_lock(&chp->lock);
    if (chp->destroying || cop->channel != chp) {
        kspinlock_unlock(&chp->lock);
        return ESRCH;
    }
    thp = chp->receive_queue;
#if CONFIG_PROCESSORS_MAX > 1 && defined(CONFIG_SMP_MSGOPT)
    while ((thp) && (thp->internal_flags & RTMUX_ITF_MSG_DELIVERY)) {
        thp = thp->next.thread;
    }
#endif

    /* Decide here, under the lock: a notification-only receiver is not claimed,
     * and its waker clears RCVNOTIFICATION, so the flag must not be re-read
     * after the lock is dropped.
     */
    if (thp && (thp->internal_flags & RTMUX_ITF_RCVNOTIFICATION))
        thp = NULL;
#if CONFIG_PROCESSORS_MAX > 1 && defined(CONFIG_SMP_MSGOPT)
    if (thp)
        ITF_SET(thp, RTMUX_ITF_MSG_DELIVERY);
#endif
    kspinlock_unlock(&chp->lock);
    inject_send_pick_window(act);

    if (thp) {
        unsigned __wp_spins = 0;
        while (thp->internal_flags & RTMUX_ITF_WAIT_PENDING) {
            /* Normally clears in a few spins; mark a wedge for hang dumps. */
            if ((++__wp_spins & 0xFFFFFU) == 0)
                MARK_POTN_INF_LOOP();
            __asm__ volatile("" ::: "memory");
        }
        cpu_smp_mb();
    }
    if (thp) {
        int xferstat;
        if (IMTO(act, STATE_REPLY)) {
            atomic_clr(&sender->flags, RTMUX_FLG_THR_BUFF_MSG);

            msg_claim_abandon(chp, thp);
            send_timeout_completed(act);
            return ETIMEDOUT;
        }
        if (th_flags == 0) {
            struct native_cap_status capst;

            sender->args.ms.smsg = kap->smsg;
            sender->args.ms.sparts = kap->sparts;
            thp->args.ms.rmsg = thp->args.ri.rmsg;
            thp->args.ms.rparts = thp->args.ri.rparts;
            START_SMP_XFER(act, thp);
            xferstat = fastmsg_xfer(thp, act);
            if (xferstat == XFER_RESTART) {
                fastmsg_step_yield(chp, act, thp);
                return ENOERROR;
            }
            sender->args.ms.msglen = act->args.ms.msglen;

            /* thp's claim stays until the LINKPRIL_REM below. */
            END_SMP_XFER_SELF(act);
#if CONFIG_PROCESSORS_MAX > 1 && defined(CONFIG_SMP_MSGOPT)

            if (thp->internal_flags & RTMUX_ITF_MSG_FORCE_RDY) {
                /* Deliver the deferred wake and restart. The claim drops in the
                 * window that unlinks thp, so no other sender gets it first.
                 */
                fastmsg_end_claimed(thp, 0);
                KCALL_RESTART(act);
                act->restart = 0;
                return ENOERROR;
            }
            if (act->flags &
                (RTMUX_FLG_THR_SIG_ACTIVE | RTMUX_FLG_THR_CANCELSELF)) {
                /* A cancellation point: release the claim and restart. */
                msg_claim_abandon(chp, thp);
                KCALL_RESTART(act);
                act->restart = 0;
                return ENOERROR;
            }
#endif

            if (xferstat) {
                if (xferstat & XFER_SRC_FAULT) {
                    goto send_fault;
                }
                goto rcv_fault;
            }

            if (!fastmsg_native_cap_finish_long(sender, thp, false, &captx,
                                                &capst, false)) {
                if (capst.fault & XFER_SRC_FAULT)
                    goto send_fault;
                if (capst.fault) {
                    rcv_errno = capst.rcv_err;
                    goto rcv_fault;
                }

                msg_claim_abandon(chp, thp);
                return capst.err;
            }
        } else {
            xferstat = fastmsg_native_cap_install_buffer(
                sender, thp, sender->args.msbuff.buff,
                sender->args.msbuff.msglen, false, &captx);
            if (xferstat) {
                atomic_clr(&sender->flags, RTMUX_FLG_THR_BUFF_MSG);

                msg_claim_abandon(chp, thp);
                return xferstat;
            }
            if (thp->as_prp &&
                thp->as_prp != pcpu_array[get_cpunum()].pc_as_prp) {
                SWITCH_AS(thp->as_prp, &pcpu_array[get_cpunum()].pc_as_prp,
                          act);
            }
            if ((xferstat = xfer_cpy_diov(
                     thp, thp->args.ri.rmsg, sender->args.msbuff.buff,
                     thp->args.ri.rparts, sender->args.msbuff.msglen))) {
                fastmsg_native_cap_rollback(thp, &captx);
                goto rcv_fault;
            }
            atomic_or(&sender->flags, RTMUX_FLG_THR_BUFF_MSG);

            /* The receiver's space is current: kap itself is a kernel copy, but
             * its user pointers (smsg) no longer reach the sender's memory.
             */
        }


        thp->restart = NULL;

        if (thp->args.ri.info) {
            struct _msg_info rep;

            /* The short path already switched to the receiver's space. */
            if (th_flags == 0) {
                if (thp->as_prp &&
                    thp->as_prp != pcpu_array[get_cpunum()].pc_as_prp) {
                    vm_ops->as(thp->as_prp,
                               &pcpu_array[get_cpunum()].pc_as_prp);
                }
                if (cop->flags & COF_NETCON) {
                    sender->args.ms.srcmsglen = remote_srcmsglen;
                }
            }

            fastmsg_fill_rcvinfo(thp, sender, cop, &rep); /* thp receives */

            if (thp->args.ms.srcmsglen < rep.msglen) {
                rep.msglen = thp->args.ms.srcmsglen;
            }
            if ((xferstat =
                     fastmsg_copy_rcvinfo(thp, thp->args.ri.info, &rep))) {
                goto rcv_fault;
            }
        }

        /* The destroyer drains receive_queue before reply_queue. Publish the
         * sender in the same locked transition that removes the receiver, or
         * the destroyer can observe both queues empty and leave the sender
         * waiting on a detached connection. WAIT_PENDING holds off reply and
         * forced wake until block_and_ready has displaced the sender. The
         * lock's acquire does not order the flag before the state stored under
         * it, which force_ready reads without the lock.
         */
        ITF_SET(sender, RTMUX_ITF_WAIT_PENDING);
        cpu_smp_mb(); /* the flag (a relaxed amoor) before the state */
        kspinlock_lock(&chp->lock);
        LINKPRIL_REM(thp);
        RECEIVER_TAKEN(thp);
        sender->state = STATE_REPLY;
        LINKPRIL_BEG(chp->reply_queue, sender, thread_t);

        /* The delivery supersedes a wake deferred to this claim. The status is
         * stored under the lock force_ready_msgxfer writes its own under, so a
         * deferred wake cannot leave its error where the rcvid belongs.
         */
        SETKSTATUS(thp, (sender->tid << 16) | cop->scoid);
        if (sender == act)
            msg_request_received(thp, sender, cop);
        ITF_CLR(thp, RTMUX_ITF_MSG_DELIVERY | RTMUX_ITF_MSG_FORCE_RDY);

        /* Reset the pending loan under the lock, so a later queued send raises
         * it afterwards instead of being overwritten.
         */
        thread_set_pend_loan(thp, channel_pending_loan_locked(chp));
        kspinlock_unlock(&chp->lock);
        inject_send_handoff_window(thp->process);

        sender->args.ms.server = thp;
        thp->client = sender;

        if ((sender->timeout_flags == 0) && (thp->timeout_flags == 0) &&
            !(cop->flags & COF_NETCON) &&
            !(chp->flags & RTMUX_FLG_CHF_FIXED_PRIORITY) &&
            !IS_SCHED_SS(sender)) {
            /* Message-driven priority. thp is on no queue, so store the
             * effective priority directly; settle below reconciles a racing
             * loan change.
             */
            thread_lend_msg(thp, sender->priority, true);
            thp->priority = (uint8_t) thread_effective_prio(thp);
            thp->dpp = sender->dpp;
            CRITICAL_INHERIT(thp, sender);

            _TRACE_TH_EMIT_STATE(sender, REPLY);
#if defined(INLINE_BLOCKANDREADY)

            /* Inline block_and_ready, for one-hart builds. */
            thp->next.thread = NULL;
            thp->prev.thread = NULL;
            /* thp->restart = NULL; */

            /* Bill the sender and start the receiver's stretch with interrupts
             * off: a nested tick would bill the stretch twice.
             */
            {
                unsigned long sie = interrupt_save();

                sched_account_switch(thp);

                thread_note_wakeup(thp);
                set_active_thread(get_cpunum(), thp);
                interrupt_restore(sie);
            }
            thp->state = STATE_RUNNING;

            /* unready compares runcpu against the current CPU. */
            thp->runcpu = get_cpunum();
            _TRACE_TH_EMIT_STATE(thp, RUNNING);
#else
            block_and_ready(thp);
#endif
            thread_prio_settle(thp);
        } else {
            if ((chp->flags & RTMUX_FLG_CHF_FIXED_PRIORITY) == 0) {
                thread_lend_msg(thp, sender->priority, true);
                thp->dpp = sender->dpp;
                CRITICAL_INHERIT(thp, sender);
            } else {
                thread_lend_msg(thp, 0, false);
            }
            thread_prio_settle(thp); /* thp is on no queue yet */
            _TRACE_TH_EMIT_STATE(sender, REPLY);

            if (cop->flags & COF_NETCON) {
                inject_remote_reach(REMOTE_NETCON_HANDOFF);
                SETKSTATUS(act, 1);
                if ((sender->flags & RTMUX_FLG_THR_BUFF_MSG) == 0) {
                    sender->args.ms.srcmsglen = remote_srcmsglen;
                }

                SETKSTATUS(thp, (sender->args.ms.rparts << 16) | cop->scoid);
                ready(thp);
                inject_netcon_ready_window(act->process);
            } else {
                block_and_ready(thp);
            }

            /* No timeout is armed for thp: readied, it may already be in a send
             * of its own on another hart, and an unclaimed arm could bind a
             * timer to a wait that ended.
             */
            inject_netcon_ready_passed();
        }

        sender->blocked_on = cop;
        IPC_BLK(sender);

        *heldp = NULL; /* the reply-side drop releases it */

        /* Pairs with the WAIT_PENDING spin + fence in ksys_msg_replyv and other
         * wakers: state, blocked_on and reply_queue are visible before the
         * clear.
         */
        cpu_smp_mb();
        detached = send_detach_seen(sender, act);
        ITF_CLR(sender, RTMUX_ITF_WAIT_PENDING);

        /* Fire a reply timeout deferred while WAIT_PENDING was set. */
        timeout_deferred_fire();

        if (detached)
            send_detach_recheck(sender, act, actprp, cop, kap, detached);
        return ENOERROR;
    }

    /* No receiver waiting: send-block on the send queue. */
    if (th_flags == 0) {
        sender->args.ms.smsg = kap->smsg;
        sender->args.ms.sparts = kap->sparts;
    } else {
        atomic_or(&sender->flags, RTMUX_FLG_THR_BUFF_MSG);
    }


    if (IMTO(sender, STATE_SEND)) {
        send_timeout_completed(sender);
        atomic_clr(&sender->flags, RTMUX_FLG_THR_BUFF_MSG);
        return ETIMEDOUT;
    }


    /* WAIT_PENDING before the STATE_SEND / pril_add transition, cleared with a
     * fence after: pairs with force_ready's STATE_SEND spin, which would
     * otherwise LINKPRIL_REM through a stale prev pointer.
     */
    ITF_SET(sender, RTMUX_ITF_WAIT_PENDING);
    cpu_smp_mb(); /* the flag (a relaxed amoor) before the state */

    if (cop->flags & COF_NETCON) {
        if (sender->flags & RTMUX_FLG_THR_BUFF_MSG) {
            SETKSTATUS(act, 1);
        } else {
            /* 0: the send data is still needed; _NOTIFICATION_CODE_NET_ACK
             * follows when the receive completes.
             */
            sender->args.ms.srcmsglen = remote_srcmsglen;
            SETKSTATUS(act, 0);
        }
        sender->state = STATE_SEND;
        snap_time(&sender->timestamp_last_block, 0);
        _TRACE_TH_EMIT_STATE(sender, SEND);
        sender->blocked_on = cop;
        IPC_BLK(sender);
        kspinlock_lock(&chp->lock);
        if (chp->destroying || cop->channel != chp) {
            kspinlock_unlock(&chp->lock);
            ITF_CLR(sender, RTMUX_ITF_WAIT_PENDING);
            atomic_clr(&sender->flags, RTMUX_FLG_THR_BUFF_MSG);
            sender->blocked_on = NULL;
            IPC_BLK(sender);
            sender->state = STATE_STOPPED;
            return ESRCH;
        }
        channel_send_add_locked(chp, sender);
        kspinlock_unlock(&chp->lock);
        inject_remote_reach(REMOTE_NETCON_QUEUED);
    } else {
        /* No sends to a dying process. */
        if (chp->process->flags &
            (RTMUX_FLG_PROC_TERMING | RTMUX_FLG_PROC_ZOMBIE |
             RTMUX_FLG_PROC_COREDUMP)) {
            ITF_CLR(sender, RTMUX_ITF_WAIT_PENDING);
            return ENXIO;
        }

        /* Re-check receive_queue in the same chp->lock window as pril_add: a
         * receiver may have parked since the early peek, and both would block
         * with no waker. unready() comes after pril_add, outside the lock
         * (CHANNEL > SCHED); receivers that pick us spin on WAIT_PENDING until
         * it settles. blocked_on is set after unready, whose block() clears it.
         */
        bool tracked = channel_tracks_loans(chp);
        if (tracked)
            thread_send_publish(sender, chp);
        kspinlock_lock(&chp->lock);
        if (chp->destroying || cop->channel != chp) {
            kspinlock_unlock(&chp->lock);
            if (tracked)
                thread_send_publish(sender, NULL);
            ITF_CLR(sender, RTMUX_ITF_WAIT_PENDING);
            atomic_clr(&sender->flags, RTMUX_FLG_THR_BUFF_MSG);
            return ESRCH;
        }
        {
            thread_t *recv_recheck = chp->receive_queue;
#if CONFIG_PROCESSORS_MAX > 1 && defined(CONFIG_SMP_MSGOPT)
            while (recv_recheck &&
                   (recv_recheck->internal_flags & RTMUX_ITF_MSG_DELIVERY))
                recv_recheck = recv_recheck->next.thread;
#endif
            if (recv_recheck &&
                !(recv_recheck->internal_flags & RTMUX_ITF_RCVNOTIFICATION)) {
                /* A receiver showed up: restart to take the matching path (the
                 * sender is still RUNNING).
                 */
                kspinlock_unlock(&chp->lock);
                if (tracked)
                    thread_send_publish(sender, NULL);
                ITF_CLR(sender, RTMUX_ITF_WAIT_PENDING);
                atomic_clr(&sender->flags, RTMUX_FLG_THR_BUFF_MSG);
                KCALL_RESTART(act);
                return ENOERROR;
            }
            channel_send_add_locked(chp, sender);
        }
        kspinlock_unlock(&chp->lock);
        inject_imto_pending_stall(sender);

        /* Not block(): sender may no longer be this hart's active thread. */
        unready(sender, STATE_SEND);

        sender->blocked_on = cop;
        IPC_BLK(sender);
        if (tracked)
            thread_send_publish(sender, NULL);
    }

    *heldp = NULL; /* the reply-side drop releases it */

    /* Fence, then clear: the sender's state, blocked_on and queue link are
     * visible to a spinning waker before it sees the bit clear.
     */
    cpu_smp_mb();
    detached = send_detach_seen(sender, act);
    ITF_CLR(sender, RTMUX_ITF_WAIT_PENDING);
    inject_send_lend_window(chp->process);

    /* Against inversion, lend the pending send to the channel's last receivers
     * (channel_lend_pending; capped under chp->lock, so a send received
     * meanwhile lends nothing).
     */
    if ((chp->flags & RTMUX_FLG_CHF_FIXED_PRIORITY) == 0)
        channel_lend_pending(chp, sender->priority, true);

    /* Fire a send timeout that expired while arming, then match: a receiver the
     * re-check stepped over as claimed may have been released while this sender
     * was still WAIT_PENDING. The timeout's wake may free the connection after
     * a grace period, so chp is pinned across both.
     */
    kspinlock_lock(&chp->lock);
    if (channel_match_pin_locked(chp)) {
        kspinlock_unlock(&chp->lock);
        timeout_deferred_fire();
        msg_channel_match(chp);
        channel_match_unpin(chp);
    } else {
        kspinlock_unlock(&chp->lock);
        timeout_deferred_fire();
    }

    if (detached)
        send_detach_recheck(sender, act, actprp, cop, kap, detached);
    return ENOERROR;

send_fault:
    atomic_clr(&sender->flags, RTMUX_FLG_THR_BUFF_MSG);

    msg_claim_abandon(chp, thp);
    return EFAULT;

rcv_fault:
    fastmsg_native_cap_rollback(thp, &captx);
    atomic_clr(&sender->flags, RTMUX_FLG_THR_BUFF_MSG);

    /* A wake deferred to the claim wins over the error. */
    (void) force_ready_claimed(thp, (unsigned) rcv_errno);

    KCALL_RESTART(act);

    return ENOERROR;
}


/* msg_sendv: sendv_body() inside a lookup window; the connection reference is
 * released on every path that did not publish the sender.
 */
int kdecl ksys_msg_sendv(thread_t *act, struct kcall_args_msg_sendv *kap)
{
    connect_t *held = NULL;
    int r;

    /* The connobj_rcu section keeps cop/chp from a concurrent channel destroy's
     * free once vec_slock is dropped. Trap exit closes it, unless the free
     * below does first.
     */
    lookup_rcvid_open();
    r = sendv_body(act, kap, &held);

    /* This drop won connect_reap_claim: close the window before the free, whose
     * grace period waits for the other harts.
     */
    if (held && connect_client_drop(held, thread_base_prio(act))) {
        lookup_rcvid_release();
        connect_soul_free(held->process, held);
    }
    return r;
}

void rdecl thread_pend_loan_resettle(thread_t *thp)
{
    int32_t last = thread_last_chid(thp);
    unsigned chid = (unsigned) last;
    vector_t *chvec = &thp->process->chancons;
    kspinlock_t *lookup_lock = &thp->process->vec_slock;
    channel_t *chp;

    if (TYPE_MASK(thp->type) != TYPE_THREAD)
        return;

    /* The msg copier serves no channel: its pending loan is its jobs'. */
    if (msg_copy_resettle_copier(thp))
        return;
    if (last < 0) {
        thread_set_pend_loan_on(thp, last, 0);
        return;
    }
    if (chid & RTMUX_GLOBAL_CHANNEL) {
        chid &= ~RTMUX_GLOBAL_CHANNEL;
        chvec = &global_channel_vector;
        lookup_lock = &global_channel_slock;
    }

    rcu_read_lock(&connobj_rcu);
    kspinlock_lock(lookup_lock);
    chp = vector_lookup(chvec, chid);
    kspinlock_unlock(lookup_lock);
    if (!chp || chp->type != TYPE_CHANNEL || chp->chid != last) {
        thread_set_pend_loan_on(thp, last, 0);
    } else {
        /* Under chp->lock, so a send queued meanwhile raises after it. */
        kspinlock_lock(&chp->lock);
        thread_set_pend_loan_on(thp, last, channel_pending_loan_locked(chp));
        kspinlock_unlock(&chp->lock);
    }
    rcu_read_unlock(&connobj_rcu);
}

/* A received notification lends its priority until the next receive (on a
 * fixed-priority channel only a terminal signal does; others clear the loan).
 * The receiver moves to its process's default partition.
 */
static void notification_lend(thread_t *thp, channel_t *chp, unsigned prio)
{
    bool fixed = (chp->flags & RTMUX_FLG_CHF_FIXED_PRIORITY) != 0;

    thread_lend_msg(
        thp, fixed && !(prio & _NOTIFICATION_PRIO_SIGNAL) ? 0 : (uint8_t) prio,
        false);
    if (!thread_prio_update_dpp(thp, thp->process->default_dpp, 1) &&
        thp->dpp != thp->process->default_dpp)
        adjust_priority(thp, thp->priority, thp->process->default_dpp, 1);
}

/* msg_send_notification: deliver directly to a waiting receiver in the current
 * address space, or queue via notification_deliver.
 */
int kdecl ksys_msg_sendnotification(thread_t *act,
                                    struct kcall_args_msg_sendnotification *kap)
{
    connect_t *cop;
    channel_t *chp;
    unsigned prio;
    unsigned deliver_prio;
    int status;
    thread_t *thp;

    if (kap->priority != -1 &&
        ((uint32_t) kap->priority & ~RTMUX_NOTIFICATION_PRIORITY_ALL))
        return EINVAL;

    /* connobj_rcu section before lookup_connect, as in ksys_msg_sendv. */
    lookup_rcvid_open();

    if (!(cop = lookup_connect(kap->coid)) || cop->type != TYPE_CONNECTION ||
        !(chp = cop->channel)) {
        return EBADF;
    }
    if ((__atomic_load_n(&cop->rights, __ATOMIC_RELAXED) &
         RTMUX_CAP_ENDPOINT_SEND) == 0)
        return EBADF;

    if (chp->flags & RTMUX_FLG_CHF_GLOBAL)
        return ENOSYS;

    /* Negative codes belong to the kernel and the channel's own process. */
    if (notification_code_foreign(chp, act->process, kap->code))
        return EINVAL;

    prio = (kap->priority == -1)
               ? act->priority
               : ((unsigned) kap->priority & RTMUX_NOTIFICATION_PRIORITY_MASK);
    prio = notify_prio_clamp(act, prio);

    if (prio == 0)
        return EINVAL;

    /* Translate the public options to internal bits; REPLACE wins over
     * IF_UNIQUE, since overwriting an equal value already leaves one entry.
     */
    _Static_assert(
        (_NOTIFICATION_PRIO_CONTROL_ALL & RTMUX_NOTIFICATION_PRIORITY_ALL) == 0,
        "internal notification bits overlap the public options");
    deliver_prio = prio;
    if (kap->priority != -1) {
        unsigned opts = (unsigned) kap->priority;

        if (opts & RTMUX_NOTIFICATION_REPLACE)
            deliver_prio |= _NOTIFICATION_PRIO_REPLACE;
        else if (opts & RTMUX_NOTIFICATION_IF_UNIQUE)
            deliver_prio |= _NOTIFICATION_PRIO_UNIQUE;
    }

    if (chp == remote_ipc.chp) {
        _TRACE_COMM_EMIT_SNOTIFICATION(act, cop, cop->scoid, prio);
        status = remote_ipc_notify(act, cop, (unsigned) kap->coid, prio,
                                   kap->code, kap->value);
        return status;
    }

    _TRACE_COMM_EMIT_SNOTIFICATION(act, cop, cop->scoid | RTMUX_SIDE_CHANNEL,
                                   prio);

    /* Short-circuit to a waiting receiver only with nothing else queued (no
     * notification inversion): probe under chp->lock, spin outside it.
     */
    {
        int short_circuit;
        kspinlock_lock(&chp->lock);

        if (chp->destroying || cop->channel != chp) {
            kspinlock_unlock(&chp->lock);
            return ESRCH;
        }
        thp = chp->receive_queue;
#if CONFIG_PROCESSORS_MAX > 1 && defined(CONFIG_SMP_MSGOPT)
        while ((thp) && (thp->internal_flags & RTMUX_ITF_MSG_DELIVERY)) {
            thp = thp->next.thread;
        }
#endif
        short_circuit = (thp) &&
                        (thp->as_prp == pcpu_array[get_cpunum()].pc_as_prp) &&
                        !pril_first(&chp->send_queue);
#if CONFIG_PROCESSORS_MAX > 1 && defined(CONFIG_SMP_MSGOPT)

        /* Claim before dropping the lock, or another sender double-unlinks. */
        if (short_circuit) {
            ITF_SET(thp, RTMUX_ITF_MSG_DELIVERY);
        }
#endif
        kspinlock_unlock(&chp->lock);

        /* Only a claimed receiver is looked at with the lock dropped. */
        if (short_circuit) {
            while (thp->internal_flags & RTMUX_ITF_WAIT_PENDING)
                __asm__ volatile("" ::: "memory");
            cpu_smp_mb();
        }
        if (short_circuit) {
            ITF_CLR(thp, RTMUX_ITF_RCVNOTIFICATION);
            thp->restart = NULL;
            status =
                xfernotification(thp, thp->args.ri.rmsg, thp->args.ri.rparts,
                                 (uint32_t) kap->code, (uintptr_t) kap->value,
                                 (int32_t) (cop->scoid | RTMUX_SIDE_CHANNEL));

            if (status == 0 && thp->args.ri.info) {
                struct _msg_info rep;

                get_rcvinfo_for(thp, act, -1, cop, &rep);
                status = fastmsg_copy_rcvinfo(thp, thp->args.ri.info, &rep);
            }


            if (!status)
                msg_notification_received(thp, 0, 0, 0); /* no rcvid in it */

            notification_receive_done(chp, thp, status);

            notification_lend(thp, chp, prio);

            ready(thp);

            return status ? EFAULT : EOK;

        } else {
            /* Allocate from the non-critical heap (per-CPU override, lock.h).
             */
            {
                unsigned cpu = get_cpunum();
                pcpu_array[cpu].pc_soul_alloc_override =
                    SOUL_OVERRIDE_NONCRITICAL;
                status = notification_deliver(
                    chp, deliver_prio, kap->code, (uintptr_t) kap->value,
                    (intptr_t) (cop->scoid | RTMUX_SIDE_CHANNEL),
                    chp->process != act->process
                        ? NOTIFICATION_DELIVER_FOREIGN_FLAG
                        : 0,
                    NULL);
                pcpu_array[cpu].pc_soul_alloc_override = SOUL_OVERRIDE_NONE;
            }

            if (status) {
                return status;
            }
        }
    } /* close short_circuit scope */

    return EOK;
}

/* msg_receivev / msg_receive_notificationv: take a queued notification or
 * sender, bounce a timed-out sender, or block on the receive queue.
 */
int kdecl ksys_msg_receivev(thread_t *act, struct kcall_args_msg_receivev *kap)
{
    channel_t *chp;
    connect_t *cop;
    thread_t *thp;
    thread_t **owner;
    int tid;
    int notification_only = KTYPE(act) == __KSYS_MSG_RECEIVENOTIFICATIONV;
    unsigned chid;
    vector_t *chvec;

    chid = (unsigned) kap->chid;
    chvec = &act->process->chancons;

    /* connobj_rcu section keeps chp allocated. Safe across a receive block:
     * block() only marks state, the switch is at kernel exit, after the
     * release.
     */
    lookup_rcvid_open();

    /* The vector's slock (PROCVEC class) only across the lookup, against a
     * destroy's vector_rem.
     */
    {
        kspinlock_t *lookup_lock;
        if (chid & RTMUX_GLOBAL_CHANNEL) {
            chid &= ~RTMUX_GLOBAL_CHANNEL;
            chvec = &global_channel_vector;
            lookup_lock = &global_channel_slock;
        } else {
            lookup_lock = &act->process->vec_slock;
        }
        kspinlock_lock(lookup_lock);
        chp = vector_lookup(chvec, chid);
        kspinlock_unlock(lookup_lock);
    }
    if (!chp || chp->type != TYPE_CHANNEL) {
        return ESRCH;
    }

    if (kap->info) {
        WR_VERIFY_PTR(act, kap->info, sizeof(*kap->info));

        /* Touch the start and end of the info buffer. */
        WR_PROBE_INT(act, kap->info, 1);
        WR_PROBE_INT(act, &kap->info->endpoint_cap,
                     sizeof(kap->info->endpoint_cap) / sizeof(int));
    }

    if (chp->flags & RTMUX_FLG_CHF_GLOBAL) {
        /* Global channels not supported in RTMux */
        return ENOSYS;
    }

    if (kap->rparts >= 0) {
        size_t len = 0;

        /* Its total is the receive's room, for msginfo. */
        int rc =
            xfer_iov_sum(act, kap->rmsg, kap->rparts, XFER_SCAN_ARRAY, &len);

        if (rc)
            return rc == XFER_CALL_RESTART ? ENOERROR : rc;
        act->args.ms.srcmsglen = (uint32_t) len;
    } else {
        uintptr_t base, last;
        base = (uintptr_t) kap->rmsg;
        last = base + (unsigned) PARTS_TO_LEN(kap->rparts) - 1;
        if ((base > last) ||
            !WITHIN_BOUNDARY(base, last, act->process->boundary_addr)) {
            return EFAULT;
        }
        act->args.ms.srcmsglen = (uint32_t) PARTS_TO_LEN(kap->rparts);
    }

    /* A loan for the channel served before ends here (settled at kernel exit);
     * a receive refused above leaves the served channel unchanged.
     */
    if (thread_serve_channel(act, kap->chid))
        thread_prio_defer_settle(act);

    /* Probe and claim in one chp->lock window: a notification is snapshotted
     * and removed, a sender claimed (START_SMP_XFER), so the copy runs
     * lock-free. An IMTO sender is left unclaimed and bounced outside the lock
     * (force_ready takes chp->lock), pinned, with its captured wait sequence.
     */
    int notification_chosen = 0;
    int notification_code = 0;
    uintptr_t notification_value = 0;
    intptr_t notification_id = 0;
    uint64_t notification_gen = 0;
    unsigned notification_priority = 0;
    struct _msg_info origin;
    bool copy_origin;
    int imto_bounce = 0;
    uint32_t imto_seq = 0;

restart_recv:
    notification_chosen = 0;
    imto_bounce = 0;
    copy_origin = false;
    kspinlock_lock(&chp->lock);
    thp = receive_candidate(chp, notification_only);
    if (thp) {
        unsigned type = TYPE_MASK(thp->type);
        if (type == TYPE_NOTIFICATION || type == TYPE_VNOTIFICATION) {
            notification_t *pup = (notification_t *) (void *) thp;
            notification_chosen = 1;
            notification_code = pup->code;
            notification_value = pup->value;
            notification_id = (intptr_t) pup->id;
            notification_gen = pup->gen;
            notification_priority = pup->priority;
            if (pup->terminal_signal)
                notification_priority |= _NOTIFICATION_PRIO_SIGNAL;
            if (type == TYPE_VNOTIFICATION && kap->info) {
                origin = pup->origin;
                copy_origin = true;
            }

            /* notification_remove may free pup: the locals above survive. */
            notification_remove(chp, pup);
            /* Under chp->lock, so a send queued meanwhile raises after it. */
            thread_set_pend_loan(act, channel_pending_loan_locked(chp));
        } else if (type == TYPE_THREAD && IMTO(thp, STATE_REPLY)) {
            /* Only real threads (vthread souls have no wake sequence or pin).
             */
            if (tthread_pin(thp) == EOK) {
                imto_seq = thread_wake_seq(thp);
                imto_bounce = 1;
            } else {
                kspinlock_unlock(&chp->lock);
                return EAGAIN;
            }
        } else {
            START_SMP_XFER(act, thp);
        }
    }
    kspinlock_unlock(&chp->lock);

    /* Wait out a claimed sender's WAIT_PENDING before reading its state: it
     * pril_adds before unreadying (sendv_body). The IMTO case waits below.
     */
    if (thp && !notification_chosen && !imto_bounce) {
        while (thp->internal_flags & RTMUX_ITF_WAIT_PENDING)
            __asm__ volatile("" ::: "memory");
        cpu_smp_mb();

        /* A claimed queued sender should be blocked on its connection, but a
         * NULL was seen once: give it up before copying anything and retry.
         */
        if (!__atomic_load_n(&thp->blocked_on, __ATOMIC_ACQUIRE)) {
            inject_note_queued_null(thp);
            fastmsg_step_yield(chp, act, thp);
            KCALL_RESTART(act);
            return ENOERROR;
        }
    }

    if (notification_chosen) {
        int xferstat;

        act->restart = NULL;
        xferstat = xfernotification(
            act, kap->rmsg, kap->rparts, (uint32_t) notification_code,
            notification_value, (int32_t) notification_id);

        if (!xferstat && copy_origin)
            xferstat = fastmsg_copy_rcvinfo(act, kap->info, &origin);

        act->timeout_flags = 0;

        /* Drop the client link before the new loan, so a REPLY propagation from
         * that client sees the new generation (thread_lend_msg).
         */
        (void) thread_disown_client(act);
        if (xferstat)
            kcall_err(act, EFAULT);
        else {
            msg_notification_received(act, notification_code,
                                      (int) notification_value,
                                      notification_gen);
            _TRACE_COMM_IPC_RET(act);
            SETKSTATUS(act, EOK);
        }
        notification_lend(act, chp, notification_priority);
        return ENOERROR;
    }

    if (imto_bounce) {
        while ((thp->internal_flags & RTMUX_ITF_WAIT_PENDING) &&
               thread_wake_seq(thp) == imto_seq) {
            inject_note_imto_pending(thp);
            __asm__ volatile("" ::: "memory");
        }
        cpu_smp_mb();
        inject_imto_bounce_stall(thp);
        (void) force_ready_wait(thp, ETIMEDOUT | _FORCE_LOCAL_TIMEOUT,
                                imto_seq); /* re-probe either way */
        tthread_unpin(thp);

        return fastmsg_receive_again(act);
    }

    if (thp) {
        fastmsg_native_cap_tx_t captx;
        struct native_cap_status capst;
        int capstat = EOK;
        int rcv_errno = EFAULT;
        int xferstat;
        bool deferred;
        unsigned deferred_status = 0, notify_prio;
        uint32_t deferred_seq = 0;
        uint8_t buf[sizeof(thp->args.msbuff.buff)];
        uint32_t buflen = 0;
        bool buffered = false;

        captx.hdr = NULL;
        captx.nxfers = 0;

        /* thp is ours: its claim holds until END_SMP_XFER in the final
         * chp->lock window, after the pril_rem.
         */
        if (thp->flags & RTMUX_FLG_THR_BUFF_MSG) {
            /* Translate a copy, as in match_deliver_buffered; it replaces the
             * buffer when the exchange commits.
             */
            buflen = thp->args.msbuff.msglen;
            if (buflen > sizeof(buf))
                buflen = sizeof(buf);
            memcpy(buf, thp->args.msbuff.buff, buflen);
            buffered = true;
            capstat = fastmsg_native_cap_install_buffer(thp, act, buf, buflen,
                                                        false, &captx);
            if (capstat == EOK)
                xferstat =
                    xfer_cpy_diov(act, kap->rmsg, buf, kap->rparts, buflen);
            else
                xferstat = 0;
        } else {
            act->args.ri.rmsg = kap->rmsg;
            act->args.ri.rparts = kap->rparts;

            xferstat = fastmsg_xfer(act, thp);
            if (xferstat == XFER_RESTART) {
                fastmsg_step_yield(chp, act, thp);
                return ENOERROR;
            }


#if CONFIG_PROCESSORS_MAX > 1 && defined(CONFIG_SMP_MSGOPT)
            if (thp->internal_flags & RTMUX_ITF_MSG_FORCE_RDY) {
                /* A force_ready was deferred during the copy: deliver it. */
                END_SMP_XFER_SELF(act);
                fastmsg_end_claimed(thp, 0);
                KCALL_RESTART(act);
                act->restart = 0;
                return ENOERROR;
            }
            if (act->flags &
                (RTMUX_FLG_THR_SIG_ACTIVE | RTMUX_FLG_THR_CANCELSELF)) {
                END_SMP_XFER_SELF(act);
                msg_claim_abandon(chp, thp);
                KCALL_RESTART(act);
                act->restart = 0;
                return ENOERROR;
            }
#endif

            if (!xferstat && !fastmsg_native_cap_finish_long(
                                 thp, act, false, &captx, &capst, false)) {
                xferstat = capst.fault;
                capstat = capst.err;
                rcv_errno = capst.rcv_err;
            }
        }

        if (capstat != EOK) {
            /* Refused: the claim drops in the window that unlinks thp. */
            END_SMP_XFER_SELF(act);
            fastmsg_end_claimed(thp, (unsigned) capstat);
            return fastmsg_receive_again(act);
        }

        if (xferstat) {
            fastmsg_native_cap_rollback(act, &captx);

            END_SMP_XFER_SELF(act);

            /* A send fault ends the sender's wait; ours fails this receive. */
            if (xferstat & XFER_SRC_FAULT) {
                fastmsg_end_claimed(thp, EFAULT);
                return fastmsg_receive_again(act);
            }
            msg_claim_abandon(chp, thp);

            if (thread_disown_client(act))
                thread_prio_defer_settle(act);

            act->timeout_flags = 0;
            return rcv_errno;
        }
        if (TYPE_MASK(thp->type) == TYPE_VTHREAD) {
            tid = thp->args.ri.rparts;
        } else {
            tid =
                (int) thp->tid; /* tid fits in int, used in rcvid calculation */
        }
        cop = thp->blocked_on;
        if (!cop) {
            inject_note_queued_null(thp);
            fastmsg_native_cap_rollback(act, &captx);
            fastmsg_step_yield(chp, act, thp);
            KCALL_RESTART(act);
            act->restart = NULL;
            return ENOERROR;
        }
        if (thp->args.ms.srcmsglen == ~0U) {
            crash();
            /* NOTREACHED */
            thp->args.ms.srcmsglen = thp->args.ms.msglen;
        }

        if (kap->info) {
            fastmsg_fill_rcvinfo(act, thp, cop, kap->info);
            if (thp->flags & RTMUX_FLG_THR_BUFF_MSG) {
                if (kap->info->msglen > act->args.ms.srcmsglen)
                    kap->info->msglen = act->args.ms.srcmsglen;
            }
        }

        _TRACE_COMM_IPC_RET(act);
        act->timeout_flags = 0;
        act->restart = NULL;

        thp->restart = NULL;

        (void) thread_disown_client(act);
        thp->args.ms.server = act;
        act->client = thp;

        /* send_queue -> reply_queue and END_SMP_XFER in one chp->lock window,
         * unclaiming after the pril_rem so other receivers never see thp free.
         */
        kspinlock_lock(&chp->lock);
        channel_send_rem_locked(chp, thp);
        if (buffered)
            memcpy(thp->args.msbuff.buff, buf, buflen);
        /* Under chp->lock, so a send queued meanwhile raises after it. */
        thread_set_pend_loan(act, channel_pending_loan_locked(chp));
        if (thp->state == STATE_SEND) {
            thp->state = STATE_REPLY;
            snap_time(&thp->timestamp_last_block, 0);
            _TRACE_TH_EMIT_STATE(thp, REPLY);
            SETKSTATUS(act, (tid << 16) | cop->scoid);
            if (TYPE_MASK(thp->type) != TYPE_VTHREAD)
                msg_request_received(act, thp, cop);
        } else {
            thp->state = STATE_NET_REPLY;
            _TRACE_TH_EMIT_STATE(thp, NET_REPLY);
            SETKSTATUS(act, -((tid << 16) | cop->scoid));
        }
        LINKPRIL_BEG(chp->reply_queue, thp, thread_t);

        /* Arm the reply timeout the SEND block did not arm (timeout_start arms
         * only for the blocking state; TIMEOUT_ACTIVE keeps an existing timer).
         * Arm while still claimed: any wake, the timer's own included, is
         * deferred to the claim and taken over below, so no wake can end the
         * wait between the arm's look and the timer's activation. chp->lock is
         * dropped around it, as it ranks above the timer wheel lock.
         */
        if (!(thp->internal_flags & RTMUX_ITF_MSG_FORCE_RDY) &&
            (thp->timeout_flags & RTMUX_TIMEOUT_REPLY)) {
            kspinlock_unlock(&chp->lock);
            timeout_start(thp);
            kspinlock_lock(&chp->lock);
        }

        /* Take over a wake deferred to this claim, in the window that drops it,
         * naming the wait seen here: once unclaimed, a reply can end this wait
         * and the sender start another before the delivery.
         */
        deferred = (thp->internal_flags & RTMUX_ITF_MSG_FORCE_RDY) != 0;
        if (deferred) {
            ITF_CLR(thp, RTMUX_ITF_MSG_FORCE_RDY);
            deferred_status = msg_deferred_status(thp);
            if (TYPE_MASK(thp->type) != TYPE_VTHREAD) /* a soul has no count */
                deferred_seq = thread_wake_seq(thp);
        }
        notify_prio = (chp->flags & RTMUX_FLG_CHF_FIXED_PRIORITY)
                          ? 0
                          : msg_client_notify_prio(thp);
        END_SMP_XFER(act, thp);
        kspinlock_unlock(&chp->lock);

        if ((chp->flags & RTMUX_FLG_CHF_FIXED_PRIORITY) == 0) {
            if (act->priority != thp->priority || act->dpp != thp->dpp)
                CRITICAL_INHERIT(act, thp);
            else
                CRITICAL_CLEAR(act);
            reply_client_priority(act, thp, notify_prio, thp->dpp);
        } else {
            CRITICAL_CLEAR(act);
            reply_client_priority(act, NULL, 0, NULL);
        }

        /* Last: the wake can wait out a grace period (fastmsg_end_claimed). */
        if (deferred && TYPE_MASK(thp->type) != TYPE_VTHREAD)
            (void) force_ready_wait(thp, deferred_status, deferred_seq);
        else if (deferred)
            (void) force_ready(thp, deferred_status);

        return ENOERROR;
    }

    /* Nothing pending: block on chp->receive_queue, the canonical WAIT_PENDING
     * waiter. Set WAIT_PENDING, link under chp->lock, unready (whose block()
     * zeroes blocked_on), restore blocked_on and args.ri, fence, clear. Wakers
     * spin on WAIT_PENDING before unlinking, so never see act half-blocked.
     */
    _TRACE_COMM_IPC_RET(act);

    if (thread_disown_client(act))
        thread_prio_defer_settle(act);

    if (IMTO(act, STATE_RECEIVE)) {
        return ETIMEDOUT;
    }

    if (PENDCAN(tls_flags_load(act))) {
        SETKIP_FUNC(act, act->process->canstub);
        return ENOERROR;
    }

    ITF_SET(act, RTMUX_ITF_WAIT_PENDING);

    /* Notification-only waiters go after the others, so a sender inspects only
     * the head. Re-probe send_queue under the lock against a lost wakeup with a
     * sender queued since the first probe; act is still RUNNING, so retrying
     * from the top is safe.
     */
    kspinlock_lock(&chp->lock);

    /* A destroy sets ->destroying under chp->lock before draining: linking
     * after that would leave act on a channel about to be freed.
     */
    if (chp->destroying) {
        kspinlock_unlock(&chp->lock);
        ITF_CLR(act, (RTMUX_ITF_WAIT_PENDING | RTMUX_ITF_RCVNOTIFICATION));
        return ESRCH;
    }
    {
        thread_t *thp_recheck = receive_candidate(chp, notification_only);
        if (thp_recheck) {
            kspinlock_unlock(&chp->lock);

            ITF_CLR(act, (RTMUX_ITF_WAIT_PENDING | RTMUX_ITF_RCVNOTIFICATION));
            goto restart_recv;
        }
    }
    owner = &chp->receive_queue;
    if (notification_only) {
        ITF_SET(act, RTMUX_ITF_RCVNOTIFICATION);
        for (;;) {
            thp = *owner;
            if (!thp)
                break;
            if (thp->internal_flags & RTMUX_ITF_RCVNOTIFICATION)
                break;
            owner = &thp->next.thread;
        }
    }
    LINKPRIL_BEG(*owner, act, thread_t);
    kspinlock_unlock(&chp->lock);

    unready(act, STATE_RECEIVE);

    /* End partition and critical inheritance after block(), which bills the
     * partition we ran in.
     */
    act->dpp = act->orig_dpp;
    CRITICAL_CLEAR(act);

    act->blocked_on = chp;
    IPC_BLK(act);
    act->args.ri.rmsg = kap->rmsg;
    act->args.ri.rparts = kap->rparts;
    act->args.ri.info = kap->info;

    /* Hardware fence (RVWMO), pairing with the waker's cpu_smp_mb() after its
     * spin: blocked_on, args.ri and state are visible before the clear.
     */
    cpu_smp_mb();
    ITF_CLR(act, RTMUX_ITF_WAIT_PENDING);

    /* Deliver a receive timeout that expired while arming. */
    timeout_deferred_fire();

    /* Match a send the re-check stepped over as claimed and that was released
     * while this receiver was still WAIT_PENDING.
     */
    msg_channel_match(chp);

    /* Drain the clear from this hart's store buffer before returning: the
     * spinners have no fence inside their loop.
     */
    cpu_smp_mb();
    return ENOERROR;
}


/* Under chp->lock, after unlinking a replied client: if act has no client left
 * on the channel it serves, reset its pending loan under the lock.
 */
static void reply_pending_loan_locked(thread_t *act,
                                      channel_t *chp,
                                      bool *changedp)
{
    unsigned pending;

    if (act->client || thread_last_chid(act) != chp->chid)
        return;
    pending = channel_pending_loan_locked(chp);
    if (thread_pend_prio(act) != pending) {
        thread_set_pend_loan(act, pending);
        *changedp = true;
    }
}

/* msg_replyv: copy the reply to the client named by rcvid and ready it. */
static int msg_replyv_body(thread_t *act,
                           struct kcall_args_msg_replyv *kap,
                           bool *changedp)
{
    connect_t *cop;
    thread_t *thp;
    channel_t *chp; /* the channel thp is reply-blocked on, for chp->lock */
    int xferstat, status, scan_rc = EOK;
    int client_errno = EFAULT; /* what a client failed at xfer_err is told */
    size_t vector_bytes = 0;
    unsigned flags = 0;

    /* Scan an array first, while nothing is held to undo on a restart; a bad
     * one fails the client below, once claimed.
     */
    if (kap->sparts > 1) {
        scan_rc = xfer_iov_sum(act, kap->smsg, kap->sparts, XFER_SCAN_ARRAY,
                               &vector_bytes);
        if (scan_rc == XFER_CALL_RESTART)
            return ENOERROR;
    }

    if ((cop = lookup_rcvid((kcall_args_t *) (void *) kap, kap->rcvid, &thp)) ==
        NULL) {
        return ENOERROR;
    }

    /* Claim thp: force_ready then defers to this call, so the unlinks at the
     * tails cannot race a detach or destroy wake. Every path leaving before
     * them must call msg_claim_release().
     */
    status = reply_client_claim(act, &cop, thp, &chp);
    if (status)
        return status == EAGAIN ? ENOERROR : status;

    /* The remote service completes ChannelDestroy with MsgError. */
    if (_TRACE_GETSYSCALL(thp->syscall) == __KSYS_CHANNEL_DESTROY) {
        msg_claim_release(chp, thp);
        return EINVAL;
    }

    if (thp->internal_flags & RTMUX_ITF_UNBLOCK_QUEUED) {
        remove_unblock(thp, cop, kap->rcvid);

        /* The walk is as long as the send queue; a restart drops the claim. */
        if (NEED_PREEMPT(act) || inject_reply_unblock_preempt()) {
            msg_claim_release(chp, thp);
            KCALL_RESTART(act);
            return ENOERROR;
        }
    }
    inject_unblock_reply_window(thp);

    atomic_clr(&thp->flags, (RTMUX_FLG_THR_BUFF_MSG | RTMUX_FLG_THR_SHORT_MSG));

    if (kap->sparts != 0) {
        fastmsg_native_cap_tx_t captx;

        /* Only an opted-in client (NATIVE_REPLY, set before its send) gets its
         * reply parsed for a cap header; any other reply is opaque data.
         */
        bool native_reply = (thp->internal_flags & RTMUX_ITF_NATIVE_REPLY) != 0;

        captx.hdr = NULL;
        captx.nxfers = 0;
        if (kap->sparts < 0) {
            uintptr_t base, last;
            int len;

            base = (uintptr_t) kap->smsg;
            len = (int) PARTS_TO_LEN(kap->sparts);
            last = base + (unsigned) len - 1;
            if ((base > last) ||
                !WITHIN_BOUNDARY(base, last, act->process->boundary_addr)) {
                xferstat = XFER_SRC_FAULT;
                goto xfer_err;
            }
            if (len <= sizeof(thp->args.msbuff.buff)) {
                if ((xferstat = xfer_memcpy(
                         thp->args.msbuff.buff, (char *) base,
                         thp->args.msbuff.msglen = (uint32_t) len))) {
                    goto xfer_err;
                }
                flags = RTMUX_FLG_THR_BUFF_MSG;
            }
        } else if (kap->sparts == 1) {
            uintptr_t base, last, len;
            iov_t v;

            /* A fault-recovering read still succeeds on a mapped kernel
             * address: the entry must lie in the caller's space first.
             */
            if (!fastmsg_iov_array_ok(kap->smsg, 1, act->process) ||
                xfer_memcpy(&v, kap->smsg, sizeof(v))) {
                xferstat = XFER_SRC_FAULT;
                goto xfer_err;
            }
            base = (uintptr_t) GETIOVBASE(&v);
            len = GETIOVLEN(&v);
            last = base + len - 1;
            if (((base > last) ||
                 !WITHIN_BOUNDARY(base, last, act->process->boundary_addr)) &&
                (len != 0)) {
                xferstat = XFER_SRC_FAULT;
                goto xfer_err;
            }
            if (len <= sizeof(thp->args.msbuff.buff)) {
                if ((xferstat =
                         xfer_memcpy(thp->args.msbuff.buff, (char *) base,
                                     thp->args.ms.msglen = (uint32_t) len))) {
                    goto xfer_err;
                }
                flags = RTMUX_FLG_THR_BUFF_MSG;
            }
        } else {
            if (scan_rc) {
                xferstat = XFER_SRC_FAULT;
                goto xfer_err;
            }
            if (kap->sparts <= SHORT_IOV_MAX &&
                vector_bytes <= sizeof(thp->args.msbuff.buff)) {
                if (short_iov_copy(thp->args.msbuff.buff, vector_bytes,
                                   kap->smsg, kap->sparts,
                                   act->process->boundary_addr)) {
                    xferstat = XFER_SRC_FAULT;
                    goto xfer_err;
                }
                thp->args.ms.msglen = (uint32_t) vector_bytes;
                flags = RTMUX_FLG_THR_BUFF_MSG;
            }
        }

        if (flags == 0) {
            struct native_cap_status capst;

            act->args.ms.smsg = kap->smsg;
            act->args.ms.sparts = kap->sparts;
            START_SMP_XFER(act, thp);
            xferstat = fastmsg_xfer(thp, act);
            if (xferstat == XFER_RESTART) {
                END_SMP_XFER_SELF(act);
                msg_claim_release(chp, thp);
                return ENOERROR;
            }
            /* Keep thp's claim until the success tail unlinks it. */
            END_SMP_XFER_SELF(act);

#if CONFIG_PROCESSORS_MAX > 1 && defined(CONFIG_SMP_MSGOPT)
            if (thp->internal_flags & RTMUX_ITF_MSG_FORCE_RDY) {
                _TRACE_COMM_EMIT_REPLY(thp, cop, thp->tid + 1);

                /* Complete the deferred abort, bound to its wait. */
                msg_claim_release(chp, thp);
                KCALL_RESTART(act);
                act->restart = 0;
                return ENOERROR;
            }
#endif

            /* The bytes are across and nothing restarts the call from here. A
             * reply the kernel cannot vouch for fails as a bad source does.
             */
            if (!xferstat && native_reply &&
                !fastmsg_native_cap_finish_long(act, thp, true, &captx, &capst,
                                                false)) {
                xferstat = capst.fault ? capst.fault : XFER_SRC_FAULT;
                if (capst.fault)
                    client_errno = capst.rcv_err;
            }
        } else {
            /* With a target address space the copy is done at specret. */
            xferstat = native_reply ? fastmsg_native_cap_install_buffer(
                                          act, thp, thp->args.msbuff.buff,
                                          thp->args.msbuff.msglen, true, &captx)
                                    : 0;
            if (xferstat) {
                xferstat = XFER_SRC_FAULT;
                goto xfer_err;
            }
            if (!thp->as_prp) {
                xferstat =
                    xfer_cpy_diov(thp, thp->args.ri.rmsg, thp->args.msbuff.buff,
                                  thp->args.ri.rparts, thp->args.msbuff.msglen);
            } else {
                xferstat = 0;
                thp->short_msg_source = thp;
                atomic_or(&thp->flags,
                          (RTMUX_FLG_THR_BUFF_MSG | RTMUX_FLG_THR_SHORT_MSG));
            }
            if (xferstat) {
                fastmsg_native_cap_rollback(thp, &captx);
                xferstat = XFER_SRC_FAULT;
                goto xfer_err;
            }
        }
        _TRACE_COMM_EMIT_REPLY(thp, cop, thp->tid + 1);
    } else { /* Zero-length reply -- common case */
        xferstat = 0;
        _TRACE_COMM_EMIT_REPLY(thp, cop, thp->tid + 1);
    }


    atomic_clr(&thp->flags, RTMUX_FLG_THR_UNBLOCK_REQ);

    msg_request_answered(act, thp, cop);
    if (thp->args.ms.server != 0) {
        thp->args.ms.server->client = 0;
        thp->args.ms.server = 0;
    }

    if (xferstat)
        goto xfer_err;

    thp->restart = act->restart = NULL;

    /* The status is the client's msg_send() return, by convention the bytes
     * produced: never more than the client made room for (proc_read advances
     * its buffer by it).
     */
    if (kap->status > 0 && kap->sparts != 0 && thp->args.ms.rparts != 0 &&
        (uint32_t) kap->status > thp->args.ms.dstmsglen) {
        kap->status = (int) thp->args.ms.dstmsglen;
    }

    /* Unclaim inside the lock, so a force_ready after it sees thp unlinked. */
    kspinlock_lock(&chp->lock);
    LINKPRIL_REM(thp);
    reply_pending_loan_locked(act, chp, changedp);

    /* Under the lock: a later force_ready (detach's EBADF sweep) sees
     * blocked_on != cop and leaves thp alone. thp stays STATE_REPLY until
     * ready().
     */
    if (thp->blocked_on == cop) {
        thp->blocked_on = NULL;
        IPC_BLK(thp);
    }

    /* The reply supersedes a deferred abort: drop it with the claim. */
    ITF_CLR(thp, RTMUX_ITF_MSG_DELIVERY | RTMUX_ITF_MSG_FORCE_RDY);
    kspinlock_unlock(&chp->lock);
    if (connect_links_drop(cop)) {
        connect_detach(cop, thp->priority);
    }

    /* Status before ready(): the client may run on another hart at once. */
    SETKSTATUS(thp, (unsigned) kap->status);
    ready(thp);

    return EOK;

xfer_err:

    /* Fail both the replier and the client. */
    status = EFAULT;
    msg_request_answered(act, thp, cop); /* the request ends here too */

    kspinlock_lock(&chp->lock);
    LINKPRIL_REM(thp);
    reply_pending_loan_locked(act, chp, changedp);
    if (thp->blocked_on == cop) {
        thp->blocked_on = NULL;
        IPC_BLK(thp);
    }
    ITF_CLR(thp, RTMUX_ITF_MSG_DELIVERY | RTMUX_ITF_MSG_FORCE_RDY);
    kspinlock_unlock(&chp->lock);
    atomic_clr(&thp->flags, (RTMUX_FLG_THR_BUFF_MSG | RTMUX_FLG_THR_SHORT_MSG));

    if (connect_links_drop(cop)) {
        connect_detach(cop, thp->priority);
    }
    kcall_err(thp, client_errno);
    ready(thp);

    return status;
}

/* msg_error: ready the client named by rcvid with err (ERESTART restarts its
 * call), claimed as in msg_replyv_body.
 */
static int msg_error_body(thread_t *act,
                          struct kcall_args_msg_error *kap,
                          bool *changedp)
{
    connect_t *cop;
    thread_t *thp;
    channel_t *chp; /* the channel thp is reply-blocked on, for chp->lock */
    int status;

    if ((cop = lookup_rcvid((kcall_args_t *) (void *) kap, kap->rcvid, &thp)) ==
        NULL) {
        return ENOERROR;
    }
    status = reply_client_claim(act, &cop, thp, &chp);
    if (status)
        return status == EAGAIN ? ENOERROR : status;

    if (thp->internal_flags & RTMUX_ITF_UNBLOCK_QUEUED) {
        remove_unblock(thp, cop, kap->rcvid);
    }
    inject_unblock_reply_window(thp);

    msg_request_answered(act, thp, cop);
    if (thp->args.ms.server != 0) {
        thp->args.ms.server->client = 0;
        thp->args.ms.server = 0;
    }

    atomic_clr(&thp->flags,
               (RTMUX_FLG_THR_BUFF_MSG | RTMUX_FLG_THR_UNBLOCK_REQ));

    bool destroy = TYPE_MASK(thp->type) == TYPE_THREAD &&
                   _TRACE_GETSYSCALL(thp->syscall) == __KSYS_CHANNEL_DESTROY;
    _TRACE_COMM_EMIT_ERROR(thp, cop, thp->tid + 1);

    kspinlock_lock(&chp->lock);
    LINKPRIL_REM(thp);
    reply_pending_loan_locked(act, chp, changedp);

    /* As in msg_replyv_body: a MSG_FORCE_RDY left on the readied client would
     * make a later force_ready ready it twice.
     */
    if (thp->blocked_on == cop) {
        thp->blocked_on = NULL;
        IPC_BLK(thp);
    }
    ITF_CLR(thp, RTMUX_ITF_MSG_DELIVERY | RTMUX_ITF_MSG_FORCE_RDY);
    kspinlock_unlock(&chp->lock);
    if (connect_links_drop(cop)) {
        connect_detach(cop, thp->priority);
    }

    /* A deferred wake could write the status until the unlink: publish now. */
    if (destroy) {
        if (kap->err != EOK && kap->err != ERESTART)
            LOGF_W("remote channel_destroy failed %d\n", kap->err);
        KCALL_RESTART(thp);
    } else if (kap->err == ERESTART) {
        /* A fresh send rescans the vectors; only the deadline carries over. */
        CRASHCHECK(TYPE_MASK(thp->type) != TYPE_THREAD);
        KSYS_RESTORE_KCALL_C_ARGS(thp);
        SETKIP(thp, KIP(thp) - KSYS_ENTRY_SIZE);
        if (thp->timeout_flags & RTMUX_TIMEOUT_NO_UNBLOCK)
            ITF_SET(thp, RTMUX_ITF_RESTART_TIMEOUT);
    } else {
        kcall_err(thp, kap->err);
    }
    ready(thp);

    act->restart = NULL;
    return EOK;
}

/* A server's request loan ends when it has no client left (replied, or the
 * client left meanwhile). pend_changed: reply_pending_loan_locked reset the
 * pending loan. A notification loan stays until the next receive.
 *
 * Dropping a loan can switch act out here, and the trap path writes a returned
 * status only while act runs, so publish the status first and return ENOERROR.
 */
static int msg_reply_loan_end(thread_t *act, bool pend_changed, int r)
{
    bool end_request;

    if (__atomic_load_n(&act->client, __ATOMIC_ACQUIRE) != NULL)
        return r;
    end_request = thread_msg_loan_is_request(act);
    if (!end_request && !pend_changed)
        return r;
    if (r != ENOERROR) {
        kcall_err(act, r);
        r = ENOERROR;
    }
    if (end_request)
        thread_lend_msg(act, 0, false);
    thread_prio_update(act);
    return r;
}

int kdecl ksys_msg_replyv(thread_t *act, struct kcall_args_msg_replyv *kap)
{
    bool pend_changed = false;
    int r = msg_replyv_body(act, kap, &pend_changed);

    return msg_reply_loan_end(act, pend_changed, r);
}

int kdecl ksys_msg_error(thread_t *act, struct kcall_args_msg_error *kap)
{
    bool pend_changed = false;
    int r = msg_error_body(act, kap, &pend_changed);

    return msg_reply_loan_end(act, pend_changed, r);
}
